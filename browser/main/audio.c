// browser/main/audio.c
// reader task -> 256 KB PSRAM stream buffer -> player task (demux, decode) -> I2S
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "esp_aac_dec.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "audio.h"
#include "download.h"
#include "icy.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

#define PIN_BCLK 41
#define PIN_LRC  42
#define PIN_DOUT 40
#define RING     (256 * 1024)
#define PREBUF   (32 * 1024)
#define INBUF    (16 * 1024)
#define PCM_MAX  (16 * 1024)          // bytes of one decoded frame, with room to spare
#define BOX_MAX  (256 * 1024)         // moof
#define MOOV_MAX (3 * 1024 * 1024)    // an ordinary MP4 indexes every sample here
#define SAMPLES  4096                 // per fragment

static i2s_chan_handle_t tx;
static StreamBufferHandle_t ring;
static StaticStreamBuffer_t ring_cb;
static TaskHandle_t player;
static SemaphoreHandle_t lock, reader_done;
static struct { char src[DL_URL_MAX], title[64], referer[128]; int set; } pending, cur;
static volatile bool quit, eof, paused;
static au_status_t st = { .volume = 60 };
static uint8_t *in, *pcm;
static uint32_t *sizes;
static int16_t snap[256];
static uint64_t frames_out, pos;      // pos = bytes taken from the ring

static void fail(const char *msg) {
    if (quit) return;
    snprintf(st.info, sizeof(st.info), "%s", msg);
    st.state = AU_ERROR;
}

// ---------- reader ----------
static void reader(void *arg) {
    char err[48] = "cannot open file";
    char *buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    FILE *f = NULL;
    dl_stream_t *s = NULL;
    if (cur.src[0] == '/') f = fopen(cur.src, "rb");
    else if (cur.referer[0]) s = dl_open(cur.src, cur.referer, &quit, err, sizeof(err));
    else s = dl_open_icy(cur.src, &quit, err, sizeof(err));     // radio sends song titles if asked
    static icy_t icy;
    icy_init(&icy, s ? dl_metaint(s) : 0);
    if (!buf || (!f && !s)) fail(err);
    else while (!quit) {
        int got = f ? (int)fread(buf, 1, 8192, f) : dl_read(s, buf, 8192);
        if (got <= 0) {
            if (got < 0 || (f && ferror(f))) fail("stream lost");
            break;
        }
        if (s) got = icy_strip(&icy, buf, got, st.song, sizeof(st.song));
        for (int put = 0; put < got && !quit;)
            put += xStreamBufferSend(ring, buf + put, got - put, pdMS_TO_TICKS(100));
    }
    if (f) fclose(f);
    dl_close(s);
    free(buf);
    eof = true;
    xSemaphoreGive(reader_done);
    vTaskDelete(NULL);
}

// Exactly n bytes unless the stream ends; dst NULL discards
static size_t take(void *dst, size_t n) {
    uint8_t tmp[256];
    size_t done = 0;
    while (done < n && !quit) {
        size_t want = n - done;
        if (!dst && want > sizeof(tmp)) want = sizeof(tmp);
        bool ended = eof;                             // read before the receive
        size_t got = xStreamBufferReceive(ring, dst ? (uint8_t *)dst + done : tmp, want, pdMS_TO_TICKS(100));
        done += got;
        if (!got && ended) break;
    }
    pos += done;
    return done;
}

// ---------- output ----------
static void output(const int16_t *s, int frames, int ch, int rate) {
    static int16_t out[512 * 2];
    if (rate != st.rate) {
        i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
        i2s_channel_disable(tx);
        i2s_channel_reconfig_std_clock(tx, &clk);
        i2s_channel_enable(tx);
        st.rate = rate;
    }
    while (frames > 0 && !quit) {
        if (paused) { st.state = AU_PAUSED; vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        st.state = AU_PLAYING;
        int n = frames > 512 ? 512 : frames;
        int gain = st.volume * st.volume;             // squared: even steps to the ear
        for (int i = 0; i < n; i++) {
            out[2 * i]     = (int16_t)(s[i * ch] * gain / 10000);
            out[2 * i + 1] = (int16_t)(s[i * ch + (ch > 1)] * gain / 10000);
        }
        for (int i = 0, take_n = n < 256 ? n : 256; i < take_n; i++) snap[i] = (int16_t)((out[2 * i] + out[2 * i + 1]) / 2);
        st.channels = ch;
        size_t wr;
        esp_err_t e = i2s_channel_write(tx, out, n * 4, &wr, pdMS_TO_TICKS(500));
        if (e != ESP_OK) { char m[40]; snprintf(m, sizeof(m), "I2S write: %s", esp_err_to_name(e)); fail(m); quit = true; return; }
        s += n * ch;
        frames -= n;
        frames_out += n;
        st.seconds = (unsigned)(frames_out / rate);
    }
}

// ---------- AAC ----------
static void *aac;
static int asc_freq = -1, asc_ch;

static int aac_frame(uint8_t *data, int len) {
    esp_audio_dec_in_raw_t raw = { .buffer = data, .len = len };
    while (raw.len && !quit) {
        esp_audio_dec_out_frame_t out = { .buffer = pcm, .len = PCM_MAX };
        esp_audio_dec_info_t info = { 0 };
        if (esp_aac_dec_decode(aac, &raw, &out, &info) != ESP_AUDIO_ERR_OK) return 0;
        if (info.bitrate) st.kbps = (int)(info.bitrate / 1000);
        if (out.decoded_size && info.channel)
            output((int16_t *)pcm, out.decoded_size / 2 / info.channel, info.channel, info.sample_rate);
        if (!raw.consumed) break;
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
    }
    return 1;
}

static int aac_open(void) {
    strcpy(st.codec, "AAC");
    esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();   // ADTS input, LC only
    return esp_aac_dec_open(&cfg, sizeof(cfg), &aac) == ESP_AUDIO_ERR_OK;
}

// ---------- fragmented MP4 ----------
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t trex_size, tfhd_size;
static int nsizes, has_mvex;
static int64_t data_off;              // first sample, relative to the moof start
static uint64_t moof_at;
// audio track tables of an ordinary (not fragmented) MP4; they point into the moov copy
static const uint8_t *stsz, *stco, *stsc;
static uint32_t stsz_n, stco_n, stsc_n, stsz_fixed;
static int sound;                     // the trak being read is audio

static void parse_esds(const uint8_t *p, const uint8_t *end) {
    p += 4;                                           // version, flags
    while (p + 2 < end) {
        int tag = *p++;
        uint32_t len = 0;
        for (int i = 0; i < 4 && p < end; i++) { len = len << 7 | (*p & 0x7F); if (!(*p++ & 0x80)) break; }
        if (tag == 3) p += 3;                         // ES descriptor: descend
        else if (tag == 4) p += 13;                   // decoder config: descend
        else if (tag == 5 && len >= 2 && p + 2 <= end) {
            int aot = p[0] >> 3;
            if (aot == 2 || aot == 5 || aot == 29) {  // HE-AAC plays its LC core
                asc_freq = (p[0] & 7) << 1 | p[1] >> 7;
                asc_ch = (p[1] >> 3) & 15;
            }
            return;
        } else p += len;
    }
}

static void walk(const uint8_t *p, const uint8_t *end, int depth) {
    while (p + 8 <= end && depth < 8) {
        uint32_t size = be32(p);
        if (size < 8 || size > (uint32_t)(end - p)) return;
        const uint8_t *t = p + 4, *b = p + 8, *e = p + size;
        if (!memcmp(t, "trak", 4)) sound = 0;
        if (!memcmp(t, "hdlr", 4) && e - b >= 12 && !memcmp(b + 8, "soun", 4)) sound = 1;
        if (sound && !memcmp(t, "stsz", 4) && e - b >= 12) {
            stsz_fixed = be32(b + 4); stsz_n = be32(b + 8); stsz = b + 12;
            if (!stsz_fixed && stsz_n > (uint32_t)(e - stsz) / 4) stsz_n = (e - stsz) / 4;
        }
        if (sound && !memcmp(t, "stco", 4) && e - b >= 8) {
            stco = b + 8; stco_n = be32(b + 4);
            if (stco_n > (uint32_t)(e - stco) / 4) stco_n = (e - stco) / 4;
        }
        if (sound && !memcmp(t, "stsc", 4) && e - b >= 8) {
            stsc = b + 8; stsc_n = be32(b + 4);
            if (stsc_n > (uint32_t)(e - stsc) / 12) stsc_n = (e - stsc) / 12;
        }
        if (!memcmp(t, "trak", 4) || !memcmp(t, "mdia", 4) || !memcmp(t, "minf", 4) ||
            !memcmp(t, "stbl", 4) || !memcmp(t, "traf", 4)) walk(b, e, depth + 1);
        else if (!memcmp(t, "mvex", 4)) { has_mvex = 1; walk(b, e, depth + 1); }
        else if (!memcmp(t, "stsd", 4) && e - b > 8) walk(b + 8, e, depth + 1);
        else if (!memcmp(t, "mp4a", 4) && e - b > 28) walk(b + 28, e, depth + 1);
        else if (!memcmp(t, "esds", 4) && e - b > 4) parse_esds(b, e);
        else if (!memcmp(t, "trex", 4) && e - b >= 24) trex_size = be32(b + 16);
        else if (!memcmp(t, "tfhd", 4) && e - b >= 8) {
            uint32_t f = be32(b) & 0xFFFFFF;
            const uint8_t *q = b + 8;
            if (f & 1) { if (q + 8 > e) return; data_off = (int64_t)((uint64_t)be32(q) << 32 | be32(q + 4)) - (int64_t)moof_at; q += 8; }
            if (f & 2) q += 4;
            if (f & 8) q += 4;
            tfhd_size = (f & 0x10) && q + 4 <= e ? be32(q) : trex_size;
        } else if (!memcmp(t, "trun", 4) && e - b >= 8) {
            uint32_t f = be32(b) & 0xFFFFFF, count = be32(b + 4);
            const uint8_t *q = b + 8;
            if (f & 1) { if (q + 4 > e) return; if (!nsizes) data_off = (data_off == INT64_MIN ? 0 : data_off) + (int32_t)be32(q); q += 4; }
            if (f & 4) q += 4;
            for (uint32_t i = 0; i < count && nsizes < SAMPLES; i++) {
                uint32_t sz = tfhd_size;
                if (f & 0x100) q += 4;
                if (f & 0x200) { if (q + 4 > e) return; sz = be32(q); q += 4; }
                if (f & 0x400) q += 4;
                if (f & 0x800) q += 4;
                sizes[nsizes++] = sz;
            }
        }
        p = e;
    }
}

// Reads one n-byte AAC frame, puts an ADTS header in front and decodes it
static int sample(uint32_t n) {
    uint32_t full = n + 7;
    if (full > INBUF) { fail("bad AAC sample"); return 0; }
    if (take(in + 7, n) != n) return 0;
    in[0] = 0xFF; in[1] = 0xF1;                        // synthesized ADTS header, AAC-LC
    in[2] = 0x40 | asc_freq << 2 | asc_ch >> 2;
    in[3] = (asc_ch & 3) << 6 | full >> 11;
    in[4] = full >> 3;
    in[5] = (full & 7) << 5 | 0x1F;
    in[6] = 0xFC;
    if (!aac_frame(in, full)) { fail("AAC decode error"); return 0; }
    return 1;
}

// Ordinary MP4: walk the audio chunks in file order, skipping video in between
static void play_flat(uint64_t end) {
    uint32_t idx = 0, e = 0;
    for (uint32_t c = 0; c < stco_n && !quit; c++) {
        while (e + 1 < stsc_n && c + 1 >= be32(stsc + (e + 1) * 12)) e++;
        uint32_t per = be32(stsc + e * 12 + 4);
        uint64_t at = be32(stco + c * 4);
        if (at < pos || at >= end) { fail("unsupported MP4 layout"); return; }
        if (take(NULL, at - pos) != at - pos && pos != at) return;
        for (uint32_t i = 0; i < per && idx < stsz_n && !quit; i++, idx++)
            if (!sample(stsz_fixed ? stsz_fixed : be32(stsz + idx * 4))) return;
    }
}

static void play_mp4(const uint8_t *first) {
    uint8_t h[16];
    memcpy(h, first, 8);
    uint8_t *box = heap_caps_malloc(BOX_MAX, MALLOC_CAP_SPIRAM), *moov = NULL;
    asc_freq = -1; nsizes = 0; has_mvex = 0; trex_size = 0;
    stsz = stco = stsc = NULL; stsz_n = stco_n = stsc_n = 0; sound = 0;
    if (!box || !aac_open()) { fail("out of memory"); free(box); return; }
    for (int have = 1; !quit; have = 0) {
        if (!have && take(h, 8) != 8) break;
        uint64_t start = pos - 8, size = be32(h), head = 8;
        if (size == 1) {
            if (take(h + 8, 8) != 8) break;
            size = (uint64_t)be32(h + 8) << 32 | be32(h + 12);
            head = 16;
        }
        if (size < head) break;
        uint64_t body = size - head;
        if (!memcmp(h + 4, "moov", 4)) {
            if (moov || body > MOOV_MAX || !(moov = heap_caps_malloc(body, MALLOC_CAP_SPIRAM)) ||
                take(moov, body) != body) { fail("MP4 header too large or cut"); break; }
            walk(moov, moov + body, 0);
            if (asc_freq < 0) { fail("no AAC audio track: save to SD"); break; }
        } else if (!memcmp(h + 4, "moof", 4)) {
            if (body > BOX_MAX || take(box, body) != body) { fail("MP4 fragment too large or cut"); break; }
            nsizes = 0; moof_at = start; data_off = INT64_MIN;
            walk(box, box + body, 0);
        } else if (!memcmp(h + 4, "mdat", 4)) {
            if (asc_freq < 0) { fail("MP4 index is at the end: save to SD"); break; }
            if (!has_mvex) {
                if (stsz && stco && stsc_n) play_flat(pos + body);
                else fail("MP4 has no sample index");
                break;
            }
            int64_t gap = data_off == INT64_MIN ? 0 : (int64_t)moof_at + data_off - (int64_t)pos;
            if (!nsizes || gap < 0 || (uint64_t)gap > body || take(NULL, gap) != (size_t)gap) { fail("bad fragment"); break; }
            uint64_t left = body - gap;
            for (int i = 0; i < nsizes && !quit; i++) {
                if (sizes[i] > left) { fail("bad AAC sample"); goto out; }
                if (!sample(sizes[i])) goto out;
                left -= sizes[i];
            }
            take(NULL, left);
            nsizes = 0;
        } else if (take(NULL, body) != body) break;
    }
out:
    free(box);
    free(moov);
}

// ---------- WAV ----------
static void play_wav(void) {
    uint8_t h[24];
    int ch = 0, rate = 0, bits = 0;
    while (!quit && take(h, 8) == 8) {
        uint32_t n = h[4] | h[5] << 8 | h[6] << 16 | (uint32_t)h[7] << 24;
        if (!memcmp(h, "fmt ", 4) && n >= 16) {
            if (take(h, 16) != 16 || (h[0] != 1 && h[0] != 0xFE)) break;
            ch = h[2]; rate = h[4] | h[5] << 8 | h[6] << 16; bits = h[14];
            take(NULL, n - 16 + (n & 1));
        } else if (!memcmp(h, "data", 4)) {
            if (ch < 1 || ch > 2 || rate < 8000 || (bits != 8 && bits != 16)) break;
            int frame = ch * bits / 8;
            strcpy(st.codec, "WAV");
            st.kbps = rate * frame * 8 / 1000;
            size_t got;
            while (n && (got = take(in, n > 4096 ? 4096 : n)) > 0) {
                int16_t *s = (int16_t *)in;
                if (bits == 8) {
                    s = (int16_t *)pcm;
                    for (size_t i = 0; i < got; i++) s[i] = (int16_t)((in[i] - 128) * 256);
                }
                output(s, got / frame, ch, rate);
                n -= got;
            }
            return;
        } else take(NULL, n + (n & 1));
    }
    fail("unsupported WAV (8/16-bit PCM only)");
}

// ---------- MP3 and raw ADTS (files, web radio) ----------
static void play_frames(int have, bool adts) {
    static mp3dec_t mp3;
    mp3dec_init(&mp3);
    if (adts && !aac_open()) { fail("out of memory"); return; }
    int bad = 0;
    while (!quit) {
        have += take(in + have, INBUF / 2 > have ? INBUF / 2 - have : 0);
        if (!have) break;
        int used;
        if (adts) {
            if (have < 7) break;
            used = (in[3] & 3) << 11 | in[4] << 3 | in[5] >> 5;
            if (in[0] != 0xFF || (in[1] & 0xF6) != 0xF0 || used < 7) used = 1;      // resync
            else if (used > have) break;
            else if (!aac_frame(in, used) && ++bad > 20) { fail("AAC decode error"); break; }
        } else {
            mp3dec_frame_info_t info;
            int n = mp3dec_decode_frame(&mp3, in, have, (int16_t *)pcm, &info);
            used = info.frame_bytes;
            if (n) { strcpy(st.codec, "MP3"); st.kbps = info.bitrate_kbps; output((int16_t *)pcm, n, info.channels, info.hz); }
            if (!used) break;
        }
        have -= used;
        memmove(in, in + used, have);
    }
}

static void play_one(void) {
    while (!quit && !eof && xStreamBufferBytesAvailable(ring) < PREBUF) vTaskDelay(pdMS_TO_TICKS(50));
    if (take(in, 10) != 10) { fail("empty stream"); return; }
    int have = 10;
    if (!memcmp(in, "ID3", 3)) {                      // skip the tag, album art included
        take(NULL, (in[6] & 127) << 21 | (in[7] & 127) << 14 | (in[8] & 127) << 7 | (in[9] & 127));
        have = take(in, 10);
        if (have < 2) return;
    }
    if (!memcmp(in, "RIFF", 4)) {
        uint8_t h[2];
        if (memcmp(in + 8, "WA", 2) || take(h, 2) != 2 || memcmp(h, "VE", 2)) { fail("bad WAV"); return; }
        play_wav();
    } else if (!memcmp(in + 4, "ftyp", 4)) {
        uint32_t n = be32(in);
        if (n < 10 || take(NULL, n - 10) != n - 10) { fail("bad MP4"); return; }
        uint8_t h[8];
        if (take(h, 8) == 8) play_mp4(h);
    } else if (in[0] == 0x1A && in[1] == 0x45) fail("WebM/Opus: save to SD only");
    else if (!memcmp(in, "OggS", 4)) fail("Ogg: save to SD only");
    else if (in[0] == '<') fail("server sent a web page, not audio");
    else play_frames(have, in[0] == 0xFF && (in[1] & 0xF6) == 0xF0);
}

static void tone(void) {                              // 440 Hz square wave, quiet
    int16_t *s = (int16_t *)pcm;
    for (int block = 0; block < 86 && !quit; block++) {
        for (int i = 0; i < 512; i++) s[i] = ((block * 512 + i) % 100) < 50 ? 8000 : -8000;
        output(s, 512, 1, 44100);
    }
}

static void run(void *arg) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(lock, portMAX_DELAY);
        cur = pending;
        pending.set = 0;
        quit = false;
        xSemaphoreGive(lock);
        if (!cur.set) { st.state = AU_STOPPED; continue; }
        xStreamBufferReset(ring);
        eof = paused = false;
        pos = frames_out = 0;
        st.seconds = 0;
        st.state = AU_BUFFERING;
        st.info[0] = st.song[0] = st.codec[0] = 0;
        st.kbps = 0;
        memset(snap, 0, sizeof(snap));
        snprintf(st.title, sizeof(st.title), "%s", cur.title);
        if (!strcmp(cur.src, "tone:")) { tone(); if (st.state != AU_ERROR) st.state = AU_STOPPED; continue; }
        if (xTaskCreate(reader, "au_read", 10240, NULL, 5, NULL) != pdPASS) { fail("out of memory"); continue; }
        play_one();
        bool stopped = quit;
        quit = true;                                  // release the reader
        xSemaphoreTake(reader_done, portMAX_DELAY);
        if (aac) { esp_aac_dec_close(aac); aac = NULL; }
        if (stopped || st.state != AU_ERROR) st.state = AU_STOPPED;
    }
}

static void request(const char *src, const char *title, const char *referer) {
    if (!player) { if (src) st.state = AU_ERROR; return; }    // st.info says why
    xSemaphoreTake(lock, portMAX_DELAY);
    pending.set = src != NULL;
    if (src) {
        snprintf(pending.src, sizeof(pending.src), "%s", src);
        snprintf(pending.title, sizeof(pending.title), "%s", title ? title : "");
        snprintf(pending.referer, sizeof(pending.referer), "%s", referer ? referer : "");
    }
    quit = true;
    xSemaphoreGive(lock);
    xTaskNotifyGive(player);
}

void audio_play(const char *src, const char *title, const char *referer) { request(src, title, referer); }
void audio_stop(void) { request(NULL, NULL, NULL); }
void audio_test_tone(void) { request("tone:", "Test tone", NULL); }
void audio_pause_toggle(void) { paused = !paused; }
void audio_set_volume(int v) { st.volume = v < 0 ? 0 : v > 100 ? 100 : v; }
void audio_status(au_status_t *out) { *out = st; }
void audio_snapshot(int16_t *out) { memcpy(out, snap, sizeof(snap)); }

void audio_init(void) {
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan.auto_clear = true;                           // silence on pause or underrun
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = PIN_BCLK, .ws = PIN_LRC,
                      .dout = PIN_DOUT, .din = I2S_GPIO_UNUSED },
    };
    uint8_t *mem = heap_caps_malloc(RING + 1, MALLOC_CAP_SPIRAM);
    in = heap_caps_malloc(INBUF, MALLOC_CAP_SPIRAM);
    pcm = heap_caps_aligned_alloc(16, PCM_MAX, MALLOC_CAP_SPIRAM);
    sizes = heap_caps_malloc(SAMPLES * sizeof(*sizes), MALLOC_CAP_SPIRAM);
    lock = xSemaphoreCreateMutex();
    reader_done = xSemaphoreCreateBinary();
    if (!mem || !in || !pcm || !sizes || !lock || !reader_done) { snprintf(st.info, sizeof(st.info), "Audio: out of memory"); return; }
    esp_err_t e = i2s_new_channel(&chan, &tx, NULL);
    if (e == ESP_OK) e = i2s_channel_init_std_mode(tx, &std);
    if (e == ESP_OK) e = i2s_channel_enable(tx);
    if (e != ESP_OK) { snprintf(st.info, sizeof(st.info), "I2S init: %s", esp_err_to_name(e)); return; }
    st.rate = 44100;
    ring = xStreamBufferCreateStatic(RING, 1, mem, &ring_cb);
    if (xTaskCreatePinnedToCoreWithCaps(run, "audio", 32768, NULL, 6, &player, 1, MALLOC_CAP_SPIRAM) != pdPASS)   // minimp3 needs ~16 KB
        snprintf(st.info, sizeof(st.info), "Audio task failed");
}

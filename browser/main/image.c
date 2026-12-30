// browser/main/image.c - JPEG (ROM TJpgDec via esp_jpeg) and PNG (ROM inflate)
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "jpeg_decoder.h"
#include "miniz.h"
#include "image.h"
#include "lcd.h"

#define MAX_PIXELS (1024 * 1024)

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Nearest-neighbour fit of a 3- or 4-byte-per-pixel image into the arena
static const uint16_t *scale_out(const uint8_t *src, int sw, int sh, int bpp, int max_w,
                                 arena_t *a, int *w, int *h) {
    int dw = sw > max_w ? max_w : sw;
    if (dw < 1) return NULL;
    int dh = (int)((int64_t)sh * dw / sw);
    if (dh < 1) dh = 1;
    if (dh > 600) return NULL;
    uint16_t *out = arena_alloc(a, (size_t)dw * dh * 2);
    if (!out) return NULL;
    for (int y = 0; y < dh; y++) {
        const uint8_t *row = src + (size_t)(y * sh / dh) * sw * bpp;
        for (int x = 0; x < dw; x++) {
            const uint8_t *p = row + (size_t)(x * sw / dw) * bpp;
            int al = bpp == 4 ? p[3] : 255;                      // blend over white
            int r = (p[0] * al + 255 * (255 - al)) / 255;
            int g = (p[1] * al + 255 * (255 - al)) / 255;
            int b = (p[2] * al + 255 * (255 - al)) / 255;
            out[y * dw + x] = RGB565(r, g, b);
        }
    }
    *w = dw;
    *h = dh;
    return out;
}

static const uint16_t *jpeg(const uint8_t *d, size_t n, int max_w, arena_t *a, int *w, int *h) {
    esp_jpeg_image_cfg_t cfg = { .indata = (uint8_t *)d, .indata_size = n, .out_format = JPEG_IMAGE_FORMAT_RGB888 };
    esp_jpeg_image_output_t info;
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK) return NULL;
    int iw = info.width, ih = info.height, sh = 0;
    while (sh < 3 && (iw >> sh) / 2 >= max_w) sh++;
    cfg.out_scale = (esp_jpeg_image_scale_t)sh;
    size_t need = (size_t)((iw >> sh) + 8) * ((ih >> sh) + 8) * 3;
    if (need > MAX_PIXELS * 3) return NULL;
    uint8_t *rgb = heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
    if (!rgb) return NULL;
    cfg.outbuf = rgb;
    cfg.outbuf_size = need;
    const uint16_t *out = NULL;
    if (esp_jpeg_decode(&cfg, &info) == ESP_OK)
        out = scale_out(rgb, info.width, info.height, 3, max_w, a, w, h);
    free(rgb);
    return out;
}

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

static const uint16_t *png(const uint8_t *d, size_t n, int max_w, arena_t *a, int *w, int *h) {
    if (n < 33) return NULL;
    uint32_t iw = be32(d + 16), ih = be32(d + 20);
    int depth = d[24], type = d[25];
    if (depth != 8 || d[28] || !iw || !ih || iw > 4096 || ih > 4096 || iw * ih > MAX_PIXELS) return NULL;
    int ch = type == 0 ? 1 : type == 2 ? 3 : type == 3 ? 1 : type == 4 ? 2 : type == 6 ? 4 : 0;
    if (!ch) return NULL;
    size_t stride = iw * ch, raw_len = (stride + 1) * ih, zlen = 0;
    uint8_t *z = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    uint8_t *raw = heap_caps_malloc(raw_len, MALLOC_CAP_SPIRAM);
    uint8_t *rgba = heap_caps_malloc((size_t)iw * ih * 4, MALLOC_CAP_SPIRAM);
    tinfl_decompressor *inf = heap_caps_malloc(sizeof(*inf), MALLOC_CAP_SPIRAM);
    uint8_t pal[256][4];
    memset(pal, 255, sizeof(pal));
    const uint16_t *out = NULL;
    if (!z || !raw || !rgba || !inf) goto done;

    for (size_t pos = 8; pos + 12 <= n;) {
        uint32_t len = be32(d + pos);
        if (len > n - pos - 12) break;
        const uint8_t *body = d + pos + 8;
        if (!memcmp(d + pos + 4, "IDAT", 4)) { memcpy(z + zlen, body, len); zlen += len; }
        else if (!memcmp(d + pos + 4, "PLTE", 4)) for (uint32_t i = 0; i < len / 3 && i < 256; i++) memcpy(pal[i], body + i * 3, 3);
        else if (!memcmp(d + pos + 4, "tRNS", 4) && type == 3) for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = body[i];
        pos += 12 + len;
    }
    size_t in = zlen, got = raw_len;
    tinfl_init(inf);
    if (tinfl_decompress(inf, z, &in, raw, raw, &got,
                         TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF) != TINFL_STATUS_DONE ||
        got != raw_len) goto done;

    for (uint32_t y = 0; y < ih; y++) {
        uint8_t *row = raw + y * (stride + 1) + 1, *up = y ? row - stride - 1 : NULL;
        int filter = row[-1];
        for (size_t i = 0; i < stride; i++) {
            int l = i >= (size_t)ch ? row[i - ch] : 0, u = up ? up[i] : 0;
            int ul = up && i >= (size_t)ch ? up[i - ch] : 0;
            row[i] += filter == 1 ? l : filter == 2 ? u : filter == 3 ? (l + u) / 2 : filter == 4 ? paeth(l, u, ul) : 0;
        }
        for (uint32_t x = 0; x < iw; x++) {
            const uint8_t *s = row + x * ch;
            uint8_t *q = rgba + (y * iw + x) * 4;
            if (type == 3) memcpy(q, pal[s[0]], 4);
            else if (ch <= 2) { q[0] = q[1] = q[2] = s[0]; q[3] = ch == 2 ? s[1] : 255; }
            else { memcpy(q, s, 3); q[3] = ch == 4 ? s[3] : 255; }
        }
    }
    out = scale_out(rgba, (int)iw, (int)ih, 4, max_w, a, w, h);
done:
    free(z); free(raw); free(rgba); free(inf);
    return out;
}

const uint16_t *image_decode(const uint8_t *d, size_t n, int max_w, arena_t *a, int *w, int *h) {
    if (n > 8 && !memcmp(d, "\x89PNG", 4)) return png(d, n, max_w, a, w, h);
    if (n > 4 && d[0] == 0xFF && d[1] == 0xD8) return jpeg(d, n, max_w, a, w, h);
    return NULL;
}

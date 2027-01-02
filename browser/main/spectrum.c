// browser/main/spectrum.c
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "font.h"
#include "lcd.h"
#include "spectrum.h"

#define N 256
#define BARS 20
#define BAR_PX 23

static void fft(float *re, float *im) {
    for (int i = 1, j = 0; i < N; i++) {
        int bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j |= bit;
        if (i < j) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (int len = 2; len <= N; len <<= 1) {
        float a = -6.2831853f / (float)len, wr = cosf(a), wi = sinf(a);
        for (int i = 0; i < N; i += len) {
            float cr = 1, ci = 0;
            for (int k = i; k < i + len / 2; k++) {
                int m = k + len / 2;
                float tr = re[m] * cr - im[m] * ci, ti = re[m] * ci + im[m] * cr;
                re[m] = re[k] - tr; im[m] = im[k] - ti;
                re[k] += tr; im[k] += ti;
                float n = cr * wr - ci * wi;
                ci = cr * wi + ci * wr; cr = n;
            }
        }
    }
}

void spectrum_draw(int y) {
    static float re[N], im[N], level[BARS], peak[BARS];
    static int16_t pcm[N];
    au_status_t a;
    audio_status(&a);
    int live = a.state == AU_PLAYING;
    audio_snapshot(pcm);
    for (int i = 0; i < N; i++) {
        re[i] = live ? (float)pcm[i] * (0.5f - 0.5f * cosf(6.2831853f * (float)i / (N - 1))) : 0;
        im[i] = 0;
    }
    fft(re, im);
    lcd_clip(y, y + SPEC_H);
    lcd_fill(0, y, 320, SPEC_H, RGB565(12, 16, 24));
    char text[160], shown[64];
    snprintf(text, sizeof(text), "%s", a.song[0] ? a.song : a.title);
    text_visual(text, shown, sizeof(shown));
    lcd_text(3, y + 1, shown, 52, RGB565(255, 220, 120), 1, 0);
    // bars spread logarithmically over bins 1..127
    int lo = 1;
    for (int b = 0; b < BARS; b++) {
        int hi = (int)powf(127.0f, (float)(b + 1) / BARS) + 1;
        if (hi <= lo) hi = lo + 1;
        float m = 0;
        for (int k = lo; k < hi && k < N / 2; k++) {
            float v = re[k] * re[k] + im[k] * im[k];
            if (v > m) m = v;
        }
        lo = hi;
        float h = (10.0f * log10f(m + 1.0f) - 70.0f) * BAR_PX / 45.0f;
        h = h < 0 ? 0 : h > BAR_PX ? BAR_PX : h;
        level[b] = h > level[b] ? h : level[b] > 2 ? level[b] - 2 : 0;
        peak[b] = level[b] > peak[b] ? level[b] : peak[b] > 0.6f ? peak[b] - 0.6f : 0;
        int x = 3 + b * 7, bottom = y + SPEC_H - 2;
        for (int s = 0; s < (int)level[b]; s += 3)      // segments
            lcd_fill(x, bottom - s - 2, 5, 2, s > 17 ? RGB565(255, 80, 60) : s > 11 ? RGB565(255, 200, 40) : RGB565(40, 220, 120));
        if (peak[b] >= 1) lcd_fill(x, bottom - (int)peak[b] - 1, 5, 1, RGB565(220, 230, 255));
    }
    snprintf(text, sizeof(text), "%d Hz %s", a.rate, a.channels == 1 ? "Mono" : "Stereo");
    lcd_text(150, y + 14, text, 28, RGB565(200, 210, 225), 1, 0);
    if (a.kbps) snprintf(text, sizeof(text), "%s %d kbps", a.codec, a.kbps);
    else snprintf(text, sizeof(text), "%s", a.codec);
    lcd_text(150, y + 27, text, 28, RGB565(200, 210, 225), 1, 0);
}

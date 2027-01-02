// browser/main/audio.h - background MP3 / AAC-LC / WAV player on the MAX98357A
#pragma once
#include <stdint.h>

typedef enum { AU_STOPPED, AU_BUFFERING, AU_PLAYING, AU_PAUSED, AU_ERROR } au_state_t;
typedef struct { au_state_t state; int volume, rate; unsigned seconds; char title[64], info[64], song[96]; int channels, kbps; char codec[6]; } au_status_t;

void audio_init(void);                              // call once, after storage_init()
// src is http(s)://... or a /sdcard/... path. Replaces whatever is playing; returns at once.
void audio_play(const char *src, const char *title, const char *referer);
void audio_pause_toggle(void);
void audio_stop(void);
void audio_test_tone(void);                         // 1 s beep: checks amp and wiring without a network
void audio_set_volume(int percent);                 // 0..100
void audio_status(au_status_t *out);
void audio_snapshot(int16_t *out);                  // last 256 mono samples sent to I2S

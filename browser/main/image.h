// browser/main/image.h
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "page.h"
// Baseline JPEG, or 8-bit non-interlaced PNG. Returns RGB565 pixels in the arena, or NULL.
const uint16_t *image_decode(const uint8_t *d, size_t n, int max_w, arena_t *a, int *w, int *h);

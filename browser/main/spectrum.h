// browser/main/spectrum.h - title, 20-bar spectrum and stream format for whatever is playing
#pragma once
#define SPEC_H 40
// Draws the strip at row y (full width, SPEC_H high). Call about 20 times a second.
void spectrum_draw(int y);

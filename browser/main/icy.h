// browser/main/icy.h - removes Shoutcast / Icecast inline metadata from an MP3 stream
#pragma once
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct { int metaint, left, meta_len, meta_got; char meta[4081]; } icy_t;

static void icy_init(icy_t *c, int metaint) { memset(c, 0, sizeof(*c)); c->metaint = c->left = metaint > 0 ? metaint : 0; }

// Compacts buf in place to audio only and returns its length. A new title is copied to song.
static int icy_strip(icy_t *c, char *buf, int n, char *song, size_t sn) {
    if (!c->metaint) return n;
    int out = 0;
    for (int i = 0; i < n;) {
        if (c->left) {                                  // audio run
            int k = n - i < c->left ? n - i : c->left;
            memmove(buf + out, buf + i, (size_t)k);
            out += k; i += k; c->left -= k;
        } else if (!c->meta_len) {                      // length byte, in 16-byte units
            c->meta_len = (unsigned char)buf[i++] * 16;
            c->meta_got = 0;
            if (!c->meta_len) c->left = c->metaint;
        } else {
            int k = n - i < c->meta_len - c->meta_got ? n - i : c->meta_len - c->meta_got;
            memcpy(c->meta + c->meta_got, buf + i, (size_t)k);
            c->meta_got += k; i += k;
            if (c->meta_got == c->meta_len) {
                c->meta[c->meta_len] = 0;
                const char *t = strstr(c->meta, "StreamTitle='");
                if (t) {
                    t += 13;
                    const char *e = strstr(t, "';");
                    snprintf(song, sn, "%.*s", (int)(e ? e - t : (long)strlen(t)), t);
                }
                c->meta_len = 0;
                c->left = c->metaint;
            }
        }
    }
    return out;
}

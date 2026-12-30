// browser/main/url.c
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "url.h"

static void squash_dots(char *path) {            // path starts with '/'
    char *q = strpbrk(path, "?#");
    char tail[URL_MAX] = "";
    if (q) { snprintf(tail, sizeof(tail), "%s", q); *q = 0; }
    char out[URL_MAX] = "";
    size_t len = 0;
    const char *s = path;
    while (*s == '/') {
        const char *e = strchr(s + 1, '/');
        size_t seg = e ? (size_t)(e - s) : strlen(s);
        if (seg == 3 && !memcmp(s, "/..", 3)) {
            while (len && out[--len] != '/') {}
            if (!e) out[len++] = '/';
        } else if (seg == 2 && !memcmp(s, "/.", 2)) {
            if (!e) out[len++] = '/';
        } else {
            memcpy(out + len, s, seg);
            len += seg;
        }
        s += seg;
    }
    if (!len) out[len++] = '/';
    out[len] = 0;
    sprintf(path, "%s%s", out, tail);
}

int url_resolve(const char *base, const char *ref, char *out, size_t n) {
    char r[URL_MAX], full[URL_MAX * 2];
    while (isspace((unsigned char)*ref)) ref++;
    size_t len = 0;
    for (; *ref && len < sizeof(r) - 4; ref++) {
        if (*ref == ' ') { memcpy(r + len, "%20", 3); len += 3; }
        else if ((unsigned char)*ref >= 32) r[len++] = *ref;
    }
    r[len] = 0;
    char *hash = strchr(r, '#');
    if (hash) *hash = 0;

    size_t sl = 0;
    while (isalnum((unsigned char)r[sl]) || r[sl] == '+' || r[sl] == '-' || r[sl] == '.') sl++;
    if (sl && r[sl] == ':') {
        if (strncasecmp(r, "http://", 7) && strncasecmp(r, "https://", 8)) return 0;
        snprintf(full, sizeof(full), "%s", r);
    } else {
        const char *sep = strstr(base, "://");
        if (!sep) return 0;
        const char *host = sep + 3;
        const char *path = host + strcspn(host, "/?#");
        int origin = (int)(path - base);
        int pathlen = (int)strcspn(path, "?#");
        if (r[0] == '/' && r[1] == '/') snprintf(full, sizeof(full), "%.*s:%s", (int)(sep - base), base, r);
        else if (r[0] == '/') snprintf(full, sizeof(full), "%.*s%s", origin, base, r);
        else if (r[0] == '?') snprintf(full, sizeof(full), "%.*s%.*s%s", origin, base, pathlen, path, r);
        else if (!r[0]) snprintf(full, sizeof(full), "%.*s", (int)strcspn(base, "#"), base);
        else {
            int dir = pathlen;
            while (dir && path[dir - 1] != '/') dir--;
            snprintf(full, sizeof(full), "%.*s%.*s%s%s", origin, base, dir, path, dir ? "" : "/", r);
        }
    }
    char *h = strstr(full, "://") + 3;
    char *p = h + strcspn(h, "/?");
    if (strlen(full) + 2 >= n || strlen(full) >= URL_MAX) return 0;
    if (*p == '/') squash_dots(p);
    else { memmove(p + 1, p, strlen(p) + 1); *p = '/'; }
    snprintf(out, n, "%s", full);
    return 1;
}

void url_encode(const char *s, char *out, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    size_t len = 0;
    for (; *s && len + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || strchr("-_.~", c)) out[len++] = c;
        else if (c == ' ') out[len++] = '+';
        else { out[len++] = '%'; out[len++] = hex[c >> 4]; out[len++] = hex[c & 15]; }
    }
    out[len] = 0;
}

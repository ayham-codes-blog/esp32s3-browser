// browser/main/url.h
#pragma once
#include <stddef.h>
#define URL_MAX 768
// Resolves ref against base. Returns 0 for unsupported schemes (mailto:, javascript:, data:).
int url_resolve(const char *base, const char *ref, char *out, size_t n);
void url_encode(const char *s, char *out, size_t n);
// Replaces a DuckDuckGo "/l/?uddg=..." redirect with its target, in place
void url_unwrap(char *url, size_t n);

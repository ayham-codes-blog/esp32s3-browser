// browser/main/download.h - streaming HTTP(S) reader and straight-to-SD downloads
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DL_URL_MAX 2048   // signed googlevideo URLs exceed URL_MAX (768)

typedef struct dl_stream dl_stream_t;

// Follows 301/302/303/307/308. referer may be NULL. Returns NULL with a message in err.
dl_stream_t *dl_open(const char *url, const char *referer, const volatile bool *cancel, char *err, size_t n);
// >0 bytes, 0 = complete, -1 = failed or cancelled. Resumes dropped connections with Range.
// Ask the server for inline song titles; call before the first dl_read. 0 = none.
dl_stream_t *dl_open_icy(const char *url, const volatile bool *cancel, char *err, size_t n);
const char *dl_trace(void);                       // hosts and status codes of the last transfers
int     dl_metaint(const dl_stream_t *s);
int     dl_read(dl_stream_t *s, void *buf, int len);
int64_t dl_length(const dl_stream_t *s);          // -1 if the server did not say
void    dl_close(dl_stream_t *s);
const char *dl_type(const dl_stream_t *s);         // Content-Type of the reply

typedef enum { DL_IDLE, DL_RUNNING, DL_DONE, DL_FAILED, DL_CANCELLED } dl_state_t;
typedef struct { dl_state_t state; uint32_t kb, total_kb; char path[128], error[48]; } dl_status_t;

// Saves to /sdcard/downloads/<sanitized title>.<ext> on its own task. 0 = busy or no memory.
int  download_start(const char *url, const char *title, const char *ext, const char *referer);
// Saves an image under /sdcard/browser/downloads; the type is taken from its first bytes
int  download_image(const char *url, const char *referer);
void download_cancel(void);
void download_status(dl_status_t *out);

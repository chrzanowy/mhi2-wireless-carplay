/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Log of the audio relay daemon: one file with a hard size cap (lines beyond the cap are dropped and counted), a file larger than
   half the cap is started fresh at open. Callers never pass keys; addresses only through alog_mask_ipv4. */
#ifndef AUDIO_ALOG_H
#define AUDIO_ALOG_H
#include <stddef.h>

enum { AL_ERROR = 0, AL_WARN = 1, AL_INFO = 2, AL_DEBUG = 3 };
#define ALOG_CAP_MAX (128u * 1024u)

int  alog_open(const char *path, unsigned cap_bytes, int level);   /* path NULL = stderr; 0 or -1 */
void alog_close(void);
void alog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
unsigned long alog_dropped(void);
/* "a.b.c.d" -> "x.x.x.d" (only the last octet stays); anything else -> "x" */
const char *alog_mask_ipv4(const char *ip, char *out, size_t cap);
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Logging of wlcpd: one file (default /mnt/ota/wlcp/logs/wlcpd.log), hard size cap (default 64 KB, at most 128 KB); at the cap the file
 * becomes <path>.1 (an older .1 is replaced) and a fresh file starts, so at most two files of the cap; free-space floor
 * checked before writing (README storage rules), registered secrets are scrubbed from every line as a second line of defence
 * (the code never passes a secret to the logger in the first place). */
#ifndef WLCP_LOG_H
#define WLCP_LOG_H

#include <stddef.h>
#include <stdint.h>

enum { WL_ERROR = 0, WL_WARN = 1, WL_INFO = 2, WL_DEBUG = 3 };

#define WLCP_LOG_CAP_MAX (128u * 1024u)
#define WLCP_LOG_FLOOR_KB 1024u /* the log directory (eMMC, /mnt/ota) is written only with this much free */

/* 0 on success. cap_bytes is clamped to WLCP_LOG_CAP_MAX. floor_kb 0 = no free-space check. A log larger than half the cap is
 * moved to <path>.1 at open (an older .1 is replaced, the same rotation as at the cap; truncated only when the rename fails) and a
 * fresh file starts, so the previous run survives a reboot; a smaller one is appended to. Refused (-1) when the directory has less than
 * floor_kb free, when free space cannot be read, or when the file cannot be opened. The single directory level is created. */
int wlcp_log_open(const char *path, unsigned cap_bytes, int level, unsigned floor_kb);
void wlcp_log_close(void);
void wlcp_log_set_level(int level);
int wlcp_log_enabled(int level);
/* Register a string that must never appear in the log (ignored when shorter than 4 characters). The table holds
 * WLCP_LOG_SECRETS_MAX entries: a string already present is not added twice; when the ring is full the oldest ordinary entry is
 * recycled (one warning line, never the value). Pinned slots (below) are never recycled. */
void wlcp_log_add_secret(const char *s);
/* Pinned slots: the CURRENT value of each is always scrubbed. Setting a slot replaces its value (the old value moves into the ring
 * as an ordinary entry, so it stays masked while there is room); NULL, "" or a string shorter than 4 characters empties the slot. */
enum { WLCP_SECRET_SSID = 0, WLCP_SECRET_PASS, WLCP_SECRET_PHONE_BT, WLCP_SECRET_PHONE_ID, WLCP_SECRET_PINNED };
void wlcp_log_set_secret(int slot, const char *s);
#define WLCP_LOG_SECRETS_MAX 24 /* WLCP_SECRET_PINNED slots + the ring */
/* test support: number of secrets in use, how many ring entries were recycled since the last clear */
unsigned wlcp_log_secret_count(void);
unsigned wlcp_log_secret_recycled(void);
void wlcp_log_clear_secrets(void);
/* Repeated lines (review A-S8): the same text (after scrubbing, same level) is written at most once per WLCP_LOG_REPEAT_MS; the
 * copies in between are counted and summarised as one line "last message repeated N times: <start of it>" once the period is
 * over (at the next log call, at the next copy, or at close). WLCP_LOG_REPEAT_SLOTS different texts are tracked at a time. The
 * size cap and the floor are unchanged. */
#define WLCP_LOG_REPEAT_MS 1000u
#define WLCP_LOG_REPEAT_SLOTS 8
void wlcp_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Text put in front of every line until it is set again (NULL = none). The daemon sets "session link: " while it works for the
 * iAP2 link inside the AirPlay session, so its lines tell the two transports apart; Bluetooth lines carry no tag. */
void wlcp_log_set_tag(const char *tag);
/* Called at the start of every wlcp_log (not again from inside itself): airplayd writes its threads' queued lines there (tlog.h).
   NULL = none. */
void wlcp_log_set_before(void (*fn)(void));
/* "<prefix> len=N: hh hh ..." (first maxn bytes) */
void wlcp_log_hex(int level, const char *prefix, const uint8_t *p, size_t n, size_t maxn);
unsigned long wlcp_log_dropped(void);
unsigned long wlcp_log_rotations(void);
size_t wlcp_log_size(void);

#endif

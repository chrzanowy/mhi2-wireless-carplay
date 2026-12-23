/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The receiver's side of the IPC with the HMI package `wl` (hmi/DESIGN.md, "IPC with our daemons"):
 *   session file (we write, .new + rename, at most 1024 bytes):
 *       v=1 / id=<1..32 of [A-Za-z0-9._-]> / state=offered|up / name=<phone name> / bt=<phone address>
 *     plus route=b and the phone's modes screen=, audio=, speech=, call=, turns= (modes.h), read by the HMI package's phase 2
 *     rewritten at least every refresh_ms (<= 5000: the HMI drops a file older than 15 s), removed when the session ends
 *   request file (the HMI writes): v=1 / hmi=<HMI start ms> / seq=<n> / req=connect|disconnect / id=<session id>
 *     a new (hmi, seq) pair is a new request; the pair found at start is taken as already seen; requests for another id are
 *     reported as stale and ignored
 *   UDP 127.0.0.1:57343 "WLHMI 1 <seq> <req> <id>": a wake-up only (the caller reads the request file at once)
 *   hint file (the supervisor writes, e.g. /ramdisk/wlcp/hmi-hint): at most 256 bytes of key=value lines; only hotspot=want is
 *     taken (anything else ignored, logged once at debug). Read at every write of the session file and every refresh_ms without
 *     a session. With a session the session file gets the line hotspot=want; without one we write a file that is no session,
 *     "v=1" + "hotspot=want" (hmi/DESIGN.md), refreshed every refresh_ms and removed when the hint goes away and at exit
 * Pure file I/O, no sockets. The phone name and address go only into the session file, never into the log. */
#ifndef AP_HMI_IPC_H
#define AP_HMI_IPC_H
#include <stddef.h>
#include <stdint.h>

#include "wl_clock.h"

enum { HMI_NONE = 0, HMI_OFFERED = 1, HMI_UP = 2 };
enum { HMI_REQ_NONE = 0, HMI_REQ_CONNECT = 1, HMI_REQ_DISCONNECT = 2 };

typedef struct {
    char session_path[200], request_path[200], hint_path[200];
    unsigned refresh_ms;
    int state;
    char id[33], name[64], bt[18], extra[128];
    wl_deadline rewrite;      /* the next refresh of the file: refresh_ms after the last try, written or not */
    int have_seen;
    char seen_hmi[24];
    unsigned long seen_seq;
    int on_disk;              /* a file of ours is at session_path: a session's, or the one without a session (v=1 + hotspot=want) */
    unsigned writes, write_errors, requests, stale;
    /* hint file */
    int hint;                 /* hotspot=want read at the last check */
    int hint_junk_logged;     /* other lines were logged (once, until the hint file goes away) */
    wl_deadline idle_step;    /* without a session: the next look at the hint, or try to remove a file that could not be
                                 removed (unarmed = at once) */
    unsigned hint_ignored;    /* lines ignored */
} hmi_ipc;

/* Paths "" = that part off. Creates the session file's directory (one level, and its parent) when missing; removes a session
   file left by an earlier run; remembers the request present now as seen. */
void hmi_init(hmi_ipc *h, const char *session_path, const char *request_path, unsigned refresh_ms);
/* A new session id (unique for this process run). */
void hmi_new_id(hmi_ipc *h, uint64_t now_ms);
/* Writes the file at once when anything changed; name/bt may be NULL (kept). extra: the modes text (may be NULL). 0 or -1. */
int hmi_publish(hmi_ipc *h, int state, const char *name, const char *bt, const char *extra, uint64_t now_ms);
/* Removes the session file (state none); hmi_tick tries again when that failed. With a hint the file without a session follows at the next hmi_tick. */
void hmi_clear(hmi_ipc *h);
/* The supervisor's hint file ("" or NULL = off); read at the next hmi_tick / hmi_publish. */
void hmi_set_hint_path(hmi_ipc *h, const char *path);
/* At exit: removes the session file or the file without a session, whichever is ours. */
void hmi_close(hmi_ipc *h);
/* Heartbeat: rewrites the file when refresh_ms passed; without a session reads the hint file every refresh_ms and writes or
   removes the file without a session. A write or removal that failed is tried again every refresh_ms, without a log line. */
void hmi_tick(hmi_ipc *h, uint64_t now_ms);
/* ms until hmi_tick has work (-1 none). */
int hmi_timeout_ms(const hmi_ipc *h, uint64_t now_ms);
/* Reads the request file: HMI_REQ_* for a new request for the current id, HMI_REQ_NONE otherwise. */
int hmi_poll_request(hmi_ipc *h);
/* "AA:BB:CC:DD:EE:FF" from 12 hex digits with optional ':'/'-' separators; -1 when it is not an address. */
int hmi_normalize_bt(const char *in, char out[18]);
#endif

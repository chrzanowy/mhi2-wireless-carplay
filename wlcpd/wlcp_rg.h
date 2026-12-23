/* SPDX-License-Identifier: GPL-3.0-or-later
 * CarPlay route guidance of the session link (the iAP2 link inside the AirPlay session) for the AID cluster: the phone's
 * RouteGuidanceUpdate (0x5201), RouteGuidanceManeuverUpdate (0x5202) and LaneGuidanceInformation (0x5204) go, as they came,
 * into an RGI1 snapshot, published as an RGM1 mailbox (kind 1) at rg_mailbox_path (default /ramdisk/pmcp-wl-rg/latest.bin,
 * empty = off). Same format and the same semantics as the wired CarPlay path (the iAP2 driver's RGI1 window, read by
 * rgi-observer) and the Android Auto hook (pmcp_rg.c of mhi2-aid-carplay, same owner): the rg bridge (MailboxReader + LiveModel)
 * reads all three. Only the component list (parameter 0) is changed: our route_guidance_component_id becomes
 * rg_mailbox_component (default 16, the wired value; 0 = as the phone sent it).
 *
 *   RGM1 (32 B): "RGM1", version 1, total size, serial (+1 on every write), kind 1, detail 0, nonce (lo, hi; new per mailbox
 *                session)
 *   RGI1 (64 B): "RGI1", 1, 33088, flags 0, session, sequence, count = min(sequence, 16), 0, 0, active 1, lifetime s / ns, 0..
 *   then the last `count` events, compacted: seq, id (u16), len (u16), session, 0, the iAP2 parameters (big endian TLVs)
 *
 * Life cycle, all driven from outside (no thread, no clock of its own, `now` = monotonic ms):
 *   wlcp_rg_begin   0x5200 went out on the session link: directory made if missing (one level, never removed), a fresh
 *                   mailbox session (new nonce, session id, lifetime), an empty baseline written at once
 *   wlcp_rg_message one 0x5201/0x5202/0x5204: checked (TLV shape, at most WLCP_RG_EV_MAX bytes, our component), into the ring;
 *                   written at the next poll (or at once when the ring would otherwise drop an unwritten event)
 *   wlcp_rg_poll    pending events, the heartbeat (same image, serial + 1) every WLCP_RG_HEARTBEAT_MS while active, and the
 *                   removal of latest.bin WLCP_RG_END_LINGER_MS after the end; ms until it wants the next call, -1 = idle
 *   wlcp_rg_end     the session link closed: one route event with state 0 written once, then (after the linger) latest.bin
 *                   removed. Only latest.bin (and our own latest.bin.tmp): the directory and every other file in it (the
 *                   consumer's adapter-status.txt) are never touched.
 * Writes are atomic: <path>.tmp, then rename.
 *
 * Diagnostic sample (default off): while the flag file rg_sample_flag (default /mnt/persist/wlcp/RG_SAMPLE_ON) exists at
 * wlcp_rg_begin, every 0x5201/0x5202/0x5204 is also appended to rg_sample_path (default /ramdisk/wlcp/rg-sample.txt) as one line
 * of decoded field values plus the parameter bytes in hex (private test vectors for the rg bridge). Route guidance messages
 * carry no phone identifier. The file stops growing at rg_sample_cap_kb (default 256 KB). Nothing of a value ever goes to
 * the log (wlcp_log.h): it gets counts, states and errno only. */
#ifndef WLCP_RG_H
#define WLCP_RG_H

#include <stddef.h>
#include <stdint.h>

#include "wl_clock.h"
#include "wlcp_conf.h"

#define WLCP_RG_SNAP 33088u         /* RGI1 image size (field at +8), = 64 + 16 x 2064 */
#define WLCP_RG_SLOTS 16u
#define WLCP_RG_EV_MAX 2048u        /* largest event the rg bridge takes (LiveModel: length <= 2048, stride 2064) */
#define WLCP_RG_HEARTBEAT_MS 500u   /* the bridge wants a new serial within 1.5 s */
#define WLCP_RG_END_LINGER_MS 1000u /* the state-0 image stays this long before latest.bin is removed */

typedef struct {
    uint32_t seq;
    uint16_t id, len;
    uint8_t d[WLCP_RG_EV_MAX];
} wlcp_rg_ev;

typedef struct {
    /* configuration (copied at init) */
    char path[200], tmp[210], sample_flag[200], sample_path[200];
    unsigned sample_cap;
    uint16_t comp_in, comp_out; /* the component we declared; what the mailbox shows (0 = unchanged) */
    /* state */
    int active;                 /* begun, not ended */
    wl_deadline linger;         /* ended: latest.bin is removed then */
    int dirty;                  /* events not yet written */
    uint32_t unwritten;         /* events since the last write */
    wl_deadline beat;           /* the next heartbeat write: WLCP_RG_HEARTBEAT_MS after the last write */
    uint64_t begin_at;
    uint32_t seq, session, serial, life_s, life_ns, n_begin;
    uint64_t nonce;
    int route_state;            /* last 0x5201 state seen in this mailbox session, -1 none */
    wlcp_rg_ev ring[WLCP_RG_SLOTS];
    uint8_t img[32u + WLCP_RG_SNAP];
    size_t img_len;
    int sample_on, sample_full;
    /* counters (per mailbox session, logged at the end) */
    unsigned long n_msg[3], n_bad, n_big, n_foreign, n_writes, n_werr, n_sample, n_sample_err;
    int wfail;                  /* the last write failed: the next try waits one heartbeat (no busy loop on a full ramdisk) */
} wlcp_rg;

/* Copies the configuration; touches no file. Mailbox off when rg_mailbox_path is empty. */
void wlcp_rg_init(wlcp_rg *g, const wlcp_conf *c);
int wlcp_rg_enabled(const wlcp_rg *g);
/* Daemon start: a latest.bin of an earlier run must not look live (only that file and our .tmp are removed). */
void wlcp_rg_startup_clean(const wlcp_rg *g);
/* 0 = mailbox session started (or already running), -1 = off or the directory/baseline could not be written (logged; it tries
 * again at every poll while active). */
int wlcp_rg_begin(wlcp_rg *g, uint64_t now);
void wlcp_rg_message(wlcp_rg *g, uint16_t id, const uint8_t *params, size_t len, uint64_t now);
int wlcp_rg_poll(wlcp_rg *g, uint64_t now);
void wlcp_rg_end(wlcp_rg *g, uint64_t now);
/* Daemon exit: ends an active session and removes latest.bin at once. */
void wlcp_rg_shutdown(wlcp_rg *g, uint64_t now);

/* test support: builds the current image (RGM1 + RGI1) into g->img without writing; returns its size */
size_t wlcp_rg_build(wlcp_rg *g);

#endif

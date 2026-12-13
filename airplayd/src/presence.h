/* SPDX-License-Identifier: GPL-3.0-or-later */
/* "The cable wins" (review A-K1) and the hotspot address: what the main loop checks every PRESENCE_CHECK_MS before it keeps,
 * opens or closes the phone-facing listeners (IPC.md "Receiver state").
 *   wired iPhone   the same detection as wlcpd's start_block_wired (wlcpd/wlcp_wifi_rt.c wlcp_wired_present): the device node
 *                  (wired_ipod_dev), an "ipod-*" entry in wired_fs_dir, or a regular file in wired_pps_dir that holds
 *                  "vendor_id::0x05ac"; an empty path turns that check off
 *   address        the first IPv4 address of listen_if that is up (getifaddrs) */
#ifndef AP_PRESENCE_H
#define AP_PRESENCE_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"

#define PRESENCE_CHECK_MS 500
enum { PRESENCE_NONE = 0, PRESENCE_DEV = 1, PRESENCE_FS = 2, PRESENCE_PPS = 3 };

/* The checks of the wired files run in their own thread (car 2026-11-22: a factory resource manager path blocked
 * the main loop for about 20 s after the yield and the guard killed airplayd for a missing heartbeat). The main loop only reads
 * the last result. presence_start: 0 = the thread runs, -1 = no thread (the caller checks synchronously as before).
 * presence_get: the kind of the last result (PRESENCE_NONE..PRESENCE_PPS) and its age; PRESENCE_WAIT while the first result
 * is not there yet and the thread runs for less than PRESENCE_STALE_MS; PRESENCE_STALE when the last result (or the first one)
 * is older than PRESENCE_STALE_MS: the caller keeps its state. */
#define PRESENCE_STALE_MS 3000
enum { PRESENCE_WAIT = -2, PRESENCE_STALE = -1 };
int presence_start(const ap_conf *c);
int presence_get(uint64_t now_ns, uint64_t *age_ns);
/* phone-gone file (wlcpd): presence_gone_mac copies the mac= value (lower case, "" when absent or malformed) into out[24];
 * presence_gone_match: 1 when the session must end: no MAC on either side, or both name the same station (case-insensitive) */
void presence_gone_mac(const char *file, char out[24]);
int presence_gone_match(const char *gone_mac, const char *session_mac);
/* PRESENCE_NONE or the kind of the first hit */
int presence_wired(const ap_conf *c);
const char *presence_kind(int kind);
/* 0 and the address as text, -1 when the interface has no IPv4 address that is up */
int presence_if_addr(const char *ifname, char out[40]);
/* state file (IPC.md): v=1, state=, pid=, addr= (listening only), port=; .new + rename. "" path = nothing. 0 ok */
int presence_write_state(const char *path, const char *state, const char *addr, unsigned port);
#endif

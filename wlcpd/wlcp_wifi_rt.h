/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runtime Wi-Fi credentials (wifi_source=uaputl): the head unit's hotspot is configured by the factory software, and the tool
 * uaputl prints single settings as "Label = value" lines. This module runs four of those single-setting commands (sys_cfg_ssid,
 * sys_cfg_wpa_passphrase, sys_cfg_channel, sys_cfg_protocol) with fork + execv (no shell, a pipe, an overall time limit per request, 4 KB output
 * cap) and builds the 0x5703 content from them. It never runs "uaputl sys_config" without an argument and never touches
 * /tmp/uaputl.cfg (both contain the password). SSID and passphrase are registered with the log scrubber as soon as they are read,
 * are never logged, and the buffers that held them are wiped. wlcpd is single-threaded: the call blocks for at most one overall time limit. */
#ifndef WLCP_WIFI_RT_H
#define WLCP_WIFI_RT_H

#include <stddef.h>
#include <sys/types.h>

#include "iap2_ident.h"
#include "wlcp_conf.h"

/* Time bounds: uaputl_timeout_ms is the OVERALL limit of one request (one call of the four functions below, which run up to four
 * uaputl commands; the clock starts with the first command, later ones get what is left). A child that outlives its limit gets
 * SIGKILL and is waited for at most 500 ms; if it still does not go it is abandoned (one log line) and collected with WNOHANG
 * at the start of a later call. */
/* test support: replace kill() (NULL = the real one); number of abandoned children still not collected */
void wlcp_wifi_rt_set_kill_fn(int (*fn)(pid_t, int));
unsigned wlcp_wifi_rt_reap_abandoned(void);
/* Abandoned children ever (since start) and those whose pid could not be kept in the table (never expected: no new uaputl
 * runs while one is abandoned; counted and logged if it happens). */
unsigned wlcp_wifi_rt_abandoned_total(void);
unsigned wlcp_wifi_rt_abandoned_untracked(void);

/* A wedged uAP driver must not stall the single-threaded daemon round after round:
 *  - busy: while an abandoned child is still alive, no new uaputl is started; the call fails at once with why "...: busy"
 *    (logged once when it starts and once when it ends);
 *  - per-round budget: wlcpd_run calls wlcp_wifi_rt_round_begin() at the top of every loop round. From then on all uaputl
 *    runs of one round share ONE uaputl_timeout_ms (the first run of the round starts the clock), so a round spends at most
 *    uaputl_timeout_ms + the 500 ms reap in uaputl, however many requests it makes; a request with nothing left fails at once
 *    with why "...: deferred" and wlcp_wifi_rt_deferred() = 1 (nothing ran: not an error of the tool, try next round);
 *  - background polls (phone-gone, channel and join watches) first take the round's single background slot with
 *    wlcp_wifi_rt_bg_claim(): at most one of them runs uaputl per round. 0 = the slot is taken, poll next round.
 * Without round_begin (unit tests calling the functions directly) there is no round budget and no slot limit.
 * round_end() switches the round mode off again (end of wlcpd_run). */
void wlcp_wifi_rt_round_begin(void);
void wlcp_wifi_rt_round_end(void);
int wlcp_wifi_rt_bg_claim(void);
int wlcp_wifi_rt_deferred(void);
int wlcp_wifi_rt_busy(void); /* 1 while an abandoned child is alive (collects first) */

/* the head unit's hotspot interface */
#define WLCP_HOTSPOT_IF "uap0"

/* 0 on success (out filled; the BSSID comes from the static config), -1 with a short reason in why (never a secret value). */
int wlcp_wifi_rt_read(const wlcp_conf *c, iap2_wifi_cfg *out, char *why, size_t whycap);
/* Only the live channel (uaputl sys_cfg_channel): 0 with *chan = 1..196, -1 with a reason. */
int wlcp_wifi_rt_channel(const wlcp_conf *c, unsigned *chan, char *why, size_t whycap);
/* Only the number of stations on the hotspot (uaputl sta_list, the line "Number of STA = N"): 0 with *n, -1 with a reason. Nothing
 * else of that output (the stations' MAC addresses, signal levels) is kept, returned or logged; the buffer is wiped. */
int wlcp_wifi_rt_stations(const wlcp_conf *c, unsigned *n, char *why, size_t whycap);
/* Same, plus the stations' MAC addresses (the "MAC Address: xx:xx:xx:xx:xx:xx" lines, at most cap of them in macs, *nmac set) for
 * the hotspot binding of the pairing window (wlcp_phase.c join watch). The addresses stay in the caller's memory: they are never
 * logged; the output buffer is wiped. *nmac < *n when a block had no readable address or cap was reached. */
#define WLCP_STA_MAX 16
int wlcp_wifi_rt_station_macs(const wlcp_conf *c, unsigned *n, uint8_t (*macs)[6], unsigned cap, unsigned *nmac, char *why,
                              size_t whycap);
/* 1 when the interface has an IPv4 address, 0 when it has none (or does not exist), -1 when the list cannot be read. The address
 * itself is never returned. */
int wlcp_if_has_ipv4(const char *ifname);
/* Same, with the first IPv4 address of the interface as dotted text in buf (start_ip = auto). The caller never logs it. */
int wlcp_if_ipv4(const char *ifname, char *buf, size_t cap);
/* Only the SSID (uaputl sys_cfg_ssid), registered with the log scrubber: 0 or -1 with a reason. ssid needs 33 bytes. */
int wlcp_wifi_rt_ssid(const wlcp_conf *c, char *ssid, size_t cap, char *why, size_t whycap);
/* Hex public key from a file (start_public_key_file): blanks and line ends removed, then exactly 64 hex digits. 0 with the key
 * in out (registered with the log scrubber), -1 with a reason (never the content). */
#define WLCP_PK_HEX_LEN 64
int wlcp_read_hex_key(const char *path, char *out, size_t cap, char *why, size_t whycap);
/* Wired iPhone presence (start_block_wired = auto), as observed in a working head-unit implementation: the device node (wired_ipod_dev), an "ipod-*" entry in wired_fs_dir, or a PPS object in wired_pps_dir containing
 * "vendor_id::0x05ac". Returns which one was found first (no names or contents are returned or logged). */
enum { WLCP_WIRED_NONE = 0, WLCP_WIRED_DEV, WLCP_WIRED_FS, WLCP_WIRED_PPS };
int wlcp_wired_present(const wlcp_conf *c);
const char *wlcp_wired_kind(int kind);

#endif

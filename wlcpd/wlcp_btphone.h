/* SPDX-License-Identifier: GPL-3.0-or-later
 * The bt-phone identity file (bt_phone_path, default /ramdisk/wlcp/bt-phone): tells airplayd which phone is on the Bluetooth iAP2
 * link. ONE line, written atomically (<path>.tmp, mode 0600, rename):
 *
 *   v=1 bt=<AA:BB:CC:DD:EE:FF> id=<id> ts_ms=<CLOCK_MONOTONIC ms>[ wifi_ts_ms=<ms>][ mac=<aa:bb:cc:dd:ee:ff>]\n
 *
 * bt: the phone's Bluetooth address (parameter 0 of DeviceTransportIdentifierNotification 0x4E0E), upper-case colon form, or "-"
 * while unknown or unparseable. id: parameter 1 (USB identifier) reduced to [0-9A-Za-z._:-], at most 64 characters, or "-".
 * ts_ms: unsigned decimal. The file appears at iAP2 authentication success, is rewritten when 0x4E0E arrives and refreshed every
 * 5 s while the Bluetooth link stays up; it is removed at wlcpd start and at a clean exit, and left as it is when the link closes
 * (the reader judges the age of ts_ms).
 * wifi_ts_ms: the time of the first Wi-Fi reply (0x5703) on this link, fixed for the link; airplayd's pairing window runs
 * pair_window_s from it (once per Bluetooth handover; the refreshed ts_ms does not extend it). Absent before the reply.
 * mac: the hotspot MAC of the phone, added when exactly one new station appeared on the hotspot after the reply (join watch,
 * uaputl sta_list); airplayd then accepts pair-setup only from that MAC (ARP). Never logged. */
#ifndef WLCP_BTPHONE_H
#define WLCP_BTPHONE_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_msg.h"

#define WLCP_BTPHONE_REFRESH_MS 5000
#define WLCP_BTPHONE_ID_MAX 64
#define WLCP_BTPHONE_BT_LEN 17 /* AA:BB:CC:DD:EE:FF */

/* Phone Bluetooth address from a 0x4E0E parameter: 6 raw bytes, or text with ':' or '-' separators or 12 plain hex digits (a
 * trailing NUL is tolerated). out gets the upper-case colon form (18 bytes). 0, or -1 when it is not an address. */
int wlcp_btphone_parse_bt(const iap2_param *p, char out[WLCP_BTPHONE_BT_LEN + 1]);
/* USB identifier text of a parameter reduced to the allowed characters (others dropped), at most 64; "-" when nothing is left.
 * out needs WLCP_BTPHONE_ID_MAX + 1 bytes. */
void wlcp_btphone_clean_id(const iap2_param *p, char out[WLCP_BTPHONE_ID_MAX + 1]);
/* "AA:BB:..:..:..:FF": the form used in logs. out needs 18 bytes; a text that is not an address gives "-". */
void wlcp_btphone_mask(const char *bt, char out[WLCP_BTPHONE_BT_LEN + 1]);
/* Write the file atomically. bt / id NULL or empty = "-"; wifi_ts_ms / mac NULL = absent. 0, or -1 (nothing left behind). */
int wlcp_btphone_write(const char *path, const char *bt, const char *id, uint64_t ts_ms, const uint64_t *wifi_ts_ms,
                       const uint8_t *mac);
void wlcp_btphone_remove(const char *path); /* the file and a left-over .tmp; no error when absent */

#endif

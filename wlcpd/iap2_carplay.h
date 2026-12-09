/* SPDX-License-Identifier: GPL-3.0-or-later
 * CarPlay related control messages of iAP2 as the two open receiver stacks use them (LIVI crates/iap2-csm/src/messages/
 * car_play.rs and device_notifications.rs, xcertplay iap2/message/Iap2Messages.kt): CarPlayAvailability (0x4300, phone to
 * accessory), CarPlayStartSession (0x4301, accessory to phone), WirelessCarPlayUpdate (0x4E0D), DeviceTransportIdentifier
 * Notification (0x4E0E) and the five subscription requests an accessory sends after authentication. Layouts are protocol facts
 * re-implemented here; no code was taken from either project. */
#ifndef IAP2_CARPLAY_H
#define IAP2_CARPLAY_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_msg.h"

#define IAP2_ID_CARPLAY_AVAILABILITY 0x4300
#define IAP2_ID_CARPLAY_START_SESSION 0x4301
#define IAP2_ID_WIRELESS_CARPLAY_UPDATE 0x4E0D
#define IAP2_ID_DEVICE_TRANSPORT_ID 0x4E0E

/* 0x4300: group 0 = wired attributes, group 1 = wireless attributes (xcertplay also knows group 2 = theme assets); inside a
 * group: param 0 = availability (u8, 0 or 1), param 1 = transport identifier string (USB id for wired, the phone's Bluetooth
 * address text for wireless). */
typedef struct {
    int has_wired, wired_avail; /* wired_avail: -1 when the parameter is absent */
    int has_wireless, wireless_avail;
    int has_theme, theme_avail;
    char wireless_bt_id[24]; /* an identifier: never log it */
    int has_wireless_bt_id;
} iap2_carplay_avail;
int iap2_carplay_avail_parse(const iap2_msg_view *m, iap2_carplay_avail *out); /* 0 or -1 */

/* 0x4301 */
#define IAP2_START_MAX_IP 4
typedef struct {
    /* group 1, wireless attributes (all optional on the wire in LIVI; xcertplay always sends them) */
    int has_wireless;
    char ssid[33], passphrase[65]; /* 8..63 characters, or the 64 hex digits of a raw PSK */
    uint8_t channel;
    char ip[IAP2_START_MAX_IP][48]; /* one parameter 3 per address (xcertplay); LIVI packs a list into one parameter: with one
                                       address the two are identical */
    unsigned n_ip;
    int has_security;
    uint8_t security; /* parameter 4: 3 = WPA3 transition, 4 = WPA3 only (LIVI); xcertplay sends the 0x5703 value, also 2 */
    /* message level */
    uint32_t port;            /* parameter 2, u32 */
    char device_id[64];       /* parameter 3, string (LIVI: the accessory id, the Wi-Fi access point MAC text) */
    char public_key[130];     /* parameter 4, string. xcertplay: the Ed25519 public key as hex; LIVI: its pairing id string;
                                 observed in a working head-unit implementation: the
                                 receiver's public key as hex, read from a file. Empty = parameter left out */
    char source_version[32];  /* parameter 5, string */
    char sdk_version[32];     /* parameter 6, optional */
    char asset_id[64];        /* parameter 7 group {0 id string, 1 version u32}, optional */
    uint32_t asset_version;
    int has_mutual;           /* parameter 8, u8, optional */
    uint8_t mutual;
} iap2_carplay_start;
int iap2_carplay_start_build(const iap2_carplay_start *s, uint8_t *out, size_t cap);
int iap2_carplay_start_parse(const uint8_t *msg, size_t len, iap2_carplay_start *out); /* phone-side test helper */

/* 0x4E0D: parameter 0 = u8, 0 unavailable, 1 available. 0 on success. */
int iap2_wireless_update_parse(const iap2_msg_view *m, int *available);
/* 0x4E0E: parameter 0 = Bluetooth identifier (string), parameter 1 = USB identifier (string); both optional. */
typedef struct {
    int has_bt, has_usb;
} iap2_transport_id_info;
int iap2_transport_id_parse(const iap2_msg_view *m, iap2_transport_id_info *out);

/* The five subscription requests both references send after AA05 (0x5000, 0x5200, 0xAE00, 0x4157, 0x4154). Parameter sets are
 * the ones the two projects share; where they differ (now playing playback group, route guidance, call state) the smaller set is
 * used. Builds message number idx (0..IAP2_SUBS_COUNT-1) into out; returns its length or -1. */
#define IAP2_SUBS_COUNT 5
/* RouteGuidanceManeuverUpdate: not answered to a request of its own; in the receive list of a working implementation */
#define IAP2_ID_ROUTE_MANEUVER_UPDATE 0x5202
int iap2_subscription_build(unsigned idx, uint8_t *out, size_t cap);
/* StartRouteGuidanceUpdates (0x5200) for a declared RouteGuidanceDisplayComponent: parameter 0 = its id (u16), then the flags
 * 1 (source name), 2 (source supports route guidance), 3 (supports exit info). LIVI (bringup.rs) sends 0..4 with id 0; the
 * sailplay phone emulation (navigation.py) needs parameter 0 and accepts empty 1..3. Length or -1. */
int iap2_route_guidance_start_build(uint16_t component_id, uint8_t *out, size_t cap);
#define IAP2_ID_START_ROUTE_GUIDANCE 0x5200
#define IAP2_ID_ROUTE_GUIDANCE_UPDATE 0x5201
#define IAP2_ID_STOP_ROUTE_GUIDANCE 0x5203
#define IAP2_ID_LANE_GUIDANCE 0x5204
/* message ids the accessory sends for them, and the matching stop ids; the phone sends back 0x5001, 0x5201, 0xAE01, 0x4158,
 * 0x4155 */
extern const uint16_t iap2_subs_sent_ids[10];
extern const uint16_t iap2_subs_recv_ids[5];

#endif

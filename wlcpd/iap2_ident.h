/* SPDX-License-Identifier: GPL-3.0-or-later
 * Builders and parsers for IdentificationInformation (0x1D01) and the Wi-Fi configuration reply (0x5703).
 * Every value comes from the caller's struct: nothing identifying is compiled in.
 *
 * Parameter ids are the unit's driver table ident_info_funcs (ipod-drvr-iap2.so 0xa9af0) and its real USB log. */
#ifndef IAP2_IDENT_H
#define IAP2_IDENT_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_msg.h"

/* top level parameter ids of IdentificationInformation (verified: driver table + log) */
enum {
    IAP2_IDP_NAME = 0,
    IAP2_IDP_MODEL = 1,
    IAP2_IDP_MANUFACTURER = 2,
    IAP2_IDP_SERIAL = 3,
    IAP2_IDP_FIRMWARE = 4,
    IAP2_IDP_HARDWARE = 5,
    IAP2_IDP_MSGS_SENT = 6,
    IAP2_IDP_MSGS_RECV = 7,
    IAP2_IDP_POWER_SOURCE = 8,
    IAP2_IDP_MAX_CURRENT = 9,
    IAP2_IDP_EA_PROTOCOL = 10, /* SupportedExternalAccessoryProtocol group (LIVI, xcertplay: id u8, name, match action u8) */
    IAP2_IDP_CUR_LANG = 12,
    IAP2_IDP_SUP_LANG = 13,
    IAP2_IDP_BT_COMPONENT = 17,   /* BluetoothTransportComponent */
    IAP2_IDP_WIFI_COMPONENT = 24, /* WiFiTransportComponent (Apple: wireless CarPlay transport component) */
    IAP2_IDP_RG_COMPONENT = 30    /* RouteGuidanceDisplayComponent (LIVI iap2-csm identification.rs, research report 2026-11-22) */
};
/* sub-parameter ids of the RouteGuidanceDisplayComponent group (LIVI identification.rs): 0 id (u16), 1 name (string), 2..8 the
 * optional u16 limits in this order: current road name length, destination name length, after-maneuver road name length,
 * maneuver description length, maneuver storage capacity, lane guidance description length, lane guidance storage capacity */
enum { IAP2_RG_ID = 0, IAP2_RG_NAME = 1, IAP2_RG_LIMIT_FIRST = 2, IAP2_RG_NLIMITS = 7 };
/* sub-parameter ids of a transport component (verified: driver ident_info_tspbt / tspwifi) */
enum { IAP2_TC_ID = 0, IAP2_TC_NAME = 1, IAP2_TC_IAP2 = 2, IAP2_TC_BT_MAC = 3, IAP2_TC_CARPLAY = 4 };

/* Wi-Fi config reply parameter ids (verified: driver wifi_acc_config_info 0x21b80: 1 SSID, 2 Passphrase, 3 SecurityType u8,
 * 4 Channel u8; id 0 is a BSSID slot the driver never sends) */
enum { IAP2_WP_BSSID = 0, IAP2_WP_SSID = 1, IAP2_WP_PASSPHRASE = 2, IAP2_WP_SECURITY = 3, IAP2_WP_CHANNEL = 4 };
/* SecurityType in 0x5703. LIVI (wifi.rs AccessoryWiFiSecurityType) and xcertplay (Iap2WirelessSecurity) agree: None 0, WEP 1,
 * WPA/WPA2 (WPA2 or WPA3 transition) 2; xcertplay adds 3 = WPA3 transition, 4 = WPA3 only. The unit's own driver maps differently
 * (None 0, WEP 1, WPA 2, WPA2 3): that numbering stays available as IAP2_SEC_DRIVER_WPA2 / `wifi_security = wpa2_driver`. */
enum { IAP2_SEC_NONE = 0, IAP2_SEC_WEP = 1, IAP2_SEC_WPA = 2, IAP2_SEC_WPA2 = 2, IAP2_SEC_WPA3_TRANSITION = 3, IAP2_SEC_WPA3 = 4,
       IAP2_SEC_DRIVER_WPA2 = 3 };

/* sub-parameters of the EA protocol group */
enum { IAP2_EA_ID = 0, IAP2_EA_NAME = 1, IAP2_EA_MATCH = 2 };

#define IAP2_STR_MAX 64
#define IAP2_ID_LIST_MAX 64
#define IAP2_LANG_MAX 4

typedef struct {
    int present;
    uint16_t id;
    char name[33]; /* up to 32 characters: an SSID fits */
    int iap2;       /* TransportSupportsiAP2Connection (flag) */
    int carplay;    /* TransportSupportsCarPlay (flag); sub id: see carplay_sub_id */
    int has_mac;
    uint8_t mac[6]; /* BT component only */
    uint8_t carplay_sub_id; /* 0 = IAP2_TC_CARPLAY (4, what the unit's driver uses; the public description may differ) */
    /* LIVI and xcertplay both repeat sub-parameters 3..5 in these components (verified in both sources, see
     * docs/PROTOCOL-CROSSCHECK.md): Bluetooth component: 4 = the name again (string), 5 = the iAP2 flag again; wireless CarPlay
     * component: 3 = the id again (u16), 5 = the iAP2 flag again. 0 = off (the unit's own driver does not send them). */
    int dup_params;
    char theme[IAP2_STR_MAX]; /* wireless component only: sub-parameter 6, theme asset identifier (LIVI only), empty = off */
} iap2_transport_comp;

typedef struct {
    int present;
    uint16_t id;
    char name[IAP2_STR_MAX];
    uint16_t limit[IAP2_RG_NLIMITS]; /* sub-parameters 2..8; 0 = left out */
} iap2_rg_comp;

typedef struct {
    char name[IAP2_STR_MAX], model[IAP2_STR_MAX], manufacturer[IAP2_STR_MAX], serial[IAP2_STR_MAX];
    char firmware[IAP2_STR_MAX], hardware[IAP2_STR_MAX];
    uint16_t sent[IAP2_ID_LIST_MAX];
    unsigned n_sent;
    uint16_t recv[IAP2_ID_LIST_MAX];
    unsigned n_recv;
    int has_power;
    uint8_t power_source;
    int has_current;
    uint16_t max_current;
    char cur_lang[8];
    char sup_lang[IAP2_LANG_MAX][8];
    unsigned n_sup_lang;
    char ea_name[IAP2_STR_MAX]; /* non-empty: send a SupportedExternalAccessoryProtocol group (param 10), off by default */
    uint8_t ea_match;           /* its match action: LIVI 4 (no action, no communication), xcertplay 0 */
    iap2_transport_comp bt;   /* Bluetooth transport component (param 17) */
    iap2_transport_comp wifi; /* wireless CarPlay / Wi-Fi transport component (param 24) */
    iap2_rg_comp rg;          /* RouteGuidanceDisplayComponent (param 30), off unless present */
} iap2_ident;

/* Build the whole control message (header included). Returns its length or -1 (overflow, empty mandatory string). */
int iap2_ident_build(const iap2_ident *id, uint8_t *out, size_t cap);
/* Parse a 0x1D01 message back into a struct (the phone-side test helper; also usable for logging). 0 or -1. */
int iap2_ident_parse(const uint8_t *msg, size_t len, iap2_ident *out);

typedef struct {
    char ssid[33];
    char passphrase[65];
    uint8_t security;
    uint8_t channel;
    int has_bssid; /* optional parameter 0, 6 bytes (xcertplay Iap2WirelessMessages.accessoryWiFiConfiguration only) */
    uint8_t bssid[6];
} iap2_wifi_cfg;

/* True when m is RequestAccessoryWiFiConfigurationInformation (0x5702). */
int iap2_wifi_is_request(const iap2_msg_view *m);
/* Build AccessoryWiFiConfigurationInformation (0x5703). -1 on empty ssid/overflow. */
int iap2_wifi_build_reply(const iap2_wifi_cfg *c, uint8_t *out, size_t cap);
int iap2_wifi_parse_reply(const uint8_t *msg, size_t len, iap2_wifi_cfg *out);

#endif

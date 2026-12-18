/* SPDX-License-Identifier: GPL-3.0-or-later
 * Configuration of wlcpd: a small key=value file. Nothing identifying is compiled in; every name, identifier, address and
 * credential comes from the file. Values of strings are never written to the log (only "set"/"missing" and numbers).
 * See wlcpd.conf.example for every key. */
#ifndef WLCP_CONF_H
#define WLCP_CONF_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_carplay.h"
#include "iap2_ident.h"
#include "iap2_link.h"

#define WLCP_DEFAULT_CONF "/mnt/app/wlcp/wlcpd.conf"
#define WLCP_DEFAULT_LOG "/mnt/ota/wlcp/logs/wlcpd.log"
#define WLCP_DEFAULT_PID "/ramdisk/wlcp/wlcpd.pid"
#define WLCP_DEFAULT_GATE "/ramdisk/wlcp/receiver-ready"
/* the guard's RAM marker "the radio's Wi-Fi client is switched off while WL runs" (unit/wlcp-guard.sh, client Wi-Fi); NOT the
   default of wifi_chan_uptime_skip_file (default empty = off): the marker does not prove the client is off at boot */
#define WLCP_DEFAULT_CLIENT_OFF "/ramdisk/wlcp/client-paused"
#define WLCP_DEFAULT_BT_PHONE "/ramdisk/wlcp/bt-phone"
#define WLCP_DEFAULT_PHONE_GONE "/ramdisk/wlcp/phone-gone"
#define WLCP_DEFAULT_SESSION_STATE "/ramdisk/wlcp/session-iap2"
#define WLCP_DEFAULT_AP_SESSION "/ramdisk/wlcp/hmi/session"
#define WLCP_DEFAULT_HEARTBEAT "/ramdisk/wlcp/wlcpd.hb"
#define WLCP_DEFAULT_APP_PERSIST "/mnt/persist/wlcp"
#define WLCP_DEFAULT_APP_RAM "/ramdisk/wlcp"
#define WLCP_DEFAULT_RG_MAILBOX "/ramdisk/pmcp-wl-rg/latest.bin"
#define WLCP_DEFAULT_RG_SAMPLE_FLAG "/mnt/persist/wlcp/RG_SAMPLE_ON"
#define WLCP_DEFAULT_RG_SAMPLE "/ramdisk/wlcp/rg-sample.txt"
#define WLCP_DEFAULT_APP_CTL_PORT 57344
#define WLCP_MAX_START_PARAMS 8

typedef enum { WLCP_LINK_AUTO = 0, WLCP_LINK_PHONE_FIRST, WLCP_LINK_ACCESSORY_FIRST } wlcp_link_start;
typedef enum { WLCP_PT_NONE = 0, WLCP_PT_U8, WLCP_PT_U16, WLCP_PT_U32, WLCP_PT_STR, WLCP_PT_HEX } wlcp_ptype;

typedef struct {
    uint16_t id;
    wlcp_ptype type;
    uint32_t num;
    uint8_t blob[64]; /* STR (without NUL) or HEX */
    size_t blen;
} wlcp_start_param;

typedef struct {
    /* bridge */
    char bridge_addr[40];
    unsigned bridge_port;
    /* iAP2 link inside the AirPlay session: airplayd connects to bridge_addr:session_port after RECORD, raw iAP2 bytes both
       ways, one connection = one link (0 = off, the default; the card overlay sets 57343 together with airplayd's
       iap2_session = yes) */
    unsigned session_port;
    int session_link_profile_bt;  /* session_link_profile = bt: the Bluetooth link values instead of the Wi-Fi (zero-ack) ones */
    int session_start_on_avail;   /* answer 0x4300 on the session link with 0x4301 as the Bluetooth path does (default no) */
    char bt_release_path[200];    /* release request for the bridge library in btstack (as airplayd writes it), empty = off */
    unsigned bt_release_after_auth_ms; /* the Bluetooth iAP2 link still open this long after the session link authenticated:
                                          release request written (another receiver: 5 s); 0 = off */
    char session_state_path[200]; /* state file of the session link (v=1, state=, ts_ms=), empty = off */
    char heartbeat_path[200];     /* "<counter>\n" rewritten every 2 s from the main loop (.new + rename) for the guard's hang
                                     watchdog, as airplayd's; removed at exit; empty = off */
    /* RouteGuidanceDisplayComponent (param 30) in the identification, with its message ids and 0x5200 after authentication,
       per transport: ident_route_guidance on the session link, ident_route_guidance_bt on Bluetooth (both default off: the
       Bluetooth identification stays the one the phone accepted until now) */
    int ident_route_guidance, ident_route_guidance_bt;
    unsigned rg_comp_id;
    /* CarPlay route guidance of the session link for the AID cluster (wlcp_rg.h): RGM1 mailbox (empty = off), the component id
       it shows (0 = as the phone sent it), and the diagnostic sample (flag file, empty = off; output file; size cap) */
    char rg_mailbox_path[200];
    unsigned rg_mailbox_comp;
    char rg_sample_flag[200], rg_sample_path[200];
    unsigned rg_sample_cap_kb;
    /* identification (identifiers: never logged) */
    char name[IAP2_STR_MAX], model[IAP2_STR_MAX], manufacturer[IAP2_STR_MAX], serial[IAP2_STR_MAX];
    char firmware[IAP2_STR_MAX], hardware[IAP2_STR_MAX];
    char lang[8];
    uint8_t bt_addr[6];
    int have_bt_addr;
    unsigned bt_comp_id, wifi_comp_id;
    char bt_comp_name[32], wifi_comp_name[33];
    int wifi_comp_name_ssid; /* wifi_component_name = @ssid: the hotspot SSID (observed in a working head-unit implementation); wifi_comp_name is then the fallback */
    unsigned carplay_sub_id; /* sub-parameter id of the CarPlay flag in the wireless component (default 4) */
    int ident_wifi_iap2;     /* iAP2 flag in the Wi-Fi component (default on: LIVI and xcertplay both send it) */
    int ident_dup_params;    /* repeated sub-parameters 3..5 in the transport components (default on, see iap2_ident.h) */
    int power_set, power_source, max_current_set, max_current; /* params 8 and 9 (default 0 and 20, both references, wireless) */
    char ea_name[IAP2_STR_MAX]; /* SupportedExternalAccessoryProtocol group, off when empty */
    unsigned ea_match;
    char theme_asset[IAP2_STR_MAX]; /* wireless component sub-parameter 6 (LIVI only), off when empty */
    uint16_t sent[IAP2_ID_LIST_MAX], recv[IAP2_ID_LIST_MAX];
    unsigned n_sent, n_recv;
    int sent_set, recv_set; /* lists given in the file (otherwise computed defaults) */
    /* Wi-Fi reply (identifiers/credentials: never logged) */
    char wifi_ssid[33], wifi_pass[64];
    unsigned wifi_security, wifi_channel;
    int has_wifi_bssid;
    uint8_t wifi_bssid[6];
    int wifi_from_uaputl;            /* wifi_source=uaputl: SSID, passphrase, channel and security are read from the unit at every 0x5702 */
    char uaputl_path[200];           /* absolute path, no shell metacharacters (run by execv, no shell) */
    char uaputl_ssid_label[48], uaputl_pass_label[48]; /* expected label before " = " */
    unsigned uaputl_timeout_ms;      /* OVERALL limit of the uaputl calls of one request (default 2000) */
    int wifi_resend_on_transport_id; /* xcertplay only: send 0x5703 again after 0x4E0E (max 2), default off */
    int send_subscriptions;          /* both references: the five Start...Updates requests after AA05, default off */
    /* CarPlay start (unverified protocol part, default off) */
    int start_enabled;
    char gate_file[200];
    unsigned avail_id, start_id;
    wlcp_start_param start_param[WLCP_MAX_START_PARAMS];
    unsigned n_start_param;
    /* structured 0x4301 (used when no start_param line is given); identifiers: never logged */
    char start_ip[IAP2_START_MAX_IP][48];
    unsigned n_start_ip;
    int start_ip_auto;         /* start_ip = auto: the IPv4 address of start_ip_interface at send time */
    char start_ip_if[16];      /* default uap0 (WLCP_HOTSPOT_IF); the host tests use the loopback */
    char start_public_key_file[200]; /* hex public key (64 hex digits) read at send time; missing/invalid = parameter 4 left out */
    int start_resend_on_chan;  /* re-send 0x4301 once when the watched hotspot channel moves after it was sent (default yes) */
    int start_block_wired;     /* 1 = auto (default): no 0x4301 while a wired iPhone is present or was seen recently; 0 = no */
    unsigned start_wired_quiet_ms; /* hold after the last time a wired iPhone was seen (default 6000) */
    char wired_ipod_dev[200], wired_fs_dir[200], wired_pps_dir[200]; /* where a wired iPhone shows (paths for the tests) */
    unsigned start_port;
    char start_device_id[64], start_public_key[130], start_source_version[32], start_sdk_version[32];
    char start_asset_id[64];
    unsigned start_asset_version;
    int start_security;        /* -1 auto (LIVI: only 3 and 4 are sent), -2 never, else this value */
    int start_security_always; /* always send parameter 4 with the 0x5703 value (default yes: xcertplay, and observed in a working
                                  head-unit implementation: always 2) */
    int start_mutual;          /* -1 off, 0 or 1 */
    int start_wireless_group;  /* send group 1 (ssid, passphrase, channel, ip, security), default on */
    /* link and timers */
    wlcp_link_start link_start;
    unsigned link_wait_ms;         /* auto mode: wait this long for the phone before sending our own SYN */
    unsigned link_sync_timeout_ms; /* from open to link up */
    unsigned phase_timeout_ms;     /* IDENT_WAIT and AUTH_WAIT */
    unsigned wifi_wait_timeout_ms; /* WIFI_WAIT: on a first pairing the phone asks for the Wi-Fi data only after the user accepted the car */
    unsigned wifi_chan_settle_ms;  /* wifi_source=uaputl: answer 0x5702 only after the live channel was unchanged this long (0 = off) */
    unsigned wifi_chan_poll_ms;    /* how often the channel is read while the session is open */
    unsigned phone_gone_misses;    /* station lists in a row without the bound MAC before phone_gone_path is written */
    unsigned wifi_chan_max_wait_ms;/* answer anyway (with a warning) after this long */
    unsigned wifi_chan_min_uptime_ms; /* wifi_source=uaputl: 0x5702 and 0x4301 also wait until the system uptime reached this (0 = off) */
    char wifi_chan_uptime_skip_file[200]; /* this file present (the guard switched the Wi-Fi client off) and the settle rule on: the
                                              uptime rule is skipped, the settle rule alone decides (empty = never skip, the
                                              default) */
    unsigned wifi_join_watch_ms;   /* wifi_source=uaputl: after the Wi-Fi reply, watch the hotspot's station count this long (0 = off) */
    unsigned keep_timeout_ms;      /* AVAIL_WAIT, START_SENT, HANDOVER: 0 = no limit, the link stays while the phone keeps it */
    unsigned retrans_ms, cumack_ms, max_retrans, max_outstanding, max_cumack; /* 0 = value of the profile */
    int link_detect;               /* send the detect bytes first (both references do), default on */
    int link_profile_driver;       /* 1: the unit driver's USB values instead of the Bluetooth values of the references */
    unsigned ident_retries;        /* re-sends of 1D01 after 1D03 */
    unsigned handover_close_ms;    /* 0 = wait for the phone to close the link */
    unsigned start_join_retry_ms;  /* visit 5: no new hotspot station this long after 0x4301 (Bluetooth): sent again (0 = off) */
    unsigned start_join_retries;   /* at most this many such re-sends per Bluetooth link */
    unsigned start_resend_on_session_end_ms; /* car 2026-12-17: an AirPlay session of airplayd that ends without RECORD while the
                                       Bluetooth link waits in HANDOVER: 0x4301 sent again this long after the end (0 = off);
                                       counted against start_join_retries */
    char airplay_session_path[200];   /* airplayd's session file (hmi_session_path) read for that rule, empty = off */
    /* MFi (QNX only) */
    char mfi_device[64];
    unsigned mfi_addr, mfi_retries, mfi_budget_ms;
    /* files and logging */
    char log_path[200], pid_path[200];
    char bt_phone_path[200]; /* identity file for airplayd (see wlcp_btphone.h), empty = off */
    char phone_gone_path[200]; /* written when the bound phone left the hotspot (airplayd ends its session), empty = off */
    /* settings app (wlcp_app.h, hmi/APP-DESIGN.md): settings, phones, forget.pending, bt-last-phone and the markers live in
       app_persist_dir; status, policy, bt-trusted, peer-seen, receiver-state, hmi/session and the *.err files in app_ram_dir
       (empty = the whole app layer off); app_ctl_port = airplayd's ctl_port for "forget <peer>" (0 = forget.pending only) */
    char app_persist_dir[160], app_ram_dir[160];
    unsigned app_ctl_port;
    unsigned log_cap_kb;
    int log_level;
} wlcp_conf;

void wlcp_conf_defaults(wlcp_conf *c);
/* Set one key (also used by the tests). 0 or -1 with err filled (key names only, never values). */
int wlcp_conf_set(wlcp_conf *c, const char *key, const char *value, char *err, size_t errcap);
/* Load a file (at most 16 KB). 0 or -1; err names the line number and key. */
int wlcp_conf_load(wlcp_conf *c, const char *path, char *err, size_t errcap);
/* Second file read AFTER the main one (last value of a key wins), restricted to send_start_session, start_ip and start_port: any
 * other key is an error. A start_ip in the overlay REPLACES the start_ip list or "auto" of the main file (several lines in the
 * overlay add up). Call wlcp_conf_validate afterwards: it checks the merged result. */
int wlcp_conf_load_overlay(wlcp_conf *c, const char *path, char *err, size_t errcap);
/* Mandatory values present and sane. Computes the default message lists. 0 or -1 with err. */
int wlcp_conf_validate(wlcp_conf *c, char *err, size_t errcap);
/* Register passphrase, SSID, serial, BT address text with the logger scrubber. */
void wlcp_conf_register_secrets(const wlcp_conf *c);
/* One log line per group, values masked. */
void wlcp_conf_log_summary(const wlcp_conf *c);
/* The Bluetooth identification (route guidance component only with ident_route_guidance_bt). */
void wlcp_conf_to_ident(const wlcp_conf *c, iap2_ident *id);
/* The identification with or without the route guidance component and its message ids (the session link passes
   ident_route_guidance; both pass 0 after the phone rejected it). */
void wlcp_conf_to_ident_rg(const wlcp_conf *c, iap2_ident *id, int with_rg);
void wlcp_conf_to_wifi(const wlcp_conf *c, iap2_wifi_cfg *w);
/* Structured 0x4301 from the config (wifi_* values reused for the wireless group). */
void wlcp_conf_to_start(const wlcp_conf *c, iap2_carplay_start *s);
/* Same, but with wifi_source=uaputl the wireless group takes ssid, passphrase, channel and security from rt (the last values read);
 * rt NULL = no values known, the wireless group is left out. With wifi_source=config rt is ignored. */
void wlcp_conf_to_start_rt(const wlcp_conf *c, const iap2_wifi_cfg *rt, iap2_carplay_start *s);
void wlcp_conf_link_params(const wlcp_conf *c, iap2_link_params *p);
/* The link inside the AirPlay session: the Wi-Fi (zero-ack) values, or with session_link_profile = bt the Bluetooth ones. */
void wlcp_conf_session_link_params(const wlcp_conf *c, iap2_link_params *p);

#endif

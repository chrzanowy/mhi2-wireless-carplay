/* SPDX-License-Identifier: GPL-3.0-or-later
 * Configuration of wlcpd. See wlcp_conf.h. */
#include "wlcp_conf.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wlcp_log.h"

#define CONF_MAX_BYTES 32768 /* the commented example is above 16 KB; the card keeps its composed config at 16384 (card/wlcp_card.py) */

static void seterr(char *err, size_t cap, const char *fmt, const char *a)
{
    if (err && cap)
        snprintf(err, cap, fmt, a);
}

void wlcp_conf_defaults(wlcp_conf *c)
{
    memset(c, 0, sizeof *c);
    strcpy(c->bridge_addr, "127.0.0.1");
    c->bridge_port = 57342;
    c->session_port = 0; /* off: the card overlay turns it on together with airplayd's iap2_session = yes */
    strcpy(c->session_state_path, WLCP_DEFAULT_SESSION_STATE);
    strcpy(c->heartbeat_path, WLCP_DEFAULT_HEARTBEAT);
    strcpy(c->bt_release_path, "/ramdisk/wlcp/bt-release");
    c->bt_release_after_auth_ms = 5000;
    c->rg_comp_id = 3;
    strcpy(c->rg_mailbox_path, WLCP_DEFAULT_RG_MAILBOX);
    c->rg_mailbox_comp = 16; /* the wired value: the rg bridge takes 16 (and 1), not our 3 */
    strcpy(c->rg_sample_flag, WLCP_DEFAULT_RG_SAMPLE_FLAG);
    strcpy(c->rg_sample_path, WLCP_DEFAULT_RG_SAMPLE);
    c->rg_sample_cap_kb = 256;
    strcpy(c->lang, "en");
    c->bt_comp_id = 1;
    c->wifi_comp_id = 2;
    strcpy(c->bt_comp_name, "Bluetooth");
    strcpy(c->wifi_comp_name, "Wi-Fi");
    c->carplay_sub_id = IAP2_TC_CARPLAY;
    c->wifi_security = IAP2_SEC_WPA2;
    strcpy(c->uaputl_path, "/mnt/app/armle/sbin/uaputl");
    strcpy(c->uaputl_ssid_label, "SSID");
    strcpy(c->uaputl_pass_label, "WPA passphrase");
    c->uaputl_timeout_ms = 2000; /* overall limit for the (up to four) calls of one request: they block the single-threaded daemon */
    c->avail_id = 0x4300;
    c->start_id = 0x4301;
    strcpy(c->gate_file, WLCP_DEFAULT_GATE);
    c->link_start = WLCP_LINK_AUTO;
    c->link_wait_ms = 2000;
    c->link_sync_timeout_ms = 20000;
    c->phase_timeout_ms = 30000;
    c->wifi_wait_timeout_ms = 180000;
    c->keep_timeout_ms = 0;
    c->wifi_chan_settle_ms = 8000;
    c->wifi_chan_poll_ms = 2000;
    c->phone_gone_misses = 3;
    c->wifi_chan_max_wait_ms = 20000;
    c->wifi_chan_min_uptime_ms = 25000; /* the hotspot channel can move ~15 s after the unit start (it follows the mlan0 uplink) */
    /* wifi_chan_uptime_skip_file: empty = never (review 2026-12-17: the guard's client-paused marker does not prove the client is
       off at boot, it may still be joining; check a boot log before setting it to WLCP_DEFAULT_CLIENT_OFF) */
    c->wifi_join_watch_ms = 30000;
    c->start_join_retry_ms = 20000;
    c->start_join_retries = 3;
    c->start_resend_on_session_end_ms = 1500;
    strcpy(c->airplay_session_path, WLCP_DEFAULT_AP_SESSION);
    c->link_detect = 1;
    c->ident_wifi_iap2 = 1;
    c->ident_dup_params = 1;
    c->power_source = 0;
    c->max_current = 20;
    c->ea_match = 4;
    c->start_security = -1;
    c->start_mutual = -1;
    /* Observed in a working head-unit implementation: the wireless group of 0x4301 always
     * carries security 2, the same value as 0x5703; 0x4301 is held while a wired iPhone is present and for 10 s after one was seen;
     * it is sent again when the hotspot channel moves. */
    c->start_security_always = 1;
    c->start_resend_on_chan = 1;
    c->start_block_wired = 1;
    c->start_wired_quiet_ms = 6000; /* as airplayd's wired_quiet_s (V5-7: was 10000) */
    strcpy(c->start_ip_if, "uap0");
    strcpy(c->wired_ipod_dev, "/dev/ipod0");
    strcpy(c->wired_fs_dir, "/fs");
    strcpy(c->wired_pps_dir, "/ramdisk/pps/device");
    c->start_wireless_group = 1;
    c->ident_retries = 6;
    strcpy(c->mfi_device, "/dev/i2c8");
    c->mfi_addr = 0x11;
    c->mfi_retries = 3;
    c->mfi_budget_ms = 4000;
    strcpy(c->log_path, WLCP_DEFAULT_LOG);
    strcpy(c->pid_path, WLCP_DEFAULT_PID);
    strcpy(c->bt_phone_path, WLCP_DEFAULT_BT_PHONE);
    strcpy(c->phone_gone_path, WLCP_DEFAULT_PHONE_GONE);
    strcpy(c->app_persist_dir, WLCP_DEFAULT_APP_PERSIST);
    strcpy(c->app_ram_dir, WLCP_DEFAULT_APP_RAM);
    c->app_ctl_port = WLCP_DEFAULT_APP_CTL_PORT;
    c->log_cap_kb = 64;
    c->log_level = WL_INFO;
}

static int parse_uint(const char *v, unsigned long lo, unsigned long hi, unsigned *out)
{
    char *e;
    unsigned long x;
    if (!*v)
        return -1;
    errno = 0;
    x = strtoul(v, &e, 0);
    if (errno || *e || x < lo || x > hi)
        return -1;
    *out = (unsigned)x;
    return 0;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true"))
        *out = 1;
    else if (!strcmp(v, "0") || !strcmp(v, "no") || !strcmp(v, "off") || !strcmp(v, "false"))
        *out = 0;
    else
        return -1;
    return 0;
}

static int parse_str(char *dst, size_t cap, const char *v)
{
    if (strlen(v) >= cap)
        return -1;
    strcpy(dst, v);
    return 0;
}

/* absolute path made of letters, digits and . _ / + - only (no shell is involved, the check keeps odd values out anyway) */
static int path_ok(const char *v)
{
    const char *p;
    if (v[0] != '/' || !v[1])
        return 0;
    for (p = v; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("._/+-", *p))
            return 0;
    return 1;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

static int parse_hexbytes(const char *v, uint8_t *out, size_t cap, size_t *n)
{
    size_t len = strlen(v), i;
    if (!len || (len & 1) || len / 2 > cap)
        return -1;
    for (i = 0; i < len / 2; i++) {
        int a = hexval(v[2 * i]), b = hexval(v[2 * i + 1]);
        if (a < 0 || b < 0)
            return -1;
        out[i] = (uint8_t)(a * 16 + b);
    }
    *n = len / 2;
    return 0;
}

static int parse_btaddr(const char *v, uint8_t *out)
{
    int i;
    if (strlen(v) != 17)
        return -1;
    for (i = 0; i < 6; i++) {
        int a = hexval(v[3 * i]), b = hexval(v[3 * i + 1]);
        if (a < 0 || b < 0 || (i < 5 && v[3 * i + 2] != ':'))
            return -1;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return 0;
}

static int parse_idlist(const char *v, uint16_t *out, unsigned *n)
{
    char buf[512], *tok, *save = NULL;
    unsigned cnt = 0;
    if (strlen(v) >= sizeof buf)
        return -1;
    strcpy(buf, v);
    for (tok = strtok_r(buf, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
        unsigned x;
        if (cnt >= IAP2_ID_LIST_MAX || parse_uint(tok, 1, 0xFFFF, &x))
            return -1;
        out[cnt++] = (uint16_t)x;
    }
    *n = cnt;
    return 0;
}

/* start_param = ID:type:value  (type none|u8|u16|u32|str|hex) */
static int parse_start_param(wlcp_conf *c, const char *v)
{
    char buf[200], *id, *ty, *val;
    wlcp_start_param *p;
    unsigned x;
    if (c->n_start_param >= WLCP_MAX_START_PARAMS || strlen(v) >= sizeof buf)
        return -1;
    strcpy(buf, v);
    id = buf;
    ty = strchr(id, ':');
    if (!ty)
        return -1;
    *ty++ = 0;
    val = strchr(ty, ':');
    if (val)
        *val++ = 0;
    p = &c->start_param[c->n_start_param];
    memset(p, 0, sizeof *p);
    if (parse_uint(id, 0, 0xFFFF, &x))
        return -1;
    p->id = (uint16_t)x;
    if (!strcmp(ty, "none") && !val)
        p->type = WLCP_PT_NONE;
    else if (!val)
        return -1;
    else if (!strcmp(ty, "u8")) {
        p->type = WLCP_PT_U8;
        if (parse_uint(val, 0, 0xFF, &p->num))
            return -1;
    } else if (!strcmp(ty, "u16")) {
        p->type = WLCP_PT_U16;
        if (parse_uint(val, 0, 0xFFFF, &p->num))
            return -1;
    } else if (!strcmp(ty, "u32")) {
        p->type = WLCP_PT_U32;
        if (parse_uint(val, 0, 0xFFFFFFFFul, &p->num))
            return -1;
    } else if (!strcmp(ty, "str")) {
        p->type = WLCP_PT_STR;
        p->blen = strlen(val);
        if (p->blen >= sizeof p->blob)
            return -1;
        memcpy(p->blob, val, p->blen);
    } else if (!strcmp(ty, "hex")) {
        p->type = WLCP_PT_HEX;
        if (parse_hexbytes(val, p->blob, sizeof p->blob, &p->blen))
            return -1;
    } else
        return -1;
    c->n_start_param++;
    return 0;
}

int wlcp_conf_set(wlcp_conf *c, const char *k, const char *v, char *err, size_t errcap)
{
    int ok = -1, b, known = 1;
    unsigned x;
#define S(key, field) \
    if (!strcmp(k, key)) \
        ok = parse_str(c->field, sizeof c->field, v); \
    else
#define U(key, field, lo, hi) \
    if (!strcmp(k, key)) \
        ok = parse_uint(v, lo, hi, &c->field); \
    else
    S("bridge_addr", bridge_addr)
    U("bridge_port", bridge_port, 1, 65535)
    U("session_port", session_port, 0, 65535)
    U("route_guidance_component_id", rg_comp_id, 0, 0xFFFF)
    U("rg_mailbox_component", rg_mailbox_comp, 0, 0xFFFF)
    U("rg_sample_cap_kb", rg_sample_cap_kb, 1, 1024)
    S("name", name)
    S("model", model)
    S("manufacturer", manufacturer)
    S("serial", serial)
    S("firmware", firmware)
    S("hardware", hardware)
    S("language", lang)
    S("bt_component_name", bt_comp_name)
    U("bt_component_id", bt_comp_id, 0, 0xFFFF)
    U("wifi_component_id", wifi_comp_id, 0, 0xFFFF)
    U("carplay_sub_id", carplay_sub_id, 1, 255)
    S("uaputl_ssid_label", uaputl_ssid_label)
    S("uaputl_pass_label", uaputl_pass_label)
    U("uaputl_timeout_ms", uaputl_timeout_ms, 100, 5000)
    S("wifi_ssid", wifi_ssid)
    S("wifi_passphrase", wifi_pass)
    U("wifi_channel", wifi_channel, 1, 196)
    S("receiver_gate", gate_file)
    U("avail_msg_id", avail_id, 1, 0xFFFF)
    U("start_msg_id", start_id, 1, 0xFFFF)
    U("link_wait_ms", link_wait_ms, 0, 60000)
    U("link_sync_timeout_ms", link_sync_timeout_ms, 100, 600000)
    U("phase_timeout_ms", phase_timeout_ms, 100, 600000)
    U("wifi_wait_timeout_ms", wifi_wait_timeout_ms, 100, 3600000)
    U("keep_timeout_ms", keep_timeout_ms, 0, 86400000)
    U("wifi_chan_settle_ms", wifi_chan_settle_ms, 0, 120000)
    U("wifi_chan_min_uptime_ms", wifi_chan_min_uptime_ms, 0, 600000)
    U("wifi_chan_poll_ms", wifi_chan_poll_ms, 200, 60000)
    U("phone_gone_misses", phone_gone_misses, 1, 20)
    U("bt_release_after_auth_ms", bt_release_after_auth_ms, 0, 600000)
    U("wifi_chan_max_wait_ms", wifi_chan_max_wait_ms, 1000, 170000)
    U("wifi_join_watch_ms", wifi_join_watch_ms, 0, 600000)
    U("retrans_ms", retrans_ms, 20, 20000)
    U("cumack_ms", cumack_ms, 1, 5000)
    U("max_retrans", max_retrans, 1, 255)
    U("max_outstanding", max_outstanding, 1, 255)
    U("max_cumack", max_cumack, 1, 255)
    S("ea_protocol", ea_name)
    S("ident_theme_asset", theme_asset)
    U("ea_match", ea_match, 0, 255)
    U("start_port", start_port, 1, 65535)
    S("start_device_id", start_device_id)
    S("start_public_key", start_public_key)
    U("start_wired_quiet_ms", start_wired_quiet_ms, 0, 600000)
    S("start_source_version", start_source_version)
    S("start_sdk_version", start_sdk_version)
    S("start_asset_id", start_asset_id)
    U("start_asset_version", start_asset_version, 0, 0xFFFFFFFFul)
    U("ident_retries", ident_retries, 0, 20)
    U("handover_close_ms", handover_close_ms, 0, 600000)
    U("start_join_retry_ms", start_join_retry_ms, 0, 600000)
    U("start_join_retries", start_join_retries, 0, 20)
    U("start_resend_on_session_end_ms", start_resend_on_session_end_ms, 0, 60000)
    S("mfi_device", mfi_device)
    U("mfi_addr", mfi_addr, 1, 0x7F)
    U("mfi_retries", mfi_retries, 1, 10)
    U("mfi_budget_ms", mfi_budget_ms, 500, 6000)
    S("log_path", log_path)
    S("pid_path", pid_path)
    U("log_cap_kb", log_cap_kb, 4, 128)
    if (!strcmp(k, "ident_wifi_iap2")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->ident_wifi_iap2 = b;
    } else if (!strcmp(k, "ident_dup_params")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->ident_dup_params = b;
    } else if (!strcmp(k, "link_detect")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->link_detect = b;
    } else if (!strcmp(k, "wifi_resend_on_transport_id")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->wifi_resend_on_transport_id = b;
    } else if (!strcmp(k, "ident_route_guidance")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->ident_route_guidance = b;
    } else if (!strcmp(k, "ident_route_guidance_bt")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->ident_route_guidance_bt = b;
    } else if (!strcmp(k, "session_start_on_avail")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->session_start_on_avail = b;
    } else if (!strcmp(k, "session_link_profile")) {
        ok = 0;
        if (!strcmp(v, "wifi"))
            c->session_link_profile_bt = 0;
        else if (!strcmp(v, "bt"))
            c->session_link_profile_bt = 1;
        else
            ok = -1;
    } else if (!strcmp(k, "wifi_chan_uptime_skip_file")) {
        ok = !*v || path_ok(v) ? parse_str(c->wifi_chan_uptime_skip_file, sizeof c->wifi_chan_uptime_skip_file, v) : -1; /* empty = never */
    } else if (!strcmp(k, "bt_release_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->bt_release_path, sizeof c->bt_release_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "heartbeat_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->heartbeat_path, sizeof c->heartbeat_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "rg_mailbox_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->rg_mailbox_path, sizeof c->rg_mailbox_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "rg_sample_flag")) {
        ok = !*v || path_ok(v) ? parse_str(c->rg_sample_flag, sizeof c->rg_sample_flag, v) : -1; /* empty = off */
    } else if (!strcmp(k, "rg_sample_path")) {
        ok = path_ok(v) ? parse_str(c->rg_sample_path, sizeof c->rg_sample_path, v) : -1;
    } else if (!strcmp(k, "session_state_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->session_state_path, sizeof c->session_state_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "send_subscriptions")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->send_subscriptions = b;
    } else if (!strcmp(k, "start_security_always")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->start_security_always = b;
    } else if (!strcmp(k, "start_wireless_group")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->start_wireless_group = b;
    } else if (!strcmp(k, "start_mutual_auth")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->start_mutual = b;
    } else if (!strcmp(k, "wifi_component_name")) {
        /* "@ssid" names the component after the hotspot SSID; a literal value is the name (and the fallback for @ssid) */
        if (!strcmp(v, "@ssid")) {
            c->wifi_comp_name_ssid = 1;
            ok = 0;
        } else
            ok = parse_str(c->wifi_comp_name, sizeof c->wifi_comp_name, v);
    } else if (!strcmp(k, "start_ip")) {
        /* "auto": the IPv4 address of start_ip_interface at send time; cannot be mixed with literal addresses */
        if (!strcmp(v, "auto")) {
            ok = c->n_start_ip ? -1 : 0;
            if (!ok)
                c->start_ip_auto = 1;
        } else if (!c->start_ip_auto && c->n_start_ip < IAP2_START_MAX_IP) {
            ok = parse_str(c->start_ip[c->n_start_ip], sizeof c->start_ip[0], v);
            if (!ok)
                c->n_start_ip++;
        }
    } else if (!strcmp(k, "start_ip_interface")) {
        const char *q;
        ok = *v ? 0 : -1;
        for (q = v; *q; q++)
            if (!isalnum((unsigned char)*q) && *q != '.' && *q != '_' && *q != '-')
                ok = -1;
        if (!ok)
            ok = parse_str(c->start_ip_if, sizeof c->start_ip_if, v);
    } else if (!strcmp(k, "start_public_key_file")) {
        ok = path_ok(v) ? parse_str(c->start_public_key_file, sizeof c->start_public_key_file, v) : -1;
    } else if (!strcmp(k, "start_resend_on_channel_change")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->start_resend_on_chan = b;
    } else if (!strcmp(k, "start_block_wired")) {
        ok = 0;
        if (!strcmp(v, "auto"))
            c->start_block_wired = 1;
        else if (!strcmp(v, "no"))
            c->start_block_wired = 0;
        else
            ok = -1;
    } else if (!strcmp(k, "bt_phone_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->bt_phone_path, sizeof c->bt_phone_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "app_persist_dir")) {
        ok = path_ok(v) ? parse_str(c->app_persist_dir, sizeof c->app_persist_dir, v) : -1;
    } else if (!strcmp(k, "app_ram_dir")) {
        ok = !*v || path_ok(v) ? parse_str(c->app_ram_dir, sizeof c->app_ram_dir, v) : -1; /* empty = app layer off */
    } else if (!strcmp(k, "app_ctl_port")) {
        ok = parse_uint(v, 0, 65535, &c->app_ctl_port);
    } else if (!strcmp(k, "airplay_session_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->airplay_session_path, sizeof c->airplay_session_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "phone_gone_path")) {
        ok = !*v || path_ok(v) ? parse_str(c->phone_gone_path, sizeof c->phone_gone_path, v) : -1; /* empty = off */
    } else if (!strcmp(k, "wired_ipod_dev")) {
        ok = path_ok(v) ? parse_str(c->wired_ipod_dev, sizeof c->wired_ipod_dev, v) : -1;
    } else if (!strcmp(k, "wired_fs_dir")) {
        ok = path_ok(v) ? parse_str(c->wired_fs_dir, sizeof c->wired_fs_dir, v) : -1;
    } else if (!strcmp(k, "wired_pps_dir")) {
        ok = path_ok(v) ? parse_str(c->wired_pps_dir, sizeof c->wired_pps_dir, v) : -1;
    } else if (!strcmp(k, "start_security")) {
        ok = 0;
        if (!strcmp(v, "auto"))
            c->start_security = -1;
        else if (!strcmp(v, "never"))
            c->start_security = -2;
        else if (parse_uint(v, 0, 255, &x))
            ok = -1;
        else
            c->start_security = (int)x;
    } else if (!strcmp(k, "power_source")) {
        ok = parse_uint(v, 0, 255, &x);
        if (!ok) {
            c->power_source = (int)x;
            c->power_set = 1;
        }
    } else if (!strcmp(k, "max_current")) {
        ok = parse_uint(v, 0, 0xFFFF, &x);
        if (!ok) {
            c->max_current = (int)x;
            c->max_current_set = 1;
        }
    } else if (!strcmp(k, "wifi_bssid")) {
        ok = parse_btaddr(v, c->wifi_bssid);
        c->has_wifi_bssid = !ok;
    } else if (!strcmp(k, "link_profile")) {
        ok = 0;
        if (!strcmp(v, "bt"))
            c->link_profile_driver = 0;
        else if (!strcmp(v, "driver"))
            c->link_profile_driver = 1;
        else
            ok = -1;
    } else if (!strcmp(k, "send_start_session")) {
        ok = parse_bool(v, &b);
        if (!ok)
            c->start_enabled = b;
    } else if (!strcmp(k, "bt_addr")) {
        ok = parse_btaddr(v, c->bt_addr);
        c->have_bt_addr = !ok;
    } else if (!strcmp(k, "wifi_source")) {
        ok = 0;
        if (!strcmp(v, "config"))
            c->wifi_from_uaputl = 0;
        else if (!strcmp(v, "uaputl"))
            c->wifi_from_uaputl = 1;
        else
            ok = -1;
    } else if (!strcmp(k, "uaputl_path")) {
        ok = path_ok(v) ? parse_str(c->uaputl_path, sizeof c->uaputl_path, v) : -1;
    } else if (!strcmp(k, "wifi_security")) {
        /* names as 0x5703 numbers them in LIVI and xcertplay; wpa2_driver is the unit driver's own number for WPA2 */
        static const struct { const char *n; unsigned v; } nm[] = {{"none", 0}, {"wep", 1}, {"wpa", 2}, {"wpa2", 2},
                                                                  {"wpa3t", 3}, {"wpa3", 4}, {"wpa2_driver", 3}};
        for (x = 0; x < sizeof nm / sizeof nm[0]; x++)
            if (!strcmp(v, nm[x].n)) {
                c->wifi_security = nm[x].v;
                ok = 0;
            }
        if (ok && !parse_uint(v, 0, 255, &x)) {
            c->wifi_security = x;
            ok = 0;
        }
    } else if (!strcmp(k, "link_start")) {
        ok = 0;
        if (!strcmp(v, "auto"))
            c->link_start = WLCP_LINK_AUTO;
        else if (!strcmp(v, "phone"))
            c->link_start = WLCP_LINK_PHONE_FIRST;
        else if (!strcmp(v, "accessory"))
            c->link_start = WLCP_LINK_ACCESSORY_FIRST;
        else
            ok = -1;
    } else if (!strcmp(k, "log_level")) {
        static const char *const nm[] = {"error", "warn", "info", "debug"};
        for (x = 0; x < 4; x++)
            if (!strcmp(v, nm[x])) {
                c->log_level = (int)x;
                ok = 0;
            }
    } else if (!strcmp(k, "msgs_sent")) {
        ok = parse_idlist(v, c->sent, &c->n_sent);
        c->sent_set = !ok;
    } else if (!strcmp(k, "msgs_recv")) {
        ok = parse_idlist(v, c->recv, &c->n_recv);
        c->recv_set = !ok;
    } else if (!strcmp(k, "start_param")) {
        ok = parse_start_param(c, v);
    } else {
        known = 0;
    }
    if (!known) {
        seterr(err, errcap, "unknown key '%s'", k);
        return -1;
    }
    if (ok) {
        seterr(err, errcap, "bad value for key '%s'", k);
        return -1;
    }
    return 0;
#undef S
#undef U
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

/* overlay != 0: only the keys of the overlay list are accepted, and the first start_ip line clears the main file's addresses */
static int overlay_key_ok(const char *k)
{
    return !strcmp(k, "send_start_session") || !strcmp(k, "start_ip") || !strcmp(k, "start_port");
}

static int load_file(wlcp_conf *c, const char *path, int overlay, char *err, size_t errcap)
{
    FILE *f = fopen(path, "r");
    char line[300], e2[96];
    int lineno = 0, ip_seen = 0;
    long total = 0;
    if (!f) {
        seterr(err, errcap, "cannot open config file %s", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *k, *v, *eq;
        size_t vl;
        lineno++;
        total += (long)strlen(line);
        if (total > CONF_MAX_BYTES || (strlen(line) == sizeof line - 1 && line[sizeof line - 2] != '\n')) {
            fclose(f);
            snprintf(err, errcap, "config too large or line %d too long", lineno);
            return -1;
        }
        k = trim(line);
        if (!*k || *k == '#')
            continue;
        eq = strchr(k, '=');
        if (!eq) {
            fclose(f);
            snprintf(err, errcap, "line %d: no '='", lineno);
            return -1;
        }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        vl = strlen(v);
        if (vl >= 2 && v[0] == '"' && v[vl - 1] == '"') { /* quotes keep leading/trailing blanks */
            v[vl - 1] = 0;
            v++;
        }
        if (overlay) {
            if (!overlay_key_ok(k)) {
                fclose(f);
                snprintf(err, errcap, "line %d: key not allowed in the overlay (only send_start_session, start_ip, start_port)", lineno);
                return -1;
            }
            if (!strcmp(k, "start_ip") && !ip_seen) { /* the overlay's address replaces the main file's list or "auto" */
                ip_seen = 1;
                c->n_start_ip = 0;
                c->start_ip_auto = 0;
                memset(c->start_ip, 0, sizeof c->start_ip);
            }
        }
        if (wlcp_conf_set(c, k, v, e2, sizeof e2)) {
            fclose(f);
            snprintf(err, errcap, "line %d: %s", lineno, e2);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

int wlcp_conf_load(wlcp_conf *c, const char *path, char *err, size_t errcap) { return load_file(c, path, 0, err, errcap); }
int wlcp_conf_load_overlay(wlcp_conf *c, const char *path, char *err, size_t errcap) { return load_file(c, path, 1, err, errcap); }

static void add_id(uint16_t *ids, unsigned *n, uint16_t id)
{
    unsigned i;
    for (i = 0; i < *n; i++)
        if (ids[i] == id)
            return;
    if (*n < IAP2_ID_LIST_MAX)
        ids[(*n)++] = id;
}

int wlcp_conf_validate(wlcp_conf *c, char *err, size_t errcap)
{
    size_t pl = strlen(c->wifi_pass), sl = strlen(c->wifi_ssid);
    struct in_addr ba;
    if (inet_pton(AF_INET, c->bridge_addr, &ba) != 1 || (ntohl(ba.s_addr) >> 24) != 127) {
        /* the bridge carries the MFi signing oracle and (wifi_source=uaputl) the Wi-Fi credentials: loopback only */
        seterr(err, errcap, "%s", "bridge_addr must be an IPv4 address in 127.0.0.0/8 (loopback only)");
        return -1;
    }
    if (!c->name[0] || !c->model[0] || !c->manufacturer[0] || !c->serial[0] || !c->firmware[0] || !c->hardware[0]) {
        seterr(err, errcap, "%s", "missing identification (name, model, manufacturer, serial, firmware, hardware)");
        return -1;
    }
    if (!c->have_bt_addr) {
        seterr(err, errcap, "%s", "missing bt_addr");
        return -1;
    }
    if (c->wifi_from_uaputl) {
        if (!path_ok(c->uaputl_path) || !c->uaputl_ssid_label[0] || !c->uaputl_pass_label[0]) {
            seterr(err, errcap, "%s", "wifi_source=uaputl needs uaputl_path (absolute, plain characters) and both labels");
            return -1;
        }
    } else if (!sl || !c->wifi_channel) {
        seterr(err, errcap, "%s", "missing wifi_ssid or wifi_channel");
        return -1;
    } else if (c->wifi_security != IAP2_SEC_NONE && (pl < 8 || pl > 63)) {
        seterr(err, errcap, "%s", "wifi_passphrase must be 8..63 characters (or wifi_security=none)");
        return -1;
    }
    if (c->session_port && c->session_port == c->bridge_port) {
        seterr(err, errcap, "%s", "session_port must differ from bridge_port (0 = no session link)");
        return -1;
    }
    if ((c->ident_route_guidance || c->ident_route_guidance_bt) && (c->rg_comp_id == c->bt_comp_id || c->rg_comp_id == c->wifi_comp_id)) {
        seterr(err, errcap, "%s", "route_guidance_component_id must differ from bt_component_id and wifi_component_id");
        return -1;
    }
    if (c->start_enabled && !c->n_start_param &&
        (!c->start_port || (!c->start_public_key[0] && !c->start_public_key_file[0]) || !c->start_source_version[0] ||
         (c->start_wireless_group && !c->n_start_ip && !c->start_ip_auto))) {
        seterr(err, errcap, "%s",
               "send_start_session needs start_port, start_public_key or start_public_key_file, start_source_version and start_ip "
               "(or start_param lines)");
        return -1;
    }
    if (!c->sent_set) {
        c->n_sent = 0;
        c->sent[c->n_sent++] = IAP2_ID_ACC_WIFI_CONFIG;
        c->sent[c->n_sent++] = (uint16_t)c->start_id; /* both references declare 0x4301 whether or not it is sent */
        if (c->send_subscriptions) {
            unsigned i;
            for (i = 0; i < 10; i++)
                c->sent[c->n_sent++] = iap2_subs_sent_ids[i];
        }
    }
    if (!c->recv_set) {
        static const uint16_t r[] = {IAP2_ID_REQUEST_ACC_WIFI_CONFIG, 0x4E09, 0x4E0A, 0x4E0B, 0x4E0C, 0x4E0D, 0x4E0E};
        unsigned i;
        c->n_recv = 0;
        c->recv[c->n_recv++] = (uint16_t)c->avail_id;
        for (i = 0; i < sizeof r / sizeof r[0]; i++)
            c->recv[c->n_recv++] = r[i];
        if (c->send_subscriptions) {
            for (i = 0; i < 5; i++)
                c->recv[c->n_recv++] = iap2_subs_recv_ids[i];
            c->recv[c->n_recv++] = IAP2_ID_ROUTE_MANEUVER_UPDATE; /* in the receive list of a working implementation */
        }
    }
    return 0;
}

void wlcp_conf_register_secrets(const wlcp_conf *c)
{
    char mac[24];
    wlcp_log_set_secret(WLCP_SECRET_PASS, c->wifi_pass);
    wlcp_log_set_secret(WLCP_SECRET_SSID, c->wifi_ssid);
    wlcp_log_add_secret(c->serial);
    snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", c->bt_addr[0], c->bt_addr[1], c->bt_addr[2], c->bt_addr[3],
             c->bt_addr[4], c->bt_addr[5]);
    wlcp_log_add_secret(mac);
    snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", c->bt_addr[0], c->bt_addr[1], c->bt_addr[2], c->bt_addr[3],
             c->bt_addr[4], c->bt_addr[5]);
    wlcp_log_add_secret(mac);
    wlcp_log_add_secret(c->start_device_id);
    wlcp_log_add_secret(c->start_public_key);
    wlcp_log_add_secret(c->name);
    wlcp_log_add_secret(c->model);
}

void wlcp_conf_log_summary(const wlcp_conf *c)
{
    static const char *const ls[] = {"auto", "phone", "accessory"};
    if (c->wifi_from_uaputl)
        wlcp_log(WL_INFO, "config: bridge port %u, link_start=%s, identification set (values masked), bt_addr %s, wifi_source=uaputl "
                          "(read at every request, overall time limit %u ms)",
                 c->bridge_port, ls[c->link_start], c->have_bt_addr ? "set" : "missing", c->uaputl_timeout_ms);
    else
        wlcp_log(WL_INFO, "config: bridge port %u, link_start=%s, identification set (values masked), bt_addr %s, wifi ssid %s, "
                          "passphrase %s, security %u, channel %u",
                 c->bridge_port, ls[c->link_start], c->have_bt_addr ? "set" : "missing", c->wifi_ssid[0] ? "set" : "missing",
                 c->wifi_pass[0] ? "set" : "missing", c->wifi_security, c->wifi_channel);
    if (c->wifi_from_uaputl)
        wlcp_log(WL_INFO, "config: hotspot channel gate: settle %u ms, min system uptime %u ms (0 = off; skipped while %s exists), "
                          "max wait %u ms",
                 c->wifi_chan_settle_ms, c->wifi_chan_min_uptime_ms,
                 c->wifi_chan_uptime_skip_file[0] && c->wifi_chan_settle_ms ? c->wifi_chan_uptime_skip_file : "(never)",
                 c->wifi_chan_max_wait_ms);
    wlcp_log(WL_INFO, "config: bt-phone identity file %s", c->bt_phone_path[0] ? "on" : "off");
    if (c->session_port)
        wlcp_log(WL_INFO, "config: session link port %u (link profile %s, 0x4301 on 0x4300 there %s, state file %s), route guidance "
                          "component %s there, %s on Bluetooth",
                 c->session_port, c->session_link_profile_bt ? "bt" : "wifi", c->session_start_on_avail ? "yes" : "no",
                 c->session_state_path[0] ? "on" : "off", c->ident_route_guidance ? "on" : "off",
                 c->ident_route_guidance_bt ? "on" : "off");
    else
        wlcp_log(WL_INFO, "config: session link off, route guidance component on Bluetooth %s", c->ident_route_guidance_bt ? "on" : "off");
    if (c->session_port && c->ident_route_guidance)
        wlcp_log(WL_INFO, "config: route guidance mailbox for the cluster %s (component shown %u), sample %s", c->rg_mailbox_path[0] ? "on" : "off",
                 c->rg_mailbox_comp, c->rg_sample_flag[0] ? "when the flag file exists" : "off");
    wlcp_log(WL_INFO, "config: phone-gone watch %s", c->phone_gone_path[0] && c->wifi_from_uaputl ? "on" : "off (needs wifi_source = uaputl)");
    wlcp_log(WL_INFO, "config: start_session %s (gate %s), %u start params, sent ids %u, recv ids %u, timers link_wait %u "
                      "link_sync %u phase %u wifi_wait %u keep %u ms",
             c->start_enabled ? "ENABLED" : "off", c->start_enabled ? "file" : "unused", c->n_start_param, c->n_sent, c->n_recv,
             c->link_wait_ms, c->link_sync_timeout_ms, c->phase_timeout_ms, c->wifi_wait_timeout_ms,
             c->keep_timeout_ms);
    if (c->start_enabled && !c->n_start_param)
        wlcp_log(WL_INFO, "config: start ip %s, public key %s, security %s, resend on channel change %s, wired guard %s (quiet %u ms), "
                          "wireless component name %s",
                 c->start_ip_auto ? "auto (interface address at send time)" : c->n_start_ip ? "set" : "none",
                 c->start_public_key_file[0] ? "from file" : c->start_public_key[0] ? "set" : "none",
                 c->start_security_always ? "always" : "auto", c->start_resend_on_chan ? "yes" : "no",
                 c->start_block_wired ? "auto" : "no", c->start_wired_quiet_ms, c->wifi_comp_name_ssid ? "@ssid" : "literal");
    if (c->start_enabled) {
        if (c->start_resend_on_session_end_ms && c->airplay_session_path[0])
            wlcp_log(WL_INFO, "config: CarPlayStartSession sent again %u ms after an AirPlay session ended without RECORD in "
                              "HANDOVER (session file watched), no new hotspot station after %u ms, at most %u re-sends per link",
                     c->start_resend_on_session_end_ms, c->start_join_retry_ms, c->start_join_retries);
        else
            wlcp_log(WL_INFO, "config: CarPlayStartSession not sent again at an AirPlay session without RECORD (%s), no new hotspot "
                              "station after %u ms, at most %u re-sends per link",
                     c->airplay_session_path[0] ? "start_resend_on_session_end_ms = 0" : "airplay_session_path empty",
                     c->start_join_retry_ms, c->start_join_retries);
    }
}

static void fill_comp(iap2_transport_comp *t, unsigned id, const char *name)
{
    memset(t, 0, sizeof *t);
    t->present = 1;
    t->id = (uint16_t)id;
    snprintf(t->name, sizeof t->name, "%s", name);
    t->iap2 = 1;
}

void wlcp_conf_to_ident(const wlcp_conf *c, iap2_ident *d) { wlcp_conf_to_ident_rg(c, d, c->ident_route_guidance_bt); }

void wlcp_conf_to_ident_rg(const wlcp_conf *c, iap2_ident *d, int with_rg)
{
    unsigned i;
    memset(d, 0, sizeof *d);
    snprintf(d->name, sizeof d->name, "%s", c->name);
    snprintf(d->model, sizeof d->model, "%s", c->model);
    snprintf(d->manufacturer, sizeof d->manufacturer, "%s", c->manufacturer);
    snprintf(d->serial, sizeof d->serial, "%s", c->serial);
    snprintf(d->firmware, sizeof d->firmware, "%s", c->firmware);
    snprintf(d->hardware, sizeof d->hardware, "%s", c->hardware);
    for (i = 0; i < c->n_sent; i++)
        d->sent[i] = c->sent[i];
    d->n_sent = c->n_sent;
    for (i = 0; i < c->n_recv; i++)
        d->recv[i] = c->recv[i];
    d->n_recv = c->n_recv;
    d->has_power = 1;
    d->power_source = (uint8_t)c->power_source; /* 0 = none: both references, wireless */
    d->has_current = 1;
    d->max_current = (uint16_t)c->max_current;  /* 20: both references */
    snprintf(d->ea_name, sizeof d->ea_name, "%s", c->ea_name);
    d->ea_match = (uint8_t)c->ea_match;
    snprintf(d->cur_lang, sizeof d->cur_lang, "%s", c->lang);
    snprintf(d->sup_lang[0], sizeof d->sup_lang[0], "%s", c->lang);
    d->n_sup_lang = 1;
    fill_comp(&d->bt, c->bt_comp_id, c->bt_comp_name);
    d->bt.has_mac = 1;
    memcpy(d->bt.mac, c->bt_addr, 6);
    /* @ssid with wifi_source=config: the configured SSID; with wifi_source=uaputl the phase reads it at identification time */
    fill_comp(&d->wifi, c->wifi_comp_id,
              c->wifi_comp_name_ssid && !c->wifi_from_uaputl && c->wifi_ssid[0] ? c->wifi_ssid : c->wifi_comp_name);
    d->wifi.iap2 = c->ident_wifi_iap2;
    d->bt.dup_params = d->wifi.dup_params = c->ident_dup_params;
    snprintf(d->wifi.theme, sizeof d->wifi.theme, "%s", c->theme_asset);
    d->wifi.carplay = 1;
    d->wifi.carplay_sub_id = (uint8_t)c->carplay_sub_id;
    if (with_rg) {
        /* named after the accessory and with the limits LIVI declares (ident.rs): 128 characters for the five texts, 50 entries
           for the two stores */
        static const uint16_t lim[IAP2_RG_NLIMITS] = {128, 128, 128, 128, 50, 128, 50};
        d->rg.present = 1;
        d->rg.id = (uint16_t)c->rg_comp_id;
        snprintf(d->rg.name, sizeof d->rg.name, "%s", c->name);
        memcpy(d->rg.limit, lim, sizeof lim);
        /* its message ids, unless the lists are configured by hand: sent 0x5200/0x5203, received 0x5201/0x5202/0x5204 */
        if (!c->sent_set) {
            add_id(d->sent, &d->n_sent, IAP2_ID_START_ROUTE_GUIDANCE);
            add_id(d->sent, &d->n_sent, IAP2_ID_STOP_ROUTE_GUIDANCE);
        }
        if (!c->recv_set) {
            add_id(d->recv, &d->n_recv, IAP2_ID_ROUTE_GUIDANCE_UPDATE);
            add_id(d->recv, &d->n_recv, IAP2_ID_ROUTE_MANEUVER_UPDATE);
            add_id(d->recv, &d->n_recv, IAP2_ID_LANE_GUIDANCE);
        }
    }
}

void wlcp_conf_to_wifi(const wlcp_conf *c, iap2_wifi_cfg *w)
{
    memset(w, 0, sizeof *w);
    snprintf(w->ssid, sizeof w->ssid, "%s", c->wifi_ssid);
    snprintf(w->passphrase, sizeof w->passphrase, "%s", c->wifi_pass);
    w->security = (uint8_t)c->wifi_security;
    w->channel = (uint8_t)c->wifi_channel;
    w->has_bssid = c->has_wifi_bssid;
    memcpy(w->bssid, c->wifi_bssid, 6);
}

void wlcp_conf_to_start(const wlcp_conf *c, iap2_carplay_start *s) { wlcp_conf_to_start_rt(c, NULL, s); }

void wlcp_conf_to_start_rt(const wlcp_conf *c, const iap2_wifi_cfg *rt, iap2_carplay_start *s)
{
    unsigned i;
    const char *ssid = c->wifi_ssid, *pass = c->wifi_pass;
    unsigned chan = c->wifi_channel, sec = c->wifi_security;
    int have = 1;
    memset(s, 0, sizeof *s);
    if (c->wifi_from_uaputl) {
        have = rt != NULL;
        if (rt) {
            ssid = rt->ssid;
            pass = rt->passphrase;
            chan = rt->channel;
            sec = rt->security;
        }
    }
    if (c->start_wireless_group && have) {
        s->has_wireless = 1;
        snprintf(s->ssid, sizeof s->ssid, "%s", ssid);
        snprintf(s->passphrase, sizeof s->passphrase, "%s", pass);
        s->channel = (uint8_t)chan;
        for (i = 0; i < c->n_start_ip; i++) /* start_ip = auto: the caller fills in the address at send time */
            snprintf(s->ip[i], sizeof s->ip[i], "%s", c->start_ip[i]);
        s->n_ip = c->n_start_ip;
        if (c->start_security >= 0) {
            s->has_security = 1;
            s->security = (uint8_t)c->start_security;
        } else if (c->start_security == -1 && (c->start_security_always || sec >= IAP2_SEC_WPA3_TRANSITION)) {
            s->has_security = 1;
            s->security = (uint8_t)sec;
        }
    }
    s->port = c->start_port;
    snprintf(s->device_id, sizeof s->device_id, "%s", c->start_device_id);
    snprintf(s->public_key, sizeof s->public_key, "%s", c->start_public_key);
    snprintf(s->source_version, sizeof s->source_version, "%s", c->start_source_version);
    snprintf(s->sdk_version, sizeof s->sdk_version, "%s", c->start_sdk_version);
    snprintf(s->asset_id, sizeof s->asset_id, "%s", c->start_asset_id);
    s->asset_version = c->start_asset_version;
    if (c->start_mutual >= 0) {
        s->has_mutual = 1;
        s->mutual = (uint8_t)c->start_mutual;
    }
}

void wlcp_conf_session_link_params(const wlcp_conf *c, iap2_link_params *p)
{
    if (c->session_link_profile_bt)
        wlcp_conf_link_params(c, p);
    else
        iap2_link_wifi_params(p);
}

void wlcp_conf_link_params(const wlcp_conf *c, iap2_link_params *p)
{
    if (c->link_profile_driver)
        iap2_link_default_params(p);
    else
        iap2_link_bt_params(p);
    if (c->retrans_ms)
        p->retrans_ms = (uint16_t)c->retrans_ms;
    if (c->cumack_ms)
        p->cumack_ms = (uint16_t)c->cumack_ms;
    if (c->max_retrans)
        p->max_retrans = (uint8_t)c->max_retrans;
    if (c->max_outstanding)
        p->max_outstanding = (uint8_t)c->max_outstanding;
    if (c->max_cumack)
        p->max_cumack = (uint8_t)c->max_cumack;
}

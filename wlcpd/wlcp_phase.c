/* SPDX-License-Identifier: GPL-3.0-or-later
 * Phase state machine. See wlcp_phase.h. */
#include "wlcp_phase.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include "wl_file.h"
#include "wlcp_btphone.h"
#include "wlcp_log.h"
#include "wlcp_wifi_rt.h"

#define OUT_MAX 3000 /* largest control message we send: certificate (918) and identification (~600) */
#define GATE_POLL_MS 200
#define DUMP_BYTES 32

static const char *const PN[] = {"CLOSED",     "LINK_SYNC",  "IDENT_WAIT", "AUTH_WAIT",
                                 "WIFI_WAIT",  "AVAIL_WAIT", "START_SENT", "HANDOVER"};

const char *wlcp_phase_name(wlcp_phase p) { return PN[p]; }

/* Background uaputl polls (phone-gone, channel, join): an unreadable result backs off 2x, 4x, .. 16x the step (at most 32 s);
 * after WLCP_POLL_MAX_ERRS in a row the watch ends for this link. A "deferred" result (the loop round's uaputl time or its one
 * background slot was used, nothing ran) is not an error: the poll stays due for the next round. */
#define WLCP_POLL_MAX_ERRS 8u
static uint32_t poll_backoff(uint32_t step, unsigned errs)
{
    uint64_t b = (uint64_t)step << (errs < 4 ? errs : 4);
    return b > 32000u ? 32000u : (uint32_t)b;
}

static uint64_t uptime_ms(const wlcp_session *s) { return wl_clock_now_ms(&s->env.uptime); }

/* ---- state file of the session link (contract with airplayd and the HMI): "v=1",
 * "state=identified|authenticated|restarting|closed" (restarting: a detect sequence from the phone ended the live link and a new
 * one starts on the same connection),
 * "ts_ms=<uptime ms>", one per line, written through <path>.new and rename. No identifier in it (mode 0644). ---- */
/* 0 = written (or none wanted), else -1 */
static int state_write(wlcp_session *s, const char *state)
{
    const char *path = s->conf->session_state_path;
    char line[96];
    int len;
    if (s->transport != WLCP_TR_SESSION || !path[0])
        return 0;
    len = snprintf(line, sizeof line, "v=1\nstate=%s\nts_ms=%llu\n", state, (unsigned long long)uptime_ms(s));
    if (wl_file_replace(path, line, (size_t)len, 0644, WL_FILE_NOSYNC)) {
        wlcp_log(WL_WARN, "session state file not written (errno %d)", errno);
        return -1;
    }
    s->state_written = 1;
    wlcp_log(WL_DEBUG, "session state file: %s", state);
    return 0;
}

static void note(wlcp_session *s, const char *code)
{
    if (s->env.note)
        s->env.note(s->env.ctx, code);
}

/* ---- bt-phone identity file (contract with airplayd, see wlcp_btphone.h) ---- */
static void btp_write(wlcp_session *s)
{
    const char *path = s->conf->bt_phone_path;
    if (!path[0])
        return;
    if (wlcp_btphone_write(path, s->phone_bt, s->phone_id, uptime_ms(s), s->wifi_ts_have ? &s->wifi_ts : NULL,
                           s->mac_have ? s->phone_mac : NULL)) {
        if (!s->btp_warned) { /* once per link, not at every refresh */
            s->btp_warned = 1;
            wlcp_log(WL_WARN, "bt-phone file cannot be written");
        }
        return;
    }
    s->btp_warned = 0;
}

static void btp_auth_ok(wlcp_session *s)
{
    if (!s->conf->bt_phone_path[0] || s->transport == WLCP_TR_SESSION) /* Bluetooth duty only */
        return;
    s->btp_on = 1;
    wl_deadline_set(&s->btp_refresh, s->now, WLCP_BTPHONE_REFRESH_MS);
    btp_write(s);
}

/* 0x4E0E: parameter 0 = the phone's Bluetooth identifier, 1 = USB identifier (only the masked address is ever logged) */
static void btp_transport_id(wlcp_session *s, const iap2_msg_view *m)
{
    iap2_param p;
    char mask[WLCP_BTPHONE_BT_LEN + 1];
    s->phone_bt[0] = s->phone_id[0] = 0;
    if (iap2_param_find(m->params, m->params_len, 0, &p) == 1 && !wlcp_btphone_parse_bt(&p, s->phone_bt)) {
        char low[18];
        size_t i;
        for (i = 0; i < sizeof low; i++)
            low[i] = (char)(s->phone_bt[i] >= 'A' && s->phone_bt[i] <= 'F' ? s->phone_bt[i] + 32 : s->phone_bt[i]);
        wlcp_log_set_secret(WLCP_SECRET_PHONE_BT, s->phone_bt);
        wlcp_log_add_secret(low);
    } else
        s->phone_bt[0] = 0;
    if (iap2_param_find(m->params, m->params_len, 1, &p) == 1) {
        wlcp_btphone_clean_id(&p, s->phone_id);
        if (!strcmp(s->phone_id, "-"))
            s->phone_id[0] = 0;
        else
            wlcp_log_set_secret(WLCP_SECRET_PHONE_ID, s->phone_id);
    }
    wlcp_btphone_mask(s->phone_bt, mask);
    wlcp_log(WL_INFO, "bt-phone: phone Bluetooth address %s, USB identifier %s", mask, s->phone_id[0] ? "set (masked)" : "none");
    if (s->btp_on)
        btp_write(s);
}

/* Limits per phase (car visit 2, phone captures of 2026-11-16 and 2026-11-20): the phone asks for the Wi-Fi data only after the
 * user accepted the car on a first pairing (WIFI_WAIT gets its own, long limit), and it keeps the Bluetooth iAP2 link open during
 * the whole Wi-Fi start and re-asks for the Wi-Fi data on it (after 0x5703 there is no limit by default: closing the link there
 * would end what the phone is doing). */
static void set_limit(wlcp_session *s)
{
    unsigned ms;
    switch (s->phase) {
    case WP_LINK_SYNC: ms = s->conf->link_sync_timeout_ms; break;
    case WP_WIFI_WAIT:
    case WP_AVAIL_WAIT:
    case WP_START_SENT:
    case WP_HANDOVER:
        if (s->transport == WLCP_TR_SESSION) { /* the link lives as long as the AirPlay session: airplayd ends it */
            ms = 0;
            break;
        }
        ms = s->phase == WP_WIFI_WAIT ? s->conf->wifi_wait_timeout_ms
             : s->phase == WP_HANDOVER && s->conf->handover_close_ms ? s->conf->handover_close_ms
                                                                     : s->conf->keep_timeout_ms;
        break;
    default: ms = s->conf->phase_timeout_ms; break;
    }
    if (ms)
        wl_deadline_set(&s->limit, s->now, ms);
    else
        wl_deadline_clear(&s->limit);
}

static void enter(wlcp_session *s, wlcp_phase p, const char *why)
{
    if (s->phase == p)
        return;
    wlcp_log(WL_INFO, "phase %s -> %s (%s)", PN[s->phase], PN[p], why);
    s->phase = p;
    s->phase_at = s->now;
    set_limit(s);
}

static void want_close(wlcp_session *s, const char *why)
{
    if (s->close_reason)
        return;
    s->close_reason = why;
    s->btp_on = 0;
    wlcp_log(WL_WARN, "closing the link: %s (phase %s)", why, PN[s->phase]);
    s->phase = WP_CLOSED;
}

static void sendq_clear(wlcp_session *s)
{
    unsigned i;
    for (i = 0; i < WLCP_SENDQ; i++) {
        free(s->sendq[i]);
        s->sendq[i] = NULL;
    }
    s->sendq_head = s->sendq_cnt = 0;
}

/* Send what the window allows from the queue, in order. */
static void sendq_flush(wlcp_session *s)
{
    while (s->sendq_cnt && !s->close_reason && s->link_live) {
        unsigned i = s->sendq_head;
        int r = iap2_link_send_control(&s->link, s->sendq[i], s->sendq_len[i], s->now);
        if (r == IAP2_ERR_FULL)
            return;
        if (r < 0) {
            wlcp_log(WL_ERROR, "send of a queued message failed (link error %d)", r);
            want_close(s, "send failed");
            return;
        }
        free(s->sendq[i]);
        s->sendq[i] = NULL;
        s->sendq_head = (i + 1) % WLCP_SENDQ;
        s->sendq_cnt--;
    }
}

static void send_msg(wlcp_session *s, const uint8_t *m, size_t n, const char *what)
{
    int r = s->sendq_cnt ? IAP2_ERR_FULL : iap2_link_send_control(&s->link, m, n, s->now);
    if (r == IAP2_ERR_FULL) { /* window full: keep the order, send when the acknowledgements arrive */
        unsigned i = (s->sendq_head + s->sendq_cnt) % WLCP_SENDQ;
        if (s->sendq_cnt >= WLCP_SENDQ || !(s->sendq[i] = malloc(n))) {
            wlcp_log(WL_ERROR, "send queue full while sending %s", what);
            want_close(s, "send queue full");
            return;
        }
        memcpy(s->sendq[i], m, n);
        s->sendq_len[i] = n;
        s->sendq_cnt++;
        wlcp_log(WL_DEBUG, "queued %s (%u bytes, %u waiting)", what, (unsigned)n, s->sendq_cnt);
    } else if (r < 0) {
        wlcp_log(WL_ERROR, "send of %s failed (link error %d)", what, r);
        want_close(s, "send failed");
    } else {
        wlcp_log(WL_DEBUG, "tx %s (%u bytes)", what, (unsigned)n);
    }
}

static void advance(wlcp_session *s)
{
    if (s->phase == WP_IDENT_WAIT && s->ident_ok)
        enter(s, WP_AUTH_WAIT, "identification accepted");
    if (s->phase == WP_AUTH_WAIT && s->auth_ok)
        enter(s, WP_WIFI_WAIT, "authentication succeeded");
    if (s->phase == WP_WIFI_WAIT && s->wifi_sent)
        enter(s, WP_AVAIL_WAIT, "wifi configuration sent");
}

/* id is one the subscriptions add to the identification lists (wlcp_conf_validate) */
static int subs_id(uint16_t id)
{
    unsigned i;
    for (i = 0; i < 10; i++)
        if (iap2_subs_sent_ids[i] == id)
            return 1;
    for (i = 0; i < 5; i++)
        if (iap2_subs_recv_ids[i] == id)
            return 1;
    return id == IAP2_ID_ROUTE_MANEUVER_UPDATE || id == IAP2_ID_LANE_GUIDANCE;
}

static void drop_subs_ids(uint16_t *ids, unsigned *n)
{
    unsigned i, k = 0;
    for (i = 0; i < *n; i++)
        if (!subs_id(ids[i]))
            ids[k++] = ids[i];
    *n = k;
}

/* RouteGuidanceDisplayComponent on this transport: ident_route_guidance on the session link, ident_route_guidance_bt on Bluetooth */
static int rg_on(const wlcp_session *s)
{
    return s->transport == WLCP_TR_SESSION ? s->conf->ident_route_guidance : s->conf->ident_route_guidance_bt;
}

static void send_ident(wlcp_session *s)
{
    iap2_ident id;
    uint8_t out[OUT_MAX];
    int n;
    /* the route guidance component (and its ids) only on the transports it is enabled for, and not after a rejection */
    wlcp_conf_to_ident_rg(s->conf, &id, rg_on(s) && !s->subs_dropped);
    if (s->subs_dropped && !s->conf->sent_set && !s->conf->recv_set) {
        drop_subs_ids(id.sent, &id.n_sent);
        drop_subs_ids(id.recv, &id.n_recv);
    }
    /* wifi_component_name = @ssid: the wireless CarPlay component is named after the hotspot SSID (observed in a working
     * head-unit implementation). With wifi_source=uaputl it is read now; it is registered
     * with the log scrubber and never logged. A failed read keeps the configured name. */
    if (s->conf->wifi_comp_name_ssid && s->conf->wifi_from_uaputl) {
        char ssid[33], why[96];
        if (!wlcp_wifi_rt_ssid(s->conf, ssid, sizeof ssid, why, sizeof why)) {
            snprintf(id.wifi.name, sizeof id.wifi.name, "%s", ssid);
            wlcp_log(WL_INFO, "wireless component name: the hotspot SSID (masked)");
        } else
            wlcp_log(WL_WARN, "wireless component name: hotspot SSID not read (%s), the configured name is used", why);
        memset(ssid, 0, sizeof ssid);
    }
    n = iap2_ident_build(&id, out, sizeof out);
    memset(&id.wifi.name, 0, sizeof id.wifi.name);
    if (n < 0) {
        wlcp_log(WL_ERROR, "cannot build IdentificationInformation");
        want_close(s, "identification build failed");
        return;
    }
    s->ident_sent++;
    send_msg(s, out, (size_t)n, "IdentificationInformation");
}

static void log_rejected(const iap2_msg_view *m)
{
    const uint8_t *cur = m->params, *end = m->params + m->params_len;
    iap2_param p;
    char ids[160];
    size_t k = 0;
    int r;
    ids[0] = 0;
    while ((r = iap2_param_next(&cur, end, &p)) == 1) {
        int w = snprintf(ids + k, sizeof ids - k, " %u(len %u)", (unsigned)p.id, (unsigned)p.len);
        if (w < 0 || k + (size_t)w >= sizeof ids)
            break;
        k += (size_t)w;
    }
    /* assumption: each parameter of IdentificationRejected carries the id of a rejected IdentificationInformation parameter */
    wlcp_log(WL_ERROR, "IdentificationRejected: parameter ids rejected by the phone:%s%s", k ? ids : " (none given)",
             r < 0 ? " [malformed]" : "");
}

static const char *update_name(uint16_t id)
{
    switch (id) {
    case 0x4E09: return "DeviceInformationUpdate";
    case 0x4E0A: return "DeviceLanguageUpdate";
    case 0x4E0B: return "DeviceTimeUpdate";
    case 0x4E0C: return "DeviceUUIDUpdate";
    case 0x4E0D: return "WirelessCarPlayUpdate";
    case 0x4E0E: return "DeviceTransportIdentifierNotification";
    default: return NULL;
    }
}

/* The notes document only the ids and names of 0x4E09..0x4E0E, not their parameters: log the parameter structure (ids and
 * lengths, no values: the phone's addresses and UUIDs are identifiers) and nothing more. */
/* Metadata updates the phone sends after the subscription requests (send_subscriptions, wlcpd -m). Their values are song titles,
 * artists, street names, contact names and numbers: only the parameter structure is logged (ids and lengths; the groups of
 * NowPlayingUpdate and RouteGuidanceUpdate one level deep), never a value and never a byte dump. The first 5 of each kind are
 * logged, then every 200th with its count. */
static int meta_kind(uint16_t id)
{
    switch (id) {
    case 0x5001: return 0;
    case 0x5201: return 1;
    case IAP2_ID_ROUTE_MANEUVER_UPDATE: return 2;
    case 0xAE01: return 3;
    case 0x4158: return 4;
    case 0x4155: return 5;
    case IAP2_ID_LANE_GUIDANCE: return 6;
    default: return -1;
    }
}

static const char *const meta_names[WLCP_META_KINDS] = {"NowPlayingUpdate",     "RouteGuidanceUpdate",  "RouteGuidanceManeuverUpdate",
                                                        "PowerUpdate",          "CommunicationsUpdate", "CallStateUpdate",
                                                        "LaneGuidanceInformation"};

static size_t meta_structure(const uint8_t *p, size_t len, int depth, char *out, size_t cap)
{
    const uint8_t *cur = p, *end = p + len;
    iap2_param q;
    size_t k = 0;
    int r, w;
    out[0] = 0;
    while ((r = iap2_param_next(&cur, end, &q)) == 1) {
        w = snprintf(out + k, cap - k, " %u:%u", (unsigned)q.id, (unsigned)q.len);
        if (w < 0 || k + (size_t)w >= cap)
            return k;
        k += (size_t)w;
        /* a group is a parameter whose payload is a complete parameter list: shown in braces, one level only */
        if (depth == 0 && q.len >= 4) {
            const uint8_t *c2 = q.data, *e2 = q.data + q.len;
            iap2_param q2;
            int r2;
            while ((r2 = iap2_param_next(&c2, e2, &q2)) == 1)
                ;
            if (r2 == 0 && c2 == e2) {
                char sub[160];
                meta_structure(q.data, q.len, 1, sub, sizeof sub);
                w = snprintf(out + k, cap - k, "{%s }", sub);
                if (w < 0 || k + (size_t)w >= cap)
                    return k;
                k += (size_t)w;
            }
        }
    }
    if (r < 0 && k + 12 < cap) {
        memcpy(out + k, " [malformed]", 13);
        k += 12;
    }
    return k;
}

static void log_meta(wlcp_session *s, const iap2_msg_view *m, int kind)
{
    char st[400], comp[32];
    unsigned n = ++s->meta_n[kind];
    iap2_param p;
    uint16_t cid;
    if (n > 5 && n % 200)
        return;
    meta_structure(m->params, m->params_len, 0, st, sizeof st);
    comp[0] = 0;
    /* route guidance (kinds 1, 2, 6): parameter 0 is the display component id, a number we chose, not a value of the route */
    if ((kind == 1 || kind == 2 || kind == 6) && iap2_param_find(m->params, m->params_len, 0, &p) == 1 && !iap2_param_u16(&p, &cid))
        snprintf(comp, sizeof comp, ", component %u", (unsigned)cid);
    wlcp_log(WL_INFO, "metadata 0x%04x %s #%u%s, %u bytes, params (id:len, values never logged)%s", m->id, meta_names[kind], n, comp,
             (unsigned)m->params_len, st[0] ? st : " none");
}

static void log_update(wlcp_session *s, const iap2_msg_view *m, const char *name)
{
    const uint8_t *cur = m->params, *end = m->params + m->params_len;
    iap2_param p;
    char ids[160];
    size_t k = 0;
    int r;
    ids[0] = 0;
    while ((r = iap2_param_next(&cur, end, &p)) == 1) {
        int w = snprintf(ids + k, sizeof ids - k, " %u:%u", (unsigned)p.id, (unsigned)p.len);
        if (w < 0 || k + (size_t)w >= sizeof ids)
            break;
        k += (size_t)w;
    }
    s->n_updates++;
    wlcp_log(WL_INFO, "phone update 0x%04x %s, params (id:len)%s%s", m->id, name, k ? ids : " none", r < 0 ? " [malformed]" : "");
    if (m->id == IAP2_ID_WIRELESS_CARPLAY_UPDATE) {
        int av;
        if (!iap2_wireless_update_parse(m, &av)) {
            s->wireless_update = av;
            wlcp_log(WL_INFO, "WirelessCarPlayUpdate: %s", av ? "available" : "unavailable");
        }
    }
}

static void join_start(wlcp_session *s);

static void send_wifi_cfg(wlcp_session *s, const char *what)
{
    uint8_t out[OUT_MAX];
    iap2_wifi_cfg w;
    int n;
    if (s->conf->wifi_from_uaputl) {
        char why[96];
        if (wlcp_wifi_rt_read(s->conf, &w, why, sizeof why)) {
            /* no fallback to the static values: they may be stale; the session stays open and the phone may ask again */
            wlcp_log(WL_WARN, "wifi configuration not sent, uaputl read failed (%s)", why);
            return;
        }
        s->rt_wifi = w;
        s->rt_have = 1;
    } else
        wlcp_conf_to_wifi(s->conf, &w);
    n = iap2_wifi_build_reply(&w, out, sizeof out);
    if (n < 0) {
        memset(&w, 0, sizeof w);
        want_close(s, "wifi reply build failed");
        return;
    }
    send_msg(s, out, (size_t)n, what);
    s->wifi_sent = 1;
    if (s->conf->wifi_from_uaputl) {
        /* uap0 can be up with its address while the hotspot is switched off in the car's menu: whether it has an IPv4 address
         * is logged as yes/no only, never the address */
        int ip = wlcp_if_has_ipv4(WLCP_HOTSPOT_IF);
        wlcp_log(WL_INFO, "wifi configuration sent (ssid and passphrase masked), security %u, channel %u, " WLCP_HOTSPOT_IF
                          " IPv4 address %s",
                 (unsigned)w.security, (unsigned)w.channel, ip > 0 ? "yes" : ip == 0 ? "no" : "unknown");
    } else
        wlcp_log(WL_INFO, "wifi configuration sent (ssid and passphrase masked), security %u, channel %u", (unsigned)w.security,
                 (unsigned)w.channel);
    memset(out, 0, sizeof out);
    memset(&w, 0, sizeof w);
    if (s->transport == WLCP_TR_SESSION) /* the pairing window and the join watch belong to the Bluetooth hand-over */
        return;
    if (!s->wifi_ts_have) { /* the pairing window of airplayd runs from the first reply on this link (once per handover) */
        s->wifi_ts = uptime_ms(s);
        s->wifi_ts_have = 1;
        if (s->btp_on)
            btp_write(s);
    }
    join_start(s);
}

/* Hotspot join watch (pitfall seen by another team on this unit family: uap0 can look up and running while the hotspot is
 * switched off in the car's menu; the phone then never joins). With wifi_source=uaputl and wifi_join_watch_ms > 0, after the Wi-Fi
 * reply the station count (uaputl sta_list, only "Number of STA = N") is read every wifi_chan_poll_ms for at most
 * wifi_join_watch_ms: a rise above the count at the reply is logged once, none gives one warning. Nothing else is done. */
/* the next read of the station count ms from now, the last one at the end of the watch */
static void join_poll_in(wlcp_session *s, unsigned ms)
{
    wl_deadline end;
    wl_deadline_set(&end, s->join_start, s->conf->wifi_join_watch_ms);
    wl_deadline_set(&s->join_poll, s->now, ms);
    if (end.at_ms < s->join_poll.at_ms)
        s->join_poll = end;
}
/* station count, and the station MACs as the reference set (join_macs, complete only when every station had a readable address) */
static int join_read(wlcp_session *s, unsigned *n, char *why, size_t whycap)
{
    unsigned nm = 0;
    int r = wlcp_wifi_rt_station_macs(s->conf, n, s->join_macs, 16, &nm, why, whycap);
    s->join_nmacs = r ? 0 : nm;
    s->join_macs_ok = !r && nm == *n;
    return r;
}

/* Binding (review B-R2): after the reply, exactly one station that was not on the hotspot before and the count up by one: its MAC
 * goes into the bt-phone file as mac=, airplayd then pairs only that client. Once per link; never logged. */
static void join_bind(wlcp_session *s, unsigned n, uint8_t (*macs)[6], unsigned nm)
{
    unsigned i, j, fresh = 0, k = 0;
    if (s->mac_have || !s->conf->bt_phone_path[0])
        return;
    if (!s->join_macs_ok || nm != n || n != s->join_base + 1) {
        wlcp_log(WL_INFO, "pairing window not bound to a hotspot MAC (station list not clear: %u stations before, %u now)",
                 s->join_base, n);
        return;
    }
    for (i = 0; i < nm; i++) {
        int seen = 0;
        for (j = 0; j < s->join_nmacs; j++)
            seen |= !memcmp(macs[i], s->join_macs[j], 6);
        if (!seen) {
            fresh++;
            k = i;
        }
    }
    if (fresh != 1) {
        wlcp_log(WL_INFO, "pairing window not bound to a hotspot MAC (%u new stations)", fresh);
        return;
    }
    memcpy(s->phone_mac, macs[k], 6);
    s->mac_have = 1;
    {
        char up[18], low[18];
        snprintf(up, sizeof up, "%02X:%02X:%02X:%02X:%02X:%02X", macs[k][0], macs[k][1], macs[k][2], macs[k][3], macs[k][4], macs[k][5]);
        snprintf(low, sizeof low, "%02x:%02x:%02x:%02x:%02x:%02x", macs[k][0], macs[k][1], macs[k][2], macs[k][3], macs[k][4], macs[k][5]);
        wlcp_log_add_secret(up);
        wlcp_log_add_secret(low);
        memset(up, 0, sizeof up);
        memset(low, 0, sizeof low);
    }
    wlcp_log(WL_INFO, "pairing window bound to the new hotspot station (MAC in the bt-phone file only)");
    if (s->btp_on)
        btp_write(s);
    if (s->conf->phone_gone_path[0] && s->conf->wifi_from_uaputl) {
        memcpy(s->gone_mac, macs[k], 6);
        s->gone_on = 1;
        s->gone_fired = 0;
        s->gone_miss = s->gone_errs = s->gone_write_errs = 0;
        wl_deadline_set(&s->gone_poll, s->now, 2u * s->conf->wifi_chan_poll_ms);
        unlink(s->conf->phone_gone_path); /* a notice of an earlier phone is not for this one */
        wlcp_log(WL_INFO, "phone-gone watch on: the bound station is looked for every %u ms", 2u * s->conf->wifi_chan_poll_ms);
    }
}

/* writes phone_gone_path (v=1, ts_ms = uptime: a new value each time, mac = the station that left, for airplayd to compare with
   its session's phone; the file is 0600, the MAC never goes into a log) through a temporary file. 0 = written, else -1 */
static int gone_write(wlcp_session *s)
{
    char line[96];
    int len, bad;
    const uint8_t *m = s->gone_mac;
    len = snprintf(line, sizeof line, "v=1\nts_ms=%llu\nmac=%02x:%02x:%02x:%02x:%02x:%02x\n", (unsigned long long)uptime_ms(s),
                   m[0], m[1], m[2], m[3], m[4], m[5]);
    bad = wl_file_replace(s->conf->phone_gone_path, line, (size_t)len, 0600, WL_FILE_NOSYNC);
    memset(line, 0, sizeof line);
    if (bad) {
        wlcp_log(WL_WARN, "phone-gone file not written (errno %d)", errno);
        return -1;
    }
    wlcp_log(WL_INFO, "%s", "the bound station left the hotspot: phone-gone written (airplayd ends the session of that phone)");
    note(s, "E_PHONE_GONE");
    return 0;
}

#define GONE_MAX_ERRS 8u
/* failed writes of the notice until it is given up: airplayd also ends a session whose phone's MAC it does not know yet, so a
   notice that comes much too late could end a new connection */
#define GONE_MAX_WRITE_ERRS 3u
int wlcp_gone_poll(wlcp_session *s, uint64_t now)
{
    unsigned n = 0, nm = 0, i;
    uint8_t macs[16][6];
    char why[96];
    int seen = 0;
    uint32_t step = 2u * s->conf->wifi_chan_poll_ms;
    s->now = now;
    if (!s->gone_on)
        return -1;
    if (s->gone_next) { /* the run just ended: the wait starts now, so uaputl never runs back to back */
        wl_deadline_set(&s->gone_poll, now, s->gone_next);
        s->gone_next = 0;
    }
    if (wl_deadline_waiting(&s->gone_poll, now))
        return wl_deadline_left_ms(&s->gone_poll, now);
    if (!wlcp_wifi_rt_bg_claim())
        return 0; /* another watch ran uaputl this round: next round */
    if (wlcp_wifi_rt_station_macs(s->conf, &n, macs, 16, &nm, why, sizeof why) || nm != n) {
        uint32_t back;
        memset(macs, 0, sizeof macs);
        if (wlcp_wifi_rt_deferred())
            return 0; /* nothing ran: still due, next round */
        back = step << (++s->gone_errs < 5 ? s->gone_errs : 5); /* 2x, 4x, .. 32x the step, at most 32 s */
        if (s->gone_errs >= GONE_MAX_ERRS) {
            s->gone_on = 0;
            memset(s->gone_mac, 0, sizeof s->gone_mac);
            wlcp_log(WL_WARN, "phone-gone watch ended: the station list was not readable %u times in a row", GONE_MAX_ERRS);
            return -1;
        }
        s->gone_next = back > 32000u ? 32000u : back;
        return -2; /* the caller calls again with a fresh clock (uaputl may have taken uaputl_timeout_ms) */
    }
    s->gone_errs = 0;
    s->gone_next = step;
    for (i = 0; i < nm; i++)
        seen |= !memcmp(macs[i], s->gone_mac, 6);
    memset(macs, 0, sizeof macs);
    if (seen) {
        s->gone_miss = s->gone_write_errs = 0;
        if (s->gone_fired) {
            s->gone_fired = 0;
            wlcp_log(WL_INFO, "%s", "the bound phone is back on the hotspot: phone-gone watch armed again");
        }
    } else if (!s->gone_fired && s->gone_write_errs < GONE_MAX_WRITE_ERRS && ++s->gone_miss >= s->conf->phone_gone_misses) {
        if (gone_write(s) == 0) {
            s->gone_fired = 1;
            s->gone_miss = s->gone_write_errs = 0;
        } else if (++s->gone_write_errs == GONE_MAX_WRITE_ERRS) /* until then the next list without the phone tries again */
            wlcp_log(WL_WARN, "phone-gone given up after %u failed writes: airplayd ends the session at its idle timeout",
                     GONE_MAX_WRITE_ERRS);
    }
    return -2;
}

static void join_start(wlcp_session *s)
{
    unsigned n;
    char why[96];
    if (!s->conf->wifi_from_uaputl || !s->conf->wifi_join_watch_ms || s->join_on)
        return;
    s->join_on = 1;
    s->join_errs = 0;
    s->join_start = s->now;
    join_poll_in(s, s->conf->wifi_chan_poll_ms);
    s->join_have_base = !join_read(s, &n, why, sizeof why);
    s->join_base = s->join_have_base ? n : 0;
    if (s->join_have_base)
        wlcp_log(WL_INFO, "hotspot stations at the Wi-Fi reply: %u (watching up to %u ms for the phone to join)", n,
                 s->conf->wifi_join_watch_ms);
    else
        wlcp_log(WL_INFO, "hotspot station count not read at the Wi-Fi reply (%s); watching up to %u ms", why,
                 s->conf->wifi_join_watch_ms);
}
/* visit 5 (cable unplugged while the phone was asked to switch): a re-sent 0x4301 watches the hotspot again from now, against the
 * station count read then */
static void join_restart(wlcp_session *s)
{
    if (!s->conf->wifi_from_uaputl || !s->conf->wifi_join_watch_ms)
        return;
    s->join_on = 0;
    join_start(s);
}

/* Re-send of 0x4301 when no new station joined the hotspot within start_join_retry_ms after it (visit 5: the phone still on the
 * cable when it came, then unplugged; it never joined and the Bluetooth link stayed in HANDOVER for 74 s). The Bluetooth link is
 * kept (forcing a new Bluetooth handshake makes the iPhone refuse the car for minutes); the re-send goes through the same gates
 * as the first one (receiver listening, wired iPhone, channel). Not while airplayd's session file shows a session offered or up
 * (aps_id, see aps_watch): a phone that joined the hotspot before the Wi-Fi reply is no new station, but its live session must not
 * get 0x4301 again (review of 2c72e71); a session that ends without RECORD is aps_watch's case. A session that reached RECORD
 * sets joined (aps_watch), so its end brings no re-send from here either. Returns ms until it is due, -1 when nothing to watch. */
static int join_retry(wlcp_session *s, uint64_t now)
{
    wl_deadline retry;
    if (s->transport != WLCP_TR_BT || s->phase != WP_HANDOVER || s->start_sent != 1 || s->joined || s->start_resend_pending ||
        s->aps_id[0] ||
        !s->conf->start_join_retry_ms || s->join_retries >= s->conf->start_join_retries || !s->conf->wifi_from_uaputl ||
        !s->conf->wifi_join_watch_ms || s->join_errs >= WLCP_POLL_MAX_ERRS || s->close_reason)
        return -1;   /* (an unreadable station list cannot tell a joined phone from a missing one: no re-send then) */
    wl_deadline_set(&retry, s->start_sent_at, s->conf->start_join_retry_ms);
    if (wl_deadline_waiting(&retry, now))
        return wl_deadline_left_ms(&retry, now);
    s->join_retries++;
    s->start_resend_pending = 1;
    s->start_resend_why = "join";
    s->start_hold = 0;
    wlcp_log(WL_INFO, "no new hotspot station %u ms after CarPlayStartSession: it is sent once more (the Bluetooth link is kept)",
             (unsigned)wl_elapsed_ms(now, s->start_sent_at));
    return 0;
}

/* Re-send of 0x4301 when an AirPlay session of airplayd ends without RECORD while this Bluetooth link waits in HANDOVER (car
 * 2026-12-17, 3 of 4 boots: the iPhone joined the hotspot before the Bluetooth handshake, opened the AirPlay session after 0x4301,
 * pair-verify, SETUP, /info, then stayed silent and closed it ~10 s later without RECORD; the Bluetooth link stayed in HANDOVER and
 * only the no-new-station rule above brought it back, 20 s after 0x4301). The signal is airplayd's session file (IPC.md "Session
 * file": offered after SETUP, up after RECORD, removed when the session ends), read every WLCP_APS_POLL_MS through env.ap_session.
 * A session seen without RECORD that is gone again -> 0x4301 once more start_resend_on_session_end_ms later, unless a new session
 * shows first; a session that had RECORD ends the normal way. Counted with the join re-sends (start_join_retries per link), the
 * Bluetooth link kept, through the same gates. Returns ms until it wants the next call, -1 = nothing to watch, 0 = a re-send is
 * now pending. */
static int aps_watch(wlcp_session *s, uint64_t now)
{
    char id[WLCP_APS_ID];
    int st, next;
    if (s->transport != WLCP_TR_BT || s->phase != WP_HANDOVER || s->start_sent != 1 || s->close_reason || !s->env.ap_session ||
        !s->conf->start_resend_on_session_end_ms) {
        wl_deadline_clear(&s->aps_resend);
        return -1;
    }
    if (!wl_deadline_waiting(&s->aps_poll, now)) {
        wl_deadline_set(&s->aps_poll, now, WLCP_APS_POLL_MS);
        st = s->env.ap_session(s->env.ctx, id, sizeof id);
        if (st < 0) { /* keep what was known; a damaged file says nothing about the end of a session */
            if (++s->aps_errs == 3)
                wlcp_log(WL_WARN, "%s", "AirPlay session file unreadable 3 times in a row (the re-send at a session without RECORD "
                                        "waits for a readable one)");
        } else {
            s->aps_errs = 0;
            if (st > 0) {
                if (strcmp(id, s->aps_id)) {
                    if (s->aps_resend.armed) {
                        wl_deadline_clear(&s->aps_resend);
                        wlcp_log(WL_INFO, "%s", "a new AirPlay session came before the re-send: CarPlayStartSession is not sent again");
                    }
                    snprintf(s->aps_id, sizeof s->aps_id, "%s", id);
                    s->aps_up = 0;
                    wlcp_log(WL_DEBUG, "AirPlay session %s seen in HANDOVER (%s)", s->aps_id, st == 2 ? "up" : "offered");
                }
                if (st == 2 && !s->aps_up) {
                    s->aps_up = 1;
                    /* a session that reached RECORD means the phone is on the hotspot: the link counts as joined, so the
                       no-new-station rule (join_retry) never sends 0x4301 again after that session ends */
                    s->joined = 1;
                    wlcp_log(WL_DEBUG, "AirPlay session %s up (RECORD): the link counts as joined", s->aps_id);
                }
            } else if (s->aps_id[0]) {
                if (!s->aps_up) {
                    s->aps_end_at = now;
                    wl_deadline_set(&s->aps_resend, now, s->conf->start_resend_on_session_end_ms);
                    wlcp_log(WL_INFO, "AirPlay session %s ended without RECORD while the Bluetooth link waits in HANDOVER: "
                                      "CarPlayStartSession is sent again in %u ms unless a new session comes first",
                             s->aps_id, s->conf->start_resend_on_session_end_ms);
                } else
                    wlcp_log(WL_DEBUG, "AirPlay session %s ended after RECORD: no re-send", s->aps_id);
                s->aps_id[0] = 0;
                s->aps_up = 0;
            }
        }
    }
    next = wl_deadline_left_ms(&s->aps_poll, now);
    if (!wl_deadline_due(&s->aps_resend, now))
        return wl_sooner_ms(next, wl_deadline_left_ms(&s->aps_resend, now));
    wl_deadline_clear(&s->aps_resend);
    if (s->start_resend_pending)
        wlcp_log(WL_INFO, "%s", "AirPlay session without RECORD: a re-send of CarPlayStartSession is already pending");
    else if (s->join_retries >= s->conf->start_join_retries)
        wlcp_log(WL_INFO, "AirPlay session without RECORD: CarPlayStartSession not sent again, the %u re-sends of this link "
                          "(start_join_retries) are used up", s->conf->start_join_retries);
    else {
        s->join_retries++;
        s->start_resend_pending = 1;
        s->start_resend_why = "session";
        s->start_hold = 0;
        wlcp_log(WL_INFO, "AirPlay session ended without RECORD %u ms ago and no new one came: CarPlayStartSession is sent once "
                          "more (the Bluetooth link is kept)", (unsigned)wl_elapsed_ms(now, s->aps_end_at));
        return 0;
    }
    return next;
}

/* an unreadable station list during the join watch: back off, give up after WLCP_POLL_MAX_ERRS; 1 = the watch ended */
static int join_fail(wlcp_session *s, const char *why)
{
    if (wlcp_wifi_rt_deferred()) { /* nothing ran: try again next round */
        wl_deadline_set(&s->join_poll, s->now, 0);
        return 0;
    }
    wlcp_log(WL_DEBUG, "hotspot station count not read (%s)", why);
    if (++s->join_errs >= WLCP_POLL_MAX_ERRS) {
        wlcp_log(WL_WARN, "hotspot join watch ended: the station list was not readable %u times in a row", WLCP_POLL_MAX_ERRS);
        s->join_on = 0;
        return 1;
    }
    join_poll_in(s, poll_backoff(s->conf->wifi_chan_poll_ms, s->join_errs));
    return 0;
}
static void join_poll(wlcp_session *s)
{
    unsigned n;
    char why[96];
    uint8_t macs[16][6];
    unsigned nm = 0;
    if (!wlcp_wifi_rt_bg_claim()) { /* another watch ran uaputl this round */
        wl_deadline_set(&s->join_poll, s->now, 0);
        return;
    }
    join_poll_in(s, s->conf->wifi_chan_poll_ms);
    if (!s->join_have_base) { /* the count at the reply was not read: the first count read is the reference */
        if (!join_read(s, &n, why, sizeof why)) {
            s->join_have_base = 1;
            s->join_base = n;
            s->join_errs = 0;
            wlcp_log(WL_DEBUG, "hotspot stations: %u (reference)", n);
        } else if (join_fail(s, why))
            return;
    } else if (!wlcp_wifi_rt_station_macs(s->conf, &n, macs, 16, &nm, why, sizeof why)) {
        s->join_errs = 0;
        if (n > s->join_base) {
            wlcp_log(WL_INFO, "phone joined the hotspot (%u stations)", n);
            join_bind(s, n, macs, nm);
            s->joined = 1;
            memset(macs, 0, sizeof macs);
            s->join_on = 0;
            return;
        }
        memset(macs, 0, sizeof macs);
    } else if (join_fail(s, why))
        return;
    if (wl_elapsed_ms(s->now, s->join_start) >= s->conf->wifi_join_watch_ms) {
        wlcp_log(WL_WARN, "no new station on the hotspot within %u s after the Wi-Fi reply: check that 'WLAN hotspot' is switched "
                          "on in the car's menu",
                 (s->conf->wifi_join_watch_ms + 999) / 1000);
        s->join_on = 0;
    }
}

/* Hotspot channel watch (pitfall seen by another team on this unit family: the hotspot follows the radio's Wi-Fi uplink and its
 * channel can move ~15 s after start; a phone given the old channel drops off the hotspot, and forcing a new Bluetooth handshake
 * makes the iPhone refuse the car for minutes). With wifi_source=uaputl and wifi_chan_settle_ms > 0 the live channel is read every
 * wifi_chan_poll_ms while the session is open, and 0x5702 is answered only once the channel has been unchanged for
 * wifi_chan_settle_ms (at the latest after wifi_chan_max_wait_ms, with a warning). The Bluetooth link is never dropped for it. */
/* Channel history of the hotspot for the whole daemon run (V5-7, visit 4: the 8 s settle restarted at every Bluetooth link even
 * when the hotspot had been on the same channel for minutes). Every successful read updates it; a session's first read that
 * finds the same channel takes over the time since when it has been unchanged, so the settle rule counts from then. Between
 * sessions the channel is read by wlcp_chan_idle_poll until the uptime rule holds and the channel was stable for the settle
 * time once (so the first phone after an ignition does not wait either); after that only sessions read it. */
static struct {
    int have, idle_done;
    unsigned ch, errs;
    uint64_t since;
    wl_deadline poll; /* unarmed = at once */
} G_CHAN;
static void chan_note(uint64_t now, unsigned ch)
{
    if (!G_CHAN.have || G_CHAN.ch != ch) {
        G_CHAN.have = 1;
        G_CHAN.ch = ch;
        G_CHAN.since = now;
    }
}
static int chan_watch_on(const wlcp_session *s)
{
    return s->transport == WLCP_TR_BT && s->conf->wifi_from_uaputl && s->conf->wifi_chan_settle_ms && !s->chan_off;
}
/* The gate is also on for the uptime rule alone (wifi_chan_min_uptime_ms): the hotspot follows the radio's Wi-Fi uplink, which
 * can settle ~15 s after the unit start, no matter when the phone connected. */
/* Not on the session link: the phone is already on the hotspot there, and the 0x5703 values are read live anyway. */
static int gate_on(const wlcp_session *s)
{
    return s->transport == WLCP_TR_BT && s->conf->wifi_from_uaputl &&
           (s->conf->wifi_chan_settle_ms || s->conf->wifi_chan_min_uptime_ms);
}
static int uptime_reached(const wlcp_session *s)
{
    return !s->conf->wifi_chan_min_uptime_ms || uptime_ms(s) >= s->conf->wifi_chan_min_uptime_ms;
}
/* The uptime rule only stands for "the uplink may still join a network and move the channel". The guard switches the radio's Wi-Fi
 * client off while WL runs (unit/wlcp-guard.sh, client Wi-Fi) and leaves wifi_chan_uptime_skip_file behind once it has: with no
 * uplink nothing is left that moves the hotspot channel, so the uptime rule is skipped and the settle rule alone decides (the
 * channel unchanged for wifi_chan_settle_ms). Only with the settle rule on: it still catches a channel that moves anyway, and a move
 * after the reply re-sends 0x4301 (start_resend_on_chan) as before. */
static int client_off(const wlcp_session *s)
{
    return s->conf->wifi_chan_settle_ms && s->conf->wifi_chan_uptime_skip_file[0] &&
           access(s->conf->wifi_chan_uptime_skip_file, F_OK) == 0;
}
static int uptime_ok(const wlcp_session *s)
{
    return uptime_reached(s) || client_off(s);
}
/* open = the system uptime rule holds AND (no settle rule OR the channel was unchanged for wifi_chan_settle_ms) */
static int chan_settled(const wlcp_session *s)
{
    if (!uptime_ok(s))
        return 0;
    return !s->conf->wifi_chan_settle_ms || (s->chan_have && wl_elapsed_ms(s->now, s->chan_since) >= s->conf->wifi_chan_settle_ms);
}
static void chan_poll(wlcp_session *s)
{
    unsigned ch;
    char why[96];
    if (!wlcp_wifi_rt_bg_claim()) { /* another watch ran uaputl this round: next round */
        wl_deadline_set(&s->chan_poll, s->now, 0);
        return;
    }
    wl_deadline_set(&s->chan_poll, s->now, s->conf->wifi_chan_poll_ms);
    if (wlcp_wifi_rt_channel(s->conf, &ch, why, sizeof why)) {
        if (wlcp_wifi_rt_deferred()) {
            wl_deadline_set(&s->chan_poll, s->now, 0);
            return;
        }
        wlcp_log(WL_DEBUG, "hotspot channel not read (%s)", why);
        if (++s->chan_errs >= WLCP_POLL_MAX_ERRS) {
            /* the gate then waits for wifi_chan_max_wait_ms and answers anyway (with its warning), as for a moving channel */
            s->chan_off = 1;
            s->chan_have = 0;
            wlcp_log(WL_WARN, "hotspot channel watch ended: the channel was not readable %u times in a row (held replies go out "
                              "after wifi_chan_max_wait_ms)",
                     WLCP_POLL_MAX_ERRS);
            return;
        }
        wl_deadline_set(&s->chan_poll, s->now, poll_backoff(s->conf->wifi_chan_poll_ms, s->chan_errs));
        return;
    }
    s->chan_errs = 0;
    if (!s->chan_have || ch != s->chan_last) {
        if (s->start_sent == 1 && s->start_chan && ch != s->start_chan && s->conf->start_resend_on_chan && !s->start_resent &&
            !s->start_resend_pending) {
            /* observed in a working head-unit implementation: 0x4301 is sent again with the
             * new channel, without dropping the Bluetooth link. Once per link here, through the same channel gate. */
            s->start_resend_pending = 1;
            s->start_resend_why = "channel";
            s->start_hold = 0;
            wlcp_log(WL_INFO, "hotspot channel moved after CarPlayStartSession: it is sent once more when the channel is stable "
                              "(the Bluetooth link is kept)");
        }
        chan_note(s->now, ch);
        if (s->chan_have && s->wifi_sent)
            wlcp_log(WL_WARN, "hotspot channel moved from %u to %u after the Wi-Fi reply (the Bluetooth link is kept)", s->chan_last, ch);
        else if (s->chan_have)
            wlcp_log(WL_INFO, "hotspot channel moved from %u to %u", s->chan_last, ch);
        else if (s->now > G_CHAN.since)
            wlcp_log(WL_INFO, "hotspot channel %u (unchanged for %u ms)", ch, (unsigned)wl_elapsed_ms(s->now, G_CHAN.since));
        else
            wlcp_log(WL_INFO, "hotspot channel %u", ch);
        s->chan_last = ch;
        s->chan_since = G_CHAN.since;
        s->chan_have = 1;
    } else
        chan_note(s->now, ch);
}

int wlcp_chan_idle_poll(wlcp_session *s, uint64_t now)
{
    unsigned ch;
    char why[96];
    if (G_CHAN.idle_done || s->transport != WLCP_TR_BT || !s->conf->wifi_from_uaputl || !s->conf->wifi_chan_settle_ms ||
        s->phase != WP_CLOSED)
        return -1;
    s->now = now;
    if (G_CHAN.have && uptime_ok(s) && wl_elapsed_ms(now, G_CHAN.since) >= s->conf->wifi_chan_settle_ms) {
        G_CHAN.idle_done = 1;
        wlcp_log(WL_INFO, "hotspot channel %u stable for %u ms: a phone gets its Wi-Fi reply without the settle wait while it stays",
                 G_CHAN.ch, (unsigned)wl_elapsed_ms(now, G_CHAN.since));
        return -1;
    }
    if (wl_deadline_waiting(&G_CHAN.poll, now))
        return wl_deadline_left_ms(&G_CHAN.poll, now);
    if (!wlcp_wifi_rt_bg_claim())
        return 0;
    if (wlcp_wifi_rt_channel(s->conf, &ch, why, sizeof why)) {
        if (wlcp_wifi_rt_deferred())
            return 0;
        if (++G_CHAN.errs >= WLCP_POLL_MAX_ERRS) {
            G_CHAN.idle_done = 1;
            wlcp_log(WL_WARN, "hotspot channel not readable %u times in a row before any phone: the settle rule runs per link", G_CHAN.errs);
            return -1;
        }
        wl_deadline_set(&G_CHAN.poll, now, poll_backoff(s->conf->wifi_chan_poll_ms, G_CHAN.errs));
        return -2;
    }
    G_CHAN.errs = 0;
    if (!G_CHAN.have || G_CHAN.ch != ch)
        wlcp_log(WL_DEBUG, "hotspot channel %u (no phone yet)", ch);
    chan_note(now, ch);
    wl_deadline_set(&G_CHAN.poll, now, s->conf->wifi_chan_poll_ms);
    return -2;
}
static void request_wifi_cfg(wlcp_session *s, const char *what)
{
    if (gate_on(s) && !chan_settled(s)) {
        if (!s->wifi_pending) {
            s->wifi_pending = 1;
            s->wifi_pending_at = s->now;
            s->wifi_pending_what = what;
            if (!uptime_ok(s))
                wlcp_log(WL_INFO, "wifi request held: system uptime %u ms is below wifi_chan_min_uptime_ms %u (the hotspot channel can "
                                  "still move)%s",
                         (unsigned)uptime_ms(s), s->conf->wifi_chan_min_uptime_ms,
                         s->conf->wifi_chan_settle_ms ? ", and until the channel is stable" : "");
            else
                wlcp_log(WL_INFO, "wifi request held until the hotspot channel is stable for %u ms", s->conf->wifi_chan_settle_ms);
        }
        return;
    }
    s->wifi_pending = 0;
    if (gate_on(s) && !uptime_reached(s))
        wlcp_log(WL_INFO, "wifi reply at system uptime %u ms, before wifi_chan_min_uptime_ms %u: the radio's Wi-Fi client is off "
                          "(%s) and the hotspot channel was stable for %u ms",
                 (unsigned)uptime_ms(s), s->conf->wifi_chan_min_uptime_ms, s->conf->wifi_chan_uptime_skip_file,
                 (unsigned)wl_elapsed_ms(s->now, s->chan_since));
    send_wifi_cfg(s, what);
}

/* ---- CarPlayStartSession ---- */

#define WIRED_POLL_MS 500
enum { SL_WIRED = 1, SL_QUIET = 2, SL_CHAN = 4, SL_CHAN_LATE = 8, SL_RT = 16, SL_IP = 32, SL_UPTIME = 64 };

static void hold_log(wlcp_session *s, unsigned bit, int level, const char *msg, unsigned a, unsigned b)
{
    if (s->start_logged & bit)
        return;
    s->start_logged |= bit;
    wlcp_log(level, msg, a, b);
}

/* Wired-iPhone guard (start_block_wired = auto): observed in a working head-unit implementation, 0x4301 is not sent while a wired iPhone is present (device node, /fs entry, PPS device object with the Apple vendor
 * id) and for 10 s after one was last seen. Only the kind of evidence is logged, never a name or content. */
static int wired_hold(wlcp_session *s)
{
    int k;
    if (!s->conf->start_block_wired)
        return 0;
    k = wlcp_wired_present(s->conf);
    if (k) {
        s->wired_seen = 1;
        s->wired_seen_at = s->now;
        if (!(s->start_logged & SL_WIRED)) {
            s->start_logged |= SL_WIRED;
            wlcp_log(WL_INFO, "CarPlayStartSession held: a wired iPhone is present (%s)", wlcp_wired_kind(k));
        }
        return 1;
    }
    if (s->wired_seen && wl_elapsed_ms(s->now, s->wired_seen_at) < s->conf->start_wired_quiet_ms) {
        hold_log(s, SL_QUIET, WL_INFO, "CarPlayStartSession held: a wired iPhone was seen %u ms ago (quiet period %u ms)",
                 (unsigned)wl_elapsed_ms(s->now, s->wired_seen_at), s->conf->start_wired_quiet_ms);
        return 1;
    }
    if (s->start_logged & (SL_WIRED | SL_QUIET)) {
        s->start_logged &= ~(unsigned)(SL_WIRED | SL_QUIET);
        wlcp_log(WL_INFO, "no wired iPhone for %u ms: CarPlayStartSession no longer held", s->conf->start_wired_quiet_ms);
    }
    return 0;
}

static int gate_on(const wlcp_session *s);
static int uptime_ok(const wlcp_session *s);
static int chan_settled(const wlcp_session *s);

/* "10.173.189.x": the address with its last part hidden (the only form that is logged) */
static void mask_ipv4(const char *ip, char *out, size_t cap)
{
    const char *dot = strrchr(ip, '.');
    size_t n = dot ? (size_t)(dot - ip) + 1 : 0;
    if (n + 2 > cap)
        n = 0;
    memcpy(out, ip, n);
    out[n] = 'x';
    out[n + 1] = 0;
}

/* Build the structured message with its runtime parts: fresh uaputl values (wifi_source=uaputl), the interface address
 * (start_ip = auto) and the key file (start_public_key_file). Length, -1 on a build error, -2 when it must wait (logged once). */
static int build_start(wlcp_session *s, uint8_t *out, size_t cap)
{
    const wlcp_conf *c = s->conf;
    iap2_carplay_start st;
    iap2_wifi_cfg rt;
    int have_rt = 0, n;
    char why[96], ipmask[24], pkstate[64], sec[8];
    if (c->n_start_param)
        return wlcp_build_start_session_rt(c, NULL, out, cap);
    memset(&rt, 0, sizeof rt);
    if (c->wifi_from_uaputl && c->start_wireless_group) {
        /* read now, not the values of the last 0x5703: the hotspot may have changed since */
        if (wlcp_wifi_rt_read(c, &rt, why, sizeof why)) {
            if (!(s->start_logged & SL_RT)) {
                s->start_logged |= SL_RT;
                wlcp_log(WL_WARN, "CarPlayStartSession not sent yet: uaputl read failed (%s); retrying", why);
            }
            return -2;
        }
        have_rt = 1;
        s->rt_wifi = rt;
        s->rt_have = 1;
    }
    wlcp_conf_to_start_rt(c, have_rt ? &rt : NULL, &st);
    memset(&rt, 0, sizeof rt);
    ipmask[0] = 0;
    if (c->start_ip_auto && st.has_wireless) {
        int r = wlcp_if_ipv4(c->start_ip_if, st.ip[0], sizeof st.ip[0]);
        if (r != 1) {
            memset(&st, 0, sizeof st);
            if (!(s->start_logged & SL_IP)) {
                s->start_logged |= SL_IP;
                wlcp_log(WL_WARN, "CarPlayStartSession not sent yet: %s has no IPv4 address%s; retrying", c->start_ip_if,
                         r < 0 ? " (interface list not readable)" : "");
            }
            return -2;
        }
        st.n_ip = 1;
        mask_ipv4(st.ip[0], ipmask, sizeof ipmask);
    }
    snprintf(pkstate, sizeof pkstate, "%s", st.public_key[0] ? "set" : "left out");
    if (c->start_public_key_file[0]) {
        if (wlcp_read_hex_key(c->start_public_key_file, st.public_key, sizeof st.public_key, why, sizeof why)) {
            /* observed in a working head-unit implementation: parameter 4 is then left out */
            wlcp_log(WL_WARN, "CarPlayStartSession: %s, parameter 4 (public key) left out", why);
            st.public_key[0] = 0;
            snprintf(pkstate, sizeof pkstate, "left out");
        } else
            snprintf(pkstate, sizeof pkstate, "from file");
    }
    n = iap2_carplay_start_build(&st, out, cap);
    if (n >= 0) {
        s->start_chan = st.has_wireless ? st.channel : 0;
        snprintf(sec, sizeof sec, st.has_security ? "%u" : "none", (unsigned)st.security);
        if (st.has_wireless)
            wlcp_log(WL_INFO, "CarPlayStartSession: wireless group (ssid and passphrase masked) channel %u, security %s, "
                              "address %s%s%s, port %u, public key %s",
                     (unsigned)st.channel, sec,
                     c->start_ip_auto ? c->start_ip_if : "from config", ipmask[0] ? " " : "", ipmask, (unsigned)st.port, pkstate);
        else
            wlcp_log(WL_INFO, "CarPlayStartSession: no wireless group, port %u, public key %s", (unsigned)st.port, pkstate);
    }
    memset(&st, 0, sizeof st);
    return n;
}

/* A start is wanted: the first one (Wi-Fi reply sent, availability seen) or the one re-send after a channel move. */
static int start_due(const wlcp_session *s)
{
    if (s->close_reason || s->phase == WP_CLOSED)
        return 0;
    if (s->transport == WLCP_TR_SESSION && !s->conf->session_start_on_avail)
        return 0;
    if (s->start_resend_pending)
        return 1;
    return s->phase == WP_AVAIL_WAIT && s->avail_seen && s->start_sent == 0;
}

static void try_start(wlcp_session *s)
{
    uint8_t out[OUT_MAX];
    int n, resend;
    if (!start_due(s))
        return;
    resend = s->start_resend_pending;
    if (!resend && !s->conf->start_enabled) {
        wlcp_log(WL_INFO, "CarPlayAvailability seen, StartSession not sent (send_start_session is off)");
        s->start_sent = -1; /* decided: do not ask again */
        return;
    }
    if (!s->env.gate_ready || !s->env.gate_ready(s->env.ctx)) {
        wl_deadline_set(&s->gate_next, s->now, GATE_POLL_MS);
        return;
    }
    /* the settings app's policy (Bluetooth only; wlcp_app.h): a refused phone stays on Bluetooth, asked again every 200 ms so a
       changed setting or a newly known default phone acts on the same link. A phone whose address is not known (no 0x4E0E) is
       held WLCP_POLICY_UNKNOWN_MS at most, then let through: refusing is only for a phone known not to be the default one */
    if (s->transport == WLCP_TR_BT && s->env.policy) {
        int pr = s->env.policy(s->env.ctx, s->phone_bt);
        if (pr == 2) {
            if (!s->policy_unk) {
                s->policy_unk = 1;
                s->policy_unk_at = s->now;
            }
            if (wl_elapsed_ms(s->now, s->policy_unk_at) >= WLCP_POLICY_UNKNOWN_MS) {
                if (s->policy_unk == 1)
                    wlcp_log(WL_INFO, "CarPlayStartSession: the phone's Bluetooth address is still not known after %u ms: allowed "
                                      "(only a phone known not to be the default phone is held)", WLCP_POLICY_UNKNOWN_MS);
                s->policy_unk = 2;
                pr = 1;
            }
        }
        if (pr != 1) {
            if (!s->policy_held) {
                s->policy_held = 1;
                wlcp_log(WL_INFO, "CarPlayStartSession held: this phone is not allowed by the setting Phones (%s)",
                         pr == 2 ? "its Bluetooth address is not known yet" : "not the default phone");
            }
            wl_deadline_set(&s->gate_next, s->now, GATE_POLL_MS);
            return;
        }
    }
    if (s->policy_held) {
        s->policy_held = 0;
        if (s->policy_unk != 2)
            wlcp_log(WL_INFO, "%s", "CarPlayStartSession: the setting Phones allows this phone now");
    }
    if (!s->start_hold) {
        s->start_hold = 1;
        s->start_hold_at = s->now;
        s->start_logged = 0;
    }
    if (wired_hold(s)) {
        wl_deadline_set(&s->gate_next, s->now, WIRED_POLL_MS);
        return;
    }
    /* the same channel gate as the Wi-Fi reply: wait until the channel is stable, at the latest wifi_chan_max_wait_ms */
    if (gate_on(s) && !chan_settled(s)) {
        if (wl_elapsed_ms(s->now, s->start_hold_at) < s->conf->wifi_chan_max_wait_ms) {
            if (!uptime_ok(s))
                hold_log(s, SL_UPTIME, WL_INFO, "CarPlayStartSession held: system uptime is below wifi_chan_min_uptime_ms %u (the "
                                                "hotspot channel can still move; settle rule %u ms)",
                         s->conf->wifi_chan_min_uptime_ms, s->conf->wifi_chan_settle_ms);
            else
                hold_log(s, SL_CHAN, WL_INFO, "CarPlayStartSession held until the hotspot channel is stable for %u ms",
                         s->conf->wifi_chan_settle_ms, 0);
            wl_deadline_set(&s->gate_next, s->now, GATE_POLL_MS);
            return;
        }
        hold_log(s, SL_CHAN_LATE, WL_WARN, "hotspot channel not stable after %u ms: CarPlayStartSession sent anyway",
                 s->conf->wifi_chan_max_wait_ms, 0);
    }
    n = build_start(s, out, sizeof out);
    if (n == -2) {
        wl_deadline_set(&s->gate_next, s->now, s->conf->wifi_chan_poll_ms);
        return;
    }
    if (n < 0) {
        wlcp_log(WL_ERROR, "cannot build StartSession");
        want_close(s, "start session build failed");
        return;
    }
    s->start_hold = 0;
    s->start_sent = 1;
    s->start_sent_at = s->now;
    {
        int join = resend && s->start_resend_why && !strcmp(s->start_resend_why, "join");
        int sess = resend && s->start_resend_why && !strcmp(s->start_resend_why, "session");
        if (resend) {
            s->start_resend_pending = 0;
            if (!join && !sess)
                s->start_resent = 1; /* the channel re-send stays once per link */
        }
        send_msg(s, out, (size_t)n,
                 !resend ? "CarPlayStartSession"
                 : join  ? "CarPlayStartSession (again, no join)"
                 : sess  ? "CarPlayStartSession (again, AirPlay session without RECORD)"
                         : "CarPlayStartSession (again, new channel)");
        if ((join || sess) && !s->close_reason) {
            wlcp_log(WL_INFO, "CarPlayStartSession sent again (%u of %u): %s", s->join_retries, s->conf->start_join_retries,
                     join ? "the phone had not joined the hotspot" : "the AirPlay session had ended without RECORD");
            join_restart(s);
        }
    }
    memset(out, 0, sizeof out);
    if (s->phase != WP_CLOSED && !resend) {
        enter(s, WP_START_SENT, "StartSession sent");
        enter(s, WP_HANDOVER, "waiting for the phone to leave Bluetooth");
        wl_deadline_set(&s->aps_poll, s->now, 0); /* the AirPlay session watch starts with the handover */
    } else if (resend && !s->close_reason && s->start_resent && s->start_resend_why && !strcmp(s->start_resend_why, "channel"))
        wlcp_log(WL_INFO, "CarPlayStartSession sent again with the new hotspot channel");
}

/* the cluster's route guidance mailbox (wlcp_rg.h): session link only, from the first 0x5200 of a connection on */
static void rg_mailbox_begin(wlcp_session *s)
{
    if (s->rg && s->transport == WLCP_TR_SESSION)
        wlcp_rg_begin(s->rg, s->now);
}

/* 0x5200 for the declared RouteGuidanceDisplayComponent (parameter 0 = its id) */
static void send_rg_start(wlcp_session *s)
{
    uint8_t out[64];
    int n = iap2_route_guidance_start_build((uint16_t)s->conf->rg_comp_id, out, sizeof out);
    if (n < 0)
        return;
    send_msg(s, out, (size_t)n, "StartRouteGuidanceUpdates");
    wlcp_log(WL_INFO, "StartRouteGuidanceUpdates sent for route guidance component %u", s->conf->rg_comp_id);
    rg_mailbox_begin(s);
}

/* After AuthenticationSucceeded: the update subscriptions (send_subscriptions) and, where the route guidance component is
 * declared on this transport, 0x5200 for it; the route guidance start does not need send_subscriptions. Nothing after a
 * rejected identification (sent again without the ids). */
static void send_subscriptions(wlcp_session *s)
{
    uint8_t out[256];
    int i, rg_want = rg_on(s);
    if (s->subs_sent || s->subs_dropped || (!s->conf->send_subscriptions && !rg_want))
        return;
    s->subs_sent = 1;
    if (!s->conf->send_subscriptions) {
        send_rg_start(s);
        return;
    }
    for (i = 0; i < IAP2_SUBS_COUNT && !s->close_reason; i++) {
        int n = iap2_subscription_build((unsigned)i, out, sizeof out), rg = 0;
        if (n < 0)
            break;
        if (n >= IAP2_MSG_HDR && ((out[4] << 8) | out[5]) == IAP2_ID_START_ROUTE_GUIDANCE && rg_want) {
            /* with a declared RouteGuidanceDisplayComponent, 0x5200 names it (parameter 0) */
            n = iap2_route_guidance_start_build((uint16_t)s->conf->rg_comp_id, out, sizeof out);
            if (n < 0)
                break;
            rg = 1;
        }
        send_msg(s, out, (size_t)n, rg ? "StartRouteGuidanceUpdates" : "subscription request");
        if (rg) {
            wlcp_log(WL_INFO, "StartRouteGuidanceUpdates sent for route guidance component %u", s->conf->rg_comp_id);
            rg_mailbox_begin(s);
        }
    }
}

static void handle_msg(wlcp_session *s, const iap2_msg_view *m)
{
    uint8_t out[OUT_MAX];
    size_t olen = 0;
    const char *un;
    iap2_auth_result ar;
    wlcp_log(WL_DEBUG, "rx message 0x%04x, %u parameter bytes", m->id, (unsigned)m->params_len);
    switch (m->id) {
    case IAP2_ID_START_IDENTIFICATION:
        send_ident(s);
        return;
    case IAP2_ID_IDENTIFICATION_ACCEPTED:
        s->ident_ok = 1;
        wlcp_log(WL_INFO, "IdentificationAccepted");
        state_write(s, "identified");
        return;
    case IAP2_ID_IDENTIFICATION_REJECTED:
        log_rejected(m);
        /* the metadata trial (-m) adds the subscription ids to the identification: a rejection must not cost the Bluetooth to Wi-Fi
         * handover, so the identification is sent once more without them (not counted as a retry) and no subscription follows */
        if ((s->conf->send_subscriptions || rg_on(s)) && !s->subs_dropped && !s->conf->sent_set && !s->conf->recv_set) {
            s->subs_dropped = 1;
            wlcp_log(WL_WARN, "metadata trial: identification rejected, sent again without the subscription message ids%s",
                     rg_on(s) ? " and without the route guidance component" : "");
            send_ident(s);
            return;
        }
        s->ident_rejected++;
        if (s->ident_rejected > s->conf->ident_retries)
            want_close(s, "identification rejected too often");
        else
            send_ident(s);
        return;
    case IAP2_ID_REQUEST_ACC_WIFI_CONFIG:
        request_wifi_cfg(s, "AccessoryWiFiConfigurationInformation");
        return;
    default:
        break;
    }
    if (m->id == s->conf->avail_id) {
        iap2_carplay_avail av;
        if (!iap2_carplay_avail_parse(m, &av))
            wlcp_log(WL_INFO, "CarPlayAvailability received: wired %s, wireless %s%s (identifiers masked)",
                     av.has_wired ? (av.wired_avail ? "available" : "unavailable") : "absent",
                     av.has_wireless ? (av.wireless_avail ? "available" : "unavailable") : "absent",
                     av.has_wireless_bt_id ? ", phone Bluetooth id given" : "");
        else
            wlcp_log(WL_INFO, "CarPlayAvailability received, %u parameter bytes (layout not as expected)", (unsigned)m->params_len);
        s->avail_seen = 1;
        if (s->transport == WLCP_TR_SESSION && !s->conf->session_start_on_avail && !s->avail_noted) {
            s->avail_noted = 1;
            wlcp_log(WL_INFO, "CarPlayAvailability on the session link: no CarPlayStartSession sent here (session_start_on_avail = no)");
        }
        return;
    }
    ar = iap2_auth_handle(&s->auth, m, out, sizeof out, &olen);
    switch (ar) {
    case IAP2_AUTH_REPLY:
        send_msg(s, out, olen, m->id == IAP2_ID_REQUEST_AUTH_CERTIFICATE ? "AuthenticationCertificate" : "AuthenticationResponse");
        return;
    case IAP2_AUTH_DONE_OK:
        s->auth_ok = 1;
        wlcp_log(WL_INFO, "AuthenticationSucceeded");
        if (s->transport == WLCP_TR_SESSION) {
            wlcp_log(WL_INFO, "the phone is identified and authenticated on the session link (iAP2 inside the AirPlay session)");
            state_write(s, "authenticated");
        }
        btp_auth_ok(s);
        send_subscriptions(s);
        return;
    case IAP2_AUTH_DONE_FAIL:
        note(s, "E_AUTH");
        want_close(s, "phone reports AuthenticationFailed");
        return;
    case IAP2_AUTH_ERROR:
        wlcp_log(WL_ERROR, "authentication step failed for message 0x%04x (signer failure or malformed request)", m->id);
        note(s, "E_MFI");
        want_close(s, "authentication error");
        return;
    default:
        break;
    }
    if ((un = update_name(m->id)) != NULL) {
        log_update(s, m, un);
        if (m->id == IAP2_ID_DEVICE_TRANSPORT_ID)
            btp_transport_id(s, m);
        /* xcertplay (not LIVI) sends 0x5703 again after the transport identifier notification; at most twice */
        if (m->id == IAP2_ID_DEVICE_TRANSPORT_ID && s->conf->wifi_resend_on_transport_id && s->wifi_resends < 2) {
            s->wifi_resends++;
            request_wifi_cfg(s, "AccessoryWiFiConfigurationInformation (after 0x4E0E)");
        }
        return;
    }
    if (meta_kind(m->id) >= 0) {
        int k = meta_kind(m->id);
        log_meta(s, m, k);
        /* route guidance (kinds 1, 2, 6) also goes to the cluster's mailbox, values never to the log */
        if ((k == 1 || k == 2 || k == 6) && s->rg && s->transport == WLCP_TR_SESSION)
            wlcp_rg_message(s->rg, m->id, m->params, m->params_len, s->now);
        return;
    }
    s->n_unhandled++;
    {
        char pre[64];
        const uint8_t *raw = m->params - IAP2_MSG_HDR;
        snprintf(pre, sizeof pre, "unhandled message 0x%04x", m->id);
        wlcp_log_hex(WL_INFO, pre, raw, m->params_len + IAP2_MSG_HDR, DUMP_BYTES);
    }
}

static void on_data(void *ctx, uint8_t sess, const uint8_t *p, size_t n)
{
    wlcp_session *s = ctx;
    iap2_msg_view m;
    if (s->close_reason)
        return;
    if (!s->link.have_control || sess != s->link.control_id) {
        char pre[48];
        snprintf(pre, sizeof pre, "data on session %u (not control)", sess);
        wlcp_log_hex(WL_INFO, pre, p, n, DUMP_BYTES);
        return;
    }
    if (iap2_msg_parse(p, n, &m)) {
        wlcp_log_hex(WL_WARN, "malformed control payload", p, n, DUMP_BYTES);
        return;
    }
    handle_msg(s, &m);
    if (!s->close_reason) {
        advance(s);
        try_start(s);
    }
}

static void on_state(void *ctx, iap2_link_state st, int why)
{
    wlcp_session *s = ctx;
    static const char *const wn[] = {"none", "sync ok", "retransmissions exhausted", "peer reset", "bad SYN", "peer sleep",
                                     "SYN timeout", "detect from the peer"};
    if (s->close_reason)
        return;
    switch (st) {
    case IAP2_LINK_UP:
        if (s->phase == WP_LINK_SYNC) {
            wlcp_log(WL_INFO, "link up: %s sent the first SYN; control session %u", (s->we_sent_syn || s->link.syn_tries) ? "we" : "the phone",
                     (unsigned)s->link.control_id);
            enter(s, WP_IDENT_WAIT, "link synchronised");
        }
        break;
    case IAP2_LINK_DEAD:
        if (why == IAP2_WHY_PEER_DETECT && s->transport == WLCP_TR_SESSION && s->restarts < WLCP_SESSION_RESTARTS) {
            s->restarts++;
            s->restart_pending = 1; /* done by wlcp_session_input once the link code has returned */
            wlcp_log(WL_INFO, "the phone sent a detect sequence on the live link: a new link is started (restart %u of at most %u)",
                     s->restarts, WLCP_SESSION_RESTARTS);
            break;
        }
        wlcp_log(WL_WARN, "link dead: %s", why >= 0 && why < 8 ? wn[why] : "?");
        want_close(s, "link dead");
        break;
    case IAP2_LINK_SLEEP:
        wlcp_log(WL_INFO, "link: peer sleep");
        break;
    default:
        break;
    }
}

static void on_tx(void *ctx, const uint8_t *d, size_t n)
{
    wlcp_session *s = ctx;
    if (s->env.tx)
        s->env.tx(s->env.ctx, d, n);
}

void wlcp_session_init(wlcp_session *s, const wlcp_conf *c, const iap2_signer *signer, const wlcp_env *env)
{
    memset(s, 0, sizeof *s);
    s->conf = c;
    s->signer = *signer;
    s->env = *env;
    if (!s->env.uptime.now_ms)
        s->env.uptime = wl_clock_mono();
    memset(&G_CHAN, 0, sizeof G_CHAN); /* a new daemon run (or test) starts without channel history */
}

void wlcp_session_set_transport(wlcp_session *s, int transport) { s->transport = transport; }
void wlcp_session_set_rg(wlcp_session *s, wlcp_rg *rg) { s->rg = rg; }

static void start_link(wlcp_session *s)
{
    if (iap2_link_start(&s->link, s->now) == 0) {
        s->we_sent_syn = 1;
        wlcp_log(WL_INFO, "link: SYN sent by us");
    }
}

static int session_open(wlcp_session *s, uint8_t initial_seq, uint64_t now)
{
    iap2_link_params p;
    iap2_link_cb cb;
    /* a new Bluetooth link: the watch of an earlier phone ends; a bind on this link arms it again for this phone */
    if (s->gone_on)
        wlcp_log(WL_INFO, "%s", "phone-gone watch ended: a new Bluetooth link opened");
    s->gone_on = s->gone_fired = 0;
    s->gone_miss = s->gone_write_errs = 0;
    s->gone_next = 0;
    memset(s->gone_mac, 0, sizeof s->gone_mac);
    if (s->link_live) {
        iap2_link_free(&s->link);
        s->link_live = 0;
    }
    s->phase = WP_CLOSED;
    s->close_reason = NULL;
    s->ident_ok = s->auth_ok = s->wifi_sent = s->avail_seen = s->start_sent = 0;
    s->start_hold = s->start_resend_pending = s->start_resent = 0;
    s->start_resend_why = NULL;
    s->start_sent_at = 0;
    s->join_retries = 0;
    s->joined = 0;
    s->aps_id[0] = 0;
    s->aps_up = 0;
    wl_deadline_clear(&s->aps_resend);
    wl_deadline_clear(&s->aps_poll);
    s->aps_errs = 0;
    s->aps_end_at = 0;
    s->start_logged = s->start_chan = 0;
    s->policy_held = s->policy_unk = 0;
    s->policy_unk_at = 0;
    s->wifi_resends = 0;
    s->subs_sent = 0;
    s->btp_on = s->btp_warned = 0;
    s->phone_bt[0] = s->phone_id[0] = 0;
    s->wifi_ts_have = s->mac_have = 0;
    s->wifi_ts = 0;
    memset(s->phone_mac, 0, sizeof s->phone_mac);
    memset(s->join_macs, 0, sizeof s->join_macs);
    s->join_nmacs = 0;
    s->join_macs_ok = 0;
    memset(&s->rt_wifi, 0, sizeof s->rt_wifi);
    s->rt_have = 0;
    s->chan_have = s->wifi_pending = 0;
    s->chan_off = 0;
    s->chan_errs = 0;
    s->chan_last = 0;
    wl_deadline_set(&s->chan_poll, now, 0);
    s->join_on = s->join_have_base = 0;
    s->join_errs = 0;
    sendq_clear(s);
    s->wireless_update = -1;
    s->ident_sent = s->ident_rejected = s->n_unhandled = s->n_updates = 0;
    s->subs_dropped = 0;
    memset(s->meta_n, 0, sizeof s->meta_n);
    s->we_sent_syn = 0;
    wl_deadline_clear(&s->gate_next);
    s->restart_pending = 0;
    s->avail_noted = 0;
    s->now = now;
    s->link_seq = initial_seq;
    cb.ctx = s;
    cb.tx = on_tx;
    cb.on_data = on_data;
    cb.on_state = on_state;
    if (s->transport == WLCP_TR_SESSION)
        wlcp_conf_session_link_params(s->conf, &p);
    else
        wlcp_conf_link_params(s->conf, &p);
    if (iap2_link_init(&s->link, &p, &cb, initial_seq))
        return -1;
    s->link_live = 1;
    iap2_auth_init(&s->auth, &s->signer, 20);
    wl_deadline_clear(&s->auto_start);
    if (s->transport == WLCP_TR_SESSION) {
        /* we start: detect bytes and SYN at once, the SYN again every 500 ms until the phone's SYN+ACK (LIVI and xcertplay in
           initiator mode); no SYN limit, the phase limit link_sync_timeout_ms ends the wait */
        enter(s, WP_LINK_SYNC, "session link connected");
        iap2_link_set_syn_timing(&s->link, 500, 0);
        s->link.restart_on_detect = 1;
        s->link.accept_late_synack = 1;
        /* fire-and-forget only in our own Wi-Fi profile; it stays on even if the phone's SYN or SYN+ACK brings retransmission
           values (TCP below airplayd is reliable). Bluetooth never sets it. */
        s->link.zero_ack = !s->conf->session_link_profile_bt;
        iap2_link_detect_start(&s->link, now);
        wlcp_log(WL_INFO, "link profile %s: %u outstanding, max packet %u, retransmission %u ms x %u, cumulative ack %u ms / %u",
                 s->conf->session_link_profile_bt ? "bt" : "wifi (zero-ack)", (unsigned)p.max_outstanding, (unsigned)p.max_pkt_len,
                 (unsigned)p.retrans_ms, (unsigned)p.max_retrans, (unsigned)p.cumack_ms, (unsigned)p.max_cumack);
        start_link(s);
        return 0;
    }
    enter(s, WP_LINK_SYNC, "bridge connected");
    if (s->conf->link_detect && s->conf->link_start != WLCP_LINK_PHONE_FIRST)
        iap2_link_detect_start(&s->link, now);
    if (s->conf->link_start == WLCP_LINK_ACCESSORY_FIRST)
        start_link(s);
    else if (s->conf->link_start == WLCP_LINK_AUTO)
        wl_deadline_set(&s->auto_start, now, s->conf->link_wait_ms);
    return 0;
}

int wlcp_session_open(wlcp_session *s, uint8_t initial_seq, uint64_t now)
{
    s->restarts = 0;
    s->state_written = 0;
    return session_open(s, initial_seq, now);
}

void wlcp_session_input(wlcp_session *s, const uint8_t *data, size_t n, uint64_t now)
{
    s->now = now;
    if (!s->link_live || s->close_reason)
        return;
    for (;;) {
        size_t used = iap2_link_input(&s->link, data, n, now);
        data += used;
        n -= used;
        if (!s->restart_pending)
            break;
        /* session link: the phone restarts the link on this connection; what came after its detect sequence in the same read
           (typically its SYN) belongs to the new link */
        if (s->state_written)
            state_write(s, "restarting");
        if (session_open(s, (uint8_t)(s->link_seq + 97), now)) {
            wlcp_log(WL_ERROR, "cannot start a new link (out of memory)");
            want_close(s, "link restart failed");
            return;
        }
        if (!n)
            break;
        wlcp_log(WL_DEBUG, "%lu bytes after the detect sequence go to the new link", (unsigned long)n);
    }
    sendq_flush(s);
}

int wlcp_session_poll(wlcp_session *s, uint64_t now)
{
    int next = -1, d;
    s->now = now;
    if (!s->link_live || s->close_reason || s->phase == WP_CLOSED)
        return -1;
    if (gate_on(s)) {
        if (chan_watch_on(s) && wl_deadline_due(&s->chan_poll, now))
            chan_poll(s);
        if (s->wifi_pending) {
            if (chan_settled(s))
                request_wifi_cfg(s, s->wifi_pending_what);
            else if (wl_elapsed_ms(now, s->wifi_pending_at) >= s->conf->wifi_chan_max_wait_ms) {
                wlcp_log(WL_WARN, "hotspot channel not stable after %u ms: answering anyway", s->conf->wifi_chan_max_wait_ms);
                s->wifi_pending = 0;
                send_wifi_cfg(s, s->wifi_pending_what);
            }
            advance(s);
            if (s->close_reason)
                return -1;
        }
        d = chan_watch_on(s) ? wl_deadline_left_ms(&s->chan_poll, now) : -1;
        if (s->wifi_pending && (!uptime_ok(s) || s->chan_off) && (d < 0 || d > GATE_POLL_MS)) /* waiting for the uptime or for
                                                                                                 wifi_chan_max_wait_ms: look again soon */
            d = GATE_POLL_MS;
        next = d;
    }
    if (s->btp_on) {
        if (wl_deadline_due(&s->btp_refresh, now)) {
            wl_deadline_set(&s->btp_refresh, now, WLCP_BTPHONE_REFRESH_MS);
            btp_write(s);
        }
        next = wl_sooner_ms(next, wl_deadline_left_ms(&s->btp_refresh, now));
    }
    if (wl_deadline_due(&s->auto_start, now)) {
        wl_deadline_clear(&s->auto_start);
        if (iap2_link_get_state(&s->link) == IAP2_LINK_IDLE) {
            wlcp_log(WL_INFO, "link: no SYN from the phone within %u ms", s->conf->link_wait_ms);
            start_link(s);
        }
    }
    next = wl_sooner_ms(next, wl_deadline_left_ms(&s->auto_start, now));
    d = iap2_link_poll(&s->link, now);
    sendq_flush(s);
    if (s->close_reason)
        return -1;
    next = wl_sooner_ms(next, d);
    if (s->join_on && wl_deadline_due(&s->join_poll, now))
        join_poll(s);
    if (s->join_on)
        next = wl_sooner_ms(next, wl_deadline_left_ms(&s->join_poll, now));
    d = aps_watch(s, now); /* first: a session it sees in this round keeps join_retry from firing */
    if (d > 0)
        next = wl_sooner_ms(next, d);
    d = join_retry(s, now);
    if (d > 0)
        next = wl_sooner_ms(next, d);
    if (start_due(s)) {
        if (!wl_deadline_waiting(&s->gate_next, now))
            try_start(s);
        if (s->close_reason)
            return -1;
        if (start_due(s))
            next = wl_sooner_ms(next, wl_deadline_left_ms(&s->gate_next, now));
    }
    if (wl_deadline_due(&s->limit, now)) {
        if (s->phase == WP_HANDOVER && s->conf->handover_close_ms)
            want_close(s, "handover: closing the Bluetooth link");
        else {
            wlcp_log(WL_WARN, "timeout in phase %s after %u ms", PN[s->phase], (unsigned)wl_elapsed_ms(now, s->phase_at));
            want_close(s, "phase timeout");
        }
        return -1;
    }
    next = wl_sooner_ms(next, wl_deadline_left_ms(&s->limit, now));
    if (s->rg && s->transport == WLCP_TR_SESSION) /* pending route guidance events and the mailbox heartbeat */
        next = wl_sooner_ms(next, wlcp_rg_poll(s->rg, now));
    return next;
}

void wlcp_session_close(wlcp_session *s, const char *why)
{
    sendq_clear(s);
    if (s->join_on) {
        wlcp_log(WL_INFO, "hotspot join watch ended with the Bluetooth link (no new station seen until now)");
        s->join_on = 0;
    }
    memset(&s->rt_wifi, 0, sizeof s->rt_wifi);
    s->rt_have = 0;
    s->btp_on = 0; /* the file stays as it is: its ts_ms stops, the reader judges the age */
    memset(s->phone_mac, 0, sizeof s->phone_mac); /* the file keeps it; memory forgets it */
    memset(s->join_macs, 0, sizeof s->join_macs);
    if (s->aps_resend.armed)
        wlcp_log(WL_INFO, "%s", "the re-send after the AirPlay session without RECORD is dropped: the Bluetooth link closed");
    wl_deadline_clear(&s->aps_resend);
    s->aps_id[0] = 0;
    if (s->phase != WP_CLOSED) {
        wlcp_log(WL_INFO, "phase %s -> CLOSED (%s)", PN[s->phase], why);
        s->phase = WP_CLOSED;
    }
    if (s->link_live) {
        iap2_link_free(&s->link);
        s->link_live = 0;
    }
    s->close_reason = NULL;
    if (s->rg && s->transport == WLCP_TR_SESSION)
        wlcp_rg_end(s->rg, s->now); /* route state 0 once; latest.bin goes after the linger (wlcp_rg_poll) */
    if (s->state_written) {
        if (state_write(s, "closed"))
            unlink(s->conf->session_state_path); /* no file says the same (the bridge library waits for either), a live state never ends */
        s->state_written = 0;
    }
}

const char *wlcp_session_want_close(const wlcp_session *s) { return s->close_reason; }
wlcp_phase wlcp_session_phase(const wlcp_session *s) { return s->phase; }

/* The structured layout follows LIVI and xcertplay (which agree on ids, types and order); neither is verified against the car's
 * own receiver. The raw start_param mode stays for experiments. Do not enable on a car before a phone capture confirms it. */
int wlcp_build_start_session(const wlcp_conf *c, uint8_t *out, size_t cap) { return wlcp_build_start_session_rt(c, NULL, out, cap); }

int wlcp_build_start_session_rt(const wlcp_conf *c, const iap2_wifi_cfg *rt, uint8_t *out, size_t cap)
{
    iap2_wr w;
    unsigned i;
    if (!c->n_start_param) {
        iap2_carplay_start st;
        int r;
        wlcp_conf_to_start_rt(c, rt, &st);
        r = iap2_carplay_start_build(&st, out, cap);
        memset(st.passphrase, 0, sizeof st.passphrase);
        return r;
    }
    iap2_wr_init(&w, out, cap);
    iap2_wr_msg_begin(&w, (uint16_t)c->start_id);
    for (i = 0; i < c->n_start_param; i++) {
        const wlcp_start_param *p = &c->start_param[i];
        switch (p->type) {
        case WLCP_PT_NONE: iap2_wr_param_none(&w, p->id); break;
        case WLCP_PT_U8: iap2_wr_param_u8(&w, p->id, (uint8_t)p->num); break;
        case WLCP_PT_U16: iap2_wr_param_u16(&w, p->id, (uint16_t)p->num); break;
        case WLCP_PT_U32: iap2_wr_param_u32(&w, p->id, p->num); break;
        case WLCP_PT_STR: {
            char tmp[sizeof p->blob + 1];
            memcpy(tmp, p->blob, p->blen);
            tmp[p->blen] = 0;
            iap2_wr_param_str(&w, p->id, tmp);
            break;
        }
        case WLCP_PT_HEX: iap2_wr_param(&w, p->id, p->blob, p->blen); break;
        }
    }
    return iap2_wr_msg_end(&w);
}

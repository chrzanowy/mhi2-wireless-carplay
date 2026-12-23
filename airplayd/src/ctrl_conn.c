/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Control connection, see ctrl_conn.h. Translated from LIVI livi-cp/src/stack/control.rs (on_control_bytes, handle,
 * before_pairing) and the response helpers of stack.rs, onto our pairing code (pair.c, frame.c, authsetup.c) and a poll() loop.
 * Differences: unknown requests get 404 (LIVI: 200), OPTIONS lists the methods, keys of the phone's /info question are only
 * counted, MFi4 auth-setup is not implemented. */
#include "ctrl_conn.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "appfiles.h"
#include "hmi_ipc.h"
#include "info.h"
#include "pcrypto.h"
#include "rtsp.h"
#include "tlv8.h"
#include "wl_clock.h"
#include "wlcp_log.h"

#define PLIST_TYPE "application/x-apple-binary-plist"
#define PAIRING_TYPE "application/pairing+tlv8"
#define OCTET_TYPE "application/octet-stream"
#define OUT_CAP 32768u
#define BODY_CAP 16384u
#define PUBLIC_METHODS "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, POST, GET, PUT"

static uint8_t g_body[BODY_CAP];
static uint8_t g_resp[BODY_CAP + 512];
static uint8_t g_sealed[BODY_CAP + 512 + ((BODY_CAP + 512) / FRAME_HAP_MAX_PLAIN + 1) * FRAME_OVERHEAD];

#define PRE_BODY_MAX 65536u
static size_t icap_for(size_t pcap) { return pcap + (pcap / FRAME_HAP_MAX_PLAIN + 2) * FRAME_OVERHEAD; }

int ctrl_conn_open(ctrl_conn *c, const ap_env *env, int fd, uint32_t ip, uint64_t now)
{
    uint8_t zero[32];
    memset(c, 0, sizeof *c);
    c->env = env;
    c->fd = fd;
    c->peer_ip = ip;
    net_mask_ip(ip, c->mask);
    /* before pair-verify at most PRE_BODY_MAX of body (pairing messages are small): any hotspot client can open a connection, so
       the full body_max buffers are allocated only once the phone is verified (grow_full) */
    c->pcap = (env->conf->body_max < PRE_BODY_MAX ? env->conf->body_max : PRE_BODY_MAX) + RTSP_MAX_HEAD;
    c->icap = icap_for(c->pcap);
    c->ocap = OUT_CAP;
    c->in = malloc(c->icap);
    c->plain = malloc(c->pcap);
    c->out = malloc(c->ocap);
    if (!c->in || !c->plain || !c->out) {
        free(c->in);
        free(c->plain);
        free(c->out);
        c->in = c->plain = c->out = NULL;
        return -1;
    }
    pair_setup_init(&c->ps, &env->ident->id, &env->hooks, env->conf->setup_code);
    pair_verify_init(&c->pv, &env->ident->id, &env->hooks);
    memset(zero, 0, sizeof zero);
    session_init(&c->sess, env->conf, env->cb, ip, zero);
    c->sess.bind_addr = env->bind_addr[0] ? env->bind_addr : NULL;
    c->opened_ns = c->last_rx_ns = now;
    c->used = 1;
    return 0;
}

void ctrl_conn_close(ctrl_conn *c, const char *why)
{
    if (!c->used)
        return;
    session_close(&c->sess);
    wlcp_log(WL_INFO, "control %s closed (%s): %u requests, %u refused before pairing, %u not found, %u commands", c->mask,
             why ? why : "-", c->requests, c->refused, c->not_found, c->commands);
    if (c->fd >= 0)
        close(c->fd);
    free(c->in);
    free(c->plain);
    free(c->out);
    memset(&c->rd, 0, sizeof c->rd);
    memset(&c->wr, 0, sizeof c->wr);
    memset(&c->ps, 0, sizeof c->ps);
    memset(&c->pv, 0, sizeof c->pv);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static void flush(ctrl_conn *c)
{
    while (c->olen && c->fd >= 0) {
        ssize_t n = send(c->fd, c->out, c->olen, 0);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                c->dead = 1;
            return;
        }
        memmove(c->out, c->out + n, c->olen - (size_t)n);
        c->olen -= (size_t)n;
    }
}

/* queue one response (sealed when the channel is encrypted) */
static int respond(ctrl_conn *c, const rtsp_msg *m, int status, const char *extra_hdr, const char *ctype, const uint8_t *body,
                   size_t blen)
{
    char extra[160];
    size_t cl = 0;
    const char *cseq = rtsp_get(m, "CSeq", &cl);
    int n;
    snprintf(extra, sizeof extra, "Server: AirTunes/%s\r\n%s", c->env->conf->source_version, extra_hdr ? extra_hdr : "");
    n = rtsp_write_response(g_resp, sizeof g_resp, m->proto, m->prlen, status, cseq, cl, extra, ctype, body, blen);
    if (n < 0)
        return -1;
    if (c->encrypted) {
        long s = frame_seal_stream(&c->wr, g_resp, (size_t)n, g_sealed, sizeof g_sealed);
        if (s < 0 || (size_t)s > c->ocap - c->olen)
            return -1;
        memcpy(c->out + c->olen, g_sealed, (size_t)s);
        c->olen += (size_t)s;
    } else {
        if ((size_t)n > c->ocap - c->olen)
            return -1;
        memcpy(c->out + c->olen, g_resp, (size_t)n);
        c->olen += (size_t)n;
    }
    return 0;
}

static int allowed_before_pairing(const rtsp_msg *m)
{
    if (rtsp_method_is(m, "OPTIONS"))
        return 1;
    if (rtsp_method_is(m, "GET"))
        return rtsp_path_ends(m, "/info");
    if (rtsp_method_is(m, "POST"))
        return rtsp_path_ends(m, "/info") || rtsp_path_ends(m, "/pair-setup") || rtsp_path_ends(m, "/pair-verify");
    return 0;
}

/* a pairing reply with only State and Error (and RetryDelay for a backoff) */
static int pair_refuse(ctrl_conn *c, const rtsp_msg *m, uint8_t state, uint8_t error, unsigned delay_s)
{
    tlv_w w;
    tlv_w_init(&w, g_body, sizeof g_body);
    tlv_put_u8(&w, TLV_STATE, state);
    tlv_put_u8(&w, TLV_ERROR, error);
    if (error == PAIR_ERR_BACKOFF) {
        uint8_t d[2] = {(uint8_t)(delay_s & 0xff), (uint8_t)(delay_s >> 8)};
        tlv_put(&w, TLV_RETRYDELAY, d, delay_s > 255 ? 2 : 1);
    }
    c->close_after = 1;
    return respond(c, m, 200, NULL, PAIRING_TYPE, g_body, w.len);
}

static uint8_t req_state(const rtsp_msg *m)
{
    uint8_t st = 0;
    size_t l = 0;
    if (tlv_get(m->body, m->blen, TLV_STATE, &st, 1, &l) != 0 || l != 1)
        return 0;
    return st;
}

/* a session SETUP (no streams array): the policy applies to it, peer-seen follows it */
static int setup_is_session(const uint8_t *body, size_t n)
{
    bp_doc d;
    bp_obj root;
    if (bp_open(&d, body, n, NULL) != BP_OK)
        return 0;
    root = bp_root(&d);
    return bp_type_of(&d, root) == BP_DICT && bp_type_of(&d, bp_dict_get(&d, root, "streams")) != BP_ARRAY;
}

/* D3: with a policy that allows one phone, the session SETUP is refused only when an address of this phone is known (the record
   bound to this connection, the SETUP's deviceID, the phones map of its pairing) and none of them is the allowed one, in either
   byte order (wlcpd verified the allowed phone on its own Bluetooth link; the factory HMI may report it reversed). Nothing known
   of the phone, no policy file, allow=all or a damaged file: every phone (fail open). A refusal counts as a failure for the
   pairing guard's backoff; its log line is rate-limited. */
static int setup_policy_ok(ctrl_conn *c, const rtsp_msg *m, const char *peer, uint64_t now)
{
    char allow[18], cand[APPF_CAND_MAX][18], dev[32];
    int n = 0, r = appf_policy_read(c->env->conf->policy_path, allow);
    bp_doc d;
    if (r < 0)
        wlcp_log(WL_WARN, "%s", "policy file unreadable or damaged: every phone allowed");
    if (r != 1)
        return 1;
    memset(cand, 0, sizeof cand);
    if (c->env->guard && !guard_phone_bt(c->env->guard, c->peer_ip, cand[n]))
        n++;
    dev[0] = 0;
    if (bp_open(&d, m->body, m->blen, NULL) == BP_OK)
        bp_get_str(&d, bp_root(&d), "deviceID", dev, sizeof dev);
    if (!hmi_normalize_bt(dev, cand[n]))
        n++;
    n += appf_phones_bts(c->env->conf->phones_path, peer, cand + n, APPF_CAND_MAX - n);
    r = appf_policy_allows(allow, cand, n);
    memset(cand, 0, sizeof cand);
    memset(dev, 0, sizeof dev);
    memset(allow, 0, sizeof allow);
    if (r)
        return 1;
    if (n == 0) {
        static appf_rate open_rate;
        unsigned held;
        if (appf_rate_ok(&open_rate, now, &held))
            wlcp_log(WL_INFO, "SETUP from %s allowed: no Bluetooth address known of the phone, the setting Phones not applied (%u more since)",
                     c->mask, held);
        return 1;
    }
    {
        static appf_rate refuse_rate;
        unsigned held;
        if (appf_rate_ok(&refuse_rate, now, &held))
            wlcp_log(WL_INFO, "SETUP from %s refused: not the phone the setting Phones allows (%d address(es) known of it, %u more refused since)",
                     c->mask, n, held);
    }
    if (c->env->guard)
        guard_failed(c->env->guard, c->peer_ip, now);
    appf_err_set(c->env->conf->err_path, "E_POLICY", "setup", now / 1000000u);
    c->close_after = 1;
    return 0;
}

static int on_pair_setup(ctrl_conn *c, const rtsp_msg *m, uint64_t now)
{
    size_t outlen = 0;
    int done = 0, failed = 0, r;
    if (c->encrypted) {
        wlcp_log(WL_WARN, "%s", "pair-setup on an encrypted channel refused");
        return respond(c, m, 400, NULL, NULL, NULL, 0);
    }
    if (req_state(m) == 1) {
        uint8_t fl[4] = {0};
        size_t fn = 0;
        const char *why = NULL;
        unsigned wait;
        if (tlv_get(m->body, m->blen, TLV_FLAGS, fl, sizeof fl, &fn) == 0 && fn && (fl[0] & PAIR_FLAG_TRANSIENT)) {
            wlcp_log(WL_WARN, "pair-setup from %s: transient flavour refused (not used by CarPlay phones)", c->mask);
            return pair_refuse(c, m, 2, PAIR_ERR_UNAVAILABLE, 0);
        }
        if (c->env->guard && guard_window(c->env->guard, c->peer_ip, &why)) {
            wlcp_log(WL_WARN, "pair-setup from %s refused: %s", c->mask, why);
            appf_err_set(c->env->conf->err_path, "E_PAIR_REFUSED", "window", now / 1000000u);
            return pair_refuse(c, m, 2, PAIR_ERR_UNAVAILABLE, 0);
        }
        /* the window first (a file read), then the rate limit that guards the heavy SRP step */
        if (c->env->guard && (wait = guard_rate(c->env->guard, GUARD_SETUP, c->peer_ip, now)) != 0) {
            wlcp_log(WL_WARN, "pair-setup from %s refused: too many attempts, %u s backoff", c->mask, wait);
            return pair_refuse(c, m, 2, PAIR_ERR_BACKOFF, wait);
        }
    }
    r = pair_setup_step(&c->ps, m->body, m->blen, g_body, sizeof g_body, &outlen, &done, &failed);
    if (r != PAIR_OK) {
        wlcp_log(WL_WARN, "pair-setup: request refused (%d)", r);
        c->close_after = 1;
        return respond(c, m, 400, NULL, NULL, NULL, 0);
    }
    if (failed) {
        wlcp_log(WL_WARN, "pair-setup from %s: failed (error TLV sent), connection closed", c->mask);
        appf_err_set(c->env->conf->err_path, "E_PAIR_REFUSED", "failed", now / 1000000u);
        if (c->env->guard)
            guard_failed(c->env->guard, c->peer_ip, now);
        c->close_after = 1;
    } else if (done) {
        wlcp_log(WL_INFO, "%s", "pair-setup: done, phone stored");
        if (c->env->guard) {
            guard_consume(c->env->guard);
            guard_succeeded(c->env->guard, c->peer_ip);
        }
    } else
        wlcp_log(WL_INFO, "pair-setup: step to state %d", c->ps.state);
    return respond(c, m, 200, NULL, PAIRING_TYPE, g_body, outlen);
}

static int on_pair_verify(ctrl_conn *c, const rtsp_msg *m, int *switch_now, uint64_t now)
{
    unsigned misses;
    size_t outlen = 0;
    int done = 0, failed = 0;
    int r;
    unsigned wait;
    if (c->encrypted) {
        wlcp_log(WL_WARN, "%s", "pair-verify on an encrypted channel refused");
        return respond(c, m, 400, NULL, NULL, NULL, 0);
    }
    if (req_state(m) == 1 && c->env->guard && (wait = guard_rate(c->env->guard, GUARD_VERIFY, c->peer_ip, now)) != 0) {
        wlcp_log(WL_WARN, "pair-verify from %s refused: too many attempts, %u s backoff", c->mask, wait);
        return pair_refuse(c, m, 2, PAIR_ERR_BACKOFF, wait);
    }
    misses = c->env->ident ? c->env->ident->find_misses : 0;
    r = pair_verify_step(&c->pv, m->body, m->blen, g_body, sizeof g_body, &outlen, &done, &failed);
    if (r != PAIR_OK) {
        wlcp_log(WL_WARN, "pair-verify: request refused (%d)", r);
        c->close_after = 1;
        return respond(c, m, 400, NULL, NULL, NULL, 0);
    }
    if (failed) {
        wlcp_log(WL_WARN, "pair-verify from %s: failed (error TLV sent), connection closed", c->mask);
        if (c->env->ident && c->env->ident->find_misses != misses) /* the phone names a pairing we do not have */
            appf_err_set(c->env->conf->err_path, "E_UNKNOWN_PEER", "verify", now / 1000000u);
        if (c->env->guard)
            guard_failed(c->env->guard, c->peer_ip, now);
        c->close_after = 1;
    }
    if (respond(c, m, 200, NULL, PAIRING_TYPE, g_body, outlen))
        return -1;
    if (done && !failed) {
        pair_channel_keys k;
        if (pair_derive_control_keys(c->pv.shared, 32, &k) != PAIR_OK)
            return -1;
        frame_dir_init(&c->rd, k.read_key);
        frame_dir_init(&c->wr, k.write_key);
        frame_dir_set_max(&c->wr, FRAME_HAP_MAX_PLAIN);
        memset(&k, 0, sizeof k);
        memcpy(c->sess.shared, c->pv.shared, 32);
        c->verified = 1;
        *switch_now = 1;
        if (c->env->guard)
            guard_succeeded(c->env->guard, c->peer_ip);
        wlcp_log(WL_INFO, "pair-verify: done, control channel encrypted from now on (%s)", c->mask);
    }
    return 0;
}

static int on_auth_setup(ctrl_conn *c, const rtsp_msg *m, uint64_t now)
{
    uint8_t sk[32];
    size_t outlen = 0;
    int r;
    unsigned wait;
    if (c->auth_done) {
        wlcp_log(WL_WARN, "/auth-setup from %s: a second one on this connection refused", c->mask);
        return respond(c, m, 400, NULL, NULL, NULL, 0);
    }
    if (c->env->guard && (wait = guard_auth_setup(c->env->guard, c->peer_ip, now)) != 0) {
        wlcp_log(WL_WARN, "/auth-setup from %s refused: the MFi chip was asked for this address less than %u s ago (%u s left)", c->mask,
                 c->env->guard->auth_gap_s, wait);
        return respond(c, m, 503, NULL, NULL, NULL, 0);
    }
    c->auth_done = 1;
    if (!c->env->signer) {
        wlcp_log(WL_ERROR, "%s", "/auth-setup: no MFi signer configured (auth_signer = none)");
        return respond(c, m, 500, NULL, NULL, NULL, 0);
    }
    random_fill(sk, sizeof sk);
    r = auth_setup_respond(c->env->signer, sk, m->body, m->blen, g_body, sizeof g_body, &outlen);
    memset(sk, 0, sizeof sk);
    if (r != AUTHSETUP_OK) {
        wlcp_log(WL_WARN, "/auth-setup: failed (%d)", r);
        return respond(c, m, r == AUTHSETUP_E_REQUEST ? 400 : 500, NULL, NULL, NULL, 0);
    }
    wlcp_log(WL_INFO, "/auth-setup: answered (%lu bytes)", (unsigned long)outlen);
    return respond(c, m, 200, NULL, OCTET_TYPE, g_body, outlen);
}

static int on_info(ctrl_conn *c, const rtsp_msg *m)
{
    long n;
    if (m->blen) {
        bp_doc d;
        int r = bp_open(&d, m->body, m->blen, NULL);
        if (r == BP_OK)
            wlcp_log(WL_INFO, "/info: the phone asks with a plist (%lu entries)", (unsigned long)bp_count(&d, bp_root(&d)));
        else
            wlcp_log(WL_INFO, "/info: request body is not a plist (%lu bytes)", (unsigned long)m->blen);
    }
    n = info_build(c->env->conf, c->env->ident->pi, c->env->ident->id.ltpk, g_body, sizeof g_body);
    if (n < 0) {
        wlcp_log(WL_ERROR, "/info: not built (%s)", bp_strerror((int)n));
        return respond(c, m, 500, NULL, NULL, NULL, 0);
    }
    wlcp_log(WL_INFO, "/info: answered (%ld bytes, %s)", n, c->encrypted ? "encrypted" : "clear");
    c->sess.night_sent = info_night(c->env->conf) ? 2 : 1; /* the session's day/night until a ctl "night" changes it */
    return respond(c, m, 200, NULL, PLIST_TYPE, g_body, (size_t)n);
}

/* the phone asked the car to drop Bluetooth (it moves to the Wi-Fi session): request file for the bridge library in btstack, which
   closes the phone's iAP2 RFCOMM channel at once (as another receiver does) when its switch BT_RELEASE_ON exists (every working receiver drops Bluetooth
   here; clean-room report iap2-in-airplay-20261122.md section 5). v=1, ts_ms (this daemon's clock), .new + rename. 0 = written */
static int bt_release_request(const ap_conf *conf) { return appf_request_write(conf->bt_release_path, ap_now_ns() / 1000000u, 0); }

static int on_command(ctrl_conn *c, const rtsp_msg *m)
{
    bp_doc d;
    char type[48];
    bp_obj root;
    c->commands++;
    type[0] = 0;
    if (m->blen && bp_open(&d, m->body, m->blen, NULL) == BP_OK && bp_type_of(&d, (root = bp_root(&d))) == BP_DICT) {
        bp_get_str(&d, root, "type", type, sizeof type);
        if (!strcmp(type, "disableBluetooth")) {
            if (!c->env->conf->bt_release_path[0])
                wlcp_log(WL_INFO, "%s", "/command disableBluetooth: logged only (bt_release_path empty), the unit's Bluetooth stays on");
            else if (bt_release_request(c->env->conf) == 0)
                wlcp_log(WL_INFO, "%s", "/command disableBluetooth: release request written for the bridge library (it acts only with BT_RELEASE_ON)");
            else
                wlcp_log(WL_WARN, "/command disableBluetooth: release request not written (errno %d)", errno);
        }
        else if (!strcmp(type, "duckAudio") || !strcmp(type, "unduckAudio"))
            ; /* logged with their params by media_phone_command (hmi_audio.h, IPC.md "Ducking") */
        else if (!strcmp(type, "iAPSendMessage"))
            ; /* iAP2 link bytes: phone_command hands params.data to the in-session link (iaps.h); counted there, never logged */
        else
            wlcp_log(WL_INFO, "/command %s", type[0] ? type : "(no type)");
        if (c->env->phone_command)
            c->env->phone_command(c->env->cmd_ctx, &c->sess, type, &d, bp_dict_get(&d, root, "params"));
    } else {
        wlcp_log(WL_INFO, "/command with %s body (%lu bytes)", m->blen ? "a non-plist" : "an empty", (unsigned long)m->blen);
    }
    return respond(c, m, 200, NULL, NULL, NULL, 0);
}

static int handle(ctrl_conn *c, const rtsp_msg *m, uint64_t now, int *switch_now)
{
    int is_post = rtsp_method_is(m, "POST"), is_get = rtsp_method_is(m, "GET");
    c->requests++;
    if (m->is_response) {
        c->errors++;
        return 0; /* nothing on the control channel answers us */
    }
    if (!c->encrypted && !allowed_before_pairing(m)) {
        c->refused++;
        wlcp_log(WL_INFO, "%.*s refused before pair-verify (470)", (int)(m->mlen > 16 ? 16 : m->mlen), m->method);
        return respond(c, m, 470, NULL, NULL, NULL, 0);
    }
    if (rtsp_method_is(m, "OPTIONS"))
        return respond(c, m, 200, "Public: " PUBLIC_METHODS "\r\n", NULL, NULL, 0);
    if (rtsp_method_is(m, "SETUP")) {
        char peer[2 * PAIR_ID_MAX + 1], bt[18];
        int sess_setup = setup_is_session(m->body, m->blen);
        long n;
        ap_ident_hex(c->pv.peer_id, c->pv.peer_idlen, peer);
        if (sess_setup && !setup_policy_ok(c, m, peer, now))
            return respond(c, m, 403, NULL, NULL, NULL, 0);
        n = session_setup(&c->sess, m->body, m->blen, g_body, sizeof g_body, now);
        if (n < 0)
            return respond(c, m, (int)-n, NULL, NULL, NULL, 0);
        if (sess_setup && c->sess.active && c->pv.peer_idlen && c->env->conf->peer_seen_path[0]) {
            /* D1: which pairing this phone uses; the Bluetooth address only from a record bound to this connection or from the
               SETUP's deviceID when that is an address (wlcpd maps it only to a phone it knows from Bluetooth) */
            if (!c->env->guard || guard_phone_bt(c->env->guard, c->peer_ip, bt))
                if (hmi_normalize_bt(c->sess.phone_device_id, bt))
                    bt[0] = 0;
            if (appf_peer_seen_write(c->env->conf->peer_seen_path, peer, bt, c->sess.phone_name, now / 1000000u))
                wlcp_log(WL_WARN, "%s", "peer-seen not written (the settings app cannot map this phone)");
            memset(bt, 0, sizeof bt);
        }
        memset(peer, 0, sizeof peer);
        return respond(c, m, 200, NULL, PLIST_TYPE, g_body, (size_t)n);
    }
    if (rtsp_method_is(m, "RECORD")) {
        appf_err_clear(c->env->conf->err_path); /* CarPlay runs: the last error is over */
        session_record(&c->sess);
        return respond(c, m, 200, NULL, NULL, NULL, 0);
    }
    if (rtsp_method_is(m, "TEARDOWN")) {
        session_teardown(&c->sess, m->body, m->blen);
        return respond(c, m, 200, NULL, NULL, NULL, 0);
    }
    if (is_post && rtsp_path_ends(m, "/pair-setup"))
        return on_pair_setup(c, m, now);
    if (is_post && rtsp_path_ends(m, "/pair-verify"))
        return on_pair_verify(c, m, switch_now, now);
    if (is_post && rtsp_path_ends(m, "/auth-setup"))
        return on_auth_setup(c, m, now);
    if ((is_get || is_post) && rtsp_path_ends(m, "/info"))
        return on_info(c, m);
    if (is_post && rtsp_path_ends(m, "/feedback")) {
        long n = session_feedback(&c->sess, g_body, sizeof g_body, now);
        if (n < 0)
            return respond(c, m, 500, NULL, NULL, NULL, 0);
        return respond(c, m, 200, NULL, n ? PLIST_TYPE : NULL, g_body, (size_t)n);
    }
    if (is_post && rtsp_path_ends(m, "/command"))
        return on_command(c, m);
    c->not_found++;
    wlcp_log(WL_INFO, "%.*s request not handled (404)", (int)(m->mlen > 16 ? 16 : m->mlen), m->method);
    return respond(c, m, 404, NULL, NULL, NULL, 0);
}

/* open sealed frames from in into plain */
static int unseal(ctrl_conn *c)
{
    for (;;) {
        size_t used = 0, pl = 0;
        int r = frame_open(&c->rd, c->in, c->ilen, c->plain + c->plen, c->pcap - c->plen, &used, &pl);
        if (r == FRAME_NEED_MORE)
            break;
        if (r != FRAME_OK) {
            wlcp_log(WL_WARN, "control %s: frame error %d", c->mask, r);
            return -1;
        }
        memmove(c->in, c->in + used, c->ilen - used);
        c->ilen -= used;
        c->plen += pl;
    }
    if (c->ilen == c->icap)
        return -1;
    return 0;
}

/* after pair-verify: the request buffers grow to body_max (one iAPSendMessage carries a whole iAP2 packet) */
static int grow_full(ctrl_conn *c)
{
    size_t pcap = c->env->conf->body_max + RTSP_MAX_HEAD, icap = icap_for(pcap);
    uint8_t *p, *i;
    if (pcap <= c->pcap)
        return 0;
    p = realloc(c->plain, pcap);
    if (!p)
        return -1;
    c->plain = p;
    i = realloc(c->in, icap);
    if (!i)
        return -1;
    c->in = i;
    c->pcap = pcap;
    c->icap = icap;
    return 0;
}

static int process(ctrl_conn *c, uint64_t now)
{
    for (;;) {
        rtsp_msg m;
        int sw = 0, r = rtsp_parse(c->plain, c->plen, c->env->conf->body_max, &m);
        size_t rest;
        if (r == RTSP_NEED_MORE) {
            if (c->plen == c->pcap)
                return -1;
            return 0;
        }
        if (r != RTSP_OK) {
            wlcp_log(WL_WARN, "control %s: bad request (%s)", c->mask, rtsp_strerror(r));
            return -1;
        }
        if (handle(c, &m, now, &sw))
            return -1;
        if (c->close_after)
            return 0; /* nothing more is read from it; flushed and closed by ctrl_conn_input */
        rest = c->plen - m.total;
        if (sw) { /* everything after the M4 request is sealed */
            if (grow_full(c)) {
                wlcp_log(WL_ERROR, "control %s: no memory for the request buffers", c->mask);
                return -1;
            }
            if (rest > c->icap)
                return -1;
            memcpy(c->in, c->plain + m.total, rest);
            c->ilen = rest;
            c->plen = 0;
            c->encrypted = 1;
            c->verified_ns = now;
            if (unseal(c))
                return -1;
            continue;
        }
        memmove(c->plain, c->plain + m.total, rest);
        c->plen = rest;
    }
}

int ctrl_conn_input(ctrl_conn *c, const uint8_t *p, size_t n, uint64_t now)
{
    c->last_rx_ns = now;
    if (c->encrypted) {
        if (n > c->icap - c->ilen)
            return -1;
        memcpy(c->in + c->ilen, p, n);
        c->ilen += n;
        if (unseal(c))
            return -1;
    } else {
        if (n > c->pcap - c->plen)
            return -1;
        memcpy(c->plain + c->plen, p, n);
        c->plen += n;
    }
    if (process(c, now))
        return -1;
    flush(c);
    if (c->close_after) /* the error reply is out (best effort: the socket buffer is empty at this point) */
        return -1;
    return c->dead ? -1 : 0;
}

static void on_ready(void *obj, int fd, short rev, uint64_t now)
{
    ctrl_conn *c = obj;
    uint8_t buf[4096];
    if (!c->used || c->dead || fd != c->fd)
        return;
    if (rev & POLLOUT)
        flush(c);
    if (rev & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = recv(c->fd, buf, sizeof buf, 0);
        if (n == 0) {
            c->dead = 1;
            return;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                c->dead = 1;
            return;
        }
        if (ctrl_conn_input(c, buf, (size_t)n, now))
            c->dead = 1;
    }
}

void ctrl_conn_add_poll(ctrl_conn *c, ap_pollset *ps)
{
    if (!c->used || c->dead)
        return;
    pollset_add(ps, c->fd, (short)(POLLIN | (c->olen ? POLLOUT : 0)), on_ready, c);
    session_add_poll(&c->sess, ps);
}

void ctrl_conn_tick(ctrl_conn *c, uint64_t now)
{
    unsigned idle;
    if (!c->used || c->dead)
        return;
    idle = c->env->conf->idle_timeout_s;
    session_tick(&c->sess, now);
    if (!c->verified && c->env->conf->preverify_timeout_s &&
        wl_elapsed_ns(now, c->opened_ns) > (uint64_t)c->env->conf->preverify_timeout_s * 1000000000ull) {
        wlcp_log(WL_INFO, "control %s: not verified within %u s, closed", c->mask, c->env->conf->preverify_timeout_s);
        if (c->pv.state) /* a phone that began pair-verify (not any hotspot client) */
            appf_err_set(c->env->conf->err_path, "E_SESSION_TIMEOUT", "verify", now / 1000000u);
        c->dead = 1;
        return;
    }
    {
        /* the event channel (touch, knob, keyframe requests for both screens, night mode) is lost for good: the phone cannot
           reopen it on this pair-verify, and a session without it keeps picture and sound but no touch and a frozen second screen
           (issue #11 tester 2026-12-16). Fail fast: end the session, the phone starts a new one with a new channel. */
        const ap_conf *cf = c->env->conf;
        int in_call = c->env->in_call && c->env->in_call(c->env->cmd_ctx, &c->sess);
        /* a call is never cut off for a phone that stopped reading (this check) or answering (the next one) */
        events_check(&c->sess.ev, now, cf->events_stall_s * 1000u, in_call);
        /* the phone reads the commands but answers none (car 2026-12-23: from the middle of a phone call on, 3 minutes until the
           stall rule saw it: no keyframe came, the cluster map stayed empty): lost too. Counted from RECORD at the earliest */
        if (c->sess.recorded)
            events_silence_check(&c->sess.ev, now, cf->events_silent_s * 1000u, in_call);
        else if (c->sess.ev.ack_wait_ns)
            c->sess.ev.ack_wait_ns = now;
        if (cf->events_lost_end_s && c->sess.recorded && c->sess.ev.lost_ns &&
            wl_elapsed_ns(now, c->sess.ev.lost_ns) >= (uint64_t)cf->events_lost_end_s * 1000000000ull) {
            wlcp_log(WL_WARN,
                     "control %s: the event channel is lost (%s, %llu ms ago) and the phone cannot reopen it: session ended so the "
                     "phone starts a new one (touch, keyframes, night mode); %lu stale commands were dropped",
                     c->mask, c->sess.ev.lost_why, (unsigned long long)(wl_elapsed_ns(now, c->sess.ev.lost_ns) / 1000000u), c->sess.ev.dropped_old);
            c->lost = !c->sess.ev.closed_by_phone_ns; /* a phone that closed it is leaving */
            c->dead = 1;
            return;
        }
    }
    if (idle) {
        /* anything from the phone counts: control bytes, keep-alive beacons, timing replies, stream data, event channel (with the
           screen taken by the car the phone may send only keep-alive beacons every ~10 s) */
        uint64_t last = c->last_rx_ns, silent;
        if (c->sess.last_activity_ns > last)
            last = c->sess.last_activity_ns;
        if (c->sess.ev.last_rx_ns > last)
            last = c->sess.ev.last_rx_ns;
        silent = wl_elapsed_ns(now, last);
        {
            /* V5-8 (visit 4: Wi-Fi off in the phone -> black screen for ~48 s): the phone is gone when nothing came for
               gone_silence_s AND our timing requests (every ~3 s) went unanswered several times in a row. Video is never the
               signal (a static screen sends no frames for half a minute); timing and feedback keep flowing through it. */
            const ap_conf *cf = c->env->conf;
            unsigned miss = c->sess.tc.sent - c->sess.tc.sent_at_rx;
            /* visit 6 live drive (2026-12-04): the phone closed the event channel at 53.8 s and the rule below fired at 68.9 s. A phone that
               closed it itself is leaving: gone_after_events_s of silence and one timing request unanswered since then are enough */
            if (c->sess.ev.closed_by_phone_ns != c->evclose_ns) {
                c->evclose_ns = c->sess.ev.closed_by_phone_ns;
                c->evclose_sent = c->sess.tc.sent;
            }
            /* also before RECORD (car 2026-12-17): a phone that closed the event channel of a set-up session has given it up */
            if (cf->gone_after_events_s && (c->sess.recorded || c->sess.active) && c->evclose_ns &&
                silent > (uint64_t)cf->gone_after_events_s * 1000000000ull) {
                unsigned from = c->sess.tc.sent_at_rx > c->evclose_sent ? c->sess.tc.sent_at_rx : c->evclose_sent;
                unsigned since = c->sess.tc.sent - from;
                if (since >= 1) {
                    wlcp_log(WL_INFO,
                             "control %s: the phone is gone: event channel closed by the phone %llu ms ago, nothing for %llu ms, %u timing "
                             "requests unanswered",
                             c->mask, (unsigned long long)(wl_elapsed_ns(now, c->evclose_ns) / 1000000u),
                             (unsigned long long)(silent / 1000000u), since);
                    c->dead = 1;
                    return;
                }
            }
            if (cf->gone_timing_miss && c->sess.recorded && cf->gone_silence_s < idle &&
                silent > (uint64_t)cf->gone_silence_s * 1000000000ull && miss >= cf->gone_timing_miss) {
                wlcp_log(WL_INFO, "control %s: the phone is gone: nothing for %llu ms and %u timing requests unanswered in a row",
                         c->mask, (unsigned long long)(silent / 1000000u), miss);
                c->lost = !c->sess.ev.closed_by_phone_ns;
                c->dead = 1;
                return;
            }
            /* car 2026-12-17: the phone gave up a first session between SETUP and RECORD (its Wi-Fi address went away) and closed
               its sockets without anything reaching us; the connection ended only ~9 s later. A phone still starting the session
               answers every timing request (also while the /info answer is on its way), so silence plus unanswered timing before
               RECORD means it left: end it early, the session file disappears and wlcpd sends CarPlayStartSession again. Armed only
               after at least one timing response in this session (a phone that never answered may simply be slow to start its
               timing port); off by default (setup_gone_miss = 0): the dnsmasq fix of wlcp-guard removes the main trigger. */
            if (cf->setup_gone_miss && c->sess.active && !c->sess.recorded && c->sess.timing_on && c->sess.tc.received > 0 &&
                cf->setup_gone_s < idle &&
                silent > (uint64_t)cf->setup_gone_s * 1000000000ull && miss >= cf->setup_gone_miss) {
                wlcp_log(WL_INFO,
                         "control %s: the phone is gone before RECORD: nothing for %llu ms and %u timing requests unanswered in a row "
                         "(setup_gone_s)",
                         c->mask, (unsigned long long)(silent / 1000000u), miss);
                appf_err_set(c->env->conf->err_path, "E_SESSION_TIMEOUT", "setup", now / 1000000u);
                c->dead = 1;
                return;
            }
        }
        if (silent <= (uint64_t)idle * 1000000000ull)
            return;
        wlcp_log(WL_INFO, "control %s: nothing from the phone for %u s", c->mask, idle);
        if (!c->sess.recorded)
            appf_err_set(c->env->conf->err_path, "E_SESSION_TIMEOUT", "idle", now / 1000000u);
        c->lost = c->sess.recorded && !c->sess.ev.closed_by_phone_ns;
        c->dead = 1;
    }
}

int ctrl_conn_timeout_ms(const ctrl_conn *c, uint64_t now)
{
    int t;
    if (!c->used || c->dead)
        return -1;
    t = session_timeout_ms(&c->sess, now);
    /* the event channel rules above need a tick while they can still fire (review L2) */
    if (c->sess.ev.ack_wait_ns && c->env->conf->events_silent_s && c->sess.recorded && (t < 0 || t > 1000))
        t = 1000;
    if (((c->sess.ev.out_wait_ns && c->env->conf->events_stall_s) ||
         (c->sess.ev.lost_ns && c->env->conf->events_lost_end_s && c->sess.recorded)) && (t < 0 || t > 250))
        t = 250;
    return t;
}

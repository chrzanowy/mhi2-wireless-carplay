/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Event channel, see events.h. Translated from LIVI livi-cp/src/stack/events.rs (on_event_connection, on_event_bytes,
 * send_event_command, send_hid, send_night_mode, force_keyframe) and commands.rs (requestUI, requestSiri) to a poll() state
 * machine. */
#include "events.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bplist.h"
#include "pair.h"
#include "rtsp.h"
#include "wl_clock.h"
#include "wlcp_log.h"

#define PLIST_TYPE "application/x-apple-binary-plist"

void events_init(ap_events *e)
{
    memset(e, 0, sizeof *e);
    e->lfd = e->fd = -1;
}

static void drop_conn(ap_events *e)
{
    if (e->fd >= 0)
        close(e->fd);
    e->fd = -1;
    e->keyed = 0;
    e->olen = e->ilen = e->plainlen = 0;
    e->out_wait_ns = 0;
    e->ack_wait_ns = e->call_ns = 0;
    e->ack_due = 0;
    e->ack_logged = 0;
}

/* the channel is gone for good on this pair-verify: the phone cannot open it again (one connection per pair-verify), so the
   session has no touch, no keyframe requests, no night mode any more; ctrl_conn ends it after events_lost_end_s */
static void mark_lost(ap_events *e, uint64_t now, const char *why)
{
    if (e->lost_ns)
        return;
    e->lost_ns = now ? now : 1;
    snprintf(e->lost_why, sizeof e->lost_why, "%s", why);
}

/* fail fast: a frame that does not open, a message that does not parse, a send error or an overflow cannot be skipped (the
   stream nonces count on, the next message's start is unknown): drop the channel and mark it lost */
static void fail(ap_events *e, uint64_t now, const char *why)
{
    wlcp_log(WL_WARN, "events: %s, channel dropped (sent %u, replies %u, %lu stale commands dropped)", why, e->sent, e->replies,
             e->dropped_old);
    drop_conn(e);
    mark_lost(e, now, why);
}

int events_open(ap_events *e, const char *addr, unsigned port, uint32_t peer_ip, const uint8_t shared[32])
{
    events_close(e);
    e->lfd = net_tcp_listen(addr, port, 2, &e->port);
    if (e->lfd < 0)
        return -1;
    e->peer_ip = peer_ip;
    memcpy(e->shared, shared, 32);
    if (e->keyed_once) /* review M2: a new session SETUP on the same pair-verify: the phone's new connection will be refused */
        mark_lost(e, ap_now_ns(), "cannot be reopened on this pair-verify (a second session SETUP)");
    return 0;
}

void events_close(ap_events *e)
{
    drop_conn(e);
    if (e->lfd >= 0)
        close(e->lfd);
    e->lfd = -1;
    memset(e->shared, 0, sizeof e->shared);
    memset(&e->rd, 0, sizeof e->rd);
    memset(&e->wr, 0, sizeof e->wr);
    e->plen = 0;
    e->iap_cnt = 0;
    e->iap_pend = 0;
    e->drop_pend = 0;
    e->lost_ns = 0;
    e->lost_why[0] = 0;
}

int events_connected(const ap_events *e) { return e->fd >= 0 && e->keyed; }

static void cseq_mark(ap_events *e, unsigned long cseq, int iap)
{
    unsigned b = (unsigned)(cseq % EV_CSEQ_MAP);
    if (iap)
        e->iap_cseq[b / 8] = (uint8_t)(e->iap_cseq[b / 8] | (1u << (b % 8)));
    else
        e->iap_cseq[b / 8] = (uint8_t)(e->iap_cseq[b / 8] & ~(1u << (b % 8)));
}

static int cseq_is_iap(const ap_events *e, unsigned long cseq)
{
    unsigned b = (unsigned)(cseq % EV_CSEQ_MAP);
    return (e->iap_cseq[b / 8] >> (b % 8)) & 1;
}

/* pend entries: flags (1 byte), body length (4 bytes, little endian), target key (4 bytes), plist body */
enum { ENT_IAP = 1, ENT_HID = 2, ENT_KF = 4, ENT_NIGHT = 8, ENT_UI_APPEAR = 16, ENT_MAP_APPEAR = 32 };
/* the day/night commands whose replies are logged by name (car test 2026-12-17: does the phone take them?) */
#define ENT_WATCHED (ENT_NIGHT | ENT_UI_APPEAR | ENT_MAP_APPEAR)

static const char *watched_name(uint8_t fl)
{
    if (fl & ENT_UI_APPEAR)
        return "uiAppearanceUpdate";
    if (fl & ENT_MAP_APPEAR)
        return "mapAppearanceUpdate";
    return "setNightMode";
}

/* a watched command was sealed with this CSeq: remembered (ring) until its reply */
static void watch_sealed(ap_events *e, unsigned long cseq, uint8_t fl)
{
    ev_watch *w = &e->watch[e->watch_next++ % EV_WATCH_RING];
    w->cseq = cseq;
    w->what = watched_name(fl);
}

/* the name of the watched command with this CSeq (forgotten now); NULL = not a watched one */
static const char *watch_reply(ap_events *e, unsigned long cseq)
{
    unsigned i;
    for (i = 0; cseq && i < EV_WATCH_RING; i++)
        if (e->watch[i].cseq == cseq) {
            e->watch[i].cseq = 0;
            return e->watch[i].what;
        }
    return NULL;
}

static uint32_t ent_key(const uint8_t *h)
{
    return (uint32_t)h[5] | (uint32_t)h[6] << 8 | (uint32_t)h[7] << 16 | (uint32_t)h[8] << 24;
}

static size_t ent_len(const uint8_t *h)
{
    return (size_t)h[1] | (size_t)h[2] << 8 | (size_t)h[3] << 16 | (size_t)h[4] << 24;
}

static uint8_t g_req[EV_IAP_MAX + 1024];

/* what a command is, for the log line about an unanswered one: the type string of its plist */
static const char *const g_names[] = {"?", "iAPSendMessage", "forceKeyFrame", "hidSendReport", "setNightMode", "uiAppearanceUpdate",
                                      "mapAppearanceUpdate", "changeModes", "requestUI", "requestSiri", "changeMapZoomLevel"};
static uint8_t name_of(uint8_t fl, const uint8_t *body, size_t n)
{
    unsigned i;
    if (fl & ENT_IAP)
        return 1; /* up to 64 KiB of packet data: not searched */
    for (i = 2; i < sizeof g_names / sizeof g_names[0]; i++) {
        size_t l = strlen(g_names[i]), k;
        for (k = 0; k + l <= n; k++)
            if (body[k] == (uint8_t)g_names[i][0] && !memcmp(body + k, g_names[i], l))
                return (uint8_t)i;
    }
    return 0;
}

/* seal pending commands into out, whole requests only, while out holds less than EV_OUT_SOFT (one may go over it); each gets its
   CSeq now, so the CSeq sequence the phone sees has no gaps whatever was dropped from pend */
static void seal_pending(ap_events *e)
{
    size_t off = 0;
    while (off < e->plen && e->olen < EV_OUT_SOFT) {
        uint8_t fl = e->pend[off];
        size_t bl = ent_len(e->pend + off), need;
        int n = rtsp_write_request(g_req, sizeof g_req, "POST", "/command", "RTSP/1.0", e->cseq + 1, NULL, PLIST_TYPE,
                                   e->pend + off + EV_ENT_HEAD, bl);
        long r;
        if (n < 0)
            break; /* cannot happen: g_req holds the largest body */
        need = (size_t)n + ((size_t)n / FRAME_HAP_MAX_PLAIN + 1) * FRAME_OVERHEAD;
        if (need > EV_OUT_CAP - e->olen)
            break;
        r = frame_seal_stream(&e->wr, g_req, (size_t)n, e->out + e->olen, EV_OUT_CAP - e->olen);
        if (r < 0)
            break;
        e->cseq++;
        cseq_mark(e, e->cseq, fl & ENT_IAP);
        e->names[e->cseq % EV_NAME_RING] = name_of(fl, e->pend + off + EV_ENT_HEAD, bl);
        if (!e->ack_due++)
            e->ack_wait_ns = ap_now_ns();
        if (fl & ENT_WATCHED)
            watch_sealed(e, e->cseq, fl);
        e->olen += (size_t)r;
        off += EV_ENT_HEAD + bl;
        e->sent++;
        if (fl & ENT_IAP) {
            e->iap_pend -= EV_ENT_HEAD + bl;
            e->iap_cnt--;
        }
        if (fl & ENT_HID)
            e->drop_pend -= EV_ENT_HEAD + bl;
    }
    if (off) {
        memmove(e->pend, e->pend + off, e->plen - off);
        e->plen -= off;
    }
}

static void remove_at(ap_events *e, size_t off)
{
    size_t el = EV_ENT_HEAD + ent_len(e->pend + off);
    if (e->pend[off] & ENT_HID)
        e->drop_pend -= el;
    memmove(e->pend + off, e->pend + off + el, e->plen - off - el);
    e->plen -= el;
    e->dropped_old++;
}

/* the offset of the oldest entry of this kind and key in pend (the caller queues a newer one of the same); -1 none */
static long stale_of(const ap_events *e, uint8_t kind, uint32_t key)
{
    size_t off = 0;
    while (off < e->plen) {
        const uint8_t *h = e->pend + off;
        if ((h[0] & kind) && ent_key(h) == key)
            return (long)off;
        off += EV_ENT_HEAD + ent_len(h);
    }
    return -1;
}

static void enqueue(ap_events *e, uint8_t fl, uint32_t key, const uint8_t *body, size_t n)
{
    uint8_t *h = e->pend + e->plen;
    h[0] = fl;
    h[1] = (uint8_t)n;
    h[2] = (uint8_t)(n >> 8);
    h[3] = (uint8_t)(n >> 16);
    h[4] = (uint8_t)(n >> 24);
    h[5] = (uint8_t)key;
    h[6] = (uint8_t)(key >> 8);
    h[7] = (uint8_t)(key >> 16);
    h[8] = (uint8_t)(key >> 24);
    memcpy(h + EV_ENT_HEAD, body, n);
    e->plen += EV_ENT_HEAD + n;
    if (fl & ENT_IAP) {
        e->iap_pend += EV_ENT_HEAD + n;
        e->iap_cnt++;
    }
    if (fl & ENT_HID)
        e->drop_pend += EV_ENT_HEAD + n;
}

void events_iap_report(ap_events *e, uint64_t now)
{
    if (!e->iap_bad_unlogged)
        return;
    wlcp_log(WL_WARN, "events: %lu more non-200 replies to iAPSendMessage (last status %d), %lu in all on this channel",
             e->iap_bad_unlogged, e->iap_bad_last, e->iap_bad);
    e->iap_bad_unlogged = 0;
    e->iap_bad_log_ns = now;
}

/* a non-200 reply to an iAPSendMessage: the phone may answer every link packet that way, so not one line each */
static void iap_bad_reply(ap_events *e, int status, unsigned long cs, uint64_t now)
{
    e->iap_bad++;
    e->iap_bad_last = status;
    if (e->iap_bad == 1) {
        wlcp_log(WL_WARN, "events: phone answered %d to iAPSendMessage cseq %lu (more such replies are summed up, at most one line "
                          "per %u s)", status, cs, EV_IAP_BAD_LOG_MS / 1000u);
        e->iap_bad_log_ns = now;
        return;
    }
    e->iap_bad_unlogged++;
    if (wl_elapsed_ns(now, e->iap_bad_log_ns) >= (uint64_t)EV_IAP_BAD_LOG_MS * 1000000ull)
        events_iap_report(e, now);
}

static void flush(ap_events *e)
{
    while (e->fd >= 0 && e->olen) {
        ssize_t n = send(e->fd, e->out, e->olen, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                if (!e->out_wait_ns)
                    e->out_wait_ns = ap_now_ns();
                return;
            }
            {
                char why[48];
                snprintf(why, sizeof why, "send failed (errno %d)", errno);
                fail(e, ap_now_ns(), why);
            }
            return;
        }
        e->out_wait_ns = 0;
        memmove(e->out, e->out + n, e->olen - (size_t)n);
        e->olen -= (size_t)n;
        if (e->plen)
            seal_pending(e);
    }
    if (e->fd >= 0 && e->plen)
        seal_pending(e); /* out emptied below EV_OUT_SOFT: more of pend goes in (sent with the next POLLOUT) */
    if (e->fd >= 0 && e->olen && !e->out_wait_ns)
        e->out_wait_ns = ap_now_ns();
}

static void drop_note(ap_events *e)
{
    if (!e->drop_logged && e->fd >= 0) {
        e->drop_logged = 1;
        wlcp_log(WL_WARN, "%s", "events: the phone takes the commands slower than they come: stale keyframe / night mode / touch "
                                "commands give way to a newer one of the same kind and target (counted, summed up when the channel ends)");
    }
}

/* kind: 0 (never dropped), ENT_HID, ENT_KF, ENT_NIGHT, ENT_UI_APPEAR or ENT_MAP_APPEAR with the target key */
static int queue_cmd(ap_events *e, const uint8_t *plist, size_t n, uint8_t kind, uint32_t key)
{
    size_t el = EV_ENT_HEAD + n;
    long off;
    if (e->lfd < 0 && e->fd < 0) {
        e->dropped++;
        return -1;
    }
    if (e->lost_ns) { /* nothing reaches the phone any more; the session ends shortly (review L3) */
        e->dropped++;
        return -1;
    }
    if (kind == ENT_KF || kind == ENT_NIGHT || kind == ENT_UI_APPEAR || kind == ENT_MAP_APPEAR)
        while ((off = stale_of(e, kind, key)) >= 0) {
            remove_at(e, (size_t)off);
            drop_note(e);
        }
    if (kind == ENT_HID)
        while ((e->drop_pend + el > EV_DROP_PEND_MAX || e->plen + el > EV_PEND_CAP) && (off = stale_of(e, ENT_HID, key)) >= 0) {
            remove_at(e, (size_t)off);
            drop_note(e);
        }
    if (e->plen + el > EV_PEND_CAP) {
        e->dropped++;
        wlcp_log(WL_WARN, "events: queue full, command dropped (%lu bytes)", (unsigned long)n);
        return -1;
    }
    enqueue(e, kind, key, plist, n);
    if (events_connected(e)) {
        seal_pending(e);
        flush(e);
    }
    return 0;
}

int events_send_plist(ap_events *e, const uint8_t *plist, size_t n) { return queue_cmd(e, plist, n, 0, 0); }

static bpw_node g_nodes[64];
static char g_arena[256];
static uint8_t g_plist[2048];

static int send_built(ap_events *e, bp_writer *w, uint32_t root, const char *what, uint8_t kind, uint32_t key)
{
    long n = bpw_serialize(w, root, g_plist, sizeof g_plist);
    if (n < 0) {
        wlcp_log(WL_ERROR, "events: %s not serialized (%s)", what, bp_strerror((int)n));
        return -1;
    }
    /* forceKeyFrame (the cluster's periodic keyframes, several a second) and hidSendReport (every touch move) are counted in
       the statistics, not logged one by one: at the unit's log_level 3 they pushed the session start out of airplayd.log
       within 5 minutes (car test 2026-12-13). Every other event (setNightMode, requestUI, changeModes, ...) stays visible. */
    if (strcmp(what, "forceKeyFrame") && strcmp(what, "hidSendReport"))
        wlcp_log(WL_DEBUG, "events: > %s (%ld bytes)", what, n); /* the CSeq is given when it is sealed (review L1) */
    return queue_cmd(e, g_plist, (size_t)n, kind, key);
}

/* the display a keyframe request is for: FNV-1a of its uuid (0 = the main display, no uuid) */
static uint32_t key_of(const char *uuid)
{
    uint32_t h = 2166136261u;
    if (!uuid)
        return 0;
    for (; *uuid; uuid++)
        h = (h ^ (uint8_t)*uuid) * 16777619u;
    return h | 1u;
}

int events_force_keyframe(ap_events *e, const char *uuid)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "forceKeyFrame");
    p = bpw_dict(&w);
    if (uuid)
        bpw_put_str(&w, p, "uuid", uuid);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "forceKeyFrame", ENT_KF, key_of(uuid));
}

int events_request_ui(ap_events *e, const char *url)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "requestUI");
    if (url) {
        p = bpw_dict(&w);
        bpw_put_str(&w, p, "url", url);
        bpw_put(&w, r, "params", p);
    }
    return send_built(e, &w, r, "requestUI", 0, 0);
}

int events_set_night_mode(ap_events *e, int night)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "setNightMode");
    p = bpw_dict(&w);
    bpw_put_bool(&w, p, "nightMode", night);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "setNightMode", ENT_NIGHT, 1);
}

/* uiAppearanceUpdate / mapAppearanceUpdate {uuid, appearanceMode, appearanceSetting}: the command names and params of the stock
   CarPlay SDK on MIB2 (its UIAppearanceUpdate / MapAppearanceUpdate wrappers; facts from reverse-engineering notes, no code) */
static int appearance_update(ap_events *e, int map, const char *uuid, unsigned mode, unsigned setting)
{
    const char *type = map ? "mapAppearanceUpdate" : "uiAppearanceUpdate";
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", type);
    p = bpw_dict(&w);
    bpw_put_str(&w, p, "uuid", uuid);
    bpw_put_uint(&w, p, "appearanceMode", mode);
    bpw_put_uint(&w, p, "appearanceSetting", setting);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, type, map ? ENT_MAP_APPEAR : ENT_UI_APPEAR, key_of(uuid));
}

int events_ui_appearance_update(ap_events *e, const char *uuid, unsigned mode, unsigned setting)
{
    return appearance_update(e, 0, uuid, mode, setting);
}

int events_map_appearance_update(ap_events *e, const char *uuid, unsigned mode, unsigned setting)
{
    return appearance_update(e, 1, uuid, mode, setting);
}

int events_change_modes(ap_events *e, const ap_mode_req *q, unsigned n)
{
    bp_writer w;
    uint32_t r, p, arr;
    unsigned i;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "changeModes");
    p = bpw_dict(&w);
    arr = bpw_array(&w);
    for (i = 0; i < n; i++) {
        uint32_t d = bpw_dict(&w);
        bpw_put_uint(&w, d, "resourceID", q[i].resource_id);
        bpw_put_uint(&w, d, "transferType", q[i].transfer_type);
        if (q[i].priority)
            bpw_put_uint(&w, d, "transferPriority", q[i].priority);
        if (q[i].take_c)
            bpw_put_uint(&w, d, "takeConstraint", q[i].take_c);
        if (q[i].borrow_c)
            bpw_put_uint(&w, d, "borrowConstraint", q[i].borrow_c);
        if (q[i].unborrow_c)
            bpw_put_uint(&w, d, "unborrowConstraint", q[i].unborrow_c);
        bpw_add(&w, arr, d);
    }
    bpw_put(&w, p, "resources", arr);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "changeModes", 0, 0);
}

int events_hid_report(ap_events *e, uint32_t uid, const uint8_t *report, size_t n)
{
    bp_writer w;
    uint32_t r;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "hidSendReport");
    bpw_put_str(&w, r, "uuid", bpw_printf(&w, "%x", (unsigned)uid));
    bpw_put_data(&w, r, "hidReport", report, n);
    return send_built(e, &w, r, "hidSendReport", ENT_HID, uid);
}

int events_request_siri(ap_events *e, unsigned action)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "requestSiri");
    p = bpw_dict(&w);
    bpw_put_uint(&w, p, "siriAction", action);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "requestSiri", 0, 0);
}

int events_change_map_zoom(ap_events *e, int zoom_in, const char *uuid)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "changeMapZoomLevel");
    p = bpw_dict(&w);
    bpw_put_uint(&w, p, "zoomDirection", zoom_in ? 0u : 1u);
    if (uuid)
        bpw_put_str(&w, p, "uuid", uuid);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "changeMapZoomLevel", 0, 0);
}

static bpw_node g_inodes[8];
static char g_iarena[16];
static uint8_t g_iplist[EV_IAP_MAX + 128];

int events_iap_send(ap_events *e, const uint8_t *pkt, size_t n)
{
    bp_writer w;
    uint32_t r, p;
    long len;
    if (!events_connected(e) || n > EV_IAP_MAX)
        return -1;
    /* checked before the plist is built: a stalled link asks again every loop round */
    if (e->plen + n + 128 + EV_ENT_HEAD > EV_PEND_CAP - EV_PEND_RESERVE || e->iap_cnt >= EV_IAP_RING ||
        (e->iap_pend && e->iap_pend + n + 128 + EV_ENT_HEAD > EV_IAP_PEND_MAX))
        return 1;
    bpw_init(&w, g_inodes, 8, g_iarena, sizeof g_iarena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "iAPSendMessage");
    p = bpw_dict(&w);
    bpw_put_data(&w, p, "data", pkt, n);
    bpw_put(&w, r, "params", p);
    len = bpw_serialize(&w, r, g_iplist, sizeof g_iplist);
    if (len < 0)
        return -1;
    if (e->plen + (size_t)len + EV_ENT_HEAD > EV_PEND_CAP - EV_PEND_RESERVE ||
        (e->iap_pend && e->iap_pend + (size_t)len + EV_ENT_HEAD > EV_IAP_PEND_MAX))
        return 1;
    enqueue(e, ENT_IAP, 0, g_iplist, (size_t)len);
    e->iap_sent++;
    seal_pending(e);
    flush(e);
    return 0;
}

static void on_accept(void *obj, int fd, short rev, uint64_t now)
{
    ap_events *e = obj;
    uint32_t ip;
    uint16_t port;
    pair_channel_keys k;
    char mask[20];
    int c;
    (void)rev;
    (void)now;
    if (fd != e->lfd)
        return;
    c = net_accept(e->lfd, &ip, &port);
    if (c < 0)
        return;
    net_mask_ip(ip, mask);
    /* one keyed connection per pair-verify secret (review B-W1): the event keys come from that secret alone and both nonce
       counters start at 0 on a connection, so a second connection (a reconnect, or after a new session SETUP on the same
       control connection) would reuse (key, nonce) pairs. The phone gets new keys by verifying a new control connection. */
    if (ip != e->peer_ip || e->fd >= 0 || e->keyed_once) {
        wlcp_log(WL_WARN, "events: connection from %s refused (%s)", mask,
                 ip != e->peer_ip ? "not the phone" : e->fd >= 0 ? "already connected" : "one connection per pair-verify");
        close(c);
        e->refused++;
        return;
    }
    if (pair_derive_events_keys(e->shared, 32, &k) != PAIR_OK) {
        close(c);
        return;
    }
    e->fd = c;
    e->closed_by_phone_ns = 0;
    frame_dir_init(&e->rd, k.read_key);
    frame_dir_init(&e->wr, k.write_key);
    frame_dir_set_max(&e->wr, FRAME_HAP_MAX_PLAIN);
    memset(&k, 0, sizeof k);
    e->keyed = 1;
    e->keyed_once = 1;
    e->connects++;
    e->drop_logged = 0;
    wlcp_log(WL_INFO, "events: phone connected from %s, %lu bytes queued", mask, (unsigned long)e->plen);
    seal_pending(e);
    flush(e);
}

static void handle_messages(ap_events *e, uint64_t now)
{
    size_t off = 0;
    for (;;) {
        rtsp_msg m;
        int r = rtsp_parse(e->plain + off, e->plainlen - off, EV_IN_CAP, &m);
        if (r == RTSP_NEED_MORE)
            break;
        if (r != RTSP_OK) {
            char why[64];
            snprintf(why, sizeof why, "bad message from the phone (%s)", rtsp_strerror(r));
            fail(e, now, why);
            return;
        }
        if (m.is_response) {
            unsigned long cs = 0;
            const char *what;
            e->replies++;
            if (e->ack_due)
                e->ack_due--;
            e->ack_wait_ns = e->ack_due ? now : 0;
            if (e->ack_logged) {
                e->ack_logged = 0;
                wlcp_log(WL_INFO, "events: the phone answers again (%u commands still unanswered)", e->ack_due);
            }
            e->last_status = m.status;
            if (rtsp_get_ulong(&m, "CSeq", &cs) == 0)
                e->last_reply_cseq = cs;
            what = watch_reply(e, cs);
            if (what) { /* day/night commands: every reply logged by name (rare: only on a change of the car's day/night) */
                e->watch_status = m.status;
                e->watch_what = what;
                wlcp_log(m.status == 200 ? WL_INFO : WL_WARN, "events: phone answered %d to %s cseq %lu", m.status, what, cs);
            }
            if (m.status != 200) {
                e->bad_replies++;
                if (!what && cs && cseq_is_iap(e, cs))
                    iap_bad_reply(e, m.status, cs, now);
                else if (!what)
                    wlcp_log(WL_WARN, "events: phone answered %d to cseq %lu", m.status, cs);
            }
        } else { /* a request from the phone on the event channel: acknowledge (LIVI does the same) */
            uint8_t resp[256], sealed[256 + 2 * FRAME_OVERHEAD];
            size_t cl = 0;
            const char *cseq = rtsp_get(&m, "CSeq", &cl);
            int n = rtsp_write_response(resp, sizeof resp, m.proto, m.prlen, 200, cseq, cl, NULL, NULL, NULL, 0);
            long s;
            e->requests_in++;
            wlcp_log(WL_INFO, "events: request %.*s from the phone (%lu body bytes), answered 200", (int)(m.mlen > 16 ? 16 : m.mlen),
                     m.method, (unsigned long)m.blen);
            if (n > 0 && (s = frame_seal_stream(&e->wr, resp, (size_t)n, sealed, sizeof sealed)) > 0 &&
                (size_t)s <= EV_OUT_CAP - e->olen) {
                memcpy(e->out + e->olen, sealed, (size_t)s);
                e->olen += (size_t)s;
            }
        }
        off += m.total;
    }
    if (off) {
        memmove(e->plain, e->plain + off, e->plainlen - off);
        e->plainlen -= off;
    }
}

static void on_conn(void *obj, int fd, short rev, uint64_t now)
{
    ap_events *e = obj;
    if (fd != e->fd)
        return;
    if (rev & POLLIN)
        e->last_rx_ns = now;
    if (rev & POLLOUT)
        flush(e);
    if (e->fd < 0)
        return;
    if (rev & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = recv(e->fd, e->in + e->ilen, EV_IN_CAP - e->ilen, 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            wlcp_log(WL_INFO, "events: phone closed the event channel (sent %u, replies %u, %lu stale commands dropped)", e->sent,
                     e->replies, e->dropped_old);
            drop_conn(e);
            e->closed_by_phone_ns = now ? now : 1;
            mark_lost(e, now, "closed by the phone");
            return;
        }
        if (n < 0)
            return;
        e->ilen += (size_t)n;
        for (;;) {
            size_t used = 0, pl = 0;
            int r = frame_open(&e->rd, e->in, e->ilen, e->plain + e->plainlen, EV_IN_CAP - e->plainlen, &used, &pl);
            if (r == FRAME_NEED_MORE)
                break;
            if (r != FRAME_OK) {
                char why[48];
                snprintf(why, sizeof why, "frame error %d (the stream cannot be resumed)", r);
                fail(e, now, why);
                return;
            }
            memmove(e->in, e->in + used, e->ilen - used);
            e->ilen -= used;
            e->plainlen += pl;
        }
        if (e->ilen == EV_IN_CAP) {
            fail(e, now, "input overflow");
            return;
        }
        handle_messages(e, now);
        flush(e);
    }
}

void events_add_poll(ap_events *e, ap_pollset *ps)
{
    if (e->lfd >= 0 && !net_accept_pause_ms())
        pollset_add(ps, e->lfd, POLLIN, on_accept, e);
    if (e->fd >= 0)
        pollset_add(ps, e->fd, (short)(POLLIN | (e->olen ? POLLOUT : 0)), on_conn, e);
}

void events_check(ap_events *e, uint64_t now, unsigned stall_ms, int in_call)
{
    uint64_t need = (uint64_t)stall_ms * 1000000ull;
    if (in_call)
        e->call_ns = now;
    if (!stall_ms || e->fd < 0 || !e->olen || !e->out_wait_ns)
        return;
    if (!in_call && wl_elapsed_ns(now, e->out_wait_ns) >= need && (!e->call_ns || wl_elapsed_ns(now, e->call_ns) >= need)) {
        char why[64];
        snprintf(why, sizeof why, "stalled (%lu bytes not taken for %u ms)", (unsigned long)e->olen, stall_ms);
        fail(e, now, why);
    }
}

void events_silence_check(ap_events *e, uint64_t now, unsigned silent_ms, int in_call)
{
    uint64_t need = (uint64_t)silent_ms * 1000000ull;
    if (in_call)
        e->call_ns = now;
    if (!silent_ms || e->fd < 0 || !e->ack_wait_ns || wl_elapsed_ns(now, e->ack_wait_ns) < need)
        return;
    if (!e->ack_logged) {
        unsigned long cs = e->cseq - e->ack_due + 1; /* answered in order: the oldest one waiting */
        e->ack_logged = 1;
        wlcp_log(WL_WARN, "events: the phone answers no command for %u ms (sent %u, replies %u, first unanswered: %s cseq %lu)%s", silent_ms,
                 e->sent, e->replies, e->ack_due <= EV_NAME_RING ? g_names[e->names[cs % EV_NAME_RING]] : "?", cs,
                 in_call ? ": a phone call is on, the session goes on until it ends" : "");
    }
    if (!in_call && (!e->call_ns || wl_elapsed_ns(now, e->call_ns) >= need)) {
        char why[64];
        snprintf(why, sizeof why, "no answer to %u commands for %u s", e->ack_due,
                 (unsigned)(wl_elapsed_ns(now, e->ack_wait_ns) / 1000000000ull));
        fail(e, now, why);
    }
}

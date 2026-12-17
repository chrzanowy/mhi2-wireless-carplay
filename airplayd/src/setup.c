/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Session and streams, see setup.h. Translated from LIVI livi-cp/src/stack/setup.rs (handle_setup, setup_screen, setup_audio),
 * teardown.rs, feedback.rs (build_feedback) and data_streams.rs (setup_data_stream, iAP UUID) to C with poll()-driven sockets.
 * Differences: no media is played yet (data is counted and handed to callbacks), "iAPChannel" and "viewAreas" are offered in
 * enabledFeatures only when configured, and the /feedback stream entries use the key "sr" (a real), as the phone parsed it from
 * a Carlinkit adapter ("Feedback received, streams: [{type: 102, sr: 48000.0}]", phone-carlinkit-20261120.md 5.3) instead of
 * LIVI's "sampleRate". */
#include "setup.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include "bplist.h"
#include "pair.h"
#include "wlcp_log.h"

#define AAC_LC_44K_STEREO 0x400000u
#define AAC_LC_48K_STEREO 0x800000u
#define OPUS_MONO_ANY 0x70000000u

static bpw_node g_nodes[96];
static char g_arena[256];

static void close_fd(int *fd)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
}

void session_init(ap_session *s, const ap_conf *c, const ap_callbacks *cb, uint32_t peer_ip, const uint8_t shared[32])
{
    int i;
    memset(s, 0, sizeof *s);
    s->conf = c;
    s->cb = cb;
    s->peer_ip = peer_ip;
    memcpy(s->shared, shared, 32);
    s->tfd = s->kfd = -1;
    events_init(&s->ev);
    for (i = 0; i < AP_MAX_STREAMS; i++)
        s->st[i].lfd = s->st[i].dfd = s->st[i].cfd = -1;
    stream_id_init(&s->ids);
    s->next_data_stream_id = 1;
}

static const char *type_name(unsigned t)
{
    switch (t) {
    case AP_ST_MAIN_AUDIO: return "main audio";
    case AP_ST_ALT_AUDIO: return "alt audio";
    case AP_ST_MAIN_HIGH_AUDIO: return "main high audio";
    case AP_ST_MAIN_SCREEN: return "main screen";
    case AP_ST_ALT_SCREEN: return "alt screen";
    case AP_ST_DATA: return "data stream";
    default: return "?";
    }
}

static void stream_close(ap_session *s, ap_stream *st)
{
    if (!st->used)
        return;
    if (s->cb && s->cb->stream_counts)
        s->cb->stream_counts(s->cb->ctx, s, st);
    wlcp_log(WL_INFO, "stream %u (%s) closed: %llu bytes, %llu packets, %llu records (%llu frames, %llu config, %llu keep-alive), %llu bad",
             st->type, type_name(st->type), (unsigned long long)st->bytes, (unsigned long long)st->packets,
             (unsigned long long)st->records, (unsigned long long)st->rec_frames, (unsigned long long)st->rec_config,
             (unsigned long long)st->rec_keepalive, (unsigned long long)st->bad);
    if (s->cb && s->cb->stream_teardown)
        s->cb->stream_teardown(s->cb->ctx, s, st);
    close_fd(&st->lfd);
    close_fd(&st->dfd);
    close_fd(&st->cfd);
    memset(st, 0, sizeof *st);
    st->lfd = st->dfd = st->cfd = -1;
}

static void close_type(ap_session *s, unsigned type)
{
    int i;
    for (i = 0; i < AP_MAX_STREAMS; i++)
        if (s->st[i].used && s->st[i].type == type)
            stream_close(s, &s->st[i]);
}

static ap_stream *stream_new(ap_session *s, unsigned type)
{
    int i;
    for (i = 0; i < AP_MAX_STREAMS; i++)
        if (!s->st[i].used) {
            ap_stream *st = &s->st[i];
            memset(st, 0, sizeof *st);
            st->lfd = st->dfd = st->cfd = -1;
            st->used = 1;
            st->type = type;
            return st;
        }
    return NULL;
}

static int derive_keys(ap_session *s, ap_stream *st, const bp_doc *d, bp_obj sd)
{
    pair_channel_keys k;
    const uint8_t *shk;
    size_t n;
    if (pair_derive_datastream_keys(s->shared, 32, st->conn_id, &k) != PAIR_OK)
        return -1;
    memcpy(st->read_key, k.read_key, 32);
    memcpy(st->write_key, k.write_key, 32);
    memset(&k, 0, sizeof k);
    if (bp_data(d, bp_dict_get(d, sd, "shk"), &shk, &n) == BP_OK && n == 32) {
        memcpy(st->read_key, shk, 32);
        st->shk = 1;
    }
    return 0;
}

static const char *baddr(const ap_session *s) { return s->bind_addr ? s->bind_addr : s->conf->listen_addr; }

static unsigned audio_port(const ap_session *s, unsigned type, int control)
{
    if (!s->conf->audio_port_base)
        return 0;
    return s->conf->audio_port_base + (type - AP_ST_MAIN_AUDIO) * 2u + (control ? 1u : 0u);
}

/* returns the reply dict node, BP_NIL with *status set on failure, or BP_NIL with *status 0 for "no entry" */
static uint32_t setup_stream(ap_session *s, bp_writer *w, const bp_doc *d, bp_obj sd, uint64_t now, int *status)
{
    uint64_t type = 0, v;
    ap_stream *st;
    uint32_t r;
    char uuid[48];
    *status = 0;
    if (bp_get_uint(d, sd, "type", &type)) {
        *status = 400;
        return BP_NIL;
    }
    if (type == AP_ST_MAIN_SCREEN || type == AP_ST_ALT_SCREEN || type == AP_ST_MAIN_AUDIO || type == AP_ST_ALT_AUDIO ||
        type == AP_ST_MAIN_HIGH_AUDIO) {
        uint64_t id = 0;
        int ir, id_neg = 0;
        /* the iPhone writes the 64-bit id as a signed plist integer: half of them have the top bit set ("negative"); the keys use the
           unsigned decimal of the same 64 bits (DataStream-Salt%llu), and the reply echoes it in the phone's own form (seen in the car
           2026-11-22: a 111 SETUP refused with 400 made the phone tear the whole session down) */
        if (bp_get_u64_bits(d, sd, "streamConnectionID", &id, &id_neg)) {
            wlcp_log(WL_WARN, "SETUP stream %u without a usable streamConnectionID", (unsigned)type);
            *status = 400;
            return BP_NIL;
        }
        ir = stream_id_accept(&s->ids, id);
        if (ir != STREAM_ID_OK) {
            wlcp_log(WL_WARN, "SETUP stream %u: streamConnectionID %s, refused", (unsigned)type,
                     ir == STREAM_ID_ZERO ? "is 0" : ir == STREAM_ID_FULL ? "history full (too many SETUPs on this connection)" : "reused");
            *status = 400;
            return BP_NIL;
        }
        {
            int i;
            for (i = 0; i < AP_MAX_STREAMS; i++) /* replaced by this SETUP, not torn down: the media side may keep its state */
                if (s->st[i].used && s->st[i].type == (unsigned)type)
                    s->st[i].replaced = 1;
        }
        close_type(s, (unsigned)type);
        if (s->cb && s->cb->stream_accept) { /* a stuck media thread: refused at once (media.h); a fixed audio port: free */
            int a = s->cb->stream_accept(s->cb->ctx, s, (unsigned)type);
            if (a) {
                *status = a;
                return BP_NIL;
            }
        }
        st = stream_new(s, (unsigned)type);
        if (!st) {
            *status = 500;
            return BP_NIL;
        }
        st->conn_id = id;
        st->setup_ns = now;
        if (derive_keys(s, st, d, sd)) {
            stream_close(s, st);
            *status = 500;
            return BP_NIL;
        }
        r = bpw_dict(w);
        bpw_put_uint(w, r, "type", type);
        if (type == AP_ST_MAIN_SCREEN || type == AP_ST_ALT_SCREEN) {
            unsigned port = type == AP_ST_MAIN_SCREEN ? s->conf->screen_port : s->conf->alt_screen_port;
            st->lfd = net_tcp_listen(baddr(s), port, 2, &st->data_port);
            if (st->lfd < 0) {
                wlcp_log(WL_ERROR, "SETUP %s: cannot listen (errno %d)", type_name(st->type), errno);
                stream_close(s, st);
                *status = 500;
                return BP_NIL;
            }
            bpw_put_uint(w, r, "dataPort", st->data_port);
            wlcp_log(WL_INFO, "SETUP %s: dataPort %u%s", type_name(st->type), st->data_port, st->shk ? ", shk key" : "");
        } else {
            uint64_t fmt = 0;
            bp_get_str(d, sd, "audioType", st->audio_type, sizeof st->audio_type);
            if (!st->audio_type[0])
                strcpy(st->audio_type, "media");
            if (!bp_get_uint(d, sd, "audioFormat", &fmt))
                st->audio_format = fmt;
            /* the phone's numbers are bounded before they size timers and buffers (review B-N4) */
            if (!bp_get_uint(d, sd, "audioLatencyMs", &v))
                st->latency_ms = v > 5000u ? 5000u : (unsigned)v;
            if ((!bp_get_uint(d, sd, "framesPerPacket", &v) || !bp_get_uint(d, sd, "spf", &v)) && v <= 8192u)
                st->spf = (unsigned)v;
            if (!bp_get_uint(d, sd, "sr", &v) && v >= 8000u && v <= 96000u)
                st->sr = (unsigned)v;
            if (!st->sr)
                st->sr = (fmt & OPUS_MONO_ANY) ? 48000u : (fmt & AAC_LC_44K_STEREO) ? 44100u : 48000u;
            if (type == AP_ST_MAIN_AUDIO && !bp_get_uint(d, sd, "dataPort", &v) && v < 65536)
                st->phone_data_port = (uint16_t)v;
            st->dfd = net_udp_bind(baddr(s), audio_port(s, (unsigned)type, 0), &st->data_port);
            st->cfd = net_udp_bind(baddr(s), audio_port(s, (unsigned)type, 1), &st->control_port);
            if (st->dfd < 0 || st->cfd < 0) {
                wlcp_log(WL_ERROR, "SETUP %s: cannot bind UDP (errno %d)", type_name(st->type), errno);
                stream_close(s, st);
                *status = 500;
                return BP_NIL;
            }
            if (s->conf->udp_rcvbuf) {
                /* the phone sends audio in bursts; the stack caps the size at kern.sbmax (raised by the card start) */
                static int rcvbuf_logged;
                int got = net_set_rcvbuf(st->dfd, s->conf->udp_rcvbuf);
                if (!rcvbuf_logged && got < (int)s->conf->udp_rcvbuf) {
                    rcvbuf_logged = 1;
                    wlcp_log(WL_WARN, "audio receive buffer: asked %u bytes, got %d (errno %d; check kern.sbmax)",
                             s->conf->udp_rcvbuf, got, got < 0 ? errno : 0);
                }
            }
            bpw_put_uint(w, r, "dataPort", st->data_port);
            bpw_put_uint(w, r, "controlPort", st->control_port);
            if (id_neg)
                bpw_put_int(w, r, "streamConnectionID", (int64_t)id);
            else
                bpw_put_uint(w, r, "streamConnectionID", id);
            wlcp_log(WL_INFO, "SETUP %s: audioType %s, format 0x%llx, latency %u ms, spf %u, dataPort %u, controlPort %u%s%s",
                     type_name(st->type), st->audio_type, (unsigned long long)st->audio_format, st->latency_ms, st->spf,
                     st->data_port, st->control_port, st->phone_data_port ? ", phone microphone port given" : "",
                     st->shk ? ", shk key" : "");
        }
        if (s->cb && s->cb->stream_setup)
            s->cb->stream_setup(s->cb->ctx, s, st);
        return r;
    }
    if (type == AP_ST_DATA) {
        uuid[0] = 0;
        bp_get_str(d, sd, "clientTypeUUID", uuid, sizeof uuid);
        {
            char *p;
            for (p = uuid; *p; p++)
                if (*p >= 'a' && *p <= 'z')
                    *p = (char)(*p - 32);
        }
        if (strcmp(uuid, AP_IAP_DATASTREAM_UUID)) {
            wlcp_log(WL_INFO, "SETUP data stream with client type %s not handled", uuid[0] ? "(other)" : "(none)");
            return BP_NIL;
        }
        v = 0;
        if (bp_get_uint(d, sd, "seed", &v)) {
            *status = 400;
            return BP_NIL;
        }
        {   /* the seed derives the keys like a streamConnectionID: a reused one would reuse key and nonces (review B-R3) */
            int ir = stream_id_accept_seed(&s->ids, v);
            if (ir != STREAM_ID_OK) {
                wlcp_log(WL_WARN, "SETUP data stream: seed %s, refused", ir == STREAM_ID_FULL ? "history full" : "reused");
                *status = 400;
                return BP_NIL;
            }
        }
        close_type(s, AP_ST_DATA);
        st = stream_new(s, AP_ST_DATA);
        if (!st) {
            *status = 500;
            return BP_NIL;
        }
        st->conn_id = v;
        st->stream_id = s->next_data_stream_id++;
        st->setup_ns = now;
        if (derive_keys(s, st, d, sd)) {
            stream_close(s, st);
            *status = 500;
            return BP_NIL;
        }
        st->lfd = net_tcp_listen(baddr(s), s->conf->data_port, 2, &st->data_port);
        if (st->lfd < 0) {
            stream_close(s, st);
            *status = 500;
            return BP_NIL;
        }
        r = bpw_dict(w);
        bpw_put_uint(w, r, "type", AP_ST_DATA);
        bpw_put_uint(w, r, "streamID", st->stream_id);
        bpw_put_uint(w, r, "dataPort", st->data_port);
        /* stream 130 stays receive-and-count only: the in-session iAP2 link (iaps.h) takes the phone's bytes from the control channel */
        wlcp_log(WL_INFO, "SETUP iAP2 data stream: streamID %llu, dataPort %u (bytes counted only, not given to the iAP2 session link)",
                 (unsigned long long)st->stream_id, st->data_port);
        if (s->cb && s->cb->stream_setup)
            s->cb->stream_setup(s->cb->ctx, s, st);
        return r;
    }
    wlcp_log(WL_INFO, "SETUP stream type %u not handled", (unsigned)type);
    return BP_NIL;
}

static long setup_session(ap_session *s, bp_writer *w, const bp_doc *d, bp_obj body, uint8_t *out, size_t cap, uint64_t now)
{
    uint64_t pt = 0;
    uint32_t r, feats;
    char tp[16];
    int ka = bp_get_truthy(d, body, "keepAliveLowPower");
    if (bp_get_str(d, body, "timingProtocol", tp, sizeof tp) > 0 && strcmp(tp, "NTP"))
        wlcp_log(WL_WARN, "SETUP asks for timing protocol %s; only NTP is implemented", tp);
    /* a repeated session SETUP replaces the old session sockets */
    close_fd(&s->tfd);
    close_fd(&s->kfd);
    events_close(&s->ev);
    s->tfd = net_udp_bind(baddr(s), s->conf->timing_port, &s->tport);
    if (s->tfd < 0 || events_open(&s->ev, baddr(s), s->conf->event_port, s->peer_ip, s->shared)) {
        wlcp_log(WL_ERROR, "SETUP session: cannot open the timing or event socket (errno %d)", errno);
        close_fd(&s->tfd);
        events_close(&s->ev);
        return -500;
    }
    if (ka) {
        s->kfd = net_udp_bind(baddr(s), s->conf->keepalive_port, &s->kport);
        if (s->kfd < 0) {
            wlcp_log(WL_ERROR, "SETUP session: cannot open the keep-alive socket (errno %d)", errno);
            close_fd(&s->tfd);
            events_close(&s->ev);
            return -500;
        }
    }
    s->timing_on = 0;
    s->phone_tport = 0;
    if (!bp_get_uint(d, body, "timingPort", &pt) && pt > 0 && pt < 65536) {
        s->phone_tport = (uint16_t)pt;
        timing_init(&s->tc, s->conf->timing_burst, s->conf->timing_burst_gap_ms, s->conf->timing_interval_ms);
        s->tc.next_due_ns = now;
        s->timing_on = 1;
        s->timing_synced_logged = 0;
    } else {
        wlcp_log(WL_WARN, "%s", "SETUP session without the phone's timingPort: no clock sync");
    }
    s->active = 1;
    r = bpw_dict(w);
    bpw_put_uint(w, r, "timingPort", s->tport);
    bpw_put_uint(w, r, "eventPort", s->ev.port);
    if (s->kfd >= 0)
        bpw_put_uint(w, r, "keepAlivePort", s->kport);
    feats = bpw_array(w);
    if (s->conf->hevc)
        bpw_add(w, feats, bpw_str(w, "hevc"));
    if (s->conf->feature_iap_channel)
        bpw_add(w, feats, bpw_str(w, "iAPChannel"));
    if (s->conf->feature_view_areas)
        bpw_add(w, feats, bpw_str(w, "viewAreas"));
    if (s->conf->alt.enable)
        bpw_add(w, feats, bpw_str(w, "altScreen"));
    bpw_put(w, r, "enabledFeatures", feats);
    wlcp_log(WL_INFO, "SETUP session: timingPort %u, eventPort %u, keepAlivePort %u, phone timing port %s", s->tport, s->ev.port,
             s->kport, s->phone_tport ? "given" : "missing");
    s->phone_name[0] = s->phone_device_id[0] = s->phone_mac[0] = 0;
    bp_get_str(d, body, "name", s->phone_name, sizeof s->phone_name);
    bp_get_str(d, body, "deviceID", s->phone_device_id, sizeof s->phone_device_id);
    bp_get_str(d, body, "macAddress", s->phone_mac, sizeof s->phone_mac);
    {
        long n = bpw_serialize(w, r, out, cap);
        if (n >= 0 && s->cb && s->cb->session_start)
            s->cb->session_start(s->cb->ctx, s);
        return n;
    }
}

long session_setup(ap_session *s, const uint8_t *body, size_t n, uint8_t *out, size_t cap, uint64_t now)
{
    bp_doc d;
    bp_obj root, streams;
    bp_writer w;
    int r = bp_open(&d, body, n, NULL);
    if (r != BP_OK) {
        wlcp_log(WL_WARN, "SETUP body is not a plist (%s)", bp_strerror(r));
        return -400;
    }
    root = bp_root(&d);
    if (bp_type_of(&d, root) != BP_DICT)
        return -400;
    s->setups++;
    bpw_init(&w, g_nodes, sizeof g_nodes / sizeof g_nodes[0], g_arena, sizeof g_arena);
    streams = bp_dict_get(&d, root, "streams");
    if (bp_type_of(&d, streams) == BP_ARRAY) {
        uint32_t reply = bpw_dict(&w), arr = bpw_array(&w);
        size_t i, k = bp_count(&d, streams);
        for (i = 0; i < k; i++) {
            int status = 0;
            bp_obj sd = bp_array_at(&d, streams, i);
            uint32_t e;
            if (bp_type_of(&d, sd) != BP_DICT)
                return -400;
            e = setup_stream(s, &w, &d, sd, now, &status);
            if (status)
                return -status;
            if (e != BP_NIL)
                bpw_add(&w, arr, e);
        }
        bpw_put(&w, reply, "streams", arr);
        return bpw_serialize(&w, reply, out, cap);
    }
    return setup_session(s, &w, &d, root, out, cap, now);
}

void session_record(ap_session *s)
{
    s->recorded = 1;
    wlcp_log(WL_INFO, "%s", "RECORD: session started");
    if (s->conf->request_ui_on_record)
        events_request_ui(&s->ev, NULL);
    if (s->cb && s->cb->record)
        s->cb->record(s->cb->ctx, s);
}

void session_close(ap_session *s)
{
    int i, was = s->active;
    if (s->cb && s->cb->session_closed)
        s->cb->session_closed(s->cb->ctx, s);
    for (i = 0; i < AP_MAX_STREAMS; i++)
        stream_close(s, &s->st[i]);
    if (s->timing_on || s->tfd >= 0)
        wlcp_log(WL_INFO, "timing: %u requests, %u responses, %u bogus, %u duplicate, %u answered", s->tc.sent, s->tc.received,
                 s->tc.bogus, s->tc.duplicate, s->tc.answered);
    if (s->ev.lfd >= 0 || s->ev.fd >= 0)
        wlcp_log(WL_INFO, "events: %u commands sent, %u replies (%u not 200), %u dropped, %lu stale dropped for newer%s%s", s->ev.sent,
                 s->ev.replies, s->ev.bad_replies, s->ev.dropped, s->ev.dropped_old, s->ev.lost_ns ? ", lost: " : "",
                 s->ev.lost_ns ? s->ev.lost_why : "");
    close_fd(&s->tfd);
    close_fd(&s->kfd);
    events_close(&s->ev);
    s->timing_on = 0;
    s->active = s->recorded = 0;
    if (was && s->cb && s->cb->session_end)
        s->cb->session_end(s->cb->ctx, s);
    memset(s->shared, 0, sizeof s->shared);
    memset(s->phone_name, 0, sizeof s->phone_name);
    memset(s->phone_device_id, 0, sizeof s->phone_device_id);
    memset(s->phone_mac, 0, sizeof s->phone_mac);
}

int session_teardown(ap_session *s, const uint8_t *body, size_t n)
{
    bp_doc d;
    bp_obj streams;
    size_t i, k;
    int any = 0;
    s->teardowns++;
    if (n && bp_open(&d, body, n, NULL) == BP_OK &&
        bp_type_of(&d, (streams = bp_dict_get(&d, bp_root(&d), "streams"))) == BP_ARRAY) {
        k = bp_count(&d, streams);
        for (i = 0; i < k; i++) {
            uint64_t t;
            if (!bp_get_uint(&d, bp_array_at(&d, streams, i), "type", &t)) {
                wlcp_log(WL_INFO, "TEARDOWN stream %u", (unsigned)t);
                close_type(s, (unsigned)t);
                any = 1;
            }
        }
    }
    if (any)
        return 0;
    wlcp_log(WL_INFO, "%s", "TEARDOWN session");
    {
        uint8_t keep[32];
        memcpy(keep, s->shared, 32); /* the control connection stays verified: a new SETUP may follow */
        session_close(s);
        memcpy(s->shared, keep, 32);
        memset(keep, 0, sizeof keep);
    }
    return 1;
}

long session_feedback(ap_session *s, uint8_t *out, size_t cap, uint64_t now)
{
    bp_writer w;
    uint32_t root, arr;
    int i, any = 0;
    (void)now;
    s->feedbacks++;
    bpw_init(&w, g_nodes, sizeof g_nodes / sizeof g_nodes[0], g_arena, sizeof g_arena);
    root = bpw_dict(&w);
    arr = bpw_array(&w);
    for (i = 0; i < AP_MAX_STREAMS; i++) {
        const ap_stream *st = &s->st[i];
        uint32_t e;
        if (!st->used || st->type < AP_ST_MAIN_AUDIO || st->type > AP_ST_MAIN_HIGH_AUDIO)
            continue;
        e = bpw_dict(&w);
        bpw_put_uint(&w, e, "type", st->type);
        bpw_put_real(&w, e, "sr", (double)st->sr);
        bpw_add(&w, arr, e);
        any = 1;
    }
    if (!any)
        return 0;
    bpw_put(&w, root, "streams", arr);
    return bpw_serialize(&w, root, out, cap);
}

/* ---- sockets ---- */

static ap_stream *by_fd(ap_session *s, int fd, int which)
{
    int i;
    for (i = 0; i < AP_MAX_STREAMS; i++) {
        ap_stream *st = &s->st[i];
        if (st->used && ((which == 0 && st->lfd == fd) || (which == 1 && st->dfd == fd) || (which == 2 && st->cfd == fd)))
            return st;
    }
    return NULL;
}

static void count_screen(ap_stream *st, const uint8_t *p, size_t n)
{
    while (n) {
        if (st->body_left) {
            size_t k = n < st->body_left ? n : (size_t)st->body_left;
            st->body_left -= k;
            p += k;
            n -= k;
            continue;
        }
        {
            size_t k = SCREEN_HDR - st->hdr_have;
            size_t total = 0;
            if (k > n)
                k = n;
            memcpy(st->hdr + st->hdr_have, p, k);
            st->hdr_have += (unsigned)k;
            p += k;
            n -= k;
            if (st->hdr_have < SCREEN_HDR)
                return;
            st->hdr_have = 0;
            if (screen_record_len(st->hdr, SCREEN_HDR, &total) != SCREEN_OK) {
                st->bad++;
                continue;
            }
            st->records++;
            switch (st->hdr[4]) {
            case SCREEN_OP_FRAME: st->rec_frames++; break;
            case SCREEN_OP_CONFIG: st->rec_config++; break;
            case SCREEN_OP_KEEPALIVE: st->rec_keepalive++; break;
            default: break;
            }
            st->body_left = total - SCREEN_HDR;
        }
    }
}

static void on_session(void *obj, int fd, short rev, uint64_t now);

/* Visit 6 live drive (2026-12-04): the control port packets of an audio stream were never looked at. Log the first one of the stream
   and every packet type (byte 1: RTP payload type + marker, 0x54 / 0xd4 are AirPlay sync packets) not seen before on it: length and
   the first 8 bytes. Diagnostics only. */
static void ctrl_note(ap_stream *st, const uint8_t *p, size_t n)
{
    char hex[8 * 3 + 1];
    size_t i, k = n < 8 ? n : 8;
    int first = st->ctrl_packets == 1, fresh = 0;
    if (n >= 2 && !(st->ctrl_seen[p[1] >> 3] & (1u << (p[1] & 7)))) {
        st->ctrl_seen[p[1] >> 3] |= (uint8_t)(1u << (p[1] & 7));
        fresh = 1;
    }
    if (!first && !fresh)
        return;
    for (i = 0; i < k; i++) {
        hex[i * 3] = "0123456789abcdef"[p[i] >> 4];
        hex[i * 3 + 1] = "0123456789abcdef"[p[i] & 15];
        hex[i * 3 + 2] = i + 1 < k ? ' ' : 0;
    }
    if (!k)
        hex[0] = 0;
    wlcp_log(WL_INFO, "stream %u (%s): control packet %s: %lu bytes, first bytes %s", st->type, type_name(st->type),
             first ? "first" : "of a new type", (unsigned long)n, hex);
}

static void on_stream(void *obj, int fd, short rev, uint64_t now)
{
    static uint8_t buf[65536]; /* one thread: a TCP screen stream reads up to 64 KB per wake-up */
    ap_session *s = obj;
    ap_stream *st;
    (void)rev;
    if ((st = by_fd(s, fd, 0)) != NULL) { /* a TCP stream accepts its one connection */
        uint32_t ip;
        int c = net_accept(fd, &ip, NULL);
        if (c < 0)
            return;
        if (ip != s->peer_ip) {
            close(c);
            st->bad++;
            return;
        }
        if (st->connected_once) { /* one connection per SETUP: a second one would reuse the key with the nonce from 0 */
            close(c);
            if (!st->refused++)
                wlcp_log(WL_WARN, "stream %u (%s): another connection refused (one per SETUP; a new SETUP gives a new key)",
                         st->type, type_name(st->type));
            return;
        }
        st->connected_once = 1;
        close_fd(&st->lfd); /* nothing else is accepted on it */
        st->dfd = c;
        wlcp_log(WL_INFO, "stream %u (%s): phone connected", st->type, type_name(st->type));
        if (s->cb && s->cb->stream_connected)
            s->cb->stream_connected(s->cb->ctx, s, st);
        return;
    }
    if ((st = by_fd(s, fd, 1)) != NULL) {
        ssize_t n;
        if (st->type == AP_ST_MAIN_SCREEN || st->type == AP_ST_ALT_SCREEN || st->type == AP_ST_DATA) {
            n = recv(fd, buf, sizeof buf, 0);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                /* the stream ends as at its TEARDOWN: decoder, video layer, loop priority, ring owner released */
                wlcp_log(WL_INFO, "stream %u (%s): phone closed the connection, stream ended", st->type, type_name(st->type));
                stream_close(s, st);
                return;
            }
            if (n < 0)
                return;
            if (!st->bytes)
                st->first_data_ns = now;
            st->bytes += (uint64_t)n;
            s->last_activity_ns = now;
            if (st->type != AP_ST_DATA)
                count_screen(st, buf, (size_t)n);
        } else {
            struct sockaddr_in sa;
            socklen_t sl = sizeof sa;
            n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
            if (n < 0)
                return;
            if (ntohl(sa.sin_addr.s_addr) != s->peer_ip) {
                st->bad++;
                return;
            }
            if (!st->packets)
                st->first_data_ns = now;
            st->packets++;
            st->bytes += (uint64_t)n;
            s->last_activity_ns = now;
        }
        if (s->cb && s->cb->stream_data)
            s->cb->stream_data(s->cb->ctx, s, st, buf, (size_t)n);
        return;
    }
    if ((st = by_fd(s, fd, 2)) != NULL) { /* RTCP-like control packets: drained and counted */
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n >= 0) {
            st->ctrl_packets++;
            ctrl_note(st, buf, (size_t)n);
        }
        return;
    }
    on_session(obj, fd, rev, now);
}

static void on_session(void *obj, int fd, short rev, uint64_t now)
{
    ap_session *s = obj;
    uint8_t buf[256], reply[TIMING_PKT];
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    ssize_t n;
    (void)rev;
    if (fd < 0 || (fd != s->tfd && fd != s->kfd))
        return;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
    if (n < 0 || ntohl(sa.sin_addr.s_addr) != s->peer_ip)
        return;
    s->last_activity_ns = now;
    if (fd == s->kfd) {
        s->beacons++;
        return;
    }
    if (timing_on_packet(&s->tc, buf, (size_t)n, now, reply) == 1)
        net_sendto(s->tfd, reply, TIMING_PKT, s->peer_ip, (uint16_t)ntohs(sa.sin_port));
    if (s->tc.synced && !s->timing_synced_logged) {
        s->timing_synced_logged = 1;
        wlcp_log(WL_INFO, "timing: synced after %u responses, delay %.3f ms, root distance %.3f ms", s->tc.received,
                 s->tc.sync_delay * 1e3, s->tc.root_distance * 1e3);
    }
}

void session_add_poll(ap_session *s, ap_pollset *ps)
{
    int i;
    if (s->tfd >= 0)
        pollset_add(ps, s->tfd, POLLIN, on_session, s);
    if (s->kfd >= 0)
        pollset_add(ps, s->kfd, POLLIN, on_session, s);
    events_add_poll(&s->ev, ps);
    for (i = 0; i < AP_MAX_STREAMS; i++) {
        ap_stream *st = &s->st[i];
        if (!st->used)
            continue;
        /* a TCP stream listens until its one connection came; not while accepting is paused (EMFILE) */
        if (st->lfd >= 0 && st->dfd < 0 && !net_accept_pause_ms())
            pollset_add(ps, st->lfd, POLLIN, on_stream, s);
        if (st->dfd >= 0 && (!s->cb || !s->cb->stream_readable || s->cb->stream_readable(s->cb->ctx, s, st)))
            pollset_add(ps, st->dfd, POLLIN, on_stream, s);
        if (st->cfd >= 0)
            pollset_add(ps, st->cfd, POLLIN, on_stream, s);
    }
}

void session_tick(ap_session *s, uint64_t now)
{
    if (s->timing_on && s->tfd >= 0 && timing_due(&s->tc, now)) {
        uint8_t pkt[TIMING_PKT];
        timing_request(&s->tc, now, pkt);
        if (net_sendto(s->tfd, pkt, sizeof pkt, s->peer_ip, s->phone_tport) < 0)
            wlcp_log(WL_DEBUG, "timing: send failed (errno %d)", errno);
    }
}

int session_timeout_ms(const ap_session *s, uint64_t now)
{
    if (!s->timing_on || s->tfd < 0)
        return -1;
    if (s->tc.next_due_ns <= now)
        return 0;
    return (int)((s->tc.next_due_ns - now) / 1000000u) + 1;
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio source exchange with the HMI package, see hmi_audio.h and IPC.md. */
#include "hmi_audio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ap_net.h"
#include "wlcp_log.h"

static const char *const NAMES[HA_KINDS] = {"none", "alert", "media", "phone", "speech"};

void hmi_audio_init(hmi_audio *a, unsigned port, unsigned refresh_ms)
{
    memset(a, 0, sizeof *a);
    a->fd = -1;
    a->port = port;
    a->refresh_ms = refresh_ms ? refresh_ms : 2000;
    snprintf(a->grant_seq, sizeof a->grant_seq, "-");
    a->duck_relay = 1;
    if (port)
        a->fd = net_udp_bind("127.0.0.1", 0, NULL);
    if (port && a->fd < 0)
        wlcp_log(WL_WARN, "%s", "hmi audio: no socket: the HMI is not asked for the audio source");
}

void hmi_audio_close(hmi_audio *a)
{
    hmi_audio_unduck(a, 0, "exit", a->last_ms);
    if (a->fd >= 0)
        close(a->fd);
    a->fd = -1;
}

int hmi_audio_kind(unsigned stream_type, const char *audio_type)
{
    if (stream_type == 102)
        return HA_MEDIA;
    if (stream_type != 100)
        return HA_NONE;
    if (!audio_type)
        return HA_MEDIA;
    if (!strcmp(audio_type, "telephony"))
        return HA_PHONE;
    if (!strcmp(audio_type, "speechRecognition"))
        return HA_SPEECH;
    if (!strcmp(audio_type, "alert"))
        return HA_ALERT;
    return HA_MEDIA;
}

const char *hmi_audio_name(int kind) { return kind >= 0 && kind < HA_KINDS ? NAMES[kind] : "?"; }

int hmi_audio_parse(const char *name)
{
    int k;
    for (k = 0; name && k < HA_KINDS; k++)
        if (!strcmp(name, NAMES[k]))
            return k;
    return -1;
}

static void send_text(hmi_audio *a, const char *text, uint64_t now_ms)
{
    a->last_ms = now_ms;
    if (a->fd < 0)
        return;
    a->datagrams++;
    if (net_sendto(a->fd, text, strlen(text), 0x7f000001u, (uint16_t)a->port) < 0)
        a->send_errors++;
}

static unsigned wants(const hmi_audio *a) { return a->streams | a->manual; }

static void announce(hmi_audio *a, uint64_t now_ms)
{
    unsigned w = wants(a), changed = w ^ a->sent;
    int k;
    char t[96];
    for (k = 1; k < HA_KINDS; k++) {
        if (!(changed & (1u << k)))
            continue;
        snprintf(t, sizeof t, "WLAUDIO 1 %lu want %s %s\n", ++a->seq, NAMES[k], (w & (1u << k)) ? "on" : "off");
        send_text(a, t, now_ms);
        wlcp_log(WL_INFO, "hmi audio: want %s %s (seq %lu)", NAMES[k], (w & (1u << k)) ? "on" : "off", a->seq);
    }
    if (changed && !w)
        a->repeats = 3;
    a->sent = w;
}

void hmi_audio_set_streams(hmi_audio *a, unsigned mask, uint64_t now_ms)
{
    a->streams = mask & 0x1eu;
    announce(a, now_ms);
}

void hmi_audio_stream_started(hmi_audio *a, int kind, uint64_t now_ms)
{
    char t[96];
    if (kind <= HA_NONE || kind >= HA_KINDS || !(wants(a) & (1u << kind)) || !(a->sent & (1u << kind)))
        return;
    /* the kind was wanted already (announce sent nothing): "want ... on" again, so wl checks the grant at once */
    snprintf(t, sizeof t, "WLAUDIO 1 %lu want %s on\n", ++a->seq, NAMES[kind]);
    send_text(a, t, now_ms);
    wlcp_log(WL_INFO, "hmi audio: want %s on again: a new stream of that kind (seq %lu)", NAMES[kind], a->seq);
}

int hmi_audio_manual(hmi_audio *a, int kind, int on, uint64_t now_ms)
{
    if (kind <= HA_NONE || kind >= HA_KINDS)
        return -1;
    if (on)
        a->manual |= 1u << kind;
    else
        a->manual &= ~(1u << kind);
    announce(a, now_ms);
    return 0;
}

static int refresh_due(const hmi_audio *a) { return a->fd >= 0 && (wants(a) || a->repeats > 0); }

void hmi_audio_tick(hmi_audio *a, uint64_t now_ms)
{
    char t[96], list[48] = "";
    size_t n = 0;
    int k;
    unsigned w = wants(a);
    if (!refresh_due(a) || now_ms - a->last_ms < a->refresh_ms)
        return;
    for (k = 1; k < HA_KINDS; k++)
        if (w & (1u << k))
            n += (size_t)snprintf(list + n, sizeof list - n, "%s%s", n ? "," : "", NAMES[k]);
    snprintf(t, sizeof t, "WLAUDIO 1 %lu wants %s\n", ++a->seq, n ? list : "none");
    if (!w && a->repeats > 0)
        a->repeats--;
    send_text(a, t, now_ms);
}

int hmi_audio_timeout_ms(const hmi_audio *a, uint64_t now_ms)
{
    uint64_t due;
    if (!refresh_due(a))
        return -1;
    due = a->last_ms + a->refresh_ms;
    return due <= now_ms ? 0 : (int)(due - now_ms);
}

int hmi_audio_granted(hmi_audio *a, const char *kind, const char *seq)
{
    int k = hmi_audio_parse(kind);
    size_t i;
    if (k < 0)
        return -1;
    a->grants++;
    snprintf(a->grant_seq, sizeof a->grant_seq, "%s", seq && *seq ? seq : "-");
    for (i = 0; a->grant_seq[i]; i++)
        if (a->grant_seq[i] < '0' || a->grant_seq[i] > '9')
            a->grant_seq[i] = '-';
    if (k != a->granted || a->grants == 1)
        wlcp_log(k || !wants(a) ? WL_INFO : WL_WARN, "hmi audio: granted %s (seq %s)%s", NAMES[k], a->grant_seq,
                 !k && wants(a) ? ": the HMI did not give the audio source, the connection may stay inactive" : "");
    a->granted = k;
    return 0;
}

void hmi_audio_format(const hmi_audio *a, char *out, size_t cap)
{
    char list[48] = "";
    size_t n = 0;
    int k;
    unsigned w = wants(a);
    for (k = 1; k < HA_KINDS; k++)
        if (w & (1u << k))
            n += (size_t)snprintf(list + n, sizeof list - n, "%s%s", n ? "," : "", NAMES[k]);
    snprintf(out, cap, "hmiaudio=%s/%s hmi=%s", n ? list : "none", NAMES[a->granted], a->hmi_started ? "started" : "stopped");
}

/* ---- navigation prompt ducking (IPC.md "Ducking") ---- */

int hmi_audio_duck_params(const bp_doc *d, bp_obj params, unsigned *ms, double *vol, double *raw, int *how)
{
    double v, lv = -1.0, rv = NAN;
    int h = HA_VOL_NONE;
    *ms = 0;
    *vol = -1.0;
    if (raw)
        *raw = NAN;
    if (how)
        *how = HA_VOL_NONE;
    if (!d || bp_type_of(d, params) != BP_DICT)
        return 0;
    if (bp_real(d, bp_dict_get(d, params, "durationMs"), &v) == BP_OK && v == v)
        *ms = v <= 0 ? 0u : v >= 60000.0 ? 60000u : (unsigned)(v + 0.5);
    if (bp_real(d, bp_dict_get(d, params, "volume"), &v) == BP_OK && v == v) {
        rv = v;
        if (v <= 0) { /* dB; 0 dB = no lowering asked for (Apple: unchanged), -inf = the floor */
            h = HA_VOL_DB;
            lv = pow(10.0, v / 20.0);
        } else if (v <= 1.0) {
            h = HA_VOL_LINEAR;
            lv = v;
        } else
            h = HA_VOL_INVALID;
        if (lv >= 0)
            lv = lv < HA_DUCK_FLOOR ? HA_DUCK_FLOOR : lv > 1.0 ? 1.0 : lv;
    }
    *vol = lv;
    if (raw)
        *raw = rv;
    if (how)
        *how = h;
    return 1;
}

void hmi_audio_duck_vol_text(double raw, int how, double vol, char *out, size_t cap)
{
    if (how == HA_VOL_DB)
        snprintf(out, cap, "%.1f dB (level %.3f)", raw, vol);
    else if (how == HA_VOL_LINEAR)
        snprintf(out, cap, "%.3f linear (level %.3f)", raw, vol);
    else if (how == HA_VOL_INVALID)
        snprintf(out, cap, "%.3f invalid (none)", raw);
    else
        snprintf(out, cap, "(none)");
}

void hmi_audio_duck(hmi_audio *a, unsigned ms, double vol, uint64_t now_ms)
{
    char t[96], vs[16];
    if (!a->duck_relay)
        return;
    if (vol < 0)
        snprintf(vs, sizeof vs, "-");
    else
        snprintf(vs, sizeof vs, "%.3f", vol);
    snprintf(t, sizeof t, "WLAUDIO 1 %lu duck %u %s\n", ++a->seq, ms, vs);
    send_text(a, t, now_ms);
    a->ducked = 1;
    a->duck_ms = ms;
    a->ducks++;
    wlcp_log(WL_INFO, "hmi audio: duck %u %s (seq %lu)", ms, vs, a->seq);
}

void hmi_audio_unduck(hmi_audio *a, unsigned ms, const char *why, uint64_t now_ms)
{
    char t[96];
    if (!a->duck_relay || (why && !a->ducked))
        return;
    if (why)
        ms = a->duck_ms;
    snprintf(t, sizeof t, "WLAUDIO 1 %lu unduck %u\n", ++a->seq, ms);
    send_text(a, t, now_ms);
    a->ducked = 0;
    a->unducks++;
    wlcp_log(WL_INFO, "hmi audio: unduck %u (seq %lu)%s%s", ms, a->seq, why ? ": " : "", why ? why : "");
}

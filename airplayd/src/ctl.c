/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Command port, see ctl.h and IPC.md. What a button sends follows LIVI livi-cp/src/stack/commands.rs (on_cmd: Knob, KnobSelect,
 * Media, Telephony, Siri, RequestUi): a report with the index then one with 0; Siri = requestSiri 2 then 3. */
#include "ctl.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ap_net.h"
#include "events.h"
#include "info.h"
#include "wlcp_log.h"

static int parse_int(const char *s, long lo, long hi, int *out)
{
    char *e;
    long v;
    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtol(s, &e, 10);
    if (*e || errno || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static int hexbytes(const char *s, uint8_t *out, size_t cap, size_t *n)
{
    size_t i = 0;
    while (s[0] && s[1] && i < cap) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1)
            return -1;
        out[i++] = (uint8_t)v;
        s += 2;
    }
    *n = i;
    return s[0] ? -1 : 0;
}

/* splits "a b c" in place into at most max words */
static int words(char *s, char **w, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s)
            break;
        w[n++] = s;
        while (*s && *s != ' ' && *s != '\t')
            s++;
        if (*s)
            *s++ = 0;
    }
    return n;
}

static const char *q(int r) { return r ? "err queue" : "ok"; }

/* the car's day/night to a running session: setNightMode (as before, every time), and when the value differs from what the phone
   last got (/info at the start, else the last change) uiAppearanceUpdate + mapAppearanceUpdate for every display /info declares:
   the displays declare their appearance in /info, and setNightMode alone changed nothing on the phone (car test 2026-12-17) */
static int night_to_session(ap_ctl *t, ap_session *ss, int night)
{
    const ap_display_conf *d;
    unsigned i, mode = night ? 1u : 0u;
    int r = events_set_night_mode(&ss->ev, night);
    if (ss->night_sent == (night ? 2 : 1))
        return r;
    for (i = 0; (d = info_display(t->c, i)) != NULL; i++) {
        r |= events_ui_appearance_update(&ss->ev, d->uuid, mode, INFO_APPEARANCE_SETTING);
        r |= events_map_appearance_update(&ss->ev, d->uuid, mode, INFO_APPEARANCE_SETTING);
    }
    wlcp_log(WL_INFO, "night %d: setNightMode + uiAppearanceUpdate/mapAppearanceUpdate (appearanceMode %u, appearanceSetting %u) "
                      "for %u display(s) (main%s)%s", night, mode, INFO_APPEARANCE_SETTING, i, i > 1 ? " + alt" : "",
             r ? ", some not queued (sent again on the next night)" : "");
    if (!r)
        ss->night_sent = night ? 2 : 1;
    return r;
}

static int send_touch(ap_ctl *t, ap_events *ev)
{
    uint8_t rep[HID_TOUCH_REPORT];
    hid_touch_report(&t->touch, 1, rep);
    return events_hid_report(ev, INFO_HID_TOUCH_UID, rep, sizeof rep);
}

static int knob_click(ap_events *ev, const hid_knob *k)
{
    uint8_t rep[HID_KNOB_REPORT];
    hid_knob zero;
    int r;
    memset(&zero, 0, sizeof zero);
    hid_knob_report(k, rep);
    r = events_hid_report(ev, INFO_HID_KNOB_UID, rep, sizeof rep);
    hid_knob_report(&zero, rep);
    return r | events_hid_report(ev, INFO_HID_KNOB_UID, rep, sizeof rep);
}

static int index_click(ap_events *ev, uint32_t uid, unsigned idx)
{
    uint8_t rep = (uint8_t)idx;
    int r = events_hid_report(ev, uid, &rep, 1);
    rep = 0;
    return r | events_hid_report(ev, uid, &rep, 1);
}

static const char *cmd_touch(ap_ctl *t, ap_events *ev, char **w, int n)
{
    int x = t->touch.x, y = t->touch.y;
    int wmax = (int)t->c->main.width, hmax = (int)t->c->main.height;
    if (!t->c->hid_touch)
        return "err touch device off (hid_touch = no)";
    if (n == 4 && (parse_int(w[2], -100000, 100000, &x) || parse_int(w[3], -100000, 100000, &y)))
        return "err usage: touch down|move|up X Y";
    if (n != 4 && !(n == 2 && !strcmp(w[1], "up")))
        return "err usage: touch down|move|up X Y";
    x = x < 0 ? 0 : x > wmax ? wmax : x;
    y = y < 0 ? 0 : y > hmax ? hmax : y;
    if (!strcmp(w[1], "down")) {
        t->touch_down = 1;
    } else if (!strcmp(w[1], "move")) {
        if (!t->touch_down)
            return "err touch not down";
    } else if (!strcmp(w[1], "up")) {
        if (!t->touch_down)
            return "err touch not down";
        t->touch_down = 0;
    } else {
        return "err usage: touch down|move|up X Y";
    }
    t->touch.x = x;
    t->touch.y = y;
    t->touch.down = t->touch_down;
    return q(send_touch(t, ev));
}

static const char *cmd_knob(ap_ctl *t, ap_events *ev, char **w, int n)
{
    hid_knob k;
    uint8_t rep[HID_KNOB_REPORT];
    int v, v2;
    if (!t->c->hid_knob)
        return "err knob device off (hid_knob = no)";
    memset(&k, 0, sizeof k);
    if (n == 3 && !strcmp(w[1], "rotate")) {
        if (parse_int(w[2], -127, 127, &v) || !v)
            return "err usage: knob rotate N (N = -127..127, not 0)";
        k.wheel = v;
        return q(knob_click(ev, &k));
    }
    if (n == 4 && !strcmp(w[1], "nudge")) {
        if (parse_int(w[2], -127, 127, &v) || parse_int(w[3], -127, 127, &v2))
            return "err usage: knob nudge DX DY";
        k.x = v;
        k.y = v2;
        return q(knob_click(ev, &k));
    }
    if (n == 2 && !strcmp(w[1], "press")) {
        k.select = 1;
        return q(knob_click(ev, &k));
    }
    if (n == 2 && (!strcmp(w[1], "down") || !strcmp(w[1], "up"))) {
        k.select = w[1][0] == 'd';
        hid_knob_report(&k, rep);
        return q(events_hid_report(ev, INFO_HID_KNOB_UID, rep, sizeof rep));
    }
    return "err usage: knob rotate N | knob nudge DX DY | knob press | knob down | knob up";
}

static const char *cmd_button(ap_ctl *t, ap_events *ev, const char *b)
{
    static const struct {
        const char *name;
        int dev; /* 1 media, 2 telephony, 3 knob home, 4 knob back, 5 siri */
        unsigned idx;
    } B[] = {{"play", 1, HID_MEDIA_PLAY},          {"pause", 1, HID_MEDIA_PAUSE},   {"playpause", 1, HID_MEDIA_PLAY_PAUSE},
             {"next", 1, HID_MEDIA_NEXT},          {"prev", 1, HID_MEDIA_PREV},     {"nav", 1, HID_MEDIA_NAV_GUIDANCE},
             {"hook", 2, HID_TEL_HOOK},            {"flash", 2, HID_TEL_FLASH},     {"drop", 2, HID_TEL_DROP},
             {"mute", 2, HID_TEL_MUTE},            {"home", 3, 0},                  {"back", 4, 0},
             {"siri", 5, 0}};
    size_t i;
    for (i = 0; i < sizeof B / sizeof B[0]; i++) {
        if (strcmp(b, B[i].name))
            continue;
        switch (B[i].dev) {
        case 1:
            if (!t->c->hid_media)
                return "err media device off (hid_media = no)";
            return q(index_click(ev, INFO_HID_MEDIA_UID, B[i].idx));
        case 2:
            if (!t->c->hid_telephony)
                return "err telephony device off (hid_telephony = no)";
            return q(index_click(ev, INFO_HID_TELEPHONY_UID, B[i].idx));
        case 3:
        case 4: {
            hid_knob k;
            if (!t->c->hid_knob)
                return "err knob device off (hid_knob = no)";
            memset(&k, 0, sizeof k);
            k.home = B[i].dev == 3;
            k.back = B[i].dev == 4;
            return q(knob_click(ev, &k));
        }
        default:
            return q(events_request_siri(ev, EV_SIRI_DOWN) | events_request_siri(ev, EV_SIRI_UP));
        }
    }
    return "err usage: button play|pause|playpause|next|prev|nav|hook|flash|drop|mute|home|back|siri";
}

static const char *cmd_modes(ap_events *ev, char **w, int n)
{
    ap_mode_req r;
    int prio = 0; /* optional 4th word: the HMI's transfer priority, user (500, userInitiated) or nice (100, niceToHave) */
    memset(&r, 0, sizeof r);
    if (n == 4)
        prio = !strcmp(w[3], "user") ? 500 : !strcmp(w[3], "nice") ? 100 : -1;
    if ((n != 3 && n != 4) || prio < 0)
        return "err usage: modes screen|audio take|untake|borrow|unborrow [user|nice]";
    r.resource_id = !strcmp(w[1], "screen") ? EV_RES_SCREEN : !strcmp(w[1], "audio") ? EV_RES_AUDIO : 0;
    r.transfer_type = !strcmp(w[2], "take") ? EV_TAKE : !strcmp(w[2], "untake") ? EV_UNTAKE : !strcmp(w[2], "borrow") ? EV_BORROW
                    : !strcmp(w[2], "unborrow") ? EV_UNBORROW : 0;
    if (!r.resource_id || !r.transfer_type)
        return "err usage: modes screen|audio take|untake|borrow|unborrow [user|nice]";
    if (r.transfer_type == EV_TAKE) {
        r.priority = prio ? prio : 100;
        r.take_c = r.borrow_c = r.unborrow_c = 100;
    } else if (r.transfer_type == EV_BORROW) {
        r.priority = prio ? prio : 500;
        r.unborrow_c = 500;
    }
    return q(events_change_modes(ev, &r, 1));
}

/* From the HMI package (IPC.md "Audio source", "HMI"): accepted with or without a session (a grant may come after its end). */
static const char *cmd_audio(ap_ctl *t, char **w, int n)
{
    uint64_t now = ap_now_ns() / 1000000u;
    if ((n == 3 || n == 4) && !strcmp(w[1], "granted"))
        return hmi_audio_granted(&t->m->hau, w[2], n == 4 ? w[3] : NULL) ? "err usage: audio granted media|alert|phone|speech|none [SEQ]"
                                                                           : "ok";
    if (n == 4 && !strcmp(w[1], "want") && (!strcmp(w[3], "on") || !strcmp(w[3], "off")))
        return hmi_audio_manual(&t->m->hau, hmi_audio_parse(w[2]), w[3][1] == 'n', now) ? "err usage: audio want media|alert|phone|speech on|off"
                                                                                          : "ok";
    return "err usage: audio granted KIND [SEQ] | audio want KIND on|off";
}

static const char *cmd_hmi(ap_ctl *t, char **w, int n)
{
    hmi_audio *a = &t->m->hau;
    int wd, ht;
    if (n == 4 && !strcmp(w[1], "start") && !parse_int(w[2], 0, 100000, &wd) && !parse_int(w[3], 0, 100000, &ht)) {
        a->hmi_started = 1;
        a->hmi_w = (unsigned)wd;
        a->hmi_h = (unsigned)ht;
        wlcp_log(WL_INFO, "hmi: the HMI started the CarPlay service (%dx%d)", wd, ht);
        return "ok";
    }
    if (n == 2 && !strcmp(w[1], "stop")) {
        a->hmi_started = 0;
        wlcp_log(WL_INFO, "%s", "hmi: the HMI's CarPlay service ended (stand-in withdrawn)");
        return "ok";
    }
    return "err usage: hmi start W H | hmi stop";
}

const char *ctl_exec(ap_ctl *t, char *cmd, char *reply, size_t cap)
{
    char *w[6];
    int n;
    ap_session *ss;
    ap_events *ev;
    if (!strncmp(cmd, "WC ", 3))
        cmd += 3;
    cmd[strcspn(cmd, "\r\n")] = 0;
    n = words(cmd, w, 6);
    t->commands++;
    if (!n)
        return "err empty";
    if (!strcmp(w[0], "stats")) {
        if (t->stats)
            t->stats(t->ctx);
        return "ok";
    }
    if (!strcmp(w[0], "status")) {
        size_t l;
        int nm = info_car_night();
        media_status(t->m, reply, cap);
        l = strlen(reply);
        if (l + 1 < cap)
            snprintf(reply + l, cap - l, " night=%s", nm < 0 ? "?" : nm ? "1" : "0");
        return reply;
    }
    if (!strcmp(w[0], "forget")) { /* from wlcpd (settings app): the pairing of a phone removed from the car's Bluetooth */
        size_t i, l = n == 2 ? strlen(w[1]) : 0;
        if (n == 2 && !strcmp(w[1], "all")) /* delete-all / Bluetooth factory reset in the car; "all" is not hex, so no peer */
            return t->forget_all ? t->forget_all(t->ctx) : "err forget not available";
        if (l < 2 || l > 128 || l % 2)
            return "err usage: forget PEER (lower-case hex)";
        for (i = 0; i < l; i++)
            if (!((w[1][i] >= '0' && w[1][i] <= '9') || (w[1][i] >= 'a' && w[1][i] <= 'f')))
                return "err usage: forget PEER (lower-case hex)";
        return t->forget ? t->forget(t->ctx, w[1]) : "err forget not available";
    }
    if (!strcmp(w[0], "audio"))
        return cmd_audio(t, w, n);
    if (!strcmp(w[0], "hmi"))
        return cmd_hmi(t, w, n);
    if (!strcmp(w[0], "night")) { /* the car's day/night from the HMI: kept for the next /info, sent to a running session */
        if (n != 2 || (strcmp(w[1], "0") && strcmp(w[1], "1")))
            return "err usage: night 0|1";
        info_set_car_night(w[1][0] == '1');
        ss = t->active ? t->active(t->ctx) : NULL;
        return ss ? q(night_to_session(t, ss, w[1][0] == '1')) : "ok";
    }
    ss = t->active ? t->active(t->ctx) : NULL;
    if (!ss)
        return "err no session";
    ev = &ss->ev;
    if (!strcmp(w[0], "keyframe")) {
        int alt = n > 1 && !strcmp(w[1], "alt");
        if (alt && !t->c->alt.enable) /* /info named no such display */
            return "err no second screen";
        return q(events_force_keyframe(ev, alt ? t->c->alt.uuid : t->c->main.uuid));
    }
    if (!strcmp(w[0], "zoom")) { /* the map zoom of another project, e.g. from the steering wheel (issue #13): only for a shown map on the alt display */
        int i, alt = 0;
        if (n != 2 || (strcmp(w[1], "in") && strcmp(w[1], "out")))
            return "err usage: zoom in|out";
        for (i = 0; i < AP_MAX_STREAMS; i++)
            alt |= ss->st[i].used && ss->st[i].type == AP_ST_ALT_SCREEN;
        if (!alt) {
            wlcp_log(WL_INFO, "zoom %s skipped: no map stream on the alt display", w[1]);
            return "err no map stream";
        }
        wlcp_log(WL_INFO, "zoom %s: changeMapZoomLevel on the alt display", w[1]);
        return q(events_change_map_zoom(ev, !strcmp(w[1], "in"), t->c->alt.uuid));
    }
    if (!strcmp(w[0], "ui") || !strcmp(w[0], "showui"))
        return q(events_request_ui(ev, n > 1 ? w[1] : NULL));
    if (!strcmp(w[0], "siri")) {
        if (n == 1)
            return q(events_request_siri(ev, EV_SIRI_DOWN) | events_request_siri(ev, EV_SIRI_UP));
        if (n == 2 && !strcmp(w[1], "down"))
            return q(events_request_siri(ev, EV_SIRI_DOWN));
        if (n == 2 && !strcmp(w[1], "up"))
            return q(events_request_siri(ev, EV_SIRI_UP));
        return "err usage: siri [down|up]";
    }
    if (!strcmp(w[0], "modes"))
        return cmd_modes(ev, w, n);
    if (!strcmp(w[0], "touch") && n >= 2)
        return cmd_touch(t, ev, w, n);
    if (!strcmp(w[0], "knob") && n >= 2)
        return cmd_knob(t, ev, w, n);
    if (!strcmp(w[0], "button") && n == 2)
        return cmd_button(t, ev, w[1]);
    if (!strcmp(w[0], "hid")) {
        uint8_t rep[64];
        size_t k = 0;
        uint32_t uid;
        if (n != 3)
            return "err usage: hid touch|knob|media|telephony HEX";
        uid = !strcmp(w[1], "touch") ? INFO_HID_TOUCH_UID : !strcmp(w[1], "knob") ? INFO_HID_KNOB_UID
            : !strcmp(w[1], "media") ? INFO_HID_MEDIA_UID : !strcmp(w[1], "telephony") ? INFO_HID_TELEPHONY_UID : 0;
        if (!uid || hexbytes(w[2], rep, sizeof rep, &k) || !k)
            return "err usage: hid touch|knob|media|telephony HEX";
        return q(events_hid_report(ev, uid, rep, k));
    }
    t->refused++;
    return "err unknown command";
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Mode state, see modes.h. The keys and the speech rule follow LIVI livi-cp/src/stack/commands.rs (modes_changed). */
#include "modes.h"

#include <stdio.h>

void modes_reset(ap_modes *m)
{
    m->screen = m->audio = m->speech = m->call = m->turns = MODE_UNKNOWN;
    m->updates = 0;
}

static int set(int *dst, int v)
{
    if (*dst == v)
        return 0;
    *dst = v;
    return 1;
}

static int num(const bp_doc *d, bp_obj dict, const char *key, int *out)
{
    bp_obj o = bp_dict_get(d, dict, key);
    int64_t v;
    uint64_t u;
    if (o == BP_NIL)
        return -1;
    if (bp_int(d, o, &v) == BP_OK) {
        *out = v < -1000 ? -1000 : v > 1000 ? 1000 : (int)v;
        return 0;
    }
    if (bp_uint(d, o, &u) == BP_OK) {
        *out = u > 1000 ? 1000 : (int)u;
        return 0;
    }
    return -1;
}

int modes_apply(ap_modes *m, const bp_doc *d, bp_obj params)
{
    bp_obj res = bp_dict_get(d, params, "resources"), st = bp_dict_get(d, params, "appStates");
    size_t i, n;
    int ch = 0;
    if (bp_type_of(d, res) == BP_ARRAY) {
        n = bp_count(d, res);
        for (i = 0; i < n; i++) {
            bp_obj e = bp_array_at(d, res, i);
            int id, ent;
            if (num(d, e, "resourceID", &id) || num(d, e, "entity", &ent))
                continue;
            if (id == 1)
                ch |= set(&m->screen, ent);
            else if (id == 2)
                ch |= set(&m->audio, ent);
        }
    }
    if (bp_type_of(d, st) == BP_ARRAY) {
        n = bp_count(d, st);
        for (i = 0; i < n; i++) {
            bp_obj e = bp_array_at(d, st, i);
            int id, v;
            if (num(d, e, "appStateID", &id))
                continue;
            if (id == 1 && !num(d, e, "speechMode", &v))
                ch |= set(&m->speech, v);
            else if (id == 2 && !num(d, e, "entity", &v))
                ch |= set(&m->call, v);
            else if (id == 3 && !num(d, e, "entity", &v))
                ch |= set(&m->turns, v);
        }
    }
    if (ch)
        m->updates++;
    return ch;
}

const char *modes_entity_name(int e)
{
    return e == MODE_PHONE ? "phone" : e == MODE_CAR ? "car" : e == MODE_NONE ? "none" : "?";
}

const char *modes_speech_name(int s)
{
    return s == 1 ? "speaking" : s == 2 ? "recognizing" : (s == 0 || s == -1) ? "none" : "?";
}

void modes_format(const ap_modes *m, char *out, size_t cap)
{
    snprintf(out, cap, "screen=%s audio=%s speech=%s call=%s turns=%s", modes_entity_name(m->screen), modes_entity_name(m->audio),
             m->speech == MODE_UNKNOWN ? "?" : modes_speech_name(m->speech), modes_entity_name(m->call),
             modes_entity_name(m->turns));
}

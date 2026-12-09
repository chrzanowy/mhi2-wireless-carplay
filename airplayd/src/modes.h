/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Audio focus and mode state as the phone reports it (POST /command modesChanged; a changeModes from the phone is read the same
 * way): params.resources [{resourceID 1 screen | 2 main audio, entity}], params.appStates [{appStateID 1 speech (speechMode),
 * 2 phone call (entity), 3 turn-by-turn (entity)}]. Entities: 1 = the phone (controller), 2 = the car (accessory), 0 = none.
 * Speech modes: -1 or 0 none, 1 speaking, 2 recognizing (LIVI modes_changed: Siri active for 1 or 2 outside a call).
 * Milestone 2 only logs and exposes the state (HMI session file, ctl "status"); nothing is asked of the unit's audio manager. */
#ifndef AP_MODES_H
#define AP_MODES_H
#include <stddef.h>

#include "bplist.h"

enum { MODE_UNKNOWN = -9999, MODE_NONE = 0, MODE_PHONE = 1, MODE_CAR = 2 };  /* MODE_UNKNOWN: not reported yet */

typedef struct {
    int screen, audio;   /* entity (MODE_*) */
    int speech;          /* speechMode; MODE_UNKNOWN until reported */
    int call, turns;     /* entity of the app states 2 and 3 */
    unsigned updates;
} ap_modes;

void modes_reset(ap_modes *m);
/* Applies one modesChanged / changeModes params object. Returns 1 when something changed. */
int modes_apply(ap_modes *m, const bp_doc *d, bp_obj params);
/* "screen=phone audio=car speech=none call=none turns=phone" (fixed words: phone|car|none|?, speech none|speaking|recognizing|?) */
void modes_format(const ap_modes *m, char *out, size_t cap);
const char *modes_entity_name(int e);
const char *modes_speech_name(int s);
#endif

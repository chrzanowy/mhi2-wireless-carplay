/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* HID reports, see hid.h. Translated from LIVI livi-cp/src/hid.rs; coordinates are integers here (the caller has pixels). */
#include "hid.h"

#include <string.h>

static unsigned axis16(int v) { return v < 0 ? 0u : v > 65535 ? 65535u : (unsigned)v; }

static uint8_t axis8(int v)
{
    int c = v < -127 ? -127 : v > 127 ? 127 : v;
    return (uint8_t)(c & 0xff);
}

void hid_touch_report(const hid_contact *c, unsigned n, uint8_t out[HID_TOUCH_REPORT])
{
    unsigned i;
    memset(out, 0, HID_TOUCH_REPORT);
    for (i = 0; i < 2; i++) {
        uint8_t *r = out + i * 6;
        unsigned x, y;
        r[0] = (uint8_t)i;
        if (i >= n)
            continue;
        x = axis16(c[i].x);
        y = axis16(c[i].y);
        r[1] = c[i].down ? 1 : 0;
        r[2] = (uint8_t)(x & 0xff);
        r[3] = (uint8_t)(x >> 8);
        r[4] = (uint8_t)(y & 0xff);
        r[5] = (uint8_t)(y >> 8);
    }
}

void hid_knob_report(const hid_knob *k, uint8_t out[HID_KNOB_REPORT])
{
    out[0] = (uint8_t)((k->select ? 1u : 0u) | (k->home ? 2u : 0u) | (k->back ? 4u : 0u));
    out[1] = axis8(k->x);
    out[2] = axis8(k->y);
    out[3] = axis8(k->wheel);
}

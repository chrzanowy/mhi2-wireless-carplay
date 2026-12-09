/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* HID input reports for the devices /info announces (info.c: descriptors and uuids), translated from LIVI livi-cp/src/hid.rs
 * (touch_report, knob_report, media_report, telephony_report and the button index tables):
 *   touch      two contacts of 6 bytes: contact id (8 bits), tip switch (1 bit + 7 padding), X (16 bits LE), Y (16 bits LE);
 *              logical maximum = the main display's pixels (info_touch_descriptor)
 *   knob       4 bytes: buttons (bit 0 select, bit 1 AC Home, bit 2 AC Back), X, Y, wheel (signed 8 bits, -127..127)
 *   media      1 byte: index into the descriptor's usage list (0 none, 1 play, 2 pause, 3 play/pause, 4 next, 5 previous,
 *              6 the nav-guidance usage 0x29e)
 *   telephony  1 byte: index (0 none, 1 hook switch, 2 flash, 3 drop, 4 mute, 5..14 keys 0..9, 15 star, 16 pound, 17 delete)
 * A button press is the report with the index followed by the report with 0 (LIVI). */
#ifndef AP_HID_H
#define AP_HID_H
#include <stddef.h>
#include <stdint.h>

#define HID_TOUCH_REPORT 12
#define HID_KNOB_REPORT 4

enum { HID_MEDIA_NONE = 0, HID_MEDIA_PLAY = 1, HID_MEDIA_PAUSE = 2, HID_MEDIA_PLAY_PAUSE = 3, HID_MEDIA_NEXT = 4, HID_MEDIA_PREV = 5,
       HID_MEDIA_NAV_GUIDANCE = 6 };
enum { HID_TEL_NONE = 0, HID_TEL_HOOK = 1, HID_TEL_FLASH = 2, HID_TEL_DROP = 3, HID_TEL_MUTE = 4, HID_TEL_KEY0 = 5, HID_TEL_STAR = 15,
       HID_TEL_POUND = 16, HID_TEL_DELETE = 17 };

typedef struct {
    int x, y;   /* pixels of the main display; clamped to 0..65535 */
    int down;
} hid_contact;

/* n contacts (0..2); unused slots carry their id and tip 0. */
void hid_touch_report(const hid_contact *c, unsigned n, uint8_t out[HID_TOUCH_REPORT]);

typedef struct {
    int select, home, back;
    int x, y, wheel;   /* clamped to -127..127 */
} hid_knob;
void hid_knob_report(const hid_knob *k, uint8_t out[HID_KNOB_REPORT]);
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* The /info dictionary of the receiver (GET /info, also POST with a plist of wanted keys, which is only logged). */
#ifndef AP_INFO_H
#define AP_INFO_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"

/* HID device identifiers sent in /info hidDevices (uuid, lower-case hex) and in hidSendReport events. */
#define INFO_HID_TOUCH_UID 0x2a2a2a2au
#define INFO_HID_KNOB_UID 0x2a2a2a2bu
#define INFO_HID_MEDIA_UID 0x2a2a2a2cu
#define INFO_HID_TELEPHONY_UID 0x2a2a2a2du
#define INFO_TOUCH_CONTACTS 2

/* Serialized bplist into out; returns the length or a negative bplist error. pi: pairing identifier string; pk: 32-byte
   Ed25519 public key, added as "pk" (data) only when c->info_pk. */
long info_build(const ap_conf *c, const char *pi, const uint8_t pk[32], uint8_t *out, size_t cap);

/* The car's day/night as the HMI last said it (command "night 0|1", also without a session): /info's nightMode and the
   displays' appearance modes use it; -1 (none yet, after a start) = the config's night_mode. */
void info_set_car_night(int night);
int info_car_night(void);
/* The day/night /info sends now (0 day, 1 night): the car's, else the config's night_mode. */
int info_night(const ap_conf *c);
/* The displays /info declares: 0 = main, 1 = alt (only when alt is enabled), else NULL. */
const ap_display_conf *info_display(const ap_conf *c, unsigned i);
/* ui/mapAppearanceSetting in /info and in ui/mapAppearanceUpdate (1: the user's setting) */
#define INFO_APPEARANCE_SETTING 1u
/* HID report descriptors (also used by tests to decode reports). Touch: two contacts, logical maximum = the display pixels. */
size_t info_touch_descriptor(unsigned x_max, unsigned y_max, uint8_t *out, size_t cap);
extern const uint8_t INFO_KNOB_DESCRIPTOR[70];
extern const uint8_t INFO_MEDIA_DESCRIPTOR[40];
extern const uint8_t INFO_TELEPHONY_DESCRIPTOR[57];
#endif

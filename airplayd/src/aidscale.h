/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AID map scale (IPC.md "AID map scale"): the CP project's settings page writes one line "100", "90" or "80" to aid_scale_path
 * (default /mnt/persist/pmcp/AID_SCALE_CP, the same file drives the wired path). airplayd only reads it, once at start, and
 * declares the alt display's physical size in /info as base * 100 / percent (rounded to the nearest mm), the base being
 * alt_width_mm x alt_height_mm of the configuration. Pixels and the safe area stay as configured. */
#ifndef AP_AIDSCALE_H
#define AP_AIDSCALE_H
#include <stddef.h>

#include "ap_conf.h"

#define AIDSCALE_DEFAULT_PATH "/mnt/persist/pmcp/AID_SCALE_CP"

/* the percent in buf (n bytes, not NUL-terminated): 100, 90 or 80 when buf is exactly one of these with only trailing CR, LF,
   blanks or tabs; 0 otherwise */
unsigned aidscale_parse(const char *buf, size_t n);
/* base * 100 / percent rounded to the nearest unit (percent 0 = base) */
unsigned aidscale_mm(unsigned base, unsigned percent);
/* Reads c->aid_scale_path (a regular file only, opened without blocking, at most 64 bytes), sets c->aid_scale_pct and scales
   c->alt.width_mm / height_mm (the configured values are the 100 % base). Anything but a valid file = 100, nothing changed.
   msg gets the start log line ("aid scale: ..."). Returns 0 when the percent came from the file or the feature is off or there
   is no file, 1 when something was found but not taken (then logged as a warning). Call once, after the configuration. */
int aidscale_apply(ap_conf *c, char *msg, size_t cap);
#endif

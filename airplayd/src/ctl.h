/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* The loopback command port (ctl_port, 127.0.0.1 only): one text command per datagram from the HMI package and from tests,
 * answered with "ok", "err <why>" or a status line. The format is defined in airplayd/IPC.md. Input commands become HID reports
 * (hid.h, the devices of info.c) sent with hidSendReport, or event commands (requestSiri, setNightMode, ui/mapAppearanceUpdate,
 * requestUI, forceKeyFrame, changeModes) on the event channel of the active session. Coordinates are pixels of the main display. */
#ifndef AP_CTL_H
#define AP_CTL_H
#include <stddef.h>

#include "ap_conf.h"
#include "hid.h"
#include "media.h"
#include "setup.h"

typedef struct {
    const ap_conf *c;
    ap_media *m;
    ap_session *(*active)(void *ctx);   /* the session commands go to (NULL = none) */
    void (*stats)(void *ctx);           /* "stats": log the counters */
    /* "forget PEER" (settings app, D2): answer "ok" | "err not found" | "err ..." (NULL = the command is refused) */
    const char *(*forget)(void *ctx, const char *peer_hex);
    /* "forget all": answer "ok" | "err ..." (NULL = the command is refused) */
    const char *(*forget_all)(void *ctx);
    void *ctx;
    hid_contact touch;
    int touch_down;
    unsigned commands, refused;
} ap_ctl;

/* Executes one command (cmd is modified). Returns the answer: a constant string or reply. */
const char *ctl_exec(ap_ctl *t, char *cmd, char *reply, size_t cap);
#endif

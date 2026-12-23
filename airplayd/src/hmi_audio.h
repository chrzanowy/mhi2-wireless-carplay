/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio source exchange with the HMI package `wl` (route B, IPC.md "Audio source"). The factory receiver asks the HMI for the
 * audio source before it opens main audio (dio_manager: updateMainAudioType, then it waits for the HMI's acknowledgement); a
 * libnvaudio connection that the HMI has not routed stays inactive (status 4). Our receiver does the same through `wl`:
 *   airplayd -> wl, UDP 127.0.0.1:hmi_audio_port (57345):
 *     "WLAUDIO 1 <seq> want <media|alert|phone|speech> <on|off>"   when a main audio stream (100, 102) starts or ends
 *     "WLAUDIO 1 <seq> wants <kind,...|none>"                       the whole set again every refresh (a lost datagram heals)
 *   wl -> airplayd, command port: "audio granted <media|alert|phone|speech|none> <seq>" (ctl.c) when the HMI answered, when it
 *     did not answer within 5 s (none), and in reply to every "want" datagram.
 * The kinds follow DSICarplay AUDIOTYPE_* (alert 1, media 2, telephony 3, speechRecognition 4) and the factory receiver's choice
 * of the main audio type from the stream's audioType. Nothing waits for the grant: it is logged and shown in ctl "status".
 * Navigation prompt ducking (IPC.md "Ducking"), on the same port and seq, when duck_relay is on:
 *     "WLAUDIO 1 <seq> duck <durationMs> <volume|->"   the phone's /command duckAudio (a prompt on stream 101 starts)
 *     "WLAUDIO 1 <seq> unduck <durationMs>"            its unduckAudio, or ours at the 101 teardown / session end / exit while a
 *                                                      duck is outstanding (then with the duck's durationMs)
 *   wl calls the factory DSICarplayListener.duckAudio / unduckAudio; nothing is answered. */
#ifndef AP_HMI_AUDIO_H
#define AP_HMI_AUDIO_H
#include <stddef.h>
#include <stdint.h>

#include "bplist.h"
#include "wl_clock.h"

enum { HA_NONE = 0, HA_ALERT = 1, HA_MEDIA = 2, HA_PHONE = 3, HA_SPEECH = 4, HA_KINDS = 5 };

typedef struct {
    int fd;                  /* unbound loopback UDP socket; -1 = off (port 0 or no socket) */
    unsigned port, refresh_ms;
    unsigned streams, manual; /* wants, bit (1 << kind): from the streams, from ctl "audio want" */
    unsigned sent;            /* the set last announced */
    int granted;              /* what the HMI granted last (HA_*) */
    unsigned long seq;        /* of the last datagram sent */
    char grant_seq[16];       /* seq the last grant answered */
    wl_deadline refresh;      /* the next "wants": refresh_ms after the last datagram of any kind */
    int repeats;              /* "wants none" refreshes still due */
    int hmi_started;          /* the HMI called startService on the stand-in */
    unsigned hmi_w, hmi_h;
    unsigned datagrams, send_errors, grants;
    int duck_relay;           /* relay duckAudio/unduckAudio (conf duck_relay; hmi_audio_init sets 1) */
    int ducked;               /* a duck was sent and no unduck since */
    unsigned duck_ms;         /* durationMs of the outstanding duck */
    unsigned ducks, unducks;
} hmi_audio;

/* port 0 = off. refresh_ms 0 = 2000. */
void hmi_audio_init(hmi_audio *a, unsigned port, unsigned refresh_ms);
void hmi_audio_close(hmi_audio *a);
/* The want of an AirPlay stream: 100 by its audioType (telephony, speechRecognition, alert, else media), 102 media, else none. */
int hmi_audio_kind(unsigned stream_type, const char *audio_type);
const char *hmi_audio_name(int kind);
int hmi_audio_parse(const char *name); /* HA_* or -1; "none" = HA_NONE */
/* The wants of the open streams (bit 1 << kind); one "want" datagram per kind that changed. */
void hmi_audio_set_streams(hmi_audio *a, unsigned mask, uint64_t now_ms);
/* A main audio stream of this kind started while the kind was wanted already (hmi_audio_set_streams sent nothing): "want KIND on"
   once more, so wl checks the grant at once (issue #11 tester 2026-12-16: music silent after a voice message). Call it after
   hmi_audio_set_streams. */
void hmi_audio_stream_started(hmi_audio *a, int kind, uint64_t now_ms);
/* ctl "audio want KIND on|off" (tests, diagnostics). 0 or -1 (kind). */
int hmi_audio_manual(hmi_audio *a, int kind, int on, uint64_t now_ms);
/* The refresh ("wants"): while anything is wanted, and three times after the set became empty. */
void hmi_audio_tick(hmi_audio *a, uint64_t now_ms);
int hmi_audio_timeout_ms(const hmi_audio *a, uint64_t now_ms); /* -1 none */
/* ctl "audio granted KIND [SEQ]". 0 or -1 (kind). */
int hmi_audio_granted(hmi_audio *a, const char *kind, const char *seq);
/* duckAudio volume: the phone sends it in dB (iOS: -20.0 = 0.1; Apple's reference receiver and LIVI take 10^(dB/20)), see
   IPC.md "Ducking". How it was read (*how of hmi_audio_duck_params): */
enum {
    HA_VOL_NONE = 0, /* absent or not a number: level -1 (duck_soft_level / "-") */
    HA_VOL_DB,       /* v <= 0: dB, level 10^(v/20) clamped to HA_DUCK_FLOOR..1.0; 0 dB = unchanged (1.0) */
    HA_VOL_LINEAR,   /* 0 < v <= 1: not dB, taken as a linear level (clamped to HA_DUCK_FLOOR..1.0) */
    HA_VOL_INVALID   /* v > 1: neither; level -1 as if absent */
};
#define HA_DUCK_FLOOR 0.05 /* the lowest level a duck asks for (a lower one would read as a pause) */
/* duckAudio / unduckAudio params (dict): durationMs (integer or real, clamped to 0..60000, absent 0) and volume (real or
   integer, read as above): *vol = the linear level (HA_DUCK_FLOOR..1.0, or -1 = none). raw (the number the phone sent, NAN
   when absent) and how (HA_VOL_*) may be NULL. Returns 1 when params is a dict, else 0 (*ms 0, *vol -1, NONE). */
int hmi_audio_duck_params(const bp_doc *d, bp_obj params, unsigned *ms, double *vol, double *raw, int *how);
/* the volume for the log: "-20.0 dB (level 0.100)", "0.250 linear (level 0.250)", "5.000 invalid (none)", "(none)" */
void hmi_audio_duck_vol_text(double raw, int how, double vol, char *out, size_t cap);
/* the phone's duckAudio: "duck MS VOL" (vol < 0: "-"), the duck is outstanding. Nothing with duck_relay 0. */
void hmi_audio_duck(hmi_audio *a, unsigned ms, double vol, uint64_t now_ms);
/* why NULL: the phone's unduckAudio, always relayed ("unduck MS"). why set (teardown, session end, exit): only while a duck
   is outstanding, with the duck's durationMs. Nothing with duck_relay 0. */
void hmi_audio_unduck(hmi_audio *a, unsigned ms, const char *why, uint64_t now_ms);
/* "hmiaudio=media,phone/media hmi=started" (the duck state is in media_status: "duck=soft|factory|off ducked=on|off") */
void hmi_audio_format(const hmi_audio *a, char *out, size_t cap);
#endif

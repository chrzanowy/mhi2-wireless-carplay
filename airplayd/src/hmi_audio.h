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
 * of the main audio type from the stream's audioType. Nothing waits for the grant: it is logged and shown in ctl "status". */
#ifndef AP_HMI_AUDIO_H
#define AP_HMI_AUDIO_H
#include <stddef.h>
#include <stdint.h>

enum { HA_NONE = 0, HA_ALERT = 1, HA_MEDIA = 2, HA_PHONE = 3, HA_SPEECH = 4, HA_KINDS = 5 };

typedef struct {
    int fd;                  /* unbound loopback UDP socket; -1 = off (port 0 or no socket) */
    unsigned port, refresh_ms;
    unsigned streams, manual; /* wants, bit (1 << kind): from the streams, from ctl "audio want" */
    unsigned sent;            /* the set last announced */
    int granted;              /* what the HMI granted last (HA_*) */
    unsigned long seq;        /* of the last datagram sent */
    char grant_seq[16];       /* seq the last grant answered */
    uint64_t last_ms;
    int repeats;              /* "wants none" refreshes still due */
    int hmi_started;          /* the HMI called startService on the stand-in */
    unsigned hmi_w, hmi_h;
    unsigned datagrams, send_errors, grants;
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
/* "hmiaudio=media,phone/media hmi=started" */
void hmi_audio_format(const hmi_audio *a, char *out, size_t cap);
#endif

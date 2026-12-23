/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* The event channel. The receiver opens a TCP port and returns it as eventPort in the session SETUP reply; the phone connects to
 * it (iPhone + Carlinkit capture: "phone -> adapter, ephemeral port from the SETUP reply") and from then on the phone is the
 * HTTP server and we are the client: we send "POST /command RTSP/1.0" with a binary plist body and our own CSeq, the phone
 * answers "RTSP/1.0 200 OK". Every byte is framed and sealed like the control channel (frame.h) with the Events keys
 * (pair_derive_events_keys: we read with "Events-Read-Encryption-Key", write with "Events-Write-Encryption-Key").
 * Commands made before the phone connected wait in a bounded queue. Command shapes from LIVI stack/events.rs and commands.rs. */
#ifndef AP_EVENTS_H
#define AP_EVENTS_H
#include <stddef.h>
#include <stdint.h>

#include "ap_net.h"
#include "frame.h"

/* the queue (pend) holds the plist bodies of the commands not sealed yet, each behind a 5-byte entry head (flags, length); the
   request line, headers and CSeq are written when a command is sealed, so CSeq stays gapless whatever is dropped from pend.
   pend holds one whole iAPSendMessage (an iAP2 packet of up to 65 535 B plus plist) next to the small commands; EV_PEND_RESERVE of
   it stays free for those (HID, keyframes, modes): iAP2 traffic never crowds them out */
#define EV_PEND_CAP 98304u
#define EV_PEND_RESERVE 8192u
#define EV_OUT_CAP 81920u
/* commands are sealed into out only while it holds less than this (one command may go over it): on a slow channel the commands
   wait in pend, where the stale ones can still be dropped, not sealed (sealed bytes can never be dropped: the nonces count) */
#define EV_OUT_SOFT 16384u
/* stale commands give way only to a newer one of the same kind for the same target (review M1: a lone touch release or night mode
   change is never dropped): forceKeyFrame per display, setNightMode, and uiAppearanceUpdate / mapAppearanceUpdate per display
   (each kind on its own) keep only the newest in pend; hidSendReport (each report is
   the device's whole state) drops an older report of the same device only while the HID reports hold more than this many bytes */
#define EV_DROP_PEND_MAX 4096u
#define EV_ENT_HEAD 9u /* flags, body length (4), target key (4) */
#define EV_IN_CAP 16384u
#define EV_IAP_MAX 65535u
/* fairness: iAPSendMessage requests waiting in pend (not yet sealed into out) may hold at most EV_IAP_PEND_MAX bytes, or one
   request of any size up to the largest packet when none waits: a HID report, keyframe or modes command queued behind them
   waits for at most that much iAP data, not for the whole queue */
#define EV_IAP_PEND_MAX 16384u
#define EV_IAP_RING 128u           /* iAP requests in pend at most (more = no room) */
#define EV_CSEQ_MAP 4096u          /* CSeq values remembered as iAPSendMessage or not (for the replies) */
#define EV_IAP_BAD_LOG_MS 30000u   /* non-200 replies to iAPSendMessage: the first logged, then a summary at most this often */
#define EV_NAME_RING 256u          /* the last sealed commands by kind, to say in the log which one the phone did not answer */
#define EV_WATCH_RING 8u           /* day/night commands (setNightMode, ui/mapAppearanceUpdate) awaiting a reply logged by name */

typedef struct {
    unsigned long cseq; /* 0 = free */
    const char *what;
} ev_watch;

typedef struct {
    int lfd, fd;
    uint16_t port;
    uint32_t peer_ip;
    uint8_t shared[32];
    int keyed;
    int keyed_once; /* a connection was keyed with this pair-verify secret: no second one (kept across events_open) */
    frame_dir rd, wr;
    uint8_t pend[EV_PEND_CAP];
    size_t plen;
    uint8_t out[EV_OUT_CAP];
    size_t olen;
    uint8_t in[EV_IN_CAP], plain[EV_IN_CAP];
    size_t ilen, plainlen;
    unsigned long cseq, last_reply_cseq;
    uint64_t closed_by_phone_ns; /* when the phone closed the event channel (0 = it did not, or a new connection came since) */
    uint64_t last_rx_ns; /* last bytes from the phone on the event channel (counts as session activity) */
    int last_status;
    unsigned sent, replies, bad_replies, dropped, requests_in, connects, refused;
    unsigned long iap_sent; /* iAPSendMessage commands queued (part of sent once sealed) */
    unsigned iap_cnt;       /* iAP requests in pend */
    size_t iap_pend;        /* bytes of iAP entries in pend */
    size_t drop_pend;       /* bytes of hidSendReport entries in pend */
    unsigned long dropped_old; /* droppable commands removed from pend unsent (the oldest, for a newer one) */
    int drop_logged;        /* the first such drop on this connection was logged */
    /* the channel is lost for good (the phone cannot reopen it: one connection per pair-verify): when (0 = not lost) and why.
       Set when the phone closes it, when we drop it (bad frame or message, send error, input overflow) and when it stalls. */
    uint64_t lost_ns;
    char lost_why[64];
    /* the phone answers every command in order. ack_wait_ns: since when the oldest unanswered one waits (0 = all answered);
       ack_due: how many wait on this connection; ack_logged: the silence was logged. */
    uint64_t ack_wait_ns;
    unsigned ack_due;
    int ack_logged;
    uint64_t call_ns;       /* the last check that saw a phone call: silence and stall count from its end */
    uint8_t names[EV_NAME_RING];
    uint64_t out_wait_ns;   /* out holds bytes the socket did not take since then (0 = out empty or moving) */
    uint8_t iap_cseq[EV_CSEQ_MAP / 8]; /* bit set = that CSeq (mod EV_CSEQ_MAP) was an iAPSendMessage */
    unsigned long iap_bad, iap_bad_unlogged; /* non-200 replies to iAPSendMessage: all, not yet in a log line */
    int iap_bad_last;
    uint64_t iap_bad_log_ns;
    ev_watch watch[EV_WATCH_RING]; /* sealed day/night commands: their replies are logged with the command's name */
    unsigned watch_next;
    int watch_status;              /* the last such reply: status and command (NULL = none yet) */
    const char *watch_what;
} ap_events;

/* resource / transfer constants of changeModes (LIVI info.rs, video_playback.rs) */
enum { EV_RES_SCREEN = 1, EV_RES_AUDIO = 2 };
enum { EV_TAKE = 1, EV_UNTAKE = 2, EV_BORROW = 3, EV_UNBORROW = 4 };
typedef struct {
    unsigned resource_id, transfer_type, priority, take_c, borrow_c, unborrow_c;
} ap_mode_req;

void events_init(ap_events *e);
/* Listen on port (0 = any free) for the phone at peer_ip; keys from the pair-verify secret. 0 ok. */
int events_open(ap_events *e, const char *addr, unsigned port, uint32_t peer_ip, const uint8_t shared[32]);
void events_close(ap_events *e);
int events_connected(const ap_events *e);
/* Queue POST /command with this plist body. 0 queued, -1 dropped (queue full). */
int events_send_plist(ap_events *e, const uint8_t *plist, size_t n);
int events_force_keyframe(ap_events *e, const char *display_uuid);   /* NULL = no params (the main screen) */
int events_request_ui(ap_events *e, const char *url);                /* NULL = no url */
int events_set_night_mode(ap_events *e, int night);
/* uiAppearanceUpdate / mapAppearanceUpdate {uuid: the display (as in /info), appearanceMode 0 light / 1 dark, appearanceSetting
   (as /info's ui/mapAppearanceSetting)}: the day/night of one display during a session. The newest per kind and display only. */
int events_ui_appearance_update(ap_events *e, const char *display_uuid, unsigned mode, unsigned setting);
int events_map_appearance_update(ap_events *e, const char *display_uuid, unsigned mode, unsigned setting);
int events_change_modes(ap_events *e, const ap_mode_req *r, unsigned n);
int events_hid_report(ap_events *e, uint32_t hid_uid, const uint8_t *report, size_t n); /* hidSendReport (hid.h builds reports) */
/* requestSiri with params.siriAction: 2 = button down, 3 = button up (LIVI sends 2 then 3 for a click) */
enum { EV_SIRI_DOWN = 2, EV_SIRI_UP = 3 };
int events_request_siri(ap_events *e, unsigned action);
/* changeMapZoomLevel {zoomDirection 0 = in / 1 = out, uuid: the display} (LIVI e4b4430): the steering-wheel zoom for the map on
   the alt display (issue #13). Never dropped as stale. */
int events_change_map_zoom(ap_events *e, int zoom_in, const char *display_uuid);
/* iAPSendMessage {type, params: {data: <one iAP2 link packet>}} (iaps.h). Only on a keyed channel. Never waits for the reply of the
   previous one (the replies are read and discarded by the channel reader). 0 queued, 1 no room now (nothing queued: try again once
   the channel drained), -1 not possible (channel not connected, packet too large, plist error). Not logged per packet. */
int events_iap_send(ap_events *e, const uint8_t *pkt, size_t n);
/* Log the non-200 replies to iAPSendMessage not logged yet (one summary line; nothing when there are none). The iAP2 session link
   calls it when it closes; the channel itself does it at most every EV_IAP_BAD_LOG_MS. */
void events_iap_report(ap_events *e, uint64_t now);
void events_add_poll(ap_events *e, ap_pollset *ps);
/* Stall check (ctrl_conn tick): bytes waited in out for stall_ms with nothing taken by the socket -> the channel is dropped and
   marked lost ("stalled"). stall_ms 0 = off. */
void events_check(ap_events *e, uint64_t now, unsigned stall_ms, int in_call);
/* Silence check (ctrl_conn tick): the phone reads our commands but answers none for silent_ms -> logged with the first unanswered
   command; the channel is dropped and marked lost ("no answer ..."), but never during a phone call (in_call) and not before
   silent_ms after its end: picture and sound go on meanwhile. An answer in between ends the wait. silent_ms 0 = off. */
void events_silence_check(ap_events *e, uint64_t now, unsigned silent_ms, int in_call);
#endif

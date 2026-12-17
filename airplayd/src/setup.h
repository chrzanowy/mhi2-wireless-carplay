/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* One AirPlay session of a control connection: SETUP (session and streams), RECORD, TEARDOWN (whole or per stream), /feedback,
 * and the sockets they open: timing (UDP, our NTP client towards the phone's timingPort), event channel (events.h), optional
 * UDP keep-alive (keepAlivePort, only when the phone asks with keepAliveLowPower), and one data socket per stream:
 *   110 main screen, 111 alt screen (cluster): TCP dataPort, the phone connects; records [128-byte header][body].
 *   Every TCP stream (110, 111, 130) takes exactly ONE connection per SETUP (review B-W1): its key is derived from the SETUP's
 *   streamConnectionID (or seed) and the record nonce counts from 0 on each connection, so a second connection with the same
 *   key would reuse (key, nonce) pairs and let a recorded stream be replayed. A further connection is refused; the phone gets a
 *   new key with a new SETUP (new streamConnectionID, enforced unique). When the phone closes the connection (or it fails),
 *   the stream ends exactly as at a TEARDOWN of that stream (review A-W1): the media side releases the decoder, hides the
 *   video layer, drops the raised loop priority, gives the cluster ring back
 *   100 main audio, 101 alt audio, 102 main high (buffered media): UDP dataPort + UDP controlPort
 *   130 data stream with clientTypeUUID E9459FD0-BCAD-4C45-820F-1E72447EF2F2 (iAP2 tunnel): TCP dataPort; others not handled
 * Stream keys: pair_derive_datastream_keys(pair-verify secret, streamConnectionID) for 110/111/10x, (secret, seed) for 130;
 * a 32-byte "shk" in the stream dictionary replaces the derived read key (LIVI). The stream data is counted here and handed to
 * the callbacks (media.c decodes it). Ported from LIVI stack/setup.rs, teardown.rs, feedback.rs, data_streams.rs. */
#ifndef AP_SETUP_H
#define AP_SETUP_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"
#include "ap_net.h"
#include "events.h"
#include "screen.h"
#include "timing.h"

#define AP_MAX_STREAMS 8
enum { AP_ST_MAIN_AUDIO = 100, AP_ST_ALT_AUDIO = 101, AP_ST_MAIN_HIGH_AUDIO = 102, AP_ST_MAIN_SCREEN = 110,
       AP_ST_ALT_SCREEN = 111, AP_ST_DATA = 130 };
#define AP_IAP_DATASTREAM_UUID "E9459FD0-BCAD-4C45-820F-1E72447EF2F2"

typedef struct ap_stream {
    int used;
    unsigned type;
    uint64_t conn_id;      /* streamConnectionID (or the seed of a 130 stream) */
    uint64_t stream_id;    /* 130: our streamID */
    char audio_type[24];
    uint64_t audio_format;
    unsigned latency_ms, spf, sr;
    uint16_t phone_data_port; /* 100: the phone's port for our microphone packets */
    int lfd, dfd, cfd;     /* TCP listener / data (TCP connection or UDP socket) / UDP control */
    uint16_t data_port, control_port;
    uint8_t read_key[32], write_key[32];
    int shk;
    int replaced;          /* set while a new SETUP of the same type closes this stream (the teardown callback sees it) */
    int connected_once;    /* TCP streams: the one connection of this SETUP was accepted */
    /* counters */
    uint64_t refused;      /* TCP streams: further connections refused (one per SETUP) */
    uint8_t ctrl_seen[32];  /* control port packets: bit k = a packet whose second byte (RTP payload type + marker) is k was seen */
    uint64_t bytes, packets, ctrl_packets, records, rec_frames, rec_config, rec_keepalive, bad;
    uint8_t hdr[SCREEN_HDR];
    unsigned hdr_have;
    uint64_t body_left;
    uint64_t setup_ns, first_data_ns;
} ap_stream;

struct ap_session;
/* Every callback names the session (several control connections may exist; the media side follows one of them). */
typedef struct {
    void *ctx;
    void (*session_start)(void *ctx, struct ap_session *ss);   /* session SETUP done (phone name and id known) */
    void (*stream_setup)(void *ctx, struct ap_session *ss, const ap_stream *s);
    void (*stream_connected)(void *ctx, struct ap_session *ss, const ap_stream *s);
    void (*stream_data)(void *ctx, struct ap_session *ss, const ap_stream *s, const uint8_t *p, size_t n); /* chunk or datagram */
    void (*stream_teardown)(void *ctx, struct ap_session *ss, const ap_stream *s);
    void (*record)(void *ctx, struct ap_session *ss);
    void (*session_end)(void *ctx, struct ap_session *ss);   /* an active session ended */
    /* every session_close, active or not (first thing in it): per-session state elsewhere is dropped, so a later session in the
       same control connection slot (same address) never inherits it */
    void (*session_closed)(void *ctx, struct ap_session *ss);
    /* optional (NULL = always): 1 = the main loop reads this stream's data socket now; 0 = not now (a media thread's queue is
       full: TCP holds the phone back until the thread has room) or never (the audio thread reads that socket itself) */
    int (*stream_readable)(void *ctx, struct ap_session *ss, const ap_stream *s);
    /* optional: a SETUP of a screen or audio stream, after the old stream of that type was closed and before the new one binds its
       port. 0 = go on; else the RTSP status of a refusal (the media thread of that path is stuck: 503). May wait (bounded) until
       a fixed audio port of the old stream is free. */
    int (*stream_accept)(void *ctx, struct ap_session *ss, unsigned type);
    /* optional: right before a stream's numbers are logged at its close: whoever receives that stream elsewhere (the audio
       thread reads the audio sockets itself) adds its packet / byte counts into s */
    void (*stream_counts)(void *ctx, struct ap_session *ss, ap_stream *s);
} ap_callbacks;

typedef struct ap_session {
    const ap_conf *conf;
    const ap_callbacks *cb;
    const char *bind_addr; /* address of the phone-facing sockets (the hotspot address); NULL = conf->listen_addr */
    int active, recorded;
    uint32_t peer_ip;
    uint8_t shared[32];
    int tfd;
    uint16_t tport, phone_tport;
    timing_client tc;
    int timing_on, timing_synced_logged;
    int kfd;
    uint16_t kport;
    unsigned beacons;
    uint64_t last_activity_ns; /* last datagram or stream bytes from the phone (beacon, timing, data): idle check in ctrl_conn_tick */
    ap_events ev;
    ap_stream st[AP_MAX_STREAMS];
    stream_id_hist ids;
    uint64_t next_data_stream_id;
    unsigned feedbacks, setups, teardowns;
    /* from the session SETUP; never logged (name and identifiers of the phone) */
    char phone_name[64], phone_device_id[24], phone_mac[24];
    /* the day/night the phone last got on this control connection (/info, or the appearance updates of ctl "night"):
       0 = unknown, 1 = day, 2 = night. Kept across session_close (the phone keeps it for the connection). */
    int night_sent;
} ap_session;

void session_init(ap_session *s, const ap_conf *c, const ap_callbacks *cb, uint32_t peer_ip, const uint8_t shared[32]);
/* SETUP with a bplist body. Returns the reply plist length (>= 0) or -status (-400 bad request, -500 failure). */
long session_setup(ap_session *s, const uint8_t *body, size_t n, uint8_t *out, size_t cap, uint64_t now);
void session_record(ap_session *s);
/* TEARDOWN: with streams[{type}] closes those streams, otherwise the whole session. Returns 1 when the session ended. */
int session_teardown(ap_session *s, const uint8_t *body, size_t n);
/* /feedback reply: 0 = empty body (no audio stream), > 0 plist length, < 0 error */
long session_feedback(ap_session *s, uint8_t *out, size_t cap, uint64_t now);
void session_close(ap_session *s);
void session_add_poll(ap_session *s, ap_pollset *ps);
void session_tick(ap_session *s, uint64_t now);
/* milliseconds until session_tick wants to run again (-1 = no timer) */
int session_timeout_ms(const ap_session *s, uint64_t now);
#endif

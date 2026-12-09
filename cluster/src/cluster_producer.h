/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cluster_producer: wireless CarPlay cluster video -> the AID video ring of the MOST bridge, as producer `wireless` (kind=in)
   of the pmcp-most contract (vendor/pmcp-contract, used through its producer library only).
     start      open the EXISTING ring (the consumer creates it; create only in tests), take the owner (free, dead or ours; never
                from a live owner), write wireless.session state=start; a cached avcC is published at once
     config     avcC -> ring type 1 (cached here too, so a restart or a later start can publish it before the first frame)
     frame      AVCC access unit -> ring type 2 with the phone's NTP timestamp and the keyframe hint. Dropped (counted):
                before the first config (one log line per connection), while not owning the ring, and while waiting for a
                keyframe after a (re)start, a ring generation change, a config change or a payload error (non-IDR frames;
                one keyframe is requested per wait; a config change requests it at once and logs the old and new avcC as
                hex for the first CLUSTER_CFG_HEX_LOGS changes of a connection). The ring generation is read ONCE per frame and that one value decides
                both the wait and the avcC: after a change the cached avcC goes into the ring right before the next keyframe
                (never before a non-IDR frame). The frame itself is published here with the library's ring writer, so the
                library's own generation read in pmcp_producer_write_frame() cannot disagree with ours.
     owner idle no frame for owner_idle_ms (default 30000) while owning the ring: session stop reason=idle, owner released (only
                if still ours), state RELEASED, so another source (Android Auto) can take the cluster while the phone only
                sends keep-alives. The next frame retakes the owner, re-sends the cached avcC and (unless it is an IDR
                itself) requests a keyframe; non-IDR frames are dropped until one comes. BUSY/PREEMPTED without frames for
                that long also turn into RELEASED: the caller's periodic retake stops until frames flow again.
     tick       call at least every 20 ms (also when no data flows): owner check (preemption -> stop writing at once,
                session stop reason=preempted, state PREEMPTED), the IDR request file of the consumer (consumed only while
                we own the ring), pending keyframe requests.
     stop       session stop with a reason, owner released only if it is still ours, ring unmapped.
   Keyframe requests go to want_keyframe() at most once per keyframe_min_ms (default 1000); a request that falls inside the window
   is kept and fires when the window ends unless a keyframe has been written in the meantime. The caller turns it into
   forceKeyFrame to the phone (AirPlay event channel). With keyframe_frames N > 0 a request "periodic" is made after N written
   non-IDR frames in a row (the wired receiver of the unit has the phone send an IDR every 5 frames); the same limit applies. Nothing here blocks except the 20 ms verify wait of a stale-owner takeover. */
#ifndef CLUSTER_PRODUCER_H
#define CLUSTER_PRODUCER_H
#include <stddef.h>
#include <stdint.h>
#include "pmcp_most_producer.h"

enum { CP_LOG_ERROR = 0, CP_LOG_WARN = 1, CP_LOG_INFO = 2, CP_LOG_DEBUG = 3 };
#define CLUSTER_OWNER_IDLE_MS 30000u  /* default of owner_idle_ms (visit 6: the phone pauses the alt screen 5-12 s while it sets up
                                         the main screen; the wired path ends stream 111 only 30 s after the car takes the screen) */
#define CLUSTER_CFG_HEX_LOGS 2u       /* config changes per connection whose old and new avcC are logged as hex */
#define CLUSTER_CFG_HEX_BYTES 64u     /* at most this many avcC bytes per hex line */
#define CLUSTER_RETAKE_MIN_MS 200u    /* callers' retake interval is clamped to at least this (no mmap/munmap busy loop) */

typedef struct cluster_producer_cfg {
    const char *src_dir;      /* NULL = env PMCP_MOST_SRC_DIR or /ramdisk/most-src */
    const char *ring_path;    /* NULL = env PMCP_MOST_RING or /ramdisk/carplay-alt-ring.bin */
    const char *idr_path;     /* NULL = env PMCP_MOST_IDR or /ramdisk/carplay-alt-force-idr.request */
    int create_ring;          /* TESTS ONLY (1 = create like the consumer does); the unit always uses 0 */
    unsigned keyframe_min_ms; /* 0 = 1000 */
    unsigned owner_idle_ms;   /* 0 = CLUSTER_OWNER_IDLE_MS; no frame for this long -> owner released (reason=idle) */
    unsigned keyframe_frames; /* periodic keyframe: request one after this many written non-IDR frames in a row (the
                                 keyframe_min_ms limit applies, so at most one per window); 0 = off */
    void (*want_keyframe)(void *ctx, const char *why);
    void (*log)(void *ctx, int level, const char *msg);
    uint64_t (*now_ms)(void *ctx);   /* clock of the keyframe rate limit and the owner idle time; NULL = pmcp_now_ms (monotonic) */
    void *ctx;
} cluster_producer_cfg;

enum { CPS_IDLE = 0, CPS_ACTIVE = 1, CPS_BUSY = 2, CPS_PREEMPTED = 3, CPS_RELEASED = 4 };
/* results */
enum { CP_OK = 0, CP_DROPPED = 1, CP_E_IO = -1, CP_E_BUSY = -2, CP_E_PREEMPTED = -3, CP_E_INVAL = -4, CP_E_NORING = -5 };

typedef struct cluster_producer_stats {
    unsigned long long configs_in, configs_out, frames_in, frames_out, keyframes_out;
    unsigned long long drop_no_config, drop_not_owner, drop_wait_key, drop_too_big;
    unsigned long long kf_requests, idr_files, gen_changes, preemptions, starts, idle_releases, idle_retakes;
} cluster_producer_stats;

typedef struct cluster_producer {
    cluster_producer_cfg cfg;
    char src_dir[256], ring_path[256], idr_path[256];
    pmcp_producer lib;
    int lib_open;
    int state;                /* CPS_* */
    int have_cfg, logged_no_cfg;
    unsigned cfg_hex_logged;  /* config changes of this connection logged as hex */
    int wait_key, wait_requested;
    int kf_pending;
    char kf_why[24];
    uint64_t kf_last_ms;
    int kf_ever;
    unsigned since_key;       /* non-IDR frames written since the last keyframe (keyframe_frames) */
    uint32_t gen_seen;
    uint64_t last_frame_ms;   /* last frame from the phone (or the last start attempt) */
    uint32_t cfg_len;
    cluster_producer_stats st;
    uint8_t cfg_cache[PMCP_CFG_CACHE_MAX];
} cluster_producer;

void cluster_producer_init(cluster_producer *cp, const cluster_producer_cfg *cfg);
/* New connection: forget the cached config (the phone sends a new one) and reset the per-connection log lines. */
void cluster_producer_new_stream(cluster_producer *cp);
/* CP_OK (ACTIVE), CP_E_BUSY (owner held by a live other source), CP_E_NORING (ring missing or not initialised by the consumer),
   CP_E_IO. Calling it while ACTIVE is a no-op. */
int cluster_producer_start(cluster_producer *cp);
int cluster_producer_config(cluster_producer *cp, const uint8_t *avcc, size_t n);
/* CP_OK written, CP_DROPPED, CP_E_PREEMPTED (just lost the ring), CP_E_INVAL (bad input) */
int cluster_producer_frame(cluster_producer *cp, const uint8_t *au, size_t n, uint64_t ntp, int keyframe);
/* A payload error in the stream (malformed or oversized record): wait for and request a keyframe. */
void cluster_producer_stream_error(cluster_producer *cp, const char *why);
/* CP_OK or CP_E_PREEMPTED when the preemption was noticed in this call. Also releases an idle owner (see above). */
int cluster_producer_tick(cluster_producer *cp);
/* reason: one word [a-z0-9_-] (done, phone-gone, error, sigterm ...). Safe in every state. */
void cluster_producer_stop(cluster_producer *cp, const char *reason);
const char *cluster_producer_state_name(int state);
#endif

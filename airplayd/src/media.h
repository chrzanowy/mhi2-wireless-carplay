/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Milestone 2: what airplayd does with the phone's streams and state. It implements the session callbacks (setup.h) and owns
 *   110 main screen   -> video thread: video.c -> a video_sink (video_nvss on the unit, video_file in tests, none)
 *   111 alt screen    -> cluster thread: cluster_rx -> cluster_producer (the consumer's ring, owner src=wireless); the ring's IDR request
 *                        -> forceKeyFrame; a new connection or SETUP of 111 keeps the owner (fresh receive state with the new
 *                        SETUP's key); no frame for cluster_owner_idle_ms gives the owner back until frames come again
 *   100/101/102 audio -> audio thread: one relay per stream (key and ports from SETUP, codec from audioFormat) -> sink (nvaudio,
 *                        wav, none); the thread reads the stream's UDP data socket itself (a dup of it)
 *   100 + phone port  -> microphone uplink (mic.c, Opus) from a source (nvaudio on the unit, a WAV file in tests), audio thread
 *   modesChanged      -> modes.h state (logged, in the HMI session file and in ctl "status")
 *   main audio 100/102 -> the want of its audioType to the HMI package (hmi_audio.h), which asks the HMI for the audio source
 *   HMI session file  -> offered at the session SETUP, up after RECORD, refreshed, removed at its end (hmi_ipc.h); the HMI's
 *                        requests: connect = requestUI, disconnect = the caller's disconnect hook (TEARDOWN and drop); the
 *                        supervisor's hint file (hotspot=want) goes into it, or alone into a file without a session
 * One media owner at a time: the session whose streams were set up last.
 *
 * Threads (mworker.h; another receiver runs its relay/audio, control and cluster forwarding in threads of their own, LIVI keeps blocking
 * work off its event loop, xcertplay decodes per stream in workers):
 *   main loop (prio_main)        control, pairing, events (touch goes out at once), HMI, iAP2 link, ctl, heartbeat, presence,
 *                                and the receive of the two TCP screen streams (setup.c): their bytes are queued, never decoded
 *   video   (prio_video_thread)  queue of 110 -> decrypt, records, H.264, NvSS decode/show; libKD and NvSS calls only here
 *   cluster (prio_cluster)       queue of 111 -> decrypt, records, ring; owner idle / retake timers
 *   audio   (prio_audio)         recv on the UDP data sockets of 100/101/102, decrypt, jitter buffer, decode -> the sink (the
 *                                libnvaudio writer / microphone reader threads are created at prio_audio_writer /
                                prio_audio_reader, 0 there = prio_audio), microphone pacing and send
 * The stream keys are derived at SETUP on the main loop (setup.c) and handed over in the start command; relays, sinks and the
 * microphone are opened on the main loop too and handed over (owned by the audio thread from then on, closed by it).
 * Keyframe requests of the video and cluster threads become flags (kf_main, kf_alt under mx) and a byte in the wake pipe; the
 * main loop sends forceKeyFrame on the event channel, which only it touches. The threads log through tlog.h (written in order: every
 * main loop line first writes the queued thread lines). Each thread has an explicit stack (thread_stack_kb).
 * Shared state and its lock (nothing is held across a blocking call):
 *   mx (this struct)       kf_main, kf_alt
 *   vw.mx (mworker)        vw queue, vpub (video published state and statistics)
 *   cw.mx                  cw queue, cpub
 *   aw.mx                  aw queue, apub[] (audio statistics, last receive time per slot), au_fd_closed[], au_closing
 *   video, vsink           video thread only (main loop: before the thread starts and after it was joined)
 *   crx, cp, ct_*          cluster thread only (same rule)
 *   art[], art_closing[]   audio thread only (handed over in ACMD_OPEN; at ACMD_CLOSE its socket is closed at once, the rest
 *                          once the queue is empty)
 *   everything else        main loop only
 * A stream end on the main loop queues the end command after dropping the bytes still queued; the thread works through its queue
 * in order, so a closed session never leaves a thread with a dangling pointer: the threads hold no session pointer at all.
 * Back-pressure: the screen queues hold video_queue_kb / cluster_queue_kb; above that the socket is not read (TCP holds the phone
 * back). Queued screen data older than queue_max_age_ms is still parsed (records, decryption) but its pictures are dropped
 * (counted as "stale") and a keyframe is requested through the wait-for-IDR logic: a slow decoder never shows old pictures.
 * Main screen only: the time spent inside the item that opened the decoder is not counted in that age (main_item_stale).
 * Liveness (two stages): each thread stamps the start of every step. Stage 1, a step longer than thread_stuck_s: logged, the
 * sessions of that path are ended (end_session hook) and a new SETUP of that stream type is refused at once (503, logged) instead
 * of queueing behind the stuck step; the main loop and its heartbeat go on. The flag clears only when the stamp of that step
 * changed (the step ended), not merely when the thread looks idle. Stage 2, still the same step thread_stuck_exit_s later, or at
 * once when a new SETUP needs the stuck path: media_exit_code() says MEDIA_EXIT_STUCK; the main loop stops, the healthy threads
 * are stopped (bounded), the receiver state is written and the process exits with that status so the supervisor restarts it (its
 * latch bounds a restart loop). At exit all threads are stopped in parallel under one deadline (MEDIA_STOP_MS); one that does not
 * end is left detached with everything it uses, what belongs to the joined ones is freed.
 * Statistics: one line every stats_log_interval_s while a session runs and a summary at its end into stats_log_path (statlog.h). */
#ifndef AP_MEDIA_H
#define AP_MEDIA_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"
#include "bplist.h"
#include "cluster_producer.h"
#include "cluster_rx.h"
#include "hmi_audio.h"
#include "hmi_ipc.h"
#include "mic.h"
#include "modes.h"
#include "mworker.h"
#include "prio.h"
#include "relay.h"
#include "setup.h"
#include "statlog.h"
#include "video.h"
#include "video_sink.h"
#include "wl_clock.h"

#define MEDIA_AUDIO_SLOTS 4
#define MEDIA_DEC_BUCKETS 101 /* decode time histogram: 1 ms steps 0..99, the last one 100 ms and more */
#define MEDIA_STOP_MS 2500    /* one deadline for all threads together at exit (the supervisor kills after 5 s) */
#define MEDIA_EXIT_STUCK 4    /* process exit status after stage 2 of a stuck media thread (IPC.md) */
#define MEDIA_RELEASE_MS 500  /* yield: the bounded wait for the threads to give back decoder, ring owner and audio */

/* commands of the media threads (MW_DATA = stream bytes; tests name them for media_test_item_hook) */
enum { MEDIA_VCMD_START = 1, MEDIA_VCMD_END, MEDIA_CCMD_START, MEDIA_CCMD_DETACH, MEDIA_CCMD_STOP, MEDIA_ACMD_OPEN, MEDIA_ACMD_CLOSE,
       MEDIA_ACMD_GAIN };

/* duck_mode = soft, the path of one navigation prompt (IPC.md "Ducking"): CarPlay music plays -> soft gain only; anything else
   (the car's own source) -> the factory relay to the HMI */
enum { MEDIA_DUCK_NONE = 0, MEDIA_DUCK_SOFT, MEDIA_DUCK_FACTORY };
/* soft ducking: the gain command to the audio thread (MEDIA_ACMD_GAIN, softduck.h) */
struct media_gain {
    unsigned q15;             /* the music gain to go to (32768 = 1.0) */
    unsigned ramp_ms;         /* over this long */
    int64_t at_us;            /* from the first frame due at or after this time (the main loop's monotonic clock) */
};

/* the main loop's view of an audio stream */
typedef struct {
    int used;
    ap_session *ss;
    unsigned type;
    char audio_type[24];
    int mic;                  /* a microphone uplink runs on it */
    unsigned gen;             /* matches media_audio_pub.gen once the audio thread took the stream */
    unsigned long long prev_packets, prev_under, prev_lost; /* statistics already counted */
    unsigned long long prev_resync, prev_dup, prev_late, prev_tsjump, prev_ctl, prev_splice; /* the same for the diagnostic fields of the line */
    unsigned long long sync_packets, sync_bytes, sync_bad;   /* the audio thread's counts already added to the session's stream */
} media_audio;

/* the audio thread's stream (media.c) */
struct media_audio_rt;

/* published by the audio thread (aw lock) */
typedef struct {
    unsigned gen;
    uint64_t packets, bytes, underruns, lost, late, concealed, decode_errors, bad_src;
    uint64_t resyncs, duplicates, tsjump; /* visit 6 live drive (2026-12-04): jitter buffer resyncs, duplicates, timestamp jumps */
    uint64_t splices;                     /* music rate servo (stream 102): timestamp jumps played through without a gap */
    int servo_on;                         /* the servo runs on this stream */
    int servo_ppm;                        /* its correction now (0 = servo off) */
    int64_t tsjump_max_us;                /* largest absolute timestamp deviation of an accepted packet in the stream so far */
    unsigned depth, depth_max; /* packets in the jitter buffer: now, highest since the last statistics line */
    unsigned latency_ms;       /* jitter buffer target now (speech grows it on late packets and starved underruns) */
    uint64_t last_rx_ns;
} media_audio_pub;

/* latency histograms of the statistics line (statistics only, never acted on) */
#define MEDIA_LAT_BUCKETS 501 /* 1 ms steps 0..499, the last one 500 ms and more */
typedef struct {
    unsigned b[MEDIA_LAT_BUCKETS];
    unsigned n, out, max_ms; /* samples counted, samples outside the plausible range (not counted), the largest counted */
} media_lat;

/* published by the video thread (vw lock) */
typedef struct {
    int active, open, busy;
    ap_video_stats st;
    unsigned hist[MEDIA_DEC_BUCKETS]; /* picture decode times since the last statistics line */
    uint64_t dec_n, dec_sum_ns, dec_max_ns;
    uint64_t gap_max_ns;              /* longest receive gap between two complete frames, same period */
    uint64_t last_frame_rx_ns;
    uint64_t touch_t0_ns;             /* a touch-down after 250 ms without screen data, waiting for the next frame (main loop sets) */
    media_lat touch, age;             /* touch-down -> next frame received; phone frame time -> received (synced clock only) */
} media_video_pub;

/* published by the cluster thread (cw lock) */
typedef struct {
    int on, state;
    unsigned long long stale;  /* frames dropped: their queued data was older than queue_max_age_ms */
    cluster_rx_stats rx;
    cluster_producer_stats cp;
    media_lat age;             /* phone frame time -> received, alt screen (synced clock only) */
} media_cluster_pub;

/* the session statistics (main loop) */
typedef struct {
    statlog log;
    int on;
    uint64_t start_ns, next_ns, last_ns;
    char id[40];              /* the HMI session id (hmi_ipc.h) */
    /* last totals seen (counters restart with a stream: a smaller value counts from 0) */
    unsigned long long v_frames, v_decoded, v_drops, v_bytes, v_kfreq, v_stale;
    unsigned long long c_frames, c_kf, c_kfreq, c_stale;
    /* this interval (main loop measurements) */
    uint64_t hid_n, hid_sum_ns, hid_max_ns, loop_max_ns;
    media_lat rtt;            /* raw delay of each timing response, same period */
    int clk_prev_ok;          /* the phone clock offset at the last statistics line (clk_ppm = its change over the period) */
    int64_t clk_prev_off_ns;
    uint64_t clk_prev_ns;
    const void *clk_prev_ss;
    /* the whole session */
    unsigned hist[MEDIA_DEC_BUCKETS];
    unsigned long long t_frames, t_decoded, t_drops, t_bytes, t_kfreq, t_c_frames, t_c_kf, t_hid_n, t_au_packets[3], t_au_under[3],
        t_au_lost[3], t_v_stale, t_c_stale;
    uint64_t t_dec_max_ns, t_gap_max_ns, t_qwait_max_ns, t_hid_max_ns, t_hid_sum_ns, t_loop_max_ns;
    size_t t_vq_max, t_cq_max;
    unsigned t_depth_max;
    unsigned lines;
} media_stats;

typedef struct ap_media {
    const ap_conf *c;
    ap_callbacks cb;
    pthread_mutex_t mx;
    int wake[2];              /* the threads wake the main loop (media_add_poll) */
    int kf_main, kf_alt;      /* mx: keyframe wanted by the video / cluster thread */
    /* main screen: main loop side */
    video_sink *vsink;
    video_nvss_cfg nvss_cfg;  /* video_nvss: its config, for the display restore at exit when the video thread was left running */
    int nvss_restore;
    int video_ready, video_on;
    ap_session *video_ss;
    ap_loop_prio lp;          /* the loop's priority: prio_main (prio.h) */
    mworker vw;
    media_video_pub vpub;
    /* main screen: video thread */
    ap_video video;
    int vt_dead_logged;
    uint64_t v_last_data_ns;  /* main loop: the last main-screen bytes queued (touch latency: idle screen check) */
    int clk_ok;               /* m->mx: the phone clock is synced; clk_off_ns = phone NTP ns - our monotonic ns */
    int64_t clk_off_ns;
    uint64_t clk_ns;          /* m->mx: our time of that offset */
    const void *rtt_ss;       /* main loop: the session whose timing responses go into the statistics; rtt_seen of them read */
    unsigned rtt_seen;
    uint64_t ct_item_t_ns;    /* cluster thread: when the main loop received the item in hand */
    uint64_t vt_open_from_ns, vt_open_to_ns; /* the last decoder open (the item that opened it, ~480 ms with NVSS): queue time
                                                inside this window is not counted in the age of the main-screen data */
    /* cluster: main loop side */
    cluster_rx *crx;
    int cl_on;
    ap_session *cl_ss;
    mworker cw;
    media_cluster_pub cpub;
    /* cluster: cluster thread */
    cluster_producer cp;
    int ct_on, ct_last_start, ct_dead; /* ct_dead: 1 = fatal stream error, 2 = no connection (owner may still be held) */
    wl_deadline ct_retake;    /* the ring owner is taken (BUSY, PREEMPTED): the next try to get it back */
    int ct_stale, ct_stale_waiting;    /* the item in hand is too old; a keyframe wait was started for this stale run */
    unsigned long long ct_stale_frames;
    /* audio */
    media_audio au[MEDIA_AUDIO_SLOTS];
    mworker aw;
    media_audio_pub apub[MEDIA_AUDIO_SLOTS];
    struct media_audio_rt *art[MEDIA_AUDIO_SLOTS]; /* audio thread */
    struct media_audio_rt *art_closing[2 * MEDIA_AUDIO_SLOTS]; /* audio thread: socket closed, decoder / sink / microphone still to
                                                                   close (after the queue is empty, never in front of a command) */
    unsigned au_gen;
    unsigned au_close_sent[3]; /* per stream type 100..102: ACMD_CLOSE queued (main loop) ... */
    unsigned au_fd_closed[3];  /* ... and the socket dups the audio thread closed for them (aw lock): the fixed port of that type
                                  is free again for the next SETUP once both match (the only wait, and only at such a SETUP) */
    unsigned au_closing;       /* aw lock: streams whose socket is closed but whose decoder / sink are not yet */
    /* liveness: a thread found stuck (stage 1); the busy stamp of the stuck step and when it was found */
    int stuck_v, stuck_c, stuck_a;
    uint64_t stuck_stamp[3], stuck_at_ns[3];
    int exit_code;            /* stage 2: MEDIA_EXIT_STUCK (the main loop ends and the process exits with it) */
    int orph_v, orph_c, orph_a; /* that thread did not end at exit: its objects are not freed */
    int stall_done[3];        /* test_stall: each thread's own flag */
    int orphaned;             /* any of them */
    /* state */
    ap_modes modes;
    hmi_ipc hmi;
    hmi_audio hau;            /* audio source exchange with the HMI (hmi_audio.h) */
    int duck_mode;            /* AP_DUCK_* in force (ap_conf_duck_mode) */
    int duck_path;            /* soft mode: the path of the duck in force (MEDIA_DUCK_*; NONE = no duck), kept until its unduck */
    int duck_last;            /* the path the last duck took (any mode; "duckpath=" in status) */
    int duck_lin_logged;      /* a duckAudio volume in 0..1 (not dB) was named once ("read as linear") */
    int sduck_on;             /* soft: a duck is in force (no unduck yet) */
    unsigned sduck_q15, sduck_ms; /* its gain and ramp */
    wl_deadline sduck_due;    /* a duck with no unduck by then is undone (the duck's clock + duck_soft_max_ms) */
    uint64_t sduck_win_end_ms; /* soft duck log lines: the end of the 10 s window, lines in it, lines left out */
    unsigned sduck_lines, sduck_quiet;
    int hau_kind[3];          /* the want of streams 100, 101, 102 (HA_*) */
    const ap_session *hau_ss[3]; /* the session of each of them (soft mode's choice: a music stream of the HMI's session) */
    ap_session *hmi_ss;
    wl_deadline hmi_poll;     /* the next look at the HMI's request file */
    unsigned oem_ui;          /* requestUI commands of the phone (its OEM icon tapped): "oemui=" in the session file */
    media_stats st;
    /* the caller's hook for an HMI disconnect request: TEARDOWN the session and drop the connection */
    void (*disconnect)(void *ctx, ap_session *ss);
    void *disconnect_ctx;
    /* the caller's hook for a stuck media thread: end that session's control connection (no hold) */
    void (*end_session)(void *ctx, ap_session *ss, const char *why);
    void *end_ctx;
} ap_media;

/* tests: sets the media threads' priority instead of ap_prio_set_self (NULL = the real one) */
extern int (*media_test_set_prio)(unsigned prio, int *errnum);
/* tests: called on a media thread at the start of every item ("video", "cluster", "audio"; the command kind, 0 = data) */
extern void (*media_test_item_hook)(const char *thread, int kind);
/* tests: the video sink media_init uses instead of creating one (NULL = by video_backend) */
extern video_sink *media_test_vsink;

/* 0 ok. The video backend is created here (its libraries load at the first open), the media threads are started. */
int media_init(ap_media *m, const ap_conf *c, char *err, size_t errcap);
void media_free(ap_media *m);
const ap_callbacks *media_callbacks(ap_media *m);
/* the threads' wake-up pipe into the main loop's poll set */
void media_add_poll(ap_media *m, ap_pollset *ps);
/* a phone call is on in this session: the phone says so (modesChanged) or its telephony audio stream is open */
int media_in_call(const ap_media *m, const ap_session *ss);
/* POST /command from the phone (ctrl_conn's phone_command hook; ctx = the media, the session is looked up by the caller). */
void media_phone_command(ap_media *m, ap_session *ss, const char *type, const bp_doc *d, bp_obj params);
void media_tick(ap_media *m, uint64_t now_ns);
int media_timeout_ms(const ap_media *m, uint64_t now_ns);
/* Read the HMI request file now (the UDP wake-up). */
void media_hmi_poll(ap_media *m, uint64_t now_ns);
/* One line: "session=up modes: screen=... video=open|busy|waiting|stuck|off cluster=ACTIVE audio=102,100 mic=on" */
void media_status(ap_media *m, char *out, size_t cap);
/* Close everything at daemon exit (end commands to the threads, ring owner given back by the cluster thread, session file
   removed, loop at prio_main). The threads finish their queues in media_free. */
void media_shutdown(ap_media *m, const char *why);
/* statistics from the main loop: an input command went out after delay_ns; one loop round took busy_ns */
void media_note_input(ap_media *m, uint64_t delay_ns);
void media_note_loop(ap_media *m, uint64_t busy_ns);
/* statistics: a touch-down from the HMI reached us at now_ns ("touch_ms" of the statistics line) */
void media_note_touch_down(ap_media *m, uint64_t now_ns);
/* tests (after media_settle): the soft duck gain stage of the audio stream of that type: -1 no such stream on the audio thread,
   0 none (not music, or duck_mode is not soft), 1 = it has one, its target gain (Q15, 32768 = 1.0) in *q15 */
int media_test_audio_gain(ap_media *m, unsigned type, unsigned *q15);
/* tests: wait until the threads' queues are empty and they are idle (0), or -1 after wait_ms */
int media_settle(ap_media *m, unsigned wait_ms);
/* The per-stream audio part of the 10-s statistics line (no leading space, ends with " |"):
     "audio N pk .. depth a/b lat .. under .. lost .. resync .. dup .. late .. tsjump .. tsjump_max_ms .. ctl .. |"
   and, for stream 102 with the music rate servo on, "... ctl .. servo_ppm X splice N |" (ppm now, splices of this period)
   The first six fields and their order are fixed (a parser reads them). Counters are deltas against a->prev_packets / prev_under /
   prev_lost (which the caller moves afterwards) and prev_resync / prev_dup / prev_late / prev_tsjump / prev_ctl (moved here);
   tsjump_max_ms is the largest deviation in the stream so far, ctl the control port packets (ctl_total is the stream's counter).
   Returns the length written (snprintf semantics, capped to cap - 1). */
size_t media_audio_stat_text(char *buf, size_t cap, media_audio *a, const media_audio_pub *p, unsigned long long ctl_total);
/* Yield to the cable: after the sessions were closed, wait at most wait_ms until the threads worked through the end commands
   (decoder closed, ring owner given back, audio closed). 0 = released, -1 = not within wait_ms (logged). Main loop. */
int media_wait_released(ap_media *m, unsigned wait_ms);
/* 0, or MEDIA_EXIT_STUCK once a stuck media thread reached stage 2 (the main loop should end and exit with it) */
int media_exit_code(const ap_media *m);
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* airplayd configuration: "key = value" lines, '#' comments, double quotes keep blanks, unknown keys are errors.
 * Every key, its default and what is verified is listed in airplayd.conf.example. Values are never logged. */
#ifndef AP_CONF_H
#define AP_CONF_H
#include <stddef.h>
#include <stdint.h>

#define AP_DEFAULT_CONF "/mnt/app/wlcp/airplayd.conf"
#define AP_PATH_MAX 200

typedef struct {
    int enable;
    char uuid[40], url[96];
    unsigned width, height, width_mm, height_mm, fps, primary_input, features;
    /* safe area inside the display (pixels); safe_w or safe_h 0 = no viewAreas in /info. The view area is the whole display. */
    unsigned safe_x, safe_y, safe_w, safe_h;
} ap_display_conf;

typedef struct {
    /* daemon */
    char log_path[AP_PATH_MAX], pid_path[AP_PATH_MAX];
    unsigned log_cap_kb, log_level, log_floor_kb, stats_interval_s;
    char listen_addr[40];      /* "" = the IPv4 address of listen_if (resolved at start and again when it changes); never 0.0.0.0 */
    char listen_if[16];        /* the hotspot interface (uap0) */
    /* the cable wins (IPC.md "Receiver state"): wired iPhone detection as wlcpd's start_block_wired; "" = that check off */
    char wired_ipod_dev[AP_PATH_MAX], wired_fs_dir[AP_PATH_MAX], wired_pps_dir[AP_PATH_MAX];
    unsigned wired_quiet_s;    /* back only after the cable (a wired iPhone) has been gone this long */
    char receiver_state_path[AP_PATH_MAX]; /* state file for wlcp-bonjour; "" = not written */
    char bt_reopen_path[AP_PATH_MAX];      /* written when the receiver listens again after it gave way to the cable: the bridge
                                              library (client mode, BT_CLIENT_ON) opens the phone's iAP2 channel again; "" = off */
    char bt_release_path[AP_PATH_MAX];     /* written on the phone's /command disableBluetooth: the bridge library closes the phone's
                                              Bluetooth iAP2 channel at once when BT_RELEASE_ON exists; "" = never written */
    char phone_gone_path[AP_PATH_MAX];     /* written by wlcpd when the bound phone left the hotspot: sessions end at once; "" = off */
    char heartbeat_path[AP_PATH_MAX];      /* a counter rewritten every 2 s from the main loop for the supervisor's hang watchdog; "" = off */
    /* settings app (hmi/APP-DESIGN.md 3.1): "" = that part off */
    char peer_seen_path[AP_PATH_MAX];      /* D1: written at each verified session SETUP (peer, bt, name) for wlcpd */
    char policy_path[AP_PATH_MAX];         /* D3: wlcpd's policy (allow=all|<bt>); a phone not allowed is refused at SETUP */
    char phones_path[AP_PATH_MAX];         /* D3: wlcpd's phones file: the Bluetooth address(es) of a pairing */
    char forget_pending_path[AP_PATH_MAX]; /* D2: pairings wlcpd wants gone while the receiver did not run; applied at start */
    char err_path[AP_PATH_MAX];            /* D4: the last error for the settings app (E_PAIR_REFUSED, E_UNKNOWN_PEER, E_SESSION_TIMEOUT) */
    unsigned listen_port, max_conns, body_max, idle_timeout_s, ctl_port;
    unsigned gone_silence_s;    /* V5-8: a recorded session ends after this long with nothing from the phone when at least */
    unsigned gone_timing_miss;  /*       this many timing requests in a row went unanswered (0 = rule off; idle_timeout_s stays) */
    unsigned gone_after_events_s; /* a set-up session (recorded or not) whose event channel the PHONE closed ends after this long with
                                     nothing from the phone and one unanswered timing request since the close (0 = rule off; the two
                                     above stay) */
    unsigned setup_gone_s;      /* a session set up but not recorded ends after this long with nothing from the phone when at least */
    unsigned setup_gone_miss;   /*       this many timing requests in a row went unanswered, once the phone answered at least one in
                                         this session (0 = rule off, the default; idle_timeout_s stays) */
    unsigned events_lost_end_s; /* a recorded session whose event channel is lost for good (closed or failed: the phone cannot reopen it)
                                   ends after this long, so the phone starts a new one with touch and keyframes (0 = rule off) */
    unsigned events_stall_s;    /* the event channel is dropped (lost) when the socket took nothing of our queued bytes this long (0 = off) */
    unsigned events_silent_s;   /* the event channel is dropped (lost) when the phone answered none of our commands this long; during a
                                   phone call only logged, dropped this long after its end (0 = off) */
    unsigned udp_rcvbuf; /* SO_RCVBUF asked for the audio data sockets (bytes; 0 = system default) */
    /* fixed ports of the phone-facing sockets: the hotspot firewall (card/wlcp.sh.in FW_TCP, FW_UDP) opens exactly these; 0 = any
       free port, refused unless allow_ephemeral_ports (host tests) */
    unsigned event_port, timing_port, keepalive_port, screen_port, alt_screen_port, audio_port_base, data_port;
    int allow_ephemeral_ports;
    unsigned timing_burst, timing_burst_gap_ms, timing_interval_ms;
    /* thread priorities (prio.h; QNX only, 0 = leave unchanged, 0..63) */
    unsigned prio_main, prio_video, prio_audio_writer, prio_audio_reader;
    /* the media threads (media.h): main screen, cluster (alt screen), audio receive/decode (prio_video is obsolete: unused) */
    unsigned prio_video_thread, prio_cluster, prio_audio;
    unsigned thread_stuck_s;        /* a media thread busy this long in one step: logged, its sessions ended, its streams refused */
    unsigned thread_stuck_exit_s;   /* ... and still the same step this much later: airplayd exits with MEDIA_EXIT_STUCK (media.h) */
    unsigned thread_stack_kb;       /* stack of each media thread */
    unsigned video_queue_kb, cluster_queue_kb; /* screen bytes waiting for their thread; above it the socket is not read (TCP backpressure) */
    unsigned queue_max_age_ms;      /* queued screen data older than this: its pictures dropped, a keyframe requested; 0 = off */
    /* tuning without a card: a whitelist of keys (ap_conf_load_tune) read at start; "" = off */
    char tune_path[AP_PATH_MAX];
    /* per-session media statistics (media.h): one line every stats_log_interval_s, a summary at the end; "" = off */
    char stats_log_path[AP_PATH_MAX];
    unsigned stats_log_kb, stats_log_interval_s;
    /* pairing */
    char pi_file[AP_PATH_MAX], pk_file[AP_PATH_MAX], ltsk_file[AP_PATH_MAX], peers_file[AP_PATH_MAX];
    char setup_code[16];
    char auth_signer[8];   /* none | fake (host tests) | mfi (QNX) */
    char mfi_device[64];
    unsigned mfi_addr;
    /* pairing guard (guard.h): new pairings only for the phone wlcpd saw over Bluetooth (IPC.md "Bluetooth phone record") */
    char bt_phone_path[AP_PATH_MAX]; /* "" = no binding (host tests only: needs test_hooks) */
    unsigned pair_window_s;          /* pair-setup accepted this long after the record's time */
    unsigned preverify_timeout_s;    /* a control connection not verified within this time is closed (0 = never) */
    unsigned auth_setup_gap_s;       /* at least this long between two /auth-setup chip calls (all connections) */
    int mfi_cert_prefetch;           /* read the signer's certificate once while listening with no phone, before the first /auth-setup */
    /* session */
    int feature_iap_channel, feature_view_areas, request_ui_on_record;
    /* in-session iAP2 link (iaps.h): connect to wlcpd on 127.0.0.1:iap2_session_port and carry its iAP2 bytes as iAPSendMessage */
    int iap2_session;
    unsigned iap2_session_port;
    /* /info */
    char name[64], model[64], manufacturer[64], device_id[32], bt_id[32], source_version[24], firmware_revision[32],
        hardware_revision[32];
    uint64_t features;
    unsigned status_flags, audio_rate;
    int night_mode, right_hand_drive, keepalive_low_power, keepalive_stats_as_body, info_pk, hevc, audio_disable;
    int hid_touch, hid_knob, hid_media, hid_telephony;
    ap_display_conf main, alt;
    /* the second screen (alt): its file (ap_conf_load_second), "" = off */
    char second_screen_path[AP_PATH_MAX];
    /* media (milestone 2): main screen */
    char video_backend[8];          /* nvss | file | none */
    char video_file[AP_PATH_MAX], video_kd_lib[AP_PATH_MAX], video_nvss_lib[AP_PATH_MAX], video_dmdt_path[AP_PATH_MAX];
    unsigned video_layer, video_output_device, video_rect_x, video_rect_y, video_rect_w, video_rect_h, video_fps;
    int video_dmdt;
    unsigned video_dmdt_ctx, video_dmdt_restore_ctx, video_max_record_kb, video_busy_retry_ms, keyframe_min_ms;
    /* cluster (stream 111) into the ring of its consumer */
    int cluster_enable, cluster_create_ring;
    char cluster_src_dir[AP_PATH_MAX], cluster_ring_path[AP_PATH_MAX], cluster_idr_path[AP_PATH_MAX];
    unsigned cluster_retake_ms;       /* >= CLUSTER_RETAKE_MIN_MS (200) */
    unsigned cluster_owner_idle_ms;   /* no frame for this long: the ring owner is given back (session stop reason=idle) */
    unsigned alt_keyframe_frames;     /* forceKeyFrame after this many alt frames without a keyframe (keyframe_min_ms applies); 0 = off */
    unsigned main_keyframe_frames;    /* the same for the main screen (decoded non-IDR pictures in a row); 0 = off */
    /* audio (streams 100, 101, 102) and microphone */
    char audio_sink[8];             /* nvaudio | wav | none */
    char audio_wav_dir[AP_PATH_MAX], nvaudio_lib[AP_PATH_MAX];
    char nvaudio_media[16], nvaudio_alert[16], nvaudio_telephony[16], nvaudio_speech[16], nvaudio_mic[16];
    char nvaudio_format[8];
    char oem_icon_label[32];        /* V5-1: non-empty = an own icon on the CarPlay home screen with this label (/info oemIcon*) */
    char oem_icon_file[AP_PATH_MAX];/* its PNG (read at each /info, at most 64 KB); empty or unreadable = the built-in white square */         /* auto | lib | source | wide | wide24 (audio/src/nvaudio.h NVA_FMT_*) */
    unsigned audio_opus_rtp_clock;
    unsigned audio_latency_ms;      /* announced in /info as outputLatencyMicros (0 = 0, as before) */
    unsigned audio_jitter_ms;       /* jitter buffer target; 0 = the phone's audioLatencyMs of the stream (as before) */
    unsigned music_servo_max_ppm;   /* stream 102 (music): rate servo, +-this many ppm of play-out clock and PCM length to hold the jitter target
                                       (the phone's clock runs 0.18 % slow in the car); also plays timestamp jumps through; 0 = off */
    unsigned alt_audio_min_ms;      /* stream 101 (alert / Siri / navigation prompts, adaptive): start target at least this (default 150;
                                       0 = the phone's 80 ms as before); audio_jitter_ms, when set, wins */
    unsigned call_audio_min_ms;     /* stream 100 with audioType telephony (calls, adaptive): start target and adaptive floor at least
                                       this (default 100; 0 = the phone's 80 ms, shrinking to 40, as before); audio_jitter_ms wins */
    int audio_strict_seq;           /* relay_cfg.strict_seq: drop audio whose RTP seq does not follow the nonce counter (default no) */
    char mic_source[8];             /* nvaudio | wav | none */
    char mic_wav[AP_PATH_MAX];
    /* HMI IPC (hmi/DESIGN.md) */
    char hmi_session_path[AP_PATH_MAX], hmi_request_path[AP_PATH_MAX];
    char hmi_hint_path[AP_PATH_MAX]; /* hint file of the supervisor (hotspot=want) carried into the session file; "" = off */
    unsigned hmi_nudge_port, hmi_refresh_ms, hmi_disconnect_hold_s;
    unsigned bt_reopen_after_session_s; /* V5-9: a wireless session ended (not by the cable, not by an HMI disconnect) and the
                                           receiver still listens: a Bluetooth reopen request after this many seconds when no
                                           new session came meanwhile; also once after the receiver first listens. 0 = off */
    unsigned hmi_audio_port;        /* the HMI's audio source port (hmi_audio.h); 0 = off */
    int duck_relay;                 /* compatibility (v2.2.2): no = duck_mode off whatever duck_mode says; yes (default) = duck_mode decides */
    char duck_mode[8];              /* the phone's duckAudio/unduckAudio (IPC.md "Ducking"): soft (default, per prompt: CarPlay music
                                       playing -> airplayd lowers it; else as factory), factory (relayed to the HMI on
                                       hmi_audio_port: connection 155, as v2.2.2), off (logged only) */
    unsigned duck_soft_level;       /* soft: music gain in percent when the phone's duckAudio has no volume (default 25, 5..100) */
    unsigned duck_soft_max_ms;      /* soft: a duck without its unduck ends this long after it, on its path (default 20000) */
    int test_hooks;
    /* host tests only (test_hooks = yes): that media thread (video, cluster, audio) sleeps test_stall_ms once in its first tick */
    char test_stall_thread[8];
    unsigned test_stall_ms;
} ap_conf;

/* the duck mode in force: duck_relay = no wins (off), else duck_mode */
enum { AP_DUCK_OFF = 0, AP_DUCK_SOFT, AP_DUCK_FACTORY };
int ap_conf_duck_mode(const ap_conf *c);
const char *ap_duck_mode_name(int mode);

void ap_conf_defaults(ap_conf *c);
/* 0 ok; -1 with a message in err (line number and key name, never the value) */
int ap_conf_load(ap_conf *c, const char *path, char *err, size_t errlen);
int ap_conf_set(ap_conf *c, const char *key, const char *val, char *err, size_t errlen);
int ap_conf_validate(const ap_conf *c, char *err, size_t errlen);
/* The tuning overlay (tune_path): "key = value" lines like the config, but only the keys of ap_conf_tune_keys() are taken (unknown
   or other keys are skipped and named in ignored, comma separated, never their values). Only a regular file is read (opened
   without blocking, so a FIFO or a device never hangs the start). Priorities there are capped at AP_TUNE_PRIO_MAX. A damaged
   file (a line without '=', a line too long, a bad value, a priority above the cap, more than 4 KB, not a regular file, or a
   result that does not validate) changes nothing. applied gets "key=value key=value" of what was taken (all of them numbers,
   none private). 1 = no file, 0 = applied, -1 = damaged (err says why, line number and key name only). */
#define AP_TUNE_PRIO_MAX 30
int ap_conf_load_tune(ap_conf *c, const char *path, char *ignored, size_t igcap, char *applied, size_t apcap, char *err, size_t errlen);
const char *const *ap_conf_tune_keys(void);
/* The second screen file (second_screen_path): written by the project that shows a second CarPlay picture, never by this one. Without
   it there is no second screen. Same form and same reading rules as the tuning overlay, but strict: only the keys of
   ap_conf_second_keys(), and alt_enable = yes needs the three cluster_ paths. 1 = no file (c unchanged), 0 = applied, -1 = damaged:
   nothing of it is taken and the second screen is off (err: line number and key name only). */
int ap_conf_load_second(ap_conf *c, const char *path, char *err, size_t errlen);
const char *const *ap_conf_second_keys(void);
#endif

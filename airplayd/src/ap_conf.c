/* SPDX-License-Identifier: GPL-3.0-or-later */
/* airplayd configuration parser, see ap_conf.h. */
#include "ap_conf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { K_STR, K_UINT, K_U64, K_BOOL };

typedef struct {
    const char *name;
    int kind;
    size_t off, size;
    unsigned long long min, max;
} key_def;

#define S(f) K_STR, offsetof(ap_conf, f), sizeof(((ap_conf *)0)->f), 0, 0
#define U(f, lo, hi) K_UINT, offsetof(ap_conf, f), sizeof(unsigned), lo, hi
#define B(f) K_BOOL, offsetof(ap_conf, f), sizeof(int), 0, 1
#define D(prefix, f) offsetof(ap_conf, prefix) + offsetof(ap_display_conf, f)
#define DU(prefix, f, lo, hi) K_UINT, D(prefix, f), sizeof(unsigned), lo, hi
#define DS(prefix, f) K_STR, D(prefix, f), sizeof(((ap_display_conf *)0)->f), 0, 0
#define DB(prefix, f) K_BOOL, D(prefix, f), sizeof(int), 0, 1

static const key_def KEYS[] = {
    {"log_path", S(log_path)},
    {"pid_path", S(pid_path)},
    {"log_cap_kb", U(log_cap_kb, 8, 128)},
    {"log_level", U(log_level, 0, 3)},
    {"log_floor_kb", U(log_floor_kb, 0, 65536)},
    {"stats_interval_s", U(stats_interval_s, 0, 3600)},
    {"listen_addr", S(listen_addr)},
    {"listen_if", S(listen_if)},
    {"wired_ipod_dev", S(wired_ipod_dev)},
    {"wired_fs_dir", S(wired_fs_dir)},
    {"wired_pps_dir", S(wired_pps_dir)},
    {"wired_quiet_s", U(wired_quiet_s, 1, 3600)},
    {"receiver_state_path", S(receiver_state_path)},
    {"heartbeat_path", S(heartbeat_path)},
    {"phone_gone_path", S(phone_gone_path)},
    {"peer_seen_path", S(peer_seen_path)},
    {"policy_path", S(policy_path)},
    {"phones_path", S(phones_path)},
    {"forget_pending_path", S(forget_pending_path)},
    {"err_path", S(err_path)},
    {"bt_release_path", S(bt_release_path)},
    {"bt_reopen_path", S(bt_reopen_path)},
    {"listen_port", U(listen_port, 1, 65535)},
    {"max_conns", U(max_conns, 1, 4)},
    {"body_max", U(body_max, 4096, 1048576)},
    {"idle_timeout_s", U(idle_timeout_s, 0, 3600)},
    {"gone_silence_s", U(gone_silence_s, 2, 3600)},
    {"gone_timing_miss", U(gone_timing_miss, 0, 100)},
    {"gone_after_events_s", U(gone_after_events_s, 0, 60)},
    {"setup_gone_s", U(setup_gone_s, 2, 60)},
    {"setup_gone_miss", U(setup_gone_miss, 0, 20)},
    {"events_lost_end_s", U(events_lost_end_s, 0, 60)},
    {"events_stall_s", U(events_stall_s, 0, 120)},
    {"events_silent_s", U(events_silent_s, 0, 120)},
    {"udp_rcvbuf", U(udp_rcvbuf, 0, 4194304)},
    {"ctl_port", U(ctl_port, 0, 65535)},
    {"event_port", U(event_port, 0, 65535)},
    {"timing_port", U(timing_port, 0, 65535)},
    {"keepalive_port", U(keepalive_port, 0, 65535)},
    {"screen_port", U(screen_port, 0, 65535)},
    {"alt_screen_port", U(alt_screen_port, 0, 65535)},
    {"audio_port_base", U(audio_port_base, 0, 65500)},
    {"data_port", U(data_port, 0, 65535)},
    {"allow_ephemeral_ports", B(allow_ephemeral_ports)},
    {"timing_burst", U(timing_burst, 1, 16)},
    {"timing_burst_gap_ms", U(timing_burst_gap_ms, 10, 5000)},
    {"timing_interval_ms", U(timing_interval_ms, 100, 60000)},
    {"prio_main", U(prio_main, 0, 63)},
    {"prio_video", U(prio_video, 0, 63)},
    {"prio_audio_writer", U(prio_audio_writer, 0, 63)},
    {"prio_audio_reader", U(prio_audio_reader, 0, 63)},
    {"prio_video_thread", U(prio_video_thread, 0, 63)},
    {"prio_cluster", U(prio_cluster, 0, 63)},
    {"prio_audio", U(prio_audio, 0, 63)},
    {"thread_stuck_s", U(thread_stuck_s, 2, 60)},
    {"thread_stuck_exit_s", U(thread_stuck_exit_s, 1, 300)},
    {"thread_stack_kb", U(thread_stack_kb, 64, 4096)},
    {"video_queue_kb", U(video_queue_kb, 128, 16384)},
    {"cluster_queue_kb", U(cluster_queue_kb, 32, 4096)},
    {"queue_max_age_ms", U(queue_max_age_ms, 0, 10000)},
    {"tune_path", S(tune_path)},
    {"stats_log_path", S(stats_log_path)},
    {"stats_log_kb", U(stats_log_kb, 8, 1024)},
    {"stats_log_interval_s", U(stats_log_interval_s, 1, 3600)},
    {"audio_latency_ms", U(audio_latency_ms, 0, 1000)},
    {"audio_jitter_ms", U(audio_jitter_ms, 0, 5000)},
    {"alt_audio_min_ms", U(alt_audio_min_ms, 0, 500)},
    {"call_audio_min_ms", U(call_audio_min_ms, 0, 500)},
    {"music_servo_max_ppm", U(music_servo_max_ppm, 0, 10000)},
    {"pi_file", S(pi_file)},
    {"pk_file", S(pk_file)},
    {"ltsk_file", S(ltsk_file)},
    {"peers_file", S(peers_file)},
    {"setup_code", S(setup_code)},
    {"auth_signer", S(auth_signer)},
    {"mfi_device", S(mfi_device)},
    {"mfi_addr", U(mfi_addr, 1, 127)},
    {"bt_phone_path", S(bt_phone_path)},
    {"pair_window_s", U(pair_window_s, 10, 3600)},
    {"preverify_timeout_s", U(preverify_timeout_s, 0, 600)},
    {"auth_setup_gap_s", U(auth_setup_gap_s, 0, 600)},
    {"mfi_cert_prefetch", B(mfi_cert_prefetch)},
    {"feature_iap_channel", B(feature_iap_channel)},
    {"iap2_session", B(iap2_session)},
    {"iap2_session_port", U(iap2_session_port, 1, 65535)},
    {"feature_view_areas", B(feature_view_areas)},
    {"request_ui_on_record", B(request_ui_on_record)},
    {"name", S(name)},
    {"model", S(model)},
    {"manufacturer", S(manufacturer)},
    {"device_id", S(device_id)},
    {"bt_id", S(bt_id)},
    {"source_version", S(source_version)},
    {"firmware_revision", S(firmware_revision)},
    {"hardware_revision", S(hardware_revision)},
    {"features", K_U64, offsetof(ap_conf, features), sizeof(uint64_t), 0, 0},
    {"status_flags", U(status_flags, 0, 0xffffffffu)},
    {"audio_rate", U(audio_rate, 44100, 48000)},
    {"night_mode", B(night_mode)},
    {"right_hand_drive", B(right_hand_drive)},
    {"keepalive_low_power", B(keepalive_low_power)},
    {"keepalive_stats_as_body", B(keepalive_stats_as_body)},
    {"info_pk", B(info_pk)},
    {"hevc", B(hevc)},
    {"audio_disable", B(audio_disable)},
    {"hid_touch", B(hid_touch)},
    {"hid_knob", B(hid_knob)},
    {"hid_media", B(hid_media)},
    {"hid_telephony", B(hid_telephony)},
    {"main_uuid", DS(main, uuid)},
    {"main_width", DU(main, width, 64, 4096)},
    {"main_height", DU(main, height, 64, 4096)},
    {"main_width_mm", DU(main, width_mm, 1, 2000)},
    {"main_height_mm", DU(main, height_mm, 1, 2000)},
    {"main_fps", DU(main, fps, 1, 60)},
    {"main_primary_input", DU(main, primary_input, 0, 255)},
    {"main_features", DU(main, features, 0, 255)},
    {"alt_enable", DB(alt, enable)},
    {"alt_uuid", DS(alt, uuid)},
    {"alt_url", DS(alt, url)},
    {"alt_width", DU(alt, width, 64, 4096)},
    {"alt_height", DU(alt, height, 64, 4096)},
    {"alt_width_mm", DU(alt, width_mm, 1, 2000)},
    {"alt_height_mm", DU(alt, height_mm, 1, 2000)},
    {"alt_fps", DU(alt, fps, 1, 60)},
    {"second_screen_path", S(second_screen_path)},
    {"alt_primary_input", DU(alt, primary_input, 0, 255)},
    {"alt_features", DU(alt, features, 0, 255)},
    {"alt_safe_x", DU(alt, safe_x, 0, 4096)},
    {"alt_safe_y", DU(alt, safe_y, 0, 4096)},
    {"alt_safe_w", DU(alt, safe_w, 0, 4096)},
    {"alt_safe_h", DU(alt, safe_h, 0, 4096)},
    {"alt_keyframe_frames", U(alt_keyframe_frames, 0, 600)},
    {"main_keyframe_frames", U(main_keyframe_frames, 0, 600)},
    {"video_backend", S(video_backend)},
    {"video_file", S(video_file)},
    {"video_kd_lib", S(video_kd_lib)},
    {"video_nvss_lib", S(video_nvss_lib)},
    {"video_layer", U(video_layer, 0, 255)},
    {"video_output_device", U(video_output_device, 0, 1)},
    {"video_rect_x", U(video_rect_x, 0, 4096)},
    {"video_rect_y", U(video_rect_y, 0, 4096)},
    {"video_rect_w", U(video_rect_w, 0, 4096)},
    {"video_rect_h", U(video_rect_h, 0, 4096)},
    {"video_fps", U(video_fps, 0, 60)},
    {"video_dmdt", B(video_dmdt)},
    {"video_dmdt_ctx", U(video_dmdt_ctx, 0, 255)},
    {"video_dmdt_restore_ctx", U(video_dmdt_restore_ctx, 0, 255)},
    {"video_dmdt_path", S(video_dmdt_path)},
    {"video_max_record_kb", U(video_max_record_kb, 64, 16384)},
    {"video_busy_retry_ms", U(video_busy_retry_ms, 100, 60000)},
    {"keyframe_min_ms", U(keyframe_min_ms, 100, 60000)},
    {"cluster_enable", B(cluster_enable)},
    {"cluster_create_ring", B(cluster_create_ring)},
    {"cluster_src_dir", S(cluster_src_dir)},
    {"cluster_ring_path", S(cluster_ring_path)},
    {"cluster_idr_path", S(cluster_idr_path)},
    {"cluster_retake_ms", U(cluster_retake_ms, 200, 60000)},
    {"cluster_owner_idle_ms", U(cluster_owner_idle_ms, 200, 600000)},
    {"audio_sink", S(audio_sink)},
    {"audio_wav_dir", S(audio_wav_dir)},
    {"audio_opus_rtp_clock", U(audio_opus_rtp_clock, 0, 48000)},
    {"audio_strict_seq", B(audio_strict_seq)},
    {"nvaudio_lib", S(nvaudio_lib)},
    {"nvaudio_media", S(nvaudio_media)},
    {"nvaudio_alert", S(nvaudio_alert)},
    {"nvaudio_telephony", S(nvaudio_telephony)},
    {"nvaudio_speech", S(nvaudio_speech)},
    {"nvaudio_mic", S(nvaudio_mic)},
    {"nvaudio_format", S(nvaudio_format)},
    {"oem_icon_label", S(oem_icon_label)},
    {"oem_icon_file", S(oem_icon_file)},
    {"mic_source", S(mic_source)},
    {"mic_wav", S(mic_wav)},
    {"hmi_session_path", S(hmi_session_path)},
    {"hmi_request_path", S(hmi_request_path)},
    {"hmi_hint_path", S(hmi_hint_path)},
    {"hmi_nudge_port", U(hmi_nudge_port, 0, 65535)},
    {"hmi_refresh_ms", U(hmi_refresh_ms, 500, 5000)},
    {"hmi_disconnect_hold_s", U(hmi_disconnect_hold_s, 0, 3600)},
    {"bt_reopen_after_session_s", U(bt_reopen_after_session_s, 0, 600)},
    {"hmi_audio_port", U(hmi_audio_port, 0, 65535)},
    {"duck_relay", B(duck_relay)},
    {"duck_mode", S(duck_mode)},
    {"duck_soft_level", U(duck_soft_level, 5, 100)},
    {"duck_soft_max_ms", U(duck_soft_max_ms, 1000, 600000)},
    {"test_hooks", B(test_hooks)},
    {"test_stall_thread", S(test_stall_thread)},
    {"test_stall_ms", U(test_stall_ms, 0, 600000)},
};

static void seterr(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void seterr(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;
    if (!err || !n)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

void ap_conf_defaults(ap_conf *c)
{
    memset(c, 0, sizeof *c);
    strcpy(c->log_path, "/mnt/ota/wlcp/logs/airplayd.log");
    strcpy(c->pid_path, "/ramdisk/wlcp/airplayd.pid");
    c->log_cap_kb = 64;
    c->log_level = 2;
    c->log_floor_kb = 1024;
    c->stats_interval_s = 30;
    c->listen_addr[0] = 0;      /* the address of listen_if */
    strcpy(c->listen_if, "uap0");
    strcpy(c->wired_ipod_dev, "/dev/ipod0");
    strcpy(c->wired_fs_dir, "/fs");
    strcpy(c->wired_pps_dir, "/ramdisk/pps/device");
    c->wired_quiet_s = 6;       /* as wlcpd's start_wired_quiet_ms (V5-7: was 10) */
    strcpy(c->receiver_state_path, "/ramdisk/wlcp/receiver-state");
    strcpy(c->heartbeat_path, "/ramdisk/wlcp/airplayd.hb");
    strcpy(c->phone_gone_path, "/ramdisk/wlcp/phone-gone");
    strcpy(c->peer_seen_path, "/ramdisk/wlcp/peer-seen");
    strcpy(c->policy_path, "/ramdisk/wlcp/policy");
    strcpy(c->phones_path, "/mnt/persist/wlcp/phones");
    strcpy(c->forget_pending_path, "/mnt/persist/wlcp/forget.pending");
    strcpy(c->err_path, "/ramdisk/wlcp/airplayd.err");
    strcpy(c->bt_release_path, "/ramdisk/wlcp/bt-release");
    strcpy(c->bt_reopen_path, "/ramdisk/wlcp/bt-reopen");
    c->listen_port = 5000;
    c->max_conns = 2;
    /* one iAPSendMessage carries a whole iAP2 packet (up to 65 535 B) plus plist and header: 64 KB was too small for a phone with a long
       call list (another receiver uses 512 KB) */
    c->body_max = 524288;
    c->iap2_session_port = 57343; /* wlcpd's TCP listener on 127.0.0.1 (IPC.md "In-session iAP2 link") */
    c->udp_rcvbuf = 786432; /* the phone sends audio in bursts: default buffers lost packets (seen on another receiver) */
    c->idle_timeout_s = 30;
    c->gone_silence_s = 15;   /* review 2026-11-28: above the ~10 s keep-alive period of keepAliveLowPower */
    c->gone_timing_miss = 3;
    c->gone_after_events_s = 3; /* visit 6 live drive (2026-12-04): the phone closed the event channel at 53.8 s, we noticed at 68.9 s */
    c->setup_gone_s = 4;        /* car 2026-12-17: the phone gave up a first session after SETUP, we noticed ~9 s later */
    c->setup_gone_miss = 0;     /* off by default (review 2026-12-17): the dnsmasq fix of wlcp-guard removes the main trigger */
    c->events_lost_end_s = 3;   /* issue #11 tester 2026-12-16: touch and the cluster map froze while the picture and audio went on */
    c->events_stall_s = 10;
    c->events_silent_s = 15;    /* in 319 statistics lines of all car logs the phone was never more than one answer behind, but in the failure */
    /* the phone-facing ports, IPC.md "Ports": the hotspot firewall opens exactly these */
    c->event_port = 5001;
    c->screen_port = 6030;
    c->alt_screen_port = 6031;
    c->data_port = 7001;
    c->keepalive_port = 6020;
    c->timing_port = 7010;
    c->audio_port_base = 7070;  /* 100: 7070/7071, 101: 7072/7073, 102: 7074/7075 (data/control) */
    c->timing_burst = 8;
    c->timing_burst_gap_ms = 250;
    c->timing_interval_ms = 3000;
    /* The factory receiver's values (dio_manager.json) are 10 for its loop, 17 (SCREEN_RECEIVER_THREAD_PRIO) and 18
       (AUDIO_RECEIVER_THREAD_PRIO). The owner's choice (2026-11-22): control loop, main screen and cluster at 13, the audio
       thread and the libnvaudio writer / microphone reader at 18 (a 0 writer / reader key = prio_audio); prio_video is unused.
       Every value can be changed in the tuning overlay without a card (tune_path, at most AP_TUNE_PRIO_MAX there). */
    c->prio_video = 0;
    c->prio_main = 13;
    c->prio_video_thread = 13;
    c->prio_cluster = 13;
    c->prio_audio = 18;
    c->prio_audio_writer = 18;
    c->prio_audio_reader = 18;
    c->thread_stuck_s = 5;
    c->thread_stuck_exit_s = 10;
    c->thread_stack_kb = 256;
    c->video_queue_kb = 512;
    c->cluster_queue_kb = 128;
    c->queue_max_age_ms = 250;
    strcpy(c->tune_path, "/mnt/persist/wlcp/airplayd-tune.conf");
    strcpy(c->stats_log_path, "/mnt/ota/wlcp/logs/airplayd-stats.log");
    c->stats_log_kb = 16;
    c->stats_log_interval_s = 10;
    strcpy(c->pi_file, "/mnt/app/wlcp/pairing/pi");
    strcpy(c->pk_file, "/mnt/app/wlcp/pairing/pk.hex");
    strcpy(c->ltsk_file, "/mnt/app/wlcp/pairing/ltsk");
    strcpy(c->peers_file, "/mnt/app/wlcp/pairing/peers");
    strcpy(c->setup_code, "3939");
#ifdef __QNX__
    strcpy(c->auth_signer, "mfi");
#else
    strcpy(c->auth_signer, "none");
#endif
    strcpy(c->mfi_device, "/dev/i2c8");
    c->mfi_addr = 0x11;
    strcpy(c->bt_phone_path, "/ramdisk/wlcp/bt-phone");
    c->pair_window_s = 120;
    c->preverify_timeout_s = 10;
    c->auth_setup_gap_s = 5;
    c->mfi_cert_prefetch = 1;
    strcpy(c->name, "airplayd");
    strcpy(c->model, "MHI2-WCP");
    strcpy(c->manufacturer, "airplayd");
    strcpy(c->device_id, "00:00:00:00:00:00");
    strcpy(c->source_version, "950.7.1");
    c->features = 0x6144540380ull;   /* LIVI CARPLAY_FEATURES: TXT "0x44540380,0x61" */
    c->status_flags = 4;
    c->audio_rate = 48000;
    c->keepalive_low_power = 1;
    c->hid_touch = c->hid_knob = c->hid_media = c->hid_telephony = 1;
    c->main.enable = 1;
    strcpy(c->main.uuid, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01");
    /* the main display as the working wireless receiver for this unit family announces it (WCP_WIDTH 1264,
       WCP_HEIGHT 640, 210 x 106 mm); set main_* to the unit's own values when they are known */
    c->main.width = 1264;
    c->main.height = 640;
    c->main.width_mm = 210;
    c->main.height_mm = 106;
    c->main.fps = 30;
    c->main.primary_input = 3;
    c->main.features = 0x0a;
    c->alt.enable = 0; /* no second screen; the project that shows one switches it on (ap_conf_load_second) */
    strcpy(c->second_screen_path, "/mnt/persist/wlcp/second-screen.conf");
    strcpy(c->alt.uuid, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b02");
    strcpy(c->alt.url, "maps:/car/instrumentcluster/map");
    c->alt.width = 800;
    c->alt.height = 480;
    c->alt.width_mm = 240;
    c->alt.height_mm = 144;
    c->alt.fps = 40;
    c->alt.primary_input = 3;
    c->alt.features = 0x02;
    c->ctl_port = 57344;
#ifdef __QNX__
    strcpy(c->video_backend, "nvss");
#else
    strcpy(c->video_backend, "none");
#endif
    /* no libnvaudio until its ABI was seen to work on the unit (review A-K2): audio_sink = nvaudio and mic_source = nvaudio
       are switched on in the configuration (airplayd.conf.example) */
    strcpy(c->audio_sink, "none");
    strcpy(c->mic_source, "none");
    c->video_layer = 59;
    c->video_dmdt_ctx = 95;
    c->video_max_record_kb = 2048;
    c->video_busy_retry_ms = 1000;
    c->keyframe_min_ms = 1000;
    c->cluster_enable = 1;
    c->cluster_retake_ms = 1000;
    c->cluster_owner_idle_ms = 30000; /* visit 6: 5000 handed the cluster back during the phone's main-screen setup */
    c->audio_opus_rtp_clock = 48000;
    c->music_servo_max_ppm = 3000; /* visit 6 live drive (2026-12-04): rate servo of stream 102 */
    c->alt_audio_min_ms = 150; /* visit 6 live drive (2026-12-04): the phone's 80 ms gave 6-33 underruns per voice prompt */
    c->call_audio_min_ms = 100; /* car visit 2026-12-11: a call shrank 80 -> 40 ms and then lost 5-10 packets per 10 s (1.3 %) */
    strcpy(c->nvaudio_lib, "/mnt/app/armle/usr/lib/libnvaudio.so");
    strcpy(c->nvaudio_media, "MPL5");
    strcpy(c->nvaudio_alert, "ANN3");
    strcpy(c->nvaudio_telephony, "TEL2");
    strcpy(c->nvaudio_speech, "ANN4");
    strcpy(c->nvaudio_mic, "MIC2");
    strcpy(c->nvaudio_format, "auto");
    strcpy(c->hmi_session_path, "/ramdisk/wlcp/hmi/session");
    strcpy(c->hmi_request_path, "/ramdisk/wlcp/hmi/request");
    strcpy(c->hmi_hint_path, "/ramdisk/wlcp/hmi-hint");
    c->hmi_nudge_port = 57343;
    c->hmi_refresh_ms = 2000;
    c->hmi_disconnect_hold_s = 30;
    c->bt_reopen_after_session_s = 5;
    c->hmi_audio_port = 57345;
    c->duck_relay = 1;
    strcpy(c->duck_mode, "soft");
    c->duck_soft_level = 25;
    c->duck_soft_max_ms = 20000;
}

int ap_conf_duck_mode(const ap_conf *c)
{
    if (!c->duck_relay || !strcmp(c->duck_mode, "off"))
        return AP_DUCK_OFF;
    return !strcmp(c->duck_mode, "factory") ? AP_DUCK_FACTORY : AP_DUCK_SOFT;
}

const char *ap_duck_mode_name(int mode) { return mode == AP_DUCK_SOFT ? "soft" : mode == AP_DUCK_FACTORY ? "factory" : "off"; }

static int parse_ull(const char *v, unsigned long long *out)
{
    unsigned long long x = 0;
    int base = 10;
    const char *p = v;
    if (!*p)
        return -1;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
        if (!*p)
            return -1;
    }
    for (; *p; p++) {
        unsigned d;
        if (*p >= '0' && *p <= '9')
            d = (unsigned)(*p - '0');
        else if (base == 16 && *p >= 'a' && *p <= 'f')
            d = (unsigned)(*p - 'a' + 10);
        else if (base == 16 && *p >= 'A' && *p <= 'F')
            d = (unsigned)(*p - 'A' + 10);
        else
            return -1;
        if (x > (~0ull - d) / (unsigned)base)
            return -1;
        x = x * (unsigned)base + d;
    }
    *out = x;
    return 0;
}

int ap_conf_set(ap_conf *c, const char *key, const char *val, char *err, size_t errlen)
{
    size_t i;
    for (i = 0; i < sizeof KEYS / sizeof KEYS[0]; i++) {
        const key_def *k = &KEYS[i];
        char *dst = (char *)c + k->off;
        unsigned long long x;
        if (strcmp(k->name, key))
            continue;
        switch (k->kind) {
        case K_STR:
            if (strlen(val) >= k->size) {
                seterr(err, errlen, "%s: value too long", key);
                return -1;
            }
            strcpy(dst, val);
            return 0;
        case K_BOOL:
            if (!strcmp(val, "yes") || !strcmp(val, "1") || !strcmp(val, "true"))
                *(int *)(void *)dst = 1;
            else if (!strcmp(val, "no") || !strcmp(val, "0") || !strcmp(val, "false"))
                *(int *)(void *)dst = 0;
            else {
                seterr(err, errlen, "%s: expected yes or no", key);
                return -1;
            }
            return 0;
        case K_UINT:
            if (parse_ull(val, &x) || x < k->min || x > k->max) {
                seterr(err, errlen, "%s: expected a number %llu..%llu", key, k->min, k->max);
                return -1;
            }
            *(unsigned *)(void *)dst = (unsigned)x;
            return 0;
        case K_U64:
            if (parse_ull(val, &x)) {
                seterr(err, errlen, "%s: expected a number", key);
                return -1;
            }
            *(uint64_t *)(void *)dst = (uint64_t)x;
            return 0;
        default:
            break;
        }
    }
    seterr(err, errlen, "unknown key %s", key);
    return -1;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

int ap_conf_load(ap_conf *c, const char *path, char *err, size_t errlen)
{
    FILE *f = fopen(path, "r");
    char line[512];
    unsigned ln = 0;
    if (!f) {
        seterr(err, errlen, "cannot open %s", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *k, *v, *eq;
        char e2[160];
        size_t n;
        ln++;
        if (!strchr(line, '\n') && !feof(f)) {
            seterr(err, errlen, "line %u too long", ln);
            fclose(f);
            return -1;
        }
        k = trim(line);
        if (!*k || *k == '#')
            continue;
        eq = strchr(k, '=');
        if (!eq) {
            seterr(err, errlen, "line %u: expected key = value", ln);
            fclose(f);
            return -1;
        }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        n = strlen(v);
        if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
            v[n - 1] = 0;
            v++;
        }
        if (ap_conf_set(c, k, v, e2, sizeof e2)) {
            seterr(err, errlen, "line %u: %s", ln, e2);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

static const char *const TUNE_KEYS[] = {"prio_main",      "prio_video_thread", "prio_cluster",    "prio_audio",
                                         "prio_audio_writer", "prio_audio_reader", "audio_latency_ms", "audio_jitter_ms",
                                         "alt_audio_min_ms", "call_audio_min_ms", "music_servo_max_ppm",
                                         "keyframe_min_ms", "alt_keyframe_frames", "queue_max_age_ms",
                                         "main_keyframe_frames", "main_fps", "alt_fps", "cluster_owner_idle_ms",
                                         "duck_soft_level", "duck_soft_max_ms", "duck_mode", NULL};

const char *const *ap_conf_tune_keys(void) { return TUNE_KEYS; }

/* what the second screen file may set: the display the phone is told about and where its picture goes, nothing of the main screen */
static const char *const SECOND_KEYS[] = {"alt_enable", "alt_uuid", "alt_url", "alt_width", "alt_height", "alt_width_mm", "alt_height_mm",
                                           "alt_fps", "alt_primary_input", "alt_features", "alt_safe_x", "alt_safe_y", "alt_safe_w",
                                           "alt_safe_h", "alt_keyframe_frames", "cluster_src_dir", "cluster_ring_path",
                                           "cluster_idr_path", "cluster_retake_ms", "cluster_owner_idle_ms", NULL};
/* keys of an older version still in such files: skipped, the file stays good (the scale of the second screen, removed: iOS ignores
   the declared physical size, car 2026-12-23) */
static const char *const SECOND_RETIRED[] = {"alt_scale_path", NULL};

const char *const *ap_conf_second_keys(void) { return SECOND_KEYS; }

static int key_in(const char *const *keys, const char *k)
{
    size_t i;
    for (i = 0; keys[i]; i++)
        if (!strcmp(keys[i], k))
            return 1;
    return 0;
}

/* one overlay file, see ap_conf_load_tune and ap_conf_load_second (ap_conf.h); strict: a key that is not in keys is an error */
static int overlay_load(ap_conf *c, const char *path, const char *const *keys, int strict, int (*check)(const ap_conf *, char *, size_t),
                        char *ignored, size_t igcap, char *applied, size_t apcap, char *err, size_t errlen)
{
    FILE *f;
    char line[512];
    unsigned ln = 0;
    size_t total = 0, ig = 0, ap = 0;
    ap_conf *t;
    int r = -1, fd;
    struct stat sb;
    if (ignored && igcap)
        ignored[0] = 0;
    if (applied && apcap)
        applied[0] = 0;
    if (!path || !path[0])
        return 1;
    fd = open(path, O_RDONLY | O_NONBLOCK); /* a FIFO without a writer would block a plain open */
    if (fd < 0) {
        if (!strict || errno == ENOENT)
            return 1;
        seterr(err, errlen, "%s", "cannot open it"); /* it is there: not the same as no file */
        return -1;
    }
    if (fstat(fd, &sb) || !S_ISREG(sb.st_mode)) {
        close(fd);
        seterr(err, errlen, "%s", "not a regular file");
        return -1;
    }
    if (!(f = fdopen(fd, "r"))) {
        close(fd);
        seterr(err, errlen, "%s", "cannot read it");
        return -1;
    }
    t = malloc(sizeof *t);
    if (!t) {
        fclose(f);
        seterr(err, errlen, "%s", "out of memory");
        return -1;
    }
    *t = *c;
    while (fgets(line, sizeof line, f)) {
        char *k, *v, *eq;
        char e2[160];
        size_t n = strlen(line);
        ln++;
        total += n;
        if (total > 4096) {
            seterr(err, errlen, "%s", "file larger than 4 KB");
            goto out;
        }
        if (!strchr(line, '\n') && !feof(f)) {
            seterr(err, errlen, "line %u too long", ln);
            goto out;
        }
        k = trim(line);
        if (!*k || *k == '#')
            continue;
        eq = strchr(k, '=');
        if (!eq) {
            seterr(err, errlen, "line %u: expected key = value", ln);
            goto out;
        }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        n = strlen(v);
        if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
            v[n - 1] = 0;
            v++;
        }
        if (!key_in(keys, k)) { /* named, never its value; a name with odd bytes is cut at the first one */
            size_t j;
            if (strict && key_in(SECOND_RETIRED, k))
                continue;
            if (strict) {
                seterr(err, errlen, "line %u: a key that does not belong there", ln);
                goto out;
            }
            if (ignored && ig + 2 < igcap) {
                if (ig)
                    ignored[ig++] = ',';
                for (j = 0; k[j] && ig + 1 < igcap && j < 32; j++)
                    ignored[ig++] = (k[j] > ' ' && k[j] < 127) ? k[j] : '?';
                ignored[ig] = 0;
            }
            continue;
        }
        if (ap_conf_set(t, k, v, e2, sizeof e2)) {
            seterr(err, errlen, "line %u: %s", ln, e2);
            goto out;
        }
        if (!strncmp(k, "prio_", 5)) {
            char *e3;
            unsigned long pv = strtoul(v, &e3, 10);
            if (pv > AP_TUNE_PRIO_MAX) {
                seterr(err, errlen, "line %u: %s: at most %d in the tuning overlay", ln, k, AP_TUNE_PRIO_MAX);
                goto out;
            }
        }
        if (applied && ap + 2 < apcap) {
            int w = snprintf(applied + ap, apcap - ap, "%s%s=%s", ap ? " " : "", k, v);
            if (w > 0)
                ap = ap + (size_t)w < apcap ? ap + (size_t)w : apcap - 1;
        }
    }
    if (ferror(f)) {
        seterr(err, errlen, "%s", "read error");
        goto out;
    }
    if (ap_conf_validate(t, err, errlen) || (check && check(t, err, errlen)))
        goto out;
    *c = *t;
    r = 0;
out:
    fclose(f);
    memset(t, 0, sizeof *t);
    free(t);
    return r;
}

int ap_conf_load_tune(ap_conf *c, const char *path, char *ignored, size_t igcap, char *applied, size_t apcap, char *err, size_t errlen)
{
    return overlay_load(c, path, TUNE_KEYS, 0, NULL, ignored, igcap, applied, apcap, err, errlen);
}

static int second_check(const ap_conf *c, char *err, size_t errlen)
{
    if (c->alt.enable && (!c->cluster_src_dir[0] || !c->cluster_ring_path[0] || !c->cluster_idr_path[0])) {
        seterr(err, errlen, "%s", "alt_enable = yes needs cluster_src_dir, cluster_ring_path and cluster_idr_path");
        return -1;
    }
    return 0;
}

int ap_conf_load_second(ap_conf *c, const char *path, char *err, size_t errlen)
{
    int r = overlay_load(c, path, SECOND_KEYS, 1, second_check, NULL, 0, NULL, 0, err, errlen);
    if (r < 0)
        c->alt.enable = 0;
    return r;
}

static int path_ok(const char *p)
{
    return p[0] == '/' && !strstr(p, "/../") && !strstr(p, "/./");
}

static int ipv4_ok(const char *a)
{
    unsigned v[4], i;
    char tail;
    if (sscanf(a, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &tail) != 4)
        return 0;
    for (i = 0; i < 4; i++)
        if (v[i] > 255)
            return 0;
    return 1;
}

static int uuid_ok(const char *u)
{
    size_t i;
    if (strlen(u) != 36)
        return 0;
    for (i = 0; i < 36; i++) {
        int dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? u[i] != '-' : !strchr("0123456789abcdefABCDEF", u[i]))
            return 0;
    }
    return 1;
}

/* the phone-facing ports: fixed unless allow_ephemeral_ports; no two sockets of one protocol on the same port (the loopback UDP
   ports included: a wildcard bind of the same port would fail or steal their datagrams) */
static int ports_ok(const ap_conf *c, char *err, size_t errlen)
{
    const unsigned fixed[] = {c->event_port, c->screen_port, c->alt_screen_port, c->data_port, c->keepalive_port, c->timing_port,
                              c->audio_port_base};
    const char *fixed_n[] = {"event_port", "screen_port", "alt_screen_port", "data_port", "keepalive_port", "timing_port",
                             "audio_port_base"};
    unsigned tcp[5], udp[11];
    const char *tcp_n[5], *udp_n[11];
    size_t i, j, nt = 0, nu = 0;
    for (i = 0; i < sizeof fixed / sizeof fixed[0]; i++)
        if (!fixed[i] && !c->allow_ephemeral_ports) {
            seterr(err, errlen, "%s = 0 (any free port) needs allow_ephemeral_ports = yes (host tests only): the hotspot firewall "
                   "opens fixed ports", fixed_n[i]);
            return -1;
        }
#define T(v, n) do { if (v) { tcp[nt] = (v); tcp_n[nt++] = (n); } } while (0)
#define UD(v, n) do { if (v) { udp[nu] = (v); udp_n[nu++] = (n); } } while (0)
    T(c->listen_port, "listen_port");
    T(c->event_port, "event_port");
    T(c->screen_port, "screen_port");
    T(c->alt_screen_port, "alt_screen_port");
    T(c->data_port, "data_port");
    UD(c->timing_port, "timing_port");
    UD(c->keepalive_port, "keepalive_port");
    UD(c->ctl_port, "ctl_port");
    UD(c->hmi_nudge_port, "hmi_nudge_port");
    UD(c->hmi_audio_port, "hmi_audio_port");
    if (c->audio_port_base)
        for (i = 0; i < 6; i++) {
            udp[nu] = c->audio_port_base + (unsigned)i;
            udp_n[nu++] = "audio_port_base .. + 5";
        }
#undef T
#undef UD
    for (i = 0; i < nt; i++)
        for (j = i + 1; j < nt; j++)
            if (tcp[i] == tcp[j]) {
                seterr(err, errlen, "TCP ports: %s and %s are the same", tcp_n[i], tcp_n[j]);
                return -1;
            }
    for (i = 0; i < nu; i++)
        for (j = i + 1; j < nu; j++)
            if (udp[i] == udp[j]) {
                seterr(err, errlen, "UDP ports: %s and %s overlap", udp_n[i], udp_n[j]);
                return -1;
            }
    return 0;
}

int ap_conf_validate(const ap_conf *c, char *err, size_t errlen)
{
    const char *paths[] = {c->log_path, c->pid_path, c->pi_file, c->pk_file, c->ltsk_file, c->peers_file};
    const char *names[] = {"log_path", "pid_path", "pi_file", "pk_file", "ltsk_file", "peers_file"};
    size_t i;
    for (i = 0; i < 6; i++)
        if (!path_ok(paths[i])) {
            seterr(err, errlen, "%s: absolute path without . or .. expected", names[i]);
            return -1;
        }
    if (strcmp(c->auth_signer, "none") && strcmp(c->auth_signer, "fake") && strcmp(c->auth_signer, "mfi")) {
        seterr(err, errlen, "%s", "auth_signer: none | fake | mfi");
        return -1;
    }
    if (!strcmp(c->listen_addr, "0.0.0.0") || (c->listen_addr[0] && !ipv4_ok(c->listen_addr))) {
        seterr(err, errlen, "%s", "listen_addr: empty (the address of listen_if) or one IPv4 address, never 0.0.0.0");
        return -1;
    }
    if (!c->listen_addr[0] && !c->listen_if[0]) {
        seterr(err, errlen, "%s", "listen_if must not be empty when listen_addr is empty");
        return -1;
    }
    if (!c->bt_phone_path[0] && !c->test_hooks) {
        seterr(err, errlen, "%s", "bt_phone_path = \"\" (pairing not bound to the Bluetooth phone) needs test_hooks = yes");
        return -1;
    }
    if (!strcmp(c->auth_signer, "fake") && !c->test_hooks) {
        seterr(err, errlen, "%s", "auth_signer = fake needs test_hooks = yes (host tests only)");
        return -1;
    }
    if (strlen(c->setup_code) < 1 || !c->name[0] || !c->device_id[0] || !c->source_version[0]) {
        seterr(err, errlen, "%s", "setup_code, name, device_id and source_version must not be empty");
        return -1;
    }
    if (!uuid_ok(c->main.uuid) || (c->alt.enable && !uuid_ok(c->alt.uuid))) {
        seterr(err, errlen, "%s", "main_uuid / alt_uuid: UUID expected");
        return -1;
    }
    {
        const ap_display_conf *dp[] = {&c->main, &c->alt};
        const char *dn[] = {"main", "alt"};
        for (i = 0; i < 2; i++) {
            const ap_display_conf *d = dp[i];
            if (!d->safe_w != !d->safe_h || (d->safe_w && (d->safe_x + d->safe_w > d->width || d->safe_y + d->safe_h > d->height))) {
                seterr(err, errlen, "%s_safe_*: w and h both 0 (no view areas) or a rectangle inside %s_width x %s_height", dn[i], dn[i],
                       dn[i]);
                return -1;
            }
        }
    }
    if (c->audio_rate != 44100 && c->audio_rate != 48000) {
        seterr(err, errlen, "%s", "audio_rate: 44100 or 48000");
        return -1;
    }
    {   /* optional paths: empty or absolute */
        const char *op[] = {c->video_file, c->video_kd_lib, c->video_nvss_lib, c->video_dmdt_path, c->cluster_src_dir,
                            c->cluster_ring_path, c->cluster_idr_path, c->audio_wav_dir, c->nvaudio_lib, c->mic_wav,
                            c->hmi_session_path, c->hmi_request_path, c->hmi_hint_path, c->wired_ipod_dev, c->wired_fs_dir,
                            c->wired_pps_dir, c->receiver_state_path, c->bt_phone_path, c->heartbeat_path, c->phone_gone_path,
                            c->bt_release_path, c->bt_reopen_path, c->peer_seen_path, c->policy_path, c->phones_path,
                            c->forget_pending_path, c->err_path, c->tune_path, c->stats_log_path, c->second_screen_path};
        const char *on[] = {"video_file", "video_kd_lib", "video_nvss_lib", "video_dmdt_path", "cluster_src_dir",
                            "cluster_ring_path", "cluster_idr_path", "audio_wav_dir", "nvaudio_lib", "mic_wav",
                            "hmi_session_path", "hmi_request_path", "hmi_hint_path", "wired_ipod_dev", "wired_fs_dir",
                            "wired_pps_dir", "receiver_state_path", "bt_phone_path", "heartbeat_path", "phone_gone_path",
                            "bt_release_path", "bt_reopen_path", "peer_seen_path", "policy_path", "phones_path",
                            "forget_pending_path", "err_path", "tune_path", "stats_log_path", "second_screen_path"};
        for (i = 0; i < sizeof op / sizeof op[0]; i++)
            if (op[i][0] && !path_ok(op[i])) {
                seterr(err, errlen, "%s: absolute path without . or .. expected", on[i]);
                return -1;
            }
    }
    if (strcmp(c->video_backend, "nvss") && strcmp(c->video_backend, "file") && strcmp(c->video_backend, "none")) {
        seterr(err, errlen, "%s", "video_backend: nvss | file | none");
        return -1;
    }
    if (!strcmp(c->video_backend, "file") && !c->video_file[0]) {
        seterr(err, errlen, "%s", "video_backend = file needs video_file");
        return -1;
    }
    if (strcmp(c->audio_sink, "nvaudio") && strcmp(c->audio_sink, "wav") && strcmp(c->audio_sink, "none")) {
        seterr(err, errlen, "%s", "audio_sink: nvaudio | wav | none");
        return -1;
    }
    if (!strcmp(c->audio_sink, "wav") && !c->audio_wav_dir[0]) {
        seterr(err, errlen, "%s", "audio_sink = wav needs audio_wav_dir");
        return -1;
    }
    if (strcmp(c->mic_source, "nvaudio") && strcmp(c->mic_source, "wav") && strcmp(c->mic_source, "none")) {
        seterr(err, errlen, "%s", "mic_source: nvaudio | wav | none");
        return -1;
    }
    if (!strcmp(c->mic_source, "wav") && !c->mic_wav[0]) {
        seterr(err, errlen, "%s", "mic_source = wav needs mic_wav");
        return -1;
    }
    if (!c->nvaudio_media[0] || !c->nvaudio_alert[0] || !c->nvaudio_telephony[0] || !c->nvaudio_speech[0] || !c->nvaudio_mic[0]) {
        seterr(err, errlen, "%s", "nvaudio_media, _alert, _telephony, _speech and _mic must not be empty");
        return -1;
    }
    if (strcmp(c->nvaudio_format, "auto") && strcmp(c->nvaudio_format, "lib") && strcmp(c->nvaudio_format, "source") &&
        strcmp(c->nvaudio_format, "wide") && strcmp(c->nvaudio_format, "wide24")) {
        seterr(err, errlen, "%s", "nvaudio_format: auto | lib | source | wide | wide24");
        return -1;
    }
    if (strcmp(c->duck_mode, "soft") && strcmp(c->duck_mode, "factory") && strcmp(c->duck_mode, "off")) {
        seterr(err, errlen, "%s", "duck_mode: soft | factory | off");
        return -1;
    }
    if ((c->test_stall_ms || c->test_stall_thread[0]) && !c->test_hooks) {
        seterr(err, errlen, "%s", "test_stall_thread / test_stall_ms need test_hooks = yes (host tests only)");
        return -1;
    }
    if (c->cluster_create_ring && !c->test_hooks) {
        seterr(err, errlen, "%s", "cluster_create_ring needs test_hooks = yes (host tests only)");
        return -1;
    }
    if (c->ctl_port && (c->ctl_port == c->hmi_nudge_port || c->ctl_port == c->listen_port)) {
        seterr(err, errlen, "%s", "ctl_port must differ from hmi_nudge_port and listen_port");
        return -1;
    }
    if (c->hmi_audio_port && (c->hmi_audio_port == c->ctl_port || c->hmi_audio_port == c->hmi_nudge_port ||
                              c->hmi_audio_port == c->listen_port)) {
        seterr(err, errlen, "%s", "hmi_audio_port must differ from ctl_port, hmi_nudge_port and listen_port");
        return -1;
    }
    return ports_ok(c, err, errlen);
}

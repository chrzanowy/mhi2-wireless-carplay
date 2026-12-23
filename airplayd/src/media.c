/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Media glue, see media.h. The audio stream setup (codec from audioFormat, Opus RTP clock 48 kHz, the microphone on stream 100
 * with the phone's dataPort, its frame length from framesPerPacket and its bitrate by rate) follows LIVI
 * livi-cp/src/stack/setup.rs (setup_audio) and stack.rs (pcm_format); the rest is ours. */
#include "media.h"

#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>

#include "events.h"
#include "nvaudio.h"
#include "softduck.h"
#include "tlog.h"
#include "wlcp_log.h"

/* audioFormat bits (AirPlay): PCM 16-bit 8..48 kHz, AAC-LC 44.1/48 kHz stereo, Opus 16/24/48 kHz mono */
#define F_AAC_LC_44 0x400000ull
#define F_AAC_LC_48 0x800000ull
#define F_OPUS_16 0x10000000ull
#define F_OPUS_24 0x20000000ull
#define F_OPUS_48 0x40000000ull

static uint64_t ms_of(uint64_t ns) { return ns / 1000000u; }
static int64_t us_of(uint64_t ns) { return (int64_t)(ns / 1000u); }

/* ---------------- audio ---------------- */

static int audio_codec(uint64_t f, int *codec, unsigned *rate, unsigned *ch)
{
    static const struct {
        uint64_t bit;
        unsigned rate, ch;
    } PCM[] = {{0x4, 8000, 1},     {0x8, 8000, 2},     {0x10, 16000, 1},   {0x20, 16000, 2},  {0x40, 24000, 1},  {0x80, 24000, 2},
               {0x100, 32000, 1},  {0x200, 32000, 2},  {0x400, 44100, 1},  {0x800, 44100, 2}, {0x4000, 48000, 1}, {0x8000, 48000, 2}};
    size_t i;
    if (f & (F_AAC_LC_44 | F_AAC_LC_48)) {
        *codec = AUDIO_CODEC_AAC_LC;
        *rate = (f & F_AAC_LC_48) ? 48000u : 44100u;
        *ch = 2;
        return 0;
    }
    if (f & (F_OPUS_16 | F_OPUS_24 | F_OPUS_48)) {
        *codec = AUDIO_CODEC_OPUS;
        *rate = (f & F_OPUS_48) ? 48000u : (f & F_OPUS_24) ? 24000u : 16000u;
        *ch = 1;
        return 0;
    }
    for (i = 0; i < sizeof PCM / sizeof PCM[0]; i++)
        if (f == PCM[i].bit) {
            *codec = AUDIO_CODEC_PCM;
            *rate = PCM[i].rate;
            *ch = PCM[i].ch;
            return 0;
        }
    return -1;
}

static const char *codec_name(int c) { return c == AUDIO_CODEC_AAC_LC ? "AAC-LC" : c == AUDIO_CODEC_OPUS ? "Opus" : "PCM"; }

/* the libnvaudio connection of a stream, as the factory receiver picks it (libairplay get_audio_path 0x43b10, AudioStreamPrepare
   0x4515c): 101 (alternate) -> alert (ANN3); main audio by its audioType: telephony -> TEL2, speechRecognition -> speech (ANN4),
   anything else -> media (MPL5); 102 (buffered media, not in the factory receiver) -> media */
static const char *connection_of(const ap_conf *c, unsigned type, const char *audio_type)
{
    if (type == AP_ST_MAIN_HIGH_AUDIO)
        return c->nvaudio_media;
    if (type == AP_ST_MAIN_AUDIO) {
        if (!strcmp(audio_type, "telephony"))
            return c->nvaudio_telephony;
        if (!strcmp(audio_type, "speechRecognition"))
            return c->nvaudio_speech;
        return c->nvaudio_media;
    }
    return c->nvaudio_alert;
}

/* ---------------- threads: common ---------------- */

int (*media_test_set_prio)(unsigned prio, int *errnum);
void (*media_test_item_hook)(const char *thread, int kind);
video_sink *media_test_vsink;

static int type_ix(unsigned type) { return type >= 100 && type <= 102 ? (int)(type - 100) : -1; }

/* the priority of the libnvaudio writer / microphone reader: their own key, 0 = the audio thread's */
static unsigned prio_writer(const ap_conf *c) { return c->prio_audio_writer ? c->prio_audio_writer : c->prio_audio; }
static unsigned prio_reader(const ap_conf *c) { return c->prio_audio_reader ? c->prio_audio_reader : c->prio_audio; }

enum { VCMD_START = MEDIA_VCMD_START, VCMD_END = MEDIA_VCMD_END, CCMD_START = MEDIA_CCMD_START, CCMD_DETACH = MEDIA_CCMD_DETACH,
       CCMD_STOP = MEDIA_CCMD_STOP, ACMD_OPEN = MEDIA_ACMD_OPEN, ACMD_CLOSE = MEDIA_ACMD_CLOSE, ACMD_GAIN = MEDIA_ACMD_GAIN };

/* test_stall_thread / test_stall_ms (test_hooks only): that thread sleeps once, in its first tick (the daemon's stuck test) */
static void test_stall(ap_media *m, int ix, const char *name)
{
    unsigned left;
    if (!m->c->test_hooks || !m->c->test_stall_ms || m->stall_done[ix] || strcmp(m->c->test_stall_thread, name))
        return;
    m->stall_done[ix] = 1; /* this thread's own flag */
    for (left = m->c->test_stall_ms; left;) {
        unsigned k = left > 100 ? 100 : left;
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = (long)k * 1000000L;
        nanosleep(&ts, NULL);
        left -= k;
    }
}

/* any thread: one byte into the main loop's wake pipe */
static void wake_main(void *ctx)
{
    ap_media *m = ctx;
    char b = 1;
    if (m->wake[1] >= 0 && write(m->wake[1], &b, 1) < 0) {
        /* full: a wake-up is pending anyway */
    }
}

static void on_wake(void *obj, int fd, short rev, uint64_t now)
{
    char b[64];
    (void)obj;
    (void)rev;
    (void)now;
    while (read(fd, b, sizeof b) > 0)
        ;
}

void media_add_poll(ap_media *m, ap_pollset *ps)
{
    if (m->wake[0] >= 0)
        pollset_add(ps, m->wake[0], POLLIN, on_wake, m);
}

static void push_text(mworker *w, int kind, const char *why)
{
    const char *t = why ? why : "-";
    if (mw_push(w, kind, 0, t, strlen(t) + 1, NULL))
        tlog(WL_ERROR, "media: %s thread: command %d not queued (out of memory)", w->c.name, kind);
}

static const char *item_text(const mw_item *it) { return it->len && it->data[it->len - 1] == 0 ? (const char *)it->data : "-"; }

/* ---------------- audio: main loop ---------------- */

/* the audio thread's stream: built on the main loop at SETUP, owned by the audio thread from ACMD_OPEN until it closes it */
struct media_audio_rt {
    unsigned type, gen;
    relay *r;
    audio_sink *sink;
    audio_sink *gsink;        /* soft ducking: the music gain in front of sink (softduck.h); NULL = not a music stream or not soft */
    int nva, src_nva;
    unsigned prio_writer, prio_reader;
    int fd;                   /* a dup of the stream's UDP data socket: the thread's own descriptor */
    uint32_t peer_ip;
    uint16_t phone_port;
    unsigned rate;
    int strict_seq;
    /* microphone */
    mic *mic;
    audio_source *src;
    unsigned mic_frames;
    int64_t mic_next_us;
    int mic_ended;
    int16_t *mic_buf;
    uint64_t mic_send_errors;
    uint64_t ev_logged;       /* relay timestamp-discontinuity events already reported, and when (at most one line per second) */
    int64_t ev_at_us;
    uint64_t seq_mis_logged;  /* relay seq_mismatch already reported, and when (at most one line per second) */
    int64_t seq_mis_at_us;
    uint64_t bad_src;
    unsigned depth_max;
    char audio_type[24];      /* the stream's audioType text (logs) */
    int servo;                /* the music rate servo was asked for (music_servo_max_ppm, stream 102) */
    char why[24];             /* the reason of its ACMD_CLOSE (the close finishes later) */
};

static int mic_emit(void *ctx, const uint8_t *pkt, size_t n)
{
    struct media_audio_rt *a = ctx;
    if (net_sendto(a->fd, pkt, n, a->peer_ip, a->phone_port) < 0)
        a->mic_send_errors++;
    return 0; /* a lost datagram is a lost frame; the counter rises anyway */
}

static void mic_start(ap_media *m, struct media_audio_rt *a, const ap_stream *st, int64_t now_us)
{
    struct mic_cfg mc;
    char err[120];
    unsigned frame_ms = st->spf ? (st->spf * 1000u + a->rate / 2) / a->rate : 20u;
    if (frame_ms != 10 && frame_ms != 20 && frame_ms != 40 && frame_ms != 60)
        frame_ms = 20;
    if (!strcmp(m->c->mic_source, "wav"))
        a->src = source_wav_open(m->c->mic_wav, 0);
    else {
        /* its own rate; mic converts */
        a->src = source_nvaudio_open(m->c->nvaudio_lib, m->c->nvaudio_mic, prio_reader(m->c), err, sizeof err);
        a->src_nva = a->src != NULL;
        a->prio_reader = prio_reader(m->c);
    }
    if (!a->src) {
        wlcp_log(WL_WARN, "audio: microphone source (%s) not opened: no uplink%s%s", m->c->mic_source, a->src_nva ? "" : " ",
                 strcmp(m->c->mic_source, "nvaudio") ? "" : err);
        return;
    }
    memset(&mc, 0, sizeof mc);
    memcpy(mc.key, st->write_key, 32);
    mc.rate = a->rate;
    mc.channels = 1;
    mc.frame_ms = frame_ms;
    mc.bitrate = a->rate <= 24000 ? 48000u : a->rate <= 32000 ? 64000u : 96000u;
    mc.payload_type = AP_ST_MAIN_AUDIO;
    mc.src_rate = a->src->rate;
    mc.src_channels = a->src->channels;
    a->mic = mic_open(&mc, mic_emit, a, err, sizeof err);
    memset(mc.key, 0, sizeof mc.key);
    a->mic_frames = a->src->rate * frame_ms / 1000u;
    a->mic_buf = a->mic ? malloc((size_t)a->mic_frames * a->src->channels * sizeof(int16_t)) : NULL;
    if (!a->mic || !a->mic_buf) {
        wlcp_log(WL_WARN, "audio: microphone encoder not opened (%s)", a->mic ? "out of memory" : err);
        mic_close(a->mic);
        a->mic = NULL;
        a->src->close(a->src);
        a->src = NULL;
        free(a->mic_buf);
        a->mic_buf = NULL;
        return;
    }
    a->mic_next_us = now_us;
    a->mic_ended = 0;
    wlcp_log(WL_INFO, "audio: microphone uplink Opus %u Hz mono %u ms from %s (%u Hz %u ch)", a->rate, frame_ms, m->c->mic_source,
             a->src->rate, a->src->channels);
}

/* closes everything of a stream and logs its numbers (the audio thread; the main loop only when the thread never got it) */
static void rt_close(struct media_audio_rt *a, const char *why)
{
    if (!a)
        return;
    if (a->r) {
        const struct relay_stats *s = relay_get_stats(a->r);
        char servo_text[96];
        servo_text[0] = 0;
        if (a->servo)
            snprintf(servo_text, sizeof servo_text, ", music servo: %llu splices, ppm %d..%d (now %d)", (unsigned long long)s->splices,
                     s->servo_ppm_min, s->servo_ppm_max, s->servo_ppm);
        tlog(WL_INFO,
             "audio: stream %u closed (%s): %llu packets, %llu decrypt failures, %llu malformed, %llu lost, %llu late, %llu "
             "concealed, %llu decode errors, %llu frames out, %llu sink errors, %llu replayed, %llu below the replay window, "
             "%llu sequence mismatches, %llu underruns (%llu starved, latency now %u ms), %llu from another address, "
             "%llu resyncs, %llu duplicates, %llu timestamp jumps (largest %lld ms)%s",
             a->type, why, (unsigned long long)s->packets, (unsigned long long)s->decrypt_fail, (unsigned long long)s->malformed,
             (unsigned long long)s->lost, (unsigned long long)s->late, (unsigned long long)s->concealed,
             (unsigned long long)s->decode_errors, (unsigned long long)s->frames_out, (unsigned long long)s->sink_errors,
             (unsigned long long)s->replayed, (unsigned long long)s->replay_old, (unsigned long long)s->seq_mismatch,
             (unsigned long long)s->underruns, (unsigned long long)s->starved, relay_latency_ms(a->r), (unsigned long long)a->bad_src,
             (unsigned long long)s->resyncs, (unsigned long long)s->duplicates, (unsigned long long)s->tsjump,
             (long long)(s->tsjump_max_us / 1000), servo_text);
        relay_close(a->r);
    }
    if (a->gsink) {
        if (sd_sink_frames_scaled(a->gsink))
            tlog(WL_INFO, "audio: stream %u soft duck: %llu frames lowered, gain at close %u/32768", a->type,
                 (unsigned long long)sd_sink_frames_scaled(a->gsink), sd_sink_gain(a->gsink));
        sink_close(a->gsink);
    }
    if (a->sink && a->nva) {
        struct sink_nvaudio_stats ns;
        sink_nvaudio_get_stats(a->sink, &ns);
        tlog(WL_INFO,
             "audio: stream %u nvaudio: %llu opens, %llu open errors, %llu fragments, %llu frames, %llu timeouts, %llu inactive, "
             "%llu errors%s, %llu frames dropped, last status %d; connection %u Hz %u ch %u B, %u x %u frames, converter %d%s, "
             "format %s, metadata %s; writer priority %u %s%s%s",
             a->type, (unsigned long long)ns.opens, (unsigned long long)ns.open_errors, (unsigned long long)ns.writes,
             (unsigned long long)ns.frames, (unsigned long long)ns.timeouts, (unsigned long long)ns.inactive,
             (unsigned long long)ns.errors, ns.failed ? " (channel given up)" : "", (unsigned long long)ns.dropped, ns.last_status,
             ns.native_rate, ns.native_channels, ns.native_sample_size, ns.fragments, ns.fragment_frames, ns.converter,
             ns.spread ? " (stereo spread)" : "", nvaudio_format_name(ns.format), ns.asad ? "yes" : "no", a->prio_writer,
             nvaudio_prio_text(ns.prio_status), ns.prio_status == NVA_PRIO_FAILED ? ": " : "",
             ns.prio_status == NVA_PRIO_FAILED ? strerror(ns.prio_errno) : "");
    }
    sink_close(a->sink);
    if (a->src && a->src_nva) {
        struct source_nvaudio_stats ss;
        source_nvaudio_get_stats(a->src, &ss);
        tlog(WL_INFO, "audio: microphone nvaudio: %llu fragments, %llu timeouts, %llu inactive, %llu errors%s, %llu frames "
                      "overflow, %llu frames silence, last status %d; reader priority %u %s%s%s",
             (unsigned long long)ss.reads, (unsigned long long)ss.timeouts, (unsigned long long)ss.inactive,
             (unsigned long long)ss.errors, ss.failed ? " (channel given up)" : "", (unsigned long long)ss.overflow,
             (unsigned long long)ss.underrun, ss.last_status, a->prio_reader, nvaudio_prio_text(ss.prio_status),
             ss.prio_status == NVA_PRIO_FAILED ? ": " : "", ss.prio_status == NVA_PRIO_FAILED ? strerror(ss.prio_errno) : "");
    }
    if (a->mic) {
        const struct mic_stats *ms = mic_get_stats(a->mic);
        tlog(WL_INFO, "audio: microphone stopped: %llu packets, %llu encode errors, %llu send errors", (unsigned long long)ms->packets,
             (unsigned long long)ms->encode_errors, (unsigned long long)a->mic_send_errors);
        mic_close(a->mic);
    }
    if (a->src)
        a->src->close(a->src);
    free(a->mic_buf);
    if (a->fd >= 0)
        close(a->fd);
    memset(a, 0, sizeof *a);
    free(a);
}

/* control port packets of the audio stream of slot a (setup.c counts them; nothing reads them) */
static unsigned long long audio_ctl_packets(const media_audio *a)
{
    int j;
    if (a->ss)
        for (j = 0; j < AP_MAX_STREAMS; j++)
            if (a->ss->st[j].used && a->ss->st[j].type == a->type)
                return a->ss->st[j].ctrl_packets;
    return 0;
}

static void stats_audio_slot(ap_media *m, int i);

#define AUDIO_FD_WAIT_MS 300

/* main loop: the stream leaves the main loop's table at once and the close is queued; the main loop does not wait here. The audio
   thread closes its dup of the UDP socket first when it reaches the command, then (once its queue is empty) decoder, sink and
   microphone (a libnvaudio close may take up to 500 ms). The ports are fixed (audio_port_base): only a SETUP of the same stream
   type waits for that socket (media_stream_accept), nothing else. */
static void audio_close(ap_media *m, int i, const char *why)
{
    media_audio *a = &m->au[i];
    int t;
    if (!a->used)
        return;
    stats_audio_slot(m, i);
    t = type_ix(a->type);
    if (mw_push(&m->aw, ACMD_CLOSE, (unsigned)i | (unsigned)(t < 0 ? 0 : t) << 8, why, strlen(why) + 1, NULL)) {
        tlog(WL_ERROR, "audio: stream %u: close not queued (out of memory)", a->type);
        memset(a, 0, sizeof *a);
        return;
    }
    if (t >= 0)
        m->au_close_sent[t]++;
    memset(a, 0, sizeof *a);
}

static int audio_find(ap_media *m, const ap_session *ss, unsigned type)
{
    int i;
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++)
        if (m->au[i].used && m->au[i].type == type && (!ss || m->au[i].ss == ss))
            return i;
    return -1;
}

static void audio_open(ap_media *m, ap_session *ss, const ap_stream *st, uint64_t now_ns)
{
    struct media_audio_rt *a;
    struct relay_cfg rc;
    char err[160];
    int codec, i, alt_min = 0, call_min = 0;
    unsigned rate, ch;
    const char *conn;
    while ((i = audio_find(m, NULL, st->type)) >= 0)
        audio_close(m, i, "replaced");
    if (audio_codec(st->audio_format, &codec, &rate, &ch)) {
        wlcp_log(WL_WARN, "audio: stream %u: audioFormat 0x%llx not supported (AAC-LC, Opus, PCM only): data dropped", st->type,
                 (unsigned long long)st->audio_format);
        return;
    }
    if (!strcmp(m->c->audio_sink, "none")) {
        wlcp_log(WL_INFO, "audio: stream %u (%s %u Hz): audio_sink = none, data counted only", st->type, codec_name(codec), rate);
        return;
    }
    if (!m->aw.started) {
        wlcp_log(WL_ERROR, "audio: stream %u: no audio thread: data dropped", st->type);
        return;
    }
    for (i = 0; i < MEDIA_AUDIO_SLOTS && m->au[i].used; i++)
        ;
    if (i == MEDIA_AUDIO_SLOTS)
        return;
    a = calloc(1, sizeof *a);
    if (!a) {
        wlcp_log(WL_ERROR, "audio: stream %u: out of memory: data dropped", st->type);
        return;
    }
    a->fd = -1;
    a->type = st->type;
    snprintf(a->audio_type, sizeof a->audio_type, "%s", st->audio_type);
    a->rate = rate;
    a->strict_seq = m->c->audio_strict_seq;
    conn = connection_of(m->c, st->type, st->audio_type);
    if (!strcmp(m->c->audio_sink, "wav")) {
        char p[AP_PATH_MAX + 64], at[24];
        size_t j;
        for (j = 0; st->audio_type[j] && j + 1 < sizeof at; j++) /* the phone's word: letters and digits only in a file name */
            at[j] = ((st->audio_type[j] >= 'a' && st->audio_type[j] <= 'z') || (st->audio_type[j] >= 'A' && st->audio_type[j] <= 'Z') ||
                     (st->audio_type[j] >= '0' && st->audio_type[j] <= '9')) ? st->audio_type[j] : '_';
        at[j] = 0;
        snprintf(p, sizeof p, "%s/audio-%u-%s.wav", m->c->audio_wav_dir, st->type, at);
        a->sink = sink_wav_open(p);
        if (!a->sink)
            snprintf(err, sizeof err, "wav sink");
    } else {
        struct sink_nvaudio_cfg nc;
        nc.lib = m->c->nvaudio_lib;
        nc.connection = conn;
        nc.ring_ms = 0;
        nc.thread_prio = prio_writer(m->c);
        nc.format = nvaudio_format_parse(m->c->nvaudio_format);
        if (nc.format < 0)
            nc.format = NVA_FMT_AUTO;
        a->prio_writer = nc.thread_prio;
        a->sink = sink_nvaudio_open(&nc, err, sizeof err);
        a->nva = a->sink != NULL;
    }
    if (!a->sink) {
        wlcp_log(WL_ERROR, "audio: stream %u: sink %s not opened (%s): data dropped", st->type, m->c->audio_sink, err);
        free(a);
        return;
    }
    memset(&rc, 0, sizeof rc);
    rc.stream_type = st->type;
    memcpy(rc.key, st->read_key, 32);
    rc.codec = codec;
    rc.rate = rate;
    rc.channels = ch;
    rc.spf = st->spf;
    rc.rtp_clock = codec == AUDIO_CODEC_OPUS ? m->c->audio_opus_rtp_clock : 0;
    rc.aac_backend = AAC_BACKEND_AUTO;
    rc.latency_ms = m->c->audio_jitter_ms ? m->c->audio_jitter_ms : st->latency_ms;
    if (!m->c->audio_jitter_ms && st->type == AP_ST_ALT_AUDIO && m->c->alt_audio_min_ms > rc.latency_ms) {
        /* visit 6 live drive (2026-12-04): the phone's 80 ms gave 6-33 underruns per prompt; start higher (the floor is the same,
           so it never shrinks below), and the upper bound must not sit below the start target */
        rc.latency_ms = m->c->alt_audio_min_ms;
        alt_min = 1;
        rc.min_latency_ms = rc.latency_ms; /* and the adaptive floor: 150 ms holds through a long Siri exchange */
        if (rc.latency_ms > 300)
            rc.max_latency_ms = rc.latency_ms;
    } else if (!m->c->audio_jitter_ms && st->type == AP_ST_MAIN_AUDIO && !strcmp(st->audio_type, "telephony") && m->c->call_audio_min_ms) {
        /* car visit 2026-12-11: a call started at the phone's 80 ms, the adaptive buffer shrank to 40 ms and lost 5-10 packets per
           10 s (33 of 2548, 2 underruns): a floor (and a start target at least as high) keeps the margin for Wi-Fi jitter */
        if (m->c->call_audio_min_ms > rc.latency_ms)
            rc.latency_ms = m->c->call_audio_min_ms;
        call_min = 1;
        rc.min_latency_ms = m->c->call_audio_min_ms;
        if (rc.latency_ms > 300)
            rc.max_latency_ms = rc.latency_ms;
    }
    rc.adaptive = -1;
    rc.strict_seq = m->c->audio_strict_seq;
    if (st->type == AP_ST_MAIN_HIGH_AUDIO && m->c->music_servo_max_ppm) { /* visit 6 live drive (2026-12-04): the phone's 0.18 % slow rate */
        rc.servo_max_ppm = m->c->music_servo_max_ppm;
        a->servo = 1;
    }
    if (m->duck_mode == AP_DUCK_SOFT && hmi_audio_kind(st->type, st->audio_type) == HA_MEDIA) {
        /* the music path (102, and 100 unless telephony / Siri / alert): soft ducking lowers it here; a stream opened during a duck
           starts at the duck's gain */
        a->gsink = sd_sink_open(a->sink, m->sduck_on ? m->sduck_q15 : SD_UNITY);
        if (!a->gsink)
            wlcp_log(WL_WARN, "audio: stream %u: soft duck gain not set up (out of memory): this stream is not lowered", st->type);
    }
    a->r = relay_open(&rc, a->gsink ? a->gsink : a->sink, err, sizeof err);
    memset(rc.key, 0, sizeof rc.key);
    if (!a->r) {
        wlcp_log(WL_ERROR, "audio: stream %u: relay not opened (%s): data dropped", st->type, err);
        sink_close(a->gsink);
        sink_close(a->sink);
        free(a);
        return;
    }
    a->fd = dup(st->dfd);
    if (a->fd < 0) {
        wlcp_log(WL_ERROR, "audio: stream %u: socket not handed to the audio thread (errno %d): data dropped", st->type, errno);
        rt_close(a, "no socket");
        return;
    }
    fcntl(a->fd, F_SETFD, FD_CLOEXEC);
    a->peer_ip = ss->peer_ip;
    a->phone_port = st->phone_data_port;
    wlcp_log(WL_INFO, "audio: stream %u (%s): %s %u Hz %u ch, decoder %s, latency %u ms%s -> %s%s%s", st->type, st->audio_type,
             codec_name(codec), rate, ch, relay_backend(a->r), relay_latency_ms(a->r), m->c->audio_jitter_ms ? " (audio_jitter_ms)" : alt_min ? " (alt_audio_min_ms)" : call_min ? " (call_audio_min_ms floor)" : "",
             m->c->audio_sink, strcmp(m->c->audio_sink, "nvaudio") ? "" : " ", strcmp(m->c->audio_sink, "nvaudio") ? "" : conn);
    if (st->type == AP_ST_MAIN_AUDIO && st->phone_data_port && strcmp(m->c->mic_source, "none")) {
        if (codec == AUDIO_CODEC_OPUS)
            mic_start(m, a, st, us_of(now_ns));
        else
            wlcp_log(WL_WARN, "audio: microphone wanted with %s: only an Opus uplink is implemented", codec_name(codec));
    }
    a->gen = ++m->au_gen;
    if (mw_push(&m->aw, ACMD_OPEN, (unsigned)i, NULL, 0, a)) {
        wlcp_log(WL_ERROR, "audio: stream %u: not handed to the audio thread (out of memory): data dropped", st->type);
        rt_close(a, "not started");
        return;
    }
    memset(&m->au[i], 0, sizeof m->au[i]);
    m->au[i].used = 1;
    m->au[i].ss = ss;
    m->au[i].type = st->type;
    m->au[i].gen = a->gen;
    m->au[i].mic = a->mic != NULL;
    snprintf(m->au[i].audio_type, sizeof m->au[i].audio_type, "%s", st->audio_type);
}

/* ---------------- audio: the audio thread ---------------- */

static void at_publish(ap_media *m, int i, struct media_audio_rt *a, uint64_t rx_ns)
{
    const struct relay_stats *s = relay_get_stats(a->r);
    unsigned depth = relay_depth(a->r);
    media_audio_pub *p = &m->apub[i];
    if (depth > a->depth_max)
        a->depth_max = depth;
    mw_lock(&m->aw);
    if (p->gen != a->gen) {
        memset(p, 0, sizeof *p);
        p->gen = a->gen;
    }
    p->packets = s->packets;
    p->bytes = s->bytes;
    p->underruns = s->underruns;
    p->lost = s->lost;
    p->late = s->late;
    p->resyncs = s->resyncs;
    p->duplicates = s->duplicates;
    p->tsjump = s->tsjump;
    p->tsjump_max_us = s->tsjump_max_us;
    p->splices = s->splices;
    p->servo_ppm = s->servo_ppm;
    p->servo_on = a->servo;
    p->concealed = s->concealed;
    p->decode_errors = s->decode_errors;
    p->bad_src = a->bad_src;
    p->depth = depth;
    p->latency_ms = relay_latency_ms(a->r);
    if (a->depth_max > p->depth_max)
        p->depth_max = a->depth_max;
    a->depth_max = 0;
    if (rx_ns)
        p->last_rx_ns = rx_ns;
    mw_unlock(&m->aw);
}

/* the second half of a close: decoder, sink, microphone (audio thread, never in front of a queued command) */
static void at_finish_closes(ap_media *m)
{
    size_t k;
    for (k = 0; k < sizeof m->art_closing / sizeof m->art_closing[0]; k++)
        if (m->art_closing[k]) {
            struct media_audio_rt *a = m->art_closing[k];
            m->art_closing[k] = NULL;
            rt_close(a, a->why);
            mw_lock(&m->aw);
            m->au_closing--;
            mw_unlock(&m->aw);
        }
}

static void at_item(void *ctx, mw_item *it, uint64_t now)
{
    ap_media *m = ctx;
    unsigned i = it->arg & 0xffu, t = it->arg >> 8;
    (void)now;
    if (media_test_item_hook)
        media_test_item_hook("audio", it->kind);
    if (it->kind == ACMD_GAIN) { /* soft ducking: every music stream of this thread (main loop: soft_send) */
        struct media_gain gc;
        int j;
        if (it->len != sizeof gc)
            return;
        memcpy(&gc, it->data, sizeof gc);
        for (j = 0; j < MEDIA_AUDIO_SLOTS; j++)
            if (m->art[j] && m->art[j]->gsink)
                sd_sink_set(m->art[j]->gsink, gc.q15, gc.ramp_ms, gc.at_us);
        return;
    }
    if (i >= MEDIA_AUDIO_SLOTS) {
        if (it->kind == ACMD_OPEN)
            rt_close(it->ptr, "bad slot");
        return;
    }
    if (it->kind == ACMD_OPEN) {
        if (m->art[i]) /* not expected: CLOSE comes first in the queue */
            rt_close(m->art[i], "replaced");
        m->art[i] = it->ptr;
        at_publish(m, (int)i, m->art[i], 0);
    } else if (it->kind == ACMD_CLOSE) {
        struct media_audio_rt *a = m->art[i];
        size_t k;
        m->art[i] = NULL;
        if (a && a->fd >= 0) { /* the port first: a SETUP of the same type may wait for it */
            close(a->fd);
            a->fd = -1;
        }
        if (a) {
            at_publish(m, (int)i, a, 0); /* its last numbers for the main loop (stream counts, statistics) */
            snprintf(a->why, sizeof a->why, "%s", item_text(it));
            for (k = 0; k < sizeof m->art_closing / sizeof m->art_closing[0] && m->art_closing[k]; k++)
                ;
            if (k == sizeof m->art_closing / sizeof m->art_closing[0]) { /* not expected: finish it now */
                rt_close(a, a->why);
                a = NULL;
            } else
                m->art_closing[k] = a;
        }
        mw_lock(&m->aw);
        if (t < 3)
            m->au_fd_closed[t]++;
        if (a)
            m->au_closing++;
        mw_unlock(&m->aw);
    }
}

/* exit: what is left, on the thread */
static void at_fini(void *ctx)
{
    ap_media *m = ctx;
    int i;
    at_finish_closes(m);
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++)
        if (m->art[i]) {
            rt_close(m->art[i], "exit");
            m->art[i] = NULL;
        }
}

static int at_fds(void *ctx, struct pollfd *p, int max)
{
    ap_media *m = ctx;
    int i, n = 0;
    for (i = 0; i < MEDIA_AUDIO_SLOTS && n < max; i++)
        if (m->art[i] && m->art[i]->fd >= 0) {
            p[n].fd = m->art[i]->fd;
            p[n].events = POLLIN;
            n++;
        }
    return n;
}

static void at_ready(void *ctx, struct pollfd *p, int n, uint64_t now)
{
    ap_media *m = ctx;
    static uint8_t buf[RELAY_MAX_DGRAM + 64]; /* the audio thread only */
    int k, i;
    for (k = 0; k < n; k++) {
        struct media_audio_rt *a = NULL;
        int got = 0, guard;
        if (!p[k].revents)
            continue;
        for (i = 0; i < MEDIA_AUDIO_SLOTS; i++)
            if (m->art[i] && m->art[i]->fd == p[k].fd)
                break;
        if (i == MEDIA_AUDIO_SLOTS)
            continue;
        a = m->art[i];
        for (guard = 0; guard < 64; guard++) { /* a burst at once, but never forever */
            struct sockaddr_in sa;
            socklen_t sl = sizeof sa;
            ssize_t r = recvfrom(a->fd, buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
            if (r < 0)
                break;
            if (ntohl(sa.sin_addr.s_addr) != a->peer_ip) {
                a->bad_src++;
                continue;
            }
            relay_input(a->r, buf, (size_t)r, us_of(now));
            got = 1;
        }
        at_publish(m, i, a, got ? now : 0);
    }
}

static int at_tick(void *ctx, uint64_t now_ns)
{
    ap_media *m = ctx;
    int64_t now_us = us_of(now_ns), due = INT64_MAX;
    int i, closing = 0;
    test_stall(m, 2, "audio");
    for (i = 0; i < (int)(sizeof m->art_closing / sizeof m->art_closing[0]); i++)
        closing |= m->art_closing[i] != NULL;
    if (closing) {
        if (mw_queued(&m->aw)) /* commands first (a close of another port, an open): back right after them */
            due = now_us;
        else {
            at_finish_closes(m);
            now_us = us_of(ap_now_ns());
        }
    }
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) {
        struct media_audio_rt *a = m->art[i];
        if (!a)
            continue;
        if (relay_next_due(a->r) <= now_us)
            relay_tick(a->r, now_us);
        {
            uint64_t mis = relay_get_stats(a->r)->seq_mismatch;
            if (mis != a->seq_mis_logged && (!a->seq_mis_at_us || now_us - a->seq_mis_at_us >= 1000000)) {
                tlog(WL_WARN, "audio: stream %u: %llu RTP sequence number(s) did not follow the nonce counter (%s; %llu in total)",
                     a->type, (unsigned long long)(mis - a->seq_mis_logged),
                     a->strict_seq ? "dropped, audio_strict_seq = yes" : "kept, audio_strict_seq = no", (unsigned long long)mis);
                a->seq_mis_logged = mis;
                a->seq_mis_at_us = now_us;
            }
        }
        {   /* visit 6 live drive (2026-12-04): every timestamp jump / resync of the jitter buffer, at most one line per second */
            const struct relay_stats *rs = relay_get_stats(a->r);
            if (rs->events != a->ev_logged && (!a->ev_at_us || now_us - a->ev_at_us >= 1000000)) {
                unsigned long long more = (unsigned long long)(rs->events - a->ev_logged) - 1;
                char tail[64];
                tail[0] = 0;
                if (more)
                    snprintf(tail, sizeof tail, " (%llu more since the last line)", more);
                tlog(WL_INFO, "audio: stream %u (%s): %s at seq %u: timestamp expected %u got %u (%+.1f ms), depth %u%s",
                     a->type, a->audio_type, rs->ev_resync == 1 ? "resync" : rs->ev_resync == 2 ? "timestamp jump, spliced" : "timestamp jump", (unsigned)rs->ev_seq, (unsigned)rs->ev_exp_ts,
                     (unsigned)rs->ev_got_ts, (double)rs->ev_dev_us / 1000.0, rs->ev_depth, tail);
                a->ev_logged = rs->events;
                a->ev_at_us = now_us;
            }
        }
        sink_tick(a->sink, now_us);
        if (a->mic && !a->mic_ended) {
            int guard = 0;
            if (now_us - a->mic_next_us > 1000000) /* the thread stalled: do not burst a second of audio */
                a->mic_next_us = now_us;
            while (a->mic_next_us <= now_us && guard++ < 8) {
                long n = a->src->read(a->src, a->mic_buf, a->mic_frames);
                if (n <= 0) {
                    a->mic_ended = 1;
                    tlog(WL_INFO, "%s", "audio: microphone source ended");
                    break;
                }
                mic_push(a->mic, a->mic_buf, (size_t)n);
                a->mic_next_us += (int64_t)a->mic_frames * 1000000 / (int64_t)a->src->rate;
            }
        }
        at_publish(m, i, a, 0);
        if (relay_next_due(a->r) < due)
            due = relay_next_due(a->r);
        if (sink_next_due(a->sink) < due)
            due = sink_next_due(a->sink);
        if (a->mic && !a->mic_ended && a->mic_next_us < due)
            due = a->mic_next_us;
    }
    if (due == INT64_MAX)
        return -1;
    now_us = us_of(ap_now_ns());
    return due <= now_us ? 0 : (int)((due - now_us + 999) / 1000 > 1000 ? 1000 : (due - now_us + 999) / 1000);
}

/* ---------------- cluster: the cluster thread ---------------- */

static void cl_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    tlog(level, "cluster: %s", msg);
}

static void cl_want_keyframe(void *ctx, const char *why)
{
    ap_media *m = ctx;
    (void)why;
    pthread_mutex_lock(&m->mx);
    m->kf_alt = 1;
    pthread_mutex_unlock(&m->mx);
    wake_main(m);
}

/* ---------------- latency statistics (statistics only: nothing acts on them) ---------------- */

/* ms outside lo..hi: counted as "out" only (a clock not yet settled, a frame from before a pause); below 0 counts as 0 */
static void lat_add(media_lat *l, int64_t ms, int64_t lo, int64_t hi)
{
    unsigned u;
    if (ms < lo || ms > hi) {
        l->out++;
        return;
    }
    u = ms < 0 ? 0u : (unsigned)ms;
    l->b[u >= MEDIA_LAT_BUCKETS - 1 ? MEDIA_LAT_BUCKETS - 1 : u]++;
    l->n++;
    if (u > l->max_ms)
        l->max_ms = u;
}

static unsigned lat_pct(const media_lat *l, unsigned pct)
{
    unsigned long long want = ((unsigned long long)l->n * pct + 99) / 100, acc = 0;
    unsigned b;
    if (!l->n)
        return 0;
    for (b = 0; b < MEDIA_LAT_BUCKETS; b++) {
        acc += l->b[b];
        if (acc >= want)
            return b; /* lower bound of the 1 ms bucket; the last bucket = 500 ms and more */
    }
    return MEDIA_LAT_BUCKETS - 1;
}

/* the age of a phone frame when the main loop received it: the frame's NTP time (Q32.32, the phone's clock) against our
   arrival time moved into the phone's clock with the timing offset; only while that offset is synced */
#define LAT_AGE_LO_MS (-1000)
#define LAT_AGE_HI_MS 10000
static int lat_age_ms(ap_media *m, uint64_t arrival_ns, uint64_t ntp, int64_t *ms)
{
    int ok;
    int64_t off;
    if (!arrival_ns || !ntp)
        return 0;
    pthread_mutex_lock(&m->mx); /* never held together with a queue lock */
    ok = m->clk_ok;
    off = m->clk_off_ns;
    pthread_mutex_unlock(&m->mx);
    if (ok)
        *ms = (int64_t)(arrival_ns + (uint64_t)off - timing_q32_to_ns(ntp)) / 1000000;
    return ok;
}

static void cl_rx_event(void *ctx, const cluster_rx_event *ev)
{
    ap_media *m = ctx;
    switch (ev->type) {
    case CRX_EV_CONFIG: cluster_producer_config(&m->cp, ev->data, ev->len); break;
    case CRX_EV_FRAME:
        {
            int64_t ms;
            if (lat_age_ms(m, m->ct_item_t_ns, ev->ntp, &ms)) {
                mw_lock(&m->cw);
                lat_add(&m->cpub.age, ms, LAT_AGE_LO_MS, LAT_AGE_HI_MS);
                mw_unlock(&m->cw);
            }
        }
        if (m->ct_stale) { /* queued too long: dropped, one keyframe wait per stale run (the producer requests the keyframe) */
            m->ct_stale_frames++;
            if (!m->ct_stale_waiting) {
                m->ct_stale_waiting = 1;
                cluster_producer_stream_error(&m->cp, "queue-too-old");
            }
            break;
        }
        cluster_producer_frame(&m->cp, ev->data, ev->len, ev->ntp, ev->keyframe);
        break;
    case CRX_EV_KEEPALIVE: break;
    case CRX_EV_ERROR:
        if (ev->fatal)
            tlog(WL_ERROR, "cluster: stream %s (opcode %u): no more data used from this connection", cluster_rx_strerror(ev->err),
                 ev->opcode);
        else {
            tlog(WL_WARN, "cluster: stream %s (opcode %u), record dropped", cluster_rx_strerror(ev->err), ev->opcode);
            cluster_producer_stream_error(&m->cp, "stream-error");
        }
        break;
    default: break;
    }
}

static const char *start_text(int r)
{
    return r == CP_OK ? "streaming to the ring" : r == CP_E_BUSY ? "ring owned by another live source, waiting"
         : r == CP_E_NORING ? "ring missing or not initialised by the bridge, waiting" : "I/O error, waiting";
}

static void cluster_log_end(ap_media *m, const char *what, const char *reason)
{
    const cluster_rx_stats *r = &m->crx->st;
    const cluster_producer_stats *s = &m->cp.st;
    tlog(WL_INFO,
         "cluster: %s (%s): rx %llu records, %llu frames, %llu keyframes, %llu configs, %llu configs refused, %llu frames "
         "dropped for them | ring %llu frames, %llu keyframes, %llu configs, drops %llu no config, %llu not owner, %llu waiting "
         "for a keyframe; %llu keyframe requests, %llu IDR files, %llu preemptions, %llu idle releases, %llu idle retakes",
         what, reason, r->records, r->frames, r->keyframes, r->configs, r->cfg_refused, r->drop_cfg, s->frames_out, s->keyframes_out,
         s->configs_out, s->drop_no_config, s->drop_not_owner, s->drop_wait_key, s->kf_requests, s->idr_files, s->preemptions,
         s->idle_releases, s->idle_retakes);
}

static void ct_publish(ap_media *m)
{
    mw_lock(&m->cw);
    m->cpub.on = m->ct_on;
    m->cpub.state = m->cp.state;
    m->cpub.stale = m->ct_stale_frames;
    m->cpub.rx = m->crx->st;
    m->cpub.cp = m->cp.st;
    mw_unlock(&m->cw);
}

/* the connection (receive state) ends, the producer stays: its owner is kept for the next connection of 111; without one the
   owner is given back after owner_idle_ms anyway (no frames) */
static void ct_detach(ap_media *m, const char *reason)
{
    if (!m->ct_on || m->ct_dead == 2)
        return;
    cluster_log_end(m, "connection end", reason);
    cluster_rx_wipe(m->crx);
    m->ct_dead = 2; /* no receive state: data is ignored until the next connection */
}

static void ct_stop(ap_media *m, const char *reason)
{
    if (!m->ct_on)
        return;
    cluster_producer_stop(&m->cp, reason);
    cluster_log_end(m, "stream end", reason);
    cluster_rx_wipe(m->crx);
    m->ct_on = 0;
}

/* no try to take the ring back before cluster_retake_ms (at least CLUSTER_RETAKE_MIN_MS) */
static void ct_retake_later(ap_media *m, uint64_t now_ms)
{
    wl_deadline_set(&m->ct_retake, now_ms, m->c->cluster_retake_ms < CLUSTER_RETAKE_MIN_MS ? CLUSTER_RETAKE_MIN_MS : m->c->cluster_retake_ms);
}

/* a connection on 111: the key is the one of the latest SETUP of 111, never a configured one. A connection that replaces an
   earlier one (reconnect after a Wi-Fi drop, or a new SETUP) keeps the ring owner when it is still ours: no gap in ownership;
   the receive state starts over (nonce counter 0). */
static void ct_start(ap_media *m, const uint8_t key[32], uint64_t now_ms)
{
    int kept;
    if (m->ct_on)
        ct_detach(m, "replaced");
    cluster_rx_init(m->crx, key);
    memset(&m->cp.st, 0, sizeof m->cp.st);
    cluster_producer_new_stream(&m->cp);
    kept = m->ct_on && m->cp.state == CPS_ACTIVE;
    m->ct_on = 1;
    m->ct_dead = 0;
    if (kept) {
        m->ct_last_start = CP_OK;
        tlog(WL_INFO, "%s", "cluster: alt screen connected: ring owner kept, streaming to the ring");
    } else {
        m->ct_last_start = cluster_producer_start(&m->cp);
        tlog(WL_INFO, "cluster: alt screen connected: %s", start_text(m->ct_last_start));
    }
    ct_retake_later(m, now_ms);
}

/* queued data older than queue_max_age_ms (main and alt screen) */
static int item_stale(const ap_media *m, const mw_item *it, uint64_t now)
{
    return m->c->queue_max_age_ms && it->t_ns && wl_elapsed_ns(now, it->t_ns) > (uint64_t)m->c->queue_max_age_ms * 1000000ull;
}

/* main screen: as item_stale, but the time the data waited only because the video thread was opening the decoder does not count.
 * Visit 6 (2026-12-04): the NVSS open took ~480 ms after a config, the frames queued meanwhile (q_wait 374-431 ms) were then
 * dropped as too old and a keyframe requested (drop 3-8, a 0.3 s freeze on every return to CarPlay). The window is the one item
 * that opened the decoder, measured on the video thread itself, so a wait for any other reason (a slow decode, a stuck thread,
 * the network) still counts in full. */
static int main_item_stale(const ap_media *m, const mw_item *it, uint64_t now)
{
    uint64_t age, lo, hi;
    if (!m->c->queue_max_age_ms || !it->t_ns || now <= it->t_ns)
        return 0;
    age = now - it->t_ns;
    lo = it->t_ns > m->vt_open_from_ns ? it->t_ns : m->vt_open_from_ns;
    hi = now < m->vt_open_to_ns ? now : m->vt_open_to_ns;
    if (hi > lo)
        age -= hi - lo;
    return age > (uint64_t)m->c->queue_max_age_ms * 1000000ull;
}

static void ct_item(void *ctx, mw_item *it, uint64_t now)
{
    ap_media *m = ctx;
    if (media_test_item_hook)
        media_test_item_hook("cluster", it->kind);
    switch (it->kind) {
    case MW_DATA:
        m->ct_item_t_ns = it->t_ns;
        m->ct_stale = item_stale(m, it, now);
        if (!m->ct_stale)
            m->ct_stale_waiting = 0;
        if (m->ct_on && !m->ct_dead && cluster_rx_feed(m->crx, it->data, it->len, cl_rx_event, m))
            m->ct_dead = 1;
        m->ct_stale = 0;
        break;
    case CCMD_START:
        if (it->len == 32)
            ct_start(m, it->data, ms_of(now));
        break;
    case CCMD_DETACH: ct_detach(m, item_text(it)); break;
    case CCMD_STOP: ct_stop(m, item_text(it)); break;
    default: break;
    }
    ct_publish(m);
}

static int ct_tick(void *ctx, uint64_t now_ns)
{
    ap_media *m = ctx;
    uint64_t now_ms = ms_of(now_ns);
    int was;
    test_stall(m, 1, "cluster");
    if (!m->ct_on)
        return -1;
    was = m->cp.state;
    cluster_producer_tick(&m->cp);
    if (was == CPS_ACTIVE && m->cp.state == CPS_PREEMPTED)
        ct_retake_later(m, now_ms);
    if ((m->cp.state == CPS_BUSY || m->cp.state == CPS_PREEMPTED) && !wl_deadline_waiting(&m->ct_retake, now_ms)) {
        int r = cluster_producer_start(&m->cp);
        ct_retake_later(m, now_ms);
        if (r != m->ct_last_start || r == CP_OK)
            tlog(WL_INFO, "cluster: retake: %s", start_text(r));
        m->ct_last_start = r;
    }
    ct_publish(m);
    return m->cp.state == CPS_ACTIVE || m->cp.kf_pending ? 10 : 100;
}

/* ---------------- main screen: the video thread ---------------- */

static void vt_want_keyframe(void *ctx, const char *why)
{
    ap_media *m = ctx;
    (void)why;
    pthread_mutex_lock(&m->mx);
    m->kf_main = 1;
    pthread_mutex_unlock(&m->mx);
    wake_main(m);
}

static void vt_decoded(void *ctx, uint64_t ns)
{
    ap_media *m = ctx;
    uint64_t ms = ns / 1000000u;
    mw_lock(&m->vw);
    m->vpub.hist[ms >= MEDIA_DEC_BUCKETS - 1 ? MEDIA_DEC_BUCKETS - 1 : ms]++;
    m->vpub.dec_n++;
    m->vpub.dec_sum_ns += ns;
    if (ns > m->vpub.dec_max_ns)
        m->vpub.dec_max_ns = ns;
    mw_unlock(&m->vw);
}

static void vt_publish(ap_media *m, uint64_t frame_rx_ns, uint64_t ntp)
{
    int64_t age_ms = 0;
    int age_ok = frame_rx_ns && lat_age_ms(m, frame_rx_ns, ntp, &age_ms);
    mw_lock(&m->vw);
    m->vpub.active = m->video.active;
    m->vpub.open = m->video.open;
    m->vpub.busy = m->video.busy;
    m->vpub.st = m->video.st;
    if (frame_rx_ns) {
        if (m->vpub.last_frame_rx_ns && frame_rx_ns > m->vpub.last_frame_rx_ns &&
            frame_rx_ns - m->vpub.last_frame_rx_ns > m->vpub.gap_max_ns)
            m->vpub.gap_max_ns = frame_rx_ns - m->vpub.last_frame_rx_ns;
        m->vpub.last_frame_rx_ns = frame_rx_ns;
        if (age_ok)
            lat_add(&m->vpub.age, age_ms, LAT_AGE_LO_MS, LAT_AGE_HI_MS);
        if (m->vpub.touch_t0_ns && frame_rx_ns >= m->vpub.touch_t0_ns) { /* the first frame received after the touch-down */
            lat_add(&m->vpub.touch, (int64_t)((frame_rx_ns - m->vpub.touch_t0_ns) / 1000000u), 0, 5000);
            m->vpub.touch_t0_ns = 0;
        }
    }
    mw_unlock(&m->vw);
}

static void vt_item(void *ctx, mw_item *it, uint64_t now)
{
    ap_media *m = ctx;
    uint64_t fr_rx = 0;
    if (media_test_item_hook)
        media_test_item_hook("video", it->kind);
    switch (it->kind) {
    case MW_DATA:
        if (m->video.active) {
            unsigned long long f0 = m->video.st.frames, s0 = m->video.st.drop_stale, o0 = m->video.st.opens;
            m->video.stale = main_item_stale(m, it, now); /* its pictures are dropped and an IDR awaited (video.h) */
            if (video_feed(&m->video, it->data, it->len, ms_of(now)) && !m->vt_dead_logged) {
                m->vt_dead_logged = 1;
                tlog(WL_WARN, "%s", "video: screen stream broken, further data ignored until a new SETUP");
            }
            if (m->video.st.opens != o0) {
                uint64_t end = ap_now_ns();
                m->vt_open_from_ns = now;
                m->vt_open_to_ns = end > now ? end : now;
                if (m->c->queue_max_age_ms && m->vt_open_to_ns - now > (uint64_t)m->c->queue_max_age_ms * 1000000ull)
                    tlog(WL_INFO, "video: decoder open took %llu ms: data queued meanwhile is not counted as old",
                         (unsigned long long)((m->vt_open_to_ns - now) / 1000000u));
            }
            if (m->video.st.frames != f0)
                fr_rx = it->t_ns ? it->t_ns : 1; /* when the main loop received the end of that frame */
            if (m->video.st.drop_stale != s0 && !s0)
                tlog(WL_WARN, "video: queued screen data older than %u ms: its pictures dropped, waiting for a keyframe (counted as "
                              "stale in the statistics; logged once per stream)", m->c->queue_max_age_ms);
            m->video.stale = 0;
        }
        break;
    case VCMD_START:
        if (it->len == 32) {
            video_stream_start(&m->video, it->data);
            m->vt_dead_logged = 0;
            mw_lock(&m->vw);
            m->vpub.last_frame_rx_ns = 0;
            mw_unlock(&m->vw);
        }
        break;
    case VCMD_END: video_stream_end(&m->video, item_text(it)); break;
    default: break;
    }
    vt_publish(m, fr_rx, fr_rx ? m->video.last_ntp : 0);
}

static int vt_tick(void *ctx, uint64_t now_ns)
{
    ap_media *m = ctx;
    int pending = 0;
    test_stall(m, 0, "video");
    if (m->video.active)
        video_tick(&m->video, ms_of(now_ns));
    if (m->vsink && m->vsink->ops->tick)
        pending = m->vsink->ops->tick(m->vsink);
    return m->video.active || pending ? 20 : 500; /* queued work of the backend (video_nvss: dmdt calls) is looked at every 20 ms */
}

/* ---------------- HMI ---------------- */

static void hmi_update(ap_media *m, int state, uint64_t now_ms)
{
    char modes[128];
    const ap_session *ss = m->hmi_ss;
    const char *bt = NULL;
    char tmp[18];
    if (!ss)
        return;
    if (!hmi_normalize_bt(ss->phone_device_id, tmp))
        bt = ss->phone_device_id;
    else if (!hmi_normalize_bt(ss->phone_mac, tmp))
        bt = ss->phone_mac;
    memcpy(modes, "route=b ", 8); /* our own receiver: the HMI's stand-in DSICarplay runs (hmi/DESIGN.md, phase 2) */
    modes_format(&m->modes, modes + 8, sizeof modes - 8);
    if (m->oem_ui) { /* the HMI package calls the factory oemAppSelected() when it changes (hmi/DESIGN.md "OEM icon") */
        size_t l = strlen(modes);
        snprintf(modes + l, sizeof modes - l, " oemui=%u", m->oem_ui);
    }
    if (hmi_publish(&m->hmi, state, ss->phone_name, bt ? bt : "", modes, now_ms))
        wlcp_log(WL_WARN, "%s", "hmi: session file not written");
}

/* ---------------- soft ducking (main loop; IPC.md "Ducking", softduck.h) ---------------- */

#define SD_MIN_Q15 1638u      /* 0.05: the music never goes below this (a phone's volume 0 would read as a pause) */
#define SD_RAMP_MIN_MS 50u
#define SD_RAMP_MAX_MS 1000u
#define SD_RAMP_DEFAULT_MS 250u
#define SD_LOG_WINDOW_MS 10000u
#define SD_LOG_LINES 8u       /* soft duck lines per window; the rest are counted and named in the next line */

static void sd_log(ap_media *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sd_log(ap_media *m, const char *fmt, ...)
{
    char t[160];
    va_list ap;
    uint64_t now = ms_of(ap_now_ns());
    if (!m->sduck_win_end_ms || now >= m->sduck_win_end_ms) {
        m->sduck_win_end_ms = now + SD_LOG_WINDOW_MS;
        m->sduck_lines = 0;
    }
    if (++m->sduck_lines > SD_LOG_LINES) {
        m->sduck_quiet++;
        return;
    }
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (m->sduck_quiet)
        wlcp_log(WL_INFO, "%s (%u soft duck lines left out before)", t, m->sduck_quiet);
    else
        wlcp_log(WL_INFO, "%s", t);
    m->sduck_quiet = 0;
}

/* the lines left out must not vanish with the last duck: named at the end of one (safety ways back) when no later line did it */
static void sd_flush(ap_media *m)
{
    if (!m->sduck_quiet)
        return;
    wlcp_log(WL_INFO, "soft duck: %u lines left out before", m->sduck_quiet);
    m->sduck_quiet = 0;
}

static unsigned sd_ramp_ms(unsigned ms) { return !ms ? SD_RAMP_DEFAULT_MS : ms < SD_RAMP_MIN_MS ? SD_RAMP_MIN_MS : ms > SD_RAMP_MAX_MS ? SD_RAMP_MAX_MS : ms; }

/* the duck level (linear 0.05..1.0 from hmi_audio_duck_params, which reads the phone's dB; < 0 = none) -> Q15, clamped to
   0.05..1.0; none = duck_soft_level */
static unsigned sd_q15(const ap_conf *c, double vol)
{
    unsigned q = vol < 0 ? (c->duck_soft_level * SD_UNITY + 50u) / 100u : (unsigned)(vol * (double)SD_UNITY + 0.5);
    return q < SD_MIN_Q15 ? SD_MIN_Q15 : q > SD_UNITY ? SD_UNITY : q;
}

static void sd_send(ap_media *m, unsigned q15, unsigned ramp_ms)
{
    struct media_gain g;
    if (!m->aw.started)
        return;
    memset(&g, 0, sizeof g);
    g.q15 = q15;
    g.ramp_ms = ramp_ms;
    g.at_us = us_of(ap_now_ns());
    if (mw_push(&m->aw, ACMD_GAIN, 0, &g, sizeof g, NULL))
        wlcp_log(WL_ERROR, "%s", "soft duck: gain command not queued (out of memory)");
}

static void soft_duck(ap_media *m, unsigned ms, double vol)
{
    unsigned q = sd_q15(m->c, vol), r = sd_ramp_ms(ms);
    sd_log(m, "duck soft (CarPlay music): %.3f over %u ms%s%s", (double)q / SD_UNITY, r,
           vol < 0 ? " (no usable volume from the phone: duck_soft_level)" : "", m->sduck_on ? " (again while ducked)" : "");
    m->sduck_on = 1;
    m->sduck_q15 = q;
    m->sduck_ms = r;
    sd_send(m, q, r);
}

/* the phone's unduck (why NULL), or ours for safety (why set: only while a duck is in force, with the duck's ramp) */
static void soft_unduck(ap_media *m, unsigned ms, const char *why)
{
    unsigned r;
    if (!m->sduck_on)
        return;
    r = why ? m->sduck_ms : sd_ramp_ms(ms);
    if (why)
        sd_log(m, "unduck soft (safety: %s) over %u ms", why, r);
    else
        sd_log(m, "unduck soft over %u ms", r);
    m->sduck_on = 0;
    sd_send(m, SD_UNITY, r);
    if (why)
        sd_flush(m);
}

/* every place that ends a duck for safety: the factory relay's unduck and the soft one, each only when its own duck is in force
   (hau.ducked / sduck_on), so exactly what the prompt's path did is undone */
static void duck_safety(ap_media *m, const char *why)
{
    hmi_audio_unduck(&m->hau, 0, why, ms_of(ap_now_ns()));
    soft_unduck(m, 0, why);
    m->duck_path = MEDIA_DUCK_NONE;
    sd_flush(m);
}

static const char *duck_path_name(int p) { return p == MEDIA_DUCK_SOFT ? "soft" : p == MEDIA_DUCK_FACTORY ? "factory" : "none"; }

/* duck_mode = soft: is CarPlay music what the car plays now? (IPC.md "Ducking"). All three must hold:
   - a music stream (102, or 100 with a media audioType: hmi_audio_kind = media) of the HMI's session is set up;
   - the phone's own modes do not put main audio at the car (modesChanged resources: audio=car while the car's source plays);
   - the HMI's last audio grant (wl: "audio granted media", from responseUpdateMainAudioType) is media: wl drops it to none when
     main audio leaves the phone, when the HMI refuses or does not answer, and when its stand-in goes away.
   Otherwise *why names the first that failed. */
static int carplay_music_plays(const ap_media *m, const char **why)
{
    int i, music = 0;
    for (i = 0; i < 3; i++)
        music |= m->hau_kind[i] == HA_MEDIA && m->hmi_ss && m->hau_ss[i] == m->hmi_ss;
    if (!music)
        *why = "no CarPlay music stream";
    else if (m->modes.audio == MODE_CAR)
        *why = "main audio at the car (phone's modes)";
    else if (m->hau.granted != HA_MEDIA)
        *why = "the HMI's audio grant is not media";
    else
        return 1;
    return 0;
}

/* duck_mode = soft: the phone's duckAudio / unduckAudio of the HMI's session. A prompt keeps the path it started with until its
   unduck (or a safety way back), even when music starts or stops meanwhile: undoing must match what was done. */
static void mixed_duck(ap_media *m, int duck, unsigned ms, double vol)
{
    uint64_t now = ms_of(ap_now_ns());
    if (duck) {
        int path = m->duck_path;
        const char *why = "";
        if (path == MEDIA_DUCK_NONE)
            path = carplay_music_plays(m, &why) ? MEDIA_DUCK_SOFT : MEDIA_DUCK_FACTORY;
        if (path == MEDIA_DUCK_SOFT) {
            soft_duck(m, ms, vol);
        } else {
            char vs[16];
            if (vol < 0)
                snprintf(vs, sizeof vs, "-");
            else
                snprintf(vs, sizeof vs, "%.3f", vol);
            sd_log(m, "duck factory (car source): %u %s to the HMI (%s)", ms, vs,
                   m->duck_path == MEDIA_DUCK_FACTORY ? "again while ducked" : why);
            hmi_audio_duck(&m->hau, ms, vol, now);
        }
        m->duck_path = m->duck_last = path;
        wl_deadline_set(&m->sduck_due, now, m->c->duck_soft_max_ms); /* the only place it is set (a repeated duck renews it) */
        return;
    }
    if (m->duck_path == MEDIA_DUCK_SOFT)
        soft_unduck(m, ms, NULL);
    else if (m->duck_path == MEDIA_DUCK_FACTORY) {
        sd_log(m, "unduck factory (car source): %u to the HMI", ms);
        hmi_audio_unduck(&m->hau, ms, NULL, now);
    } else
        sd_log(m, "unduck over %u ms: no duck in force, nothing to do", sd_ramp_ms(ms));
    m->duck_path = MEDIA_DUCK_NONE;
}

/* the main audio wants of the open streams 100 and 102 to the HMI (hmi_audio.h) */
static void hau_sync(ap_media *m)
{
    unsigned mask = 0;
    int i;
    for (i = 0; i < 3; i++)
        if (m->hau_kind[i] > HA_NONE)
            mask |= 1u << m->hau_kind[i];
    hmi_audio_set_streams(&m->hau, mask, ms_of(ap_now_ns()));
}

/* ---------------- statistics (main loop) ---------------- */

static unsigned long long delta(unsigned long long cur, unsigned long long *prev)
{
    unsigned long long d = cur >= *prev ? cur - *prev : cur; /* a smaller value: the counter restarted with a new stream */
    *prev = cur;
    return d;
}

static unsigned hist_pct(const unsigned *h, unsigned long long n, unsigned pct)
{
    unsigned long long want = (n * pct + 99) / 100, acc = 0;
    unsigned b;
    if (!n)
        return 0;
    for (b = 0; b < MEDIA_DEC_BUCKETS; b++) {
        acc += h[b];
        if (acc >= want)
            return b + 1 > MEDIA_DEC_BUCKETS - 1 ? MEDIA_DEC_BUCKETS - 1 : b + 1; /* upper bound of the bucket, ms */
    }
    return MEDIA_DEC_BUCKETS - 1;
}

static unsigned long long video_drops(const ap_video_stats *s)
{
    return s->drop_no_config + s->drop_wait_idr + s->drop_busy + s->drop_malformed + s->oversize + s->drop_stale;
}

/* the audio thread's counters of slot i since the last call, into the session totals */
static void stats_audio_slot(ap_media *m, int i)
{
    media_audio *a = &m->au[i];
    media_audio_pub p;
    int t = type_ix(a->type);
    if (!a->used || !m->aw.started)
        return;
    mw_lock(&m->aw);
    p = m->apub[i];
    mw_unlock(&m->aw);
    if (p.gen != a->gen || t < 0)
        return;
    m->st.t_au_packets[t] += delta(p.packets, &a->prev_packets);
    m->st.t_au_under[t] += delta(p.underruns, &a->prev_under);
    m->st.t_au_lost[t] += delta(p.lost, &a->prev_lost);
}

size_t media_audio_stat_text(char *buf, size_t cap, media_audio *a, const media_audio_pub *p, unsigned long long ctl_total)
{
    unsigned long long pk0 = a->prev_packets, un0 = a->prev_under, lo0 = a->prev_lost;
    unsigned long long rs = delta(p->resyncs, &a->prev_resync), dp = delta(p->duplicates, &a->prev_dup), lt = delta(p->late, &a->prev_late);
    unsigned long long tj = delta(p->tsjump, &a->prev_tsjump), cl = delta(ctl_total, &a->prev_ctl);
    unsigned long long sp = delta(p->splices, &a->prev_splice);
    char servo[48];
    int n;
    if (!cap)
        return 0;
    servo[0] = 0;
    if (a->type == AP_ST_MAIN_HIGH_AUDIO && p->servo_on)
        snprintf(servo, sizeof servo, " servo_ppm %d splice %llu", p->servo_ppm, sp);
    n = snprintf(buf, cap, "audio %u pk %llu depth %u/%u lat %u under %llu lost %llu resync %llu dup %llu late %llu tsjump %llu "
                 "tsjump_max_ms %lld ctl %llu%s |",
                 a->type, p->packets >= pk0 ? p->packets - pk0 : p->packets, p->depth, p->depth_max, p->latency_ms,
                 p->underruns >= un0 ? p->underruns - un0 : p->underruns, p->lost >= lo0 ? p->lost - lo0 : p->lost, rs, dp, lt, tj,
                 (long long)(p->tsjump_max_us / 1000), cl, servo);
    if (n < 0)
        return 0;
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

static void stats_line(ap_media *m, uint64_t now, int final)
{
    media_stats *s = &m->st;
    media_video_pub v;
    media_cluster_pub cl;
    char line[1800];
    size_t k = 0;
    size_t vq_now = 0, vq_max = 0, vq_items = 0, cq_now = 0, cq_max = 0, cq_items = 0;
    uint64_t vq_wait = 0, cq_wait = 0, dt_ns = now > s->last_ns ? now - s->last_ns : 1;
    unsigned long long fr, dec, drop, bytes, kfr, vst;
    int i;
    int clk_ok = 0;
    char clk_text[32] = "";
    int64_t clk_off = 0;
    uint64_t clk_ns = 0;
    double clk_ppm = 0;
    const void *clk_ss;
#define ADD(...) (k < sizeof line ? (k += (size_t)snprintf(line + k, sizeof line - k, __VA_ARGS__)) : k)
    memset(&v, 0, sizeof v);
    memset(&cl, 0, sizeof cl);
    /* phone clock skew: the change of the clock offset over the period (lat_clock keeps the latest offset), only when it is valid at
       both ends and from the same session (visit 6 live drive, 2026-12-04) */
    pthread_mutex_lock(&m->mx);
    clk_ok = m->clk_ok;
    clk_off = m->clk_off_ns;
    clk_ns = m->clk_ns;
    pthread_mutex_unlock(&m->mx);
    clk_ss = m->rtt_ss;
    if (clk_ok && s->clk_prev_ok && clk_ss == s->clk_prev_ss && clk_ns > s->clk_prev_ns) {
        clk_ppm = (double)(clk_off - s->clk_prev_off_ns) * 1e6 / (double)(clk_ns - s->clk_prev_ns);
        snprintf(clk_text, sizeof clk_text, " clk_ppm %.1f", clk_ppm);
    }
    s->clk_prev_ok = clk_ok;
    s->clk_prev_off_ns = clk_off;
    s->clk_prev_ns = clk_ns;
    s->clk_prev_ss = clk_ss;
    if (m->vw.started) {
        mw_lock(&m->vw);
        v = m->vpub;
        memset(m->vpub.hist, 0, sizeof m->vpub.hist);
        m->vpub.dec_n = m->vpub.dec_sum_ns = m->vpub.dec_max_ns = m->vpub.gap_max_ns = 0;
        memset(&m->vpub.touch, 0, sizeof m->vpub.touch);
        memset(&m->vpub.age, 0, sizeof m->vpub.age);
        mw_unlock(&m->vw);
        mw_take_queue_max(&m->vw, &vq_now, &vq_max, &vq_items, &vq_wait);
    }
    if (m->cw.started) {
        mw_lock(&m->cw);
        cl = m->cpub;
        memset(&m->cpub.age, 0, sizeof m->cpub.age);
        mw_unlock(&m->cw);
        mw_take_queue_max(&m->cw, &cq_now, &cq_max, &cq_items, &cq_wait);
    }
    fr = delta(v.st.frames, &s->v_frames);
    dec = delta(v.st.decoded, &s->v_decoded);
    drop = delta(video_drops(&v.st), &s->v_drops);
    bytes = delta(v.st.bytes, &s->v_bytes);
    kfr = delta(v.st.kf_requests, &s->v_kfreq);
    vst = delta(v.st.drop_stale, &s->v_stale);
    s->t_v_stale += vst;
    s->t_frames += fr;
    s->t_decoded += dec;
    s->t_drops += drop;
    s->t_bytes += bytes;
    s->t_kfreq += kfr;
    for (i = 0; i < MEDIA_DEC_BUCKETS; i++)
        s->hist[i] += v.hist[i];
    if (v.dec_max_ns > s->t_dec_max_ns)
        s->t_dec_max_ns = v.dec_max_ns;
    if (v.gap_max_ns > s->t_gap_max_ns)
        s->t_gap_max_ns = v.gap_max_ns;
    if (vq_wait > s->t_qwait_max_ns)
        s->t_qwait_max_ns = vq_wait;
    if (vq_max > s->t_vq_max)
        s->t_vq_max = vq_max;
    if (cq_max > s->t_cq_max)
        s->t_cq_max = cq_max;
    {
        unsigned long long cfr = delta(cl.cp.frames_out, &s->c_frames), ckeys = delta(cl.cp.keyframes_out, &s->c_kf);
        unsigned long long ckf = delta(cl.cp.kf_requests, &s->c_kfreq), cst = delta(cl.stale, &s->c_stale);
        s->t_c_stale += cst;
        s->t_c_frames += cfr;
        s->t_c_kf += ckeys;
        if (!final) {
            ADD("session %s video rx %llu dec %llu drop %llu stale %llu kfreq %llu dec_ms p50 %u p95 %u max %.1f gap_max_ms %llu kbps %llu "
                "q_kb %llu/%llu q_items_max %llu q_wait_max_ms %llu%s |",
                s->id, fr, dec, drop, vst, kfr, hist_pct(v.hist, v.dec_n, 50), hist_pct(v.hist, v.dec_n, 95), (double)v.dec_max_ns / 1e6, (unsigned long long)(v.gap_max_ns / 1000000u),
                (unsigned long long)(bytes * 8u * 1000000u / (dt_ns / 1000u ? dt_ns / 1000u : 1) / 1000u),
                (unsigned long long)(vq_now / 1024u), (unsigned long long)(vq_max / 1024u), (unsigned long long)vq_items,
                (unsigned long long)(vq_wait / 1000000u), clk_text);
            for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) {
                media_audio *a = &m->au[i];
                media_audio_pub p;
                char atext[320];
                int t = type_ix(a->type);
                if (!a->used || t < 0)
                    continue;
                mw_lock(&m->aw);
                p = m->apub[i];
                m->apub[i].depth_max = m->apub[i].depth;
                mw_unlock(&m->aw);
                if (p.gen != a->gen)
                    continue;
                media_audio_stat_text(atext, sizeof atext, a, &p, audio_ctl_packets(a));
                stats_audio_slot(m, i);
                if (p.depth_max > s->t_depth_max)
                    s->t_depth_max = p.depth_max;
                ADD(" %s", atext);
            }
            ADD(" hid %llu max_ms %.1f avg_ms %.2f | cluster %s frames %llu kf %llu kfreq %llu stale %llu q_kb_max %llu | loop_max_ms %.1f",
                (unsigned long long)s->hid_n, (double)s->hid_max_ns / 1e6, s->hid_n ? (double)s->hid_sum_ns / (double)s->hid_n / 1e6 : 0.0,
                cl.on ? cluster_producer_state_name(cl.state) : "off", cfr, ckeys, ckf, cst,
                (unsigned long long)(cq_max / 1024u), (double)s->loop_max_ns / 1e6);
            ADD(" | touch_ms n %u p50 %u p95 %u max %u out %u age110_ms n %u p50 %u p95 %u max %u out %u age111_ms n %u p50 %u p95 %u max %u "
                "out %u rtt_ms n %u p50 %u max %u",
                v.touch.n, lat_pct(&v.touch, 50), lat_pct(&v.touch, 95), v.touch.max_ms, v.touch.out,
                v.age.n, lat_pct(&v.age, 50), lat_pct(&v.age, 95), v.age.max_ms, v.age.out,
                cl.age.n, lat_pct(&cl.age, 50), lat_pct(&cl.age, 95), cl.age.max_ms, cl.age.out,
                s->rtt.n, lat_pct(&s->rtt, 50), s->rtt.max_ms);
        }
    }
    s->t_hid_n += s->hid_n;
    s->t_hid_sum_ns += s->hid_sum_ns;
    if (s->hid_max_ns > s->t_hid_max_ns)
        s->t_hid_max_ns = s->hid_max_ns;
    if (s->loop_max_ns > s->t_loop_max_ns)
        s->t_loop_max_ns = s->loop_max_ns;
    s->hid_n = s->hid_sum_ns = s->hid_max_ns = s->loop_max_ns = 0;
    memset(&s->rtt, 0, sizeof s->rtt);
    s->last_ns = now;
    if (final) {
        unsigned long long n = 0;
        for (i = 0; i < MEDIA_DEC_BUCKETS; i++)
            n += s->hist[i];
        ADD("session %s end: %llu s, video rx %llu dec %llu drop %llu stale %llu kfreq %llu dec_ms p50 %u p95 %u max %.1f gap_max_ms %llu "
            "avg_kbps %llu q_kb_max %llu q_wait_max_ms %llu | audio",
            s->id, (unsigned long long)((now - s->start_ns) / 1000000000u), s->t_frames, s->t_decoded, s->t_drops, s->t_v_stale, s->t_kfreq,
            hist_pct(s->hist, n, 50), hist_pct(s->hist, n, 95), (double)s->t_dec_max_ns / 1e6,
            (unsigned long long)(s->t_gap_max_ns / 1000000u),
            (unsigned long long)(s->t_bytes * 8u / ((now - s->start_ns) / 1000000u ? (now - s->start_ns) / 1000000u : 1)),
            (unsigned long long)(s->t_vq_max / 1024u), (unsigned long long)(s->t_qwait_max_ns / 1000000u));
        for (i = 0; i < 3; i++)
            if (s->t_au_packets[i])
                ADD(" %d pk %llu under %llu lost %llu", 100 + i, s->t_au_packets[i], s->t_au_under[i], s->t_au_lost[i]);
        ADD(" depth_max %u | hid %llu max_ms %.1f avg_ms %.2f | cluster frames %llu kf %llu stale %llu q_kb_max %llu | loop_max_ms %.1f",
            s->t_depth_max, s->t_hid_n, (double)s->t_hid_max_ns / 1e6, s->t_hid_n ? (double)s->t_hid_sum_ns / (double)s->t_hid_n / 1e6 : 0.0,
            s->t_c_frames, s->t_c_kf, s->t_c_stale, (unsigned long long)(s->t_cq_max / 1024u), (double)s->t_loop_max_ns / 1e6);
    }
#undef ADD
    statlog_write(&s->log, ms_of(now), line);
    s->lines++;
}

static void stats_begin(ap_media *m, uint64_t now)
{
    media_stats *s = &m->st;
    statlog keep = s->log;
    media_video_pub v;
    media_cluster_pub cl;
    size_t a, b, c;
    uint64_t d;
    memset(s, 0, sizeof *s);
    s->log = keep;
    s->on = 1;
    s->start_ns = s->last_ns = now;
    s->next_ns = now + (uint64_t)m->c->stats_log_interval_s * 1000000000ull;
    snprintf(s->id, sizeof s->id, "%s", m->hmi.id[0] ? m->hmi.id : "-");
    /* the counters as they are now: only what happens from here counts */
    memset(&v, 0, sizeof v);
    memset(&cl, 0, sizeof cl);
    if (m->vw.started) {
        mw_lock(&m->vw);
        v = m->vpub;
        memset(m->vpub.hist, 0, sizeof m->vpub.hist);
        m->vpub.dec_n = m->vpub.dec_sum_ns = m->vpub.dec_max_ns = m->vpub.gap_max_ns = 0;
        memset(&m->vpub.touch, 0, sizeof m->vpub.touch);
        memset(&m->vpub.age, 0, sizeof m->vpub.age);
        m->vpub.touch_t0_ns = 0;
        mw_unlock(&m->vw);
        mw_take_queue_max(&m->vw, &a, &b, &c, &d);
    }
    if (m->cw.started) {
        mw_lock(&m->cw);
        cl = m->cpub;
        memset(&m->cpub.age, 0, sizeof m->cpub.age);
        mw_unlock(&m->cw);
        mw_take_queue_max(&m->cw, &a, &b, &c, &d);
    }
    s->v_frames = v.st.frames;
    s->v_decoded = v.st.decoded;
    s->v_drops = video_drops(&v.st);
    s->v_bytes = v.st.bytes;
    s->v_kfreq = v.st.kf_requests;
    s->v_stale = v.st.drop_stale;
    s->c_stale = cl.stale;
    s->c_frames = cl.cp.frames_out;
    s->c_kf = cl.cp.keyframes_out;
    s->c_kfreq = cl.cp.kf_requests;
    {
        char line[80];
        snprintf(line, sizeof line, "session %s start", s->id);
        statlog_write(&s->log, ms_of(now), line);
    }
}

static void stats_end(ap_media *m, uint64_t now)
{
    if (!m->st.on)
        return;
    stats_line(m, now, 1);
    m->st.on = 0;
}

void media_note_input(ap_media *m, uint64_t delay_ns)
{
    m->st.hid_n++;
    m->st.hid_sum_ns += delay_ns;
    if (delay_ns > m->st.hid_max_ns)
        m->st.hid_max_ns = delay_ns;
}

/* touch_ms: only a touch-down on an idle screen (no main-screen data for 250 ms) is timed, to the first frame received after
   it; while the phone streams anyway the next frame says nothing about the touch. One touch at a time. */
#define TOUCH_IDLE_NS 250000000ull
void media_note_touch_down(ap_media *m, uint64_t now_ns)
{
    if (!m->st.on || !m->vw.started || !m->video_on || (m->v_last_data_ns && wl_elapsed_ns(now_ns, m->v_last_data_ns) < TOUCH_IDLE_NS))
        return;
    mw_lock(&m->vw);
    if (!m->vpub.touch_t0_ns)
        m->vpub.touch_t0_ns = now_ns;
    mw_unlock(&m->vw);
}

/* the phone clock for the frame ages (the main-screen session first) and the raw delay of every timing response since the last
   look (at most TIMING_SLOTS behind: a tick comes at least every 500 ms, a response at most every 250 ms) */
static void lat_clock(ap_media *m, uint64_t now_ns)
{
    const ap_session *ss = m->video_ss ? m->video_ss : m->cl_ss ? m->cl_ss : m->hmi_ss;
    int64_t off = 0;
    int ok = ss && ss->tc.synced && timing_offset_ns(&ss->tc, now_ns, &off) == 0;
    pthread_mutex_lock(&m->mx);
    m->clk_ok = ok;
    m->clk_off_ns = off;
    m->clk_ns = now_ns;
    pthread_mutex_unlock(&m->mx);
    if (!ss)
        return;
    if (ss != m->rtt_ss || ss->tc.rtt_count < m->rtt_seen) { /* another session (also one at the same address): from now on */
        m->rtt_ss = ss;
        m->rtt_seen = ss->tc.rtt_count;
    }
    if (ss->tc.rtt_count - m->rtt_seen > TIMING_SLOTS)
        m->rtt_seen = ss->tc.rtt_count - TIMING_SLOTS;
    for (; m->rtt_seen != ss->tc.rtt_count; m->rtt_seen++)
        if (m->st.on)
            lat_add(&m->st.rtt, (int64_t)(ss->tc.rtt_us[m->rtt_seen % TIMING_SLOTS] / 1000u), 0, 4000);
}

void media_note_loop(ap_media *m, uint64_t busy_ns)
{
    if (busy_ns > m->st.loop_max_ns)
        m->st.loop_max_ns = busy_ns;
}

/* ---------------- callbacks (main loop) ---------------- */

static void cb_session_start(void *ctx, ap_session *ss)
{
    ap_media *m = ctx;
    uint64_t now = ms_of(ap_now_ns());
    /* a duck belongs to the HMI session it was made for: the new session must not open at that duck's gain (the old session's
       101 teardown / end is skipped as not-HMI once hmi_ss moves). Exactly the path taken is undone. */
    if (m->duck_path != MEDIA_DUCK_NONE || m->hau.ducked)
        duck_safety(m, "new session");
    m->hmi_ss = ss;
    modes_reset(&m->modes);
    hmi_new_id(&m->hmi, now);
    hmi_update(m, HMI_OFFERED, now);
    wlcp_log(WL_INFO, "hmi: session %s offered%s", m->hmi.id, m->hmi.bt[0] ? "" : " (no phone address in SETUP: the HMI will not list it)");
    stats_end(m, ap_now_ns());
    stats_begin(m, ap_now_ns());
}

static void cb_record(void *ctx, ap_session *ss)
{
    ap_media *m = ctx;
    if (ss != m->hmi_ss)
        return;
    hmi_update(m, HMI_UP, ms_of(ap_now_ns()));
    wlcp_log(WL_INFO, "hmi: session %s up", m->hmi.id);
}

static void cb_session_end(void *ctx, ap_session *ss)
{
    ap_media *m = ctx;
    wlcp_log(WL_INFO, "%s", "session ended");
    if (ss != m->hmi_ss)
        return;
    stats_end(m, ap_now_ns());
    wlcp_log(WL_INFO, "hmi: session %s ended", m->hmi.id);
    hmi_clear(&m->hmi);
    m->hmi_ss = NULL;
    modes_reset(&m->modes);
    memset(m->hau_kind, 0, sizeof m->hau_kind);
    memset(m->hau_ss, 0, sizeof m->hau_ss);
    hau_sync(m);
    duck_safety(m, "session end");
}

static int is_audio(unsigned t) { return t == AP_ST_MAIN_AUDIO || t == AP_ST_ALT_AUDIO || t == AP_ST_MAIN_HIGH_AUDIO; }

static const char *path_name(unsigned type)
{
    return type == AP_ST_MAIN_SCREEN ? "video" : type == AP_ST_ALT_SCREEN ? "cluster" : "audio";
}

static int path_stuck(const ap_media *m, unsigned type)
{
    return type == AP_ST_MAIN_SCREEN ? m->stuck_v : type == AP_ST_ALT_SCREEN ? m->stuck_c : is_audio(type) ? m->stuck_a : 0;
}

static void stuck_exit(ap_media *m, const char *name, const char *why);


static void cb_stream_setup(void *ctx, ap_session *ss, const ap_stream *st)
{
    ap_media *m = ctx;
    if (is_audio(st->type)) {
        unsigned before = m->hau.sent;
        int k = hmi_audio_kind(st->type, st->audio_type);
        m->hau_kind[st->type - 100] = k;
        m->hau_ss[st->type - 100] = ss;
        hau_sync(m);
        if (k > HA_NONE && (before & (1u << k)))
            hmi_audio_stream_started(&m->hau, k, ms_of(ap_now_ns()));
        audio_open(m, ss, st, ap_now_ns());
    }
}

static void video_end(ap_media *m, const char *why)
{
    if (!m->video_on)
        return;
    mw_drop_data(&m->vw);
    push_text(&m->vw, VCMD_END, why);
    m->video_on = 0;
    m->video_ss = NULL;
}

static void cb_stream_connected(void *ctx, ap_session *ss, const ap_stream *st)
{
    ap_media *m = ctx;
    if (path_stuck(m, st->type)) {
        wlcp_log(WL_WARN, "%s: stream %u connected while the %s thread is stuck: its data is not queued", path_name(st->type), st->type,
                 path_name(st->type));
        return;
    }
    if (st->type == AP_ST_MAIN_SCREEN) {
        if (!m->video_ready)
            return;
        video_end(m, "replaced");
        if (mw_push(&m->vw, VCMD_START, 0, st->read_key, 32, NULL)) {
            wlcp_log(WL_ERROR, "%s", "video: main screen not started (out of memory)");
            return;
        }
        m->video_on = 1;
        m->video_ss = ss;
        wlcp_log(WL_INFO, "video: main screen connected (backend %s)", m->vsink ? m->vsink->ops->name : "none");
    } else if (st->type == AP_ST_ALT_SCREEN) {
        if (!m->crx)
            return;
        if (mw_push(&m->cw, CCMD_START, 0, st->read_key, 32, NULL)) {
            wlcp_log(WL_ERROR, "%s", "cluster: alt screen not started (out of memory)");
            return;
        }
        m->cl_on = 1;
        m->cl_ss = ss;
    }
}

static void cb_stream_data(void *ctx, ap_session *ss, const ap_stream *st, const uint8_t *p, size_t n)
{
    ap_media *m = ctx;
    if (st->type == AP_ST_MAIN_SCREEN) {
        if (ss == m->video_ss && m->video_on)
            m->v_last_data_ns = ap_now_ns();
        if (ss == m->video_ss && m->video_on && mw_push(&m->vw, MW_DATA, 0, p, n, NULL))
            wlcp_log(WL_ERROR, "%s", "video: screen bytes not queued (out of memory)");
    } else if (st->type == AP_ST_ALT_SCREEN) {
        if (ss == m->cl_ss && m->cl_on && mw_push(&m->cw, MW_DATA, 0, p, n, NULL))
            wlcp_log(WL_ERROR, "%s", "cluster: alt screen bytes not queued (out of memory)");
    }
    /* audio: read by the audio thread itself; without an open relay (audio_sink none, unsupported format) only counted */
}

static int cb_stream_readable(void *ctx, ap_session *ss, const ap_stream *st)
{
    ap_media *m = ctx;
    if (st->type == AP_ST_MAIN_SCREEN && ss == m->video_ss && m->video_on)
        return mw_room(&m->vw);
    if (st->type == AP_ST_ALT_SCREEN && ss == m->cl_ss && m->cl_on)
        return mw_room(&m->cw);
    if (is_audio(st->type) && audio_find(m, ss, st->type) >= 0)
        return 0;
    return 1;
}

static void cb_stream_teardown(void *ctx, ap_session *ss, const ap_stream *st)
{
    ap_media *m = ctx;
    if (st->type == AP_ST_MAIN_SCREEN && ss == m->video_ss) {
        video_end(m, "teardown");
    } else if (st->type == AP_ST_ALT_SCREEN && ss == m->cl_ss) {
        mw_drop_data(&m->cw);
        if (st->replaced) /* a new SETUP of 111 follows: keep the owner for its connection */
            push_text(&m->cw, CCMD_DETACH, "new SETUP");
        else {
            push_text(&m->cw, CCMD_STOP, "done");
            m->cl_on = 0;
            m->cl_ss = NULL;
        }
    } else if (is_audio(st->type)) {
        int i = audio_find(m, ss, st->type);
        if (i >= 0)
            audio_close(m, i, "teardown");
        m->hau_kind[st->type - 100] = HA_NONE;
        m->hau_ss[st->type - 100] = NULL;
        hau_sync(m);
        /* the prompt stream ended without its unduckAudio (or before it): the car's audio must not stay lowered */
        if (st->type == AP_ST_ALT_AUDIO && ss == m->hmi_ss)
            duck_safety(m, "stream 101 teardown");
        /* soft: a music stream's gain stage ends with the stream; the duck state stays (a new 102 opens at the ducked gain) and
           ends by the unduck, the 101 teardown, the session end, shutdown or duck_soft_max_ms */
    }
}

/* a SETUP of 110, 111 or 100..102 (setup.h stream_accept): refused at once while that path's thread is stuck (and the receiver
   restarts: stage 2); for audio the old stream's socket must be closed by the audio thread before the fixed port binds again */
static int cb_stream_accept(void *ctx, ap_session *ss, unsigned type)
{
    ap_media *m = ctx;
    int t = type_ix(type);
    uint64_t end;
    (void)ss;
    if (path_stuck(m, type)) {
        wlcp_log(WL_ERROR, "SETUP of stream %u refused (503): the %s thread is stuck, not queued behind it", type, path_name(type));
        stuck_exit(m, path_name(type), "a new SETUP needs it");
        return 503;
    }
    if (t < 0 || !m->aw.started)
        return 0;
    end = ap_now_ns() + (uint64_t)AUDIO_FD_WAIT_MS * 1000000ull;
    for (;;) {
        unsigned done;
        struct timespec ts = {0, 500000L};
        mw_lock(&m->aw);
        done = m->au_fd_closed[t];
        mw_unlock(&m->aw);
        if ((int)(done - m->au_close_sent[t]) >= 0)
            return 0;
        if (ap_now_ns() >= end) {
            wlcp_log(WL_WARN, "audio: SETUP of stream %u: the audio thread has not closed the previous stream's socket within %d ms "
                              "(the fixed port may not bind)", type, AUDIO_FD_WAIT_MS);
            return 0;
        }
        nanosleep(&ts, NULL);
    }
}

/* the audio thread's packet / byte counts of slot i into the session's stream (whose own counters the main loop does not move:
   it does not read that socket) */
static void audio_sync_counts(ap_media *m, int i, ap_stream *st)
{
    media_audio *a = &m->au[i];
    media_audio_pub p;
    int j;
    if (!a->used || !a->ss || !m->aw.started)
        return;
    if (!st)
        for (j = 0; j < AP_MAX_STREAMS && !st; j++)
            if (a->ss->st[j].used && a->ss->st[j].type == a->type)
                st = &a->ss->st[j];
    if (!st)
        return;
    mw_lock(&m->aw);
    p = m->apub[i];
    mw_unlock(&m->aw);
    if (p.gen != a->gen)
        return;
    st->packets += delta(p.packets, &a->sync_packets);
    st->bytes += delta(p.bytes, &a->sync_bytes);
    st->bad += delta(p.bad_src, &a->sync_bad);
    if (st->packets && !st->first_data_ns)
        st->first_data_ns = p.last_rx_ns ? p.last_rx_ns : ap_now_ns();
}

static void cb_stream_counts(void *ctx, ap_session *ss, ap_stream *st)
{
    ap_media *m = ctx;
    int i;
    if (is_audio(st->type) && (i = audio_find(m, ss, st->type)) >= 0)
        audio_sync_counts(m, i, st);
}

/* ---------------- public ---------------- */

/* the libnvaudio threads' log lines (error cap, a close left a thread detached): through tlog's queue */
static void nva_log_line(const char *line) { tlog(WL_WARN, "nvaudio: %s", line); }

static int start_worker(ap_media *m, mworker *w, const char *name, unsigned prio, size_t cap, void (*item)(void *, mw_item *, uint64_t),
                        int (*tick)(void *, uint64_t), char *err, size_t errcap)
{
    mw_cfg wc;
    memset(&wc, 0, sizeof wc);
    wc.name = name;
    wc.prio = prio;
    wc.cap_bytes = cap;
    wc.item = item;
    wc.tick = tick;
    wc.wake_main = wake_main;
    wc.ctx = m;
    wc.set_prio = media_test_set_prio;
    wc.stack_kb = m->c->thread_stack_kb;
    if (!strcmp(name, "audio")) {
        wc.fds = at_fds;
        wc.ready = at_ready;
        wc.fini = at_fini;
    }
    if (mw_start(w, &wc)) {
        snprintf(err, errcap, "%s thread not started", name);
        return -1;
    }
    if (w->stack_err)
        wlcp_log(WL_WARN, "media: %s thread: stack size %u KB refused, the system default is used", name, m->c->thread_stack_kb);
    return 0;
}

int media_init(ap_media *m, const ap_conf *c, char *err, size_t errcap)
{
    ap_video_cfg vc;
    memset(m, 0, sizeof *m);
    m->c = c;
    m->wake[0] = m->wake[1] = -1;
    pthread_mutex_init(&m->mx, NULL);
    tlog_init();
    if (pipe(m->wake)) {
        m->wake[0] = m->wake[1] = -1;
        snprintf(err, errcap, "wake pipe not created (errno %d)", errno);
        return -1;
    }
    net_nonblock(m->wake[0]);
    net_nonblock(m->wake[1]);
    fcntl(m->wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(m->wake[1], F_SETFD, FD_CLOEXEC);
    tlog_set_wake(wake_main, m);
    wlcp_log_set_before(tlog_before_log); /* the main loop's lines come after the thread lines queued before them */
    nvaudio_set_log(nva_log_line);
    statlog_init(&m->st.log, c->stats_log_path, c->stats_log_kb * 1024u, c->log_floor_kb);
    if (media_test_vsink) {
        m->vsink = media_test_vsink;
    } else if (!strcmp(c->video_backend, "file")) {
        m->vsink = video_file_create(c->video_file, err, errcap);
    } else if (!strcmp(c->video_backend, "nvss")) {
        video_nvss_cfg nc;
        memset(&nc, 0, sizeof nc);
        snprintf(nc.kd_lib, sizeof nc.kd_lib, "%s", c->video_kd_lib);
        snprintf(nc.nvss_lib, sizeof nc.nvss_lib, "%s", c->video_nvss_lib);
        snprintf(nc.dmdt_path, sizeof nc.dmdt_path, "%s", c->video_dmdt_path);
        nc.layer = c->video_layer;
        nc.output_device = c->video_output_device;
        nc.x = c->video_rect_x;
        nc.y = c->video_rect_y;
        nc.w = c->video_rect_w;
        nc.h = c->video_rect_h;
        nc.fps = c->video_fps ? c->video_fps : c->main.fps;
        nc.dmdt = c->video_dmdt;
        nc.dmdt_ctx = c->video_dmdt_ctx;
        nc.dmdt_restore = c->video_dmdt_restore_ctx;
        nc.spawn_prio = c->prio_main; /* dmdt is spawned from the video thread: it runs at the loop's priority, not the thread's */
        m->nvss_cfg = nc;
        m->nvss_restore = nc.dmdt;
        m->vsink = video_nvss_create(&nc, err, errcap);
    }
    if (strcmp(c->video_backend, "none") && !m->vsink)
        return -1;
    memset(&vc, 0, sizeof vc);
    vc.max_record = c->video_max_record_kb * 1024u;
    vc.keyframe_min_ms = c->keyframe_min_ms;
    vc.keyframe_frames = c->main_keyframe_frames;
    vc.busy_retry_ms = c->video_busy_retry_ms;
    vc.fps = c->video_fps ? c->video_fps : c->main.fps;
    vc.fallback_w = c->main.width;
    vc.fallback_h = c->main.height;
    vc.want_keyframe = vt_want_keyframe;
    vc.decoded = vt_decoded;
    vc.ctx = m;
    if (m->vsink) {
        if (video_init(&m->video, m->vsink, &vc)) {
            snprintf(err, errcap, "video buffers not allocated");
            return -1;
        }
        m->video_ready = 1;
    }
    if (c->cluster_enable && c->alt.enable) {
        cluster_producer_cfg pc;
        m->crx = malloc(sizeof *m->crx);
        if (!m->crx) {
            snprintf(err, errcap, "cluster buffers not allocated");
            return -1;
        }
        memset(m->crx, 0, sizeof *m->crx);
        memset(&pc, 0, sizeof pc);
        pc.src_dir = c->cluster_src_dir[0] ? c->cluster_src_dir : NULL;
        pc.ring_path = c->cluster_ring_path[0] ? c->cluster_ring_path : NULL;
        pc.idr_path = c->cluster_idr_path[0] ? c->cluster_idr_path : NULL;
        pc.create_ring = c->cluster_create_ring;
        pc.keyframe_min_ms = c->keyframe_min_ms;
        pc.owner_idle_ms = c->cluster_owner_idle_ms;
        pc.keyframe_frames = c->alt_keyframe_frames;
        pc.want_keyframe = cl_want_keyframe;
        pc.log = cl_log;
        pc.ctx = m;
        cluster_producer_init(&m->cp, &pc);
    }
    modes_reset(&m->modes);
    ap_loop_prio_init(&m->lp, c->prio_main, 0, prio_writer(c), prio_reader(c));
    ap_loop_prio_sync(&m->lp, 0, "start");
    if (m->video_ready && start_worker(m, &m->vw, "video", c->prio_video_thread, (size_t)c->video_queue_kb * 1024u, vt_item, vt_tick, err, errcap))
        return -1;
    if (m->crx && start_worker(m, &m->cw, "cluster", c->prio_cluster, (size_t)c->cluster_queue_kb * 1024u, ct_item, ct_tick, err, errcap))
        return -1;
    if (strcmp(c->audio_sink, "none") && start_worker(m, &m->aw, "audio", c->prio_audio, 0, at_item, at_tick, err, errcap))
        return -1;
    wlcp_log(WL_INFO, "media threads: video %s (priority %u), cluster %s (%u), audio %s (%u; nvaudio writer %u, microphone reader %u); "
             "stack %u KB; queues %u/%u KB, data older than %u ms dropped; stuck after %u s, restart %u s later; 0 = unchanged%s",
             m->vw.started ? "on" : "off", c->prio_video_thread, m->cw.started ? "on" : "off", c->prio_cluster,
             m->aw.started ? "on" : "off", c->prio_audio, prio_writer(c), prio_reader(c), c->thread_stack_kb, c->video_queue_kb,
             c->cluster_queue_kb, c->queue_max_age_ms, c->thread_stuck_s, c->thread_stuck_exit_s,
             c->prio_video ? " (prio_video is no longer used)" : "");
    hmi_init(&m->hmi, c->hmi_session_path, c->hmi_request_path, c->hmi_refresh_ms);
    hmi_set_hint_path(&m->hmi, c->hmi_hint_path);
    hmi_audio_init(&m->hau, c->hmi_audio_port, c->hmi_refresh_ms);
    m->duck_mode = ap_conf_duck_mode(c);
    m->hau.duck_relay = m->duck_mode != AP_DUCK_OFF; /* off: no duck datagram ever goes to the HMI; soft: only for the car's source */
    wlcp_log(WL_INFO, "ducking: %s%s", ap_duck_mode_name(m->duck_mode),
             !c->duck_relay ? " (duck_relay = no)" :
             m->duck_mode == AP_DUCK_SOFT ? " (CarPlay music playing: airplayd lowers it, nothing to the HMI; else the car's source: "
                                           "relayed to the HMI, connection 155)" :
             m->duck_mode == AP_DUCK_FACTORY ? " (relayed to the HMI: connection 155)" : " (logged only)");
    m->cb.ctx = m;
    m->cb.session_start = cb_session_start;
    m->cb.stream_setup = cb_stream_setup;
    m->cb.stream_connected = cb_stream_connected;
    m->cb.stream_data = cb_stream_data;
    m->cb.stream_teardown = cb_stream_teardown;
    m->cb.stream_readable = cb_stream_readable;
    m->cb.stream_accept = cb_stream_accept;
    m->cb.stream_counts = cb_stream_counts;
    m->cb.record = cb_record;
    m->cb.session_end = cb_session_end;
    return 0;
}

const ap_callbacks *media_callbacks(ap_media *m) { return &m->cb; }

void media_shutdown(ap_media *m, const char *why)
{
    int i;
    video_end(m, why);
    ap_loop_prio_sync(&m->lp, 0, why);
    if (m->cl_on) {
        mw_drop_data(&m->cw);
        push_text(&m->cw, CCMD_STOP, why);
        m->cl_on = 0;
        m->cl_ss = NULL;
    }
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++)
        audio_close(m, i, why);
    stats_end(m, ap_now_ns());
    if (m->hmi_ss) {
        hmi_clear(&m->hmi);
        m->hmi_ss = NULL;
    }
    memset(m->hau_kind, 0, sizeof m->hau_kind);
    memset(m->hau_ss, 0, sizeof m->hau_ss);
    hau_sync(m);
    duck_safety(m, why);
}

/* all threads at once under one deadline (MEDIA_STOP_MS): the supervisor sends SIGKILL 5 s after SIGTERM. The thread lines are
   written while it waits, so none is lost to the bounded queue. */
static void stop_workers(ap_media *m)
{
    mworker *ws[3];
    int *orph[3], i, all;
    uint64_t end = ap_now_ns() + (uint64_t)MEDIA_STOP_MS * 1000000ull;
    ws[0] = &m->vw;
    ws[1] = &m->cw;
    ws[2] = &m->aw;
    orph[0] = &m->orph_v;
    orph[1] = &m->orph_c;
    orph[2] = &m->orph_a;
    tlog_drain();
    for (i = 0; i < 3; i++)
        mw_stop_begin(ws[i]);
    for (;;) {
        struct timespec ts = {0, 2000000L};
        tlog_drain();
        for (all = 1, i = 0; i < 3; i++)
            all &= mw_ended(ws[i]);
        if (all || ap_now_ns() >= end)
            break;
        nanosleep(&ts, NULL);
    }
    tlog_drain();
    for (i = 0; i < 3; i++) {
        const char *name = ws[i]->c.name;
        if (mw_stop_end(ws[i]) < 0) {
            *orph[i] = 1;
            m->orphaned = 1;
            wlcp_log(WL_ERROR, "media: %s thread did not end within %u ms at exit: left running, its objects not freed", name,
                     MEDIA_STOP_MS);
        }
    }
}

void media_free(ap_media *m)
{
    int i;
    media_shutdown(m, "exit");
    stop_workers(m);
    if (!m->orph_a) {
        for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) { /* none normally: the audio thread closed them (at_fini) */
            rt_close(m->art[i], "exit");
            m->art[i] = NULL;
        }
        for (i = 0; i < (int)(sizeof m->art_closing / sizeof m->art_closing[0]); i++) {
            rt_close(m->art_closing[i], "exit");
            m->art_closing[i] = NULL;
        }
    }
    if (!m->orph_v) {
        if (m->video_ready)
            video_free(&m->video);
        if (m->vsink)
            m->vsink->ops->destroy(m->vsink); /* video_nvss: the queued dmdt calls (display context restore), bounded */
        m->vsink = NULL;
        m->video_ready = 0;
    } else if (m->nvss_restore) {
        /* the video thread holds the decoder and its dmdt queue: the display context is restored from here all the same */
        video_nvss_restore(&m->nvss_cfg);
    }
    if (!m->orph_c) {
        free(m->crx);
        m->crx = NULL;
    }
    tlog_drain();
    hmi_audio_close(&m->hau);
    hmi_close(&m->hmi); /* the file without a session (hint) too */
    tlog_drain();
    wlcp_log_set_before(NULL);
    tlog_set_wake(NULL, NULL); /* after this no thread line wakes the pipe (tlog calls the hook under its lock) */
    nvaudio_set_log(NULL);
    if (!m->orphaned) { /* a left thread may still write a keyframe request or a room wake-up into it */
        if (m->wake[0] >= 0)
            close(m->wake[0]);
        if (m->wake[1] >= 0)
            close(m->wake[1]);
        m->wake[0] = m->wake[1] = -1;
    }
}

int media_in_call(const ap_media *m, const ap_session *ss)
{
    int i;
    if (ss != m->hmi_ss)
        return 0;
    if (m->modes.call == MODE_PHONE)
        return 1;
    for (i = 0; i < 3; i++)
        if (m->hau_kind[i] == HA_PHONE && m->hau_ss[i] == ss)
            return 1;
    return 0;
}

void media_phone_command(ap_media *m, ap_session *ss, const char *type, const bp_doc *d, bp_obj params)
{
    if (!strcmp(type, "modesChanged") || !strcmp(type, "changeModes")) {
        char t[128];
        if (ss != m->hmi_ss && m->hmi_ss)
            return;
        if (bp_type_of(d, params) != BP_DICT)
            return;
        if (modes_apply(&m->modes, d, params)) {
            modes_format(&m->modes, t, sizeof t);
            wlcp_log(WL_INFO, "modes: %s (%s)", t, type);
            if (m->hmi.state != HMI_NONE)
                hmi_update(m, m->hmi.state, ms_of(ap_now_ns()));
        }
    } else if (!strcmp(type, "requestUI")) {
        /* visit 5: the phone sends requestUI when the user taps the OEM icon on the CarPlay home screen (/info oemIcon*);
           a factory receiver then shows the car's own UI. The counter goes to the HMI package, which debounces the burst. */
        if (ss != m->hmi_ss || m->hmi.state == HMI_NONE)
            return;
        m->oem_ui = m->oem_ui >= 999999999u ? 1 : m->oem_ui + 1; /* at most 9 digits: the package reads 1..9 */
        wlcp_log(WL_INFO, "hmi: requestUI from the phone (OEM icon) #%u to the HMI", m->oem_ui);
        hmi_update(m, m->hmi.state, ms_of(ap_now_ns()));
    } else if (!strcmp(type, "duckAudio") || !strcmp(type, "unduckAudio")) {
        /* a navigation prompt (stream 101) starts / ends: the factory receiver calls the HMI's duckAudio / unduckAudio, which
           lowers the car's own audio under the prompt (IPC.md "Ducking"); ours goes through the HMI package */
        unsigned ms;
        double vol, raw;
        int how, duck = type[0] == 'd';
        hmi_audio_duck_params(d, params, &ms, &vol, &raw, &how);
        if (duck) { /* volume in dB (IPC.md "Ducking"): "-20.0 dB (level 0.100)" */
            char vt[64];
            hmi_audio_duck_vol_text(raw, how, vol, vt, sizeof vt);
            wlcp_log(WL_INFO, "/command duckAudio durationMs=%u volume=%s", ms, vt);
            if (how == HA_VOL_LINEAR && !m->duck_lin_logged) {
                m->duck_lin_logged = 1;
                wlcp_log(WL_WARN, "/command duckAudio: volume %.3f read as linear (the phone sends dB; logged once)", raw);
            }
        } else
            wlcp_log(WL_INFO, "/command %s durationMs=%u", type, ms);
        if (ss != m->hmi_ss) {
            wlcp_log(WL_INFO, "/command %s: not the HMI's session, not relayed", type);
            return;
        }
        if (m->duck_mode == AP_DUCK_SOFT) { /* CarPlay music: airplayd lowers it; the car's own source: the factory relay */
            mixed_duck(m, duck, ms, vol);
            return;
        }
        if (!m->hau.duck_relay)
            return;
        if (duck) {
            m->duck_last = MEDIA_DUCK_FACTORY;
            hmi_audio_duck(&m->hau, ms, vol, ms_of(ap_now_ns()));
        } else
            hmi_audio_unduck(&m->hau, ms, NULL, ms_of(ap_now_ns()));
    }
}

void media_hmi_poll(ap_media *m, uint64_t now_ns)
{
    int r = hmi_poll_request(&m->hmi);
    wl_deadline_set(&m->hmi_poll, ms_of(now_ns), 500);
    if (r == HMI_REQ_NONE || !m->hmi_ss)
        return;
    if (r == HMI_REQ_CONNECT) {
        wlcp_log(WL_INFO, "hmi: connect request for session %s: requestUI to the phone", m->hmi.id);
        events_request_ui(&m->hmi_ss->ev, NULL);
    } else {
        ap_session *ss = m->hmi_ss;
        wlcp_log(WL_INFO, "hmi: disconnect request for session %s: TEARDOWN and drop", m->hmi.id);
        if (m->disconnect)
            m->disconnect(m->disconnect_ctx, ss);
    }
}

/* stage 2 (media.h): the main loop ends, the process exits with MEDIA_EXIT_STUCK and the supervisor restarts it */
static void stuck_exit(ap_media *m, const char *name, const char *why)
{
    if (m->exit_code)
        return;
    m->exit_code = MEDIA_EXIT_STUCK;
    wlcp_log(WL_ERROR, "media: %s thread still stuck (%s): airplayd stops (exit status %d), the supervisor restarts it", name, why,
             MEDIA_EXIT_STUCK);
    wlcp_log(WL_WARN, "%s", "media: on QNX a thread blocked in a call to a hung resource manager (REPLY-blocked) may keep the process "
                            "alive after exit; the supervisor's SIGKILL and stuck-pid handling cover that");
}

/* stage 1: a thread in one step for longer than thread_stuck_s: logged once, the sessions of its streams ended (their teardown
   queues the end commands, which the thread works through when it moves again), new streams of its path refused; the main loop
   and its heartbeat go on. The flag clears only when the stamp of that step changed. Stage 2 after thread_stuck_exit_s more. */
static void stuck_check(ap_media *m, int ix, uint64_t now)
{
    mworker *w = ix == 0 ? &m->vw : ix == 1 ? &m->cw : &m->aw;
    int *flag = ix == 0 ? &m->stuck_v : ix == 1 ? &m->stuck_c : &m->stuck_a;
    uint64_t stamp = mw_busy_stamp(w), lim = (uint64_t)m->c->thread_stuck_s * 1000000000ull;
    uint64_t busy = stamp ? wl_elapsed_ns(now, stamp) : 0;
    ap_session *ss[MEDIA_AUDIO_SLOTS + 1];
    int n = 0, i, j;
    if (*flag) {
        if (stamp != m->stuck_stamp[ix]) {
            *flag = 0;
            wlcp_log(WL_INFO, "media: %s thread moves again (that step ended after about %llu ms): new streams on it accepted again",
                     w->c.name, (unsigned long long)(wl_elapsed_ns(now, m->stuck_stamp[ix]) / 1000000u));
        } else if (wl_elapsed_ns(now, m->stuck_at_ns[ix]) >= (uint64_t)m->c->thread_stuck_exit_s * 1000000000ull) {
            char why[64];
            snprintf(why, sizeof why, "the same step %llu s after the first report", (unsigned long long)m->c->thread_stuck_exit_s);
            stuck_exit(m, w->c.name, why);
        }
        return;
    }
    if (!stamp || busy < lim)
        return;
    *flag = 1;
    m->stuck_stamp[ix] = stamp;
    m->stuck_at_ns[ix] = now;
    if (ix == 0 && m->video_ss)
        ss[n++] = m->video_ss;
    else if (ix == 1 && m->cl_ss)
        ss[n++] = m->cl_ss;
    else if (ix == 2)
        for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) {
            if (!m->au[i].used)
                continue;
            for (j = 0; j < n && ss[j] != m->au[i].ss; j++)
                ;
            if (j == n)
                ss[n++] = m->au[i].ss;
        }
    wlcp_log(WL_ERROR, "media: %s thread stuck for %llu ms in one step: %d session(s) ended, new %s streams refused, the receiver goes "
                       "on; it restarts if that step has not ended %u s from now", w->c.name, (unsigned long long)(busy / 1000000u), n,
             w->c.name, m->c->thread_stuck_exit_s);
    for (i = 0; i < n; i++)
        if (m->end_session)
            m->end_session(m->end_ctx, ss[i], "media thread stuck");
}

int media_exit_code(const ap_media *m) { return m->exit_code; }

void media_tick(ap_media *m, uint64_t now_ns)
{
    uint64_t now_ms = ms_of(now_ns);
    int kfm, kfa, i;
    tlog_drain();
    lat_clock(m, now_ns);
    pthread_mutex_lock(&m->mx);
    kfm = m->kf_main;
    kfa = m->kf_alt;
    m->kf_main = m->kf_alt = 0;
    pthread_mutex_unlock(&m->mx);
    if (kfm && m->video_ss && m->video_on)
        events_force_keyframe(&m->video_ss->ev, m->c->main.uuid);
    if (kfa && m->cl_ss && m->cl_on)
        events_force_keyframe(&m->cl_ss->ev, m->c->alt.uuid);
    if (m->aw.started) /* the audio thread's receive counts as session activity (idle check of ctrl_conn) */
        for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) {
            uint64_t rx;
            if (!m->au[i].used)
                continue;
            mw_lock(&m->aw);
            rx = m->apub[i].gen == m->au[i].gen ? m->apub[i].last_rx_ns : 0;
            mw_unlock(&m->aw);
            if (rx > m->au[i].ss->last_activity_ns)
                m->au[i].ss->last_activity_ns = rx;
            audio_sync_counts(m, i, NULL); /* the "stats" lines and the stream's close line see the audio thread's counts */
        }
    for (i = 0; i < 3; i++)
        stuck_check(m, i, now_ns);
    hmi_tick(&m->hmi, now_ms);
    hmi_audio_tick(&m->hau, now_ms);
    if (m->duck_path != MEDIA_DUCK_NONE && wl_deadline_due(&m->sduck_due, now_ms)) {
        char why[48];
        snprintf(why, sizeof why, "no unduck within %u ms", m->c->duck_soft_max_ms);
        duck_safety(m, why); /* the prompt's own path: the soft gain back to 1.0, or our unduck to the HMI */
    }
    if (!wl_deadline_waiting(&m->hmi_poll, now_ms))
        media_hmi_poll(m, now_ns);
    if (m->st.on && now_ns >= m->st.next_ns) {
        stats_line(m, now_ns, 0);
        m->st.next_ns = now_ns + (uint64_t)m->c->stats_log_interval_s * 1000000000ull;
    }
    tlog_drain();
}

int media_timeout_ms(const ap_media *m, uint64_t now_ns)
{
    int t = 500, h; /* the liveness check of the media threads runs at least this often */
    uint64_t now_ms = ms_of(now_ns);
    if (m->st.on) {
        h = now_ns >= m->st.next_ns ? 0 : (int)((m->st.next_ns - now_ns) / 1000000u) + 1;
        if (h < t)
            t = h;
    }
    t = wl_sooner_ms(t, hmi_timeout_ms(&m->hmi, now_ms));
    t = wl_sooner_ms(t, hmi_audio_timeout_ms(&m->hau, now_ms));
    if (m->duck_path != MEDIA_DUCK_NONE)
        t = wl_sooner_ms(t, wl_deadline_left_ms(&m->sduck_due, now_ms));
    return t;
}

int media_test_audio_gain(ap_media *m, unsigned type, unsigned *q15)
{
    int i;
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++)
        if (m->art[i] && m->art[i]->type == type) {
            if (!m->art[i]->gsink)
                return 0;
            *q15 = sd_sink_target(m->art[i]->gsink);
            return 1;
        }
    return -1;
}

int media_settle(ap_media *m, unsigned wait_ms)
{
    uint64_t end = ap_now_ns() + (uint64_t)wait_ms * 1000000ull;
    mworker *ws[3];
    int i;
    ws[0] = &m->vw;
    ws[1] = &m->cw;
    ws[2] = &m->aw;
    for (;;) {
        int idle = 1;
        for (i = 0; i < 3; i++) {
            if (!ws[i]->started)
                continue;
            mw_lock(ws[i]);
            if (ws[i]->head || ws[i]->busy_since_ns || !ws[i]->prio_known)
                idle = 0;
            mw_unlock(ws[i]);
        }
        if (idle) {
            tlog_drain();
            return 0;
        }
        if (ap_now_ns() >= end)
            return -1;
        {
            struct timespec ts = {0, 1000000L};
            nanosleep(&ts, NULL);
        }
    }
}

int media_wait_released(ap_media *m, unsigned wait_ms)
{
    static const char *const NAME[3] = {"video (decoder)", "cluster (ring owner)", "audio"};
    uint64_t t0 = ap_now_ns(), end = t0 + (uint64_t)wait_ms * 1000000ull;
    mworker *ws[3];
    int i;
    ws[0] = &m->vw;
    ws[1] = &m->cw;
    ws[2] = &m->aw;
    for (;;) {
        int held[3] = {0, 0, 0};
        for (i = 0; i < 3; i++) {
            if (!ws[i]->started)
                continue;
            mw_lock(ws[i]);
            held[i] = ws[i]->head || ws[i]->busy_since_ns || (i == 0 && (m->vpub.open || m->vpub.active)) || (i == 1 && m->cpub.on) ||
                      (i == 2 && m->au_closing);
            mw_unlock(ws[i]);
        }
        tlog_drain();
        if (!held[0] && !held[1] && !held[2]) {
            wlcp_log(WL_INFO, "media: decoder, ring owner and audio released (%llu ms)", (unsigned long long)((ap_now_ns() - t0) / 1000000u));
            return 0;
        }
        if (ap_now_ns() >= end) {
            char what[96];
            size_t k = 0;
            what[0] = 0;
            for (i = 0; i < 3; i++)
                if (held[i] && k < sizeof what)
                    k += (size_t)snprintf(what + k, sizeof what - k, "%s%s", k ? ", " : "", NAME[i]);
            wlcp_log(WL_WARN, "media: not released within %u ms: %s (yielded all the same)", wait_ms, what);
            return -1;
        }
        {
            struct timespec ts = {0, 2000000L};
            nanosleep(&ts, NULL);
        }
    }
}

void media_status(ap_media *m, char *out, size_t cap)
{
    char modes[128], au[48] = "", ha[80];
    const char *video = "off", *cl = "off";
    int i, mic_on = 0;
    size_t k = 0;
    modes_format(&m->modes, modes, sizeof modes);
    hmi_audio_format(&m->hau, ha, sizeof ha);
    for (i = 0; i < MEDIA_AUDIO_SLOTS; i++) {
        if (m->au[i].used && k + 6 < sizeof au)
            k += (size_t)snprintf(au + k, sizeof au - k, "%s%u", k ? "," : "", m->au[i].type);
        mic_on |= m->au[i].used && m->au[i].mic;
    }
    if (m->video_on) {
        mw_lock(&m->vw);
        video = m->stuck_v ? "stuck" : m->vpub.open ? "open" : m->vpub.busy ? "busy" : "waiting";
        mw_unlock(&m->vw);
    }
    if (m->cl_on) {
        mw_lock(&m->cw);
        cl = m->stuck_c ? "stuck" : cluster_producer_state_name(m->cpub.state);
        mw_unlock(&m->cw);
    }
    snprintf(out, cap, "session=%s %s video=%s cluster=%s audio=%s mic=%s %s duck=%s ducked=%s duckpath=%s",
             m->hmi.state == HMI_UP ? "up" : m->hmi.state == HMI_OFFERED ? "offered" : "none", modes, video, cl, k ? au : "none",
             mic_on ? "on" : "off", ha, ap_duck_mode_name(m->duck_mode),
             (m->duck_mode == AP_DUCK_SOFT ? m->duck_path != MEDIA_DUCK_NONE : m->hau.ducked) ? "on" : "off",
             duck_path_name(m->duck_last));
}

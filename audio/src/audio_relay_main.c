/* SPDX-License-Identifier: GPL-3.0-or-later */
/* audio_relay: small test daemon around the relay. Owns one UDP socket per configured stream, feeds the relay, runs the sinks, and
   optionally sends a microphone uplink from a WAV file. One thread, a poll() loop, a key = value config file (see
   audio_relay.conf.example), a log with a size cap, a pid file, SIGTERM/SIGINT for a clean stop.
   Keys come from files and are never logged; addresses are logged masked (last octet only).
   Usage: audio_relay -c <config file> */
#include "alog.h"
#include "mic.h"
#include "relay.h"
#include "rtp.h"
#include "sink.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_STREAMS 4
#define CONF_MAX 8192

struct stream_conf {
    int used;
    struct relay_cfg rc;
    char listen_ip[48], key_file[200], wav[200], udp_ip[48];
    unsigned listen_port, udp_port, udp_rate, udp_channels, udp_fpp, udp_pt;
    uint32_t udp_ssrc;
};

struct conf {
    char log_path[200], pid_path[200];
    unsigned log_cap_kb, stats_s;
    int log_level;
    struct stream_conf s[MAX_STREAMS];
    int mic_on, mic_loop;
    char mic_key_file[200], mic_source[200], mic_ip[48];
    unsigned mic_port, mic_rate, mic_bitrate, mic_pt, mic_frame_ms;
    uint32_t mic_ssrc;
};

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static int parse_uint(const char *v, unsigned long max, unsigned *out)
{
    char *e;
    unsigned long x;
    if (!*v) return -1;
    x = strtoul(v, &e, 0);
    if (*e || x > max) return -1;
    *out = (unsigned)x;
    return 0;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcmp(v, "yes") || !strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "true")) { *out = 1; return 0; }
    if (!strcmp(v, "no") || !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false")) { *out = 0; return 0; }
    return -1;
}

static int copy_str(char *dst, size_t cap, const char *v)
{
    if (strlen(v) >= cap) return -1;
    strcpy(dst, v);
    return 0;
}

/* "a.b.c.d:port" */
static int parse_addr(const char *v, char *ip, size_t ipcap, unsigned *port)
{
    const char *c = strrchr(v, ':');
    struct in_addr a;
    char tmp[48];
    if (!c || (size_t)(c - v) >= sizeof tmp || (size_t)(c - v) >= ipcap) return -1;
    memcpy(tmp, v, (size_t)(c - v));
    tmp[c - v] = 0;
    if (inet_pton(AF_INET, tmp, &a) != 1 || parse_uint(c + 1, 65535, port) != 0 || *port == 0) return -1;
    strcpy(ip, tmp);
    return 0;
}

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static int parse_hex(const char *v, uint8_t *out, size_t cap, size_t *len)
{
    size_t n = 0;
    while (*v) {
        int a, b;
        if (*v == ' ' || *v == ':') { v++; continue; }
        a = hexval(v[0]); b = v[1] ? hexval(v[1]) : -1;
        if (a < 0 || b < 0 || n >= cap) return -1;
        out[n++] = (uint8_t)(a << 4 | b);
        v += 2;
    }
    *len = n;
    return 0;
}

/* 32-byte key as 64 hex digits (blanks and newlines ignored). The contents never reach the log. */
static int read_key(const char *path, uint8_t key[32])
{
    char buf[256], hex[65];
    size_t n, k = 0;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == ' ' || buf[i] == '\n' || buf[i] == '\r' || buf[i] == '\t') continue;
        if (k >= 64 || hexval(buf[i]) < 0) { memset(buf, 0, sizeof buf); return -1; }
        hex[k++] = buf[i];
    }
    memset(buf, 0, sizeof buf);
    hex[k] = 0;
    if (k != 64) return -1;
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]));
    memset(hex, 0, sizeof hex);
    return 0;
}

static void conf_defaults(struct conf *c)
{
    memset(c, 0, sizeof *c);
    c->log_cap_kb = 64;
    c->log_level = AL_INFO;
    c->stats_s = 10;
    c->mic_rate = 16000;
    c->mic_frame_ms = 20;
    for (int i = 0; i < MAX_STREAMS; i++) c->s[i].rc.adaptive = -1;
}

static int set_stream(struct stream_conf *s, const char *k, const char *v)
{
    struct relay_cfg *r = &s->rc;
    size_t len;
    int b;
    s->used = 1;
    if (!strcmp(k, "type")) return parse_uint(v, 255, &r->stream_type);
    if (!strcmp(k, "listen")) return parse_addr(v, s->listen_ip, sizeof s->listen_ip, &s->listen_port);
    if (!strcmp(k, "key_file")) return copy_str(s->key_file, sizeof s->key_file, v);
    if (!strcmp(k, "codec")) {
        if (!strcmp(v, "aac") || !strcmp(v, "aac-lc")) r->codec = AUDIO_CODEC_AAC_LC;
        else if (!strcmp(v, "opus")) r->codec = AUDIO_CODEC_OPUS;
        else return -1;
        return 0;
    }
    if (!strcmp(k, "rate")) return parse_uint(v, 192000, &r->rate);
    if (!strcmp(k, "channels")) return parse_uint(v, 2, &r->channels);
    if (!strcmp(k, "spf")) return parse_uint(v, CODEC_MAX_FRAMES, &r->spf);
    if (!strcmp(k, "rtp_clock")) return parse_uint(v, 192000, &r->rtp_clock);
    if (!strcmp(k, "out_rate")) return parse_uint(v, 48000, &r->out_rate);
    if (!strcmp(k, "latency_ms")) return parse_uint(v, 5000, &r->latency_ms);
    if (!strcmp(k, "min_latency_ms")) return parse_uint(v, 5000, &r->min_latency_ms);
    if (!strcmp(k, "max_latency_ms")) return parse_uint(v, 5000, &r->max_latency_ms);
    if (!strcmp(k, "adaptive")) {
        if (!strcmp(v, "auto")) { r->adaptive = -1; return 0; }
        if (parse_bool(v, &b) != 0) return -1;
        r->adaptive = b;
        return 0;
    }
    if (!strcmp(k, "asc")) { if (parse_hex(v, r->asc, sizeof r->asc, &len) != 0 || len < 2) return -1; r->asc_len = len; return 0; }
    if (!strcmp(k, "aac_decoder")) {
        if (!strcmp(v, "auto")) r->aac_backend = AAC_BACKEND_AUTO;
        else if (!strcmp(v, "faad2") || !strcmp(v, "faad")) r->aac_backend = AAC_BACKEND_FAAD;
        else if (!strcmp(v, "nvmedia")) r->aac_backend = AAC_BACKEND_NVMEDIA;
        else return -1;
        return 0;
    }
    if (!strcmp(k, "wav")) return copy_str(s->wav, sizeof s->wav, v);
    if (!strcmp(k, "udp")) return parse_addr(v, s->udp_ip, sizeof s->udp_ip, &s->udp_port);
    if (!strcmp(k, "udp_rate")) return parse_uint(v, 192000, &s->udp_rate);
    if (!strcmp(k, "udp_channels")) return parse_uint(v, 2, &s->udp_channels);
    if (!strcmp(k, "udp_frames")) return parse_uint(v, 1000, &s->udp_fpp);
    if (!strcmp(k, "udp_pt")) return parse_uint(v, 127, &s->udp_pt);
    if (!strcmp(k, "udp_ssrc")) { unsigned x; if (parse_uint(v, 0xffffffffUL, &x) != 0) return -1; s->udp_ssrc = x; return 0; }
    return -1;
}

static int conf_set(struct conf *c, const char *k, const char *v)
{
    unsigned x;
    if (!strcmp(k, "log_path")) return copy_str(c->log_path, sizeof c->log_path, v);
    if (!strcmp(k, "pid_path")) return copy_str(c->pid_path, sizeof c->pid_path, v);
    if (!strcmp(k, "log_cap_kb")) return parse_uint(v, ALOG_CAP_MAX / 1024, &c->log_cap_kb);
    if (!strcmp(k, "log_level")) { if (parse_uint(v, 3, &x) != 0) return -1; c->log_level = (int)x; return 0; }
    if (!strcmp(k, "stats_interval_s")) return parse_uint(v, 3600, &c->stats_s);
    if (!strncmp(k, "stream", 6) && k[6] >= '0' && k[6] < '0' + MAX_STREAMS && k[7] == '.') return set_stream(&c->s[k[6] - '0'], k + 8, v);
    if (!strncmp(k, "mic.", 4)) {
        const char *m = k + 4;
        c->mic_on = 1;
        if (!strcmp(m, "dest")) return parse_addr(v, c->mic_ip, sizeof c->mic_ip, &c->mic_port);
        if (!strcmp(m, "key_file")) return copy_str(c->mic_key_file, sizeof c->mic_key_file, v);
        if (!strcmp(m, "source")) return copy_str(c->mic_source, sizeof c->mic_source, v);
        if (!strcmp(m, "loop")) return parse_bool(v, &c->mic_loop);
        if (!strcmp(m, "rate")) return parse_uint(v, 48000, &c->mic_rate);
        if (!strcmp(m, "bitrate")) return parse_uint(v, 510000, &c->mic_bitrate);
        if (!strcmp(m, "pt")) return parse_uint(v, 127, &c->mic_pt);
        if (!strcmp(m, "frame_ms")) return parse_uint(v, 60, &c->mic_frame_ms);
        if (!strcmp(m, "ssrc")) { if (parse_uint(v, 0xffffffffUL, &x) != 0) return -1; c->mic_ssrc = x; return 0; }
        return -1;
    }
    return -1;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    if (e - s >= 2 && s[0] == '"' && e[-1] == '"') { e[-1] = 0; s++; }
    return s;
}

static int conf_load(struct conf *c, const char *path, char *err, size_t errcap)
{
    char buf[CONF_MAX + 1], *line, *save = NULL;
    size_t n;
    int ln = 0;
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errcap, "cannot open the config file"); return -1; }
    n = fread(buf, 1, CONF_MAX + 1, f);
    fclose(f);
    if (n > CONF_MAX) { snprintf(err, errcap, "config file larger than %d bytes", CONF_MAX); return -1; }
    buf[n] = 0;
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq, *k, *v;
        ln++;
        k = trim(line);
        if (!*k || *k == '#') continue;
        eq = strchr(k, '=');
        if (!eq) { snprintf(err, errcap, "line %d: no '='", ln); return -1; }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        if (conf_set(c, k, v) != 0) { snprintf(err, errcap, "line %d: bad key or value for '%.40s'", ln, k); return -1; }
    }
    return 0;
}

static int udp_bind(const char *ip, unsigned port)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), rcv = 256 * 1024;
    if (fd < 0) return -1;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

static int pid_claim(const char *path)
{
    char b[32];
    FILE *f;
    if (!*path) return 0;
    f = fopen(path, "r");
    if (f) {
        long p = 0;
        if (fgets(b, sizeof b, f)) p = strtol(b, NULL, 10);
        fclose(f);
        if (p > 0 && p != (long)getpid() && kill((pid_t)p, 0) == 0) return -1;
    }
    f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "%ld\n", (long)getpid());
    fclose(f);
    return 0;
}

struct mic_tx { int fd; struct sockaddr_in to; };
static int mic_emit(void *ctx, const uint8_t *pkt, size_t n)
{
    struct mic_tx *t = ctx;
    sendto(t->fd, pkt, n, 0, (const struct sockaddr *)&t->to, sizeof t->to);
    return 0;   /* a lost uplink datagram is not fatal; the counter still moves on */
}

static void log_stats(int i, relay *r)
{
    const struct relay_stats *s = relay_get_stats(r);
    alog(AL_INFO, "stream%d: packets=%llu malformed=%llu decrypt_fail=%llu dup=%llu late=%llu lost=%llu reordered=%llu "
         "concealed=%llu decode_err=%llu resync=%llu underrun=%llu frames_out=%llu sink_err=%llu latency_ms=%u replayed=%llu replay_old=%llu "
         "seq_mismatch=%llu", i,
         (unsigned long long)s->packets, (unsigned long long)s->malformed, (unsigned long long)s->decrypt_fail,
         (unsigned long long)s->duplicates, (unsigned long long)s->late, (unsigned long long)s->lost,
         (unsigned long long)s->reordered, (unsigned long long)s->concealed, (unsigned long long)s->decode_errors,
         (unsigned long long)s->resyncs, (unsigned long long)s->underruns, (unsigned long long)s->frames_out,
         (unsigned long long)s->sink_errors, relay_latency_ms(r), (unsigned long long)s->replayed,
         (unsigned long long)s->replay_old, (unsigned long long)s->seq_mismatch);
}

int main(int argc, char **argv)
{
    static struct conf c;
    char err[160], m1[24];
    const char *cpath = NULL;
    relay *rl[MAX_STREAMS] = { 0 };
    audio_sink *sk[MAX_STREAMS] = { 0 };
    int fds[MAX_STREAMS], nstreams = 0, rc = 1;
    mic *mc = NULL;
    audio_source *src = NULL;
    struct mic_tx tx = { -1, { 0 } };
    int64_t mic_t0 = 0, last_stats;
    uint64_t mic_frames = 0;
    struct sigaction sa;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) cpath = argv[++i];
        else { fprintf(stderr, "usage: audio_relay -c <config file>\n"); return 2; }
    }
    if (!cpath) { fprintf(stderr, "usage: audio_relay -c <config file>\n"); return 2; }
    for (int i = 0; i < MAX_STREAMS; i++) fds[i] = -1;
    conf_defaults(&c);
    if (conf_load(&c, cpath, err, sizeof err) != 0) { fprintf(stderr, "audio_relay: %s\n", err); return 2; }
    if (alog_open(c.log_path, c.log_cap_kb * 1024u, c.log_level) != 0) { fprintf(stderr, "audio_relay: cannot open the log\n"); return 2; }
    if (pid_claim(c.pid_path) != 0) { alog(AL_ERROR, "another instance runs or the pid file cannot be written"); alog_close(); return 3; }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    for (int i = 0; i < MAX_STREAMS; i++) {
        struct stream_conf *s = &c.s[i];
        audio_sink *w = NULL, *u = NULL;
        if (!s->used) continue;
        if (!s->listen_port || !s->rc.codec || !*s->key_file || (!*s->wav && !s->udp_port)) {
            alog(AL_ERROR, "stream%d: listen, codec, key_file and a sink (wav or udp) are required", i); goto out;
        }
        if (read_key(s->key_file, s->rc.key) != 0) { alog(AL_ERROR, "stream%d: key file unreadable or not 64 hex digits", i); goto out; }
        if (*s->wav && !(w = sink_wav_open(s->wav))) { alog(AL_ERROR, "stream%d: wav sink", i); goto out; }
        if (s->udp_port) {
            struct sink_pcm_udp_cfg uc;
            memset(&uc, 0, sizeof uc);
            uc.host = s->udp_ip; uc.port = s->udp_port;
            uc.rate = s->udp_rate ? s->udp_rate : (s->rc.codec == AUDIO_CODEC_AAC_LC ? 48000 : (s->rc.rate ? s->rc.rate : 16000));
            uc.channels = s->udp_channels ? s->udp_channels : (s->rc.codec == AUDIO_CODEC_AAC_LC ? 2 : 1);
            uc.frames_per_packet = s->udp_fpp; uc.payload_type = s->udp_pt; uc.ssrc = s->udp_ssrc;
            u = sink_pcm_udp_open(&uc, err, sizeof err);
            if (!u) { sink_close(w); alog(AL_ERROR, "stream%d: %s", i, err); goto out; }
            /* Opus decodes straight at the receiver's rate when it can */
            if (s->rc.codec == AUDIO_CODEC_OPUS && !s->rc.out_rate &&
                (uc.rate == 8000 || uc.rate == 12000 || uc.rate == 16000 || uc.rate == 24000 || uc.rate == 48000)) s->rc.out_rate = uc.rate;
        }
        sk[i] = w && u ? sink_tee_open(w, u) : w ? w : u;
        if (!sk[i]) { sink_close(w); sink_close(u); goto out; }
        rl[i] = relay_open(&s->rc, sk[i], err, sizeof err);
        memset(s->rc.key, 0, sizeof s->rc.key);
        if (!rl[i]) { alog(AL_ERROR, "stream%d: %s", i, err); goto out; }
        fds[i] = udp_bind(s->listen_ip, s->listen_port);
        if (fds[i] < 0) { alog(AL_ERROR, "stream%d: cannot bind %s:%u", i, alog_mask_ipv4(s->listen_ip, m1, sizeof m1), s->listen_port); goto out; }
        alog(AL_INFO, "stream%d: type %u, %s %u Hz %u ch, decoder %s -> %u Hz %u ch, latency %u ms%s, listen %s:%u, sink%s%s", i,
             s->rc.stream_type, s->rc.codec == AUDIO_CODEC_AAC_LC ? "AAC-LC" : "Opus", s->rc.rate ? s->rc.rate : 0,
             s->rc.channels, relay_backend(rl[i]), relay_out_rate(rl[i]), relay_out_channels(rl[i]), relay_latency_ms(rl[i]),
             s->rc.adaptive == 1 || (s->rc.adaptive < 0 && s->rc.codec == AUDIO_CODEC_OPUS) ? " adaptive" : "",
             alog_mask_ipv4(s->listen_ip, m1, sizeof m1), s->listen_port, *s->wav ? " wav" : "", s->udp_port ? " pcm-udp" : "");
        nstreams++;
    }
    if (c.mic_on) {
        struct mic_cfg mcfg;
        memset(&mcfg, 0, sizeof mcfg);
        if (!c.mic_port || !*c.mic_key_file || !*c.mic_source) { alog(AL_ERROR, "mic: dest, key_file and source are required"); goto out; }
        if (read_key(c.mic_key_file, mcfg.key) != 0) { alog(AL_ERROR, "mic: key file unreadable or not 64 hex digits"); goto out; }
        src = source_wav_open(c.mic_source, c.mic_loop);
        if (!src) { alog(AL_ERROR, "mic: source file unreadable (16-bit PCM WAV needed)"); goto out; }
        mcfg.rate = c.mic_rate; mcfg.channels = 1; mcfg.frame_ms = c.mic_frame_ms; mcfg.bitrate = c.mic_bitrate;
        mcfg.payload_type = c.mic_pt; mcfg.ssrc = c.mic_ssrc; mcfg.src_rate = src->rate; mcfg.src_channels = src->channels;
        tx.fd = socket(AF_INET, SOCK_DGRAM, 0);
        tx.to.sin_family = AF_INET;
        tx.to.sin_port = htons((uint16_t)c.mic_port);
        inet_pton(AF_INET, c.mic_ip, &tx.to.sin_addr);
        mc = tx.fd >= 0 ? mic_open(&mcfg, mic_emit, &tx, err, sizeof err) : NULL;
        memset(mcfg.key, 0, sizeof mcfg.key);
        if (!mc) { alog(AL_ERROR, "mic: %s", tx.fd >= 0 ? err : "socket"); goto out; }
        mic_t0 = audio_now_us();
        alog(AL_INFO, "mic: Opus %u Hz mono %u ms from a WAV source (%u Hz %u ch) to %s:%u", c.mic_rate, c.mic_frame_ms, src->rate,
             src->channels, alog_mask_ipv4(c.mic_ip, m1, sizeof m1), c.mic_port);
    }
    if (!nstreams && !mc) { alog(AL_ERROR, "nothing configured"); goto out; }
    alog(AL_INFO, "audio_relay running, %d stream(s)%s", nstreams, mc ? " + mic" : "");

    last_stats = audio_now_us();
    while (!stop) {
        struct pollfd pf[MAX_STREAMS];
        int map[MAX_STREAMS], np = 0, tmo = 100;
        int64_t now = audio_now_us(), due = INT64_MAX;
        for (int i = 0; i < MAX_STREAMS; i++) {
            if (!rl[i]) continue;
            int64_t d = relay_next_due(rl[i]);
            if (d < due) due = d;
            pf[np].fd = fds[i]; pf[np].events = POLLIN; pf[np].revents = 0; map[np++] = i;
        }
        if (mc) { int64_t d = mic_t0 + (int64_t)((mic_frames + src->rate / 50) * 1000000 / src->rate); if (d < due) due = d; }
        if (due != INT64_MAX) {
            int64_t ms = due <= now ? 0 : (due - now + 999) / 1000;
            if (ms < tmo) tmo = (int)ms;
        }
        if (poll(pf, (nfds_t)np, tmo) < 0 && errno != EINTR) { alog(AL_ERROR, "poll failed"); break; }
        now = audio_now_us();
        for (int k = 0; k < np; k++) {
            uint8_t d[RELAY_MAX_DGRAM + 1];
            if (!(pf[k].revents & POLLIN)) continue;
            for (int burst = 0; burst < 64; burst++) {
                ssize_t n = recv(pf[k].fd, d, sizeof d, 0);
                if (n < 0) break;
                relay_input(rl[map[k]], d, (size_t)n, now);   /* n = sizeof d: longer than RELAY_MAX_DGRAM, counted malformed */
            }
        }
        for (int i = 0; i < MAX_STREAMS; i++) if (rl[i]) relay_tick(rl[i], now);
        if (mc) {
            int16_t pcm[960 * 2];
            unsigned step = src->rate / 50;
            while (!stop && (int64_t)((mic_frames + step) * 1000000 / src->rate) <= now - mic_t0) {
                long n = src->read(src, pcm, step);
                if (n <= 0) {
                    const struct mic_stats *ms = mic_get_stats(mc);
                    alog(AL_INFO, "mic: source ended, %llu packets sent", (unsigned long long)ms->packets);
                    mic_close(mc); mc = NULL; src->close(src); src = NULL;
                    break;
                }
                mic_push(mc, pcm, (size_t)n);
                mic_frames += (uint64_t)n;
            }
        }
        if (c.stats_s && now - last_stats >= (int64_t)c.stats_s * 1000000) {
            for (int i = 0; i < MAX_STREAMS; i++) if (rl[i]) log_stats(i, rl[i]);
            last_stats = now;
        }
    }
    rc = 0;
    alog(AL_INFO, "stopping");
out:
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (rl[i]) { log_stats(i, rl[i]); relay_close(rl[i]); }
        sink_close(sk[i]);
        if (fds[i] >= 0) close(fds[i]);
    }
    if (mc) {
        const struct mic_stats *ms = mic_get_stats(mc);
        alog(AL_INFO, "mic: %llu packets, %llu encode errors", (unsigned long long)ms->packets, (unsigned long long)ms->encode_errors);
        mic_close(mc);
    }
    if (src) src->close(src);
    if (tx.fd >= 0) close(tx.fd);
    if (*c.pid_path) unlink(c.pid_path);
    alog(AL_INFO, "stopped (%s)", rc == 0 ? "clean" : "error");
    alog_close();
    return rc;
}

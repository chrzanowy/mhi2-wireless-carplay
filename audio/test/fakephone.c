/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Helper of the daemon test (run_tests.sh): the phone and the factory receiver around a running audio_relay, in real time.
     fakephone send <aac|opus> <stream file> <key file> <port> <rtp clock> <step>   phone -> relay, paced in real time
     fakephone recv-pcm <port> <seconds> <out.wav> <rate> <channels>               route A receiver: checks and writes PCM
     fakephone recv-mic <port> <key file> <seconds> <out.ogg>                      phone side of the microphone uplink
   Prints one result line; exit 0 when nothing was wrong. */
#include "audio.h"
#include "rtp.h"
#include "testlib.h"
#include "wav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void sleep_until(int64_t t)
{
    int64_t now = audio_now_us();
    if (t > now) {
        struct timespec ts = { (time_t)((t - now) / 1000000), (long)((t - now) % 1000000) * 1000 };
        nanosleep(&ts, NULL);
    }
}

static int do_send(int argc, char **argv)
{
    struct pkts p;
    uint8_t key[32], d[2048];
    unsigned port, clock, step, p0 = 0;
    int fd, aac;
    int64_t t0;
    if (argc < 8) return 2;
    aac = !strcmp(argv[2], "aac");
    port = (unsigned)atoi(argv[5]); clock = (unsigned)atoi(argv[6]); step = (unsigned)atoi(argv[7]);
    if (hex_key_file(argv[4], key) != 0 || (aac ? read_adts(argv[3], &p) : read_ogg_opus(argv[3], &p)) != 0) { printf("send: input\n"); return 1; }
    fd = udp_open_loopback(&p0);
    t0 = audio_now_us();
    for (size_t i = 0; i < p.n; i++) {
        int n;
        sleep_until(t0 + (int64_t)i * step * 1000000 / clock);
        n = phone_seal(key, aac ? 96 : 100, (uint16_t)(1000 + i), (uint32_t)(i * step), 0xabc, p.buf + p.off[i], p.len[i], i, d, sizeof d);
        if (n < 0 || udp_send_loopback(fd, port, d, (size_t)n) != 0) { printf("send: failed at %zu\n", i); return 1; }
    }
    printf("send: %zu packets in %lld ms\n", p.n, (long long)((audio_now_us() - t0) / 1000));
    pkts_free(&p);
    close(fd);
    return 0;
}

static int do_recv_pcm(int argc, char **argv)
{
    unsigned port, rate, ch;
    int fd, n = 0, bad = 0;
    double secs;
    int64_t end, first = 0, last = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    wav_writer w;
    if (argc < 7) return 2;
    port = (unsigned)atoi(argv[2]); secs = atof(argv[3]); rate = (unsigned)atoi(argv[5]); ch = (unsigned)atoi(argv[6]);
    fd = udp_open_loopback(&port);
    if (fd < 0 || wav_writer_open(&w, argv[4], rate, ch) != 0) { printf("recv-pcm: setup\n"); return 1; }
    printf("ready\n");
    fflush(stdout);
    end = audio_now_us() + (int64_t)(secs * 1e6);
    while (audio_now_us() < end) {
        uint8_t d[4096];
        int16_t pcm[2048];
        long r = udp_recv_wait(fd, d, sizeof d, 50);
        if (r <= 0) { if (n && audio_now_us() - last > 1500000) break; continue; }
        if (r > 1472 || r < 12 || (r - 12) % (2 * ch) != 0 || rtp_version(d) != 2) { bad++; continue; }
        if (n && (rtp_seq(d) != (uint16_t)(seq + 1) || rtp_ts(d) != ts + (uint32_t)((r - 12) / (2 * ch)))) bad++;
        seq = rtp_seq(d); ts = rtp_ts(d);
        for (long i = 12; i + 1 < r; i += 2) pcm[(i - 12) / 2] = (int16_t)((uint16_t)d[i] << 8 | d[i + 1]);
        wav_writer_put(&w, pcm, (size_t)(r - 12) / (2 * ch));
        last = audio_now_us();
        if (!n) first = last;
        n++;
    }
    printf("recv-pcm: packets %d frames %llu span_ms %lld bad %d\n", n, (unsigned long long)w.frames, (long long)((last - first) / 1000), bad);
    wav_writer_close(&w);
    close(fd);
    return bad || !n ? 1 : 0;
}

static int do_recv_mic(int argc, char **argv)
{
    unsigned port;
    uint8_t key[32];
    struct pkts got;
    int fd, n = 0, bad = 0;
    int64_t end, last = 0;
    if (argc < 6) return 2;
    port = (unsigned)atoi(argv[2]);
    memset(&got, 0, sizeof got);
    if (hex_key_file(argv[3], key) != 0 || (fd = udp_open_loopback(&port)) < 0) { printf("recv-mic: setup\n"); return 1; }
    printf("ready\n");
    fflush(stdout);
    end = audio_now_us() + (int64_t)(atof(argv[4]) * 1e6);
    while (audio_now_us() < end) {
        uint8_t d[2048], o[2048];
        size_t ol;
        long r = udp_recv_wait(fd, d, sizeof d, 50);
        if (r <= 0) { if (n && audio_now_us() - last > 1500000) break; continue; }
        if (audio_pkt_open(key, d, (size_t)r, o, sizeof o, &ol) != AUDIO_OK || ol <= 12) { bad++; continue; }
        pkts_add(&got, o + 12, ol - 12);
        last = audio_now_us();
        n++;
    }
    printf("recv-mic: packets %d bad %d\n", n, bad);
    if (write_ogg_opus(argv[5], 16000, 1, 0, &got, 960) != 0) bad++;
    pkts_free(&got);
    close(fd);
    return bad || !n ? 1 : 0;
}

int main(int argc, char **argv)
{
    int r = 2;
    if (argc >= 2 && !strcmp(argv[1], "send")) r = do_send(argc, argv);
    else if (argc >= 2 && !strcmp(argv[1], "recv-pcm")) r = do_recv_pcm(argc, argv);
    else if (argc >= 2 && !strcmp(argv[1], "recv-mic")) r = do_recv_mic(argc, argv);
    if (r == 2) fprintf(stderr, "usage: see the header of test/fakephone.c\n");
    return r;
}

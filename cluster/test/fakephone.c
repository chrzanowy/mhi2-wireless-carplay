/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fakephone: plays the phone's alt-screen stream (type 111) into wlcp-cluster over TCP: VideoConfig (avcC) first, then every
   access unit of an H.264 file sealed with the stream key, a KeepAlive every 15 frames, paced at --fps (0 = as fast as possible).
   Writes the expected ring view to --expect: one line "size=N key=K ts=HI.LO" per frame, the format of fake_consumer.
   Usage: fakephone <port> <key hex> <file.h264> [--fps N] [--repeat N] [--corrupt-frame K] [--expect FILE] [--hold-ms MS] */
#define _POSIX_C_SOURCE 200809L
#include "phonelib.h"
#include "pmcp_most_producer.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int send_all(int fd, const uint8_t *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

int main(int argc, char **argv)
{
    static uint8_t rec[SCREEN_HDR + 0x40000 + 64];
    h264_stream s;
    screen_dir d;
    uint8_t key[32];
    char err[128];
    unsigned fps = 30, repeat = 1, hold_ms = 0;
    long corrupt = -1;
    const char *expect = NULL;
    FILE *ef = NULL;
    struct sockaddr_in a;
    uint64_t ntp, t0;
    int fd, r;
    unsigned long k = 0;

    if (argc < 4) { fprintf(stderr, "usage: fakephone <port> <key hex> <file.h264> [options]\n"); return 2; }
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--corrupt-frame") && i + 1 < argc) corrupt = atol(argv[++i]);
        else if (!strcmp(argv[i], "--expect") && i + 1 < argc) expect = argv[++i];
        else if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc) hold_ms = (unsigned)atoi(argv[++i]);
        else { fprintf(stderr, "fakephone: bad option %s\n", argv[i]); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    if (hex_key(argv[2], key) != 0) { fprintf(stderr, "fakephone: bad key\n"); return 2; }
    if (h264_load(argv[3], &s, err, sizeof err) != 0) { fprintf(stderr, "fakephone: %s\n", err); return 1; }
    if (expect && !(ef = fopen(expect, "w"))) { fprintf(stderr, "fakephone: cannot write %s\n", expect); return 1; }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[1]));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { fprintf(stderr, "fakephone: connect failed\n"); return 1; }
    screen_dir_init(&d, key);
    ntp = pmcp_ntp_now();
    r = phone_record(&d, SCREEN_OP_CONFIG, 0, s.avcc, s.avcc_len, rec, sizeof rec);
    if (r < 0 || send_all(fd, rec, (size_t)r) != 0) { fprintf(stderr, "fakephone: send config failed\n"); return 1; }
    t0 = pmcp_now_ms();
    for (unsigned rep = 0; rep < repeat; rep++) {
        for (size_t i = 0; i < s.n; i++, k++) {
            uint64_t ts = ntp + k * PHONE_NTP_STEP;
            if (fps) {
                uint64_t due = t0 + k * 1000u / fps, now = pmcp_now_ms();
                if (due > now) pmcp_sleep_ms((unsigned)(due - now));
            }
            if (k % 15 == 14) {
                r = phone_record(&d, SCREEN_OP_KEEPALIVE, ts, NULL, 0, rec, sizeof rec);
                if (r < 0 || send_all(fd, rec, (size_t)r) != 0) { fprintf(stderr, "fakephone: send failed\n"); return 1; }
            }
            r = phone_record(&d, SCREEN_OP_FRAME, ts, s.au[i], s.au_len[i], rec, sizeof rec);
            if (r < 0) { fprintf(stderr, "fakephone: seal failed\n"); return 1; }
            if ((long)k == corrupt) rec[r - 1] ^= 0x5a;      /* break the tag */
            if (send_all(fd, rec, (size_t)r) != 0) {
                fprintf(stderr, "fakephone: peer closed at frame %lu\n", k);
                if (ef) fclose(ef);
                close(fd);
                return corrupt >= 0 ? 0 : 1;
            }
            if (ef) fprintf(ef, "size=%lu key=%d ts=%lu.%lu\n", (unsigned long)s.au_len[i], s.key[i],
                            (unsigned long)(ts >> 32), (unsigned long)(ts & 0xffffffffu));
        }
    }
    if (ef) fclose(ef);
    if (hold_ms) pmcp_sleep_ms(hold_ms);
    close(fd);
    printf("fakephone: sent %lu frames\n", k);
    h264_free(&s);
    return 0;
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "testlib.h"
#include "audio.h"
#include "rtp.h"
#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void pkts_free(struct pkts *p) { free(p->buf); free(p->off); free(p->len); memset(p, 0, sizeof *p); }

int pkts_add(struct pkts *p, const uint8_t *d, size_t n)
{
    if (p->n == p->cap) {
        size_t c = p->cap ? p->cap * 2 : 256;
        size_t *o = realloc(p->off, c * sizeof *o), *l;
        if (!o) return -1;
        p->off = o;
        l = realloc(p->len, c * sizeof *l);
        if (!l) return -1;
        p->len = l; p->cap = c;
    }
    if (p->used + n > p->bufcap) {
        size_t c = p->bufcap ? p->bufcap * 2 : 65536;
        uint8_t *b;
        while (c < p->used + n) c *= 2;
        b = realloc(p->buf, c);
        if (!b) return -1;
        p->buf = b; p->bufcap = c;
    }
    memcpy(p->buf + p->used, d, n);
    p->off[p->n] = p->used; p->len[p->n] = n; p->n++; p->used += n;
    return 0;
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz + 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

int read_adts(const char *path, struct pkts *out)
{
    size_t n, i = 0;
    uint8_t *b = slurp(path, &n);
    memset(out, 0, sizeof *out);
    if (!b) return -1;
    while (i + 7 <= n) {
        size_t flen, hl;
        if (b[i] != 0xff || (b[i + 1] & 0xf6) != 0xf0) { free(b); return -1; }
        hl = (b[i + 1] & 1) ? 7 : 9;
        flen = ((size_t)(b[i + 3] & 3) << 11) | ((size_t)b[i + 4] << 3) | (b[i + 5] >> 5);
        if ((b[i + 6] & 3) != 0 || flen <= hl || i + flen > n) { free(b); return -1; }  /* one raw block per frame only */
        if (pkts_add(out, b + i + hl, flen - hl) != 0) { free(b); return -1; }
        i += flen;
    }
    free(b);
    return out->n ? 0 : -1;
}

int read_ogg_opus(const char *path, struct pkts *out)
{
    size_t n, i = 0, idx = 0;
    uint8_t *b = slurp(path, &n), *cur = NULL;
    size_t curlen = 0;
    memset(out, 0, sizeof *out);
    if (!b) return -1;
    cur = malloc(65536);
    while (i + 27 <= n && cur) {
        unsigned nseg;
        size_t body;
        if (memcmp(b + i, "OggS", 4)) break;
        nseg = b[i + 26];
        body = i + 27 + nseg;
        for (unsigned s = 0; s < nseg; s++) {
            unsigned l = b[i + 27 + s];
            if (body + l > n || curlen + l > 65536) { free(cur); free(b); return -1; }
            memcpy(cur + curlen, b + body, l); curlen += l; body += l;
            if (l < 255) {   /* packet ends */
                if (idx >= 2 && pkts_add(out, cur, curlen) != 0) { free(cur); free(b); return -1; }
                idx++; curlen = 0;
            }
        }
        i = body;
    }
    free(cur);
    free(b);
    return out->n ? 0 : -1;
}

static uint32_t crc_tab[256];
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t r = i << 24;
        for (int k = 0; k < 8; k++) r = r & 0x80000000u ? r << 1 ^ 0x04c11db7u : r << 1;
        crc_tab[i] = r;
    }
}

static int ogg_page(FILE *f, unsigned flags, uint64_t gran, uint32_t serial, uint32_t pageno, const uint8_t *d, size_t n)
{
    uint8_t h[27 + 255];
    unsigned nseg = (unsigned)(n / 255 + 1);
    uint32_t crc = 0;
    if (nseg > 255) return -1;
    memcpy(h, "OggS", 4); h[4] = 0; h[5] = (uint8_t)flags;
    for (int i = 0; i < 8; i++) h[6 + i] = (uint8_t)(gran >> (8 * i));
    for (int i = 0; i < 4; i++) { h[14 + i] = (uint8_t)(serial >> (8 * i)); h[18 + i] = (uint8_t)(pageno >> (8 * i)); h[22 + i] = 0; }
    h[26] = (uint8_t)nseg;
    for (unsigned s = 0; s < nseg; s++) h[27 + s] = (uint8_t)(s + 1 < nseg ? 255 : n % 255);
    for (size_t i = 0; i < 27 + nseg; i++) crc = crc << 8 ^ crc_tab[(crc >> 24 ^ h[i]) & 0xff];
    for (size_t i = 0; i < n; i++) crc = crc << 8 ^ crc_tab[(crc >> 24 ^ d[i]) & 0xff];
    for (int i = 0; i < 4; i++) h[22 + i] = (uint8_t)(crc >> (8 * i));
    return fwrite(h, 1, 27 + nseg, f) == 27 + nseg && fwrite(d, 1, n, f) == n ? 0 : -1;
}

int write_ogg_opus(const char *path, unsigned input_rate, unsigned channels, unsigned preskip, const struct pkts *p, unsigned frames48)
{
    uint8_t head[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1 }, tags[16] = { 'O', 'p', 'u', 's', 'T', 'a', 'g', 's' };
    uint64_t gran = 0;
    uint32_t pg = 0;
    FILE *f = fopen(path, "wb");
    int r = 0;
    if (!f) return -1;
    crc_init();
    head[9] = (uint8_t)channels; head[10] = (uint8_t)preskip; head[11] = (uint8_t)(preskip >> 8);
    for (int i = 0; i < 4; i++) head[12 + i] = (uint8_t)(input_rate >> (8 * i));
    r |= ogg_page(f, 2, 0, 0x1234, pg++, head, sizeof head);
    r |= ogg_page(f, 0, 0, 0x1234, pg++, tags, sizeof tags);   /* empty vendor string, no comments */
    for (size_t i = 0; i < p->n; i++) {
        gran += frames48;
        r |= ogg_page(f, i + 1 == p->n ? 4 : 0, gran, 0x1234, pg++, p->buf + p->off[i], p->len[i]);
    }
    if (fclose(f) != 0) r = -1;
    return r;
}

int phone_seal(const uint8_t key[32], unsigned pt, uint16_t seq, uint32_t ts, uint32_t ssrc, const uint8_t *pl, size_t n,
               uint64_t counter, uint8_t *out, size_t cap)
{
    uint8_t h[AUDIO_RTP_HDR];
    rtp_put(h, 0, pt, seq, ts, ssrc);
    return audio_pkt_seal(key, h, pl, n, counter, out, cap);
}

int udp_open_loopback(unsigned *port)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), rcv = 1 << 20;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)*port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || getsockname(fd, (struct sockaddr *)&a, &al) != 0) { close(fd); return -1; }
    *port = ntohs(a.sin_port);
    return fd;
}

int udp_send_loopback(int fd, unsigned port, const uint8_t *d, size_t n)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return sendto(fd, d, n, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)n ? 0 : -1;
}

long udp_recv_wait(int fd, uint8_t *d, size_t cap, int timeout_ms)
{
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, timeout_ms) <= 0) return -1;
    return (long)recv(fd, d, cap, 0);
}

int pcm_compare(const int16_t *a, size_t fa, const int16_t *b, size_t fb, unsigned ch, long maxlag, size_t edge, struct cmp_result *r)
{
    /* lag search on the first channel over a window of up to 48000 frames after the edge */
    size_t win = 48000;
    double best = -1e300, sig = 0, err = 0;
    long bestlag = 0;
    memset(r, 0, sizeof *r);
    r->frames_a = fa; r->frames_b = fb;
    if (fa < 2 * edge + 1000 || fb < 2 * edge + 1000) return -1;
    if (win > fa - 2 * edge) win = fa - 2 * edge;
    for (long lag = -maxlag; lag <= maxlag; lag++) {
        double s = 0;
        for (size_t i = edge; i < edge + win; i++) {
            long j = (long)i + lag;
            if (j < 0 || (size_t)j >= fb) continue;
            s += (double)a[i * ch] * b[(size_t)j * ch];
        }
        if (s > best) { best = s; bestlag = lag; }
    }
    for (size_t i = edge; i + edge < fa; i++) {
        long j = (long)i + bestlag;
        if (j < (long)edge || (size_t)j + edge >= fb) continue;
        for (unsigned c = 0; c < ch; c++) {
            double x = a[i * ch + c], y = b[(size_t)j * ch + c];
            sig += x * x; err += (x - y) * (x - y);
        }
        r->overlap++;
    }
    r->lag = bestlag;
    r->snr_db = err > 0 ? 10.0 * log10(sig / err) : 200.0;
    return 0;
}

int hex_key_file(const char *path, uint8_t key[32])
{
    char buf[80];
    FILE *f = fopen(path, "r");
    unsigned v;
    if (!f) return -1;
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return -1; }
    fclose(f);
    for (int i = 0; i < 32; i++) { if (sscanf(buf + 2 * i, "%2x", &v) != 1) return -1; key[i] = (uint8_t)v; }
    return 0;
}

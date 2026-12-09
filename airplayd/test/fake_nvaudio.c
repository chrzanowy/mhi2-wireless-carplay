/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host stand-in for the unit's libnvaudio.so with the ABI of audio/src/nvaudio.h (K4525 static analysis). Records every call to the
   file named by FAKE_NVA_LOG and checks what the real library would refuse or mangle:
     - pcm_open(&h, name) with a known connection name; the format is the connection's own:
         MIC*, ENT*, SSE_REC  capture  16000 Hz 1 ch 2 B, 320 frames per fragment, 4 fragments
         others               playback 48000 Hz 2 ch 2 B, 256 frames per fragment, 8 fragments; asad (metadata) on MPL5 only
       FAKE_NVA_FMT_<NAME>="rate/channels/sample_size/frames/fragments" overrides one connection;
     - write / read must move exactly one fragment (a write logs BADSIZE otherwise, as the real library would play a short
       fragment with stale samples or cut a long one); a zero timeout is logged as NOWAIT;
     - set_pcm_info: 5 when called twice, 7 with more channels or a wider sample than the connection; afterwards the fragment is
       ceil(frames * in_rate / rate) input frames of the input format;
     - read paces like the driver (sleeps one fragment) and returns a 1 kHz triangle.
   FAKE_NVA_HEAD=1 logs the first frame of every written fragment ("head <name> <one value per channel>").
   FAKE_NVA_FAIL=open makes pcm_open fail (status 1); FAKE_NVA_WRITE=<status> makes every write return it (4 sleeps a fragment
   first, as the library does while the connection is inactive). FAKE_NVA_CLOSE_MS=<ms> makes every pcm_close block that long. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct nvaudio_pcm_info {
    uint32_t num_samples, num_channels, sample_size, num_fragments, sample_rate;
    uint8_t asad_supported, read, pad16[2];
    char path[30];
    uint8_t pad54[2];
};
struct nvaudio_src_info { uint32_t sample_rate, sample_size, num_channels; };
struct nvaudio_source_info {
    uint8_t zero0, channel_mask, zero2, codec, bits, bits2, pad6[2];
    uint32_t sample_rate, zero12, bitrate;
};

typedef struct {
    struct nvaudio_pcm_info in;       /* what pcm_info reports */
    unsigned native_rate;
    int src;                          /* converter configured */
    unsigned in_ch, in_size;
    unsigned long phase;
} fake_pcm;

static FILE *lg(void)
{
    static FILE *f;
    if (!f) {
        const char *p = getenv("FAKE_NVA_LOG");
        f = fopen(p ? p : "/dev/null", "a");
        if (f) setvbuf(f, NULL, _IONBF, 0);
    }
    return f;
}

static void sleep_frames(unsigned frames, unsigned rate)
{
    struct timespec ts;
    unsigned long us = (unsigned long)frames * 1000000ul / (rate ? rate : 48000);
    ts.tv_sec = (time_t)(us / 1000000ul);
    ts.tv_nsec = (long)(us % 1000000ul) * 1000L;
    nanosleep(&ts, NULL);
}

static int known(const char *n)
{
    static const char *pre[] = {"MPL", "ANN", "TEL", "ENT", "MIC"};
    size_t i;
    if (!strcmp(n, "SSE") || !strcmp(n, "SSE_REC")) return 1;
    for (i = 0; i < sizeof pre / sizeof pre[0]; i++)
        if (!strncmp(n, pre[i], 3)) return 1;
    return 0;
}

int nvaudio_pcm_open(void **pcm, const char *conn)
{
    const char *fail = getenv("FAKE_NVA_FAIL");
    char key[64];
    const char *o;
    fake_pcm *p;
    if (!pcm) return 1;
    *pcm = NULL;
    if (!conn || !known(conn)) { fprintf(lg(), "open %s REFUSED\n", conn ? conn : "(null)"); return 1; }
    fprintf(lg(), "open %s\n", conn);
    if (fail && !strcmp(fail, "open")) return 1;
    p = calloc(1, sizeof *p);
    snprintf(p->in.path, sizeof p->in.path, "%s", conn);
    if (!strncmp(conn, "MIC", 3) || !strncmp(conn, "ENT", 3) || !strcmp(conn, "SSE_REC")) {
        p->in.read = 1; p->in.sample_rate = 16000; p->in.num_channels = 1; p->in.sample_size = 2;
        p->in.num_samples = 320; p->in.num_fragments = 4;
    } else {
        p->in.sample_rate = 48000; p->in.num_channels = 2; p->in.sample_size = 2;
        p->in.num_samples = 256; p->in.num_fragments = 8;
        p->in.asad_supported = !strcmp(conn, "MPL5");
    }
    snprintf(key, sizeof key, "FAKE_NVA_FMT_%s", conn);
    if ((o = getenv(key)) != NULL) {
        unsigned r, c, z, f, n;
        if (sscanf(o, "%u/%u/%u/%u/%u", &r, &c, &z, &f, &n) == 5) {
            p->in.sample_rate = r; p->in.num_channels = c; p->in.sample_size = z; p->in.num_samples = f; p->in.num_fragments = n;
        }
    }
    p->native_rate = p->in.sample_rate;
    p->in_ch = p->in.num_channels;
    p->in_size = p->in.sample_size;
    *pcm = p;
    return 0;
}

int nvaudio_pcm_info(void *pcm, struct nvaudio_pcm_info *info)
{
    fake_pcm *p = pcm;
    if (!p || !info) return 1;
    *info = p->in;
    fprintf(lg(), "info %s\n", p->in.path);
    return 0;
}

int nvaudio_set_pcm_info(void *pcm, const struct nvaudio_src_info *si)
{
    fake_pcm *p = pcm;
    if (!p || !si) return 1;
    fprintf(lg(), "src %s %u %u %u\n", p->in.path, si->sample_rate, si->sample_size, si->num_channels);
    if (p->src) return 5;
    if (si->num_channels > p->in.num_channels || si->sample_size > p->in.sample_size) return 7;
    p->src = 1;
    p->in.num_samples = (unsigned)(((unsigned long)p->in.num_samples * si->sample_rate + p->native_rate - 1) / p->native_rate);
    p->in.sample_rate = si->sample_rate;
    p->in_ch = si->num_channels;
    p->in_size = si->sample_size;
    return 0;
}

int nvaudio_create_metadata(void *pcm, const struct nvaudio_source_info *si, uint8_t *meta)
{
    fake_pcm *p = pcm;
    if (!p || !si || !meta) return 1;
    fprintf(lg(), "meta %s mask=0x%x codec=%u bits=%u rate=%u bitrate=%u\n", p->in.path, si->channel_mask, si->codec, si->bits,
            si->sample_rate, si->bitrate);
    memset(meta, 0, 8);
    meta[0] = 0xc0;
    return 0;
}

int nvaudio_pcm_write(void *pcm, const void *buf, uint32_t bytes, const uint8_t *meta, uint32_t timeout_ms)
{
    fake_pcm *p = pcm;
    const char *st = getenv("FAKE_NVA_WRITE");
    uint32_t frag;
    int r = st ? atoi(st) : 0;
    if (!p || !buf || !bytes) return 1;
    if (p->in.read) { fprintf(lg(), "write %s WRONGDIR\n", p->in.path); return 1; }
    frag = p->in.num_samples * p->in_ch * p->in_size;
    fprintf(lg(), "write %s %u%s%s%s\n", p->in.path, bytes, bytes != frag ? " BADSIZE" : "", timeout_ms ? "" : " NOWAIT",
            meta ? "" : " NOMETA");
    if (getenv("FAKE_NVA_HEAD")) { /* the first frame of the fragment, every channel, as signed values of the sample width */
        const uint8_t *b = buf;
        uint32_t k;
        fprintf(lg(), "head %s", p->in.path);
        for (k = 0; k < p->in_ch && (k + 1) * p->in_size <= bytes; k++) {
            const uint8_t *q = b + k * p->in_size;
            long v = p->in_size == 2 ? (long)(int16_t)(q[0] | q[1] << 8)
                   : p->in_size == 3 ? (long)((int32_t)((uint32_t)q[0] << 8 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 24) >> 8)
                   : (long)(int32_t)((uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24);
            fprintf(lg(), " %ld", v);
        }
        fprintf(lg(), "\n");
    }
    if (r == 4 && timeout_ms) sleep_frames(p->in.num_samples, p->in.sample_rate);
    return r;
}

int nvaudio_pcm_read(void *pcm, void *buf, uint32_t bytes, uint32_t timeout_ms)
{
    fake_pcm *p = pcm;
    int16_t *s = buf;
    uint32_t frag, i, n;
    if (!p || !buf || !bytes) return 1;
    if (!p->in.read) { fprintf(lg(), "read %s WRONGDIR\n", p->in.path); return 1; }
    frag = p->in.num_samples * p->in.num_channels * p->in.sample_size;
    sleep_frames(p->in.num_samples, p->in.sample_rate);
    n = (bytes < frag ? bytes : frag) / 2;
    for (i = 0; i < n; i++, p->phase++) {
        unsigned long k = (p->phase / p->in.num_channels) % (p->in.sample_rate / 1000);   /* a 1 kHz triangle */
        long half = (long)(p->in.sample_rate / 2000);
        s[i] = (int16_t)(((long)k < half ? (long)k : (long)(p->in.sample_rate / 1000) - (long)k) * 8000 / (half ? half : 1) - 4000);
    }
    fprintf(lg(), "read %s %u%s%s\n", p->in.path, bytes, bytes != frag ? " BADSIZE" : "", timeout_ms ? "" : " NOWAIT");
    return 0;
}

int nvaudio_pcm_close(void *pcm)
{
    fake_pcm *p = pcm;
    const char *slow = getenv("FAKE_NVA_CLOSE_MS");
    if (!p) return 1;
    if (slow && atoi(slow) > 0) { /* a close that blocks in the driver's drain */
        struct timespec ts;
        ts.tv_sec = atoi(slow) / 1000;
        ts.tv_nsec = (long)(atoi(slow) % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    fprintf(lg(), "close %s\n", p->in.path);
    free(p);
    return 0;
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test-only stand-in for libnvaudio.so (ABI of audio/src/nvaudio.h) for the loop-fuse and bounded-close tests (test_nvaudio.c).
   Unlike airplayd/test/fake_nvaudio.c it does NOT behave like the K4525 library: write and read return the status set through
   fake_nva_set at once (or after call_us), never sleeping a fragment, which is exactly what the sink must survive; pcm_close can
   block for close_ms. Playback connections: 48000 Hz 2 ch 2 B, 256 frames, 8 fragments. MIC*: 16000 Hz 1 ch 2 B, 320 frames. */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct nvaudio_pcm_info {
    uint32_t num_samples, num_channels, sample_size, num_fragments, sample_rate;
    uint8_t asad_supported, read, pad16[2];
    char path[30];
    uint8_t pad54[2];
};

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static int write_st, read_st;
static unsigned call_us, close_ms;
static unsigned long n_write, n_read, n_open, n_close;

void fake_nva_set(int wst, int rst, unsigned cus, unsigned cms)
{
    pthread_mutex_lock(&mx);
    write_st = wst; read_st = rst; call_us = cus; close_ms = cms;
    pthread_mutex_unlock(&mx);
}

void fake_nva_counts(unsigned long *w, unsigned long *r, unsigned long *o, unsigned long *c)
{
    pthread_mutex_lock(&mx);
    *w = n_write; *r = n_read; *o = n_open; *c = n_close;
    pthread_mutex_unlock(&mx);
}

static void nap_us(unsigned long us)
{
    struct timespec ts;
    if (!us) return;
    ts.tv_sec = (time_t)(us / 1000000ul);
    ts.tv_nsec = (long)(us % 1000000ul) * 1000L;
    while (nanosleep(&ts, &ts) != 0) {}
}

int nvaudio_pcm_open(void **pcm, const char *conn)
{
    struct nvaudio_pcm_info *p = calloc(1, sizeof *p);
    if (!p) return 1;
    if (!strncmp(conn, "MIC", 3)) {
        p->read = 1; p->sample_rate = 16000; p->num_channels = 1; p->num_samples = 320; p->num_fragments = 4;
    } else {
        p->sample_rate = 48000; p->num_channels = 2; p->num_samples = 256; p->num_fragments = 8;
    }
    p->sample_size = 2;
    strncpy(p->path, conn, sizeof p->path - 1);
    pthread_mutex_lock(&mx); n_open++; pthread_mutex_unlock(&mx);
    *pcm = p;
    return 0;
}

int nvaudio_pcm_info(void *pcm, struct nvaudio_pcm_info *info) { *info = *(struct nvaudio_pcm_info *)pcm; return 0; }

int nvaudio_pcm_write(void *pcm, const void *buf, uint32_t bytes, const uint8_t *meta, uint32_t timeout_ms)
{
    int st; unsigned us;
    (void)pcm; (void)buf; (void)bytes; (void)meta; (void)timeout_ms;
    pthread_mutex_lock(&mx); n_write++; st = write_st; us = call_us; pthread_mutex_unlock(&mx);
    nap_us(us);
    return st;
}

int nvaudio_pcm_read(void *pcm, void *buf, uint32_t bytes, uint32_t timeout_ms)
{
    int st; unsigned us;
    (void)pcm; (void)timeout_ms;
    pthread_mutex_lock(&mx); n_read++; st = read_st; us = call_us; pthread_mutex_unlock(&mx);
    nap_us(us);
    if (!st) memset(buf, 0, bytes);
    return st;
}

int nvaudio_pcm_close(void *pcm)
{
    unsigned ms;
    pthread_mutex_lock(&mx); ms = close_ms; pthread_mutex_unlock(&mx);
    nap_us((unsigned long)ms * 1000ul);
    free(pcm);
    pthread_mutex_lock(&mx); n_close++; pthread_mutex_unlock(&mx);
    return 0;
}

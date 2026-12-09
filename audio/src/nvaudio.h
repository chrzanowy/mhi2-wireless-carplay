/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Route B audio on the unit: the head unit's NVIDIA audio library (/mnt/app/armle/usr/lib/libnvaudio.so), loaded at run time.
   ABI from static analysis of the K4525 (MU1367) firmware: libnvaudio.so sha256 2b71bb33..., its factory users nvaudio_play,
   nvaudio_rec and libairplay.so (CAudioDriverIF); facts with addresses in
   private research notes. To be confirmed against the MU1161 library (same symbol list
   and sha256 check) before the first car test.
     - nvaudio_pcm_open(&h, "MPL5") takes only the connection name; the format is the connection's own (nvaudio_pcm_info).
     - every call returns a status: 0 ok, 1 bad argument / failure, 3 timed out (queue full on write, empty on read), 4 connection
       inactive (no route, the driver does not run its queue; with a timeout != 0 the library first sleeps one fragment), 5 rate
       converter already configured, 7 format not supported by the rate converter.
     - write and read move exactly one fragment (num_samples frames) per call and wait up to timeout_ms for a free / full queue
       element (pthread_cond_timedwait; 0 = do not wait). The factory receiver calls them from its own threads with 30 ms.
     - nvaudio_set_pcm_info (playback only) switches on the library's sample-rate converter for an input rate other than the
       connection's; afterwards num_samples is in input frames and write accepts any size (the remainder is kept inside).
     - nvaudio_pcm_close of a playback connection waits for the driver to empty the queue (at most (num_fragments + 1) * 15 ms).
   Host tests replace the library with a recording stand-in (airplayd/test/fake_nvaudio.c).
     sink_nvaudio    an audio_sink: write() only copies into a ring; a writer thread opens the connection for the stream's format
                     (again when it changes), feeds whole fragments with a 30 ms timeout and closes it, so the single receiver
                     loop never blocks in the library
     source_nvaudio  an audio_source for the microphone uplink (mic.c): a reader thread reads whole fragments (30 ms timeout) into
                     a ring; read() takes what is there and pads with silence (the uplink keeps its pace)
   Thread priority: when asked (thread_prio 1..63; the factory receiver runs its audio receiver thread at 18,
   AUDIO_RECEIVER_THREAD_PRIO in the unit's dio_manager.json) each thread is created at that priority (explicit scheduling, the
   creator's policy; it never runs at the creator's priority, which is airplayd's main loop) and sets it again at its start for
   the record. QNX only; elsewhere the request is recorded as ignored. A failure never stops the thread (a refused explicit
   priority: created inherited, its own request reports the failure).
   Loop fuse (both threads): a call that returns anything but OK in less than half a fragment time is followed by a sleep of one
   fragment, doubling up to 500 ms while it repeats (reset by OK); the library's own sleep is not relied on. 50 errors (statuses
   other than OK, TIMEOUT, INACTIVE) within one second and the thread gives the channel up: one log line, failed = 1 in
   the stats, the thread closes its connection and ends; the sink refuses further PCM, the source gives silence.
   Bounded close: every pcm_close runs on the connection's own thread (or a detached cleanup thread). sink_close / source close
   wait at most 500 ms for the thread; beyond that the thread is detached (one log line), keeps its own heap context and library
   reference and frees them when the library finally returns. */
#ifndef AUDIO_NVAUDIO_H
#define AUDIO_NVAUDIO_H
#include <stddef.h>
#include <stdint.h>
#include "mic.h"
#include "sink.h"

#define NVAUDIO_LIB_DEFAULT "/mnt/app/armle/usr/lib/libnvaudio.so"

/* status values of the library */
enum {
    NVA_OK = 0,
    NVA_E_FAIL = 1,         /* bad argument, ioctl failure, unknown connection, wrong direction */
    NVA_E_TIMEOUT = 3,      /* no free (write) / full (read) queue element within timeout_ms */
    NVA_E_INACTIVE = 4,     /* the connection's queue is not running (no route / driver inactive) */
    NVA_E_CONFIGURED = 5,   /* nvaudio_set_pcm_info a second time on one handle */
    NVA_E_FORMAT = 7        /* nvaudio_set_pcm_info: more channels or a wider sample than the connection */
};
#define NVA_IO_TIMEOUT_MS 30u   /* what libairplay passes to write and read (0x4645c, 0x44740) */

/* nvaudio_pcm_info_t: filled by nvaudio_pcm_info (libnvaudio 0x24ec copies handle+0x20..0x37 and the name) */
struct nvaudio_pcm_info {
    uint32_t num_samples;       /* 0x00 frames per fragment (one write / read); input frames once the converter is on */
    uint32_t num_channels;      /* 0x04 */
    uint32_t sample_size;       /* 0x08 bytes per sample */
    uint32_t num_fragments;     /* 0x0c queue depth */
    uint32_t sample_rate;       /* 0x10 Hz; the input rate once the converter is on */
    uint8_t  asad_supported;    /* 0x14 the connection takes per-fragment metadata (nvaudio_create_metadata) */
    uint8_t  read;              /* 0x15 1 = capture connection (read), 0 = playback (write) */
    uint8_t  pad16[2];
    char     path[30];          /* 0x18 connection name */
    uint8_t  pad54[2];
};                              /* 0x38 bytes (nvaudio_play keeps it in 0x38 bytes of stack) */

/* input format for the rate converter, nvaudio_set_pcm_info (libnvaudio 0x1338; libairplay configure() 0x436e4) */
struct nvaudio_src_info {
    uint32_t sample_rate;       /* input rate */
    uint32_t sample_size;       /* input bytes per sample (bits / 8), <= the connection's */
    uint32_t num_channels;      /* input channels, <= the connection's */
};

/* source description for nvaudio_create_metadata, as libairplay createMetadata() fills it (0x43358..0x433b4) */
struct nvaudio_source_info {
    uint8_t  zero0;
    uint8_t  channel_mask;      /* 0x20 mono, 0xc0 stereo (libairplay) */
    uint8_t  zero2;
    uint8_t  codec;             /* 1 = PCM (0x0e = ALAC) */
    uint8_t  bits;              /* 16 */
    uint8_t  bits2;             /* 16 */
    uint8_t  pad6[2];
    uint32_t sample_rate;       /* 0x08 */
    uint32_t zero12;
    uint32_t bitrate;           /* 0x10 channels * bits * rate */
};                              /* 0x14 bytes */
#define NVA_METADATA_SIZE 8     /* the per-fragment metadata copied into every queue element */

struct nvaudio_api {
    int (*pcm_open)(void **pcm, const char *connection);
    int (*pcm_info)(void *pcm, struct nvaudio_pcm_info *info);
    int (*set_pcm_info)(void *pcm, const struct nvaudio_src_info *in);                      /* optional (NULL if not exported) */
    int (*create_metadata)(void *pcm, const struct nvaudio_source_info *si, uint8_t *meta); /* optional */
    int (*pcm_write)(void *pcm, const void *buf, uint32_t bytes, const uint8_t *meta, uint32_t timeout_ms);
    int (*pcm_read)(void *pcm, void *buf, uint32_t bytes, uint32_t timeout_ms);
    int (*pcm_close)(void *pcm);
};

/* Loads the library once per process (reference counted). NULL with err filled when dlopen or a required symbol fails. */
const struct nvaudio_api *nvaudio_load(const char *path, char *err, size_t errcap);
void nvaudio_unload(void);

/* Where the threads' few log lines go (error cap hit, close left a thread detached): one line without newline per call, from any
   thread, so fn must be thread safe. NULL (the default) = stderr. */
typedef void (*nvaudio_log_fn)(const char *line);
void nvaudio_set_log(nvaudio_log_fn fn);
/* sink / source threads (and cleanup threads) still running after their close hit the time limit */
unsigned nvaudio_detached_threads(void);

/* outcome of a thread priority request (prio_status in the stats) */
enum { NVA_PRIO_NONE = 0, NVA_PRIO_SET = 1, NVA_PRIO_FAILED = -1, NVA_PRIO_IGNORED = 2 };
/* Sets the calling thread's priority (0 = leave it): NVA_PRIO_*; errno of a failure in *errnum (may be NULL). */
int nvaudio_thread_prio(unsigned prio, int *errnum);
/* "not asked", "set", "failed", "ignored on this system" */
const char *nvaudio_prio_text(int status);

struct sink_nvaudio_cfg {
    const char *lib;            /* NULL = NVAUDIO_LIB_DEFAULT */
    const char *connection;     /* MPL5, ANN3, ANN4, TEL2, ... */
    unsigned ring_ms;           /* 0 = 500: PCM waiting for the writer thread; beyond it new PCM is dropped */
    unsigned thread_prio;       /* 0 = leave; 1..63 = the writer thread's priority (QNX) */
    int format;                 /* NVA_FMT_*: how our 16-bit PCM reaches a connection of another format (0 = auto) */
};
/* How the stream's 16-bit PCM reaches a playback connection whose own format differs (visit 5: MPL5 is 48 kHz 8 ch 4 B and our
   spread + widening played as static noise):
     LIB     the library's converter (nvaudio_set_pcm_info with the stream's rate, 2 B, channels) also at the same rate: the
             library itself writes the connection's channels and sample format; the metadata describes the stream (as
             libairplay). Refused -> WIDE.
     SOURCE  the stream's own 16-bit samples, unconverted, in fragments of the connection's byte size, metadata describing them
             (as nvaudio_play with a WAV at the connection's rate); our resampler only for another rate.
     WIDE    our stereo spread over every channel, 16 -> 32 bit left-justified (v << 16), metadata describing the wide format.
     WIDE24  as WIDE, but 24-bit samples right-justified in the 4-byte slot (v << 8).
   AUTO = LIB. Formats of the stream's own channel count and width (2 ch 2 B at the same rate) need none of this. */
enum { NVA_FMT_AUTO = 0, NVA_FMT_LIB = 1, NVA_FMT_SOURCE = 2, NVA_FMT_WIDE = 3, NVA_FMT_WIDE24 = 4 };
/* "auto", "lib", "source", "wide", "wide24" -> NVA_FMT_*, -1 for anything else */
int nvaudio_format_parse(const char *name);
const char *nvaudio_format_name(int fmt);
struct sink_nvaudio_stats {
    uint64_t opens, open_errors;        /* connections opened / failed (the thread retries every second) */
    uint64_t writes, frames;            /* fragments accepted by the library; stream frames in them */
    uint64_t timeouts, inactive, errors;/* write status 3 (retried), 4 (fragment dropped), other (fragment dropped) */
    uint64_t dropped;                   /* stream frames dropped: ring full, no connection, inactive or failed fragments */
    int      last_status;
    /* the last connection opened (0 before): its own format, the fragment written per call, converter */
    unsigned native_rate, native_channels, native_sample_size, fragments, fragment_frames;
    int      converter;                 /* 1 = the library's converter (nvaudio_set_pcm_info), 2 = our resampler, 0 = none */
    int      spread;                    /* 1 = connection wider than stereo: our stereo spread over its channels */
    int      format;                    /* NVA_FMT_* used for the last connection (never AUTO once opened) */
    int      asad;                      /* the last connection takes metadata (asad_supported) */
    int      prio_status, prio_errno;   /* the writer thread's priority request: NVA_PRIO_*, errno of a failure */
    int      failed;                    /* 1 = error cap hit: the writer gave the channel up (write() refuses from then on) */
};
audio_sink *sink_nvaudio_open(const struct sink_nvaudio_cfg *cfg, char *err, size_t errcap);
void sink_nvaudio_get_stats(const audio_sink *s, struct sink_nvaudio_stats *out);
/* Waits up to timeout_ms until the writer thread has passed every queued frame on (or dropped it). 0 when idle, -1 on timeout. */
int sink_nvaudio_wait_idle(audio_sink *s, unsigned timeout_ms);

/* Microphone source. rate/channels of the returned source are the connection's own (mic.c converts); 16-bit samples (a 32-bit
   connection is narrowed). thread_prio: 0 = leave, 1..63 = the reader thread's priority (QNX). NULL when the connection does not
   open or is not a capture connection. */
audio_source *source_nvaudio_open(const char *lib, const char *connection, unsigned thread_prio, char *err, size_t errcap);
struct source_nvaudio_stats {
    uint64_t reads, frames, timeouts, inactive, errors, overflow, underrun;
    int last_status;
    int prio_status, prio_errno;        /* the reader thread's priority request: NVA_PRIO_*, errno of a failure */
    int failed;                         /* 1 = error cap hit: the reader gave the channel up (read() gives silence) */
};
void source_nvaudio_get_stats(const audio_source *s, struct source_nvaudio_stats *out);
#endif

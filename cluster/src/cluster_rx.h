/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cluster_rx: receive side of the CarPlay alt-screen stream (SETUP stream type 111, the instrument-cluster map) for one TCP
   connection. Pure: no sockets, no clock, no files. The caller feeds the bytes as they arrive (any chunking); the state machine
   assembles the screen records ([128-byte clear header][body], pairing/src/screen.h), opens them with the per-stream key and
   reports one event per record through a callback:
     CRX_EV_CONFIG     opcode 1 (VideoConfig, clear): the avcC record (AVCDecoderConfigurationRecord); sets the NAL length size
     CRX_EV_FRAME      opcode 0 (sealed): one access unit in AVCC (length-prefixed NAL units), the timestamp of header bytes
                       8..15 (NTP 32.32, read as a little-endian u64: high word = seconds) and a keyframe flag (an IDR slice,
                       NAL type 5, in the access unit)
     CRX_EV_KEEPALIVE  opcode 2
     CRX_EV_ERROR      err = CRX_E_*, fatal = 1 when the stream must end (bad tag, impossible length); after a fatal error
                       every further cluster_rx_feed() returns that error and reports nothing.
   Fatal errors also: an opcode other than 0, 1, 2 (CRX_E_OPCODE, seen in the header already: whether the phone sealed it, and so
   used a nonce, is unknown, so every later frame could fail or open wrongly).
   Non-fatal errors: a record whose body does not fit one ring slot (CRX_E_OVERSIZE: skipped without buffering; for a sealed
   frame the nonce counter is advanced so the next frame still opens), a frame that is not valid AVCC or a config that is not an
   avcC (CRX_E_MALFORMED), a config above CLUSTER_RX_CFG_MAX (CRX_E_CFG_SIZE; the producer could not cache or re-send it).
   After a refused config (CRX_E_CFG_SIZE, or a config record CRX_E_OVERSIZE) every frame is dropped here (counted as drop_cfg,
   no event: they belong to SPS/PPS nobody downstream has) until a valid config arrives; the caller asks for a keyframe on the
   error event. The key is never copied anywhere but into the screen_dir. */
#ifndef CLUSTER_RX_H
#define CLUSTER_RX_H
#include <stddef.h>
#include <stdint.h>
#include "screen.h"

#define CLUSTER_RX_MAX_PLAIN 0x40000u   /* = PMCP_RING_SLOT_DATA_MAX: a larger body cannot go into the ring anyway */
#define CLUSTER_RX_REC_MAX (SCREEN_HDR + CLUSTER_RX_MAX_PLAIN + SCREEN_TAG)
#define CLUSTER_RX_CFG_MAX 4096u        /* = PMCP_CFG_CACHE_MAX (checked in cluster_producer.c): the largest avcC passed on */

enum { CRX_EV_CONFIG = 1, CRX_EV_FRAME = 2, CRX_EV_KEEPALIVE = 3, CRX_EV_ERROR = 4 };
enum { CRX_E_TAG = -1, CRX_E_LEN = -2, CRX_E_OVERSIZE = -3, CRX_E_MALFORMED = -4, CRX_E_OPCODE = -5, CRX_E_CFG_SIZE = -6 };

typedef struct cluster_rx_event {
    int type;              /* CRX_EV_* */
    const uint8_t *data;   /* CONFIG: avcC, FRAME: AVCC access unit; valid only during the callback */
    size_t len;
    uint64_t ntp;          /* FRAME: header bytes 8..15 */
    int keyframe;          /* FRAME: an IDR slice is present */
    int err, fatal;        /* ERROR */
    unsigned opcode;       /* opcode of the record (ERROR: of the bad record when known) */
} cluster_rx_event;

typedef void (*cluster_rx_cb)(void *ctx, const cluster_rx_event *ev);

typedef struct cluster_rx_stats {
    unsigned long long bytes, records, frames, keyframes, configs, keepalives, oversize, malformed, unknown, cfg_refused, drop_cfg;
} cluster_rx_stats;

typedef struct cluster_rx {
    screen_dir dir;
    size_t have, need, skip;
    int dead;              /* 0 or the fatal CRX_E_* */
    int nal_len;           /* from the last good avcC; 4 until then */
    int cfg_bad;           /* the last config was refused: frames dropped until a valid one */
    cluster_rx_stats st;
    uint8_t rec[CLUSTER_RX_REC_MAX];
    uint8_t out[CLUSTER_RX_MAX_PLAIN + SCREEN_TAG];
} cluster_rx;               /* about 512 KiB: allocate statically or on the heap, not on a small stack */

void cluster_rx_init(cluster_rx *rx, const uint8_t key[32]);
/* Zeroes the key and the buffers. */
void cluster_rx_wipe(cluster_rx *rx);
/* 0, or the fatal CRX_E_* (also when it happened earlier). */
int cluster_rx_feed(cluster_rx *rx, const uint8_t *p, size_t n, cluster_rx_cb cb, void *ctx);

/* Helpers (also used by the tests). */
int cluster_avcc_config_ok(const uint8_t *c, size_t n, int *nal_len);       /* 1 = usable avcC */
/* 1 = the NAL units tile the buffer exactly (none empty); *key = an IDR slice (type 5) is present. */
int cluster_avcc_frame_ok(const uint8_t *f, size_t n, int nal_len, int *key);
const char *cluster_rx_strerror(int err);
#endif

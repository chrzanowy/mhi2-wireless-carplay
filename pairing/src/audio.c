/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio.h"
#include "pcrypto.h"
#include <string.h>

static void nonce_for(uint8_t n[12], uint64_t c)
{ memset(n, 0, 4); for (int i = 0; i < 8; i++) n[4 + i] = (uint8_t)(c >> (8 * i)); }

int audio_pkt_open(const uint8_t key[32], const uint8_t *pkt, size_t n, uint8_t *out, size_t cap, size_t *outlen)
{
    uint8_t nc[12];
    uint64_t ctr = 0;
    size_t clen;
    *outlen = 0;
    if (n < AUDIO_RTP_HDR + AUDIO_TAIL) return AUDIO_E_SHORT;
    clen = n - AUDIO_RTP_HDR - AUDIO_TAIL;
    if (cap < AUDIO_RTP_HDR + clen) return AUDIO_E_SPACE;
    for (int i = 0; i < 8; i++) ctr |= (uint64_t)pkt[n - 8 + i] << (8 * i);
    nonce_for(nc, ctr);
    if (aead_open(key, nc, pkt + 4, 8, pkt + AUDIO_RTP_HDR, clen, pkt + AUDIO_RTP_HDR + clen, out + AUDIO_RTP_HDR) != 0) return AUDIO_E_TAG;
    memcpy(out, pkt, AUDIO_RTP_HDR);
    *outlen = AUDIO_RTP_HDR + clen;
    return AUDIO_OK;
}

int audio_pkt_counter(const uint8_t *pkt, size_t n, uint64_t *ctr)
{
    *ctr = 0;
    if (n < AUDIO_RTP_HDR + AUDIO_TAIL) return AUDIO_E_SHORT;
    for (int i = 0; i < 8; i++) *ctr |= (uint64_t)pkt[n - 8 + i] << (8 * i);
    return AUDIO_OK;
}

#define RW_BIT(w, c) ((w)->bits[((c) % AUDIO_REPLAY_WINDOW) / 64] & ((uint64_t)1 << ((c) % 64)))

int audio_replay_check(const struct audio_replay *w, uint64_t ctr)
{
    if (!w->any || ctr > w->top) return AUDIO_OK;
    if (w->top - ctr >= AUDIO_REPLAY_WINDOW) return AUDIO_E_OLD;
    return RW_BIT(w, ctr) ? AUDIO_E_REPLAY : AUDIO_OK;
}

void audio_replay_mark(struct audio_replay *w, uint64_t ctr)
{
    if (!w->any || (ctr > w->top && ctr - w->top >= AUDIO_REPLAY_WINDOW)) {
        memset(w->bits, 0, sizeof w->bits);
        w->top = ctr;
        w->any = 1;
    } else if (ctr > w->top) {
        /* the slots the window slides over become free; loop over the difference (< window), never over the counter,
           so a counter of 2^64-1 cannot wrap the loop variable */
        uint64_t d = ctr - w->top, c = w->top;
        for (uint64_t k = 0; k < d && k < AUDIO_REPLAY_WINDOW; k++) {
            c++;
            w->bits[(c % AUDIO_REPLAY_WINDOW) / 64] &= ~((uint64_t)1 << (c % 64));
        }
        w->top = ctr;
    } else if (w->top - ctr >= AUDIO_REPLAY_WINDOW) {
        return;                                            /* outside the window: nothing to remember */
    }
    w->bits[(ctr % AUDIO_REPLAY_WINDOW) / 64] |= (uint64_t)1 << (ctr % 64);
}

int audio_pkt_seal(const uint8_t key[32], const uint8_t hdr[AUDIO_RTP_HDR], const uint8_t *payload, size_t len, uint64_t counter,
                   uint8_t *out, size_t cap)
{
    uint8_t nc[12];
    if (cap < AUDIO_RTP_HDR + len + AUDIO_TAIL) return AUDIO_E_SPACE;
    nonce_for(nc, counter);
    memcpy(out, hdr, AUDIO_RTP_HDR);
    aead_seal(key, nc, hdr + 4, 8, payload, len, out + AUDIO_RTP_HDR, out + AUDIO_RTP_HDR + len);
    for (int i = 0; i < 8; i++) out[AUDIO_RTP_HDR + len + AUDIO_TAG + i] = (uint8_t)(counter >> (8 * i));
    return (int)(AUDIO_RTP_HDR + len + AUDIO_TAIL);
}

int audio_mic_send(const uint8_t key[32], uint8_t hdr[AUDIO_RTP_HDR], const uint8_t *pcm, size_t len, size_t frame_bytes,
                   uint64_t *counter, audio_emit_fn emit, void *ctx)
{
    uint8_t pkt[AUDIO_RTP_HDR + AUDIO_MIC_MAX_PLAIN + AUDIO_TAIL];
    size_t per, off = 0;
    int sent = 0;
    if (frame_bytes == 0 || frame_bytes > AUDIO_MIC_MAX_PLAIN || len % frame_bytes) return AUDIO_E_SHORT;
    per = AUDIO_MIC_MAX_PLAIN - AUDIO_MIC_MAX_PLAIN % frame_bytes;
    while (off < len) {
        size_t n = len - off > per ? per : len - off;
        int pl = audio_pkt_seal(key, hdr, pcm + off, n, *counter, pkt, sizeof pkt);
        (*counter)++;
        if (pl < 0) return pl;
        unsigned seq = ((unsigned)hdr[2] << 8 | hdr[3]) + 1u;
        uint32_t ts = ((uint32_t)hdr[4] << 24 | (uint32_t)hdr[5] << 16 | (uint32_t)hdr[6] << 8 | hdr[7]) + (uint32_t)(n / frame_bytes);
        hdr[2] = (uint8_t)(seq >> 8); hdr[3] = (uint8_t)seq;
        hdr[4] = (uint8_t)(ts >> 24); hdr[5] = (uint8_t)(ts >> 16); hdr[6] = (uint8_t)(ts >> 8); hdr[7] = (uint8_t)ts;
        off += n;
        int r = emit(ctx, pkt, (size_t)pl);
        if (r != 0) return r;
        sent++;
    }
    return sent;
}

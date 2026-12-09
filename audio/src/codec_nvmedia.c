/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AAC-LC backend through the unit's NVIDIA NvMedia audio decoder (libnvmedia_audio.so, needs libnvos.so). INTERFACE AND STUB ONLY:
   it cannot be tested on the host and the output sample format is not known yet, so codec_nvmedia_open() always reports
   "unavailable" and the AUTO choice falls back to FAAD2.

   What is known (static reading of the stock Android Auto app gal, stage5-wifi-session.md section 9.4):
     h = NvMediaAudioDecoderCreate(4)                      codec id 4 = AAC (the only id gal uses)
     NvMediaAudioDecoderConfigSet(h, &cfg)                 0 = ok; cfg is a 0x64-byte struct, zeroed, then filled from the ASC:
         +0x28 audioObjectType        = asc[0] >> 3                                   (2 = AAC-LC)
         +0x2c 0x40                   (constant, meaning unknown)
         +0x30 samplingFrequencyIndex = ((asc[0] & 7) << 1) | (asc[1] >> 7)          (15: +0x34 = explicit 24-bit rate)
         +0x40 channelConfiguration   = (asc[1] >> 3) & 0xf
     NvMediaAudioDecoderDecode(h, in, &in_len, out, &out_len, &cfg)  in_len: in = bytes left, out = consumed; out_len: in = free
         output bytes, out = produced; 0 = ok; called until the access unit is consumed
     NvMediaAudioDecoderFlush(h), NvMediaAudioDecoderDestroy(h)
   Open before enabling: PCM format/interleaving of the output (likely S16LE interleaved), the meaning of +0x2c, thread safety,
   whether our process can load the library (gal finds it on its library path). */
#include "codec.h"
#include <stdio.h>
#include <string.h>

struct nvmedia_aac_cfg { uint8_t raw[0x64]; };   /* layout above; only the offsets listed are written */

typedef void *(*nvm_create_fn)(int codec);
typedef int   (*nvm_config_set_fn)(void *h, struct nvmedia_aac_cfg *cfg);
typedef int   (*nvm_decode_fn)(void *h, const uint8_t *in, uint32_t *in_len, uint8_t *out, uint32_t *out_len, struct nvmedia_aac_cfg *cfg);
typedef int   (*nvm_flush_fn)(void *h);
typedef void  (*nvm_destroy_fn)(void *h);

/* Fills the config struct from an AudioSpecificConfig as gal does (kept here so the layout is in code, not only in a note). */
int codec_nvmedia_fill_cfg(struct nvmedia_aac_cfg *c, const uint8_t *asc, size_t asc_len);
int codec_nvmedia_fill_cfg(struct nvmedia_aac_cfg *c, const uint8_t *asc, size_t asc_len)
{
    uint32_t v[5];
    if (asc_len < 2) return -1;
    memset(c, 0, sizeof *c);
    v[0] = asc[0] >> 3;
    v[1] = 0x40;
    v[2] = (uint32_t)((asc[0] & 7) << 1 | asc[1] >> 7);
    v[3] = (uint32_t)((asc[1] >> 3) & 0xf);
    if (v[2] == 15) return -1;   /* explicit frequency: not needed for CarPlay (0x11 0x90) */
    memcpy(c->raw + 0x28, &v[0], 4); memcpy(c->raw + 0x2c, &v[1], 4); memcpy(c->raw + 0x30, &v[2], 4); memcpy(c->raw + 0x40, &v[3], 4);
    return 0;
}

void *codec_nvmedia_open(const uint8_t *asc, size_t asc_len, unsigned *rate, unsigned *channels, char *err, size_t errcap)
{
    (void)asc; (void)asc_len; (void)rate; (void)channels;
    snprintf(err, errcap, "nvmedia: backend not available yet (stub)");
    return NULL;
}

static int nvm_decode(void *st, const uint8_t *in, size_t n, int16_t *pcm, size_t cap, unsigned *ch_out)
{ (void)st; (void)in; (void)n; (void)pcm; (void)cap; (void)ch_out; return -1; }
static void nvm_close(void *st) { (void)st; }

const struct codec_backend codec_nvmedia_backend = { "nvmedia", nvm_decode, NULL, nvm_close };

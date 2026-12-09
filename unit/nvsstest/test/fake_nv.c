/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host stand-in for libKD.so and libnvss_video.so: records every call and the fields the test checks. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static FILE *lg(void) { static FILE *f; if (!f) { f = fopen(getenv("FAKE_LOG"), "a"); setvbuf(f, NULL, _IONBF, 0); } return f; }
static int fail_on(const char *what) { const char *e = getenv("FAKE_FAIL"); return e && !strcmp(e, what); }
int kdInitializeNV(void) { fprintf(lg(), "kdInitializeNV\n"); return 0; }
void kdTerminateNV(void) { fprintf(lg(), "kdTerminateNV\n"); fflush(lg()); }
int NvSSVideoOpen(void **h, void *p) { uint8_t *b = p; uint32_t o, k; memcpy(&o, b, 4); memcpy(&k, b + 12, 4);
  fprintf(lg(), "open out=%u b8=%u b9=%u layer=%u n=%u\n", o, b[8], b[9], b[10], k); *h = (void *)0x1234; return fail_on("open") ? 0x80000001 : 0; }
int NvSSVideoStreamConfigure(void *h, void *p) { uint32_t w, hh; float f; memcpy(&w, p, 4); memcpy(&hh, (char *)p + 4, 4); memcpy(&f, (char *)p + 8, 4);
  fprintf(lg(), "configure %ux%u fps=%d\n", w, hh, (int)f); (void)h; return 0; }
static uint8_t attr_state[64];
int NvSSVideoGetAttribs(void *h, void *p) { (void)h; memcpy(p, attr_state, 64); fprintf(lg(), "get\n"); return 0; }
int NvSSVideoSetAttribs(void *h, void *p) { uint8_t *b = p; uint32_t r[8]; (void)h; memcpy(r, b + 12, 32);
  fprintf(lg(), "set valid=%u src=%u,%u,%u,%u dst=%u,%u,%u,%u apply=%u hide=%u\n", b[8], r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], b[0x3c], b[0x3d]);
  memcpy(attr_state, b, 64); return 0; }
static int nframes;
typedef struct { const uint8_t *p; uint32_t len; uint64_t ts; uint8_t picture; } nv_desc; /* same declaration as the program */
int NvSSVideoDecode(void *h, void *d, unsigned ms) { nv_desc *b = d; const uint8_t *p = b->p; (void)h;
  if (b->picture) nframes++;
  fprintf(lg(), "decode flag=%u len=%u nal=%u ms=%u\n", b->picture, b->len, p[(p[2] == 1) ? 3 : 4] & 0x1f, ms);
  return (fail_on("decode") && b->picture) ? 0x80000002 : 0; }
int NvSSVideoClose(void *h) { (void)h; fprintf(lg(), "close frames=%d\n", nframes); return 0; }

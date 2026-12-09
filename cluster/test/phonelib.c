/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "phonelib.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct nal { const uint8_t *p; size_t n; };

/* every NAL unit of an Annex B buffer, start codes and trailing zero bytes removed */
static size_t split_nals(const uint8_t *b, size_t n, struct nal **out)
{
    size_t cap = 256, cnt = 0, i = 0, start = (size_t)-1;
    struct nal *v = malloc(cap * sizeof *v);
    if (!v) return 0;
    while (i + 3 <= n) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            if (start != (size_t)-1) {
                size_t e = i;
                while (e > start && b[e - 1] == 0) e--;
                if (cnt == cap) { cap *= 2; v = realloc(v, cap * sizeof *v); if (!v) return 0; }
                v[cnt].p = b + start; v[cnt].n = e - start; cnt++;
            }
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    if (start != (size_t)-1 && start < n) {
        size_t e = n;
        while (e > start && b[e - 1] == 0) e--;
        if (cnt == cap) { cap *= 2; v = realloc(v, cap * sizeof *v); if (!v) return 0; }
        v[cnt].p = b + start; v[cnt].n = e - start; cnt++;
    }
    *out = v;
    return cnt;
}

static int au_push(h264_stream *s, size_t *cap, const uint8_t *buf, size_t len, int key)
{
    if (len == 0) return 0;
    if (s->n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        s->au = realloc(s->au, *cap * sizeof *s->au);
        s->au_len = realloc(s->au_len, *cap * sizeof *s->au_len);
        s->key = realloc(s->key, *cap * sizeof *s->key);
        if (!s->au || !s->au_len || !s->key) return -1;
    }
    s->au[s->n] = malloc(len);
    if (!s->au[s->n]) return -1;
    memcpy(s->au[s->n], buf, len);
    s->au_len[s->n] = len;
    s->key[s->n] = key;
    s->n++;
    return 0;
}

int h264_load(const char *path, h264_stream *s, char *err, size_t errcap)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL, *cur = NULL;
    size_t n = 0, nn, cap_au = 0, cur_len = 0, cur_cap = 0;
    struct nal *nals = NULL, *sps = NULL, *pps = NULL;
    int cur_slice = 0, cur_key = 0, rc = -1;
    long sz;
    memset(s, 0, sizeof *s);
    if (!f) { snprintf(err, errcap, "cannot open %s", path); return -1; }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || !(b = malloc((size_t)sz))) { fclose(f); snprintf(err, errcap, "empty file"); return -1; }
    n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    nn = split_nals(b, n, &nals);
    if (!nn) { snprintf(err, errcap, "no NAL units"); goto out; }
    for (size_t i = 0; i < nn; i++) {
        struct nal *x = &nals[i];
        int t = x->p[0] & 0x1f;
        int first_mb0 = (t == 1 || t == 5) && x->n > 1 && (x->p[1] & 0x80);
        if (t == 9 || t == 7 || (first_mb0 && cur_slice)) {           /* AU boundary */
            if (au_push(s, &cap_au, cur, cur_len, cur_key) != 0) { snprintf(err, errcap, "out of memory"); goto out; }
            cur_len = 0; cur_slice = 0; cur_key = 0;
        }
        if (t == 7) { if (!sps) sps = x; continue; }
        if (t == 8) { if (!pps) pps = x; continue; }
        if (t == 9) continue;
        if (cur_len + 4 + x->n > cur_cap) {
            cur_cap = (cur_len + 4 + x->n) * 2;
            cur = realloc(cur, cur_cap);
            if (!cur) { snprintf(err, errcap, "out of memory"); goto out; }
        }
        cur[cur_len++] = (uint8_t)(x->n >> 24); cur[cur_len++] = (uint8_t)(x->n >> 16);
        cur[cur_len++] = (uint8_t)(x->n >> 8);  cur[cur_len++] = (uint8_t)x->n;
        memcpy(cur + cur_len, x->p, x->n);
        cur_len += x->n;
        if (t == 1 || t == 5) cur_slice = 1;
        if (t == 5) cur_key = 1;
    }
    if (au_push(s, &cap_au, cur, cur_len, cur_key) != 0) { snprintf(err, errcap, "out of memory"); goto out; }
    if (!sps || !pps || sps->n < 4 || 11 + sps->n + pps->n > sizeof s->avcc) { snprintf(err, errcap, "no SPS/PPS"); goto out; }
    {
        uint8_t *a = s->avcc;
        size_t k = 0;
        a[k++] = 1; a[k++] = sps->p[1]; a[k++] = sps->p[2]; a[k++] = sps->p[3];
        a[k++] = 0xff;                       /* NAL length 4 */
        a[k++] = 0xe1;                       /* one SPS */
        a[k++] = (uint8_t)(sps->n >> 8); a[k++] = (uint8_t)sps->n;
        memcpy(a + k, sps->p, sps->n); k += sps->n;
        a[k++] = 1;
        a[k++] = (uint8_t)(pps->n >> 8); a[k++] = (uint8_t)pps->n;
        memcpy(a + k, pps->p, pps->n); k += pps->n;
        s->avcc_len = k;
    }
    rc = 0;
out:
    free(cur);
    free(nals);
    free(b);
    if (rc != 0) h264_free(s);
    return rc;
}

void h264_free(h264_stream *s)
{
    for (size_t i = 0; i < s->n; i++) free(s->au[i]);
    free(s->au); free(s->au_len); free(s->key);
    memset(s, 0, sizeof *s);
}

int phone_record(screen_dir *d, unsigned opcode, uint64_t ntp, const uint8_t *body, size_t len, uint8_t *out, size_t cap)
{
    uint8_t h[SCREEN_HDR];
    memset(h, 0, sizeof h);
    h[4] = (uint8_t)opcode;
    for (int i = 0; i < 8; i++) h[8 + i] = (uint8_t)(ntp >> (8 * i));
    return screen_record_seal(d, h, body, len, out, cap);
}

int hex_key(const char *hex, uint8_t key[32])
{
    if (strlen(hex) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return -1;
        key[i] = (uint8_t)v;
    }
    return 0;
}

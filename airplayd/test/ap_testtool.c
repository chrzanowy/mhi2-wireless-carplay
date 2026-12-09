/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Helper of the airplayd media tests (media_sim.py, run_tests.sh), built on the cluster and audio test code:
     ap_testtool expect-annexb <in.h264> <out.h264> [skip]   what the video sink must write for the phone's stream of <in> (SPS/PPS
                                                             of the avcC, then every access unit from <skip> on, 4-byte start codes)
     ap_testtool records <key hex> <in.h264> <out.bin> [skip] the phone's 110/111 record stream: VideoConfig, then the access units
                                                             from <skip> on, sealed with the key (a keep-alive every 15 frames)
     ap_testtool wavcmp <ref.wav> <out.wav> <min SNR dB> <max length difference> [max lag]
   Prints one result line; exit 0 = ok. */
#include "phonelib.h"
#include "testlib.h"
#include "wav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t SC[4] = {0, 0, 0, 1};

static int put_annexb_avcc(FILE *f, const uint8_t *au, size_t n)
{
    size_t p = 0;
    while (p + 4 <= n) {
        size_t l = (size_t)au[p] << 24 | (size_t)au[p + 1] << 16 | (size_t)au[p + 2] << 8 | au[p + 3];
        p += 4;
        if (l > n - p) return -1;
        if (fwrite(SC, 1, 4, f) != 4 || fwrite(au + p, 1, l, f) != l) return -1;
        p += l;
    }
    return p == n ? 0 : -1;
}

static int expect_annexb(const char *in, const char *out, size_t skip)
{
    h264_stream s;
    char err[128];
    FILE *f;
    size_t i, sl, pl;
    const uint8_t *a;
    if (h264_load(in, &s, err, sizeof err)) { printf("expect-annexb: %s\n", err); return 1; }
    f = fopen(out, "wb");
    if (!f) return 1;
    a = s.avcc;
    sl = (size_t)a[6] << 8 | a[7];
    pl = (size_t)a[9 + sl] << 8 | a[10 + sl];
    fwrite(SC, 1, 4, f); fwrite(a + 8, 1, sl, f);
    fwrite(SC, 1, 4, f); fwrite(a + 11 + sl, 1, pl, f);
    for (i = skip; i < s.n; i++)
        if (put_annexb_avcc(f, s.au[i], s.au_len[i])) { printf("expect-annexb: bad access unit %zu\n", i); return 1; }
    fclose(f);
    printf("expect-annexb: %zu access units (%zu skipped)\n", s.n - skip, skip);
    h264_free(&s);
    return 0;
}

static int records(const char *keyhex, const char *in, const char *out, size_t skip)
{
    static uint8_t rec[SCREEN_HDR + 0x100000];
    h264_stream s;
    screen_dir d;
    uint8_t key[32];
    char err[128];
    FILE *f;
    int r;
    size_t i, k = 0;
    if (hex_key(keyhex, key) || h264_load(in, &s, err, sizeof err)) { printf("records: bad key or %s\n", err); return 1; }
    f = fopen(out, "wb");
    if (!f) return 1;
    screen_dir_init(&d, key);
    r = phone_record(&d, SCREEN_OP_CONFIG, 0, s.avcc, s.avcc_len, rec, sizeof rec);
    if (r < 0 || fwrite(rec, 1, (size_t)r, f) != (size_t)r) return 1;
    for (i = skip; i < s.n; i++, k++) {
        if (k % 15 == 14) {
            r = phone_record(&d, SCREEN_OP_KEEPALIVE, k * PHONE_NTP_STEP, NULL, 0, rec, sizeof rec);
            if (r < 0 || fwrite(rec, 1, (size_t)r, f) != (size_t)r) return 1;
        }
        r = phone_record(&d, SCREEN_OP_FRAME, k * PHONE_NTP_STEP, s.au[i], s.au_len[i], rec, sizeof rec);
        if (r < 0 || fwrite(rec, 1, (size_t)r, f) != (size_t)r) return 1;
    }
    fclose(f);
    printf("records: %zu frames\n", k);
    h264_free(&s);
    return 0;
}

static int wavcmp(const char *ref, const char *out, double min_snr, long max_diff, long maxlag)
{
    int16_t *a = NULL, *b = NULL;
    size_t fa, fb;
    unsigned ra, ca, rb, cb;
    struct cmp_result cr;
    int ok = 0;
    if (wav_read_all(ref, &a, &fa, &ra, &ca) || wav_read_all(out, &b, &fb, &rb, &cb)) { printf("wavcmp: cannot read the files\n"); return 1; }
    if (ra != rb || ca != cb) printf("wavcmp: format differs %u/%u vs %u/%u\n", ra, ca, rb, cb);
    else if (pcm_compare(a, fa, b, fb, ca, maxlag, 2048, &cr) == 0) {
        long d = (long)fa - (long)fb;
        ok = cr.snr_db >= min_snr && labs(d) <= max_diff;
        printf("wavcmp %s: %zu frames vs ref %zu (diff %ld), lag %ld, SNR %.1f dB\n", ok ? "ok" : "FAILED", fb, fa, d, cr.lag, cr.snr_db);
    }
    free(a); free(b);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "expect-annexb")) return expect_annexb(argv[2], argv[3], argc > 4 ? (size_t)atol(argv[4]) : 0);
    if (argc >= 5 && !strcmp(argv[1], "records")) return records(argv[2], argv[3], argv[4], argc > 5 ? (size_t)atol(argv[5]) : 0);
    if (argc >= 6 && !strcmp(argv[1], "wavcmp")) return wavcmp(argv[2], argv[3], atof(argv[4]), atol(argv[5]), argc > 6 ? atol(argv[6]) : 4096);
    fprintf(stderr, "usage: see the header of test/ap_testtool.c\n");
    return 2;
}

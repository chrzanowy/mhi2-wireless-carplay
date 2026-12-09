/* SPDX-License-Identifier: GPL-3.0-or-later */
/* H.264 helpers, see h264.h. Written from ITU-T H.264 (7.3.2.1.1 seq_parameter_set_data, 7.4.2.1.1 frame cropping, 9.1 Exp-Golomb)
 * and ISO/IEC 14496-15 5.2.4.1 (AVCDecoderConfigurationRecord). */
#include "h264.h"

#include <string.h>

static const uint8_t START[4] = {0, 0, 0, 1};

int h264_avcc_to_annexb(const uint8_t *a, size_t n, uint8_t *out, size_t cap, size_t *outlen, int *nal_len)
{
    size_t p = 6, o = 0;
    unsigned i, k, sets[2];
    if (n < 7 || a[0] != 1)
        return -1;
    *nal_len = (a[4] & 3) + 1;
    sets[0] = a[5] & 0x1fu;
    for (k = 0; k < 2; k++) {
        if (k == 1) {
            if (p >= n)
                return -1;
            sets[1] = a[p++];
        }
        if (!sets[k])
            return -1;
        for (i = 0; i < sets[k]; i++) {
            size_t len;
            if (p + 2 > n)
                return -1;
            len = (size_t)a[p] << 8 | a[p + 1];
            p += 2;
            if (!len || len > n - p || o + 4 + len > cap)
                return -1;
            memcpy(out + o, START, 4);
            memcpy(out + o + 4, a + p, len);
            o += 4 + len;
            p += len;
        }
    }
    *outlen = o;
    return 0;
}

int h264_avcc_first_sps(const uint8_t *a, size_t n, const uint8_t **sps, size_t *len)
{
    size_t l;
    if (n < 8 || a[0] != 1 || !(a[5] & 0x1f))
        return -1;
    l = (size_t)a[6] << 8 | a[7];
    if (!l || l > n - 8)
        return -1;
    *sps = a + 8;
    *len = l;
    return 0;
}

/* RBSP bit reader over the NAL payload, skipping emulation prevention bytes (00 00 03) */
typedef struct {
    const uint8_t *p;
    size_t n, byte;
    unsigned bit;
    int zeros, bad;
} bits;

static unsigned rbit(bits *b)
{
    unsigned v;
    if (b->byte >= b->n) {
        b->bad = 1;
        return 0;
    }
    if (b->bit == 0) {
        /* entering a new byte: drop an emulation prevention byte */
        if (b->zeros >= 2 && b->p[b->byte] == 3) {
            b->zeros = 0;
            b->byte++;
            if (b->byte >= b->n) {
                b->bad = 1;
                return 0;
            }
        }
        b->zeros = b->p[b->byte] == 0 ? b->zeros + 1 : 0;
    }
    v = (b->p[b->byte] >> (7 - b->bit)) & 1u;
    if (++b->bit == 8) {
        b->bit = 0;
        b->byte++;
    }
    return v;
}

static unsigned rbits(bits *b, unsigned k)
{
    unsigned v = 0;
    while (k--)
        v = v << 1 | rbit(b);
    return v;
}

static unsigned ue(bits *b)
{
    unsigned lz = 0;
    while (!rbit(b) && !b->bad)
        if (++lz > 31) {
            b->bad = 1;
            return 0;
        }
    if (b->bad)
        return 0;
    return (unsigned)((1ull << lz) - 1 + rbits(b, lz));
}

static int se(bits *b)
{
    unsigned k = ue(b);
    return (k & 1) ? (int)((k + 1) / 2) : -(int)(k / 2);
}

static void scaling_list(bits *b, unsigned size)
{
    int last = 8, next = 8;
    unsigned j;
    for (j = 0; j < size && !b->bad; j++) {
        if (next) {
            int delta = se(b);
            next = (last + delta + 256) % 256;
        }
        last = next ? next : last;
    }
}

int h264_parse_sps(const uint8_t *nal, size_t n, h264_sps_info *info)
{
    bits b;
    unsigned profile, chroma = 1, sep = 0, poc, w_mbs, h_map, frame_mbs_only, cx, cy, i;
    memset(info, 0, sizeof *info);
    if (n < 4 || (nal[0] & 0x1f) != 7)
        return -1;
    memset(&b, 0, sizeof b);
    b.p = nal + 1;
    b.n = n - 1;
    profile = rbits(&b, 8);
    rbits(&b, 8); /* constraint flags */
    info->level = rbits(&b, 8);
    info->profile = profile;
    ue(&b); /* seq_parameter_set_id */
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 ||
        profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        chroma = ue(&b);
        if (chroma > 3)
            return -1;
        if (chroma == 3)
            sep = rbit(&b);
        ue(&b);  /* bit_depth_luma_minus8 */
        ue(&b);  /* bit_depth_chroma_minus8 */
        rbit(&b); /* qpprime_y_zero_transform_bypass_flag */
        if (rbit(&b)) /* seq_scaling_matrix_present_flag */
            for (i = 0; i < (chroma != 3 ? 8u : 12u); i++)
                if (rbit(&b))
                    scaling_list(&b, i < 6 ? 16u : 64u);
    }
    ue(&b); /* log2_max_frame_num_minus4 */
    poc = ue(&b);
    if (poc == 0) {
        ue(&b);
    } else if (poc == 1) {
        unsigned cyc;
        rbit(&b);
        se(&b);
        se(&b);
        cyc = ue(&b);
        if (cyc > 255)
            return -1;
        for (i = 0; i < cyc; i++)
            se(&b);
    } else if (poc != 2) {
        return -1;
    }
    ue(&b);  /* max_num_ref_frames */
    rbit(&b); /* gaps_in_frame_num_value_allowed_flag */
    w_mbs = ue(&b) + 1;
    h_map = ue(&b) + 1;
    frame_mbs_only = rbit(&b);
    if (!frame_mbs_only)
        rbit(&b); /* mb_adaptive_frame_field_flag */
    rbit(&b);     /* direct_8x8_inference_flag */
    if (rbit(&b)) { /* frame_cropping_flag */
        info->crop_left = ue(&b);
        info->crop_right = ue(&b);
        info->crop_top = ue(&b);
        info->crop_bottom = ue(&b);
    }
    if (b.bad || w_mbs > 1024 || h_map > 1024)
        return -1;
    if (chroma == 0 || sep) {
        cx = 1;
        cy = 2 - frame_mbs_only;
    } else {
        cx = chroma == 3 ? 1u : 2u;
        cy = (chroma == 1 ? 2u : 1u) * (2 - frame_mbs_only);
    }
    /* each crop value bounded first: the sum of two values up to 2^32-1 could wrap past the check (review B-N2) */
    if (info->crop_left > w_mbs * 16 || info->crop_right > w_mbs * 16 || info->crop_top > h_map * 32 ||
        info->crop_bottom > h_map * 32)
        return -1;
    info->width = w_mbs * 16;
    info->height = (2 - frame_mbs_only) * h_map * 16;
    if (cx * (info->crop_left + info->crop_right) >= info->width || cy * (info->crop_top + info->crop_bottom) >= info->height)
        return -1;
    info->width -= cx * (info->crop_left + info->crop_right);
    info->height -= cy * (info->crop_top + info->crop_bottom);
    return 0;
}

size_t h264_annexb_bound(size_t n) { return n * 4; }

long h264_avcc_frame_to_annexb(const uint8_t *in, size_t n, int nal_len, uint8_t *out, size_t cap)
{
    size_t p = 0, o = 0;
    if (nal_len < 1 || nal_len > 4 || !n)
        return -1;
    while (p < n) {
        size_t len = 0;
        int i;
        if (n - p < (size_t)nal_len)
            return -1;
        for (i = 0; i < nal_len; i++)
            len = len << 8 | in[p + (size_t)i];
        p += (size_t)nal_len;
        if (!len || len > n - p || o + 4 + len > cap)
            return -1;
        memcpy(out + o, START, 4);
        memcpy(out + o + 4, in + p, len);
        o += 4 + len;
        p += len;
    }
    return (long)o;
}

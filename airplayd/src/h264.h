/* SPDX-License-Identifier: GPL-3.0-or-later */
/* H.264 helpers of the main-screen path (stream 110): the phone sends AVCC access units (NAL units with a big-endian length
 * prefix of 1..4 bytes) and a VideoConfig record that is an avcC (AVCDecoderConfigurationRecord); the unit's decoder wants Annex B
 * (start code 00 00 00 01 before every NAL unit) and the SPS/PPS once before the first picture. Pure functions, no allocation. */
#ifndef AP_H264_H
#define AP_H264_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned width, height;          /* luma size after cropping */
    unsigned profile, level;
    unsigned crop_left, crop_right, crop_top, crop_bottom;
} h264_sps_info;

/* avcC -> SPS and PPS units in Annex B (4-byte start codes), in record order. *nal_len = 1..4. 0 ok, -1 not a usable avcC
 * (version, lengths, no SPS or no PPS, output too small). */
int h264_avcc_to_annexb(const uint8_t *avcc, size_t n, uint8_t *out, size_t cap, size_t *outlen, int *nal_len);
/* The first SPS of an avcC (raw NAL unit, header byte included). 0 ok. */
int h264_avcc_first_sps(const uint8_t *avcc, size_t n, const uint8_t **sps, size_t *len);
/* Parses a raw SPS NAL unit (header byte first, emulation prevention bytes still in): size with cropping, profile, level.
   0 ok, -1 malformed or unsupported (e.g. a chroma format above 3). */
int h264_parse_sps(const uint8_t *nal, size_t n, h264_sps_info *info);
/* AVCC access unit -> Annex B. Returns the output length, or -1 (malformed: a length beyond the end, an empty unit, too small). */
long h264_avcc_frame_to_annexb(const uint8_t *in, size_t n, int nal_len, uint8_t *out, size_t cap);
/* Bytes an Annex B copy of an AVCC access unit needs at most (every 1-byte length prefix becomes 4 bytes). */
size_t h264_annexb_bound(size_t n);
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TLV8 as used by HomeKit-style pairing: 1 byte type, 1 byte length (0..255), value. Longer values are split into consecutive
   items of the same type (255 bytes each) and joined again on reading. */
#ifndef PAIR_TLV8_H
#define PAIR_TLV8_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
enum { TLV_METHOD = 0, TLV_IDENTIFIER = 1, TLV_SALT = 2, TLV_PUBLICKEY = 3, TLV_PROOF = 4, TLV_ENCRYPTED = 5, TLV_STATE = 6,
       TLV_ERROR = 7, TLV_RETRYDELAY = 8, TLV_CERTIFICATE = 9, TLV_SIGNATURE = 10, TLV_PERMISSIONS = 11, TLV_FRAGMENT_DATA = 12,
       TLV_FRAGMENT_LAST = 13, TLV_FLAGS = 0x13, TLV_SEPARATOR = 0xff };
typedef struct { uint8_t *buf; size_t cap, len; int overflow; } tlv_w;
void tlv_w_init(tlv_w *w, uint8_t *buf, size_t cap);
int  tlv_put(tlv_w *w, uint8_t type, const void *val, size_t n);   /* 0 ok, -1 overflow (sticky) */
int  tlv_put_u8(tlv_w *w, uint8_t type, uint8_t v);
/* Finds the first item of `type`, joins the directly following items of the same type. Returns 0 and the length in *outlen,
   -1 if absent, -2 if malformed input, -3 if it does not fit in cap (out may be NULL with cap 0 to just test/measure). */
int  tlv_get(const uint8_t *in, size_t inlen, uint8_t type, uint8_t *out, size_t cap, size_t *outlen);
int  tlv_valid(const uint8_t *in, size_t inlen);                    /* 1 if the item structure is well formed */
#endif

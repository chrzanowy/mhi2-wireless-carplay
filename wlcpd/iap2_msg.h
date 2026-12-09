/* SPDX-License-Identifier: GPL-3.0-or-later
 * iAP2 control-session messages: framing, parameter (TLV) reader and writer with nested groups.
 *
 * Message:   40 40 | total length (u16 BE, = 6 + parameters) | message id (u16 BE) | parameters
 * Parameter: length (u16 BE, = 4 + data) | parameter id (u16 BE) | data      (length 4 = a flag with no data)
 * A group parameter carries parameters as its data. Source: ipod-drvr-iap2.so link_send_message,
 * packet_addparam_blob/nodata, link_handle_iap2pkt. */
#ifndef IAP2_MSG_H
#define IAP2_MSG_H

#include <stddef.h>
#include <stdint.h>

#define IAP2_MSG_SOM 0x4040
#define IAP2_MSG_HDR 6
#define IAP2_PARAM_HDR 4
#define IAP2_MAX_NEST 4

/* ---- ids verified in the unit's driver / real USB log (see the stage 4 report) ---- */
#define IAP2_ID_START_IDENTIFICATION 0x1D00
#define IAP2_ID_IDENTIFICATION_INFORMATION 0x1D01
#define IAP2_ID_IDENTIFICATION_ACCEPTED 0x1D02
#define IAP2_ID_IDENTIFICATION_REJECTED 0x1D03
#define IAP2_ID_REQUEST_AUTH_CERTIFICATE 0xAA00
#define IAP2_ID_AUTH_CERTIFICATE 0xAA01
#define IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE 0xAA02
#define IAP2_ID_AUTH_RESPONSE 0xAA03
#define IAP2_ID_AUTH_FAILED 0xAA04
#define IAP2_ID_AUTH_SUCCEEDED 0xAA05
#define IAP2_ID_REQUEST_ACC_WIFI_CONFIG 0x5702
#define IAP2_ID_ACC_WIFI_CONFIG 0x5703

typedef struct {
    uint16_t id;
    const uint8_t *params; /* points into the caller's buffer */
    size_t params_len;
} iap2_msg_view;

typedef struct {
    uint16_t id;
    const uint8_t *data;
    size_t len;
} iap2_param;

/* 0 on success; -1 when the buffer is not exactly one well-formed message (bad start, length mismatch, truncated). */
int iap2_msg_parse(const uint8_t *buf, size_t len, iap2_msg_view *out);

/* Iterate parameters in [*cur, end). Returns 1 with *out set, 0 at the end, -1 on a malformed parameter. */
int iap2_param_next(const uint8_t **cur, const uint8_t *end, iap2_param *out);
/* First parameter with this id, 1 found / 0 not found / -1 malformed. */
int iap2_param_find(const uint8_t *buf, size_t len, uint16_t id, iap2_param *out);
/* Typed readers; return 0 on success, -1 on wrong size. */
int iap2_param_u8(const iap2_param *p, uint8_t *v);
int iap2_param_u16(const iap2_param *p, uint16_t *v);
int iap2_param_u32(const iap2_param *p, uint32_t *v);
/* Copy a string (no NUL on the wire; a trailing NUL is tolerated) into out, always NUL terminated. -1 if it does not fit. */
int iap2_param_str(const iap2_param *p, char *out, size_t cap);

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    int err;
    size_t msg_start;
    size_t group_start[IAP2_MAX_NEST];
    int depth;
    int in_msg;
} iap2_wr;

void iap2_wr_init(iap2_wr *w, uint8_t *buf, size_t cap);
void iap2_wr_msg_begin(iap2_wr *w, uint16_t id);
void iap2_wr_param(iap2_wr *w, uint16_t id, const void *data, size_t len);
void iap2_wr_param_none(iap2_wr *w, uint16_t id);
void iap2_wr_param_u8(iap2_wr *w, uint16_t id, uint8_t v);
void iap2_wr_param_u16(iap2_wr *w, uint16_t id, uint16_t v);
void iap2_wr_param_u32(iap2_wr *w, uint16_t id, uint32_t v);
void iap2_wr_param_str(iap2_wr *w, uint16_t id, const char *s); /* UTF-8 plus a NUL (verified: USB log, "VOLKSWAGEN" = param length 15) */
void iap2_wr_group_begin(iap2_wr *w, uint16_t id);
void iap2_wr_group_end(iap2_wr *w);
/* Finish the message and return its total length, or -1 if anything overflowed or a group is open. */
int iap2_wr_msg_end(iap2_wr *w);

#endif

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RTSP/1.0 and HTTP/1.x messages as the AirPlay control and event channels carry them: a start line, header lines, an empty line
 * (all CRLF), then Content-Length bytes of body. Zero copy: a parsed message points into the caller's buffer.
 * Requests:  METHOD SP path SP proto     (proto = NAME/d.d, e.g. RTSP/1.0, HTTP/1.1)
 * Responses: proto SP status SP reason
 * Several messages may sit in one buffer: rtsp_parse returns the first and its total length; the caller drops that many bytes. */
#ifndef AP_RTSP_H
#define AP_RTSP_H
#include <stddef.h>
#include <stdint.h>

#define RTSP_MAX_HEAD 8192u   /* start line + headers + empty line */
#define RTSP_MAX_HEADERS 32u

enum { RTSP_OK = 0, RTSP_NEED_MORE = 1, RTSP_E_HEAD = -1, RTSP_E_LINE = -2, RTSP_E_HDR = -3, RTSP_E_LEN = -4,
       RTSP_E_BODY = -5 };

typedef struct {
    const char *name, *val;
    size_t nlen, vlen;
} rtsp_hdr;

typedef struct {
    int is_response;
    const char *method, *path, *proto, *reason; /* not NUL terminated: use the lengths */
    size_t mlen, plen, prlen, rlen;
    int status;
    rtsp_hdr h[RTSP_MAX_HEADERS];
    unsigned nh;
    const uint8_t *body;
    size_t blen;
    size_t total;                               /* bytes of this message in the buffer */
} rtsp_msg;

/* RTSP_OK (message complete), RTSP_NEED_MORE, or an error: E_HEAD no end of header within RTSP_MAX_HEAD, E_LINE bad start line,
   E_HDR bad header line / too many / Transfer-Encoding, E_LEN bad or conflicting Content-Length, E_BODY body above body_max. */
int rtsp_parse(const uint8_t *buf, size_t avail, size_t body_max, rtsp_msg *m);
const char *rtsp_strerror(int e);
/* Header value by name (case insensitive), NULL when absent. */
const char *rtsp_get(const rtsp_msg *m, const char *name, size_t *vlen);
int rtsp_get_ulong(const rtsp_msg *m, const char *name, unsigned long *v);   /* 0 ok, -1 absent or not decimal */
int rtsp_method_is(const rtsp_msg *m, const char *method);                    /* exact */
int rtsp_path_ends(const rtsp_msg *m, const char *suffix);                    /* case insensitive, query part ignored */
const char *rtsp_reason(int status);

/* Writers: return the length written or -1 when cap is too small. extra = complete header lines ("Name: value\r\n"...) or NULL;
   ctype NULL = no Content-Type. Content-Length is always written. */
int rtsp_write_response(uint8_t *out, size_t cap, const char *proto, size_t prlen, int status, const char *cseq, size_t cseqlen,
                        const char *extra, const char *ctype, const uint8_t *body, size_t blen);
int rtsp_write_request(uint8_t *out, size_t cap, const char *method, const char *path, const char *proto, unsigned long cseq,
                       const char *extra, const char *ctype, const uint8_t *body, size_t blen);
#endif

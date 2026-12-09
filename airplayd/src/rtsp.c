/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RTSP/HTTP message parser and writer, see rtsp.h. */
#include "rtsp.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int ieq(const char *a, size_t an, const char *b)
{
    size_t i, bn = strlen(b);
    if (an != bn)
        return 0;
    for (i = 0; i < an; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
            return 0;
    return 1;
}

static int is_tchar(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("!#$%&'*+-.^_`|~", c));
}

/* NAME/d.d */
static int proto_ok(const char *p, size_t n)
{
    size_t i = 0;
    while (i < n && p[i] >= 'A' && p[i] <= 'Z')
        i++;
    if (i == 0 || i + 4 != n || p[i] != '/' || p[i + 1] < '0' || p[i + 1] > '9' || p[i + 2] != '.' || p[i + 3] < '0' ||
        p[i + 3] > '9')
        return 0;
    return 1;
}

static const char *find_crlfcrlf(const uint8_t *b, size_t n)
{
    size_t i;
    for (i = 0; i + 3 < n; i++)
        if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n')
            return (const char *)b + i;
    return NULL;
}

static int parse_start(const char *s, size_t n, rtsp_msg *m)
{
    const char *sp1 = memchr(s, ' ', n), *sp2;
    size_t i;
    for (i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] >= 0x7f)
            return RTSP_E_LINE;
    if (!sp1)
        return RTSP_E_LINE;
    sp2 = memchr(sp1 + 1, ' ', (size_t)(s + n - sp1 - 1));
    if (proto_ok(s, (size_t)(sp1 - s))) { /* response: proto status reason (reason may contain blanks or be empty) */
        size_t sl = sp2 ? (size_t)(sp2 - sp1 - 1) : (size_t)(s + n - sp1 - 1);
        int st = 0;
        if (sl != 3)
            return RTSP_E_LINE;
        for (i = 0; i < 3; i++) {
            char c = sp1[1 + i];
            if (c < '0' || c > '9')
                return RTSP_E_LINE;
            st = st * 10 + (c - '0');
        }
        if (st < 100)
            return RTSP_E_LINE;
        m->is_response = 1;
        m->proto = s;
        m->prlen = (size_t)(sp1 - s);
        m->status = st;
        m->reason = sp2 ? sp2 + 1 : s + n;
        m->rlen = sp2 ? (size_t)(s + n - sp2 - 1) : 0;
        return RTSP_OK;
    }
    if (!sp2 || memchr(sp2 + 1, ' ', (size_t)(s + n - sp2 - 1)))
        return RTSP_E_LINE;
    for (i = 0; s + i < sp1; i++)
        if (!is_tchar((unsigned char)s[i]))
            return RTSP_E_LINE;
    if (sp1 == s || sp2 == sp1 + 1 || !proto_ok(sp2 + 1, (size_t)(s + n - sp2 - 1)))
        return RTSP_E_LINE;
    m->is_response = 0;
    m->method = s;
    m->mlen = (size_t)(sp1 - s);
    m->path = sp1 + 1;
    m->plen = (size_t)(sp2 - sp1 - 1);
    m->proto = sp2 + 1;
    m->prlen = (size_t)(s + n - sp2 - 1);
    return RTSP_OK;
}

static int parse_len(const char *v, size_t n, size_t *out)
{
    size_t i, x = 0;
    if (n == 0 || n > 10)
        return -1;
    for (i = 0; i < n; i++) {
        if (v[i] < '0' || v[i] > '9')
            return -1;
        if (x > (SIZE_MAX - (size_t)(v[i] - '0')) / 10) /* a 32-bit size_t would wrap (review B-N1) */
            return -1;
        x = x * 10 + (size_t)(v[i] - '0');
    }
    *out = x;
    return 0;
}

int rtsp_parse(const uint8_t *buf, size_t avail, size_t body_max, rtsp_msg *m)
{
    const char *end, *line, *s = (const char *)buf;
    size_t head, clen = 0;
    int have_len = 0, r;
    memset(m, 0, sizeof *m);
    end = find_crlfcrlf(buf, avail < RTSP_MAX_HEAD ? avail : RTSP_MAX_HEAD);
    if (!end)
        return avail >= RTSP_MAX_HEAD ? RTSP_E_HEAD : RTSP_NEED_MORE;
    head = (size_t)(end - s) + 4;
    line = memchr(s, '\r', (size_t)(end - s) + 1);
    if (!line || line[1] != '\n')
        return RTSP_E_LINE;
    if (memchr(s, '\n', (size_t)(line - s)))
        return RTSP_E_LINE;
    r = parse_start(s, (size_t)(line - s), m);
    if (r)
        return r;
    line += 2;
    while (line < end + 2) {
        const char *eol = memchr(line, '\r', (size_t)(end + 2 - line)), *colon, *v, *ve;
        if (!eol || eol[1] != '\n' || memchr(line, '\n', (size_t)(eol - line)))
            return RTSP_E_HDR;
        if (m->nh >= RTSP_MAX_HEADERS)
            return RTSP_E_HDR;
        colon = memchr(line, ':', (size_t)(eol - line));
        if (!colon || colon == line)
            return RTSP_E_HDR;
        for (v = line; v < colon; v++)
            if (!is_tchar((unsigned char)*v))
                return RTSP_E_HDR;
        v = colon + 1;
        ve = eol;
        while (v < ve && (*v == ' ' || *v == '\t'))
            v++;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
            ve--;
        for (r = 0; v + r < ve; r++)
            if ((unsigned char)v[r] < 0x20 && v[r] != '\t')
                return RTSP_E_HDR;
        m->h[m->nh].name = line;
        m->h[m->nh].nlen = (size_t)(colon - line);
        m->h[m->nh].val = v;
        m->h[m->nh].vlen = (size_t)(ve - v);
        if (ieq(line, (size_t)(colon - line), "content-length")) {
            size_t l;
            if (parse_len(v, (size_t)(ve - v), &l) || (have_len && l != clen))
                return RTSP_E_LEN;
            clen = l;
            have_len = 1;
        } else if (ieq(line, (size_t)(colon - line), "transfer-encoding")) {
            return RTSP_E_HDR;
        }
        m->nh++;
        line = eol + 2;
    }
    if (clen > body_max)
        return RTSP_E_BODY;
    if (avail - head < clen)
        return RTSP_NEED_MORE;
    m->body = buf + head;
    m->blen = clen;
    m->total = head + clen;
    return RTSP_OK;
}

const char *rtsp_strerror(int e)
{
    switch (e) {
    case RTSP_OK: return "ok";
    case RTSP_NEED_MORE: return "incomplete";
    case RTSP_E_HEAD: return "header too long";
    case RTSP_E_LINE: return "bad start line";
    case RTSP_E_HDR: return "bad header";
    case RTSP_E_LEN: return "bad Content-Length";
    case RTSP_E_BODY: return "body too large";
    default: return "?";
    }
}

const char *rtsp_get(const rtsp_msg *m, const char *name, size_t *vlen)
{
    unsigned i;
    for (i = 0; i < m->nh; i++)
        if (ieq(m->h[i].name, m->h[i].nlen, name)) {
            if (vlen)
                *vlen = m->h[i].vlen;
            return m->h[i].val;
        }
    return NULL;
}

int rtsp_get_ulong(const rtsp_msg *m, const char *name, unsigned long *v)
{
    size_t n, i;
    unsigned long x = 0;
    const char *s = rtsp_get(m, name, &n);
    if (!s || n == 0 || n > 9)
        return -1;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        x = x * 10 + (unsigned long)(s[i] - '0');
    }
    *v = x;
    return 0;
}

int rtsp_method_is(const rtsp_msg *m, const char *method)
{
    return !m->is_response && m->mlen == strlen(method) && memcmp(m->method, method, m->mlen) == 0;
}

int rtsp_path_ends(const rtsp_msg *m, const char *suffix)
{
    size_t n = m->plen, k = strlen(suffix), i;
    const char *q;
    if (m->is_response)
        return 0;
    q = memchr(m->path, '?', n);
    if (q)
        n = (size_t)(q - m->path);
    if (n < k)
        return 0;
    for (i = 0; i < k; i++)
        if (lower((unsigned char)m->path[n - k + i]) != lower((unsigned char)suffix[i]))
            return 0;
    return 1;
}

const char *rtsp_reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 453: return "Not Enough Bandwidth";
    case 470: return "Connection Authorization Required";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return "Unknown";
    }
}

static int finish(uint8_t *out, size_t cap, int n, const char *ctype, const uint8_t *body, size_t blen)
{
    int k;
    if (n < 0 || (size_t)n >= cap)
        return -1;
    if (ctype) {
        k = snprintf((char *)out + n, cap - (size_t)n, "Content-Type: %s\r\n", ctype);
        if (k < 0 || (size_t)k >= cap - (size_t)n)
            return -1;
        n += k;
    }
    k = snprintf((char *)out + n, cap - (size_t)n, "Content-Length: %lu\r\n\r\n", (unsigned long)blen);
    if (k < 0 || (size_t)k >= cap - (size_t)n)
        return -1;
    n += k;
    if (blen > cap - (size_t)n)
        return -1;
    if (blen)
        memcpy(out + n, body, blen);
    return n + (int)blen;
}

int rtsp_write_response(uint8_t *out, size_t cap, const char *proto, size_t prlen, int status, const char *cseq, size_t cseqlen,
                        const char *extra, const char *ctype, const uint8_t *body, size_t blen)
{
    int n, k;
    if (!proto || prlen == 0 || prlen > 16) {
        proto = "RTSP/1.0";
        prlen = 8;
    }
    n = snprintf((char *)out, cap, "%.*s %d %s\r\n", (int)prlen, proto, status, rtsp_reason(status));
    if (n < 0 || (size_t)n >= cap)
        return -1;
    if (cseq && cseqlen) {
        k = snprintf((char *)out + n, cap - (size_t)n, "CSeq: %.*s\r\n", (int)(cseqlen > 32 ? 32 : cseqlen), cseq);
        if (k < 0 || (size_t)k >= cap - (size_t)n)
            return -1;
        n += k;
    }
    if (extra) {
        k = snprintf((char *)out + n, cap - (size_t)n, "%s", extra);
        if (k < 0 || (size_t)k >= cap - (size_t)n)
            return -1;
        n += k;
    }
    return finish(out, cap, n, ctype, body, blen);
}

int rtsp_write_request(uint8_t *out, size_t cap, const char *method, const char *path, const char *proto, unsigned long cseq,
                       const char *extra, const char *ctype, const uint8_t *body, size_t blen)
{
    int n = snprintf((char *)out, cap, "%s %s %s\r\nCSeq: %lu\r\n%s", method, path, proto, cseq, extra ? extra : "");
    return finish(out, cap, n, ctype, body, blen);
}

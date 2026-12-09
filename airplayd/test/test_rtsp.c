/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RTSP/HTTP parser and writer edge cases. */
#include <string.h>

#include "rtsp.h"
#include "tcheck.h"

static int parse(const char *s, size_t body_max, rtsp_msg *m) { return rtsp_parse((const uint8_t *)s, strlen(s), body_max, m); }

static int is(const char *p, size_t n, const char *s) { return n == strlen(s) && !memcmp(p, s, n); }

int main(void)
{
    rtsp_msg m;
    static uint8_t big[RTSP_MAX_HEAD + 100];
    uint8_t out[512];
    unsigned long v;
    size_t vl;
    const char *val;
    int n;

    CHECK(parse("POST /pair-setup RTSP/1.0\r\nCSeq: 3\r\nContent-Length: 6\r\nX-Apple-HKP: 0\r\n\r\nabcdef", 1000, &m) == RTSP_OK,
          "simple request");
    CHECK(!m.is_response && is(m.method, m.mlen, "POST") && is(m.path, m.plen, "/pair-setup") && is(m.proto, m.prlen, "RTSP/1.0"),
          "start line fields");
    CHECK(m.blen == 6 && !memcmp(m.body, "abcdef", 6) && m.total == strlen("POST /pair-setup RTSP/1.0\r\nCSeq: 3\r\nContent-Length: 6\r\nX-Apple-HKP: 0\r\n\r\nabcdef"),
          "body and total");
    CHECK(rtsp_get_ulong(&m, "cseq", &v) == 0 && v == 3, "case-insensitive header lookup");
    val = rtsp_get(&m, "x-apple-hkp", &vl);
    CHECK(val && vl == 1 && val[0] == '0', "header value trimmed");
    CHECK(rtsp_method_is(&m, "POST") && !rtsp_method_is(&m, "POS") && rtsp_path_ends(&m, "/PAIR-SETUP") && !rtsp_path_ends(&m, "/info"),
          "method and path helpers");

    CHECK(parse("POST /pair-setup RTSP/1.0\r\nContent-Length: 6\r\n\r\nabc", 1000, &m) == RTSP_NEED_MORE, "body incomplete");
    CHECK(parse("POST /pair-setup RTSP/1.0\r\nContent-Len", 1000, &m) == RTSP_NEED_MORE, "header incomplete");
    CHECK(parse("", 1000, &m) == RTSP_NEED_MORE, "empty buffer");

    {   /* two requests and a partial third in one buffer */
        const char *s = "GET /info RTSP/1.0\r\nCSeq: 1\r\n\r\nRECORD rtsp://x/1 RTSP/1.0\r\nCSeq: 2\r\n\r\nPOST /feed";
        size_t off = 0, len = strlen(s);
        int r1 = rtsp_parse((const uint8_t *)s, len, 100, &m), r2, r3;
        off += m.total;
        CHECK(r1 == RTSP_OK && m.blen == 0 && rtsp_path_ends(&m, "/info"), "first of three");
        r2 = rtsp_parse((const uint8_t *)s + off, len - off, 100, &m);
        CHECK(r2 == RTSP_OK && rtsp_method_is(&m, "RECORD"), "second of three");
        off += m.total;
        r3 = rtsp_parse((const uint8_t *)s + off, len - off, 100, &m);
        CHECK(r3 == RTSP_NEED_MORE, "partial third");
    }
    CHECK(parse("RTSP/1.0 200 OK\r\nCSeq: 7\r\nContent-Length: 0\r\n\r\n", 100, &m) == RTSP_OK && m.is_response && m.status == 200 &&
              is(m.reason, m.rlen, "OK"),
          "response");
    CHECK(parse("HTTP/1.1 470 Connection Authorization Required\r\n\r\n", 100, &m) == RTSP_OK && m.status == 470 &&
              is(m.reason, m.rlen, "Connection Authorization Required"),
          "response reason with blanks");
    CHECK(parse("RTSP/1.0 20 OK\r\n\r\n", 100, &m) == RTSP_E_LINE, "two-digit status");
    CHECK(parse("RTSP/1.0 2000 OK\r\n\r\n", 100, &m) == RTSP_E_LINE, "four-digit status");
    CHECK(parse("GET /info HTTP/1.1\r\n\r\n", 100, &m) == RTSP_OK && is(m.proto, m.prlen, "HTTP/1.1"), "HTTP/1.1 request");
    CHECK(parse("GET /info\r\n\r\n", 100, &m) == RTSP_E_LINE, "missing protocol");
    CHECK(parse("GET /info RTSP/1.0 extra\r\n\r\n", 100, &m) == RTSP_E_LINE, "extra start line token");
    CHECK(parse("GET  RTSP/1.0\r\n\r\n", 100, &m) == RTSP_E_LINE, "empty path");
    CHECK(parse("G(T /info RTSP/1.0\r\n\r\n", 100, &m) == RTSP_E_LINE, "bad method character");
    CHECK(parse("GET /info RTSP/10\r\n\r\n", 100, &m) == RTSP_E_LINE, "bad protocol version");
    CHECK(parse("GET /in\x01o RTSP/1.0\r\n\r\n", 100, &m) == RTSP_E_LINE, "control character in the start line");
    CHECK(parse("GET /info RTSP/1.0\nCSeq: 1\r\n\r\n", 100, &m) == RTSP_E_LINE, "bare LF in the start line");
    CHECK(parse("GET /info RTSP/1.0\r\nNoColon\r\n\r\n", 100, &m) == RTSP_E_HDR, "header without colon");
    CHECK(parse("GET /info RTSP/1.0\r\n: v\r\n\r\n", 100, &m) == RTSP_E_HDR, "empty header name");
    CHECK(parse("GET /info RTSP/1.0\r\nBad Name: v\r\n\r\n", 100, &m) == RTSP_E_HDR, "blank in header name");
    CHECK(parse("GET /info RTSP/1.0\r\nA: b\nc\r\n\r\n", 100, &m) == RTSP_E_HDR, "bare LF in a header");
    CHECK(parse("GET /info RTSP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n", 100, &m) == RTSP_E_HDR, "chunked refused");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: -1\r\n\r\n", 100, &m) == RTSP_E_LEN, "negative length");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: 1x\r\n\r\n", 100, &m) == RTSP_E_LEN, "length with garbage");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length:\r\n\r\n", 100, &m) == RTSP_E_LEN, "empty length");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: 99999999999\r\n\r\n", 100, &m) == RTSP_E_LEN, "length with 11 digits");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: 2\r\ncontent-length: 3\r\n\r\nabc", 100, &m) == RTSP_E_LEN,
          "conflicting lengths");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: 2\r\ncontent-length: 2\r\n\r\nab", 100, &m) == RTSP_OK, "repeated equal length");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length: 101\r\n\r\n", 100, &m) == RTSP_E_BODY, "body over the limit");
    CHECK(parse("GET /info RTSP/1.0\r\nContent-Length:   5  \r\n\r\nhello", 100, &m) == RTSP_OK && m.blen == 5, "blanks around the length");
    {
        char s[2048];
        int i, k = sprintf(s, "GET /info RTSP/1.0\r\n");
        for (i = 0; i < 33; i++)
            k += sprintf(s + k, "H%d: v\r\n", i);
        sprintf(s + k, "\r\n");
        CHECK(parse(s, 100, &m) == RTSP_E_HDR, "33 headers refused (max 32)");
    }
    memset(big, 'a', sizeof big);
    memcpy(big, "GET /info RTSP/1.0\r\nX: ", 23);
    CHECK(rtsp_parse(big, sizeof big, 100, &m) == RTSP_E_HEAD, "no end of header within the limit");
    CHECK(rtsp_parse(big, RTSP_MAX_HEAD - 1, 100, &m) == RTSP_NEED_MORE, "still waiting below the limit");
    CHECK(parse("GET /info?x=1 RTSP/1.0\r\n\r\n", 100, &m) == RTSP_OK && rtsp_path_ends(&m, "/info"), "query ignored by path_ends");
    CHECK(parse("SETUP rtsp://192.0.2.1/123 RTSP/1.0\r\n\r\n", 100, &m) == RTSP_OK && rtsp_method_is(&m, "SETUP"), "SETUP with an rtsp URL");

    /* writers */
    n = rtsp_write_response(out, sizeof out, "RTSP/1.0", 8, 470, "12", 2, "Server: AirTunes/1\r\n", NULL, NULL, 0);
    CHECK(n > 0 && !strncmp((char *)out, "RTSP/1.0 470 Connection Authorization Required\r\nCSeq: 12\r\nServer: AirTunes/1\r\nContent-Length: 0\r\n\r\n", (size_t)n),
          "470 response text");
    CHECK(rtsp_parse(out, (size_t)n, 100, &m) == RTSP_OK && m.is_response && m.status == 470, "our response parses");
    n = rtsp_write_request(out, sizeof out, "POST", "/command", "RTSP/1.0", 5, NULL, "application/x-apple-binary-plist",
                           (const uint8_t *)"xyz", 3);
    CHECK(n > 0 && rtsp_parse(out, (size_t)n, 100, &m) == RTSP_OK && rtsp_path_ends(&m, "/command") && m.blen == 3 &&
              rtsp_get_ulong(&m, "CSeq", &v) == 0 && v == 5,
          "request round trip");
    CHECK(rtsp_write_request(out, 40, "POST", "/command", "RTSP/1.0", 5, NULL, NULL, (const uint8_t *)"xyz", 3) == -1,
          "request does not fit");
    CHECK(rtsp_write_response(out, sizeof out, NULL, 0, 200, NULL, 0, NULL, NULL, NULL, 0) > 0 && !memcmp(out, "RTSP/1.0 200 OK", 15),
          "missing protocol falls back to RTSP/1.0");
    T_DONE("test_rtsp");
}

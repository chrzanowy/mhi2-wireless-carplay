/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Canonical text form of a parsed plist, the same one test/plist_fixtures.py produces from Python values:
 *   true | false | i:<decimal> | r:<8 bytes of the IEEE double, hex> | h:<data hex> | s:<UTF-8 hex> | [a,b] | {<key hex>=v,...}
 * Dates are written as reals (seconds since 2001), as plistlib stores them. */
#ifndef AP_BPLIST_DUMP_H
#define AP_BPLIST_DUMP_H
#include <stdio.h>
#include <string.h>

#include "bplist.h"

typedef struct {
    char *buf;
    size_t cap, len;
    int over;
} dumpbuf;

static void db_put(dumpbuf *b, const char *s, size_t n)
{
    if (b->len + n >= b->cap) {
        b->over = 1;
        return;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}
static void db_str(dumpbuf *b, const char *s) { db_put(b, s, strlen(s)); }
static void db_hex(dumpbuf *b, const uint8_t *p, size_t n)
{
    static const char hx[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n && !b->over; i++) {
        char t[2] = {hx[p[i] >> 4], hx[p[i] & 15]};
        db_put(b, t, 2);
    }
}

static int dump_obj(dumpbuf *b, const bp_doc *d, bp_obj o, unsigned depth)
{
    static char s[70000];
    size_t i, n;
    const uint8_t *p;
    uint64_t m;
    int neg, bl;
    double x;
    char num[48];
    if (depth > 70)
        return -1;
    switch (bp_type_of(d, o)) {
    case BP_BOOL:
        bp_bool(d, o, &bl);
        db_str(b, bl ? "true" : "false");
        return 0;
    case BP_INT:
        if (bp_int_raw(d, o, &m, &neg))
            return -1;
        if (neg)
            snprintf(num, sizeof num, "i:-%llu", (unsigned long long)(0 - m));
        else
            snprintf(num, sizeof num, "i:%llu", (unsigned long long)m);
        db_str(b, num);
        return 0;
    case BP_REAL:
    case BP_DATE: {
        uint8_t be[8];
        uint64_t u;
        int k;
        bp_real(d, o, &x);
        memcpy(&u, &x, 8);
        for (k = 0; k < 8; k++)
            be[k] = (uint8_t)(u >> (56 - 8 * k));
        db_str(b, "r:");
        db_hex(b, be, 8);
        return 0;
    }
    case BP_DATA:
        bp_data(d, o, &p, &n);
        db_str(b, "h:");
        db_hex(b, p, n);
        return 0;
    case BP_STRING: {
        int k = bp_string(d, o, s, sizeof s);
        if (k < 0)
            return -1;
        db_str(b, "s:");
        db_hex(b, (const uint8_t *)s, (size_t)k);
        return 0;
    }
    case BP_ARRAY:
        db_str(b, "[");
        n = bp_count(d, o);
        for (i = 0; i < n; i++) {
            if (i)
                db_str(b, ",");
            if (dump_obj(b, d, bp_array_at(d, o, i), depth + 1))
                return -1;
        }
        db_str(b, "]");
        return 0;
    case BP_DICT:
        db_str(b, "{");
        n = bp_count(d, o);
        for (i = 0; i < n; i++) {
            int k;
            if (i)
                db_str(b, ",");
            k = bp_string(d, bp_dict_key(d, o, i), s, sizeof s);
            if (k < 0)
                return -1;
            db_hex(b, (const uint8_t *)s, (size_t)k);
            db_str(b, "=");
            if (dump_obj(b, d, bp_dict_val(d, o, i), depth + 1))
                return -1;
        }
        db_str(b, "}");
        return 0;
    case BP_UID: case BP_NULL:
        db_str(b, "?");
        return 0;
    default:
        return -1;
    }
}
#endif

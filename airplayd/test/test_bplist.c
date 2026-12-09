/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bplist reader and writer: hand-made known answers (plistlib rules), round trips through the C writer and reader, limits,
 * malformed documents and a deterministic mutation fuzz (run under UBSan by the Makefile). Python's plistlib checks the same
 * code from the other side in plist_fixtures.py. */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "bplist.h"
#include "bplist_dump.h"
#include "tcheck.h"

static bpw_node nodes[4096];
static char arena[65536];
static uint8_t out[1 << 18];
static char text[1 << 18];

static long ser(bp_writer *w, uint32_t root) { return bpw_serialize(w, root, out, sizeof out); }

static const char *dump(const uint8_t *p, size_t n)
{
    bp_doc d;
    dumpbuf b = {text, sizeof text, 0, 0};
    int r = bp_open(&d, p, n, NULL);
    if (r)
        return bp_strerror(r);
    if (dump_obj(&b, &d, bp_root(&d), 0) || b.over)
        return "dump error";
    return text;
}

static void known_answers(void)
{
    bp_writer w;
    uint32_t r;
    long n;
    /* plistlib.dumps({'a': 1}, fmt=FMT_BINARY) */
    static const uint8_t ka1[] = {0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x51, 0x61, 0x10, 0x01,
                                  0x08, 0x0b, 0x0d, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0,
                                  0, 0, 0, 0, 0, 0, 0, 0x0f};
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_uint(&w, r, "a", 1);
    n = ser(&w, r);
    CHECK(n == (long)sizeof ka1 && !memcmp(out, ka1, sizeof ka1), "known answer {'a': 1} (%ld bytes)", n);
    CHECK(out[8] == 0xd1, "root object at offset 8");

    /* negative integers are 8 bytes: plistlib.dumps([-1]) */
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_array(&w);
    bpw_add(&w, r, bpw_int(&w, -1));
    n = ser(&w, r);
    {
        static const uint8_t ka2[] = {0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa1, 0x01, 0x13, 0xff, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0xff, 0x08, 0x0a, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 2,
                                      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13};
        CHECK(n == (long)sizeof ka2 && !memcmp(out, ka2, sizeof ka2), "known answer [-1]: 8-byte negative (%ld bytes)", n);
    }
    /* 2^63 and above: 16 bytes (0x14), as plistlib */
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_uint(&w, 18446744073709551000ull);
    n = ser(&w, r);
    CHECK(n > 25 && out[8] == 0x14 && !memcmp(out + 9, "\0\0\0\0\0\0\0\0", 8), "u64 above 2^63 as a 16-byte integer");
    {
        bp_doc d;
        uint64_t v = 0;
        int64_t sv;
        CHECK(bp_open(&d, out, (size_t)n, NULL) == BP_OK && bp_uint(&d, bp_root(&d), &v) == BP_OK && v == 18446744073709551000ull,
              "16-byte integer read back");
        CHECK(bp_int(&d, bp_root(&d), &sv) == BP_E_RANGE, "16-byte integer above INT64_MAX refused as int64");
    }
}

static void round_trips(void)
{
    bp_writer w;
    uint32_t r, a, dd;
    long n;
    bp_doc d;
    char s[256];
    int64_t iv;
    uint64_t uv;
    double x;
    const uint8_t *p;
    size_t pn;
    static const uint8_t blob[300] = {1, 2, 3};
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "ascii", "hello");
    bpw_put_str(&w, r, "empty", "");
    bpw_put_str(&w, r, "fifteen chars..", "exactly 15 ch.");
    bpw_put_str(&w, r, "utf", "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 \xf0\x9f\x9a\x97"); /* Polish letters + an astral car */
    bpw_put_int(&w, r, "neg", INT64_MIN);
    bpw_put_int(&w, r, "minus", -2);
    bpw_put_uint(&w, r, "max", UINT64_MAX);
    bpw_put_uint(&w, r, "u32", 0xffffffffu);
    bpw_put_real(&w, r, "pi", 3.25);
    bpw_put_bool(&w, r, "t", 1);
    bpw_put_bool(&w, r, "f", 0);
    bpw_put_data(&w, r, "blob", blob, sizeof blob);
    bpw_put_data(&w, r, "nodata", NULL, 0);
    a = bpw_array(&w);
    for (int i = 0; i < 300; i++)
        bpw_add(&w, a, bpw_uint(&w, (uint64_t)i * 1000u));
    bpw_put(&w, r, "many", a);
    dd = bpw_dict(&w);
    bpw_put(&w, r, "inner", dd);
    bpw_put(&w, dd, "deep", bpw_array(&w));
    bpw_put_str(&w, r, "printf", bpw_printf(&w, "%x-%d", 0x2a2a2a2au, 7));
    n = ser(&w, r);
    CHECK(n > 0, "serialize the mixed dictionary (%ld)", n);
    CHECK(bp_open(&d, out, (size_t)n, NULL) == BP_OK, "read it back");
    CHECK(d.ref_size == 2, "more than 255 objects: 2-byte references (%u)", d.ref_size);
    r = bp_root(&d);
    CHECK(bp_get_str(&d, r, "ascii", s, sizeof s) == 5 && !strcmp(s, "hello"), "ascii string");
    CHECK(bp_get_str(&d, r, "empty", s, sizeof s) == 0 && !s[0], "empty string");
    CHECK(bp_get_str(&d, r, "fifteen chars..", s, sizeof s) == 14, "string length 14 / key 15 (extended count)");
    CHECK(bp_get_str(&d, r, "utf", s, sizeof s) > 0 && !strcmp(s, "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 \xf0\x9f\x9a\x97"),
          "UTF-16 string with a surrogate pair back to UTF-8");
    CHECK(bp_str_eq(&d, bp_dict_get(&d, r, "utf"), "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 \xf0\x9f\x9a\x97"), "bp_str_eq on UTF-16");
    CHECK(!bp_str_eq(&d, bp_dict_get(&d, r, "utf"), "Za"), "bp_str_eq prefix is not equal");
    CHECK(bp_int(&d, bp_dict_get(&d, r, "neg"), &iv) == BP_OK && iv == INT64_MIN, "INT64_MIN");
    CHECK(bp_int(&d, bp_dict_get(&d, r, "minus"), &iv) == BP_OK && iv == -2, "-2");
    CHECK(bp_uint(&d, bp_dict_get(&d, r, "minus"), &uv) == BP_E_RANGE, "negative refused as unsigned");
    CHECK(bp_uint(&d, bp_dict_get(&d, r, "max"), &uv) == BP_OK && uv == UINT64_MAX, "UINT64_MAX");
    CHECK(bp_get_uint(&d, r, "u32", &uv) == 0 && uv == 0xffffffffu, "u32");
    CHECK(bp_real(&d, bp_dict_get(&d, r, "pi"), &x) == BP_OK && x == 3.25, "real");
    CHECK(bp_get_truthy(&d, r, "t") == 1 && bp_get_truthy(&d, r, "f") == 0 && bp_get_truthy(&d, r, "absent") == 0, "bools");
    CHECK(bp_data(&d, bp_dict_get(&d, r, "blob"), &p, &pn) == BP_OK && pn == 300 && p[2] == 3, "data 300 bytes");
    CHECK(bp_data(&d, bp_dict_get(&d, r, "nodata"), &p, &pn) == BP_OK && pn == 0, "empty data");
    CHECK(bp_count(&d, bp_dict_get(&d, r, "many")) == 300, "array of 300");
    CHECK(bp_uint(&d, bp_array_at(&d, bp_dict_get(&d, r, "many"), 299), &uv) == BP_OK && uv == 299000, "array element 299");
    CHECK(bp_array_at(&d, bp_dict_get(&d, r, "many"), 300) == BP_NIL, "array index out of range");
    CHECK(bp_type_of(&d, bp_dict_get(&d, bp_dict_get(&d, r, "inner"), "deep")) == BP_ARRAY, "nested containers");
    CHECK(bp_get_str(&d, r, "printf", s, sizeof s) > 0 && !strcmp(s, "2a2a2a2a-7"), "bpw_printf");
    CHECK(bp_get_str(&d, r, "ascii", s, 3) == -1, "string does not fit");
    CHECK(bp_dict_get(&d, r, "nope") == BP_NIL, "absent key");
    {
        /* copy through the writer again: identical bytes */
        uint8_t first[1 << 14];
        bp_writer w2;
        long n2;
        memcpy(first, out, (size_t)n);
        bpw_init(&w2, nodes, 4096, arena, sizeof arena);
        n2 = bpw_serialize(&w2, bpw_copy(&w2, &d, bp_root(&d)), out, sizeof out);
        CHECK(n2 == n && !memcmp(first, out, (size_t)n), "recode is byte identical");
    }
    /* lenient getters */
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "num", "18446744073709551615");
    bpw_put_str(&w, r, "big", "18446744073709551616");
    bpw_put_real(&w, r, "real", 4096.0);
    bpw_put_real(&w, r, "frac", 1.5);
    n = ser(&w, r);
    CHECK(bp_open(&d, out, (size_t)n, NULL) == BP_OK, "getters document");
    r = bp_root(&d);
    CHECK(bp_get_uint(&d, r, "num", &uv) == 0 && uv == UINT64_MAX, "decimal string as unsigned");
    CHECK(bp_get_uint(&d, r, "big", &uv) == -1, "decimal overflow refused");
    CHECK(bp_get_uint(&d, r, "real", &uv) == 0 && uv == 4096, "integral real as unsigned");
    CHECK(bp_get_uint(&d, r, "frac", &uv) == -1, "fractional real refused");
}

static void writer_limits(void)
{
    bp_writer w;
    bpw_node few[3];
    uint32_t r, a, cur;
    int i;
    bpw_init(&w, few, 3, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_uint(&w, r, "a", 1);
    bpw_put_uint(&w, r, "b", 2);
    bpw_put_uint(&w, r, "c", 3);
    CHECK(w.overflow && bpw_serialize(&w, r, out, sizeof out) == BP_E_LIMIT, "node overflow refuses to serialize");
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "x", "0123456789");
    CHECK(bpw_serialize(&w, r, out, 20) == BP_E_SPACE, "output too small");
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    a = r = bpw_array(&w);
    for (i = 0; i < 40; i++) {
        cur = bpw_array(&w);
        bpw_add(&w, a, cur);
        a = cur;
    }
    CHECK(bpw_serialize(&w, r, out, sizeof out) == BP_E_LIMIT, "writer depth limit");
    bpw_init(&w, nodes, 4096, arena, 8);
    CHECK(bpw_strdup(&w, "too long for the arena") == NULL && w.overflow, "arena overflow");
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_array(&w);
    bpw_put_uint(&w, r, "k", 1);
    CHECK(w.overflow, "bpw_put on an array is an error");
}

/* builds a document from raw parts: objects, offsets */
static size_t build_raw(uint8_t *b, const uint8_t *objs, size_t on, const uint8_t *offs, unsigned noff, unsigned off_size,
                        unsigned ref_size, uint64_t top)
{
    size_t p = 0, table;
    unsigned i;
    memcpy(b, "bplist00", 8);
    p = 8;
    memcpy(b + p, objs, on);
    p += on;
    table = p;
    memcpy(b + p, offs, noff * off_size);
    p += noff * off_size;
    memset(b + p, 0, 32);
    b[p + 6] = (uint8_t)off_size;
    b[p + 7] = (uint8_t)ref_size;
    for (i = 0; i < 8; i++) {
        b[p + 8 + 7 - i] = (uint8_t)((uint64_t)noff >> (8 * i));
        b[p + 16 + 7 - i] = (uint8_t)(top >> (8 * i));
        b[p + 24 + 7 - i] = (uint8_t)((uint64_t)table >> (8 * i));
    }
    return p + 32;
}

static void malformed(void)
{
    uint8_t b[512];
    size_t n;
    bp_doc d;
    bp_limits lim;
    /* a valid tiny document first: [ [ ] ] */
    {
        const uint8_t objs[] = {0xa1, 0x01, 0xa0};
        const uint8_t offs[] = {8, 10};
        n = build_raw(b, objs, sizeof objs, offs, 2, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_OK, "raw builder sanity");
    }
    {   /* cycle: an array that contains itself */
        const uint8_t objs[] = {0xa1, 0x00};
        const uint8_t offs[] = {8};
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_DEPTH, "self-referencing array refused");
    }
    {   /* a two-object cycle through a dictionary value */
        const uint8_t objs[] = {0xd1, 0x01, 0x02, 0x51, 'k', 0xa1, 0x00};
        const uint8_t offs[] = {8, 11, 13};
        n = build_raw(b, objs, sizeof objs, offs, 3, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_DEPTH, "dictionary cycle refused");
    }
    {   /* reference out of range */
        const uint8_t objs[] = {0xa1, 0x05};
        const uint8_t offs[] = {8};
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "reference beyond the object count");
    }
    {   /* offset pointing into the trailer */
        const uint8_t objs[] = {0x09};
        const uint8_t offs[] = {200};
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OFFSET, "offset outside the object area");
    }
    {   /* string longer than the buffer */
        const uint8_t objs[] = {0x5f, 0x10, 0xff, 'a'};
        const uint8_t offs[] = {8};
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "string count beyond the buffer");
    }
    {   /* array count of 2^62 (multiplication overflow guard) */
        const uint8_t objs[] = {0xaf, 0x13, 0x40, 0, 0, 0, 0, 0, 0, 0};
        const uint8_t offs[] = {8};
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "huge count refused");
    }
    {   /* dictionary key that is not a string */
        const uint8_t objs[] = {0xd1, 0x01, 0x01, 0x10, 0x05};
        const uint8_t offs[] = {8, 11};
        n = build_raw(b, objs, sizeof objs, offs, 2, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_TYPE, "integer dictionary key refused");
    }
    {   /* unknown markers, bad int size, bad real size, top >= count, bad ref size */
        const uint8_t m1[] = {0x70};
        const uint8_t m2[] = {0x15, 0, 0, 0, 0};
        const uint8_t m3[] = {0x21, 0, 0};
        const uint8_t offs[] = {8};
        n = build_raw(b, m1, 1, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "unknown marker 0x70");
        n = build_raw(b, m2, sizeof m2, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "integer of 32 bytes");
        n = build_raw(b, m3, sizeof m3, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_OBJECT, "real of 2 bytes");
        n = build_raw(b, m1, 1, offs, 1, 1, 1, 1);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_TRAILER, "top object beyond the count");
        n = build_raw(b, m1, 1, offs, 1, 1, 3, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_TRAILER, "reference size 3");
    }
    {   /* 16-byte integer with garbage in the upper half */
        const uint8_t objs[] = {0x14, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 5};
        const uint8_t offs[] = {8};
        uint64_t v;
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_OK && bp_uint(&d, bp_root(&d), &v) == BP_E_RANGE, "16-byte integer above 2^64");
    }
    {   /* UTF-16 with a lone surrogate: U+FFFD */
        const uint8_t objs[] = {0x62, 0xd8, 0x00, 0x00, 0x41};
        const uint8_t offs[] = {8};
        char s[16];
        n = build_raw(b, objs, sizeof objs, offs, 1, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_OK && bp_string(&d, bp_root(&d), s, sizeof s) == 4 && !strcmp(s, "\xef\xbf\xbd" "A"),
              "lone surrogate becomes U+FFFD");
    }
    {   /* a 4-byte real and a date */
        const uint8_t objs[] = {0xa2, 0x01, 0x02, 0x22, 0x40, 0x49, 0x0f, 0xdb, 0x33, 0x41, 0xc0, 0, 0, 0, 0, 0, 0};
        const uint8_t offs[] = {8, 11, 16};
        double x;
        n = build_raw(b, objs, sizeof objs, offs, 3, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_OK && bp_real(&d, bp_array_at(&d, bp_root(&d), 0), &x) == BP_OK &&
                  fabs(x - 3.14159274) < 1e-6,
              "4-byte real");
        CHECK(bp_type_of(&d, bp_array_at(&d, bp_root(&d), 1)) == BP_DATE &&
                  bp_real(&d, bp_array_at(&d, bp_root(&d), 1), &x) == BP_OK && x == 536870912.0,
              "date");
    }
    /* header, truncation */
    CHECK(bp_open(&d, (const uint8_t *)"bplist01xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", 47, NULL) == BP_E_HEADER, "bplist01 refused");
    CHECK(bp_open(&d, (const uint8_t *)"bplist00", 8, NULL) == BP_E_HEADER, "too short");
    CHECK(bp_open(&d, NULL, 0, NULL) == BP_E_HEADER, "NULL buffer");
    /* depth limit and visit budget: a chain 40 deep, and a DAG with 2^20 paths */
    {
        uint8_t objs[100], offs[50];
        unsigned i;
        for (i = 0; i < 40; i++) {
            objs[2 * i] = 0xa1;
            objs[2 * i + 1] = (uint8_t)(i + 1);
            offs[i] = (uint8_t)(8 + 2 * i);
        }
        objs[80] = 0xa0;
        offs[40] = 8 + 80;
        n = build_raw(b, objs, 81, offs, 41, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_DEPTH, "depth 41 refused by default (32)");
        memset(&lim, 0, sizeof lim);
        lim.max_depth = 48;
        CHECK(bp_open(&d, b, n, &lim) == BP_OK, "depth 41 allowed with max_depth 48");
        for (i = 0; i < 20; i++) { /* each level: array of two references to the next level */
            objs[3 * i] = 0xa2;
            objs[3 * i + 1] = (uint8_t)(i + 1);
            objs[3 * i + 2] = (uint8_t)(i + 1);
            offs[i] = (uint8_t)(8 + 3 * i);
        }
        objs[60] = 0x09;
        offs[20] = 8 + 60;
        n = build_raw(b, objs, 61, offs, 21, 1, 1, 0);
        CHECK(bp_open(&d, b, n, NULL) == BP_E_BUDGET, "shared-reference blow-up stopped by the visit budget");
    }
}

static uint32_t lcg(uint32_t *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 8;
}

static void fuzz(void)
{
    bp_writer w;
    uint32_t r, a, seed = 20261120u;
    long n;
    uint8_t base[4096], m[4096];
    int i, ok = 0, bad = 0;
    bpw_init(&w, nodes, 4096, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "changeModes");
    a = bpw_array(&w);
    for (i = 0; i < 20; i++) {
        uint32_t e = bpw_dict(&w);
        bpw_put_uint(&w, e, "resourceID", (uint64_t)i);
        bpw_put_int(&w, e, "neg", -i);
        bpw_put_str(&w, e, "s", i & 1 ? "\xc5\xbc" : "x");
        bpw_put_data(&w, e, "d", "abc", 3);
        bpw_put_real(&w, e, "r", i * 0.5);
        bpw_add(&w, a, e);
    }
    bpw_put(&w, r, "params", a);
    n = ser(&w, r);
    memcpy(base, out, (size_t)n);
    for (i = 0; i < 30000; i++) {
        bp_doc d;
        int k, flips = 1 + (int)(lcg(&seed) % 4);
        size_t len = (size_t)n;
        memcpy(m, base, (size_t)n);
        for (k = 0; k < flips; k++) {
            size_t pos = lcg(&seed) % len;
            switch (lcg(&seed) % 4) {
            case 0: m[pos] = (uint8_t)lcg(&seed); break;
            case 1: m[pos] ^= (uint8_t)(1u << (lcg(&seed) % 8)); break;
            case 2: m[pos] = (uint8_t)(m[pos] + 1); break;
            default: len = pos + 1 > 40 ? pos + 1 : len; break; /* truncation */
            }
        }
        if (bp_open(&d, m, len, NULL) == BP_OK) {
            dumpbuf b = {text, sizeof text, 0, 0};
            dump_obj(&b, &d, bp_root(&d), 0);
            ok++;
        } else {
            bad++;
        }
    }
    CHECK(ok > 0 && bad > 0, "fuzz: %d mutants accepted, %d refused, no crash", ok, bad);
}

int main(void)
{
    known_answers();
    round_trips();
    writer_limits();
    malformed();
    fuzz();
    (void)dump;
    T_DONE("test_bplist");
}

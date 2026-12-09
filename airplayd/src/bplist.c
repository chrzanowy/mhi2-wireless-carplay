/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Binary property lists, see bplist.h. Written from the format as Python's plistlib reads and writes it. */
#include "bplist.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define DEF_DEPTH 32u
#define MAX_DEPTH_CAP 64u
#define DEF_VISITS 65536ul
#define DEF_OBJECTS 65536ul
#define W_MAX_DEPTH 32u

/* ------------------------------------------------------------------ reader */

typedef struct {
    uint8_t marker;
    bp_type type;
    uint64_t count;  /* elements / bytes / characters */
    uint64_t pay;    /* payload offset */
    uint64_t plen;   /* payload length in bytes */
} obj_info;

static uint64_t be_uint(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    unsigned i;
    for (i = 0; i < n; i++)
        v = v << 8 | p[i];
    return v;
}

static int size_ok(unsigned s) { return s == 1 || s == 2 || s == 4 || s == 8; }

/* offset of object idx, checked: inside [8, table) */
static int obj_offset(const bp_doc *d, uint64_t idx, uint64_t *off)
{
    uint64_t o;
    if (idx >= d->nobj)
        return BP_E_OBJECT;
    o = be_uint(d->buf + d->table + idx * d->off_size, d->off_size);
    if (o < 8 || o >= d->table)
        return BP_E_OFFSET;
    *off = o;
    return BP_OK;
}

static int obj_get(const bp_doc *d, uint64_t idx, obj_info *in)
{
    uint64_t off, p, avail, unit = 1;
    uint8_t m, hi, lo;
    int r = obj_offset(d, idx, &off);
    if (r)
        return r;
    m = d->buf[off];
    hi = m >> 4;
    lo = m & 15;
    p = off + 1;
    in->marker = m;
    in->count = 0;
    switch (hi) {
    case 0x0:
        if (m == 0x00)
            in->type = BP_NULL;
        else if (m == 0x08 || m == 0x09)
            in->type = BP_BOOL;
        else
            return BP_E_OBJECT;
        in->pay = p;
        in->plen = 0;
        return BP_OK;
    case 0x1:
        if (lo > 4)
            return BP_E_OBJECT;
        in->type = BP_INT;
        in->plen = 1u << lo;
        break;
    case 0x2:
        if (lo != 2 && lo != 3)
            return BP_E_OBJECT;
        in->type = BP_REAL;
        in->plen = 1u << lo;
        break;
    case 0x3:
        if (m != 0x33)
            return BP_E_OBJECT;
        in->type = BP_DATE;
        in->plen = 8;
        break;
    case 0x8:
        if (!size_ok((unsigned)lo + 1u))
            return BP_E_OBJECT;
        in->type = BP_UID;
        in->plen = (uint64_t)lo + 1u;
        break;
    case 0x4: case 0x5: case 0x6: case 0xA: case 0xD:
        if (lo == 15) { /* extended count: an integer object follows */
            uint8_t im;
            unsigned isz;
            if (p >= d->table)
                return BP_E_OBJECT;
            im = d->buf[p];
            if ((im >> 4) != 0x1 || (im & 15) > 3)
                return BP_E_OBJECT;
            isz = 1u << (im & 15);
            if (p + 1 + isz > d->table)
                return BP_E_OBJECT;
            in->count = be_uint(d->buf + p + 1, isz);
            p += 1 + isz;
        } else {
            in->count = lo;
        }
        if (hi == 0x4) { in->type = BP_DATA; unit = 1; }
        else if (hi == 0x5) { in->type = BP_STRING; unit = 1; }
        else if (hi == 0x6) { in->type = BP_STRING; unit = 2; }
        else if (hi == 0xA) { in->type = BP_ARRAY; unit = d->ref_size; }
        else { in->type = BP_DICT; unit = 2u * d->ref_size; }
        avail = d->table - p;
        if (in->count > avail / unit)
            return BP_E_OBJECT;
        in->pay = p;
        in->plen = in->count * unit;
        return BP_OK;
    default:
        return BP_E_OBJECT;
    }
    if (p + in->plen > d->table)
        return BP_E_OBJECT;
    in->pay = p;
    return BP_OK;
}

static uint64_t ref_at(const bp_doc *d, uint64_t pos) { return be_uint(d->buf + pos, d->ref_size); }

typedef struct {
    unsigned max_depth;
    unsigned long max_visits, visits;
} walk_ctx;

static int walk(const bp_doc *d, uint64_t idx, unsigned depth, walk_ctx *w)
{
    obj_info in;
    uint64_t i, n;
    int r;
    if (++w->visits > w->max_visits)
        return BP_E_BUDGET;
    r = obj_get(d, idx, &in);
    if (r)
        return r;
    if (in.type != BP_ARRAY && in.type != BP_DICT)
        return BP_OK;
    if (depth + 1 > w->max_depth)
        return BP_E_DEPTH;
    n = in.count;
    for (i = 0; i < n; i++) {
        uint64_t ref = ref_at(d, in.pay + i * d->ref_size);
        if (ref >= d->nobj)
            return BP_E_OBJECT;
        if (in.type == BP_DICT) {
            obj_info k;
            uint64_t vref = ref_at(d, in.pay + (in.count + i) * d->ref_size);
            if (vref >= d->nobj)
                return BP_E_OBJECT;
            if (++w->visits > w->max_visits)
                return BP_E_BUDGET;
            r = obj_get(d, ref, &k);
            if (r)
                return r;
            if (k.type != BP_STRING)
                return BP_E_TYPE;
            ref = vref;
        }
        r = walk(d, ref, depth + 1, w);
        if (r)
            return r;
    }
    return BP_OK;
}

int bp_open(bp_doc *d, const uint8_t *buf, size_t len, const bp_limits *lim)
{
    const uint8_t *t;
    walk_ctx w;
    unsigned long max_obj = lim && lim->max_objects ? lim->max_objects : DEF_OBJECTS;
    uint64_t i;
    memset(d, 0, sizeof *d);
    if (!buf || len < 8 + 1 + 1 + 32 || memcmp(buf, "bplist00", 8) != 0)
        return BP_E_HEADER;
    t = buf + len - 32;
    d->buf = buf;
    d->len = len;
    d->off_size = t[6];
    d->ref_size = t[7];
    d->nobj = be_uint(t + 8, 8);
    d->top = be_uint(t + 16, 8);
    d->table = be_uint(t + 24, 8);
    if (!size_ok(d->off_size) || !size_ok(d->ref_size) || d->nobj == 0 || d->top >= d->nobj)
        return BP_E_TRAILER;
    if (d->nobj > max_obj)
        return BP_E_LIMIT;
    if (d->table < 9 || d->table > len - 32 || d->nobj > (len - 32 - d->table) / d->off_size)
        return BP_E_TRAILER;
    for (i = 0; i < d->nobj; i++) {
        uint64_t off;
        int r = obj_offset(d, i, &off);
        if (r)
            return r;
    }
    w.max_depth = lim && lim->max_depth ? lim->max_depth : DEF_DEPTH;
    if (w.max_depth > MAX_DEPTH_CAP)
        w.max_depth = MAX_DEPTH_CAP;
    w.max_visits = lim && lim->max_visits ? lim->max_visits : DEF_VISITS;
    w.visits = 0;
    return walk(d, d->top, 0, &w);
}

const char *bp_strerror(int e)
{
    switch (e) {
    case BP_OK: return "ok";
    case BP_E_HEADER: return "bad header";
    case BP_E_TRAILER: return "bad trailer";
    case BP_E_OFFSET: return "bad offset";
    case BP_E_OBJECT: return "bad object";
    case BP_E_DEPTH: return "too deep";
    case BP_E_BUDGET: return "too many objects visited";
    case BP_E_TYPE: return "wrong type";
    case BP_E_RANGE: return "out of range";
    case BP_E_SPACE: return "no space";
    case BP_E_LIMIT: return "limit";
    default: return "?";
    }
}

bp_obj bp_root(const bp_doc *d) { return d->nobj ? (bp_obj)d->top : BP_NIL; }

bp_type bp_type_of(const bp_doc *d, bp_obj o)
{
    obj_info in;
    if (o == BP_NIL || obj_get(d, o, &in))
        return BP_NONE;
    return in.type;
}

size_t bp_count(const bp_doc *d, bp_obj o)
{
    obj_info in;
    if (o == BP_NIL || obj_get(d, o, &in))
        return 0;
    return (size_t)in.count;
}

static bp_obj child(const bp_doc *d, bp_obj o, size_t i, bp_type want, int val)
{
    obj_info in;
    uint64_t r;
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != want || i >= in.count)
        return BP_NIL;
    r = ref_at(d, in.pay + ((val ? in.count : 0) + i) * d->ref_size);
    return r < d->nobj ? (bp_obj)r : BP_NIL;
}

bp_obj bp_array_at(const bp_doc *d, bp_obj o, size_t i) { return child(d, o, i, BP_ARRAY, 0); }
bp_obj bp_dict_key(const bp_doc *d, bp_obj o, size_t i) { return child(d, o, i, BP_DICT, 0); }
bp_obj bp_dict_val(const bp_doc *d, bp_obj o, size_t i) { return child(d, o, i, BP_DICT, 1); }

bp_obj bp_dict_get(const bp_doc *d, bp_obj o, const char *key)
{
    size_t i, n;
    if (bp_type_of(d, o) != BP_DICT)
        return BP_NIL;
    n = bp_count(d, o);
    for (i = 0; i < n; i++)
        if (bp_str_eq(d, bp_dict_key(d, o, i), key))
            return bp_dict_val(d, o, i);
    return BP_NIL;
}

int bp_bool(const bp_doc *d, bp_obj o, int *v)
{
    obj_info in;
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != BP_BOOL)
        return BP_E_TYPE;
    *v = in.marker == 0x09;
    return BP_OK;
}

int bp_int_raw(const bp_doc *d, bp_obj o, uint64_t *mag, int *neg)
{
    obj_info in;
    const uint8_t *p;
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != BP_INT)
        return BP_E_TYPE;
    p = d->buf + in.pay;
    if (in.plen == 16) {
        uint64_t h = be_uint(p, 8), l = be_uint(p + 8, 8);
        if (h == 0) {
            *mag = l;
            *neg = 0;
        } else if (h == UINT64_MAX && (l >> 63)) {
            *mag = l;
            *neg = 1;
        } else {
            return BP_E_RANGE;
        }
        return BP_OK;
    }
    *mag = be_uint(p, (unsigned)in.plen);
    *neg = in.plen == 8 && (*mag >> 63);
    return BP_OK;
}

int bp_uint(const bp_doc *d, bp_obj o, uint64_t *v)
{
    uint64_t m;
    int neg, r = bp_int_raw(d, o, &m, &neg);
    if (r)
        return r;
    if (neg)
        return BP_E_RANGE;
    *v = m;
    return BP_OK;
}

int bp_int(const bp_doc *d, bp_obj o, int64_t *v)
{
    uint64_t m;
    int neg, r = bp_int_raw(d, o, &m, &neg);
    if (r)
        return r;
    if (!neg && m > (uint64_t)INT64_MAX)
        return BP_E_RANGE;
    *v = neg ? -(int64_t)(~m) - 1 : (int64_t)m;
    return BP_OK;
}

static double be_double(const uint8_t *p)
{
    uint64_t u = be_uint(p, 8);
    double v;
    memcpy(&v, &u, sizeof v);
    return v;
}

static float be_float(const uint8_t *p)
{
    uint32_t u = (uint32_t)be_uint(p, 4);
    float v;
    memcpy(&v, &u, sizeof v);
    return v;
}

int bp_real(const bp_doc *d, bp_obj o, double *v)
{
    obj_info in;
    if (o == BP_NIL || obj_get(d, o, &in))
        return BP_E_TYPE;
    if (in.type == BP_REAL || in.type == BP_DATE) {
        *v = in.plen == 4 ? (double)be_float(d->buf + in.pay) : be_double(d->buf + in.pay);
        return BP_OK;
    }
    if (in.type == BP_INT) {
        int64_t i;
        uint64_t u;
        if (bp_int(d, o, &i) == BP_OK) {
            *v = (double)i;
            return BP_OK;
        }
        if (bp_uint(d, o, &u) == BP_OK) {
            *v = (double)u;
            return BP_OK;
        }
    }
    return BP_E_TYPE;
}

int bp_data(const bp_doc *d, bp_obj o, const uint8_t **p, size_t *n)
{
    obj_info in;
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != BP_DATA)
        return BP_E_TYPE;
    *p = d->buf + in.pay;
    *n = (size_t)in.plen;
    return BP_OK;
}

/* UTF-16BE code point iterator over [p, p+units) */
static uint32_t u16_next(const uint8_t *p, uint64_t units, uint64_t *i)
{
    uint32_t c = (uint32_t)p[2 * *i] << 8 | p[2 * *i + 1];
    (*i)++;
    if (c >= 0xd800 && c < 0xdc00) {
        if (*i < units) {
            uint32_t c2 = (uint32_t)p[2 * *i] << 8 | p[2 * *i + 1];
            if (c2 >= 0xdc00 && c2 < 0xe000) {
                (*i)++;
                return 0x10000u + ((c - 0xd800u) << 10) + (c2 - 0xdc00u);
            }
        }
        return 0xfffd;
    }
    if (c >= 0xdc00 && c < 0xe000)
        return 0xfffd;
    return c;
}

static unsigned utf8_put(uint32_t c, char *o)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xc0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c < 0x10000) { o[0] = (char)(0xe0 | c >> 12); o[1] = (char)(0x80 | ((c >> 6) & 63)); o[2] = (char)(0x80 | (c & 63)); return 3; }
    o[0] = (char)(0xf0 | c >> 18); o[1] = (char)(0x80 | ((c >> 12) & 63)); o[2] = (char)(0x80 | ((c >> 6) & 63));
    o[3] = (char)(0x80 | (c & 63));
    return 4;
}

int bp_string(const bp_doc *d, bp_obj o, char *out, size_t cap)
{
    obj_info in;
    size_t w = 0;
    if (cap == 0)
        return BP_E_SPACE;
    out[0] = 0;
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != BP_STRING)
        return BP_E_TYPE;
    if ((in.marker >> 4) == 0x5) {
        if (in.count >= cap) {
            memcpy(out, d->buf + in.pay, cap - 1);
            out[cap - 1] = 0;
            return BP_E_SPACE;
        }
        memcpy(out, d->buf + in.pay, (size_t)in.count);
        out[in.count] = 0;
        return (int)in.count;
    } else {
        uint64_t i = 0;
        while (i < in.count) {
            char tmp[4];
            unsigned k = utf8_put(u16_next(d->buf + in.pay, in.count, &i), tmp);
            if (w + k >= cap) {
                out[w] = 0;
                return BP_E_SPACE;
            }
            memcpy(out + w, tmp, k);
            w += k;
        }
        out[w] = 0;
        return (int)w;
    }
}

int bp_str_eq(const bp_doc *d, bp_obj o, const char *s)
{
    obj_info in;
    size_t n = strlen(s);
    if (o == BP_NIL || obj_get(d, o, &in) || in.type != BP_STRING)
        return 0;
    if ((in.marker >> 4) == 0x5)
        return in.count == n && memcmp(d->buf + in.pay, s, n) == 0;
    {
        uint64_t i = 0;
        size_t pos = 0;
        while (i < in.count) {
            char tmp[4];
            unsigned k = utf8_put(u16_next(d->buf + in.pay, in.count, &i), tmp);
            if (pos + k > n || memcmp(s + pos, tmp, k) != 0)
                return 0;
            pos += k;
        }
        return pos == n;
    }
}

int bp_get_u64_bits(const bp_doc *d, bp_obj dict, const char *key, uint64_t *v, int *was_neg)
{
    bp_obj o = bp_dict_get(d, dict, key);
    uint64_t m;
    int neg;
    *was_neg = 0;
    if (bp_type_of(d, o) == BP_INT) {
        if (bp_int_raw(d, o, &m, &neg))
            return -1;
        *v = m;
        *was_neg = neg;
        return 0;
    }
    return bp_get_uint(d, dict, key, v);
}

int bp_get_uint(const bp_doc *d, bp_obj dict, const char *key, uint64_t *v)
{
    bp_obj o = bp_dict_get(d, dict, key);
    double r;
    char s[24];
    switch (bp_type_of(d, o)) {
    case BP_INT:
        return bp_uint(d, o, v) == BP_OK ? 0 : -1;
    case BP_REAL:
        if (bp_real(d, o, &r) || !(r >= 0) || r >= 18446744073709551616.0 || r != (double)(uint64_t)r)
            return -1;
        *v = (uint64_t)r;
        return 0;
    case BP_STRING: {
        uint64_t x = 0;
        int n = bp_string(d, o, s, sizeof s), i;
        if (n <= 0)
            return -1;
        for (i = 0; i < n; i++) {
            unsigned dg;
            if (s[i] < '0' || s[i] > '9')
                return -1;
            dg = (unsigned)(s[i] - '0');
            if (x > (UINT64_MAX - dg) / 10)
                return -1;
            x = x * 10 + dg;
        }
        *v = x;
        return 0;
    }
    default:
        return -1;
    }
}

int bp_get_str(const bp_doc *d, bp_obj dict, const char *key, char *out, size_t cap)
{
    int r = bp_string(d, bp_dict_get(d, dict, key), out, cap);
    return r >= 0 ? r : -1;
}

int bp_get_truthy(const bp_doc *d, bp_obj dict, const char *key)
{
    bp_obj o = bp_dict_get(d, dict, key);
    int b;
    double r;
    switch (bp_type_of(d, o)) {
    case BP_BOOL: return bp_bool(d, o, &b) == BP_OK && b;
    case BP_INT: case BP_REAL: return bp_real(d, o, &r) == BP_OK && r != 0;
    case BP_STRING: return bp_count(d, o) > 0;
    case BP_DATA: case BP_ARRAY: case BP_DICT: return 1;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ writer */

void bpw_init(bp_writer *w, bpw_node *nodes, uint32_t ncap, char *arena, size_t acap)
{
    w->n = nodes;
    w->cap = ncap;
    w->used = 0;
    w->arena = arena;
    w->acap = arena ? acap : 0;
    w->aused = 0;
    w->overflow = 0;
}

static uint32_t node_new(bp_writer *w, uint8_t type)
{
    bpw_node *n;
    if (w->used >= w->cap) {
        w->overflow = 1;
        return BP_NIL;
    }
    n = &w->n[w->used];
    memset(n, 0, sizeof *n);
    n->type = type;
    n->first = n->last = n->next = BP_NIL;
    return w->used++;
}

uint32_t bpw_dict(bp_writer *w) { return node_new(w, BP_DICT); }
uint32_t bpw_array(bp_writer *w) { return node_new(w, BP_ARRAY); }

uint32_t bpw_bool(bp_writer *w, int v)
{
    uint32_t i = node_new(w, BP_BOOL);
    if (i != BP_NIL)
        w->n[i].v.u = v ? 1 : 0;
    return i;
}

uint32_t bpw_uint(bp_writer *w, uint64_t v)
{
    uint32_t i = node_new(w, BP_INT);
    if (i != BP_NIL)
        w->n[i].v.u = v;
    return i;
}

uint32_t bpw_int(bp_writer *w, int64_t v)
{
    uint32_t i = node_new(w, BP_INT);
    if (i != BP_NIL) {
        w->n[i].v.u = (uint64_t)v;
        w->n[i].neg = v < 0;
    }
    return i;
}

uint32_t bpw_real(bp_writer *w, double v)
{
    uint32_t i = node_new(w, BP_REAL);
    if (i != BP_NIL)
        w->n[i].v.r = v;
    return i;
}

uint32_t bpw_str(bp_writer *w, const char *s)
{
    uint32_t i;
    if (!s) {
        w->overflow = 1;
        return BP_NIL;
    }
    i = node_new(w, BP_STRING);
    if (i != BP_NIL)
        w->n[i].p = s;
    return i;
}

uint32_t bpw_data(bp_writer *w, const void *p, size_t n)
{
    uint32_t i;
    if (n > 0x7fffffffu || (!p && n)) {
        w->overflow = 1;
        return BP_NIL;
    }
    i = node_new(w, BP_DATA);
    if (i != BP_NIL) {
        w->n[i].p = p ? p : "";
        w->n[i].n = (uint32_t)n;
    }
    return i;
}

const char *bpw_strdup(bp_writer *w, const char *s)
{
    size_t n = strlen(s) + 1;
    char *r;
    if (w->aused + n > w->acap) {
        w->overflow = 1;
        return NULL;
    }
    r = w->arena + w->aused;
    memcpy(r, s, n);
    w->aused += n;
    return r;
}

const char *bpw_printf(bp_writer *w, const char *fmt, ...)
{
    va_list ap;
    int n;
    char *r;
    if (w->aused >= w->acap) {
        w->overflow = 1;
        return NULL;
    }
    r = w->arena + w->aused;
    va_start(ap, fmt);
    n = vsnprintf(r, w->acap - w->aused, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= w->acap - w->aused) {
        w->overflow = 1;
        return NULL;
    }
    w->aused += (size_t)n + 1;
    return r;
}

static void link_child(bp_writer *w, uint32_t parent, uint32_t c, const char *key, uint8_t want)
{
    bpw_node *p;
    if (parent == BP_NIL || c == BP_NIL || parent >= w->used || c >= w->used || w->n[parent].type != want ||
        (want == BP_DICT && !key) || c == parent) {
        w->overflow = 1;
        return;
    }
    p = &w->n[parent];
    w->n[c].key = key;
    w->n[c].next = BP_NIL;
    if (p->last == BP_NIL)
        p->first = c;
    else
        w->n[p->last].next = c;
    p->last = c;
    p->n++;
}

void bpw_add(bp_writer *w, uint32_t a, uint32_t c) { link_child(w, a, c, NULL, BP_ARRAY); }
void bpw_put(bp_writer *w, uint32_t d, const char *k, uint32_t c) { link_child(w, d, c, k, BP_DICT); }
void bpw_put_uint(bp_writer *w, uint32_t d, const char *k, uint64_t v) { bpw_put(w, d, k, bpw_uint(w, v)); }
void bpw_put_int(bp_writer *w, uint32_t d, const char *k, int64_t v) { bpw_put(w, d, k, bpw_int(w, v)); }
void bpw_put_bool(bp_writer *w, uint32_t d, const char *k, int v) { bpw_put(w, d, k, bpw_bool(w, v)); }
void bpw_put_str(bp_writer *w, uint32_t d, const char *k, const char *s) { bpw_put(w, d, k, bpw_str(w, s)); }
void bpw_put_data(bp_writer *w, uint32_t d, const char *k, const void *p, size_t n) { bpw_put(w, d, k, bpw_data(w, p, n)); }
void bpw_put_real(bp_writer *w, uint32_t d, const char *k, double v) { bpw_put(w, d, k, bpw_real(w, v)); }

static const char *copy_str(bp_writer *w, const bp_doc *d, bp_obj o)
{
    char *r;
    int n;
    if (w->aused >= w->acap) {
        w->overflow = 1;
        return NULL;
    }
    r = w->arena + w->aused;
    n = bp_string(d, o, r, w->acap - w->aused);
    if (n < 0) {
        w->overflow = 1;
        return NULL;
    }
    w->aused += (size_t)n + 1;
    return r;
}

static uint32_t copy_rec(bp_writer *w, const bp_doc *d, bp_obj o, unsigned depth)
{
    uint32_t r = BP_NIL;
    size_t i, n;
    uint64_t m;
    int neg, b;
    double x;
    const uint8_t *p;
    if (depth > W_MAX_DEPTH) {
        w->overflow = 1;
        return BP_NIL;
    }
    switch (bp_type_of(d, o)) {
    case BP_BOOL:
        bp_bool(d, o, &b);
        return bpw_bool(w, b);
    case BP_INT:
        if (bp_int_raw(d, o, &m, &neg))
            break;
        if (neg)
            return bpw_int(w, (int64_t)(-(int64_t)(~m) - 1));
        return bpw_uint(w, m);
    case BP_REAL: case BP_DATE:
        bp_real(d, o, &x);
        return bpw_real(w, x);
    case BP_DATA:
        bp_data(d, o, &p, &n);
        return bpw_data(w, p, n);
    case BP_STRING:
        return bpw_str(w, copy_str(w, d, o));
    case BP_ARRAY:
        r = bpw_array(w);
        n = bp_count(d, o);
        for (i = 0; i < n; i++)
            bpw_add(w, r, copy_rec(w, d, bp_array_at(d, o, i), depth + 1));
        return r;
    case BP_DICT:
        r = bpw_dict(w);
        n = bp_count(d, o);
        for (i = 0; i < n; i++) {
            const char *k = copy_str(w, d, bp_dict_key(d, o, i));
            bpw_put(w, r, k, copy_rec(w, d, bp_dict_val(d, o, i), depth + 1));
        }
        return r;
    default:
        break;
    }
    w->overflow = 1;
    return BP_NIL;
}

uint32_t bpw_copy(bp_writer *w, const bp_doc *d, bp_obj o) { return copy_rec(w, d, o, 0); }

/* ---- serializer ---- */
typedef struct {
    bp_writer *w;
    uint8_t *out;
    size_t cap, pos;
    uint64_t nobj;
    unsigned ref_size, off_size;
    int err;
} ser;

static unsigned count_to_size(uint64_t c)
{
    if (c < (1u << 8))
        return 1;
    if (c < (1u << 16))
        return 2;
    if (c < (1ull << 32))
        return 4;
    return 8;
}

static void put(ser *s, const void *p, size_t n)
{
    if (s->err)
        return;
    if (n > s->cap - s->pos) {
        s->err = BP_E_SPACE;
        return;
    }
    memcpy(s->out + s->pos, p, n);
    s->pos += n;
}

static void put_be(ser *s, uint64_t v, unsigned n)
{
    uint8_t b[8];
    unsigned i;
    for (i = 0; i < n; i++)
        b[n - 1 - i] = (uint8_t)(v >> (8 * i));
    put(s, b, n);
}

static void put_size(ser *s, uint8_t token, uint64_t n)
{
    uint8_t b = (uint8_t)(token | (n < 15 ? n : 15));
    put(s, &b, 1);
    if (n < 15)
        return;
    if (n < (1u << 8)) { b = 0x10; put(s, &b, 1); put_be(s, n, 1); }
    else if (n < (1u << 16)) { b = 0x11; put(s, &b, 1); put_be(s, n, 2); }
    else if (n < (1ull << 32)) { b = 0x12; put(s, &b, 1); put_be(s, n, 4); }
    else { b = 0x13; put(s, &b, 1); put_be(s, n, 8); }
}

/* next code point of a NUL-terminated UTF-8 string; invalid sequences give U+FFFD and advance one byte */
static uint32_t utf8_next(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    uint32_t c = p[0], min;
    unsigned n, i;
    if (c < 0x80) { *pp = p + 1; return c; }
    if ((c & 0xe0) == 0xc0) { n = 1; c &= 0x1f; min = 0x80; }
    else if ((c & 0xf0) == 0xe0) { n = 2; c &= 0x0f; min = 0x800; }
    else if ((c & 0xf8) == 0xf0) { n = 3; c &= 0x07; min = 0x10000; }
    else { *pp = p + 1; return 0xfffd; }
    for (i = 1; i <= n; i++) {
        if ((p[i] & 0xc0) != 0x80) { *pp = p + 1; return 0xfffd; }
        c = c << 6 | (p[i] & 0x3f);
    }
    *pp = p + n + 1;
    if (c < min || c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
        return 0xfffd;
    return c;
}

static void put_string(ser *s, const char *str)
{
    const unsigned char *p = (const unsigned char *)str;
    size_t n = strlen(str), i, units = 0;
    int ascii = 1;
    for (i = 0; i < n; i++)
        if (p[i] >= 0x80)
            ascii = 0;
    if (ascii) {
        put_size(s, 0x50, n);
        put(s, str, n);
        return;
    }
    while (*p) {
        uint32_t c = utf8_next(&p);
        units += c >= 0x10000 ? 2 : 1;
    }
    put_size(s, 0x60, units);
    p = (const unsigned char *)str;
    while (*p) {
        uint32_t c = utf8_next(&p);
        if (c >= 0x10000) {
            c -= 0x10000;
            put_be(s, 0xd800 | (c >> 10), 2);
            put_be(s, 0xdc00 | (c & 0x3ff), 2);
        } else {
            put_be(s, c, 2);
        }
    }
}

static void number(ser *s, uint32_t i, unsigned depth)
{
    bpw_node *n = &s->w->n[i];
    uint32_t c;
    if (depth > W_MAX_DEPTH) {
        s->err = BP_E_LIMIT;
        return;
    }
    n->num = (uint32_t)s->nobj++;
    if (n->type == BP_DICT)
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            s->w->n[c].knum = (uint32_t)s->nobj++;
    for (c = n->first; c != BP_NIL && !s->err; c = s->w->n[c].next)
        number(s, c, depth + 1);
}

static void write_obj(ser *s, uint32_t i)
{
    bpw_node *n = &s->w->n[i];
    uint32_t c;
    uint8_t b;
    if (s->err)
        return;
    n->off = (uint32_t)s->pos;
    switch (n->type) {
    case BP_BOOL:
        b = n->v.u ? 0x09 : 0x08;
        put(s, &b, 1);
        break;
    case BP_INT:
        if (n->neg) { b = 0x13; put(s, &b, 1); put_be(s, n->v.u, 8); }
        else if (n->v.u < (1u << 8)) { b = 0x10; put(s, &b, 1); put_be(s, n->v.u, 1); }
        else if (n->v.u < (1u << 16)) { b = 0x11; put(s, &b, 1); put_be(s, n->v.u, 2); }
        else if (n->v.u < (1ull << 32)) { b = 0x12; put(s, &b, 1); put_be(s, n->v.u, 4); }
        else if (n->v.u < (1ull << 63)) { b = 0x13; put(s, &b, 1); put_be(s, n->v.u, 8); }
        else { b = 0x14; put(s, &b, 1); put_be(s, 0, 8); put_be(s, n->v.u, 8); }
        break;
    case BP_REAL: {
        uint64_t u;
        memcpy(&u, &n->v.r, 8);
        b = 0x23;
        put(s, &b, 1);
        put_be(s, u, 8);
        break;
    }
    case BP_DATA:
        put_size(s, 0x40, n->n);
        put(s, n->p, n->n);
        break;
    case BP_STRING:
        put_string(s, (const char *)n->p);
        break;
    case BP_ARRAY:
        put_size(s, 0xa0, n->n);
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            put_be(s, s->w->n[c].num, s->ref_size);
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            write_obj(s, c);
        break;
    case BP_DICT:
        put_size(s, 0xd0, n->n);
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            put_be(s, s->w->n[c].knum, s->ref_size);
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            put_be(s, s->w->n[c].num, s->ref_size);
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next) {
            s->w->n[c].koff = (uint32_t)s->pos;
            put_string(s, s->w->n[c].key);
        }
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            write_obj(s, c);
        break;
    default:
        s->err = BP_E_LIMIT;
    }
}

static void write_table(ser *s, uint32_t i)
{
    bpw_node *n = &s->w->n[i];
    uint32_t c;
    put_be(s, n->off, s->off_size);
    if (n->type == BP_DICT)
        for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
            put_be(s, s->w->n[c].koff, s->off_size);
    for (c = n->first; c != BP_NIL; c = s->w->n[c].next)
        write_table(s, c);
}

long bpw_serialize(bp_writer *w, uint32_t root, uint8_t *out, size_t cap)
{
    ser s;
    uint64_t table;
    uint8_t trailer[32];
    if (w->overflow || root == BP_NIL || root >= w->used || cap > 0xffffffffu)
        return BP_E_LIMIT;
    memset(&s, 0, sizeof s);
    s.w = w;
    s.out = out;
    s.cap = cap;
    number(&s, root, 0);
    if (s.err)
        return s.err;
    s.ref_size = count_to_size(s.nobj);
    put(&s, "bplist00", 8);
    write_obj(&s, root);
    if (s.err)
        return s.err;
    table = s.pos;
    s.off_size = count_to_size(table);
    write_table(&s, root);
    memset(trailer, 0, sizeof trailer);
    trailer[6] = (uint8_t)s.off_size;
    trailer[7] = (uint8_t)s.ref_size;
    {
        unsigned k;
        for (k = 0; k < 8; k++) {
            trailer[8 + 7 - k] = (uint8_t)(s.nobj >> (8 * k));
            trailer[24 + 7 - k] = (uint8_t)(table >> (8 * k));
        }
    }
    put(&s, trailer, sizeof trailer);
    return s.err ? s.err : (long)s.pos;
}

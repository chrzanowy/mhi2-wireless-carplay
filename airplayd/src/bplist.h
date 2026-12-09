/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Binary property lists (bplist00): a zero-copy reader with limits and a small writer into fixed buffers. No malloc.
 *
 * Reader: bp_open checks the header, the trailer, the offset table and then walks the whole object graph once from the root
 * (depth limit, visit budget, every reference and length inside the buffer, dictionary keys are strings). After a successful
 * bp_open every accessor is bounds safe; objects are addressed by their index (bp_obj). Integers: 1, 2, 4 bytes unsigned,
 * 8 bytes signed, 16 bytes (the phone sends a streamConnectionID above 2^63 that way; the upper 8 bytes must be 0 or, for a
 * negative value, all 0xff).
 *
 * Writer: the caller builds a tree of nodes in a node array it owns (bpw_*), then bpw_serialize writes it. Rules that matter for
 * CarPlay receivers: the root is object 0 and is written first (offset 8), objects are numbered depth first in the order
 * plistlib uses (dictionary: itself, its keys, then each value with its subtree), negative integers are always 8 bytes,
 * integers >= 2^63 are 16 bytes, strings are ASCII when they can be and UTF-16BE otherwise. Nothing is shared between objects
 * (no uniquing), so for trees without repeated scalars the output equals plistlib's byte for byte. */
#ifndef AP_BPLIST_H
#define AP_BPLIST_H
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BP_NONE = 0, BP_NULL, BP_BOOL, BP_INT, BP_REAL, BP_DATE, BP_DATA, BP_STRING, BP_UID, BP_ARRAY, BP_DICT
} bp_type;

enum { BP_OK = 0, BP_E_HEADER = -1, BP_E_TRAILER = -2, BP_E_OFFSET = -3, BP_E_OBJECT = -4, BP_E_DEPTH = -5, BP_E_BUDGET = -6,
       BP_E_TYPE = -7, BP_E_RANGE = -8, BP_E_SPACE = -9, BP_E_LIMIT = -10 };

typedef uint32_t bp_obj;
#define BP_NIL 0xffffffffu

typedef struct {
    unsigned max_depth;      /* containers inside containers; default 32 */
    unsigned long max_visits; /* objects visited by the check walk (shared references count each time); default 65536 */
    unsigned long max_objects; /* default 65536 */
} bp_limits;

typedef struct {
    const uint8_t *buf;
    size_t len;
    unsigned off_size, ref_size;
    uint64_t nobj, top, table;
} bp_doc;

int bp_open(bp_doc *d, const uint8_t *buf, size_t len, const bp_limits *lim); /* lim NULL = defaults */
const char *bp_strerror(int e);
bp_obj bp_root(const bp_doc *d);
bp_type bp_type_of(const bp_doc *d, bp_obj o);
size_t bp_count(const bp_doc *d, bp_obj o);                 /* array / dict entries, string characters, data bytes */
bp_obj bp_array_at(const bp_doc *d, bp_obj o, size_t i);
bp_obj bp_dict_key(const bp_doc *d, bp_obj o, size_t i);
bp_obj bp_dict_val(const bp_doc *d, bp_obj o, size_t i);
bp_obj bp_dict_get(const bp_doc *d, bp_obj o, const char *key); /* BP_NIL when absent or o is not a dict */
int bp_bool(const bp_doc *d, bp_obj o, int *v);
/* Integer: *neg = 1 when the value is negative; then *mag is the two's complement value as uint64 (cast to int64_t). */
int bp_int_raw(const bp_doc *d, bp_obj o, uint64_t *mag, int *neg);
int bp_uint(const bp_doc *d, bp_obj o, uint64_t *v);       /* BP_E_RANGE for negative values */
int bp_int(const bp_doc *d, bp_obj o, int64_t *v);         /* BP_E_RANGE above INT64_MAX */
int bp_real(const bp_doc *d, bp_obj o, double *v);         /* real or date; integers are converted */
int bp_data(const bp_doc *d, bp_obj o, const uint8_t **p, size_t *n);
/* String as UTF-8 with a terminating NUL (UTF-16 is converted; bad surrogates become U+FFFD). Returns the length, or
   BP_E_SPACE when it does not fit (out then holds a truncated, still terminated prefix), or BP_E_TYPE. */
int bp_string(const bp_doc *d, bp_obj o, char *out, size_t cap);
int bp_str_eq(const bp_doc *d, bp_obj o, const char *s);  /* 1 when o is a string equal to s (UTF-8) */

/* Lenient getters for request dictionaries (absent or wrong type = return -1, *v untouched):
   unsigned: integer >= 0, a real without fraction, or a decimal string; truthy: bool, number != 0, non-empty string. */
int bp_get_uint(const bp_doc *d, bp_obj dict, const char *key, uint64_t *v);
/* a 64-bit identifier: an integer's raw 64 bits (an 8-byte integer with the top bit set, i.e. "negative" in the plist, is taken as
   the same unsigned value; *was_neg tells how it was written), otherwise as bp_get_uint. 0 = ok */
int bp_get_u64_bits(const bp_doc *d, bp_obj dict, const char *key, uint64_t *v, int *was_neg);
int bp_get_str(const bp_doc *d, bp_obj dict, const char *key, char *out, size_t cap);
int bp_get_truthy(const bp_doc *d, bp_obj dict, const char *key);   /* 0 / 1, absent = 0 */

/* ---- writer ---- */
typedef struct {
    uint8_t type, neg;
    uint32_t first, last, next; /* children (array elements / dict values), siblings */
    const char *key;            /* dict entries: the key of this child */
    union { uint64_t u; double r; } v;
    const void *p;              /* string (UTF-8, NUL terminated) or data */
    uint32_t n;                 /* data length / child count */
    uint32_t num, knum;         /* serializer: object numbers of the node and of its key */
    uint32_t off, koff;         /* serializer: their offsets */
} bpw_node;

typedef struct {
    bpw_node *n;
    uint32_t cap, used;
    char *arena;
    size_t acap, aused;
    int overflow;
} bp_writer;

void bpw_init(bp_writer *w, bpw_node *nodes, uint32_t ncap, char *arena, size_t acap);
/* Constructors return the node index or BP_NIL (and set w->overflow). Strings and data are referenced, not copied: they must stay
   valid until bpw_serialize; bpw_strdup / bpw_printf copy into the writer's arena. */
uint32_t bpw_dict(bp_writer *w);
uint32_t bpw_array(bp_writer *w);
uint32_t bpw_bool(bp_writer *w, int v);
uint32_t bpw_uint(bp_writer *w, uint64_t v);
uint32_t bpw_int(bp_writer *w, int64_t v);
uint32_t bpw_real(bp_writer *w, double v);
uint32_t bpw_str(bp_writer *w, const char *utf8);
uint32_t bpw_data(bp_writer *w, const void *p, size_t n);
const char *bpw_strdup(bp_writer *w, const char *s);
const char *bpw_printf(bp_writer *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void bpw_add(bp_writer *w, uint32_t array, uint32_t child);
void bpw_put(bp_writer *w, uint32_t dict, const char *key, uint32_t child);
void bpw_put_uint(bp_writer *w, uint32_t dict, const char *key, uint64_t v);
void bpw_put_int(bp_writer *w, uint32_t dict, const char *key, int64_t v);
void bpw_put_bool(bp_writer *w, uint32_t dict, const char *key, int v);
void bpw_put_str(bp_writer *w, uint32_t dict, const char *key, const char *s);
void bpw_put_data(bp_writer *w, uint32_t dict, const char *key, const void *p, size_t n);
void bpw_put_real(bp_writer *w, uint32_t dict, const char *key, double v);
/* Copy object o of a parsed document (with its subtree) into the writer: strings and data keep pointing into d's buffer. */
uint32_t bpw_copy(bp_writer *w, const bp_doc *d, bp_obj o);
/* Returns the length written, or BP_E_SPACE / BP_E_LIMIT (node or arena overflow, depth > 32). */
long bpw_serialize(bp_writer *w, uint32_t root, uint8_t *out, size_t cap);

#endif

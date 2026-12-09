/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ap_ident.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "appfiles.h"
#include "pcrypto.h"
#include "wlcp_log.h"

static void seterr(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void seterr(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;
    if (!err || !n)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

/* 1 read, 0 missing, -1 error */
static int read_small(const char *path, char *buf, size_t cap, size_t *n)
{
    ssize_t r;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    r = read(fd, buf, cap);
    close(fd);
    if (r < 0)
        return -1;
    *n = (size_t)r;
    return 1;
}

static int mkparent(const char *path)
{
    char d[256];
    char *s;
    if (strlen(path) >= sizeof d)
        return -1;
    strcpy(d, path);
    s = strrchr(d, '/');
    if (!s || s == d)
        return 0;
    *s = 0;
    if (mkdir(d, 0700) && errno != EEXIST)
        return -1;
    return 0;
}

/* the hard-link call (tests replace it to act like a file system without hard links) */
int (*ap_ident_link)(const char *, const char *) = link;

/* write tmp then rename (replace) or link (create only; -2 when the file appeared meanwhile) */
static int write_atomic(const char *path, const char *data, size_t n, mode_t mode, int create_only)
{
    char tmp[300];
    int fd, rc = 0;
    if (mkparent(path))
        return -1;
    snprintf(tmp, sizeof tmp, "%s.tmp%ld", path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return -1;
    if (write(fd, data, n) != (ssize_t)n || fsync(fd)) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (create_only) {
        if (ap_ident_link(tmp, path)) {
            if (errno == EEXIST)
                rc = -2;
            else if (access(path, F_OK) == 0) /* appeared meanwhile */
                rc = -2;
            else if (rename(tmp, path)) /* no hard links (the unit's flash file system, /mnt/persist): rename; the reader re-reads */
                rc = -1;
            else
                return 0;
        }
        unlink(tmp);
    } else if (rename(tmp, path)) {
        unlink(tmp);
        rc = -1;
    }
    return rc;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int unhex(const char *s, size_t n, uint8_t *out)
{
    size_t i;
    for (i = 0; i < n; i++) {
        int a = hexval((unsigned char)s[2 * i]), b = hexval((unsigned char)s[2 * i + 1]);
        if (a < 0 || b < 0)
            return -1;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return 0;
}

static void tohex(const uint8_t *p, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = hx[p[i] >> 4];
        out[2 * i + 1] = hx[p[i] & 15];
    }
    out[2 * n] = 0;
}

static void trim_nl(char *b, size_t *n)
{
    while (*n && (b[*n - 1] == '\n' || b[*n - 1] == '\r'))
        b[--*n] = 0;
}

static int uuid_ok(const char *u)
{
    size_t i;
    if (strlen(u) != 36)
        return 0;
    for (i = 0; i < 36; i++) {
        int dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? u[i] != '-' : hexval((unsigned char)u[i]) < 0)
            return 0;
    }
    return 1;
}

static int load_pi(ap_ident *a, const char *path, char *err, size_t errlen)
{
    char buf[64];
    size_t n = 0;
    int attempt, rc;
    for (attempt = 0; attempt < 2; attempt++) {
        rc = read_small(path, buf, sizeof buf - 1, &n);
        if (rc < 0) {
            seterr(err, errlen, "cannot read %s", path);
            return -1;
        }
        if (rc > 0) {
            buf[n] = 0;
            trim_nl(buf, &n);
            if (!uuid_ok(buf)) {
                seterr(err, errlen, "%s does not hold a UUID", path);
                return -1;
            }
            memcpy(a->pi, buf, 37);
            return 0;
        }
        {
            uint8_t r[16];
            char line[40];
            random_fill(r, sizeof r);
            r[6] = (uint8_t)((r[6] & 0x0f) | 0x40);
            r[8] = (uint8_t)((r[8] & 0x3f) | 0x80);
            snprintf(line, sizeof line, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", r[0], r[1],
                     r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
            rc = write_atomic(path, line, strlen(line), 0644, 1);
            if (rc == -1) {
                seterr(err, errlen, "cannot create %s", path);
                return -1;
            }
            /* created, or created by wlcp-bonjour meanwhile: read it back either way */
        }
    }
    seterr(err, errlen, "%s: cannot settle", path);
    return -1;
}

static int load_seed(ap_ident *a, const char *ltsk, const char *pk_file, char *err, size_t errlen)
{
    char buf[80], hex[68];
    uint8_t seed[32];
    size_t n = 0;
    int rc = read_small(ltsk, buf, sizeof buf - 1, &n);
    if (rc < 0) {
        seterr(err, errlen, "cannot read %s", ltsk);
        return -1;
    }
    if (rc > 0) {
        buf[n] = 0;
        trim_nl(buf, &n);
        if (n != 64 || unhex(buf, 32, seed)) {
            seterr(err, errlen, "%s: 64 hex characters expected", ltsk);
            return -1;
        }
    } else {
        random_fill(seed, sizeof seed);
        tohex(seed, 32, hex);
        strcat(hex, "\n");
        if (write_atomic(ltsk, hex, 65, 0600, 0)) {
            seterr(err, errlen, "cannot write %s", ltsk);
            return -1;
        }
    }
    pair_identity_set(&a->id, a->pi, seed);
    memset(seed, 0, sizeof seed);
    memset(buf, 0, sizeof buf);
    memset(hex, 0, sizeof hex);
    /* the public key file is derived: rewritten when it differs */
    tohex(a->id.ltpk, 32, hex);
    strcat(hex, "\n");
    n = 0;
    rc = read_small(pk_file, buf, sizeof buf - 1, &n);
    if (rc <= 0 || n != 65 || memcmp(buf, hex, 65)) {
        if (write_atomic(pk_file, hex, 65, 0644, 0)) {
            seterr(err, errlen, "cannot write %s", pk_file);
            return -1;
        }
    }
    return 0;
}

static void load_peers(ap_ident *a)
{
    FILE *f = fopen(a->peers_file, "r");
    char line[2 * PAIR_ID_MAX + 2 + 64 + 8];
    a->npeers = 0;
    if (!f)
        return;
    while (fgets(line, sizeof line, f) && a->npeers < AP_PEERS_MAX) {
        char *sp = strchr(line, ' ');
        size_t il, pl;
        if (!sp)
            continue;
        il = (size_t)(sp - line);
        pl = strcspn(sp + 1, "\r\n");
        if (il == 0 || il % 2 || il / 2 > PAIR_ID_MAX || pl != 64)
            continue;
        if (unhex(line, il / 2, a->peer[a->npeers].id) || unhex(sp + 1, 32, a->peer[a->npeers].pk))
            continue;
        a->peer[a->npeers].idlen = il / 2;
        a->npeers++;
    }
    fclose(f);
}

static int save_peers(ap_ident *a)
{
    char buf[AP_PEERS_MAX * (2 * PAIR_ID_MAX + 2 + 64 + 2)];
    size_t o = 0;
    unsigned i;
    for (i = 0; i < a->npeers; i++) {
        tohex(a->peer[i].id, a->peer[i].idlen, buf + o);
        o += 2 * a->peer[i].idlen;
        buf[o++] = ' ';
        tohex(a->peer[i].pk, 32, buf + o);
        o += 64;
        buf[o++] = '\n';
    }
    if (write_atomic(a->peers_file, buf, o, 0600, 0)) {
        a->save_errors++;
        return -1;
    }
    a->saved++;
    return 0;
}

static int find_peer(void *ctx, const uint8_t *id, size_t idlen, uint8_t pk[32])
{
    ap_ident *a = ctx;
    unsigned i;
    for (i = 0; i < a->npeers; i++)
        if (a->peer[i].idlen == idlen && !memcmp(a->peer[i].id, id, idlen)) {
            memcpy(pk, a->peer[i].pk, 32);
            return 0;
        }
    a->find_misses++;
    return -1;
}

void ap_ident_hex(const uint8_t *id, size_t n, char *out) { tohex(id, n, out); }

int ap_ident_forget(ap_ident *a, const char *peer_hex)
{
    char hx[2 * PAIR_ID_MAX + 1];
    unsigned i;
    for (i = 0; i < a->npeers; i++) {
        tohex(a->peer[i].id, a->peer[i].idlen, hx);
        if (strcmp(hx, peer_hex))
            continue;
        {
            ap_ident keep = *a; /* the table as it was, if the file cannot be rewritten */
            memmove(&a->peer[i], &a->peer[i + 1], (a->npeers - i - 1) * sizeof a->peer[0]);
            a->npeers--;
            memset(&a->peer[a->npeers], 0, sizeof a->peer[0]);
            if (save_peers(a)) {
                memcpy(a->peer, keep.peer, sizeof a->peer);
                a->npeers = keep.npeers;
                a->save_errors = keep.save_errors + 1;
                memset(&keep, 0, sizeof keep);
                return -1;
            }
            memset(&keep, 0, sizeof keep);
        }
        return 0;
    }
    return 1;
}

int ap_ident_forget_all(ap_ident *a, const char *phones_path)
{
    ap_ident keep = *a; /* the table as it was, if the file cannot be rewritten */
    unsigned i, n = 0;
    char hx[2 * PAIR_ID_MAX + 1];
    for (i = 0; i < keep.npeers; i++) {
        if (phones_path) {
            tohex(keep.peer[i].id, keep.peer[i].idlen, hx);
            if (appf_phones_names(phones_path, hx)) { /* the phone came back: this pairing stays */
                a->peer[n++] = keep.peer[i];
                continue;
            }
        }
    }
    memset(hx, 0, sizeof hx);
    if (n == keep.npeers) { /* nothing to remove (empty table, or everything kept) */
        memset(&keep, 0, sizeof keep);
        return 0;
    }
    for (i = n; i < keep.npeers; i++)
        memset(&a->peer[i], 0, sizeof a->peer[0]);
    a->npeers = n;
    if (save_peers(a)) {
        memcpy(a->peer, keep.peer, sizeof a->peer);
        a->npeers = keep.npeers;
        a->save_errors = keep.save_errors + 1;
        memset(&keep, 0, sizeof keep);
        return -1;
    }
    i = keep.npeers - n;
    memset(&keep, 0, sizeof keep);
    return (int)i;
}

/* read a forget file: 1 a v=1 file in buf (NUL-terminated, n bytes), 0 missing, -1 unreadable, too large or not v=1 */
static int read_forget(const char *path, char *buf, size_t cap, size_t *n)
{
    int r = read_small(path, buf, cap - 1, n);
    if (r <= 0)
        return r;
    if (*n >= cap - 1 || *n < 4 || strncmp(buf, "v=1\n", 4))
        return -1;
    buf[*n] = 0;
    return 1;
}

/* remove every peer=<hex> line of buf; with phones (not NULL) a pairing that wlcpd's phones file names again is kept (the phone
   came back). A line "all=1" (exactly) removes every pairing after the peer= entries (with phones: except those it names). Every
   other line (bt=, ...) is ignored, a CR line ending included. 0 done, -1 the peers file could not be rewritten */
static int apply_lines(ap_ident *a, char *buf, const char *phones, int *removed, int *kept)
{
    char *line, *save = NULL;
    struct { char *hex; char bt[4][32]; int nbt; } e[24];
    int ne = 0, i, j, failed = 0, all = 0;
    for (line = strtok_r(buf + 4, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strcmp(line, "all=1")) {
            all = 1;
        } else if (!strncmp(line, "peer=", 5)) {
            if (ne < 24) {
                e[ne].hex = line + 5;
                e[ne++].nbt = 0;
            }
        } else if (!strncmp(line, "bt=", 3) && ne && e[ne - 1].nbt < 4) /* the Bluetooth phones that named that pairing */
            snprintf(e[ne - 1].bt[e[ne - 1].nbt++], sizeof e[0].bt[0], "%s", line + 3);
    }
    for (i = 0; i < ne; i++) {
        int k, back = 0;
        if (phones) {
            back = appf_phones_names(phones, e[i].hex);
            for (j = 0; !back && j < e[i].nbt; j++) /* a phone back on Bluetooth has a new entry without a pairing yet */
                back = appf_phones_has_bt(phones, e[i].bt[j]);
        }
        if (back) {
            (*kept)++;
            continue;
        }
        k = ap_ident_forget(a, e[i].hex);
        if (k == 0)
            (*removed)++;
        else if (k < 0)
            failed = 1;
    }
    if (all) {
        unsigned before = a->npeers;
        int k = ap_ident_forget_all(a, phones);
        if (k < 0)
            failed = 1;
        else {
            *removed += k;
            if (phones && before > (unsigned)k)
                *kept += (int)(before - (unsigned)k);
        }
    }
    return failed ? -1 : 0;
}

/* buf (NUL-terminated v=1 text) holds a line "all=1" exactly (a CR line end allowed), as apply_lines takes it */
static int has_all_line(const char *buf)
{
    const char *p = buf;
    while (p && *p) {
        size_t l = strcspn(p, "\r\n");
        if (l == 5 && !strncmp(p, "all=1", 5))
            return 1;
        p += l;
        p += strspn(p, "\r\n");
    }
    return 0;
}

int ap_ident_apply_pending(ap_ident *a, const char *path, const char *phones)
{
    char buf[1100], work[300], hold[300];
    const char *slash = strrchr(path, '/');
    size_t n = 0;
    int r, removed = 0, kept = 0, held;
    struct stat hst;
    if (snprintf(work, sizeof work, "%s.work", path) >= (int)sizeof work ||
        snprintf(hold, sizeof hold, "%.*sBT_DELETE_WATCH_OFF", slash ? (int)(slash - path + 1) : 0, path) >= (int)sizeof hold) {
        wlcp_log(WL_WARN, "%s", "forget.pending: path too long");
        return -1;
    }
    /* the GEM switch BT_DELETE_WATCH_OFF next to forget.pending holds a forget all (all=1) of wlcpd's immediate path: such a file
       is left where it is, nothing of it is applied, until a start without the switch (review N2) */
    held = stat(hold, &hst) == 0;
    /* a leftover claim of a start that stopped half way: applied again, but a pairing wlcpd mapped to a phone since is kept */
    r = read_forget(work, buf, sizeof buf, &n);
    if (r < 0) {
        wlcp_log(WL_WARN, "%s", "forget.pending.work: unreadable or not a v=1 file: kept, nothing removed");
        return -1;
    }
    if (r == 1 && held && has_all_line(buf)) {
        wlcp_log(WL_INFO, "%s", "forget.pending.work: removing every CarPlay pairing (all=1) is held, BT_DELETE_WATCH_OFF is set: kept, "
                                "nothing applied");
        return 0;
    }
    if (r == 1) {
        if (apply_lines(a, buf, phones, &removed, &kept)) {
            wlcp_log(WL_WARN, "forget.pending.work: the peers file could not be rewritten: kept for the next start (%d removed)", removed);
            return -1;
        }
        if (unlink(work) && errno != ENOENT)
            wlcp_log(WL_WARN, "forget.pending.work: applied but not deleted (errno %d)", errno);
        wlcp_log(WL_INFO, "forget.pending.work: leftover of an earlier start: %d pairing(s) removed, %d kept (the phone came back), %u stored",
                 removed, kept, a->npeers);
    }
    r = read_forget(path, buf, sizeof buf, &n);
    if (r == 0)
        return removed;
    if (r < 0) {
        wlcp_log(WL_WARN, "%s", "forget.pending: unreadable or not a v=1 file: kept, nothing removed");
        return -1;
    }
    if (held && has_all_line(buf)) {
        wlcp_log(WL_INFO, "%s", "forget.pending: removing every CarPlay pairing (all=1) is held, BT_DELETE_WATCH_OFF is set: kept, "
                                "nothing applied");
        return removed;
    }
    /* claim the file: whatever wlcpd writes from now on is a new file */
    if (rename(path, work)) {
        wlcp_log(WL_WARN, "forget.pending: not claimed (errno %d): nothing applied", errno);
        return -1;
    }
    /* wlcpd wrote it just now: no re-validation */
    if (apply_lines(a, buf, NULL, &removed, &kept)) {
        wlcp_log(WL_WARN, "forget.pending: the peers file could not be rewritten: kept as .work for the next start (%d removed)", removed);
        return -1;
    }
    if (unlink(work) && errno != ENOENT)
        wlcp_log(WL_WARN, "forget.pending: applied but not deleted (errno %d)", errno);
    wlcp_log(WL_INFO, "forget.pending: %d pairing(s) removed, %u stored", removed, a->npeers);
    return removed;
}

/* a stored phone is never replaced and never pushed out (reviews A-W4, B-W3): the same identifier with the same key is a
   repeated pairing (nothing written); the same identifier with another key, or a full table, is refused. A phone that lost
   its key (reset, "forget this car") pairs again after the peers file was removed. */
static int save_peer(void *ctx, const uint8_t *id, size_t idlen, const uint8_t pk[32])
{
    ap_ident *a = ctx;
    unsigned i;
    if (idlen == 0 || idlen > PAIR_ID_MAX)
        return -1;
    for (i = 0; i < a->npeers; i++)
        if (a->peer[i].idlen == idlen && !memcmp(a->peer[i].id, id, idlen)) {
            if (!memcmp(a->peer[i].pk, pk, 32)) {
                wlcp_log(WL_INFO, "%s", "pairing: phone already stored with this key, peers file unchanged");
                return 0;
            }
            wlcp_log(WL_WARN, "%s", "pairing refused: a stored phone identifier came with another key (the stored key is kept; "
                     "remove the peers file to pair that phone again)");
            return -PAIR_ERR_AUTH;
        }
    if (a->npeers >= AP_PEERS_MAX) {
        wlcp_log(WL_WARN, "pairing refused: %u phones stored, the table is full (no phone is pushed out)", a->npeers);
        return -PAIR_ERR_MAXPEERS;
    }
    i = a->npeers;
    memcpy(a->peer[i].id, id, idlen);
    a->peer[i].idlen = idlen;
    memcpy(a->peer[i].pk, pk, 32);
    a->npeers++;
    if (save_peers(a)) {
        a->npeers--;
        memset(&a->peer[i], 0, sizeof a->peer[i]);
        return -1;
    }
    return 0;
}

int ap_ident_load(ap_ident *a, const char *pi_file, const char *pk_file, const char *ltsk_file, const char *peers_file, char *err,
                  size_t errlen)
{
    memset(a, 0, sizeof *a);
    if (strlen(peers_file) >= sizeof a->peers_file) {
        seterr(err, errlen, "%s", "peers_file too long");
        return -1;
    }
    strcpy(a->peers_file, peers_file);
    if (load_pi(a, pi_file, err, errlen) || load_seed(a, ltsk_file, pk_file, err, errlen))
        return -1;
    load_peers(a);
    return 0;
}

pair_hooks ap_ident_hooks(ap_ident *a)
{
    pair_hooks h;
    memset(&h, 0, sizeof h);
    h.ctx = a;
    h.find_peer = find_peer;
    h.save_peer = save_peer;
    return h;
}

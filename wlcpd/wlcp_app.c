/* SPDX-License-Identifier: GPL-3.0-or-later
 * Daemon side of the settings app, see wlcp_app.h and hmi/APP-DESIGN.md. Pure parts first (host-tested by table), then the
 * runtime that reads and writes the files from wlcpd's main loop. */
#include "wlcp_app.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "wlcp_btphone.h"
#include "wlcp_log.h"

/* ================================================================ key=value lines */

/* the next line of buf[*off..n): key and value split at the first '='; 1 line, 0 end, -1 malformed (no '=', empty key, a key or
   value too long, any control character: lines end in LF only, as the guard reads them). Empty lines are skipped. */
static int kv_next(const char *buf, size_t n, size_t *off, char *key, size_t kcap, char *val, size_t vcap)
{
    while (*off < n) {
        size_t s = *off, e = s, eq = (size_t)-1, i;
        while (e < n && buf[e] != '\n')
            e++;
        *off = e < n ? e + 1 : e;
        if (e == s)
            continue;
        for (i = s; i < e; i++) {
            unsigned char ch = (unsigned char)buf[i];
            if (ch < 0x20 || ch == 0x7f)
                return -1;
            if (ch == '=' && eq == (size_t)-1)
                eq = i;
        }
        if (eq == (size_t)-1 || eq == s || eq - s >= kcap || e - eq - 1 >= vcap)
            return -1;
        memcpy(key, buf + s, eq - s);
        key[eq - s] = 0;
        memcpy(val, buf + eq + 1, e - eq - 1);
        val[e - eq - 1] = 0;
        return 1;
    }
    return 0;
}

/* the first physical line must be exactly v=1 (no blank line before it, no CR; the guard's parser reads it the same way) */
static int kv_v1(const char *buf, size_t n, size_t *off)
{
    *off = 0;
    if (memchr(buf, 0, n))
        return -1;
    if (n == 3 && !memcmp(buf, "v=1", 3)) {
        *off = 3;
        return 0;
    }
    if (n < 4 || memcmp(buf, "v=1\n", 4))
        return -1;
    *off = 4;
    return 0;
}

static int digits(const char *v, size_t maxlen)
{
    size_t i;
    if (!v[0] || strlen(v) > maxlen)
        return 0;
    for (i = 0; v[i]; i++)
        if (v[i] < '0' || v[i] > '9')
            return 0;
    return 1;
}

static int onoff(const char *v, int *out)
{
    if (!strcmp(v, "on"))
        *out = 1;
    else if (!strcmp(v, "off"))
        *out = 0;
    else
        return -1;
    return 0;
}

/* ================================================================ settings */

void wlcp_settings_defaults(wlcp_settings *s)
{
    s->seq = 0;
    s->wireless = 1;
    s->auto_connect = -1;
    s->phones_default = 0;
    s->hotspot_start = 1;
}

int wlcp_settings_parse(const char *buf, size_t n, wlcp_settings *s)
{
    char k[WLCP_SETTINGS_MAX + 1], v[WLCP_SETTINGS_MAX + 1]; /* any line within the size cap is read (unknown keys ignored) */
    size_t off;
    int r;
    wlcp_settings t;
    wlcp_settings_defaults(s);
    if (n > WLCP_SETTINGS_MAX || kv_v1(buf, n, &off))
        return -1;
    wlcp_settings_defaults(&t);
    while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "seq")) {
            if (!digits(v, 9))
                return -1;
            t.seq = strtoul(v, NULL, 10);
        } else if (!strcmp(k, "wireless")) {
            if (onoff(v, &t.wireless))
                return -1;
        } else if (!strcmp(k, "auto_connect")) {
            if (onoff(v, &t.auto_connect))
                return -1;
        } else if (!strcmp(k, "hotspot_start")) {
            if (onoff(v, &t.hotspot_start))
                return -1;
        } else if (!strcmp(k, "phones")) {
            if (!strcmp(v, "all"))
                t.phones_default = 0;
            else if (!strcmp(v, "default"))
                t.phones_default = 1;
            else
                return -1;
        } else if (!strcmp(k, "v")) {
            return -1; /* a second version line */
        }
        /* unknown keys: ignored */
    }
    if (r < 0)
        return -1;
    *s = t;
    return 0;
}

/* ================================================================ addresses, trusted list */

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

int wlcp_bt_norm(const char *in, char out[18])
{
    static const char hx[] = "0123456789ABCDEF";
    unsigned char b[6];
    size_t len = strlen(in), i, step;
    if (len == 12)
        step = 2;
    else if (len == 17)
        step = 3;
    else
        return -1;
    for (i = 0; i < 6; i++) {
        const char *p = in + i * step;
        int h = hexv((unsigned char)p[0]), l = hexv((unsigned char)p[1]);
        if (h < 0 || l < 0)
            return -1;
        if (step == 3 && i < 5 && p[2] != ':' && p[2] != '-')
            return -1;
        if (step == 3 && i < 5 && p[2] != in[2])
            return -1; /* one separator kind */
        b[i] = (unsigned char)(h << 4 | l);
    }
    for (i = 0; i < 6; i++) {
        out[i * 3] = hx[b[i] >> 4];
        out[i * 3 + 1] = hx[b[i] & 15];
        out[i * 3 + 2] = i < 5 ? ':' : 0;
    }
    return 0;
}

int wlcp_trusted_parse(const char *buf, size_t n, wlcp_trusted *t)
{
    char k[16], v[64];
    size_t off;
    int r, have_n = 0, have_hmi = 0, have_seq = 0;
    unsigned long have_t = 0, i;
    wlcp_trusted x;
    memset(t, 0, sizeof *t);
    if (n > WLCP_TRUSTED_FILE_MAX || kv_v1(buf, n, &off))
        return -1;
    memset(&x, 0, sizeof x);
    while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "hmi")) {
            if (!digits(v, sizeof x.hmi - 1))
                return -1;
            strcpy(x.hmi, v);
            have_hmi = 1;
        } else if (!strcmp(k, "seq")) {
            if (!digits(v, 9))
                return -1;
            x.seq = strtoul(v, NULL, 10);
            have_seq = 1;
        } else if (!strcmp(k, "complete")) {
            if (strcmp(v, "0") && strcmp(v, "1"))
                return -1;
            x.complete = v[0] == '1';
        } else if (!strcmp(k, "default")) {
            if (!strcmp(v, "-"))
                x.have_default = 0;
            else if (wlcp_bt_norm(v, x.deflt))
                return -1;
            else
                x.have_default = 1;
        } else if (!strcmp(k, "n")) {
            if (!digits(v, 3) || strtoul(v, NULL, 10) > WLCP_TRUSTED_MAX)
                return -1;
            x.n = (unsigned)strtoul(v, NULL, 10);
            have_n = 1;
        } else if (k[0] == 't' && digits(k + 1, 2)) {
            unsigned long idx = strtoul(k + 1, NULL, 10);
            if (idx >= WLCP_TRUSTED_MAX || ((have_t >> idx) & 1ul) || wlcp_bt_norm(v, x.t[idx]))
                return -1;
            have_t |= 1ul << idx;
        } else if (!strcmp(k, "v")) {
            return -1;
        }
    }
    if (r < 0 || !have_n || !have_hmi || !have_seq)
        return -1;
    for (i = 0; i < WLCP_TRUSTED_MAX; i++)
        if (((have_t >> i) & 1ul) != (i < x.n ? 1ul : 0ul))
            return -1; /* exactly t0..t(n-1) */
    *t = x;
    return 0;
}

int wlcp_trusted_confirmed(const wlcp_trusted *t) { return t->complete && t->n >= 1; }

int wlcp_bt_same(const char *a, const char *b)
{
    unsigned i;
    if (!a || !b || strlen(a) != 17 || strlen(b) != 17)
        return 0;
    if (!strcmp(a, b))
        return 1;
    for (i = 0; i < 6; i++)
        if (a[i * 3] != b[(5 - i) * 3] || a[i * 3 + 1] != b[(5 - i) * 3 + 1])
            return 0;
    return 1;
}

int wlcp_trusted_has(const wlcp_trusted *t, const char *bt)
{
    unsigned i;
    for (i = 0; i < t->n; i++)
        if (wlcp_bt_same(t->t[i], bt))
            return 1;
    return 0;
}

/* ================================================================ phones */

/* a boot id: 1..WLCP_BOOT_MAX-1 lower-case hex digits */
static int boot_ok(const char *v)
{
    size_t i, l = strlen(v);
    if (!l || l >= WLCP_BOOT_MAX)
        return 0;
    for (i = 0; i < l; i++)
        if (!((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f')))
            return 0;
    return 1;
}

static int peer_ok(const char *v)
{
    size_t i, l = strlen(v);
    if (l < 2 || l > WLCP_PEER_HEX_MAX || l % 2)
        return 0;
    for (i = 0; i < l; i++)
        if (!((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f')))
            return 0;
    return 1;
}

/* a pN.name value: 1..WLCP_NAME_MAX characters of [A-Za-z0-9._~-] and whole %XX escapes */
static int name_ok(const char *v)
{
    size_t i, l = strlen(v);
    if (!l || l > WLCP_NAME_MAX)
        return 0;
    for (i = 0; i < l; i++) {
        unsigned char c = (unsigned char)v[i];
        if (c == '%') {
            if (i + 2 >= l || hexv((unsigned char)v[i + 1]) < 0 || hexv((unsigned char)v[i + 2]) < 0)
                return 0;
            i += 2;
        } else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                     c == '~' || c == '-'))
            return 0;
    }
    return 1;
}

/* the percent-encoded name of a peer-seen, cut to WLCP_NAME_MAX bytes without splitting an escape; "" when it is "-", empty or
   not percent-encoded as airplayd writes it */
static void name_cut(const char *in, char out[WLCP_NAME_MAX + 1])
{
    size_t i = 0, l = strlen(in);
    out[0] = 0;
    if (!l || !strcmp(in, "-"))
        return;
    while (i < l) {
        size_t step = in[i] == '%' ? 3 : 1;
        if (i + step > WLCP_NAME_MAX)
            break;
        i += step;
    }
    if (i > l)
        return;
    memcpy(out, in, i);
    out[i] = 0;
    if (!name_ok(out))
        out[0] = 0;
}

int wlcp_phones_parse(const char *buf, size_t n, wlcp_phones *ph)
{
    char k[24], v[WLCP_PEER_HEX_MAX + 8];
    size_t off;
    int r;
    unsigned cnt = 0, i;
    unsigned have[WLCP_PHONES_MAX];
    wlcp_phones x;
    memset(ph, 0, sizeof *ph);
    if (n > WLCP_PHONES_FILE_MAX || kv_v1(buf, n, &off))
        return -1;
    memset(&x, 0, sizeof x);
    memset(have, 0, sizeof have);
    while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "n")) {
            if (!digits(v, 2) || strtoul(v, NULL, 10) > WLCP_PHONES_MAX)
                return -1;
            cnt = (unsigned)strtoul(v, NULL, 10);
        } else if (!strcmp(k, "lhmi")) {
            if (strcmp(v, "-") && !digits(v, sizeof x.lhmi - 1))
                return -1;
            strcpy(x.lhmi, strcmp(v, "-") ? v : "");
        } else if (!strcmp(k, "lseq")) {
            if (!digits(v, 9))
                return -1;
            x.lseq = strtoul(v, NULL, 10);
        } else if (!strcmp(k, "lboot")) { /* absent in files of before 2026-11-23 */
            if (strcmp(v, "-") && !boot_ok(v))
                return -1;
            strcpy(x.lboot, strcmp(v, "-") ? v : "");
        } else if (!strcmp(k, "dhmi")) { /* absent in files of before 2026-11-30 */
            if (strcmp(v, "-") && !digits(v, sizeof x.dhmi - 1))
                return -1;
            strcpy(x.dhmi, strcmp(v, "-") ? v : "");
        } else if (!strcmp(k, "dseq")) {
            if (!digits(v, 9))
                return -1;
            x.dseq = strtoul(v, NULL, 10);
        } else if (!strcmp(k, "fall")) { /* optional (2026-11-30): a forget all still to do */
            if (strcmp(v, "0") && strcmp(v, "1"))
                return -1;
            x.fall = v[0] == '1';
        } else if (k[0] == 'p' && k[1] >= '0' && k[1] <= '9') {
            char *dot = strchr(k, '.');
            unsigned long idx;
            wlcp_phone *p;
            if (!dot)
                return -1;
            *dot = 0;
            if (!digits(k + 1, 2) || (idx = strtoul(k + 1, NULL, 10)) >= WLCP_PHONES_MAX)
                return -1;
            p = &x.p[idx];
            if (!strcmp(dot + 1, "bt")) {
                if (wlcp_bt_norm(v, p->bt))
                    return -1;
                have[idx] |= 1;
            } else if (!strcmp(dot + 1, "peer")) {
                if (strcmp(v, "-") && !peer_ok(v))
                    return -1;
                strcpy(p->peer, strcmp(v, "-") ? v : "");
                have[idx] |= 2;
            } else if (!strcmp(dot + 1, "miss")) {
                if (!digits(v, 3))
                    return -1;
                p->miss = (unsigned)strtoul(v, NULL, 10);
            } else if (!strcmp(dot + 1, "miss0")) {
                if (strcmp(v, "-") && !digits(v, sizeof p->miss0 - 1))
                    return -1;
                strcpy(p->miss0, strcmp(v, "-") ? v : "");
            } else if (!strcmp(dot + 1, "miss0boot")) { /* absent in files of before 2026-11-23: "" (set at the next miss) */
                if (strcmp(v, "-") && !boot_ok(v))
                    return -1;
                strcpy(p->miss0boot, strcmp(v, "-") ? v : "");
            } else if (!strcmp(dot + 1, "listed")) {
                if (strcmp(v, "0") && strcmp(v, "1"))
                    return -1;
                p->listed = v[0] == '1';
            } else if (!strcmp(dot + 1, "del")) { /* optional (2026-11-30) */
                if (strcmp(v, "0") && strcmp(v, "1"))
                    return -1;
                p->del = v[0] == '1';
            } else if (!strcmp(dot + 1, "name")) { /* optional (2026-11-30); a bad one is dropped, the file stays good */
                if (name_ok(v))
                    strcpy(p->name, v);
            }
        } else if (!strcmp(k, "v")) {
            return -1;
        }
    }
    if (r < 0)
        return -1;
    for (i = 0; i < WLCP_PHONES_MAX; i++)
        if ((i < cnt) != (have[i] == 3) || (i >= cnt && have[i]))
            return -1; /* every entry below n has bt and peer, none above */
    x.n = cnt;
    for (i = 0; i < cnt; i++)
        if (wlcp_phones_find(&x, x.p[i].bt) != (int)i)
            return -1; /* one entry per address */
    *ph = x;
    return 0;
}

static int phones_format(const wlcp_phones *ph, char *buf, size_t cap, int names)
{
    size_t o = 0;
    unsigned i;
    int r = snprintf(buf, cap, "v=1\nn=%u\nlhmi=%s\nlseq=%lu\nlboot=%s\n", ph->n, ph->lhmi[0] ? ph->lhmi : "-", ph->lseq,
                     ph->lboot[0] ? ph->lboot : "-");
    if (r < 0 || (size_t)r >= cap)
        return -1;
    o = (size_t)r;
    if (ph->dhmi[0]) {
        r = snprintf(buf + o, cap - o, "dhmi=%s\ndseq=%lu\n", ph->dhmi, ph->dseq);
        if (r < 0 || (size_t)r >= cap - o)
            return -1;
        o += (size_t)r;
    }
    if (ph->fall) {
        r = snprintf(buf + o, cap - o, "fall=1\n");
        if (r < 0 || (size_t)r >= cap - o)
            return -1;
        o += (size_t)r;
    }
    for (i = 0; i < ph->n; i++) {
        const wlcp_phone *p = &ph->p[i];
        r = snprintf(buf + o, cap - o, "p%u.bt=%s\np%u.peer=%s\np%u.miss=%u\np%u.miss0=%s\np%u.miss0boot=%s\np%u.listed=%d\n", i,
                     p->bt, i, p->peer[0] ? p->peer : "-", i, p->miss, i, p->miss0[0] ? p->miss0 : "-", i,
                     p->miss0boot[0] ? p->miss0boot : "-", i, p->listed);
        if (r < 0 || (size_t)r >= cap - o)
            return -1;
        o += (size_t)r;
        if (p->del) {
            r = snprintf(buf + o, cap - o, "p%u.del=1\n", i);
            if (r < 0 || (size_t)r >= cap - o)
                return -1;
            o += (size_t)r;
        }
        if (names && p->name[0]) {
            r = snprintf(buf + o, cap - o, "p%u.name=%s\n", i, p->name);
            if (r < 0 || (size_t)r >= cap - o)
                return -1;
            o += (size_t)r;
        }
    }
    return (int)o;
}

int wlcp_phones_format(const wlcp_phones *ph, char *buf, size_t cap)
{
    int r = phones_format(ph, buf, cap, 1);
    return r >= 0 ? r : phones_format(ph, buf, cap, 0);
}

int wlcp_phones_find(const wlcp_phones *ph, const char *bt)
{
    unsigned i;
    for (i = 0; i < ph->n; i++)
        if (!strcmp(ph->p[i].bt, bt))
            return (int)i;
    return -1;
}

int wlcp_default_verify(const wlcp_phones *ph, const char *deflt, const char *const *links, unsigned n_links, char out[18])
{
    unsigned i;
    out[0] = 0;
    if (!deflt || !deflt[0])
        return 0;
    for (i = 0; i < n_links; i++)
        if (links[i] && links[i][0] && wlcp_bt_same(links[i], deflt)) {
            snprintf(out, 18, "%s", links[i]);
            return 1;
        }
    for (i = 0; ph && i < ph->n; i++)
        if (wlcp_bt_same(ph->p[i].bt, deflt)) {
            snprintf(out, 18, "%s", ph->p[i].bt);
            return 1;
        }
    return 0;
}

void wlcp_phones_drop(wlcp_phones *ph, unsigned i)
{
    if (i >= ph->n)
        return;
    memmove(&ph->p[i], &ph->p[i + 1], (ph->n - i - 1) * sizeof ph->p[0]);
    ph->n--;
    memset(&ph->p[ph->n], 0, sizeof ph->p[0]);
}

int wlcp_phones_seen(wlcp_phones *ph, const char *bt, const wlcp_trusted *cur)
{
    int i = wlcp_phones_find(ph, bt), ch = 0;
    wlcp_phone *p;
    if (i < 0) {
        if (ph->n >= WLCP_PHONES_MAX) {
            unsigned k;
            for (k = 0; k < ph->n && ph->p[k].peer[0]; k++)
                ;
            if (k >= ph->n)
                return -1; /* every entry has a pairing: nobody is pushed out */
            wlcp_phones_drop(ph, k);
        }
        i = (int)ph->n++;
        memset(&ph->p[i], 0, sizeof ph->p[i]);
        strcpy(ph->p[i].bt, bt);
        ch = 1;
    }
    p = &ph->p[i];
    if (p->miss || p->miss0[0] || p->miss0boot[0]) {
        p->miss = 0;
        p->miss0[0] = 0;
        p->miss0boot[0] = 0;
        ch = 1;
    }
    if (cur && wlcp_trusted_confirmed(cur) && wlcp_trusted_has(cur, bt) && !p->listed) {
        p->listed = 1;
        ch = 1;
    }
    return ch;
}

int wlcp_phones_count_list(wlcp_phones *ph, const wlcp_trusted *t)
{
    unsigned i;
    if (!wlcp_trusted_confirmed(t) || !ph->boot[0])
        return 0;
    if (!strcmp(t->hmi, ph->lhmi) && t->seq <= ph->lseq)
        return 0; /* this list (or an older one of the same HMI start) was counted */
    for (i = 0; i < ph->n; i++) {
        wlcp_phone *p = &ph->p[i];
        if (wlcp_trusted_has(t, p->bt)) {
            p->listed = 1;
            p->miss = 0;
            p->miss0[0] = 0;
            p->miss0boot[0] = 0;
        } else if (p->listed) {
            if (!p->miss)
                strcpy(p->miss0, t->hmi);
            if (!p->miss || !p->miss0boot[0]) /* a file of before the boot rule: from this miss on */
                strcpy(p->miss0boot, ph->boot);
            if (p->miss < 999)
                p->miss++;
        }
    }
    strcpy(ph->lhmi, t->hmi);
    ph->lseq = t->seq;
    strcpy(ph->lboot, ph->boot);
    return 1;
}

int wlcp_phone_due(const wlcp_phones *ph, unsigned i)
{
    const wlcp_phone *p;
    if (i >= ph->n)
        return 0;
    p = &ph->p[i];
    if (p->del && !ph->del_hold)
        return 1; /* held (BT_DELETE_WATCH_OFF): only the slow path below can make it due */
    return p->listed && p->miss >= WLCP_FORGET_MISSES && p->miss0[0] && ph->lhmi[0] && strcmp(p->miss0, ph->lhmi) != 0 &&
           p->miss0boot[0] && ph->lboot[0] && strcmp(p->miss0boot, ph->lboot) != 0;
}

void wlcp_forget_pick(const wlcp_phones *ph, const char *const *busy, unsigned n_busy, int any_session, int cable,
                      wlcp_fg_action *a)
{
    unsigned i, j, k;
    memset(a, 0, sizeof *a);
    if (any_session || cable)
        return; /* rule 4: never while a session runs or the cable has the unit */
    for (i = 0; i < ph->n; i++) {
        const wlcp_phone *p = &ph->p[i];
        int ok = 1;
        if (!wlcp_phone_due(ph, i))
            continue;
        for (k = 0; k < n_busy; k++)
            if (busy[k] && wlcp_bt_same(busy[k], p->bt))
                ok = 0; /* rule 4: it has a Bluetooth link */
        if (!ok)
            continue;
        if (!p->peer[0]) {
            a->kind = WLCP_FG_DROP;
            a->idx = i;
            return;
        }
        /* rule 5: every entry naming this pairing is due and has no link */
        for (j = 0; j < ph->n && ok; j++) {
            if (strcmp(ph->p[j].peer, p->peer))
                continue;
            if (!wlcp_phone_due(ph, j))
                ok = 0;
            for (k = 0; k < n_busy && ok; k++)
                if (busy[k] && wlcp_bt_same(busy[k], ph->p[j].bt))
                    ok = 0;
        }
        if (ok) {
            a->kind = WLCP_FG_FORGET;
            strcpy(a->peer, p->peer);
            return;
        }
    }
}

/* ================================================================ bt-deleted */

int wlcp_deleted_parse(const char *buf, size_t n, wlcp_deleted *d)
{
    char k[16], v[64];
    size_t off;
    int r, have_n = 0, have_hmi = 0, have_seq = 0;
    unsigned long have_t = 0, i;
    wlcp_deleted x;
    memset(d, 0, sizeof *d);
    if (n > WLCP_DELETED_FILE_MAX || kv_v1(buf, n, &off))
        return -1;
    memset(&x, 0, sizeof x);
    while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "hmi")) {
            if (have_hmi || !digits(v, sizeof x.hmi - 1))
                return -1;
            strcpy(x.hmi, v);
            have_hmi = 1;
        } else if (!strcmp(k, "seq")) {
            if (have_seq || !digits(v, 9))
                return -1;
            x.seq = strtoul(v, NULL, 10);
            have_seq = 1;
        } else if (!strcmp(k, "why")) {
            if (x.why)
                return -1;
            x.why = !strcmp(v, "one") ? WLCP_DEL_ONE : !strcmp(v, "all") ? WLCP_DEL_ALL : !strcmp(v, "factory") ? WLCP_DEL_FACTORY : 0;
            if (!x.why)
                return -1;
        } else if (!strcmp(k, "n")) {
            if (have_n || !digits(v, 3) || strtoul(v, NULL, 10) > WLCP_TRUSTED_MAX || strtoul(v, NULL, 10) < 1)
                return -1;
            x.n = (unsigned)strtoul(v, NULL, 10);
            have_n = 1;
        } else if (k[0] == 't' && digits(k + 1, 2)) {
            unsigned long idx = strtoul(k + 1, NULL, 10);
            if (idx >= WLCP_TRUSTED_MAX || ((have_t >> idx) & 1ul) || wlcp_bt_norm(v, x.t[idx]))
                return -1;
            have_t |= 1ul << idx;
        } else if (!strcmp(k, "v")) {
            return -1;
        }
    }
    if (r < 0 || !have_n || !have_hmi || !have_seq || !x.why || (x.why == WLCP_DEL_ONE && x.n != 1))
        return -1;
    for (i = 0; i < WLCP_TRUSTED_MAX; i++)
        if (((have_t >> i) & 1ul) != (i < x.n ? 1ul : 0ul))
            return -1; /* exactly t0..t(n-1) */
    *d = x;
    return 0;
}

int wlcp_deleted_new_vs(const wlcp_deleted *d, const char *hmi, unsigned long seq)
{
    return strcmp(d->hmi, hmi) != 0 || d->seq > seq;
}

int wlcp_deleted_new(const wlcp_phones *ph, const wlcp_deleted *d) { return wlcp_deleted_new_vs(d, ph->dhmi, ph->dseq); }

int wlcp_hmi_older(const char *a, const char *b)
{
    size_t la, lb;
    while (*a == '0' && a[1])
        a++;
    while (*b == '0' && b[1])
        b++;
    la = strlen(a);
    lb = strlen(b);
    if (!la || !lb)
        return 0;
    return la != lb ? la < lb : strcmp(a, b) < 0;
}

unsigned wlcp_phones_mark_deleted(wlcp_phones *ph, const wlcp_deleted *d)
{
    unsigned i, k, n = 0;
    for (i = 0; i < ph->n; i++)
        for (k = 0; k < d->n; k++)
            if (wlcp_bt_same(ph->p[i].bt, d->t[k]) && !ph->p[i].del) {
                ph->p[i].del = 1;
                n++;
            }
    snprintf(ph->dhmi, sizeof ph->dhmi, "%s", d->hmi);
    ph->dseq = d->seq;
    return n;
}

/* ================================================================ peer-seen, err files */

/* key=value tokens separated by blanks or line ends (written one per line; accepted on one line too) */
static int tok_next(const char *buf, size_t n, size_t *off, char *key, size_t kcap, char *val, size_t vcap)
{
    size_t s, e, eq;
    while (*off < n && (buf[*off] == ' ' || buf[*off] == '\t' || buf[*off] == '\n' || buf[*off] == '\r'))
        (*off)++;
    if (*off >= n)
        return 0;
    s = e = *off;
    while (e < n && buf[e] != ' ' && buf[e] != '\t' && buf[e] != '\n' && buf[e] != '\r') {
        if ((unsigned char)buf[e] < 0x20 || buf[e] == 0x7f)
            return -1;
        e++;
    }
    *off = e;
    for (eq = s; eq < e && buf[eq] != '='; eq++)
        ;
    if (eq >= e || eq == s || eq - s >= kcap || e - eq - 1 >= vcap)
        return -1;
    memcpy(key, buf + s, eq - s);
    key[eq - s] = 0;
    memcpy(val, buf + eq + 1, e - eq - 1);
    val[e - eq - 1] = 0;
    return 1;
}

int wlcp_peer_seen_parse(const char *buf, size_t n, wlcp_peer_seen *p)
{
    char k[16], v[WLCP_PEER_HEX_MAX + 8];
    size_t off = 0;
    int r, ver = 0;
    memset(p, 0, sizeof *p);
    if (n > 1024 || memchr(buf, 0, n))
        return -1;
    while ((r = tok_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "v"))
            ver = !strcmp(v, "1");
        else if (!strcmp(k, "peer")) {
            if (!peer_ok(v))
                return -1;
            strcpy(p->peer, v);
        } else if (!strcmp(k, "bt")) {
            if (strcmp(v, "-") && wlcp_bt_norm(v, p->bt))
                p->bt[0] = 0;
        } else if (!strcmp(k, "name")) {
            size_t l = strlen(v) < sizeof p->name ? strlen(v) : sizeof p->name - 1; /* cut: the name is shown only */
            memcpy(p->name, v, l);
            p->name[l] = 0;
        } else if (!strcmp(k, "ts_ms")) {
            if (!digits(v, 19))
                return -1;
            p->ts_ms = strtoull(v, NULL, 10);
        }
    }
    if (r < 0 || !ver || !p->peer[0]) {
        memset(p, 0, sizeof *p);
        return -1;
    }
    return 0;
}

/* err file: v=1 code=E_X ts_ms=<ms> detail=..; 0 with code (and ts, 0 when absent), -1 malformed */
static int err_parse(const char *buf, size_t n, char code[24], unsigned long long *ts)
{
    char k[16], v[64];
    size_t off = 0;
    int r, ver = 0;
    code[0] = 0;
    *ts = 0;
    if (memchr(buf, 0, n))
        return -1;
    while ((r = tok_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "v"))
            ver = !strcmp(v, "1");
        else if (!strcmp(k, "code") && v[0] == 'E' && v[1] == '_' && strlen(v) < 24)
            strcpy(code, v);
        else if (!strcmp(k, "ts_ms") && digits(v, 19))
            *ts = strtoull(v, NULL, 10);
    }
    if (r < 0 || !ver || !code[0])
        return -1;
    return 0;
}

/* ================================================================ policy, status */

int wlcp_policy_allows(const wlcp_settings *s, const char *deflt, const char *bt)
{
    if (!s->wireless)
        return WLCP_POL_REFUSE;
    if (!s->phones_default)
        return WLCP_POL_ALLOW;
    if (!deflt || !deflt[0])
        return WLCP_POL_ALLOW_NO_DEFAULT; /* no default phone seen on our own link: locking everybody out is worse */
    if (!bt || !bt[0])
        return WLCP_POL_UNKNOWN;
    return wlcp_bt_same(bt, deflt) ? WLCP_POL_ALLOW : WLCP_POL_REFUSE;
}

void wlcp_status_state(const wlcp_status_in *in, wlcp_status_out *out)
{
    const char *err = NULL;
    if (in->wireless_off || in->rx_disabled) {
        out->state = "off";
        out->err = in->settings_bad ? "E_SETTINGS" : "-";
        return;
    }
    if (in->guard_err) {
        out->state = "off";
        out->err = in->guard_err;
        return;
    }
    if (in->rx == WLCP_RX_YIELDED)
        out->state = "cable";
    else if (in->sess == 2)
        out->state = "connected";
    else if (in->sess == 1 || in->bt_link || in->bt_recent)
        out->state = "connecting";
    else
        out->state = "waiting";
    if (in->settings_bad)
        err = "E_SETTINGS";
    else if (in->rx == WLCP_RX_IDLE)
        err = "E_NO_HOTSPOT";
    else if (in->event_err && in->sess != 2)
        err = in->event_err;
    else if (in->no_default)
        err = "E_NO_DEFAULT";
    out->err = err ? err : "-";
}

void wlcp_pct_encode(const char *in, char *out, size_t cap)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!cap)
        return;
    if (!in || !in[0]) {
        snprintf(out, cap, "-");
        return;
    }
    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '~' ||
            c == '-') {
            if (o + 1 >= cap)
                break;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap)
                break;
            out[o++] = '%';
            out[o++] = hx[c >> 4];
            out[o++] = hx[c & 15];
        }
    }
    out[o] = 0;
}

/* ================================================================ file I/O */

int wlcp_app_write_file(const char *path, const char *data, size_t n, unsigned mode, int do_fsync)
{
    char tmp[240];
    int fd, ok;
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
        return -1;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)mode);
    if (fd < 0)
        return -1;
    ok = write(fd, data, n) == (ssize_t)n;
    if (ok && do_fsync && fsync(fd) != 0)
        ok = 0;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int wlcp_app_read_file(const char *path, char *buf, size_t cap, size_t *n, int *over)
{
    ssize_t r;
    int fd;
    struct stat st;
    *n = 0;
    *over = 0;
    buf[0] = 0;
    fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    r = read(fd, buf, cap - 1);
    close(fd);
    if (r < 0)
        return -1;
    *n = (size_t)r;
    buf[r] = 0;
    *over = (size_t)r >= cap - 1 && (size_t)st.st_size >= cap;
    return 1;
}

/* (inode, size, mtime, ctime) of a file; all 0 when missing */
static void file_sig(const char *path, unsigned long long sig[4])
{
    struct stat st;
    if (stat(path, &st)) {
        sig[0] = sig[1] = sig[2] = sig[3] = 0;
        return;
    }
    sig[0] = (unsigned long long)st.st_ino;
    sig[1] = (unsigned long long)st.st_size;
    sig[2] = (unsigned long long)st.st_mtime;
    sig[3] = (unsigned long long)st.st_ctime;
}

/* CLOCK_MONOTONIC in ms, 64 bit: the time stamps of the status file (the same clock as airplayd's ts_ms) */
static unsigned long long mono64(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

/* ---- flash (app_persist_dir): every access goes through these, counted in persist_io ---- */
static int ps_read(wlcp_app *a, const char *path, char *buf, size_t cap, size_t *n, int *over)
{
    a->persist_io++;
    return wlcp_app_read_file(path, buf, cap, n, over);
}
static int ps_write(wlcp_app *a, const char *path, const char *data, size_t n)
{
    a->persist_io++;
    return wlcp_app_write_file(path, data, n, 0600, 1);
}
static int ps_unlink(wlcp_app *a, const char *path)
{
    a->persist_io++;
    return unlink(path);
}
static int ps_exists(wlcp_app *a, const char *path)
{
    struct stat st;
    a->persist_io++;
    return stat(path, &st) == 0;
}
static void ps_sig(wlcp_app *a, const char *path, unsigned long long sig[4])
{
    a->persist_io++;
    file_sig(path, sig);
}

/* a pid file names a live process (kill 0) */
static int pid_alive(const char *path)
{
    char buf[40];
    size_t n;
    int over;
    long pid;
    if (wlcp_app_read_file(path, buf, sizeof buf, &n, &over) != 1 || over)
        return 0;
    buf[strcspn(buf, "\r\n")] = 0;
    if (!digits(buf, 9) || (pid = strtol(buf, NULL, 10)) <= 0)
        return 0;
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

/* ================================================================ runtime */

static void mkpath(char *dst, size_t cap, const char *dir, const char *name)
{
    if (snprintf(dst, cap, "%s/%s", dir, name) >= (int)cap)
        dst[0] = 0;
}

/* a short tag for a pairing in the log (identifiers are never logged): FNV-1a 16 bit */
static unsigned peer_tag(const char *peer)
{
    uint32_t h = 2166136261u;
    for (; *peer; peer++)
        h = (h ^ (uint8_t)*peer) * 16777619u;
    return (unsigned)((h >> 16) ^ (h & 0xffff));
}

/* the phones entry of bt in either byte order; index or -1 */
static int phones_find_same(const wlcp_phones *ph, const char *bt)
{
    unsigned i;
    for (i = 0; i < ph->n; i++)
        if (wlcp_bt_same(ph->p[i].bt, bt))
            return (int)i;
    return -1;
}

/* boot-id (RAM, so it lives exactly one unit boot): read, or made once when missing. "" when it cannot be had: then no phone is
   ever due (the automatic forget needs misses from two boots) */
static void boot_init(wlcp_app *a)
{
    char buf[64], id[WLCP_BOOT_MAX];
    size_t n;
    int over, i;
    a->boot[0] = 0;
    for (i = 0; i < 2; i++) {
        if (wlcp_app_read_file(a->p_bootid, buf, sizeof buf, &n, &over) == 1 && !over) {
            buf[strcspn(buf, "\r\n")] = 0;
            if (boot_ok(buf)) {
                strcpy(a->boot, buf);
                return;
            }
        }
        if (i == 0) {
            struct timespec rt, mt;
            unsigned long long x;
            clock_gettime(CLOCK_REALTIME, &rt);
            clock_gettime(CLOCK_MONOTONIC, &mt);
            x = (unsigned long long)rt.tv_sec * 1000003ull ^ (unsigned long long)rt.tv_nsec ^ ((unsigned long long)getpid() << 40) ^
                (unsigned long long)mt.tv_nsec * 2654435761ull ^ (unsigned long long)mt.tv_sec << 20;
            snprintf(id, sizeof id, "%llx", x);
            snprintf(buf, sizeof buf, "%s\n", id);
            if (wlcp_app_write_file(a->p_bootid, buf, strlen(buf), 0644, 0) == 0)
                wlcp_log(WL_INFO, "%s", "boot-id made (first wlcpd start of this unit boot)");
        }
    }
    wlcp_log(WL_WARN, "%s", "boot-id could not be read or made: no CarPlay pairing is removed automatically in this boot");
}

/* forget.pending as remembered: one entry per pairing with the phones that named it */
static void pend_remember(wlcp_app *a, const char *peer, const char *const *bts, unsigned nbt)
{
    wlcp_pend_ent *e;
    unsigned i;
    for (i = 0; i < a->pend_n; i++)
        if (!strcmp(a->pend[i].peer, peer))
            break;
    if (i == a->pend_n) {
        if (a->pend_n >= WLCP_PEND_MEM) { /* the oldest is no longer watched (it stays in the file) */
            memmove(&a->pend[0], &a->pend[1], (WLCP_PEND_MEM - 1) * sizeof a->pend[0]);
            a->pend_n--;
        }
        i = a->pend_n++;
        memset(&a->pend[i], 0, sizeof a->pend[i]);
        strcpy(a->pend[i].peer, peer);
    }
    e = &a->pend[i];
    e->added_ms = mono64();
    for (; nbt && e->nbt < WLCP_PEND_BTS; nbt--, bts++) {
        unsigned k;
        for (k = 0; k < e->nbt && strcmp(e->bt[k], *bts); k++)
            ;
        if (k == e->nbt)
            strcpy(e->bt[e->nbt++], *bts);
    }
}

/* the forget.pending file(s) at start: what to watch */
static void pend_load(wlcp_app *a, const char *path)
{
    char buf[WLCP_PENDING_MAX + 2], k[16], v[WLCP_PEER_HEX_MAX + 8], peer[WLCP_PEER_HEX_MAX + 1];
    size_t n, off;
    int over;
    if (ps_read(a, path, buf, sizeof buf, &n, &over) != 1 || over || kv_v1(buf, n, &off))
        return;
    peer[0] = 0;
    while (kv_next(buf, n, &off, k, sizeof k, v, sizeof v) == 1) {
        if (!strcmp(k, "peer") && peer_ok(v)) {
            strcpy(peer, v);
            pend_remember(a, peer, NULL, 0);
        } else if (!strcmp(k, "all") && !strcmp(v, "1")) { /* a forget all waiting for airplayd: watched like a pairing */
            if (!a->pend_all) {
                a->fa_at = mono64();
                a->fa_gap = 0;
            }
            a->pend_all = 1;
        } else if (!strcmp(k, "bt") && peer[0]) {
            char bt[18];
            const char *p1 = bt;
            if (!wlcp_bt_norm(v, bt))
                pend_remember(a, peer, &p1, 1);
        }
    }
}

/* a phone (bt) or a pairing (peer, with the time of its peer-seen) is seen again: its pairing must not be removed any more */
static void pend_seen(wlcp_app *a, const char *bt, const char *peer, unsigned long long ts)
{
    unsigned i, k;
    for (i = 0; i < a->pend_n; i++) {
        wlcp_pend_ent *e = &a->pend[i];
        int hit = 0;
        if (e->gone)
            continue;
        if (peer && !strcmp(peer, e->peer) && ts > e->added_ms)
            hit = 1;
        for (k = 0; bt && k < e->nbt && !hit; k++)
            if (wlcp_bt_same(bt, e->bt[k]))
                hit = 1;
        if (hit) {
            e->gone = 1;
            a->pend_dirty = 1;
            wlcp_log(WL_INFO, "forget: CarPlay pairing #%04x is no longer removed: its phone is back (%s)", peer_tag(e->peer),
                     peer ? "its pairing was used" : "seen on Bluetooth or in the car's list");
        }
    }
}

static int pend_is_gone(const wlcp_app *a, const char *peer)
{
    unsigned i;
    for (i = 0; i < a->pend_n; i++)
        if (a->pend[i].gone && !strcmp(a->pend[i].peer, peer))
            return 1;
    return 0;
}

/* the gone pairings out of one file (with their bt= lines); no pairing left: the file goes. 0 done or nothing to do, -1 failed */
static int pend_filter(wlcp_app *a, const char *path)
{
    char buf[WLCP_PENDING_MAX + 2], out[WLCP_PENDING_MAX + 2], k[16], v[WLCP_PEER_HEX_MAX + 8];
    size_t n, off, o = 4, ls;
    int over, r, skip = 0, npeer = 0, nall = 0;
    r = ps_read(a, path, buf, sizeof buf, &n, &over);
    if (r == 0)
        return 0;
    if (r < 0 || over)
        return -1;
    if (kv_v1(buf, n, &off))
        return 0; /* damaged: airplayd keeps it and removes nothing; not ours to fix */
    memcpy(out, "v=1\n", 4);
    for (;;) {
        ls = off;
        if (kv_next(buf, n, &off, k, sizeof k, v, sizeof v) != 1)
            break;
        if (!strcmp(k, "peer")) {
            skip = pend_is_gone(a, v);
            if (!skip)
                npeer++;
        } else if (!strcmp(k, "all")) { /* the forget all: out once a phone was seen again */
            skip = a->pend_all_gone && !strcmp(v, "1");
            if (!skip)
                nall++;
        }
        if (!skip && off - ls <= sizeof out - o - 1) {
            memcpy(out + o, buf + ls, off - ls);
            o += off - ls;
            if (out[o - 1] != '\n')
                out[o++] = '\n';
        }
    }
    if (o == n && !memcmp(out, buf, n))
        return 0;
    if (!npeer && !nall)
        return ps_unlink(a, path) == 0 || errno == ENOENT ? 0 : -1;
    return ps_write(a, path, out, o);
}

static int ap_running(wlcp_app *a) { return pid_alive(a->p_appid); }

/* the files follow the gone pairings (never while a link is being set up: the caller checks) */
static void pend_flush(wlcp_app *a)
{
    unsigned i;
    int bad = 0;
    if (!a->pend_dirty)
        return;
    if (pend_filter(a, a->p_pending))
        bad = 1;
    /* a leftover forget.pending.work belongs to airplayd's start: touched only while airplayd does not run (else it is
       checked against the phones file at airplayd's next start) */
    if (!bad && ps_exists(a, a->p_pendwork)) {
        if (ap_running(a)) {
            a->pend_work_wait = 1; /* again once airplayd does not run (a RAM look per second until then; the gone pairings
                                      stay remembered) */
            a->pend_dirty = 0;
            return;
        }
        if (pend_filter(a, a->p_pendwork))
            bad = 1;
    }
    a->pend_work_wait = 0;
    if (bad) {
        if (!a->pend_warned)
            wlcp_log(WL_WARN, "forget.pending could not be rewritten (errno %d): tried again every second", errno);
        a->pend_warned = 1;
        return;
    }
    if (a->pend_warned)
        wlcp_log(WL_INFO, "%s", "forget.pending rewritten");
    a->pend_warned = 0;
    if (a->pend_all_gone)
        a->pend_all = a->pend_all_gone = 0;
    for (i = 0; i < a->pend_n;)
        if (a->pend[i].gone) {
            memmove(&a->pend[i], &a->pend[i + 1], (a->pend_n - i - 1) * sizeof a->pend[0]);
            a->pend_n--;
        } else
            i++;
    a->pend_dirty = 0;
}

/* ---- bt-deleted: replay guard and cancel (2.6, immediate path) ---- */

/* the newest HMI start seen in this boot: a bt-deleted of an older one is never handled */
static void hmi_note(wlcp_app *a, const char *hmi)
{
    if (hmi[0] && (!a->hmi_cur[0] || wlcp_hmi_older(a->hmi_cur, hmi)))
        snprintf(a->hmi_cur, sizeof a->hmi_cur, "%s", hmi);
}

/* bt-deleted.done (RAM, this unit boot): the (hmi, seq) handled last, so a restarted wlcpd never handles it again even when
   the phones file could not keep it (no phones file yet, or a write error) */
static void deldone_load(wlcp_app *a)
{
    char buf[128], k[16], v[32];
    size_t n, off;
    int over;
    a->dd_hmi[0] = 0;
    a->dd_seq = 0;
    if (wlcp_app_read_file(a->p_deldone, buf, sizeof buf, &n, &over) != 1 || over || kv_v1(buf, n, &off))
        return;
    while (kv_next(buf, n, &off, k, sizeof k, v, sizeof v) == 1) {
        if (!strcmp(k, "hmi") && digits(v, sizeof a->dd_hmi - 1))
            strcpy(a->dd_hmi, v);
        else if (!strcmp(k, "seq") && digits(v, 9))
            a->dd_seq = strtoul(v, NULL, 10);
    }
    hmi_note(a, a->dd_hmi);
}

static void deldone_flush(wlcp_app *a)
{
    char buf[80];
    int n;
    if (!a->dd_dirty)
        return;
    n = snprintf(buf, sizeof buf, "v=1\nhmi=%s\nseq=%lu\n", a->dd_hmi, a->dd_seq);
    if (n < 0 || (size_t)n >= sizeof buf || wlcp_app_write_file(a->p_deldone, buf, (size_t)n, 0644, 0)) {
        if (!a->dd_warned)
            wlcp_log(WL_WARN, "bt-deleted.done not written (errno %d): tried again every second", errno);
        a->dd_warned = 1;
        return;
    }
    a->dd_dirty = 0;
    a->dd_warned = 0;
}

/* a phone marked deleted is seen again (paired again): its CarPlay pairing stays */
static void del_cancel(wlcp_app *a, unsigned i, const char *how)
{
    char mask[18];
    a->ph.p[i].del = 0;
    a->ph.p[i].del_at = 0;
    a->ph.p[i].del_gap = 0;
    a->ph_dirty = 1;
    wlcp_btphone_mask(a->ph.p[i].bt, mask);
    wlcp_log(WL_INFO, "phones: %s is back after it was deleted in the car's Bluetooth menu (%s, paired again): its CarPlay pairing stays",
             mask, how);
}

/* a forget all (delete all / factory reset) still to do, or waiting in forget.pending */
static int fa_wanted(const wlcp_app *a) { return a->ph.fall || (a->pend_all && !a->pend_all_gone); }

/* any phone seen again after a delete all: it was paired again, the forget all is given up (the phones marked deleted still go
   one by one under rules 4-6) */
static void fa_seen(wlcp_app *a, const char *how)
{
    if (!fa_wanted(a))
        return;
    if (a->ph.fall) {
        a->ph.fall = 0;
        a->ph_dirty = 1;
    }
    if (a->pend_all && !a->pend_all_gone) {
        a->pend_all_gone = 1;
        a->pend_dirty = 1;
    }
    a->fa_gap = 0;
    wlcp_log(WL_INFO, "forget: removing every CarPlay pairing is given up: a phone was seen again (%s)", how);
}

/* Bluetooth links (links[0..nl)): a link of a phone marked deleted, or any link after a delete all, cancels, but only one that
   comes after a second without a link (a link from before the deletion may still be ending) */
static void del_links(wlcp_app *a, const char *const *links, unsigned nl)
{
    unsigned i, k;
    for (i = 0; i < a->ph.n; i++) {
        int linked = 0;
        if (!a->ph.p[i].del)
            continue;
        for (k = 0; k < nl; k++)
            if (links[k] && wlcp_bt_same(links[k], a->ph.p[i].bt))
                linked = 1;
        if (!linked)
            a->ph.p[i].del_gap = 1;
        else if (a->ph.p[i].del_gap)
            del_cancel(a, i, "a new Bluetooth link");
    }
    if (!fa_wanted(a))
        return;
    if (!nl)
        a->fa_gap = 1;
    else if (a->fa_gap)
        fa_seen(a, "a new Bluetooth link");
}

void wlcp_app_init(wlcp_app *a, const wlcp_conf *c)
{
    const char *P = c->app_persist_dir, *R = c->app_ram_dir;
    char buf[WLCP_PHONES_FILE_MAX + 1];
    size_t n;
    int over, r;
    memset(a, 0, sizeof *a);
    a->conf = c;
    a->fg_sock = -1;
    wlcp_settings_defaults(&a->set);
    a->on = R[0] != 0 && P[0] != 0;
    if (!a->on)
        return;
    mkpath(a->p_settings, sizeof a->p_settings, P, "settings");
    mkpath(a->p_phones, sizeof a->p_phones, P, "phones");
    mkpath(a->p_pending, sizeof a->p_pending, P, "forget.pending");
    mkpath(a->p_pendwork, sizeof a->p_pendwork, P, "forget.pending.work");
    mkpath(a->p_lastphone, sizeof a->p_lastphone, P, "bt-last-phone");
    mkpath(a->p_rxoff, sizeof a->p_rxoff, P, "RECEIVER_DISABLED");
    mkpath(a->p_bdwoff, sizeof a->p_bdwoff, P, "BT_DELETE_WATCH_OFF");
    mkpath(a->p_status, sizeof a->p_status, R, "status");
    mkpath(a->p_policy, sizeof a->p_policy, R, "policy");
    mkpath(a->p_trusted, sizeof a->p_trusted, R, "bt-trusted");
    mkpath(a->p_seen, sizeof a->p_seen, R, "peer-seen");
    mkpath(a->p_rxstate, sizeof a->p_rxstate, R, "receiver-state");
    mkpath(a->p_session, sizeof a->p_session, R, "hmi/session");
    mkpath(a->p_aperr, sizeof a->p_aperr, R, "airplayd.err");
    mkpath(a->p_gerr, sizeof a->p_gerr, R, "wlcp-guard.err");
    mkpath(a->p_appstate, sizeof a->p_appstate, R, "app-state");
    mkpath(a->p_appid, sizeof a->p_appid, R, "airplayd.pid");
    mkpath(a->p_bootid, sizeof a->p_bootid, R, "boot-id");
    mkpath(a->p_deleted, sizeof a->p_deleted, R, "bt-deleted");
    mkpath(a->p_deldone, sizeof a->p_deldone, R, "bt-deleted.done");
    boot_init(a);
    /* the phones file of an earlier run: it keeps the map and the last counted list; damaged = started empty (nothing is forgotten
       from a damaged file) */
    r = ps_read(a, a->p_phones, buf, sizeof buf, &n, &over);
    if (r == 1) {
        a->ph_on = 1;
        if (over || wlcp_phones_parse(buf, n, &a->ph)) {
            memset(&a->ph, 0, sizeof a->ph);
            a->ph_dirty = 1;
            wlcp_log(WL_WARN, "%s", "phones: the file is damaged: started empty (no pairing is removed on its account)");
        } else
            wlcp_log(WL_INFO, "phones: %u phone(s) known", a->ph.n);
    }
    strcpy(a->ph.boot, a->boot);
    {   /* phones marked deleted, a forget all still to do: an older peer-seen or a link already up does not cancel them */
        unsigned i;
        for (i = 0; i < a->ph.n; i++)
            if (a->ph.p[i].del)
                a->ph.p[i].del_at = mono64();
        if (a->ph.fall)
            a->fa_at = mono64();
    }
    deldone_load(a);
    /* pairings waiting for airplayd: watched, so a phone that comes back keeps its pairing */
    if (a->ph_on) {
        pend_load(a, a->p_pending);
        pend_load(a, a->p_pendwork);
    }
    /* a policy file of an earlier run must not outlive it */
    unlink(a->p_policy);
    a->persist_io = 0; /* counted from here: the loop */
}

/* app-state of the guard (RAM): wireless and RECEIVER_DISABLED as the guard sees them, and whether / how the settings file
   changed, so wlcpd does not look at the flash every second. Usable only while the guard that wrote it lives. */
static void appstate_tick(wlcp_app *a)
{
    char buf[400], k[16], v[100], sig[96];
    size_t n, off;
    int over, r, wl = -1, rxo = -1, st = -1, was = a->as_ok;
    long pid = 0;
    sig[0] = 0;
    a->as_ok = 0;
    if (wlcp_app_read_file(a->p_appstate, buf, sizeof buf, &n, &over) == 1 && !over && !kv_v1(buf, n, &off)) {
        while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
            if (!strcmp(k, "pid") && digits(v, 9))
                pid = strtol(v, NULL, 10);
            else if (!strcmp(k, "wireless"))
                wl = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1;
            else if (!strcmp(k, "receiver"))
                rxo = !strcmp(v, "on") ? 0 : !strcmp(v, "off") ? 1 : -1;
            else if (!strcmp(k, "settings"))
                st = !strcmp(v, "absent") ? 0 : !strcmp(v, "ok") ? 1 : !strcmp(v, "bad") ? 2 : -1;
            else if (!strcmp(k, "sig") && strlen(v) < sizeof sig)
                strcpy(sig, v);
        }
        if (r == 0 && pid > 0 && wl >= 0 && rxo >= 0 && st >= 0 && sig[0] && (kill((pid_t)pid, 0) == 0 || errno == EPERM)) {
            a->as_ok = 1;
            a->as_wireless = wl;
            a->as_rx_off = rxo;
            a->as_settings = st;
            strcpy(a->as_sig, sig);
        }
    }
    if (a->as_ok != was || !a->started)
        wlcp_log(a->started ? WL_INFO : WL_DEBUG, "%s",
                 a->as_ok ? "app-state of the guard is read: settings and RECEIVER_DISABLED follow it (no flash look every second)"
                          : "no app-state of a live guard: settings and RECEIVER_DISABLED are looked at every 30 s");
}

/* the settings of this read (r: 1 read, 0 no file) become the applied ones */
static void settings_apply(wlcp_app *a, int r, const char *buf, size_t n, int over)
{
    int bad;
    wlcp_settings s;
    if (r == 0) {
        bad = 0;
        wlcp_settings_defaults(&s);
    } else
        bad = over || wlcp_settings_parse(buf, n, &s) ? 1 : 0;
    if (bad)
        wlcp_settings_defaults(&s);
    if (bad != a->set_bad || memcmp(&s, &a->set, sizeof s) || !a->set_init) {
        if (bad)
            wlcp_log(WL_WARN, "settings: the file is damaged or larger than %u bytes: defaults used (E_SETTINGS)", WLCP_SETTINGS_MAX);
        else if (r == 0)
            wlcp_log(a->set_init ? WL_INFO : WL_DEBUG, "%s", "settings: no file, defaults");
        else
            wlcp_log(WL_INFO, "settings: seq %lu applied: wireless %s, phones %s, hotspot at start %s, connect automatically %s",
                     s.seq, s.wireless ? "on" : "off", s.phones_default ? "default phone only" : "all", s.hotspot_start ? "on" : "off",
                     s.auto_connect < 0 ? "not set" : s.auto_connect ? "on" : "off");
    }
    if (bad && !a->set_bad)
        a->set_bad_at = mono64();
    a->set_bad = bad;
    a->set_have = r == 1 && !bad;
    a->set = s;
    a->set_init = 1;
}

static void settings_tick(wlcp_app *a, uint32_t now)
{
    unsigned long long sig[4];
    char buf[WLCP_SETTINGS_MAX + 2];
    size_t n = 0;
    int over = 0, r;
    if (a->as_ok) {
        if (a->as_settings == 0) { /* no file: the defaults, no flash I/O */
            if (!a->set_init || a->set_have || a->set_bad || strcmp(a->set_assig, a->as_sig))
                settings_apply(a, 0, "", 0, 0);
            strcpy(a->set_assig, a->as_sig);
            return;
        }
        if (a->set_init && !strcmp(a->as_sig, a->set_assig) && (uint32_t)(now - a->set_read_at) < WLCP_SET_POLL_MS)
            return;
        r = ps_read(a, a->p_settings, buf, sizeof buf, &n, &over);
        if (r < 0)
            return; /* a read error keeps the last good settings; tried again next second */
        strcpy(a->set_assig, a->as_sig);
        a->set_read_at = now;
        settings_apply(a, r, buf, n, over);
        return;
    }
    /* no live guard: a look every 30 s (RECEIVER_DISABLED too), a read on a change or every 60 s */
    if (a->set_init && (uint32_t)(now - a->set_look_at) < WLCP_SET_POLL_MS)
        return;
    a->set_look_at = now;
    a->rx_off_seen = ps_exists(a, a->p_rxoff);
    ps_sig(a, a->p_settings, sig);
    if (a->set_init && !a->set_assig[0] && !memcmp(sig, a->set_sig, sizeof sig) &&
        (uint32_t)(now - a->set_read_at) < WLCP_SET_REREAD_MS)
        return;
    r = sig[0] || sig[1] || sig[2] || sig[3] ? ps_read(a, a->p_settings, buf, sizeof buf, &n, &over) : 0;
    if (r < 0)
        return;
    memcpy(a->set_sig, sig, sizeof sig);
    a->set_assig[0] = 0;
    a->set_read_at = now;
    settings_apply(a, r, buf, n, over);
}

static void trusted_tick(wlcp_app *a)
{
    unsigned long long sig[4];
    char buf[WLCP_TRUSTED_FILE_MAX + 2];
    size_t n;
    int over, r;
    unsigned i;
    file_sig(a->p_trusted, sig);
    if (a->started && !memcmp(sig, a->tr_sig, sizeof sig))
        return;
    r = wlcp_app_read_file(a->p_trusted, buf, sizeof buf, &n, &over);
    if (r < 0)
        return; /* a read error: the signature is not kept, read again next second (the last list stays) */
    memcpy(a->tr_sig, sig, sizeof sig);
    if (r != 1 || over || wlcp_trusted_parse(buf, n, &a->tr)) {
        if (r == 1)
            wlcp_log(WL_WARN, "%s", "bt-trusted: not a usable list (damaged or too large): the list is unknown, nothing changes");
        memset(&a->tr, 0, sizeof a->tr);
        a->tr_ok = 0;
        return;
    }
    a->tr_ok = 1;
    hmi_note(a, a->tr.hmi);
    if (!a->ph_on) {
        a->ph_on = 1;
        a->ph_dirty = 1;
        wlcp_log(WL_INFO, "%s", "phones: the car's Bluetooth list is published: the phone map is kept from now on");
    }
    if (!a->tr_logged || strcmp(a->tr.hmi, a->tr_loghmi) || a->tr.seq != a->tr_logseq) {
        wlcp_log(WL_INFO, "bt-trusted: hmi %s seq %lu, %s, %u phone(s), default phone %s", a->tr.hmi, a->tr.seq,
                 a->tr.complete ? "complete" : "partial", a->tr.n, a->tr.have_default ? "set" : "none");
        a->tr_logged = 1;
        strcpy(a->tr_loghmi, a->tr.hmi);
        a->tr_logseq = a->tr.seq;
    }
    for (i = 0; i < a->tr.n; i++) /* any list that shows a phone: it is back (a pairing waiting to go stays) */
        pend_seen(a, a->tr.t[i], NULL, 0);
    /* a phone deleted in the car's Bluetooth menu that a later list shows again was paired again: it stays. The list that was
       current when it was marked (or the first one this wlcpd reads) does not count: wl may publish the list after the event */
    if (!a->del_base_set) {
        a->del_base_set = 1;
        strcpy(a->del_base_hmi, a->tr.hmi);
        a->del_base_seq = a->tr.seq;
    } else if (strcmp(a->tr.hmi, a->del_base_hmi) || a->tr.seq != a->del_base_seq) {
        for (i = 0; i < a->ph.n; i++)
            if (a->ph.p[i].del && wlcp_trusted_has(&a->tr, a->ph.p[i].bt))
                del_cancel(a, i, "in the car's Bluetooth list again");
        if (a->tr.n)
            fa_seen(a, "a later Bluetooth list of the car shows a phone");
    }
    if (!wlcp_trusted_confirmed(&a->tr)) { /* a partial list counts no miss, but a phone it shows is not missing (rule 2) */
        for (i = 0; i < a->ph.n; i++)
            if (wlcp_trusted_has(&a->tr, a->ph.p[i].bt) && (a->ph.p[i].miss || a->ph.p[i].miss0[0] || a->ph.p[i].miss0boot[0])) {
                a->ph.p[i].miss = 0;
                a->ph.p[i].miss0[0] = 0;
                a->ph.p[i].miss0boot[0] = 0;
                a->ph_dirty = 1;
            }
    }
    if (wlcp_phones_count_list(&a->ph, &a->tr)) {
        a->ph_dirty = 1;
        for (i = 0; i < a->ph.n; i++) {
            char mask[18];
            if (!a->ph.p[i].miss)
                continue;
            wlcp_btphone_mask(a->ph.p[i].bt, mask);
            wlcp_log(WL_INFO, "phones: %s is not in the car's Bluetooth list (%u of %u confirmed lists%s)", mask, a->ph.p[i].miss,
                     WLCP_FORGET_MISSES,
                     wlcp_phone_due(&a->ph, i) ? ", over two HMI starts and two unit boots: its CarPlay pairing goes" : "");
        }
    }
}

/* the GEM switch BT_DELETE_WATCH_OFF (review N2): an emergency stop of the immediate path. Looked at (one stat on the flash) at
   most once per tick and only when it matters: a new bt-deleted to accept, or a deletion mark or a forget all waiting */
static int bdw_off(wlcp_app *a)
{
    int on;
    if (a->bdw_look == a->tick_n)
        return a->bdw_off;
    a->bdw_look = a->tick_n;
    on = ps_exists(a, a->p_bdwoff);
    if (on && !a->bdw_off)
        wlcp_log(WL_INFO, "%s", "BT_DELETE_WATCH_OFF is set: deletions in the car's Bluetooth menu are held (no bt-deleted is "
                                "accepted, no deleted phone's pairing and no forget all is removed; the marks stay); the slow path "
                                "(misses in the car's list) goes on");
    else if (!on && a->bdw_off)
        wlcp_log(WL_INFO, "%s", "BT_DELETE_WATCH_OFF is gone: deletions marked before go on");
    a->bdw_off = on;
    return on;
}

/* a bt-deleted that is not acted on: recorded as handled in RAM (bt-deleted.done), so it is never taken later in this boot */
static void del_skip(wlcp_app *a, const wlcp_deleted *d)
{
    snprintf(a->dd_hmi, sizeof a->dd_hmi, "%s", d->hmi);
    a->dd_seq = d->seq;
    a->dd_dirty = 1;
    hmi_note(a, d->hmi);
}

/* bt-deleted (wl): phones the user deleted in the car's Bluetooth menu; each listed phones entry is due at once; delete all and
   the factory reset also remove every other CarPlay pairing (forget all). The forget itself keeps 2.6 rules 4-6 (forget_tick).
   A file is handled once: its (hmi, seq) is kept in the phones file and in RAM (bt-deleted.done, this unit boot), and a file
   of an HMI start older than the newest one seen in this boot is ignored */
static void deleted_tick(wlcp_app *a)
{
    unsigned long long sig[4], now = mono64();
    char buf[WLCP_DELETED_FILE_MAX + 2], mask[18];
    size_t n;
    int over, r;
    unsigned i, k, marked;
    wlcp_deleted d;
    static const char *const why[] = {"-", "one", "all", "factory"};
    file_sig(a->p_deleted, sig);
    if (a->del_init && !memcmp(sig, a->del_sig, sizeof sig))
        return;
    r = wlcp_app_read_file(a->p_deleted, buf, sizeof buf, &n, &over);
    if (r < 0)
        return; /* read again next second */
    memcpy(a->del_sig, sig, sizeof sig);
    a->del_init = 1;
    if (r == 0)
        return;
    if (over || wlcp_deleted_parse(buf, n, &d)) {
        wlcp_log(WL_WARN, "%s", "bt-deleted: damaged or too large: ignored (nothing is removed on its account)");
        return;
    }
    if (!wlcp_deleted_new(&a->ph, &d) || !wlcp_deleted_new_vs(&d, a->dd_hmi, a->dd_seq)) {
        wlcp_log(WL_DEBUG, "bt-deleted: hmi %s seq %lu was handled already", d.hmi, d.seq);
        return;
    }
    if (wlcp_hmi_older(d.hmi, a->hmi_cur)) {
        wlcp_log(WL_INFO, "bt-deleted: hmi %s seq %lu is of an earlier HMI start (now %s): ignored", d.hmi, d.seq, a->hmi_cur);
        return;
    }
    if (d.why != WLCP_DEL_ONE) { /* review N3: delete all / factory reset only when it names at least one phone known here */
        int known = 0;
        for (i = 0; i < a->ph.n && !known; i++)
            for (k = 0; k < d.n && !known; k++)
                if (wlcp_bt_same(a->ph.p[i].bt, d.t[k]))
                    known = 1;
        if (!known) {
            wlcp_log(WL_WARN, "bt-deleted: hmi %s seq %lu (%s) names no phone known here: ignored (no CarPlay pairing is removed)",
                     d.hmi, d.seq, why[d.why]);
            del_skip(a, &d);
            return;
        }
    }
    if (bdw_off(a)) {
        wlcp_log(WL_INFO, "bt-deleted: hmi %s seq %lu (%s): ignored, BT_DELETE_WATCH_OFF is set (nothing is removed on its account)",
                 d.hmi, d.seq, why[d.why]);
        del_skip(a, &d);
        return;
    }
    marked = wlcp_phones_mark_deleted(&a->ph, &d);
    for (i = 0; i < a->ph.n; i++)
        if (a->ph.p[i].del && !a->ph.p[i].del_at) {
            a->ph.p[i].del_at = now;
            a->ph.p[i].del_gap = 0;
        }
    if (d.why != WLCP_DEL_ONE) {
        a->ph.fall = 1;
        a->fa_at = now;
        a->fa_gap = 0;
    }
    snprintf(a->dd_hmi, sizeof a->dd_hmi, "%s", d.hmi);
    a->dd_seq = d.seq;
    a->dd_dirty = 1;
    hmi_note(a, d.hmi);
    if (a->ph_on)
        a->ph_dirty = 1;
    if (a->tr_ok) {
        a->del_base_set = 1;
        strcpy(a->del_base_hmi, a->tr.hmi);
        a->del_base_seq = a->tr.seq;
    } else {
        a->del_base_set = 1;
        a->del_base_hmi[0] = 0;
        a->del_base_seq = 0;
    }
    wlcp_log(WL_INFO, "bt-deleted: hmi %s seq %lu, deleted in the car's Bluetooth menu (%s): %u phone(s), %u known here", d.hmi, d.seq,
             why[d.why], d.n, marked);
    for (i = 0; i < a->ph.n; i++)
        for (k = 0; k < d.n; k++)
            if (wlcp_bt_same(a->ph.p[i].bt, d.t[k])) {
                wlcp_btphone_mask(a->ph.p[i].bt, mask);
                wlcp_log(WL_INFO, "phones: %s was deleted in the car's Bluetooth menu: its CarPlay pairing goes %s", mask,
                         a->ph.p[i].peer[0] ? "once no link or session runs (and every phone sharing it is deleted too)"
                                            : "(no pairing: the entry is dropped)");
            }
    if (d.why != WLCP_DEL_ONE)
        wlcp_log(WL_INFO, "%s", "forget: every CarPlay pairing goes (delete all / Bluetooth factory reset), also those of phones not "
                                "known here, once no session, cable or Bluetooth link runs");
}

static void phone_seen(wlcp_app *a, const char *bt)
{
    int r;
    char mask[18];
    if (!bt || !bt[0])
        return;
    pend_seen(a, bt, NULL, 0);
    if (!a->ph_on)
        return;
    r = wlcp_phones_seen(&a->ph, bt, a->tr_ok ? &a->tr : NULL);
    if (r > 0)
        a->ph_dirty = 1;
    else if (r < 0 && !a->ph_full_warned) {
        a->ph_full_warned = 1;
        wlcp_btphone_mask(bt, mask);
        wlcp_log(WL_WARN, "phones: %u phones with a CarPlay pairing are known: %s is not added", WLCP_PHONES_MAX, mask);
    }
}

/* peer-seen: which pairing a phone uses. Mapped only to a phone known from our own Bluetooth link, and only when that phone has
   a link now (fresh bt-phone or the live link: links[0..nl)) or the same mapping comes twice (a wrong address would make the
   forget rules act on the wrong phone) */
static void seen_tick(wlcp_app *a, const char *const *links, unsigned nl)
{
    unsigned long long sig[4];
    char buf[1100], mask[18];
    size_t n;
    int over, i;
    unsigned k;
    int backed = 0;
    wlcp_peer_seen ps;
    file_sig(a->p_seen, sig);
    if (a->seen_init && !memcmp(sig, a->seen_sig, sizeof sig))
        return;
    memcpy(a->seen_sig, sig, sizeof sig);
    a->seen_init = 1;
    if (wlcp_app_read_file(a->p_seen, buf, sizeof buf, &n, &over) != 1 || over || wlcp_peer_seen_parse(buf, n, &ps))
        return;
    pend_seen(a, NULL, ps.peer, ps.ts_ms);
    for (k = 0; ps.bt[0] && k < nl; k++)
        if (links[k] && wlcp_bt_same(links[k], ps.bt))
            backed = 1;
    /* a CarPlay session after a deletion cancels it only when that phone has a Bluetooth link of its own now (review N1): a
       session proves the phone still holds its CarPlay pairing, not that it was paired again over Bluetooth; a phone without a
       Bluetooth bond may still join the hotspot over Wi-Fi alone */
    for (k = 0; ps.bt[0] && k < a->ph.n; k++)
        if (a->ph.p[k].del && ps.ts_ms > a->ph.p[k].del_at && wlcp_bt_same(a->ph.p[k].bt, ps.bt)) {
            if (backed)
                del_cancel(a, k, "its CarPlay session with a Bluetooth link");
            else {
                wlcp_btphone_mask(a->ph.p[k].bt, mask);
                wlcp_log(WL_INFO, "phones: %s deleted in the car's Bluetooth menu has a CarPlay session but no Bluetooth link: not "
                                  "taken as paired again, its CarPlay pairing still goes", mask);
            }
        }
    if (fa_wanted(a) && ps.ts_ms > a->fa_at) {
        if (backed)
            fa_seen(a, "a CarPlay session with a Bluetooth link");
        else
            wlcp_log(WL_INFO, "%s", "forget: a CarPlay session without a Bluetooth link of its phone: not taken as paired again, "
                                    "removing every CarPlay pairing stays");
    }
    if (!a->ph_on)
        return;
    i = ps.bt[0] ? phones_find_same(&a->ph, ps.bt) : -1;
    if (i < 0) {
        wlcp_log(WL_INFO, "phones: CarPlay pairing #%04x seen, its Bluetooth phone is not known: not mapped", peer_tag(ps.peer));
        return;
    }
    if (!backed) {
        if (strcmp(a->ps_cand_peer, ps.peer) || !wlcp_bt_same(a->ps_cand_bt, ps.bt) || a->ps_cand_ts == ps.ts_ms) {
            snprintf(a->ps_cand_peer, sizeof a->ps_cand_peer, "%s", ps.peer);
            snprintf(a->ps_cand_bt, sizeof a->ps_cand_bt, "%s", ps.bt);
            a->ps_cand_ts = ps.ts_ms;
            wlcp_log(WL_INFO, "phones: CarPlay pairing #%04x seen while its phone has no Bluetooth link: mapped only when seen again",
                     peer_tag(ps.peer));
            return;
        }
    }
    a->ps_cand_peer[0] = a->ps_cand_bt[0] = 0;
    a->ps_cand_ts = 0;
    phone_seen(a, a->ph.p[i].bt);
    {
        char nm[WLCP_NAME_MAX + 1];
        name_cut(ps.name, nm);
        if (nm[0] && strcmp(nm, a->ph.p[i].name)) {
            strcpy(a->ph.p[i].name, nm);
            a->ph_dirty = 1;
        }
    }
    if (strcmp(a->ph.p[i].peer, ps.peer)) {
        strcpy(a->ph.p[i].peer, ps.peer);
        a->ph_dirty = 1;
        wlcp_btphone_mask(a->ph.p[i].bt, mask);
        wlcp_log(WL_INFO, "phones: %s uses CarPlay pairing #%04x", mask, peer_tag(ps.peer));
    }
}

static void phones_flush(wlcp_app *a, uint32_t now)
{
    char buf[WLCP_PHONES_FILE_MAX];
    int n;
    if (!a->ph_on || !a->ph_dirty || (a->ph_retry_at && (int32_t)(now - a->ph_retry_at) < 0))
        return;
    n = wlcp_phones_format(&a->ph, buf, sizeof buf);
    if (n < 0 || ps_write(a, a->p_phones, buf, (size_t)n)) {
        a->ph_retry_at = now + 10000;
        if (!a->ph_warned)
            wlcp_log(WL_WARN, "phones: file not written (errno %d), tried again every 10 s", errno);
        a->ph_warned = 1;
        return;
    }
    if (a->ph_warned)
        wlcp_log(WL_INFO, "%s", "phones: file written again");
    a->ph_warned = 0;
    a->ph_dirty = 0;
    a->ph_retry_at = 0;
}

/* bt-phone: the phone of the Bluetooth link (fresh while the link lives); 1 with bt */
static int btphone_read(wlcp_app *a, uint32_t now, char bt[18])
{
    char buf[600], k[16], v[64];
    size_t n, off = 0;
    int over, r;
    unsigned long long ts = 0;
    bt[0] = 0;
    if (!a->conf->bt_phone_path[0] || wlcp_app_read_file(a->conf->bt_phone_path, buf, sizeof buf, &n, &over) != 1 || over)
        return 0;
    while ((r = tok_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "bt")) {
            if (wlcp_bt_norm(v, bt))
                bt[0] = 0;
        } else if (!strcmp(k, "ts_ms") && digits(v, 19))
            ts = strtoull(v, NULL, 10);
    }
    if (r < 0 || !bt[0] || !ts || (uint32_t)(now - (uint32_t)ts) > WLCP_BT_FRESH_MS) {
        bt[0] = 0;
        return 0;
    }
    return 1;
}

/* receiver-state: WLCP_RX_*, NONE when missing or its pid is gone */
static int rxstate_read(wlcp_app *a)
{
    char buf[300], k[16], v[64];
    size_t n, off = 0;
    int over, st = WLCP_RX_NONE;
    long pid = 0;
    if (wlcp_app_read_file(a->p_rxstate, buf, sizeof buf, &n, &over) != 1 || over)
        return WLCP_RX_NONE;
    while (kv_next(buf, n, &off, k, sizeof k, v, sizeof v) == 1) {
        if (!strcmp(k, "state"))
            st = !strcmp(v, "listening") ? WLCP_RX_LISTENING : !strcmp(v, "yielded") ? WLCP_RX_YIELDED : !strcmp(v, "idle") ? WLCP_RX_IDLE
                                                                                                                         : WLCP_RX_NONE;
        else if (!strcmp(k, "pid") && digits(v, 9))
            pid = strtol(v, NULL, 10);
    }
    if (pid <= 0 || (kill((pid_t)pid, 0) != 0 && errno != EPERM))
        return WLCP_RX_NONE;
    return st;
}

int wlcp_ap_session_read(const char *path, char *id, size_t cap)
{
    char buf[1100], k[16], v[256];
    size_t n, off = 0;
    int over, r, st = 0;
    id[0] = 0;
    r = wlcp_app_read_file(path, buf, sizeof buf, &n, &over);
    if (r == 0)
        return 0;
    if (r < 0 || over || n < 4 || strncmp(buf, "v=1\n", 4))
        return -1;
    while ((r = kv_next(buf, n, &off, k, sizeof k, v, sizeof v)) == 1) {
        if (!strcmp(k, "state"))
            st = !strcmp(v, "up") ? 2 : !strcmp(v, "offered") ? 1 : -1;
        else if (!strcmp(k, "id")) {
            if (!v[0] || strlen(v) >= cap)
                return -1;
            strcpy(id, v);
        }
    }
    if (r < 0 && (!st || !id[0])) /* a damaged line before id and state */
        return -1;
    if (!st && !id[0])
        return 0; /* hotspot=want only: no session */
    if (st <= 0 || !id[0]) {
        id[0] = 0;
        return -1;
    }
    return st;
}

/* hmi/session: 0 none, 1 offered, 2 up; name (pct-encoded) */
static int session_read(wlcp_app *a, char *name, size_t cap)
{
    char buf[1100], k[16], v[200];
    size_t n, off = 0;
    int over, st = 0;
    name[0] = 0;
    if (wlcp_app_read_file(a->p_session, buf, sizeof buf, &n, &over) != 1 || over)
        return 0;
    while (kv_next(buf, n, &off, k, sizeof k, v, sizeof v) == 1) {
        if (!strcmp(k, "state"))
            st = !strcmp(v, "up") ? 2 : !strcmp(v, "offered") ? 1 : 0;
        else if (!strcmp(k, "name"))
            wlcp_pct_encode(v, name, cap);
    }
    return st;
}

/* an err file of another daemon: its code when present; the time is the daemon's own ts_ms (the same clock) or, without one, the
   time wlcpd first saw that code */
static const char *ext_err(wlcp_app *a, int which, unsigned long long now, unsigned long long *ts)
{
    char buf[300], code[24];
    size_t n;
    int over;
    unsigned long long t;
    if (wlcp_app_read_file(which ? a->p_gerr : a->p_aperr, buf, sizeof buf, &n, &over) != 1 || over || err_parse(buf, n, code, &t)) {
        a->ext_code[which][0] = 0;
        return NULL;
    }
    if (strcmp(code, a->ext_code[which]) || (t && t != a->ext_ts[which])) {
        strcpy(a->ext_code[which], code);
        a->ext_ts[which] = t ? t : now;
    }
    *ts = a->ext_ts[which];
    return a->ext_code[which];
}

/* the one phone allowed, for airplayd: only while phones=default and the default phone is verified on our own link */
static void policy_write(wlcp_app *a)
{
    char want[24], buf[64];
    int n;
    want[0] = 0;
    if (a->set.wireless && a->set.phones_default && a->def_ok)
        strcpy(want, a->def_bt);
    if (!strcmp(want, a->pol_written) && !a->pol_bad)
        return;
    if (!want[0]) {
        if (unlink(a->p_policy) && errno != ENOENT) {
            if (!a->pol_bad)
                wlcp_log(WL_WARN, "policy file not removed (errno %d)", errno);
            a->pol_bad = 1;
            return;
        }
    } else {
        n = snprintf(buf, sizeof buf, "v=1\nallow=%s\n", want);
        if (wlcp_app_write_file(a->p_policy, buf, (size_t)n, 0644, 0)) {
            if (!a->pol_bad)
                wlcp_log(WL_WARN, "policy file not written (errno %d)", errno);
            a->pol_bad = 1;
            return;
        }
    }
    a->pol_bad = 0;
    strcpy(a->pol_written, want);
    wlcp_log(WL_INFO, "policy: %s", want[0] ? "only the default phone gets wireless CarPlay (policy file written for airplayd)"
                                             : "every phone may use wireless CarPlay (no policy file)");
}

/* bt-last-phone: 12 hex digits in the byte order the stack keeps them (either order is compared); removed when it is bt */
static void lastphone_forget(wlcp_app *a, const char *bt)
{
    char buf[40], fwd[13], rev[13];
    size_t n, i;
    int over;
    if (ps_read(a, a->p_lastphone, buf, sizeof buf, &n, &over) != 1 || n < 12)
        return;
    for (i = 0; i < 6; i++) {
        fwd[i * 2] = bt[i * 3];
        fwd[i * 2 + 1] = bt[i * 3 + 1];
        rev[i * 2] = bt[(5 - i) * 3];
        rev[i * 2 + 1] = bt[(5 - i) * 3 + 1];
    }
    fwd[12] = rev[12] = 0;
    for (i = 0; i < 12; i++)
        buf[i] = (char)(buf[i] >= 'a' && buf[i] <= 'f' ? buf[i] - 32 : buf[i]);
    if (strncmp(buf, fwd, 12) && strncmp(buf, rev, 12))
        return;
    if (ps_unlink(a, a->p_lastphone) == 0)
        wlcp_log(WL_INFO, "%s", "phones: bt-last-phone held this phone: removed (the car no longer opens its iAP2 channel)");
}

static void forget_done(wlcp_app *a, const char *peer, const char *how)
{
    unsigned i = 0, k = 0;
    char mask[18];
    while (i < a->ph.n) {
        if (!strcmp(a->ph.p[i].peer, peer) && wlcp_phone_due(&a->ph, i)) {
            wlcp_btphone_mask(a->ph.p[i].bt, mask);
            lastphone_forget(a, a->ph.p[i].bt);
            wlcp_log(WL_INFO, "phones: %s dropped (removed from the car's Bluetooth)", mask);
            wlcp_phones_drop(&a->ph, i);
            k++;
        } else
            i++;
    }
    a->ph_dirty = 1;
    a->n_forgot++;
    wlcp_log(WL_INFO, "forget: CarPlay pairing #%04x %s (%u phone entr%s dropped)", peer_tag(peer), how, k, k == 1 ? "y" : "ies");
}

/* append peer to forget.pending (v=1, then per pairing one peer= line and a bt= line per phone that named it; at most
   WLCP_PENDING_MAX bytes); 0 ok */
static int pending_add(wlcp_app *a, const char *peer)
{
    char buf[WLCP_PENDING_MAX + 2], line[WLCP_PEER_HEX_MAX + 8 + WLCP_PEND_BTS * 22];
    const char *bts[WLCP_PEND_BTS];
    size_t n = 0;
    int over, r, ln;
    unsigned i, nbt = 0;
    r = ps_read(a, a->p_pending, buf, sizeof buf, &n, &over);
    if (r < 0 || over)
        return -1;
    if (r == 0 || n < 4 || strncmp(buf, "v=1\n", 4)) {
        strcpy(buf, "v=1\n");
        n = 4;
    }
    ln = snprintf(line, sizeof line, "peer=%s\n", peer);
    if (strstr(buf, line)) {
        pend_remember(a, peer, NULL, 0);
        return 0;
    }
    for (i = 0; i < a->ph.n && nbt < WLCP_PEND_BTS; i++)
        if (!strcmp(a->ph.p[i].peer, peer) && wlcp_phone_due(&a->ph, i)) {
            bts[nbt++] = a->ph.p[i].bt;
            ln += snprintf(line + ln, sizeof line - (size_t)ln, "bt=%s\n", a->ph.p[i].bt);
        }
    if (n + (size_t)ln > WLCP_PENDING_MAX)
        return -1;
    memcpy(buf + n, line, (size_t)ln + 1);
    n += (size_t)ln;
    if (ps_write(a, a->p_pending, buf, n))
        return -1;
    pend_remember(a, peer, bts, nbt);
    return 0;
}

/* "all=1" into forget.pending (airplayd removes every pairing at its next start); 0 ok */
static int pending_add_all(wlcp_app *a)
{
    char buf[WLCP_PENDING_MAX + 2];
    size_t n = 0;
    int over, r;
    r = ps_read(a, a->p_pending, buf, sizeof buf, &n, &over);
    if (r < 0 || over)
        return -1;
    if (r == 0 || n < 4 || strncmp(buf, "v=1\n", 4)) {
        strcpy(buf, "v=1\n");
        n = 4;
    }
    buf[n] = 0;
    if (!strstr(buf, "\nall=1\n")) {
        if (n + 6 > WLCP_PENDING_MAX)
            return -1;
        memcpy(buf + n, "all=1\n", 7);
        n += 6;
        if (ps_write(a, a->p_pending, buf, n))
            return -1;
    }
    a->pend_all = 1;
    a->pend_all_gone = 0;
    return 0;
}

/* the forget all is done (airplayd removed every pairing, or it is in forget.pending): the phones marked deleted go, every other
   entry keeps its phone but no longer names a pairing */
static void fa_done(wlcp_app *a, const char *how)
{
    unsigned i = 0, k = 0, c = 0;
    char mask[18];
    while (i < a->ph.n) {
        if (a->ph.p[i].del) {
            wlcp_btphone_mask(a->ph.p[i].bt, mask);
            lastphone_forget(a, a->ph.p[i].bt);
            wlcp_log(WL_INFO, "phones: %s dropped (removed from the car's Bluetooth)", mask);
            wlcp_phones_drop(&a->ph, i);
            k++;
        } else {
            if (a->ph.p[i].peer[0])
                c++;
            a->ph.p[i].peer[0] = 0;
            i++;
        }
    }
    a->ph.fall = 0;
    a->ph_dirty = 1;
    a->n_forgot++;
    wlcp_log(WL_INFO, "forget: every CarPlay pairing %s (delete all / factory reset; %u phone entr%s dropped, %u other phone(s) without "
                      "a pairing now)", how, k, k == 1 ? "y" : "ies", c);
}

static void fg_fail(wlcp_app *a, uint32_t now, const char *what)
{
    if (!a->fg_warned)
        wlcp_log(WL_WARN, "forget: %s: tried again every 60 s", what);
    a->fg_warned = 1;
    a->fg_next_at = now + 60000;
}

/* one command datagram to airplayd's command port while airplayd runs; 0 sent (the answer is collected in later rounds) */
static int fg_send(wlcp_app *a, uint32_t now, const char *cmd)
{
    struct sockaddr_in to;
    size_t n = strlen(cmd);
    char junk[64];
    if (!a->conf->app_ctl_port || !ap_running(a)) /* the receiver runs: its pid file names a live process */
        return -1;
    if (a->fg_sock < 0) {
        a->fg_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (a->fg_sock >= 0)
            fcntl(a->fg_sock, F_SETFL, fcntl(a->fg_sock, F_GETFL, 0) | O_NONBLOCK);
    }
    if (a->fg_sock < 0)
        return -1;
    while (recv(a->fg_sock, junk, sizeof junk, 0) > 0) /* late answers of an earlier request */
        ;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((unsigned short)a->conf->app_ctl_port);
    to.sin_addr.s_addr = htonl(0x7f000001u);
    if (sendto(a->fg_sock, cmd, n, 0, (struct sockaddr *)&to, sizeof to) != (ssize_t)n)
        return -1;
    a->fg_wait = 1;
    a->fg_sent_at = now;
    return 0;
}

static void forget_tick(wlcp_app *a, uint32_t now, const char *const *busy, unsigned n_busy, int sess, int rx)
{
    wlcp_fg_action act;
    if (a->fg_wait) {
        char ans[64];
        struct sockaddr_in sa;
        socklen_t sl = sizeof sa;
        ssize_t r = recvfrom(a->fg_sock, ans, sizeof ans - 1, 0, (struct sockaddr *)&sa, &sl);
        if (r > 0 && ntohl(sa.sin_addr.s_addr) == 0x7f000001u && ntohs(sa.sin_port) == a->conf->app_ctl_port) {
            ans[r] = 0;
            ans[strcspn(ans, "\r\n")] = 0;
            a->fg_wait = 0;
            if (a->fg_all) {
                a->fg_all = 0;
                if (strcmp(ans, "ok")) {
                    wlcp_log(WL_WARN, "forget all: airplayd answered '%.40s'", ans);
                    fg_fail(a, now, "airplayd did not remove every pairing");
                    return;
                }
                fa_done(a, "removed by airplayd");
                a->fg_warned = 0;
                return;
            }
            if (!strcmp(ans, "ok"))
                forget_done(a, a->fg_peer, "removed by airplayd");
            else if (!strcmp(ans, "err not found"))
                forget_done(a, a->fg_peer, "was not stored in airplayd");
            else {
                wlcp_log(WL_WARN, "forget: airplayd answered '%.40s'", ans);
                fg_fail(a, now, "airplayd did not remove it");
                return;
            }
            a->fg_warned = 0;
            return;
        }
        if ((uint32_t)(now - a->fg_sent_at) < 3000)
            return;
        a->fg_wait = 0;
        if (a->fg_all) {
            a->fg_all = 0;
            if (pending_add_all(a) == 0) {
                a->fg_warned = 0;
                fa_done(a, "not answered by airplayd within 3 s: put in forget.pending");
            } else
                fg_fail(a, now, "no answer and forget.pending not written");
            return;
        }
        if (pending_add(a, a->fg_peer) == 0) {
            a->fg_warned = 0;
            forget_done(a, a->fg_peer, "not answered by airplayd within 3 s: put in forget.pending");
        } else
            fg_fail(a, now, "no answer and forget.pending not written");
        return;
    }
    if (a->fg_next_at && (int32_t)(now - a->fg_next_at) < 0)
        return;
    wlcp_forget_pick(&a->ph, busy, n_busy, sess != 0, rx == WLCP_RX_YIELDED, &act);
    if (act.kind == WLCP_FG_DROP) {
        char mask[18];
        wlcp_btphone_mask(a->ph.p[act.idx].bt, mask);
        lastphone_forget(a, a->ph.p[act.idx].bt);
        wlcp_log(WL_INFO, "phones: %s dropped (removed from the car's Bluetooth; it had no CarPlay pairing)", mask);
        wlcp_phones_drop(&a->ph, act.idx);
        a->ph_dirty = 1;
        a->n_dropped++;
        return;
    }
    if (act.kind == WLCP_FG_NONE && a->ph.fall && !a->ph.del_hold && !sess && rx != WLCP_RX_YIELDED && !n_busy) {
        /* delete all / factory reset: every pairing, after the single ones (rule 4: no session, no cable, no link) */
        if (fg_send(a, now, "forget all") == 0) {
            a->fg_all = 1;
            a->fg_peer[0] = 0;
            wlcp_log(WL_INFO, "%s", "forget: every CarPlay pairing asked of airplayd (delete all / factory reset)");
            return;
        }
        if (pending_add_all(a) == 0) {
            a->fg_warned = 0;
            fa_done(a, "put in forget.pending (the receiver does not run; airplayd removes them at its next start)");
        } else
            fg_fail(a, now, "forget.pending not written");
        return;
    }
    if (act.kind != WLCP_FG_FORGET)
        return;
    {
        char cmd[WLCP_PEER_HEX_MAX + 16];
        snprintf(cmd, sizeof cmd, "forget %s", act.peer);
        if (fg_send(a, now, cmd) == 0) {
            strcpy(a->fg_peer, act.peer);
            a->fg_all = 0;
            wlcp_log(WL_INFO, "forget: CarPlay pairing #%04x asked of airplayd", peer_tag(act.peer));
            return;
        }
    }
    if (pending_add(a, act.peer) == 0) {
        a->fg_warned = 0;
        forget_done(a, act.peer, "put in forget.pending (the receiver does not run; airplayd removes it at its next start)");
    } else
        fg_fail(a, now, "forget.pending not written");
}

static void status_write(wlcp_app *a, const wlcp_status_out *o, const char *name, unsigned long long err_ts)
{
    char buf[WLCP_STATUS_MAX];
    int n = snprintf(buf, sizeof buf,
                     "v=1\nwriter=wlcpd\nhb=%lu\nver=%s\nstate=%s\nname=%s\napplied=%lu\nerr=%s\nerr_ts_ms=%llu\nnow_ms=%llu\n", a->hb,
                     WLCPD_VERSION, o->state, name[0] ? name : "-", a->set_have ? a->set.seq : 0ul, o->err,
                     strcmp(o->err, "-") ? err_ts : 0ull, mono64());
    if (n < 0 || (size_t)n >= sizeof buf || wlcp_app_write_file(a->p_status, buf, (size_t)n, 0644, 0)) {
        if (!a->st_warned)
            wlcp_log(WL_WARN, "status file not written (errno %d)", errno);
        a->st_warned = 1;
        return;
    }
    a->st_warned = 0;
}

void wlcp_app_tick(wlcp_app *a, uint32_t now, const wlcp_app_live *live)
{
    char bt[18], lbt[18], name[128];
    const char *busy[2], *gerr, *aerr;
    unsigned nb = 0;
    unsigned long long gts = 0, ats = 0, ets = 0;
    int rx, sess, bt_recent, setup_busy = live && live->setup_busy;
    wlcp_status_in in;
    wlcp_status_out out;
    if (!a->on || (a->started && (uint32_t)(now - a->last_tick) < 1000))
        return;
    a->last_tick = now;
    a->tick_n++;
    strcpy(a->ph.boot, a->boot);
    appstate_tick(a);
    settings_tick(a, now);
    trusted_tick(a);
    deleted_tick(a);
    deldone_flush(a);
    a->started = 1;
    bt_recent = btphone_read(a, now, bt);
    lbt[0] = 0;
    if (live && live->bt_link && live->bt && wlcp_bt_norm(live->bt, lbt))
        lbt[0] = 0;
    if (bt[0]) {
        phone_seen(a, bt);
        busy[nb++] = bt;
    }
    if (lbt[0]) {
        phone_seen(a, lbt);
        busy[nb++] = lbt;
    }
    del_links(a, busy, nb);
    seen_tick(a, busy, nb);
    a->def_ok = a->tr_ok && a->tr.have_default && wlcp_default_verify(&a->ph, a->tr.deflt, busy, nb, a->def_bt);
    rx = rxstate_read(a);
    if (rx == WLCP_RX_IDLE && !a->idle_at)
        a->idle_at = mono64();
    else if (rx != WLCP_RX_IDLE)
        a->idle_at = 0;
    sess = session_read(a, name, sizeof name);
    if (!setup_busy) { /* nothing goes to the flash while a link is being set up: it waits for the next idle second */
        if (a->ph_on) {
            unsigned j;
            int marks = a->ph.fall;
            for (j = 0; j < a->ph.n && !marks; j++)
                marks = a->ph.p[j].del;
            a->ph.del_hold = marks ? bdw_off(a) : 0; /* BT_DELETE_WATCH_OFF holds the immediate path (the marks stay) */
            forget_tick(a, now, busy, nb, sess, rx);
        }
        phones_flush(a, now);
        if (a->pend_work_wait && !ap_running(a))
            a->pend_dirty = 1;
        pend_flush(a);
    }
    policy_write(a);
    /* errors: wlcpd's own last event, airplayd's err file, the guard's (latch / stuck); the newest event wins */
    aerr = ext_err(a, 0, mono64(), &ats);
    gerr = ext_err(a, 1, mono64(), &gts);
    memset(&in, 0, sizeof in);
    in.wireless_off = a->as_ok ? !a->as_wireless : !a->set.wireless;
    in.rx_disabled = a->as_ok ? a->as_rx_off : a->rx_off_seen;
    in.guard_err = gerr && (!strcmp(gerr, "E_LATCHED") || !strcmp(gerr, "E_STUCK")) ? gerr : NULL;
    in.rx = rx;
    in.sess = sess;
    in.bt_link = live && live->bt_link;
    in.bt_recent = bt_recent;
    in.settings_bad = a->set_bad;
    in.no_default = a->set.wireless && a->set.phones_default && !a->def_ok;
    if (in.no_default && !a->nodef_at)
        a->nodef_at = mono64();
    else if (!in.no_default)
        a->nodef_at = 0;
    if (sess == 2) /* a running session clears the last event error */
        a->ev_err[0] = 0;
    if (!strcmp(a->ev_err, "E_POLICY") && !(a->set.wireless && a->set.phones_default && a->def_ok))
        a->ev_err[0] = 0; /* the setting no longer refuses anybody */
    in.event_err = a->ev_err[0] ? a->ev_err : NULL;
    ets = a->ev_ts;
    if (aerr && (!in.event_err || ats >= ets)) {
        in.event_err = aerr;
        ets = ats;
    }
    wlcp_status_state(&in, &out);
    if (!strcmp(out.err, "E_SETTINGS"))
        ets = a->set_bad_at;
    else if (!strcmp(out.err, "E_NO_DEFAULT"))
        ets = a->nodef_at;
    else if (in.guard_err && !strcmp(out.err, in.guard_err))
        ets = gts;
    else if (!strcmp(out.err, "E_NO_HOTSPOT"))
        ets = a->idle_at;
    if (strcmp(out.state, a->last_state)) {
        wlcp_log(WL_INFO, "status: %s%s%s", out.state, strcmp(out.err, "-") ? ", " : "", strcmp(out.err, "-") ? out.err : "");
        snprintf(a->last_state, sizeof a->last_state, "%s", out.state);
    }
    a->hb++;
    status_write(a, &out, sess ? name : "", ets);
}

int wlcp_app_policy(wlcp_app *a, const char *bt, uint32_t now)
{
    char nb[18], d[18];
    const char *links[1];
    int r, ok;
    if (!a || !a->on)
        return 1;
    if (!a->started)
        wlcp_app_tick(a, now, NULL); /* the settings of this moment, not none */
    if (!bt || !bt[0] || wlcp_bt_norm(bt, nb))
        nb[0] = 0;
    /* the default phone counts when it was seen on our own link: the phones map, the links of the last tick, or this phone */
    links[0] = nb;
    ok = a->tr_ok && a->tr.have_default && wlcp_default_verify(&a->ph, a->tr.deflt, links, 1, d);
    if (!ok && a->def_ok) {
        strcpy(d, a->def_bt);
        ok = 1;
    }
    r = wlcp_policy_allows(&a->set, ok ? d : NULL, nb);
    if (r == WLCP_POL_REFUSE && a->set.wireless && strcmp(a->ev_err, "E_POLICY"))
        wlcp_app_note(a, "E_POLICY", now);
    return r == WLCP_POL_REFUSE ? 0 : r == WLCP_POL_UNKNOWN ? 2 : 1;
}

void wlcp_app_note(wlcp_app *a, const char *code, uint32_t now)
{
    if (!a || !a->on || !code)
        return;
    (void)now;
    snprintf(a->ev_err, sizeof a->ev_err, "%s", code);
    a->ev_ts = mono64();
}

void wlcp_app_stop(wlcp_app *a)
{
    if (!a->on)
        return;
    unlink(a->p_status);
    unlink(a->p_policy); /* no wlcpd: airplayd lets every phone in (the guard removes it too) */
    if (a->fg_sock >= 0)
        close(a->fg_sock);
    a->fg_sock = -1;
}

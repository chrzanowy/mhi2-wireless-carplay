/* SPDX-License-Identifier: GPL-3.0-or-later
 * CarPlay route guidance of the session link -> RGM1 mailbox for the AID cluster. See wlcp_rg.h.
 * The image layout (RGM1 header, RGI1 header, compacted slots) follows pmcp_rg.c / rg/reader/reader.c of mhi2-aid-carplay
 * (same owner, GPL-3.0-or-later); the per-message field schema used for the sample lines is the one of the rg bridge's
 * LiveModel (ROUTE / MANEUVER / LANE). */
#include "wlcp_rg.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "wlcp_log.h"

#define LOG_EVERY 100ul /* repeated errors: the first and then every 100th */

static void le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static void le16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static unsigned be16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static int due(uint32_t now, uint32_t at) { return (int32_t)(now - at) >= 0; }
static int until(uint32_t now, uint32_t at)
{
    int32_t d = (int32_t)(at - now);
    return d < 0 ? 0 : (int)d;
}

void wlcp_rg_init(wlcp_rg *g, const wlcp_conf *c)
{
    memset(g, 0, sizeof *g);
    snprintf(g->path, sizeof g->path, "%s", c->rg_mailbox_path);
    snprintf(g->tmp, sizeof g->tmp, "%s.tmp", c->rg_mailbox_path);
    snprintf(g->sample_flag, sizeof g->sample_flag, "%s", c->rg_sample_flag);
    snprintf(g->sample_path, sizeof g->sample_path, "%s", c->rg_sample_path);
    g->sample_cap = c->rg_sample_cap_kb * 1024u;
    g->comp_in = (uint16_t)c->rg_comp_id;
    g->comp_out = (uint16_t)c->rg_mailbox_comp;
    g->route_state = -1;
}

int wlcp_rg_enabled(const wlcp_rg *g) { return g->path[0] != 0; }

void wlcp_rg_startup_clean(const wlcp_rg *g)
{
    if (!g->path[0])
        return;
    if (unlink(g->path) == 0)
        wlcp_log(WL_INFO, "route guidance mailbox: latest.bin of an earlier run removed");
    unlink(g->tmp);
}

/* the directory of the mailbox, one level, never removed */
static int make_dir(const wlcp_rg *g)
{
    char dir[200];
    char *slash;
    snprintf(dir, sizeof dir, "%s", g->path);
    slash = strrchr(dir, '/');
    if (!slash || slash == dir)
        return 0;
    *slash = 0;
    if (mkdir(dir, 0755) == 0) {
        wlcp_log(WL_INFO, "route guidance mailbox: directory created");
        return 0;
    }
    return errno == EEXIST ? 0 : -1;
}

/* ---- image ---- */
size_t wlcp_rg_build(wlcp_rg *g)
{
    uint8_t *h = g->img, *b = g->img + 32;
    uint32_t count = g->seq < WLCP_RG_SLOTS ? g->seq : WLCP_RG_SLOTS, i;
    size_t used = 64;
    memset(b, 0, 64);
    memcpy(b, "RGI1", 4);
    le32(b + 4, 1);
    le32(b + 8, WLCP_RG_SNAP);
    le32(b + 16, g->session);
    le32(b + 20, g->seq);
    le32(b + 24, count);
    le32(b + 36, 1); /* active: a session with no event yet is a valid empty baseline */
    le32(b + 40, g->life_s);
    le32(b + 44, g->life_ns);
    for (i = 0; i < count; ++i) {
        uint32_t s = g->seq - count + 1u + i;
        const wlcp_rg_ev *e = &g->ring[(s - 1u) & (WLCP_RG_SLOTS - 1u)];
        uint8_t *p = b + used;
        le32(p, e->seq);
        le16(p + 4, e->id);
        le16(p + 6, e->len);
        le32(p + 8, g->session);
        le32(p + 12, 0);
        memcpy(p + 16, e->d, e->len);
        used += 16u + e->len;
    }
    memcpy(h, "RGM1", 4);
    le32(h + 4, 1);
    le32(h + 8, (uint32_t)(32u + used));
    le32(h + 12, ++g->serial);
    le32(h + 16, 1); /* kind 1: snapshot */
    le32(h + 20, 0);
    le32(h + 24, (uint32_t)g->nonce);
    le32(h + 28, (uint32_t)(g->nonce >> 32));
    g->img_len = 32u + used;
    return g->img_len;
}

static int write_img(wlcp_rg *g, uint32_t now)
{
    int fd, bad = 0;
    ssize_t w;
    wlcp_rg_build(g);
    fd = open(g->tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 && errno == ENOENT && !make_dir(g)) /* the directory went away (ramdisk cleaned by someone): made again */
        fd = open(g->tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        bad = errno ? errno : EIO;
    else {
        w = write(fd, g->img, g->img_len);
        if (w != (ssize_t)g->img_len)
            bad = w < 0 ? errno : EIO;
        if (close(fd) != 0 && !bad)
            bad = errno ? errno : EIO;
        if (!bad && rename(g->tmp, g->path) != 0)
            bad = errno ? errno : EIO;
        if (bad)
            unlink(g->tmp);
    }
    g->last_write = now;
    g->wfail = bad != 0;
    if (bad) {
        if (g->n_werr++ % LOG_EVERY == 0)
            wlcp_log(WL_WARN, "route guidance mailbox: write failed (errno %d, %lu failures)", bad, g->n_werr);
        return -1;
    }
    g->n_writes++;
    g->dirty = 0;
    g->unwritten = 0;
    return 0;
}

/* ---- sample (diagnostic, default off) ---- */
/* field kinds as LiveModel: >0 scalar width, -1 text 256, -2 text 64, -3 u16 list, -4 signed angle list, -5 nested */
static const signed char K_ROUTE[] = {-3, 1, 1, -1, -1, 8, 8, 4, -2, 1, 4, -2, 1, -3, 2, 1, 2, 2, 1, -2, 1};
static const signed char K_MAN[] = {-3, 2, -1, 1, -1, 4, -2, 1, 1, 1, -4, 2, 2, -1};
static const signed char K_LANE[] = {-3, 2, -5, -1};

typedef struct {
    char *b;
    size_t n, cap;
} sbuf;
static void sb_put(sbuf *o, const char *s)
{
    size_t l = strlen(s);
    if (o->n + l >= o->cap)
        l = o->cap - 1 - o->n;
    memcpy(o->b + o->n, s, l);
    o->n += l;
    o->b[o->n] = 0;
}
static void sb_num(sbuf *o, const char *fmt, long long v)
{
    char t[32];
    snprintf(t, sizeof t, fmt, v);
    sb_put(o, t);
}
static void sb_unum(sbuf *o, unsigned long long v)
{
    char t[32];
    snprintf(t, sizeof t, "%llu", v);
    sb_put(o, t);
}
static void sb_text(sbuf *o, const uint8_t *p, size_t n)
{
    size_t i;
    char t[8];
    sb_put(o, "\"");
    for (i = 0; i < n; i++) {
        if (p[i] == 0 && i + 1 == n)
            break; /* the trailing NUL */
        if (p[i] < 0x20 || p[i] == 0x7f || p[i] == '"' || p[i] == '\\') {
            snprintf(t, sizeof t, "\\x%02x", p[i]);
            sb_put(o, t);
        } else {
            t[0] = (char)p[i];
            t[1] = 0;
            sb_put(o, t);
        }
    }
    sb_put(o, "\"");
}
static void sb_hex(sbuf *o, const uint8_t *p, size_t n)
{
    static const char hx[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n && o->n + 3 < o->cap; i++) {
        o->b[o->n++] = hx[p[i] >> 4];
        o->b[o->n++] = hx[p[i] & 15];
    }
    o->b[o->n] = 0;
}
static unsigned long long be_val(const uint8_t *p, size_t n)
{
    unsigned long long v = 0;
    size_t i;
    for (i = 0; i < n; i++)
        v = (v << 8) | p[i];
    return v;
}
/* one parameter list as "key=value" pairs; kinds NULL = generic (nested lanes: 2-byte values signed) */
static void sample_fields(sbuf *o, const uint8_t *p, size_t len, const signed char *kinds, size_t nk, int depth)
{
    const uint8_t *cur = p, *end = p + len;
    int first = 1;
    while (end - cur >= 4) {
        unsigned n = be16(cur), key = be16(cur + 2);
        const uint8_t *d = cur + 4;
        size_t size;
        int kind = kinds && key < nk ? kinds[key] : 0;
        if (n < 4 || n > (size_t)(end - cur)) {
            sb_put(o, " [malformed]");
            return;
        }
        size = n - 4u;
        sb_num(o, first ? "%lld=" : " %lld=", (long long)key);
        first = 0;
        if (kind == -5 && depth == 0) {
            sb_put(o, "{");
            sample_fields(o, d, size, NULL, 0, 1);
            sb_put(o, "}");
        } else if ((kind == -3 || kind == -4) && size % 2 == 0) {
            size_t i;
            sb_put(o, "[");
            for (i = 0; i < size; i += 2)
                sb_num(o, i ? ",%lld" : "%lld", kind == -4 ? (long long)(int16_t)be16(d + i) : (long long)be16(d + i));
            sb_put(o, "]");
        } else if (kind == -1 || kind == -2)
            sb_text(o, d, size);
        else if (size == 0)
            sb_put(o, "flag");
        else if (size == 1 || size == 2 || size == 4 || size == 8) {
            /* signed: the manoeuvre's angle (0x5202 key 11) and, in a nested lane, its 2-byte angles */
            int sgn = size == 2 && ((kinds == K_MAN && key == 11) || (!kinds && depth == 1 && key >= 2));
            if (sgn)
                sb_num(o, "%lld", (long long)(int16_t)be16(d));
            else
                sb_unum(o, be_val(d, size));
        } else {
            sb_put(o, "x");
            sb_hex(o, d, size);
        }
        cur += n;
    }
    if (cur != end)
        sb_put(o, " [tail]");
}

static void sample(wlcp_rg *g, uint16_t id, const uint8_t *p, size_t len, uint32_t now)
{
    static char line[256 + 8 * WLCP_RG_EV_MAX];
    sbuf o;
    struct stat st;
    FILE *f;
    long size = 0;
    if (!g->sample_on || g->sample_full)
        return;
    o.b = line;
    o.n = 0;
    o.cap = sizeof line;
    line[0] = 0;
    sb_num(&o, "t=%lld ", (long long)(uint32_t)(now - g->begin_at));
    {
        char t[48];
        snprintf(t, sizeof t, "%04x len=%u | ", id, (unsigned)len);
        sb_put(&o, t);
    }
    sample_fields(&o, p, len, id == 0x5201 ? K_ROUTE : id == 0x5202 ? K_MAN : K_LANE,
                  id == 0x5201 ? sizeof K_ROUTE : id == 0x5202 ? sizeof K_MAN : sizeof K_LANE, 0);
    sb_put(&o, " | hex ");
    sb_hex(&o, p, len);
    sb_put(&o, "\n");
    if (stat(g->sample_path, &st) == 0)
        size = (long)st.st_size;
    if ((unsigned long)size + o.n > g->sample_cap) {
        g->sample_full = 1;
        wlcp_log(WL_INFO, "route guidance sample: size cap of %u KB reached, nothing more is appended", g->sample_cap / 1024u);
        return;
    }
    f = fopen(g->sample_path, "a");
    if (!f) {
        if (g->n_sample_err++ % LOG_EVERY == 0)
            wlcp_log(WL_WARN, "route guidance sample: cannot open the file (errno %d)", errno);
        return;
    }
    if (fwrite(line, 1, o.n, f) != o.n)
        g->n_sample_err++;
    if (fclose(f) == 0)
        g->n_sample++;
}

/* ---- life cycle ---- */
int wlcp_rg_begin(wlcp_rg *g, uint32_t now)
{
    struct timespec ts;
    struct stat st;
    if (!g->path[0])
        return -1;
    if (g->active)
        return 0; /* 0x5200 again on the same connection (link restart): the mailbox session goes on */
    g->lingering = 0;
    g->active = 1;
    g->dirty = 0;
    g->unwritten = 0;
    g->seq = 0;
    g->route_state = -1;
    g->begin_at = now;
    memset(g->n_msg, 0, sizeof g->n_msg);
    g->n_bad = g->n_big = g->n_foreign = g->n_writes = g->n_werr = g->n_sample = g->n_sample_err = 0;
    g->wfail = 0;
    clock_gettime(CLOCK_REALTIME, &ts);
    g->n_begin++;
    g->life_s = (uint32_t)ts.tv_sec;
    g->life_ns = (uint32_t)ts.tv_nsec;
    /* new per mailbox session: the bridge starts a fresh model; the serial keeps counting up for the whole daemon run */
    g->nonce = ((uint64_t)(uint32_t)getpid() << 32) | (uint32_t)((uint32_t)ts.tv_sec * 16u + (g->n_begin & 15u));
    g->session = 0x20000u | (((uint32_t)getpid() & 0xffu) << 8) | (g->n_begin & 0xffu);
    g->sample_on = g->sample_flag[0] && stat(g->sample_flag, &st) == 0;
    g->sample_full = 0;
    if (make_dir(g))
        wlcp_log(WL_WARN, "route guidance mailbox: directory not created (errno %d)", errno);
    wlcp_log(WL_INFO, "route guidance mailbox: started (component %u shown as %u)%s", g->comp_in, g->comp_out ? g->comp_out : g->comp_in,
             g->sample_on ? ", sample on (flag file present)" : "");
    if (g->sample_on) {
        FILE *f = fopen(g->sample_path, "a");
        if (f) {
            fprintf(f, "# session %lu, component %u\n", (unsigned long)g->n_begin, (unsigned)g->comp_in);
            fclose(f);
        }
    }
    return write_img(g, now); /* the empty baseline: the bridge's first read is a bootstrap and counts no progress */
}

/* the component list (parameter 0): ours in it? then shown as comp_out (in place, same length) */
static int components(wlcp_rg *g, uint8_t *p, size_t len)
{
    uint8_t *cur = p, *end = p + len;
    int ours = 0, out_present = 0, have = 0;
    size_t i;
    while (end - cur >= 4) {
        unsigned n = be16(cur), key = be16(cur + 2);
        if (key == 0) {
            have = 1;
            for (i = 4; i + 1 < n; i += 2) {
                unsigned v = be16(cur + i);
                if (v == g->comp_in)
                    ours = 1;
                if (g->comp_out && v == g->comp_out)
                    out_present = 1;
            }
        }
        cur += n;
    }
    if (!ours)
        return have ? 0 : -1;
    if (!g->comp_out || g->comp_out == g->comp_in || out_present)
        return 1;
    for (cur = p; end - cur >= 4; cur += be16(cur))
        if (be16(cur + 2) == 0)
            for (i = 4; i + 1 < be16(cur); i += 2)
                if (be16(cur + i) == g->comp_in) {
                    cur[i] = (uint8_t)(g->comp_out >> 8);
                    cur[i + 1] = (uint8_t)g->comp_out;
                }
    return 1;
}

/* the rg bridge's envelope rules: TLVs of at least 4 bytes inside the message, at most 256 */
static int shape_ok(const uint8_t *p, size_t len)
{
    size_t at = 0;
    unsigned count = 0;
    while (at < len) {
        unsigned n;
        if (len - at < 4 || ++count > 256)
            return 0;
        n = be16(p + at);
        if (n < 4 || n > len - at)
            return 0;
        at += n;
    }
    return 1;
}

static void push(wlcp_rg *g, uint16_t id, const uint8_t *p, size_t len, uint32_t now)
{
    wlcp_rg_ev *e;
    /* the ring holds 16: an event that would push out one never written is preceded by a write */
    if (g->unwritten >= WLCP_RG_SLOTS)
        write_img(g, now);
    g->seq++;
    e = &g->ring[(g->seq - 1u) & (WLCP_RG_SLOTS - 1u)];
    e->seq = g->seq;
    e->id = id;
    e->len = (uint16_t)len;
    memcpy(e->d, p, len);
    g->dirty = 1;
    g->unwritten++;
}

void wlcp_rg_message(wlcp_rg *g, uint16_t id, const uint8_t *params, size_t len, uint32_t now)
{
    uint8_t buf[WLCP_RG_EV_MAX];
    int k = id == 0x5201 ? 0 : id == 0x5202 ? 1 : id == 0x5204 ? 2 : -1;
    int c;
    if (!g->active || k < 0)
        return;
    sample(g, id, params, len, now); /* as the phone sent it, also what the mailbox cannot take */
    if (len > WLCP_RG_EV_MAX) {
        if (g->n_big++ % LOG_EVERY == 0)
            wlcp_log(WL_WARN, "route guidance 0x%04x: %u bytes, more than the %u the cluster bridge takes: left out (%lu so far)", id,
                     (unsigned)len, WLCP_RG_EV_MAX, g->n_big);
        return;
    }
    if (!shape_ok(params, len)) {
        if (g->n_bad++ % LOG_EVERY == 0)
            wlcp_log(WL_WARN, "route guidance 0x%04x: malformed parameters, left out (%lu so far)", id, g->n_bad);
        return;
    }
    memcpy(buf, params, len);
    c = components(g, buf, len);
    /* 0x5204 without a component list is the bridge's component 16 (LiveModel): taken as ours */
    if (c == 0 || (c < 0 && id != 0x5204)) {
        if (g->n_foreign++ % LOG_EVERY == 0)
            wlcp_log(WL_INFO, "route guidance 0x%04x for another component (or none): left out (%lu so far)", id, g->n_foreign);
        return;
    }
    g->n_msg[k]++;
    if (id == 0x5201) {
        const uint8_t *cur = buf, *end = buf + len;
        while (end - cur >= 4) {
            unsigned n = be16(cur);
            if (be16(cur + 2) == 1 && n == 5) {
                if (cur[4] != g->route_state)
                    wlcp_log(WL_INFO, "route guidance: route state %u", (unsigned)cur[4]);
                g->route_state = cur[4];
            }
            cur += n;
        }
    }
    push(g, id, buf, len, now);
}

int wlcp_rg_poll(wlcp_rg *g, uint32_t now)
{
    if (g->lingering) {
        if (!due(now, g->delete_at))
            return until(now, g->delete_at);
        g->lingering = 0;
        if (unlink(g->path) == 0 || errno == ENOENT)
            wlcp_log(WL_INFO, "route guidance mailbox: latest.bin removed");
        else
            wlcp_log(WL_WARN, "route guidance mailbox: latest.bin not removed (errno %d)", errno);
        unlink(g->tmp);
        return -1;
    }
    if (!g->active)
        return -1;
    /* events, or the heartbeat (the same image with the next serial); after a failed write the next try waits one heartbeat */
    if ((g->dirty && !g->wfail) || due(now, g->last_write + WLCP_RG_HEARTBEAT_MS))
        write_img(g, now);
    return g->dirty && !g->wfail ? 0 : until(now, g->last_write + WLCP_RG_HEARTBEAT_MS);
}

void wlcp_rg_end(wlcp_rg *g, uint32_t now)
{
    uint8_t b[16];
    uint16_t comp = g->comp_out ? g->comp_out : g->comp_in;
    if (!g->active)
        return;
    /* 0x5201 {0: [component], 1: state 0}: the route is over for the bridge, written once */
    b[0] = 0;
    b[1] = 6;
    b[2] = 0;
    b[3] = 0;
    b[4] = (uint8_t)(comp >> 8);
    b[5] = (uint8_t)comp;
    b[6] = 0;
    b[7] = 5;
    b[8] = 0;
    b[9] = 1;
    b[10] = 0;
    push(g, 0x5201, b, 11, now);
    write_img(g, now);
    g->active = 0;
    g->lingering = 1;
    g->delete_at = now + WLCP_RG_END_LINGER_MS;
    wlcp_log(WL_INFO,
             "route guidance mailbox: session ended (route state 0 written); messages 0x5201 %lu, 0x5202 %lu, 0x5204 %lu, left out "
             "%lu malformed / %lu too large / %lu other component, writes %lu, write errors %lu%s",
             g->n_msg[0], g->n_msg[1], g->n_msg[2], g->n_bad, g->n_big, g->n_foreign, g->n_writes, g->n_werr, "");
    if (g->sample_on)
        wlcp_log(WL_INFO, "route guidance sample: %lu lines, %lu errors%s", g->n_sample, g->n_sample_err, g->sample_full ? ", cap reached" : "");
}

void wlcp_rg_shutdown(wlcp_rg *g, uint32_t now)
{
    wlcp_rg_end(g, now);
    if (g->lingering)
        wlcp_rg_poll(g, g->delete_at);
}

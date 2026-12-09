/* SPDX-License-Identifier: GPL-3.0-or-later
 * Logging of wlcpd. See wlcp_log.h. */
#include "wlcp_log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define LINE_MAX_LEN 600
#define MAX_SECRETS WLCP_LOG_SECRETS_MAX
#define PINNED WLCP_SECRET_PINNED
#define SECRET_MIN 4
#define FLOOR_CHECK_EVERY 4096u
#define MARKER_RESERVE 80

static struct {
    int fd;
    int level;
    unsigned cap;
    unsigned floor_kb;
    size_t size;
    size_t since_check;
    int full, nospace;
    unsigned long dropped;
    char dir[256];
    char path[256];
    unsigned long rotations;
    char secret[MAX_SECRETS][96];
    size_t secret_len[MAX_SECRETS]; /* 0 = empty; slots 0..PINNED-1 are pinned, the rest is the ring */
    unsigned long secret_seq[MAX_SECRETS]; /* insertion order of ring entries (lowest = oldest) */
    unsigned long seq;
    unsigned recycled;
    int warned;
} L = {.fd = -1, .level = WL_INFO};

static uint32_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static int free_ok(void)
{
    struct statvfs sv;
    unsigned long long freekb;
    if (!L.floor_kb)
        return 1;
    if (statvfs(L.dir, &sv))
        return 0;
    freekb = (unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize / 1024u;
    return freekb >= L.floor_kb;
}

int wlcp_log_open(const char *path, unsigned cap_bytes, int level, unsigned floor_kb)
{
    struct stat st;
    char *slash;
    int flags = O_WRONLY | O_CREAT | O_APPEND;
    wlcp_log_close();
    if (strlen(path) >= sizeof L.dir)
        return -1;
    L.cap = cap_bytes > WLCP_LOG_CAP_MAX ? WLCP_LOG_CAP_MAX : cap_bytes;
    if (L.cap < 1024)
        L.cap = 1024;
    L.level = level;
    L.floor_kb = floor_kb;
    L.full = L.nospace = 0;
    L.dropped = 0;
    L.since_check = 0;
    strcpy(L.dir, path);
    strcpy(L.path, path);
    L.rotations = 0;
    slash = strrchr(L.dir, '/');
    if (slash && slash != L.dir) {
        *slash = 0;
        if (mkdir(L.dir, 0755) && errno != EEXIST)
            return -1;
    } else if (slash) {
        strcpy(L.dir, "/");
    } else {
        strcpy(L.dir, ".");
    }
    if (!free_ok())
        return -1;
    if (!stat(path, &st) && (unsigned long long)st.st_size > L.cap / 2u) {
        /* the previous run is kept as <path>.1 (an older .1 is replaced, as at the cap); a fresh file starts. When the rename
           fails the file is truncated, so the two files never hold more than two caps. */
        char old[sizeof L.path + 4];
        snprintf(old, sizeof old, "%s.1", path);
        if (rename(path, old))
            flags |= O_TRUNC;
    }
    L.fd = open(path, flags, 0644);
    if (L.fd < 0)
        return -1;
    if (fstat(L.fd, &st)) {
        close(L.fd);
        L.fd = -1;
        return -1;
    }
    L.size = (size_t)st.st_size;
    return 0;
}

static void rl_close(void);
void wlcp_log_close(void)
{
    rl_close(); /* pending "repeated" summaries first; a new log starts with an empty table */
    if (L.fd >= 0)
        close(L.fd);
    L.fd = -1;
}

void wlcp_log_set_level(int level) { L.level = level; }
int wlcp_log_enabled(int level) { return L.fd >= 0 && level <= L.level; }
unsigned long wlcp_log_rotations(void) { return L.rotations; }
unsigned long wlcp_log_dropped(void) { return L.dropped; }
size_t wlcp_log_size(void) { return L.size; }

static void secret_store(int i, const char *s, size_t n)
{
    memcpy(L.secret[i], s, n + 1);
    L.secret_len[i] = n;
    L.secret_seq[i] = ++L.seq;
}

void wlcp_log_add_secret(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    int i, free_i = -1, oldest = -1;
    if (n < SECRET_MIN || n >= sizeof L.secret[0])
        return;
    for (i = 0; i < MAX_SECRETS; i++)
        if (L.secret_len[i] == n && !memcmp(L.secret[i], s, n))
            return; /* already registered (pinned or ring) */
    for (i = PINNED; i < MAX_SECRETS; i++) {
        if (!L.secret_len[i]) {
            if (free_i < 0)
                free_i = i;
        } else if (oldest < 0 || L.secret_seq[i] < L.secret_seq[oldest])
            oldest = i;
    }
    if (free_i < 0) {
        free_i = oldest; /* ring full: the oldest ordinary entry makes room */
        L.recycled++;
        if (!L.warned) {
            L.warned = 1;
            wlcp_log(WL_WARN, "log scrubber: secret table full, the oldest ordinary entry was recycled (current SSID and "
                              "passphrase are pinned and stay masked)");
        }
    }
    secret_store(free_i, s, n);
}

void wlcp_log_set_secret(int slot, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    char old[sizeof L.secret[0]];
    size_t on;
    if (slot < 0 || slot >= PINNED)
        return;
    if (n && n < SECRET_MIN)
        n = 0;
    if (n >= sizeof L.secret[0])
        return;
    on = L.secret_len[slot];
    if (on == n && n && !memcmp(L.secret[slot], s, n))
        return; /* unchanged */
    memcpy(old, L.secret[slot], on + 1);
    memset(L.secret[slot], 0, sizeof L.secret[slot]);
    L.secret_len[slot] = 0;
    if (n) { /* new value first: it is the one that must never be missing */
        secret_store(slot, s, n);
        L.secret_seq[slot] = 0;
    }
    if (on)
        wlcp_log_add_secret(old); /* the replaced value stays masked as an ordinary entry */
    memset(old, 0, sizeof old);
}

unsigned wlcp_log_secret_count(void)
{
    unsigned i, n = 0;
    for (i = 0; i < MAX_SECRETS; i++)
        n += L.secret_len[i] != 0;
    return n;
}
unsigned wlcp_log_secret_recycled(void) { return L.recycled; }

void wlcp_log_clear_secrets(void)
{
    memset(L.secret, 0, sizeof L.secret);
    memset(L.secret_len, 0, sizeof L.secret_len);
    memset(L.secret_seq, 0, sizeof L.secret_seq);
    L.recycled = 0;
    L.warned = 0;
}

static void scrub(char *line, size_t *len)
{
    int i;
    for (i = 0; i < MAX_SECRETS; i++) {
        size_t n = L.secret_len[i];
        char *p = line;
        if (!n)
            continue;
        while (*len >= n && (p = strstr(p, L.secret[i])) != NULL) {
            memset(p, '*', n);
            p += n;
        }
    }
}

/* cap reached: the file becomes <path>.1 (replacing an older one) and a fresh file starts, so the end of a long session is never
   lost; at most two files of cap bytes each. -1 (nothing changed or the log stops) when the rename or the new file fails. */
static int rotate(void)
{
    char old[sizeof L.path + 4], head[sizeof L.path + 96];
    int fd, n;
    static const char m[] = "---- log rotated: continues in a fresh file ----\n";
    if (!L.path[0] || strlen(L.path) + 3 > sizeof old - 1)
        return -1;
    snprintf(old, sizeof old, "%s.1", L.path);
    if (write(L.fd, m, sizeof m - 1) > 0)
        L.size += sizeof m - 1;
    if (rename(L.path, old))
        return -1;
    fd = open(L.path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (fd < 0)
        return -1;   /* the old descriptor still writes into <path>.1: the caller marks it full */
    close(L.fd);
    L.fd = fd;
    L.size = 0;
    L.rotations++;
    n = snprintf(head, sizeof head, "---- log rotation %lu: earlier lines in %s ----\n", L.rotations, old);
    if (n > 0 && write(L.fd, head, (size_t)n) == n)
        L.size += (size_t)n;
    return 0;
}

static void emit(const char *line, size_t n)
{
    if (L.fd < 0)
        return;
    if (L.full || L.nospace) {
        L.dropped++;
        return;
    }
    if (L.since_check >= FLOOR_CHECK_EVERY && !free_ok()) {
        L.nospace = 1;
        L.dropped++;
        return;
    }
    if (L.size + n > L.cap - MARKER_RESERVE && rotate() == 0) {
        /* the line goes into the fresh file below */
    } else if (L.size + n > L.cap - MARKER_RESERVE) {
        static const char m[] = "---- log full (cap reached), further lines dropped ----\n";
        L.full = 1;
        L.dropped++;
        if (write(L.fd, m, sizeof m - 1) > 0)
            L.size += sizeof m - 1;
        return;
    }
    if (write(L.fd, line, n) == (ssize_t)n) {
        L.size += n;
        L.since_check += n;
    } else {
        L.dropped++;
    }
}

/* ---- repeated lines (see wlcp_log.h) ---- */
static struct {
    int used;
    uint32_t h, last;
    unsigned sup;
    char lv;
    char head[80];
} RL[WLCP_LOG_REPEAT_SLOTS];

static uint32_t rl_hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static void rl_summary(int i, uint32_t now)
{
    char line[160];
    int n;
    if (!RL[i].sup)
        return;
    n = snprintf(line, sizeof line, "[%u] %c last message repeated %u times: %s\n", (unsigned)now, RL[i].lv, RL[i].sup, RL[i].head);
    if (n > 0 && (size_t)n < sizeof line)
        emit(line, (size_t)n);
    RL[i].sup = 0;
}

/* summaries of every text whose period is over */
static void rl_flush(uint32_t now, int all)
{
    int i;
    for (i = 0; i < WLCP_LOG_REPEAT_SLOTS; i++)
        if (RL[i].used && RL[i].sup && (all || now - RL[i].last >= WLCP_LOG_REPEAT_MS))
            rl_summary(i, now);
}

/* 1 = write this line (body = the text after the level), 0 = a copy within the period (counted) */
static int rl_pass(char lv, const char *body, size_t n, uint32_t now)
{
    uint32_t h = rl_hash(body, n) ^ (uint32_t)(uint8_t)lv;
    int i, old = 0;
    for (i = 0; i < WLCP_LOG_REPEAT_SLOTS; i++)
        if (RL[i].used && RL[i].h == h && RL[i].lv == lv) {
            if (now - RL[i].last < WLCP_LOG_REPEAT_MS) {
                RL[i].sup++;
                return 0;
            }
            rl_summary(i, now);
            RL[i].last = now;
            return 1;
        }
    for (i = 0; i < WLCP_LOG_REPEAT_SLOTS; i++) {
        if (!RL[i].used) {
            old = i;
            break;
        }
        if (RL[i].last - RL[old].last > 0x80000000u) /* RL[i] older */
            old = i;
    }
    if (RL[old].used)
        rl_summary(old, now);
    RL[old].used = 1;
    RL[old].h = h;
    RL[old].lv = lv;
    RL[old].last = now;
    RL[old].sup = 0;
    snprintf(RL[old].head, sizeof RL[old].head, "%.*s", (int)(n < 72 ? n : 72), body);
    return 1;
}

static void rl_close(void)
{
    if (L.fd >= 0)
        rl_flush(mono_ms(), 1);
    memset(RL, 0, sizeof RL);
}

static const char *g_tag;
void wlcp_log_set_tag(const char *tag) { g_tag = tag; }

static void (*g_before)(void);
static int g_in_before;
void wlcp_log_set_before(void (*fn)(void)) { g_before = fn; }

static void vlog(int level, const char *fmt, va_list ap)
{
    static const char *const lv[] = {"E", "W", "I", "D"};
    char line[LINE_MAX_LEN];
    int n, h, t;
    size_t len;
    if (g_before && !g_in_before) { /* lines queued elsewhere happened earlier: written first */
        g_in_before = 1;
        g_before();
        g_in_before = 0;
    }
    if (!wlcp_log_enabled(level))
        return;
    h = snprintf(line, sizeof line, "[%u] %s ", (unsigned)mono_ms(), lv[level]);
    if (h < 0 || (size_t)h >= sizeof line)
        return;
    t = snprintf(line + h, sizeof line - (size_t)h, "%s", g_tag ? g_tag : ""); /* part of the text for the repeat check */
    if (t < 0 || (size_t)(h + t) >= sizeof line - 1)
        return;
    n = vsnprintf(line + h + t, sizeof line - (size_t)(h + t) - 1, fmt, ap);
    if (n < 0)
        return;
    len = (size_t)h + (size_t)t + (size_t)n;
    if (len > sizeof line - 2)
        len = sizeof line - 2;
    scrub(line, &len);
    {
        uint32_t now = mono_ms();
        rl_flush(now, 0);
        if (!rl_pass(lv[level][0], line + h, len - (size_t)h, now))
            return;
    }
    line[len++] = '\n';
    emit(line, len);
}

void wlcp_log(int level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(level, fmt, ap);
    va_end(ap);
}

void wlcp_log_hex(int level, const char *prefix, const uint8_t *p, size_t n, size_t maxn)
{
    char hex[3 * 64 + 8];
    size_t i, k = n < maxn ? n : maxn;
    static const char d[] = "0123456789abcdef";
    if (k > 64)
        k = 64;
    for (i = 0; i < k; i++) {
        hex[3 * i] = d[p[i] >> 4];
        hex[3 * i + 1] = d[p[i] & 15];
        hex[3 * i + 2] = ' ';
    }
    hex[3 * k] = 0;
    wlcp_log(level, "%s len=%u: %s%s", prefix, (unsigned)n, hex, k < n ? "..." : "");
}

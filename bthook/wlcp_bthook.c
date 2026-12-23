/* SPDX-License-Identifier: GPL-3.0-or-later
 * wlcp bthook, stage 3a "log only": LD_PRELOAD library for the MU1161 Bluetooth stack process btstack.
 *
 * It only looks. It interposes no symbol, patches no code, writes nothing to btstack memory and calls no btstack
 * function. With WLCP_BTHOOK=log in btstack's environment it
 *   1. checks that the process really is the known btstack (ET_EXEC at fixed addresses, sha256 77d99b88...): the ELF
 *      magic, the first 8 bytes of the internal RFCOMM registrar 0x2035c0 and of seven API functions
 *      (bthook_ids.h, generated from the binary by gen_ids.py). Any difference: one line "identity mismatch" and
 *      nothing else, ever;
 *   2. if it matches, one detached low-priority thread reads the RFCOMM server slot table (6 x 16 bytes at 0x494adc,
 *      in use = bit 0 of byte 13, slot n = channel n+1) about 20 s after start and then once a minute, 6 times in
 *      all, then exits.
 * Log: /ramdisk/wlcp/bthook.log (RAM, gone at reboot), append, at most 64 KB, each line "[<monotonic ms>] text".
 * Every failure (no log file, unreadable address, no thread) is silent: the library then does nothing.
 *
 * Stage 3b, mode WLCP_BTHOOK=register, exists only in the build with -DWLCP_BTHOOK_REGISTER (libwlcp_bthook_reg.so): it interposes
 * the trace function logCV and the tracing::Channel constructor, and after the stack start-up registers RFCOMM server channel (4
 * expected) plus two SDP records and bridges the channel to a daemon on 127.0.0.1:57342. See README.md. The plain build contains
 * none of this code and ignores that mode.
 *
 * Client open (only in libwlcp_bthook_bridge.so, mode bridge, and only when /mnt/persist/wlcp/BT_CLIENT_ON exists at library start): when
 * the link of the last phone that opened its own iAP2 channel is up for 2 s and that phone opened nothing, the library asks the phone by SDP
 * for its iAP2 RFCOMM channel and opens it itself (RF_OpenClientChannel); the bridge to the daemon is the same. See README.md "Client open".
 *
 * BT release (only in libwlcp_bthook_bridge.so, mode bridge, switch /mnt/persist/wlcp/BT_RELEASE_ON read for every request): when airplayd
 * writes /ramdisk/wlcp/bt-release (the phone sent disableBluetooth in a running wireless session), the library closes the iAP2 RFCOMM channel the
 * phone opened to us (RF_CloseChannel on the registered server channel, or on our own client channel when that is the open one, at once, in the
 * next worker round); a server channel stays registered. In client mode an accepted release also holds back every automatic client attempt
 * until a bt-reopen request is accepted, the wireless session is over or btstack restarts. See README.md "BT release".
 *
 * Reopen after the cable (bridge library, client open mode only): when airplayd writes /ramdisk/wlcp/bt-reopen (the receiver listens again
 * after a wired session), the client mode may open the phone's iAP2 channel once more in the same Bluetooth link-up. See README.md "Reopen after the cable".
 *
 * Kill switches (every mode, checked first): /mnt/persist/wlcp/BT_DISABLED or /ramdisk/wlcp/bt-off: the constructor returns at once.
 * Guard marker /ramdisk/wlcp/bt-registering present at start (a previous registration died): stay passive, create bt-off.
 * All reads of btstack memory go through write() into a pipe, so an unmapped address gives an error, not a signal.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(WLCP_BTHOOK_REGISTER) || defined(WLCP_BTHOOK_PROBE)
#include <dlfcn.h>
#endif
#ifdef WLCP_BTHOOK_REGISTER
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#endif
#ifdef WLCP_BTHOOK_BRIDGE
#include <sys/statvfs.h>
#endif

/* The bridge library logs to the eMMC (QNX6 /mnt/ota, writable while driving; all WL logs share /mnt/ota/wlcp/logs, 512 KB together):
 * 32 KB per file plus one rotated copy (bthook.log.1), nothing written while the filesystem has less than WLCP_BTHOOK_FLOOR_KB free. The directory is made by the
 * installer / guard, never by btstack: no directory = no log = no action. The other three libraries keep the RAM log below, unchanged. */
#if defined(WLCP_BTHOOK_BRIDGE) && !defined(WLCP_BTHOOK_LOG)
#define WLCP_BTHOOK_LOG "/mnt/ota/wlcp/logs/bthook.log"
#endif
#if defined(WLCP_BTHOOK_BRIDGE) && !defined(WLCP_BTHOOK_CAP)
#define WLCP_BTHOOK_CAP 32768u
#endif
#if defined(WLCP_BTHOOK_BRIDGE) && defined(WLCP_BTHOOK_TEST) && defined(WLCP_BTHOOK_TEST_FLOORVAR)
extern unsigned long long wlcp_test_floor_kb;     /* host test: the floor can change while the library runs */
#define WLCP_BTHOOK_FLOOR_KB wlcp_test_floor_kb
#endif
#if defined(WLCP_BTHOOK_BRIDGE) && !defined(WLCP_BTHOOK_FLOOR_KB)
#define WLCP_BTHOOK_FLOOR_KB 1024ull
#endif
#ifndef WLCP_BTHOOK_LOG
#define WLCP_BTHOOK_LOG "/ramdisk/wlcp/bthook.log"
#endif
#ifndef WLCP_BTHOOK_KILL1
#define WLCP_BTHOOK_KILL1 "/mnt/persist/wlcp/BT_DISABLED"
#endif
#ifndef WLCP_BTHOOK_KILL2
#define WLCP_BTHOOK_KILL2 "/ramdisk/wlcp/bt-off"
#endif
#ifndef WLCP_BTHOOK_GUARD
#define WLCP_BTHOOK_GUARD "/ramdisk/wlcp/bt-registering"
#endif
#ifndef WLCP_BTHOOK_CAP
#define WLCP_BTHOOK_CAP 65536u
#endif
#ifndef WLCP_BTHOOK_FIRST_MS
#define WLCP_BTHOOK_FIRST_MS 20000u
#endif
#ifndef WLCP_BTHOOK_EVERY_MS
#define WLCP_BTHOOK_EVERY_MS 60000u
#endif
#define BT_DUMPS     6u            /* 20 s, then once a minute for 5 minutes */
#define BT_SLOTS     6u
#define BT_SLOT_SIZE 16u

#define A_ELF        0x100000u
#include "bthook_addrs.h"                   /* every firmware address below (firmware/<NAME>/, picked by the build's include path) */

/* Where btstack memory is read. On the unit the address is the pointer; the host test maps it into a buffer. */
#ifdef WLCP_BTHOOK_TEST
extern const void *wlcp_test_ptr(uint32_t addr);
#define BT_PTR(a) wlcp_test_ptr(a)
#else
#define BT_PTR(a) ((const void *)(uintptr_t)(a))
#endif

typedef struct { uint32_t addr; const char *name; unsigned len; uint8_t b[48]; } bt_func;
static const bt_func g_funcs[] = {          /* the API functions: 32 bytes each (review F8, was 8) */
#include "bthook_ids.h"
};
#include "bthook_text.h"                    /* FNV-1a 64 of the whole first load segment (WLCP_TEXT_ADDR / _LEN / _FNV64) */
#if defined(WLCP_BTHOOK_REGISTER) || defined(WLCP_BTHOOK_PROBE)
static const bt_func g_funcs_reg[] = {      /* extra functions the register mode calls and the code regions it relies on (trigger sites, threshold readers, ...) */
#include "bthook_ids_reg.h"
};
#endif
static const uint8_t g_registrar[8] = { 0xf0, 0x4f, 0x2d, 0xe9, 0x00, 0x50, 0xd1, 0xe5 };
static const uint8_t g_elf[4] = { 0x7f, 0x45, 0x4c, 0x46 };

static uint64_t g_text_hash = WLCP_TEXT_FNV64;     /* the host test sets its own fake image's value */
#ifdef WLCP_BTHOOK_TEST
void wlcp_test_set_text_hash(uint64_t h) { g_text_hash = h; }
uint64_t wlcp_test_text_hash_const(void) { return WLCP_TEXT_FNV64; }
#endif
/* what WLCP_BTHOOK asked for. Levels of the wrapper: log (1), probe (1.5, libwlcp_bthook_probe.so only), arm (2a: interposers + trigger only, no btstack
 * call), register (2b: registration, the phone's RFCOMM open is refused), bridge (2c: registration and the daemon bridge). */
enum { M_OFF = 0, M_LOG, M_PROBE, M_ARM, M_REGISTER, M_BRIDGE };
static int g_log = -1;
static unsigned g_logged;           /* bytes in the log file, including what was there before */
#ifdef WLCP_BTHOOK_BRIDGE
static pthread_mutex_t g_logmx = PTHREAD_MUTEX_INITIALIZER;   /* blog() runs on several threads: rotation and g_log / g_logged under it */
static int g_log_stop;              /* rotation failed or the free-space floor was reached: no more lines (the library keeps working) */
static void log_rotate(void);
#endif
static int g_pipe[2] = { -1, -1 };
#ifdef WLCP_BTHOOK_TEST
int wlcp_test_fd(int i) { return i == 0 ? g_log : i == 1 ? g_pipe[0] : g_pipe[1]; }
#endif
#ifdef WLCP_BTHOOK_REGISTER
static volatile int g_armed;        /* register mode: identity ok, interposers active (0 in every other case) */
static int g_rmode;                 /* which of M_ARM / M_REGISTER / M_BRIDGE */
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void blog(const char *fmt, ...)
{
    char line[320];
    int n;
    va_list ap;
    if (g_log < 0) return;
    n = snprintf(line, sizeof line, "[%llu] ", (unsigned long long)now_ms());
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof line - 1) n = (int)sizeof line - 2;
    line[n++] = '\n';
#ifdef WLCP_BTHOOK_BRIDGE
    pthread_mutex_lock(&g_logmx);
    if (!g_log_stop && g_logged + (unsigned)n > WLCP_BTHOOK_CAP) log_rotate();
    if (!g_log_stop && write(g_log, line, (size_t)n) == n) g_logged += (unsigned)n;
    pthread_mutex_unlock(&g_logmx);
#else
    if (g_logged + (unsigned)n > WLCP_BTHOOK_CAP) return;
    if (write(g_log, line, (size_t)n) == n) g_logged += (unsigned)n;
#endif
}

/* Copy len (<= 256) bytes of btstack memory; 0 when the address is not readable. The pipe is empty before every call and holds at most
 * len bytes (<= PIPE_BUF), so the write never blocks. */
static int bt_read_n(uint32_t addr, void *dst, unsigned len)
{
    const void *p = BT_PTR(addr);
    if (p == NULL || len == 0 || len > 256 || g_pipe[0] < 0) return 0;
    if (write(g_pipe[1], p, len) != (ssize_t)len) return 0;
    return read(g_pipe[0], dst, len) == (ssize_t)len;
}
static int bt_read(uint32_t addr, void *dst, unsigned len)
{
    return len <= 96 && bt_read_n(addr, dst, len);
}

#if defined(WLCP_BTHOOK_REGISTER) || defined(WLCP_BTHOOK_PROBE)
/* dlsym / dladdr, and what the host test answers instead */
#define SYM_LOGCV "_ZN7tracing7Channel5logCVEsPKcz"
#define SYM_CTOR  "_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj"
#ifdef WLCP_BTHOOK_TEST
extern void *wlcp_test_dlsym(int next, const char *name);        /* host test: what dlsym answers */
extern int wlcp_test_dladdr(const void *p, const char **fname, const void **fbase);
#define DLSYM_NEXT(n)    wlcp_test_dlsym(1, n)
#define DLSYM_DEFAULT(n) wlcp_test_dlsym(0, n)
__attribute__((unused)) static int addr_info(const void *p, const char **fname, const void **fbase) { return wlcp_test_dladdr(p, fname, fbase); }
#else
#define DLSYM_NEXT(n)    dlsym(RTLD_NEXT, n)
#define DLSYM_DEFAULT(n) dlsym(RTLD_DEFAULT, n)
__attribute__((unused)) static int addr_info(const void *p, const char **fname, const void **fbase)
{
    Dl_info di;
    int (*fn)(void *, Dl_info *) = (int (*)(void *, Dl_info *))DLSYM_DEFAULT("dladdr");     /* found by name: no import that could be missing */
    if (fn == NULL || !fn((void *)p, &di)) return 0;
    *fname = di.dli_fname; *fbase = di.dli_fbase;
    return 1;
}
#endif
#endif
#ifdef WLCP_BTHOOK_TEST
extern void *wlcp_test_chan;                /* the fake channel object of the host test */
extern void *wlcp_test_chan_sym;            /* what dlsym(RTLD_DEFAULT, channel symbol) answers in the host test */
#endif

/* The channel object the register mode lowers the threshold of must be at the address the identity table was made for: it is looked up by
 * name (dynamic symbol of btstack) and compared. Only builds that carry dlsym. Returns 1 when it is there. */
#if defined(WLCP_BTHOOK_REGISTER) || defined(WLCP_BTHOOK_PROBE)
static int chan_sym_ok(void)
{
#ifdef WLCP_BTHOOK_TEST
    return wlcp_test_chan_sym != NULL && wlcp_test_chan_sym == wlcp_test_chan;
#else
    return dlsym(RTLD_DEFAULT, "__tracing__channel_CON_BTSTACK_BTSERVICES") == (void *)(uintptr_t)A_CHAN_BTSERV;
#endif
}
#endif

/* Returns 0 when everything matches; else logs the first difference and returns 1. Each function / region is compared over its whole
 * recorded length (32 bytes for a function, the call sites and the code that reads the threshold are windows of 12..48 bytes). */
static int bt_identity(int reg)
{
    uint8_t b[48];
    unsigned i;
    if (!bt_read(A_ELF, b, 4) || memcmp(b, g_elf, 4) != 0) { blog("identity mismatch at 0x%06x (ELF magic)", A_ELF); return 1; }
    if (!bt_read(A_REGISTRAR, b, 8) || memcmp(b, g_registrar, 8) != 0) { blog("identity mismatch at 0x%06x (RFCOMM registrar)", A_REGISTRAR); return 1; }
    for (i = 0; i < sizeof g_funcs / sizeof g_funcs[0]; i++)
        if (!bt_read(g_funcs[i].addr, b, g_funcs[i].len) || memcmp(b, g_funcs[i].b, g_funcs[i].len) != 0) {
            blog("identity mismatch at 0x%06x (%s)", g_funcs[i].addr, g_funcs[i].name);
            return 1;
        }
#if defined(WLCP_BTHOOK_REGISTER) || defined(WLCP_BTHOOK_PROBE)
    if (reg) {
        for (i = 0; i < sizeof g_funcs_reg / sizeof g_funcs_reg[0]; i++)
            if (!bt_read(g_funcs_reg[i].addr, b, g_funcs_reg[i].len) || memcmp(b, g_funcs_reg[i].b, g_funcs_reg[i].len) != 0) {
                blog("identity mismatch at 0x%06x (%s)", g_funcs_reg[i].addr, g_funcs_reg[i].name);
                return 1;
            }
        if (!chan_sym_ok()) { blog("identity mismatch (the BTSERVICES channel object is not at 0x%06x)", A_CHAN_BTSERV); return 1; }
    }
#else
    (void)reg;
#endif
    return 0;
}

/* FNV-1a 64 of the whole first load segment of btstack (code, dynamic symbols, relocation tables: everything the layouts and the three
 * call sites were derived from), read through the pipe in 256 byte pieces. Slow (thousands of round trips): only from worker threads, never
 * from the constructor. Returns 0 when it equals the recorded value, else logs both values and returns 1. */
static int bt_text_check(void)
{
    uint8_t b[256];
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t a = WLCP_TEXT_ADDR, end = WLCP_TEXT_ADDR + WLCP_TEXT_LEN;
    while (a < end) {
        unsigned n = end - a > sizeof b ? (unsigned)sizeof b : end - a, i;
        if (!bt_read_n(a, b, n)) { blog("identity mismatch at 0x%06x (text segment not readable)", a); return 1; }
        for (i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
        a += n;
    }
    if (h != g_text_hash) {
        blog("identity mismatch (text segment hash 0x%08x%08x, expected 0x%08x%08x)", (unsigned)(h >> 32), (unsigned)h,
             (unsigned)(g_text_hash >> 32), (unsigned)g_text_hash);
        return 1;
    }
    blog("text segment hash ok (0x%08x%08x, %u bytes)", (unsigned)(h >> 32), (unsigned)h, (unsigned)WLCP_TEXT_LEN);
    return 0;
}

static void bt_dump_slots(unsigned n)
{
    uint8_t t[BT_SLOTS * BT_SLOT_SIZE];
    char map[BT_SLOTS * 4 + 1];
    unsigned i, j, used = 0, m = 0;
    if (!bt_read(A_SLOTS, t, 48) || !bt_read(A_SLOTS + 48, t + 48, 48)) { blog("slots #%u unreadable", n); return; }
    for (i = 0; i < BT_SLOTS; i++) {
        int u = t[i * BT_SLOT_SIZE + 13] & 1;
        used += (unsigned)u;
        map[m++] = (char)('1' + i); map[m++] = ':'; map[m++] = u ? 'U' : 'f'; map[m++] = ' ';
    }
    map[m - 1] = 0;
    blog("slots #%u in use %u/%u: %s", n, used, BT_SLOTS, map);
    for (i = 0; i < BT_SLOTS; i++) {
        char hex[BT_SLOT_SIZE * 2 + 1];
        for (j = 0; j < BT_SLOT_SIZE; j++) snprintf(hex + j * 2, 3, "%02x", t[i * BT_SLOT_SIZE + j]);
        blog("slot %u ch%u raw %s", i, i + 1, hex);
    }
}

static void *bt_thread(void *arg)
{
    sigset_t all;
    struct sched_param sp;
    int pol;
    unsigned i;
    (void)arg;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && sp.sched_priority > 5) {
        sp.sched_priority = 5;
        pthread_setschedparam(pthread_self(), pol, &sp);       /* failure is harmless */
    }
    for (i = 0; i < BT_DUMPS; i++) {
        struct timespec d;
        unsigned ms = i == 0 ? WLCP_BTHOOK_FIRST_MS : WLCP_BTHOOK_EVERY_MS;
        d.tv_sec = ms / 1000u; d.tv_nsec = (long)(ms % 1000u) * 1000000L;
        while (nanosleep(&d, &d) != 0 && errno == EINTR) {}
        if (i == 0 && bt_text_check() != 0) return NULL;      /* the whole image must be the one the table was made for before anything is trusted */
        bt_dump_slots(i + 1);
    }
    blog("slot logging finished");
    return NULL;
}

static int file_exists_(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void touch_off_(void)
{
    int fd = open(WLCP_BTHOOK_KILL2, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
}

/* Review F7: this code runs before main. If the launcher started btstack with a closed standard descriptor, a descriptor we open would
 * become 0, 1 or 2: btstack's own stderr text would then flow into our log file (past its size cap) or into the read-check pipe (a full
 * pipe blocks the writer). Every descriptor the library keeps is therefore moved above 2 (F_DUPFD from 16) and made close-on-exec; the
 * low one is closed again. A descriptor that cannot be moved is closed and reported as -1. */
static int fd_high(int fd)
{
    int n;
    if (fd < 0) return -1;
    if (fd > 2) { fcntl(fd, F_SETFD, FD_CLOEXEC); return fd; }
    n = fcntl(fd, F_DUPFD, 16);
    close(fd);
    if (n < 0) return -1;
    fcntl(n, F_SETFD, FD_CLOEXEC);
    return n;
}

#ifdef WLCP_BTHOOK_BRIDGE
/* statvfs and rename are found by name, like dladdr: no new import that the level 1.5 probe has not checked and that could be missing when
 * it is first called (lazy binding). Not found = no log. */
typedef int (*statvfs_fn)(const char *, struct statvfs *);
typedef int (*rename_fn)(const char *, const char *);
static statvfs_fn g_statvfs;
static rename_fn g_rename;

/* 1 when the log's directory exists and its filesystem has at least WLCP_BTHOOK_FLOOR_KB free; 0 otherwise (also on any error). */
static int log_floor_ok(void)
{
    static const char path[] = WLCP_BTHOOK_LOG;
    char dir[sizeof path];
    struct statvfs sv;
    unsigned i, cut = 0;
    for (i = 0; i < sizeof path; i++) { dir[i] = path[i]; if (path[i] == '/') cut = i; }
    dir[cut > 0 ? cut : 1] = 0;
    if (g_statvfs == NULL || g_statvfs(dir, &sv) != 0) return 0;
    return (unsigned long long)sv.f_bavail * (sv.f_frsize != 0 ? sv.f_frsize : sv.f_bsize) >= (unsigned long long)WLCP_BTHOOK_FLOOR_KB * 1024u;
}

/* Constructor (one thread): -1 = no log (floor, no directory, functions not found), the caller then stays passive exactly as when the open
 * fails. A file above half the cap is moved to bthook.log.1 (replacing an older one) and a fresh file is started. */
static int log_open(void)
{
    struct stat st;
#ifdef WLCP_BTHOOK_TEST
    g_statvfs = statvfs;
    g_rename = rename;
#else
    g_statvfs = (statvfs_fn)DLSYM_DEFAULT("statvfs");
    g_rename = (rename_fn)DLSYM_DEFAULT("rename");
#endif
    if (g_rename == NULL || !log_floor_ok()) return -1;
    if (stat(WLCP_BTHOOK_LOG, &st) == 0 && st.st_size > (off_t)(WLCP_BTHOOK_CAP / 2u) && g_rename(WLCP_BTHOOK_LOG, WLCP_BTHOOK_LOG ".1") != 0)
        return -1;
    return open(WLCP_BTHOOK_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
}

/* blog(), with g_logmx held: the next line would pass the cap. Floor checked again; the full file becomes bthook.log.1, a fresh one is
 * opened (above 2, close-on-exec). Any failure: logging stops for this run, nothing else changes. */
static void log_rotate(void)
{
    int fd;
    if (!log_floor_ok() || g_rename(WLCP_BTHOOK_LOG, WLCP_BTHOOK_LOG ".1") != 0) { g_log_stop = 1; return; }
    fd = fd_high(open(WLCP_BTHOOK_LOG, O_WRONLY | O_APPEND | O_CREAT | O_TRUNC, 0644));
    if (fd < 0) { g_log_stop = 1; return; }
    close(g_log);
    g_log = fd;
    g_logged = 0;
}
#endif

static int pipe_high(int p[2])
{
    if (pipe(p) != 0) { p[0] = p[1] = -1; return -1; }
    p[0] = fd_high(p[0]);
    p[1] = fd_high(p[1]);
    if (p[0] < 0 || p[1] < 0) {
        if (p[0] >= 0) close(p[0]);
        if (p[1] >= 0) close(p[1]);
        p[0] = p[1] = -1;
        return -1;
    }
    return 0;
}


/* ====================================================================================================================
 * Stage 3b: register mode (only in the WLCP_BTHOOK_REGISTER build)
 * ==================================================================================================================== */
#ifdef WLCP_BTHOOK_REGISTER

#ifndef WLCP_BTHOOK_PORT
#define WLCP_BTHOOK_PORT 57342
#endif
#ifndef WLCP_BTHOOK_DELAY_MS
#define WLCP_BTHOOK_DELAY_MS 300u        /* after the start-up trigger */
#endif
#ifndef WLCP_BTHOOK_WAIT_MS
#define WLCP_BTHOOK_WAIT_MS 600000u      /* how long the worker waits for the trigger, then gives up */
#endif
#ifndef WLCP_BTHOOK_POLL_MS
#define WLCP_BTHOOK_POLL_MS 50u
#endif
#ifndef WLCP_BTHOOK_RETRY_MS
#define WLCP_BTHOOK_RETRY_MS 1000u       /* daemon connect retry while the RFCOMM channel is open */
#endif

#ifndef WLCP_BTHOOK_ACCEPT
#define WLCP_BTHOOK_ACCEPT "/mnt/persist/wlcp/BT_ACCEPT_NO_DAEMON"   /* level 2b only: accept the phone's RFCOMM open although no daemon is behind it */
#endif
#define RF_CHANNEL_MIN 1u                /* RFCOMM server channels; the stack picks the lowest free one: 4 after a unit start, 5 seen in the */
#define RF_CHANNEL_MAX 30u               /* car after btstack was restarted by a chip reset (2026-12-23). The SDP record carries the real one. */
#define RF_FRAME       0x13abu           /* RfChannel.maxFrameSize, as both stock callers */
#define RF_CREDIT      7u                /* as the HFP caller */
#define RING_SIZE      16384u
#define NPKT           4u
#define PKT_BUF        1008u
/* sizeof(BtPacket) in this btstack is 0x64 (review F1): the mux initialises its own 20 packets with stride 0x64 (0x202ccc) and the RFCOMM
 * frame builder 0x20b278 writes INTO the caller's packet up to pkt+0x62 (headers 0x5e..0x62, headerLen +0x45, FCS +0x46, tail pointer +0x18,
 * tail length +0x1c). Every packet we own therefore gets PKT_SIZE = 0x80 bytes, zeroed before each use, in a pool with guard bytes. */
#define PKT_STACK_SIZE 0x64u
#ifdef WLCP_BTHOOK_TEST_PKT_SIZE         /* mutation test only: a pool that is too small, to prove the host test notices */
#define PKT_SIZE       WLCP_BTHOOK_TEST_PKT_SIZE
#else
#define PKT_SIZE       0x80u
typedef char pkt_size_check[(PKT_SIZE >= PKT_STACK_SIZE && PKT_SIZE % 8u == 0) ? 1 : -1];
#endif
#define POOL_GUARD     16u
#define POOL_FILL      0xa5

/* ---- btstack addresses (btstack-addresses.md / bthook-3b-contracts.md) ---- */
#define CHAN_THRESHOLD  0x38u            /* short, "log if threshold <= level" */
/* return addresses (call site + 4) of the three logCV calls in startBtStack: Primary DID registered / failed / disabled */

/* The btstack functions as a table; the host test points it at fakes. All are called from the worker thread only, except
 * advance_credit / respond which the RFCOMM callback calls (the stock callbacks do the same, the stack lock is recursive). */
typedef struct {
    uint32_t (*reg_server)(void *chan, void *svc, uint32_t credit);
    uint32_t (*dereg_server)(void *chan, void *svc);
    uint32_t (*respond)(void *chan, uint32_t accept);
    uint32_t (*advance_credit)(void *chan, uint32_t n);
    uint32_t (*send_data)(void *chan, void *pkt);
    uint32_t (*frame_size)(void *chan);
    uint32_t (*sdp_add)(void *rec);
    uint32_t (*sdp_remove)(void *rec);
} bt_api;

#ifdef WLCP_BTHOOK_TEST
extern bt_api wlcp_test_api;
extern void *wlcp_test_real_logcv;
extern void *wlcp_test_real_ctor;
#define API (&wlcp_test_api)
#define CHAN_BTSERV ((void *)wlcp_test_chan)
#else
static const bt_api g_api = {
    (uint32_t (*)(void *, void *, uint32_t))(uintptr_t)A_RF_REGISTER,
    (uint32_t (*)(void *, void *))(uintptr_t)A_RF_DEREGISTER,
    (uint32_t (*)(void *, uint32_t))(uintptr_t)A_RF_RESPOND,
    (uint32_t (*)(void *, uint32_t))(uintptr_t)A_RF_ADVCREDIT,
    (uint32_t (*)(void *, void *))(uintptr_t)A_RF_SEND,
    (uint32_t (*)(void *))(uintptr_t)A_RF_FRAMESIZE,
    (uint32_t (*)(void *))(uintptr_t)A_SDP_ADD,
    (uint32_t (*)(void *))(uintptr_t)A_SDP_REMOVE,
};
#define API (&g_api)
#define CHAN_BTSERV ((void *)(uintptr_t)A_CHAN_BTSERV)
#endif
/* RF_CloseChannel is in the identity table only: the bridge itself never closes the RFCOMM channel (the phone does); only the client open
 * mode and the BT release of libwlcp_bthook_bridge.so call it, through their own table (bt_capi). */

/* ---- 32-bit pointer fields in btstack structures. On the unit a pointer is the u32; on the 64-bit host test a small handle table. ---- */
#if UINTPTR_MAX == 0xffffffffu
#define P2U(p) ((uint32_t)(uintptr_t)(p))
#define U2P(u) ((void *)(uintptr_t)(u))
#else
static const void *g_ptab[64];
static volatile unsigned g_pn;
static uint32_t P2U(const void *p)
{
    unsigned i;
    if (p == NULL) return 0;
    for (i = 0; i < g_pn; i++) if (g_ptab[i] == p) return i + 1;
    if (g_pn >= 64) return 0;
    g_ptab[g_pn] = p;
    return ++g_pn;
}
static void *U2P(uint32_t u) { return u != 0 && u <= g_pn ? (void *)g_ptab[u - 1] : NULL; }
uint32_t wlcp_test_p2u(const void *p) { return P2U(p); }
void *wlcp_test_u2p(uint32_t u) { return U2P(u); }
#endif

static void w16(uint8_t *p, unsigned o, unsigned v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, unsigned o, uint32_t v) { w16(p, o, v & 0xffffu); w16(p, o + 2, v >> 16); }
static unsigned r16(const uint8_t *p, unsigned o) { return (unsigned)p[o] | ((unsigned)p[o + 1] << 8); }
static uint32_t r32(const uint8_t *p, unsigned o) { return r16(p, o) | ((uint32_t)r16(p, o + 2) << 16); }

/* ---- interposers: logCV (start-up trigger) and tracing::Channel::Channel (threshold) ---- */
typedef void *(*ctor_fn)(void *, const void *, uint32_t, uint32_t);
#ifdef WLCP_BTHOOK_TEST
typedef uint32_t (*logcv_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                             uint32_t, uint32_t);
#define TS_LINKAGE static
#else
#define TS_LINKAGE __attribute__((visibility("hidden"), used))
#endif
static ctor_fn g_real_ctor;
static int16_t g_thresh_orig;                     /* the threshold the channel was constructed with (7) */
static volatile int g_thresh_lowered;             /* we wrote 1 and have not put it back yet */
#ifdef WLCP_BTHOOK_TEST
static volatile int g_fatal;                      /* host test: fatal_unresolved() counts instead of ending the process */
int wlcp_test_fatal(void) { return g_fatal; }
#endif

/* State shared with the logCV thunk (ARM assembly below). The layout is fixed: the thunk addresses the words by offset. */
struct thunk_state {
    void *real;                         /* +0  real logCV, NULL until resolved */
    uint32_t pad;                       /* +4  unused */
    volatile uint32_t site[3];          /* +8, +12, +16: non-zero once the call site "Primary DID registered" / "failed" / "disabled" ran */
};
TS_LINKAGE struct thunk_state wlcp_thunk_state;
#if UINTPTR_MAX == 0xffffffffu          /* the thunk is 32-bit ARM only */
typedef char ts_layout_check[(__builtin_offsetof(struct thunk_state, site) == 8 && sizeof(struct thunk_state) == 20) ? 1 : -1];
#endif

/* 0, or 1..3 = the first of the three start-up call sites that ran; only counted when the hook is armed (the armed check is done
 * here, on the worker side, not in the thunk: the thunk has no spare register to load the flag with). */
static int trig_seen(void)
{
    int i;
    if (!g_armed) return 0;
    for (i = 0; i < 3; i++) if (wlcp_thunk_state.site[i] != 0) return i + 1;
    return 0;
}

/* ---- the real functions behind the interposers (review F5) ----
 * dlsym(RTLD_NEXT) from a preloaded library has never been run on this unit. What must never happen: a NULL "real" (the constructor
 * interposer cannot build the channel without it) or the library's OWN symbol (the thunk would jump to itself, the constructor interposer
 * would recurse before main). Both resolved in the library constructor, before btstack builds any channel; an answer equal to one of our
 * own two interposers counts as "not resolved". See wlcp_resolve_all() for what happens then. */
#ifdef WLCP_BTHOOK_TEST
uint32_t wlcp_logcv_impl(uintptr_t ra, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7,
                         uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11);
void *wlcp_ctor_impl(void *self, const void *name, uint32_t level, uint32_t flags);
static void *self_logcv(void) { return (void *)wlcp_logcv_impl; }
static void *self_ctor(void) { return (void *)wlcp_ctor_impl; }
#else
extern void *wlcp_self_logcv(void);                              /* ARM assembly, logcv_thunk.h */
extern void *wlcp_self_ctor(void);
static void *self_logcv(void) { return wlcp_self_logcv(); }
static void *self_ctor(void) { return wlcp_self_ctor(); }
#endif
static volatile unsigned g_resolve_self;                         /* bit 0: logCV resolved to our thunk, bit 1: constructor resolved to ours */

static void resolve_real(void)
{
    void *l = wlcp_thunk_state.real;
    void *c = (void *)g_real_ctor;
    if (l == NULL) l = DLSYM_NEXT(SYM_LOGCV);
    if (c == NULL) c = DLSYM_NEXT(SYM_CTOR);
    if (l != NULL && l == self_logcv()) { l = NULL; g_resolve_self |= 1u; }
    if (c != NULL && c == self_ctor()) { c = NULL; g_resolve_self |= 2u; }
    if (wlcp_thunk_state.real == NULL) wlcp_thunk_state.real = l;
    if (g_real_ctor == NULL) g_real_ctor = (ctor_fn)c;
}

/* One line that survives without the log being open (the constructor has not looked at the kill switches or the mode yet), then the
 * process ends BEFORE main with exit status 70: without the real constructor the 71 static trace channels cannot be built correctly, and
 * no code path can hand them to anybody else. The wrapper's crash guard (bt-pending, "second hooked start in this boot") then runs the
 * factory btstack at the next start. _exit: no core file, no atexit handlers, no stdio. */
static void fatal_unresolved(const char *why)
{
    char line[200];
    int fd, n;
    n = snprintf(line, sizeof line, "[%llu] FATAL: %s: the library cannot pass the tracing calls on, ending btstack before it starts\n",
                 (unsigned long long)now_ms(), why);
    fd = open(WLCP_BTHOOK_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd >= 0) { ssize_t w = write(fd, line, (size_t)n); (void)w; close(fd); }
#ifdef WLCP_BTHOOK_TEST
    g_fatal++;
    return;
#else
    _exit(70);
#endif
}

/* Resolve both real symbols now (library constructor). Returns 0 when both are usable; else ends the process (see fatal_unresolved). */
#ifndef WLCP_BTHOOK_BRIDGE            /* the bridge library judges the answer itself, see wlcp_bthook_init() */
static int wlcp_resolve_all(void)
{
    resolve_real();
    if (wlcp_thunk_state.real != NULL && g_real_ctor != NULL) return 0;
    fatal_unresolved(g_resolve_self ? "dlsym(RTLD_NEXT) answered with the library's own interposer"
                                    : "dlsym(RTLD_NEXT) cannot find the real tracing::Channel::logCV / constructor");
    return 1;
}
#endif

#ifdef WLCP_BTHOOK_TEST
#define IMPL_LINKAGE
/* Host-test stand-in for the thunk (the thunk itself is ARM assembly and is verified by disassembly only, see README): same
 * observable behaviour, fixed 12 word forwarding is fine here because the test calls it with exactly 12 words. */
IMPL_LINKAGE uint32_t wlcp_logcv_impl(uintptr_t ra, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5,
                                      uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11)
{
    if (ra == RA_DID_OK) wlcp_thunk_state.site[0] = 1;
    else if (ra == RA_DID_FAIL) wlcp_thunk_state.site[1] = 1;
    else if (ra == RA_DID_OFF) wlcp_thunk_state.site[2] = 1;
    if (wlcp_thunk_state.real == NULL) resolve_real();
    if (wlcp_thunk_state.real == NULL) return 0;
    return ((logcv_fn)wlcp_thunk_state.real)(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11);
}
#else
#define IMPL_LINKAGE static
/* Lazy resolver for the thunk's slow path (real pointer still NULL): called with the thunk's argument registers saved. */
__attribute__((visibility("hidden"), used)) void *wlcp_resolve_real(void)
{
    resolve_real();
    return wlcp_thunk_state.real;
}
#include "logcv_thunk.h"          /* the two interposers as ARM assembly (also assembled by test/thunk_arm_test.sh) */
#endif

IMPL_LINKAGE void *wlcp_ctor_impl(void *self, const void *name, uint32_t level, uint32_t flags)
{
    void *r;
    if (g_real_ctor == NULL) resolve_real();
    if (g_real_ctor == NULL) { fatal_unresolved("the tracing::Channel constructor has no real function behind it"); return self; }
    r = g_real_ctor(self, name, level, flags);
    if (g_armed && self == CHAN_BTSERV) {
        volatile int16_t *t = (volatile int16_t *)((uint8_t *)self + CHAN_THRESHOLD);
        int16_t cur = *t;
        if (cur > 1) { g_thresh_orig = cur; g_thresh_lowered = 1; *t = 1; }     /* one aligned 16-bit store; undone by thresh_restore() */
    }
    return r;
}

/* Review F4: the lowered threshold makes every message of level >= 1 on that channel call logCV for the whole life of the process, which
 * no production unit has ever run. It is only needed until the start-up trigger has fired: the worker puts the original value back as soon
 * as the trigger was seen, when it gives up waiting, and on every other way out. */
static void thresh_restore(void)
{
    volatile int16_t *t;
    if (!g_thresh_lowered) return;
    g_thresh_lowered = 0;
    t = (volatile int16_t *)((uint8_t *)CHAN_BTSERV + CHAN_THRESHOLD);
    if (*t == 1) { *t = g_thresh_orig; blog("trace threshold of the BTSERVICES channel put back to %d", (int)g_thresh_orig); }
    else blog("trace threshold is %d, not the value we set: left alone", (int)*t);
}

#ifndef WLCP_BTHOOK_TEST
/* the exported constructor interposer is a one instruction tail jump (logcv_thunk.h) into this hidden C function */
__attribute__((visibility("hidden"), used)) void *wlcp_ctor_c(void *self, const void *name, uint32_t level, uint32_t flags)
{
    return wlcp_ctor_impl(self, name, level, flags);
}
#endif

/* ---- static data handed to the stack: permanent, zero-initialised or initialised, writable (.data / .bss), never const, never stack ---- */
static uint8_t g_chan[0x100] __attribute__((aligned(8)));   /* RfChannel, sizeof expected 0xb0 */
static uint8_t g_svc[8] __attribute__((aligned(8)));        /* RfService: byte 0 = serviceId, written back by the stack */

static uint8_t g_rec1[0x40] __attribute__((aligned(8)));    /* SdpRecord, sizeof >= 0x22 */
static uint8_t g_rec2[0x40] __attribute__((aligned(8)));
static uint8_t g_attr1[8 * 12] __attribute__((aligned(8))); /* SdpAttribute[5] (+ spare) */
static uint8_t g_attr2[8 * 12] __attribute__((aligned(8)));

/* record 1: iAP2 accessory, 00000000-DECA-FADE-DECA-DEAFDECACAFF, RFCOMM channel byte patched at pdl[13] */
static uint8_t g_v1_uuid[19] = { 0x35, 0x11, 0x1c, 0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff };
static uint8_t g_v1_pdl[14] = { 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x04 };
static uint8_t g_v1_browse[5] = { 0x35, 0x03, 0x19, 0x10, 0x02 };
static uint8_t g_v1_lang[11] = { 0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00 };
static uint8_t g_v1_name[15] = { 0x25, 0x0d, 'W', 'i', 'r', 'e', 'l', 'e', 's', 's', ' ', 'i', 'A', 'P', 0x00 };
/* record 2: CarPlay, EC884348-CD41-40A2-9727-575D50BF1FD3 */
static uint8_t g_v2_uuid[19] = { 0x35, 0x11, 0x1c, 0xec, 0x88, 0x43, 0x48, 0xcd, 0x41, 0x40, 0xa2, 0x97, 0x27, 0x57, 0x5d, 0x50, 0xbf, 0x1f, 0xd3 };
static uint8_t g_v2_browse[5] = { 0x35, 0x03, 0x19, 0x10, 0x02 };
static uint8_t g_v2_lang[11] = { 0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00 };
static uint8_t g_v2_name[19] = { 0x25, 0x11, 'W', 'i', 'r', 'e', 'l', 'e', 's', 's', ' ', 'C', 'a', 'r', 'P', 'l', 'a', 'y', 0x00 };

static void put_attr(uint8_t *tab, unsigned i, unsigned id, unsigned len, uint8_t *val)
{
    w16(tab, i * 12, id);
    w16(tab, i * 12 + 2, len);
    w32(tab, i * 12 + 4, P2U(val));
    w16(tab, i * 12 + 8, 0);
    w16(tab, i * 12 + 10, 0);
}

static void build_records(unsigned channel)
{
    memset(g_rec1, 0, sizeof g_rec1);
    memset(g_rec2, 0, sizeof g_rec2);
    memset(g_attr1, 0, sizeof g_attr1);
    memset(g_attr2, 0, sizeof g_attr2);
    g_v1_pdl[13] = (uint8_t)channel;
    put_attr(g_attr1, 0, 0x0001, sizeof g_v1_uuid, g_v1_uuid);
    put_attr(g_attr1, 1, 0x0004, sizeof g_v1_pdl, g_v1_pdl);
    put_attr(g_attr1, 2, 0x0005, sizeof g_v1_browse, g_v1_browse);
    put_attr(g_attr1, 3, 0x0006, sizeof g_v1_lang, g_v1_lang);
    put_attr(g_attr1, 4, 0x0100, sizeof g_v1_name, g_v1_name);
    g_rec1[8] = 5;
    w32(g_rec1, 0xc, P2U(g_attr1));
    w32(g_rec1, 0x10, 0);                     /* classOfDevice 0: leave the CoD alone */
    put_attr(g_attr2, 0, 0x0001, sizeof g_v2_uuid, g_v2_uuid);
    put_attr(g_attr2, 1, 0x0005, sizeof g_v2_browse, g_v2_browse);
    put_attr(g_attr2, 2, 0x0006, sizeof g_v2_lang, g_v2_lang);
    put_attr(g_attr2, 3, 0x0100, sizeof g_v2_name, g_v2_name);
    g_rec2[8] = 4;
    w32(g_rec2, 0xc, P2U(g_attr2));
    w32(g_rec2, 0x10, 0);
}

/* ---- bridge state ---- */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;   /* protects ring, packet pool flags and g_open / g_pend / g_pend_since; never held across a call into btstack or a socket call */
static uint8_t g_ring[RING_SIZE];
static uint32_t g_rhead, g_rtail;                          /* monotonic byte counts */
static struct {
    uint8_t lo[POOL_GUARD];
    uint8_t pkt[NPKT][PKT_SIZE];
    uint8_t hi[POOL_GUARD];
} g_pool __attribute__((aligned(8)));                      /* the BtPackets: the stack writes into them (see PKT_SIZE) */
#define g_pkt g_pool.pkt
static volatile int g_tx_dead;                             /* the pool was found overwritten: nothing is sent any more */
static uint8_t g_pbuf[NPKT][PKT_BUF];
static int g_pbusy[NPKT];
static volatile int g_open;                                /* RFCOMM channel open (event 2 .. 4) */
static volatile int g_pend;                                /* open indication accepted (or being decided by the worker), not yet open */
static volatile int g_ind;                                 /* bridge mode: an open indication waits for the worker's daemon check (review F6) */
static volatile uint64_t g_pend_since;                     /* monotonic ms of that indication */
static int g_allow_nodaemon;                               /* level 2b only: the config marker WLCP_BTHOOK_ACCEPT existed at registration */
static volatile unsigned g_gen;                            /* ring generation: bumped whenever the ring is reset (review F12) */
static volatile int g_sock_up;                             /* worker: daemon socket connected */
static int g_sock = -1;                                    /* worker only */
static int g_wake[2] = { -1, -1 };
static unsigned g_port = WLCP_BTHOOK_PORT;
static unsigned g_wait_ms = WLCP_BTHOOK_WAIT_MS;           /* how long the worker waits for the start-up trigger */
static volatile unsigned g_cnt_rx_frames, g_cnt_rx_bytes, g_cnt_rx_drop_frames, g_cnt_rx_drop_bytes, g_cnt_credit_err;
static volatile unsigned g_cnt_tx_pkts, g_cnt_tx_bytes, g_cnt_tx_err, g_cnt_cb_events;
static volatile unsigned g_cnt_credits;
#ifdef WLCP_BTHOOK_BRIDGE
/* the channel the bridge moves data on: the server channel g_chan, or g_cchan while our own (client) channel is open. Only ever g_chan when
 * the client open mode is off. Written under g_mx (callback) or by the worker while nothing is open. */
static uint8_t g_cchan[0x100] __attribute__((aligned(8)));   /* RfChannel of the client open mode, separate from the registered server channel */
static uint8_t *volatile g_bchan = g_chan;
#define BCHAN ((void *)g_bchan)
static volatile int g_cl_busy;                             /* client attempt running (SDP .. open): the worker keeps the daemon socket */
static volatile unsigned g_srv_open_n;                     /* opens (event 2) of the server channel g_chan: the BT release acts once per open */
#else
#define BCHAN g_chan
#endif

#ifdef WLCP_BTHOOK_TEST
void wlcp_test_set_port(unsigned p) { g_port = p; }
void wlcp_test_set_wait(unsigned ms) { g_wait_ms = ms; }
unsigned wlcp_test_stat(int i)
{
    switch (i) {
    case 0: return g_cnt_rx_frames;      case 1: return g_cnt_rx_bytes;
    case 2: return g_cnt_rx_drop_frames; case 3: return g_cnt_rx_drop_bytes;
    case 4: return g_cnt_tx_pkts;        case 5: return g_cnt_tx_bytes;
    case 6: return g_cnt_tx_err;         case 7: return g_cnt_credits;
    case 8: return (unsigned)g_open;     case 9: return (unsigned)g_sock_up;
    case 10: return (unsigned)g_armed;   case 11: return (unsigned)trig_seen();
    case 12: return g_cnt_credit_err;
    case 13: return (unsigned)(g_rhead - g_rtail);
    case 14: return (unsigned)(g_pend | g_open << 1);
    default: return 0;
    }
}
uint8_t *wlcp_test_chan_mem(void) { return g_chan; }
uint8_t *wlcp_test_svc_mem(void) { return g_svc; }
uint8_t *wlcp_test_rec_mem(int i) { return i == 1 ? g_rec1 : g_rec2; }
uint8_t *wlcp_test_pkt(int i) { return g_pkt[i]; }
int wlcp_test_wakefd(int i) { return g_wake[i]; }
unsigned wlcp_test_pkt_size(void) { return PKT_SIZE; }
uint8_t *wlcp_test_pool_lo(void) { return g_pool.lo; }
uint8_t *wlcp_test_pool_hi(void) { return g_pool.hi; }
#endif

static void wake(void)
{
    if (g_wake[1] >= 0) { ssize_t n = write(g_wake[1], "x", 1); (void)n; }
}

#ifdef WLCP_BTHOOK_BRIDGE
/* ---- RFCOMM callback helpers (stack thread) ---- */
/* DATA_IND: credit first (always, also when the data is dropped), then the bytes go into the ring if this channel is the bridged one */
static void rx_data(void *chan, const uint8_t *p, int bridged)
{
    unsigned len = r16(p, 8);
    const uint8_t *d = (const uint8_t *)U2P(r32(p, 0xc));
    uint32_t rc = API->advance_credit(chan, 1);
    g_cnt_credits++;
    if (rc != 0 && g_cnt_credit_err++ < 3) blog("RF_AdvanceCredit rc=%u", (unsigned)rc);
    if (d == NULL || len == 0) return;
    if (g_sock_up && g_open && bridged) {
        int stored = 0;
        pthread_mutex_lock(&g_mx);
        if (RING_SIZE - (g_rhead - g_rtail) >= len) {
            unsigned i;
            for (i = 0; i < len; i++) g_ring[(g_rhead + i) % RING_SIZE] = d[i];
            g_rhead += len;
            stored = 1;
        }
        pthread_mutex_unlock(&g_mx);
        if (stored) { g_cnt_rx_frames++; g_cnt_rx_bytes += len; wake(); return; }
    }
    g_cnt_rx_drop_frames++;
    g_cnt_rx_drop_bytes += len;
}

/* PACKET_HANDLED: the packet is ours again */
static void pkt_handled(const uint8_t *p)
{
    uint8_t *pk = (uint8_t *)U2P(r32(p, 0xc));
    unsigned i;
    pthread_mutex_lock(&g_mx);
    for (i = 0; i < NPKT; i++)
        if (pk == g_pkt[i]) { w16(pk, 0xe, r16(pk, 0xe) & ~1u); g_pbusy[i] = 0; }
    pthread_mutex_unlock(&g_mx);
    wake();
}

/* ====================================================================================================================
 * Client open (README "Client open"): the library opens the phone's iAP2 RFCOMM channel itself when the link of the last iAP2 phone is up
 * and the phone opened nothing within 2 s. Only in libwlcp_bthook_bridge.so, mode bridge, and only when BT_CLIENT_ON exists at library start.
 * Off: none of the functions below runs, no btstack function beyond the bridge's is called, g_bchan stays g_chan.
 * ==================================================================================================================== */
#ifndef WLCP_BTHOOK_CLIENT_ON
#define WLCP_BTHOOK_CLIENT_ON "/mnt/persist/wlcp/BT_CLIENT_ON"     /* switch, read at library start (and before every attempt) */
#endif
#ifndef WLCP_BTHOOK_LASTPHONE
#define WLCP_BTHOOK_LASTPHONE "/mnt/persist/wlcp/bt-last-phone"    /* BD_ADDR of the last phone that opened its own iAP2 channel, 0600 */
#endif
#ifndef WLCP_BTHOOK_CGUARD
#define WLCP_BTHOOK_CGUARD "/ramdisk/wlcp/bt-client-trying"        /* exists while an attempt runs; present at start: client mode off */
#endif
#ifndef WLCP_BTHOOK_CL_DELAY_MS
#define WLCP_BTHOOK_CL_DELAY_MS 2000u     /* link of the phone up this long, and the phone opened nothing: our attempt (V5-7: was 4000) */
#endif
#ifndef WLCP_BTHOOK_CL_RETRY_MS
#define WLCP_BTHOOK_CL_RETRY_MS 5000u     /* after a failed attempt */
#endif
#ifndef WLCP_BTHOOK_CL_TIMEOUT_MS
#define WLCP_BTHOOK_CL_TIMEOUT_MS 12000u  /* SDP + open must be done within this, else the attempt is given up */
#endif
#ifndef WLCP_BTHOOK_CL_BLOCK_MS
#define WLCP_BTHOOK_CL_BLOCK_MS 30000u    /* the phone said it has no iAP2 service: no attempt for this long */
#endif
#ifndef WLCP_BTHOOK_CL_TICK_MS
#define WLCP_BTHOOK_CL_TICK_MS 500u       /* how often the worker looks at the remote device table */
#endif
#define CL_TRIES       3u                 /* attempts per link-up of the phone */
#define CL_STUCK_MS    60000u             /* an outstanding SDP token / close for this long: one log line */

/* ---- btstack addresses and layouts of the client mode (all checked: bthook_ids_client.h, README "Client open") ---- */
#define RDEV_TAB        (A_BT + 0x360u)   /* BtRemoteDevice[4], stride 0x234 (remote device lookup 0x1d9b68) */
#define RDEV_N          4u
#define RDEV_SIZE       0x234u
#define RDEV_ADDR       0x13u             /* BD_ADDR, 6 bytes, as the stack keeps it */
#define RDEV_STATE      0x26u             /* 0 free, 3 connected (ME_CreateLink 0x1dd4f4/0x1dd51c, SDP_Query 0x1d0d68), > 3 being torn down */
#define RDEV_CONNECTED  3u
#define RDEV_READ       0x28u
/* SdpQueryToken (from SDP_Query 0x1d0c20, the dispatcher 0x1cfdf0 and the stock clients SimClient 0x24ae5c/0x24b578 and HF 0x246eb0) */
#define TOK_RM          0x08u             /* BtRemoteDevice* */
#define TOK_TYPE        0x0cu             /* 6 = service search attribute request (as SimClient and HF) */
#define TOK_PARMS       0x10u
#define TOK_PLEN        0x14u
#define TOK_CB          0x18u             /* callback(event): event type byte +0, token +8 */
#define TOK_ATTR        0x36u             /* parse: attribute id (4 = ProtocolDescriptorList) */
#define TOK_UUID        0x38u             /* parse: UUID to find in it (3 = RFCOMM) */
#define TOK_MODE        0x3au
#define TOK_TOTLEN      0x3cu             /* parse result: total value length (u32) */
#define TOK_AVAIL       0x40u             /* parse result: available value length (u16) */
#define TOK_VALUE       0x44u             /* parse result: pointer to the value */
#define SDEV_RSP        0x46u             /* SDP result events: response, error response, failed (link gone, ...) */

typedef struct {
    uint32_t (*sdp_query)(void *tok, uint32_t mode);
    uint32_t (*sdp_parse)(void *tok);
    uint32_t (*rf_open_client)(void *rm, uint32_t server_id, void *chan, uint32_t credit);
    uint32_t (*rf_close)(void *chan);
} bt_capi;

static const bt_func g_funcs_client[] = {   /* functions, code windows and literal words the client mode relies on */
#include "bthook_ids_client.h"
};

#ifdef WLCP_BTHOOK_TEST
extern bt_capi wlcp_test_capi;
extern void *wlcp_test_bt_sym;              /* what dlsym(RTLD_DEFAULT, "bt") answers in the host test */
extern uint32_t wlcp_test_addr(const void *p);
#define CAPI (&wlcp_test_capi)
#define RM_PTR(a) ((void *)(uintptr_t)wlcp_test_ptr(a))
#define RM_ADDR(p) wlcp_test_addr(p)
#else
static const bt_capi g_capi = {
    (uint32_t (*)(void *, uint32_t))(uintptr_t)A_SDP_QUERY,
    (uint32_t (*)(void *))(uintptr_t)A_SDP_PARSE,
    (uint32_t (*)(void *, uint32_t, void *, uint32_t))(uintptr_t)A_RF_OPENCLIENT,
    (uint32_t (*)(void *))(uintptr_t)A_RF_CLOSE,
};
#define CAPI (&g_capi)
#define RM_PTR(a) ((void *)(uintptr_t)(a))
#define RM_ADDR(p) ((uint32_t)(uintptr_t)(p))
#endif

enum { CL_IDLE = 0, CL_SDP, CL_SDP_DONE, CL_RFOPEN, CL_OPEN, CL_CLOSING, CL_STALE, CL_DEAD };
enum { CLR_ERR = 0, CLR_OK, CLR_NOSERVICE, CLR_CONT };
static volatile int g_client;               /* client open mode on (BT_CLIENT_ON, identity ok) */
static volatile int g_cl_state;             /* CL_*: changed under g_mx, by the worker and by the two callbacks */
static volatile int g_cl_close_req;         /* callback -> worker: our channel opened although it must not stay open: close it */
static volatile int g_cl_res;               /* SDP callback -> worker: CLR_*, channel, event, parse return code */
static volatile unsigned g_cl_ch, g_cl_ev, g_cl_prc, g_cl_reason, g_cl_nopen;
static volatile uint32_t g_srv_rm;          /* remote device of the phone that opened our server channel (event 2, parms +0xc) */
static volatile int g_learn;                /* worker: store that phone as the last iAP2 phone */
static uint8_t g_tok[0x100] __attribute__((aligned(8)));     /* SdpQueryToken, sizeof <= 0xb0 (SimClient: token at +0x138, next field +0x1e8) */
/* ServiceSearchAttributeRequest parameters: pattern { UUID128 00000000-DECA-FADE-DECA-DEAFDECACAFE } (the phone's iAP2 service, our record is
 * ...CAFF), at most 100 bytes of attributes (as SimClient), attribute id list { 0x0004 } */
static uint8_t g_cq[26] = { 0x35, 0x11, 0x1c, 0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xfe,
                            0x00, 0x64, 0x35, 0x03, 0x09, 0x00, 0x04 };
static uint8_t g_last[6];                   /* the phone the client mode works for now (stack byte order): the stored one or a candidate */
static volatile int g_have_last;
static uint8_t g_st[6];                     /* the stored last iAP2 phone (bt-last-phone) */
static int g_have_st;
/* new phones (issue #11): when the stored phone is not connected (or none is stored), the only connected device is tried as an iAP2 phone
 * (a candidate, in g_last, in memory only). It is stored once an iAP2 channel to it opens (ours or the phone's); it is dropped when its link
 * goes down, and a device that answers "no iAP2 service" is not tried again until btstack restarts (g_rej, the last REJ_N of them). The
 * phone of the client mode changes only while no attempt, channel or daemon connection exists, so g_last never changes during an attempt.
 * So a first pairing, a new phone and the owner's phone after a passenger's all get our channel when they are the only connected device.
 * Worker only. */
#define REJ_N 4
static int g_cand;
static uint8_t g_rej[REJ_N][6];
static unsigned g_nrej;

/* the phone in the log: never the address, a 16-bit FNV-1a of it */
static unsigned phone_id(const uint8_t *a)
{
    uint32_t h = 0x811c9dc5u;
    unsigned i;
    for (i = 0; i < 6; i++) { h ^= a[i]; h *= 0x01000193u; }
    return (unsigned)((h ^ (h >> 16)) & 0xffffu);
}

/* our client channel's events (stack thread, short mutex only) */
static void cl_rf_cb(void *chan, const uint8_t *p)
{
    unsigned ev = p[0];
    switch (ev) {
    case 2: {                                                   /* OPEN */
        int opened = 0;
        pthread_mutex_lock(&g_mx);
        if (g_cl_state == CL_RFOPEN && !g_open && !g_pend && !g_ind) {
            g_rhead = g_rtail = 0;
            g_gen++;
            g_bchan = g_cchan;
            g_open = 1;
            g_cl_state = CL_OPEN;
            g_cl_nopen++;
            opened = 1;
        } else {                                                /* the phone opened its own meanwhile, or we gave up: it must go again */
            if (g_cl_state != CL_IDLE && g_cl_state != CL_DEAD) g_cl_state = CL_CLOSING;
            g_cl_close_req = 1;
        }
        pthread_mutex_unlock(&g_mx);
        if (opened) blog("client: rfcomm open (our channel)");
        else blog("client: our channel opened, but a phone connection exists or the attempt was given up: it is closed again");
        wake();
        break;
    }
    case 4: {                                                   /* CLOSED (also: the open failed) */
        int st;
        pthread_mutex_lock(&g_mx);
        st = g_cl_state;
        if ((st == CL_OPEN || st == CL_CLOSING) && g_bchan == g_cchan) { g_open = 0; g_bchan = g_chan; }   /* (CLOSING: a BT release of our open channel) */
        if (st == CL_OPEN || st == CL_RFOPEN || st == CL_CLOSING) g_cl_state = CL_IDLE;
        g_cl_reason = r16(p, 4);
        g_cl_close_req = 0;
        pthread_mutex_unlock(&g_mx);
        blog("client: rfcomm closed, reason %u (%s)", r16(p, 4), st == CL_OPEN ? "was open" : st == CL_RFOPEN ? "the open failed" :
             st == CL_CLOSING ? "closed as asked" : "unexpected");
        wake();
        break;
    }
    case 5:
        rx_data(chan, p, g_bchan == g_cchan && g_cl_state == CL_OPEN);
        break;
    case 6:
        pkt_handled(p);
        break;
    default:                                                    /* 1 never comes for a client channel; 3 and others: ignored */
        break;
    }
}

/* SDP result (stack thread, under the stack's recursive lock, like the stock clients). The result buffer is valid only here: the RFCOMM
 * channel is taken out with SDP_ParseAttributes exactly as SimClient does (attribute 4, UUID 3, a one-byte value) and handed to the worker. */
static void sdp_cb(const uint8_t *ev)
{
    unsigned t = ev[0], ch = 0, prc = 0xffffu;
    uint8_t *tok = (uint8_t *)U2P(r32(ev, 8));
    int res = CLR_ERR, st;
    if (tok != g_tok) { blog("client: SDP callback for a token that is not ours, ignored"); return; }
    if (g_cl_state == CL_SDP && t == SDEV_RSP) {
        w16(tok, TOK_ATTR, 4);
        w16(tok, TOK_UUID, 3);
        tok[TOK_MODE] = 0;
        prc = CAPI->sdp_parse(tok);
        if (prc == 0 && r32(tok, TOK_TOTLEN) == 1 && r16(tok, TOK_AVAIL) == 1) {
            const uint8_t *v = (const uint8_t *)U2P(r32(tok, TOK_VALUE));
            if (v != NULL) { ch = v[0]; res = ch >= 1 && ch <= 30 ? CLR_OK : CLR_ERR; }
        } else if (prc == 1) res = CLR_NOSERVICE;            /* the whole answer parsed, attribute 4 with UUID 3 not in it (0x1d0418: starts as 1) */
        else if (prc == 0x18) res = CLR_CONT;                /* continuation state in the answer (0x1d0a68): more parts would need SDP_Query(token, 1) */
    }
    pthread_mutex_lock(&g_mx);
    st = g_cl_state;
    if (st == CL_SDP) { g_cl_res = res; g_cl_ch = ch; g_cl_ev = t; g_cl_prc = prc; g_cl_state = CL_SDP_DONE; }
    else if (st == CL_STALE) g_cl_state = CL_IDLE;
    pthread_mutex_unlock(&g_mx);
    if (st == CL_SDP) blog("client: SDP answer, event 0x%02x, SDP_ParseAttributes rc=%u, %s %u", t, prc,
                           res == CLR_OK ? "phone's iAP2 RFCOMM channel" : res == CLR_NOSERVICE ? "no iAP2 service, value" :
                           res == CLR_CONT ? "answer in several parts (continuation, not followed up), value" : "unusable, value", ch);
    else blog("client: late SDP answer (event 0x%02x) after the attempt was given up: token free again", t);
    wake();
}

/* ---- RFCOMM callback: runs in the stack's thread, never blocks (a short mutex, no socket, no file but the log) ---- */
static void rf_cb(void *chan, const uint8_t *p)
{
    unsigned ev = p[0];
    g_cnt_cb_events++;
#ifdef WLCP_BTHOOK_BRIDGE
    if (chan == (void *)g_cchan) { cl_rf_cb(chan, p); return; }   /* only ever registered by the client mode */
#endif
    switch (ev) {
    case 1: {                                                   /* OPEN_IND: must be answered (now, or by the worker in bridge mode) */
        uint32_t rc;
        const char *why = NULL;                                 /* set: refuse */
        int accept_now = 0;
        if (g_open || g_pend) why = "rejected (busy)";
        else if (g_rmode == M_BRIDGE) {                         /* review F6: only a phone that has a daemon behind it; the worker connects first */
            uint64_t t = now_ms();
            pthread_mutex_lock(&g_mx);                          /* the three together, for the worker on another core */
            g_pend_since = t; g_pend = 1; g_ind = 1;
            pthread_mutex_unlock(&g_mx);
            blog("rfcomm open indication: the worker checks that the daemon is reachable before it answers");
            wake();
            break;
        }
        else if (g_allow_nodaemon) accept_now = 1;              /* registration-only test: explicitly allowed by the config marker */
        else why = "refused (no daemon behind this level; create " WLCP_BTHOOK_ACCEPT " to accept for a registration-only test)";
        if (accept_now) g_pend = 1;
        rc = API->respond(chan, accept_now ? 1u : 0u);
        blog("rfcomm open indication: %s, RF_RespondChannel rc=%u", accept_now ? "accepted (config marker, no daemon)" : why, (unsigned)rc);
        if (accept_now && rc != 0 && rc != 2) g_pend = 0;
        break;
    }
    case 2:                                                     /* OPEN */
        pthread_mutex_lock(&g_mx);
        g_rhead = g_rtail = 0;
        g_gen++;
#ifdef WLCP_BTHOOK_BRIDGE
        g_bchan = g_chan;
        g_srv_open_n++;
#endif
        g_pend = 0;
        g_open = 1;
        pthread_mutex_unlock(&g_mx);
        blog("rfcomm open");
#ifdef WLCP_BTHOOK_BRIDGE
        if (g_client) { g_srv_rm = RM_ADDR(U2P(r32(p, 0xc))); g_learn = 1; }   /* events 1-4: parms +0xc = the mux's remote device (0x203de4) */
#endif
        wake();
        break;
    case 4:                                                     /* CLOSED */
        pthread_mutex_lock(&g_mx);
#ifdef WLCP_BTHOOK_BRIDGE
        if (g_bchan == g_chan) g_open = 0;                      /* (our client channel is the bridged one: not this channel's business) */
#else
        g_open = 0;
#endif
        g_pend = 0;
        pthread_mutex_unlock(&g_mx);
        blog("rfcomm closed, reason %u", r16(p, 4));
        wake();
        break;
    case 5:                                                     /* DATA_IND: credit first, then copy out */
        rx_data(chan, p, chan == BCHAN);
        break;
    case 6:                                                     /* PACKET_HANDLED: the packet is ours again */
        pkt_handled(p);
        break;
    default:                                                    /* 3 CLOSE_IND and unknown events: ignored, as the stock callbacks */
        break;
    }
}
#else /* the other builds: the callback exactly as before the client mode */
/* ---- RFCOMM callback: runs in the stack's thread, never blocks (a short mutex, no socket, no file but the log) ---- */
static void rf_cb(void *chan, const uint8_t *p)
{
    unsigned ev = p[0];
    g_cnt_cb_events++;
    switch (ev) {
    case 1: {                                                   /* OPEN_IND: must be answered (now, or by the worker in bridge mode) */
        uint32_t rc;
        const char *why = NULL;                                 /* set: refuse */
        int accept_now = 0;
        if (g_open || g_pend) why = "rejected (busy)";
        else if (g_rmode == M_BRIDGE) {                         /* review F6: only a phone that has a daemon behind it; the worker connects first */
            uint64_t t = now_ms();
            pthread_mutex_lock(&g_mx);                          /* the three together, for the worker on another core */
            g_pend_since = t; g_pend = 1; g_ind = 1;
            pthread_mutex_unlock(&g_mx);
            blog("rfcomm open indication: the worker checks that the daemon is reachable before it answers");
            wake();
            break;
        }
        else if (g_allow_nodaemon) accept_now = 1;              /* registration-only test: explicitly allowed by the config marker */
        else why = "refused (no daemon behind this level; create " WLCP_BTHOOK_ACCEPT " to accept for a registration-only test)";
        if (accept_now) g_pend = 1;
        rc = API->respond(chan, accept_now ? 1u : 0u);
        blog("rfcomm open indication: %s, RF_RespondChannel rc=%u", accept_now ? "accepted (config marker, no daemon)" : why, (unsigned)rc);
        if (accept_now && rc != 0 && rc != 2) g_pend = 0;
        break;
    }
    case 2:                                                     /* OPEN */
        pthread_mutex_lock(&g_mx);
        g_rhead = g_rtail = 0;
        g_gen++;
        g_pend = 0;
        g_open = 1;
        pthread_mutex_unlock(&g_mx);
        blog("rfcomm open");
        wake();
        break;
    case 4:                                                     /* CLOSED */
        pthread_mutex_lock(&g_mx);
        g_open = 0;
        g_pend = 0;
        pthread_mutex_unlock(&g_mx);
        blog("rfcomm closed, reason %u", r16(p, 4));
        wake();
        break;
    case 5: {                                                   /* DATA_IND: credit first, then copy out */
        unsigned len = r16(p, 8);
        const uint8_t *d = (const uint8_t *)U2P(r32(p, 0xc));
        uint32_t rc = API->advance_credit(chan, 1);
        g_cnt_credits++;
        if (rc != 0 && g_cnt_credit_err++ < 3) blog("RF_AdvanceCredit rc=%u", (unsigned)rc);
        if (d == NULL || len == 0) break;
        if (g_sock_up && g_open) {
            int stored = 0;
            pthread_mutex_lock(&g_mx);
            if (RING_SIZE - (g_rhead - g_rtail) >= len) {
                unsigned i;
                for (i = 0; i < len; i++) g_ring[(g_rhead + i) % RING_SIZE] = d[i];
                g_rhead += len;
                stored = 1;
            }
            pthread_mutex_unlock(&g_mx);
            if (stored) { g_cnt_rx_frames++; g_cnt_rx_bytes += len; wake(); break; }
        }
        g_cnt_rx_drop_frames++;
        g_cnt_rx_drop_bytes += len;
        break;
    }
    case 6: {                                                   /* PACKET_HANDLED: the packet is ours again */
        uint8_t *pk = (uint8_t *)U2P(r32(p, 0xc));
        unsigned i;
        pthread_mutex_lock(&g_mx);
        for (i = 0; i < NPKT; i++)
            if (pk == g_pkt[i]) { w16(pk, 0xe, r16(pk, 0xe) & ~1u); g_pbusy[i] = 0; }
        pthread_mutex_unlock(&g_mx);
        wake();
        break;
    }
    default:                                                    /* 3 CLOSE_IND and unknown events: ignored, as the stock callbacks */
        break;
    }
}
#endif /* WLCP_BTHOOK_BRIDGE */

static void sock_close(const char *why)
{
    if (g_sock >= 0) close(g_sock);
    g_sock = -1;
    g_sock_up = 0;
    blog("daemon socket closed (%s): rx %u frames/%u bytes, dropped %u frames/%u bytes, tx %u pkts/%u bytes, tx errors %u", why,
         g_cnt_rx_frames, g_cnt_rx_bytes, g_cnt_rx_drop_frames, g_cnt_rx_drop_bytes, g_cnt_tx_pkts, g_cnt_tx_bytes, g_cnt_tx_err);
}

static int bridge_connect(void)
{
    struct sockaddr_in sa;
    struct pollfd pf;
    int fd, fl, err = 0;
    socklen_t el = sizeof err;
    fd = fd_high(socket(AF_INET, SOCK_STREAM, 0));
    if (fd < 0) return errno != 0 ? errno : EMFILE;
    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)g_port);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (errno != EINPROGRESS) { err = errno; close(fd); return err; }
        pf.fd = fd; pf.events = POLLOUT; pf.revents = 0;
        if (poll(&pf, 1, 300) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
            close(fd);
            return err != 0 ? err : ETIMEDOUT;
        }
    }
    {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    pthread_mutex_lock(&g_mx);
    g_rhead = g_rtail = 0;
    g_gen++;
    pthread_mutex_unlock(&g_mx);
    g_sock = fd;
    g_sock_up = 1;
    return 0;
}

/* ring -> daemon. Review F12: the ring is reset (counters to 0) by an RFCOMM open or a new daemon connection while the worker is inside
 * send() without the lock; the generation it copied from is compared again before it advances the tail, so a reset is never undone by a
 * stale advance (which would make tail > head and stream old ring bytes again and again). */
#ifdef WLCP_BTHOOK_TEST
void (*wlcp_test_pump_hook)(void);              /* host test: called between the copy and the send */
#endif
static void pump_to_socket(void)
{
    uint8_t tmp[1024];
    while (g_sock >= 0) {
        uint32_t avail, n, i, h, t;
        unsigned gen;
        ssize_t s;
        pthread_mutex_lock(&g_mx);
        h = g_rhead; t = g_rtail; gen = g_gen;
        avail = h - t;
        n = avail > sizeof tmp ? (uint32_t)sizeof tmp : avail;
        for (i = 0; i < n; i++) tmp[i] = g_ring[(t + i) % RING_SIZE];
        pthread_mutex_unlock(&g_mx);
        if (n == 0) return;
#ifdef WLCP_BTHOOK_TEST
        if (wlcp_test_pump_hook) wlcp_test_pump_hook();
#endif
        s = send(g_sock, tmp, n, 0);
        if (s < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            sock_close("send error");
            return;
        }
        pthread_mutex_lock(&g_mx);
        if (gen == g_gen) g_rtail += (uint32_t)s;     /* a reset in between: the counters are not ours to advance */
        pthread_mutex_unlock(&g_mx);
        if ((uint32_t)s < n) return;
    }
}

/* The pool must be exactly as we left it outside the 0x64 bytes the stack owns: guard bytes untouched, tail of every packet (0x64..PKT_SIZE) zero.
 * Checked from the worker only (never in the stack's thread). A violation means the layout assumption is wrong: stop sending for good. */
static int pool_intact(void)
{
    unsigned i, j;
    for (j = 0; j < POOL_GUARD; j++) if (g_pool.lo[j] != POOL_FILL || g_pool.hi[j] != POOL_FILL) return 0;
    for (i = 0; i < NPKT; i++)
        for (j = PKT_STACK_SIZE; j < PKT_SIZE; j++) if (g_pkt[i][j] != 0) return 0;
    return 1;
}

static int pkt_take(void)
{
    unsigned i;
    int r = -1;
    if (g_tx_dead) return -1;
    if (!pool_intact()) { g_tx_dead = 1; blog("packet pool overwritten beyond the stack's 0x64 bytes: no more data is sent to the phone"); return -1; }
    pthread_mutex_lock(&g_mx);
    for (i = 0; i < NPKT; i++)
        if (!g_pbusy[i]) { g_pbusy[i] = 1; r = (int)i; break; }
    pthread_mutex_unlock(&g_mx);
    if (r >= 0) memset(g_pkt[r], 0, PKT_SIZE);      /* every use starts from zero: no stale list node, flags or tail pointer */
    return r;
}

static void pkt_release(int i)
{
    pthread_mutex_lock(&g_mx);
    memset(g_pkt[i], 0, PKT_SIZE);
    g_pbusy[i] = 0;
    pthread_mutex_unlock(&g_mx);
}

/* daemon -> RFCOMM: one BtPacket per recv, at most RF_FrameSize bytes. No free packet: the socket is not read (TCP back-pressure). */
static void pump_to_rfcomm(void)
{
    unsigned frame, chunk;
    if (g_sock < 0 || !g_open) return;
    frame = (unsigned)API->frame_size(BCHAN);
    if (frame == 0) return;
    chunk = frame < PKT_BUF ? frame : PKT_BUF;
    for (;;) {
        int i = pkt_take();
        ssize_t n;
        uint32_t rc;
        if (i < 0) return;
        n = recv(g_sock, g_pbuf[i], chunk, 0);
        if (n > 0) {
            uint8_t *pk = g_pkt[i];
            w32(pk, 8, P2U(g_pbuf[i]));
            w16(pk, 0xc, (unsigned)n);
            w16(pk, 0xe, 1);                      /* INUSE before the call, cleared again below if the stack did not queue it */
            pk[0x10] = 0;
            rc = API->send_data(BCHAN, pk);
            if (rc != 2) {
                if (g_cnt_tx_err++ < 5) blog("RF_SendData rc=%u (%d bytes dropped)", (unsigned)rc, (int)n);
                pkt_release(i);
                continue;
            }
            g_cnt_tx_pkts++;
            g_cnt_tx_bytes += (unsigned)n;
            continue;
        }
        pkt_release(i);
        if (n == 0) { sock_close("daemon closed"); return; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        sock_close("recv error");
        return;
    }
}

static uint64_t g_next_try;
static int g_conn_logged;

#ifdef WLCP_BTHOOK_BRIDGE
/* Review F6 (bridge library): files under /ramdisk and /mnt/persist that other processes may also create. A marker is always created fresh
 * (the old entry removed, then O_CREAT | O_EXCL, which never follows a symlink and never opens a FIFO), and a file of another process is read
 * only as a regular file, without blocking (O_NONBLOCK) and, where the system has it, without following a symlink (O_NOFOLLOW: QNX 6.5 has no
 * such flag; there the regular-file check after the open and the O_EXCL creation are the guard). No new import (fstat is already used). */
#ifdef O_NOFOLLOW
#define WLCP_O_NOFOLLOW O_NOFOLLOW
#else
#define WLCP_O_NOFOLLOW 0
#endif
static int mk_marker(const char *path, const char *txt, unsigned len)
{
    int fd;
    unlink(path);
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | WLCP_O_NOFOLLOW, 0644);
    if (fd < 0) return 0;
    {
        ssize_t n = write(fd, txt, len);
        (void)n;
    }
    close(fd);
    return 1;
}
static void touch_file(const char *path, const char *txt)
{
    (void)mk_marker(path, txt, (unsigned)strlen(txt));
}

/* at most n - 1 bytes of a small regular file, NUL terminated. -1 = no such file; -2 = there, but not a regular file reachable without a
 * symlink (FIFO, device, directory, symlink where O_NOFOLLOW exists), or not readable; else the byte count */
static int small_read(const char *path, char *t, unsigned n)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_NONBLOCK | WLCP_O_NOFOLLOW), k;
    if (fd < 0) return errno == ENOENT ? -1 : -2;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return -2; }
    k = (int)read(fd, t, n - 1);
    close(fd);
    if (k < 0) k = 0;
    t[k] = 0;
    return k;
}

/* the text has a line "<key><val>" (key including the '='); no string import */
static int kv_is(const char *t, const char *key, const char *val)
{
    int i, j, k;
    for (i = 0; t[i] != 0; i++) {
        if (i > 0 && t[i - 1] != '\n') continue;
        for (j = 0; key[j] != 0 && t[i + j] == key[j]; j++) {}
        if (key[j] != 0) continue;
        for (k = 0; val[k] != 0 && t[i + j + k] == val[k]; k++) {}
        if (val[k] == 0 && (t[i + j + k] == '\n' || t[i + j + k] == '\r' || t[i + j + k] == 0)) return 1;
    }
    return 0;
}

#ifndef WLCP_BTHOOK_RECV_STATE
#define WLCP_BTHOOK_RECV_STATE "/ramdisk/wlcp/receiver-state"     /* written by airplayd: v=1, state=idle|listening|yielded, pid=, port= */
#endif
#ifndef WLCP_BTHOOK_SESSION_STATE
#define WLCP_BTHOOK_SESSION_STATE "/ramdisk/wlcp/session-iap2"     /* written by wlcpd: v=1, state=identified|authenticated|restarting|closed, ts_ms= */
#endif
/* review F4: the wireless receiver of airplayd listens (no cable session holds it); missing, unreadable or another state: no */
static int recv_listening(void)
{
    char t[128];
    int n = small_read(WLCP_BTHOOK_RECV_STATE, t, sizeof t);
    return n >= 4 && t[0] == 'v' && t[1] == '=' && t[2] == '1' && t[3] == '\n' && kv_is(t, "state=", "listening");
}
#endif

#ifdef WLCP_BTHOOK_BRIDGE
/* ---- client open: worker side (README "Client open"). Every btstack call of the client mode is made here, in the worker thread, except
 * SDP_ParseAttributes, which must run inside the SDP callback (the result buffer only lives there), as in every stock SDP client. ---- */
static int w_att;                           /* an attempt runs (from SDP_Query until our channel is open or the attempt failed) */
static uint64_t w_t0, w_next, w_block, w_up_since, w_lastpoll, w_stale_t, w_close_t;
static unsigned w_tries, w_nopen, w_pid;         /* w_pid: the phone of the running attempt (review 2 L1) */
static int w_up, w_done, w_idx = -1, w_other, w_once, w_stuck_logged;
static uint32_t w_rm;                       /* address of the phone's entry in the remote device table */
#define ONCE_DEFER   1u
#define ONCE_KILL    2u
#define ONCE_SWITCH  4u
#define ONCE_NOPHONE 8u
#define ONCE_TABLE   16u
#define ONCE_DAEMON  32u
#define ONCE_LATCH   64u
/* reopen request (README "Reopen after the cable"): armed by ro_poll, cleared when our attempt starts, when it is dropped or after
 * WLCP_BTHOOK_REOPEN_WAIT_MS. The 2 s link-up delay applies to it as to every attempt (review F2). */
static int o_armed;
static unsigned o_nacc;                     /* requests accepted during this link-up (review F3: at most RO_PER_LINK) */
/* BT release latch (review F1b): set when a release request is accepted in client mode; while set, no automatic client attempt. Cleared by
 * an accepted bt-reopen request, by the end of the wireless session (WLCP_BTHOOK_SESSION_STATE gone or state=closed) and by a btstack restart
 * (it lives in memory only). Worker only. */
static int g_rlatch;
static uint64_t o_t;                        /* when the request was accepted */
static unsigned o_tries;                    /* w_tries before the request reset it (back on expiry) */
static int o_done;                          /* w_done before the request reset it (back on expiry) */
static const char *o_why;                   /* the last reason why the armed request could not start an attempt yet (for the expiry line) */
static char o_ts[24];                       /* airplayd ts_ms of the armed request, for the log */

#ifdef WLCP_BTHOOK_TEST
unsigned wlcp_test_cl(int i)
{
    switch (i) {
    case 0: return (unsigned)g_cl_state; case 1: return (unsigned)g_client;
    case 2: return w_tries;              case 3: return (unsigned)w_up;
    case 4: return (unsigned)w_done;     case 5: return (unsigned)w_att;
    case 6: return (unsigned)g_have_last; case 7: return (unsigned)g_cl_busy;
    default: return 0;
    }
}
uint8_t *wlcp_test_cchan_mem(void) { return g_cchan; }
uint8_t *wlcp_test_tok_mem(void) { return g_tok; }
#endif

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* bt-last-phone: 12 hex digits (the 6 bytes as the stack keeps them) and a newline. 1 = read */
static int last_load(void)
{
    char t[32];
    int n = small_read(WLCP_BTHOOK_LASTPHONE, t, sizeof t), i;
    if (n < 12) return 0;
    for (i = 0; i < 6; i++) {
        int h = hexv(t[i * 2]), l = hexv(t[i * 2 + 1]);
        if (h < 0 || l < 0) return 0;
        g_last[i] = (uint8_t)(h << 4 | l);
    }
    for (i = 0; i < 6; i++) g_st[i] = g_last[i];
    g_have_st = 1;
    return 1;
}

static int last_store(const uint8_t *a)
{
    static const char hx[] = "0123456789ABCDEF";
    char t[13];
    int fd, ok;
    unsigned i;
    for (i = 0; i < 6; i++) g_st[i] = a[i];               /* in memory even when the file cannot be written */
    g_have_st = 1;
    for (i = 0; i < 6; i++) { t[i * 2] = hx[a[i] >> 4]; t[i * 2 + 1] = hx[a[i] & 15]; }
    t[12] = '\n';
    unlink(WLCP_BTHOOK_LASTPHONE);                        /* a fresh file: created 0600 whatever the old one had (no rename: no new import) */
    fd = open(WLCP_BTHOOK_LASTPHONE, O_WRONLY | O_CREAT | O_EXCL | WLCP_O_NOFOLLOW, 0600);   /* review F6: never through a planted entry */
    if (fd < 0) return 0;
    ok = write(fd, t, sizeof t) == (ssize_t)sizeof t;
    close(fd);
    if (!ok) unlink(WLCP_BTHOOK_LASTPHONE);
    return ok;
}

#ifndef WLCP_BTHOOK_LOCALADDR
#define WLCP_BTHOOK_LOCALADDR "/mnt/persist/wlcp/bt-local-addr"   /* the unit's own BD_ADDR, read by wlcp-guard for the identity of the WL configs, 0600 */
#endif
/* the stack's local BD_ADDR (6 bytes, least significant byte first as the HCI Read_BD_ADDR completion delivers it): the handler 0x1d3e60
 * copies the event into it, the accessor 0x1db6f0 reads it, 0x1db470 compares remote addresses with it. A data offset of the stack context,
 * valid only for the btstack build whose text hash was checked before this is called. */
#define A_LOCAL_ADDR    (A_BT + 0x1b4cu)

/* bt-local-addr: "XX:XX:XX:XX:XX:XX\n", most significant byte first (as a phone shows the address). Read only (one pipe read, no btstack
 * function); written only when missing or different (no persist write at every boot). 1 = the file holds the address */
static int local_addr_store(void)
{
    static const char hx[] = "0123456789ABCDEF";
    uint8_t a[6];
    char t[18], o[32];
    int fd, ok, i, z = 1, f = 1, same = 1;
    if (!bt_read(A_LOCAL_ADDR, a, 6)) { blog("local address: not readable"); return 0; }
    for (i = 0; i < 6; i++) { z &= a[i] == 0; f &= a[i] == 0xff; }
    if (z || f) { blog("local address: not set yet"); return 0; }
    if (a[5] & 1) blog("local address: unusual (multicast bit set in the first octet): check the byte order");   /* review M1 */
    for (i = 0; i < 6; i++) {
        uint8_t b = a[5 - i];
        t[i * 3] = hx[b >> 4]; t[i * 3 + 1] = hx[b & 15]; t[i * 3 + 2] = i < 5 ? ':' : '\n';
    }
    if (small_read(WLCP_BTHOOK_LOCALADDR, o, sizeof o) == (int)sizeof t) {
        for (i = 0; i < (int)sizeof t; i++) same &= o[i] == t[i];
        if (same) { blog("local address: unit #%04x, file up to date", phone_id(a)); return 1; }
    }
    unlink(WLCP_BTHOOK_LOCALADDR);                        /* a fresh file, 0600, never through a planted entry (as bt-last-phone) */
    fd = open(WLCP_BTHOOK_LOCALADDR, O_WRONLY | O_CREAT | O_EXCL | WLCP_O_NOFOLLOW, 0600);
    ok = fd >= 0 && write(fd, t, sizeof t) == (ssize_t)sizeof t;
    if (fd >= 0) close(fd);
    if (!ok) unlink(WLCP_BTHOOK_LOCALADDR);
    blog("local address: unit #%04x, %s", phone_id(a), ok ? "stored for the WL identity" : "could not be written");
    return ok;
}

/* the phone that opened our server channel becomes the last iAP2 phone */
static void cl_learn(void)
{
    uint32_t a = g_srv_rm;
    uint8_t e[RDEV_READ];
    unsigned i;
    g_learn = 0;
    for (i = 0; i < RDEV_N; i++) if (a == RDEV_TAB + i * RDEV_SIZE) break;
    if (i == RDEV_N) { blog("client: the remote device of the phone's open (0x%08x) is not an entry of the device table: not stored", (unsigned)a); return; }
    if (!bt_read(a, e, sizeof e)) { blog("client: device table entry %u not readable: not stored", i); return; }
    if (g_have_st && memcmp(g_st, e + RDEV_ADDR, 6) == 0) {
        blog("client: phone #%04x opened its own iAP2 channel (it is the stored last phone)", phone_id(g_st));
        if (g_cand || !g_have_last || memcmp(g_last, g_st, 6) != 0) {   /* the client mode worked for another device: back to this one */
            for (i = 0; i < 6; i++) g_last[i] = g_st[i];
            g_have_last = 1; g_cand = 0; w_up = 0;
        }
        return;
    }
    if (!g_have_last || memcmp(g_last, e + RDEV_ADDR, 6) != 0) w_up = 0;    /* another phone than the one of the client mode: cl_scan takes it afresh */
    for (i = 0; i < 6; i++) ((volatile uint8_t *)g_last)[i] = e[RDEV_ADDR + i];     /* byte loop: no memcpy import */
    g_have_last = 1;
    g_cand = 0;
    blog("client: phone #%04x opened its own iAP2 channel: stored as the last iAP2 phone%s", phone_id(g_last),
         last_store(g_last) ? "" : " (in memory only: " WLCP_BTHOOK_LASTPHONE " could not be written)");
}

/* the attempt is over without an open channel */
static void cl_fail(uint64_t now, const char *why, int block)
{
    w_att = 0;
    g_cl_busy = 0;
    if (g_sock >= 0 && !g_open && !g_pend && !g_ind) sock_close("client attempt ended");
    unlink(WLCP_BTHOOK_CGUARD);
    w_next = now + WLCP_BTHOOK_CL_RETRY_MS;
    if (block) w_block = now + WLCP_BTHOOK_CL_BLOCK_MS;
    blog("client: attempt %u failed: %s%s", w_tries, why, block ? "; no attempt for this phone for 30 s" : "");
    if (w_tries >= CL_TRIES) blog("client: %u attempts failed: none until the phone's link goes down and up again", CL_TRIES);
}

/* RF_CloseChannel on our client channel. Only called while the stack may hold it (our open returned 2 and no event 4 came yet): the state is
 * re-checked under g_mx right before the call and the call is skipped when event 4 already arrived. Residual window: event 4 between that
 * check and the call; the stack then finds an empty mux slot and answers 1 without touching anything (0x2774ac), and the object is only
 * re-initialised by this same thread after the state went IDLE, never during the call.
 * Answers (RF_CloseChannel 0x277410, binary): 2 (or 0) = disconnect started (channel state 1 or 2, 0x2032d0), event 4 follows; 0x13 = being
 * disconnected already (state 4), event 4 follows; 1 = the stack started nothing: empty slot, or a channel in another state, in particular
 * our pending open (RF_OpenClientChannel puts state 6 at 0x277908), which only ends with event 2 or 4 from the stack; 0x12 = the channel's
 * mux / slot index is out of range (0x202628), impossible for our object: invariant violation. For 2/0/0x13/1 we wait for event 4 (CLOSING;
 * an event 2 instead makes the callback ask for another close); 0x12 stops the mode. */
static uint32_t cl_close(const char *why)
{
    uint32_t rc;
    int st, dead = 0;
    pthread_mutex_lock(&g_mx);
    st = g_cl_state;
    pthread_mutex_unlock(&g_mx);
    if (st != CL_RFOPEN && st != CL_OPEN && st != CL_CLOSING && st != CL_DEAD) {
        blog("client: RF_CloseChannel (%s) skipped: our channel is already closed", why);
        return 1;
    }
    rc = CAPI->rf_close(g_cchan);
    pthread_mutex_lock(&g_mx);
    st = g_cl_state;
    if (rc == 0x12) { if (st != CL_IDLE) { g_cl_state = CL_DEAD; dead = 1; } }
    else if (st == CL_RFOPEN || st == CL_OPEN) g_cl_state = CL_CLOSING;   /* (IDLE: event 4 came meanwhile; DEAD stays DEAD) */
    pthread_mutex_unlock(&g_mx);
    w_close_t = now_ms();
    w_stuck_logged = 0;
    blog("client: RF_CloseChannel (%s) rc=%u%s", why, (unsigned)rc,
         dead ? ": invariant violated (index check), client mode stops for this btstack run" :
         rc == 1 ? ": the stack started no close (open still pending?): waiting for its event 2 or 4" : "");
    return rc;
}

/* the phone's own open indication arrived: the phone always wins over an attempt of ours that is not open yet */
static void cl_abort(void)
{
    int st;
    if (!g_client) return;
    pthread_mutex_lock(&g_mx);
    st = g_cl_state;
    if (st == CL_SDP) { g_cl_state = CL_STALE; w_stale_t = now_ms(); w_stuck_logged = 0; }
    else if (st == CL_SDP_DONE) g_cl_state = CL_IDLE;
    pthread_mutex_unlock(&g_mx);
    if (st == CL_RFOPEN) cl_close("the phone opens its own channel");
    w_done = 1;
    if (w_att) {
        w_att = 0;
        g_cl_busy = 0;
        unlink(WLCP_BTHOOK_CGUARD);
        blog("client: the phone opens its own iAP2 channel: our attempt is given up (the phone wins)");
    }
}

/* a device that said it has no iAP2 service (since this btstack start) */
static int rejected(const uint8_t *a)
{
    unsigned i, n = g_nrej < REJ_N ? g_nrej : REJ_N;
    for (i = 0; i < n; i++) if (memcmp(a, g_rej[i], 6) == 0) return 1;
    return 0;
}

/* the first-pairing candidate is given up (reject: it said it has no iAP2 service; not tried again until btstack restarts) */
static void cand_drop(const char *why, int reject)
{
    unsigned i;
    if (!g_cand) return;
    blog("client: phone #%04x is no longer tried as %s iAP2 phone: %s%s", phone_id(g_last), g_have_st ? "a new" : "the first", why,
         reject ? " (not tried again until btstack restarts)" : "");
    if (reject) { for (i = 0; i < 6; i++) g_rej[g_nrej % REJ_N][i] = g_last[i]; g_nrej++; }
    g_cand = 0;
    g_have_last = g_have_st;                                /* back to the stored phone, if any */
    for (i = 0; i < 6; i++) g_last[i] = g_st[i];
    w_up = 0; w_idx = -1;
}

/* the remote device table (read only, through the pipe): is the last iAP2 phone connected, and is any other link being set up or torn down? */
static void cl_scan(uint64_t now)
{
    uint8_t e[RDEV_READ];
    unsigned i;
    int found = -1, other = 0, conn = -1, nconn = 0, st = -1;
    for (i = 0; i < RDEV_N; i++) {
        if (!bt_read(RDEV_TAB + i * RDEV_SIZE, e, sizeof e)) {
            if (!(w_once & ONCE_TABLE)) { w_once |= ONCE_TABLE; blog("client: remote device table not readable"); }
            return;
        }
        if (e[RDEV_STATE] == 0) continue;
        if (e[RDEV_STATE] == RDEV_CONNECTED) {
            if (g_have_last && memcmp(e + RDEV_ADDR, g_last, 6) == 0) found = (int)i;
            if (g_have_st && memcmp(e + RDEV_ADDR, g_st, 6) == 0) st = (int)i;
            else if (!rejected(e + RDEV_ADDR)) { nconn++; conn = (int)i; }   /* (a rejected device does not count) */
        } else other = 1;                                   /* 1, 2: being set up, > 3: being torn down */
    }
    w_other = other;
    /* the phone of the client mode is not connected: choose again, only while nothing of ours runs (review F1) */
    if ((found < 0 || (g_cand && st >= 0)) && !w_att && g_cl_state == CL_IDLE && !g_open && !g_pend && !g_ind && g_sock < 0) {   /* review 2 M1 */
        if (st >= 0) {                                      /* the stored phone first */
            if (g_cand) cand_drop("the stored phone is connected", 0);
            for (i = 0; i < 6; i++) g_last[i] = g_st[i];
            g_have_last = 1;
            found = st;
        } else if (!other && nconn == 1 && conn >= 0 && bt_read(RDEV_TAB + (unsigned)conn * RDEV_SIZE, e, sizeof e)) {
            if (g_cand) cand_drop("another device is connected now", 0);
            for (i = 0; i < 6; i++) g_last[i] = e[RDEV_ADDR + i];      /* byte loop: no memcpy import */
            g_cand = 1;
            g_have_last = 1;
            found = conn;
            if (g_have_st) blog("client: the stored iAP2 phone is not connected: phone #%04x is the only connected device: tried as a new iAP2 "
                                "phone (stored once an iAP2 channel to it opens)", phone_id(g_last));
            else blog("client: no last iAP2 phone known yet: phone #%04x is the only connected device: tried as the first iAP2 phone (stored "
                      "once an iAP2 channel to it opens)", phone_id(g_last));
        }
    }
    if (found >= 0 && (!w_up || found != w_idx)) {
        w_up = 1; w_idx = found; w_rm = RDEV_TAB + (unsigned)found * RDEV_SIZE; w_up_since = now;
        w_tries = 0; w_done = 0; w_block = 0; w_next = 0; w_once &= ~(ONCE_DEFER | ONCE_KILL | ONCE_SWITCH | ONCE_DAEMON | ONCE_LATCH);
        o_nacc = 0;
        if (o_armed) {                                      /* review 2 M2: a request of the earlier link-up never moves to this one */
            o_armed = 0;
            blog("bt reopen: request (airplayd ts_ms %s) dropped: the phone of the client mode changed or its link came up again", o_ts);
        }
        o_tries = 0; o_done = 0;
        if (bt_read(w_rm, e, sizeof e))
            blog("client: link of the last iAP2 phone #%04x is up (device entry %d, byte +0xc = %u); our channel follows in %u ms unless the phone opens its own",
                 phone_id(g_last), found, e[0xc], WLCP_BTHOOK_CL_DELAY_MS);
    } else if (found < 0 && w_up) {
        w_up = 0; w_idx = -1;
        blog("client: link of the last iAP2 phone is down");
    }
    if (found < 0 && g_cand) cand_drop("its link is down", 0);
}

/* SDP_Query for the phone's iAP2 service. Return codes the stack gives BEFORE the token is put on a list (0x12, 0x15, 0x11: SDP_Query
 * 0x1d0c98..0x1d0d74) leave the token free; 1 (0x1d0db8) means the token is already queued or in flight, and any other code but 2 may come
 * after it was queued: the token is never touched again (DEAD). */
static void cl_start(uint64_t now)
{
    uint32_t rc;
    int e;
    {
        static const char txt[] = "client attempt\n";       /* fixed length: no strlen import (the probe's import list is unchanged) */
        (void)mk_marker(WLCP_BTHOOK_CGUARD, txt, sizeof txt - 1);
    }
    if (!file_exists_(WLCP_BTHOOK_CGUARD)) {
        blog("client: cannot create the marker %s, no attempt", WLCP_BTHOOK_CGUARD);
        w_next = now + WLCP_BTHOOK_CL_RETRY_MS;
        o_why = "the marker " WLCP_BTHOOK_CGUARD " cannot be created";
        return;
    }
    e = bridge_connect();
    if (e != 0) {
        if (!(w_once & ONCE_DAEMON)) {
            w_once |= ONCE_DAEMON;
            blog("client: daemon not reachable on 127.0.0.1:%u (errno %d): no attempt, trying every %u ms (logged once per link-up)", g_port, e,
                 WLCP_BTHOOK_CL_RETRY_MS);
        }
        unlink(WLCP_BTHOOK_CGUARD);
        w_next = now + WLCP_BTHOOK_CL_RETRY_MS;
        o_why = "the daemon is not reachable";
        return;
    }
    if (o_armed) {
        o_armed = 0;
        blog("bt reopen: request (airplayd ts_ms %s): our attempt starts %u ms after it", o_ts, (unsigned)(now - o_t));
    }
    w_tries++;
    w_att = 1;
    w_pid = phone_id(g_last);
    w_t0 = now;
    g_cl_busy = 1;
    memset(g_tok, 0, sizeof g_tok);
    w32(g_tok, TOK_RM, P2U(RM_PTR(w_rm)));
    g_tok[TOK_TYPE] = 6;
    w32(g_tok, TOK_PARMS, P2U(g_cq));
    w16(g_tok, TOK_PLEN, sizeof g_cq);
    w32(g_tok, TOK_CB, P2U((const void *)sdp_cb));
    w16(g_tok, TOK_ATTR, 4);
    g_tok[TOK_MODE] = 0;
    pthread_mutex_lock(&g_mx);
    g_cl_state = CL_SDP;
    pthread_mutex_unlock(&g_mx);
    blog("client: attempt %u of %u for phone #%04x: daemon connected, marker written, SDP query for the phone's iAP2 service", w_tries, CL_TRIES,
         phone_id(g_last));
    rc = CAPI->sdp_query(g_tok, 0);
    blog("client: SDP_Query rc=%u", (unsigned)rc);
    if (rc != 2) {
        int dead = !(rc == 0x12 || rc == 0x15 || rc == 0x11);   /* 1 (0x1d0db8): token already on rm+0x1b8 or in flight at rm+0x22c */
        pthread_mutex_lock(&g_mx);
        if (g_cl_state == CL_SDP) g_cl_state = dead ? CL_DEAD : CL_IDLE;
        pthread_mutex_unlock(&g_mx);
        cl_fail(now, dead ? "SDP_Query answered after the token may have been queued: client mode stops for this btstack run" : "SDP_Query refused the query", 0);
    }
}

/* the SDP callback has a result */
static void cl_sdp_done(uint64_t now)
{
    uint8_t e[RDEV_READ];
    unsigned ch;
    int res;
    uint32_t rc;
    pthread_mutex_lock(&g_mx);
    ch = g_cl_ch;                                           /* written by the SDP callback under the same mutex */
    res = g_cl_res;
    if (g_cl_state == CL_SDP_DONE) g_cl_state = res == CLR_OK && w_att ? CL_SDP_DONE : CL_IDLE;
    pthread_mutex_unlock(&g_mx);
    if (!w_att) return;
    if (res == CLR_NOSERVICE) { cl_fail(now, "the phone has no iAP2 service (SDP)", 1); cand_drop("it has no iAP2 service", 1); return; }
    if (res == CLR_CONT) { cl_fail(now, "SDP answer in several parts (continuation state): not followed up", 0); return; }
    if (res != CLR_OK) { cl_fail(now, "no usable SDP answer", 0); return; }
    if (g_ind || g_pend || g_open) { cl_abort(); return; }    /* a phone indication is pending: the phone wins, no open of ours */
    if (!bt_read(w_rm, e, sizeof e) || e[RDEV_STATE] != RDEV_CONNECTED || memcmp(e + RDEV_ADDR, g_last, 6) != 0) {
        pthread_mutex_lock(&g_mx);
        if (g_cl_state == CL_SDP_DONE) g_cl_state = CL_IDLE;
        pthread_mutex_unlock(&g_mx);
        cl_fail(now, "the phone's link is gone", 0);
        return;
    }
    memset(g_cchan, 0, sizeof g_cchan);                     /* free: never opened, or event 4 / 0x12 seen */
    w32(g_cchan, 8, P2U((const void *)rf_cb));
    w16(g_cchan, 0xc, RF_FRAME);
    g_cchan[0xe] = 0;
    pthread_mutex_lock(&g_mx);
    g_cl_state = CL_RFOPEN;
    pthread_mutex_unlock(&g_mx);
    rc = CAPI->rf_open_client(RM_PTR(w_rm), ch, g_cchan, RF_CREDIT);
    blog("client: RF_OpenClientChannel(phone #%04x, channel %u) rc=%u", phone_id(g_last), ch, (unsigned)rc);
    if (rc == 2) return;
    /* RF_OpenClientChannel 0x2774dc (binary): every answer but 2 and 5 leaves nothing linked: 0x12 parameter check (0x277544); 0x13 / 1 mux
     * not ready (0x277654); 0xc no mux / no channel slot (0x2777f8, 0x27799c tears its own mux down); the code of a failed SABM send after
     * 0x203794 took the channel out of the mux again (0x277720). No RF_CloseChannel then: back to IDLE, the attempt counts as failed.
     * 5 = our object is already in a mux's channel list (0x27789c): it is never touched again. */
    pthread_mutex_lock(&g_mx);
    if (g_cl_state == CL_RFOPEN) g_cl_state = rc == 5 ? CL_DEAD : CL_IDLE;
    pthread_mutex_unlock(&g_mx);
    cl_fail(now, rc == 5 ? "RF_OpenClientChannel: our channel object is already linked: client mode stops for this btstack run"
                         : "RF_OpenClientChannel did not start the open (nothing linked)", 0);
}

/* an armed reopen request ends without an attempt: the link-up's two gates as before it */
static void ro_disarm(void)
{
    o_armed = 0;
    if (w_tries == 0) { w_tries = o_tries; w_done = o_done; }
}

/* one step of the client mode; called by the bridge loop on every wake-up and at least every WLCP_BTHOOK_CL_TICK_MS */
static void cl_tick(void)
{
    uint64_t now;
    int st;
    if (!g_client) return;
    if (g_cl_state == CL_DEAD) {                            /* stopped, but an open of ours that completes late is still closed again */
        if (g_cl_close_req) { g_cl_close_req = 0; cl_close("our channel opened after the client mode stopped"); }
        return;
    }
    now = now_ms();
    if (g_learn) cl_learn();
    if (g_cl_nopen != w_nopen) {
        w_nopen = g_cl_nopen;
        w_done = 1;
        if (w_att) { w_att = 0; g_cl_busy = 0; unlink(WLCP_BTHOOK_CGUARD); }
        blog("client: our channel to phone #%04x is open (attempt %u): bridging to the daemon", w_pid, w_tries);
        if (g_cand) {                                       /* first pairing: our channel to the candidate opened: it is the last iAP2 phone */
            g_cand = 0;
            blog("client: phone #%04x accepted our iAP2 channel: stored as the last iAP2 phone%s", phone_id(g_last),
                 last_store(g_last) ? "" : " (in memory only: " WLCP_BTHOOK_LASTPHONE " could not be written)");
        }
    }
    if (g_cl_close_req) { g_cl_close_req = 0; cl_close("our channel opened while it must not stay open"); }
    st = g_cl_state;
    if (st == CL_SDP_DONE) cl_sdp_done(now);
    else if (w_att && st == CL_IDLE) {
        char why[80];
        snprintf(why, sizeof why, "our channel was closed before it opened (reason %u)", g_cl_reason);
        cl_fail(now, why, 0);
    } else if (w_att && now - w_t0 >= WLCP_BTHOOK_CL_TIMEOUT_MS) {
        if (st == CL_SDP) {
            pthread_mutex_lock(&g_mx);
            if (g_cl_state == CL_SDP) { g_cl_state = CL_STALE; w_stale_t = now; w_stuck_logged = 0; }
            pthread_mutex_unlock(&g_mx);
            cl_fail(now, "no SDP answer within the time limit (the token stays with the stack until it answers; no attempt before that)", 0);
        } else if (st == CL_RFOPEN) {
            cl_close("open timeout");
            cl_fail(now, "the open did not complete within the time limit", 0);
        }
    }
    st = g_cl_state;
    /* compared as deadlines: a cl_close() of this very step stamped w_close_t after our now (a difference would wrap) */
    if (!w_stuck_logged && ((st == CL_STALE && now >= w_stale_t + CL_STUCK_MS) || (st == CL_CLOSING && now >= w_close_t + CL_STUCK_MS))) {
        w_stuck_logged = 1;
        blog("client: %s for %u s: no attempt until it does", st == CL_STALE ? "the stack has not answered the SDP query" : "our channel has not closed",
             CL_STUCK_MS / 1000u);
    }
    if ((g_open || g_pend || g_ind) && w_up) w_done = 1;     /* a channel exists during this link-up (the phone's or ours) */
    if (now - w_lastpoll < WLCP_BTHOOK_CL_TICK_MS) return;
    w_lastpoll = now;
    cl_scan(now);
    if (!g_have_last) {
        if (!g_have_st && !(w_once & ONCE_NOPHONE)) { w_once |= ONCE_NOPHONE; blog("client: no last iAP2 phone known yet: waiting until exactly one device is connected (then that one is tried) or a phone opens its own iAP2 channel"); }
        return;
    }
    if (!w_up || w_done || w_att || g_cl_state != CL_IDLE || g_open || g_pend || g_ind || g_sock >= 0) {
        if (o_armed) o_why = g_cl_state == CL_STALE ? "the stack still holds our earlier SDP query" : g_cl_state == CL_CLOSING ? "our earlier channel is still closing" :
                             g_sock >= 0 ? "the daemon connection of the last channel is still open" : "a channel or an attempt exists";
        return;
    }
    /* review F2: the 2 s link-up delay applies to an armed reopen request too (the stack may still be busy with the new link) */
    if (now - w_up_since < WLCP_BTHOOK_CL_DELAY_MS || w_tries >= CL_TRIES || now < w_next || now < w_block) {
        if (o_armed && now < w_block) o_why = "the phone said it has no iAP2 service (30 s block)";   /* (w_next: the reason that set it stays) */
        else if (o_armed && now - w_up_since < WLCP_BTHOOK_CL_DELAY_MS) o_why = "the phone's link has not been up for 2 s yet";
        return;
    }
    if (g_rlatch) {                                         /* review F1b: a BT release in this wireless session */
        if (!(w_once & ONCE_LATCH)) {
            w_once |= ONCE_LATCH;
            blog("client: no attempt: a BT release in this wireless session holds the client mode back (until a bt reopen request is accepted, "
                 "the session is over or btstack restarts)");
        }
        return;
    }
    if (w_other) {                                          /* review pitfall: two link set-ups at once crash the stack's Device ID client */
        if (!(w_once & ONCE_DEFER)) { w_once |= ONCE_DEFER; blog("client: another link is being set up or torn down: attempt deferred"); }
        o_why = "another link is being set up or torn down";
        return;
    }
    if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) {
        if (!(w_once & ONCE_KILL)) { w_once |= ONCE_KILL; blog("client: kill switch present: no attempt"); }
        o_why = "kill switch present";
        return;
    }
    if (!file_exists_(WLCP_BTHOOK_CLIENT_ON)) {
        if (!(w_once & ONCE_SWITCH)) { w_once |= ONCE_SWITCH; blog("client: %s was removed: no attempt", WLCP_BTHOOK_CLIENT_ON); }
        o_why = WLCP_BTHOOK_CLIENT_ON " was removed";
        return;
    }
    if (o_armed && !recv_listening()) {                     /* review F4: a cable session took the receiver again meanwhile */
        ro_disarm();
        blog("bt reopen: request (airplayd ts_ms %s) dropped: the receiver is not listening any more (%s does not say state=listening)", o_ts,
             WLCP_BTHOOK_RECV_STATE);
        return;
    }
    cl_start(now);
}

/* library constructor (bridge mode, always; read only): the code windows of g_funcs_client and the address of the stack context bt. The client
 * open mode and the BT release both need it (they call RF_CloseChannel through bt_capi); the result is kept, the reason of a mismatch too. */
static volatile int g_capi_ok;
static char g_capi_why[120];
static void capi_init(void)
{
    unsigned i;
    uint8_t b[48];
    for (i = 0; i < sizeof g_funcs_client / sizeof g_funcs_client[0]; i++)
        if (!bt_read(g_funcs_client[i].addr, b, g_funcs_client[i].len) || memcmp(b, g_funcs_client[i].b, g_funcs_client[i].len) != 0) {
            snprintf(g_capi_why, sizeof g_capi_why, "identity mismatch at 0x%06x (%s)", g_funcs_client[i].addr, g_funcs_client[i].name);
            return;
        }
#ifdef WLCP_BTHOOK_TEST
    if (wlcp_test_bt_sym == NULL || wlcp_test_bt_sym != wlcp_test_ptr(A_BT)) {
#else
    if (dlsym(RTLD_DEFAULT, "bt") != (void *)(uintptr_t)A_BT) {
#endif
        snprintf(g_capi_why, sizeof g_capi_why, "identity mismatch (the stack context bt is not at 0x%06x)", A_BT);
        return;
    }
    g_capi_ok = 1;
}

/* library constructor (bridge mode): decides whether the client mode is on. Off: one log line, nothing else of it ever runs. */
static void client_init(void)
{
    if (!file_exists_(WLCP_BTHOOK_CLIENT_ON)) { blog("client open mode off (no %s)", WLCP_BTHOOK_CLIENT_ON); return; }
    if (file_exists_(WLCP_BTHOOK_CGUARD)) {
        blog("client open mode off: marker %s exists (an attempt did not finish, btstack restarted during it?)", WLCP_BTHOOK_CGUARD);
        return;
    }
    if (!g_capi_ok) { blog("client open mode off: %s", g_capi_why); return; }
    g_have_last = last_load();
    g_client = 1;
    if (g_have_last) blog("client open mode ON (%s, %u code windows ok): last iAP2 phone #%04x", WLCP_BTHOOK_CLIENT_ON,
                          (unsigned)(sizeof g_funcs_client / sizeof g_funcs_client[0]), phone_id(g_last));
    else blog("client open mode ON (%s, %u code windows ok): no last iAP2 phone yet (stored when a phone opens its own iAP2 channel)",
              WLCP_BTHOOK_CLIENT_ON, (unsigned)(sizeof g_funcs_client / sizeof g_funcs_client[0]));
}

/* A request file of airplayd ("v=1\nts_ms=<ms>\n", written as .new and renamed): read, then removed (always: one request = one decision).
 * page (may be NULL): it has the line page=1. -1 = no file; -2 = not a regular file (removed unread); 0 = not a v=1 request; 1 = v=1. ts gets the ts_ms digits for the log ("?" when there are none). No string import. */
static int req_take(const char *path, const char *what, char *ts, unsigned tsn, int *unlink_logged, int *page)
{
    char t[64];
    int n = small_read(path, t, sizeof t), i, j;          /* review F6: regular file only, no blocking, no symlink where possible */
    if (n == -1) return -1;
    if (unlink(path) != 0 && !*unlink_logged) {
        *unlink_logged = 1;
        blog("%s: the request %s cannot be removed (errno %d)", what, path, errno);
    }
    ts[0] = '?'; ts[1] = 0;
    if (page != NULL) *page = n > 0 && kv_is(t, "page=", "1");
    if (n < 0) return -2;                                   /* not a regular file (FIFO, symlink, ...): removed unread */
    /* ts_ms=<digits> anywhere in the file, for the log only */
    for (i = 0; i + 6 <= n; i++)
        if (t[i] == 't' && t[i + 1] == 's' && t[i + 2] == '_' && t[i + 3] == 'm' && t[i + 4] == 's' && t[i + 5] == '=') {
            for (j = 0; j < (int)tsn - 1 && t[i + 6 + j] >= '0' && t[i + 6 + j] <= '9'; j++) ts[j] = t[i + 6 + j];
            if (j > 0) ts[j] = 0;
            break;
        }
    return n >= 4 && t[0] == 'v' && t[1] == '=' && t[2] == '1' && t[3] == '\n';
}

/* ====================================================================================================================
 * Reopen after the cable (README "Reopen after the cable"): when the receiver listens again after it gave way to a wired session, airplayd
 * writes /ramdisk/wlcp/bt-reopen. The phone's Bluetooth link usually stayed up the whole time, so the per-link-up gates of the client mode
 * (a channel existed during this link-up, attempts used up) would never allow another attempt. An accepted request resets exactly these
 * gates (w_done, w_tries) and clears the BT release latch; every other condition of cl_tick stays as it is (the 2 s link-up delay, review
 * F2; stack quiet, daemon reachable, kill switches, BT_CLIENT_ON, marker, 5 s after a failed attempt, the "no iAP2 service" block, which is
 * NOT reset: the phone answered so within the last 30 s and asking again sooner would only repeat that). A request is accepted only while
 * airplayd's receiver says state=listening (review F4, checked again right before the attempt: otherwise the armed request is dropped), and
 * at most one per WLCP_BTHOOK_REOPEN_GAP_MS and RO_PER_LINK per link-up (review F3). A request that cannot start an attempt yet stays armed
 * for WLCP_BTHOOK_REOPEN_WAIT_MS, then expires and the two gates go back to what they were. Only in client mode.
 * ==================================================================================================================== */
#ifndef WLCP_BTHOOK_REOPEN_REQ
#define WLCP_BTHOOK_REOPEN_REQ "/ramdisk/wlcp/bt-reopen"             /* request of airplayd ("v=1\nts_ms=<ms>\n"); removed as soon as it is read */
#endif
#ifndef WLCP_BTHOOK_REOPEN_POLL_MS
#define WLCP_BTHOOK_REOPEN_POLL_MS 500u        /* the request file is looked at no more often than this */
#endif
#ifndef WLCP_BTHOOK_REOPEN_WAIT_MS
#define WLCP_BTHOOK_REOPEN_WAIT_MS 30000u      /* an armed request that could not start an attempt expires after this */
#endif
#ifndef WLCP_BTHOOK_REOPEN_GAP_MS
#define WLCP_BTHOOK_REOPEN_GAP_MS 60000u       /* review F3: at most one accepted request per this time */
#endif
#define RO_PER_LINK 2u                         /* review F3: at most this many accepted requests per link-up of the phone */
static uint64_t o_poll, o_last_acc;
static int o_unlink_logged, o_acc_any;

#ifdef WLCP_BTHOOK_TEST
unsigned wlcp_test_ro(void) { return (unsigned)o_armed; }
unsigned wlcp_test_latch(void) { return (unsigned)g_rlatch; }
#endif

/* ====================================================================================================================
 * Page after a lost session (README "Page after a lost session"): during a wireless session the phone's Bluetooth link is down (it asked for
 * that), so when the session is lost nobody brings the link back. airplayd's reopen request then says page=1 (never for a session that the
 * phone or the user ended): one page of the stored iAP2 phone through the stack's connection manager, and the client mode does the rest once
 * the link is up. One request = at most one page, never a retry; one per WLCP_BTHOOK_PAGE_GAP_MS, none after PG_FAILS without a channel.
 * All calls from the worker. The handler object belongs to the stack while registered: static, never freed, never registered twice.
 * ==================================================================================================================== */
#ifndef WLCP_BTHOOK_PAGE_ON
#define WLCP_BTHOOK_PAGE_ON "/mnt/persist/wlcp/BT_PAGE_ON"          /* switch, read for every request */
#endif
#ifndef WLCP_BTHOOK_PGUARD
#define WLCP_BTHOOK_PGUARD "/ramdisk/wlcp/bt-page-trying"           /* from before the page until its result; present at start: no page */
#endif
#ifndef WLCP_BTHOOK_PAGE_WAIT_MS
#define WLCP_BTHOOK_PAGE_WAIT_MS 30000u        /* a request waits this long for a quiet stack */
#endif
#ifndef WLCP_BTHOOK_PAGE_TIMEOUT_MS
#define WLCP_BTHOOK_PAGE_TIMEOUT_MS 12000u     /* the stack's page timeout is 5.12 s */
#endif
#ifndef WLCP_BTHOOK_PAGE_HOLD_MS
#define WLCP_BTHOOK_PAGE_HOLD_MS 60000u        /* link up, but no iAP2 channel within this time: the link is given up */
#endif
#ifndef WLCP_BTHOOK_PAGE_GAP_MS
#define WLCP_BTHOOK_PAGE_GAP_MS 120000u
#endif
#define PG_FAILS        3u
#define PG_HSIZE        0x7cu                  /* CmgrHandler: CMGR_RegisterHandler clears this much (0x2435f0) */
#define PG_PAD          0x44u                  /* behind it: must stay as it is */
#define PG_FILL         0xa5u
#define PG_ERR          0x10u                  /* the handler's error code of a failed page (4 = page timeout) */
#define A_BT_INIT       (A_BT + 0x271u)        /* stack state: ME_CreateLink refuses above 1 (0x1dd4b4) */

typedef struct {
    uint32_t (*add)(void *h, void (*cb)(void *h, uint8_t ev, uint16_t status));     /* 0 */
    uint32_t (*create)(void *h, const uint8_t *addr);                               /* 2 = page started, 0 = link is up already (no event) */
    uint32_t (*remove)(void *h);                                                    /* gives the link up */
    uint32_t (*del)(void *h);                                                       /* 0; 5 = it still has a link */
    void (*lock)(void);                                                             /* the stack's recursive lock */
    void (*unlock)(void);
} bt_papi;

static const bt_func g_funcs_page[] = {
#include "bthook_ids_page.h"
};

#ifdef WLCP_BTHOOK_TEST
extern bt_papi wlcp_test_papi;
#define PAPI (&wlcp_test_papi)
#else
static const bt_papi g_papi = {
    (uint32_t (*)(void *, void (*)(void *, uint8_t, uint16_t)))(uintptr_t)A_CM_REGISTER,
    (uint32_t (*)(void *, const uint8_t *))(uintptr_t)A_CM_CREATE,
    (uint32_t (*)(void *))(uintptr_t)A_CM_REMOVE,
    (uint32_t (*)(void *))(uintptr_t)A_CM_DEREGISTER,
    (void (*)(void))(uintptr_t)A_OS_LOCK,
    (void (*)(void))(uintptr_t)A_OS_UNLOCK,
};
#define PAPI (&g_papi)
#endif

enum { PG_IDLE = 0, PG_WAIT, PG_PAGING, PG_UP };
static uint8_t g_pgh[PG_HSIZE + PG_PAD] __attribute__((aligned(8)));
static volatile int g_pg_up, g_pg_failed, g_pg_gone;    /* the callback's events, under g_mx */
static volatile unsigned g_pg_err;
static int g_pg_ok;                         /* paging possible in this btstack run */
static char g_pg_why[160];                  /* why not */
static int p_state, p_any;                  /* worker only from here on: PG_*; a page was made in this run */
static unsigned p_fails, p_cl_n, p_srv_n;   /* pages without an iAP2 channel in a row; the channel counters when the page started */
static uint64_t p_t, p_last;
static const char *p_why;
static char p_ts[24];

#ifdef WLCP_BTHOOK_TEST
unsigned wlcp_test_pg(int i) { return i == 0 ? (unsigned)p_state : i == 1 ? (unsigned)g_pg_ok : p_fails; }
#endif

/* connection manager event (stack thread, under the stack's lock): stored, nothing else. 1 = link up (status 0) or page failed, 3 = link gone */
static void pg_cb(void *h, uint8_t ev, uint16_t status)
{
    if (h != (void *)g_pgh || (ev != 1 && ev != 3)) return;
    pthread_mutex_lock(&g_mx);
    if (ev == 3) g_pg_gone = 1;
    else if (status == 0) g_pg_up = 1;
    else { g_pg_err = g_pgh[PG_ERR]; g_pg_failed = 1; }
    pthread_mutex_unlock(&g_mx);
    wake();
}

/* library constructor (bridge mode), after client_init */
static void page_init(void)
{
    unsigned i;
    uint8_t b[48];
    if (!g_client) { snprintf(g_pg_why, sizeof g_pg_why, "client open mode is off"); return; }
    for (i = 0; i < sizeof g_funcs_page / sizeof g_funcs_page[0] && !g_pg_why[0]; i++)
        if (!bt_read(g_funcs_page[i].addr, b, g_funcs_page[i].len) || memcmp(b, g_funcs_page[i].b, g_funcs_page[i].len) != 0)
            snprintf(g_pg_why, sizeof g_pg_why, "identity mismatch at 0x%06x (%s)", g_funcs_page[i].addr, g_funcs_page[i].name);
    if (!g_pg_why[0] && file_exists_(WLCP_BTHOOK_PGUARD))
        snprintf(g_pg_why, sizeof g_pg_why, "marker %s exists (btstack restarted during a page?)", WLCP_BTHOOK_PGUARD);
    g_pg_ok = !g_pg_why[0];
    blog("bt page: %s%s", g_pg_ok ? "available (switch read per request)" : "unavailable: ", g_pg_why);
}

/* why no page may be made at all now (NULL: it may) */
static const char *pg_refused(void)
{
    if (!g_pg_ok) return g_pg_why;
    if (!g_client || g_cl_state == CL_DEAD) return "client mode stopped for this btstack run";
    if (!file_exists_(WLCP_BTHOOK_PAGE_ON)) return "the phone's link is down and paging is off (no " WLCP_BTHOOK_PAGE_ON ")";
    if (!g_have_st) return "no stored iAP2 phone";
    if (g_open || g_pend || g_ind) return "an iAP2 channel exists";
    if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) return "kill switch present";
    if (!file_exists_(WLCP_BTHOOK_CLIENT_ON)) return WLCP_BTHOOK_CLIENT_ON " was removed";
    if (!recv_listening()) return "the receiver is not listening (a cable session?)";
    return NULL;
}

/* why the stack cannot take a page right now (NULL: quiet). Two link set-ups at once crash its Device ID client, so every entry of the device
 * table must be free or connected. *there: the phone has an entry */
static const char *pg_busy(int *there)
{
    uint8_t e[RDEV_READ];
    unsigned i, nfree = 0;
    const char *why = NULL;
    *there = 0;
    if (w_att || g_cl_state != CL_IDLE || g_sock >= 0) return "an attempt or a channel of ours is not finished";
    if (!bt_read(A_BT_INIT, e, 1) || e[0] > 1) return "the stack is not ready";
    for (i = 0; i < RDEV_N; i++) {
        if (!bt_read(RDEV_TAB + i * RDEV_SIZE, e, sizeof e)) return "the device table is not readable";
        if (e[RDEV_STATE] == 0) { nfree++; continue; }
        if (memcmp(e + RDEV_ADDR, g_st, 6) == 0) *there = 1;
        if (e[RDEV_STATE] != RDEV_CONNECTED) why = "another link is being set up or torn down";
    }
    return why ? why : nfree ? NULL : "the device table is full";
}

/* the handler leaves the stack. What is left of a link without a channel goes with it; a link with other channels (calls, audio) stays */
static void pg_end(const char *why, int link)
{
    uint32_t r1 = 0, r2 = 0;
    unsigned i;
    if (link) r1 = PAPI->remove(g_pgh);
    r2 = PAPI->del(g_pgh);
    if (r2 != 0 && !link) { r1 = PAPI->remove(g_pgh); r2 = PAPI->del(g_pgh); }
    unlink(WLCP_BTHOOK_PGUARD);
    p_state = PG_IDLE;
    blog("bt page: %s; handler removed (rc %u, %u)", why, (unsigned)r1, (unsigned)r2);
    for (i = 0; i < PG_PAD && g_pgh[PG_HSIZE + i] == PG_FILL; i++) {}
    if (r2 != 0 || i < PG_PAD) {                            /* the object stays with the stack: it is never used again */
        g_pg_ok = 0;
        snprintf(g_pg_why, sizeof g_pg_why, "paging stopped for this btstack run (%s)", r2 != 0 ? "the handler could not be removed" : "the handler is larger than known");
        blog("bt page: %s", g_pg_why);
    }
}

static void pg_start(uint64_t now)
{
    static const char txt[] = "page\n";
    const char *busy;
    uint32_t rc;
    unsigned i;
    int there;
    (void)mk_marker(WLCP_BTHOOK_PGUARD, txt, sizeof txt - 1);
    if (!file_exists_(WLCP_BTHOOK_PGUARD)) { p_state = PG_IDLE; blog("bt page: cannot create the marker %s: no page", WLCP_BTHOOK_PGUARD); return; }
    for (i = 0; i < PG_PAD; i++) ((volatile uint8_t *)g_pgh)[PG_HSIZE + i] = PG_FILL;
    pthread_mutex_lock(&g_mx);
    g_pg_up = g_pg_failed = g_pg_gone = 0;
    pthread_mutex_unlock(&g_mx);
    p_cl_n = g_cl_nopen; p_srv_n = g_srv_open_n;
    rc = PAPI->add(g_pgh, pg_cb);
    if (rc != 0) {
        p_state = PG_IDLE;
        g_pg_ok = 0;
        snprintf(g_pg_why, sizeof g_pg_why, "paging stopped for this btstack run (CMGR_RegisterHandler rc=%u)", (unsigned)rc);
        unlink(WLCP_BTHOOK_PGUARD);
        blog("bt page: %s", g_pg_why);
        return;
    }
    PAPI->lock();                                           /* nobody starts a link between the last look and our page */
    busy = pg_busy(&there);
    if (busy == NULL && !there) rc = PAPI->create(g_pgh, g_st);
    PAPI->unlock();
    if (busy != NULL || there) {                            /* back to waiting (pg_tick looks again) */
        pg_end(busy ? busy : "the phone is connected already", 0);
        if (g_pg_ok) p_state = PG_WAIT;
        return;
    }
    p_any = 1; p_last = p_t = now; p_fails++;               /* (a channel sets p_fails back) */
    blog("bt page: phone #%04x is paged once (request ts_ms %s), CMGR_CreateDataLink rc=%u", phone_id(g_st), p_ts, (unsigned)rc);
    if (rc == 2) p_state = PG_PAGING;
    else if (rc == 0) { p_state = PG_UP; unlink(WLCP_BTHOOK_PGUARD); }
    else pg_end("the stack refused the page", 0);
    if (g_rlatch && p_state != PG_IDLE) { g_rlatch = 0; blog("bt release latch cleared: the phone is paged after a lost session"); }
}

/* a reopen request with page=1 while the phone's link is down */
static void pg_request(uint64_t now, const char *ts)
{
    const char *why = pg_refused();
    unsigned i;
    if (why == NULL && p_state != PG_IDLE) why = "an earlier page is not finished";
    if (why == NULL && p_any && now - p_last < WLCP_BTHOOK_PAGE_GAP_MS) why = "rate limit: the last page was too short ago";
    if (why == NULL && p_fails >= PG_FAILS) why = "3 pages in a row brought no iAP2 channel: none until the phone comes by itself";
    if (why != NULL) { blog("bt page: request (airplayd ts_ms %s) ignored: %s", ts, why); return; }
    for (i = 0; i < sizeof p_ts; i++) p_ts[i] = ts[i];
    p_state = PG_WAIT;
    p_t = now;
    p_why = NULL;
}

/* one step; called by the bridge loop on every wake-up, after ro_tick */
static void pg_tick(void)
{
    uint64_t now = now_ms();
    int up, failed, gone, there, opened = g_cl_nopen != p_cl_n || g_srv_open_n != p_srv_n;
    char why[96];
    if (p_fails && opened) p_fails = 0;
    if (p_state == PG_IDLE) return;
    if (p_state == PG_WAIT) {
        const char *no = pg_refused();
        if (no == NULL) {
            no = pg_busy(&there);
            if (there) no = no ? no : "the phone is connected already";
            else if (no == NULL) { pg_start(now); return; }
            if (now - p_t < WLCP_BTHOOK_PAGE_WAIT_MS && !(there && w_up && !g_cand)) { p_why = no; return; }
        }
        p_state = PG_IDLE;
        blog("bt page: request (airplayd ts_ms %s) dropped without a page: %s", p_ts, no);
        return;
    }
    pthread_mutex_lock(&g_mx);
    up = g_pg_up; failed = g_pg_failed; gone = g_pg_gone;
    pthread_mutex_unlock(&g_mx);
    if (p_state == PG_PAGING) {
        if (failed) { snprintf(why, sizeof why, "the phone did not answer (error %u%s), no retry", g_pg_err, g_pg_err == 4 ? ", page timeout" : ""); pg_end(why, 0); }
        else if (gone) pg_end("the link went down while it was set up", 1);
        else if (up) {
            unlink(WLCP_BTHOOK_PGUARD);
            p_state = PG_UP;
            p_t = now;
            blog("bt page: the link is up %u ms after the page: the client mode opens the iAP2 channel", (unsigned)(now - p_last));
        } else if (now - p_t >= WLCP_BTHOOK_PAGE_TIMEOUT_MS) pg_end("no result from the stack in time", 1);
        return;
    }
    /* PG_UP: our handler holds the link until the iAP2 channel has come and gone (removed earlier, the stack would drop the link) */
    if (gone) pg_end("the link is down", 1);
    else if (g_open || g_pend || g_ind || w_att) return;
    else if (opened) pg_end("the iAP2 channel is closed", 1);
    else if (now - p_t >= WLCP_BTHOOK_PAGE_HOLD_MS) pg_end("no iAP2 channel came: the link is given up", 1);
}

/* the request file: one line per request, accepted or ignored */
static void ro_poll(uint64_t now)
{
    char ts[24], rate[96];
    const char *why = NULL;
    int page = 0;
    int v = req_take(WLCP_BTHOOK_REOPEN_REQ, "bt reopen", ts, sizeof ts, &o_unlink_logged, &page);
    if (v == -1) return;
    if (v == -2) why = "not a regular file (FIFO, symlink, ...): removed unread";
    else if (v == 0) why = "not a v=1 request";
    else if (!g_client) why = "client open mode is off";
    else if (g_cl_state == CL_DEAD) why = "client mode stopped for this btstack run";
    else if (page && (!w_up || g_cand)) { pg_request(now, ts); return; }   /* the lost session's phone (the stored one) has no link */
    else if (!g_have_last) why = "no last iAP2 phone known yet";
    else if (!w_up) why = "the link of the last iAP2 phone is not up (its next link-up opens by itself)";
    else if (g_open && g_bchan == g_cchan) why = "our client channel is open: nothing to reopen";
    else if (g_open) why = "the phone's iAP2 channel is open: nothing to reopen";
    else if (g_pend || g_ind) why = "the phone is opening its iAP2 channel: nothing to reopen";
    else if (w_att) why = "an attempt of ours is already running";
    else if (o_armed) why = "an earlier request is still waiting";
    else if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) why = "kill switch present";
    else if (!file_exists_(WLCP_BTHOOK_CLIENT_ON)) why = WLCP_BTHOOK_CLIENT_ON " was removed";
    else if (!recv_listening()) why = "the receiver is not listening (" WLCP_BTHOOK_RECV_STATE " does not say state=listening: a cable session?)";
    else if (o_acc_any && now - o_last_acc < WLCP_BTHOOK_REOPEN_GAP_MS) {
        snprintf(rate, sizeof rate, "rate limit: one accepted request per %u s (the last one %u ms ago)", WLCP_BTHOOK_REOPEN_GAP_MS / 1000u,
                 (unsigned)(now - o_last_acc));
        why = rate;
    } else if (o_nacc >= RO_PER_LINK) why = "rate limit: 2 requests were accepted during this link-up already";
    if (why != NULL) { blog("bt reopen: request (airplayd ts_ms %s) ignored: %s", ts, why); return; }
    o_acc_any = 1;
    o_last_acc = now;
    o_nacc++;
    {
        unsigned i;
        for (i = 0; i < sizeof o_ts; i++) o_ts[i] = ts[i];  /* byte loop: no memcpy import */
    }
    o_armed = 1;
    o_t = now;
    o_why = now < w_next ? "5 s pause after an earlier failed try" : "not yet looked at";
    o_tries = w_tries;
    o_done = w_done;
    w_tries = 0;
    w_done = 0;
    w_once &= ~(ONCE_DEFER | ONCE_KILL | ONCE_SWITCH | ONCE_DAEMON);
    blog("bt reopen: request (airplayd ts_ms %s) accepted: link of phone #%04x is up, no iAP2 channel (this link-up had %s, %u attempts): "
         "our attempt may start once the link has been up %u ms (waits at most %u s)", ts, phone_id(g_last), o_done ? "a channel" : "no channel",
         o_tries, WLCP_BTHOOK_CL_DELAY_MS, WLCP_BTHOOK_REOPEN_WAIT_MS / 1000u);
    if (g_rlatch) { g_rlatch = 0; blog("bt release latch cleared: a bt reopen request was accepted"); }
}

/* one step of the reopen request; called by the bridge loop on every wake-up, after cl_tick */
static void ro_tick(void)
{
    uint64_t now = now_ms();
    if (o_armed) {
        const char *drop = !g_client || g_cl_state == CL_DEAD ? "client mode stopped" : !w_up ? "the link of the last iAP2 phone went down" :
                           g_open || g_pend || g_ind ? "the phone opens its own iAP2 channel" : NULL;
        if (drop != NULL) {
            o_armed = 0;
            blog("bt reopen: request (airplayd ts_ms %s) dropped: %s", o_ts, drop);
        } else if (now - o_t >= WLCP_BTHOOK_REOPEN_WAIT_MS) {
            ro_disarm();                                    /* no attempt of this request: the link-up's gates as before it */
            blog("bt reopen: request (airplayd ts_ms %s) expired after %u s without an attempt (last reason: %s)", o_ts,
                 WLCP_BTHOOK_REOPEN_WAIT_MS / 1000u, o_why);
        }
    }
    if (now - o_poll >= WLCP_BTHOOK_REOPEN_POLL_MS) { o_poll = now; ro_poll(now); }
}

/* ====================================================================================================================
 * BT release (README "BT release"): the phone sent disableBluetooth inside a running wireless session (airplayd writes the request file
 * /ramdisk/wlcp/bt-release); the library closes the open iAP2 RFCOMM channel, as every working receiver does: the one the phone opened to our
 * server channel, or (review F1) our own client channel when that is the open one. Only in libwlcp_bthook_bridge.so, mode bridge. Possible
 * only when the client identity check (capi_init) passed at library start and no marker of an unfinished release exists; the switch
 * BT_RELEASE_ON is read for every request (on / off without a btstack restart). From the worker thread, at most once per open of each
 * channel, WLCP_BTHOOK_RELEASE_DELAY_MS (0: the next worker round) after the request was seen: RF_CloseChannel(g_chan), or cl_close() for our
 * client channel (state re-checked under g_mx, 0x12 stops the client mode, event 4 awaited). A server channel stays registered (the stack's
 * channel close 0x203794 puts it back on its server's list, 0x203a5c; only RF_DeregisterServerChannel 0x2042d4 frees it), so the phone can
 * open iAP2 again later. In client mode an accepted release sets the latch g_rlatch (review F1b, see there).
 * ==================================================================================================================== */
#ifndef WLCP_BTHOOK_RELEASE_ON
#define WLCP_BTHOOK_RELEASE_ON "/mnt/persist/wlcp/BT_RELEASE_ON"     /* switch, read for every request */
#endif
#ifndef WLCP_BTHOOK_RELEASE_REQ
#define WLCP_BTHOOK_RELEASE_REQ "/ramdisk/wlcp/bt-release"           /* request of airplayd ("v=1\nts_ms=<ms>\n"); removed as soon as it is read */
#endif
#ifndef WLCP_BTHOOK_RGUARD
#define WLCP_BTHOOK_RGUARD "/ramdisk/wlcp/bt-release-trying"         /* from before RF_CloseChannel until the close event or a final answer */
#endif
#ifndef WLCP_BTHOOK_RELEASE_DELAY_MS
#define WLCP_BTHOOK_RELEASE_DELAY_MS 0u        /* request seen -> RF_CloseChannel at once (as another receiver: disableBluetooth drops Bluetooth right away) */
#endif
#ifndef WLCP_BTHOOK_RELEASE_POLL_MS
#define WLCP_BTHOOK_RELEASE_POLL_MS 500u       /* the request file is looked at no more often than this */
#endif
enum { RL_IDLE = 0, RL_SCHED, RL_WAIT };
static int g_rel_ok;                        /* release possible in this btstack run (identity ok, no marker at start, no 0x12 answer) */
static char g_rel_why[200];                 /* why not */
static int r_state;                         /* worker only: RL_* */
static int r_cl;                            /* the release is for our client channel g_cchan (else the server channel g_chan) */
static unsigned r_open, r_done, r_cdone;    /* the open the release is for (g_srv_open_n or g_cl_nopen) / the last open of the server channel and
                                               of our client channel a close was called for */
static uint64_t r_due, r_poll, r_t, l_poll;
static int r_stuck, r_unlink_logged;
#ifndef WLCP_BTHOOK_LATCH_POLL_MS
#define WLCP_BTHOOK_LATCH_POLL_MS 500u         /* review F1b: the session state file is looked at no more often than this while latched */
#endif

#ifdef WLCP_BTHOOK_TEST
unsigned wlcp_test_rel(int i)
{
    switch (i) {
    case 0: return (unsigned)r_state; case 1: return (unsigned)g_rel_ok;
    case 2: return (unsigned)g_capi_ok; case 3: return g_srv_open_n;
    case 4: return (unsigned)r_cl;
    default: return 0;
    }
}
#endif

/* library constructor (bridge mode), after capi_init: one line, release possible or not */
static void release_init(void)
{
    if (!g_capi_ok) snprintf(g_rel_why, sizeof g_rel_why, "%s", g_capi_why);
    else if (file_exists_(WLCP_BTHOOK_RGUARD))
        snprintf(g_rel_why, sizeof g_rel_why, "marker %s exists (a release did not finish, btstack restarted during it?)", WLCP_BTHOOK_RGUARD);
    else { g_rel_ok = 1; blog("bt release: available (switch read per request)"); return; }
    blog("bt release: unavailable: %s", g_rel_why);
}

/* the channel the release is for is still open, and still the same open */
static int rel_cur(void)
{
    return r_cl ? g_open && g_bchan == g_cchan && g_cl_nopen == r_open : g_open && g_bchan == g_chan && g_srv_open_n == r_open;
}

/* review F1b: the wireless session is over when wlcpd's state file is gone or says state=closed (read only, regular file only). Anything
 * else (a session state, a file that is not a regular file, an unknown format) keeps the latch. NULL = not over. */
static const char *session_over(void)
{
    char t[128];
    int n = small_read(WLCP_BTHOOK_SESSION_STATE, t, sizeof t);
    if (n == -1) return "the wireless session is over (" WLCP_BTHOOK_SESSION_STATE " is gone)";
    if (n >= 4 && t[0] == 'v' && t[1] == '=' && t[2] == '1' && t[3] == '\n' && kv_is(t, "state=", "closed"))
        return "the wireless session is over (" WLCP_BTHOOK_SESSION_STATE " says state=closed)";
    return NULL;
}

/* RF_CloseChannel on the server channel (the phone's open), or cl_close on our client channel. Same answers as for our client channel (cl_close, README "Client open" table):
 * 2 (or 0) = disconnect started (state 2 -> DISC sent, state 4, 0x2032d0), the close event 4 follows; 0x13 = being disconnected already,
 * event 4 follows; 1 = the stack started nothing (empty slot: event 4 came between our check and the call, or the channel is in another
 * state); 0x12 = mux / slot index out of range (0x202628), impossible for an object the stack opened: release stops for this btstack run. */
static void rel_close(void)
{
    uint32_t rc;
    r_state = RL_IDLE;
    if (!rel_cur()) { blog("bt release: pending release dropped: the %s closed or changed", r_cl ? "client channel" : "phone's channel"); return; }
    if (r_cl) r_cdone = r_open; else r_done = r_open;       /* never a second call for this open, whatever the answer */
    {
        static const char txt[] = "release\n";              /* fixed length: no strlen import (the probe's import list is unchanged) */
        (void)mk_marker(WLCP_BTHOOK_RGUARD, txt, sizeof txt - 1);
    }
    if (!file_exists_(WLCP_BTHOOK_RGUARD)) { blog("bt release: cannot create the marker %s: no release", WLCP_BTHOOK_RGUARD); return; }
    if (r_cl) {                                             /* review F1: our own client channel, through the client mode's close */
        rc = cl_close("bt release");
        if (rc == 0x12) {                                   /* cl_close stopped the client mode (logged there) */
            unlink(WLCP_BTHOOK_RGUARD);
            blog("bt release: our client channel: RF_CloseChannel rc=0x12, marker removed");
            return;
        }
        if (rc == 1) {
            unlink(WLCP_BTHOOK_RGUARD);
            blog("bt release: our client channel: RF_CloseChannel rc=1: the stack started no close, nothing more for this connection");
            return;
        }
        r_state = RL_WAIT;
        r_t = now_ms();
        r_stuck = 0;
        blog("bt release: our client channel: RF_CloseChannel rc=%u, waiting for the close event", (unsigned)rc);
        return;
    }
    rc = CAPI->rf_close(g_chan);
    if (rc == 0x12) {
        g_rel_ok = 0;
        snprintf(g_rel_why, sizeof g_rel_why, "RF_CloseChannel answered 0x12 earlier in this btstack run");
        unlink(WLCP_BTHOOK_RGUARD);
        blog("bt release: RF_CloseChannel rc=0x12: invariant violated (index check), release stops for this btstack run");
        return;
    }
    if (rc == 1) {
        unlink(WLCP_BTHOOK_RGUARD);
        blog("bt release: RF_CloseChannel rc=1: the stack started no close (channel not open in its slot), nothing more for this connection");
        return;
    }
    r_state = RL_WAIT;
    r_t = now_ms();
    r_stuck = 0;
    blog("bt release: RF_CloseChannel rc=%u: %s", (unsigned)rc, rc == 0 || rc == 2 ? "disconnect started, waiting for the close event" :
         rc == 0x13 ? "already being disconnected, waiting for the close event" : "unexpected answer, waiting for the close event (marker kept until then)");
}

/* the request file: read, removed (always: one request = one decision), then accepted or ignored, one line either way */
static void rel_poll(uint64_t now)
{
    char ts[24];
    const char *why = NULL;
    int v = req_take(WLCP_BTHOOK_RELEASE_REQ, "bt release", ts, sizeof ts, &r_unlink_logged, NULL), cl;
    if (v == -1) return;
    cl = g_bchan == g_cchan;
    if (v == -2) why = "not a regular file (FIFO, symlink, ...): removed unread";
    else if (v == 0) why = "not a v=1 request";
    else if (!file_exists_(WLCP_BTHOOK_RELEASE_ON)) why = "switch " WLCP_BTHOOK_RELEASE_ON " is off";
    else if (!g_rel_ok) why = g_rel_why;
    else if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) why = "kill switch present";
    else if (!g_open) why = "no open iAP2 channel";
    else if (r_state != RL_IDLE) why = "a release is already pending or running";
    else if (cl ? r_cdone == g_cl_nopen : r_done == g_srv_open_n) why = "this connection was already released once";
    else if (cl && g_cl_state != CL_OPEN) why = "our client channel is not in the open state";
    if (why != NULL) { blog("bt release: request (airplayd ts_ms %s) ignored: %s", ts, why); return; }
    r_state = RL_SCHED;
    r_cl = cl;
    r_open = cl ? g_cl_nopen : g_srv_open_n;
    r_due = now + WLCP_BTHOOK_RELEASE_DELAY_MS;
    blog("bt release: request (airplayd ts_ms %s) accepted: RF_CloseChannel on %s in %u ms", ts,
         cl ? "our own iAP2 client channel to the phone" : "the phone's iAP2 channel", WLCP_BTHOOK_RELEASE_DELAY_MS);
    if (g_client && !g_rlatch) {
        g_rlatch = 1;
        l_poll = now;
        blog("bt release latch set: no automatic client attempt until a bt reopen request is accepted, the wireless session is over (%s gone or "
             "state=closed) or btstack restarts", WLCP_BTHOOK_SESSION_STATE);
    }
}

/* one step of the release; called by the bridge loop on every wake-up (at least every 1000 ms, and at the due time of a pending release) */
static void rel_tick(void)
{
    uint64_t now = now_ms();
    int srv_open = rel_cur();
    if (r_state == RL_WAIT && !srv_open) {
        r_state = RL_IDLE;
        unlink(WLCP_BTHOOK_RGUARD);
        blog(r_cl ? "bt release: our iAP2 client channel to the phone is closed, marker removed"
                  : "bt release: the phone's iAP2 channel is closed (the server channel stays registered), marker removed");
    }
    if (r_state == RL_WAIT && !r_stuck && now - r_t >= CL_STUCK_MS) {
        r_stuck = 1;
        blog("bt release: the channel has not closed %u s after RF_CloseChannel (marker kept)", CL_STUCK_MS / 1000u);
    }
    if (r_state == RL_SCHED && !srv_open) {
        r_state = RL_IDLE;
        blog("bt release: pending release dropped: %s", !g_open ? "the phone closed the channel first" : "another connection is open now");
    }
    if (r_state == RL_SCHED && now >= r_due) rel_close();
    if (now - r_poll >= WLCP_BTHOOK_RELEASE_POLL_MS) { r_poll = now; rel_poll(now); }
    if (g_rlatch && now - l_poll >= WLCP_BTHOOK_LATCH_POLL_MS) {
        const char *over;
        l_poll = now;
        over = session_over();
        if (over != NULL) { g_rlatch = 0; blog("bt release latch cleared: %s", over); }
    }
}
#endif /* WLCP_BTHOOK_BRIDGE */

/* the pending open is over. Not when g_ind is set again: the phone dropped its request after our answer and sent a new one, which waits for
 * the next round (g_pend and g_ind of a new request are set together under g_mx) */
static void pend_clear(void)
{
    pthread_mutex_lock(&g_mx);
    if (!g_ind) g_pend = 0;
    pthread_mutex_unlock(&g_mx);
}

#ifdef WLCP_BTHOOK_TEST
void (*wlcp_test_pend_hook)(void);              /* host test: called between the worker's clock and its look at the pending open */
#endif
static void bridge_loop(void)
{
    for (;;) {
        struct pollfd pf[2];
        unsigned np = 0;
        int to = 1000, i, any_free = 0, is_open, is_pend, lost = 0;
        uint64_t now;
        char junk[64];
        pf[np].fd = g_wake[0]; pf[np].events = POLLIN; pf[np].revents = 0; np++;
        pthread_mutex_lock(&g_mx);
        for (i = 0; i < (int)NPKT; i++) if (!g_pbusy[i]) any_free = 1;
        pthread_mutex_unlock(&g_mx);
        if (g_sock >= 0) {
            pf[np].fd = g_sock;
            pf[np].events = (short)((any_free ? POLLIN : 0) | (g_rhead != g_rtail ? POLLOUT : 0));
            pf[np].revents = 0;
            np++;
        } else if (g_open) {
            now = now_ms();
            to = g_next_try > now ? (int)(g_next_try - now) : 0;
        }
#ifdef WLCP_BTHOOK_BRIDGE
        if (g_client) {
            if (to > (int)WLCP_BTHOOK_CL_TICK_MS) to = (int)WLCP_BTHOOK_CL_TICK_MS;
            if (g_cl_busy && !g_open && np > 1) np = 1;    /* our attempt holds the socket: nothing is read or written before our channel opens */
        }
        if (r_state == RL_SCHED) {                       /* a pending BT release: wake up when it is due */
            uint64_t t = now_ms();
            int left = r_due > t ? (int)(r_due - t) : 0;
            if (to > left) to = left;
        }
#endif
        if (poll(pf, np, to) > 0 && (pf[0].revents & POLLIN)) {
            ssize_t n = read(g_wake[0], junk, sizeof junk);
            (void)n;
        }
#ifdef WLCP_BTHOOK_BRIDGE
        cl_tick();
        ro_tick();
        pg_tick();
        rel_tick();
#endif
        if (g_ind) {                                      /* review F6: an open indication waits for our answer */
            uint32_t rc;
            int e;
#ifdef WLCP_BTHOOK_BRIDGE
            cl_abort();                                   /* the phone wins over an attempt of ours that is not open yet */
#endif
            if (g_sock >= 0) sock_close("new phone connection");      /* one daemon connection = one phone link: always a fresh one */
            e = bridge_connect();
            g_ind = 0;
            if (e == 0) {
                rc = API->respond(g_chan, 1);
                blog("rfcomm open indication: daemon reachable (127.0.0.1:%u), accepted, RF_RespondChannel rc=%u", g_port, (unsigned)rc);
                if (rc != 0 && rc != 2) { pend_clear(); sock_close("RF_RespondChannel failed"); }
            } else {
                rc = API->respond(g_chan, 0);
                pend_clear();
                blog("rfcomm open indication: refused, no daemon on 127.0.0.1:%u (errno %d), RF_RespondChannel rc=%u", g_port, e, (unsigned)rc);
            }
        }
        now = now_ms();                                   /* before the lock: an indication may come after it, so a deadline, no difference */
#ifdef WLCP_BTHOOK_TEST
        if (wlcp_test_pend_hook) wlcp_test_pend_hook();
#endif
        pthread_mutex_lock(&g_mx);
        if (g_pend && !g_open && now > g_pend_since + 30000u) { g_pend = 0; lost = 1; }  /* accepted, but the phone never completed the open */
        is_open = g_open; is_pend = g_pend;               /* one look for the rest of the round; a later change wakes the worker again */
        pthread_mutex_unlock(&g_mx);
        if (lost) blog("rfcomm open did not follow the accepted indication within 30 s: connection forgotten");
#ifdef WLCP_BTHOOK_BRIDGE
        if (!is_open && !is_pend && !g_cl_busy) {
#else
        if (!is_open && !is_pend) {
#endif
            if (g_sock >= 0) sock_close("rfcomm closed");
            g_conn_logged = 0;
            g_next_try = 0;
            continue;
        }
        if (!is_open) continue;                           /* accepted, waiting for event 2 */
        if (g_sock < 0) {
            now = now_ms();
            if (now >= g_next_try) {
                int e = bridge_connect();
                if (e == 0) { blog("daemon connected (127.0.0.1:%u)", g_port); g_conn_logged = 0; }
                else {
                    g_next_try = now + WLCP_BTHOOK_RETRY_MS;
                    if (!g_conn_logged) { blog("daemon not reachable on 127.0.0.1:%u (errno %d), data is dropped, retrying", g_port, e); g_conn_logged = 1; }
                }
            }
        }
        if (g_sock >= 0) {
            pump_to_socket();
            pump_to_rfcomm();
        }
    }
}

/* ---- registration ---- */
#ifndef WLCP_BTHOOK_BRIDGE
static void touch_file(const char *path, const char *txt)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        ssize_t n = write(fd, txt, strlen(txt));
        (void)n;
        close(fd);
    }
}
#endif

/* recs = how many records had an SDP_AddRecord call; the last of them may have FAILED after the stack inserted it into its list (review F11:
 * 0x2072cc inserts, 0x204a58 can still return non-zero), so every record that was handed in is removed again; SDP_RemoveRecord answers 1
 * harmlessly for one that is not on the list. */
static void rollback(int recs)
{
    uint32_t rc;
    if (recs >= 2) { rc = API->sdp_remove(g_rec2); blog("rollback: SDP_RemoveRecord(CarPlay) rc=%u", (unsigned)rc); }
    if (recs >= 1) { rc = API->sdp_remove(g_rec1); blog("rollback: SDP_RemoveRecord(iAP2) rc=%u", (unsigned)rc); }
    rc = API->dereg_server(g_chan, g_svc);
    blog("rollback: RF_DeregisterServerChannel rc=%u%s", (unsigned)rc, rc != 0 ? " (channel stays registered, callback is permanent)" : "");
}

/* Returns 0 when everything is registered. The guard marker exists from before the first btstack call until the end (also on rollback). */
static int do_register(void)
{
    uint32_t rc;
    unsigned id;
    if (file_exists_(WLCP_BTHOOK_GUARD)) { blog("guard marker already present, not registering"); return 1; }
    touch_file(WLCP_BTHOOK_GUARD, "registering\n");
    if (!file_exists_(WLCP_BTHOOK_GUARD)) { blog("cannot create the guard marker, not registering"); return 1; }
    blog("registering: guard marker written");
    g_allow_nodaemon = g_rmode == M_REGISTER && file_exists_(WLCP_BTHOOK_ACCEPT);
    if (g_rmode == M_REGISTER) blog("level 2b: the phone's RFCOMM open will be %s", g_allow_nodaemon ? "ACCEPTED (config marker " WLCP_BTHOOK_ACCEPT ")" : "refused");

    memset(g_chan, 0, sizeof g_chan);
    memset(g_svc, 0, sizeof g_svc);
    w32(g_chan, 8, P2U((const void *)rf_cb));
    w16(g_chan, 0xc, RF_FRAME);
    g_chan[0xe] = 0;
    rc = API->reg_server(g_chan, g_svc, RF_CREDIT);
    id = g_svc[0];
    blog("RF_RegisterServerChannel rc=%u channel=%u", (unsigned)rc, id);
    if (rc != 0) { unlink(WLCP_BTHOOK_GUARD); return 1; }
    if (id < RF_CHANNEL_MIN || id > RF_CHANNEL_MAX) {
        blog("channel %u is not a server channel (%u to %u), undoing", id, RF_CHANNEL_MIN, RF_CHANNEL_MAX);
        rollback(0);
        unlink(WLCP_BTHOOK_GUARD);
        return 1;
    }
    build_records(id);
    rc = API->sdp_add(g_rec1);
    blog("SDP_AddRecord(iAP2, channel %u) rc=%u", id, (unsigned)rc);
    if (rc != 0) { rollback(1); unlink(WLCP_BTHOOK_GUARD); return 1; }
    rc = API->sdp_add(g_rec2);
    blog("SDP_AddRecord(CarPlay) rc=%u", (unsigned)rc);
    if (rc != 0) { rollback(2); unlink(WLCP_BTHOOK_GUARD); return 1; }
    unlink(WLCP_BTHOOK_GUARD);
    blog("registered: RFCOMM channel %u, iAP2 and CarPlay SDP records, guard marker removed", id);
    return 0;
}

#ifdef WLCP_BTHOOK_BRIDGE
#ifndef WLCP_BTHOOK_BRIDGE_MIN_PRIO
#define WLCP_BTHOOK_BRIDGE_MIN_PRIO 10
#endif
#endif
static void reg_main(void)
{
#ifdef WLCP_BTHOOK_BRIDGE
    int la_ok = 0;
#endif
    sigset_t all;
    struct sched_param sp;
    int pol;
    unsigned waited = 0;
    int trig;
    struct timespec d;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);          /* also keeps SIGPIPE away: send() then returns EPIPE */
#ifdef WLCP_BTHOOK_BRIDGE
    /* Level 2c: this worker answers btstack's deferred RFCOMM open indications and pumps the data both ways, so it must not sit
     * below btstack's own threads (a priority-5 worker could be starved by them and the phone's open would time out). It keeps
     * the priority it inherited from the btstack thread that created it and is never lowered; only an inherited priority below
     * WLCP_BTHOOK_BRIDGE_MIN_PRIO is raised to it. The register / probe / plain libraries keep their priority-5 worker. */
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0) {
        int inh = sp.sched_priority;
        if (inh < WLCP_BTHOOK_BRIDGE_MIN_PRIO) {
            sp.sched_priority = WLCP_BTHOOK_BRIDGE_MIN_PRIO;
            blog("bridge worker: inherited priority %d raised to %d (rc %d)", inh, WLCP_BTHOOK_BRIDGE_MIN_PRIO,
                 pthread_setschedparam(pthread_self(), pol, &sp));
        } else
            blog("bridge worker: priority %d (inherited from btstack, policy %d)", inh, pol);
    }
#else
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && sp.sched_priority > 5) {
        sp.sched_priority = 5;
        pthread_setschedparam(pthread_self(), pol, &sp);
    }
#endif
    d.tv_sec = 0; d.tv_nsec = (long)WLCP_BTHOOK_POLL_MS * 1000000L;
    while (trig_seen() == 0 && waited < g_wait_ms) {
        while (nanosleep(&d, NULL) != 0 && errno == EINTR) {}
        waited += WLCP_BTHOOK_POLL_MS;
    }
    if (trig_seen() == 0) { blog("no start-up trigger within %u ms, giving up", g_wait_ms); return; }
    trig = trig_seen();
    thresh_restore();                                 /* the start-up messages are over: back to the stock trace threshold */
    if (g_rmode == M_ARM) blog("start-up trigger %d (%s), level 2a: nothing is registered", trig,
                               trig == 1 ? "Primary DID registered" : trig == 2 ? "DID registration failed" : "DID disabled");
    else blog("start-up trigger %d (%s), registering in %u ms", trig,
              trig == 1 ? "Primary DID registered" : trig == 2 ? "DID registration failed" : "DID disabled", WLCP_BTHOOK_DELAY_MS);
    d.tv_sec = WLCP_BTHOOK_DELAY_MS / 1000u; d.tv_nsec = (long)(WLCP_BTHOOK_DELAY_MS % 1000u) * 1000000L;
    while (nanosleep(&d, &d) != 0 && errno == EINTR) {}
    if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) { blog("kill switch present, not registering"); return; }
    if (bt_identity(1) != 0) return;
    if (bt_text_check() != 0) return;
    if (g_rmode == M_ARM) { blog("level 2a done: interposers, trigger, identity and text hash ok; no btstack function was called"); return; }
#ifdef WLCP_BTHOOK_BRIDGE
    la_ok = local_addr_store();                       /* the text hash matched: the data offset is this build's (not at level 2a: log only) */
#endif
    if (do_register() != 0) return;
#ifdef WLCP_BTHOOK_BRIDGE
    if (!la_ok) (void)local_addr_store();             /* not set before the registration: one more try (review L2) */
#endif
    if (g_rmode == M_REGISTER) { blog("level 2b done: registered; no daemon traffic at this level"); return; }
    bridge_loop();
}

static void *reg_thread(void *arg)
{
    (void)arg;
    reg_main();
    thresh_restore();                                 /* every way out of the worker: no-op when it already happened */
    return NULL;
}

/* constructor part of the register mode; 0 = armed and worker started */
static int register_start(int rmode)
{
    pthread_attr_t at;
    pthread_t th;
    if (bt_identity(1) != 0) return 1;
    memset(g_pool.lo, POOL_FILL, sizeof g_pool.lo);
    memset(g_pool.hi, POOL_FILL, sizeof g_pool.hi);
    if (pipe_high(g_wake) != 0) { blog("no wake pipe"); return 1; }
    fcntl(g_wake[0], F_SETFL, O_NONBLOCK); fcntl(g_wake[1], F_SETFL, O_NONBLOCK);
    g_rmode = rmode;
    blog("identity ok (%u functions and code windows, channel symbol), register mode armed (%s), waiting for the start-up trigger",
         (unsigned)(sizeof g_funcs / sizeof g_funcs[0] + sizeof g_funcs_reg / sizeof g_funcs_reg[0]),
         rmode == M_ARM ? "level 2a arm" : rmode == M_REGISTER ? "level 2b register" : "level 2c bridge");
#ifdef WLCP_BTHOOK_BRIDGE
    if (rmode == M_BRIDGE) { capi_init(); client_init(); release_init(); page_init(); }
#endif
    if (pthread_attr_init(&at) != 0) return 1;
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 262144);       /* it calls RF_SendData -> mux -> L2CAP -> HCI and the stack's trace (512 byte buffers): a full size stack, not 64 KB (review F13) */
    g_armed = 1;
    if (pthread_create(&th, &at, reg_thread, NULL) != 0) { g_armed = 0; blog("no thread"); pthread_attr_destroy(&at); return 1; }
    pthread_attr_destroy(&at);
    return 0;
}
#endif /* WLCP_BTHOOK_REGISTER */

/* ====================================================================================================================
 * Level 1.5: the probe (only in the WLCP_BTHOOK_PROBE build, libwlcp_bthook_probe.so; WLCP_BTHOOK=probe)
 *
 * The register mode stakes btstack's start on three things nothing has shown on the unit yet: that dlsym(RTLD_NEXT) works from a
 * preloaded library, that it skips the calling library (instead of answering with the first definition in the global scope, which would be
 * the preloaded library itself), and that the real tracing::Channel::logCV and constructor are found. The probe checks exactly that, WITHOUT
 * interposing anything: this library defines neither symbol (it exports one decoy function, wlcp_probe_decoy, to test the RTLD_NEXT
 * semantics), so btstack's own calls go to the real functions. It reports addresses and the objects they live in, repeats the lookups from a
 * worker thread, runs the full identity check of the register mode (functions, code windows, channel symbol, text segment hash), and checks
 * that every libc / libsocket function the register library imports can be found (its imports are bound lazily: a missing one would
 * only fail at first use). Only if all of it passes it creates /ramdisk/wlcp/bt-probe-ok, which `wlcp.sh bt-confirm` requires before
 * level 1.5 can be confirmed, which in turn is required before level 2a can be installed.
 * ==================================================================================================================== */
#ifdef WLCP_BTHOOK_PROBE
#ifndef WLCP_BTHOOK_PROBE_OK
#define WLCP_BTHOOK_PROBE_OK "/ramdisk/wlcp/bt-probe-ok"
#endif
#ifndef WLCP_BTHOOK_PROBE_MS
#define WLCP_BTHOOK_PROBE_MS 5000u       /* the worker's part runs this long after start */
#endif

__attribute__((visibility("default"), used)) int wlcp_probe_decoy(void) { return 0x1d; }

/* every function the register library (libwlcp_bthook_reg.so) imports; build.sh fails when its imports are not all listed here */
static const char *const g_probe_imports[] = {
    "_exit", "__get_errno_ptr", "clock_gettime", "close", "connect", "dlsym", "fcntl", "fstat", "getenv", "getsockopt", "memcmp", "memset",
    "nanosleep", "open", "pipe", "poll", "pthread_attr_destroy", "pthread_attr_init", "pthread_attr_setdetachstate", "pthread_attr_setstacksize",
    "pthread_create", "pthread_getschedparam", "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_self", "pthread_setschedparam",
    "pthread_sigmask", "read", "recv", "send", "setsockopt", "sigfillset", "snprintf", "socket", "stat", "strcmp", "strncpy", "unlink",
    "unsetenv", "vsnprintf", "write",
};

struct probe_res { void *l_next, *c_next, *l_def, *c_def, *d_next, *d_def; };
static struct probe_res g_probe_ctor;            /* what the constructor saw */
static volatile int g_probe_ok;

static void probe_describe(const char *what, const void *p)
{
    const char *fn = NULL;
    const void *fb = NULL;
    uint8_t b[16];
    char hex[40];
    unsigned j;
    hex[0] = 0;
    if (p != NULL && bt_read_n((uint32_t)(uintptr_t)p, b, 16)) for (j = 0; j < 16; j++) snprintf(hex + j * 2, 3, "%02x", b[j]);
    if (p != NULL && addr_info(p, &fn, &fb)) blog("  %s = %p in %s (base %p), first bytes %s", what, p, fn != NULL ? fn : "?", fb, hex);
    else blog("  %s = %p (dladdr: no answer), first bytes %s", what, p, hex);
}

/* ARM PLT entry of a non-PIE executable: add ip, pc, #a ; add ip, ip, #b ; ldr pc, [ip, #c]!  -> the address of its GOT slot, 0 when the
 * 12 bytes at AT are not that shape. */
static uint32_t arm_rot_imm(uint32_t w)
{
    uint32_t r = ((w >> 8) & 0xfu) * 2u, v = w & 0xffu;
    return r != 0u ? (v >> r) | (v << (32u - r)) : v;
}
static uint32_t plt_got_slot(uint32_t at)
{
    uint8_t b[12];
    uint32_t w[3];
    unsigned i;
    if (!bt_read_n(at, b, 12)) return 0;
    for (i = 0; i < 3; i++) w[i] = (uint32_t)b[i * 4] | (uint32_t)b[i * 4 + 1] << 8 | (uint32_t)b[i * 4 + 2] << 16 | (uint32_t)b[i * 4 + 3] << 24;
    if ((w[0] & 0xfffff000u) != 0xe28fc000u || (w[1] & 0xfffff000u) != 0xe28cc000u || (w[2] & 0xfffff000u) != 0xe5bcf000u) return 0;
    return at + 8u + arm_rot_imm(w[0]) + arm_rot_imm(w[1]) + (w[2] & 0xfffu);
}

/* Does RTLD_DEFAULT's answer DEF agree with RTLD_NEXT's NEXT? Equal is agreement. The unit (2026-11-20) showed the other legitimate case:
 * btstack is a non-PIE executable that takes the address of these imported functions, so its dynamic symbol for them is its own PLT entry
 * (the canonical function address) and RTLD_DEFAULT answers with that, while RTLD_NEXT answers with the definition in libiplcommon.so.
 * That is accepted only when DEF lies in btstack (the object that holds the BTSERVICES channel symbol), its bytes are an ARM PLT entry,
 * and the GOT slot it jumps through holds NEXT (bound) or an address inside btstack (not bound yet: the lazy resolver). Anything else is
 * a real disagreement. Calls from btstack go through that PLT, so a preloaded definition is what they reach. */
static int probe_def_agrees(const char *what, void *def, void *next)
{
    const char *fn;
    const void *b_def = NULL, *b_bt = NULL, *b_got = NULL;
    uint32_t slot, got;
    uint8_t g[4];
    if (def == next) return 1;
    if (def == NULL || next == NULL) return 0;
    if (!addr_info(def, &fn, &b_def) || !addr_info((const void *)(uintptr_t)A_CHAN_BTSERV, &fn, &b_bt) || b_def != b_bt) return 0;
    slot = plt_got_slot((uint32_t)(uintptr_t)def);
    if (slot == 0u || !bt_read_n(slot, g, 4)) return 0;
    got = (uint32_t)g[0] | (uint32_t)g[1] << 8 | (uint32_t)g[2] << 16 | (uint32_t)g[3] << 24;
    if (got == (uint32_t)(uintptr_t)next) {
        blog("  %s: RTLD_DEFAULT is btstack's PLT entry, its GOT slot 0x%06x is bound to the RTLD_NEXT answer: agree", what, (unsigned)slot);
        return 1;
    }
    if (addr_info((const void *)(uintptr_t)got, &fn, &b_got) && b_got == b_bt) {
        blog("  %s: RTLD_DEFAULT is btstack's PLT entry, its GOT slot 0x%06x is not bound yet (0x%06x in btstack): agree", what, (unsigned)slot,
             (unsigned)got);
        return 1;
    }
    blog("  %s: RTLD_DEFAULT is btstack's PLT entry, but its GOT slot 0x%06x holds 0x%06x (neither the RTLD_NEXT answer nor btstack)", what,
         (unsigned)slot, (unsigned)got);
    return 0;
}

/* the lookups: from the calling thread. Returns 0 when everything needed for level 2 holds. */
static int probe_lookups(const char *where, struct probe_res *r)
{
    int bad = 0;
    const char *fn, *fn2;
    const void *own_base = NULL, *base = NULL;
    r->l_next = DLSYM_NEXT(SYM_LOGCV);
    r->c_next = DLSYM_NEXT(SYM_CTOR);
    r->l_def = DLSYM_DEFAULT(SYM_LOGCV);
    r->c_def = DLSYM_DEFAULT(SYM_CTOR);
    r->d_next = DLSYM_NEXT("wlcp_probe_decoy");
    r->d_def = DLSYM_DEFAULT("wlcp_probe_decoy");
    blog("probe lookups (%s):", where);
    probe_describe("RTLD_NEXT    tracing::Channel::logCV", r->l_next);
    probe_describe("RTLD_NEXT    tracing::Channel constructor", r->c_next);
    probe_describe("RTLD_DEFAULT tracing::Channel::logCV", r->l_def);
    probe_describe("RTLD_DEFAULT tracing::Channel constructor", r->c_def);
    blog("  RTLD_NEXT    wlcp_probe_decoy = %p (must be NULL: the lookup has to skip this library)", r->d_next);
    blog("  RTLD_DEFAULT wlcp_probe_decoy = %p (must be this library's own function)", r->d_def);
    if (r->l_next == NULL || r->c_next == NULL) { blog("  FAIL: a real function is not found with RTLD_NEXT"); bad = 1; }
    if (r->d_next != NULL) { blog("  FAIL: RTLD_NEXT found a function of THIS library: it does not skip the calling object (the interposers would call themselves)"); bad = 1; }
    if (r->d_def == NULL) { blog("  FAIL: RTLD_DEFAULT does not find this library's own exported function"); bad = 1; }
    if (!probe_def_agrees("logCV", r->l_def, r->l_next) || !probe_def_agrees("constructor", r->c_def, r->c_next)) {
        blog("  FAIL: RTLD_NEXT and RTLD_DEFAULT disagree about the real functions (this library defines neither)"); bad = 1;
    }
    if (addr_info((const void *)wlcp_probe_decoy, &fn, &own_base)) {
        if (r->l_next != NULL && addr_info(r->l_next, &fn2, &base) && base == own_base) { blog("  FAIL: the real logCV lies inside this library"); bad = 1; }
        if (r->c_next != NULL && addr_info(r->c_next, &fn2, &base) && base == own_base) { blog("  FAIL: the real constructor lies inside this library"); bad = 1; }
        if (r->d_def != NULL && addr_info(r->d_def, &fn2, &base) && base != own_base) { blog("  FAIL: RTLD_DEFAULT answered the decoy from another object"); bad = 1; }
    } else blog("  note: dladdr gives no answer for this library: object membership could not be checked");
    return bad;
}

static int probe_imports(void)
{
    unsigned i, miss = 0;
    for (i = 0; i < sizeof g_probe_imports / sizeof g_probe_imports[0]; i++)
        if (DLSYM_DEFAULT(g_probe_imports[i]) == NULL) { blog("  FAIL: import %s not found", g_probe_imports[i]); miss++; }
    blog("imports of the register library: %u of %u found", (unsigned)(sizeof g_probe_imports / sizeof g_probe_imports[0]) - miss,
         (unsigned)(sizeof g_probe_imports / sizeof g_probe_imports[0]));
    return miss != 0;
}

static void *probe_thread(void *arg)
{
    sigset_t all;
    struct sched_param sp;
    int pol, bad = 0;
    struct timespec d;
    struct probe_res r;
    (void)arg;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    if (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && sp.sched_priority > 5) {
        sp.sched_priority = 5;
        pthread_setschedparam(pthread_self(), pol, &sp);
    }
    d.tv_sec = WLCP_BTHOOK_PROBE_MS / 1000u; d.tv_nsec = (long)(WLCP_BTHOOK_PROBE_MS % 1000u) * 1000000L;
    while (nanosleep(&d, &d) != 0 && errno == EINTR) {}
    if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) { blog("kill switch present, probe stops"); return NULL; }
    bad |= probe_lookups("worker thread", &r);
    if (r.l_next != g_probe_ctor.l_next || r.c_next != g_probe_ctor.c_next || r.d_next != g_probe_ctor.d_next) {
        blog("  FAIL: the worker thread's answers differ from the constructor's"); bad = 1;
    }
    bad |= bt_identity(1) != 0;
    bad |= bt_text_check() != 0;
    bad |= probe_imports();
    if (bad) { blog("PROBE FAILED: level 2 must not be installed"); return NULL; }
    {
        int fd = open(WLCP_BTHOOK_PROBE_OK, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { ssize_t n = write(fd, "ok\n", 3); (void)n; close(fd); }
        if (!file_exists_(WLCP_BTHOOK_PROBE_OK)) { blog("PROBE PASSED but %s could not be written", WLCP_BTHOOK_PROBE_OK); return NULL; }
    }
    g_probe_ok = 1;
    blog("PROBE PASSED: dlsym(RTLD_NEXT) resolves both real functions and skips this library, identity and text hash match, imports found; marker %s written", WLCP_BTHOOK_PROBE_OK);
    return NULL;
}

static int probe_start(void)
{
    pthread_attr_t at;
    pthread_t th;
    int bad;
    blog("probe mode (level 1.5): nothing is interposed, no btstack function is called");
    if (bt_identity(1) != 0) { blog("PROBE FAILED: identity"); return 1; }
    blog("identity ok (%u functions and code windows, channel symbol)", (unsigned)(sizeof g_funcs / sizeof g_funcs[0] + sizeof g_funcs_reg / sizeof g_funcs_reg[0]));
    bad = probe_lookups("library constructor", &g_probe_ctor);
    if (bad) { blog("PROBE FAILED: level 2 must not be installed"); return 1; }
    if (pthread_attr_init(&at) != 0) return 1;
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 65536);
    if (pthread_create(&th, &at, probe_thread, NULL) != 0) blog("no thread");
    pthread_attr_destroy(&at);
    return 0;
}
#ifdef WLCP_BTHOOK_TEST
int wlcp_test_probe_ok(void) { return g_probe_ok; }
#endif
#endif /* WLCP_BTHOOK_PROBE */

#ifdef WLCP_BTHOOK_TEST
void wlcp_bthook_init(void)
#else
__attribute__((constructor)) static void wlcp_bthook_init(void)
#endif
{
    const char *e;
    char mname[16];
    int mode;
    pthread_attr_t at;
    pthread_t th;
    struct stat st;
#ifdef WLCP_BTHOOK_BRIDGE
    /* libwlcp_bthook_bridge.so only (level 2c; review B-S7). The library exports the tracing interposers, so wherever it is loaded, every
     * caller of tracing::Channel goes through them and forwarding must work (review F5). The real symbols are therefore resolved first,
     * exactly as in the other register build, but the answer is judged only after we know what kind of process this is:
     *  - both found: btstack (or any process with libiplcommon): continue as before, the mode and the kill switches are read below
     *    (kill switch: passive, but forwarding works);
     *  - only one found, or one answered with our own interposer: the process uses tracing and cannot run without forwarding: fatal as before;
     *  - NEITHER found and no self answer: libiplcommon is not loaded, the process cannot call the tracing functions at all (a child of
     *    btstack that inherited LD_PRELOAD, a shell, ...): nothing to forward, so no _exit. Passive: variables removed, one log line
     *    (only when a mode is set and no kill switch is present, and only if the log can be opened), no thread, no socket. Should the
     *    interposers ever be called anyway, they fail closed at the point of use (the constructor interposer ends the process, the logCV
     *    thunk returns 0), never before there is a caller. */
    resolve_real();
    if (wlcp_thunk_state.real == NULL || g_real_ctor == NULL) {
        if (wlcp_thunk_state.real == NULL && g_real_ctor == NULL && g_resolve_self == 0) {
            int want;
            e = getenv("WLCP_BTHOOK");
            want = e != NULL && e[0] != 0 && strcmp(e, "off") != 0;        /* before unsetenv: e points into the environment */
            unsetenv("WLCP_BTHOOK");
            unsetenv("LD_PRELOAD");
            if (want && !file_exists_(WLCP_BTHOOK_KILL1) && !file_exists_(WLCP_BTHOOK_KILL2)) {
                char line[120];
                int fd, n = snprintf(line, sizeof line, "[%llu] no tracing library in this process, staying passive\n", (unsigned long long)now_ms());
                fd = open(WLCP_BTHOOK_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
                if (fd >= 0) { ssize_t w = write(fd, line, (size_t)n); (void)w; close(fd); }
            }
            return;
        }
        fatal_unresolved(g_resolve_self ? "dlsym(RTLD_NEXT) answered with the library's own interposer"
                                        : "dlsym(RTLD_NEXT) finds only one of the real tracing::Channel::logCV / constructor");
        return;
    }
#elif defined(WLCP_BTHOOK_REGISTER)
    if (wlcp_resolve_all() != 0) return;  /* both real symbols, before btstack builds a single channel; else the process ends (review F5) */
#endif
    e = getenv("WLCP_BTHOOK");
    if (e != NULL) { strncpy(mname, e, sizeof mname - 1); mname[sizeof mname - 1] = 0; e = mname; }
    mode = e == NULL ? M_OFF : strcmp(e, "log") == 0 ? M_LOG : strcmp(e, "probe") == 0 ? M_PROBE : strcmp(e, "arm") == 0 ? M_ARM :
           strcmp(e, "register") == 0 ? M_REGISTER : strcmp(e, "bridge") == 0 ? M_BRIDGE : M_OFF;
    if (mode == M_OFF) return;
    /* review F13: a child of btstack must not load the library: the variables were for this process only */
    unsetenv("WLCP_BTHOOK");
    unsetenv("LD_PRELOAD");
    if (file_exists_(WLCP_BTHOOK_KILL1) || file_exists_(WLCP_BTHOOK_KILL2)) return;      /* kill switch: nothing at all, every mode */
#ifdef WLCP_BTHOOK_BRIDGE
    g_log = log_open();
#else
    g_log = open(WLCP_BTHOOK_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644);
#endif
    if (g_log < 0) { if (file_exists_(WLCP_BTHOOK_GUARD)) touch_off_(); return; }
    g_log = fd_high(g_log);
    if (g_log < 0) return;
    g_logged = fstat(g_log, &st) == 0 && st.st_size > 0 ? (unsigned)st.st_size : 0;
    if (file_exists_(WLCP_BTHOOK_GUARD)) {
        touch_off_();
        blog("guard marker %s exists (an earlier registration did not finish): staying passive, created %s", WLCP_BTHOOK_GUARD, WLCP_BTHOOK_KILL2);
        return;
    }
    if (mode == M_ARM || mode == M_REGISTER || mode == M_BRIDGE) {
#ifdef WLCP_BTHOOK_REGISTER
        if (pipe_high(g_pipe) != 0) return;
        register_start(mode);
#else
        blog("%s mode is not built into this library, staying passive", e);
#endif
        return;
    }
    if (mode == M_PROBE) {
#ifdef WLCP_BTHOOK_PROBE
        if (pipe_high(g_pipe) != 0) return;
        probe_start();
#else
        blog("probe mode is not built into this library, staying passive");
#endif
        return;
    }
    if (pipe_high(g_pipe) != 0) return;
    if (bt_identity(0) != 0) return;
    blog("identity ok (%u functions), logging the RFCOMM server slots", (unsigned)(sizeof g_funcs / sizeof g_funcs[0]));
    if (pthread_attr_init(&at) != 0) return;
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 32768);
    if (pthread_create(&th, &at, bt_thread, NULL) != 0) blog("no thread");
    pthread_attr_destroy(&at);
}

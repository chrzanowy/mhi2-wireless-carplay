/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host test of the probe (level 1.5) of wlcp_bthook.c, built with -DWLCP_BTHOOK_TEST -DWLCP_BTHOOK_PROBE. dlsym and dladdr are fakes
 * (wlcp_test_dlsym / wlcp_test_dladdr), btstack memory is a buffer. One scenario per process: bthook_probe_test <case> <work dir>.
 * Exit 0 = pass; a failure prints "FAIL: ..." to stderr. run_test.sh drives the cases and sets the marker paths. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void wlcp_bthook_init(void);
void wlcp_test_set_text_hash(uint64_t h);
int wlcp_test_probe_ok(void);
int wlcp_probe_decoy(void);
void *wlcp_test_chan;
void *wlcp_test_chan_sym;

#define BUFN 0x600000u
static uint8_t *g_buf;
static char P_LOG[256], P_OK[256], P_OFF[256];
static unsigned g_calls_next;                 /* how many RTLD_NEXT lookups were made */
static const char *g_variant = "ok";

const void *wlcp_test_ptr(uint32_t addr) { return addr + 96 <= BUFN ? g_buf + addr : NULL; }

#define REAL_LOGCV ((void *)0x300000)
#define REAL_CTOR  ((void *)0x300100)
#define OWN_BASE   ((const void *)0x7000)
#define LIB_BASE   ((const void *)0x300000)

void *wlcp_test_dlsym(int next, const char *name)
{
    const char *v = g_variant;
    if (next) g_calls_next++;
    if (!strcmp(name, "wlcp_probe_decoy")) {
        if (next) return !strcmp(v, "decoy_next") ? (void *)wlcp_probe_decoy : NULL;
        return !strcmp(v, "decoy_default_null") ? NULL : (void *)wlcp_probe_decoy;
    }
    if (!strcmp(name, "_ZN7tracing7Channel5logCVEsPKcz")) {
        if (next && !strcmp(v, "next_null")) return NULL;
        if (!next && !strcmp(v, "default_disagree")) return (void *)0x300200;
        if (!next && !strncmp(v, "default_plt", 11)) return (void *)0x116e44;      /* btstack's own PLT entry, as on the unit */
        if (next && !strcmp(v, "worker_differs") && g_calls_next > 3) return (void *)0x300300;
        return !strcmp(v, "same_object") ? (void *)wlcp_probe_decoy : REAL_LOGCV;
    }
    if (!strcmp(name, "_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj"))
        return !next && !strncmp(v, "default_plt", 11) ? (void *)0x1175b8 : REAL_CTOR;
    if (!strcmp(name, "recv") && !strcmp(v, "import_missing")) return NULL;
    return (void *)0x400000;                 /* any import: found */
}

int wlcp_test_dladdr(const void *p, const char **fname, const void **fbase)
{
    if (!strcmp(g_variant, "no_dladdr")) return 0;
    if (p == (const void *)wlcp_probe_decoy) { *fname = "libwlcp_bthook_probe.so"; *fbase = OWN_BASE; return 1; }
    if ((uintptr_t)p >= 0x300000 && (uintptr_t)p < 0x400000) { *fname = "libiplcommon.so"; *fbase = LIB_BASE; return 1; }
    if ((uintptr_t)p >= 0x100000 && (uintptr_t)p < 0x300000) { *fname = "btstack"; *fbase = (const void *)0x100000; return 1; }
    *fname = "libc.so"; *fbase = (const void *)0x500000;
    return 1;
}

static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int log_has(const char *s)
{
    FILE *f = fopen(P_LOG, "r");
    char *t;
    long n;
    int r;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    t = calloc(1, (size_t)n + 1);
    if (fread(t, 1, (size_t)n, f) != (size_t)n) {}
    fclose(f);
    r = strstr(t, s) != NULL;
    free(t);
    return r;
}
static void die(const char *m)
{
    fprintf(stderr, "FAIL: %s\n", m);
    if (exists(P_LOG)) { char c[300]; snprintf(c, sizeof c, "cat %s >&2", P_LOG); if (system(c)) {} }
    exit(1);
}
static void wait_log(const char *s)
{
    int i;
    for (i = 0; i < 300; i++) { if (log_has(s)) return; usleep(10000); }
    die(s);
}

static void fill_identity(void)
{
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f[] = {
#include "../bthook_ids.h"
    };
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f2[] = {
#include "../bthook_ids_reg.h"
    };
    unsigned i;
    uint64_t hh = 0xcbf29ce484222325ull;
    memcpy(g_buf + 0x100000, "\x7f" "ELF", 4);
    memcpy(g_buf + 0x2035c0, "\xf0\x4f\x2d\xe9\x00\x50\xd1\xe5", 8);
    for (i = 0; i < sizeof f / sizeof f[0]; i++) memcpy(g_buf + f[i].a, f[i].b, f[i].len);
    for (i = 0; i < sizeof f2 / sizeof f2[0]; i++) memcpy(g_buf + f2[i].a, f2[i].b, f2[i].len);
    for (i = 0; i < 0x1b981c; i++) { hh ^= g_buf[0x100000 + i]; hh *= 0x100000001b3ull; }
    wlcp_test_set_text_hash(hh);
    memset(g_buf + 0x300000, 0x5a, 0x400);           /* "the real functions": readable code */
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    if (argc < 3) return 2;
    snprintf(P_LOG, sizeof P_LOG, "%s/log", argv[2]);
    snprintf(P_OK, sizeof P_OK, "%s/probe-ok", argv[2]);
    snprintf(P_OFF, sizeof P_OFF, "%s/off", argv[2]);
    g_buf = calloc(1, BUFN);
    g_variant = c;
    wlcp_test_chan = g_buf + 0x10;
    wlcp_test_chan_sym = wlcp_test_chan;
    fill_identity();
    if (!strcmp(c, "ident_bad")) g_buf[0x277a30] ^= 1;
    if (!strcmp(c, "text_bad")) g_buf[0x150000] ^= 1;
    if (!strcmp(c, "chan_sym_bad")) wlcp_test_chan_sym = NULL;
    /* GOT slots of the two PLT entries (decoded from the unit's bytes in the identity table: 0x116e44 -> 0x2c1308, 0x1175b8 -> 0x2c1584) */
    if (!strncmp(c, "default_plt", 11)) {
        uint32_t l = !strcmp(c, "default_plt") ? 0x300000u : !strcmp(c, "default_plt_unbound") ? 0x100800u : 0x350000u;
        uint32_t k = !strcmp(c, "default_plt") ? 0x300100u : !strcmp(c, "default_plt_unbound") ? 0x100800u : 0x300100u;
        memcpy(g_buf + 0x2c1308, &l, 4); memcpy(g_buf + 0x2c1584, &k, 4);
    }
    setenv("WLCP_BTHOOK", "probe", 1);
    setenv("LD_PRELOAD", "/lib/x.so", 1);
    wlcp_bthook_init();
    if (getenv("WLCP_BTHOOK") != NULL || getenv("LD_PRELOAD") != NULL) die("preload variables not removed");
    if (!strcmp(c, "ok") || !strcmp(c, "no_dladdr") || !strcmp(c, "default_plt") || !strcmp(c, "default_plt_unbound")) {
        wait_log("PROBE PASSED");
        if (!exists(P_OK) || !wlcp_test_probe_ok()) die("marker not written after a pass");
        if (!log_has("RTLD_NEXT    wlcp_probe_decoy = (nil)") && !log_has("RTLD_NEXT    wlcp_probe_decoy = (null)") && !log_has("RTLD_NEXT    wlcp_probe_decoy = 0x0")) die("decoy line missing");
        if (!log_has("imports of the register library: 41 of 41 found")) die("import count");
        if (!log_has("text segment hash ok") || !log_has("identity ok")) die("identity lines");
        if (!strcmp(c, "no_dladdr") && !log_has("dladdr gives no answer")) die("dladdr note");
        if (!log_has("first bytes 5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a")) die("first bytes of the real function not logged");
        if (!strcmp(c, "default_plt") && (!log_has("logCV: RTLD_DEFAULT is btstack's PLT entry, its GOT slot 0x2c1308 is bound") ||
                                          !log_has("constructor: RTLD_DEFAULT is btstack's PLT entry, its GOT slot 0x2c1584 is bound"))) die("PLT agreement lines");
        if (!strcmp(c, "default_plt_unbound") && !log_has("GOT slot 0x2c1308 is not bound yet")) die("unbound PLT line");
    } else if (!strcmp(c, "kill")) {
        /* kill switch appears after the constructor part, before the worker's part */
        FILE *f = fopen(P_OFF, "w"); fclose(f);
        wait_log("kill switch present, probe stops");
        usleep(100000);
        if (exists(P_OK)) die("marker written although the kill switch is present");
    } else {
        const char *want = !strcmp(c, "decoy_next") ? "RTLD_NEXT found a function of THIS library" :
                           !strcmp(c, "decoy_default_null") ? "RTLD_DEFAULT does not find this library's own exported function" :
                           !strcmp(c, "next_null") ? "a real function is not found with RTLD_NEXT" :
                           !strcmp(c, "default_disagree") ? "RTLD_NEXT and RTLD_DEFAULT disagree" :
                           !strcmp(c, "default_plt_other") ? "its GOT slot 0x2c1308 holds 0x350000" :
                           !strcmp(c, "same_object") ? "the real logCV lies inside this library" :
                           !strcmp(c, "ident_bad") ? "PROBE FAILED: identity" :
                           !strcmp(c, "chan_sym_bad") ? "the BTSERVICES channel object is not at 0x2c2ffc" :
                           !strcmp(c, "worker_differs") ? "the worker thread's answers differ from the constructor's" :
                           !strcmp(c, "import_missing") ? "FAIL: import recv not found" :
                           !strcmp(c, "text_bad") ? "identity mismatch (text segment hash" : NULL;
        if (!want) return 2;
        wait_log(want);
        usleep(300000);                            /* the worker's verdict, if it runs at all */
        if (exists(P_OK) || wlcp_test_probe_ok() || log_has("PROBE PASSED")) die("a failed probe wrote the marker / claimed a pass");
    }
    printf("ok %s\n", c);
    return 0;
}

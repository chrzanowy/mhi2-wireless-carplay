/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host test of wlcp_bthook.c: the btstack addresses are mapped into a buffer (wlcp_test_ptr).
 * Usage: bthook_test <case> <log file> [btstack binary]; run_test.sh drives the cases. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

void wlcp_bthook_init(void);
void wlcp_test_set_text_hash(uint64_t h);
int wlcp_test_fd(int i);

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    while (n--) { h ^= *p++; h *= 0x100000001b3ull; }
    return h;
}

#define BUFN 0x600000u
static uint8_t *g_buf;
static uint32_t g_unmapped_lo = 0xffffffffu;      /* addresses at or above this are "unmapped" */

const void *wlcp_test_ptr(uint32_t addr)
{
    if (addr >= g_unmapped_lo) return (const void *)8;       /* not mappable on the host: write() gives EFAULT */
    return addr + 96 <= BUFN ? g_buf + addr : NULL;
}

static const uint8_t car[96] = {
    0x14,0x5f,0x4f,0x00,0x14,0x5f,0x4f,0x00,0xf0,0x5f,0x4f,0x00,0x00,0x01,0x00,0x00,
    0xd8,0x67,0x4f,0x00,0xd8,0x67,0x4f,0x00,0xb4,0x68,0x4f,0x00,0x00,0x01,0x00,0x00,
    0x9c,0x70,0x4f,0x00,0x9c,0x70,0x4f,0x00,0x78,0x71,0x4f,0x00,0x00,0x01,0x00,0x00,
    0x0c,0x4b,0x49,0x00,0x0c,0x4b,0x49,0x00,0x5c,0x86,0x50,0x00,0x00,0x00,0x00,0x00,
    0x1c,0x4b,0x49,0x00,0x1c,0x4b,0x49,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x2c,0x4b,0x49,0x00,0x2c,0x4b,0x49,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };

static void fill_identity_from_ids(void)
{
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f[] = {
#include "../bthook_ids.h"
    };
    unsigned i;
    memcpy(g_buf + 0x100000, "\x7f" "ELF", 4);
    memcpy(g_buf + 0x2035c0, "\xf0\x4f\x2d\xe9\x00\x50\xd1\xe5", 8);
    for (i = 0; i < sizeof f / sizeof f[0]; i++) memcpy(g_buf + f[i].a, f[i].b, f[i].len);
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    g_buf = calloc(1, BUFN);
    fill_identity_from_ids();
    memcpy(g_buf + 0x494adc, car, 96);
    wlcp_test_set_text_hash(fnv(g_buf + 0x100000, 0x1b981c));      /* the fake image's own hash (the real case below uses the compiled one) */
    if (!strcmp(c, "ok")) {
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "off")) {
        setenv("WLCP_BTHOOK", "yes", 1);
    } else if (!strcmp(c, "unset")) {
        unsetenv("WLCP_BTHOOK");
    } else if (!strcmp(c, "bad_func")) {
        g_buf[0x277210] ^= 1;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "bad_text")) {          /* a byte outside every compared window: only the whole-segment hash can see it */
        g_buf[0x150000] ^= 1;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "fds")) {                /* review F7: started with descriptors 0, 1, 2 closed: nothing of ours may become 0, 1 or 2 */
        int i;
        close(0); close(1); close(2);
        setenv("WLCP_BTHOOK", "log", 1);
        wlcp_bthook_init();
        for (i = 0; i < 3; i++) {
            int fd = wlcp_test_fd(i);
            if (fd <= 2 || !(fcntl(fd, F_GETFD) & FD_CLOEXEC)) return 3;       /* kept descriptors: above 2 and close-on-exec */
            if (fcntl(i, F_GETFD) != -1) return 4;                             /* 0, 1, 2 are free again */
        }
        usleep(300 * 1000);
        return 0;
    } else if (!strcmp(c, "bad_func_tail")) {     /* the last of the 32 compared bytes of RF_SendData */
        g_buf[0x277210 + 31] ^= 1;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "bad_registrar")) {
        g_buf[0x2035c0 + 7] ^= 1;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "bad_elf")) {
        g_buf[0x100000] = 0;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "unmapped")) {
        g_unmapped_lo = 0x100000u;
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "real")) {            /* the real binary, mapped like the loader does (offset = vaddr - 0x100000 / 0x101000) */
        FILE *fp = argc > 3 ? fopen(argv[3], "rb") : NULL;
        uint8_t *img;
        long n;
        if (!fp) return 2;
        fseek(fp, 0, SEEK_END); n = ftell(fp); fseek(fp, 0, SEEK_SET);
        img = malloc((size_t)n);
        if (fread(img, 1, (size_t)n, fp) != (size_t)n) return 2;
        memset(g_buf, 0, BUFN);
        memcpy(g_buf + 0x100000, img, 0x1b981c);          /* segment 1: file off 0 -> 0x100000 */
        memcpy(g_buf + 0x2ba81c, img + 0x1b981c, (size_t)n - 0x1b981c);   /* segment 2 */
        memcpy(g_buf + 0x494adc, car, 96);
        wlcp_test_set_text_hash(0);
        { extern uint64_t wlcp_test_text_hash_const(void); wlcp_test_set_text_hash(wlcp_test_text_hash_const()); }
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "armmode") || !strcmp(c, "probemode") || !strcmp(c, "bridgemode")) {     /* modes of other builds: ignored by the plain build */
        setenv("WLCP_BTHOOK", c[0] == 'a' ? "arm" : c[0] == 'p' ? "probe" : "bridge", 1);
    } else if (!strcmp(c, "regmode")) {         /* the plain build must ignore the register mode */
        setenv("WLCP_BTHOOK", "register", 1);
    } else if (!strcmp(c, "kill1") || !strcmp(c, "kill2") || !strcmp(c, "guard")) {   /* marker files are made by run_test.sh */
        setenv("WLCP_BTHOOK", "log", 1);
    } else if (!strcmp(c, "cap")) {
        setenv("WLCP_BTHOOK", "log", 1);
    } else return 2;
    wlcp_bthook_init();
    usleep(900 * 1000);          /* the test build uses 100 ms steps: 6 dumps */
    return 0;
}

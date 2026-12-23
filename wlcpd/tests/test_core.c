/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The main loop's quiet time for the settings app (setup_busy: no flash writes while a link is being set up). wlcpd_core.c is
 * compiled in here with a clock the test holds still and with the test as the settings app's tick, so the first round of a link
 * is seen exactly. All identifiers are made up. */
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

static uint64_t g_ms;
static int fake_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = (time_t)(g_ms / 1000u);
    t->tv_nsec = (long)(g_ms % 1000u) * 1000000L;
    return 0;
}
#define clock_gettime fake_clock
#include "../wlcp_app.h"
static void on_tick(wlcp_app *a, uint64_t now, const wlcp_app_live *live);
#define wlcp_app_tick on_tick
#include "../wlcpd_core.c"
#undef clock_gettime
#undef wlcp_app_tick

static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL %s:%d: %s (clock %llu, session link %d)\n", __FILE__, __LINE__, #c, (unsigned long long)g_t0, g_sl); } } while (0)

static volatile sig_atomic_t g_stop;
static unsigned g_port, g_sport;
static uint64_t g_t0;
static int g_sl, g_step, g_rounds, g_phone = -1, g_phone2 = -1;

static int dial(unsigned port)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return connect(fd, (struct sockaddr *)&sa, sizeof sa) ? -1 : fd;
}

/* once per round of the main loop, before its select */
static void on_tick(wlcp_app *a, uint64_t now, const wlcp_app_live *live)
{
    (void)a;
    (void)now;
    if (++g_rounds > 50) {
        CHECK(!"the test ends within 50 rounds");
        g_stop = 1;
        return;
    }
    switch (g_step) {
    case 0: /* no link; the phone connects now and is accepted in this round */
        CHECK(!live->setup_busy);
        g_phone = dial(g_sl ? g_sport : g_port);
        CHECK(g_phone >= 0);
        g_step = 1;
        break;
    case 1: /* the first round with the link */
        CHECK(live->bt_link == !g_sl);
        CHECK(live->setup_busy);
        g_ms = g_t0 + SETUP_QUIET_MAX_MS - 1000u;
        g_step = 2;
        break;
    case 2:
        CHECK(live->setup_busy);
        g_ms = g_t0 + SETUP_QUIET_MAX_MS + 1000u;
        g_step = 3;
        break;
    case 3: /* the quiet time is over, the link still in its setup; a second connection replaces it in this round */
        CHECK(live->bt_link == !g_sl);
        CHECK(!live->setup_busy);
        g_phone2 = dial(g_sl ? g_sport : g_port);
        CHECK(g_phone2 >= 0);
        g_step = 4;
        break;
    case 4: /* the new link has a quiet time of its own */
        CHECK(live->bt_link == !g_sl);
        CHECK(live->setup_busy);
        g_ms += SETUP_QUIET_MAX_MS + 1000u;
        g_step = 5;
        break;
    default:
        CHECK(live->bt_link == !g_sl);
        CHECK(!live->setup_busy);
        g_stop = 1;
    }
}

static unsigned free_port(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || getsockname(fd, (struct sockaddr *)&sa, &sl))
        exit(2);
    close(fd);
    return ntohs(sa.sin_port);
}

static void set(wlcp_conf *c, const char *k, const char *v)
{
    char err[160];
    if (wlcp_conf_set(c, k, v, err, sizeof err)) {
        printf("FAIL conf %s: %s\n", k, err);
        exit(1);
    }
}

static int no_cert(void *c, uint8_t *b, size_t cap, size_t *len) { (void)c; (void)b; (void)cap; (void)len; return -1; }
static int no_sign(void *c, const uint8_t *ch, size_t n, uint8_t *s, size_t cap, size_t *len)
{
    (void)c; (void)ch; (void)n; (void)s; (void)cap; (void)len;
    return -1;
}

static void run(const char *dir, uint32_t t0, int session_link)
{
    static const char *const FILES[][2] = {{"log_path", "log"}, {"pid_path", "pid"}, {"receiver_gate", "gate"}, {"bt_phone_path", "bt-phone"},
        {"wired_ipod_dev", "ipod0"}, {"wired_fs_dir", "fs"}, {"wired_pps_dir", "pps"}, {"session_state_path", "session"},
        {"bt_release_path", "bt-release"}, {"heartbeat_path", "hb"}, {"app_persist_dir", "persist"}, {"app_ram_dir", "ram"},
        {"rg_mailbox_path", "rg/latest.bin"}, {"rg_sample_flag", "rg-on"}, {"rg_sample_path", "rg-sample"}};
    static wlcp_conf c;
    iap2_signer sg;
    char b[300], err[160];
    size_t i;
    memset(&sg, 0, sizeof sg);
    sg.get_certificate = no_cert;
    sg.sign = no_sign;
    wlcp_conf_defaults(&c);
    set(&c, "name", "Test Unit");
    set(&c, "model", "TEST-MODEL-9");
    set(&c, "manufacturer", "Test Maker");
    set(&c, "serial", "TEST-SERIAL-0001");
    set(&c, "firmware", "1.2.3");
    set(&c, "hardware", "4.5.6");
    set(&c, "bt_addr", "02:00:00:00:00:01");
    set(&c, "wifi_ssid", "test-net");
    set(&c, "wifi_passphrase", "test-pass-0001");
    set(&c, "wifi_channel", "11");
    set(&c, "link_detect", "no");
    set(&c, "link_start", "phone");
    set(&c, "link_sync_timeout_ms", "600000"); /* a silent phone stays in the link setup longer than the quiet time */
    set(&c, "phase_timeout_ms", "600000");
    for (i = 0; i < sizeof FILES / sizeof FILES[0]; i++) {
        snprintf(b, sizeof b, "%s/%s", dir, FILES[i][1]);
        set(&c, FILES[i][0], b);
    }
    g_port = free_port();
    do
        g_sport = free_port();
    while (g_sport == g_port);
    snprintf(b, sizeof b, "%u", g_port);
    set(&c, "bridge_port", b);
    snprintf(b, sizeof b, "%u", g_sport);
    set(&c, "session_port", b);
    if (wlcp_conf_validate(&c, err, sizeof err)) {
        printf("FAIL conf: %s\n", err);
        exit(1);
    }
    g_ms = g_t0 = t0;
    g_sl = session_link;
    g_step = g_rounds = 0;
    g_stop = 0;
    CHECK(wlcpd_run(&c, &sg, &g_stop) == WLCPD_OK);
    CHECK(g_step == 5);
    if (g_phone >= 0)
        close(g_phone);
    if (g_phone2 >= 0)
        close(g_phone2);
    g_phone = g_phone2 = -1;
}

int main(void)
{
    static const uint32_t T0[] = {200000u, 200001u, 0xffffffffu - 60000u, 0xfffffff0u}; /* even, odd, the 32-bit clock wraps meanwhile */
    char dir[] = "/tmp/wlcpd-core.XXXXXX", cmd[64];
    size_t i;
    if (!mkdtemp(dir))
        return 2;
    for (i = 0; i < sizeof T0 / sizeof T0[0]; i++) {
        run(dir, T0[i], 0);
        run(dir, T0[i], 1);
    }
    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd))
        return 2;
    printf("test_core: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails != 0;
}

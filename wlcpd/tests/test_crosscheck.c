/* SPDX-License-Identifier: GPL-3.0-or-later
 * Cross-check of the iAP2 messages of wlcpd against byte strings produced by an independent encoder (tests/gen_vectors.py, which
 * follows the layouts in docs/PROTOCOL-CROSSCHECK.md). All identifiers are made up. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../iap2_carplay.h"
#include "../iap2_ident.h"
#include "../iap2_link.h"
#include "../wlcp_conf.h"
#include "../wlcp_phase.h"
#include "../wlcpd_core.h"
#include "vectors_ref.h"

static int g_fail, g_checks;
#define CHECK(c) \
    do { \
        g_checks++; \
        if (!(c)) { \
            g_fail++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        } \
    } while (0)
#define SAME(buf, n, ref) ((size_t)(n) == sizeof ref && !memcmp(buf, ref, sizeof ref))
#define SETC(c, k, v) CHECK(wlcp_conf_set(c, k, v, err, sizeof err) == 0)

static uint8_t g_tx[256];
static size_t g_txn;
static void tx(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (g_txn + n <= sizeof g_tx) {
        memcpy(g_tx + g_txn, d, n);
        g_txn += n;
    }
}
static void on_data(void *ctx, uint8_t s, const uint8_t *p, size_t n) { (void)ctx; (void)s; (void)p; (void)n; }
static void on_state(void *ctx, iap2_link_state st, int why) { (void)ctx; (void)st; (void)why; }

static void base_conf(wlcp_conf *c)
{
    char err[100];
    wlcp_conf_defaults(c);
    SETC(c, "name", "Example Head Unit");
    SETC(c, "model", "EXAMPLE-MODEL-1");
    SETC(c, "manufacturer", "Example Maker");
    SETC(c, "serial", "EXAMPLE0000000001");
    SETC(c, "firmware", "0.0.1");
    SETC(c, "hardware", "0.0.1");
    SETC(c, "bt_addr", "00:11:22:33:44:55");
    SETC(c, "bt_component_id", "1");
    SETC(c, "bt_component_name", "Bluetooth");
    SETC(c, "wifi_component_id", "2");
    SETC(c, "wifi_component_name", "Wi-Fi");
    SETC(c, "wifi_ssid", "ExampleNetwork");
    SETC(c, "wifi_passphrase", "example-passphrase");
    SETC(c, "wifi_channel", "6");
}

static void dump(const char *name, const uint8_t *b, int n)
{
    int i;
    printf("DUMP %s ", name);
    for (i = 0; i < n; i++)
        printf("%02x", b[i]);
    printf("\n");
}

/* ---- --serve-session DIR: the daemon (wlcpd_run, as the real binary) with a fake signer, for tests/interop_session.py ----
 * Prints "PORT <session port>" and runs until SIGTERM. Route guidance and subscriptions on. The fake certificate and signature
 * are byte patterns, not MFi material. */
static int sv_cert(void *c, uint8_t *buf, size_t cap, size_t *len)
{
    size_t i;
    (void)c;
    if (cap < 908)
        return -1;
    for (i = 0; i < 908; i++)
        buf[i] = (uint8_t)(i * 7 + 3);
    *len = 908;
    return 0;
}
static int sv_sign(void *c, const uint8_t *ch, size_t n, uint8_t *sig, size_t cap, size_t *len)
{
    size_t i;
    (void)c;
    if (cap < 64 || !n)
        return -1;
    for (i = 0; i < 64; i++)
        sig[i] = (uint8_t)(ch[i % n] ^ (uint8_t)i);
    *len = 64;
    return 0;
}
static volatile sig_atomic_t g_sv_stop;
static void sv_term(int s)
{
    (void)s;
    g_sv_stop = 1;
}
static unsigned sv_port(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    unsigned p;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd, (struct sockaddr *)&sa, sizeof sa);
    getsockname(fd, (struct sockaddr *)&sa, &sl);
    p = ntohs(sa.sin_port);
    close(fd);
    return p;
}
static int serve_session(const char *dir)
{
    static wlcp_conf c;
    char err[160], v[300];
    unsigned bp = sv_port(), sp;
    iap2_signer sg = {NULL, sv_cert, sv_sign};
    struct sigaction sa;
    do
        sp = sv_port();
    while (sp == bp);
    base_conf(&c);
#define SV(k, fmt, x) \
    do { \
        snprintf(v, sizeof v, fmt, x); \
        SETC(&c, k, v); \
    } while (0)
    SV("bridge_port", "%u", bp);
    SV("session_port", "%u", sp);
    SV("log_path", "%s/wlcpd.log", dir);
    SV("pid_path", "%s/wlcpd.pid", dir);
    SV("bt_phone_path", "%s/bt-phone", dir);
    SV("phone_gone_path", "%s/phone-gone", dir);
    SV("session_state_path", "%s/session-iap2", dir);
    SV("receiver_gate", "%s/gate", dir);
    SV("wired_ipod_dev", "%s/no-ipod", dir);
    SV("wired_fs_dir", "%s/no-fs", dir);
    SV("wired_pps_dir", "%s/no-pps", dir);
#undef SV
    SETC(&c, "log_level", "debug");
    SETC(&c, "wifi_chan_min_uptime_ms", "0");
    SETC(&c, "ident_route_guidance", "yes");
    SETC(&c, "send_subscriptions", "yes");
    if (wlcp_conf_validate(&c, err, sizeof err) || g_fail) {
        printf("config: %s\n", err);
        return 2;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = sv_term;
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    printf("PORT %u\n", sp);
    fflush(stdout);
    return wlcpd_run(&c, &sg, &g_sv_stop);
}

int main(int argc, char **argv)
{
    wlcp_conf c;
    char err[100];
    iap2_ident id;
    iap2_wifi_cfg w;
    iap2_carplay_start st, st2;
    iap2_msg_view mv;
    uint8_t out[1024];
    int n;
    unsigned i;
    if (argc > 2 && !strcmp(argv[1], "--serve-session"))
        return serve_session(argv[2]);
    printf("link SYN against the independent encoder\n");
    {
        iap2_link l;
        iap2_link_params p;
        iap2_link_cb cb;
        base_conf(&c);
        cb.ctx = NULL;
        cb.tx = tx;
        cb.on_data = on_data;
        cb.on_state = on_state;
        wlcp_conf_link_params(&c, &p);
        CHECK(iap2_link_init(&l, &p, &cb, 99) == 0);
        g_txn = 0;
        CHECK(iap2_link_start(&l, 0) == 0);
        CHECK(SAME(g_tx, g_txn, V_SYN_PKT));
        iap2_link_free(&l);
        /* detect mode: six detect bytes first, again after 1000 ms, no echo, our SYN on the peer's detect bytes */
        CHECK(iap2_link_init(&l, &p, &cb, 99) == 0);
        g_txn = 0;
        iap2_link_detect_start(&l, 0);
        CHECK(g_txn == 6 && !memcmp(g_tx, iap2_detect_seq, 6));
        CHECK(iap2_link_poll(&l, 500) == 500 && g_txn == 6);
        iap2_link_poll(&l, 1000);
        CHECK(g_txn == 12);
        iap2_link_input(&l, iap2_detect_seq, 6, 1100);
        CHECK(g_txn == 12 + sizeof V_SYN_PKT && !memcmp(g_tx + 12, V_SYN_PKT, sizeof V_SYN_PKT));
        iap2_link_free(&l);
    }
    printf("IdentificationInformation, wireless accessory\n");
    base_conf(&c);
    SETC(&c, "ea_protocol", "example.ea");
    SETC(&c, "ident_theme_asset", "theme");
    CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
    wlcp_conf_to_ident(&c, &id);
    n = iap2_ident_build(&id, out, sizeof out);
    CHECK(SAME(out, n, V_IDENT));
    printf("0x5703\n");
    wlcp_conf_to_wifi(&c, &w);
    n = iap2_wifi_build_reply(&w, out, sizeof out);
    CHECK(SAME(out, n, V_WIFI));
    SETC(&c, "wifi_bssid", "01:02:03:04:05:06");
    wlcp_conf_to_wifi(&c, &w);
    n = iap2_wifi_build_reply(&w, out, sizeof out);
    CHECK(SAME(out, n, V_WIFI_BSSID));
    CHECK(iap2_wifi_parse_reply(out, (size_t)n, &w) == 0 && w.has_bssid && w.security == 2);
    printf("security numbering\n");
    {
        wlcp_conf x;
        base_conf(&x);
        SETC(&x, "wifi_security", "wpa2");
        CHECK(x.wifi_security == 2);
        SETC(&x, "wifi_security", "wpa3t");
        CHECK(x.wifi_security == 3);
        SETC(&x, "wifi_security", "wpa3");
        CHECK(x.wifi_security == 4);
        SETC(&x, "wifi_security", "wpa2_driver");
        CHECK(x.wifi_security == 3);
        SETC(&x, "wifi_security", "7");
        CHECK(x.wifi_security == 7);
    }
    printf("0x4301\n");
    base_conf(&c);
    SETC(&c, "send_start_session", "yes");
    SETC(&c, "start_ip", "fe80::1234");
    SETC(&c, "start_security", "3");
    SETC(&c, "start_port", "7000");
    SETC(&c, "start_device_id", "00:11:22:33:44:66");
    SETC(&c, "start_public_key", "pairing-id-or-public-key-hex");
    SETC(&c, "start_source_version", "1.0");
    SETC(&c, "start_sdk_version", "2.0");
    SETC(&c, "start_asset_id", "theme");
    SETC(&c, "start_asset_version", "3");
    SETC(&c, "start_mutual_auth", "yes");
    CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
    n = wlcp_build_start_session(&c, out, sizeof out);
    CHECK(SAME(out, n, V_START));
    CHECK(iap2_carplay_start_parse(out, (size_t)n, &st) == 0 && st.port == 7000 && st.n_ip == 1 && st.has_security && st.security == 3 &&
          st.has_mutual && st.asset_version == 3);
    wlcp_conf_to_start(&c, &st2);
    CHECK(!memcmp(&st, &st2, sizeof st) || (st2.port == st.port && !strcmp(st2.public_key, st.public_key)));
    {
        wlcp_conf x; /* default: always the 0x5703 value (xcertplay; observed in a working head-unit implementation: 2); start_security_always = no gives the LIVI rule (only WPA3 values) */
        iap2_carplay_start s3;
        base_conf(&x);
        SETC(&x, "start_ip", "fe80::1");
        wlcp_conf_to_start(&x, &s3);
        CHECK(s3.has_security && s3.security == 2);
        SETC(&x, "start_security_always", "no");
        wlcp_conf_to_start(&x, &s3);
        CHECK(!s3.has_security);
        SETC(&x, "start_security_always", "yes");
        wlcp_conf_to_start(&x, &s3);
        CHECK(s3.has_security && s3.security == 2);
        SETC(&x, "start_security", "never");
        wlcp_conf_to_start(&x, &s3);
        CHECK(!s3.has_security);
    }
    {
        wlcp_conf x;
        base_conf(&x);
        SETC(&x, "send_start_session", "yes");
        CHECK(wlcp_conf_validate(&x, err, sizeof err) != 0); /* structured start needs its fields */
    }
    printf("0x4300, 0x4E0D, 0x4E0E parsers\n");
    {
        iap2_carplay_avail av;
        int up;
        iap2_transport_id_info ti;
        CHECK(iap2_msg_parse(V_AVAIL, sizeof V_AVAIL, &mv) == 0 && iap2_carplay_avail_parse(&mv, &av) == 0);
        CHECK(!av.has_wired && av.has_wireless && av.wireless_avail == 1 && av.has_wireless_bt_id && !strcmp(av.wireless_bt_id, "AA:BB:CC:DD:EE:FF"));
        CHECK(iap2_msg_parse(V_UPD_4E0D, sizeof V_UPD_4E0D, &mv) == 0 && iap2_wireless_update_parse(&mv, &up) == 0 && up == 1);
        CHECK(iap2_msg_parse(V_UPD_4E0E, sizeof V_UPD_4E0E, &mv) == 0 && iap2_transport_id_parse(&mv, &ti) == 0 && ti.has_bt && !ti.has_usb);
    }
    printf("subscriptions\n");
    {
        static const unsigned char *const ref[] = {V_SUB0, V_SUB1, V_SUB2, V_SUB3, V_SUB4};
        static const size_t rl[] = {sizeof V_SUB0, sizeof V_SUB1, sizeof V_SUB2, sizeof V_SUB3, sizeof V_SUB4};
        for (i = 0; i < IAP2_SUBS_COUNT; i++) {
            n = iap2_subscription_build(i, out, sizeof out);
            CHECK((size_t)n == rl[i] && !memcmp(out, ref[i], rl[i]));
        }
    }
    if (argc > 1 && !strcmp(argv[1], "--dump")) { /* for the optional sender-side parse test, tests/interop_sailplay.py */
        iap2_link l2;
        iap2_link_params p2;
        iap2_link_cb cb2;
        base_conf(&c);
        SETC(&c, "ea_protocol", "example.ea");
        SETC(&c, "send_start_session", "yes");
        SETC(&c, "start_ip", "fe80::1234");
        SETC(&c, "start_port", "7000");
        SETC(&c, "start_device_id", "00:11:22:33:44:66");
        SETC(&c, "start_public_key", "pairing-id-or-public-key-hex");
        SETC(&c, "start_source_version", "1.0");
        SETC(&c, "wifi_security", "wpa3t");
        CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
        wlcp_conf_to_ident(&c, &id);
        dump("ident", out, iap2_ident_build(&id, out, sizeof out));
        wlcp_conf_to_wifi(&c, &w);
        dump("wifi", out, iap2_wifi_build_reply(&w, out, sizeof out));
        dump("start", out, wlcp_build_start_session(&c, out, sizeof out));
        cb2.ctx = NULL; cb2.tx = tx; cb2.on_data = on_data; cb2.on_state = on_state;
        wlcp_conf_link_params(&c, &p2);
        CHECK(iap2_link_init(&l2, &p2, &cb2, 99) == 0);
        g_txn = 0;
        iap2_link_start(&l2, 0);
        dump("syn", g_tx, (int)g_txn);
        iap2_link_free(&l2);
    }
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    printf(g_fail ? "FAILED\n" : "ALL TESTS PASSED\n");
    return g_fail != 0;
}

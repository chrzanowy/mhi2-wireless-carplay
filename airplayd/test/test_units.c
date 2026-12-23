/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Configuration, identity files, /info, the event channel against an in-process phone, SETUP / TEARDOWN / feedback of a
 * session. Sockets on 127.0.0.1 only; files in a fresh temporary directory. */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <unistd.h>

#include "ap_conf.h"
#include "ap_ident.h"
#include "ap_net.h"
#include "appfiles.h"
#include "bplist.h"
#include "ctrl_conn.h"
#include "events.h"
#include "guard.h"
#include "iaps.h"
#include "presence.h"
#include "info.h"
#include "pair.h"
#include "pcrypto.h"
#include "rtsp.h"
#include "setup.h"
#include "tcheck.h"
#include "wlcp_log.h"

/* fsync of everything linked into this test, wl_file.c included (the executable's symbol comes before the C library's): counted */
static unsigned g_syncs;
int fsync(int fd)
{
    (void)fd;
    g_syncs++;
    return 0;
}

static char g_dir[256];

static void path(char *out, const char *name) { snprintf(out, 300, "%s/%s", g_dir, name); }

static void put_file(const char *name, const char *text)
{
    char p[300];
    FILE *f;
    path(p, name);
    f = fopen(p, "w");
    fputs(text, f);
    fclose(f);
}

/* host tests bind any free port (several tests and other programs share the machine) */
static void ephemeral(ap_conf *c)
{
    c->allow_ephemeral_ports = 1;
    c->event_port = c->timing_port = c->keepalive_port = c->screen_port = c->alt_screen_port = c->audio_port_base = c->data_port = 0;
}

/* a second screen with a safe area, as another project's file sets it */
static void second_on(ap_conf *c)
{
    c->alt.enable = 1;
    c->alt.safe_x = 240;
    c->alt.safe_y = 60;
    c->alt.safe_w = 320;
    c->alt.safe_h = 340;
}

static void conf_tests(void)
{
    ap_conf c;
    char err[200], p[300];
    ap_conf_defaults(&c);
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "defaults are valid (%s)", err);
    CHECK(!c.alt.safe_x && !c.alt.safe_y && !c.alt.safe_w && !c.alt.safe_h && !c.main.safe_w && c.alt_keyframe_frames == 0,
          "defaults: no safe area on either display, periodic alt keyframe off");
    second_on(&c);
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "second screen with a safe area is valid (%s)", err);
    c.alt.safe_w = 600;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "alt_safe"), "alt safe area outside the display refused (%s)", err);
    c.alt.safe_w = 0;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "alt_safe"), "alt safe area with only w 0 refused");
    c.alt.safe_h = 0;
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "alt safe area off (w and h 0) is valid");
    ap_conf_defaults(&c);
    CHECK(c.body_max == 524288 && c.udp_rcvbuf == 786432, "defaults: body_max 512 KB (one iAPSendMessage), udp_rcvbuf 768 KB");
    CHECK(!c.iap2_session && c.iap2_session_port == 57343, "defaults: iap2_session off, wlcpd port 57343");
    put_file("a.conf", "# comment\nname = \" Car  \"\nlisten_port = 7000\nfeatures = 0x6144540380\nalt_enable = no\n"
                       "main_width=1264\n  night_mode = yes  \n");
    path(p, "a.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == 0 && !strcmp(c.name, " Car  ") && c.listen_port == 7000 &&
              c.features == 0x6144540380ull && !c.alt.enable && c.main.width == 1264 && c.night_mode,
          "load: quotes, hex, booleans, display keys");
    put_file("b.conf", "nosuchkey = 1\n");
    path(p, "b.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == -1 && strstr(err, "line 1") && strstr(err, "nosuchkey"), "unknown key (%s)", err);
    put_file("c.conf", "\n\nlisten_port = 70000\n");
    path(p, "c.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == -1 && strstr(err, "line 3"), "out of range (%s)", err);
    /* visit 6 live drive (2026-12-04): alt_audio_min_ms, default 150, range 0..500 */
    ap_conf_defaults(&c);
    CHECK(c.alt_audio_min_ms == 150, "alt_audio_min_ms default 150 (%u)", c.alt_audio_min_ms);
    CHECK(ap_conf_set(&c, "alt_audio_min_ms", "0", err, sizeof err) == 0 && c.alt_audio_min_ms == 0, "alt_audio_min_ms 0 = off");
    CHECK(ap_conf_set(&c, "alt_audio_min_ms", "500", err, sizeof err) == 0 && c.alt_audio_min_ms == 500, "alt_audio_min_ms 500 ok");
    CHECK(ap_conf_set(&c, "alt_audio_min_ms", "501", err, sizeof err) != 0, "alt_audio_min_ms 501 refused");
    /* car visit 2026-12-11: call_audio_min_ms, default 100, range 0..500, tunable */
    CHECK(c.call_audio_min_ms == 100, "call_audio_min_ms default 100 (%u)", c.call_audio_min_ms);
    CHECK(ap_conf_set(&c, "call_audio_min_ms", "0", err, sizeof err) == 0 && c.call_audio_min_ms == 0, "call_audio_min_ms 0 = off");
    CHECK(ap_conf_set(&c, "call_audio_min_ms", "501", err, sizeof err) != 0, "call_audio_min_ms 501 refused");
    {
        const char *const *tk = ap_conf_tune_keys();
        int found = 0;
        for (; *tk; tk++)
            found |= !strcmp(*tk, "call_audio_min_ms");
        CHECK(found, "call_audio_min_ms is tunable without a card");
        for (found = 0, tk = ap_conf_tune_keys(); *tk; tk++)
            found |= !strcmp(*tk, "duck_mode");
        CHECK(found, "duck_mode is tunable without a card");
    }
    {
        char ig[64], ap[200];
        ap_conf t;
        ap_conf_defaults(&t);
        put_file("tune-dm.conf", "duck_mode = factory\n");
        path(p, "tune-dm.conf");
        CHECK(ap_conf_load_tune(&t, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == 0 && !strcmp(t.duck_mode, "factory") && !ig[0],
              "tuning overlay: duck_mode = factory applied (%s)", err);
        put_file("tune-dm.conf", "duck_mode = loud\n");
        CHECK(ap_conf_load_tune(&t, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == -1 && !strcmp(t.duck_mode, "factory"),
              "tuning overlay: a bad duck_mode changes nothing");
    }
    { /* the second screen file: off without it, all or nothing */
        static const char OK[] = "# second screen\nalt_enable = yes\nalt_width = 640\nalt_height = 360\nalt_scale_path = /x/scale\ncluster_src_dir = /x/src\n"
                                 "cluster_ring_path = /x/ring\ncluster_idr_path = /x/idr\n";
        static const char *const bad[] = {
            "alt_enable = yes\n",                                                                  /* no paths */
            "alt_enable = yes\ncluster_src_dir = /x\ncluster_ring_path = /x/r\n",                  /* one missing */
            "alt_enable = yes\ncluster_src_dir = x\ncluster_ring_path = /r\ncluster_idr_path = /i\n", /* a relative path */
            "alt_enable = maybe\n", "alt_enable = no\nmain_width = 800\n", "alt_enable = no\nname = X\n",
            "alt_enable = no\ncluster_create_ring = yes\n", "alt_enable\n", "alt_enable = no\nalt_uuid = 1\nalt_width = 1\n"};
        ap_conf t, ref;
        size_t bi, ki;
        ap_conf_defaults(&t);
        ref = t;
        CHECK(!t.alt.enable && !strcmp(t.second_screen_path, "/mnt/persist/wlcp/second-screen.conf"),
              "second screen: off by default");
        path(p, "second-none.conf");
        CHECK(ap_conf_load_second(&t, p, err, sizeof err) == 1 && !memcmp(&t, &ref, sizeof t), "second screen: no file, nothing changed");
        put_file("second.conf", OK);
        path(p, "second.conf");
        CHECK(ap_conf_load_second(&t, p, err, sizeof err) == 0 && t.alt.enable && t.alt.width == 640 && !strcmp(t.cluster_ring_path, "/x/ring") &&
                  t.main.width == ref.main.width,
              "second screen: a good file switches it on, the retired alt_scale_path is skipped (%s)", err);
        for (bi = 0; bi < sizeof bad / sizeof bad[0]; bi++) {
            t = ref;
            t.alt.enable = 1; /* also when the configuration itself had it on */
            put_file("second.conf", bad[bi]);
            err[0] = 0;
            CHECK(ap_conf_load_second(&t, p, err, sizeof err) == -1 && err[0] && !memcmp(&t, &ref, sizeof t),
                  "second screen: damaged file %u: off, nothing of it taken (%s)", (unsigned)bi, err);
        }
        t = ref;
        t.alt.enable = 1;
        put_file("second.conf", OK);
        chmod(p, 0);
        if (geteuid() != 0) {
            CHECK(ap_conf_load_second(&t, p, err, sizeof err) == -1 && !memcmp(&t, &ref, sizeof t), "second screen: unreadable file: off (%s)", err);
            CHECK(ap_conf_load_tune(&t, p, NULL, 0, NULL, 0, err, sizeof err) == 1 && !memcmp(&t, &ref, sizeof t),
                  "tuning overlay: an unreadable file counts as none");
        }
        chmod(p, 0600);
        for (ki = 0; ap_conf_second_keys()[ki]; ki++)
            CHECK(!strncmp(ap_conf_second_keys()[ki], "alt_", 4) || !strncmp(ap_conf_second_keys()[ki], "cluster_", 8), "second screen key %s",
                  ap_conf_second_keys()[ki]);
    }
    put_file("d.conf", "night_mode = maybe\n");
    path(p, "d.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == -1, "bad boolean");
    put_file("e.conf", "name = secret-value-xyz\nlisten_port = abc\n");
    path(p, "e.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == -1 && !strstr(err, "abc") && !strstr(err, "secret"), "errors never echo values");
    ap_conf_defaults(&c);
    strcpy(c.auth_signer, "fake");
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1, "fake signer needs test_hooks");
    c.test_hooks = 1;
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "fake signer with test_hooks");
    strcpy(c.main.uuid, "not-a-uuid");
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1, "bad display uuid");
    ap_conf_defaults(&c);
    strcpy(c.pi_file, "relative/pi");
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1, "relative path refused");
    path(p, "missing.conf");
    CHECK(ap_conf_load(&c, p, err, sizeof err) == -1, "missing file");
    /* the phone-facing ports: fixed defaults (the hotspot firewall opens exactly these), no 0 without allow_ephemeral_ports */
    ap_conf_defaults(&c);
    CHECK(c.listen_port == 5000 && c.event_port == 5001 && c.screen_port == 6030 && c.alt_screen_port == 6031 && c.data_port == 7001 &&
              c.keepalive_port == 6020 && c.timing_port == 7010 && c.audio_port_base == 7070 && !c.allow_ephemeral_ports,
          "port defaults: TCP 5000 5001 6030 6031 7001, UDP 6020 7010 7070..7075");
    {
        const char *keys[] = {"event_port", "timing_port", "keepalive_port", "screen_port", "alt_screen_port", "audio_port_base", "data_port"};
        size_t i;
        for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
            ap_conf_defaults(&c);
            CHECK(ap_conf_set(&c, keys[i], "0", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1 &&
                      strstr(err, keys[i]) && strstr(err, "allow_ephemeral_ports"),
                  "%s = 0 refused without allow_ephemeral_ports (%s)", keys[i], err);
            CHECK(ap_conf_set(&c, "allow_ephemeral_ports", "yes", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == 0,
                  "%s = 0 taken with allow_ephemeral_ports = yes (%s)", keys[i], err);
        }
    }
    ap_conf_defaults(&c);
    c.screen_port = c.event_port;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "TCP"), "two TCP listeners on one port refused (%s)", err);
    ap_conf_defaults(&c);
    c.data_port = c.listen_port;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "TCP"), "data_port = listen_port refused (%s)", err);
    ap_conf_defaults(&c);
    c.keepalive_port = 7075;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "UDP"), "keepalive_port inside the audio range refused (%s)", err);
    ap_conf_defaults(&c);
    c.timing_port = c.keepalive_port;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "UDP"), "timing_port = keepalive_port refused (%s)", err);
    ap_conf_defaults(&c);
    c.audio_port_base = 57340;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "UDP"), "audio range over the loopback command ports refused (%s)", err);
    ap_conf_defaults(&c);
    c.timing_port = c.event_port; /* TCP and UDP may share a number */
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "the same number for a TCP and a UDP socket is allowed (%s)", err);
    ephemeral(&c);
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0, "all ephemeral with allow_ephemeral_ports (%s)", err);
}

static void ident_tests(void)
{
    ap_ident a, b;
    char pi[300], pk[300], sk[300], peers[300], err[200], buf[200];
    pair_hooks h;
    uint8_t id[20], key[32], got[32];
    struct stat st;
    FILE *f;
    int i;
    path(pi, "pairing/pi");
    path(pk, "pairing/pk.hex");
    path(sk, "pairing/ltsk");
    path(peers, "pairing/peers");
    g_syncs = 0;
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0, "identity created (%s)", err);
    CHECK(g_syncs == 3, "pi, ltsk and pk.hex are on the flash before their rename (%u fsync)", g_syncs);
    CHECK(strlen(a.pi) == 36 && a.pi[14] == '4', "pi is a version 4 UUID");
    f = fopen(pk, "r");
    CHECK(f && fgets(buf, sizeof buf, f) && strlen(buf) == 65, "pk.hex: 64 hex + newline");
    if (f)
        fclose(f);
    {
        char hex[65];
        for (i = 0; i < 32; i++)
            snprintf(hex + 2 * i, 3, "%02x", a.id.ltpk[i]);
        CHECK(!strncmp(buf, hex, 64), "pk.hex is the identity's public key");
    }
    CHECK(stat(sk, &st) == 0 && (st.st_mode & 0777) == 0600, "ltsk is 0600");
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && !strcmp(a.pi, b.pi) && !memcmp(a.id.ltpk, b.id.ltpk, 32),
          "identity is stable across restarts");
    h = ap_ident_hooks(&b);
    memset(id, 'p', sizeof id);
    memset(key, 0x42, sizeof key);
    CHECK(h.find_peer(h.ctx, id, sizeof id, got) != 0, "unknown peer");
    g_syncs = 0;
    CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "peer saved");
    CHECK(g_syncs == 1, "peers is on the flash before its rename (%u fsync)", g_syncs);
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0 && a.npeers == 1, "peer file read back");
    h = ap_ident_hooks(&a);
    CHECK(h.find_peer(h.ctx, id, sizeof id, got) == 0 && !memcmp(got, key, 32), "peer found after a restart");
    {   /* reviews A-W4, B-W3: a stored identifier keeps its key, a full table refuses, nobody is pushed out */
        uint8_t other[32];
        unsigned saved = a.saved;
        memset(other, 0x43, sizeof other);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0 && a.saved == saved, "same phone, same key: accepted, file not rewritten");
        CHECK(h.save_peer(h.ctx, id, sizeof id, other) == -PAIR_ERR_AUTH && h.find_peer(h.ctx, id, sizeof id, got) == 0 &&
                  !memcmp(got, key, 32), "same identifier with another key: refused, the stored key kept");
    }
    for (i = 0; i < AP_PEERS_MAX - 1; i++) {
        id[0] = (uint8_t)('A' + i);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "peer %d stored", i + 2);
    }
    CHECK(a.npeers == AP_PEERS_MAX, "peer table full at %d", AP_PEERS_MAX);
    id[0] = 'z';
    CHECK(h.save_peer(h.ctx, id, sizeof id, key) == -PAIR_ERR_MAXPEERS && a.npeers == AP_PEERS_MAX,
          "full table: a new phone is refused (MaxPeers)");
    memset(id, 'p', sizeof id);
    CHECK(h.find_peer(h.ctx, id, sizeof id, got) == 0, "the first stored phone is still there (nobody pushed out)");
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && b.npeers == AP_PEERS_MAX, "peer file holds all %d",
          AP_PEERS_MAX);
    put_file("pairing/pi", "not a uuid\n");
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == -1, "corrupt pi refused");
}

/* ---- pairing guard (guard.h) ---- */
static uint64_t g_fake_ms;
static uint64_t fake_mono(void *ctx) { (void)ctx; return g_fake_ms; }
static uint8_t g_fake_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static int g_fake_mac_ok;
static int fake_mac(uint32_t ip, uint8_t mac[6])
{
    (void)ip;
    if (!g_fake_mac_ok)
        return -1;
    memcpy(mac, g_fake_mac, 6);
    return 0;
}

static void guard_tests(void)
{
    ap_guard g;
    guard_record r;
    char rp[300], rec[200];
    const char *why;
    uint64_t t0 = 5000000000000ull;
    int i;
    unsigned w;
    /* rate limits: per address; the totals are a high ceiling only */
    guard_init(&g, "", 120, 5);
    for (i = 0; i < GUARD_SETUP_PER_IP; i++)
        CHECK(guard_rate(&g, GUARD_SETUP, 0x0a000002u, t0) == 0, "pair-setup %d from one address allowed", i + 1);
    w = guard_rate(&g, GUARD_SETUP, 0x0a000002u, t0);
    CHECK(w >= 1 && w <= 10, "pair-setup %d within 10 s: backoff %u s", GUARD_SETUP_PER_IP + 1, w);
    for (i = 0; i < GUARD_SETUP_TOTAL - GUARD_SETUP_PER_IP; i++)
        CHECK(guard_rate(&g, GUARD_SETUP, 0x0a000003u + (unsigned)i, t0) == 0, "pair-setup from another address allowed");
    CHECK(guard_rate(&g, GUARD_SETUP, 0x0a0000f0u, t0) != 0, "safety ceiling of pair-setup over all addresses (%d per 10 s)",
          GUARD_SETUP_TOTAL);
    CHECK(guard_rate(&g, GUARD_SETUP, 0x0a0000f0u, t0 + GUARD_WIN_NS) == 0, "allowed again after the window");
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000009u, t0) == 0, "pair-verify has its own budget");
    guard_failed(&g, 0x0a000009u, t0);
    w = guard_rate(&g, GUARD_VERIFY, 0x0a000009u, t0 + 1000000000ull);
    CHECK(w >= 1 && w <= 2, "after a failure the address backs off (%u s)", w);
    guard_failed(&g, 0x0a000009u, t0 + 3000000000ull);
    w = guard_rate(&g, GUARD_VERIFY, 0x0a000009u, t0 + 3000000000ull);
    CHECK(w >= 3 && w <= 4, "the backoff doubles (%u s)", w);
    guard_succeeded(&g, 0x0a000009u);
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000009u, t0 + 3000000000ull) == 0, "a success clears the backoff");
    /* B-R2: a hotspot client with the Wi-Fi password failing from many addresses does not lock out anybody else */
    guard_init(&g, "", 120, 5);
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000005u, t0) == 0, "the phone verifies");
    guard_succeeded(&g, 0x0a000005u);
    for (i = 0; i < 30; i++) {
        guard_rate(&g, GUARD_VERIFY, 0x0a000100u + (unsigned)i, t0 + 1000u * (unsigned)i);
        guard_failed(&g, 0x0a000100u + (unsigned)i, t0 + 1000u * (unsigned)i);
    }
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000200u, t0 + 1000000ull) == 0, "30 failures of other addresses: a new address is not blocked");
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000005u, t0 + 1000000ull) == 0, "30 failures of other addresses: the known phone verifies");
    for (i = 0; i < 3 * GUARD_VERIFY_TOTAL; i++) /* other addresses exhaust the total pair-verify ceiling */
        guard_rate(&g, GUARD_VERIFY, 0x0c000000u + (unsigned)i, t0 + 2000000ull);
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0c0000ffu, t0 + 2000000ull) != 0, "the total pair-verify ceiling holds for unknown addresses");
    CHECK(guard_rate(&g, GUARD_VERIFY, 0x0a000005u, t0 + 2000000ull) == 0, "the known phone is not held by the total ceiling");
    for (i = 0; i < 40; i++) /* more addresses than slots: the table rotates, the known phone stays */
        guard_rate(&g, GUARD_VERIFY, 0x0b000000u + (unsigned)i, t0 + 61000000000ull);
    {
        int found = 0;
        for (i = 0; i < GUARD_PEERS; i++)
            found |= g.p[i].last_ns && g.p[i].ip == 0x0a000005u && g.p[i].known;
        CHECK(found, "address table rotation keeps the known phone");
    }
    /* /auth-setup spacing, per address (B N-R7) */
    CHECK(guard_auth_setup(&g, 0x0a000005u, t0) == 0, "/auth-setup: first chip call allowed");
    w = guard_auth_setup(&g, 0x0a000005u, t0 + 2000000000ull);
    CHECK(w >= 3 && w <= 4, "/auth-setup again after 2 s from the same address: wait %u s", w);
    CHECK(guard_auth_setup(&g, 0x0a000006u, t0 + 2000000000ull) == 0, "/auth-setup from another address is not held by it");
    CHECK(guard_auth_setup(&g, 0x0a000005u, t0 + 5000000000ull) == 0, "/auth-setup after 5 s allowed");
    /* the Bluetooth phone record */
    CHECK(guard_parse_record("v=1\nt=123\nbt=001122334455\nmac=02:11:22:33:44:55\nip=10.0.0.5\nfuture=1\n", 66, &r) == 0 &&
              r.t == 123 && r.have_mac && r.have_ip && r.ip == 0x0a000005u && r.mac[5] == 0x55 && !r.have_wifi_t,
          "record parsed, unknown key ignored");
    CHECK(guard_parse_record("v=2\nt=1\n", 8, &r) == -1, "record v=2 refused");
    CHECK(guard_parse_record("v=1\nbt=00\n", 10, &r) == -1, "record without t refused");
    CHECK(guard_parse_record("v=1\nt=1x\n", 9, &r) == -1, "record with a bad t refused");
    CHECK(guard_parse_record("v=1\nt=1\nmac=0211\n", 17, &r) == -1, "record with a bad mac refused");
    CHECK(guard_parse_record("v=1\nt=1\nwifi_ts_ms=9z\n", 22, &r) == -1, "record with a bad wifi_ts_ms refused");
    path(rp, "bt-phone");
    guard_init(&g, rp, 120, 5);
    g.clock.now_ms = fake_mono;
    g.mac_of = fake_mac;
    g_fake_ms = 1000000;
    CHECK(guard_window(&g, 0x0a000005u, &why) == -1 && why, "no record: pair-setup refused (%s)", why ? why : "-");
    snprintf(rec, sizeof rec, "v=1\nt=%llu\nbt=001122334455\nip=10.0.0.5\n", (unsigned long long)g_fake_ms);
    put_file("bt-phone", rec);
    CHECK(guard_window(&g, 0x0a000005u, &why) == -1, "record before the Wi-Fi handover (no wifi_ts_ms): refused (%s)", why ? why : "-");
    snprintf(rec, sizeof rec, "v=1\nt=%llu\nwifi_ts_ms=%llu\nbt=001122334455\nip=10.0.0.5\n", (unsigned long long)g_fake_ms,
             (unsigned long long)(g_fake_ms - 5000));
    put_file("bt-phone", rec);
    CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "fresh handover, the phone's address: allowed");
    CHECK(guard_window(&g, 0x0a000006u, &why) == -1, "another hotspot client: refused (%s)", why ? why : "-");
    guard_consume(&g);
    CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "the same phone pairs again on the same handover (a failed session): allowed");
    CHECK(guard_window(&g, 0x0a000006u, &why) == -1, "after a pairing, another hotspot client: still refused");
    guard_consume(&g);
    CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "third pairing on the same handover: allowed");
    guard_consume(&g);
    CHECK(guard_window(&g, 0x0a000005u, &why) == -1, "the handover is used up by three pairings (%s)", why ? why : "-");
    g_fake_ms += 10000;
    snprintf(rec, sizeof rec, "v=1\nt=%llu\nwifi_ts_ms=%llu\nmac=021122334455\n", (unsigned long long)g_fake_ms,
             (unsigned long long)(g_fake_ms - 1000));
    put_file("bt-phone", rec);
    g_fake_mac_ok = 0;
    CHECK(guard_window(&g, 0x0a000007u, &why) == -1, "MAC in the record, ARP has none: refused");
    g_fake_mac_ok = 1;
    CHECK(guard_window(&g, 0x0a000007u, &why) == 0, "MAC matches: allowed");
    g_fake_mac[0] = 0x06;
    CHECK(guard_window(&g, 0x0a000007u, &why) == -1, "another MAC: refused (%s)", why ? why : "-");
    g_fake_mac[0] = 0x02;
    g_fake_ms += 121000;
    CHECK(guard_window(&g, 0x0a000007u, &why) == -1, "handover older than the window: refused (%s)", why ? why : "-");
    snprintf(rec, sizeof rec, "v=1\nt=%llu\nwifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms, (unsigned long long)(g_fake_ms + 60000));
    put_file("bt-phone", rec);
    CHECK(guard_window(&g, 0x0a000007u, &why) == -1, "handover from the future: refused");
    snprintf(rec, sizeof rec, "v=1\nt=%llu\nwifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms, (unsigned long long)g_fake_ms);
    put_file("bt-phone", rec);
    CHECK(guard_window(&g, 0x0a000008u, &why) == 0, "record without an address: any client within the window");
    {
        uint8_t mac[6];
        CHECK(guard_arp_mac(0x7f000001u, mac) != 0, "ARP lookup of loopback: no entry, no crash");
    }
    /* the one-line form wlcpd writes (wlcpd/wlcp_btphone.h): ts_ms refreshed every 5 s while the link is up, wifi_ts_ms fixed at
       the 0x5703 reply, mac= once exactly one new hotspot station appeared */
    CHECK(guard_parse_record("v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=777\n", 43, &r) == 0 && r.t == 777 &&
              !strcmp(r.key, "AA:BB:CC:DD:EE:FF|usb1") && !r.have_ip && !r.have_mac && !r.have_wifi_t, "wlcpd's one-line record parsed");
    CHECK(guard_parse_record("v=1 bt=- id=- ts_ms=5 wifi_ts_ms=4 mac=02:11:22:33:44:55\n", 56, &r) == 0 && r.key[0] == 0 &&
              r.have_wifi_t && r.wifi_t == 4 && r.have_mac, "unknown phone (bt=- id=-): no key; wifi_ts_ms and mac parsed");
    guard_init(&g, rp, 120, 5);
    g.clock.now_ms = fake_mono;
    g.mac_of = fake_mac;
    {
        uint64_t hand = g_fake_ms;
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=%llu wifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)hand);
        put_file("bt-phone", rec);
        CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "one-line record, fresh handover: allowed");
        /* the link lives on: ts_ms keeps being refreshed, the window still closes 120 s after the handover */
        g_fake_ms += 119000;
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=%llu wifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)hand);
        put_file("bt-phone", rec);
        CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "119 s after the handover: allowed");
        g_fake_ms += 2000;
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=%llu wifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)hand);
        put_file("bt-phone", rec);
        CHECK(guard_window(&g, 0x0a000005u, &why) == -1, "121 s after the handover, link still up and refreshed: refused (%s)",
              why ? why : "-");
        /* a new handover (new 0x5703 reply) opens a new window, counted on its own */
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=%llu wifi_ts_ms=%llu mac=02:11:22:33:44:55\n",
                 (unsigned long long)g_fake_ms, (unsigned long long)g_fake_ms);
        put_file("bt-phone", rec);
        g_fake_mac_ok = 1;
        g_fake_mac[0] = 0x06;
        CHECK(guard_window(&g, 0x0a000009u, &why) == -1, "new handover bound to the phone's MAC: another client refused");
        g_fake_mac[0] = 0x02;
        CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "new handover, the phone's MAC: allowed");
        guard_consume(&g);
        g_fake_ms += 5000;
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:DD:EE:FF id=usb1 ts_ms=%llu wifi_ts_ms=%llu mac=02:11:22:33:44:55\n",
                 (unsigned long long)g_fake_ms, (unsigned long long)(g_fake_ms - 5000));
        put_file("bt-phone", rec);
        CHECK(guard_window(&g, 0x0a000005u, &why) == 0, "refreshed record of the same handover, second pairing: allowed");
        guard_consume(&g);
        guard_consume(&g);
        CHECK(guard_window(&g, 0x0a000005u, &why) == -1, "refreshed record of the same handover: used up (%s)", why ? why : "-");
    }
}

/* ---- the cable wins (presence.h) ---- */
static void presence_tests(void)
{
    ap_conf c;
    char d[300], f[300], st[300], buf[256], addr[40];
    FILE *fp;
    size_t n;
    ap_conf_defaults(&c);
    path(d, "wired");
    mkdir(d, 0700);
    path(f, "wired/fs");
    mkdir(f, 0700);
    strcpy(c.wired_fs_dir, f);
    path(f, "wired/pps");
    mkdir(f, 0700);
    strcpy(c.wired_pps_dir, f);
    path(f, "wired/ipod0");
    strcpy(c.wired_ipod_dev, f);
    CHECK(presence_wired(&c) == PRESENCE_NONE, "no wired iPhone");
    put_file("wired/pps/dev1", "[n]vendor_id::0x1234\n");
    CHECK(presence_wired(&c) == PRESENCE_NONE, "a PPS device of another vendor does not count");
    put_file("wired/pps/dev2", "[n]vendor_id::0x05ac\nproduct_id::0x12a8\n");
    CHECK(presence_wired(&c) == PRESENCE_PPS, "PPS device object with the Apple vendor id");
    path(f, "wired/fs/ipod-0");
    mkdir(f, 0700);
    CHECK(presence_wired(&c) == PRESENCE_FS, "/fs ipod- entry");
    put_file("wired/ipod0", "");
    CHECK(presence_wired(&c) == PRESENCE_DEV, "device node");
    { /* the checker thread: the main loop reads its last result (car 2026-11-22: a blocking path hung the loop) */
        static ap_conf tc;
        struct timespec ts = {0, 50000000L};
        uint64_t age = 0;
        int k = PRESENCE_WAIT, i;
        tc = c;
        CHECK(presence_start(&tc) == 0, "cable check thread started");
        for (i = 0; i < 60 && (k = presence_get(ap_now_ns(), &age)) == PRESENCE_WAIT; i++)
            nanosleep(&ts, NULL);
        CHECK(k == PRESENCE_DEV && age < (uint64_t)PRESENCE_STALE_MS * 1000000ull, "thread: device node seen, fresh result");
        unlink(tc.wired_ipod_dev);
        for (i = 0; i < 60 && (k = presence_get(ap_now_ns(), &age)) == PRESENCE_DEV; i++)
            nanosleep(&ts, NULL);
        CHECK(k == PRESENCE_FS, "thread: node gone, /fs entry seen in a later round");
        CHECK(presence_get(ap_now_ns() + (uint64_t)(PRESENCE_STALE_MS + 1000) * 1000000ull, &age) == PRESENCE_STALE,
              "thread: a result older than PRESENCE_STALE_MS is stale (state kept)");
        { char dd[300]; path(dd, "wired/fs/ipod-0"); rmdir(dd); path(dd, "wired/pps/dev2"); unlink(dd); }
        for (i = 0; i < 60 && (k = presence_get(ap_now_ns(), &age)) != PRESENCE_NONE; i++)
            nanosleep(&ts, NULL);
        CHECK(k == PRESENCE_NONE, "thread: no wired iPhone left, none");
        { char dd[300]; path(dd, "wired/fs/ipod-0"); mkdir(dd, 0700); }
        put_file("wired/pps/dev2", "[n]vendor_id::0x05ac\nproduct_id::0x12a8\n");
        put_file("wired/ipod0", "");
    }
    { /* phone-gone names the station that left; only the session's own phone ends it */
        char m[24];
        presence_gone_mac("v=1\nts_ms=5\nmac=AA:bb:CC:00:11:22\n", m);
        CHECK(!strcmp(m, "aa:bb:cc:00:11:22"), "phone-gone: mac= read, lower case");
        presence_gone_mac("v=1\nts_ms=5\n", m);
        CHECK(m[0] == 0, "phone-gone: no mac= line");
        presence_gone_mac("v=1\nmac=zz:bb:cc:00:11:22\n", m);
        CHECK(m[0] == 0, "phone-gone: malformed mac= ignored");
        CHECK(presence_gone_match("aa:bb:cc:00:11:22", "AA:BB:CC:00:11:22") == 1, "same station (any case): session ends");
        CHECK(presence_gone_match("aa:bb:cc:00:11:99", "AA:BB:CC:00:11:22") == 0, "another station (a laptop): session kept");
        CHECK(presence_gone_match("", "AA:BB:CC:00:11:22") == 1, "older wlcpd without mac=: session ends as before");
        CHECK(presence_gone_match("aa:bb:cc:00:11:22", "") == 1, "session without macAddress: ends as before");
    }
    c.wired_ipod_dev[0] = c.wired_fs_dir[0] = c.wired_pps_dir[0] = 0;
    CHECK(presence_wired(&c) == PRESENCE_NONE, "empty paths: checks off");
    CHECK(net_tcp_listen("0.0.0.0", 0, 1, NULL) < 0 && net_tcp_listen("", 0, 1, NULL) < 0 && net_udp_bind("0.0.0.0", 0, NULL) < 0,
          "the wildcard address is never bound");
    CHECK(presence_if_addr("no-such-if0", addr) == -1, "unknown interface: no address");
    CHECK(presence_if_addr("lo0", addr) == 0 ? !strcmp(addr, "127.0.0.1") : presence_if_addr("lo", addr) == 0,
          "loopback interface: its address");
    path(st, "receiver-state");
    CHECK(presence_write_state(st, "listening", "10.0.0.1", 5000) == 0, "state file written");
    fp = fopen(st, "r");
    n = fp ? fread(buf, 1, sizeof buf - 1, fp) : 0;
    if (fp)
        fclose(fp);
    buf[n] = 0;
    snprintf(f, sizeof f, "v=1\nstate=listening\npid=%ld\naddr=10.0.0.1\nport=5000\n", (long)getpid());
    CHECK(!strcmp(buf, f), "state file: v, state, pid, addr, port");
    CHECK(presence_write_state(st, "yielded", NULL, 5000) == 0, "state yielded written");
    fp = fopen(st, "r");
    n = fp ? fread(buf, 1, sizeof buf - 1, fp) : 0;
    if (fp)
        fclose(fp);
    buf[n] = 0;
    CHECK(strstr(buf, "state=yielded\n") && !strstr(buf, "addr="), "yielded: no address line");
}

static void info_tests(void)
{
    ap_conf c;
    static uint8_t out[16384];
    uint8_t pk[32];
    long n;
    bp_doc d;
    bp_obj r, arr, e;
    uint64_t v;
    int64_t sv;
    size_t i, dl;
    const uint8_t *desc;
    char s[64];
    int found_aac = 0;
    ap_conf_defaults(&c);
    memset(pk, 7, sizeof pk);
    n = info_build(&c, "x", pk, out, sizeof out);
    CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK && bp_count(&d, bp_dict_get(&d, bp_root(&d), "displays")) == 1,
          "no second screen by default: /info has the main display only");
    second_on(&c);
    memset(pk, 7, sizeof pk);
    n = info_build(&c, "11111111-2222-4333-8444-555555555555", pk, out, sizeof out);
    CHECK(n > 3000 && n < 12000, "/info built (%ld bytes)", n);
    CHECK(bp_open(&d, out, (size_t)n, NULL) == BP_OK, "/info parses");
    r = bp_root(&d);
    CHECK(bp_get_str(&d, r, "pi", s, sizeof s) > 0 && !strcmp(s, "11111111-2222-4333-8444-555555555555"), "pi");
    CHECK(bp_dict_get(&d, r, "pk") == BP_NIL, "no pk unless info_pk");
    CHECK(bp_get_uint(&d, r, "features", &v) == 0 && v == 0x6144540380ull, "features");
    CHECK(bp_get_uint(&d, r, "statusFlags", &v) == 0 && v == 4, "statusFlags");
    CHECK(bp_dict_get(&d, r, "bluetoothIDs") == BP_NIL, "bluetoothIDs only when configured");
    arr = bp_dict_get(&d, r, "displays");
    CHECK(bp_count(&d, arr) == 2, "two displays");
    e = bp_array_at(&d, arr, 1);
    CHECK(bp_get_uint(&d, e, "type", &v) == 0 && v == 111 && bp_get_str(&d, e, "initialURL", s, sizeof s) > 0 &&
              !strcmp(s, "maps:/car/instrumentcluster/map"),
          "alt display 111 with the cluster map URL");
    CHECK(bp_get_uint(&d, e, "widthPixels", &v) == 0 && v == 800 && bp_get_uint(&d, e, "heightPixels", &v) == 0 && v == 480 &&
              bp_get_uint(&d, e, "widthPhysical", &v) == 0 && v == 240 && bp_get_uint(&d, e, "heightPhysical", &v) == 0 && v == 144 &&
              bp_get_uint(&d, e, "maxFPS", &v) == 0 && v == 40,
          "alt display default: 800x480, 240x144 mm, 40 fps");
    {
        bp_obj va = bp_dict_get(&d, e, "viewAreas"), a0, sa;
        uint64_t x, y, w, h;
        CHECK(bp_count(&d, va) == 1 && bp_get_uint(&d, e, "initialViewArea", &v) == 0 && v == 0, "alt: one view area, initial 0");
        a0 = bp_array_at(&d, va, 0);
        CHECK(bp_get_uint(&d, a0, "originXPixels", &x) == 0 && bp_get_uint(&d, a0, "originYPixels", &y) == 0 &&
                  bp_get_uint(&d, a0, "widthPixels", &w) == 0 && bp_get_uint(&d, a0, "heightPixels", &h) == 0 && x == 0 && y == 0 &&
                  w == 800 && h == 480,
              "alt view area = the whole display");
        sa = bp_dict_get(&d, a0, "safeArea");
        CHECK(bp_get_uint(&d, sa, "originXPixels", &x) == 0 && bp_get_uint(&d, sa, "originYPixels", &y) == 0 &&
                  bp_get_uint(&d, sa, "widthPixels", &w) == 0 && bp_get_uint(&d, sa, "heightPixels", &h) == 0 && x == 240 && y == 60 &&
                  w == 320 && h == 340,
              "alt safe area 240/60/320/340");
    }
    e = bp_array_at(&d, arr, 0);
    CHECK(bp_dict_get(&d, e, "viewAreas") == BP_NIL && bp_dict_get(&d, e, "initialViewArea") == BP_NIL,
          "main display: no viewAreas without a safe area");
    CHECK(bp_get_uint(&d, e, "widthPixels", &v) == 0 && v == 1264 && bp_get_uint(&d, e, "heightPixels", &v) == 0 && v == 640 &&
              bp_get_uint(&d, e, "maxFPS", &v) == 0 && v == 30 && bp_get_uint(&d, e, "widthPhysical", &v) == 0 && v == 210 &&
              bp_get_uint(&d, e, "heightPhysical", &v) == 0 && v == 106,
          "main display default 1264x640, 30 fps, 210x106 mm (values another receiver uses for this unit family)");
    arr = bp_dict_get(&d, r, "audioFormats");
    CHECK(bp_count(&d, arr) == 9, "nine audioFormats entries");
    for (i = 0; i < bp_count(&d, arr); i++) {
        e = bp_array_at(&d, arr, i);
        if (bp_get_uint(&d, e, "type", &v) == 0 && v == 102 && bp_get_str(&d, e, "audioType", s, sizeof s) > 0 && !strcmp(s, "media") &&
            bp_get_uint(&d, e, "audioOutputFormats", &v) == 0 && v == 0x800000)
            found_aac = 1;
    }
    CHECK(found_aac, "102 media offers AAC-LC 48 kHz stereo");
    CHECK(bp_count(&d, bp_dict_get(&d, r, "audioLatencies")) == 9, "audioLatencies");
    e = bp_array_at(&d, bp_dict_get(&d, bp_dict_get(&d, r, "modes"), "appStates"), 1);
    CHECK(bp_int(&d, bp_dict_get(&d, e, "speechMode"), &sv) == BP_OK && sv == -1, "speechMode -1");
    {
        static const uint8_t neg[] = {0x13, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        int hit = 0;
        for (i = 0; i + sizeof neg <= (size_t)n; i++)
            if (!memcmp(out + i, neg, sizeof neg))
                hit = 1;
        CHECK(hit, "-1 written as an 8-byte integer");
    }
    CHECK(out[8] == 0xdf, "root dictionary at offset 8");
    arr = bp_dict_get(&d, r, "hidDevices");
    CHECK(bp_count(&d, arr) == 4, "four HID devices (touch, knob, media, telephony)");
    e = bp_array_at(&d, arr, 0);
    CHECK(bp_get_str(&d, e, "uuid", s, sizeof s) > 0 && !strcmp(s, "2a2a2a2a") && bp_data(&d, bp_dict_get(&d, e, "hidDescriptor"), &desc, &dl) == 0 &&
              dl == 109 && desc[39] == 0xf0 && desc[40] == 0x04 && desc[50] == 0x80 && desc[51] == 0x02,
          "touch descriptor: 2 contacts, x max 1264, y max 640");
    CHECK(bp_get_str(&d, e, "displayUUID", s, sizeof s) > 0 && !strcmp(s, c.main.uuid), "HID bound to the main display");
    c.alt.enable = 0;
    c.info_pk = 1;
    strcpy(c.bt_id, "00:11:22:33:44:55");
    c.hid_knob = 0;
    n = info_build(&c, "11111111-2222-4333-8444-555555555555", pk, out, sizeof out);
    CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK, "variant parses");
    r = bp_root(&d);
    CHECK(bp_count(&d, bp_dict_get(&d, r, "displays")) == 1 && bp_count(&d, bp_dict_get(&d, r, "hidDevices")) == 3 &&
              bp_data(&d, bp_dict_get(&d, r, "pk"), &desc, &dl) == 0 && dl == 32 && bp_count(&d, bp_dict_get(&d, r, "bluetoothIDs")) == 1,
          "alt off, knob off, pk and bluetoothIDs on");
    CHECK(bp_dict_get(&d, r, "oemIcons") == BP_NIL && bp_dict_get(&d, r, "oemIconVisible") == BP_NIL, "no oem_icon_label: no icon keys");
    CHECK(info_build(&c, "x", pk, out, 100) < 0, "too small a buffer");
    /* V5-1: an own icon on the CarPlay home screen (the built-in white 120 x 120 PNG; oem_icon_file unreadable -> the same) */
    strcpy(c.oem_icon_label, "WL");
    strcpy(c.oem_icon_file, "/nonexistent/icon.png");
    n = info_build(&c, "11111111-2222-4333-8444-555555555555", pk, out, sizeof out);
    CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK, "with the icon: parses");
    r = bp_root(&d);
    e = bp_array_at(&d, bp_dict_get(&d, r, "oemIcons"), 0);
    {
        uint64_t iw = 0, ih = 0;
        int vis = 0;
        CHECK(bp_bool(&d, bp_dict_get(&d, r, "oemIconVisible"), &vis) == 0 && vis && bp_get_str(&d, r, "oemIconLabel", s, sizeof s) > 0 && !strcmp(s, "WL"),
              "oemIconVisible true, oemIconLabel WL");
        CHECK(bp_data(&d, bp_dict_get(&d, e, "imageData"), &desc, &dl) == 0 && dl > 8 && !memcmp(desc, "\x89PNG", 4) &&
                  bp_get_uint(&d, e, "widthPixels", &iw) == 0 && iw == 120 && bp_get_uint(&d, e, "heightPixels", &ih) == 0 && ih == 120,
              "oemIcons[0]: a PNG of 120 x 120 (%zu B)", dl);
    }
    c.oem_icon_label[0] = 0;
    /* the car's day/night (ctl "night", also without a session) overrides the config's night_mode in /info */
    {
        int nm = -1;
        uint64_t um = 9, mm = 9;
        c.night_mode = 0;
        c.alt.enable = 1;
        CHECK(info_car_night() == -1, "no car day/night yet after a start");
        info_set_car_night(1);
        n = info_build(&c, "x", pk, out, sizeof out);
        CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK, "night variant parses");
        r = bp_root(&d);
        arr = bp_dict_get(&d, r, "displays");
        CHECK(bp_bool(&d, bp_dict_get(&d, r, "nightMode"), &nm) == 0 && nm == 1 &&
                  bp_get_uint(&d, bp_array_at(&d, arr, 0), "uiAppearanceMode", &um) == 0 && um == 1 &&
                  bp_get_uint(&d, bp_array_at(&d, arr, 1), "mapAppearanceMode", &mm) == 0 && mm == 1,
              "car night 1: nightMode true, main UI and alt map dark (config says day)");
        info_set_car_night(0);
        c.night_mode = 1;
        n = info_build(&c, "x", pk, out, sizeof out);
        CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK, "day variant parses");
        r = bp_root(&d);
        CHECK(bp_bool(&d, bp_dict_get(&d, r, "nightMode"), &nm) == 0 && nm == 0 &&
                  bp_get_uint(&d, bp_array_at(&d, bp_dict_get(&d, r, "displays"), 0), "uiAppearanceMode", &um) == 0 && um == 0,
              "car night 0 wins over config night_mode yes");
        info_set_car_night(-1);
        n = info_build(&c, "x", pk, out, sizeof out);
        CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK && bp_bool(&d, bp_dict_get(&d, bp_root(&d), "nightMode"), &nm) == 0 && nm == 1,
              "unknown again: the config's night_mode");
        c.night_mode = 0;
    }
}

/* ---- in-process phone for the event channel ---- */
typedef struct {
    int fd;
    frame_dir rd, wr;
    uint8_t in[16384], plain[16384];
    size_t ilen, plen;
} fake_phone;

static void pump(ap_events *e, int ms)
{
    ap_pollset ps;
    uint64_t end = ap_now_ns() + (uint64_t)ms * 1000000u;
    while (ap_now_ns() < end) {
        int k, r;
        pollset_reset(&ps);
        events_add_poll(e, &ps);
        r = poll(ps.pfd, (nfds_t)ps.n, 5);
        for (k = 0; r > 0 && k < ps.n; k++)
            if (ps.pfd[k].revents)
                ps.fn[k](ps.obj[k], ps.pfd[k].fd, ps.pfd[k].revents, ap_now_ns());
    }
}

/* read one POST /command from our side; returns the parsed body document */
static int phone_read(fake_phone *p, bp_doc *d, unsigned long *cseq, uint8_t *body_copy)
{
    uint64_t end = ap_now_ns() + 500000000ull;
    while (ap_now_ns() < end) {
        rtsp_msg m;
        ssize_t n;
        size_t used, pl;
        while (frame_open(&p->rd, p->in, p->ilen, p->plain + p->plen, sizeof p->plain - p->plen, &used, &pl) == FRAME_OK) {
            memmove(p->in, p->in + used, p->ilen - used);
            p->ilen -= used;
            p->plen += pl;
        }
        if (rtsp_parse(p->plain, p->plen, 8192, &m) == RTSP_OK) {
            int ok = rtsp_method_is(&m, "POST") && rtsp_path_ends(&m, "/command") && rtsp_get_ulong(&m, "CSeq", cseq) == 0;
            size_t bl = m.blen;
            memcpy(body_copy, m.body, bl);
            memmove(p->plain, p->plain + m.total, p->plen - m.total);
            p->plen -= m.total;
            return ok && bp_open(d, body_copy, bl, NULL) == BP_OK ? 0 : -1;
        }
        n = recv(p->fd, p->in + p->ilen, sizeof p->in - p->ilen, MSG_DONTWAIT);
        if (n > 0)
            p->ilen += (size_t)n;
        else
            usleep(2000);
    }
    return -1;
}

static void phone_reply(fake_phone *p, unsigned long cseq, int status)
{
    uint8_t m[256], s[512];
    char cs[24];
    int n;
    long k;
    snprintf(cs, sizeof cs, "%lu", cseq);
    n = rtsp_write_response(m, sizeof m, "RTSP/1.0", 8, status, cs, strlen(cs), NULL, NULL, NULL, 0);
    k = frame_seal_stream(&p->wr, m, (size_t)n, s, sizeof s);
    send(p->fd, s, (size_t)k, 0);
}

static void events_tests(void)
{
    ap_events e;
    fake_phone ph;
    uint8_t shared[32], body[4096];
    pair_channel_keys k;
    struct sockaddr_in sa;
    bp_doc d;
    unsigned long cseq = 0;
    char s[64];
    uint64_t v;
    int b;
    for (b = 0; b < 32; b++)
        shared[b] = (uint8_t)(b * 7 + 1);
    events_init(&e);
    CHECK(events_force_keyframe(&e, NULL) == -1, "no channel: dropped");
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0 && e.port, "event listener");
    CHECK(events_force_keyframe(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01") == 0 && e.plen > 0, "queued before the phone connects");
    memset(&ph, 0, sizeof ph);
    ph.fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(e.port);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    CHECK(connect(ph.fd, (struct sockaddr *)&sa, sizeof sa) == 0, "phone connects to eventPort");
    pair_derive_events_keys(shared, 32, &k);
    frame_dir_init(&ph.rd, k.write_key); /* the phone reads what we write */
    frame_dir_init(&ph.wr, k.read_key);
    pump(&e, 50);
    CHECK(events_connected(&e) && e.plen == 0 && e.sent == 1, "queue sealed and sent on connect");
    CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 1, "phone decrypts POST /command, CSeq 1");
    CHECK(bp_get_str(&d, bp_root(&d), "type", s, sizeof s) > 0 && !strcmp(s, "forceKeyFrame") &&
              bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "uuid", s, sizeof s) > 0 &&
              !strcmp(s, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01"),
          "forceKeyFrame with the display uuid");
    phone_reply(&ph, cseq, 200);
    events_set_night_mode(&e, 1);
    pump(&e, 30);
    CHECK(e.replies == 1 && e.last_reply_cseq == 1 && e.bad_replies == 0, "200 reply matched");
    CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 2 && bp_get_str(&d, bp_root(&d), "type", s, sizeof s) > 0 &&
              !strcmp(s, "setNightMode") && bp_get_truthy(&d, bp_dict_get(&d, bp_root(&d), "params"), "nightMode"),
          "setNightMode true");
    phone_reply(&ph, cseq, 400);
    {
        ap_mode_req r = {EV_RES_SCREEN, EV_TAKE, 100, 100, 100, 100};
        uint8_t rep[12] = {0, 1, 0x20, 0x03, 0xe0, 0x01, 1, 0, 0, 0, 0, 0};
        events_change_modes(&e, &r, 1);
        events_request_ui(&e, "maps:");
        events_hid_report(&e, INFO_HID_TOUCH_UID, rep, sizeof rep);
    }
    pump(&e, 30);
    CHECK(e.bad_replies == 1 && e.last_status == 400, "non-200 reply counted");
    CHECK(e.watch_status == 400 && e.watch_what && !strcmp(e.watch_what, "setNightMode"), "the reply to setNightMode is known by name");
    CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 3 &&
              bp_get_uint(&d, bp_array_at(&d, bp_dict_get(&d, bp_dict_get(&d, bp_root(&d), "params"), "resources"), 0), "transferType", &v) == 0 &&
              v == EV_TAKE,
          "changeModes take");
    CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 4 && bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "url", s, sizeof s) > 0 &&
              !strcmp(s, "maps:"),
          "requestUI with url");
    {
        const uint8_t *rp;
        size_t rl;
        CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 5 && bp_get_str(&d, bp_root(&d), "uuid", s, sizeof s) > 0 &&
                  !strcmp(s, "2a2a2a2a") && bp_data(&d, bp_dict_get(&d, bp_root(&d), "hidReport"), &rp, &rl) == 0 && rl == 12,
              "hidSendReport stub: uuid and 12-byte report");
    }
    {   /* ui/mapAppearanceUpdate: params {uuid, appearanceMode, appearanceSetting}; their replies are known by name */
        bp_obj p;
        uint64_t m = 9, st = 9;
        events_ui_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b02", 1, INFO_APPEARANCE_SETTING);
        pump(&e, 30);
        CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 6 && bp_get_str(&d, bp_root(&d), "type", s, sizeof s) > 0 &&
                  !strcmp(s, "uiAppearanceUpdate") && (p = bp_dict_get(&d, bp_root(&d), "params")) != BP_NIL &&
                  bp_get_str(&d, p, "uuid", s, sizeof s) > 0 && !strcmp(s, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b02") &&
                  bp_get_uint(&d, p, "appearanceMode", &m) == 0 && m == 1 && bp_get_uint(&d, p, "appearanceSetting", &st) == 0 && st == 1,
              "uiAppearanceUpdate: uuid, appearanceMode 1, appearanceSetting 1");
        phone_reply(&ph, cseq, 200);
        pump(&e, 30);
        CHECK(e.watch_status == 200 && e.watch_what && !strcmp(e.watch_what, "uiAppearanceUpdate") && e.bad_replies == 1,
              "the 200 reply to uiAppearanceUpdate is known by name");
        events_map_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01", 0, INFO_APPEARANCE_SETTING);
        pump(&e, 30);
        CHECK(phone_read(&ph, &d, &cseq, body) == 0 && cseq == 7 && bp_get_str(&d, bp_root(&d), "type", s, sizeof s) > 0 &&
                  !strcmp(s, "mapAppearanceUpdate") && (p = bp_dict_get(&d, bp_root(&d), "params")) != BP_NIL &&
                  bp_get_uint(&d, p, "appearanceMode", &m) == 0 && m == 0,
              "mapAppearanceUpdate: appearanceMode 0");
        phone_reply(&ph, cseq, 404);
        pump(&e, 30);
        CHECK(e.watch_status == 404 && e.watch_what && !strcmp(e.watch_what, "mapAppearanceUpdate") && e.bad_replies == 2,
              "a non-200 reply to mapAppearanceUpdate is known by name and counted");
    }
    {   /* a request from the phone on the event channel gets 200 */
        uint8_t m[128], sl[256];
        int n = rtsp_write_request(m, sizeof m, "POST", "/command", "RTSP/1.0", 9, NULL, NULL, NULL, 0);
        long q = frame_seal_stream(&ph.wr, m, (size_t)n, sl, sizeof sl);
        send(ph.fd, sl, (size_t)q, 0);
        pump(&e, 30);
        CHECK(e.requests_in == 1, "phone request on the event channel answered");
    }
    {   /* a frame with a bad tag drops the channel */
        uint8_t junk[40];
        memset(junk, 0, sizeof junk);
        junk[0] = 10;
        send(ph.fd, junk, sizeof junk, 0);
        pump(&e, 30);
        CHECK(!events_connected(&e), "bad tag: channel dropped");
        CHECK(e.lost_ns != 0 && strstr(e.lost_why, "frame error") != NULL, "bad tag: the channel is marked lost (%s)", e.lost_why);
    }
    close(ph.fd);
    events_close(&e);
    CHECK(e.lost_ns == 0 && !e.lost_why[0], "events_close clears the lost mark");
}

static void session_tests(void)
{
    ap_conf c;
    ap_session s;
    ap_callbacks cb;
    uint8_t shared[32], body[2048], out[4096];
    bp_writer w;
    bpw_node nodes[64];
    char arena[256];
    uint32_t r, arr, st;
    long n, k;
    bp_doc d;
    uint64_t v;
    memset(shared, 3, sizeof shared);
    memset(&cb, 0, sizeof cb);
    ap_conf_defaults(&c);
    second_on(&c);
    ephemeral(&c);
    strcpy(c.listen_addr, "127.0.0.1");
    session_init(&s, &c, &cb, 0x7f000001u, shared);
    /* session SETUP */
    bpw_init(&w, nodes, 64, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_uint(&w, r, "timingPort", 9);
    bpw_put_bool(&w, r, "keepAliveLowPower", 1);
    bpw_put_str(&w, r, "deviceID", "AA:BB:CC:DD:EE:FF");
    n = bpw_serialize(&w, r, body, sizeof body);
    k = session_setup(&s, body, (size_t)n, out, sizeof out, ap_now_ns());
    CHECK(k > 0 && bp_open(&d, out, (size_t)k, NULL) == BP_OK, "session SETUP reply");
    r = bp_root(&d);
    CHECK(bp_get_uint(&d, r, "timingPort", &v) == 0 && v == s.tport && bp_get_uint(&d, r, "eventPort", &v) == 0 && v == s.ev.port &&
              bp_get_uint(&d, r, "keepAlivePort", &v) == 0 && v == s.kport && s.timing_on,
          "timing, event and keep-alive ports; timing client on");
    CHECK(bp_count(&d, bp_dict_get(&d, r, "enabledFeatures")) == 1 &&
              bp_str_eq(&d, bp_array_at(&d, bp_dict_get(&d, r, "enabledFeatures"), 0), "altScreen"),
          "enabledFeatures = [altScreen] with a second screen");
    CHECK(session_feedback(&s, out, sizeof out, 0) == 0, "feedback without audio: empty body");
    /* stream SETUP: 110 + 102 + an unknown 130 + 120 */
    bpw_init(&w, nodes, 64, arena, sizeof arena);
    r = bpw_dict(&w);
    arr = bpw_array(&w);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 110);
    bpw_put_uint(&w, st, "streamConnectionID", 18446744073709551000ull);
    bpw_add(&w, arr, st);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 102);
    bpw_put_uint(&w, st, "streamConnectionID", 77);
    bpw_put_uint(&w, st, "audioFormat", 0x800000);
    bpw_put_str(&w, st, "audioType", "media");
    bpw_add(&w, arr, st);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 130);
    bpw_put_str(&w, st, "clientTypeUUID", "00000000-0000-0000-0000-000000000000");
    bpw_add(&w, arr, st);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 120);
    bpw_add(&w, arr, st);
    bpw_put(&w, r, "streams", arr);
    n = bpw_serialize(&w, r, body, sizeof body);
    k = session_setup(&s, body, (size_t)n, out, sizeof out, ap_now_ns());
    CHECK(k > 0 && bp_open(&d, out, (size_t)k, NULL) == BP_OK && bp_count(&d, bp_dict_get(&d, bp_root(&d), "streams")) == 2,
          "two stream entries (130 other and 120 skipped)");
    {
        bp_obj a = bp_dict_get(&d, bp_root(&d), "streams");
        CHECK(bp_get_uint(&d, bp_array_at(&d, a, 1), "streamConnectionID", &v) == 0 && v == 77 &&
                  bp_get_uint(&d, bp_array_at(&d, a, 1), "controlPort", &v) == 0 && v > 0,
              "audio reply: streamConnectionID echoed, controlPort");
    }
    {
        pair_channel_keys kk;
        pair_derive_datastream_keys(shared, 32, 18446744073709551000ull, &kk);
        CHECK(!memcmp(s.st[0].read_key, kk.read_key, 32), "screen key from the unsigned 64-bit streamConnectionID");
    }
    k = session_feedback(&s, out, sizeof out, 0);
    CHECK(k > 0 && bp_open(&d, out, (size_t)k, NULL) == BP_OK, "feedback with audio: a plist");
    {
        bp_obj e = bp_array_at(&d, bp_dict_get(&d, bp_root(&d), "streams"), 0);
        double x = 0;
        CHECK(bp_get_uint(&d, e, "type", &v) == 0 && v == 102 && bp_real(&d, bp_dict_get(&d, e, "sr"), &x) == 0 && x == 48000.0,
              "feedback streams [{type 102, sr 48000.0}]");
    }
    /* the same streamConnectionID again is refused */
    k = session_setup(&s, body, (size_t)n, out, sizeof out, ap_now_ns());
    CHECK(k == -400, "reused streamConnectionID refused (400)");
    CHECK(session_setup(&s, (const uint8_t *)"junk", 4, out, sizeof out, 0) == -400, "non-plist SETUP: 400");
    /* TEARDOWN of 110 only, then the session */
    bpw_init(&w, nodes, 64, arena, sizeof arena);
    r = bpw_dict(&w);
    arr = bpw_array(&w);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 110);
    bpw_add(&w, arr, st);
    bpw_put(&w, r, "streams", arr);
    n = bpw_serialize(&w, r, body, sizeof body);
    CHECK(session_teardown(&s, body, (size_t)n) == 0 && !s.st[0].used && s.st[1].used && s.active, "TEARDOWN of the screen only");
    CHECK(session_teardown(&s, NULL, 0) == 1 && !s.active && !s.st[1].used && s.tfd < 0 && s.ev.lfd < 0, "TEARDOWN of the session");
    CHECK(!memcmp(s.shared, shared, 32), "the verified secret survives a session TEARDOWN");
    session_close(&s);
}

/* no second screen (the default): not offered in the session SETUP; a phone that sets up 111 all the same is answered, not refused */
static void session_without_second_tests(void)
{
    ap_conf c;
    ap_session s;
    ap_callbacks cb;
    uint8_t shared[32], body[1024], out[4096];
    bp_writer w;
    bpw_node nodes[32];
    char arena[256];
    uint32_t r, arr, st;
    long n, k;
    bp_doc d;
    memset(shared, 3, sizeof shared);
    memset(&cb, 0, sizeof cb);
    ap_conf_defaults(&c);
    ephemeral(&c);
    strcpy(c.listen_addr, "127.0.0.1");
    session_init(&s, &c, &cb, 0x7f000001u, shared);
    bpw_init(&w, nodes, 32, arena, sizeof arena);
    r = bpw_dict(&w);
    bpw_put_uint(&w, r, "timingPort", 9);
    n = bpw_serialize(&w, r, body, sizeof body);
    k = session_setup(&s, body, (size_t)n, out, sizeof out, ap_now_ns());
    CHECK(k > 0 && bp_open(&d, out, (size_t)k, NULL) == BP_OK && bp_count(&d, bp_dict_get(&d, bp_root(&d), "enabledFeatures")) == 0,
          "no second screen: enabledFeatures without altScreen");
    bpw_init(&w, nodes, 32, arena, sizeof arena);
    r = bpw_dict(&w);
    arr = bpw_array(&w);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", 111);
    bpw_put_uint(&w, st, "streamConnectionID", 5);
    bpw_add(&w, arr, st);
    bpw_put(&w, r, "streams", arr);
    n = bpw_serialize(&w, r, body, sizeof body);
    k = session_setup(&s, body, (size_t)n, out, sizeof out, ap_now_ns());
    CHECK(k > 0 && s.active, "no second screen: SETUP 111 answered, the session goes on");
    session_teardown(&s, NULL, 0);
    session_close(&s);
}

/* ---- stream 111: a new connection replaces the old one; a new SETUP hands the teardown a "replaced" stream ---- */
typedef struct {
    int connected, torn, torn_replaced;
    uint8_t key[32];
    int connected110, torn110;
    uint8_t key110[32];
} st_rec;
static void rec_connected(void *ctx, ap_session *ss, const ap_stream *st)
{
    st_rec *r = ctx;
    (void)ss;
    if (st->type == AP_ST_MAIN_SCREEN) {
        r->connected110++;
        memcpy(r->key110, st->read_key, 32);
    }
    if (st->type != AP_ST_ALT_SCREEN)
        return;
    r->connected++;
    memcpy(r->key, st->read_key, 32);
}
static void rec_teardown(void *ctx, ap_session *ss, const ap_stream *st)
{
    st_rec *r = ctx;
    (void)ss;
    if (st->type == AP_ST_MAIN_SCREEN)
        r->torn110++;
    if (st->type != AP_ST_ALT_SCREEN)
        return;
    r->torn++;
    if (st->replaced)
        r->torn_replaced++;
}
static void pump_session(ap_session *s, int ms)
{
    ap_pollset ps;
    uint64_t end = ap_now_ns() + (uint64_t)ms * 1000000u;
    while (ap_now_ns() < end) {
        int k, r;
        pollset_reset(&ps);
        session_add_poll(s, &ps);
        r = poll(ps.pfd, (nfds_t)ps.n, 5);
        for (k = 0; r > 0 && k < ps.n; k++)
            if (ps.pfd[k].revents)
                ps.fn[k](ps.obj[k], ps.pfd[k].fd, ps.pfd[k].revents, ap_now_ns());
    }
}
static int tcp_connect(uint16_t port)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(0x7f000001u);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
static int peer_closed(int fd)
{
    char b;
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, 200) == 1 && recv(fd, &b, 1, 0) == 0;
}
static long setup_one(ap_session *s, unsigned type, uint64_t id, uint8_t *out, size_t cap)
{
    uint8_t body[512];
    bp_writer w;
    bpw_node nodes[16];
    char arena[64];
    uint32_t r, arr, st;
    long n;
    bpw_init(&w, nodes, 16, arena, sizeof arena);
    r = bpw_dict(&w);
    arr = bpw_array(&w);
    st = bpw_dict(&w);
    bpw_put_uint(&w, st, "type", type);
    bpw_put_uint(&w, st, "streamConnectionID", id);
    bpw_add(&w, arr, st);
    bpw_put(&w, r, "streams", arr);
    n = bpw_serialize(&w, r, body, sizeof body);
    return session_setup(s, body, (size_t)n, out, cap, ap_now_ns());
}
static int stream_port(ap_session *s, unsigned type)
{
    int i;
    for (i = 0; i < AP_MAX_STREAMS; i++)
        if (s->st[i].used && s->st[i].type == type)
            return s->st[i].data_port;
    return 0;
}

static void pump_events(ap_events *e, int ms)
{
    ap_pollset ps;
    uint64_t end = ap_now_ns() + (uint64_t)ms * 1000000u;
    while (ap_now_ns() < end) {
        int k, r;
        pollset_reset(&ps);
        events_add_poll(e, &ps);
        r = poll(ps.pfd, (nfds_t)ps.n, 5);
        for (k = 0; r > 0 && k < ps.n; k++)
            if (ps.pfd[k].revents)
                ps.fn[k](ps.obj[k], ps.pfd[k].fd, ps.pfd[k].revents, ap_now_ns());
    }
}
static ap_stream *find_type(ap_session *s, unsigned type)
{
    int i;
    for (i = 0; i < AP_MAX_STREAMS; i++)
        if (s->st[i].used && s->st[i].type == type)
            return &s->st[i];
    return NULL;
}

/* Review B-W1: no (key, nonce) pair is used twice. A screen stream's key comes from its SETUP's streamConnectionID (never
   reused) and its nonce counts from 0 on a connection, so a SETUP takes exactly one connection; the event keys come from the
   pair-verify secret, so it takes exactly one event connection. Review A-W1: the phone closing 110 ends the stream as a TEARDOWN. */
static void reconnect_tests(void)
{
    ap_conf c;
    ap_session s;
    ap_callbacks cb;
    st_rec rc;
    pair_channel_keys k1, k2;
    uint8_t shared[32], out[4096];
    int a, b, x, port;
    memset(shared, 5, sizeof shared);
    memset(&cb, 0, sizeof cb);
    memset(&rc, 0, sizeof rc);
    cb.ctx = &rc;
    cb.stream_connected = rec_connected;
    cb.stream_teardown = rec_teardown;
    ap_conf_defaults(&c);
    ephemeral(&c);
    strcpy(c.listen_addr, "127.0.0.1");
    session_init(&s, &c, &cb, 0x7f000001u, shared);
    CHECK(setup_one(&s, AP_ST_ALT_SCREEN, 4001, out, sizeof out) > 0 && setup_one(&s, AP_ST_MAIN_SCREEN, 4002, out, sizeof out) > 0,
          "SETUP 111 and 110");
    pair_derive_datastream_keys(shared, 32, 4001, &k1);
    port = stream_port(&s, AP_ST_ALT_SCREEN);
    a = tcp_connect((uint16_t)port);
    pump_session(&s, 50);
    CHECK(a >= 0 && rc.connected == 1 && !memcmp(rc.key, k1.read_key, 32), "111: first connection, key of its SETUP");
    /* a second connection under the same SETUP (same key, nonce from 0 again): refused, the first one stays */
    b = tcp_connect((uint16_t)port);
    pump_session(&s, 50);
    CHECK((b < 0 || peer_closed(b)) && rc.connected == 1, "111: a second connection under the same key is refused (%d connects)",
          rc.connected);
    CHECK(find_type(&s, AP_ST_ALT_SCREEN) && find_type(&s, AP_ST_ALT_SCREEN)->dfd >= 0 && rc.torn == 0,
          "111: the first connection is kept");
    if (b >= 0)
        close(b);
    /* 110: one connection; the phone closing it ends the stream as a TEARDOWN would (decoder, layer, priority released) */
    {
        pair_channel_keys k110;
        pair_derive_datastream_keys(shared, 32, 4002, &k110);
        port = stream_port(&s, AP_ST_MAIN_SCREEN);
        x = tcp_connect((uint16_t)port);
        pump_session(&s, 30);
        CHECK(x >= 0 && rc.connected110 == 1 && !memcmp(rc.key110, k110.read_key, 32), "110: first connection, key of its SETUP");
        b = tcp_connect((uint16_t)port);
        pump_session(&s, 30);
        CHECK((b < 0 || peer_closed(b)) && rc.connected110 == 1, "110: a second connection is refused");
        if (b >= 0)
            close(b);
        close(x);
        pump_session(&s, 50);
        CHECK(rc.torn110 == 1 && !find_type(&s, AP_ST_MAIN_SCREEN), "110 closed by the phone without TEARDOWN: stream ended (torn %d)",
              rc.torn110);
        b = tcp_connect((uint16_t)port);
        pump_session(&s, 30);
        CHECK((b < 0 || peer_closed(b)) && rc.connected110 == 1, "110: no connection accepted after its end without a new SETUP");
        if (b >= 0)
            close(b);
    }
    /* the same streamConnectionID again would give the same key: refused */
    CHECK(setup_one(&s, AP_ST_ALT_SCREEN, 4001, out, sizeof out) == -400, "SETUP 111 with a used streamConnectionID: 400");
    /* a new SETUP of 111: the old stream is torn down as "replaced", the next connection gets the new SETUP's key */
    CHECK(setup_one(&s, AP_ST_ALT_SCREEN, 4003, out, sizeof out) > 0, "SETUP 111 again (new streamConnectionID)");
    CHECK(rc.torn == 1 && rc.torn_replaced == 1, "teardown callback sees the stream as replaced by the new SETUP");
    CHECK(peer_closed(a), "the connection of the replaced stream is closed");
    pair_derive_datastream_keys(shared, 32, 4003, &k2);
    port = stream_port(&s, AP_ST_ALT_SCREEN);
    close(a);
    a = tcp_connect((uint16_t)port);
    pump_session(&s, 50);
    CHECK(rc.connected == 2 && !memcmp(rc.key, k2.read_key, 32) && memcmp(k1.read_key, k2.read_key, 32),
          "connection after the new SETUP: a new key, not the old one");
    session_close(&s);
    CHECK(rc.torn == 2 && rc.torn_replaced == 1, "session close: a plain teardown");
    close(a);
    /* the event channel: one keyed connection per pair-verify secret, also across a new session SETUP (events_open again) */
    {
        ap_events ev;
        int e1, e2, e3;
        events_init(&ev);
        CHECK(events_open(&ev, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "events listener open");
        e1 = tcp_connect(ev.port);
        pump_events(&ev, 30);
        CHECK(e1 >= 0 && ev.connects == 1 && events_connected(&ev), "events: first connection keyed");
        close(e1);
        pump_events(&ev, 50);
        e2 = tcp_connect(ev.port);
        pump_events(&ev, 50);
        CHECK((e2 < 0 || peer_closed(e2)) && ev.connects == 1, "events: a reconnect with the same secret is refused");
        CHECK(events_open(&ev, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "events listener opened again (new session SETUP)");
        e3 = tcp_connect(ev.port);
        pump_events(&ev, 50);
        CHECK((e3 < 0 || peer_closed(e3)) && ev.connects == 1, "events: refused after a new session SETUP too (same secret)");
        if (e2 >= 0)
            close(e2);
        if (e3 >= 0)
            close(e3);
        events_close(&ev);
    }
}

/* ---- accept() failing with EMFILE: listeners paused for 1 s, one log line per burst ---- */
static void emfile_tests(void)
{
    uint16_t port = 0;
    int lfd = net_tcp_listen("127.0.0.1", 0, 4, &port), cfd, a, n1, n2, ms;
    char lp[300], line[400];
    FILE *f;
    ap_events ev;
    ap_pollset ps;
    cfd = tcp_connect(port);
    net_test_accept_emfile = 2;
    errno = 0;
    a = net_accept(lfd, NULL, NULL);
    ms = net_accept_pause_ms();
    CHECK(a < 0 && errno == EMFILE && ms > 900 && ms <= 1001, "EMFILE: no descriptor, paused for 1 s (%d ms)", ms);
    /* while paused the listeners stay out of the poll sets */
    memset(&ev, 0, sizeof ev);
    ev.lfd = lfd;
    ev.fd = -1;
    pollset_reset(&ps);
    events_add_poll(&ev, &ps);
    CHECK(ps.n == 0, "events listener not polled while paused");
    a = net_accept(lfd, NULL, NULL);
    CHECK(a < 0 && errno == EMFILE, "second failure");
    path(lp, "units.log");
    n1 = 0;
    if ((f = fopen(lp, "r")) != NULL) {
        while (fgets(line, sizeof line, f))
            if (strstr(line, "accept: out of file descriptors (EMFILE)"))
                n1++;
        fclose(f);
    }
    CHECK(n1 == 1, "one log line for the burst (%d)", n1);
    a = net_accept(lfd, NULL, NULL);
    CHECK(a >= 0, "accepted once descriptors are back");
    {   /* the same line within a second is summarised by the log (review A-S8): the new burst comes later */
        struct timespec ts = {1, 100000000L};
        nanosleep(&ts, NULL);
    }
    net_test_accept_emfile = 1;
    CHECK(net_accept(lfd, NULL, NULL) < 0, "a new burst");
    n2 = 0;
    if ((f = fopen(lp, "r")) != NULL) {
        while (fgets(line, sizeof line, f))
            if (strstr(line, "accept: out of file descriptors (EMFILE)"))
                n2++;
        fclose(f);
    }
    CHECK(n2 == 2, "a new burst logs again (%d)", n2);
    if (a >= 0)
        close(a);
    close(cfd);
    close(lfd);
}

static int fake_nolink(const char *a, const char *b)
{
    (void)a;
    (void)b;
    errno = ENOTSUP;
    return -1;
}

static const char OTHER_PI[] = "11111111-2222-4333-8444-555555555555";
static int racing_link(const char *a, const char *b)
{
    put_file("race/pi", "11111111-2222-4333-8444-555555555555\n"); /* wlcp-bonjour was a moment faster */
    return link(a, b);
}

/* pi appears between the look for it and its creation: that one is taken, never replaced (both daemons must announce one pi) */
static void pi_race_tests(void)
{
    ap_ident a;
    char d[300], pi[300], pk[300], sk[300], peers[300], tmp[330], err[200];
    struct stat st;
    path(d, "race");
    mkdir(d, 0700);
    path(pi, "race/pi");
    path(pk, "race/pk.hex");
    path(sk, "race/ltsk");
    path(peers, "race/peers");
    snprintf(tmp, sizeof tmp, "%s.tmp%ld", pi, (long)getpid());
    ap_ident_link = racing_link;
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0 && !strcmp(a.pi, OTHER_PI), "pi made by another meanwhile: taken (%s)", err);
    CHECK(stat(tmp, &st) != 0, "pi made by another meanwhile: no temporary file left");
    ap_ident_link = link;
}

/* a file system without hard links (the unit's /mnt/persist, seen in the car): pi is created by rename, the identity loads */
static void nolink_tests(void)
{
    ap_ident a, b;
    char d[300], pi[300], pk[300], sk[300], peers[300], err[200];
    path(d, "nolink");
    mkdir(d, 0700);
    path(pi, "nolink/pi");
    path(pk, "nolink/pk.hex");
    path(sk, "nolink/ltsk");
    path(peers, "nolink/peers");
    ap_ident_link = fake_nolink;
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0 && strlen(a.pi) == 36, "no hard links: identity created (%s)", err);
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && !strcmp(a.pi, b.pi), "no hard links: the same pi read back");
    ap_ident_link = link;
}

static int t_call;
static int t_in_call(void *ctx, const ap_session *ss) { return ss && *(int *)ctx; }

/* the control connection's idle check counts everything from the phone, not only control bytes (with the screen taken by the car the
   phone may send only keep-alive beacons); and the audio receive buffer helper */
static void idle_tests(void)
{
    ap_conf c;
    ap_ident id;
    ap_callbacks cb;
    ap_env env;
    ctrl_conn cc;
    char pi[300], pk[300], sk[300], peers[300], err[200];
    const uint64_t S = 1000000000ull, t0 = 1000 * S;
    int fd, got;
    uint16_t port;
    ap_conf_defaults(&c);
    memset(&cb, 0, sizeof cb);
    memset(&env, 0, sizeof env);
    path(pi, "idle-pairing");
    mkdir(pi, 0700);
    path(pi, "idle-pairing/pi");
    path(pk, "idle-pairing/pk.hex");
    path(sk, "idle-pairing/ltsk");
    path(peers, "idle-pairing/peers");
    CHECK(ap_ident_load(&id, pi, pk, sk, peers, err, sizeof err) == 0, "idle: identity (%s)", err);
    env.conf = &c;
    env.ident = &id;
    env.hooks = ap_ident_hooks(&id);
    env.cb = &cb;
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0 && cc.pcap < 200000, "idle: before pair-verify only a 64 KB body buffer");
    cc.verified = 1;
    cc.sess.last_activity_ns = t0 + 25 * S; /* a keep-alive beacon */
    ctrl_conn_tick(&cc, t0 + 50 * S);
    CHECK(!cc.dead, "idle: a beacon 25 s after the last control byte keeps the session at 50 s");
    cc.sess.last_activity_ns = t0 + 51 * S; /* the audio thread's stamp, newer than this round's clock */
    ctrl_conn_tick(&cc, t0 + 50 * S);
    CHECK(!cc.dead, "idle: bytes that came after this round's clock are no silence");
    cc.sess.ev.last_rx_ns = t0 + 60 * S; /* event channel */
    ctrl_conn_tick(&cc, t0 + 85 * S);
    CHECK(!cc.dead, "idle: event-channel bytes count too");
    ctrl_conn_tick(&cc, t0 + 91 * S);
    CHECK(cc.dead, "idle: nothing at all for 31 s closes it");
    CHECK(cc.lost == cc.sess.recorded, "idle: a recorded session that fell silent is a lost one");
    ctrl_conn_close(&cc, "test");
    /* visit 6 live drive (2026-12-04): the phone closed the event channel -> gone after gone_after_events_s (3) of silence and one
       unanswered timing request since the close, not after gone_silence_s (15) and gone_timing_miss */
    CHECK(c.gone_after_events_s == 3, "gone_after_events_s default 3");
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0, "gone: open");
    cc.verified = 1;
    cc.sess.recorded = 1;
    cc.sess.last_activity_ns = t0 + 50 * S;
    cc.sess.tc.sent = 20;
    cc.sess.tc.sent_at_rx = 20;
    ctrl_conn_tick(&cc, t0 + 52 * S);
    cc.sess.ev.closed_by_phone_ns = t0 + 53 * S;      /* the phone closed it (events.c) */
    cc.sess.ev.last_rx_ns = t0 + 53 * S;
    ctrl_conn_tick(&cc, t0 + 54 * S);                 /* seen: 1 s of silence */
    CHECK(!cc.dead, "gone: 1 s after the close, still waiting");
    ctrl_conn_tick(&cc, t0 + 57 * S);
    CHECK(!cc.dead, "gone: 4 s of silence but no timing request unanswered since the close");
    cc.sess.tc.sent = 21;                             /* one request after the close, no answer */
    ctrl_conn_tick(&cc, t0 + 57 * S + 500000000ull);
    CHECK(cc.dead, "gone: closed by the phone, 4.5 s of silence, 1 request unanswered -> gone (without the 15 s / 3 requests)");
    CHECK(!cc.lost, "gone: the phone closed it itself: not a lost session");
    ctrl_conn_close(&cc, "test");
    /* the phone answers after the close: not gone; the rule off: not gone either; a close by us never sets the field */
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0, "gone: open 2");
    cc.verified = 1;
    cc.sess.recorded = 1;
    cc.sess.last_activity_ns = t0 + 50 * S;
    cc.sess.tc.sent = 20;
    cc.sess.tc.sent_at_rx = 20;
    cc.sess.ev.closed_by_phone_ns = t0 + 51 * S;
    cc.sess.ev.last_rx_ns = t0 + 51 * S;
    ctrl_conn_tick(&cc, t0 + 52 * S);
    cc.sess.tc.sent = 22;
    cc.sess.tc.sent_at_rx = 22;                       /* answered: nothing unanswered since the close */
    cc.sess.last_activity_ns = t0 + 56 * S;
    ctrl_conn_tick(&cc, t0 + 60 * S);
    CHECK(!cc.dead, "gone: the phone still answers timing after the event channel closed: alive");
    c.gone_after_events_s = 0;
    cc.sess.tc.sent = 23;
    ctrl_conn_tick(&cc, t0 + 62 * S);
    CHECK(!cc.dead, "gone: gone_after_events_s = 0 switches the rule off");
    ctrl_conn_close(&cc, "test");
    CHECK(ap_conf_set(&c, "gone_after_events_s", "60", err, sizeof err) == 0 && ap_conf_set(&c, "gone_after_events_s", "61", err, sizeof err) != 0,
          "gone_after_events_s range 0..60");
    /* the event channel lost for good (issue #11 tester 2026-12-16): a recorded session ends after events_lost_end_s (3) even when
       the phone still sends picture, sound and timing; not before, not unrecorded, not with the rule off */
    CHECK(c.events_lost_end_s == 3 && c.events_stall_s == 10, "events_lost_end_s default 3, events_stall_s default 10");
    c.gone_after_events_s = 3;
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0, "lost: open");
    cc.verified = 1;
    cc.sess.recorded = 1;
    cc.sess.ev.lost_ns = t0 + 10 * S;
    snprintf(cc.sess.ev.lost_why, sizeof cc.sess.ev.lost_why, "frame error -3");
    cc.sess.last_activity_ns = t0 + 12 * S;
    cc.sess.tc.sent = cc.sess.tc.sent_at_rx = 5;
    CHECK(ctrl_conn_timeout_ms(&cc, t0 + 11 * S) >= 0 && ctrl_conn_timeout_ms(&cc, t0 + 11 * S) <= 250, "lost: the loop ticks at least every 250 ms");
    ctrl_conn_tick(&cc, t0 + 12 * S);
    CHECK(!cc.dead, "lost: 2 s after the loss, the session still runs");
    cc.sess.recorded = 0;
    ctrl_conn_tick(&cc, t0 + 13 * S + 100);
    CHECK(!cc.dead, "lost: an unrecorded session is left to the other rules");
    cc.sess.recorded = 1;
    c.events_lost_end_s = 0;
    ctrl_conn_tick(&cc, t0 + 13 * S + 200);
    CHECK(!cc.dead, "lost: events_lost_end_s = 0 switches the rule off");
    c.events_lost_end_s = 3;
    ctrl_conn_tick(&cc, t0 + 13 * S + 300);
    CHECK(cc.dead, "lost: 3 s after the loss, with the phone still sending: the session ends");
    ctrl_conn_close(&cc, "test");
    CHECK(ap_conf_set(&c, "events_lost_end_s", "60", err, sizeof err) == 0 && ap_conf_set(&c, "events_lost_end_s", "61", err, sizeof err) != 0 &&
              ap_conf_set(&c, "events_stall_s", "120", err, sizeof err) == 0 && ap_conf_set(&c, "events_stall_s", "121", err, sizeof err) != 0,
          "events_lost_end_s 0..60, events_stall_s 0..120");
    c.events_lost_end_s = 3;
    c.events_stall_s = 10;
    CHECK(c.events_silent_s == 15 && ap_conf_set(&c, "events_silent_s", "121", err, sizeof err) != 0, "events_silent_s default 15, 0..120");
    {   /* the tick: only a recorded session, and the call state comes from the hook */
        ap_env e2 = env;
        e2.in_call = t_in_call;
        e2.cmd_ctx = &t_call;
        CHECK(ctrl_conn_open(&cc, &e2, -1, 0x7f000001u, t0) == 0, "silent: open");
        cc.verified = 1;
        cc.sess.ev.fd = 1000000;                      /* "connected": never read or written here */
        cc.sess.ev.ack_due = 3;
        cc.sess.ev.ack_wait_ns = t0;
        cc.sess.last_activity_ns = t0 + 19 * S;
        ctrl_conn_tick(&cc, t0 + 20 * S);
        CHECK(!cc.sess.ev.ack_logged, "silent: an unrecorded session is left alone");
        CHECK(cc.sess.ev.ack_wait_ns == t0 + 20 * S, "silent: the wait counts from RECORD at the earliest");
        cc.sess.ev.ack_wait_ns = t0;
        cc.sess.recorded = 1;
        CHECK(ctrl_conn_timeout_ms(&cc, t0 + S) >= 0 && ctrl_conn_timeout_ms(&cc, t0 + S) <= 1000, "silent: the loop ticks at least every second");
        t_call = 1;
        ctrl_conn_tick(&cc, t0 + 20 * S);
        CHECK(cc.sess.ev.ack_logged && !cc.sess.ev.lost_ns && !cc.dead, "silent: in a call: only logged");
        cc.sess.ev.olen = 100;                        /* and it stopped reading as well */
        cc.sess.ev.out_wait_ns = t0;
        ctrl_conn_tick(&cc, t0 + 20 * S);
        CHECK(!cc.sess.ev.lost_ns && !cc.dead, "silent: in a call: the stall rule waits too");
        cc.sess.ev.olen = 0;
        cc.sess.ev.out_wait_ns = 0;
        t_call = 0;
        cc.sess.last_activity_ns = t0 + 35 * S;
        ctrl_conn_tick(&cc, t0 + 35 * S);
        CHECK(cc.sess.ev.lost_ns && !cc.dead, "silent: 15 s after the call: the channel is lost");
        cc.sess.last_activity_ns = t0 + 38 * S;
        ctrl_conn_tick(&cc, t0 + 38 * S);
        CHECK(cc.dead && cc.lost, "silent: the session ends 3 s later, as a lost one (the phone may be paged)");
        ctrl_conn_close(&cc, "test");
    }
    /* car 2026-12-17: the phone gave up a first session between SETUP and RECORD and nothing reached us; before RECORD a session ends
       after setup_gone_s (4) of silence with setup_gone_miss timing requests unanswered in a row, once the phone answered one;
       review 2026-12-17: off by default (setup_gone_miss 0), the dnsmasq fix of wlcp-guard removes the main trigger */
    CHECK(c.setup_gone_s == 4 && c.setup_gone_miss == 0, "setup_gone_s default 4, setup_gone_miss default 0 (rule off)");
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0, "setup gone: open");
    cc.verified = 1;
    cc.sess.active = 1;
    cc.sess.timing_on = 1;
    cc.last_rx_ns = t0 + 10 * S;          /* the /info request */
    cc.sess.last_activity_ns = t0 + 11 * S; /* the last timing answer */
    cc.sess.tc.sent = 10;
    cc.sess.tc.sent_at_rx = 8;
    cc.sess.tc.received = 3;
    ctrl_conn_tick(&cc, t0 + 17 * S);
    CHECK(!cc.dead, "setup gone: default (off): 6 s of silence and 2 timing requests unanswered before RECORD: no end");
    c.setup_gone_miss = 2;
    cc.sess.tc.received = 0;
    cc.sess.tc.sent_at_rx = 0;
    ctrl_conn_tick(&cc, t0 + 17 * S);
    CHECK(!cc.dead, "setup gone: on, but the phone never answered a timing request in this session: not armed, no end");
    cc.sess.tc.received = 3;
    cc.sess.tc.sent = 9;
    cc.sess.tc.sent_at_rx = 8;
    ctrl_conn_tick(&cc, t0 + 16 * S);
    CHECK(!cc.dead, "setup gone: 5 s of silence but only 1 timing request unanswered: still waiting");
    cc.sess.tc.sent = 10;
    ctrl_conn_tick(&cc, t0 + 14 * S + 900000000ull);
    CHECK(!cc.dead, "setup gone: 2 unanswered but only 3.9 s of silence: still waiting");
    c.setup_gone_miss = 0;
    ctrl_conn_tick(&cc, t0 + 16 * S);
    CHECK(!cc.dead, "setup gone: setup_gone_miss = 0 switches the rule off");
    c.setup_gone_miss = 2;
    cc.sess.recorded = 1;
    ctrl_conn_tick(&cc, t0 + 16 * S);
    CHECK(!cc.dead, "setup gone: a recorded session is left to gone_silence_s / gone_timing_miss");
    cc.sess.recorded = 0;
    cc.sess.active = 0;
    ctrl_conn_tick(&cc, t0 + 16 * S);
    CHECK(!cc.dead, "setup gone: no SETUP session yet: not this rule");
    cc.sess.active = 1;
    cc.sess.ev.last_rx_ns = t0 + 13 * S;  /* the event channel still brings bytes: the phone is there */
    ctrl_conn_tick(&cc, t0 + 16 * S);
    CHECK(!cc.dead, "setup gone: event-channel bytes 3 s ago count as the phone");
    ctrl_conn_tick(&cc, t0 + 17 * S + 100);
    CHECK(cc.dead, "setup gone: nothing for 4 s and 2 timing requests unanswered before RECORD: the session ends");
    ctrl_conn_close(&cc, "test");
    /* the phone closed the event channel of a session that is set up but not recorded: the event-channel rule applies there too */
    CHECK(ctrl_conn_open(&cc, &env, -1, 0x7f000001u, t0) == 0, "setup gone: open 2");
    cc.verified = 1;
    cc.sess.active = 1;
    cc.sess.timing_on = 1;
    cc.sess.last_activity_ns = t0 + 20 * S;
    cc.sess.tc.sent = cc.sess.tc.sent_at_rx = 9;
    ctrl_conn_tick(&cc, t0 + 21 * S);
    cc.sess.ev.closed_by_phone_ns = t0 + 21 * S;
    cc.sess.ev.last_rx_ns = t0 + 21 * S;
    ctrl_conn_tick(&cc, t0 + 22 * S);
    CHECK(!cc.dead, "setup gone: 1 s after the phone closed the event channel: still waiting");
    cc.sess.tc.sent = 10;                 /* one request after the close, no answer */
    ctrl_conn_tick(&cc, t0 + 24 * S + 100);
    CHECK(cc.dead, "setup gone: event channel closed by the phone before RECORD, 3 s of silence, 1 request unanswered: ended");
    ctrl_conn_close(&cc, "test");
    CHECK(ap_conf_set(&c, "setup_gone_s", "60", err, sizeof err) == 0 && ap_conf_set(&c, "setup_gone_s", "1", err, sizeof err) != 0 &&
              ap_conf_set(&c, "setup_gone_miss", "20", err, sizeof err) == 0 && ap_conf_set(&c, "setup_gone_miss", "21", err, sizeof err) != 0,
          "setup_gone_s 2..60, setup_gone_miss 0..20");
    c.setup_gone_s = 4;
    c.setup_gone_miss = 0;
    fd = net_udp_bind("127.0.0.1", 0, &port);
    got = fd >= 0 ? net_set_rcvbuf(fd, 65536) : -1;
    CHECK(got >= 65536, "net_set_rcvbuf: 64 KB granted on the host (got %d)", got);
    if (fd >= 0)
        close(fd);
}

/* ---- in-session iAP2 link: the packet splitter ---- */
static size_t mkpkt(uint8_t *out, uint8_t ctrl, const uint8_t *payload, size_t plen)
{
    size_t total = 9 + (plen ? plen + 1 : 0), i;
    unsigned s = 0;
    out[0] = 0xFF;
    out[1] = 0x5A;
    out[2] = (uint8_t)(total >> 8);
    out[3] = (uint8_t)total;
    out[4] = ctrl;
    out[5] = 0x2B;
    out[6] = 0;
    out[7] = 0;
    for (i = 0; i < 8; i++)
        s += out[i];
    out[8] = (uint8_t)(0x100 - (s & 0xFF));
    if (plen) {
        s = 0;
        memcpy(out + 9, payload, plen);
        for (i = 0; i < plen; i++)
            s += payload[i];
        out[9 + plen] = (uint8_t)(0x100 - (s & 0xFF));
    }
    return total;
}

static iaps_split g_sp;

static void split_tests(void)
{
    static const uint8_t det[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};
    static uint8_t big[65535 + 16], pay[65535];
    uint8_t syn[64], ack[16], in[200];
    size_t ns, na, n, i, got;
    iaps_split *s = &g_sp;
    const uint8_t lsp[] = {0x01, 0x04, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x02};
    ns = mkpkt(syn, 0x80, lsp, sizeof lsp);
    na = mkpkt(ack, 0x40, NULL, 0);

    /* DETECT alone, then a SYN */
    iaps_split_init(s, IAPS_MAX_PKT);
    CHECK(iaps_split_next(s) == 0, "split: empty buffer, nothing");
    iaps_split_push(s, det, 6);
    CHECK(iaps_split_next(s) == 6 && !memcmp(s->buf, det, 6), "split: DETECT is one 6-byte packet");
    iaps_split_pop(s, 6);
    iaps_split_push(s, syn, ns);
    n = iaps_split_next(s);
    CHECK(n == ns && n == 23 && !memcmp(s->buf, syn, ns), "split: SYN with LSP is one packet (%lu)", (unsigned long)n);
    iaps_split_pop(s, n);
    CHECK(s->len == 0 && s->resyncs == 0 && s->garbage == 0, "split: nothing left, no resync");

    /* several packets in one chunk: DETECT + SYN + ACK */
    memcpy(in, det, 6);
    memcpy(in + 6, syn, ns);
    memcpy(in + 6 + ns, ack, na);
    iaps_split_push(s, in, 6 + ns + na);
    got = 0;
    {
        size_t lens[3] = {0, 0, 0};
        for (i = 0; i < 3 && (n = iaps_split_next(s)) != 0; i++) {
            lens[i] = n;
            iaps_split_pop(s, n);
            got++;
        }
        CHECK(got == 3 && lens[0] == 6 && lens[1] == ns && lens[2] == 9 && iaps_split_next(s) == 0,
              "split: DETECT + SYN + ACK in one read: 6, %lu, 9", (unsigned long)ns);
    }

    /* byte by byte: a packet only once complete */
    iaps_split_init(s, IAPS_MAX_PKT);
    got = 0;
    memcpy(in, syn, ns);
    memcpy(in + ns, det, 6);
    for (i = 0; i < ns + 6; i++) {
        iaps_split_push(s, in + i, 1);
        n = iaps_split_next(s);
        if (n) {
            CHECK((got == 0 && i == ns - 1 && n == ns) || (got == 1 && i == ns + 5 && n == 6), "split: partial feed, packet at byte %lu",
                  (unsigned long)i);
            iaps_split_pop(s, n);
            got++;
        }
    }
    CHECK(got == 2 && s->resyncs == 0, "split: byte-wise SYN then DETECT: two packets, no resync");

    /* garbage before, between and a broken header: dropped up to the next packet that parses */
    iaps_split_init(s, IAPS_MAX_PKT);
    {
        uint8_t g[64];
        size_t k = 0, gl;
        g[k++] = 0x00; g[k++] = 0x12; g[k++] = 0xFF; g[k++] = 0x00;                       /* noise with an FF */
        g[k++] = 0xFF; g[k++] = 0x55; g[k++] = 0x02; g[k++] = 0x01;                       /* bad DETECT */
        memcpy(g + k, syn, 9); g[k + 8] ^= 1; k += 9;                                       /* header checksum wrong */
        gl = k;
        memcpy(g + k, det, 6); k += 6;
        g[k++] = 0x42;                                                                      /* garbage between */
        memcpy(g + k, ack, na); k += na;
        iaps_split_push(s, g, k);
        n = iaps_split_next(s);
        CHECK(n == 6 && !memcmp(s->buf, det, 6) && s->garbage == gl && s->resyncs == 1,
              "split: garbage dropped up to the DETECT (%lu bytes, one resync; got %lu, %lu)", (unsigned long)gl,
              (unsigned long)s->garbage, s->resyncs);
        iaps_split_pop(s, n);
        n = iaps_split_next(s);
        CHECK(n == 9 && !memcmp(s->buf, ack, 9) && s->garbage == gl + 1 && s->resyncs == 2, "split: one byte between: second resync, ACK");
        iaps_split_pop(s, n);
    }
    /* length 10 (a payload checksum without payload) and below 9 are not packets */
    {
        uint8_t b[16];
        mkpkt(b, 0x40, NULL, 0);
        b[3] = 8;
        b[8] = (uint8_t)(b[8] + 1);
        iaps_split_init(s, IAPS_MAX_PKT);
        iaps_split_push(s, b, 9);
        iaps_split_push(s, det, 6);
        n = iaps_split_next(s);
        CHECK(n == 6 && s->garbage == 9, "split: length 8 header is garbage");
        mkpkt(b, 0x40, NULL, 0);
        b[3] = 10;
        b[8] = (uint8_t)(b[8] - 1);
        iaps_split_init(s, IAPS_MAX_PKT);
        iaps_split_push(s, b, 10);
        iaps_split_push(s, det, 6);
        n = iaps_split_next(s);
        CHECK(n == 6 && s->garbage == 10, "split: length 10 header is garbage");
    }
    /* a partial DETECT prefix waits; FF alone waits */
    iaps_split_init(s, IAPS_MAX_PKT);
    iaps_split_push(s, det, 1);
    CHECK(iaps_split_next(s) == 0 && s->len == 1, "split: a lone FF waits");
    iaps_split_push(s, det + 1, 3);
    CHECK(iaps_split_next(s) == 0 && s->len == 4 && s->garbage == 0, "split: a DETECT prefix waits");
    iaps_split_push(s, det + 4, 2);
    CHECK(iaps_split_next(s) == 6, "split: DETECT completed");

    /* the largest packet (65 535 bytes total) passes whole, fed in pieces */
    for (i = 0; i < sizeof pay; i++)
        pay[i] = (uint8_t)(i * 7);
    n = mkpkt(big, 0x40, pay, 65535 - 10);
    iaps_split_init(s, IAPS_MAX_PKT);
    for (i = 0; i < n; i += 4000) {
        size_t k = n - i < 4000 ? n - i : 4000;
        CHECK(iaps_split_push(s, big + i, k) == k, "split: room for the largest packet");
        if (i + k < n)
            CHECK(iaps_split_next(s) == 0, "split: largest packet incomplete at %lu", (unsigned long)(i + k));
    }
    got = iaps_split_next(s);
    CHECK(n == 65535 && got == 65535 && !memcmp(s->buf, big, n), "split: 65 535-byte packet whole");
    iaps_split_pop(s, got);
    /* oversized for a smaller limit: the header counts as garbage, the next packet still parses */
    iaps_split_init(s, 1024);
    n = mkpkt(big, 0x40, pay, 2000);
    iaps_split_push(s, big, n);
    iaps_split_push(s, ack, na);
    got = iaps_split_next(s);
    CHECK(got == 9 && !memcmp(s->buf, ack, 9) && s->resyncs == 1 && s->garbage == n, "split: packet above the limit dropped as garbage");
    /* the buffer bounds what is accepted */
    iaps_split_init(s, IAPS_MAX_PKT);
    CHECK(iaps_split_room(s) == IAPS_RX_CAP, "split: room = capacity");
    for (i = 0; i < 2; i++)
        iaps_split_push(s, big, sizeof big);
    CHECK(iaps_split_push(s, big, sizeof big) < sizeof big && iaps_split_room(s) == 0, "split: push stops at the capacity");
}

/* ---- in-session iAP2 link: iAPSendMessage on the event channel ---- */
static struct {
    int fd;
    frame_dir rd, wr;
    uint8_t in[262144], plain[262144];
    size_t ilen, plen;
} g_bph;
static uint8_t g_bbody[70000];
static uint8_t g_bpkt[EV_IAP_MAX + 16], g_bpay[EV_IAP_MAX];

/* pump the channel and read one POST /command (body up to 70000 bytes); 0 = got one within ms */
static int big_read(ap_events *e, bp_doc *d, unsigned long *cseq, int ms)
{
    uint64_t end = ap_now_ns() + (uint64_t)ms * 1000000u;
    while (ap_now_ns() < end) {
        rtsp_msg m;
        ssize_t n;
        size_t used, pl;
        while (frame_open(&g_bph.rd, g_bph.in, g_bph.ilen, g_bph.plain + g_bph.plen, sizeof g_bph.plain - g_bph.plen, &used, &pl) ==
               FRAME_OK) {
            memmove(g_bph.in, g_bph.in + used, g_bph.ilen - used);
            g_bph.ilen -= used;
            g_bph.plen += pl;
        }
        if (rtsp_parse(g_bph.plain, g_bph.plen, sizeof g_bbody, &m) == RTSP_OK) {
            int ok = rtsp_method_is(&m, "POST") && rtsp_path_ends(&m, "/command") && rtsp_get_ulong(&m, "CSeq", cseq) == 0;
            size_t bl = m.blen;
            memcpy(g_bbody, m.body, bl);
            memmove(g_bph.plain, g_bph.plain + m.total, g_bph.plen - m.total);
            g_bph.plen -= m.total;
            return ok && bp_open(d, g_bbody, bl, NULL) == BP_OK ? 0 : -1;
        }
        n = recv(g_bph.fd, g_bph.in + g_bph.ilen, sizeof g_bph.in - g_bph.ilen, MSG_DONTWAIT);
        if (n > 0)
            g_bph.ilen += (size_t)n;
        else
            pump(e, 2);
    }
    return -1;
}

static void big_reply(unsigned long cseq, int status)
{
    uint8_t m[256], sl[512];
    char cs[24];
    int n;
    long k;
    snprintf(cs, sizeof cs, "%lu", cseq);
    n = rtsp_write_response(m, sizeof m, "RTSP/1.0", 8, status, cs, strlen(cs), NULL, NULL, NULL, 0);
    k = frame_seal_stream(&g_bph.wr, m, (size_t)n, sl, sizeof sl);
    send(g_bph.fd, sl, (size_t)k, 0);
}

/* the kind of a read command: 1 iAPSendMessage (data in *p / *n), 2 forceKeyFrame, 0 other */
static int big_kind(const bp_doc *d, const uint8_t **p, size_t *n)
{
    char t[32];
    if (bp_get_str(d, bp_root(d), "type", t, sizeof t) <= 0)
        return 0;
    if (!strcmp(t, "iAPSendMessage"))
        return bp_data(d, bp_dict_get(d, bp_dict_get(d, bp_root(d), "params"), "data"), p, n) == BP_OK ? 1 : 0;
    return !strcmp(t, "forceKeyFrame") ? 2 : 0;
}

static void events_iap_tests(void)
{
    static ap_events e;
    uint8_t shared[32];
    pair_channel_keys k;
    struct sockaddr_in sa;
    bp_doc d;
    unsigned long cseq = 0, cs[4];
    const uint8_t *p;
    size_t n, i, plen;
    int r, sent, got, kf, order_ok, b;
    for (b = 0; b < 32; b++)
        shared[b] = (uint8_t)(b * 5 + 3);
    for (i = 0; i < sizeof g_bpay; i++)
        g_bpay[i] = (uint8_t)(i * 31 + (i >> 8));
    plen = mkpkt(g_bpkt, 0x40, g_bpay, EV_IAP_MAX - 10);
    CHECK(plen == EV_IAP_MAX, "iAP: the largest link packet is 65535 bytes");
    events_init(&e);
    CHECK(events_iap_send(&e, g_bpkt, 9) == -1, "iAP: no channel, not possible");
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "iAP: event listener");
    memset(&g_bph, 0, sizeof g_bph);
    g_bph.fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(e.port);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    CHECK(connect(g_bph.fd, (struct sockaddr *)&sa, sizeof sa) == 0, "iAP: phone connects");
    pair_derive_events_keys(shared, 32, &k);
    frame_dir_init(&g_bph.rd, k.write_key);
    frame_dir_init(&g_bph.wr, k.read_key);
    pump(&e, 50);
    CHECK(events_connected(&e), "iAP: channel keyed");

    /* 1. a 65535-byte packet: the plist fits g_iplist, the request fits pend and is sealed into out whole */
    r = events_iap_send(&e, g_bpkt, plen);
    CHECK(r == 0 && e.plen == 0 && e.iap_pend == 0 && e.iap_cnt == 0, "iAP: 65535-byte packet serialized, queued and sealed (%d)", r);
    CHECK(big_read(&e, &d, &cseq, 2000) == 0 && big_kind(&d, &p, &n) == 1 && n == plen && !memcmp(p, g_bpkt, plen),
          "iAP: the phone gets the 65535 bytes as params.data, byte for byte");
    CHECK(events_iap_send(&e, g_bpkt, EV_IAP_MAX + 1) == -1, "iAP: 65536 bytes refused");

    /* 2. the phone stops reading: at most one large iAP request waits in pend, a small one waits behind it, a keyframe still
          goes in right behind the iAP data */
    sent = 1;
    for (i = 0; i < 400; i++) {
        r = events_iap_send(&e, g_bpkt, plen);
        if (r != 0)
            break;
        sent++;
    }
    CHECK(r == 1 && e.iap_cnt == 1 && e.iap_pend > plen && e.iap_pend < plen + 512,
          "iAP: a stalled channel holds one large request in pend (%lu bytes, %u requests, %d sent)", (unsigned long)e.iap_pend,
          e.iap_cnt, sent);
    CHECK(events_iap_send(&e, g_bpkt, mkpkt(g_bpkt + 0, 0x40, NULL, 0)) == 1, "iAP: a small packet waits behind the large one");
    plen = mkpkt(g_bpkt, 0x40, g_bpay, EV_IAP_MAX - 10);
    CHECK(events_force_keyframe(&e, NULL) == 0 && e.plen - e.iap_pend < 512, "iAP: a keyframe still finds room, behind one request");
    got = kf = 0;
    order_ok = 1;
    while (big_read(&e, &d, &cseq, 3000) == 0) {
        r = big_kind(&d, &p, &n);
        if (r == 1) {
            got++;
            order_ok &= !kf && n == plen && !memcmp(p, g_bpkt, plen);
        } else if (r == 2) {
            kf++;
            break;
        }
    }
    CHECK(got == sent - 1 && kf == 1 && order_ok, "iAP: drained in order, all %d large packets whole, then the keyframe (%d)", sent - 1,
          got);

    /* 3. small packets on a stalled channel: no more than EV_IAP_PEND_MAX of them wait in pend */
    plen = mkpkt(g_bpkt, 0x40, g_bpay, 2000);
    for (i = 0; i < 20000; i++)
        if (events_iap_send(&e, g_bpkt, plen) != 0)
            break;
    CHECK(e.iap_pend > 0 && e.iap_pend <= EV_IAP_PEND_MAX && e.iap_cnt > 1,
          "iAP: small packets fill pend up to %u bytes only (%lu bytes in %u requests)", EV_IAP_PEND_MAX, (unsigned long)e.iap_pend,
          e.iap_cnt);
    CHECK(events_force_keyframe(&e, NULL) == 0, "iAP: a keyframe still finds room behind small packets");
    while (big_read(&e, &d, &cseq, 3000) == 0)
        if (big_kind(&d, &p, &n) == 2)
            break;
    CHECK(e.plen == 0 && e.iap_pend == 0 && e.iap_cnt == 0, "iAP: all sealed after the drain");

    /* 4. non-200 replies to iAPSendMessage are counted apart (first one logged, then summaries), others logged as before */
    plen = mkpkt(g_bpkt, 0x40, g_bpay, 20);
    {
        unsigned long bad0 = e.bad_replies;
        for (i = 0; i < 3; i++)
            CHECK(events_iap_send(&e, g_bpkt, plen) == 0, "iAP: small packet %lu queued", (unsigned long)i);
        events_force_keyframe(&e, NULL);
        for (i = 0; i < 4; i++)
            CHECK(big_read(&e, &d, &cs[i], 2000) == 0, "iAP: command %lu read", (unsigned long)i);
        for (i = 0; i < 4; i++)
            big_reply(cs[i], 400);
        pump(&e, 50);
        CHECK(e.bad_replies - bad0 == 4 && e.iap_bad == 3 && e.iap_bad_unlogged == 2 && e.iap_bad_last == 400,
              "iAP: 3 non-200 iAP replies counted apart from the keyframe's (%lu, %lu)", e.iap_bad, e.iap_bad_unlogged);
        events_iap_report(&e, ap_now_ns() + 5000000000ull); /* a clock newer than that of the rounds below (iaps.c: a fresh one) */
        CHECK(e.iap_bad_unlogged == 0, "iAP: the summary empties the unlogged count");
        CHECK(events_iap_send(&e, g_bpkt, plen) == 0 && big_read(&e, &d, &cs[0], 2000) == 0, "iAP: one more packet read");
        big_reply(cs[0], 400);
        pump(&e, 50);
        CHECK(e.iap_bad == 4 && e.iap_bad_unlogged == 1, "iAP: a round older than the last summary keeps the log's rate limit (no wrap)");
    }
    close(g_bph.fd);
    events_close(&e);
}

static int ev_connect_phone(ap_events *e, fake_phone *ph, const uint8_t shared[32])
{
    pair_channel_keys k;
    struct sockaddr_in sa;
    memset(ph, 0, sizeof *ph);
    ph->fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(e->port);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    if (connect(ph->fd, (struct sockaddr *)&sa, sizeof sa))
        return -1;
    pair_derive_events_keys(shared, 32, &k);
    frame_dir_init(&ph->rd, k.write_key);
    frame_dir_init(&ph->wr, k.read_key);
    pump(e, 50);
    return events_connected(e) ? 0 : -1;
}

static void phone_answer(ap_events *e, fake_phone *ph, unsigned cseq)
{
    char m[96];
    uint8_t s[256];
    int n = snprintf(m, sizeof m, "RTSP/1.0 200 OK\r\nCSeq: %u\r\nContent-Length: 0\r\n\r\n", cseq);
    long k = frame_seal_stream(&ph->wr, (const uint8_t *)m, (size_t)n, s, sizeof s);
    CHECK(k > 0 && write(ph->fd, s, (size_t)k) == k, "phone answer %u written", cseq);
    pump(e, 50);
}

/* issue #11 tester 2026-12-16 (touch and the cluster map froze, picture and sound went on): stale droppable commands give way to newer
   ones in pend, the CSeq the phone sees stays gapless, nothing else is dropped; a phone that closes the channel or a stalled
   socket mark it lost */
static void events_drop_tests(void)
{
    static ap_events e;
    fake_phone ph;
    uint8_t shared[32], body[4096], rep[12];
    bp_doc d;
    unsigned long cseq = 0, prev = 0;
    char s[64];
    const uint8_t *rp;
    size_t rl;
    int i, n, gapless = 1, modes = 0, ui = 0, hid = 0, last_x = -1, newest = 1;
    for (i = 0; i < 32; i++)
        shared[i] = (uint8_t)(i * 11 + 5);
    events_init(&e);
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "drop: event listener");
    /* 400 touch reports before the phone connects (each ~100 B: far more than EV_DROP_PEND_MAX), a changeModes and a requestUI among them */
    memset(rep, 0, sizeof rep);
    for (i = 0; i < 400; i++) {
        rep[2] = (uint8_t)i;
        rep[3] = (uint8_t)(i >> 8);
        events_hid_report(&e, INFO_HID_TOUCH_UID, rep, sizeof rep);
        if (i == 100) {
            ap_mode_req r = {EV_RES_SCREEN, EV_TAKE, 100, 100, 100, 100};
            events_change_modes(&e, &r, 1);
        }
        if (i == 300)
            events_request_ui(&e, "maps:");
    }
    CHECK(e.dropped_old > 300 && e.dropped == 0 && e.drop_pend <= EV_DROP_PEND_MAX,
          "drop: %lu stale touch reports dropped for newer ones, none refused, %lu droppable bytes in pend", e.dropped_old,
          (unsigned long)e.drop_pend);
    CHECK(ev_connect_phone(&e, &ph, shared) == 0, "drop: phone connects");
    for (n = 0; n < 400 && phone_read(&ph, &d, &cseq, body) == 0; n++) {
        gapless &= cseq == prev + 1;
        prev = cseq;
        if (bp_get_str(&d, bp_root(&d), "type", s, sizeof s) <= 0)
            continue;
        if (!strcmp(s, "changeModes"))
            modes++;
        else if (!strcmp(s, "requestUI"))
            ui++;
        else if (!strcmp(s, "hidSendReport") && bp_data(&d, bp_dict_get(&d, bp_root(&d), "hidReport"), &rp, &rl) == 0 && rl == 12) {
            int x = rp[2] | rp[3] << 8;
            newest &= x > last_x;
            last_x = x;
            hid++;
        }
    }
    CHECK(gapless && prev == (unsigned long)n, "drop: the phone sees CSeq 1..%d without a gap", n);
    CHECK(modes == 1 && ui == 1, "drop: changeModes and requestUI are never dropped");
    CHECK(hid > 0 && hid < 400 && newest && last_x == 399, "drop: %d touch reports arrive, in order, ending with the newest", hid);
    CHECK(e.lost_ns == 0, "drop: dropping stale commands does not lose the channel");
    /* the phone closes the channel: lost, "closed by the phone" */
    close(ph.fd);
    pump(&e, 50);
    CHECK(!events_connected(&e) && e.lost_ns && !strcmp(e.lost_why, "closed by the phone") && e.closed_by_phone_ns,
          "drop: the phone closed the channel: lost (%s)", e.lost_why);
    CHECK(ev_connect_phone(&e, &ph, shared) != 0 && e.refused == 1, "drop: no second connection on the same pair-verify");
    close(ph.fd);
    CHECK(events_hid_report(&e, INFO_HID_TOUCH_UID, rep, sizeof rep) == -1, "drop: a lost channel takes no more commands");
    /* review M2: a second session SETUP on the same pair-verify (events_open again): the phone's new connection would be refused,
       so the channel is lost at once */
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0 && e.lost_ns && strstr(e.lost_why, "second session SETUP"),
          "drop: a second session SETUP on the same pair-verify: lost (%s)", e.lost_why);
    events_close(&e);

    /* review M1: only a newer command of the same kind and target replaces a stale one */
    e.keyed_once = 0;
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0 && !e.lost_ns, "kind: event listener, not lost");
    n = (int)e.dropped;
    prev = e.cseq; /* the CSeq goes on across events_open (one per control connection) */
    memset(rep, 0, sizeof rep);
    rep[0] = 0;            /* a lone touch release */
    rep[2] = 0x77;
    events_hid_report(&e, INFO_HID_TOUCH_UID, rep, sizeof rep);
    for (i = 0; i < 200; i++) {
        events_force_keyframe(&e, NULL);
        events_force_keyframe(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01");
        if (i % 50 == 0) {
            events_set_night_mode(&e, (i / 50) & 1);
            events_ui_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01", (unsigned)(i / 50) & 1u, 1);
            events_map_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b01", (unsigned)(i / 50) & 1u, 1);
            events_ui_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b02", (unsigned)(i / 50) & 1u, 1);
            events_map_appearance_update(&e, "3d6f1a52-8c4e-4b7a-9f21-5e0c7d9a1b02", (unsigned)(i / 50) & 1u, 1);
        }
    }
    CHECK((int)e.dropped == n, "kind: nothing refused");
    CHECK(ev_connect_phone(&e, &ph, shared) == 0, "kind: phone connects");
    {
        int kf_main = 0, kf_alt = 0, night = 0, touch = 0, night_val = -1, appear[4] = {0, 0, 0, 0}, appear_dark = 0;
        unsigned long first = prev + 1;
        gapless = 1;
        while (phone_read(&ph, &d, &cseq, body) == 0) {
            gapless &= cseq == prev + 1;
            prev = cseq;
            if (bp_get_str(&d, bp_root(&d), "type", s, sizeof s) <= 0)
                continue;
            if (!strcmp(s, "forceKeyFrame")) {
                if (bp_dict_get(&d, bp_root(&d), "params") && bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "uuid", s, sizeof s) > 0)
                    kf_alt++;
                else
                    kf_main++;
            } else if (!strcmp(s, "uiAppearanceUpdate") || !strcmp(s, "mapAppearanceUpdate")) {
                bp_obj p = bp_dict_get(&d, bp_root(&d), "params");
                uint64_t m = 9;
                int map = s[0] == 'm', alt = 0;
                if (bp_get_str(&d, p, "uuid", s, sizeof s) > 0)
                    alt = s[strlen(s) - 1] == '2';
                appear[map * 2 + alt]++;
                appear_dark += bp_get_uint(&d, p, "appearanceMode", &m) == 0 && m == 1;
            } else if (!strcmp(s, "setNightMode")) {
                night++;
                night_val = bp_get_truthy(&d, bp_dict_get(&d, bp_root(&d), "params"), "nightMode");
            } else if (!strcmp(s, "hidSendReport") && bp_data(&d, bp_dict_get(&d, bp_root(&d), "hidReport"), &rp, &rl) == 0 && rl == 12 &&
                       rp[2] == 0x77)
                touch++;
        }
        CHECK(touch == 1, "kind: the lone touch release behind 400 keyframe requests is kept");
        CHECK(kf_main == 1 && kf_alt == 1, "kind: one keyframe request per display (%d main, %d alt)", kf_main, kf_alt);
        CHECK(night == 1 && night_val == 1, "kind: only the newest night mode (%d sent, value %d)", night, night_val);
        CHECK(appear[0] == 1 && appear[1] == 1 && appear[2] == 1 && appear[3] == 1 && appear_dark == 4,
              "kind: the newest ui and map appearance update per display, none replacing another (%d %d %d %d, %d dark)", appear[0],
              appear[1], appear[2], appear[3], appear_dark);
        CHECK(gapless && prev - first + 1 == 8, "kind: 8 commands, CSeq without a gap (%lu..%lu)", first, prev);
    }
    close(ph.fd);
    events_close(&e);

    /* stall: the phone stops reading; out fills, the socket takes nothing; events_check drops it after stall_ms, not before */
    e.keyed_once = 0; /* a new pair-verify in this test */
    CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "stall: event listener");
    CHECK(ev_connect_phone(&e, &ph, shared) == 0, "stall: phone connects");
    for (i = 0; i < 4000 && !e.out_wait_ns; i++)
        events_iap_send(&e, g_bpkt, mkpkt(g_bpkt, 0x40, g_bpay, 4000));
    CHECK(e.out_wait_ns != 0 && e.olen > 0, "stall: the socket stopped taking bytes (%lu in out)", (unsigned long)e.olen);
    events_check(&e, e.out_wait_ns + 9000000000ull, 10000, 0);
    CHECK(events_connected(&e) && !e.lost_ns, "stall: 9 s waiting: still connected");
    events_check(&e, e.out_wait_ns + 10000000000ull, 0, 0);
    CHECK(events_connected(&e), "stall: stall_ms 0 = off");
    events_check(&e, e.out_wait_ns + 60000000000ull, 10000, 1);
    CHECK(events_connected(&e), "stall: a phone call is on: the channel stays");
    events_check(&e, e.out_wait_ns + 69000000000ull, 10000, 0);
    CHECK(events_connected(&e), "stall: 9 s after the call: not yet");
    events_check(&e, e.out_wait_ns + 70000000000ull, 10000, 0);
    CHECK(!events_connected(&e) && e.lost_ns && strstr(e.lost_why, "stalled") != NULL, "stall: 10 s: dropped and lost (%s)", e.lost_why);
    close(ph.fd);
    events_close(&e);

    /* silence (car 2026-12-23): the phone takes the bytes but answers nothing. Logged and dropped after silent_ms; never during a
       call, then silent_ms after its end; an answer ends the wait; all answered = no wait */
    for (i = 0; i < 4; i++) {
        const uint64_t MS = 1000000ull;
        uint64_t w;
        memset(&e, 0, sizeof e);
        events_init(&e);
        CHECK(events_open(&e, "127.0.0.1", 0, 0x7f000001u, shared) == 0 && ev_connect_phone(&e, &ph, shared) == 0, "silence %d: phone connects", (int)i);
        CHECK(!e.ack_wait_ns && !e.ack_due, "silence %d: nothing sent, nothing waited for", (int)i);
        events_force_keyframe(&e, NULL);
        events_request_ui(&e, NULL);
        w = e.ack_wait_ns;
        CHECK(w && e.ack_due == 2 && e.sent == 2, "silence %d: two commands wait for an answer (%u)", (int)i, e.ack_due);
        CHECK(e.names[(e.cseq - 1) % EV_NAME_RING] == 2 && e.names[e.cseq % EV_NAME_RING] == 8, "silence %d: remembered by name", (int)i);
        events_silence_check(&e, w + 14999 * MS, 15000, 0);
        CHECK(events_connected(&e) && !e.ack_logged, "silence %d: 14.999 s: nothing", (int)i);
        if (i == 0) {
            events_silence_check(&e, w + 60000 * MS, 0, 0);
            CHECK(events_connected(&e), "silence: 0 = off");
            events_silence_check(&e, w + 15000 * MS, 15000, 0);
            CHECK(!events_connected(&e) && e.lost_ns && !strcmp(e.lost_why, "no answer to 2 commands for 15 s") && !e.ack_wait_ns,
                  "silence: 15 s: dropped and lost (%s)", e.lost_why);
        } else if (i == 1) {
            events_silence_check(&e, w + 15000 * MS, 15000, 1);
            events_silence_check(&e, w + 180000 * MS, 15000, 1);
            CHECK(events_connected(&e) && e.ack_logged, "silence: in a call: logged, kept for 3 minutes");
            events_silence_check(&e, w + 194999 * MS, 15000, 0);
            CHECK(events_connected(&e), "silence: 14.999 s after the call: kept");
            events_silence_check(&e, w + 195000 * MS, 15000, 0);
            CHECK(!events_connected(&e) && e.lost_ns, "silence: 15 s after the call: dropped");
        } else if (i == 2) {
            events_silence_check(&e, w + 15000 * MS, 15000, 1);
            CHECK(e.ack_logged, "silence: logged in the call");
            phone_answer(&e, &ph, 1);
            CHECK(e.ack_due == 1 && e.ack_wait_ns > w && !e.ack_logged, "silence: one answer: the wait starts again");
            phone_answer(&e, &ph, 2);
            CHECK(!e.ack_due && !e.ack_wait_ns, "silence: all answered: no wait");
            events_silence_check(&e, w + 900000 * MS, 15000, 0);
            CHECK(events_connected(&e), "silence: all answered: never dropped");
        } else {
            events_silence_check(&e, w + 1000 * MS, 15000, 1);  /* a call that ended before the silence is long enough */
            events_silence_check(&e, w + 15000 * MS, 15000, 0);
            CHECK(events_connected(&e), "silence: 14 s after a call: kept");
            events_silence_check(&e, w + 16000 * MS, 15000, 0);
            CHECK(!events_connected(&e), "silence: 15 s after a call: dropped");
        }
        close(ph.fd);
        events_close(&e);
    }
}


/* ---- settings app (hmi/APP-DESIGN.md 3.1): D2 forget and forget.pending, D3 policy and phones map, D1/D4 files, the record's bt ---- */
static int slurp_eq(const char *name, const char *want)
{
    char p[300], b[4096];
    size_t n;
    FILE *f;
    path(p, name);
    f = fopen(p, "rb");
    if (!f)
        return want == NULL;
    n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    return want && !strcmp(b, want);
}
static void app_tests(void)
{
    ap_ident a, b;
    char pi[300], pk[300], sk[300], peers[300], pend[300], err[200], hx[2 * PAIR_ID_MAX + 1], h1[2 * PAIR_ID_MAX + 1];
    char pi0[64], pk0[200], sk0[200];
    pair_hooks h;
    uint8_t id[20], key[32];
    int i;
    struct stat st;
    path(pi, "app/pi");
    path(pk, "app/pk.hex");
    path(sk, "app/ltsk");
    path(peers, "app/peers");
    path(pend, "app/forget.pending");
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0, "app: identity (%s)", err);
    h = ap_ident_hooks(&a);
    memset(key, 0x42, sizeof key);
    for (i = 0; i < 3; i++) {
        memset(id, 'a' + i, sizeof id);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "app: peer %d stored", i);
    }
    {
        FILE *f;
        size_t n;
        f = fopen(pi, "r"); n = f ? fread(pi0, 1, sizeof pi0 - 1, f) : 0; pi0[n] = 0; if (f) fclose(f);
        f = fopen(pk, "r"); n = f ? fread(pk0, 1, sizeof pk0 - 1, f) : 0; pk0[n] = 0; if (f) fclose(f);
        f = fopen(sk, "r"); n = f ? fread(sk0, 1, sizeof sk0 - 1, f) : 0; sk0[n] = 0; if (f) fclose(f);
    }
    /* D2: forget the middle one of three */
    memset(id, 'b', sizeof id);
    ap_ident_hex(id, sizeof id, hx);
    memset(id, 'a', sizeof id);
    ap_ident_hex(id, sizeof id, h1);
    CHECK(ap_ident_forget(&a, hx) == 0 && a.npeers == 2, "forget: the middle of three peers removed");
    CHECK(ap_ident_forget(&a, hx) == 1 && a.npeers == 2, "forget again: not found");
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && b.npeers == 2 && b.peer[0].id[0] == 'a' && b.peer[1].id[0] == 'c',
          "forget: the peers file holds the other two, in order");
    CHECK(slurp_eq("app/pi", pi0) && slurp_eq("app/pk.hex", pk0) && slurp_eq("app/ltsk", sk0), "forget: pi, pk.hex and ltsk untouched");
    /* the last one: an EMPTY file, never a deleted one (the guard restores a missing peers file from peers.bak) */
    CHECK(ap_ident_forget(&a, h1) == 0, "forget: first peer");
    memset(id, 'c', sizeof id);
    ap_ident_hex(id, sizeof id, hx);
    CHECK(ap_ident_forget(&a, hx) == 0 && a.npeers == 0, "forget: the last peer");
    CHECK(stat(peers, &st) == 0 && st.st_size == 0 && (st.st_mode & 0777) == 0600, "forget of the last peer leaves an empty peers file (0600)");
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && b.npeers == 0 && !strcmp(b.pi, a.pi), "empty peers file: no peer, same identity");
    /* a peers file that cannot be rewritten: the table stays */
    h = ap_ident_hooks(&a);
    memset(id, 'd', sizeof id);
    CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "app: peer d stored");
    ap_ident_hex(id, sizeof id, hx);
    {
        char save[200];
        strcpy(save, a.peers_file);
        snprintf(a.peers_file, sizeof a.peers_file, "%s/no/such/dir/x/peers", g_dir);
        CHECK(ap_ident_forget(&a, hx) == -1 && a.npeers == 1, "forget with an unwritable peers file: refused, the table unchanged");
        strcpy(a.peers_file, save);
    }
    /* forget_all: everything goes, an empty peers file, identity untouched, no rewrite when nothing is left to remove */
    {
        ap_ident c;
        char hk[2 * PAIR_ID_MAX + 1], pfp2[300];
        unsigned sv;
        ap_ident_forget(&a, hx);
        h = ap_ident_hooks(&a);
        for (i = 0; i < 3; i++) {
            memset(id, 'p' + i, sizeof id);
            CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget_all: peer %c stored", 'p' + i);
        }
        CHECK(a.npeers == 3 && ap_ident_forget_all(&a, NULL) == 3 && a.npeers == 0, "forget_all: three removed");
        CHECK(stat(peers, &st) == 0 && st.st_size == 0 && (st.st_mode & 0777) == 0600, "forget_all: an empty peers file (0600)");
        CHECK(slurp_eq("app/pi", pi0) && slurp_eq("app/pk.hex", pk0) && slurp_eq("app/ltsk", sk0), "forget_all: pi, pk.hex and ltsk untouched");
        CHECK(ap_ident_load(&c, pi, pk, sk, peers, err, sizeof err) == 0 && c.npeers == 0, "forget_all: the peers file holds nothing");
        sv = a.saved;
        CHECK(ap_ident_forget_all(&a, NULL) == 0 && a.saved == sv, "forget_all on an empty table: 0, no rewrite");
        /* a phones file naming one pairing keeps it */
        for (i = 0; i < 3; i++) {
            memset(id, 'p' + i, sizeof id);
            CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget_all: peer %c stored again", 'p' + i);
        }
        memset(id, 'q', sizeof id); ap_ident_hex(id, sizeof id, hk);
        path(pfp2, "app/phones2");
        {
            char t2[400];
            snprintf(t2, sizeof t2, "v=1\nn=1\np0.bt=AA:BB:CC:00:11:22\np0.peer=%s\n", hk);
            put_file("app/phones2", t2);
        }
        CHECK(ap_ident_forget_all(&a, pfp2) == 2 && a.npeers == 1 && a.peer[0].id[0] == 'q', "forget_all with a phones file: the named pairing kept");
        sv = a.saved;
        CHECK(ap_ident_forget_all(&a, pfp2) == 0 && a.saved == sv && a.npeers == 1, "forget_all, every pairing kept: 0, no rewrite");
        /* unwritable peers file: -1, the table unchanged */
        {
            char save[200];
            memset(id, 'r', sizeof id);
            CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget_all: peer r stored");
            strcpy(save, a.peers_file);
            sv = a.save_errors;
            snprintf(a.peers_file, sizeof a.peers_file, "%s/no/such/dir/x/peers", g_dir);
            CHECK(ap_ident_forget_all(&a, NULL) == -1 && a.npeers == 2 && a.peer[0].id[0] == 'q' && a.peer[1].id[0] == 'r' &&
                      a.save_errors == sv + 1, "forget_all with an unwritable peers file: -1, the table unchanged");
            strcpy(a.peers_file, save);
        }
        /* forget.pending with all=1 */
        {
            char wk2[310], t2[600], hr[2 * PAIR_ID_MAX + 1];
            snprintf(wk2, sizeof wk2, "%s.work", pend);
            memset(id, 'r', sizeof id); ap_ident_hex(id, sizeof id, hr);
            put_file("app/forget.pending", "v=1\nall=1\n");
            CHECK(ap_ident_apply_pending(&a, pend, NULL) == 2 && a.npeers == 0 && stat(pend, &st) != 0 && stat(wk2, &st) != 0,
                  "forget.pending all=1: every pairing removed, no file left");
            for (i = 0; i < 3; i++) {
                memset(id, 'p' + i, sizeof id);
                CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget.pending all: peer %c stored", 'p' + i);
            }
            snprintf(t2, sizeof t2, "v=1\npeer=%s\nbt=AA:BB:CC:00:11:22\npeer=00ff\nall=1\n", hk);
            put_file("app/forget.pending", t2);
            CHECK(ap_ident_apply_pending(&a, pend, NULL) == 3 && a.npeers == 0 && stat(pend, &st) != 0 && stat(wk2, &st) != 0,
                  "forget.pending peer= lines plus all=1: everything removed");
            for (i = 0; i < 3; i++) {
                memset(id, 'p' + i, sizeof id);
                CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget.pending.work all: peer %c stored", 'p' + i);
            }
            put_file("app/forget.pending.work", "v=1\nall=1\n");
            CHECK(ap_ident_apply_pending(&a, pend, pfp2) == 2 && a.npeers == 1 && a.peer[0].id[0] == 'q' && stat(wk2, &st) != 0,
                  "leftover .work with all=1: the pairing the phones file names is kept, the others removed, .work deleted");
            put_file("app/forget.pending", "v=1\nall=1\r\n");
            CHECK(ap_ident_apply_pending(&a, pend, NULL) == 1 && a.npeers == 0, "all=1 with CR line endings accepted");
            for (i = 0; i < 2; i++) {
                memset(id, 'p' + i, sizeof id);
                CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget.pending all=0: peer %c stored", 'p' + i);
            }
            put_file("app/forget.pending", "v=1\nall=0\nall=yes\nall=1 \n");
            CHECK(ap_ident_apply_pending(&a, pend, NULL) == 0 && a.npeers == 2 && stat(pend, &st) != 0, "all=0, all=yes, all=1+space ignored");
            /* BT_DELETE_WATCH_OFF next to it (review N2): a file with all=1 is held as it is; without all=1 it is applied */
            {
                char sw[310], hp[2 * PAIR_ID_MAX + 1];
                path(sw, "app/BT_DELETE_WATCH_OFF");
                put_file("app/BT_DELETE_WATCH_OFF", "");
                memset(id, 'p', sizeof id); ap_ident_hex(id, sizeof id, hp);
                snprintf(t2, sizeof t2, "v=1\npeer=%s\nall=1\r\n", hp);
                put_file("app/forget.pending", t2);
                CHECK(ap_ident_apply_pending(&a, pend, NULL) == 0 && a.npeers == 2 && stat(pend, &st) == 0 && stat(wk2, &st) != 0,
                      "switch set: forget.pending with all=1 held (kept, nothing applied)");
                rename(pend, wk2);
                CHECK(ap_ident_apply_pending(&a, pend, NULL) == 0 && a.npeers == 2 && stat(wk2, &st) == 0,
                      "switch set: a leftover .work with all=1 held");
                rename(wk2, pend);
                unlink(sw);
                CHECK(ap_ident_apply_pending(&a, pend, NULL) == 2 && a.npeers == 0 && stat(pend, &st) != 0,
                      "switch removed: the held file is applied at the next start");
                for (i = 0; i < 2; i++) {
                    memset(id, 'p' + i, sizeof id);
                    CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "switch: peer %c stored", 'p' + i);
                }
                put_file("app/BT_DELETE_WATCH_OFF", "");
                snprintf(t2, sizeof t2, "v=1\npeer=%s\n", hp);
                put_file("app/forget.pending", t2);
                CHECK(ap_ident_apply_pending(&a, pend, NULL) == 1 && a.npeers == 1 && stat(pend, &st) != 0,
                      "switch set: a file without all=1 is applied");
                unlink(sw);
            }
            ap_ident_forget_all(&a, NULL);
        }
        unlink(pfp2);
        memset(id, 'd', sizeof id);
        ap_ident_hex(id, sizeof id, hx);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "forget_all: peer d stored for the later tests");
    }
    /* forget.pending: applied at start, deleted; an unknown pairing in it is skipped; damaged = kept */
    for (i = 0; i < 2; i++) {
        memset(id, 'e' + i, sizeof id);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "app: peer %c stored", 'e' + i);
    }
    memset(id, 'e', sizeof id);
    ap_ident_hex(id, sizeof id, h1);
    {
        char t[600];
        snprintf(t, sizeof t, "v=1\npeer=%s\npeer=%s\npeer=00ff\n", hx, h1);
        put_file("app/forget.pending", t);
    }
    CHECK(ap_ident_load(&b, pi, pk, sk, peers, err, sizeof err) == 0 && b.npeers == 3, "pending: three peers before");
    CHECK(ap_ident_apply_pending(&b, pend, NULL) == 2 && b.npeers == 1 && b.peer[0].id[0] == 'f' && stat(pend, &st) != 0,
          "forget.pending: two removed, the unknown one skipped, the file deleted");
    CHECK(ap_ident_load(&a, pi, pk, sk, peers, err, sizeof err) == 0 && a.npeers == 1, "forget.pending: the peers file follows");
    CHECK(ap_ident_apply_pending(&a, pend, NULL) == 0, "no forget.pending: nothing");
    put_file("app/forget.pending", "garbage\n");
    CHECK(ap_ident_apply_pending(&a, pend, NULL) == -1 && stat(pend, &st) == 0 && a.npeers == 1, "a damaged forget.pending: kept, nothing removed");
    {
        char wk[310], pfp[300], hg[2 * PAIR_ID_MAX + 1], hh[2 * PAIR_ID_MAX + 1], hi[2 * PAIR_ID_MAX + 1], hf[2 * PAIR_ID_MAX + 1], t[900];
        char big[1300];
        ap_ident c;
        snprintf(wk, sizeof wk, "%s.work", pend);
        path(pfp, "app/phones");
        CHECK(stat(wk, &st) != 0, "damaged forget.pending: not renamed to .work");
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = 0;
        memcpy(big, "v=1\npeer=", 9);
        put_file("app/forget.pending", big);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == -1 && stat(pend, &st) == 0 && stat(wk, &st) != 0 && a.npeers == 1,
              "a forget.pending over 1024 bytes: kept, not renamed, nothing removed");
        unlink(pend);
        h = ap_ident_hooks(&a);
        for (i = 0; i < 3; i++) {
            memset(id, 'g' + i, sizeof id);
            CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "pending: peer %c stored", 'g' + i);
        }
        memset(id, 'g', sizeof id); ap_ident_hex(id, sizeof id, hg);
        memset(id, 'h', sizeof id); ap_ident_hex(id, sizeof id, hh);
        memset(id, 'i', sizeof id); ap_ident_hex(id, sizeof id, hi);
        memset(id, 'f', sizeof id); ap_ident_hex(id, sizeof id, hf);
        /* claim and delete; bt= lines and CR line ends are ignored */
        snprintf(t, sizeof t, "v=1\npeer=%s\r\nbt=AA:BB:CC:00:11:22\r\nbt=-\nname=x\n", hg);
        put_file("app/forget.pending", t);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == 1 && a.npeers == 3 && stat(pend, &st) != 0 && stat(wk, &st) != 0,
              "forget.pending: claimed, applied (bt= lines and CR ignored), neither file left");
        /* a leftover .work: the pairing a phones line names again is kept, the other removed */
        snprintf(t, sizeof t, "v=1\nn=1\np0.bt=AA:BB:CC:00:11:22\np0.peer=%s\np1.bt=-\np1.peer=-\n", hi);
        put_file("app/phones", t);
        snprintf(t, sizeof t, "v=1\npeer=%s\nbt=AA:BB:CC:00:11:33\npeer=%s\nbt=AA:BB:CC:00:11:22\n", hh, hi);
        put_file("app/forget.pending.work", t);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == 1 && a.npeers == 2 && a.peer[0].id[0] == 'f' && a.peer[1].id[0] == 'i' &&
                  stat(wk, &st) != 0, "leftover .work: the pairing the phones file names is kept, the other removed, .work deleted");
        /* a phone of the .work peer is back on Bluetooth with a new entry (peer=-), in the reversed byte order: kept */
        put_file("app/phones", "v=1\nn=1\np0.bt=22:11:00:CC:BB:AA\np0.peer=-\n");
        snprintf(t, sizeof t, "v=1\npeer=%s\nbt=AA:BB:CC:00:11:22\n", hi);
        put_file("app/forget.pending.work", t);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == 0 && a.npeers == 2 && stat(wk, &st) != 0,
              "leftover .work: a peer whose bt= phone is in the phones file with peer=- (reversed order) is kept");
        /* no phones file: nothing names it */
        unlink(pfp);
        snprintf(t, sizeof t, "v=1\npeer=%s\n", hi);
        put_file("app/forget.pending.work", t);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == 1 && a.npeers == 1 && stat(wk, &st) != 0, "leftover .work, no phones file: removed");
        CHECK(ap_ident_load(&c, pi, pk, sk, peers, err, sizeof err) == 0 && c.npeers == 1 && c.peer[0].id[0] == 'f', "pending: the peers file follows");
        /* leftover .work and a new pending, both applied (the .work first) */
        for (i = 0; i < 2; i++) {
            memset(id, 'h' + i, sizeof id);
            CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "pending: peer %c stored again", 'h' + i);
        }
        snprintf(t, sizeof t, "v=1\npeer=%s\n", hh);
        put_file("app/forget.pending.work", t);
        snprintf(t, sizeof t, "v=1\npeer=%s\npeer=%s\n", hi, hf);
        put_file("app/forget.pending", t);
        CHECK(ap_ident_apply_pending(&a, pend, pfp) == 3 && a.npeers == 0 && stat(pend, &st) != 0 && stat(wk, &st) != 0,
              "leftover .work and a new forget.pending: both applied, neither left");
        /* the peers file cannot be rewritten: .work kept, the new pending left alone */
        h = ap_ident_hooks(&a);
        memset(id, 'h', sizeof id);
        CHECK(h.save_peer(h.ctx, id, sizeof id, key) == 0, "pending: peer h stored for the unwritable test");
        {
            char save[200];
            strcpy(save, a.peers_file);
            snprintf(t, sizeof t, "v=1\npeer=%s\n", hh);
            put_file("app/forget.pending.work", t);
            snprintf(t, sizeof t, "v=1\npeer=%s\n", hh);
            put_file("app/forget.pending", t);
            snprintf(a.peers_file, sizeof a.peers_file, "%s/no/such/dir/x/peers", g_dir);
            CHECK(ap_ident_apply_pending(&a, pend, pfp) == -1 && a.npeers == 1 && stat(wk, &st) == 0 && stat(pend, &st) == 0,
                  "unwritable peers file: .work kept, the new forget.pending not claimed");
            strcpy(a.peers_file, save);
            CHECK(ap_ident_apply_pending(&a, pend, pfp) >= 1 && a.npeers == 0 && stat(wk, &st) != 0 && stat(pend, &st) != 0,
                  "the next start applies the kept .work and the pending");
        }
    }
    unlink(pend);
    /* D3: policy file and the phones map */
    {
        char allow[18], cand[APPF_CAND_MAX][18], pp[300], pf[300];
        int n;
        path(pp, "app/policy");
        path(pf, "app/phones");
        CHECK(appf_policy_read(pp, allow) == 0, "no policy file: every phone");
        put_file("app/policy", "v=1\nallow=all\n");
        CHECK(appf_policy_read(pp, allow) == 0, "allow=all: every phone");
        put_file("app/policy", "v=1\nallow=aa:bb:cc:00:11:22\n");
        CHECK(appf_policy_read(pp, allow) == 1 && !strcmp(allow, "AA:BB:CC:00:11:22"), "allow=<bt>: one phone");
        put_file("app/policy", "allow=aa:bb:cc:00:11:22\n");
        CHECK(appf_policy_read(pp, allow) == -1, "no v=1: damaged (every phone, logged by the caller)");
        put_file("app/policy", "v=1\nallow=zz\n");
        CHECK(appf_policy_read(pp, allow) == -1, "a bad address: damaged");
        put_file("app/phones", "v=1\nn=3\nlhmi=1\nlseq=1\np0.bt=AA:BB:CC:00:11:22\np0.peer=abcd\np0.miss=0\np0.miss0=-\np0.listed=1\n"
                               "p1.bt=AA:BB:CC:00:11:33\np1.peer=-\np2.bt=AA:BB:CC:00:11:44\np2.peer=abcd\n");
        memset(cand, 0, sizeof cand);
        n = appf_phones_bts(pf, "abcd", cand, APPF_CAND_MAX);
        CHECK(n == 2 && !strcmp(cand[0], "AA:BB:CC:00:11:22") && !strcmp(cand[1], "AA:BB:CC:00:11:44"), "phones: both phones of a shared pairing");
        CHECK(appf_phones_bts(pf, "ef01", cand, APPF_CAND_MAX) == 0, "phones: an unknown pairing has no phone");
        CHECK(appf_phones_bts(pf, "abcd", cand, 1) == 1, "phones: at most max");
        n = appf_phones_bts(pf, "abcd", cand, APPF_CAND_MAX);
        CHECK(appf_policy_allows("AA:BB:CC:00:11:44", cand, n) && !appf_policy_allows("AA:BB:CC:00:11:33", cand, n) &&
                  !appf_policy_allows("AA:BB:CC:00:11:22", cand, 0), "policy: allowed only when the allowed phone is a candidate");
        {
            char rc[3][18];
            memset(rc, 0, sizeof rc);
            strcpy(rc[0], "AA:BB:CC:00:11:99");
            strcpy(rc[1], "22:11:00:CC:BB:AA");
            CHECK(appf_policy_allows("AA:BB:CC:00:11:22", rc, 2) && !appf_policy_allows("AA:BB:CC:00:11:22", rc, 1) &&
                      appf_policy_allows("22:11:00:CC:BB:AA", rc, 2), "policy: the allowed address matches in either byte order");
            CHECK(!appf_policy_allows("AA:BB:CC:00:11:22", rc, 0), "policy: no candidate matches nothing (the caller fails open)");
        }
        {
            appf_rate rr;
            unsigned held = 99;
            memset(&rr, 0, sizeof rr);
            CHECK(appf_rate_ok(&rr, 5, &held) && held == 0, "log rate: the first one is logged");
            CHECK(!appf_rate_ok(&rr, 1000000000ull, &held) && !appf_rate_ok(&rr, 59000000000ull, &held), "log rate: held back within 60 s");
            CHECK(appf_rate_ok(&rr, 66000000000ull, &held) && held == 2, "log rate: after 60 s one line with the 2 held back");
            CHECK(!appf_rate_ok(&rr, 67000000000ull, &held) && appf_rate_ok(&rr, 130000000000ull, &held) && held == 1, "log rate: counts again");
        }
    }
    /* D1 / D4 files */
    {
        char ps[300], ep[300];
        path(ps, "app/peer-seen");
        path(ep, "app/airplayd.err");
        CHECK(appf_peer_seen_write(ps, "abcd", "AA:BB:CC:00:11:22", "Jan's iPhone", 77) == 0 &&
                  slurp_eq("app/peer-seen", "v=1\npeer=abcd\nbt=AA:BB:CC:00:11:22\nname=Jan%27s%20iPhone\nts_ms=77\n") &&
                  stat(ps, &st) == 0 && (st.st_mode & 0777) == 0600, "peer-seen: v=1, peer, bt, name percent-encoded, ts_ms; 0600");
        CHECK(appf_peer_seen_write(ps, "abcd", "", "", 78) == 0 && slurp_eq("app/peer-seen", "v=1\npeer=abcd\nbt=-\nname=-\nts_ms=78\n"),
              "peer-seen without bt and name: -");
        {   /* bt-release / bt-reopen, and what a caller's log line gets when it cannot be written */
            char rq[300], nw[310];
            path(rq, "app/bt-release");
            snprintf(nw, sizeof nw, "%s.new", rq);
            g_syncs = 0;
            CHECK(appf_request_write(rq, 4200000001ull, 0) == 0 && !g_syncs && slurp_eq("app/bt-release", "v=1\nts_ms=4200000001\n") && stat(rq, &st) == 0 &&
                      (st.st_mode & 0777) == 0644 && stat(nw, &st) != 0, "request file: v=1, ts_ms; 0644; no .new left");
            CHECK(mkdir(nw, 0755) == 0 && appf_request_write(rq, 5, 0) == -1 && errno == EEXIST && slurp_eq("app/bt-release", "v=1\nts_ms=4200000001\n"),
                  "request file not written: -1 with errno, the old one stays");
            CHECK(appf_request_write("", 5, 0) == -1, "request file: no path");
            CHECK((remove(nw), appf_request_write(rq, 7, 1)) == 0 && slurp_eq("app/bt-release", "v=1\nts_ms=7\npage=1\n"), "request file: page=1");
            remove(nw);
            remove(rq);
        }
        appf_err_set(ep, "E_PAIR_REFUSED", "window", 1000);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_PAIR_REFUSED\nts_ms=1000\ndetail=window\n"), "err file: E_PAIR_REFUSED");
        appf_err_set(ep, "E_PAIR_REFUSED", "window", 1500);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_PAIR_REFUSED\nts_ms=1000\ndetail=window\n"), "err file: the same code within 1 s not rewritten");
        appf_err_set(ep, "E_UNKNOWN_PEER", "verify", 1600);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_UNKNOWN_PEER\nts_ms=1600\ndetail=verify\n"), "err file: E_UNKNOWN_PEER");
        appf_err_set(ep, "E_SESSION_TIMEOUT", "idle", 1700);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_SESSION_TIMEOUT\nts_ms=1700\ndetail=idle\n"), "err file: E_SESSION_TIMEOUT");
        appf_err_clear(ep);
        CHECK(stat(ep, &st) != 0, "err file removed when cleared (RECORD)");
        appf_err_set(ep, "E_SESSION_TIMEOUT", "idle", 5);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_SESSION_TIMEOUT\nts_ms=5\ndetail=idle\n"),
              "err file: after a clear the first one is written, also in the first second of the clock");
        appf_err_set(ep, "E_SESSION_TIMEOUT", "idle", 2000);
        appf_err_set(ep, "E_SESSION_TIMEOUT", "idle", 1990);
        CHECK(slurp_eq("app/airplayd.err", "v=1\ncode=E_SESSION_TIMEOUT\nts_ms=2000\ndetail=idle\n"),
              "err file: the same code with a clock read just before the last one is not rewritten");
        appf_err_clear(ep);
        appf_err_set("", "E_UNKNOWN_PEER", "verify", 1800);
        CHECK(stat(ep, &st) != 0, "err_path empty: nothing written");
    }
    /* the record's Bluetooth address (D1, D3): only within the window and bound to this connection */
    {
        ap_guard g;
        char rp[300], rec[300], bt[18];
        path(rp, "app/bt-phone");
        guard_init(&g, rp, 120, 5);
        g.clock.now_ms = fake_mono;
        g.mac_of = fake_mac;
        g_fake_ms = 5000000;
        CHECK(guard_phone_bt(&g, 0x0a000005u, bt) == -1 && !bt[0], "record bt: no record");
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:00:11:22 id=- ts_ms=%llu wifi_ts_ms=%llu ip=10.0.0.5\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)(g_fake_ms - 3000));
        put_file("app/bt-phone", rec);
        CHECK(guard_phone_bt(&g, 0x0a000005u, bt) == 0 && !strcmp(bt, "AA:BB:CC:00:11:22"), "record bt: bound by ip");
        CHECK(guard_phone_bt(&g, 0x0a000006u, bt) == -1 && !bt[0], "record bt: another address gets none");
        snprintf(rec, sizeof rec, "v=1 bt=aa:bb:cc:00:11:22 id=- ts_ms=%llu wifi_ts_ms=%llu mac=02:11:22:33:44:55\n",
                 (unsigned long long)g_fake_ms, (unsigned long long)(g_fake_ms - 3000));
        put_file("app/bt-phone", rec);
        g_fake_mac_ok = 1;
        CHECK(guard_phone_bt(&g, 0x0a000007u, bt) == 0 && !strcmp(bt, "AA:BB:CC:00:11:22"), "record bt: bound by MAC (ARP)");
        g_fake_mac_ok = 0;
        CHECK(guard_phone_bt(&g, 0x0a000007u, bt) == -1, "record bt: no ARP entry: none");
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:00:11:22 id=- ts_ms=%llu wifi_ts_ms=%llu\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)(g_fake_ms - 3000));
        put_file("app/bt-phone", rec);
        CHECK(guard_phone_bt(&g, 0x0a000005u, bt) == -1, "record bt: a record without ip or mac binds nobody: none");
        snprintf(rec, sizeof rec, "v=1 bt=AA:BB:CC:00:11:22 id=- ts_ms=%llu wifi_ts_ms=%llu ip=10.0.0.5\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)(g_fake_ms - 121000));
        put_file("app/bt-phone", rec);
        CHECK(guard_phone_bt(&g, 0x0a000005u, bt) == -1, "record bt: a handover older than the window: none");
        snprintf(rec, sizeof rec, "v=1 bt=- id=x ts_ms=%llu wifi_ts_ms=%llu ip=10.0.0.5\n", (unsigned long long)g_fake_ms,
                 (unsigned long long)(g_fake_ms - 1000));
        put_file("app/bt-phone", rec);
        CHECK(guard_phone_bt(&g, 0x0a000005u, bt) == -1, "record bt: bt=- : none");
    }
}

int main(void)
{
    char tmpl[] = "/tmp/airplayd-units.XXXXXX";
    char cmd[400];
    if (pcrypto_init() || !mkdtemp(tmpl))
        return 2;
    strcpy(g_dir, tmpl);
    {
        char lp[300];
        path(lp, "units.log");
        wlcp_log_open(lp, 64 * 1024, WL_DEBUG, 0);
    }
    conf_tests();
    ident_tests();
    guard_tests();
    app_tests();
    presence_tests();
    info_tests();
    events_tests();
    events_iap_tests();
    events_drop_tests();
    session_tests();
    session_without_second_tests();
    reconnect_tests();
    emfile_tests();
    idle_tests();
    nolink_tests();
    pi_race_tests();
    split_tests();
    wlcp_log_close();
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_dir);
    if (system(cmd) != 0)
        printf("cleanup of %s failed\n", g_dir);
    T_DONE("test_units");
}

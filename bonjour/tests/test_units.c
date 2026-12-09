/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host unit tests of wlcp-bonjour helpers: config parsing, TXT bytes, connect request, device ID formats, masking, pi/pk
 * files, log cap. No DNS-SD needed. */
#include "wb.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) \
    do { \
        checks++; \
        if (!(c)) { \
            fails++; \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        } \
    } while (0)

static char tmpdir[256];

static void path(char *out, size_t cap, const char *name) { snprintf(out, cap, "%s/%s", tmpdir, name); }

static void write_file(const char *p, const char *s, size_t n)
{
    FILE *f = fopen(p, "wb");
    fwrite(s, 1, n, f);
    fclose(f);
}

static int load_str(wb_conf *c, const char *text, char *err, size_t cap)
{
    char p[300];
    path(p, sizeof p, "t.conf");
    write_file(p, text, strlen(text));
    wb_conf_defaults(c);
    if (wb_conf_load(c, p, err, cap))
        return -1;
    return wb_conf_check(c, err, cap);
}

static void test_conf(void)
{
    wb_conf c;
    char err[200];
    CHECK(load_str(&c, "name = Car\n", err, sizeof err) == 0);
    CHECK(c.port == 5000 && !strcmp(c.interface, "uap0") && c.connect && c.retries == 2);
    CHECK(load_str(&c, "name = \"  Car  \"\n# comment\n\n", err, sizeof err) == 0 && !strcmp(c.name, "  Car  "));
    CHECK(load_str(&c, "port = 5000\n", err, sizeof err) < 0 && strstr(err, "'name' is required"));
    CHECK(load_str(&c, "name = C\nbogus = 1\n", err, sizeof err) < 0 && strstr(err, "line 2: unknown key"));
    CHECK(load_str(&c, "name = C\nport = 70000\n", err, sizeof err) < 0 && strstr(err, "bad value for 'port'"));
    CHECK(load_str(&c, "name = C\ndevice_id = 02:00:00:00:00\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nheader.1 = NoColon\n", err, sizeof err) < 0 && strstr(err, "header.1 must be"));
    CHECK(load_str(&c, "name = C\nheader.9 = A: b\n", err, sizeof err) < 0 && strstr(err, "bad header slot"));
    CHECK(load_str(&c, "name = C\ntxt.foo = auto\n", err, sizeof err) < 0 && strstr(err, "'auto' is only"));
    CHECK(load_str(&c, "name = C\nrequest_line = GET\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nnot a pair\n", err, sizeof err) < 0 && strstr(err, "expected key = value"));
    CHECK(load_str(&c, "name = C\nretries = 9\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nlog_cap_kb = 500\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nservice_type = airplay\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nlog_path = relative.log\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\ninterface = any\n", err, sizeof err) < 0 && strstr(err, "device_id = auto"));
    CHECK(load_str(&c, "name = C\ninterface = any\ndevice_id = 02:00:00:00:00:01\n", err, sizeof err) == 0);
    CHECK(load_str(&c, "name = C\nconnect = maybe\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nid_format = base64\n", err, sizeof err) < 0);
    /* heartbeat: default path, empty = off, absolute only; one connect attempt is capped (it blocks the loop) */
    CHECK(load_str(&c, "name = C\n", err, sizeof err) == 0 && !strcmp(c.heartbeat_path, "/ramdisk/wlcp/wlcp-bonjour.hb"));
    /* the log lives on /mnt/ota (eMMC): 32 KB for the log and its .old together */
    CHECK(load_str(&c, "name = C\n", err, sizeof err) == 0 && !strcmp(c.log_path, "/mnt/ota/wlcp/logs/wlcp-bonjour.log") &&
          c.log_cap_kb == 32);
    CHECK(load_str(&c, "name = C\nheartbeat_path =\n", err, sizeof err) == 0 && !c.heartbeat_path[0]);
    CHECK(load_str(&c, "name = C\nheartbeat_path = rel.hb\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nconnect_timeout_ms = 4001\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nio_timeout_ms = 4001\n", err, sizeof err) < 0);
    CHECK(load_str(&c, "name = C\nconnect_timeout_ms = 4000\nio_timeout_ms = 4000\n", err, sizeof err) == 0);
}

static void test_ids_and_mask(void)
{
    uint8_t m[6] = {0x02, 0xab, 0x00, 0x10, 0xcd, 0x01};
    char s[32];
    uint32_t a;
    CHECK(!wb_format_id(m, WB_ID_COLON_UPPER, s, sizeof s) && !strcmp(s, "02:AB:00:10:CD:01"));
    CHECK(!wb_format_id(m, WB_ID_COLON_LOWER, s, sizeof s) && !strcmp(s, "02:ab:00:10:cd:01"));
    CHECK(!wb_format_id(m, WB_ID_HEX_UPPER, s, sizeof s) && !strcmp(s, "02AB0010CD01"));
    CHECK(!wb_format_id(m, WB_ID_DECIMAL, s, sizeof s) && !strcmp(s, "2933463764225"));
    memcpy(&a, (const uint8_t[]){10, 1, 2, 37}, 4);
    wb_mask_ipv4(a, s, sizeof s);
    CHECK(!strcmp(s, "*.*.*.37"));
    wb_mask_name("Test iPhone", s, sizeof s);
    CHECK(!strcmp(s, "Tes..."));
    wb_mask_name("ab", s, sizeof s);
    CHECK(!strcmp(s, "a..."));
    CHECK(wb_status_code("HTTP/1.1 200 OK") == 200 && wb_status_code("RTSP/1.0 404") == 404);
    CHECK(wb_status_code("garbage") < 0 && wb_status_code("HTTP/1.1 x") < 0);
}

static void test_txt(void)
{
    wb_conf c;
    char err[200];
    uint8_t t[WB_TXT_MAX_BYTES];
    int n;
    const char *want;
    CHECK(load_str(&c, "name = C\ntxt.flags = -\ntxt.model = M1,1\ntxt.vv = 2\n", err, sizeof err) == 0);
    n = wb_build_txt(&c, "02:00:00:00:00:01", "11111111-2222-4333-8444-555555555555", NULL, t, sizeof t, err, sizeof err);
    want = "\x1a" "deviceid=02:00:00:00:00:01" "\x18" "features=0x44440B80,0x21" "\x0a" "model=M1,1"
           "\x0e" "srcvers=210.81" "\x27" "pi=11111111-2222-4333-8444-555555555555" "\x04" "vv=2";
    CHECK(n == (int)strlen(want) && !memcmp(t, want, (size_t)n));
    n = wb_build_txt(&c, "x", "y", "abcd", t, sizeof t, err, sizeof err);
    CHECK(n > 0 && memmem(t, (size_t)n, "\x07pk=abcd", 8) != NULL);
    CHECK(load_str(&c, "name = C\ntxt.deviceid = -\ntxt.features = -\ntxt.flags = -\ntxt.model = -\ntxt.srcvers = -\n"
                       "txt.pi = -\ntxt.pk = -\n", err, sizeof err) == 0);
    n = wb_build_txt(&c, "x", "y", "z", t, sizeof t, err, sizeof err);
    CHECK(n == 1 && t[0] == 0);
}

static void test_request(void)
{
    wb_conf c;
    char err[200], out[600];
    int n;
    const char *want = "GET /ctrl-int/1/connect HTTP/1.1\r\nHost: 10.1.2.37:49443\r\n"
                       "AirPlay-Receiver-Device-ID: 02:00:00:00:00:01\r\nContent-Length: 0\r\n\r\n";
    CHECK(load_str(&c, "name = C\n", err, sizeof err) == 0);
    n = wb_build_request(&c, "02:00:00:00:00:01", "10.1.2.37", 49443, out, sizeof out);
    CHECK(n == (int)strlen(want) && !strcmp(out, want));
    CHECK(load_str(&c, "name = C\nrequest_line = POST /x?id=%d RTSP/1.0\nheader.1 = -\nheader.3 = -\n"
                       "header.2 = X-Id: %d (100%%)\nheader.5 = CSeq: 1\n", err, sizeof err) == 0);
    n = wb_build_request(&c, "2933463764225", "h", 1, out, sizeof out);
    CHECK(n > 0 && !strcmp(out, "POST /x?id=2933463764225 RTSP/1.0\r\nX-Id: 2933463764225 (100%)\r\nCSeq: 1\r\n\r\n"));
    CHECK(load_str(&c, "name = C\nheader.4 = X: %q\n", err, sizeof err) == 0);
    CHECK(wb_build_request(&c, "d", "h", 1, out, sizeof out) < 0);
    CHECK(wb_build_request(&c, "d", "h", 1, out, 20) < 0);
}

static void test_files(void)
{
    char p[300], pi1[37], pi2[37], pk[65], err[200];
    path(p, sizeof p, "pi");
    unlink(p);
    CHECK(wb_pi_load(p, 0, pi1, err, sizeof err) < 0);
    CHECK(wb_pi_load(p, 1, pi1, err, sizeof err) == 0 && strlen(pi1) == 36 && pi1[14] == '4');
    CHECK(wb_pi_load(p, 1, pi2, err, sizeof err) == 0 && !strcmp(pi1, pi2));
    write_file(p, "not-a-uuid\n", 11);
    CHECK(wb_pi_load(p, 1, pi2, err, sizeof err) < 0);
    path(p, sizeof p, "pk");
    unlink(p);
    CHECK(wb_pk_load(p, pk, err, sizeof err) == 0);
    write_file(p, "00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff\n", 65);
    CHECK(wb_pk_load(p, pk, err, sizeof err) == 1 && !strcmp(pk, "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"));
    write_file(p, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10"
                  "\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f\x0a", 32);
    CHECK(wb_pk_load(p, pk, err, sizeof err) == 1 && !strncmp(pk, "0102", 4) && !strcmp(pk + 62, "0a"));
    write_file(p, "zz", 2);
    CHECK(wb_pk_load(p, pk, err, sizeof err) < 0);
}

static void test_log_cap(void)
{
    char p[300], old[310];
    struct stat a, b;
    int i;
    path(p, sizeof p, "cap.log");
    snprintf(old, sizeof old, "%s.old", p);
    unlink(p);
    unlink(old);
    CHECK(wb_log_open(p, 8, WB_LOG_FLOOR_KB) == 0); /* the host has 1024 KB free */
    for (i = 0; i < 2000; i++)
        wb_log("line %d with some padding text to fill the log quickly", i);
    wb_log_close();
    CHECK(!stat(p, &a) && !stat(old, &b));
    CHECK(a.st_size + b.st_size <= 8 * 1024);
    CHECK(wb_log_open(p, 4096, 0) == 0); /* capped at 128 KB */
    wb_log_close();
    /* review A-S8: the same line at most once per second, then one "repeated" summary (here at close) */
    unlink(p);
    unlink(old);
    CHECK(wb_log_open(p, 64, 0) == 0);
    for (i = 0; i < 300; i++)
        wb_log("withdrawn: receiver state is not listening");
    wb_log("another line");
    wb_log_close();
    {
        char buf[4096];
        FILE *f = fopen(p, "r");
        size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
        const char *q = buf;
        int k = 0;
        if (f)
            fclose(f);
        buf[n] = 0;
        while ((q = strstr(q, "withdrawn: receiver state")) != NULL) {
            k++;
            q++;
        }
        CHECK(k == 2 && strstr(buf, "last message repeated 299 times: withdrawn: receiver state is not listening") &&
              strstr(buf, "another line"));
    }
    /* free-space floor: below it (here an impossible floor) the daemon still opens its log but no line is written; the single
       directory level of the log is created */
    {
        char d[300], q[320];
        path(d, sizeof d, "logdir");
        snprintf(q, sizeof q, "%s/floor.log", d);
        unlink(q);
        rmdir(d);
        CHECK(wb_log_open(q, 32, 0x7fffffffu) == 0);
        for (i = 0; i < 500; i++)
            wb_log("below the floor %d with some padding text to pass the periodic check", i);
        wb_log_close();
        CHECK(!stat(q, &a) && a.st_size == 0);
        CHECK(wb_log_open(q, 32, WB_LOG_FLOOR_KB) == 0);
        wb_log("above the floor");
        wb_log_close();
        CHECK(!stat(q, &a) && a.st_size > 0);
        unlink(q);
        rmdir(d);
    }
}

static uint32_t ip(const char *s)
{
    struct in_addr a;
    inet_pton(AF_INET, s, &a);
    return a.s_addr;
}

static void test_target(void)
{
    uint32_t ia = ip("192.168.50.1"), im = ip("255.255.255.0");
    CHECK(wb_ctrl_target_refusal(ip("192.168.50.7"), ia, im, 49152) == NULL);
    CHECK(wb_ctrl_target_refusal(ip("169.254.10.2"), ia, im, 49152) == NULL);
    CHECK(wb_ctrl_target_refusal(ip("169.254.10.2"), 0, 0, 49152) == NULL); /* link-local needs no interface */
    CHECK(wb_ctrl_target_refusal(ip("192.168.51.7"), ia, im, 49152) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("192.168.50.7"), 0, 0, 49152) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("10.0.0.5"), ia, im, 49152) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("192.168.50.7"), ia, im, 0) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("127.0.0.1"), ip("127.0.0.1"), ip("255.0.0.0"), 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("127.9.9.9"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("0.1.2.3"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("0.0.0.0"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("224.0.0.251"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("239.255.255.250"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("255.255.255.255"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("192.168.50.255"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("192.168.50.1"), ia, im, 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("169.254.1.1"), ip("169.254.1.1"), ip("255.255.0.0"), 5000) != NULL);
    CHECK(wb_ctrl_target_refusal(ip("169.254.255.255"), ip("169.254.1.1"), ip("255.255.0.0"), 5000) != NULL);
}

static void test_rstate(void)
{
    char p[300], b[200];
    path(p, sizeof p, "rstate");
    unlink(p);
    CHECK(wb_rstate_read(p) == WB_RX_MISSING);
    snprintf(b, sizeof b, "v=1\nstate=listening\npid=%ld\naddr=10.1.2.1\nport=5000\n", (long)getpid());
    write_file(p, b, strlen(b));
    CHECK(wb_rstate_read(p) == WB_RX_LISTENING);
    snprintf(b, sizeof b, "v=1\nfuture=x\nstate=listening\npid=%ld\n", (long)getpid());
    write_file(p, b, strlen(b));
    CHECK(wb_rstate_read(p) == WB_RX_LISTENING);
    snprintf(b, sizeof b, "v=1\nstate=yielded\npid=%ld\n", (long)getpid());
    write_file(p, b, strlen(b));
    CHECK(wb_rstate_read(p) == WB_RX_YIELDED);
    write_file(p, "v=1\nstate=idle\npid=1\n", 22);
    CHECK(wb_rstate_read(p) == WB_RX_IDLE);
    write_file(p, "v=1\nstate=listening\npid=2147483646\n", 36);
    CHECK(wb_rstate_read(p) == WB_RX_DEAD);
    write_file(p, "v=2\nstate=listening\npid=1\n", 27);
    CHECK(wb_rstate_read(p) == WB_RX_INVALID);
    write_file(p, "v=1\nstate=bogus\npid=1\n", 23);
    CHECK(wb_rstate_read(p) == WB_RX_INVALID);
    write_file(p, "v=1\nstate=listening\n", 21);
    CHECK(wb_rstate_read(p) == WB_RX_DEAD); /* no pid */
    {
        char big[400];
        memset(big, 'a', sizeof big);
        memcpy(big, "v=1\nstate=idle\n", 16);
        big[sizeof big - 1] = '\n';
        write_file(p, big, sizeof big);
        CHECK(wb_rstate_read(p) == WB_RX_INVALID);
    }
}

/* a peer that sends one byte every 100 ms and never ends the line: the whole attempt must end near io_timeout_ms */
static void test_slow_peer(void)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    pid_t pid;
    char st[64], why[64];
    struct timespec a, b;
    long ms;
    int code;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    CHECK(!bind(ls, (struct sockaddr *)&sa, sizeof sa) && !listen(ls, 1) && !getsockname(ls, (struct sockaddr *)&sa, &sl));
    pid = fork();
    if (pid == 0) {
        int c = accept(ls, NULL, NULL), i;
        char buf[256];
        if (c < 0)
            _exit(1);
        if (recv(c, buf, sizeof buf, 0) < 0)
            _exit(1);
        for (i = 0; i < 60; i++) {
            if (send(c, "x", 1, 0) < 0)
                break;
            usleep(100000);
        }
        _exit(0);
    }
    close(ls);
    clock_gettime(CLOCK_MONOTONIC, &a);
    code = wb_ctrl_attempt(sa.sin_addr.s_addr, sa.sin_port, "GET / HTTP/1.1\r\n\r\n", 18, 1000, 700, st, sizeof st, why,
                           sizeof why);
    clock_gettime(CLOCK_MONOTONIC, &b);
    ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    CHECK(code < 0);
    CHECK(ms >= 600 && ms < 1100);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

int main(void)
{
    const char *base = getenv("TMPDIR");
    snprintf(tmpdir, sizeof tmpdir, "%s/wbunit.XXXXXX", base && *base ? base : "/tmp");
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    test_conf();
    test_ids_and_mask();
    test_txt();
    test_request();
    test_files();
    test_log_cap();
    test_target();
    test_rstate();
    test_slow_peer();
    {
        char cmd[300];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmpdir);
        if (system(cmd)) {
        }
    }
    printf("test_units: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}

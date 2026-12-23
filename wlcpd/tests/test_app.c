/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host tests of the settings app's daemon side in wlcpd (wlcp_app.h, hmi/APP-DESIGN.md 3.2 W1-W4): parsers by table, the forget
 * rules (2.6) by table, the policy truth table, the status state table, and the runtime against files in a temp directory (fake
 * clock passed in; a UDP socket stands in for airplayd's command port). Addresses and identifiers below are made up. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wl_file.h"
#include "../wlcp_app.h"
#include "../wlcp_conf.h"
#include "../wlcp_log.h"

static int g_fail, g_checks;
#define CHECK(c) \
    do { \
        g_checks++; \
        if (!(c)) { \
            g_fail++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        } \
    } while (0)

/* fsync of everything linked into this test, wl_file.c included (the executable's symbol comes before the C library's): counted */
static unsigned g_syncs;
int fsync(int fd)
{
    (void)fd;
    g_syncs++;
    return 0;
}

static char g_dir[128];
static const char *P(const char *name)
{
    static char b[8][300];
    static int i;
    i = (i + 1) & 7;
    snprintf(b[i], sizeof b[i], "%s/%s", g_dir, name);
    return b[i];
}
static void put(const char *path, const char *text)
{
    CHECK(wl_file_replace(path, text, strlen(text), 0644, WL_FILE_NOSYNC) == 0);
}
static char *slurp(const char *path)
{
    static char b[8][8192];
    static int i;
    FILE *f;
    size_t n;
    i = (i + 1) & 7;
    b[i][0] = 0;
    f = fopen(path, "rb");
    if (!f)
        return b[i];
    n = fread(b[i], 1, sizeof b[i] - 1, f);
    b[i][n] = 0;
    fclose(f);
    return b[i];
}
static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}
static int has(const char *path, const char *needle) { return strstr(slurp(path), needle) != NULL; }

/* ---------------------------------------------------------------- W1 settings */
static void test_settings(void)
{
    wlcp_settings s;
    char big[1100];
    printf("settings parser (W1)\n");
    CHECK(wlcp_settings_parse("v=1\n", 4, &s) == 0 && s.wireless == 1 && s.auto_connect == -1 && s.phones_default == 0 &&
          s.hotspot_start == 1 && s.seq == 0);
    {
        const char *t = "v=1\nseq=5\nwireless=off\nauto_connect=off\nphones=default\nhotspot_start=off\n";
        CHECK(wlcp_settings_parse(t, strlen(t), &s) == 0 && s.seq == 5 && !s.wireless && s.auto_connect == 0 && s.phones_default &&
              !s.hotspot_start);
    }
    {
        const char *t = "v=1\nseq=7\nauto_connect=on\nfuture_key=whatever\n\n";
        CHECK(wlcp_settings_parse(t, strlen(t), &s) == 0 && s.seq == 7 && s.auto_connect == 1 && s.wireless == 1);
        t = "v=1\r\nseq=7\r\nwireless=off\r\n"; /* LF only (the guard reads it the same way): a CR is damage */
        CHECK(wlcp_settings_parse(t, strlen(t), &s) == -1 && s.wireless == 1);
        t = "v=1\nwireless=off"; /* no LF after the last line: read */
        CHECK(wlcp_settings_parse(t, strlen(t), &s) == 0 && s.wireless == 0);
    }
    /* malformed: defaults */
    {
        static const char *const bad[] = {"", "seq=1\nv=1\n", "v=2\nwireless=off\n", "v=1\nwireless=maybe\n", "v=1\nphones=some\n",
                                          "v=1\nseq=x\n", "v=1\nnoequals\n", "v=1\n=on\n", "v=1\nv=1\n", "v=1\nwireless=Off\n",
                                          "v=1\nseq=1234567890\n", "v=1\nwireless=off\x01\n"};
        size_t i;
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            s.wireless = 0;
            CHECK(wlcp_settings_parse(bad[i], strlen(bad[i]), &s) == -1 && s.wireless == 1 && s.auto_connect == -1 && s.seq == 0);
        }
        CHECK(wlcp_settings_parse("v=1\nwireless=off\0\n", 17, &s) == -1); /* a NUL */
    }
    memset(big, '#', sizeof big);
    memcpy(big, "v=1\nwireless=off\nx=", 19);
    big[sizeof big - 1] = '\n';
    CHECK(wlcp_settings_parse(big, 1025, &s) == -1 && s.wireless == 1); /* above 1 KB */
    CHECK(wlcp_settings_parse(big, 1024, &s) == 0 && s.wireless == 0);  /* exactly 1 KB: read */
}

/* the fixtures shared with the guard's shell parser (test/test_wlcp.sh): both parsers must agree (review M1) */
static void test_settings_fixtures(void)
{
    const char *dir = getenv("WLCP_SETTINGS_FIXTURES");
    char path[400], line[200], name[64], kind[8], seq[16], wl[8], ac[8], hs[8], ph[16], buf[2100];
    FILE *e, *f;
    int nf = 0;
    printf("settings parser against the shared fixtures (test/fixtures/settings)\n");
    if (!dir)
        dir = "../test/fixtures/settings";
    snprintf(path, sizeof path, "%s/expect", dir);
    e = fopen(path, "r");
    CHECK(e != NULL);
    if (!e)
        return;
    while (fgets(line, sizeof line, e)) {
        wlcp_settings s;
        size_t n;
        int k, r;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        k = sscanf(line, "%63s %7s %15s %7s %7s %7s %15s", name, kind, seq, wl, ac, hs, ph);
        snprintf(path, sizeof path, "%s/%s", dir, name);
        f = fopen(path, "rb");
        CHECK(f != NULL);
        if (!f)
            continue;
        n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        nf++;
        r = wlcp_settings_parse(buf, n, &s);
        if (!strcmp(kind, "bad")) {
            if (r != -1)
                printf("  fixture %s: read as good\n", name);
            CHECK(r == -1 && s.wireless == 1 && s.auto_connect == -1 && s.seq == 0);
        } else {
            int ok = k == 7 && r == 0 && s.seq == strtoul(seq, NULL, 10) && s.wireless == !strcmp(wl, "on") &&
                     s.auto_connect == (!strcmp(ac, "-") ? -1 : !strcmp(ac, "on")) && s.hotspot_start == !strcmp(hs, "on") &&
                     s.phones_default == !strcmp(ph, "default");
            if (!ok)
                printf("  fixture %s: not as expected (r %d)\n", name, r);
            CHECK(ok);
        }
    }
    fclose(e);
    CHECK(nf >= 25);
}

/* ---------------------------------------------------------------- addresses, trusted list */
static void test_trusted(void)
{
    wlcp_trusted t;
    char o[18];
    printf("addresses and bt-trusted\n");
    CHECK(wlcp_bt_norm("aa:bb:cc:dd:ee:ff", o) == 0 && !strcmp(o, "AA:BB:CC:DD:EE:FF"));
    CHECK(wlcp_bt_norm("AA-BB-CC-00-11-22", o) == 0 && !strcmp(o, "AA:BB:CC:00:11:22"));
    CHECK(wlcp_bt_norm("aabbcc001122", o) == 0 && !strcmp(o, "AA:BB:CC:00:11:22"));
    CHECK(wlcp_bt_same("AA:BB:CC:00:11:22", "22:11:00:CC:BB:AA") && wlcp_bt_same("AA:BB:CC:00:11:22", "AA:BB:CC:00:11:22") &&
          !wlcp_bt_same("AA:BB:CC:00:11:22", "AA:BB:CC:00:11:23") && !wlcp_bt_same("", "") && !wlcp_bt_same(NULL, "AA:BB:CC:00:11:22"));
    CHECK(wlcp_bt_norm("aa:bb-cc:00:11:22", o) == -1 && wlcp_bt_norm("aa:bb:cc:00:11", o) == -1 && wlcp_bt_norm("-", o) == -1 &&
          wlcp_bt_norm("gg:bb:cc:00:11:22", o) == -1 && wlcp_bt_norm("", o) == -1);
    {
        const char *f = "v=1\nhmi=1000\nseq=3\ncomplete=1\ndefault=aa:aa:aa:aa:aa:01\nn=2\nt0=aa:aa:aa:aa:aa:01\nt1=AA:AA:AA:AA:AA:02\n";
        CHECK(wlcp_trusted_parse(f, strlen(f), &t) == 0 && t.n == 2 && t.complete && t.have_default && !strcmp(t.deflt, "AA:AA:AA:AA:AA:01") &&
              !strcmp(t.hmi, "1000") && t.seq == 3 && wlcp_trusted_confirmed(&t) && wlcp_trusted_has(&t, "AA:AA:AA:AA:AA:02") &&
              !wlcp_trusted_has(&t, "AA:AA:AA:AA:AA:03"));
    }
    {   /* the factory HMI may give the addresses in the other byte order: the list still shows the phone */
        const char *f = "v=1\nhmi=1000\nseq=4\ncomplete=1\ndefault=22:11:00:cc:bb:aa\nn=1\nt0=22:11:00:cc:bb:aa\n";
        CHECK(wlcp_trusted_parse(f, strlen(f), &t) == 0 && wlcp_trusted_has(&t, "AA:BB:CC:00:11:22") && !wlcp_trusted_has(&t, "AA:BB:CC:00:11:23"));
    }
    {
        const char *f = "v=1\nhmi=1000\nseq=3\ncomplete=0\ndefault=-\nn=1\nt0=aa:aa:aa:aa:aa:01\n";
        CHECK(wlcp_trusted_parse(f, strlen(f), &t) == 0 && !t.complete && !t.have_default && !wlcp_trusted_confirmed(&t));
    }
    {
        const char *f = "v=1\nhmi=1000\nseq=3\ncomplete=1\ndefault=-\nn=0\n";
        CHECK(wlcp_trusted_parse(f, strlen(f), &t) == 0 && t.n == 0 && !wlcp_trusted_confirmed(&t)); /* empty: never trusted */
    }
    {
        static const char *const bad[] = {
            "v=1\nhmi=1\nseq=1\ncomplete=1\nn=2\nt0=aa:aa:aa:aa:aa:01\n",                             /* t1 missing */
            "v=1\nhmi=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\nt1=aa:aa:aa:aa:aa:02\n",       /* t1 extra */
            "v=1\nhmi=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa\n",                                /* bad address */
            "v=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\n",                                    /* no hmi */
            "v=1\nhmi=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\n",                                    /* no seq */
            "v=1\nhmi=1\nseq=1\ncomplete=1\nt0=aa:aa:aa:aa:aa:01\n",                                  /* no n */
            "v=2\nhmi=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\n",                             /* version */
            "v=1\nhmi=1\nseq=1\ncomplete=yes\nn=1\nt0=aa:aa:aa:aa:aa:01\n",                           /* complete */
            "v=1\nhmi=1\nseq=1\ncomplete=1\nn=33\n",                                                  /* too many */
            "v=1\nhmi=1\nseq=1\ncomplete=1\ndefault=x\nn=1\nt0=aa:aa:aa:aa:aa:01\n",                  /* default */
            "v=1\nhmi=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\nt0=aa:aa:aa:aa:aa:02\n",       /* t0 twice */
        };
        size_t i;
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++)
            CHECK(wlcp_trusted_parse(bad[i], strlen(bad[i]), &t) == -1 && t.n == 0 && !t.complete);
    }
    {
        char big[2200];
        memset(big, '\n', sizeof big);
        memcpy(big, "v=1\nhmi=1\nseq=1\ncomplete=1\nn=1\nt0=aa:aa:aa:aa:aa:01\n", 50);
        CHECK(wlcp_trusted_parse(big, 2049, &t) == -1); /* above 2 KB */
    }
}

/* ---------------------------------------------------------------- phones file */
static void test_phones_file(void)
{
    wlcp_phones ph, back;
    char buf[WLCP_PHONES_FILE_MAX];
    int n;
    unsigned i;
    printf("phones file\n");
    memset(&ph, 0, sizeof ph);
    strcpy(ph.lhmi, "123");
    ph.lseq = 9;
    ph.n = 2;
    strcpy(ph.p[0].bt, "AA:AA:AA:AA:AA:01");
    strcpy(ph.p[0].peer, "3f2a");
    ph.p[0].miss = 2;
    strcpy(ph.p[0].miss0, "100");
    strcpy(ph.p[0].miss0boot, "5eed01");
    strcpy(ph.lboot, "5eed02");
    ph.p[0].listed = 1;
    strcpy(ph.p[1].bt, "AA:AA:AA:AA:AA:02");
    n = wlcp_phones_format(&ph, buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "v=1\nn=2\nlhmi=123\nlseq=9\nlboot=5eed02\n") == buf && strstr(buf, "p0.peer=3f2a\n") &&
          strstr(buf, "p1.peer=-\n") && strstr(buf, "p1.miss0=-\n") && strstr(buf, "p0.miss0boot=5eed01\n") && strstr(buf, "p1.miss0boot=-\n"));
    CHECK(wlcp_phones_parse(buf, (size_t)n, &back) == 0 && !memcmp(&back, &ph, sizeof ph));
    CHECK(wlcp_phones_format(&ph, buf, 40) == -1);
    {   /* a file of before the boot rule (no lboot, no miss0boot): read */
        const char *old = "v=1\nn=1\nlhmi=7\nlseq=2\np0.bt=AA:AA:AA:AA:AA:01\np0.peer=-\np0.miss=1\np0.miss0=7\np0.listed=1\n";
        CHECK(wlcp_phones_parse(old, strlen(old), &back) == 0 && back.n == 1 && !back.lboot[0] && !back.p[0].miss0boot[0] && back.p[0].miss == 1);
        old = "v=1\nn=0\nlhmi=-\nlseq=0\nlboot=XY\n";
        CHECK(wlcp_phones_parse(old, strlen(old), &back) == -1);
    }
    /* malformed: empty result */
    {
        static const char *const bad[] = {"v=1\nn=1\n", "v=1\nn=1\np0.bt=AA:AA:AA:AA:AA:01\n", "v=1\nn=1\np0.bt=x\np0.peer=-\n",
                                          "v=1\nn=1\np0.bt=AA:AA:AA:AA:AA:01\np0.peer=3F2A\n",
                                          "v=1\nn=1\np0.bt=AA:AA:AA:AA:AA:01\np0.peer=-\np1.bt=AA:AA:AA:AA:AA:02\n",
                                          "v=1\nn=2\np0.bt=AA:AA:AA:AA:AA:01\np0.peer=-\np1.bt=AA:AA:AA:AA:AA:01\np1.peer=-\n",
                                          "v=1\nn=17\n", "garbage"};
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++)
            CHECK(wlcp_phones_parse(bad[i], strlen(bad[i]), &back) == -1 && back.n == 0);
    }
}

/* ---------------------------------------------------------------- 2.6 forget rules */
static wlcp_trusted mklist(const char *hmi, unsigned long seq, int complete, const char *a, const char *b)
{
    wlcp_trusted t;
    memset(&t, 0, sizeof t);
    strcpy(t.hmi, hmi);
    t.seq = seq;
    t.complete = complete;
    if (a)
        strcpy(t.t[t.n++], a);
    if (b)
        strcpy(t.t[t.n++], b);
    return t;
}
#define A1 "AA:AA:AA:AA:AA:01"
#define A2 "AA:AA:AA:AA:AA:02"
#define A3 "AA:AA:AA:AA:AA:03"
#define PEER1 "1111"
#define PEER2 "2222"

static void ph_setup(wlcp_phones *ph)
{
    wlcp_trusted t = mklist("100", 1, 1, A1, A2);
    memset(ph, 0, sizeof *ph);
    strcpy(ph->boot, "b1");
    CHECK(wlcp_phones_seen(ph, A1, &t) == 1 && wlcp_phones_seen(ph, A2, &t) == 1);
    strcpy(ph->p[0].peer, PEER1);
    strcpy(ph->p[1].peer, PEER2);
    CHECK(wlcp_phones_count_list(ph, &t) == 1 && ph->p[0].listed && ph->p[1].listed);
}

static void test_forget_rules(void)
{
    wlcp_phones ph;
    wlcp_trusted t;
    wlcp_fg_action a;
    const char *busy[1];
    printf("automatic forget rules (2.6) with the unit-boot rule\n");
    /* unknown list: nothing ever counted */
    ph_setup(&ph);
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE && ph.p[0].miss == 0);
    /* partial list and empty list: no miss */
    t = mklist("100", 2, 0, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 0 && ph.p[0].miss == 0);
    t = mklist("100", 3, 1, NULL, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 0 && ph.p[0].miss == 0);
    /* no boot id: no list is counted at all */
    ph.boot[0] = 0;
    t = mklist("150", 1, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 0 && ph.p[0].miss == 0);
    /* 3 misses in one HMI start: not due */
    ph_setup(&ph);
    t = mklist("200", 1, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1);
    t = mklist("200", 2, 1, A2, A3);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1);
    t = mklist("200", 3, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1);
    CHECK(ph.p[0].miss == 3 && !strcmp(ph.p[0].miss0, "200") && !strcmp(ph.p[0].miss0boot, "b1") && !wlcp_phone_due(&ph, 0) &&
          ph.p[1].miss == 0 && !strcmp(ph.lboot, "b1"));
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    /* the same (hmi, seq) again, or an older seq: not counted */
    CHECK(wlcp_phones_count_list(&ph, &t) == 0 && ph.p[0].miss == 3);
    t = mklist("200", 2, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 0 && ph.p[0].miss == 3);
    /* review I2: more lists over more HMI starts, all in ONE unit boot: never due (the HMI writer alone cannot make a phone due) */
    t = mklist("300", 1, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1 && ph.p[0].miss == 4 && !wlcp_phone_due(&ph, 0));
    t = mklist("400", 1, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1 && ph.p[0].miss == 5 && !wlcp_phone_due(&ph, 0));
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    /* a new unit boot alone (no list in it yet): still not due */
    strcpy(ph.boot, "b2");
    CHECK(!wlcp_phone_due(&ph, 0));
    /* a list counted in the new boot: due -> forget */
    t = mklist("500", 1, 1, A2, NULL);
    CHECK(wlcp_phones_count_list(&ph, &t) == 1 && ph.p[0].miss == 6 && !strcmp(ph.p[0].miss0boot, "b1") && wlcp_phone_due(&ph, 0));
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_FORGET && !strcmp(a.peer, PEER1));
    /* rule 4: a link (either byte order), a session, the cable */
    busy[0] = A1;
    wlcp_forget_pick(&ph, busy, 1, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    busy[0] = "01:AA:AA:AA:AA:AA";
    wlcp_forget_pick(&ph, busy, 1, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    wlcp_forget_pick(&ph, NULL, 0, 1, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    wlcp_forget_pick(&ph, NULL, 0, 0, 1, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    /* 3 misses over 2 HMI starts in 2 boots (1 + 2) */
    ph_setup(&ph);
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("300", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(!wlcp_phone_due(&ph, 0));
    t = mklist("300", 2, 1, A2, A3);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 3 && wlcp_phone_due(&ph, 0));
    /* 2 boots but one HMI start (the HMI kept running over a short sleep of the unit? the HMI start must differ too) */
    ph_setup(&ph);
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("200", 2, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("200", 3, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 3 && !wlcp_phone_due(&ph, 0));
    /* reappear (in a list) resets */
    ph_setup(&ph);
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("300", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("300", 2, 1, A2, A3);
    wlcp_phones_count_list(&ph, &t);
    CHECK(wlcp_phone_due(&ph, 0));
    t = mklist("300", 3, 1, A1, A2);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 0 && !ph.p[0].miss0[0] && !ph.p[0].miss0boot[0] && !wlcp_phone_due(&ph, 0));
    /* reappear on a link resets */
    t = mklist("400", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 1);
    CHECK(wlcp_phones_seen(&ph, A1, &t) == 1 && ph.p[0].miss == 0 && !ph.p[0].miss0boot[0]);
    /* a file of before the boot rule (misses without miss0boot): the boot is taken from the next miss on, so it needs a list in
       another boot again */
    ph_setup(&ph);
    ph.p[0].miss = 3;
    strcpy(ph.p[0].miss0, "100");
    strcpy(ph.lhmi, "150");
    ph.lboot[0] = 0;
    CHECK(!wlcp_phone_due(&ph, 0));
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 4 && !strcmp(ph.p[0].miss0boot, "b1") && !wlcp_phone_due(&ph, 0));
    /* a phone never listed never misses */
    memset(&ph, 0, sizeof ph);
    strcpy(ph.boot, "b1");
    wlcp_phones_seen(&ph, A3, NULL);
    strcpy(ph.p[0].peer, PEER1);
    t = mklist("100", 1, 1, A1, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("200", 1, 1, A1, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("300", 1, 1, A1, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(ph.p[0].miss == 0 && !ph.p[0].listed && !wlcp_phone_due(&ph, 0));
    /* shared pairing (one Apple ID): only when every phone naming it is due */
    ph_setup(&ph);
    strcpy(ph.p[1].peer, PEER1);
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("300", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("300", 2, 1, A2, A3);
    wlcp_phones_count_list(&ph, &t);
    CHECK(wlcp_phone_due(&ph, 0) && !wlcp_phone_due(&ph, 1));
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    t = mklist("400", 1, 1, A3, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b3");
    t = mklist("500", 1, 1, A3, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("500", 2, 1, A3, NULL);
    wlcp_phones_count_list(&ph, &t);
    CHECK(wlcp_phone_due(&ph, 0) && wlcp_phone_due(&ph, 1));
    busy[0] = A2;
    wlcp_forget_pick(&ph, busy, 1, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE); /* the other phone of that pairing has a link */
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_FORGET && !strcmp(a.peer, PEER1));
    /* an entry without a pairing: dropped */
    ph_setup(&ph);
    ph.p[0].peer[0] = 0;
    t = mklist("200", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    strcpy(ph.boot, "b2");
    t = mklist("300", 1, 1, A2, NULL);
    wlcp_phones_count_list(&ph, &t);
    t = mklist("300", 2, 1, A2, A3);
    wlcp_phones_count_list(&ph, &t);
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_DROP && a.idx == 0);
    /* a full table: the oldest entry without a pairing is replaced; all with a pairing: nothing added */
    {
        unsigned i;
        char bt[18];
        memset(&ph, 0, sizeof ph);
        for (i = 0; i < WLCP_PHONES_MAX; i++) {
            snprintf(bt, sizeof bt, "AA:AA:AA:AA:BB:%02X", i);
            CHECK(wlcp_phones_seen(&ph, bt, NULL) == 1);
            if (i != 3)
                strcpy(ph.p[i].peer, "abcd");
        }
        CHECK(wlcp_phones_seen(&ph, A1, NULL) == 1 && ph.n == WLCP_PHONES_MAX && wlcp_phones_find(&ph, "AA:AA:AA:AA:BB:03") < 0 &&
              !strcmp(ph.p[ph.n - 1].bt, A1));
        strcpy(ph.p[ph.n - 1].peer, "abcd");
        CHECK(wlcp_phones_seen(&ph, A2, NULL) == -1 && wlcp_phones_find(&ph, A2) < 0);
    }
}

/* ---------------------------------------------------------------- W3 policy, W4 status */
/* ---------------------------------------------------------------- bt-deleted, pN.name, pN.del (immediate path) */
static void test_deleted_parse(void)
{
    wlcp_deleted d;
    wlcp_phones ph, back;
    wlcp_fg_action a;
    char buf[WLCP_PHONES_FILE_MAX], big[2100];
    const char *busy[1];
    int n;
    unsigned i;
    printf("bt-deleted parser, pN.del / pN.name, immediate forget rules\n");
    {
        const char *f = "v=1\nhmi=1000\nseq=2\nwhy=one\nn=1\nt0=aa-aa-aa-aa-aa-01\n";
        CHECK(wlcp_deleted_parse(f, strlen(f), &d) == 0 && d.why == WLCP_DEL_ONE && d.n == 1 && !strcmp(d.t[0], A1) &&
              !strcmp(d.hmi, "1000") && d.seq == 2);
        f = "v=1\nhmi=1000\nseq=3\nwhy=all\nn=2\nt0=" A1 "\nt1=020000000000\n";
        CHECK(wlcp_deleted_parse(f, strlen(f), &d) == 0 && d.why == WLCP_DEL_ALL && d.n == 2 && !strcmp(d.t[1], "02:00:00:00:00:00"));
        f = "v=1\nhmi=1000\nseq=4\nwhy=factory\nn=1\nt0=" A2 "\nextra=ignored\n";
        CHECK(wlcp_deleted_parse(f, strlen(f), &d) == 0 && d.why == WLCP_DEL_FACTORY);
    }
    {
        static const char *const bad[] = {
            "", "garbage", "v=2\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\n", "\nv=1\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\n",
            "v=1\nhmi=1\nseq=1\nwhy=one\nn=2\nt0=" A1 "\nt1=" A2 "\n",       /* one with two */
            "v=1\nhmi=1\nseq=1\nwhy=all\nn=0\n",                              /* empty */
            "v=1\nhmi=1\nseq=1\nwhy=all\nn=2\nt0=" A1 "\n",                   /* t1 missing */
            "v=1\nhmi=1\nseq=1\nwhy=all\nn=1\nt0=" A1 "\nt1=" A2 "\n",        /* t1 extra */
            "v=1\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=AA:AA:AA:AA:AA\n",           /* not an address */
            "v=1\nhmi=1\nseq=1\nwhy=some\nn=1\nt0=" A1 "\n",                  /* unknown why */
            "v=1\nhmi=1\nseq=1\nn=1\nt0=" A1 "\n",                            /* no why */
            "v=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\n",                          /* no hmi */
            "v=1\nhmi=1\nwhy=one\nn=1\nt0=" A1 "\n",                          /* no seq */
            "v=1\nhmi=x1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\n",                  /* hmi not digits */
            "v=1\nhmi=1\nseq=1\nseq=2\nwhy=one\nn=1\nt0=" A1 "\n",            /* a second seq */
            "v=1\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\nv=1\n",              /* a second v */
            "v=1\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\r\n",                 /* CR */
            "v=1\nhmi=1\nseq=1\nwhy=all\nn=33\n",                             /* too many */
        };
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++)
            CHECK(wlcp_deleted_parse(bad[i], strlen(bad[i]), &d) == -1 && d.n == 0 && !d.why);
        memset(big, 'x', sizeof big);
        memcpy(big, "v=1\nhmi=1\nseq=1\nwhy=one\nn=1\nt0=" A1 "\n#=", 48);
        CHECK(wlcp_deleted_parse(big, 2049, &d) == -1); /* above 2 KB */
    }
    /* (hmi, seq) handled once: a replayed or older seq of the same HMI start is not new, another start is */
    memset(&ph, 0, sizeof ph);
    {
        const char *f = "v=1\nhmi=1000\nseq=2\nwhy=one\nn=1\nt0=" A1 "\n";
        CHECK(wlcp_deleted_parse(f, strlen(f), &d) == 0 && wlcp_deleted_new(&ph, &d));
        wlcp_phones_mark_deleted(&ph, &d);
        CHECK(!wlcp_deleted_new(&ph, &d) && !strcmp(ph.dhmi, "1000") && ph.dseq == 2);
        d.seq = 1;
        CHECK(!wlcp_deleted_new(&ph, &d));
        d.seq = 3;
        CHECK(wlcp_deleted_new(&ph, &d));
        strcpy(d.hmi, "2000");
        d.seq = 1;
        CHECK(wlcp_deleted_new(&ph, &d));
        /* the RAM record (bt-deleted.done) is checked the same way */
        CHECK(!wlcp_deleted_new_vs(&d, "2000", 1) && wlcp_deleted_new_vs(&d, "2000", 0) && wlcp_deleted_new_vs(&d, "", 0));
        /* an HMI start older than another: numerically (any length), "" = unknown = never older */
        CHECK(wlcp_hmi_older("999", "1000") && !wlcp_hmi_older("1000", "999") && !wlcp_hmi_older("1000", "1000") &&
              wlcp_hmi_older("1764460000000", "1764460000001") && !wlcp_hmi_older("", "5") && !wlcp_hmi_older("5", "") &&
              wlcp_hmi_older("0009", "10"));
    }
    /* marking: either byte order, only listed phones */
    ph_setup(&ph);
    {
        const char *f = "v=1\nhmi=1000\nseq=2\nwhy=all\nn=2\nt0=02:AA:AA:AA:AA:AA\nt1=" A3 "\n"; /* phone 2 reversed, A3 unknown */
        CHECK(wlcp_deleted_parse(f, strlen(f), &d) == 0 && wlcp_phones_mark_deleted(&ph, &d) == 1 && !ph.p[0].del && ph.p[1].del);
        CHECK(wlcp_phones_mark_deleted(&ph, &d) == 0); /* already marked */
    }
    /* due at once (no misses, no boots); rule 4: never with a link, a session or the cable */
    CHECK(!wlcp_phone_due(&ph, 0) && wlcp_phone_due(&ph, 1) && ph.p[1].miss == 0);
    busy[0] = "02:AA:AA:AA:AA:AA";
    wlcp_forget_pick(&ph, busy, 1, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    wlcp_forget_pick(&ph, NULL, 0, 1, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    wlcp_forget_pick(&ph, NULL, 0, 0, 1, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_FORGET && !strcmp(a.peer, PEER2));
    /* rule 5: a shared pairing goes only when every phone naming it is deleted */
    strcpy(ph.p[0].peer, PEER2);
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_NONE);
    ph.p[0].del = 1;
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_FORGET && !strcmp(a.peer, PEER2));
    /* without a pairing: the entry is dropped */
    ph.p[0].peer[0] = 0;
    ph.p[1].del = 0;
    wlcp_forget_pick(&ph, NULL, 0, 0, 0, &a);
    CHECK(a.kind == WLCP_FG_DROP && a.idx == 0);

    /* the phones file with del, name, dhmi: round trip; files without them read; a bad name is dropped, not the file */
    ph_setup(&ph);
    ph.p[0].del = 1;
    strcpy(ph.p[0].name, "Jan%E2%80%99s%20iPhone");
    strcpy(ph.dhmi, "1000");
    ph.dseq = 7;
    ph.fall = 1;
    n = wlcp_phones_format(&ph, buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "dhmi=1000\ndseq=7\nfall=1\n") && strstr(buf, "p0.listed=1\np0.del=1\np0.name=Jan%E2%80%99s%20iPhone\np1.bt=") &&
          !strstr(buf, "p1.del") && !strstr(buf, "p1.name"));
    memset(ph.boot, 0, sizeof ph.boot); /* runtime only */
    CHECK(wlcp_phones_parse(buf, (size_t)n, &back) == 0 && !memcmp(&back, &ph, sizeof ph));
    {
        const char *f = "v=1\nn=1\nlhmi=-\nlseq=0\np0.bt=" A1 "\np0.peer=-\np0.name=bad name\n";
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == 0 && back.n == 1 && !back.p[0].name[0] && !back.p[0].del && !back.dhmi[0]);
        f = "v=1\nn=1\nlhmi=-\nlseq=0\np0.bt=" A1 "\np0.peer=-\np0.name=123456789012345678901234567890123\n"; /* 33 bytes */
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == 0 && !back.p[0].name[0]);
        f = "v=1\nn=1\nlhmi=-\nlseq=0\np0.bt=" A1 "\np0.peer=-\np0.name=ab%4\n"; /* a cut escape */
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == 0 && !back.p[0].name[0]);
        f = "v=1\nn=1\nlhmi=-\nlseq=0\np0.bt=" A1 "\np0.peer=-\np0.del=2\n";
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == -1);
        f = "v=1\nn=0\nlhmi=-\nlseq=0\ndhmi=x\n";
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == -1);
        f = "v=1\nn=0\nlhmi=-\nlseq=0\nfall=2\n";
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == -1);
        f = "v=1\nn=0\nlhmi=-\nlseq=0\n";
        CHECK(wlcp_phones_parse(f, strlen(f), &back) == 0 && !back.fall);
    }
    /* 16 phones with the longest pairings: the names are left out when only that keeps the file within 4 KB */
    memset(&ph, 0, sizeof ph);
    ph.n = WLCP_PHONES_MAX;
    for (i = 0; i < WLCP_PHONES_MAX; i++) {
        snprintf(ph.p[i].bt, sizeof ph.p[i].bt, "AA:AA:AA:AA:AA:%02X", i);
        memset(ph.p[i].peer, 'a', 72);
        ph.p[i].peer[72] = 0;
        strcpy(ph.p[i].name, "12345678901234567890123456789012");
        strcpy(ph.p[i].miss0, "1764460000000");
    }
    n = wlcp_phones_format(&ph, buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "p15.name=") != NULL);
    for (i = 0; i < WLCP_PHONES_MAX; i++) {
        memset(ph.p[i].peer, 'a', 128);
        ph.p[i].peer[128] = 0;
    }
    n = wlcp_phones_format(&ph, buf, sizeof buf);
    CHECK(n < 0 || !strstr(buf, ".name="));
}

static void test_policy_status(void)
{
    wlcp_settings s;
    wlcp_status_in in;
    wlcp_status_out o;
    char enc[64];
    printf("policy truth table (W3), status state table (W4)\n");
    wlcp_settings_defaults(&s);
    CHECK(wlcp_policy_allows(&s, NULL, "") == WLCP_POL_ALLOW && wlcp_policy_allows(&s, A1, A2) == WLCP_POL_ALLOW);
    s.wireless = 0;
    CHECK(wlcp_policy_allows(&s, NULL, A1) == WLCP_POL_REFUSE && wlcp_policy_allows(&s, A1, A1) == WLCP_POL_REFUSE);
    s.wireless = 1;
    s.phones_default = 1;
    CHECK(wlcp_policy_allows(&s, NULL, A1) == WLCP_POL_ALLOW_NO_DEFAULT && wlcp_policy_allows(&s, "", A1) == WLCP_POL_ALLOW_NO_DEFAULT);
    CHECK(wlcp_policy_allows(&s, A1, A1) == WLCP_POL_ALLOW && wlcp_policy_allows(&s, A1, A2) == WLCP_POL_REFUSE &&
          wlcp_policy_allows(&s, A1, "") == WLCP_POL_UNKNOWN && wlcp_policy_allows(&s, A1, NULL) == WLCP_POL_UNKNOWN);
    CHECK(wlcp_policy_allows(&s, A1, "01:AA:AA:AA:AA:AA") == WLCP_POL_ALLOW); /* the other byte order */
    /* the default phone counts only when seen on our own link (review I1) */
    {
        wlcp_phones ph;
        char d[18];
        const char *links[2] = {NULL, A3};
        memset(&ph, 0, sizeof ph);
        CHECK(!wlcp_default_verify(&ph, A1, NULL, 0, d) && !d[0]);
        CHECK(!wlcp_default_verify(&ph, A1, links, 2, d));
        CHECK(!wlcp_default_verify(&ph, NULL, links, 2, d) && !wlcp_default_verify(&ph, "", links, 2, d));
        wlcp_phones_seen(&ph, A2, NULL);
        CHECK(!wlcp_default_verify(&ph, A1, links, 2, d));
        wlcp_phones_seen(&ph, A1, NULL);
        CHECK(wlcp_default_verify(&ph, A1, NULL, 0, d) && !strcmp(d, A1));
        CHECK(wlcp_default_verify(&ph, "01:AA:AA:AA:AA:AA", NULL, 0, d) && !strcmp(d, A1)); /* reported reversed: our form */
        memset(&ph, 0, sizeof ph);
        CHECK(wlcp_default_verify(&ph, "03:AA:AA:AA:AA:AA", links, 2, d) && !strcmp(d, A3)); /* on a link now */
    }
#define ST(st, er) (wlcp_status_state(&in, &o), !strcmp(o.state, st) && !strcmp(o.err, er))
    memset(&in, 0, sizeof in);
    CHECK(ST("waiting", "-"));
    in.rx = WLCP_RX_LISTENING;
    CHECK(ST("waiting", "-"));
    in.bt_link = 1;
    CHECK(ST("connecting", "-"));
    in.bt_link = 0;
    in.bt_recent = 1;
    CHECK(ST("connecting", "-"));
    in.sess = 1;
    CHECK(ST("connecting", "-"));
    in.sess = 2;
    CHECK(ST("connected", "-"));
    in.event_err = "E_POLICY";
    CHECK(ST("connected", "-"));
    in.sess = 0;
    in.bt_recent = 0;
    CHECK(ST("waiting", "E_POLICY"));
    in.no_default = 1;
    in.event_err = NULL;
    CHECK(ST("waiting", "E_NO_DEFAULT"));
    in.rx = WLCP_RX_IDLE;
    CHECK(ST("waiting", "E_NO_HOTSPOT"));
    in.settings_bad = 1;
    CHECK(ST("waiting", "E_SETTINGS"));
    in.settings_bad = 0;
    in.rx = WLCP_RX_YIELDED;
    in.sess = 2;
    CHECK(ST("cable", "E_NO_DEFAULT"));
    in.guard_err = "E_LATCHED";
    CHECK(ST("off", "E_LATCHED"));
    in.wireless_off = 1;
    CHECK(ST("off", "-"));
    in.wireless_off = 0;
    in.guard_err = NULL;
    in.rx_disabled = 1;
    CHECK(ST("off", "-"));
    in.settings_bad = 1;
    CHECK(ST("off", "E_SETTINGS"));
    wlcp_pct_encode("Jan's iPhone", enc, sizeof enc);
    CHECK(!strcmp(enc, "Jan%27s%20iPhone"));
    wlcp_pct_encode("", enc, sizeof enc);
    CHECK(!strcmp(enc, "-"));
    wlcp_pct_encode("\xc5\x81ukasz", enc, 8);
    CHECK(!strcmp(enc, "%C5%81u")); /* whole escapes only */
}

/* ---------------------------------------------------------------- runtime */
static wlcp_conf g_c;
static uint32_t g_t;

static void conf_init(unsigned ctl_port)
{
    char err[100], port[16];
    wlcp_conf_defaults(&g_c);
    snprintf(port, sizeof port, "%u", ctl_port);
    CHECK(wlcp_conf_set(&g_c, "app_persist_dir", P("persist"), err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&g_c, "app_ram_dir", P("ram"), err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&g_c, "app_ctl_port", port, err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&g_c, "bt_phone_path", P("ram/bt-phone"), err, sizeof err) == 0);
}
static void clean(void)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf %s/persist %s/ram && mkdir -p %s/persist %s/ram/hmi", g_dir, g_dir, g_dir, g_dir);
    CHECK(system(cmd) == 0);
}
static void bt_phone(const char *bt, uint32_t ts)
{
    char b[200];
    snprintf(b, sizeof b, "v=1 bt=%s id=- ts_ms=%lu\n", bt, (unsigned long)ts);
    put(P("ram/bt-phone"), b);
}
static void trusted(const char *hmi, unsigned seq, const char *dflt, const char *a, const char *b)
{
    char t[400];
    int n = snprintf(t, sizeof t, "v=1\nhmi=%s\nseq=%u\ncomplete=1\ndefault=%s\nn=%d\n", hmi, seq, dflt, (a != NULL) + (b != NULL));
    if (a)
        n += snprintf(t + n, sizeof t - (size_t)n, "t0=%s\n", a);
    if (b)
        n += snprintf(t + n, sizeof t - (size_t)n, "t%d=%s\n", a ? 1 : 0, b);
    put(P("ram/bt-trusted"), t);
}
static void rx(const char *state)
{
    char b[100];
    snprintf(b, sizeof b, "v=1\nstate=%s\npid=%ld\nport=5000\n", state, (long)getpid());
    put(P("ram/receiver-state"), b);
}
/* the guard's app-state (pid: a live process, this test) */
static void appstate_pid(long pid, const char *wl, const char *rxs, const char *settings, const char *sig)
{
    char b[300];
    snprintf(b, sizeof b, "v=1\npid=%ld\nwireless=%s\nreceiver=%s\nsettings=%s\nsig=%s\n", pid, wl, rxs, settings, sig);
    put(P("ram/app-state"), b);
}
static void appstate(const char *wl, const char *rxs, const char *settings, const char *sig)
{
    appstate_pid((long)getpid(), wl, rxs, settings, sig);
}
/* airplayd runs (its pid file names a live process) or not */
static void ap_up(int on)
{
    char b[40];
    if (!on) {
        unlink(P("ram/airplayd.pid"));
        return;
    }
    snprintf(b, sizeof b, "%ld\n", (long)getpid());
    put(P("ram/airplayd.pid"), b);
}
static void tick(wlcp_app *a, const wlcp_app_live *l)
{
    g_t += 1000;
    wlcp_app_tick(a, g_t, l);
}
/* a new unit boot: the RAM boot id is gone, wlcpd starts again */
static void new_boot(wlcp_app *a)
{
    wlcp_app_stop(a);
    unlink(P("ram/boot-id"));
    wlcp_app_init(a, &g_c);
}
static const char *stv(const char *key)
{
    static char v[200];
    char *s = slurp(P("ram/status")), *p;
    char k[40];
    snprintf(k, sizeof k, "\n%s=", key);
    p = strstr(s, k);
    v[0] = 0;
    if (p) {
        p += strlen(k);
        snprintf(v, sizeof v, "%.*s", (int)strcspn(p, "\n"), p);
    }
    return v;
}
/* lines of the test log that hold needle */
static int count_log(const char *needle)
{
    char line[600];
    int n = 0;
    FILE *f = fopen(P("app.log"), "r");
    if (!f)
        return 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, needle))
            n++;
    fclose(f);
    return n;
}

/* Default off: no settings, no bt-trusted -> every phone allowed, no policy / phones / pending file; the status file only. With the
   guard's app-state: no flash I/O at all in the loop (review I4c); without it: one look every 30 s */
static void test_default_off(void)
{
    wlcp_app a;
    wlcp_app_live live = {1, A1, 0};
    unsigned long hb;
    int i;
    printf("runtime: default off (no settings, no bt-trusted), flash I/O of the loop\n");
    clean();
    conf_init(0);
    g_t = 5000;
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    CHECK(a.persist_io == 0 && a.boot[0] && has(P("ram/boot-id"), a.boot));
    bt_phone(A1, g_t + 1000);
    rx("listening");
    tick(&a, &live);
    CHECK(wlcp_app_policy(&a, A1, g_t) == 1 && wlcp_app_policy(&a, A2, g_t) == 1 && wlcp_app_policy(&a, "", g_t) == 1);
    CHECK(!exists(P("persist/phones")) && !exists(P("ram/policy")) && !exists(P("persist/forget.pending")) &&
          !exists(P("persist/settings")));
    CHECK(!strcmp(stv("writer"), "wlcpd") && !strcmp(stv("state"), "connecting") && !strcmp(stv("applied"), "0") &&
          !strcmp(stv("err"), "-") && !strcmp(stv("ver"), WLCPD_VERSION) && has(P("ram/status"), "v=1\n"));
    hb = strtoul(stv("hb"), NULL, 10);
    wlcp_app_tick(&a, g_t + 300, &live); /* within the second: nothing */
    CHECK(strtoul(stv("hb"), NULL, 10) == hb);
    tick(&a, &live);
    CHECK(strtoul(stv("hb"), NULL, 10) == hb + 1);
    live.bt_link = 0;
    unlink(P("ram/bt-phone"));
    tick(&a, &live);
    CHECK(!strcmp(stv("state"), "waiting") && !exists(P("persist/phones")));
    /* review I4c: 90 rounds with links, sessions, a link being set up: no stat, open or unlink on the flash directory */
    for (i = 0; i < 90; i++) {
        live.bt_link = i % 3 != 0;
        live.setup_busy = i % 5 == 0;
        if (i % 7 == 0)
            bt_phone(A2, g_t + 1000);
        if (i == 40)
            put(P("ram/hmi/session"), "v=1\nstate=up\nname=X\n");
        if (i == 60)
            unlink(P("ram/hmi/session"));
        tick(&a, &live);
    }
    CHECK(a.persist_io == 0 && !strcmp(stv("state"), "connecting"));
    /* the same without a live guard (app-state gone): one look every 30 s (RECEIVER_DISABLED and the settings' stat) */
    unlink(P("ram/app-state"));
    a.persist_io = 0;
    for (i = 0; i < 90; i++)
        tick(&a, &live);
    CHECK(a.persist_io >= 4 && a.persist_io <= 8);
    /* the app layer switched off altogether (app_ram_dir empty): nothing at all */
    {
        char err[80];
        wlcp_app b;
        CHECK(wlcp_conf_set(&g_c, "app_ram_dir", "", err, sizeof err) == 0);
        wlcp_app_init(&b, &g_c);
        CHECK(!b.on && wlcp_app_policy(&b, A2, g_t) == 1);
    }
    wlcp_app_stop(&a);
    CHECK(!exists(P("ram/status")));
}

/* W1: settings re-read when the guard's app-state says they changed; damaged file; applied seq; RECEIVER_DISABLED from app-state */
static void test_settings_runtime(void)
{
    wlcp_app a;
    char big[1200];
    unsigned long io;
    printf("runtime: settings re-read through app-state (W1, I4a), status off (W4)\n");
    clean();
    conf_init(0);
    g_t = 10000;
    rx("listening");
    put(P("persist/settings"), "v=1\nseq=4\nwireless=off\n");
    appstate("off", "on", "ok", "4/off/-/on/all/24");
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "off") && !strcmp(stv("applied"), "4") && wlcp_app_policy(&a, A1, g_t) == 0);
    /* the file changes, the guard's signature too: read in the same second */
    put(P("persist/settings"), "v=1\nseq=5\nwireless=on\nphones=all\n");
    appstate("on", "on", "ok", "5/on/-/on/all/34");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "waiting") && !strcmp(stv("applied"), "5"));
    /* unchanged signature: no flash read for 29 s, then one (every 30 s while the file exists) */
    io = a.persist_io;
    put(P("persist/settings"), "v=1\nseq=6\nwireless=on\nphones=all\n"); /* changed behind the guard's back */
    {
        int i;
        for (i = 0; i < 28; i++)
            tick(&a, NULL);
    }
    CHECK(a.persist_io == io && !strcmp(stv("applied"), "5"));
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(a.persist_io == io + 1 && !strcmp(stv("applied"), "6"));
    /* damaged: defaults + E_SETTINGS, applied 0 */
    put(P("persist/settings"), "v=1\nseq=7\nwireless=nope\n");
    appstate("on", "on", "bad", "-/on/-/on/all/26");
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_SETTINGS") && !strcmp(stv("applied"), "0") && !strcmp(stv("state"), "waiting"));
    memset(big, 'x', sizeof big);
    memcpy(big, "v=1\nseq=8\nwireless=off\nz=", 25);
    big[sizeof big - 1] = '\n';
    CHECK(wl_file_replace(P("persist/settings"), big, sizeof big, 0644, WL_FILE_NOSYNC) == 0);
    appstate("on", "on", "bad", "-/on/-/on/all/1200");
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_SETTINGS") && !strcmp(stv("state"), "waiting")); /* oversize: refused, not wireless=off */
    unlink(P("persist/settings"));
    appstate("on", "on", "absent", "-");
    io = a.persist_io;
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "-") && !strcmp(stv("applied"), "0") && a.persist_io == io);
    /* the receiver switched off by GEM: from app-state (no look at the flash), cable, session, errors of the others */
    put(P("persist/RECEIVER_DISABLED"), "");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "waiting")); /* the marker alone is not looked at while the guard reports */
    appstate("on", "off", "absent", "-");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "off"));
    unlink(P("persist/RECEIVER_DISABLED"));
    appstate("on", "on", "absent", "-");
    rx("yielded");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "cable"));
    rx("idle");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "waiting") && !strcmp(stv("err"), "E_NO_HOTSPOT"));
    rx("listening");
    put(P("ram/hmi/session"), "v=1\nid=7\nstate=up\nname=Jan's iPhone\nbt=\nroute=b\n");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "connected") && !strcmp(stv("name"), "Jan%27s%20iPhone"));
    put(P("ram/hmi/session"), "v=1\nid=7\nstate=offered\nname=X\n");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "connecting"));
    unlink(P("ram/hmi/session"));
    put(P("ram/airplayd.err"), "v=1\ncode=E_PAIR_REFUSED\nts_ms=1234\ndetail=window\n");
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_PAIR_REFUSED") && !strcmp(stv("err_ts_ms"), "1234") && !strcmp(stv("name"), "-"));
    put(P("ram/wlcp-guard.err"), "v=1\ncode=E_LATCHED\nts_ms=0\ndetail=airplayd\n");
    tick(&a, NULL);
    CHECK(!strcmp(stv("state"), "off") && !strcmp(stv("err"), "E_LATCHED"));
    unlink(P("ram/wlcp-guard.err"));
    unlink(P("ram/airplayd.err"));
    wlcp_app_note(&a, "E_AUTH", g_t);
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_AUTH"));
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=X\n");
    tick(&a, NULL);
    unlink(P("ram/hmi/session"));
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "-")); /* a session that came up cleared the event error */
    wlcp_app_stop(&a);
}

/* without a live guard: the settings and RECEIVER_DISABLED are looked at every 30 s (inode, size, mtime, ctime) and read again
   every 60 s; an app-state of a dead guard is not believed */
static void test_settings_fallback(void)
{
    wlcp_app a;
    pid_t dead;
    int i;
    struct stat st;
    struct timeval tv[2];
    printf("runtime: settings without a live guard (every 30 s; ctime; app-state of a dead guard ignored)\n");
    clean();
    conf_init(0);
    g_t = 50000;
    rx("listening");
    dead = fork();
    if (dead == 0)
        _exit(0);
    waitpid(dead, NULL, 0);
    appstate_pid((long)dead, "on", "on", "absent", "-"); /* says "no file", but its guard is gone */
    put(P("persist/settings"), "v=1\nseq=1\nwireless=off\n");
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    CHECK(!a.as_ok && !strcmp(stv("state"), "off") && !strcmp(stv("applied"), "1"));
    put(P("persist/settings"), "v=1\nseq=2\nwireless=on\n");
    put(P("persist/RECEIVER_DISABLED"), "");
    for (i = 0; i < 28; i++)
        tick(&a, NULL);
    CHECK(!strcmp(stv("applied"), "1")); /* not looked at yet */
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!strcmp(stv("applied"), "2") && !strcmp(stv("state"), "off")); /* RECEIVER_DISABLED seen with it */
    unlink(P("persist/RECEIVER_DISABLED"));
    /* same size, mtime set back: the ctime still shows the change (review M2) */
    stat(P("persist/settings"), &st);
    {
        FILE *f = fopen(P("persist/settings"), "r+");
        CHECK(f != NULL);
        if (f) {
            fputs("v=1\nseq=3\nwireless=on\n", f);
            fclose(f);
        }
    }
    tv[0].tv_sec = tv[1].tv_sec = st.st_mtime;
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(P("persist/settings"), tv);
    sleep(1); /* a ctime of its own second */
    {
        FILE *f = fopen(P("persist/settings"), "r+");
        if (f) {
            fputs("v=1\nseq=4\nwireless=on\n", f);
            fclose(f);
        }
    }
    utimes(P("persist/settings"), tv);
    for (i = 0; i < 31; i++)
        tick(&a, NULL);
    CHECK(!strcmp(stv("applied"), "4") && !strcmp(stv("state"), "waiting"));
    wlcp_app_stop(&a);
}

/* review I1: Phones = default phone only refuses only when the default phone was seen on our own link and the phone's address is
   known; addresses in either byte order */
static void test_policy_runtime(void)
{
    wlcp_app a;
    printf("runtime: policy fails open unless the default phone is verified (I1)\n");
    clean();
    conf_init(0);
    g_t = 70000;
    rx("listening");
    put(P("persist/settings"), "v=1\nseq=5\nphones=default\n");
    appstate("on", "on", "ok", "5/on/-/on/default/24");
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_NO_DEFAULT") && strtoull(stv("err_ts_ms"), NULL, 10) > 0 &&
          strtoull(stv("now_ms"), NULL, 10) >= strtoull(stv("err_ts_ms"), NULL, 10));
    CHECK(wlcp_app_policy(&a, A2, g_t) == 1 && wlcp_app_policy(&a, "", g_t) == 1 && !exists(P("ram/policy"))); /* no default */
    /* the HMI names a default phone that was never on our link: still everybody (it may be in another byte order, or wrong) */
    trusted("1000", 1, A1, A1, A2);
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_NO_DEFAULT") && !exists(P("ram/policy")) && wlcp_app_policy(&a, A2, g_t) == 1 &&
          wlcp_app_policy(&a, "", g_t) == 1);
    /* the default phone itself asks: allowed (it verifies itself) */
    CHECK(wlcp_app_policy(&a, A1, g_t) == 1);
    /* seen on our link (bt-phone): verified -> the policy file, others refused, an unknown address held (2) */
    bt_phone(A1, g_t + 1000);
    tick(&a, NULL);
    CHECK(has(P("ram/policy"), "v=1\nallow=AA:AA:AA:AA:AA:01\n") && has(P("persist/phones"), "p0.bt=AA:AA:AA:AA:AA:01\n"));
    unlink(P("ram/bt-phone"));
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "-") && exists(P("ram/policy"))); /* kept: the phones map holds it */
    CHECK(wlcp_app_policy(&a, A1, g_t) == 1 && wlcp_app_policy(&a, "aa:aa:aa:aa:aa:01", g_t) == 1 &&
          wlcp_app_policy(&a, "01:AA:AA:AA:AA:AA", g_t) == 1 && wlcp_app_policy(&a, A2, g_t) == 0 && wlcp_app_policy(&a, "", g_t) == 2);
    tick(&a, NULL);
    CHECK(!strcmp(stv("err"), "E_POLICY"));
    /* the HMI reports the default in the other byte order: the same phone, the policy file in our form */
    trusted("1000", 2, "01:AA:AA:AA:AA:AA", A1, A2);
    tick(&a, NULL);
    CHECK(has(P("ram/policy"), "allow=AA:AA:AA:AA:AA:01\n") && wlcp_app_policy(&a, A2, g_t) == 0 && wlcp_app_policy(&a, A1, g_t) == 1);
    /* another default phone, never on our link: open again, the policy file goes */
    trusted("1000", 3, A3, A1, A3);
    tick(&a, NULL);
    CHECK(!exists(P("ram/policy")) && wlcp_app_policy(&a, A2, g_t) == 1 && !strcmp(stv("err"), "E_NO_DEFAULT"));
    trusted("1000", 4, A1, A1, A3);
    tick(&a, NULL);
    put(P("persist/settings"), "v=1\nseq=6\nphones=all\n");
    appstate("on", "on", "ok", "6/on/-/on/all/22");
    tick(&a, NULL);
    CHECK(!exists(P("ram/policy")) && wlcp_app_policy(&a, A2, g_t) == 1 && !strcmp(stv("err"), "-"));
    wlcp_app_stop(&a);
    CHECK(!exists(P("ram/policy")));
}

/* review M3: a bt-trusted that cannot be read keeps the last list and is read again; one INFO line per new (hmi, seq) */
static void test_trusted_runtime(void)
{
    wlcp_app a;
    int n0 = count_log("bt-trusted: hmi 4242 seq 1,");
    printf("runtime: bt-trusted read errors and log lines (M3)\n");
    clean();
    conf_init(0);
    g_t = 80000;
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("4242", 1, A1, A1, NULL);
    tick(&a, NULL);
    CHECK(a.tr_ok && count_log("bt-trusted: hmi 4242 seq 1,") == n0 + 1);
    trusted("4242", 1, A1, A1, NULL); /* rewritten, the same list */
    tick(&a, NULL);
    CHECK(a.tr_ok && count_log("bt-trusted: hmi 4242 seq 1,") == n0 + 1);
    chmod(P("ram/bt-trusted"), 0);
    if (access(P("ram/bt-trusted"), R_OK) != 0) { /* (as root it stays readable: skipped) */
        tick(&a, NULL);
        CHECK(a.tr_ok && a.tr.n == 1); /* a read error keeps the last list */
        chmod(P("ram/bt-trusted"), 0644);
        tick(&a, NULL);
        CHECK(a.tr_ok && count_log("bt-trusted: hmi 4242 seq 1,") == n0 + 1);
    }
    chmod(P("ram/bt-trusted"), 0644);
    trusted("4242", 2, A1, A1, NULL);
    tick(&a, NULL);
    CHECK(count_log("bt-trusted: hmi 4242 seq 2,") >= 1);
    wlcp_app_stop(&a);
}

/* review M4: a peer-seen is mapped only while its phone has a link, or when the same mapping comes twice */
static void test_peer_seen_mapping(void)
{
    wlcp_app a;
    wlcp_app_live live = {0, "", 0};
    printf("runtime: peer-seen mapping only with the phone's link or seen twice (M4)\n");
    clean();
    conf_init(0);
    g_t = 90000;
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("1000", 1, A1, A1, A2);
    bt_phone(A1, g_t + 1000);
    tick(&a, NULL);
    bt_phone(A2, g_t + 1000);
    tick(&a, NULL);
    unlink(P("ram/bt-phone"));
    tick(&a, NULL);
    CHECK(a.ph.n == 2);
    /* A1 has no link now: once is not enough */
    put(P("ram/peer-seen"), "v=1\npeer=" PEER1 "\nbt=" A1 "\nname=X\nts_ms=10\n");
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), PEER1));
    put(P("ram/peer-seen"), "v=1\npeer=" PEER1 "\nbt=" A1 "\nname=X\nts_ms=10\n"); /* the same event again (same ts) */
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), PEER1));
    put(P("ram/peer-seen"), "v=1\npeer=" PEER1 "\nbt=" A1 "\nname=X\nts_ms=11\n"); /* a second session: mapped */
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.peer=" PEER1 "\n"));
    /* with the live link of that phone (in the other byte order from airplayd): at once */
    live.bt_link = 1;
    live.bt = A2;
    put(P("ram/peer-seen"), "v=1\npeer=" PEER2 "\nbt=02:AA:AA:AA:AA:AA\nname=Y\nts_ms=12\n");
    tick(&a, &live);
    CHECK(has(P("persist/phones"), "p1.bt=AA:AA:AA:AA:AA:02\np1.peer=" PEER2 "\n"));
    /* a different pairing named once for A1 without its link: the old mapping stays */
    live.bt_link = 0;
    put(P("ram/peer-seen"), "v=1\npeer=5555\nbt=" A1 "\nname=Z\nts_ms=13\n");
    tick(&a, &live);
    CHECK(has(P("persist/phones"), "p0.peer=" PEER1 "\n"));
    wlcp_app_stop(&a);
}

/* a stand-in for airplayd's command port: answers every datagram with ans (NULL = silent); returns the socket */
static int fake_ctl(unsigned *port)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    CHECK(bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0);
    getsockname(fd, (struct sockaddr *)&sa, &sl);
    *port = ntohs(sa.sin_port);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}
static int ctl_answer(int fd, const char *ans, char *got, size_t cap)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    ssize_t n = recvfrom(fd, got, cap - 1, 0, (struct sockaddr *)&sa, &sl);
    if (n <= 0)
        return 0;
    got[n] = 0;
    if (ans)
        sendto(fd, ans, strlen(ans), 0, (struct sockaddr *)&sa, sl);
    return 1;
}

/* W2: bt-phone + peer-seen -> phones; forget over two HMI starts AND two unit boots; airplayd not running -> forget.pending (with
   the phones that named the pairing); a phone seen again is taken out of it; nothing to the flash while a link is set up */
static void test_forget_runtime(void)
{
    wlcp_app a;
    wlcp_app_live busy = {1, "", 1};
    unsigned port;
    int ctl = fake_ctl(&port);
    char got[200], boot1[WLCP_BOOT_MAX];
    printf("runtime: phones, automatic forget (W2, I2, I3, I4b)\n");
    clean();
    conf_init(port);
    g_t = 20000;
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    strcpy(boot1, a.boot);
    bt_phone(A1, g_t + 1000);
    tick(&a, NULL);
    CHECK(!exists(P("persist/phones"))); /* no list seen yet: no phone map is kept */
    trusted("1000", 1, A1, A1, A2);
    bt_phone(A1, g_t + 1000);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.bt=AA:AA:AA:AA:AA:01\np0.peer=-\np0.miss=0\np0.miss0=-\np0.miss0boot=-\np0.listed=1\n"));
    bt_phone(A1, g_t + 1000);
    put(P("ram/peer-seen"), "v=1\npeer=" PEER1 "\nbt=aa:aa:aa:aa:aa:01\nname=Jan\nts_ms=1\n");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.peer=" PEER1 "\n"));
    /* a peer-seen naming a phone not known from Bluetooth: not mapped */
    put(P("ram/peer-seen"), "v=1\npeer=" PEER2 "\nbt=aa:aa:aa:aa:aa:09\nname=X\nts_ms=2\n");
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), PEER2) && !has(P("persist/phones"), "AA:AA:AA:AA:AA:09"));
    /* phone 2 too, with its own pairing */
    bt_phone(A2, g_t + 1000);
    tick(&a, NULL);
    bt_phone(A2, g_t + 1000);
    put(P("ram/peer-seen"), "v=1 peer=" PEER2 " bt=AA:AA:AA:AA:AA:02 name=Y ts_ms=3\n");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p1.bt=AA:AA:AA:AA:AA:02\np1.peer=" PEER2 "\n"));
    unlink(P("ram/bt-phone"));
    put(P("persist/bt-last-phone"), "01AAAAAAAAAA\n"); /* phone 1, in the stack's byte order (reversed) */
    /* HMI start 2000: phone 1 removed from the car's Bluetooth; partial lists, empty lists, damaged lists count nothing */
    put(P("ram/bt-trusted"), "v=1\nhmi=2000\nseq=1\ncomplete=0\ndefault=-\nn=1\nt0=" A2 "\n");
    tick(&a, NULL);
    put(P("ram/bt-trusted"), "v=1\nhmi=2000\nseq=2\ncomplete=1\ndefault=-\nn=0\n");
    tick(&a, NULL);
    put(P("ram/bt-trusted"), "v=1\nhmi=2000\nseq=3\ncomplete=1\nn=1\n");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.miss=0\n"));
    trusted("2000", 4, A2, A2, NULL);
    tick(&a, NULL);
    trusted("2000", 5, A2, A2, A3);
    tick(&a, NULL);
    trusted("2000", 6, A2, A2, NULL);
    tick(&a, NULL);
    {
        char want[100];
        snprintf(want, sizeof want, "p0.miss=3\np0.miss0=2000\np0.miss0boot=%s\n", boot1);
        CHECK(has(P("persist/phones"), want) && has(P("persist/phones"), "lhmi=2000\nlseq=6\nlboot="));
    }
    /* review I2: a second HMI start in the SAME unit boot: not due, nothing asked */
    trusted("3000", 1, A2, A2, NULL);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.miss=4\n") && !ctl_answer(ctl, NULL, got, sizeof got));
    /* a restart of wlcpd in the same boot reads the same list again: not counted twice, the boot id stays */
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.miss=4\n") && a.ph.n == 2 && !strcmp(a.boot, boot1));
    /* a new unit boot, no list in it yet: still nothing */
    new_boot(&a);
    CHECK(a.boot[0] && strcmp(a.boot, boot1));
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got));
    /* the phone on a link resets its misses */
    bt_phone(A1, g_t + 1000);
    trusted("4000", 1, A2, A2, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "p0.miss=0\n"));
    unlink(P("ram/bt-phone"));
    trusted("4000", 2, A2, A2, A3);
    tick(&a, NULL);
    new_boot(&a);
    trusted("5000", 1, A2, A2, NULL);
    tick(&a, NULL);
    /* review I4b: due now, but a link is being set up: nothing asked, nothing written */
    trusted("5000", 2, A2, A2, A3);
    tick(&a, &busy);
    tick(&a, &busy);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "p0.miss=2\n")); /* the 3rd miss waits too */
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.miss=3\np0.miss0=4000\n"));
    CHECK(ctl_answer(ctl, NULL, got, sizeof got) && !strcmp(got, "forget " PEER1)); /* silent this time */
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(exists(P("persist/phones")) && has(P("persist/phones"), PEER1)); /* waiting for the answer */
    tick(&a, &busy);
    tick(&a, &busy);
    CHECK(!exists(P("persist/forget.pending"))); /* > 3 s, but a link is being set up: forget.pending waits */
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER1 "\nbt=" A1 "\n") && !has(P("persist/phones"), PEER1) &&
          !has(P("persist/phones"), A1) && has(P("persist/phones"), "n=1\n") && !exists(P("persist/bt-last-phone")));
    /* phone 2 removed too, receiver answering ok; bt-last-phone of another phone stays */
    put(P("persist/bt-last-phone"), "AABBCCDDEEFF\n");
    trusted("6000", 1, A3, A3, NULL);
    tick(&a, NULL);
    trusted("6000", 2, A3, A3, "AA:AA:AA:AA:AA:07");
    tick(&a, NULL);
    new_boot(&a);
    trusted("7000", 1, A3, A3, NULL);
    tick(&a, NULL);
    {
        int i, got_it = 0;
        for (i = 0; i < 5 && !got_it; i++) {
            got_it = ctl_answer(ctl, "ok", got, sizeof got);
            tick(&a, NULL);
        }
        CHECK(got_it && !strcmp(got, "forget " PEER2));
    }
    CHECK(has(P("persist/phones"), "n=0\n") && !strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER1 "\nbt=" A1 "\n") &&
          exists(P("persist/bt-last-phone")) && a.n_forgot == 1);
    /* airplayd does not run (no live pid file; receiver-state alone does not count): straight into forget.pending */
    bt_phone(A3, g_t + 1000);
    tick(&a, NULL);
    bt_phone(A3, g_t + 1000);
    put(P("ram/peer-seen"), "v=1\npeer=3333\nbt=" A3 "\nname=Z\nts_ms=9\n");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.peer=3333\n"));
    unlink(P("ram/bt-phone"));
    ap_up(0);
    trusted("8000", 1, A2, A2, NULL);
    tick(&a, NULL);
    trusted("8000", 2, A2, A2, "AA:AA:AA:AA:AA:08");
    tick(&a, NULL);
    new_boot(&a);
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n"); /* a session runs: nothing (rule 4) */
    trusted("9000", 1, A2, A2, NULL);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p0.peer=3333\n") && !has(P("persist/forget.pending"), "3333"));
    unlink(P("ram/hmi/session"));
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER1 "\nbt=" A1 "\npeer=3333\nbt=" A3 "\n") &&
          has(P("persist/phones"), "n=0\n") && !ctl_answer(ctl, NULL, got, sizeof got));
    /* review I3: a phone of a waiting pairing is seen again: that pairing is taken out (after a link set-up, not during it) */
    bt_phone(A3, g_t + 1000);
    tick(&a, &busy);
    CHECK(has(P("persist/forget.pending"), "3333"));
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER1 "\nbt=" A1 "\n"));
    unlink(P("ram/bt-phone"));
    /* ... also after a restart of wlcpd (read from the file), and when a list shows the phone again (here reversed): file gone */
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    trusted("9000", 2, A2, A2, "01:AA:AA:AA:AA:AA");
    tick(&a, NULL);
    CHECK(!exists(P("persist/forget.pending")));
    /* a leftover forget.pending.work: taken out only while airplayd does not run; an old peer-seen does not count */
    put(P("persist/forget.pending.work"), "v=1\npeer=4444\nbt=" A2 "\npeer=6666\nbt=AA:AA:AA:AA:AA:06\n");
    put(P("ram/peer-seen"), "v=1\npeer=6666\nbt=-\nname=Z\nts_ms=1\n");
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    ap_up(1);
    bt_phone(A2, g_t + 1000);
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending.work")), "v=1\npeer=4444\nbt=" A2 "\npeer=6666\nbt=AA:AA:AA:AA:AA:06\n"));
    ap_up(0);
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending.work")), "v=1\npeer=6666\nbt=AA:AA:AA:AA:AA:06\n"));
    unlink(P("persist/forget.pending.work"));
    unlink(P("ram/bt-phone"));
    /* a damaged phones file: started empty, nothing forgotten on its account */
    put(P("persist/phones"), "v=1\nn=3\n");
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    CHECK(a.ph.n == 0 && a.ph_on);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "v=1\nn=0\n"));
    wlcp_app_stop(&a);
    close(ctl);
}

/* the immediate path at run time: bt-deleted -> forget at the next idle second, under rules 4-6 */
static void map_phone(wlcp_app *a, const char *bt, const char *peer, const char *name)
{
    char b[300];
    bt_phone(bt, g_t + 1000);
    tick(a, NULL);
    bt_phone(bt, g_t + 1000);
    snprintf(b, sizeof b, "v=1\npeer=%s\nbt=%s\nname=%s\nts_ms=%lu\n", peer, bt, name, (unsigned long)g_t);
    put(P("ram/peer-seen"), b);
    tick(a, NULL);
    unlink(P("ram/bt-phone"));
}
static void deleted(const char *hmi, unsigned seq, const char *why, const char *a, const char *b)
{
    char t[400];
    int n = snprintf(t, sizeof t, "v=1\nhmi=%s\nseq=%u\nwhy=%s\nn=%d\n", hmi, seq, why, (a != NULL) + (b != NULL));
    if (a)
        n += snprintf(t + n, sizeof t - (size_t)n, "t0=%s\n", a);
    if (b)
        n += snprintf(t + n, sizeof t - (size_t)n, "t%d=%s\n", a ? 1 : 0, b);
    put(P("ram/bt-deleted"), t);
}
static void test_deleted_runtime(void)
{
    wlcp_app a;
    wlcp_app_live link3 = {1, A3, 0};
    unsigned port;
    int ctl = fake_ctl(&port), i, got_it;
    char got[200];
    printf("runtime: bt-deleted, immediate forget (one, all, replay, damaged, link, shared pairing, paired again)\n");
    clean();
    conf_init(port);
    g_t = 200000;
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("1000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "Jan%27s%20iPhone%20with%20a%20very%20long%20name");
    map_phone(&a, A2, PEER2, "Ewa");
    map_phone(&a, A3, PEER1, "-"); /* the same Apple ID as phone 1 */
    CHECK(has(P("persist/phones"), "p0.name=Jan%27s%20iPhone%20with%20a%20ve\n") && has(P("persist/phones"), "p1.name=Ewa\n") &&
          !has(P("persist/phones"), "p2.name") && has(P("persist/phones"), "p2.peer=" PEER1 "\n"));
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got));

    /* a damaged file: nothing */
    put(P("ram/bt-deleted"), "v=1\nhmi=5000\nseq=1\nwhy=one\nn=2\nt0=" A2 "\n");
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && count_log("bt-deleted: damaged") >= 1 && !has(P("persist/phones"), "del=1"));

    /* delete one (phone 2, in the other byte order): its pairing is asked of airplayd at once, the entry goes */
    trusted("5000", 1, "-", A1, NULL);
    deleted("5000", 1, "one", "02:AA:AA:AA:AA:AA", NULL);
    tick(&a, NULL);
    got_it = 0;
    for (i = 0; i < 4 && !got_it; i++) {
        got_it = ctl_answer(ctl, "ok", got, sizeof got);
        tick(&a, NULL);
    }
    CHECK(got_it && !strcmp(got, "forget " PEER2));
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), A2) && !has(P("persist/phones"), PEER2) && has(P("persist/phones"), "dhmi=5000\ndseq=1\n") &&
          has(P("persist/phones"), "n=2\n") && a.n_forgot == 1);

    /* replayed: the same (hmi, seq) rewritten, also after a restart of wlcpd: nothing */
    deleted("5000", 1, "one", A1, NULL);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && !has(P("persist/phones"), "del=1"));
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && !has(P("persist/phones"), "del=1"));

    /* phone 1 deleted: its pairing is shared with phone 3, which is still in the car: the entry waits (rule 5) */
    deleted("5000", 2, "one", A1, NULL);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "p0.del=1\n") && has(P("persist/phones"), PEER1));
    /* phone 3 deleted while it has a link (rule 4): nothing; a session or the cable: nothing; then at the next idle second */
    deleted("5000", 3, "one", A3, NULL);
    tick(&a, &link3);
    tick(&a, &link3);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "p1.del=1\n"));
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    tick(&a, NULL);
    unlink(P("ram/hmi/session"));
    rx("yielded");
    tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got));
    rx("listening");
    ap_up(0); /* airplayd does not run: forget.pending, with both phones */
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER1 "\nbt=" A1 "\nbt=" A3 "\n") && has(P("persist/phones"), "n=0\n"));
    unlink(P("persist/forget.pending"));

    /* delete all and the factory reset: every listed phone that is known; one paired again before the idle second stays */
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    ap_up(1);
    trusted("6000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "A");
    map_phone(&a, A2, PEER2, "abcdefghijklmnopqrstuvwxyz1234%41%42");
    CHECK(has(P("persist/phones"), "p1.name=abcdefghijklmnopqrstuvwxyz1234\n")); /* cut before an escape that would not fit */
    {
        wlcp_app_live link1 = {1, A1, 0};
        deleted("6000", 1, "all", A1, A2);
        tick(&a, &link1); /* phone 1 has a link: only phone 2's pairing is asked */
        got_it = 0;
        for (i = 0; i < 4 && !got_it; i++) {
            got_it = ctl_answer(ctl, "err not found", got, sizeof got);
            tick(&a, &link1);
        }
        CHECK(got_it && !strcmp(got, "forget " PEER2));
        /* phone 1 is paired again: the next list shows it, it stays */
        trusted("6000", 2, "-", A1, NULL);
        tick(&a, &link1);
        tick(&a, NULL);
        tick(&a, NULL);
        CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "p0.bt=" A1 "\np0.peer=" PEER1 "\n") &&
              !has(P("persist/phones"), "del=1") && !has(P("persist/phones"), A2) && count_log("paired again") >= 1);
    }
    deleted("7000", 1, "factory", "01-aa-aa-aa-aa-aa", NULL);
    trusted("7000", 1, "-", A3, NULL);
    tick(&a, NULL);
    got_it = 0;
    for (i = 0; i < 4 && !got_it; i++) {
        got_it = ctl_answer(ctl, "ok", got, sizeof got);
        tick(&a, NULL);
    }
    CHECK(got_it && !strcmp(got, "forget " PEER1) && has(P("persist/phones"), "n=0\n") && has(P("persist/phones"), "dhmi=7000\n"));
    wlcp_app_stop(&a);
    close(ctl);
}

static unsigned long long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}
static void seen_now(const char *peer, const char *bt)
{
    char b[300];
    snprintf(b, sizeof b, "v=1\npeer=%s\nbt=%s\nname=-\nts_ms=%llu\n", peer, bt, mono_ms() + 5);
    put(P("ram/peer-seen"), b);
}
/* the forget command in flight: answered with ans; the command it got in got */
static int ctl_take(wlcp_app *a, int ctl, const char *ans, char *got, size_t cap)
{
    int i;
    for (i = 0; i < 4; i++) {
        if (ctl_answer(ctl, ans, got, cap)) {
            tick(a, NULL);
            return 1;
        }
        tick(a, NULL);
    }
    return 0;
}
static void sh(const char *fmt)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd, fmt, g_dir);
    CHECK(system(cmd) == 0);
}

/* review 2026-11-29: F7 no replay after a restart of wlcpd, F8 a deleted phone seen again by any means keeps its pairing (with no
   bt-trusted), F9 delete all / factory reset remove every CarPlay pairing (forget all, forget.pending all=1, rule 4) */
static void test_deleted_review(void)
{
    wlcp_app a;
    wlcp_app_live link1 = {1, A1, 0}, link2 = {1, A2, 0};
    unsigned port;
    int ctl = fake_ctl(&port), n0, i;
    char got[200];
    printf("runtime: bt-deleted replay guard, seen again (no bt-trusted), forget all\n");

    /* F7a: no phones file (ph_on 0): handled once; a restarted wlcpd does not handle the same file again (RAM record). (A delete
       one: a delete all naming no known phone is ignored since review N3) */
    clean();
    conf_init(port);
    g_t = 300000;
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    n0 = count_log("bt-deleted: hmi 9000 seq 1, deleted");
    deleted("9000", 1, "one", A1, NULL);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(count_log("bt-deleted: hmi 9000 seq 1, deleted") == n0 + 1 && !exists(P("persist/phones")) &&
          !strcmp(slurp(P("ram/bt-deleted.done")), "v=1\nhmi=9000\nseq=1\n"));
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(count_log("bt-deleted: hmi 9000 seq 1, deleted") == n0 + 1 && !ctl_answer(ctl, NULL, got, sizeof got));
    /* a file of an earlier HMI start than the newest bt-trusted: ignored */
    trusted("9500", 1, "-", A2, NULL);
    tick(&a, NULL);
    deleted("9000", 2, "one", A2, NULL);
    tick(&a, NULL);
    CHECK(count_log("bt-deleted: hmi 9000 seq 2 is of an earlier HMI start (now 9500): ignored") >= 1 && !has(P("persist/phones"), "del=1"));
    wlcp_app_stop(&a);

    /* F7b: the phones file cannot be written when the event comes; wlcpd restarts in the same boot; the phone was paired again
       meanwhile: the old file is not handled again, the new pairing stays */
    clean();
    conf_init(port);
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("10000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A2, PEER2, "B");
    CHECK(has(P("persist/phones"), "p0.peer=" PEER2 "\n"));
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n"); /* a session: nothing is forgotten now */
    sh("chmod 555 %s/persist");
    if (access(P("persist"), W_OK) != 0) {
        deleted("10000", 1, "one", A2, NULL);
        tick(&a, NULL);
        tick(&a, NULL);
        CHECK(!has(P("persist/phones"), "del=1") && exists(P("ram/bt-deleted.done")));
        sh("chmod 755 %s/persist");
        wlcp_app_stop(&a);
        wlcp_app_init(&a, &g_c); /* the phones file has neither del nor dhmi */
        unlink(P("ram/hmi/session"));
        for (i = 0; i < 4; i++)
            tick(&a, NULL);
        CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && !has(P("persist/phones"), "del=1") && has(P("persist/phones"), PEER2));
    }
    sh("chmod 755 %s/persist");
    unlink(P("ram/hmi/session"));
    wlcp_app_stop(&a);

    /* F8: no bt-trusted after the event (the publisher is off); a phone marked deleted while a session runs is seen again */
    clean();
    conf_init(port);
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("11000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "A");
    map_phone(&a, A2, PEER2, "B");
    unlink(P("ram/bt-trusted"));
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    deleted("11000", 1, "one", A1, NULL);
    tick(&a, &link1); /* its link from before the deletion is still ending: no cancel */
    tick(&a, &link1);
    CHECK(has(P("persist/phones"), "p0.del=1\n"));
    tick(&a, NULL);       /* the link is gone */
    tick(&a, &link1);     /* a new link: paired again */
    CHECK(!has(P("persist/phones"), "del=1") && count_log("is back after it was deleted in the car's Bluetooth menu (a new Bluetooth link") >= 1);
    /* by its CarPlay session with its own Bluetooth link (review N1: a session alone does not count, see test_bt_delete_hold);
       an old peer-seen does not count, a new one does. The link is up from before the deletion (no gap: the link alone does not
       cancel) */
    deleted("11000", 2, "one", A2, NULL);
    tick(&a, &link2);
    CHECK(has(P("persist/phones"), "p1.del=1\n"));
    put(P("ram/peer-seen"), "v=1\npeer=" PEER2 "\nbt=" A2 "\nname=-\nts_ms=5\n");
    tick(&a, &link2);
    CHECK(has(P("persist/phones"), "p1.del=1\n"));
    seen_now(PEER2, A2);
    tick(&a, &link2);
    CHECK(!has(P("persist/phones"), "del=1") && count_log("(its CarPlay session with a Bluetooth link, paired again)") >= 1);
    unlink(P("ram/hmi/session"));
    for (i = 0; i < 3; i++)
        tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), PEER1) && has(P("persist/phones"), PEER2));
    wlcp_app_stop(&a);

    /* F9: delete all: the single pairings first, then "forget all" (pairings no phone entry names and pairings shared with a phone
       outside the list go too); never while a session runs, the cable has the unit or a phone has a link */
    clean();
    conf_init(port);
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("12000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "A");
    map_phone(&a, A2, PEER2, "B");
    map_phone(&a, A3, PEER1, "C"); /* shares phone 1's pairing, not in the deleted list */
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    deleted("12000", 1, "all", A1, A2);
    tick(&a, &link2);   /* phone 2's link from before the deletion, still ending */
    tick(&a, &link2);
    CHECK(has(P("persist/phones"), "fall=1\n") && !ctl_answer(ctl, NULL, got, sizeof got));
    unlink(P("ram/hmi/session"));
    rx("yielded");
    tick(&a, &link2);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got));
    rx("listening");
    tick(&a, &link2);   /* only the link: nothing */
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "fall=1\n"));
    tick(&a, NULL);
    CHECK(ctl_take(&a, ctl, "ok", got, sizeof got) && !strcmp(got, "forget " PEER2));
    CHECK(ctl_take(&a, ctl, "ok", got, sizeof got) && !strcmp(got, "forget all"));
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "n=1\n") && has(P("persist/phones"), "p0.bt=" A3 "\np0.peer=-\n") && !has(P("persist/phones"), "fall=") &&
          count_log("forget: every CarPlay pairing removed by airplayd") >= 1);
    /* a wlcpd restart before the idle second keeps the forget all (phones file) */
    deleted("12000", 2, "factory", A3, NULL);
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "fall=1\n"));
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    unlink(P("ram/hmi/session"));
    ap_up(0); /* airplayd does not run: forget.pending gets all=1 */
    for (i = 0; i < 3; i++)
        tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\nall=1\n") && has(P("persist/phones"), "n=0\n") && !has(P("persist/phones"), "fall="));
    /* a CarPlay session without a Bluetooth link of its phone: not a re-pair, all=1 stays (review N1) */
    seen_now(PEER1, A1);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(has(P("persist/forget.pending"), "all=1") && count_log("removing every CarPlay pairing stays") >= 1);
    /* a phone seen again (a new Bluetooth link) before airplayd starts: the all=1 line goes (the file with it) */
    tick(&a, &link1);
    tick(&a, NULL);
    CHECK(!exists(P("persist/forget.pending")) && count_log("removing every CarPlay pairing is given up") >= 1);
    /* the same with a pairing line next to it: only all=1 goes; read back by a restarted wlcpd */
    put(P("persist/forget.pending"), "v=1\npeer=" PEER2 "\nbt=" A2 "\nall=1\n");
    unlink(P("ram/peer-seen"));
    unlink(P("ram/bt-trusted")); /* (a list showing phone 2 would take its pairing out too) */
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    tick(&a, &link1); /* a link from the first second on: it may be one from before; no cancel */
    tick(&a, &link1);
    CHECK(has(P("persist/forget.pending"), "all=1"));
    tick(&a, NULL);
    tick(&a, &link1);
    tick(&a, NULL);
    CHECK(!strcmp(slurp(P("persist/forget.pending")), "v=1\npeer=" PEER2 "\nbt=" A2 "\n"));
    /* a later bt-trusted showing a phone cancels a forget all that waits */
    unlink(P("persist/forget.pending"));
    ap_up(1);
    trusted("13000", 1, "-", A1, NULL);
    tick(&a, NULL);
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    deleted("13000", 1, "all", A1, NULL);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "fall=1\n"));
    trusted("13000", 2, "-", A3, NULL);
    tick(&a, NULL);
    unlink(P("ram/hmi/session"));
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), "fall=") && !ctl_answer(ctl, NULL, got, sizeof got));
    wlcp_app_stop(&a);
    close(ctl);
}

/* review 2026-11-30: N1 a CarPlay session cancels a deletion only with that phone's own Bluetooth link; N2 BT_DELETE_WATCH_OFF
   holds the immediate path in wlcpd (no bt-deleted accepted, marks kept and not acted on, resumed after removal; the slow path
   is not held); N3 a delete all / factory reset must name a phone known here */
static void test_bt_delete_hold(void)
{
    wlcp_app a;
    wlcp_app_live link1 = {1, A1, 0};
    unsigned port;
    int ctl = fake_ctl(&port), i, n0;
    char got[200];
    printf("runtime: session cancel needs the phone's link (N1), BT_DELETE_WATCH_OFF holds (N2), delete all must name a known phone (N3)\n");

    /* N1 */
    clean();
    conf_init(port);
    g_t = 400000;
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("15000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "A");
    map_phone(&a, A2, PEER2, "B");
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    /* one phone: its session with no Bluetooth link at all does not cancel */
    deleted("15000", 1, "one", A2, NULL);
    tick(&a, NULL);
    n0 = count_log("has a CarPlay session but no Bluetooth link");
    seen_now(PEER2, A2);
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "p1.del=1\n") && count_log("has a CarPlay session but no Bluetooth link") == n0 + 1);
    /* delete all with phone 1's link up from before (no gap): phone 2's session (phone 2 has no link) does not cancel */
    deleted("15000", 2, "all", A1, NULL);
    tick(&a, &link1);
    tick(&a, &link1);
    CHECK(has(P("persist/phones"), "fall=1\n") && has(P("persist/phones"), "p0.del=1\n"));
    n0 = count_log("removing every CarPlay pairing stays");
    seen_now(PEER2, A2);
    tick(&a, &link1);
    CHECK(has(P("persist/phones"), "fall=1\n") && has(P("persist/phones"), "p0.del=1\n") && has(P("persist/phones"), "p1.del=1\n") &&
          count_log("removing every CarPlay pairing stays") == n0 + 1);
    /* phone 1's session with its own link cancels its deletion and the forget all; phone 2 still goes */
    seen_now(PEER1, A1);
    tick(&a, &link1);
    CHECK(!has(P("persist/phones"), "fall=") && !has(P("persist/phones"), "p0.del=1") && has(P("persist/phones"), "p1.del=1\n") &&
          count_log("(its CarPlay session with a Bluetooth link, paired again)") >= 1 &&
          count_log("given up: a phone was seen again (a CarPlay session with a Bluetooth link)") >= 1);
    unlink(P("ram/hmi/session"));
    CHECK(ctl_take(&a, ctl, "ok", got, sizeof got) && !strcmp(got, "forget " PEER2));
    for (i = 0; i < 3; i++)
        tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), PEER1) && !has(P("persist/phones"), PEER2));
    wlcp_app_stop(&a);

    /* N3: a delete all / factory reset naming only unknown phones is ignored (once, also after a restart); one known address
       (lower case, the other byte order) is enough */
    clean();
    conf_init(port);
    rx("listening");
    ap_up(1);
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("16000", 1, "-", A1, A2);
    tick(&a, NULL);
    map_phone(&a, A1, PEER1, "A");
    map_phone(&a, A2, PEER2, "B");
    n0 = count_log("names no phone known here: ignored");
    deleted("16000", 1, "all", "0E:0E:0E:0E:0E:0E", A3);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(count_log("names no phone known here: ignored") == n0 + 1 && !has(P("persist/phones"), "fall=") &&
          !has(P("persist/phones"), "del=1") && !ctl_answer(ctl, NULL, got, sizeof got) &&
          !strcmp(slurp(P("ram/bt-deleted.done")), "v=1\nhmi=16000\nseq=1\n"));
    deleted("16000", 2, "factory", "0e0e0e0e0e0e", NULL);
    tick(&a, NULL);
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    tick(&a, NULL);
    tick(&a, NULL);
    CHECK(count_log("names no phone known here: ignored") == n0 + 2 && !has(P("persist/phones"), "fall=") &&
          !ctl_answer(ctl, NULL, got, sizeof got));

    /* N2: one known address (phone 1, lower case and reversed) next to an unknown one: accepted; held while a session runs */
    put(P("ram/hmi/session"), "v=1\nstate=up\nname=Q\n");
    deleted("16000", 3, "all", "0E:0E:0E:0E:0E:0E", "01:aa:aa:aa:aa:aa");
    tick(&a, NULL);
    CHECK(has(P("persist/phones"), "fall=1\n") && has(P("persist/phones"), "p0.del=1\n") && !has(P("persist/phones"), "p1.del=1"));
    /* the switch is set: the session ends, nothing is removed, the marks stay */
    put(P("persist/BT_DELETE_WATCH_OFF"), "");
    unlink(P("ram/hmi/session"));
    n0 = count_log("BT_DELETE_WATCH_OFF is set: deletions");
    for (i = 0; i < 4; i++)
        tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "fall=1\n") && has(P("persist/phones"), "p0.del=1\n") &&
          count_log("BT_DELETE_WATCH_OFF is set: deletions") == n0 + 1);
    /* a new bt-deleted while it is set: not accepted, and never later (also not by a restarted wlcpd) */
    deleted("16000", 4, "one", A2, NULL);
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), "p1.del=1") && count_log("seq 4 (one): ignored, BT_DELETE_WATCH_OFF is set") == 1 &&
          !ctl_answer(ctl, NULL, got, sizeof got));
    /* a restart keeps holding */
    wlcp_app_stop(&a);
    wlcp_app_init(&a, &g_c);
    for (i = 0; i < 3; i++)
        tick(&a, NULL);
    CHECK(!ctl_answer(ctl, NULL, got, sizeof got) && has(P("persist/phones"), "fall=1\n") && has(P("persist/phones"), "p0.del=1\n") &&
          !has(P("persist/phones"), "p1.del=1"));
    /* the switch is removed: the held marks go on (phone 1's pairing, then forget all); the bt-deleted of seq 4 stays ignored */
    unlink(P("persist/BT_DELETE_WATCH_OFF"));
    CHECK(ctl_take(&a, ctl, "ok", got, sizeof got) && !strcmp(got, "forget " PEER1));
    CHECK(ctl_take(&a, ctl, "ok", got, sizeof got) && !strcmp(got, "forget all"));
    tick(&a, NULL);
    CHECK(!has(P("persist/phones"), "fall=") && !has(P("persist/phones"), A1) && has(P("persist/phones"), "p0.bt=" A2 "\np0.peer=-\n") &&
          !has(P("persist/phones"), "del=1") && count_log("BT_DELETE_WATCH_OFF is gone") >= 1);
    wlcp_app_stop(&a);

    /* N2: the slow path is not held: a phone marked deleted that is also due by misses still goes */
    {
        wlcp_phones ph;
        memset(&ph, 0, sizeof ph);
        ph.n = 1;
        strcpy(ph.p[0].bt, A1);
        strcpy(ph.p[0].peer, PEER1);
        ph.p[0].del = 1;
        CHECK(wlcp_phone_due(&ph, 0));
        ph.del_hold = 1;
        CHECK(!wlcp_phone_due(&ph, 0));
        ph.p[0].listed = 1;
        ph.p[0].miss = WLCP_FORGET_MISSES;
        strcpy(ph.p[0].miss0, "1");
        strcpy(ph.p[0].miss0boot, "b1");
        strcpy(ph.lhmi, "2");
        strcpy(ph.lboot, "b2");
        CHECK(wlcp_phone_due(&ph, 0));
        ph.p[0].del = 0;
        CHECK(wlcp_phone_due(&ph, 0));
    }
    close(ctl);
}

/* the files on flash reach it before their rename, the ones in RAM never ask for it */
static void test_fsync(void)
{
    wlcp_app a;
    unsigned ram, i;
    printf("runtime: fsync for the files on flash only\n");
    clean();
    conf_init(0);
    g_t = 120000;
    appstate("on", "on", "absent", "-");
    g_syncs = 0;
    wlcp_app_init(&a, &g_c);
    for (i = 0; i < 3; i++)
        tick(&a, NULL);
    ram = g_syncs;
    CHECK(exists(P("ram/status")) && exists(P("ram/boot-id")) && !exists(P("persist/phones")) && ram == 0);
    trusted("1000", 1, A1, A1, NULL);
    for (i = 0; i < 20 && !exists(P("persist/phones")); i++)
        tick(&a, NULL);
    CHECK(exists(P("persist/phones")) && g_syncs == 1);
    wlcp_app_stop(&a);
}

/* review M8: a write that keeps failing is logged once per streak */
static void test_write_failures(void)
{
    wlcp_app a;
    int n0 = count_log("phones: file not written");
    char cmd[400];
    printf("runtime: write failures logged once per streak (M8)\n");
    clean();
    conf_init(0);
    g_t = 120000;
    appstate("on", "on", "absent", "-");
    wlcp_app_init(&a, &g_c);
    trusted("1000", 1, A1, A1, NULL);
    snprintf(cmd, sizeof cmd, "chmod 555 %s/persist", g_dir);
    CHECK(system(cmd) == 0);
    if (access(P("persist"), W_OK) != 0) { /* (as root the directory stays writable: skipped) */
        int i;
        for (i = 0; i < 35; i++) {
            if (i % 3 == 0)
                bt_phone(i % 2 ? A1 : A2, g_t + 1000);
            tick(&a, NULL);
        }
        CHECK(count_log("phones: file not written") == n0 + 1);
        snprintf(cmd, sizeof cmd, "chmod 755 %s/persist", g_dir);
        CHECK(system(cmd) == 0);
        for (i = 0; i < 12; i++)
            tick(&a, NULL);
        CHECK(exists(P("persist/phones")) && count_log("phones: file written again") >= 1);
    }
    snprintf(cmd, sizeof cmd, "chmod 755 %s/persist", g_dir);
    CHECK(system(cmd) == 0);
    wlcp_app_stop(&a);
}

int main(void)
{
    char cmd[200];
    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(g_dir, sizeof g_dir, "/tmp/wlcpd-app-test.XXXXXX");
    if (!mkdtemp(g_dir)) {
        printf("mkdtemp failed\n");
        return 1;
    }
    wlcp_log_open(P("app.log"), 128 * 1024, WL_DEBUG, 0);
    test_settings();
    test_settings_fixtures();
    test_trusted();
    test_phones_file();
    test_forget_rules();
    test_deleted_parse();
    test_policy_status();
    test_default_off();
    test_settings_runtime();
    test_settings_fallback();
    test_policy_runtime();
    test_trusted_runtime();
    test_peer_seen_mapping();
    test_forget_runtime();
    test_deleted_runtime();
    test_deleted_review();
    test_bt_delete_hold();
    test_fsync();
    test_write_failures();
    wlcp_log_close();
    if (g_fail) {
        snprintf(cmd, sizeof cmd, "tail -40 %s/app.log", g_dir);
        if (system(cmd)) {
        }
    }
    snprintf(cmd, sizeof cmd, "rm -rf %s", g_dir);
    if (system(cmd)) {
    }
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    printf(g_fail ? "FAILED\n" : "ALL TESTS PASSED\n");
    return g_fail ? 1 : 0;
}

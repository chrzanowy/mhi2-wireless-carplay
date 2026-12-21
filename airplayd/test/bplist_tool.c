/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Helper for test/plist_fixtures.py:
 *   bplist_tool dump FILE          canonical text of the plist (bplist_dump.h), exit 1 + "ERROR <reason>" when refused
 *   bplist_tool recode IN OUT      read with bp_open, copy into the writer, serialize to OUT
 *   bplist_tool info CONF OUT      the /info plist built from CONF (pi and pk fixed test values)
 *   bplist_tool tune CONF TUNE     CONF, then the tuning overlay TUNE as airplayd applies it at start (ap_conf_load_tune):
 *                                  "applied ducking=MODE" (exit 0), "absent ducking=MODE" (no file: exit 0) or
 *                                  "ignored ducking=MODE <reason>" (the whole overlay refused: exit 1); MODE = the mode in force */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ap_conf.h"
#include "bplist.h"
#include "bplist_dump.h"
#include "info.h"

static uint8_t g_in[1 << 20], g_out[1 << 20];
static char g_text[4 << 20];
static bpw_node g_nodes[65536];
static char g_arena[1 << 20];

static long readf(const char *p, uint8_t *b, size_t cap)
{
    FILE *f = fopen(p, "rb");
    size_t n;
    if (!f)
        return -1;
    n = fread(b, 1, cap, f);
    fclose(f);
    return (long)n;
}

static int writef(const char *p, const uint8_t *b, size_t n)
{
    FILE *f = fopen(p, "wb");
    if (!f)
        return -1;
    if (fwrite(b, 1, n, f) != n) {
        fclose(f);
        return -1;
    }
    return fclose(f);
}

int main(int argc, char **argv)
{
    bp_doc d;
    long n;
    int r;
    if (argc == 3 && !strcmp(argv[1], "dump")) {
        dumpbuf b = {g_text, sizeof g_text, 0, 0};
        if ((n = readf(argv[2], g_in, sizeof g_in)) < 0)
            return 2;
        r = bp_open(&d, g_in, (size_t)n, NULL);
        if (r) {
            printf("ERROR %s\n", bp_strerror(r));
            return 1;
        }
        if (dump_obj(&b, &d, bp_root(&d), 0) || b.over) {
            printf("ERROR dump\n");
            return 1;
        }
        printf("%s\n", g_text);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "recode")) {
        bp_writer w;
        uint32_t root;
        if ((n = readf(argv[2], g_in, sizeof g_in)) < 0)
            return 2;
        r = bp_open(&d, g_in, (size_t)n, NULL);
        if (r) {
            printf("ERROR %s\n", bp_strerror(r));
            return 1;
        }
        bpw_init(&w, g_nodes, sizeof g_nodes / sizeof g_nodes[0], g_arena, sizeof g_arena);
        root = bpw_copy(&w, &d, bp_root(&d));
        n = bpw_serialize(&w, root, g_out, sizeof g_out);
        if (n < 0) {
            printf("ERROR %s\n", bp_strerror((int)n));
            return 1;
        }
        return writef(argv[3], g_out, (size_t)n) ? 2 : 0;
    }
    if (argc == 4 && !strcmp(argv[1], "info")) {
        ap_conf c;
        char err[200];
        uint8_t pk[32];
        int i;
        ap_conf_defaults(&c);
        if (ap_conf_load(&c, argv[2], err, sizeof err) || ap_conf_validate(&c, err, sizeof err)) {
            printf("ERROR %s\n", err);
            return 1;
        }
        for (i = 0; i < 32; i++)
            pk[i] = (uint8_t)(0xa0 + i);
        n = info_build(&c, "11111111-2222-4333-8444-555555555555", pk, g_out, sizeof g_out);
        if (n < 0) {
            printf("ERROR %s\n", bp_strerror((int)n));
            return 1;
        }
        return writef(argv[3], g_out, (size_t)n) ? 2 : 0;
    }
    if (argc == 4 && !strcmp(argv[1], "tune")) {
        ap_conf c;
        char err[200], ig[160], ap[400];
        ap_conf_defaults(&c);
        if (ap_conf_load(&c, argv[2], err, sizeof err) || ap_conf_validate(&c, err, sizeof err)) {
            printf("ERROR %s\n", err);
            return 2;
        }
        err[0] = 0;
        r = ap_conf_load_tune(&c, argv[3], ig, sizeof ig, ap, sizeof ap, err, sizeof err);
        printf("%s ducking=%s%s%s\n", r == 0 ? "applied" : r > 0 ? "absent" : "ignored", ap_duck_mode_name(ap_conf_duck_mode(&c)),
               r < 0 ? " " : "", r < 0 ? err : "");
        return r < 0 ? 1 : 0;
    }
    fprintf(stderr, "usage: bplist_tool dump FILE | recode IN OUT | info CONF OUT | tune CONF TUNE\n");
    return 2;
}

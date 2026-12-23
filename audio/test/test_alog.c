/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The time stamp of a log line: seconds and milliseconds of one moment. alog.c is compiled in here with a clock that moves
   over a full second between two reads.   test_alog <work file> */
#include <stdio.h>
#include <string.h>
#include <time.h>

static long g_us = 5999999;
static int fake_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = g_us / 1000000;
    t->tv_nsec = g_us % 1000000 * 1000;
    g_us += 2;
    return 0;
}
#define clock_gettime fake_clock
#include "../src/alog.c"

int main(int argc, char **argv)
{
    char line[64] = "";
    FILE *f;
    if (argc > 1) remove(argv[1]); /* alog_open appends to an old file */
    if (argc < 2 || alog_open(argv[1], 0, AL_INFO)) return 2;
    alog(AL_INFO, "x");
    alog_close();
    f = fopen(argv[1], "r");
    if (!f || !fgets(line, sizeof line, f)) return 2;
    fclose(f);
    if (strcmp(line, "5.999 I x\n")) { printf("FAIL: stamp over a second's end: %s", line); return 1; }
    printf("alog: 1 checks, 0 failed\n");
    return 0;
}

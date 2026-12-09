/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The media statistics log (stats_log_path, media.h): plain lines "<monotonic ms> <text>", appended; a line that would take the
 * file past cap_bytes first moves it to PATH.1 (an older .1 goes), so the two files never hold more than 2 x cap. The single
 * directory level is created. Free-space floor: nothing is written while the log directory has less than floor_kb free (or its
 * free space cannot be read); checked at the first line, before every move to .1 and every STATLOG_FLOOR_EVERY lines (below the floor only the latter) (lines come
 * every stats_log_interval_s, so no statvfs per line). floor_kb 0 = no check. Main thread only. No keys, identifiers or names
 * are ever passed in. */
#ifndef AP_STATLOG_H
#define AP_STATLOG_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"

typedef struct {
    char path[AP_PATH_MAX];
    unsigned cap, floor_kb, since_check;
    int failed_logged, nospace;
    unsigned long lines, rotations, failures;
} statlog;

#define STATLOG_FLOOR_EVERY 32u
void statlog_init(statlog *s, const char *path, unsigned cap_bytes, unsigned floor_kb); /* path "" = off */
/* 0 written, -1 not (off, below the floor or an I/O error: counted, one log line per run of failures) */
int statlog_write(statlog *s, uint64_t now_ms, const char *line);
#endif

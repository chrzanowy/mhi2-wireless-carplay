/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Log of the cluster producer daemon, in the wlcpd style: "[<monotonic ms>] <E|W|I|D> text", one file with a hard size cap
   (default 64 KB, never more than 128 KB; a file above half the cap is started fresh at open), a free-space floor checked at open,
   and a marker line when the cap is reached (further lines are dropped and counted). Callers never pass keys. */
#ifndef CLUSTER_CLOG_H
#define CLUSTER_CLOG_H
#include <stddef.h>

enum { CL_ERROR = 0, CL_WARN = 1, CL_INFO = 2, CL_DEBUG = 3 };
#define CLOG_CAP_MAX (128u * 1024u)

/* path NULL or "" = stderr. 0 or -1 (directory below floor_kb free, or the file cannot be opened). */
int  cl_log_open(const char *path, unsigned cap_bytes, int level, unsigned floor_kb);
void cl_log_close(void);
void cl_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
unsigned long cl_log_dropped(void);
#endif

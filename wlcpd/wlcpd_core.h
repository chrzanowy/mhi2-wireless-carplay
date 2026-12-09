/* SPDX-License-Identifier: GPL-3.0-or-later
 * The daemon proper: log, pid file, bridge server (127.0.0.1:57342 by default), main loop. main() is in wlcpd_main.c so that
 * the tests can run the same code with a fake signer. */
#ifndef WLCPD_CORE_H
#define WLCPD_CORE_H

#include <stddef.h> /* before <signal.h>: the QNX headers need this order */
#include <signal.h>

#include "iap2_auth.h"
#include "wlcp_conf.h"

enum { WLCPD_OK = 0, WLCPD_E_CONFIG = 2, WLCPD_E_RUNNING = 3, WLCPD_E_LISTEN = 4, WLCPD_E_LOG = 5 };

/* Runs until *stop becomes nonzero (SIGTERM handler) or a fatal error. conf must be validated. Returns a WLCPD_* code. */
int wlcpd_run(wlcp_conf *conf, const iap2_signer *signer, volatile sig_atomic_t *stop);

/* Close every descriptor from 3 to 255 (inherited from the launcher); first thing in main(). */
void wlcpd_close_inherited_fds(void);

/* pid file: 0 acquired; 1 another live instance; -1 error. */
int wlcpd_pid_acquire(const char *path);
void wlcpd_pid_release(const char *path);

#endif

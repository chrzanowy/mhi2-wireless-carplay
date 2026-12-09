/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host-only runner for the end-to-end test of the settings app (test/app_e2e.py): the same wlcpd_run as the unit's binary, with a
 * fake signer (no MFi chip on a host). Never built for the unit.
 *
 *   app_host -c CONFIG */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "../iap2_auth.h"
#include "../wlcp_conf.h"
#include "../wlcpd_core.h"

static volatile sig_atomic_t g_stop;
static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}
static int fk_cert(void *c, uint8_t *buf, size_t cap, size_t *len)
{
    (void)c;
    if (cap < 16)
        return -1;
    memset(buf, 0x5a, 16);
    *len = 16;
    return 0;
}
static int fk_sign(void *c, const uint8_t *ch, size_t n, uint8_t *sig, size_t cap, size_t *len)
{
    size_t i;
    (void)c;
    if (cap < 128 || !n)
        return -1;
    for (i = 0; i < 128; i++)
        sig[i] = (uint8_t)(ch[i % n] ^ 0x5a);
    *len = 128;
    return 0;
}

int main(int argc, char **argv)
{
    static wlcp_conf conf;
    char err[160];
    iap2_signer sg = {NULL, fk_cert, fk_sign};
    struct sigaction sa;
    if (argc != 3 || strcmp(argv[1], "-c")) {
        fprintf(stderr, "usage: app_host -c config\n");
        return 1;
    }
    wlcp_conf_defaults(&conf);
    if (wlcp_conf_load(&conf, argv[2], err, sizeof err) || wlcp_conf_validate(&conf, err, sizeof err)) {
        fprintf(stderr, "app_host: configuration error: %s\n", err);
        return 2;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return wlcpd_run(&conf, &sg, &g_stop);
}

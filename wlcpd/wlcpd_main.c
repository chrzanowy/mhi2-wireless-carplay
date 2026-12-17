/* SPDX-License-Identifier: GPL-3.0-or-later
 * wlcpd: wireless CarPlay Bluetooth-phase daemon for the head unit.
 *
 *   wlcpd [-c CONFIG] [-o OVERLAY] [-n]
 *
 *   -c  config file (default /mnt/app/wlcp/wlcpd.conf)
 *   -m  metadata trial: send_subscriptions = yes whatever the config says (manual use only;
 *       the card has no metadata switch since 2026-12-16); the updates are logged as structure only, a rejected identification is sent again without the subscription ids
 *   -o  overlay file read after -c (Mac test mode): only send_start_session, start_ip, start_port; a start_ip in it replaces
 *       the main file's start_ip list or "auto"; the merged result is validated
 *   -n  check the configuration and exit (prints key names only, never values)
 *
 * Runs in the foreground (the start-up script backgrounds it). On the unit the signer is the MFi coprocessor; on other systems
 * there is no signer and the daemon refuses to run (the host tests use wlcpd_run directly with fake signers). */
#include <stddef.h> /* first: QNX <signal.h> breaks a later <stddef.h> */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "mfi_signer.h"
#include "wlcp_conf.h"
#include "wlcpd_core.h"

static volatile sig_atomic_t g_stop;
static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

int main(int argc, char **argv)
{
    const char *conf_path = WLCP_DEFAULT_CONF, *overlay_path = NULL;
    int check_only = 0, meta = 0, i;
    static wlcp_conf conf;
    char err[160];
    struct sigaction sa;

    /* descriptors inherited from the launcher (pipes, sockets of the Bluetooth stack's start-up) must not stay open in a daemon */
    wlcpd_close_inherited_fds();
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            overlay_path = argv[++i];
        else if (!strcmp(argv[i], "-c") && i + 1 < argc)
            conf_path = argv[++i];
        else if (!strcmp(argv[i], "-n"))
            check_only = 1;
        else if (!strcmp(argv[i], "-m"))
            meta = 1;
        else {
            fprintf(stderr, "usage: wlcpd [-c config] [-o overlay] [-m] [-n]\n");
            return 1;
        }
    }
    wlcp_conf_defaults(&conf);
    if (wlcp_conf_load(&conf, conf_path, err, sizeof err) ||
        (overlay_path && wlcp_conf_load_overlay(&conf, overlay_path, err, sizeof err)) || (meta && (conf.send_subscriptions = 1, 0)) ||
        wlcp_conf_validate(&conf, err, sizeof err)) {
        fprintf(stderr, "wlcpd: configuration error: %s\n", err);
        return WLCPD_E_CONFIG;
    }
    if (check_only) {
        printf("wlcpd: configuration ok\n");
        return 0;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
#ifdef __QNX__
    {
        static mfi_signer ms;
        mfi_dev dev;
        mfi_params mp;
        iap2_signer sg;
        if (mfi_i2c_qnx_open_dev(&dev, conf.mfi_device, conf.mfi_addr)) {
            fprintf(stderr, "wlcpd: bad mfi_device\n");
            return WLCPD_E_CONFIG;
        }
        mfi_default_params(&mp);
        mp.retries = conf.mfi_retries;
        mp.budget_ms = conf.mfi_budget_ms;
        mfi_signer_init(&ms, &dev, &mp);
        sg = mfi_signer_iface(&ms);
        return wlcpd_run(&conf, &sg, &g_stop);
    }
#else
    fprintf(stderr, "wlcpd: no MFi signer on this platform (QNX only); refusing to run\n");
    return WLCPD_E_CONFIG;
#endif
}

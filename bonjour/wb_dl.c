/* SPDX-License-Identifier: GPL-3.0-or-later
 * Run-time loading of the DNS-SD client library (no link-time dependency). On the unit the factory library is
 * libdns_sd.so.1 (luka-dev/mib2q-carplay-rgi docs/wireless-carplay/IAP2_DAEMON.md: "the firmware's libdns_sd.so.1"; same
 * family of head unit, not yet checked on MU1161). */
#include "dnssd_api.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#if defined(__APPLE__)
static const char *const default_libs[] = {"/usr/lib/system/libsystem_dnssd.dylib", "/usr/lib/libSystem.B.dylib", NULL};
#else
static const char *const default_libs[] = {"libdns_sd.so.1", "libdns_sd.so", NULL};
#endif

/* dlsym returns void *; converting it to a function pointer is what POSIX requires to work */
static void *sym(void *h, const char *name) { return dlsym(h, name); }
#define GET(field, name) \
    do { \
        void *v_ = sym(h, name); \
        memcpy(&d->field, &v_, sizeof d->field); \
    } while (0)

int wb_dnssd_load(wb_dnssd *d, const char *path, char *err, size_t errcap)
{
    const char *const *p;
    const char *one[2] = {path, NULL};
    void *h = NULL;
    memset(d, 0, sizeof *d);
    for (p = (path && *path) ? one : default_libs; *p; p++) {
        h = dlopen(*p, RTLD_NOW | RTLD_LOCAL);
        if (h) {
            snprintf(d->loaded_from, sizeof d->loaded_from, "%s", *p);
            break;
        }
    }
    if (!h) {
        snprintf(err, errcap, "cannot load the DNS-SD library (%s)", (path && *path) ? path : default_libs[0]);
        return -1;
    }
    d->handle = h;
    GET(sockfd, "DNSServiceRefSockFD");
    GET(process, "DNSServiceProcessResult");
    GET(dealloc, "DNSServiceRefDeallocate");
    GET(reg, "DNSServiceRegister");
    GET(update_record, "DNSServiceUpdateRecord");
    GET(create_conn, "DNSServiceCreateConnection");
    GET(register_record, "DNSServiceRegisterRecord");
    GET(browse, "DNSServiceBrowse");
    GET(resolve, "DNSServiceResolve");
    GET(getaddrinfo, "DNSServiceGetAddrInfo");
    GET(query_record, "DNSServiceQueryRecord");
    if (!d->sockfd || !d->process || !d->dealloc || !d->reg || !d->browse || !d->resolve ||
        (!d->getaddrinfo && !d->query_record)) {
        snprintf(err, errcap, "%s lacks a required DNS-SD function", d->loaded_from);
        wb_dnssd_unload(d);
        return -1;
    }
    return 0;
}

void wb_dnssd_unload(wb_dnssd *d)
{
    if (d->handle)
        dlclose(d->handle);
    memset(d, 0, sizeof *d);
}

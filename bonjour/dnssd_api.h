/* SPDX-License-Identifier: GPL-3.0-or-later
 * The few DNS-SD (Bonjour) client calls wlcp-bonjour uses, declared here from the public DNS Service Discovery C API
 * documentation (developer.apple.com "DNS Service Discovery C", and the dns_sd(3) man pages). This is NOT a copy of Apple's
 * dns_sd.h: only the names, argument order and constant values the documentation gives are reproduced, as needed to call the
 * functions through pointers resolved with dlsym() at run time. Nothing links against the library.
 *
 * Calling convention: plain C (DNSSD_API is empty on every non-Windows platform). All integer arguments are passed in host
 * order except the port of DNSServiceRegister and of the resolve reply, which the API defines in network byte order. */
#ifndef WB_DNSSD_API_H
#define WB_DNSSD_API_H

#include <stdint.h>
#include <sys/socket.h>

typedef struct wb_dnssd_ref *DNSServiceRef;   /* opaque handle, one Unix-socket connection to the daemon each */
typedef struct wb_dnssd_rec *DNSRecordRef;    /* opaque handle of a record registered on a connection */
typedef uint32_t DNSServiceFlags;
typedef int32_t DNSServiceErrorType;
typedef uint32_t DNSServiceProtocol;

/* flag values (documented constants) */
#define WB_DNSSD_FLAG_MORE_COMING 0x1u
#define WB_DNSSD_FLAG_ADD 0x2u
#define WB_DNSSD_FLAG_NO_AUTO_RENAME 0x8u
#define WB_DNSSD_FLAG_SHARED 0x10u
#define WB_DNSSD_FLAG_UNIQUE 0x20u

/* error codes used here */
#define WB_DNSSD_ERR_NONE 0
#define WB_DNSSD_ERR_UNKNOWN (-65537)
#define WB_DNSSD_ERR_NAME_CONFLICT (-65548)
#define WB_DNSSD_ERR_SERVICE_NOT_RUNNING (-65563)

/* interface index values */
#define WB_DNSSD_IF_ANY 0u
#define WB_DNSSD_IF_LOCAL_ONLY ((uint32_t)-1)

#define WB_DNSSD_PROTO_IPV4 0x01u
#define WB_DNSSD_TYPE_A 1u
#define WB_DNSSD_CLASS_IN 1u

/* reply callbacks */
typedef void (*DNSServiceRegisterReply)(DNSServiceRef sdRef, DNSServiceFlags flags, DNSServiceErrorType errorCode,
                                        const char *name, const char *regtype, const char *domain, void *context);
typedef void (*DNSServiceRegisterRecordReply)(DNSServiceRef sdRef, DNSRecordRef recordRef, DNSServiceFlags flags,
                                              DNSServiceErrorType errorCode, void *context);
typedef void (*DNSServiceBrowseReply)(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                      DNSServiceErrorType errorCode, const char *serviceName, const char *regtype,
                                      const char *replyDomain, void *context);
typedef void (*DNSServiceResolveReply)(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                       DNSServiceErrorType errorCode, const char *fullname, const char *hosttarget,
                                       uint16_t port, uint16_t txtLen, const unsigned char *txtRecord, void *context);
typedef void (*DNSServiceGetAddrInfoReply)(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                           DNSServiceErrorType errorCode, const char *hostname,
                                           const struct sockaddr *address, uint32_t ttl, void *context);
typedef void (*DNSServiceQueryRecordReply)(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                           DNSServiceErrorType errorCode, const char *fullname, uint16_t rrtype,
                                           uint16_t rrclass, uint16_t rdlen, const void *rdata, uint32_t ttl,
                                           void *context);

/* the functions, as pointer types for dlsym() */
typedef int (*wb_fn_sockfd)(DNSServiceRef sdRef);
typedef DNSServiceErrorType (*wb_fn_process)(DNSServiceRef sdRef);
typedef void (*wb_fn_dealloc)(DNSServiceRef sdRef);
typedef DNSServiceErrorType (*wb_fn_register)(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                              const char *name, const char *regtype, const char *domain,
                                              const char *host, uint16_t port, uint16_t txtLen, const void *txtRecord,
                                              DNSServiceRegisterReply callBack, void *context);
typedef DNSServiceErrorType (*wb_fn_update_record)(DNSServiceRef sdRef, DNSRecordRef recordRef, DNSServiceFlags flags,
                                                   uint16_t rdlen, const void *rdata, uint32_t ttl);
typedef DNSServiceErrorType (*wb_fn_create_conn)(DNSServiceRef *sdRef);
typedef DNSServiceErrorType (*wb_fn_register_record)(DNSServiceRef sdRef, DNSRecordRef *recordRef, DNSServiceFlags flags,
                                                     uint32_t interfaceIndex, const char *fullname, uint16_t rrtype,
                                                     uint16_t rrclass, uint16_t rdlen, const void *rdata, uint32_t ttl,
                                                     DNSServiceRegisterRecordReply callBack, void *context);
typedef DNSServiceErrorType (*wb_fn_browse)(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                            const char *regtype, const char *domain, DNSServiceBrowseReply callBack,
                                            void *context);
typedef DNSServiceErrorType (*wb_fn_resolve)(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                             const char *name, const char *regtype, const char *domain,
                                             DNSServiceResolveReply callBack, void *context);
typedef DNSServiceErrorType (*wb_fn_getaddrinfo)(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                                 DNSServiceProtocol protocol, const char *hostname,
                                                 DNSServiceGetAddrInfoReply callBack, void *context);
typedef DNSServiceErrorType (*wb_fn_query_record)(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                                  const char *fullname, uint16_t rrtype, uint16_t rrclass,
                                                  DNSServiceQueryRecordReply callBack, void *context);

/* the resolved function table. getaddrinfo and query_record: at least one of them; create_conn/register_record only for an
 * own A record (host_name); update_record only for a TXT update when the pk file changes. */
typedef struct {
    void *handle;
    char loaded_from[128];
    wb_fn_sockfd sockfd;
    wb_fn_process process;
    wb_fn_dealloc dealloc;
    wb_fn_register reg;
    wb_fn_update_record update_record;
    wb_fn_create_conn create_conn;
    wb_fn_register_record register_record;
    wb_fn_browse browse;
    wb_fn_resolve resolve;
    wb_fn_getaddrinfo getaddrinfo;
    wb_fn_query_record query_record;
} wb_dnssd;

/* Load the library: the configured path when non-empty, else the platform list (QNX: libdns_sd.so.1, libdns_sd.so; macOS:
 * /usr/lib/system/libsystem_dnssd.dylib). Returns 0, or -1 with a message in err. */
int wb_dnssd_load(wb_dnssd *d, const char *path, char *err, size_t errcap);
void wb_dnssd_unload(wb_dnssd *d);

#endif

/* SPDX-License-Identifier: GPL-3.0-or-later
 * wlcp-bonjour: configuration, log, helpers. See README.md. */
#ifndef WB_H
#define WB_H

#include <stddef.h>
#include <stdint.h>

#define WB_DEFAULT_CONF "/mnt/app/wlcp/wlcp-bonjour.conf"
#define WB_DEFAULT_LOG "/mnt/ota/wlcp/logs/wlcp-bonjour.log"
#define WB_DEFAULT_PID "/ramdisk/wlcp/wlcp-bonjour.pid"
#define WB_DEFAULT_HB "/ramdisk/wlcp/wlcp-bonjour.hb"
#define WB_DEFAULT_PI_FILE "/mnt/app/wlcp/pairing/pi"
#define WB_DEFAULT_RSTATE "/ramdisk/wlcp/receiver-state"
#define WB_RSTATE_MAX 256
#define WB_DEFAULT_PK_FILE "/mnt/app/wlcp/pairing/pk.hex"

#define WB_MAX_TXT 24
#define WB_MAX_HEADERS 8
#define WB_TXT_MAX_BYTES 1300 /* keeps the TXT record inside one mDNS packet */
#define WB_LOG_CAP_MAX_KB 128
#define WB_LOG_CAP_DEFAULT_KB 32 /* the log and its .old together */
#define WB_LOG_FLOOR_KB 1024u   /* no log line while the log directory (eMMC, /mnt/ota) has less free */

/* device ID text formats (header and TXT deviceid). None of them is verified against an iPhone; see README.md. */
enum { WB_ID_COLON_UPPER, WB_ID_COLON_LOWER, WB_ID_HEX_UPPER, WB_ID_DECIMAL };

/* special TXT values */
enum { WB_TXT_LITERAL, WB_TXT_AUTO_DEVICEID, WB_TXT_AUTO_PI, WB_TXT_AUTO_PK };

typedef struct {
    char key[64];
    char val[256];
    int kind;    /* WB_TXT_* */
    int removed; /* "txt.<key> = -" removes a default key */
} wb_txt_item;

typedef struct {
    /* advertisement */
    char name[64];          /* instance name, required */
    char service_type[64];  /* default _airplay._tcp */
    char domain[64];        /* empty = default (local.) */
    char interface[32];     /* uap0 | any | localonly | <ifname> */
    unsigned port;          /* 5000 */
    char device_id[18];     /* "auto" or aa:bb:cc:dd:ee:ff */
    uint8_t device_mac[6];  /* parsed when not auto */
    int device_id_auto;
    char host_name[64];     /* empty: the daemon's own host name; else an own A record <host_name>.local. */
    char host_addr[16];     /* "auto" (IPv4 of the interface) or a dotted IPv4 */
    char pi_file[256];
    char pk_file[256];
    char receiver_state_path[256]; /* empty = off (always advertise) */
    int txt_id_format;
    wb_txt_item txt[WB_MAX_TXT];
    int ntxt;
    /* connect */
    int connect;
    char ctrl_type[64];     /* default _carplay-ctrl._tcp */
    char request_line[160];
    char header[WB_MAX_HEADERS][200];
    int header_set[WB_MAX_HEADERS]; /* 0 = default, 1 = from config, -1 = removed */
    int id_format;
    unsigned connect_timeout_ms, io_timeout_ms, retries, retry_gap_ms, resolve_timeout_ms;
    /* daemon */
    char dnssd_lib[128];
    char log_path[256];
    char pid_path[256];
    char heartbeat_path[256]; /* counter rewritten every 2 s from the select loop (.new + rename) for the guard; "" = off */
    unsigned log_cap_kb;
    unsigned backoff_max_s;
    unsigned pk_poll_s;
    int verbose;
    int test_hooks;
} wb_conf;

/* ---- configuration (wb_conf.c) ---- */
void wb_conf_defaults(wb_conf *c);
int wb_conf_set(wb_conf *c, const char *key, const char *val, char *err, size_t errcap);
int wb_conf_load(wb_conf *c, const char *path, char *err, size_t errcap);
int wb_conf_check(const wb_conf *c, char *err, size_t errcap);
int wb_parse_mac(const char *s, uint8_t mac[6]);

/* ---- log (wb_log.c) ---- */
int wb_log_open(const char *path, unsigned cap_kb, unsigned floor_kb); /* floor_kb 0 = no free-space check */
void wb_log_close(void);
void wb_log(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
void wb_log_set_verbose(int v);
void wb_logv(const char *fmt, ...) /* only with verbose = yes */
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* ---- helpers (wb_util.c) ---- */
/* "*.*.*.37" from an IPv4 in network order */
void wb_mask_ipv4(uint32_t addr_be, char *out, size_t cap);
/* first 3 characters then "..." (names of phones, hosts, own identifiers) */
void wb_mask_name(const char *s, char *out, size_t cap);
int wb_format_id(const uint8_t mac[6], int fmt, char *out, size_t cap);
int wb_parse_id_format(const char *s, int *fmt);
/* Build the TXT record bytes (length-prefixed key=value strings). The deviceid/pi/pk auto values are passed in (pk may be
 * NULL/empty: the key is then left out). Returns the length or -1 (too long). */
int wb_build_txt(const wb_conf *c, const char *deviceid, const char *pi, const char *pk, uint8_t *out, size_t cap,
                 char *err, size_t errcap);
/* Build the connect request: request line, the effective headers with %d (device ID), %h (phone IPv4), %p (phone port),
 * %% expanded, CRLF line ends and an empty line. Returns the length or -1. */
int wb_build_request(const wb_conf *c, const char *devid, const char *host, unsigned port, char *out, size_t cap);
/* the effective header template i (default or configured), NULL when none */
const char *wb_header_template(const wb_conf *c, int i);
/* pi: read the UUID from path; if missing and create != 0, write a new random one (tmp + rename). 0 ok, -1 error. */
int wb_pi_load(const char *path, int create, char out[37], char *err, size_t errcap);
/* pk: 64 hex characters (optional trailing newline) or 32 raw bytes; out = 64 lowercase hex. 1 = loaded, 0 = no file,
 * -1 = bad content. */
int wb_pk_load(const char *path, char out[65], char *err, size_t errcap);
/* interface lookups through getifaddrs(): 0 ok, -1 not found */
int wb_iface_mac(const char *ifname, uint8_t mac[6]);
int wb_iface_ipv4(const char *ifname, uint32_t *addr_be);
int wb_iface_ipv4_mask(const char *ifname, uint32_t *addr_be, uint32_t *mask_be);
/* Connect-target policy (all addresses network order, port host order; if_addr/if_mask 0 = unknown). NULL = allowed
 * (169.254/16 or inside the interface subnet); else a short reason (loopback, 0/8, multicast, broadcast, own address,
 * subnet broadcast, port 0, outside subnet). */
const char *wb_ctrl_target_refusal(uint32_t addr_be, uint32_t if_addr_be, uint32_t if_mask_be, unsigned port);
/* receiver state file written by airplayd */
enum { WB_RX_MISSING, WB_RX_INVALID, WB_RX_LISTENING, WB_RX_YIELDED, WB_RX_IDLE, WB_RX_DEAD };
int wb_rstate_read(const char *path);
/* parse "HTTP/x.y NNN ..." status line; returns the code or -1 */
int wb_status_code(const char *line);

/* ---- connect attempt (wb_ctrl.c) ---- */
/* Open TCP to addr:port (network order) with a timeout, send req, read the status line into status (NUL terminated).
 * Returns the HTTP status code, or -1 with a short reason in why. */
int wb_ctrl_attempt(uint32_t addr_be, uint16_t port_be, const char *req, size_t reqlen, unsigned connect_ms,
                    unsigned io_ms, char *status, size_t statuscap, char *why, size_t whycap);

#endif

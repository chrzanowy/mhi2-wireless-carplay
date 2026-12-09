/* SPDX-License-Identifier: GPL-3.0-or-later
 * Configuration of wlcp-bonjour: "key = value" lines, '#' comments, value taken literally after the first '=' and trimmed;
 * surround with double quotes to keep leading or trailing blanks (same style as wlcpd.conf). Unknown keys are errors.
 *
 * Default values and where they come from (all unverified against a phone talking to our receiver, see README.md):
 *  - TXT deviceid/features/flags/model/srcvers: the stock MU1316 libairplay 210.81 registration captured in QEMU by
 *    luka-dev/mib2q-carplay-rgi, docs/wireless-carplay/history/RECEIVER_IDENTITY.md ("deviceid=02:00:00:00:00:01,
 *    srcvers=210.81, features=0x44440B80,0x21, flags=0x4, model=AirPlayGeneric1,1"; that run had their feature-37 patch on).
 *  - TXT pi: same document and docs/wireless-carplay/STOCK210_RECEIVER_LIFECYCLE.md (pi appended to the stock TXT; the MFi
 *    spec R29 marks Bonjour pi as required for wireless CarPlay, as quoted there). pk: optional, their receiver sends none.
 *  - request line GET /ctrl-int/1/connect: docs/wireless-carplay/IAP2_DAEMON.md ("CarPlay Control discovery") and
 *    docs/wireless-carplay/HARDWARE_AND_DONORS.md (sequence diagram).
 *  - header AirPlay-Receiver-Device-ID carrying the receiver device ID: docs/wireless-carplay/history/RECEIVER_IDENTITY.md.
 *  - Host and Content-Length headers, the header order and the device ID text format: NOT documented there; our guess.
 *  - port 5000: stock receiver port, docs/wireless-carplay/history/BONJOUR_READINESS.md, and our own phone capture (SRV 5000).
 */
#include "wb.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONF_MAX_BYTES 16384

static const char *const default_header[WB_MAX_HEADERS] = {
    "Host: %h:%p",                     /* unverified guess (HTTP/1.1 asks for Host) */
    "AirPlay-Receiver-Device-ID: %d",  /* luka-dev RECEIVER_IDENTITY.md: header name; value format unverified */
    "Content-Length: 0",               /* unverified guess */
    NULL, NULL, NULL, NULL, NULL,
};

static void seterr(char *err, size_t cap, const char *fmt, const char *a)
{
    if (err && cap)
        snprintf(err, cap, fmt, a);
}

static void txt_default(wb_conf *c, const char *k, const char *v, int kind)
{
    wb_txt_item *t = &c->txt[c->ntxt++];
    memset(t, 0, sizeof *t);
    snprintf(t->key, sizeof t->key, "%s", k);
    snprintf(t->val, sizeof t->val, "%s", v);
    t->kind = kind;
}

void wb_conf_defaults(wb_conf *c)
{
    memset(c, 0, sizeof *c);
    strcpy(c->service_type, "_airplay._tcp");
    strcpy(c->interface, "uap0");
    c->port = 5000;
    strcpy(c->device_id, "auto");
    c->device_id_auto = 1;
    strcpy(c->host_addr, "auto");
    strcpy(c->pi_file, WB_DEFAULT_PI_FILE);
    strcpy(c->pk_file, WB_DEFAULT_PK_FILE);
    strcpy(c->receiver_state_path, WB_DEFAULT_RSTATE);
    c->txt_id_format = WB_ID_COLON_UPPER;
    txt_default(c, "deviceid", "auto", WB_TXT_AUTO_DEVICEID);
    txt_default(c, "features", "0x44440B80,0x21", WB_TXT_LITERAL);
    txt_default(c, "flags", "0x4", WB_TXT_LITERAL);
    txt_default(c, "model", "AirPlayGeneric1,1", WB_TXT_LITERAL);
    txt_default(c, "srcvers", "210.81", WB_TXT_LITERAL);
    txt_default(c, "pi", "auto", WB_TXT_AUTO_PI);
    txt_default(c, "pk", "auto", WB_TXT_AUTO_PK);
    c->connect = 1;
    strcpy(c->ctrl_type, "_carplay-ctrl._tcp");
    strcpy(c->request_line, "GET /ctrl-int/1/connect HTTP/1.1");
    c->id_format = WB_ID_COLON_UPPER;
    c->connect_timeout_ms = 3000;
    c->io_timeout_ms = 3000;
    c->retries = 2;
    c->retry_gap_ms = 1000;
    c->resolve_timeout_ms = 10000;
    strcpy(c->log_path, WB_DEFAULT_LOG);
    strcpy(c->pid_path, WB_DEFAULT_PID);
    strcpy(c->heartbeat_path, WB_DEFAULT_HB);
    c->log_cap_kb = WB_LOG_CAP_DEFAULT_KB;
    c->backoff_max_s = 30;
    c->pk_poll_s = 5;
}

const char *wb_header_template(const wb_conf *c, int i)
{
    if (i < 0 || i >= WB_MAX_HEADERS || c->header_set[i] < 0)
        return NULL;
    if (c->header_set[i] > 0)
        return c->header[i];
    return default_header[i];
}

static int parse_uint(const char *v, unsigned long lo, unsigned long hi, unsigned *out)
{
    char *e;
    unsigned long x;
    if (!*v)
        return -1;
    errno = 0;
    x = strtoul(v, &e, 10);
    if (errno || *e || x < lo || x > hi)
        return -1;
    *out = (unsigned)x;
    return 0;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true"))
        *out = 1;
    else if (!strcmp(v, "0") || !strcmp(v, "no") || !strcmp(v, "off") || !strcmp(v, "false"))
        *out = 0;
    else
        return -1;
    return 0;
}

static int parse_str(char *dst, size_t cap, const char *v)
{
    if (strlen(v) >= cap)
        return -1;
    strcpy(dst, v);
    return 0;
}

/* printable ASCII only, no control characters (nothing may inject CR/LF into the request or odd bytes into a record) */
static int printable(const char *v)
{
    for (; *v; v++)
        if ((unsigned char)*v < 0x20 || (unsigned char)*v > 0x7e)
            return 0;
    return 1;
}

static int path_ok(const char *v)
{
    const char *p;
    if (v[0] != '/' || !v[1])
        return 0;
    for (p = v; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("._/+-", *p))
            return 0;
    return 1;
}

/* _name._tcp or _name._udp, name letters/digits/hyphen, 1..15 characters */
static int svctype_ok(const char *v)
{
    const char *dot = strchr(v, '.');
    size_t n;
    const char *p;
    if (v[0] != '_' || !dot)
        return 0;
    n = (size_t)(dot - v - 1);
    if (n < 1 || n > 15)
        return 0;
    for (p = v + 1; p < dot; p++)
        if (!isalnum((unsigned char)*p) && *p != '-')
            return 0;
    return !strcmp(dot, "._tcp") || !strcmp(dot, "._udp");
}

static int ifname_ok(const char *v)
{
    const char *p;
    if (!*v)
        return 0;
    for (p = v; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.')
            return 0;
    return 1;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

int wb_parse_mac(const char *v, uint8_t mac[6])
{
    int i;
    if (strlen(v) != 17)
        return -1;
    for (i = 0; i < 6; i++) {
        int a = hexval(v[3 * i]), b = hexval(v[3 * i + 1]);
        if (a < 0 || b < 0 || (i < 5 && v[3 * i + 2] != ':'))
            return -1;
        mac[i] = (uint8_t)(a * 16 + b);
    }
    return 0;
}

static int ipv4_ok(const char *v)
{
    unsigned a[4];
    char tail;
    if (sscanf(v, "%u.%u.%u.%u%c", &a[0], &a[1], &a[2], &a[3], &tail) != 4)
        return 0;
    return a[0] < 256 && a[1] < 256 && a[2] < 256 && a[3] < 256;
}

/* a DNS label for the own host name: letters, digits, hyphen, 1..63 */
static int label_ok(const char *v)
{
    const char *p;
    if (!*v || strlen(v) > 63 || *v == '-')
        return 0;
    for (p = v; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '-')
            return 0;
    return 1;
}

static int set_txt(wb_conf *c, const char *k, const char *v, char *err, size_t errcap)
{
    int i, kind = WB_TXT_LITERAL;
    wb_txt_item *t = NULL;
    if (!*k || strlen(k) >= sizeof c->txt[0].key || strchr(k, '=') || !printable(k)) {
        seterr(err, errcap, "bad TXT key '%s'", k);
        return -1;
    }
    if (!printable(v) || strlen(v) >= sizeof c->txt[0].val) {
        seterr(err, errcap, "bad value of txt.%s", k);
        return -1;
    }
    if (!strcmp(v, "auto")) {
        if (!strcmp(k, "deviceid"))
            kind = WB_TXT_AUTO_DEVICEID;
        else if (!strcmp(k, "pi"))
            kind = WB_TXT_AUTO_PI;
        else if (!strcmp(k, "pk"))
            kind = WB_TXT_AUTO_PK;
        else {
            seterr(err, errcap, "txt.%s: 'auto' is only for deviceid, pi and pk", k);
            return -1;
        }
    }
    for (i = 0; i < c->ntxt; i++)
        if (!strcmp(c->txt[i].key, k))
            t = &c->txt[i];
    if (!t) {
        if (c->ntxt >= WB_MAX_TXT) {
            seterr(err, errcap, "too many TXT keys (at txt.%s)", k);
            return -1;
        }
        t = &c->txt[c->ntxt++];
        memset(t, 0, sizeof *t);
        strcpy(t->key, k);
    }
    t->removed = !strcmp(v, "-");
    t->kind = t->removed ? WB_TXT_LITERAL : kind;
    strcpy(t->val, v);
    return 0;
}

static int set_header(wb_conf *c, const char *k, const char *v, char *err, size_t errcap)
{
    unsigned n;
    const char *colon, *sp;
    if (parse_uint(k, 1, WB_MAX_HEADERS, &n)) {
        seterr(err, errcap, "bad header slot 'header.%s' (1..8)", k);
        return -1;
    }
    if (!strcmp(v, "-")) {
        c->header_set[n - 1] = -1;
        return 0;
    }
    colon = strchr(v, ':');
    sp = strchr(v, ' ');
    if (!printable(v) || !colon || colon == v || strlen(v) >= sizeof c->header[0] || (sp && sp < colon)) {
        seterr(err, errcap, "header.%s must be 'Name: value' (printable, no blank in the name)", k);
        return -1;
    }
    strcpy(c->header[n - 1], v);
    c->header_set[n - 1] = 1;
    return 0;
}

int wb_conf_set(wb_conf *c, const char *k, const char *v, char *err, size_t errcap)
{
    int ok = -1, b;
    if (!strncmp(k, "txt.", 4))
        return set_txt(c, k + 4, v, err, errcap);
    if (!strncmp(k, "header.", 7))
        return set_header(c, k + 7, v, err, errcap);
    if (!strcmp(k, "name"))
        ok = (*v && printable(v) && strlen(v) <= 63) ? parse_str(c->name, sizeof c->name, v) : -1;
    else if (!strcmp(k, "service_type"))
        ok = svctype_ok(v) ? parse_str(c->service_type, sizeof c->service_type, v) : -1;
    else if (!strcmp(k, "ctrl_type"))
        ok = svctype_ok(v) ? parse_str(c->ctrl_type, sizeof c->ctrl_type, v) : -1;
    else if (!strcmp(k, "domain"))
        ok = printable(v) ? parse_str(c->domain, sizeof c->domain, v) : -1;
    else if (!strcmp(k, "interface"))
        ok = ifname_ok(v) ? parse_str(c->interface, sizeof c->interface, v) : -1;
    else if (!strcmp(k, "port"))
        ok = parse_uint(v, 1, 65535, &c->port);
    else if (!strcmp(k, "device_id")) {
        if (!strcmp(v, "auto")) {
            c->device_id_auto = 1;
            ok = parse_str(c->device_id, sizeof c->device_id, v);
        } else if (!wb_parse_mac(v, c->device_mac)) {
            c->device_id_auto = 0;
            ok = parse_str(c->device_id, sizeof c->device_id, v);
        }
    } else if (!strcmp(k, "host_name"))
        ok = (!*v || label_ok(v)) ? parse_str(c->host_name, sizeof c->host_name, v) : -1;
    else if (!strcmp(k, "host_addr"))
        ok = (!strcmp(v, "auto") || ipv4_ok(v)) ? parse_str(c->host_addr, sizeof c->host_addr, v) : -1;
    else if (!strcmp(k, "pi_file"))
        ok = (!*v || path_ok(v)) ? parse_str(c->pi_file, sizeof c->pi_file, v) : -1;
    else if (!strcmp(k, "pk_file"))
        ok = (!*v || path_ok(v)) ? parse_str(c->pk_file, sizeof c->pk_file, v) : -1;
    else if (!strcmp(k, "receiver_state_path"))
        ok = (!*v || path_ok(v)) ? parse_str(c->receiver_state_path, sizeof c->receiver_state_path, v) : -1;
    else if (!strcmp(k, "txt_id_format"))
        ok = wb_parse_id_format(v, &c->txt_id_format);
    else if (!strcmp(k, "id_format"))
        ok = wb_parse_id_format(v, &c->id_format);
    else if (!strcmp(k, "connect")) {
        ok = parse_bool(v, &b);
        c->connect = b;
    } else if (!strcmp(k, "request_line")) {
        const char *sp = strchr(v, ' ');
        ok = (printable(v) && sp && sp != v && sp[1] == '/') ? parse_str(c->request_line, sizeof c->request_line, v) : -1;
    } else if (!strcmp(k, "connect_timeout_ms"))
        ok = parse_uint(v, 100, 4000, &c->connect_timeout_ms); /* one attempt blocks the loop: connect + io <= 8 s (heartbeat) */
    else if (!strcmp(k, "io_timeout_ms"))
        ok = parse_uint(v, 100, 4000, &c->io_timeout_ms);
    else if (!strcmp(k, "retries"))
        ok = parse_uint(v, 0, 5, &c->retries);
    else if (!strcmp(k, "retry_gap_ms"))
        ok = parse_uint(v, 100, 30000, &c->retry_gap_ms);
    else if (!strcmp(k, "resolve_timeout_ms"))
        ok = parse_uint(v, 500, 60000, &c->resolve_timeout_ms);
    else if (!strcmp(k, "dnssd_lib"))
        ok = (!*v || (printable(v) && !strchr(v, ' '))) ? parse_str(c->dnssd_lib, sizeof c->dnssd_lib, v) : -1;
    else if (!strcmp(k, "log_path"))
        ok = path_ok(v) ? parse_str(c->log_path, sizeof c->log_path, v) : -1;
    else if (!strcmp(k, "pid_path"))
        ok = path_ok(v) ? parse_str(c->pid_path, sizeof c->pid_path, v) : -1;
    else if (!strcmp(k, "heartbeat_path"))
        ok = (!*v || path_ok(v)) ? parse_str(c->heartbeat_path, sizeof c->heartbeat_path, v) : -1;
    else if (!strcmp(k, "log_cap_kb"))
        ok = parse_uint(v, 8, WB_LOG_CAP_MAX_KB, &c->log_cap_kb);
    else if (!strcmp(k, "backoff_max_s"))
        ok = parse_uint(v, 1, 300, &c->backoff_max_s);
    else if (!strcmp(k, "pk_poll_s"))
        ok = parse_uint(v, 0, 3600, &c->pk_poll_s);
    else if (!strcmp(k, "verbose")) {
        ok = parse_bool(v, &b);
        c->verbose = b;
    } else if (!strcmp(k, "test_hooks")) {
        ok = parse_bool(v, &b);
        c->test_hooks = b;
    } else {
        seterr(err, errcap, "unknown key '%s'", k);
        return -1;
    }
    if (ok)
        seterr(err, errcap, "bad value for '%s'", k);
    return ok;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

int wb_conf_load(wb_conf *c, const char *path, char *err, size_t errcap)
{
    FILE *f = fopen(path, "r");
    char line[512], msg[160];
    unsigned lineno = 0;
    long total = 0;
    if (!f) {
        seterr(err, errcap, "cannot open config %s", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *k, *v, *eq;
        size_t n = strlen(line);
        lineno++;
        total += (long)n;
        if (total > CONF_MAX_BYTES) {
            seterr(err, errcap, "%s: config too large", path);
            fclose(f);
            return -1;
        }
        if (n && line[n - 1] != '\n' && !feof(f)) {
            snprintf(err, errcap, "line %u: too long", lineno);
            fclose(f);
            return -1;
        }
        k = trim(line);
        if (!*k || *k == '#')
            continue;
        eq = strchr(k, '=');
        if (!eq) {
            snprintf(err, errcap, "line %u: expected key = value", lineno);
            fclose(f);
            return -1;
        }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        n = strlen(v);
        if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
            v[n - 1] = 0;
            v++;
        }
        if (wb_conf_set(c, k, v, msg, sizeof msg)) {
            snprintf(err, errcap, "line %u: %s", lineno, msg);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return 0;
}

int wb_conf_check(const wb_conf *c, char *err, size_t errcap)
{
    int i;
    if (!c->name[0]) {
        seterr(err, errcap, "%s", "'name' is required");
        return -1;
    }
    for (i = 0; i < c->ntxt; i++) {
        const wb_txt_item *t = &c->txt[i];
        if (t->removed)
            continue;
        if (t->kind == WB_TXT_AUTO_PI && !c->pi_file[0]) {
            seterr(err, errcap, "%s", "txt.pi = auto needs pi_file");
            return -1;
        }
        if (strlen(t->key) + 1 + strlen(t->val) > 255) {
            seterr(err, errcap, "TXT entry %s longer than 255 bytes", t->key);
            return -1;
        }
    }
    if (c->host_name[0] && !strcmp(c->host_addr, "auto") &&
        (!strcmp(c->interface, "any") || !strcmp(c->interface, "localonly"))) {
        seterr(err, errcap, "%s", "host_addr = auto needs a real interface");
        return -1;
    }
    if (c->device_id_auto && (!strcmp(c->interface, "any") || !strcmp(c->interface, "localonly"))) {
        seterr(err, errcap, "%s", "device_id = auto needs a real interface");
        return -1;
    }
    return 0;
}

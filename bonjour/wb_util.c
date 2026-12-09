/* SPDX-License-Identifier: GPL-3.0-or-later
 * Helpers of wlcp-bonjour: masking, device ID formats, TXT record, connect request, pi/pk files, interface lookups. */
#include "wb.h"

#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <unistd.h>
#ifdef AF_LINK
#include <net/if_dl.h>
#endif

static void seterr(char *err, size_t cap, const char *fmt, const char *a)
{
    if (err && cap)
        snprintf(err, cap, fmt, a);
}

void wb_mask_ipv4(uint32_t addr_be, char *out, size_t cap)
{
    const uint8_t *b = (const uint8_t *)&addr_be;
    snprintf(out, cap, "*.*.*.%u", (unsigned)b[3]);
}

void wb_mask_name(const char *s, char *out, size_t cap)
{
    size_t n = s ? strlen(s) : 0, keep = n > 3 ? 3 : (n ? n - 1 : 0);
    if (!cap)
        return;
    snprintf(out, cap, "%.*s...", (int)keep, s ? s : "");
}

int wb_parse_id_format(const char *s, int *fmt)
{
    if (!strcmp(s, "colon_upper"))
        *fmt = WB_ID_COLON_UPPER;
    else if (!strcmp(s, "colon_lower"))
        *fmt = WB_ID_COLON_LOWER;
    else if (!strcmp(s, "hex_upper"))
        *fmt = WB_ID_HEX_UPPER;
    else if (!strcmp(s, "decimal"))
        *fmt = WB_ID_DECIMAL;
    else
        return -1;
    return 0;
}

int wb_format_id(const uint8_t m[6], int fmt, char *out, size_t cap)
{
    unsigned long long v = 0;
    int i, n;
    switch (fmt) {
    case WB_ID_COLON_UPPER:
        n = snprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        break;
    case WB_ID_COLON_LOWER:
        n = snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
        break;
    case WB_ID_HEX_UPPER:
        n = snprintf(out, cap, "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        break;
    case WB_ID_DECIMAL:
        for (i = 0; i < 6; i++)
            v = (v << 8) | m[i];
        n = snprintf(out, cap, "%llu", v);
        break;
    default:
        return -1;
    }
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

int wb_build_txt(const wb_conf *c, const char *deviceid, const char *pi, const char *pk, uint8_t *out, size_t cap,
                 char *err, size_t errcap)
{
    size_t len = 0;
    int i;
    for (i = 0; i < c->ntxt; i++) {
        const wb_txt_item *t = &c->txt[i];
        const char *v = t->val;
        size_t kl, vl;
        if (t->removed)
            continue;
        if (t->kind == WB_TXT_AUTO_DEVICEID)
            v = deviceid;
        else if (t->kind == WB_TXT_AUTO_PI)
            v = pi;
        else if (t->kind == WB_TXT_AUTO_PK) {
            if (!pk || !*pk)
                continue; /* optional: no key file yet */
            v = pk;
        }
        if (!v) {
            seterr(err, errcap, "no value for TXT key %s", t->key);
            return -1;
        }
        kl = strlen(t->key);
        vl = strlen(v);
        if (kl + 1 + vl > 255) {
            seterr(err, errcap, "TXT entry %s longer than 255 bytes", t->key);
            return -1;
        }
        if (len + 2 + kl + vl > cap || len + 2 + kl + vl > WB_TXT_MAX_BYTES) {
            seterr(err, errcap, "%s", "TXT record too long");
            return -1;
        }
        out[len++] = (uint8_t)(kl + 1 + vl);
        memcpy(out + len, t->key, kl);
        len += kl;
        out[len++] = '=';
        memcpy(out + len, v, vl);
        len += vl;
    }
    if (!len) { /* an empty TXT record is one empty string */
        if (cap < 1)
            return -1;
        out[len++] = 0;
    }
    return (int)len;
}

static int expand(const char *tpl, const char *devid, const char *host, unsigned port, char *out, size_t cap, size_t *pos)
{
    const char *p;
    char num[8];
    for (p = tpl; *p; p++) {
        const char *ins = NULL;
        char one[2] = {0, 0};
        if (*p == '%' && p[1]) {
            p++;
            if (*p == 'd')
                ins = devid;
            else if (*p == 'h')
                ins = host;
            else if (*p == 'p') {
                snprintf(num, sizeof num, "%u", port);
                ins = num;
            } else if (*p == '%')
                ins = "%";
            else
                return -1; /* unknown placeholder */
        } else {
            one[0] = *p;
            ins = one;
        }
        if (*pos + strlen(ins) >= cap)
            return -1;
        memcpy(out + *pos, ins, strlen(ins));
        *pos += strlen(ins);
    }
    return 0;
}

int wb_build_request(const wb_conf *c, const char *devid, const char *host, unsigned port, char *out, size_t cap)
{
    size_t pos = 0;
    int i;
    if (expand(c->request_line, devid, host, port, out, cap, &pos) || expand("\r\n", "", "", 0, out, cap, &pos))
        return -1;
    for (i = 0; i < WB_MAX_HEADERS; i++) {
        const char *h = wb_header_template(c, i);
        if (!h)
            continue;
        if (expand(h, devid, host, port, out, cap, &pos) || expand("\r\n", "", "", 0, out, cap, &pos))
            return -1;
    }
    if (expand("\r\n", "", "", 0, out, cap, &pos))
        return -1;
    out[pos] = 0;
    return (int)pos;
}

static int uuid_ok(const char *s)
{
    int i;
    if (strlen(s) != 36)
        return 0;
    for (i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-')
                return 0;
        } else if (!strchr("0123456789abcdefABCDEF", s[i]))
            return 0;
    }
    return 1;
}

static int read_small(const char *path, char *buf, size_t cap, size_t *n)
{
    int fd = open(path, O_RDONLY);
    ssize_t r;
    size_t got = 0;
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    while (got < cap && (r = read(fd, buf + got, cap - got)) > 0)
        got += (size_t)r;
    close(fd);
    *n = got;
    return 1;
}

int wb_pi_load(const char *path, int create, char out[37], char *err, size_t errcap)
{
    char buf[64], tmp[300];
    uint8_t r[16];
    size_t n = 0;
    int fd, rc = read_small(path, buf, sizeof buf - 1, &n);
    if (rc < 0) {
        seterr(err, errcap, "cannot read pi file %s", path);
        return -1;
    }
    if (rc > 0) {
        buf[n] = 0;
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
            buf[--n] = 0;
        if (!uuid_ok(buf)) {
            seterr(err, errcap, "pi file %s does not hold a UUID", path);
            return -1;
        }
        memcpy(out, buf, 37);
        return 0;
    }
    if (!create) {
        seterr(err, errcap, "pi file %s missing (created at start)", path);
        return -1;
    }
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, r, sizeof r) != (ssize_t)sizeof r) {
        if (fd >= 0)
            close(fd);
        seterr(err, errcap, "%s", "no random source for pi");
        return -1;
    }
    close(fd);
    r[6] = (uint8_t)((r[6] & 0x0f) | 0x40); /* version 4 */
    r[8] = (uint8_t)((r[8] & 0x3f) | 0x80); /* RFC 4122 variant */
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4],
             r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        seterr(err, errcap, "cannot write pi file %s", path);
        return -1;
    }
    if (write(fd, out, 36) != 36 || write(fd, "\n", 1) != 1 || fsync(fd)) {
        close(fd);
        unlink(tmp);
        seterr(err, errcap, "cannot write pi file %s", path);
        return -1;
    }
    if (close(fd) || rename(tmp, path)) {
        unlink(tmp);
        seterr(err, errcap, "cannot write pi file %s", path);
        return -1;
    }
    return 0;
}

int wb_pk_load(const char *path, char out[65], char *err, size_t errcap)
{
    char buf[80];
    size_t n = 0, i;
    int rc = read_small(path, buf, sizeof buf - 1, &n);
    if (rc <= 0) {
        if (rc < 0)
            seterr(err, errcap, "cannot read pk file %s", path);
        return rc;
    }
    buf[n] = 0;
    if (n == 32) { /* raw key bytes (checked before trimming: a raw key may end in 0x0a) */
        for (i = 0; i < 32; i++)
            snprintf(out + 2 * i, 3, "%02x", (unsigned char)buf[i]);
        return 1;
    }
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    if (n != 64) {
        seterr(err, errcap, "pk file %s: expected 64 hex characters or 32 bytes", path);
        return -1;
    }
    for (i = 0; i < 64; i++) {
        if (!strchr("0123456789abcdefABCDEF", buf[i])) {
            seterr(err, errcap, "pk file %s: not hex", path);
            return -1;
        }
        out[i] = (char)((buf[i] >= 'A' && buf[i] <= 'F') ? buf[i] - 'A' + 'a' : buf[i]);
    }
    out[64] = 0;
    return 1;
}

int wb_iface_mac(const char *ifname, uint8_t mac[6])
{
#ifdef AF_LINK
    struct ifaddrs *ifa, *p;
    int rc = -1;
    if (getifaddrs(&ifa))
        return -1;
    for (p = ifa; p; p = p->ifa_next) {
        const struct sockaddr_dl *dl;
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_LINK || strcmp(p->ifa_name, ifname))
            continue;
        dl = (const struct sockaddr_dl *)(const void *)p->ifa_addr;
        if (dl->sdl_alen == 6) {
            memcpy(mac, LLADDR(dl), 6);
            rc = 0;
            break;
        }
    }
    freeifaddrs(ifa);
    return rc;
#else
    (void)ifname;
    (void)mac;
    return -1;
#endif
}

int wb_iface_ipv4(const char *ifname, uint32_t *addr_be)
{
    struct ifaddrs *ifa, *p;
    int rc = -1;
    if (getifaddrs(&ifa))
        return -1;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || strcmp(p->ifa_name, ifname))
            continue;
        *addr_be = ((const struct sockaddr_in *)(const void *)p->ifa_addr)->sin_addr.s_addr;
        rc = 0;
        break;
    }
    freeifaddrs(ifa);
    return rc;
}

int wb_iface_ipv4_mask(const char *ifname, uint32_t *addr_be, uint32_t *mask_be)
{
    struct ifaddrs *ifa, *p;
    int rc = -1;
    if (getifaddrs(&ifa))
        return -1;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || !p->ifa_netmask || p->ifa_addr->sa_family != AF_INET || strcmp(p->ifa_name, ifname))
            continue;
        *addr_be = ((const struct sockaddr_in *)(const void *)p->ifa_addr)->sin_addr.s_addr;
        *mask_be = ((const struct sockaddr_in *)(const void *)p->ifa_netmask)->sin_addr.s_addr;
        rc = 0;
        break;
    }
    freeifaddrs(ifa);
    return rc;
}

const char *wb_ctrl_target_refusal(uint32_t addr_be, uint32_t if_addr_be, uint32_t if_mask_be, unsigned port)
{
    uint32_t a = ntohl(addr_be), ia = ntohl(if_addr_be), m = ntohl(if_mask_be);
    if (port == 0 || port > 65535)
        return "port 0";
    if ((a >> 24) == 127)
        return "loopback";
    if ((a >> 24) == 0)
        return "0.0.0.0/8";
    if ((a >> 28) == 0xE)
        return "multicast";
    if (a == 0xFFFFFFFFu)
        return "broadcast";
    if (if_addr_be && if_mask_be) {
        if (a == ia)
            return "own address";
        if (a == (ia | ~m))
            return "subnet broadcast";
    }
    if ((a >> 16) == 0xA9FEu)
        return NULL; /* 169.254/16 */
    if (if_addr_be && if_mask_be && (a & m) == (ia & m))
        return NULL;
    return "outside the interface subnet";
}

/* ---- receiver state file ---- */
static int pid_alive(long pid)
{
    if (pid <= 0 || pid > 0x7fffffffL)
        return 0;
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

int wb_rstate_read(const char *path)
{
    char buf[WB_RSTATE_MAX + 2], *line, *save = NULL;
    size_t n = 0;
    ssize_t r;
    int fd, v = 0, st = WB_RX_INVALID;
    long pid = 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? WB_RX_MISSING : WB_RX_INVALID;
    while (n < sizeof buf - 1 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0)
        n += (size_t)r;
    close(fd);
    if (n > WB_RSTATE_MAX)
        return WB_RX_INVALID;
    buf[n] = 0;
    st = WB_RX_INVALID;
    {
        int state = -1;
        for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (!strncmp(line, "v=", 2))
                v = !strcmp(line + 2, "1");
            else if (!strncmp(line, "state=", 6)) {
                if (!strcmp(line + 6, "listening"))
                    state = WB_RX_LISTENING;
                else if (!strcmp(line + 6, "yielded"))
                    state = WB_RX_YIELDED;
                else if (!strcmp(line + 6, "idle"))
                    state = WB_RX_IDLE;
                else
                    state = -1;
            } else if (!strncmp(line, "pid=", 4)) {
                char *e;
                errno = 0;
                pid = strtol(line + 4, &e, 10);
                if (errno || *e || e == line + 4)
                    pid = 0;
            }
        }
        if (!v || state < 0)
            return WB_RX_INVALID;
        st = state;
    }
    if (st == WB_RX_LISTENING && !pid_alive(pid))
        return WB_RX_DEAD;
    return st;
}

int wb_status_code(const char *line)
{
    int code;
    char tail;
    if (strncmp(line, "HTTP/", 5) && strncmp(line, "RTSP/", 5))
        return -1;
    line = strchr(line, ' ');
    if (!line || sscanf(line, " %3d%c", &code, &tail) < 1 || code < 100 || code > 999)
        return -1;
    return code;
}

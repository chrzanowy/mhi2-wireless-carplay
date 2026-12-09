/* SPDX-License-Identifier: GPL-3.0-or-later
 * bt-phone identity file. See wlcp_btphone.h. */
#include "wlcp_btphone.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int hexv(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

int wlcp_btphone_parse_bt(const iap2_param *p, char out[WLCP_BTPHONE_BT_LEN + 1])
{
    uint8_t b[6];
    size_t n = p->len, i;
    const uint8_t *d = p->data;
    out[0] = 0;
    if (n && d[n - 1] == 0)
        n--;
    if (p->len == 6) { /* raw address (a 6-byte text cannot be an address) */
        memcpy(b, d, 6);
    } else if (n == 17) {
        for (i = 0; i < 6; i++) {
            int a = hexv(d[3 * i]), c = hexv(d[3 * i + 1]);
            if (a < 0 || c < 0 || (i < 5 && d[3 * i + 2] != ':' && d[3 * i + 2] != '-'))
                return -1;
            b[i] = (uint8_t)(a * 16 + c);
        }
    } else if (n == 12) {
        for (i = 0; i < 6; i++) {
            int a = hexv(d[2 * i]), c = hexv(d[2 * i + 1]);
            if (a < 0 || c < 0)
                return -1;
            b[i] = (uint8_t)(a * 16 + c);
        }
    } else
        return -1;
    snprintf(out, WLCP_BTPHONE_BT_LEN + 1, "%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
    return 0;
}

void wlcp_btphone_clean_id(const iap2_param *p, char out[WLCP_BTPHONE_ID_MAX + 1])
{
    size_t i, k = 0;
    for (i = 0; i < p->len && k < WLCP_BTPHONE_ID_MAX; i++) {
        uint8_t ch = p->data[i];
        if (isalnum(ch) || ch == '.' || ch == '_' || ch == ':' || ch == '-')
            out[k++] = (char)ch;
    }
    if (!k)
        out[k++] = '-';
    out[k] = 0;
}

void wlcp_btphone_mask(const char *bt, char out[WLCP_BTPHONE_BT_LEN + 1])
{
    if (!bt || strlen(bt) != WLCP_BTPHONE_BT_LEN) {
        strcpy(out, "-");
        return;
    }
    snprintf(out, WLCP_BTPHONE_BT_LEN + 1, "%.2s:%.2s:..:..:..:%.2s", bt, bt + 3, bt + 15);
}

static void tmp_path(const char *path, char *tmp, size_t cap) { snprintf(tmp, cap, "%s.tmp", path); }

int wlcp_btphone_write(const char *path, const char *bt, const char *id, uint64_t ts_ms, const uint64_t *wifi_ts_ms,
                       const uint8_t *mac)
{
    char tmp[260], line[224], wts[40] = "", ms[32] = "";
    int n, fd;
    if (!path || !*path || strlen(path) + 5 > sizeof tmp)
        return -1;
    if (wifi_ts_ms)
        snprintf(wts, sizeof wts, " wifi_ts_ms=%llu", (unsigned long long)*wifi_ts_ms);
    if (mac)
        snprintf(ms, sizeof ms, " mac=%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    n = snprintf(line, sizeof line, "v=1 bt=%s id=%s ts_ms=%llu%s%s\n", bt && *bt ? bt : "-", id && *id ? id : "-",
                 (unsigned long long)ts_ms, wts, ms);
    memset(ms, 0, sizeof ms);
    if (n < 0 || (size_t)n >= sizeof line) {
        memset(line, 0, sizeof line);
        return -1;
    }
    tmp_path(path, tmp, sizeof tmp);
    unlink(tmp);
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return -1;
    fchmod(fd, 0600); /* regardless of the umask */
    if (write(fd, line, (size_t)n) != n) {
        memset(line, 0, sizeof line);
        close(fd);
        unlink(tmp);
        return -1;
    }
    memset(line, 0, sizeof line);
    if (close(fd) || rename(tmp, path)) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

void wlcp_btphone_remove(const char *path)
{
    char tmp[260];
    if (!path || !*path || strlen(path) + 5 > sizeof tmp)
        return;
    unlink(path);
    tmp_path(path, tmp, sizeof tmp);
    unlink(tmp);
}

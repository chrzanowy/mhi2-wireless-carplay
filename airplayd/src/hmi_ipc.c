/* SPDX-License-Identifier: GPL-3.0-or-later */
/* HMI session and request files, see hmi_ipc.h. */
#include "hmi_ipc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wl_file.h"
#include "wlcp_log.h"

static void mkdir_parent(const char *path)
{
    char d[200];
    char *sl;
    size_t n = strlen(path);
    if (n >= sizeof d)
        return;
    memcpy(d, path, n + 1);
    sl = strrchr(d, '/');
    if (!sl || sl == d)
        return;
    *sl = 0;
    if (mkdir(d, 0755) == 0 || errno == EEXIST)
        return;
    {   /* one level more (/ramdisk/wlcp, then /ramdisk/wlcp/hmi) */
        char *up = strrchr(d, '/');
        if (up && up != d) {
            *up = 0;
            mkdir(d, 0755);
            *up = '/';
            mkdir(d, 0755);
        }
    }
}

typedef struct {
    char hmi[24], req[16], id[40];
    unsigned long seq;
    int v, have_seq;
} req_file;

static int read_request(const char *path, req_file *r)
{
    char buf[1100], *line, *save = NULL;
    size_t n;
    FILE *f = fopen(path, "r");
    memset(r, 0, sizeof *r);
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n > 1024)
        return -1;
    buf[n] = 0;
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        size_t l = strlen(line);
        if (l && line[l - 1] == '\r')
            line[l - 1] = 0;
        if (!eq)
            continue;
        *eq++ = 0;
        if (!strcmp(line, "v"))
            r->v = atoi(eq);
        else if (!strcmp(line, "hmi"))
            snprintf(r->hmi, sizeof r->hmi, "%s", eq);
        else if (!strcmp(line, "seq")) {
            char *e;
            r->seq = strtoul(eq, &e, 10);
            r->have_seq = *eq && !*e;
        } else if (!strcmp(line, "req"))
            snprintf(r->req, sizeof r->req, "%s", eq);
        else if (!strcmp(line, "id"))
            snprintf(r->id, sizeof r->id, "%s", eq);
    }
    return r->v == 1 && r->have_seq && r->hmi[0] && r->req[0] ? 0 : -1;
}

/* our file away; one that cannot be removed stays noted (on_disk) and hmi_tick tries again */
static void remove_file(hmi_ipc *h)
{
    if (h->on_disk && (unlink(h->session_path) == 0 || errno == ENOENT || errno == ENOTDIR))
        h->on_disk = 0;
}

void hmi_init(hmi_ipc *h, const char *session_path, const char *request_path, unsigned refresh_ms)
{
    req_file r;
    memset(h, 0, sizeof *h);
    snprintf(h->session_path, sizeof h->session_path, "%s", session_path ? session_path : "");
    snprintf(h->request_path, sizeof h->request_path, "%s", request_path ? request_path : "");
    h->refresh_ms = refresh_ms ? refresh_ms : 2000;
    if (h->refresh_ms > 5000)
        h->refresh_ms = 5000;
    if (h->session_path[0]) {
        mkdir_parent(h->session_path);
        h->on_disk = 1; /* a file of an earlier run describes no session of ours */
        remove_file(h);
    }
    if (h->request_path[0] && read_request(h->request_path, &r) == 0) {
        h->have_seen = 1;
        memcpy(h->seen_hmi, r.hmi, sizeof h->seen_hmi);
        h->seen_seq = r.seq;
    }
}

void hmi_new_id(hmi_ipc *h, uint64_t now_ms)
{
    static unsigned counter;
    snprintf(h->id, sizeof h->id, "ap%lx-%u", (unsigned long)(now_ms & 0xffffffffu), ++counter);
}

int hmi_normalize_bt(const char *in, char out[18])
{
    char hex[12];
    size_t i, k = 0;
    if (!in)
        return -1;
    for (i = 0; in[i]; i++) {
        char c = in[i];
        if (c == ':' || c == '-')
            continue;
        if (c >= 'a' && c <= 'f')
            c = (char)(c - 'a' + 'A');
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) || k >= 12)
            return -1;
        hex[k++] = c;
    }
    if (k != 12)
        return -1;
    for (i = 0; i < 6; i++) {
        out[i * 3] = hex[i * 2];
        out[i * 3 + 1] = hex[i * 2 + 1];
        out[i * 3 + 2] = i < 5 ? ':' : 0;
    }
    return 0;
}

/* printable characters only (no line breaks: one key per line), at most cap-1 bytes */
static void clean_copy(char *dst, size_t cap, const char *src)
{
    size_t k = 0;
    for (; *src && k + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c < 0x20 || c == 0x7f)
            continue;
        dst[k++] = (char)c;
    }
    dst[k] = 0;
}

/* the supervisor's hint file: 1 when it holds the line hotspot=want (at most 256 bytes; other lines are ignored) */
static int read_hint(hmi_ipc *h)
{
    char buf[260], *line, *save = NULL;
    size_t n;
    unsigned junk = 0;
    int want = 0;
    FILE *f = fopen(h->hint_path, "r");
    if (!f) {
        h->hint_junk_logged = 0;
        return 0;
    }
    n = fread(buf, 1, 257, f);
    fclose(f);
    if (n > 256) {
        h->hint_ignored++;
        if (!h->hint_junk_logged)
            wlcp_log(WL_DEBUG, "%s", "hmi: hint file larger than 256 bytes, ignored");
        h->hint_junk_logged = 1;
        return 0;
    }
    buf[n] = 0;
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t l = strlen(line);
        if (l && line[l - 1] == '\r')
            line[--l] = 0;
        if (!l)
            continue;
        if (!strcmp(line, "hotspot=want"))
            want = 1;
        else
            junk++;
    }
    if (junk) {
        h->hint_ignored += junk;
        if (!h->hint_junk_logged)
            wlcp_log(WL_DEBUG, "hmi: hint file: %u line(s) other than hotspot=want ignored", junk);
        h->hint_junk_logged = 1;
    }
    return want;
}

static void hint_update(hmi_ipc *h)
{
    int want = h->hint_path[0] ? read_hint(h) : 0;
    if (want != h->hint)
        wlcp_log(WL_INFO, "hmi: hint hotspot=want %s", want ? "set: passed on to the HMI" : "gone");
    h->hint = want;
}

static int put_file(hmi_ipc *h, const char *buf, int n)
{
    int r = wl_file_replace(h->session_path, buf, (size_t)n, 0666, WL_FILE_NOSYNC);
    if (r && errno == ENOENT) { /* the directory is not there (yet, or any more) */
        mkdir_parent(h->session_path);
        r = wl_file_replace(h->session_path, buf, (size_t)n, 0666, WL_FILE_NOSYNC);
    }
    if (r) {
        h->write_errors++;
        return -1;
    }
    h->writes++;
    h->on_disk = 1;
    return 0;
}

static int write_file(hmi_ipc *h, uint64_t now_ms)
{
    char buf[1100];
    int n;
    if (!h->session_path[0])
        return 0;
    wl_deadline_set(&h->rewrite, now_ms, h->refresh_ms); /* a failed write too waits for its turn: no busy loop on a full ramdisk */
    hint_update(h);
    /* modereq=prio: the command port takes the HMI's transfer priority as a 4th word of "modes" (IPC.md); the HMI package
       echoes the phone's answer to a screen request only with it */
    n = snprintf(buf, sizeof buf, "v=1\nid=%s\nstate=%s\nname=%s\nbt=%s\nmodereq=prio\n%s%s%s", h->id, h->state == HMI_UP ? "up" : "offered",
                 h->name[0] ? h->name : "iPhone", h->bt, h->extra, h->extra[0] ? "\n" : "", h->hint ? "hotspot=want\n" : "");
    if (n < 0 || n > 1024)
        return -1;
    return put_file(h, buf, n);
}

/* without a session: the hint alone, or no file */
static void hint_tick(hmi_ipc *h, uint64_t now_ms)
{
    static const char HINT_ONLY[] = "v=1\nhotspot=want\n";
    wl_deadline_set(&h->idle_step, now_ms, h->refresh_ms);
    hint_update(h);
    if (h->hint)
        put_file(h, HINT_ONLY, (int)sizeof HINT_ONLY - 1);
    else
        remove_file(h);
}

void hmi_set_hint_path(hmi_ipc *h, const char *path)
{
    snprintf(h->hint_path, sizeof h->hint_path, "%s", path ? path : "");
    wl_deadline_clear(&h->idle_step);
}

void hmi_close(hmi_ipc *h)
{
    remove_file(h);
    h->on_disk = 0; /* no later try */
    h->state = HMI_NONE;
    h->id[0] = 0;
    h->hint_path[0] = 0; /* nothing more is written */
}

int hmi_publish(hmi_ipc *h, int state, const char *name, const char *bt, const char *extra, uint64_t now_ms)
{
    char nm[64], b[18], ex[128];
    int changed = state != h->state;
    if (state == HMI_NONE) {
        hmi_clear(h);
        return 0;
    }
    if (name) {
        clean_copy(nm, sizeof nm, name);
        changed |= strcmp(nm, h->name) != 0;
        memcpy(h->name, nm, sizeof h->name);
    }
    if (bt) {
        if (hmi_normalize_bt(bt, b))
            b[0] = 0;
        changed |= strcmp(b, h->bt) != 0;
        memcpy(h->bt, b, sizeof h->bt);
    }
    if (extra) {
        clean_copy(ex, sizeof ex, extra);
        {
            char *p;
            for (p = ex; *p; p++)
                if (*p == ' ')
                    *p = '\n'; /* "k=v k=v" -> one key per line */
        }
        changed |= strcmp(ex, h->extra) != 0;
        memcpy(h->extra, ex, sizeof h->extra);
    }
    h->state = state;
    return changed ? write_file(h, now_ms) : 0;
}

void hmi_clear(hmi_ipc *h)
{
    remove_file(h);
    h->state = HMI_NONE;
    h->id[0] = 0;
    wl_deadline_clear(&h->idle_step); /* the file without a session (a hint), or a removal that failed, follows at once */
}

/* what the file needs next: its refresh while a session is shown, else the look at the hint file or a removal that failed
   before; NULL = nothing */
static const wl_deadline *next_step(const hmi_ipc *h)
{
    if (!h->session_path[0])
        return NULL;
    if (h->state != HMI_NONE)
        return &h->rewrite;
    return h->hint_path[0] || h->on_disk ? &h->idle_step : NULL;
}

void hmi_tick(hmi_ipc *h, uint64_t now_ms)
{
    const wl_deadline *d = next_step(h);
    if (!d || wl_deadline_waiting(d, now_ms))
        return;
    if (h->state != HMI_NONE)
        write_file(h, now_ms);
    else
        hint_tick(h, now_ms);
}

int hmi_timeout_ms(const hmi_ipc *h, uint64_t now_ms)
{
    const wl_deadline *d = next_step(h);
    if (!d)
        return -1;
    return wl_deadline_waiting(d, now_ms) ? wl_deadline_left_ms(d, now_ms) : 0;
}

int hmi_poll_request(hmi_ipc *h)
{
    req_file r;
    if (!h->request_path[0] || read_request(h->request_path, &r))
        return HMI_REQ_NONE;
    if (h->have_seen && !strcmp(r.hmi, h->seen_hmi) && r.seq == h->seen_seq)
        return HMI_REQ_NONE;
    h->have_seen = 1;
    memcpy(h->seen_hmi, r.hmi, sizeof h->seen_hmi);
    h->seen_seq = r.seq;
    h->requests++;
    if (h->state == HMI_NONE || strcmp(r.id, h->id)) {
        h->stale++;
        return HMI_REQ_NONE;
    }
    if (!strcmp(r.req, "connect"))
        return HMI_REQ_CONNECT;
    if (!strcmp(r.req, "disconnect"))
        return HMI_REQ_DISCONNECT;
    return HMI_REQ_NONE;
}

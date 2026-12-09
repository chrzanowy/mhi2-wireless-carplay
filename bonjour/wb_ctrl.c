/* SPDX-License-Identifier: GPL-3.0-or-later
 * One connect attempt to the phone's _carplay-ctrl service: TCP with a timeout, send the request, read the status line,
 * close. Our phone capture (private capture notes, section 2.1 step 7): the
 * adapter sent 127 bytes, the phone logged "command 'connect' received for deviceID", the adapter closed. */
#include "wb.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* milliseconds left until the absolute deadline (0 when passed) */
static unsigned left_ms(uint64_t deadline)
{
    uint64_t t = mono_ms();
    return t >= deadline ? 0u : (unsigned)(deadline - t);
}

static int wait_fd(int fd, int for_write, unsigned ms)
{
    fd_set s;
    struct timeval tv;
    int r;
    FD_ZERO(&s);
    FD_SET(fd, &s);
    tv.tv_sec = (time_t)(ms / 1000u);
    tv.tv_usec = (suseconds_t)((ms % 1000u) * 1000u);
    do
        r = select(fd + 1, for_write ? NULL : &s, for_write ? &s : NULL, NULL, &tv);
    while (r < 0 && errno == EINTR);
    return r;
}

static void why_set(char *why, size_t cap, const char *what, int e)
{
    snprintf(why, cap, "%s%s%s", what, e ? ": " : "", e ? strerror(e) : "");
}

int wb_ctrl_attempt(uint32_t addr_be, uint16_t port_be, const char *req, size_t reqlen, unsigned connect_ms,
                    unsigned io_ms, char *status, size_t statuscap, char *why, size_t whycap)
{
    struct sockaddr_in sa;
    int fd, fl, e = 0, code = -1;
    socklen_t el = sizeof e;
    size_t sent = 0, got = 0;
    char buf[512];
    uint64_t dl;
    status[0] = 0;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = port_be;
    sa.sin_addr.s_addr = addr_be;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        why_set(why, whycap, "socket", errno);
        return -1;
    }
    dl = mono_ms() + connect_ms;
    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
        if (errno != EINPROGRESS) {
            why_set(why, whycap, "connect", errno);
            goto out;
        }
        if (wait_fd(fd, 1, left_ms(dl)) <= 0) {
            why_set(why, whycap, "connect timeout", 0);
            goto out;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) || e) {
            why_set(why, whycap, "connect", e);
            goto out;
        }
    }
    /* one absolute deadline for send + status line: a peer that trickles bytes cannot stretch it */
    dl = mono_ms() + io_ms;
    while (sent < reqlen) {
        ssize_t w;
        if (wait_fd(fd, 1, left_ms(dl)) <= 0) {
            why_set(why, whycap, "send timeout", 0);
            goto out;
        }
        w = send(fd, req + sent, reqlen - sent, 0);
        if (w < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (w <= 0) {
            why_set(why, whycap, "send", w < 0 ? errno : 0);
            goto out;
        }
        sent += (size_t)w;
    }
    /* the status line only: read until the first CRLF (or the buffer is full / the peer closes) */
    for (;;) {
        ssize_t r;
        char *eol;
        if (wait_fd(fd, 0, left_ms(dl)) <= 0) {
            why_set(why, whycap, got ? "no complete status line" : "no reply (timeout)", 0);
            goto out;
        }
        r = recv(fd, buf + got, sizeof buf - 1 - got, 0);
        if (r < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (r <= 0) {
            if (!got) {
                why_set(why, whycap, r < 0 ? "recv" : "closed without reply", r < 0 ? errno : 0);
                goto out;
            }
            break;
        }
        got += (size_t)r;
        buf[got] = 0;
        if ((eol = strstr(buf, "\r\n")) != NULL || (eol = strchr(buf, '\n')) != NULL) {
            *eol = 0;
            break;
        }
        if (got >= sizeof buf - 1)
            break;
    }
    snprintf(status, statuscap, "%s", buf);
    code = wb_status_code(buf);
    if (code < 0)
        why_set(why, whycap, "reply is not an HTTP status line", 0);
out:
    close(fd);
    return code;
}

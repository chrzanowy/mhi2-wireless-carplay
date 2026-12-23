/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wl_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define PATH_BUF 512 /* the daemons' configured paths are at most 200 */

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EIO; /* no progress and no reason given: never a busy loop */
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* tmp away, errno as it was */
static int fail(const char *tmp)
{
    int e = errno;
    unlink(tmp);
    errno = e;
    return -1;
}

int wl_file_create(const char *tmp, const void *data, size_t n, mode_t mode, wl_file_sync sync)
{
    int fd, bad;
    unlink(tmp);
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0)
        return -1;
    bad = write_all(fd, data, n) || (sync == WL_FILE_SYNC && fsync(fd));
    if (bad) {
        int e = errno;
        close(fd);
        errno = e;
    } else
        bad = close(fd); /* closed also when this fails: never a second time */
    return bad ? fail(tmp) : 0;
}

int wl_file_replace_via(const char *tmp, const char *path, const void *data, size_t n, mode_t mode, wl_file_sync sync)
{
    if (wl_file_create(tmp, data, n, mode, sync))
        return -1;
    return rename(tmp, path) ? fail(tmp) : 0;
}

int wl_file_replace(const char *path, const void *data, size_t n, mode_t mode, wl_file_sync sync)
{
    char tmp[PATH_BUF];
    int l = path[0] ? snprintf(tmp, sizeof tmp, "%s.new", path) : -1;
    if (l < 0 || (size_t)l >= sizeof tmp) {
        errno = l < 0 ? ENOENT : ENAMETOOLONG;
        return -1;
    }
    return wl_file_replace_via(tmp, path, data, n, mode, sync);
}

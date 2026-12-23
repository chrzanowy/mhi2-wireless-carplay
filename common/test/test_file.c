/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wl_file.c: every step fails once, and after each failure the old file is whole, no temporary file is left, every descriptor is
 * closed exactly once and errno is the one of that step. wl_file.c is compiled in here with its system calls going through the
 * wrappers below, so no step needs root or a full disk. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #c, g_case); } } while (0)
static const char *g_case = "";

/* the steps as they were taken: o open, w write, s fsync, c close, r rename; the step in g_fail fails with g_errno */
static char g_steps[64];
static char g_fail;
static int g_errno, g_eintr, g_zero, g_open_flags;
static size_t g_chunk; /* a write takes at most that many bytes (0 = all) */

static int step(char c)
{
    size_t l = strlen(g_steps);
    if (l + 1 < sizeof g_steps) {
        g_steps[l] = c;
        g_steps[l + 1] = 0;
    }
    if (g_fail != c)
        return 0;
    errno = g_errno;
    return -1;
}
static int t_open(const char *p, int fl, mode_t m) { g_open_flags = fl; return step('o') ? -1 : open(p, fl, m); }
static ssize_t t_write(int fd, const void *b, size_t n)
{
    if (g_eintr) {
        g_eintr--;
        errno = EINTR;
        return -1;
    }
    if (g_zero)
        return 0;
    if (g_chunk && n > g_chunk)
        n = g_chunk;
    else if (step('w')) /* the last piece fails: the pieces before it are in the file */
        return -1;
    return write(fd, b, n);
}
static int t_fsync(int fd) { return step('s') ? -1 : fsync(fd); }
static int t_close(int fd)
{
    int r = close(fd), f; /* like the real one: the descriptor is gone even when it reports an error */
    CHECK(r == 0);        /* a second close of it would fail here */
    f = step('c');
    if (!f && (g_fail == 'w' || g_fail == 's'))
        errno = EBADMSG; /* whatever errno this close leaves, the first failure's is reported */
    return f;
}
static int t_rename(const char *a, const char *b) { return step('r') ? -1 : rename(a, b); }

#define open t_open
#define write t_write
#define fsync t_fsync
#define close t_close
#define rename t_rename
#include "../wl_file.c"
#undef open
#undef write
#undef fsync
#undef close
#undef rename

static char g_dir[64], g_path[100], g_tmp[110];

static void reset(const char *name)
{
    g_case = name;
    g_steps[0] = 0;
    g_fail = 0;
    g_errno = g_eintr = g_zero = 0;
    g_chunk = 0;
}

static void put(const char *p, const char *s, mode_t mode)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s) || close(fd))
        exit(2);
}

static int is(const char *p, const char *want)
{
    char b[256];
    ssize_t n;
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return 0;
    n = read(fd, b, sizeof b);
    close(fd);
    return n == (ssize_t)strlen(want) && !memcmp(b, want, (size_t)n);
}

static int gone(const char *p) { struct stat st; return lstat(p, &st) != 0 && errno == ENOENT; }
static unsigned mode_of(const char *p) { struct stat st; return stat(p, &st) ? 0u : (unsigned)st.st_mode & 07777u; }

/* the lowest free descriptor: the same before and after = nothing leaked, nothing of others closed */
static int free_fd(void)
{
    int fd = open("/dev/null", O_RDONLY);
    close(fd);
    return fd;
}

static void good(void)
{
    static const char NEW[] = "v=1\nstate=new\n";
    int fd = free_fd();
    reset("a new file, no fsync");
    CHECK(wl_file_replace(g_path, NEW, sizeof NEW - 1, 0644, WL_FILE_NOSYNC) == 0);
    CHECK(is(g_path, NEW) && mode_of(g_path) == 0644 && gone(g_tmp) && !strcmp(g_steps, "owcr"));
    CHECK((g_open_flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL));
    reset("over an old file, with fsync before the close");
    CHECK(wl_file_replace(g_path, "x", 1, 0600, WL_FILE_SYNC) == 0);
    CHECK(is(g_path, "x") && mode_of(g_path) == 0600 && !strcmp(g_steps, "owscr"));
    reset("empty content");
    CHECK(wl_file_replace(g_path, "", 0, 0600, WL_FILE_NOSYNC) == 0 && is(g_path, ""));
    reset("interrupted and short writes");
    g_eintr = 3;
    g_chunk = 4;
    CHECK(wl_file_replace(g_path, NEW, sizeof NEW - 1, 0644, WL_FILE_NOSYNC) == 0 && is(g_path, NEW));
    reset("a leftover temporary file: neither its mode nor its content stays");
    put(g_tmp, "a much longer leftover of a crash, readable by everyone\n", 0644);
    CHECK(wl_file_replace(g_path, "y", 1, 0600, WL_FILE_NOSYNC) == 0 && is(g_path, "y") && mode_of(g_path) == 0600 && gone(g_tmp));
    reset("a link at the temporary name is not followed");
    {
        char other[100];
        snprintf(other, sizeof other, "%s/other", g_dir);
        put(other, "keep", 0600);
        CHECK(symlink(other, g_tmp) == 0);
        CHECK(wl_file_replace(g_path, "z", 1, 0600, WL_FILE_NOSYNC) == 0 && is(g_path, "z") && is(other, "keep") && gone(g_tmp));
        unlink(other);
    }
    reset("a temporary name of the caller's");
    {
        char tmp[110];
        snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
        CHECK(wl_file_replace_via(tmp, g_path, "via", 3, 0600, WL_FILE_NOSYNC) == 0 && is(g_path, "via") && gone(tmp));
        reset("create only");
        CHECK(wl_file_create(tmp, "half", 4, 0600, WL_FILE_SYNC) == 0 && is(tmp, "half") && is(g_path, "via") && !strcmp(g_steps, "owsc"));
        unlink(tmp);
    }
    CHECK(free_fd() == fd);
}

/* the old file is whole, nothing else is in the directory's way, errno is e */
static void failed(int r, int e, int fd)
{
    CHECK(r == -1 && errno == e);
    CHECK(is(g_path, "old content\n") && mode_of(g_path) == 0640);
    CHECK(gone(g_tmp));
    CHECK(free_fd() == fd);
}

static void steps_fail(void)
{
    static const struct { char step; int err; const char *steps, *name; } F[] = {
        {'o', EACCES, "o", "open fails"},
        {'w', ENOSPC, "owc", "write fails after some pieces"},
        {'s', EIO, "owsc", "fsync fails"},
        {'c', ENOSPC, "owsc", "close fails"},
        {'r', EROFS, "owscr", "rename fails"},
    };
    size_t i;
    int fd = free_fd(), r;
    for (i = 0; i < sizeof F / sizeof F[0]; i++) {
        put(g_path, "old content\n", 0640);
        chmod(g_path, 0640);
        reset(F[i].name);
        g_fail = F[i].step;
        g_errno = F[i].err;
        g_chunk = 5;
        r = wl_file_replace(g_path, "new content, longer\n", 20, 0600, WL_FILE_SYNC);
        failed(r, F[i].err, fd);
        CHECK(!strcmp(g_steps, F[i].steps));
        /* and again without the fault: nothing is left in the way */
        reset(F[i].name);
        CHECK(wl_file_replace(g_path, "new", 3, 0600, WL_FILE_SYNC) == 0 && is(g_path, "new"));
    }
    put(g_path, "old content\n", 0640);
    chmod(g_path, 0640);
    reset("a write that takes nothing ends");
    g_zero = 1;
    r = wl_file_replace(g_path, "new", 3, 0600, WL_FILE_NOSYNC);
    failed(r, EIO, fd);
}

/* the same without the wrappers' help: what really gets in the way */
static void blocked(void)
{
    char p[1200], q[120];
    struct stat st;
    int fd = free_fd(), r;
    put(g_path, "old content\n", 0640);
    chmod(g_path, 0640);
    reset("a directory at the temporary name");
    CHECK(mkdir(g_tmp, 0755) == 0);
    r = wl_file_replace(g_path, "new", 3, 0600, WL_FILE_NOSYNC);
    CHECK(r == -1 && errno == EEXIST && is(g_path, "old content\n") && free_fd() == fd);
    CHECK(rmdir(g_tmp) == 0);
    reset("a directory at the target");
    snprintf(p, sizeof p, "%s/dir", g_dir);
    snprintf(q, sizeof q, "%s/dir.new", g_dir);
    CHECK(mkdir(p, 0755) == 0);
    CHECK(wl_file_replace(p, "new", 3, 0600, WL_FILE_NOSYNC) == -1 && errno == EISDIR && gone(q) && free_fd() == fd);
    CHECK(stat(p, &st) == 0 && S_ISDIR(st.st_mode) && rmdir(p) == 0);
    reset("no such directory: none is made");
    snprintf(p, sizeof p, "%s/no/file", g_dir);
    CHECK(wl_file_replace(p, "new", 3, 0600, WL_FILE_NOSYNC) == -1 && errno == ENOENT);
    snprintf(p, sizeof p, "%s/no", g_dir);
    CHECK(gone(p));
    reset("no path, and one that is too long");
    CHECK(wl_file_replace("", "new", 3, 0600, WL_FILE_NOSYNC) == -1 && errno == ENOENT && !g_steps[0]);
    memset(p, 'a', sizeof p - 1);
    p[sizeof p - 1] = 0;
    CHECK(wl_file_replace(p, "new", 3, 0600, WL_FILE_NOSYNC) == -1 && errno == ENAMETOOLONG && !g_steps[0]);
}

int main(void)
{
    umask(022);
    snprintf(g_dir, sizeof g_dir, "/tmp/wl-file.XXXXXX");
    if (!mkdtemp(g_dir))
        return 2;
    snprintf(g_path, sizeof g_path, "%s/file", g_dir);
    snprintf(g_tmp, sizeof g_tmp, "%s.new", g_path);
    good();
    steps_fail();
    blocked();
    unlink(g_path);
    CHECK(rmdir(g_dir) == 0); /* nothing of ours is left in it */
    printf("test_file: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails != 0;
}

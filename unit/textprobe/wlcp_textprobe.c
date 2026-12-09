/* SPDX-License-Identifier: GPL-3.0-or-later
 * Car experiment E1 (stage5-hook-points section 9): may a process started from a given place change its own code at run time?
 * Read-only towards the unit: it touches only its own text page and a private mapping of its own file, prints one line per check,
 * writes no file. Usage: wlcp_textprobe (run from /ramdisk/wlcp and from the card or /mnt/app copy). */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int target(int x) { return x * 3 + 1; }

int main(int argc, char **argv)
{
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t a = (uintptr_t)&target & ~(uintptr_t)(pg - 1);
    int r, fd;
    void *m;
    (void)argc;
    printf("textprobe: path %s, page %ld, text page %p\n", argv[0], pg, (void *)a);
    r = mprotect((void *)a, (size_t)pg, PROT_READ | PROT_WRITE | PROT_EXEC);
    printf("mprotect rwx own text: %s\n", r ? strerror(errno) : "OK");
    if (!r) {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)&target;
        uint8_t b = p[0];
        p[0] = b; /* write the same byte back: no change of behaviour */
        printf("write own text byte: OK, call still returns %d\n", target(2));
        mprotect((void *)a, (size_t)pg, PROT_READ | PROT_EXEC);
    }
    fd = open(argv[0], O_RDONLY);
    if (fd < 0) {
        printf("open own file: %s\n", strerror(errno));
        return 0;
    }
    m = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE, fd, 0);
    printf("mmap private rwx of own file: %s\n", m == MAP_FAILED ? strerror(errno) : "OK");
    if (m != MAP_FAILED)
        munmap(m, (size_t)pg);
    m = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    printf("mmap anonymous rwx: %s\n", m == MAP_FAILED ? strerror(errno) : "OK");
    if (m != MAP_FAILED)
        munmap(m, (size_t)pg);
    close(fd);
    return 0;
}

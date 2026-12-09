/* SPDX-License-Identifier: GPL-3.0-or-later
 * QNX devctl layer of the MFi signer: the only file that knows the I2C driver's request codes. Compiled for QNX only.
 *
 * Codes and structures exactly as in out/mfi-iap2-auth.md section 1.4 (read from the unit's mm-ipod / ipod-acp-i2c.so /
 * libairplay.so; the header names are inferred, the numbers and layouts are from disassembly). Never run on a unit.
 *   lock 0x508, unlock 0x509 (no data); send 0x80100505 {addr, fmt=2, len, stop=1} + payload;
 *   send+receive 0xc0140507 {addr, fmt=2, send_len=1, recv_len, stop=1} + [reg], reply = header + data.
 *
 * Time bound: i2c-master answers DCMD_LOCK only when the bus is free, and a SEND / SENDRECV waits for the bus too, so a
 * second client that holds the bus and is stuck would keep us blocked inside devctl for ever (the signer's lock_ms /
 * budget_ms only count between calls). Every devctl therefore runs under a kernel timeout (TimerTimeout, SEND and REPLY
 * blocked states) of the limit the signer passes through limit_ms; a timeout comes back as ETIMEDOUT and is reported as a
 * plain failure (lock -> MFI_E_LOCK path, write/read -> MFI_E_IO path). On a timed-out lock or transfer the fd is closed by
 * the normal unlock/close path, so i2c-master's close handling drops anything it may still hold for us.
 * Limits of this bound: open() itself is not bounded (several kernel calls; mm-ipod opens the same way) and if the server
 * thread that holds our request ignores the unblock pulse, REPLY blocking ends only when it replies.
 * The device is opened O_RDWR without O_NONBLOCK on purpose: how i2c-master treats a non-blocking ocb for DCMD_LOCK is not
 * known from the unit's code (mm-ipod and libairplay open blocking), so the timeout is the only change in behaviour. */
#ifdef __QNX__
#include <stddef.h>
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "mfi_signer.h"
#include "wlcp_log.h"

#define DCMD_LOCK 0x508
#define DCMD_UNLOCK 0x509
#define DCMD_SEND 0x80100505
#define DCMD_SENDRECV 0xc0140507
#define ADDR_FMT 2 /* copied literally from the unit's code */

typedef struct {
    int fd;
    char path[64];
    uint32_t addr;
    unsigned limit_ms; /* bound of the next devctl, from the signer (0 = default) */
    unsigned n_timeout;
} qctx;

static qctx g_q; /* one signer per process */

#define Q_DEFAULT_LIMIT_MS 2000 /* used only when the signer did not pass a limit */

static void q_limit(void *c, unsigned ms) { ((qctx *)c)->limit_ms = ms; }

/* arm the kernel timeout for the next blocking kernel call (the devctl right after it) */
static void q_arm(qctx *q)
{
    uint64_t ns = (uint64_t)(q->limit_ms ? q->limit_ms : Q_DEFAULT_LIMIT_MS) * 1000000ull;
    q->limit_ms = 0;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
}

/* log a timeout once per 16 so a stuck bus owner shows in the log without flooding it */
static int q_check(qctx *q, const char *what, int rc)
{
    if (rc == ETIMEDOUT && (q->n_timeout++ % 16) == 0)
        wlcp_log(WL_WARN, "mfi: i2c %s timed out (bus held by another client?), %u timeouts so far", what, q->n_timeout);
    return rc;
}

static int q_lock(void *c)
{
    qctx *q = c;
    q->fd = open(q->path, O_RDWR);
    if (q->fd < 0)
        return -1;
    q_arm(q);
    if (q_check(q, "lock", devctl(q->fd, DCMD_LOCK, NULL, 0, NULL)) != EOK) {
        close(q->fd);
        q->fd = -1;
        return -1;
    }
    return 0;
}

static void q_unlock(void *c)
{
    qctx *q = c;
    if (q->fd >= 0) {
        q_arm(q);
        q_check(q, "unlock", devctl(q->fd, DCMD_UNLOCK, NULL, 0, NULL));
        close(q->fd);
        q->fd = -1;
    }
}

static int q_write(void *c, uint8_t reg, const uint8_t *data, size_t len)
{
    qctx *q = c;
    uint32_t h[4], rh[4];
    iov_t sv[3], rv[1];
    int info = 0;
    h[0] = q->addr;
    h[1] = ADDR_FMT;
    h[2] = (uint32_t)len + 1;
    h[3] = 1;
    SETIOV(&sv[0], h, sizeof h);
    SETIOV(&sv[1], &reg, 1);
    SETIOV(&sv[2], (void *)data, len);
    SETIOV(&rv[0], rh, sizeof rh);
    q_arm(q);
    if (q_check(q, "write", devctlv(q->fd, DCMD_SEND, 3, 1, sv, rv, &info)) != EOK)
        return -1;
    return info == (int)(len + 1) ? 0 : -1; /* libairplay: success iff bytes done == len + 1 */
}

static int q_read(void *c, uint8_t reg, uint8_t *buf, size_t len)
{
    qctx *q = c;
    uint32_t h[5], rh[5];
    iov_t sv[2], rv[2];
    int info = 0;
    h[0] = q->addr;
    h[1] = ADDR_FMT;
    h[2] = 1;
    h[3] = (uint32_t)len;
    h[4] = 1;
    SETIOV(&sv[0], h, sizeof h);
    SETIOV(&sv[1], &reg, 1);
    SETIOV(&rv[0], rh, sizeof rh);
    SETIOV(&rv[1], buf, len);
    q_arm(q);
    if (q_check(q, "read", devctlv(q->fd, DCMD_SENDRECV, 2, 2, sv, rv, &info)) != EOK)
        return -1;
    return 0;
}

static void q_sleep(void *c, unsigned ms)
{
    struct timespec ts;
    (void)c;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static uint32_t q_now(void *c)
{
    struct timespec ts;
    (void)c;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

int mfi_i2c_qnx_open_dev(mfi_dev *out, const char *path, unsigned addr)
{
    if (strlen(path) >= sizeof g_q.path)
        return -1;
    memset(&g_q, 0, sizeof g_q);
    g_q.fd = -1;
    g_q.addr = addr;
    strcpy(g_q.path, path);
    out->ctx = &g_q;
    out->lock = q_lock;
    out->unlock = q_unlock;
    out->write = q_write;
    out->read = q_read;
    out->sleep_ms = q_sleep;
    out->now_ms = q_now;
    out->limit_ms = q_limit;
    return 0;
}
#endif /* __QNX__ */

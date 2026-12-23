/* SPDX-License-Identifier: GPL-3.0-or-later
 * MFi authentication coprocessor signer (protocol 2.0, RSA signature of a 20-byte challenge) behind the iap2_signer interface.
 * The sequence logic (this file and mfi_signer.c) is portable and host tested against a fake register device; the real device
 * (QNX I2C devctl layer) is mfi_i2c_qnx.c, compiled only for QNX.
 *
 * Registers and sequences: out/mfi-iap2-auth.md sections 2.2-2.5 and stage-4 report section 3 (all taken from the unit's own
 * libairplay / mm-ipod code; never run by us on the unit). */
#ifndef MFI_SIGNER_H
#define MFI_SIGNER_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_auth.h"
#include "wl_clock.h"

/* registers (protocol major 2) */
#define MFI_REG_VERSION 0x00 /* 4 bytes: device version, firmware version, protocol major, minor */
#define MFI_REG_ERROR 0x05
#define MFI_REG_CONTROL 0x10 /* write 1 = start; read = status, bit 7 = error */
#define MFI_REG_SIG_LEN 0x11
#define MFI_REG_SIG_DATA 0x12
#define MFI_REG_CHALLENGE 0x20 /* [len hi][len lo][challenge] in one transaction */
#define MFI_REG_CERT_LEN 0x30
#define MFI_REG_CERT_DATA 0x31 /* 128-byte pages, register incremented per page */
#define MFI_CERT_MAX 0x800
#define MFI_SIG_MAX 128
#define MFI_PAGE 128

/* Register device. All calls are blocking. Return 0 on success, negative on failure (NACK, busy, I/O error); a failed
 * transaction may be repeated. lock/unlock bracket one whole sequence (cooperative bus lock shared with the cable path). */
typedef struct {
    void *ctx;
    int (*lock)(void *ctx);   /* also opens the bus; nonzero = could not lock */
    void (*unlock)(void *ctx); /* releases the lock, closes */
    int (*write)(void *ctx, uint8_t reg, const uint8_t *data, size_t len); /* one transaction [reg][data...] */
    int (*read)(void *ctx, uint8_t reg, uint8_t *buf, size_t len);         /* one transaction, len <= 128 */
    void (*sleep_ms)(void *ctx, unsigned ms);
    wl_clock clock;
    /* Optional (NULL = the operations bound themselves). Called right before every lock / write / read / unlock with the
     * longest time that one operation may block; the device must give up after it (the QNX layer arms a kernel timeout on
     * its devctl). This is what keeps a stuck bus owner from holding the caller past budget_ms. */
    void (*limit_ms)(void *ctx, unsigned ms);
} mfi_dev;

/* A device operation is always given at least this long, even when the budget is spent, so that the last attempt of a
 * transaction can still finish (a 128-byte page at 400 kHz is about 3 ms). The unlock gets its own fixed bound. */
#define MFI_OP_MIN_MS 50
#define MFI_UNLOCK_MS 250

typedef struct {
    unsigned retries;     /* attempts per whole sequence (sign / certificate) */
    unsigned budget_ms;   /* total time for one call including retries: no transaction, lock wait or pause goes past it.
                             With limit_ms set, the end of the call is at most budget_ms + MFI_OP_MIN_MS + retries *
                             MFI_UNLOCK_MS after the start (each blocking operation is bounded by what is left) */
    unsigned txn_ms;      /* retry window of one register transaction (libairplay: 2000) */
    unsigned retry_gap_ms; /* between transaction attempts (libairplay: 5) */
    unsigned lock_ms;     /* how long a failing lock is retried */
} mfi_params;

typedef struct {
    mfi_dev dev;
    mfi_params prm;
    uint8_t cert[MFI_CERT_MAX];
    size_t cert_len; /* 0 = not cached yet */
    wl_deadline budget; /* end of the running call (set by run(), armed only while it runs) */
    unsigned n_sign, n_cert_read, n_retry, n_fail;
} mfi_signer;

void mfi_default_params(mfi_params *p);
void mfi_signer_init(mfi_signer *s, const mfi_dev *dev, const mfi_params *p);
/* The iap2_signer view of s (ctx = s). */
iap2_signer mfi_signer_iface(mfi_signer *s);

int mfi_get_certificate(void *ctx, uint8_t *buf, size_t cap, size_t *len);
int mfi_sign(void *ctx, const uint8_t *challenge, size_t clen, uint8_t *sig, size_t cap, size_t *slen);

/* error codes (negative returns of the internal steps; logged by name) */
enum { MFI_OK = 0, MFI_E_LOCK = -1, MFI_E_IO = -2, MFI_E_CHIP = -3, MFI_E_PROTO = -4, MFI_E_LEN = -5, MFI_E_ARG = -6, MFI_E_TIME = -7 };

#ifdef __QNX__
/* Real device: /dev/i2c8 style path, 7-bit address (0x11 on this unit), devctl codes in mfi_i2c_qnx.c. */
int mfi_i2c_qnx_open_dev(mfi_dev *out, const char *path, unsigned addr);
#endif

#endif

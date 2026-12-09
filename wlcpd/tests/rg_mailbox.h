/* SPDX-License-Identifier: GPL-3.0-or-later
 * Test helper: reads an RGM1 mailbox (wlcp_rg.h) and checks it with the envelope rules of the rg bridge's readers
 * (rg/reader/reader.c pack_snapshot for the RGI1 part, MailboxReader for the RGM1 header). Host tests only. */
#ifndef WLCP_TEST_RG_MAILBOX_H
#define WLCP_TEST_RG_MAILBOX_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t size, serial, kind, detail, session, seq, count, life_s, life_ns;
    uint64_t nonce;
    uint32_t evseq[16];
    uint16_t id[16], len[16];
    const uint8_t *p[16];   /* parameters of event i (points into buf) */
    uint8_t buf[32 + 33088 + 64];
    size_t n;
} mbox;

static uint32_t mb_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static unsigned mb_u16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static unsigned mb_be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

/* 0 = present and valid, -1 = no file, -2 = invalid */
static int mb_load(const char *path, mbox *m)
{
    FILE *f = fopen(path, "rb");
    const uint8_t *b;
    size_t used = 64;
    uint32_t i;
    memset(m, 0, sizeof *m);
    if (!f)
        return -1;
    m->n = fread(m->buf, 1, sizeof m->buf, f);
    fclose(f);
    if (m->n < 32 + 64 || m->n > 32 + 33088 || memcmp(m->buf, "RGM1", 4) || mb_u32(m->buf + 4) != 1 || mb_u32(m->buf + 8) != m->n)
        return -2;
    m->size = (uint32_t)m->n;
    m->serial = mb_u32(m->buf + 12);
    m->kind = mb_u32(m->buf + 16);
    m->detail = mb_u32(m->buf + 20);
    m->nonce = (uint64_t)mb_u32(m->buf + 24) | (uint64_t)mb_u32(m->buf + 28) << 32;
    if (!m->serial || m->kind != 1 || m->detail)
        return -2;
    b = m->buf + 32;
    m->session = mb_u32(b + 16);
    m->seq = mb_u32(b + 20);
    m->count = mb_u32(b + 24);
    m->life_s = mb_u32(b + 40);
    m->life_ns = mb_u32(b + 44);
    if (memcmp(b, "RGI1", 4) || mb_u32(b + 4) != 1 || mb_u32(b + 8) != 33088 || (mb_u32(b + 12) & 1) || mb_u32(b + 28) > 1 || mb_u32(b + 32) ||
        mb_u32(b + 36) > 1 || m->life_ns >= 1000000000u || m->count != (m->seq < 16 ? m->seq : 16) || (!mb_u32(b + 36) && m->seq) ||
        (mb_u32(b + 36) && !m->session))
        return -2;
    for (i = 48; i < 64; i += 4)
        if (mb_u32(b + i))
            return -2;
    for (i = 0; i < m->count; i++) {
        const uint8_t *slot = b + used;
        unsigned id, len, at, tlvs = 0;
        if (32 + used + 16 > m->n)
            return -2;
        id = mb_u16(slot + 4);
        len = mb_u16(slot + 6);
        if (mb_u32(slot) != m->seq - m->count + 1 + i || mb_u32(slot + 8) != m->session || mb_u32(slot + 12) || len > 2048 ||
            (id != 0x5201 && id != 0x5202 && id != 0x5204) || 32 + used + 16 + len > m->n)
            return -2;
        for (at = 0; at < len;) {
            unsigned n;
            if (len - at < 4 || ++tlvs > 256)
                return -2;
            n = mb_be16(slot + 16 + at);
            if (n < 4 || n > len - at)
                return -2;
            at += n;
        }
        m->evseq[i] = mb_u32(slot);
        m->id[i] = (uint16_t)id;
        m->len[i] = (uint16_t)len;
        m->p[i] = slot + 16;
        used += 16 + len;
    }
    return 32 + used == m->n ? 0 : -2;
}

/* parameter `key` of event i: 1 found (data, size), 0 not */
static int mb_param(const mbox *m, int i, unsigned key, const uint8_t **d, unsigned *size)
{
    unsigned at = 0;
    while (at + 4 <= m->len[i]) {
        unsigned n = mb_be16(m->p[i] + at);
        if (mb_be16(m->p[i] + at + 2) == key) {
            *d = m->p[i] + at + 4;
            *size = n - 4;
            return 1;
        }
        at += n;
    }
    return 0;
}

/* the first u16 of the component list (parameter 0) of event i, -1 none */
static int mb_comp(const mbox *m, int i)
{
    const uint8_t *d;
    unsigned n;
    return mb_param(m, i, 0, &d, &n) && n >= 2 ? (int)mb_be16(d) : -1;
}

#endif

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Receive state machine of the CarPlay alt-screen stream (type 111). See cluster_rx.h. */
#include "cluster_rx.h"
#include <string.h>

static uint64_t rd64le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

int cluster_avcc_config_ok(const uint8_t *c, size_t n, int *nal_len)
{
    size_t off;
    unsigned nsps, npps, i;
    if (n < 7 || c[0] != 1) return 0;
    if ((c[4] & 3) == 2) return 0;                      /* a 3-byte length field is not allowed by ISO 14496-15 */
    nsps = c[5] & 0x1fu;
    off = 6;
    for (i = 0; i < nsps; i++) {
        size_t l;
        if (off + 2 > n) return 0;
        l = (size_t)c[off] << 8 | c[off + 1];
        if (l == 0 || off + 2 + l > n) return 0;
        off += 2 + l;
    }
    if (off + 1 > n) return 0;
    npps = c[off++];
    for (i = 0; i < npps; i++) {
        size_t l;
        if (off + 2 > n) return 0;
        l = (size_t)c[off] << 8 | c[off + 1];
        if (l == 0 || off + 2 + l > n) return 0;
        off += 2 + l;
    }
    if (nsps == 0 || npps == 0) return 0;
    if (nal_len) *nal_len = (c[4] & 3) + 1;
    return 1;                                           /* trailing bytes (high-profile extension) are allowed */
}

int cluster_avcc_frame_ok(const uint8_t *f, size_t n, int nal_len, int *key)
{
    size_t off = 0;
    int k = 0;
    if (n == 0 || nal_len < 1 || nal_len > 4) return 0;
    while (off < n) {
        size_t l = 0;
        if (off + (size_t)nal_len > n) return 0;
        for (int i = 0; i < nal_len; i++) l = l << 8 | f[off + (size_t)i];
        off += (size_t)nal_len;
        if (l == 0 || l > n - off) return 0;
        if ((f[off] & 0x80) != 0) return 0;              /* forbidden_zero_bit */
        if ((f[off] & 0x1f) == 5) k = 1;
        off += l;
    }
    if (key) *key = k;
    return 1;
}

const char *cluster_rx_strerror(int err)
{
    switch (err) {
    case CRX_E_TAG: return "bad tag";
    case CRX_E_LEN: return "record length out of range";
    case CRX_E_OVERSIZE: return "record larger than a ring slot";
    case CRX_E_MALFORMED: return "malformed payload";
    case CRX_E_OPCODE: return "unknown opcode";
    case CRX_E_CFG_SIZE: return "config above 4096 bytes";
    default: return "?";
    }
}

void cluster_rx_init(cluster_rx *rx, const uint8_t key[32])
{
    rx->have = rx->need = rx->skip = 0;
    rx->dead = 0;
    rx->nal_len = 4;
    rx->cfg_bad = 0;
    memset(&rx->st, 0, sizeof rx->st);
    screen_dir_init(&rx->dir, key);
}

void cluster_rx_wipe(cluster_rx *rx)
{
    memset(rx, 0, sizeof *rx);
}

static void emit_err(cluster_rx *rx, int err, int fatal, unsigned op, cluster_rx_cb cb, void *ctx)
{
    cluster_rx_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = CRX_EV_ERROR;
    ev.err = err;
    ev.fatal = fatal;
    ev.opcode = op;
    if (fatal) rx->dead = err;
    cb(ctx, &ev);
}

static void process(cluster_rx *rx, cluster_rx_cb cb, void *ctx)
{
    cluster_rx_event ev;
    size_t bl = 0;
    unsigned op = 0;
    int r = screen_record_open(&rx->dir, rx->rec, rx->need, rx->out, sizeof rx->out, &bl, &op);
    rx->st.records++;
    if (r == SCREEN_E_TAG) { emit_err(rx, CRX_E_TAG, 1, rx->rec[4], cb, ctx); return; }
    if (r == SCREEN_E_OPCODE) { rx->st.unknown++; emit_err(rx, CRX_E_OPCODE, 1, op, cb, ctx); return; }   /* caught earlier */
    if (r != SCREEN_OK) { emit_err(rx, CRX_E_LEN, 1, rx->rec[4], cb, ctx); return; }   /* cannot happen: sizes checked before */
    memset(&ev, 0, sizeof ev);
    ev.opcode = op;
    switch (op) {
    case SCREEN_OP_FRAME: {
        int key = 0;
        if (rx->cfg_bad) { rx->st.drop_cfg++; return; }   /* its SPS/PPS were refused: useless downstream */
        if (!cluster_avcc_frame_ok(rx->out, bl, rx->nal_len, &key)) {
            rx->st.malformed++;
            emit_err(rx, CRX_E_MALFORMED, 0, op, cb, ctx);
            return;
        }
        rx->st.frames++;
        if (key) rx->st.keyframes++;
        ev.type = CRX_EV_FRAME;
        ev.data = rx->out;
        ev.len = bl;
        ev.ntp = rd64le(rx->rec + 8);
        ev.keyframe = key;
        break;
    }
    case SCREEN_OP_CONFIG: {
        int nl = 4;
        if (bl > CLUSTER_RX_CFG_MAX) {
            rx->st.cfg_refused++;
            rx->cfg_bad = 1;
            emit_err(rx, CRX_E_CFG_SIZE, 0, op, cb, ctx);
            return;
        }
        if (!cluster_avcc_config_ok(rx->out, bl, &nl)) {
            rx->st.malformed++;
            emit_err(rx, CRX_E_MALFORMED, 0, op, cb, ctx);
            return;
        }
        rx->nal_len = nl;
        rx->cfg_bad = 0;
        rx->st.configs++;
        ev.type = CRX_EV_CONFIG;
        ev.data = rx->out;
        ev.len = bl;
        break;
    }
    case SCREEN_OP_KEEPALIVE:
        rx->st.keepalives++;
        ev.type = CRX_EV_KEEPALIVE;
        break;
    default:                                            /* cannot happen: screen_record_open refuses other opcodes */
        rx->st.unknown++;
        emit_err(rx, CRX_E_OPCODE, 1, op, cb, ctx);
        return;
    }
    cb(ctx, &ev);
}

int cluster_rx_feed(cluster_rx *rx, const uint8_t *p, size_t n, cluster_rx_cb cb, void *ctx)
{
    while (n > 0 && !rx->dead) {
        size_t k;
        if (rx->skip > 0) {
            k = n < rx->skip ? n : rx->skip;
            rx->skip -= k; p += k; n -= k;
            rx->st.bytes += k;
            continue;
        }
        if (rx->have < SCREEN_HDR) {
            k = SCREEN_HDR - rx->have;
            if (k > n) k = n;
            memcpy(rx->rec + rx->have, p, k);
            rx->have += k; p += k; n -= k;
            rx->st.bytes += k;
            if (rx->have < SCREEN_HDR) break;
            size_t total = 0;
            if (screen_record_len(rx->rec, rx->have, &total) != SCREEN_OK) {
                emit_err(rx, CRX_E_LEN, 1, rx->rec[4], cb, ctx);
                break;
            }
            if (rx->rec[4] > SCREEN_OP_KEEPALIVE) {
                rx->st.records++;
                rx->st.unknown++;
                emit_err(rx, CRX_E_OPCODE, 1, rx->rec[4], cb, ctx);
                break;
            }
            if (total > CLUSTER_RX_REC_MAX) {
                size_t body = total - SCREEN_HDR;
                if (rx->rec[4] == SCREEN_OP_CONFIG) { rx->cfg_bad = 1; rx->st.cfg_refused++; }
                /* the phone sealed this frame with the next nonce: count it as used, or every later frame fails */
                if (rx->rec[4] == SCREEN_OP_FRAME && body >= SCREEN_TAG) rx->dir.counter++;
                rx->st.records++;
                rx->st.oversize++;
                rx->skip = body;
                rx->have = 0;
                emit_err(rx, CRX_E_OVERSIZE, 0, rx->rec[4], cb, ctx);
                continue;
            }
            rx->need = total;
        }
        if (rx->have < rx->need) {
            k = rx->need - rx->have;
            if (k > n) k = n;
            memcpy(rx->rec + rx->have, p, k);
            rx->have += k; p += k; n -= k;
            rx->st.bytes += k;
        }
        if (rx->have == rx->need) {
            process(rx, cb, ctx);
            rx->have = rx->need = 0;
        }
    }
    return rx->dead;
}

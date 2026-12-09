/* SPDX-License-Identifier: GPL-3.0-or-later
 * CarPlay control messages. See iap2_carplay.h. */
#include "iap2_carplay.h"

#include <string.h>

static int read_group_avail(const iap2_param *g, int *present, int *avail, char *id, size_t idcap, int *has_id)
{
    const uint8_t *cur = g->data, *end = g->data + g->len;
    iap2_param q;
    int r;
    *present = 1;
    *avail = -1;
    while ((r = iap2_param_next(&cur, end, &q)) > 0) {
        if (q.id == 0) {
            uint8_t v;
            if (iap2_param_u8(&q, &v) || v > 1)
                return -1;
            *avail = v;
        } else if (q.id == 1 && id) {
            if (iap2_param_str(&q, id, idcap))
                return -1;
            *has_id = 1;
        }
    }
    return r < 0 ? -1 : 0;
}

int iap2_carplay_avail_parse(const iap2_msg_view *m, iap2_carplay_avail *out)
{
    const uint8_t *cur = m->params, *end = m->params + m->params_len;
    iap2_param p;
    int r;
    memset(out, 0, sizeof *out);
    out->wired_avail = out->wireless_avail = out->theme_avail = -1;
    while ((r = iap2_param_next(&cur, end, &p)) > 0) {
        int dummy = 0;
        if (p.id == 0 && read_group_avail(&p, &out->has_wired, &out->wired_avail, NULL, 0, &dummy))
            return -1;
        else if (p.id == 1 && read_group_avail(&p, &out->has_wireless, &out->wireless_avail, out->wireless_bt_id,
                                               sizeof out->wireless_bt_id, &out->has_wireless_bt_id))
            return -1;
        else if (p.id == 2 && read_group_avail(&p, &out->has_theme, &out->theme_avail, NULL, 0, &dummy))
            return -1;
    }
    return r < 0 ? -1 : 0;
}

int iap2_carplay_start_build(const iap2_carplay_start *s, uint8_t *out, size_t cap)
{
    iap2_wr w;
    unsigned i;
    /* port and source version always; parameter 4 (public key) is left out when empty: observed in a working head-unit
     * implementation, which omits it when the key cannot be read */
    if (!s->port || !s->source_version[0])
        return -1;
    iap2_wr_init(&w, out, cap);
    iap2_wr_msg_begin(&w, IAP2_ID_CARPLAY_START_SESSION);
    if (s->has_wireless) {
        iap2_wr_group_begin(&w, 1);
        if (s->ssid[0])
            iap2_wr_param_str(&w, 0, s->ssid);
        if (s->passphrase[0])
            iap2_wr_param_str(&w, 1, s->passphrase);
        iap2_wr_param_u8(&w, 2, s->channel);
        for (i = 0; i < s->n_ip && i < IAP2_START_MAX_IP; i++)
            iap2_wr_param_str(&w, 3, s->ip[i]);
        if (s->has_security)
            iap2_wr_param_u8(&w, 4, s->security);
        iap2_wr_group_end(&w);
    }
    iap2_wr_param_u32(&w, 2, s->port);
    if (s->device_id[0])
        iap2_wr_param_str(&w, 3, s->device_id);
    if (s->public_key[0])
        iap2_wr_param_str(&w, 4, s->public_key);
    iap2_wr_param_str(&w, 5, s->source_version);
    if (s->sdk_version[0])
        iap2_wr_param_str(&w, 6, s->sdk_version);
    if (s->asset_id[0]) {
        iap2_wr_group_begin(&w, 7);
        iap2_wr_param_str(&w, 0, s->asset_id);
        iap2_wr_param_u32(&w, 1, s->asset_version);
        iap2_wr_group_end(&w);
    }
    if (s->has_mutual)
        iap2_wr_param_u8(&w, 8, s->mutual);
    return iap2_wr_msg_end(&w);
}

int iap2_carplay_start_parse(const uint8_t *msg, size_t len, iap2_carplay_start *out)
{
    iap2_msg_view m;
    const uint8_t *cur, *end;
    iap2_param p;
    int r;
    memset(out, 0, sizeof *out);
    if (iap2_msg_parse(msg, len, &m) || m.id != IAP2_ID_CARPLAY_START_SESSION)
        return -1;
    cur = m.params;
    end = m.params + m.params_len;
    while ((r = iap2_param_next(&cur, end, &p)) > 0) {
        switch (p.id) {
        case 1: {
            const uint8_t *c2 = p.data, *e2 = p.data + p.len;
            iap2_param q;
            out->has_wireless = 1;
            while (iap2_param_next(&c2, e2, &q) > 0) {
                if (q.id == 0 && iap2_param_str(&q, out->ssid, sizeof out->ssid))
                    return -1;
                if (q.id == 1 && iap2_param_str(&q, out->passphrase, sizeof out->passphrase))
                    return -1;
                if (q.id == 2 && iap2_param_u8(&q, &out->channel))
                    return -1;
                if (q.id == 3 && out->n_ip < IAP2_START_MAX_IP && iap2_param_str(&q, out->ip[out->n_ip++], sizeof out->ip[0]))
                    return -1;
                if (q.id == 4) {
                    if (iap2_param_u8(&q, &out->security))
                        return -1;
                    out->has_security = 1;
                }
            }
            break;
        }
        case 2:
            if (iap2_param_u32(&p, &out->port))
                return -1;
            break;
        case 3:
            if (iap2_param_str(&p, out->device_id, sizeof out->device_id))
                return -1;
            break;
        case 4:
            if (iap2_param_str(&p, out->public_key, sizeof out->public_key))
                return -1;
            break;
        case 5:
            if (iap2_param_str(&p, out->source_version, sizeof out->source_version))
                return -1;
            break;
        case 6:
            if (iap2_param_str(&p, out->sdk_version, sizeof out->sdk_version))
                return -1;
            break;
        case 7: {
            const uint8_t *c2 = p.data, *e2 = p.data + p.len;
            iap2_param q;
            while (iap2_param_next(&c2, e2, &q) > 0) {
                if (q.id == 0 && iap2_param_str(&q, out->asset_id, sizeof out->asset_id))
                    return -1;
                if (q.id == 1 && iap2_param_u32(&q, &out->asset_version))
                    return -1;
            }
            break;
        }
        case 8:
            if (iap2_param_u8(&p, &out->mutual))
                return -1;
            out->has_mutual = 1;
            break;
        default:
            break;
        }
    }
    return r < 0 ? -1 : 0;
}

int iap2_wireless_update_parse(const iap2_msg_view *m, int *available)
{
    iap2_param p;
    uint8_t v;
    if (iap2_param_find(m->params, m->params_len, 0, &p) != 1 || iap2_param_u8(&p, &v) || v > 1)
        return -1;
    *available = v;
    return 0;
}

int iap2_transport_id_parse(const iap2_msg_view *m, iap2_transport_id_info *out)
{
    iap2_param p;
    int r;
    memset(out, 0, sizeof *out);
    r = iap2_param_find(m->params, m->params_len, 0, &p);
    if (r < 0)
        return -1;
    out->has_bt = r == 1;
    r = iap2_param_find(m->params, m->params_len, 1, &p);
    if (r < 0)
        return -1;
    out->has_usb = r == 1;
    return 0;
}

const uint16_t iap2_subs_sent_ids[10] = {0x5000, 0x5002, 0x5200, 0x5203, 0xAE00, 0xAE02, 0x4157, 0x4159, 0x4154, 0x4156};
const uint16_t iap2_subs_recv_ids[5] = {0x5001, 0x5201, 0xAE01, 0x4158, 0x4155};

static void flags(iap2_wr *w, const uint8_t *ids, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++)
        iap2_wr_param_none(w, ids[i]);
}

int iap2_subscription_build(unsigned idx, uint8_t *out, size_t cap)
{
    static const uint8_t np_item[] = {1, 4, 6, 12, 26}, np_play[] = {0, 1, 7};
    static const uint8_t power[] = {4, 5, 6}, comm[] = {0, 4, 5}, call[] = {0, 1, 2, 3, 4, 11};
    iap2_wr w;
    iap2_wr_init(&w, out, cap);
    switch (idx) {
    case 0:
        iap2_wr_msg_begin(&w, 0x5000);
        iap2_wr_group_begin(&w, 0);
        flags(&w, np_item, sizeof np_item);
        iap2_wr_group_end(&w);
        iap2_wr_group_begin(&w, 1);
        flags(&w, np_play, sizeof np_play);
        iap2_wr_group_end(&w);
        break;
    case 1:
        iap2_wr_msg_begin(&w, 0x5200); /* no parameters: the xcertplay form; LIVI adds flags 1..4 */
        break;
    case 2:
        iap2_wr_msg_begin(&w, 0xAE00);
        flags(&w, power, sizeof power);
        break;
    case 3:
        iap2_wr_msg_begin(&w, 0x4157);
        flags(&w, comm, sizeof comm);
        break;
    case 4:
        iap2_wr_msg_begin(&w, 0x4154);
        flags(&w, call, sizeof call);
        break;
    default:
        return -1;
    }
    return iap2_wr_msg_end(&w);
}

int iap2_route_guidance_start_build(uint16_t component_id, uint8_t *out, size_t cap)
{
    static const uint8_t fl[] = {1, 2, 3};
    iap2_wr w;
    iap2_wr_init(&w, out, cap);
    iap2_wr_msg_begin(&w, IAP2_ID_START_ROUTE_GUIDANCE);
    iap2_wr_param_u16(&w, 0, component_id);
    flags(&w, fl, sizeof fl);
    return iap2_wr_msg_end(&w);
}

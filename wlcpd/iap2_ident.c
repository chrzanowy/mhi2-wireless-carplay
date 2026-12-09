/* SPDX-License-Identifier: GPL-3.0-or-later
 * IdentificationInformation and Wi-Fi configuration messages. See iap2_ident.h. */
#include "iap2_ident.h"

#include <string.h>

static void put_ids(iap2_wr *w, uint16_t pid, const uint16_t *ids, unsigned n)
{
    uint8_t b[2 * IAP2_ID_LIST_MAX];
    unsigned i;
    for (i = 0; i < n && i < IAP2_ID_LIST_MAX; i++) {
        b[2 * i] = (uint8_t)(ids[i] >> 8);
        b[2 * i + 1] = (uint8_t)ids[i];
    }
    iap2_wr_param(w, pid, b, 2 * i);
}

static void put_comp(iap2_wr *w, uint16_t pid, const iap2_transport_comp *c)
{
    iap2_wr_group_begin(w, pid);
    iap2_wr_param_u16(w, IAP2_TC_ID, c->id);
    iap2_wr_param_str(w, IAP2_TC_NAME, c->name);
    if (c->iap2)
        iap2_wr_param_none(w, IAP2_TC_IAP2);
    if (c->has_mac)
        iap2_wr_param(w, IAP2_TC_BT_MAC, c->mac, 6);
    if (c->dup_params && !c->has_mac)
        iap2_wr_param_u16(w, 3, c->id);
    if (c->carplay)
        iap2_wr_param_none(w, c->carplay_sub_id ? c->carplay_sub_id : IAP2_TC_CARPLAY);
    if (c->dup_params) {
        if (c->has_mac)
            iap2_wr_param_str(w, 4, c->name);
        if (c->iap2)
            iap2_wr_param_none(w, 5);
    }
    if (c->theme[0])
        iap2_wr_param_str(w, 6, c->theme);
    iap2_wr_group_end(w);
}

int iap2_ident_build(const iap2_ident *d, uint8_t *out, size_t cap)
{
    iap2_wr w;
    unsigned i;
    if (!d->name[0] || !d->model[0] || !d->manufacturer[0] || !d->serial[0] || !d->firmware[0] || !d->hardware[0])
        return -1;
    iap2_wr_init(&w, out, cap);
    iap2_wr_msg_begin(&w, IAP2_ID_IDENTIFICATION_INFORMATION);
    iap2_wr_param_str(&w, IAP2_IDP_NAME, d->name);
    iap2_wr_param_str(&w, IAP2_IDP_MODEL, d->model);
    iap2_wr_param_str(&w, IAP2_IDP_MANUFACTURER, d->manufacturer);
    iap2_wr_param_str(&w, IAP2_IDP_SERIAL, d->serial);
    iap2_wr_param_str(&w, IAP2_IDP_FIRMWARE, d->firmware);
    iap2_wr_param_str(&w, IAP2_IDP_HARDWARE, d->hardware);
    put_ids(&w, IAP2_IDP_MSGS_SENT, d->sent, d->n_sent);
    put_ids(&w, IAP2_IDP_MSGS_RECV, d->recv, d->n_recv);
    if (d->has_power)
        iap2_wr_param_u8(&w, IAP2_IDP_POWER_SOURCE, d->power_source);
    if (d->has_current)
        iap2_wr_param_u16(&w, IAP2_IDP_MAX_CURRENT, d->max_current);
    if (d->ea_name[0]) {
        iap2_wr_group_begin(&w, IAP2_IDP_EA_PROTOCOL);
        iap2_wr_param_u8(&w, IAP2_EA_ID, 1);
        iap2_wr_param_str(&w, IAP2_EA_NAME, d->ea_name);
        iap2_wr_param_u8(&w, IAP2_EA_MATCH, d->ea_match);
        iap2_wr_group_end(&w);
    }
    if (d->cur_lang[0])
        iap2_wr_param_str(&w, IAP2_IDP_CUR_LANG, d->cur_lang);
    for (i = 0; i < d->n_sup_lang && i < IAP2_LANG_MAX; i++)
        iap2_wr_param_str(&w, IAP2_IDP_SUP_LANG, d->sup_lang[i]);
    if (d->bt.present)
        put_comp(&w, IAP2_IDP_BT_COMPONENT, &d->bt);
    if (d->wifi.present)
        put_comp(&w, IAP2_IDP_WIFI_COMPONENT, &d->wifi);
    if (d->rg.present) {
        iap2_wr_group_begin(&w, IAP2_IDP_RG_COMPONENT);
        iap2_wr_param_u16(&w, IAP2_RG_ID, d->rg.id);
        iap2_wr_param_str(&w, IAP2_RG_NAME, d->rg.name);
        for (i = 0; i < IAP2_RG_NLIMITS; i++)
            if (d->rg.limit[i])
                iap2_wr_param_u16(&w, (uint16_t)(IAP2_RG_LIMIT_FIRST + i), d->rg.limit[i]);
        iap2_wr_group_end(&w);
    }
    return iap2_wr_msg_end(&w);
}

static int parse_ids(const iap2_param *p, uint16_t *dst, unsigned *n)
{
    unsigned i;
    if (p->len % 2 || p->len / 2 > IAP2_ID_LIST_MAX)
        return -1;
    for (i = 0; i < p->len / 2; i++)
        dst[i] = (uint16_t)((p->data[2 * i] << 8) | p->data[2 * i + 1]);
    *n = i;
    return 0;
}

static int parse_comp(const iap2_param *p, iap2_transport_comp *c, int is_bt)
{
    const uint8_t *cur = p->data, *end = p->data + p->len;
    iap2_param s;
    int r;
    memset(c, 0, sizeof *c);
    c->present = 1;
    while ((r = iap2_param_next(&cur, end, &s)) > 0) {
        switch (s.id) {
        case IAP2_TC_ID:
            if (iap2_param_u16(&s, &c->id))
                return -1;
            break;
        case IAP2_TC_NAME:
            if (iap2_param_str(&s, c->name, sizeof c->name))
                return -1;
            break;
        case IAP2_TC_IAP2:
            c->iap2 = 1;
            break;
        case IAP2_TC_BT_MAC:
            if (is_bt && s.len == 6) {
                memcpy(c->mac, s.data, 6);
                c->has_mac = 1;
            } else if (!is_bt && s.len == 2) {
                c->dup_params = 1; /* the repeated id of the wireless component */
            } else if (is_bt)
                return -1;
            break;
        case IAP2_TC_CARPLAY:
            if (is_bt) { /* Bluetooth component: 4 is the name repeated */
                c->dup_params = 1;
            } else
                c->carplay = 1;
            break;
        case 5:
            c->dup_params = 1;
            break;
        case 6:
            if (!is_bt && iap2_param_str(&s, c->theme, sizeof c->theme))
                return -1;
            break;
        default:
            break;
        }
    }
    return r < 0 ? -1 : 0;
}

#define STRFIELD(f) \
    if (iap2_param_str(&p, out->f, sizeof out->f)) \
        return -1; \
    break

int iap2_ident_parse(const uint8_t *msg, size_t len, iap2_ident *out)
{
    iap2_msg_view m;
    const uint8_t *cur, *end;
    iap2_param p;
    int r;
    memset(out, 0, sizeof *out);
    if (iap2_msg_parse(msg, len, &m) || m.id != IAP2_ID_IDENTIFICATION_INFORMATION)
        return -1;
    cur = m.params;
    end = m.params + m.params_len;
    while ((r = iap2_param_next(&cur, end, &p)) > 0) {
        switch (p.id) {
        case IAP2_IDP_NAME: STRFIELD(name);
        case IAP2_IDP_MODEL: STRFIELD(model);
        case IAP2_IDP_MANUFACTURER: STRFIELD(manufacturer);
        case IAP2_IDP_SERIAL: STRFIELD(serial);
        case IAP2_IDP_FIRMWARE: STRFIELD(firmware);
        case IAP2_IDP_HARDWARE: STRFIELD(hardware);
        case IAP2_IDP_MSGS_SENT:
            if (parse_ids(&p, out->sent, &out->n_sent))
                return -1;
            break;
        case IAP2_IDP_MSGS_RECV:
            if (parse_ids(&p, out->recv, &out->n_recv))
                return -1;
            break;
        case IAP2_IDP_POWER_SOURCE:
            if (iap2_param_u8(&p, &out->power_source))
                return -1;
            out->has_power = 1;
            break;
        case IAP2_IDP_MAX_CURRENT:
            if (iap2_param_u16(&p, &out->max_current))
                return -1;
            out->has_current = 1;
            break;
        case IAP2_IDP_EA_PROTOCOL: {
            const uint8_t *c2 = p.data, *e2 = p.data + p.len;
            iap2_param q;
            while (iap2_param_next(&c2, e2, &q) > 0) {
                if (q.id == IAP2_EA_NAME && iap2_param_str(&q, out->ea_name, sizeof out->ea_name))
                    return -1;
                if (q.id == IAP2_EA_MATCH && q.len == 1)
                    out->ea_match = q.data[0];
            }
            break;
        }
        case IAP2_IDP_CUR_LANG: STRFIELD(cur_lang);
        case IAP2_IDP_SUP_LANG:
            if (out->n_sup_lang >= IAP2_LANG_MAX || iap2_param_str(&p, out->sup_lang[out->n_sup_lang], sizeof out->sup_lang[0]))
                return -1;
            out->n_sup_lang++;
            break;
        case IAP2_IDP_BT_COMPONENT:
            if (parse_comp(&p, &out->bt, 1))
                return -1;
            break;
        case IAP2_IDP_WIFI_COMPONENT:
            if (parse_comp(&p, &out->wifi, 0))
                return -1;
            break;
        case IAP2_IDP_RG_COMPONENT: {
            const uint8_t *c2 = p.data, *e2 = p.data + p.len;
            iap2_param q;
            int r2;
            out->rg.present = 1;
            while ((r2 = iap2_param_next(&c2, e2, &q)) > 0) {
                if (q.id == IAP2_RG_ID && iap2_param_u16(&q, &out->rg.id))
                    return -1;
                if (q.id == IAP2_RG_NAME && iap2_param_str(&q, out->rg.name, sizeof out->rg.name))
                    return -1;
                if (q.id >= IAP2_RG_LIMIT_FIRST && q.id < IAP2_RG_LIMIT_FIRST + IAP2_RG_NLIMITS &&
                    iap2_param_u16(&q, &out->rg.limit[q.id - IAP2_RG_LIMIT_FIRST]))
                    return -1;
            }
            if (r2 < 0)
                return -1;
            break;
        }
        default:
            break;
        }
    }
    return r < 0 ? -1 : 0;
}

int iap2_wifi_is_request(const iap2_msg_view *m) { return m->id == IAP2_ID_REQUEST_ACC_WIFI_CONFIG; }

int iap2_wifi_build_reply(const iap2_wifi_cfg *c, uint8_t *out, size_t cap)
{
    iap2_wr w;
    if (!c->ssid[0])
        return -1;
    iap2_wr_init(&w, out, cap);
    iap2_wr_msg_begin(&w, IAP2_ID_ACC_WIFI_CONFIG);
    if (c->has_bssid)
        iap2_wr_param(&w, IAP2_WP_BSSID, c->bssid, 6);
    iap2_wr_param_str(&w, IAP2_WP_SSID, c->ssid);
    if (c->security != IAP2_SEC_NONE)
        iap2_wr_param_str(&w, IAP2_WP_PASSPHRASE, c->passphrase);
    iap2_wr_param_u8(&w, IAP2_WP_SECURITY, c->security);
    iap2_wr_param_u8(&w, IAP2_WP_CHANNEL, c->channel);
    return iap2_wr_msg_end(&w);
}

int iap2_wifi_parse_reply(const uint8_t *msg, size_t len, iap2_wifi_cfg *out)
{
    iap2_msg_view m;
    iap2_param p;
    memset(out, 0, sizeof *out);
    if (iap2_msg_parse(msg, len, &m) || m.id != IAP2_ID_ACC_WIFI_CONFIG)
        return -1;
    if (iap2_param_find(m.params, m.params_len, IAP2_WP_BSSID, &p) == 1 && p.len == 6) {
        memcpy(out->bssid, p.data, 6);
        out->has_bssid = 1;
    }
    if (iap2_param_find(m.params, m.params_len, IAP2_WP_SSID, &p) != 1 || iap2_param_str(&p, out->ssid, sizeof out->ssid))
        return -1;
    if (iap2_param_find(m.params, m.params_len, IAP2_WP_PASSPHRASE, &p) == 1 &&
        iap2_param_str(&p, out->passphrase, sizeof out->passphrase))
        return -1;
    if (iap2_param_find(m.params, m.params_len, IAP2_WP_SECURITY, &p) != 1 || iap2_param_u8(&p, &out->security))
        return -1;
    if (iap2_param_find(m.params, m.params_len, IAP2_WP_CHANNEL, &p) != 1 || iap2_param_u8(&p, &out->channel))
        return -1;
    return 0;
}

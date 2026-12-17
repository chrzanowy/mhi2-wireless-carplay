/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* The /info dictionary: translated to C from LIVI livi-cp/src/info.rs (build, modes, audio_latencies, audio_formats, display)
 * and livi-cp/src/hid.rs (descriptors, device entries), with our configuration instead of LIVI's, a second display only when
 * the cluster is enabled, bluetoothIDs only when configured, and pi (plus pk on request). viewAreas (one view area = the whole
 * display, with its safeArea) as LIVI info.rs area(), only for a display with a configured safe area. */
#include "info.h"

#include <stdio.h>
#include <string.h>

#include "bplist.h"

#define STREAM_TYPE_MAIN_SCREEN 110
#define STREAM_TYPE_ALT_SCREEN 111
#define RESOURCE_SCREEN 1
#define RESOURCE_AUDIO 2
#define TRANSFER_TAKE 1
#define PRIORITY_NICE_TO_HAVE 100
#define CONSTRAINT_ANYTIME 100

/* audioFormats bits as LIVI uses them (info.rs audio_formats) */
#define PCM_VOICE 0x3fcu
#define OPUS_MONO 0x70000000u

const uint8_t INFO_KNOB_DESCRIPTOR[70] = {
    0x05, 0x01, 0x09, 0x08, 0xa1, 0x01, 0x05, 0x09, 0x09, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
    0x95, 0x01, 0x81, 0x02, 0x05, 0x0c, 0x0a, 0x23, 0x02, 0x0a, 0x24, 0x02, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81,
    0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xc0, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75,
    0x08, 0x95, 0x01, 0x81, 0x06, 0xc0,
};

const uint8_t INFO_MEDIA_DESCRIPTOR[40] = {
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x25, 0x06, 0x05, 0x0c, 0x0a, 0x00, 0x00, 0x0a,
    0xb0, 0x00, 0x0a, 0xb1, 0x00, 0x0a, 0xcd, 0x00, 0x0a, 0xb5, 0x00, 0x0a, 0xb6, 0x00, 0x0a, 0x9e,
    0x02, 0x75, 0x08, 0x95, 0x01, 0x81, 0x00, 0xc0,
};

const uint8_t INFO_TELEPHONY_DESCRIPTOR[57] = {
    0x05, 0x0b, 0x09, 0x07, 0xa1, 0x01, 0x15, 0x00, 0x25, 0x11, 0x05, 0x0b, 0x09, 0x00, 0x09, 0x20,
    0x09, 0x21, 0x09, 0x26, 0x09, 0x2f, 0x09, 0xb0, 0x09, 0xb1, 0x09, 0xb2, 0x09, 0xb3, 0x09, 0xb4,
    0x09, 0xb5, 0x09, 0xb6, 0x09, 0xb7, 0x09, 0xb8, 0x09, 0xb9, 0x09, 0xba, 0x09, 0xbb, 0x05, 0x07,
    0x09, 0x2a, 0x75, 0x08, 0x95, 0x01, 0x81, 0x00, 0xc0,
};

static size_t finger_collection(unsigned x_max, unsigned y_max, uint8_t *o)
{
    const uint8_t head[] = {0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02, 0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x15,
                            0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95, 0x07, 0x81, 0x03,
                            0x05, 0x01, 0x26};
    size_t n = sizeof head;
    memcpy(o, head, n);
    o[n++] = (uint8_t)x_max;
    o[n++] = (uint8_t)(x_max >> 8);
    {
        const uint8_t mid[] = {0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02, 0x26};
        memcpy(o + n, mid, sizeof mid);
        n += sizeof mid;
    }
    o[n++] = (uint8_t)y_max;
    o[n++] = (uint8_t)(y_max >> 8);
    {
        const uint8_t tail[] = {0x09, 0x31, 0x81, 0x02, 0xc0};
        memcpy(o + n, tail, sizeof tail);
        n += sizeof tail;
    }
    return n; /* 51 */
}

size_t info_touch_descriptor(unsigned x_max, unsigned y_max, uint8_t *out, size_t cap)
{
    const uint8_t head[] = {0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01};
    size_t n = sizeof head;
    int i;
    if (cap < 6 + INFO_TOUCH_CONTACTS * 51 + 1)
        return 0;
    memcpy(out, head, n);
    for (i = 0; i < INFO_TOUCH_CONTACTS; i++)
        n += finger_collection(x_max & 0xffff, y_max & 0xffff, out + n);
    out[n++] = 0xc0;
    return n;
}

static uint32_t resource(bp_writer *w, unsigned id)
{
    uint32_t d = bpw_dict(w);
    bpw_put_uint(w, d, "resourceID", id);
    bpw_put_uint(w, d, "transferType", TRANSFER_TAKE);
    bpw_put_uint(w, d, "transferPriority", PRIORITY_NICE_TO_HAVE);
    bpw_put_uint(w, d, "takeConstraint", CONSTRAINT_ANYTIME);
    bpw_put_uint(w, d, "borrowConstraint", CONSTRAINT_ANYTIME);
    bpw_put_uint(w, d, "unborrowConstraint", CONSTRAINT_ANYTIME);
    return d;
}

static uint32_t modes(bp_writer *w)
{
    uint32_t d = bpw_dict(w), res = bpw_array(w), st = bpw_array(w), s;
    bpw_add(w, res, resource(w, RESOURCE_SCREEN));
    bpw_add(w, res, resource(w, RESOURCE_AUDIO));
    bpw_put(w, d, "resources", res);
    s = bpw_dict(w);
    bpw_put_uint(w, s, "appStateID", 2);
    bpw_put_bool(w, s, "state", 0);
    bpw_add(w, st, s);
    s = bpw_dict(w);
    bpw_put_uint(w, s, "appStateID", 1);
    bpw_put_int(w, s, "speechMode", -1); /* negative: written as 8 bytes */
    bpw_add(w, st, s);
    s = bpw_dict(w);
    bpw_put_uint(w, s, "appStateID", 3);
    bpw_put_bool(w, s, "state", 0);
    bpw_add(w, st, s);
    bpw_put(w, d, "appStates", st);
    return d;
}

/* outputLatencyMicros: audio_latency_ms (0 = 0, as LIVI) */
static void latency(bp_writer *w, uint32_t arr, unsigned kind, const char *audio_type, unsigned out_ms)
{
    uint32_t d = bpw_dict(w);
    bpw_put_uint(w, d, "type", kind);
    bpw_put_uint(w, d, "inputLatencyMicros", 0);
    bpw_put_uint(w, d, "outputLatencyMicros", (uint64_t)out_ms * 1000u);
    if (audio_type)
        bpw_put_str(w, d, "audioType", audio_type);
    bpw_add(w, arr, d);
}

static uint32_t audio_latencies(bp_writer *w, unsigned ms)
{
    uint32_t a = bpw_array(w);
    latency(w, a, 100, NULL, ms);
    latency(w, a, 100, "default", ms);
    latency(w, a, 100, "media", ms);
    latency(w, a, 100, "telephony", ms);
    latency(w, a, 100, "speechRecognition", ms);
    latency(w, a, 100, "alert", ms);
    latency(w, a, 101, NULL, ms);
    latency(w, a, 101, "default", ms);
    latency(w, a, 102, "default", ms);
    return a;
}

static void format(bp_writer *w, uint32_t arr, unsigned kind, const char *audio_type, uint64_t output, uint64_t input)
{
    uint32_t d = bpw_dict(w);
    bpw_put_uint(w, d, "type", kind);
    bpw_put_str(w, d, "audioType", audio_type);
    bpw_put_uint(w, d, "audioOutputFormats", output);
    if (input)
        bpw_put_uint(w, d, "audioInputFormats", input);
    bpw_add(w, arr, d);
}

static uint32_t audio_formats(bp_writer *w, unsigned rate)
{
    uint32_t a = bpw_array(w);
    int is48 = rate == 48000;
    uint64_t pcm = PCM_VOICE | (is48 ? 0xc000u : 0xc00u);
    uint64_t pcm_mono = 0x154u | (is48 ? 0x4000u : 0x400u);
    uint64_t pcm_media = is48 ? 0x8000u : 0x800u;
    uint64_t aac_lc = is48 ? 0x800000u : 0x400000u;
    format(w, a, 100, "compatibility", pcm, pcm_mono);
    format(w, a, 101, "compatibility", pcm, 0);
    format(w, a, 100, "default", pcm | OPUS_MONO, pcm_mono | OPUS_MONO);
    format(w, a, 100, "alert", pcm | OPUS_MONO, 0);
    format(w, a, 100, "media", pcm_media, 0);
    format(w, a, 100, "telephony", pcm_mono | OPUS_MONO, pcm_mono | OPUS_MONO);
    format(w, a, 100, "speechRecognition", pcm_mono | OPUS_MONO, pcm_mono | OPUS_MONO);
    format(w, a, 101, "default", pcm | OPUS_MONO, 0);
    format(w, a, 102, "media", aac_lc, 0);
    return a;
}

static void rect(bp_writer *w, uint32_t d, unsigned x, unsigned y, unsigned width, unsigned height)
{
    bpw_put_uint(w, d, "widthPixels", width);
    bpw_put_uint(w, d, "heightPixels", height);
    bpw_put_uint(w, d, "originXPixels", x);
    bpw_put_uint(w, d, "originYPixels", y);
}

/* viewAreas[0]: the whole display with the safe area inside it (LIVI info.rs area(), view insets 0) */
static uint32_t view_areas(bp_writer *w, const ap_display_conf *d)
{
    uint32_t arr = bpw_array(w), v = bpw_dict(w), safe = bpw_dict(w);
    rect(w, v, 0, 0, d->width, d->height);
    rect(w, safe, d->safe_x, d->safe_y, d->safe_w, d->safe_h);
    bpw_put(w, v, "safeArea", safe);
    bpw_put_bool(w, v, "viewAreaTransitionControl", 0);
    bpw_put_bool(w, v, "viewAreaSupportsFocusTransfer", 0);
    bpw_add(w, arr, v);
    return arr;
}

static uint32_t display(bp_writer *w, const ap_display_conf *d, unsigned kind, int night)
{
    uint32_t e = bpw_dict(w);
    bpw_put_str(w, e, "uuid", d->uuid);
    bpw_put_uint(w, e, "type", kind);
    bpw_put_uint(w, e, "maxFPS", d->fps);
    bpw_put_uint(w, e, "widthPixels", d->width);
    bpw_put_uint(w, e, "heightPixels", d->height);
    bpw_put_uint(w, e, "widthPhysical", d->width_mm);
    bpw_put_uint(w, e, "heightPhysical", d->height_mm);
    bpw_put_uint(w, e, "features", d->features);
    bpw_put_uint(w, e, "primaryInputDevice", d->primary_input);
    bpw_put_bool(w, e, "cornerMasks", 0);
    bpw_put(w, e, "adjacentViewAreas", bpw_array(w));
    bpw_put_uint(w, e, "uiAppearanceMode", night ? 1 : 0);
    bpw_put_uint(w, e, "uiAppearanceSetting", INFO_APPEARANCE_SETTING);
    bpw_put_uint(w, e, "mapAppearanceMode", night ? 1 : 0);
    bpw_put_uint(w, e, "mapAppearanceSetting", INFO_APPEARANCE_SETTING);
    if (d->safe_w && d->safe_h) {
        bpw_put(w, e, "viewAreas", view_areas(w, d));
        bpw_put_uint(w, e, "initialViewArea", 0);
    }
    if (d->url[0])
        bpw_put_str(w, e, "initialURL", d->url);
    return e;
}

static uint32_t hid_device(bp_writer *w, uint32_t uid, const char *name, const uint8_t *desc, size_t dlen, const char *display_uuid)
{
    uint32_t d = bpw_dict(w);
    bpw_put_uint(w, d, "hidProductID", 1);
    bpw_put_uint(w, d, "hidVendorID", 2);
    bpw_put_uint(w, d, "hidCountryCode", 0);
    bpw_put_str(w, d, "uuid", bpw_printf(w, "%x", (unsigned)uid));
    bpw_put_str(w, d, "name", name);
    bpw_put_str(w, d, "displayUUID", display_uuid);
    bpw_put_data(w, d, "hidDescriptor", desc, dlen);
    return d;
}

/* V5-1 placeholder: a plain white 120 x 120 PNG (our own; the real sign comes later through oem_icon_file) */
static const uint8_t OEM_ICON_WHITE[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x78,
    0x00, 0x00, 0x00, 0x78, 0x08, 0x02, 0x00, 0x00, 0x00, 0xb6, 0x06, 0xa1, 0x85, 0x00, 0x00, 0x00, 0xac, 0x49, 0x44, 0x41,
    0x54, 0x78, 0xda, 0xed, 0xd0, 0x31, 0x01, 0x00, 0x00, 0x0c, 0x02, 0x20, 0xfb, 0x97, 0xd6, 0x16, 0xdb, 0x03, 0x11, 0x48,
    0x39, 0x11, 0x05, 0xa2, 0x45, 0x23, 0x5a, 0xb4, 0x68, 0x44, 0x8b, 0x46, 0xb4, 0x68, 0xd1, 0x88, 0x16, 0x8d, 0x68, 0xd1,
    0xa2, 0x11, 0x2d, 0x1a, 0xd1, 0xa2, 0x45, 0x23, 0x5a, 0x34, 0xa2, 0x45, 0x8b, 0x46, 0xb4, 0x68, 0x44, 0x8b, 0x16, 0x8d,
    0x68, 0xd1, 0x88, 0x16, 0x2d, 0x1a, 0xd1, 0xa2, 0x11, 0x2d, 0x5a, 0x34, 0xa2, 0x45, 0x23, 0x5a, 0xb4, 0x68, 0x44, 0x8b,
    0x46, 0xb4, 0x68, 0xd1, 0x88, 0x16, 0x8d, 0x68, 0xd1, 0xa2, 0x11, 0x2d, 0x1a, 0xd1, 0xa2, 0x45, 0x23, 0x5a, 0x34, 0xa2,
    0x45, 0x8b, 0x46, 0xb4, 0x68, 0x44, 0x8b, 0x16, 0x8d, 0x68, 0xd1, 0x88, 0x16, 0x2d, 0x1a, 0xd1, 0xa2, 0x11, 0x2d, 0x5a,
    0x34, 0xa2, 0x45, 0x23, 0x5a, 0xb4, 0x68, 0x44, 0x8b, 0x46, 0xb4, 0x68, 0xd1, 0x88, 0x16, 0x8d, 0x68, 0xd1, 0xa2, 0x11,
    0x2d, 0x1a, 0xd1, 0xa2, 0x45, 0x23, 0x5a, 0x34, 0xa2, 0x45, 0x8b, 0x46, 0xb4, 0x68, 0x44, 0x8b, 0x16, 0x8d, 0x68, 0xd1,
    0x88, 0x16, 0x2d, 0x1a, 0xd1, 0xa2, 0x11, 0xfd, 0x6f, 0x57, 0xf7, 0x21, 0x19, 0x39, 0x0c, 0x61, 0xf1, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};
static uint8_t g_icon_file[65536];

/* the icon PNG: oem_icon_file when it reads as a PNG of at most 64 KB, else the built-in white square */
static const uint8_t *oem_icon(const ap_conf *c, size_t *n)
{
    FILE *f;
    size_t k = 0;
    if (c->oem_icon_file[0] && (f = fopen(c->oem_icon_file, "rb")) != NULL) {
        k = fread(g_icon_file, 1, sizeof g_icon_file, f);
        if (!feof(f) || ferror(f))
            k = 0; /* larger than 64 KB or a read error */
        fclose(f);
        if (k >= 8 && !memcmp(g_icon_file, "\x89PNG\r\n\x1a\n", 8)) {
            *n = k;
            return g_icon_file;
        }
    }
    *n = sizeof OEM_ICON_WHITE;
    return OEM_ICON_WHITE;
}

/* PNG width and height from its IHDR (big endian at 16 and 20) */
static void png_size(const uint8_t *p, size_t n, unsigned *w, unsigned *h)
{
    *w = *h = 0;
    if (n >= 24) {
        *w = (unsigned)p[16] << 24 | (unsigned)p[17] << 16 | (unsigned)p[18] << 8 | p[19];
        *h = (unsigned)p[20] << 24 | (unsigned)p[21] << 16 | (unsigned)p[22] << 8 | p[23];
    }
}

static int g_car_night = -1;

void info_set_car_night(int night)
{
    g_car_night = night < 0 ? -1 : night != 0;
}

int info_car_night(void)
{
    return g_car_night;
}

int info_night(const ap_conf *c)
{
    return g_car_night >= 0 ? g_car_night : c->night_mode != 0;
}

const ap_display_conf *info_display(const ap_conf *c, unsigned i)
{
    if (i == 0)
        return &c->main;
    if (i == 1 && c->alt.enable)
        return &c->alt;
    return NULL;
}

long info_build(const ap_conf *c, const char *pi, const uint8_t pk[32], uint8_t *out, size_t cap)
{
    static bpw_node nodes[512];
    static char arena[512];
    static uint8_t touch[6 + INFO_TOUCH_CONTACTS * 51 + 1];
    bp_writer w;
    uint32_t root, arr;
    size_t tl;
    int night = info_night(c);
    bpw_init(&w, nodes, sizeof nodes / sizeof nodes[0], arena, sizeof arena);
    root = bpw_dict(&w);
    bpw_put_str(&w, root, "sourceVersion", c->source_version);
    bpw_put_uint(&w, root, "features", c->features);
    bpw_put_uint(&w, root, "statusFlags", c->status_flags);
    bpw_put_str(&w, root, "model", c->model);
    bpw_put_str(&w, root, "manufacturer", c->manufacturer);
    bpw_put_str(&w, root, "deviceID", c->device_id);
    if (c->bt_id[0]) {
        arr = bpw_array(&w);
        bpw_add(&w, arr, bpw_str(&w, c->bt_id));
        bpw_put(&w, root, "bluetoothIDs", arr);
    }
    bpw_put_str(&w, root, "name", c->name);
    if (c->firmware_revision[0])
        bpw_put_str(&w, root, "firmwareRevision", c->firmware_revision);
    if (c->hardware_revision[0])
        bpw_put_str(&w, root, "hardwareRevision", c->hardware_revision);
    if (pi)
        bpw_put_str(&w, root, "pi", pi);
    if (pk && c->info_pk)
        bpw_put_data(&w, root, "pk", pk, 32);
    bpw_put_bool(&w, root, "nightMode", night);
    bpw_put_bool(&w, root, "rightHandDrive", c->right_hand_drive);
    bpw_put_bool(&w, root, "keepAliveLowPower", c->keepalive_low_power);
    bpw_put_bool(&w, root, "keepAliveSendStatsAsBody", c->keepalive_stats_as_body);
    bpw_put(&w, root, "modes", modes(&w));
    if (!c->audio_disable) {
        bpw_put(&w, root, "audioLatencies", audio_latencies(&w, c->audio_latency_ms));
        bpw_put(&w, root, "audioFormats", audio_formats(&w, c->audio_rate));
    }
    arr = bpw_array(&w);
    bpw_add(&w, arr, bpw_str(&w, "vocoderInfo"));
    bpw_add(&w, arr, bpw_str(&w, "enhancedRequestCarUI"));
    bpw_put(&w, root, "extendedFeatures", arr);
    arr = bpw_array(&w);
    bpw_add(&w, arr, display(&w, info_display(c, 0), STREAM_TYPE_MAIN_SCREEN, night));
    if (info_display(c, 1))
        bpw_add(&w, arr, display(&w, info_display(c, 1), STREAM_TYPE_ALT_SCREEN, night));
    bpw_put(&w, root, "displays", arr);
    arr = bpw_array(&w);
    tl = info_touch_descriptor(c->main.width, c->main.height, touch, sizeof touch);
    if (c->hid_touch)
        bpw_add(&w, arr, hid_device(&w, INFO_HID_TOUCH_UID, "Touchscreen", touch, tl, c->main.uuid));
    if (c->hid_knob)
        bpw_add(&w, arr, hid_device(&w, INFO_HID_KNOB_UID, "Knob", INFO_KNOB_DESCRIPTOR, sizeof INFO_KNOB_DESCRIPTOR, c->main.uuid));
    if (c->hid_media)
        bpw_add(&w, arr, hid_device(&w, INFO_HID_MEDIA_UID, "Media", INFO_MEDIA_DESCRIPTOR, sizeof INFO_MEDIA_DESCRIPTOR, c->main.uuid));
    if (c->hid_telephony)
        bpw_add(&w, arr, hid_device(&w, INFO_HID_TELEPHONY_UID, "Telephony", INFO_TELEPHONY_DESCRIPTOR,
                                    sizeof INFO_TELEPHONY_DESCRIPTOR, c->main.uuid));
    bpw_put(&w, root, "hidDevices", arr);
    if (c->hevc)
        bpw_put(&w, root, "hevcInfo", bpw_dict(&w));
    if (c->oem_icon_label[0]) { /* V5-1: our own icon on the CarPlay home screen; tapping it hands the screen to the car */
        size_t in;
        unsigned iw, ih;
        const uint8_t *ip = oem_icon(c, &in);
        uint32_t icon = bpw_dict(&w);
        png_size(ip, in, &iw, &ih);
        bpw_put_bool(&w, root, "oemIconVisible", 1);
        bpw_put_str(&w, root, "oemIconLabel", c->oem_icon_label);
        bpw_put_data(&w, icon, "imageData", ip, in);
        bpw_put_uint(&w, icon, "widthPixels", iw);
        bpw_put_uint(&w, icon, "heightPixels", ih);
        bpw_put_bool(&w, icon, "prerendered", 1);
        arr = bpw_array(&w);
        bpw_add(&w, arr, icon);
        bpw_put(&w, root, "oemIcons", arr);
    }
    return bpw_serialize(&w, root, out, cap);
}

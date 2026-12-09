/* SPDX-License-Identifier: GPL-3.0-or-later
 * Car experiment (receiver plan B): can a process of ours show H.264 on the CarPlay video layer without dio_manager?
 * Plays an Annex B H.264 file through the unit's own NVIDIA libraries (libKD.so, libnvss_video.so, loaded at run time), then
 * hides the layer and closes. The call sequence and structure fields are protocol facts from a behaviour report on a working
 * implementation (private research notes); no code was taken. They are NOT
 * verified on MU1161: every call result is printed, and the program stops at the first failure.
 *
 *   wlcp_nvsstest [-x X -y Y -w W -h H] [-f FPS] [-l LOOPS] [-o OUTDEV] [-L LAYER] [-d CTX_RESTORE] FILE.h264
 *     -d N   also switch the display context like the reference (dmdt dc 95 LAYER; dmdt sc 0 95) and restore "dmdt sc 0 N" at the
 *            end; without -d nothing outside the decoder is touched (the picture may then stay hidden behind the HMI).
 * Exit 0 = every call returned 0. It refuses to run when the decoder is busy (wired CarPlay holds it): NvSSVideoOpen fails. */
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int (*f_kdinit)(void);
typedef void (*f_kdterm)(void);
typedef int (*f_open)(void **h, void *params);
typedef int (*f_h1)(void *h, void *p);
typedef int (*f_decode)(void *h, void *desc, unsigned ms);
typedef int (*f_close)(void *h);

static struct {
    f_kdinit kd_init;
    f_kdterm kd_term;
    f_open open;
    f_h1 configure, get_attr, set_attr;
    f_decode decode;
    f_close close;
} nv;

/* decode descriptor of the reference: 24 bytes on the 32-bit unit (pointer +0, length +4, timestamp +8, flag +16: 1 = picture,
 * 0 = SPS/PPS). Declared as a struct so a 64-bit host build (tests only) stays consistent with its stand-in library. */
typedef struct {
    const uint8_t *p;
    uint32_t len;
    uint64_t ts;
    uint8_t picture;
} nv_desc;
#if defined(__arm__)
_Static_assert(sizeof(nv_desc) == 24 && __builtin_offsetof(nv_desc, len) == 4 && __builtin_offsetof(nv_desc, ts) == 8 &&
                   __builtin_offsetof(nv_desc, picture) == 16, "decode descriptor layout");
#endif

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void *sym(void *lib, const char *n)
{
    void *p = dlsym(lib, n);
    if (!p)
        printf("nvsstest: symbol %s missing\n", n);
    return p;
}

static void *open_lib(const char *const *names)
{
    int i;
    for (i = 0; names[i]; i++) {
        void *h = dlopen(names[i], RTLD_NOW);
        if (h) {
            printf("nvsstest: loaded %s\n", names[i]);
            return h;
        }
    }
    printf("nvsstest: cannot load %s (%s)\n", names[0], dlerror());
    return NULL;
}

static int load(void)
{
    static const char *const kd[] = {"libKD.so", "/mnt/app/armle/usr/lib/libKD.so", "/usr/lib/libKD.so", NULL};
    static const char *const ss[] = {"libnvss_video.so", "/mnt/app/armle/usr/lib/libnvss_video.so", "/usr/lib/libnvss_video.so", NULL};
    void *a = open_lib(kd), *b = open_lib(ss);
    if (!a || !b)
        return -1;
    nv.kd_init = (f_kdinit)sym(a, "kdInitializeNV");
    nv.kd_term = (f_kdterm)sym(a, "kdTerminateNV");
    nv.open = (f_open)sym(b, "NvSSVideoOpen");
    nv.configure = (f_h1)sym(b, "NvSSVideoStreamConfigure");
    nv.get_attr = (f_h1)sym(b, "NvSSVideoGetAttribs");
    nv.set_attr = (f_h1)sym(b, "NvSSVideoSetAttribs");
    nv.decode = (f_decode)sym(b, "NvSSVideoDecode");
    nv.close = (f_close)sym(b, "NvSSVideoClose");
    return nv.kd_init && nv.kd_term && nv.open && nv.configure && nv.get_attr && nv.set_attr && nv.decode && nv.close ? 0 : -1;
}

/* ---- Annex B: NAL units ---- */
typedef struct {
    const uint8_t *p;
    size_t n;
    int type;
} nal;

/* next NAL from *pos (start code 00 00 01 or 00 00 00 01 included in the returned span) */
static int next_nal(const uint8_t *b, size_t len, size_t *pos, nal *out)
{
    size_t i = *pos, s, j;
    while (i + 3 <= len && !(b[i] == 0 && b[i + 1] == 0 && (b[i + 2] == 1 || (i + 4 <= len && b[i + 2] == 0 && b[i + 3] == 1))))
        i++;
    if (i + 3 > len)
        return 0;
    s = i;
    i += b[i + 2] == 1 ? 3 : 4;
    if (i >= len)
        return 0;
    out->type = b[i] & 0x1f;
    for (j = i + 1; j + 3 <= len; j++)
        if (b[j] == 0 && b[j + 1] == 0 && (b[j + 2] == 1 || (j + 4 <= len && b[j + 2] == 0 && b[j + 3] == 1)))
            break;
    if (j + 3 > len)
        j = len;
    out->p = b + s;
    out->n = j - s;
    *pos = j;
    return 1;
}

static void dmdt(const char *args)
{
    char cmd[96];
    int r;
    snprintf(cmd, sizeof cmd, "dmdt %s", args);
    r = system(cmd);
    printf("nvsstest: %s -> %d\n", cmd, r);
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

int main(int argc, char **argv)
{
    unsigned x = 0, y = 0, w = 800, hgt = 480, fps = 30, loops = 3, outdev = 0, layer = 59;
    int ctx_restore = -1, opt, rc = 1, kd = 0, opened = 0, shown = 0, switched = 0;
    void *h = NULL;
    uint8_t *buf = NULL, cfg[512], params[24], attr[64];
    nv_desc desc;
    size_t len = 0, cfglen = 0, pos;
    unsigned frames = 0, errors = 0, idr = 0, sw = 0, sh = 0;
    FILE *f;
    nal n;

    while ((opt = getopt(argc, argv, "x:y:w:h:f:l:o:L:d:")) != -1) {
        switch (opt) {
        case 'x': x = (unsigned)atoi(optarg); break;
        case 'y': y = (unsigned)atoi(optarg); break;
        case 'w': w = (unsigned)atoi(optarg); break;
        case 'h': hgt = (unsigned)atoi(optarg); break;
        case 'f': fps = (unsigned)atoi(optarg); break;
        case 'l': loops = (unsigned)atoi(optarg); break;
        case 'o': outdev = (unsigned)atoi(optarg) ? 1u : 0u; break;
        case 'L': layer = (unsigned)atoi(optarg); break;
        case 'd': ctx_restore = atoi(optarg); break;
        default: fputs("usage: wlcp_nvsstest [-x X -y Y -w W -h H] [-f FPS] [-l LOOPS] [-o OUTDEV] [-L LAYER] [-d CTX] FILE.h264\n", stderr); return 2;
        }
    }
    if (optind != argc - 1 || !fps || fps > 60 || !loops || loops > 100 || layer > 255 || !w || !hgt)
        return 2;
    f = fopen(argv[optind], "rb");
    if (!f) {
        printf("nvsstest: cannot open %s\n", argv[optind]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len == 0 || len > 8u * 1024u * 1024u || !(buf = malloc(len)) || fread(buf, 1, len, f) != len) {
        printf("nvsstest: file empty, over 8 MB or unreadable\n");
        fclose(f);
        return 2;
    }
    fclose(f);
    /* SPS and PPS: the first of each, concatenated with their start codes (the configuration record of the reference) */
    {
        int have7 = 0, have8 = 0;
        pos = 0;
        while (next_nal(buf, len, &pos, &n) && !(have7 && have8)) {
            if ((n.type == 7 && !have7) || (n.type == 8 && !have8)) {
                if (cfglen + n.n > sizeof cfg)
                    break;
                memcpy(cfg + cfglen, n.p, n.n);
                cfglen += n.n;
                have7 |= n.type == 7;
                have8 |= n.type == 8;
            }
        }
        if (!have7 || !have8) {
            printf("nvsstest: no SPS/PPS in the file\n");
            return 2;
        }
        /* stream size from the SPS is not parsed: the clip is made at the screen size (the README gives the ffmpeg line) */
        sw = w;
        sh = hgt;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    if (load())
        goto out;
    if ((rc = nv.kd_init()) != 0) {
        printf("nvsstest: kdInitializeNV -> %d\n", rc);
        rc = 1;
        goto out;
    }
    kd = 1;
    memset(params, 0, sizeof params);
    memcpy(params, &outdev, 4);  /* +0 output device */
    params[8] = 0x64;            /* +8, +9: values of the reference, meaning unknown */
    params[9] = 0x01;
    params[10] = (uint8_t)layer; /* +10 layer (59 = the CarPlay video layer) */
    {
        uint32_t eight = 8;      /* +12: 8 in the reference (buffer count?) */
        memcpy(params + 12, &eight, 4);
    }
    rc = nv.open(&h, params);
    printf("nvsstest: NvSSVideoOpen(layer %u, output %u) -> 0x%x\n", layer, outdev, (unsigned)rc);
    if (rc) {
        printf("nvsstest: decoder not available (wired CarPlay running?)\n");
        rc = 1;
        goto out;
    }
    opened = 1;
    {
        struct {
            uint32_t w, h;
            float fps;
        } sc = {sw, sh, (float)fps};
        rc = nv.configure(h, &sc);
        printf("nvsstest: NvSSVideoStreamConfigure(%ux%u @%u) -> 0x%x\n", sw, sh, fps, (unsigned)rc);
        if (rc)
            goto fail;
    }
    memset(attr, 0, sizeof attr);
    rc = nv.get_attr(h, attr);
    printf("nvsstest: NvSSVideoGetAttribs -> 0x%x\n", (unsigned)rc);
    if (rc)
        goto fail;
    {
        uint32_t r[8] = {0, 0, sw, sh, x, y, w, hgt}; /* source rectangle, then destination rectangle */
        attr[8] = 1;
        memcpy(attr + 12, r, sizeof r);
        rc = nv.set_attr(h, attr);
        printf("nvsstest: NvSSVideoSetAttribs(dest %u,%u %ux%u) -> 0x%x\n", x, y, w, hgt, (unsigned)rc);
        if (rc)
            goto fail;
    }
    if (ctx_restore >= 0) {
        char a[32];
        snprintf(a, sizeof a, "dc 95 %u", layer);
        dmdt(a);
        dmdt("sc 0 95");
        switched = 1;
    }
    /* configuration first (flag 0), then every slice NAL (types 1 and 5) as one frame (flag 1), paced at fps */
    memset(&desc, 0, sizeof desc);
    {
        desc.p = cfg;
        desc.len = (uint32_t)cfglen;
        desc.picture = 0;
        rc = nv.decode(h, &desc, 1000u / fps);
        printf("nvsstest: NvSSVideoDecode(SPS/PPS, %u bytes) -> 0x%x\n", (unsigned)cfglen, (unsigned)rc);
        if (rc)
            goto fail;
    }
    {
        unsigned l;
        uint64_t t0 = now_us(), period = 1000000u / fps, maxcall = 0;
        for (l = 0; l < loops && !g_stop; l++) {
            pos = 0;
            while (!g_stop && next_nal(buf, len, &pos, &n)) {
                int tries;
                uint64_t c0, c1;
                if (n.type != 1 && n.type != 5)
                    continue;
                memset(&desc, 0, sizeof desc);
                desc.p = n.p;
                desc.len = (uint32_t)n.n;
                desc.picture = 1;
                c0 = now_us();
                for (tries = 0;; tries++) {
                    rc = nv.decode(h, &desc, 1000u / fps);
                    if ((unsigned)rc != 0x80000006u || tries >= 3)
                        break;
                    usleep(10000);
                }
                c1 = now_us();
                if (c1 - c0 > maxcall)
                    maxcall = c1 - c0;
                frames++;
                idr += n.type == 5;
                if (rc) {
                    if (++errors <= 3 || errors % 100 == 0)
                        printf("nvsstest: NvSSVideoDecode(frame %u) -> 0x%x\n", frames, (unsigned)rc);
                    if (errors >= 10)
                        goto fail;
                } else if (!shown) {
                    memset(attr, 0, sizeof attr);
                    if (!nv.get_attr(h, attr)) {
                        attr[0x3d] = 0; /* not hidden */
                        attr[0x3c] = 1; /* apply */
                        rc = nv.set_attr(h, attr);
                        printf("nvsstest: first frame decoded, show layer -> 0x%x\n", (unsigned)rc);
                    }
                    shown = 1;
                }
                {   /* pacing */
                    uint64_t due = t0 + (uint64_t)frames * period, t = now_us();
                    if (due > t)
                        usleep((useconds_t)(due - t));
                }
            }
        }
        printf("nvsstest: %u frames (%u IDR), %u errors, slowest decode call %u us, %.1f s\n", frames, idr, errors,
               (unsigned)maxcall, (double)(now_us() - t0) / 1e6);
    }
    rc = errors ? 1 : 0;
    goto done;
fail:
    rc = 1;
done:
    if (opened) {
        memset(attr, 0, sizeof attr);
        if (!nv.get_attr(h, attr)) {
            attr[0x3c] = 1;
            attr[0x3d] = 1; /* hide */
            printf("nvsstest: hide layer -> 0x%x\n", (unsigned)nv.set_attr(h, attr));
        }
        printf("nvsstest: NvSSVideoClose -> 0x%x\n", (unsigned)nv.close(h));
    }
    if (switched) {
        char a[32];
        snprintf(a, sizeof a, "sc 0 %d", ctx_restore);
        dmdt(a);
    }
out:
    if (kd)
        nv.kd_term();
    free(buf);
    printf("nvsstest: RESULT %s\n", rc ? "FAILED" : "OK");
    return rc;
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Line protocol around the server state machines, for the optional interop test against a public client (test/interop_pyatv.py).
   stdin: "id" | "setup <hex>" | "verify <hex>" | "seal <hex>" | "open <hex>" | "events" | "ds <decimal id>" | "audio <hex>" | "micseal <hex>"
   stdout: "ID <pairing id> <ltpk hex>", "R <failed> <done> <hex>", "KEYS <read> <write>", "F <hex>", "P <hex>", "EV <read> <write>", "DS <out> <in>", "A <rc> <hex>", "M <hex>" */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/pair.h"
#include "../src/pcrypto.h"
#include "../src/frame.h"
#include "../src/audio.h"

typedef struct { uint8_t id[PAIR_ID_MAX]; size_t idlen; uint8_t pk[32]; int have; } store_t;
static store_t store;
static int st_find(void *c, const uint8_t *id, size_t n, uint8_t pk[32]) { (void)c; if (!store.have || n != store.idlen || memcmp(id, store.id, n)) return -1; memcpy(pk, store.pk, 32); return 0; }
static int st_save(void *c, const uint8_t *id, size_t n, const uint8_t pk[32]) { (void)c; memcpy(store.id, id, n); store.idlen = n; memcpy(store.pk, pk, 32); store.have = 1; return 0; }
static size_t unhex(const char *h, uint8_t *o, size_t cap) { size_t n = strlen(h) / 2; if (n > cap) n = cap; for (size_t i = 0; i < n; i++) { char b[3] = {h[2*i], h[2*i+1], 0}; o[i] = (uint8_t)strtoul(b, 0, 16); } return n; }
static void phex(const uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) printf("%02x", p[i]); }

int main(void)
{
    static uint8_t in[0x5000], out[0x5000]; static char line[0xA100];
    pcrypto_init();
    uint8_t seed[32]; for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0xC0 + i);
    pair_identity acc; pair_identity_set(&acc, "A3F1C2D4-0000-4000-8000-00000000BEEF", seed);
    pair_hooks hk = { .find_peer = st_find, .save_peer = st_save };
    pair_setup su; pair_setup_init(&su, &acc, &hk, "3939");
    pair_verify pv; pair_verify_init(&pv, &acc, &hk);
    frame_dir rx, tx;
    pair_channel_keys ds; uint64_t mic_ctr = 0; int have_ds = 0;
    while (fgets(line, sizeof line, stdin)) {
        char *cmd = strtok(line, " \n"), *arg = strtok(NULL, " \n"); size_t il = arg ? unhex(arg, in, sizeof in) : 0, ol = 0; int done = 0, failed = 0, r;
        if (!cmd) continue;
        if (!strcmp(cmd, "id")) { printf("ID %.*s ", (int)acc.idlen, (const char *)acc.id); phex(acc.ltpk, 32); puts(""); }
        else if (!strcmp(cmd, "setup")) {
            r = pair_setup_step(&su, in, il, out, sizeof out, &ol, &done, &failed);
            printf("R %d %d %d ", r, failed, done); phex(out, ol); puts("");
            if (done && su.have_shared) { printf("SHARED "); phex(su.shared, 64); puts(""); }
            if (done && (su.flags & PAIR_FLAG_TRANSIENT)) {           /* transient: the SRP key is the secret of the control channel */
                pair_channel_keys k; pair_derive_control_keys(su.shared, 64, &k); frame_dir_init(&rx, k.read_key); frame_dir_init(&tx, k.write_key);
                frame_dir_set_max(&tx, FRAME_HAP_MAX_PLAIN);
                printf("KEYS "); phex(k.read_key, 32); printf(" "); phex(k.write_key, 32); puts("");
            }
        } else if (!strcmp(cmd, "verify")) {
            r = pair_verify_step(&pv, in, il, out, sizeof out, &ol, &done, &failed);
            printf("R %d %d %d ", r, failed, done); phex(out, ol); puts("");
            if (done) { pair_channel_keys k; pair_derive_control_keys(pv.shared, 32, &k); frame_dir_init(&rx, k.read_key); frame_dir_init(&tx, k.write_key); frame_dir_set_max(&tx, FRAME_HAP_MAX_PLAIN); printf("KEYS "); phex(k.read_key, 32); printf(" "); phex(k.write_key, 32); puts(""); }
        } else if (!strcmp(cmd, "seal")) { long n = frame_seal_stream(&tx, in, il, out, sizeof out); printf("F "); phex(out, (size_t)n); puts(""); }
        else if (!strcmp(cmd, "open")) { size_t used; r = frame_open(&rx, in, il, out, sizeof out, &used, &ol); printf("P %d ", r); phex(out, r == 0 ? ol : 0); puts(""); }
        else if (!strcmp(cmd, "events")) { pair_channel_keys k; pair_derive_events_keys(pv.shared, 32, &k); printf("EV "); phex(k.read_key, 32); printf(" "); phex(k.write_key, 32); puts(""); }
        else if (!strcmp(cmd, "ds") && arg) { pair_derive_datastream_keys(pv.shared, 32, strtoull(arg, NULL, 10), &ds); have_ds = 1; printf("DS "); phex(ds.read_key, 32); printf(" "); phex(ds.write_key, 32); puts(""); }
        else if (!strcmp(cmd, "audio") && have_ds) { size_t ol3 = 0; r = audio_pkt_open(ds.read_key, in, il, out, sizeof out, &ol3); printf("A %d ", r); phex(out, r == 0 ? ol3 : 0); puts(""); }
        else if (!strcmp(cmd, "micseal") && have_ds && il >= AUDIO_RTP_HDR) { int n = audio_pkt_seal(ds.write_key, in, in + AUDIO_RTP_HDR, il - AUDIO_RTP_HDR, mic_ctr++, out, sizeof out); printf("M "); phex(out, n > 0 ? (size_t)n : 0); puts(""); }
        fflush(stdout);
    }
    return 0;
}

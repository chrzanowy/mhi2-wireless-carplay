/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The receiver's persistent pairing identity and the phones paired with it.
 * Files (all written atomically: temporary file + rename, or link for the first creation of pi):
 *   pi_file    the pairing identifier, a lower-case UUID + newline (the same file wlcp-bonjour reads for TXT pi; whichever
 *              daemon starts first creates it, the other one reads it)
 *   pk_file    the Ed25519 public key, 64 hex characters + newline (wlcp-bonjour's pk_file; 0x4301 parameter 4)
 *   ltsk_file  the Ed25519 secret seed, 64 hex characters, mode 0600; never logged
 *   peers_file one line per paired phone: "<identifier hex> <public key hex>" (at most AP_PEERS_MAX; a full table refuses new phones, a
 *              stored identifier keeps its key)
 * A changed identity makes every phone pair again, so the files are kept across restarts. */
#ifndef AP_IDENT_H
#define AP_IDENT_H
#include <stddef.h>
#include <stdint.h>

#include "pair.h"

#define AP_PEERS_MAX 16

typedef struct {
    char pi[37];
    pair_identity id;
    struct {
        uint8_t id[PAIR_ID_MAX];
        size_t idlen;
        uint8_t pk[32];
    } peer[AP_PEERS_MAX];
    unsigned npeers;
    char peers_file[200];
    unsigned saved, save_errors;
    unsigned find_misses; /* pair-verify lookups of an identifier that is not stored (E_UNKNOWN_PEER) */
} ap_ident;

/* Loads or creates the identity; 0 ok, -1 with err (paths only, no content). */
int ap_ident_load(ap_ident *a, const char *pi_file, const char *pk_file, const char *ltsk_file, const char *peers_file, char *err,
                  size_t errlen);
/* Settings app (hmi/APP-DESIGN.md 2.6, D2). Remove the pairing with this identifier (lower-case hex, as in peers_file): 0 removed,
   1 not stored, -1 the peers file could not be rewritten (the table is unchanged). The last one leaves an EMPTY peers file, never a
   deleted one (the supervisor restores a MISSING peers file from peers.bak). The identity (pi, pk, ltsk) is never touched. */
int ap_ident_forget(ap_ident *a, const char *peer_hex);
/* Delete-all / Bluetooth factory reset in the car: remove EVERY pairing and rewrite the peers file once (an EMPTY file, never a deleted
   one). With phones_path (may be NULL) a pairing that the phones file names in a pN.peer line is kept. The number removed (>= 0; 0 =
   nothing to remove, no rewrite), -1 when the peers file could not be rewritten (the table is unchanged, save_errors counts it).
   pi, pk and ltsk are never touched. */
int ap_ident_forget_all(ap_ident *a, const char *phones_path);
/* forget.pending (v=1, peer=<hex> lines, an "all=1" line = every pairing (see ap_ident_forget_all), other lines such as bt= ignored, at most 1024 bytes). First a leftover <path>.work (a start that
   stopped mid-apply) is applied, but a pairing that the phones file (phones_path, may be NULL) names in a pN.peer line again is kept;
   then <path> is claimed by rename to <path>.work, applied and the .work deleted. Damaged = left where it is, nothing removed. When
   the peers file cannot be rewritten the .work stays (and the later step is skipped). The number removed, 0 when there is no file,
   -1 on an error (logged). While the file BT_DELETE_WATCH_OFF exists in the directory of path (the GEM switch), a .work or
   <path> that holds an all=1 line is left as it is and nothing of it is applied (the peer= lines in it wait too). */
int ap_ident_apply_pending(ap_ident *a, const char *path, const char *phones_path);
/* lower-case hex of an identifier; out needs 2 * PAIR_ID_MAX + 1 */
void ap_ident_hex(const uint8_t *id, size_t n, char *out);
/* pair.h hooks bound to a (find_peer / save_peer; save_peer rewrites peers_file). */
pair_hooks ap_ident_hooks(ap_ident *a);
/* link() used for create-only files; tests replace it (no hard links on the unit's flash file system) */
extern int (*ap_ident_link)(const char *, const char *);

#endif

# pairing: receiver side of HomeKit-style pairing for wireless CarPlay (host prototype)

Not on any unit, not run against an iPhone. Plain C99 state machines, no sockets, no files, nothing that touches the unit.

| file | content |
|---|---|
| `src/tlv8.*` | TLV8 codec (255-byte fragments joined on reading) |
| `src/pcrypto.*` | the only place that knows libsodium: HKDF-SHA512, SHA-512, SHA-1 (own, for the MFi digest), ChaCha20-Poly1305 (12-byte nonce), X25519, Ed25519 |
| `src/bn.*`, `src/srp.*`, `src/srp_group.h` | SRP-6a, 3072-bit group (RFC 5054, g = 5), SHA-512; own 3072-bit Montgomery arithmetic (not constant time: the code is the fixed public setup code) |
| `src/pair.*` | `pair_setup_step` (M1..M6, transient flavour M1..M4, method 1 only with a coprocessor hook: the chip's certificate and signature in M4, sealed with nonce `PS-Msg04`), `pair_verify_step` (M1..M4), channel key derivation |
| `src/frame.*` | encrypted frames: `[len LE16][ciphertext][tag 16]`, AAD = length bytes, nonce = 4 zero bytes + 64-bit LE counter, at most 0x4000 bytes per frame (LIVI and xcertplay; `frame_dir_set_max` gives the HomeKit 1024) |
| `src/authsetup.*` | `/auth-setup` (MFi proof) behind an abstract signer: X25519, SHA-1 or SHA-256 digest of both public keys, signature hidden with AES-128-CTR (own implementation in `pcrypto.c`) |
| `src/audio.*` | audio data-stream packet codec: `[RTP 12][ciphertext][tag 16][counter 8 LE]`, AAD = RTP bytes 4..11, nonce = 4 zero bytes + counter; microphone splitting (at most 1416 plaintext bytes of whole PCM frames per datagram, sequence and timestamp advanced per fragment) |
| `src/screen.*` | screen data stream (110, 111): 128-byte clear header, opcode 0 sealed with AAD = the whole header and an 8-byte counter nonce, other opcodes clear; streamConnectionID check (0 and the last 32 ids refused) |
| `test/test_pairing.c` | TLV8, known answers (SHA-1, HKDF, RFC 8439, RFC 7748, RFC 8032, SRP against an independent Python oracle), self-interop (own controller drives the server), tamper, replay, wrong PIN |
| `test/vectors2.h`, `tools/gen_vectors2.py` | second set of known answers from an independent Python oracle: SRP with leading zero bytes, channel key labels and directions, `/auth-setup`, audio packets |
| `test/interop_pyatv.py`, `test/interop_sailplay.py`, `test/pair_cli.c` | optional interop against the public client in pyatv and against the phone-side modules of harbour-sailplay |

Run: `./fetch-libsodium.sh` (pinned libsodium 1.0.20, sha256 checked, host build into `build/`, which is not committed), then `./run_tests.sh`
(exit 77 and "SKIPPED" when libsodium has not been fetched; `../test.sh` treats that as skipped, not failed).
Optional interop: `python3 -m venv /tmp/pairenv && /tmp/pairenv/bin/pip install pyatv srptools==1.0.1` (network needed), then
`PAIR_INTEROP_PY=/tmp/pairenv/bin/python3 ./run_tests.sh`.

Optional second peer: `PAIR_SAILPLAY_DIR=<your checkout of harbour-sailplay> ./run_tests.sh`. Only seven pure-Python modules are copied into a temporary
directory and imported from there (see the header of `test/interop_sailplay.py`); nothing is fetched. It plays the iPhone: pair-setup, pair-verify, control frames,
event keys, data-stream keys and an audio packet.

**Test with a real iPhone on a Mac** (`test/mac_receiver.py`, Python standard library, the macOS `dns-sd` tool and `build/pair_cli`): the Mac is
announced as an AirPlay 2 speaker "WLCP Pair Test"; choosing it on an iPhone in the same Wi-Fi runs pair-setup (and in `--mode homekit` pair-verify)
against this code, then the first encrypted request is opened and answered. It plays no audio and stops after proving the control channel.
`make SODIUM=build/sodium build/pair_cli && python3 -I test/mac_receiver.py` (macOS asks once whether Python may accept incoming connections).
AirPlay 2 to a speaker normally pairs transiently (M1..M4, code 3939, SRP key as the control secret); the full M1..M6 + verify path of CarPlay is
what `--mode homekit` tries to provoke. The log holds the phone's name and addresses: it stays private.

**Result 2026-11-17 (an iPhone, AirPlay/980.77.1):** transient pair-setup M1..M4 (HKP 4, Flags 0x10, code 3939) passed and the
phone's first encrypted request opened. In `--mode homekit` the phone ran the **full pair-setup M1..M6 with method 0 and code 3939 without
asking the user** (HKP 0), then pair-verify M1..M4 (HKP 2), and the encrypted control channel worked **in both directions** (after our
encrypted reply to `/fp-setup` phase 1 the phone sent phase 3). Reconnecting, it skipped pair-setup and ran pair-verify only against the
stored identity. (Without feature bit 14 a plain AirPlay 2 speaker is dropped right after pairing: FairPlay is required there, not in CarPlay.)

The protocol facts were cross-checked against two open receiver stacks, see `../docs/PROTOCOL-CROSSCHECK.md`.

Cross-build for the unit (not tried): same libsodium tarball, `./configure --host=<QNX 6.5 ARMv7 triplet> --disable-shared --enable-minimal`, then
compile `src/*.c` with the same toolchain. Everything here is C99 with 32-bit limbs and no OS calls except `randombytes` (libsodium: `/dev/urandom`).

Settled by the luka-dev docs (a receiver that paired with a real iPhone; facts only, their SDK-derived code was not read; summary in
private research notes): **every channel key (control, events, data streams) derives from the
pair-verify shared secret** (`pair_verify.shared`, 32 bytes), not from the pair-setup key; method 1 carries the MFi proof in M4; 0x4301 parameter 4 and
the TXT/`/info` key `pi` are the pairing identifier string.
Still unverified against a phone: which method the iPhone sends in M1 (their client uses 0 with setup code 3939), the order of the two MFi sub-items in M4.

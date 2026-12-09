#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Pairing host tests. Exit 0 = passed, 77 = SKIPPED (libsodium not fetched, run ./fetch-libsodium.sh), other = failed.
# The optional interop test against a public client runs only when PAIR_INTEROP_PY points to a python with pyatv installed
# (throwaway virtualenv outside the repo, see README); otherwise it is reported as skipped and does not affect the result.
set -u
H=$(cd "$(dirname "$0")" && pwd)
SODIUM=${SODIUM:-$H/build/sodium}
if [ ! -f "$SODIUM/lib/libsodium.a" ]; then echo "SKIPPED: libsodium not fetched (run pairing/fetch-libsodium.sh)"; exit 77; fi
python3 -I "$H/tools/check_group.py" "$H/src/srp_group.h" || exit 1
python3 -I "$H/tools/gen_vectors2.py" "$H/src/srp_group.h" | cmp -s - "$H/test/vectors2.h" || { echo "test/vectors2.h is not what tools/gen_vectors2.py produces"; exit 1; }
make -s -C "$H" SODIUM="$SODIUM" test || exit 1
if [ -n "${PAIR_INTEROP_PY:-}" ] && [ -x "$PAIR_INTEROP_PY" ]; then
    make -s -C "$H" SODIUM="$SODIUM" build/pair_cli || exit 1
    "$PAIR_INTEROP_PY" -I "$H/test/interop_pyatv.py" "$H/build/pair_cli"; r=$?
    if [ $r = 77 ]; then echo "interop: SKIPPED (pyatv not importable)"; elif [ $r != 0 ]; then exit 1; fi
else
    echo "interop: SKIPPED (set PAIR_INTEROP_PY to a python with pyatv, see pairing/README.md)"
fi
# Optional: the phone-side modules of harbour-sailplay (pure Python) as a simulated iPhone, from a checkout you made yourself.
if [ -n "${PAIR_SAILPLAY_DIR:-}" ] && [ -d "$PAIR_SAILPLAY_DIR/carplay_proto" ]; then
    make -s -C "$H" SODIUM="$SODIUM" build/pair_cli || exit 1
    python3 -I "$H/test/interop_sailplay.py" "$H/build/pair_cli" "$PAIR_SAILPLAY_DIR"; r=$?
    if [ $r = 77 ]; then echo "interop_sailplay: SKIPPED"; elif [ $r != 0 ]; then exit 1; fi
else
    echo "interop_sailplay: SKIPPED (set PAIR_SAILPLAY_DIR to a checkout of harbour-sailplay, see pairing/README.md)"
fi
echo "pairing tests passed"

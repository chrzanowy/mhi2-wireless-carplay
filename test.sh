#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs every host test of this repository and prints a summary: common (clock, deadlines, file writes), bthook (log and register mode against a fake btstack),
# wlcpd (iAP2 pieces), pairing (HomeKit-style pair-setup/verify, run by pairing/run_tests.sh; SKIPPED until pairing/fetch-libsodium.sh was run), the audio
# relay (audio/test/run_tests.sh; SKIPPED until audio/fetch-codecs.sh was run or without ffmpeg), the cluster producer
# (cluster/test/run_tests.sh; SKIPPED without libsodium or ffmpeg with libx264), the own receiver airplayd (airplayd/test/run_tests.sh;
# SKIPPED without libsodium or the codecs of audio/; its end-to-end sessions need AIRPLAYD_SAILPLAY_DIR or PAIR_SAILPLAY_DIR), and the unit-side scripts (wlcp.sh, the btstack wrapper, the service card script) in every available shell.
# Set WLCP_MIB=<unzipped M.I.B. 3.6.0 folder> to include the card builder tests. Exit status 0 only when everything passed.
set -u
R=$(cd "$(dirname "$0")" && pwd)
T0=$SECONDS
FAILED=0
SUMMARY=()
OUTD=$(mktemp -d /tmp/wlcp-steps.XXXXXX)
trap 'rm -rf "$OUTD"' EXIT
# the steps are independent: run them side by side
start() {   # ID NAME COMMAND...
    local id=$1 name=$2; shift 2
    ( t=$SECONDS; "$@" > "$OUTD/$id.out" 2>&1; rc=$?   # exit 77 = SKIPPED (an optional dependency is missing), not a failure
      if [ $rc = 0 ]; then echo PASS > "$OUTD/$id.rc"; elif [ $rc = 77 ]; then echo SKIPPED > "$OUTD/$id.rc"; else echo FAIL > "$OUTD/$id.rc"; fi; echo $((SECONDS - t)) > "$OUTD/$id.t" ) &
    NAMES[$id]=$name
}
NAMES=()
start 1 "bthook host tests"             bash "$R/bthook/test/run_test.sh"
start 2 "wlcpd host tests"              make -s -C "$R/wlcpd" test
start 3 "unit scripts + cards (shells)" bash "$R/test/test_wlcp.sh"
start 4 "pairing (needs libsodium)"     bash "$R/pairing/run_tests.sh"
start 5 "audio relay (codecs, ffmpeg)"  bash "$R/audio/test/run_tests.sh"
start 6 "cluster producer (ffmpeg)"     bash "$R/cluster/test/run_tests.sh"
start 7 "airplayd receiver (libsodium)" bash "$R/airplayd/test/run_tests.sh"
start 8 "common (clock, file writes)"   make -s -C "$R/common" test
wait
make -s -C "$R/wlcpd" clean >/dev/null 2>&1; make -s -C "$R/common" clean >/dev/null 2>&1
for id in 1 2 3 4 5 6 7 8; do
    r=$(cat "$OUTD/$id.rc"); [ "$r" = PASS ] || [ "$r" = SKIPPED ] || { FAILED=$((FAILED+1)); echo "----- ${NAMES[$id]} (output)"; tail -40 "$OUTD/$id.out"; }
    SUMMARY+=("$(printf '%-6s %-34s %4ss  %s' "$r" "${NAMES[$id]}" "$(cat "$OUTD/$id.t")" "$(tail -1 "$OUTD/$id.out" | cut -c1-60)")")
done
echo
echo "=== summary"
for l in "${SUMMARY[@]}"; do echo "$l"; done
echo "total runtime: $((SECONDS - T0)) s; failed steps: $FAILED"
[ $FAILED = 0 ] && echo "ALL TESTS PASSED" || echo "TESTS FAILED"
exit $FAILED

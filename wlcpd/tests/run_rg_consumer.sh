#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Semantic check of the route guidance mailbox against the consumer: test_rg writes its scenario as step-N.bin, TestWlRg reads
# them with the rg bridge's MailboxReader + LiveModel from pmcp-rg.jar (WLCP_RG_JAR, e.g. <mhi2-aid-carplay build>/
# rg-mu1161-lanes-uturn-asf-m-aa-r-aa11-wl/pmcp-rg.jar) and the converted lsd.jar it was built against (WLCP_LSD_JAR).
# Host only; WLCP_RG_WORK = scratch directory (default a new one under /tmp). Run from wlcpd/ after `make test_rg`.
set -eu
H=$(cd "$(dirname "$0")/.." && pwd)
: "${WLCP_RG_JAR:?set WLCP_RG_JAR}" "${WLCP_LSD_JAR:?set WLCP_LSD_JAR}"
if ! command -v javac >/dev/null 2>&1; then echo "rg consumer check: SKIPPED (no JDK)"; exit 0; fi
W=${WLCP_RG_WORK:-$(mktemp -d /tmp/wlcp-rg-java.XXXXXX)}
rm -rf "$W/steps" "$W/classes"
mkdir -p "$W/steps" "$W/classes"
"$H/test_rg" "$W/steps" > "$W/test_rg.out" || { cat "$W/test_rg.out"; exit 1; }
javac -nowarn --release 8 -cp "$WLCP_RG_JAR:$WLCP_LSD_JAR" -d "$W/classes" "$H/tests/TestWlRg.java" 2>&1 | grep -v '^warning\|^Note:\|^1 warning' || true
java -cp "$W/classes:$WLCP_RG_JAR:$WLCP_LSD_JAR" com.cpmap.rgi.TestWlRg "$W/steps"

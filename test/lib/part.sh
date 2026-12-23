#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs one part in this process: part.sh PART_FILE BUILD_DIR OWN_DIR [SHELL] (started by test/test_wlcp.sh, which also ends every
# process the part leaves behind). A part finds here:
#   R     the repository             BUILD  the shared test build (lib/build.sh; read only for a part)
#   W     its own empty directory    SH     the shell under test (only a part that runs in every shell)
# and everything of lib/check.sh; "use LIB..." loads more of test/lib. It must finish with part_end.
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
PART=$1; BUILD=$2; W=$3
[ -n "${4:-}" ] && SH=$4
WD=$BUILD/wlcp; FAKEBT=$BUILD/btstack.fake
PYC() { python3 -I "$@"; }
. "$R/test/lib/check.sh"
. "$PART"
echo "$PART ended without part_end"
exit 1

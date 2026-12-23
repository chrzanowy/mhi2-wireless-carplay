# SPDX-License-Identifier: GPL-3.0-or-later
# airplayd's host tool bplist_tool (its own config parsers and /info builder), built when missing or out of date. It lies in
# airplayd/build, outside the part's directory: parts of two shells build it one after the other (needs SODIUM and CODECS, see airplayd/Makefile).
BPT="$R/airplayd/build/bplist_tool"
build_bplist_tool() {
    local i=0 lock="$BUILD/bplist_tool.lock"
    while ! mkdir "$lock" 2>/dev/null; do [ $i -lt 3000 ] || return 1; sleep 0.1; i=$((i + 1)); done
    make -C "$R/airplayd" -s "$BPT" >/dev/null 2>&1
    rmdir "$lock"
}

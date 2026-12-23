# SPDX-License-Identifier: GPL-3.0-or-later
# What every part has: loading of libraries, counted checks, the end of a part, small file helpers, waits with an upper bound.
# "  ok   " and "  FAIL " at the start of a line are what the runner counts.
USED=" check "
use() {   # LIB...: loads test/lib/LIB.sh, each one once
    local l
    for l in "$@"; do
        case "$USED" in *" $l "*) continue ;; esac
        USED="$USED$l "
        bash -n "$R/test/lib/$l.sh" || { echo "test/lib/$l.sh cannot be loaded"; exit 1; }
        . "$R/test/lib/$l.sh"
    done
}
FAILS=0
END_CHECKS=""   # functions a library wants called at the end of every part that uses it
ok()  { echo "  ok   $*"; }
bad() { echo "  FAIL $*"; FAILS=$((FAILS+1)); }
expect_out() { grep -q -- "$1" "$W/out" && ok "$2" || { bad "$2 (wanted '$1')"; sed 's/^/       | /' "$W/out" | tail -8; }; }
rc_is() { [ "$(cat "$W/rc")" = "$1" ] && ok "exit $1" || { bad "exit $(cat "$W/rc"), wanted $1"; sed 's/^/       | /' "$W/out" | tail -5; }; }
snapshot() { (cd "$1" && find . -type f -exec shasum -a 256 {} + 2>/dev/null | sort -k2); }
h() { shasum -a 256 < "$1" | awk '{print $1}'; }
size_of() { wc -c < "$1" | tr -d ' '; }
perms() { stat -f %Lp "$1" 2>/dev/null || stat -c %a "$1"; }   # the octal mode, e.g. 600
# wait_file PATH [SECONDS]: wait for a file to exist (a generous upper bound, not a fixed pause: the tests must not depend on the load)
wait_file() { _w_i=0; _w_max=$(( ${2:-60} * 10 )); while [ ! -e "$1" ] && [ $_w_i -lt $_w_max ]; do sleep 0.1; _w_i=$((_w_i + 1)); done; [ -e "$1" ]; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
# wait_grep FILE TEXT [SECONDS]: wait for a line with TEXT (fixed string)
wait_grep() { local i=0 m=$(( ${3:-20} * 10 )); while ! grep -qF -- "$2" "$1" 2>/dev/null && [ $i -lt $m ]; do sleep 0.1; i=$((i + 1)); done; grep -qF -- "$2" "$1" 2>/dev/null; }
wait_gone() { local i=0 m=$(( ${2:-20} * 10 )); while [ -e "$1" ] && [ $i -lt $m ]; do sleep 0.1; i=$((i + 1)); done; [ ! -e "$1" ]; }
if command -v shasum >/dev/null 2>&1; then H1="shasum -a 1"; H256="shasum -a 256"; else H1=sha1sum; H256=sha256sum; fi
# part_end: the last line of every part. A part that ends in any other way (exit, a syntax error, an unset variable) prints no
# result line, and the runner counts it as failed.
part_end() {
    local f
    for f in $END_CHECKS; do "$f"; done
    echo "FAILED CHECKS: $FAILS"
    [ $FAILS -gt 255 ] && exit 255
    exit $FAILS
}

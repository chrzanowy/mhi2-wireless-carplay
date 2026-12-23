#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host tests of the unit-side scripts: wlcp.sh (generated), btstack.wrapper.sh, wlcp-guard.sh, wlcp-fw.sh and the service card
# script, against a fake unit tree under a temp dir with fake tools. No firmware file is needed: the test build pins a fake btstack
# and fake daemons. Needs bash, python3, awk, shasum or sha1sum, and at least one of ksh / mksh.
#
#   test/test_wlcp.sh [SHELL...]       FULL run: every part, in ksh and mksh (whichever exist; the shells side by side)
#   test/test_wlcp.sh --quick [SHELL]  QUICK run (card/build_card.py runs it before every build): the parts marked quick, in ONE
#                                      shell (the first of ksh, mksh)
#   test/test_wlcp.sh --part NAME      only this part (may be given more than once; with --quick: in one shell)
#   test/test_wlcp.sh --list           the parts: name, once or in every shell, quick or not, title
#   WLCP_MIB=<M.I.B. 3.6.0 tree>       also tests the service card builder (skipped with a note when not given or not there);
#                                      the GEM card builder, verify_card.py and write_card.py are always tested (no M.I.B. needed)
#
# A part is a file test/parts/NAME.sh: adding the file adds the part. Its header has three lines the runner reads:
#   "# title: ...", "# runs: once" (host tools, no unit shell) or "# runs: every shell", and "# quick: yes" or "# quick: no".
# The rest is described in test/lib/part.sh. Each part runs in its own process with its own directory; what it leaves running is
# killed when it ends. The parts of one shell run one after the other: the guard tests measure rounds of 50 ms against wall-clock
# limits, and more load at the same time would make them fail.
# A part that ends early, runs no check at all or calls a command that is not found counts as a failure. Exit status: the number of failed checks (at most 255); 255
# also for wrong arguments. The last line is always "FAILED CHECKS: N" once parts have run.
set -u
R=$(cd "$(dirname "$0")/.." && pwd)
PARTS=$R/test/parts
PYC() { python3 -I "$@"; }
die() { echo "test_wlcp.sh: $*" >&2; exit 255; }
part_head() { sed -n "/^[^#]/q; s/^# $2: *//p" "$PARTS/$1.sh"; }   # PART KEY: a header line

QUICK=0; LIST=0; NAMED=" "; SHELLS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --quick) QUICK=1 ;;
        --list) LIST=1 ;;
        --part) [ $# -ge 2 ] || die "--part needs a name (--list shows them)"; NAMED="$NAMED$2 "; shift ;;
        -*) die "unknown option $1" ;;
        *) command -v "$1" >/dev/null 2>&1 || die "no such shell: $1 (a part is named with --part, --list shows them)"
           SHELLS+=("$1") ;;
    esac
    shift
done

# the parts to run: the named ones, else the quick ones, else all
ONCE=(); EACH=()
for n in $NAMED; do [ -f "$PARTS/$n.sh" ] || die "no such part: $n (--list shows them)"; done
for f in "$PARTS"/*.sh; do
    n=$(basename "$f" .sh); title=$(part_head "$n" title); runs=$(part_head "$n" runs); quick=$(part_head "$n" quick)
    [ -n "$title" ] || die "$f has no title line"
    case "$runs" in once|"every shell") ;; *) die "$f: '# runs:' must be once or every shell" ;; esac
    case "$quick" in yes|no) ;; *) die "$f: '# quick:' must be yes or no" ;; esac
    [ $LIST = 1 ] && { q=; [ $quick = yes ] && q=quick; printf '%-18s %-12s %-6s %s\n' "$n" "$runs" "$q" "$title"; continue; }
    if [ "$NAMED" != " " ]; then case "$NAMED" in *" $n "*) ;; *) continue ;; esac
    elif [ $QUICK = 1 ] && [ $quick = no ]; then continue; fi
    if [ "$runs" = once ]; then ONCE+=("$n"); else EACH+=("$n"); fi
done
[ $LIST = 1 ] && exit 0
[ $((${#ONCE[@]} + ${#EACH[@]})) -gt 0 ] || die "no part to run"
if [ ${#EACH[@]} -gt 0 ]; then
    if [ ${#SHELLS[@]} -eq 0 ]; then
        for s in ksh mksh; do command -v "$s" >/dev/null 2>&1 && SHELLS+=("$(command -v "$s")"); done
    fi
    [ ${#SHELLS[@]} -gt 0 ] || die "no ksh or mksh found"
    [ $QUICK = 1 ] && SHELLS=("${SHELLS[0]}")
fi

WORK=$(mktemp -d /tmp/wlcp-test.XXXXXX) || die "no temp directory"
LOOPS=""
clean_up() {   # also after a signal: the loops first (they start no further part), then the process group of every running part
    local p
    for p in $LOOPS; do kill -KILL "$p" 2>/dev/null; done
    for p in "$WORK"/*.group; do [ -f "$p" ] && kill -KILL -- "-$(cat "$p")" 2>/dev/null; done
    rm -rf "$WORK"
}
trap clean_up EXIT; trap 'exit 130' INT; trap 'exit 143' TERM HUP
T0=$SECONDS
[ $QUICK = 1 ] && [ "$NAMED" = " " ] && echo "QUICK run (the parts marked quick; one shell). The full run: bash test/test_wlcp.sh"
. "$R/test/lib/check.sh"; use build
FAILS=0
build_shared "$WORK" > "$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; echo "  FAIL the shared test build (test/lib/build.sh)"; echo "FAILED CHECKS: 1"; exit 255; }

run_part() {   # RUN PART [SHELL]: the part in its own process group and directory $WORK/RUN.PART, its output in RUN.PART.log
    local w="$WORK/$1.$2" t=$SECONDS g
    mkdir "$w"
    set -m   # job control: the background job gets a process group of its own
    bash "$R/test/lib/part.sh" "$PARTS/$2.sh" "$WORK" "$w" ${3:+"$3"} < /dev/null > "$w.log" 2>&1 &
    g=$!; set +m
    echo $g > "$WORK/$1.group"; wait $g
    kill -KILL -- "-$g" 2>/dev/null
    rm -f "$WORK/$1.group"; echo $((SECONDS - t)) > "$w.time"
}
report() {   # RUN PART [SHELL]: prints the part's output, adds its failures to FAILS
    local log="$WORK/$1.$2.log" tag="" f n c
    [ -n "${3:-}" ] && tag="[$(basename "$3")] "
    echo "[$2] $(part_head "$2" title) (${3:+$(basename "$3"), }$(cat "$WORK/$1.$2.time") s)"
    sed "s#^  FAIL #  FAIL $tag#" "$log" | grep -v '^FAILED CHECKS: '
    f=$(grep -c '^  FAIL ' "$log"); n=$(grep -c '^  ok ' "$log")
    if ! tail -1 "$log" | grep -q '^FAILED CHECKS: [0-9][0-9]*$'; then echo "  FAIL ${tag}part $2: no result (it ended early)"; f=$((f + 1))
    elif c=$(sed -n '$s/^FAILED CHECKS: //p' "$log"); [ "$c" -gt "$f" ]; then   # a bad whose output went elsewhere
        echo "  FAIL ${tag}part $2: it counted $c failures, its output shows $f"; f=$c
    elif [ $((f + n)) = 0 ]; then echo "  FAIL ${tag}part $2: it ran no check"; f=1; fi
    # a missing "use" or a typing mistake, in the words of bash, mksh and ksh93: the checks behind it may have tested nothing
    if grep -Eq ': (command not found|inaccessible or not found|not found)$' "$log"; then echo "  FAIL ${tag}part $2: a command was not found (above)"; f=$((f + 1)); fi
    FAILS=$((FAILS + f))
}

for n in ${ONCE[@]+"${ONCE[@]}"}; do run_part once "$n"; report once "$n"; done
i=0
for s in ${SHELLS[@]+"${SHELLS[@]}"}; do
    [ ${#EACH[@]} -gt 0 ] || break
    ( trap - EXIT INT TERM HUP; for n in "${EACH[@]}"; do run_part "sh$i" "$n" "$s"; done ) &
    LOOPS="$LOOPS $!"; i=$((i+1))
done
[ -n "$LOOPS" ] && wait $LOOPS
LOOPS=""; i=0
for s in ${SHELLS[@]+"${SHELLS[@]}"}; do
    [ ${#EACH[@]} -gt 0 ] || break
    for n in "${EACH[@]}"; do report "sh$i" "$n" "$s"; done
    i=$((i+1))
done
echo "checks passed: $(cat "$WORK"/once.*.log 2>/dev/null | grep -c '^  ok ') static + $(cat "$WORK"/sh*.log 2>/dev/null | grep -c '^  ok ') in the shell runs; duration $((SECONDS - T0)) s"
echo "FAILED CHECKS: $FAILS"
[ $FAILS -gt 255 ] && exit 255
exit $FAILS

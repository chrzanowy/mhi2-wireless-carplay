#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Integration tests of wlcp-bonjour against the real macOS mDNSResponder, on lo0. Service types and names are unique per
# run (_wa<N>._tcp for the receiver, _wc<N>._tcp for the fake phones), so nothing reaches real AirPlay/CarPlay devices
# and parallel runs do not see each other. Every background process is killed on exit, also on failure.
# usage: run_tests.sh path/to/wlcp-bonjour
set -u
BIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
PY="python3 -I"

if [ "$(uname)" != Darwin ] || ! command -v dns-sd >/dev/null 2>&1; then
    echo "run_tests: SKIPPED (needs macOS with dns-sd)"
    exit 0
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/wlcpb.XXXXXX")"
TMP="${TMP%/}"
TMP="$(echo "$TMP" | sed 's#//*#/#g')"
PIDS=()
cleanup() {
    local p
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && wait "$p" 2>/dev/null; done
    rm -rf "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

FAILS=0
CHECKS=0
ok() { CHECKS=$((CHECKS + 1)); echo "  ok   $1"; }
bad() { CHECKS=$((CHECKS + 1)); FAILS=$((FAILS + 1)); echo "  FAIL $1"; }
check_not() { local what="$1"; shift; if "$@"; then bad "$what"; else ok "$what"; fi; }
check() { local what="$1"; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }

bg() { "$@" & LAST=$!; PIDS+=("$LAST"); }
# run a command for N seconds, output to file
capture() { local secs="$1" out="$2"; shift 2; "$@" >"$out" 2>&1 & local p=$!; PIDS+=("$p"); sleep "$secs"; kill "$p" 2>/dev/null; wait "$p" 2>/dev/null; }
# wait until file contains pattern (fixed string) at least N times
wait_for() {
    local file="$1" pat="$2" n="${3:-1}" t="${4:-15}" i=0
    while [ $i -lt $((t * 10)) ]; do
        [ -f "$file" ] && [ "$(grep -cF -- "$pat" "$file")" -ge "$n" ] && return 0
        sleep 0.1; i=$((i + 1))
    done
    return 1
}
count() { [ -f "$1" ] && grep -cF -- "$2" "$1" || echo 0; }

RUN=$(( (RANDOM % 90000) + 10000 ))
TYPE_AP="_wa$RUN._tcp"
TYPE_CT="_wc$RUN._tcp"
NAME="wbrecv-$RUN"
HOST="wbhost-$RUN"
DEVID="02:00:00:00:00:01"
PKHEX="00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

conf() { # name file connect extra...
    local f="$2"
    {
        echo "name = $1"
        echo "service_type = $TYPE_AP"
        echo "ctrl_type = $TYPE_CT"
        echo "interface = lo0"
        echo "device_id = $DEVID"
        echo "host_name = $HOST"
        echo "pi_file = $TMP/pi"
        echo "pk_file = $TMP/pk.hex"
        echo "receiver_state_path = $TMP/rstate"
        echo "log_path = $TMP/$1.log"
        echo "pid_path = $TMP/$1.pid"
        echo "heartbeat_path = $TMP/$1.hb"
        echo "connect = $3"
        echo "test_hooks = yes"
        echo "pk_poll_s = 1"
        shift 3
        local x
        for x in "$@"; do echo "$x"; done
    } >"$f"
}

phone() { # label dir extra-args... ; registers <label>-$RUN as _wc<N>._tcp
    local label="$1" dir="$TMP/$1"; shift
    mkdir -p "$dir"
    bg $PY "$HERE/fake_phone.py" --dir "$dir" --port-file "$dir/port" "$@"
    local i=0
    while [ ! -s "$dir/port" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
    bg dns-sd -R "$label-$RUN" "$TYPE_CT" local "$(cat "$dir/port")" >/dev/null 2>&1
}

# receiver state file, as airplayd writes it (.new + rename); the pid is a live process (this shell) unless given
rstate() { # state [pid]
    local pid="${2:-$$}"
    { echo "v=1"; echo "state=$1"; echo "pid=$pid"; [ "$1" = listening ] && echo "addr=127.0.0.1"; echo "port=5000"; } >"$TMP/rstate.new"
    mv "$TMP/rstate.new" "$TMP/rstate"
}
rstate listening

echo "== config errors (-n)"
bad_conf() { # expected-substring lines...
    local want="$1"; shift
    printf '%s\n' "$@" >"$TMP/bad.conf"
    local out rc
    out="$("$BIN" -n -c "$TMP/bad.conf" 2>&1)"; rc=$?
    if [ $rc -eq 1 ] && echo "$out" | grep -qF -- "$want"; then ok "rejects: $want"; else bad "rejects: $want (rc $rc: $out)"; fi
}
bad_conf "'name' is required" "port = 5000"
bad_conf "unknown key 'bogus'" "name = x" "bogus = 1"
bad_conf "bad value for 'port'" "name = x" "port = 70000"
bad_conf "bad value for 'device_id'" "name = x" "device_id = 02:00:00"
bad_conf "header.2 must be" "name = x" "header.2 = NoColon"
bad_conf "'auto' is only for" "name = x" "txt.model = auto"
bad_conf "expected key = value" "name = x" "just words"
bad_conf "bad value for 'retries'" "name = x" "retries = 9"
bad_conf "bad value for 'log_cap_kb'" "name = x" "log_cap_kb = 512"
bad_conf "device_id = auto needs a real interface" "name = x" "interface = any"
"$BIN" -n -c "$TMP/nonexistent.conf" >/dev/null 2>&1; check "missing config file -> exit 1" [ $? -eq 1 ]
echo "zz" >"$TMP/pk.hex"
conf "$NAME" "$TMP/a.conf" yes
"$BIN" -n -c "$TMP/a.conf" >"$TMP/n.out" 2>&1; rc=$?
check "malformed pk file -> -n exit 1" [ $rc -eq 1 ]
echo "$PKHEX" >"$TMP/pk.hex"

conf "$NAME" "$TMP/a.conf" yes "txt.flags = -" "txt.model = TestModel1,1" "txt.vv = 2"
"$BIN" -n -c "$TMP/a.conf" >"$TMP/n.out" 2>&1; rc=$?
check "good config -> -n exit 0" [ $rc -eq 0 ]
check "-n prints no device ID" bash -c "! grep -qF '$DEVID' '$TMP/n.out'"

echo "== fake phones"
phone p1x                  # answers at once
phone p2x --refuse 2        # resets the first two connections
phone p3x --dead            # nothing listens: refused
sleep 1

echo "== register, browse, connect"
bg "$BIN" -c "$TMP/a.conf"
DPID=$LAST
check "registered" wait_for "$TMP/$NAME.log" "registered $TYPE_AP" 1 15
check "pid file written" bash -c "[ \"\$(cat '$TMP/$NAME.pid')\" = $DPID ]"
HB1=$(cat "$TMP/$NAME.hb" 2>/dev/null)
check "heartbeat file holds a counter" bash -c "grep -Eqx '[1-9][0-9]*' '$TMP/$NAME.hb'"
sleep 2.5
HB2=$(cat "$TMP/$NAME.hb" 2>/dev/null)
check "heartbeat counter moves every 2 s" [ "${HB2:-0}" -gt "${HB1:-0}" ]
check "pi file created" bash -c "grep -Eq '^[0-9a-f-]{36}$' '$TMP/pi'"
PI="$(cat "$TMP/pi" 2>/dev/null)"

capture 3 "$TMP/lookup.out" dns-sd -L "$NAME" "$TYPE_AP" local
capture 2 "$TMP/addr.out" dns-sd -G v4 "$HOST.local"
check "SRV: host $HOST.local port 5000" grep -qF "can be reached at $HOST.local.:5000" "$TMP/lookup.out"
for kv in "deviceid=$DEVID" "features=0x44440B80,0x21" "model=TestModel1,1" "srcvers=210.81" "pi=$PI" "pk=$PKHEX" "vv=2"; do
    check "TXT has $kv" grep -qF -- "$kv" "$TMP/lookup.out"
done
check "TXT has no flags (removed by config)" bash -c "! grep -qF 'flags=' '$TMP/lookup.out'"
check "A record $HOST.local -> 127.0.0.1" grep -qE "$HOST\.local\.[[:space:]]+127\.0\.0\.1" "$TMP/addr.out"

check "p1x: connect logged" wait_for "$TMP/$NAME.log" "phone 'p1x...' at *.*.*.1:" 1 10
P1PORT="$(cat "$TMP/p1x/port")"
printf 'GET /ctrl-int/1/connect HTTP/1.1\r\nHost: 127.0.0.1:%s\r\nAirPlay-Receiver-Device-ID: %s\r\nContent-Length: 0\r\n\r\n' \
    "$P1PORT" "$DEVID" >"$TMP/expect1.bin"
check "p1x: request is exactly the configured one" cmp -s "$TMP/expect1.bin" "$TMP/p1x/req-1.bin"
check "p1x: one connection" [ "$(wc -l <"$TMP/p1x/conns.txt" | tr -d ' ')" = 1 ]

echo "== retries"
check "p2x: success on attempt 3/3" wait_for "$TMP/$NAME.log" "phone 'p2x...' at *.*.*.1:$(cat "$TMP/p2x/port"): connect sent" 1 15
check "p2x: three connections" [ "$(wc -l <"$TMP/p2x/conns.txt" 2>/dev/null | tr -d ' ')" = 3 ]
check "p2x: attempt 3/3 in the log" grep -qF "attempt 3/3, reply 200" "$TMP/$NAME.log"
check "p2x: retries about 1 s apart" $PY -c '
import sys
t=[float(l.split()[1]) for l in open(sys.argv[1])]
sys.exit(0 if len(t)==3 and all(0.8<=b-a<=2.5 for a,b in zip(t,t[1:])) else 1)' "$TMP/p2x/conns.txt"
check "p2x: request after retries correct" grep -qF "AirPlay-Receiver-Device-ID: $DEVID" "$TMP/p2x/req-3.bin"
check "p3x: gave up after 3 attempts" wait_for "$TMP/$NAME.log" "phone 'p3x...': gave up after 3 attempts" 1 15
check "p3x: three refused attempts" [ "$(grep -F "p3x" "$TMP/$NAME.log" | grep -cF 'failed: connect')" = 3 ]

echo "== mdnsd connection drop (test hook)"
kill -USR1 "$DPID"
check "drop detected" wait_for "$TMP/$NAME.log" "connection to mdnsd lost; next registration in 1 s" 1 5
check "re-registered" wait_for "$TMP/$NAME.log" "registered $TYPE_AP" 2 15
capture 3 "$TMP/lookup2.out" dns-sd -L "$NAME" "$TYPE_AP" local
check "service found again after the drop" grep -qF "can be reached at $HOST.local.:5000" "$TMP/lookup2.out"
sleep 6
check "no second connect to p1x after the drop" [ "$(wc -l <"$TMP/p1x/conns.txt" | tr -d ' ')" = 1 ]
kill -USR1 "$DPID"
check "second drop: backoff doubles (2 s, up < 30 s)" wait_for "$TMP/$NAME.log" "next registration in 2 s" 1 5
check "re-registered again" wait_for "$TMP/$NAME.log" "registered $TYPE_AP" 3 15

echo "== receiver state file (cable wins)"
L="$TMP/$NAME.log"
found() { capture 2 "$TMP/rs.out" dns-sd -L "$NAME" "$TYPE_AP" local; grep -qF 'can be reached at' "$TMP/rs.out"; }
P1N="$(wc -l <"$TMP/p1x/conns.txt" | tr -d ' ')"
rstate yielded
check "yielded: withdrawal logged" wait_for "$L" "receiver state: yielded -> registration withdrawn" 1 5
check_not "yielded: service not found" found
rstate listening
check "listening: advertising logged" wait_for "$L" "receiver state: listening -> advertising" 1 5
check "listening: registered again" wait_for "$L" "registered $TYPE_AP" 4 15
check "listening: service found" found
rm -f "$TMP/rstate"
check "missing: withdrawal logged" wait_for "$L" "receiver state: missing -> registration withdrawn" 1 5
check_not "missing: service not found" found
rstate listening
check "listening again (2nd advertising line)" wait_for "$L" "receiver state: listening -> advertising" 2 5
check "registered once more" wait_for "$L" "registered $TYPE_AP" 5 15
true & DEADPID=$!; wait "$DEADPID"
rstate listening "$DEADPID"
check "dead pid: withdrawal logged" wait_for "$L" "receiver state: dead pid -> registration withdrawn" 1 5
check_not "dead pid: service not found" found
rstate listening
check "registered after the dead pid is replaced" wait_for "$L" "registered $TYPE_AP" 6 15
check "p1x contacted again once after listening returned, not while withdrawn" bash -c "sleep 3; [ \"\$(wc -l <'$TMP/p1x/conns.txt' | tr -d ' ')\" -gt $P1N ]"

echo "== pk file change -> TXT update"
echo "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100" >"$TMP/pk.hex"
check "TXT updated" wait_for "$TMP/$NAME.log" "pk file changed: TXT updated" 1 6
capture 3 "$TMP/lookup3.out" dns-sd -L "$NAME" "$TYPE_AP" local
check "new pk advertised" grep -qF "pk=ffeeddccbbaa9988" "$TMP/lookup3.out"

echo "== log masking"
L="$TMP/$NAME.log"
check "log has masked address" grep -qF '*.*.*.1:' "$L"
for s in "127.0.0.1" "p1x-$RUN" "p2x-$RUN" "p3x-$RUN" "$DEVID" "$PI" "$PKHEX" "localhost"; do
    check "log does not contain '$s'" bash -c "! grep -qF -- '$s' '$L'"
done

echo "== SIGTERM"
kill -TERM "$DPID"
wait "$DPID"; rc=$?
check "exit 0 on SIGTERM" [ $rc -eq 0 ]
check "pid file removed" [ ! -e "$TMP/$NAME.pid" ]
check "heartbeat file removed" [ ! -e "$TMP/$NAME.hb" ]
check "stop logged" grep -qF " stop" "$L"
capture 3 "$TMP/lookup4.out" dns-sd -L "$NAME" "$TYPE_AP" local
check "service withdrawn" bash -c "! grep -qF 'can be reached at' '$TMP/lookup4.out'"

echo "== connect = no, pi stays stable"
NAME2="wbrecv2-$RUN"
conf "$NAME2" "$TMP/b.conf" no
phone p4x
bg "$BIN" -c "$TMP/b.conf"
BPID=$LAST
check "B registered" wait_for "$TMP/$NAME2.log" "registered $TYPE_AP" 1 15
check "B logs connect off" grep -qF "connect off" "$TMP/$NAME2.log"
capture 3 "$TMP/lookup5.out" dns-sd -L "$NAME2" "$TYPE_AP" local
check "same pi after restart" grep -qF "pi=$PI" "$TMP/lookup5.out"
sleep 2
check "p4x never contacted" [ ! -e "$TMP/p4x/conns.txt" ]
check "B: no browse result logged" bash -c "! grep -qF 'found' '$TMP/$NAME2.log'"
kill -TERM "$BPID"; wait "$BPID"

echo "== second instance refused while the first runs"
bg "$BIN" -c "$TMP/b.conf"
B2=$LAST
wait_for "$TMP/$NAME2.log" "registered $TYPE_AP" 2 15
"$BIN" -c "$TMP/b.conf" 2>/dev/null; rc=$?
check "second instance exits 1" [ $rc -eq 1 ]
kill -TERM "$B2"; wait "$B2"

echo "run_tests: $CHECKS checks, $FAILS failed"
[ $FAILS -eq 0 ]

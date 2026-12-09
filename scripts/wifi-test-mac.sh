#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Laptop side of the wlcp Wi-Fi test (GEM screen wl_diagnostics: "Wi-Fi test ..."):
# connect this computer to the car's hotspot, run this script, then press the Wi-Fi test button in the car.
# It starts iperf 2 servers (TCP and UDP, port 5001: the unit measures unit -> laptop) and, in the background, iperf
# clients that look for the unit's servers (TCP 49152, UDP 49153: laptop -> unit, the only ports the unit's firewall
# lets in). Everything goes to wifi-test-mac-<time>.log in the current directory. Ctrl-C stops all. iperf3 is not compatible: the unit has iperf 2.0.5.
set -u

if ! command -v iperf > /dev/null 2>&1; then
    echo "iperf not found. Install iperf 2:  brew install iperf   (iperf3 does not work with the unit)"
    exit 1
fi
ver=$(iperf --version 2>&1 | head -1)
case "$ver" in
    *"iperf version 2"*|*"iperf 2"*) ;;
    *)
        echo "This is not iperf 2: $ver"
        echo "Install iperf 2:  brew install iperf   (iperf3 is not compatible with the unit)"
        exit 1 ;;
esac

ip=""
for ifc in $(ifconfig -l 2> /dev/null); do
    a=$(ifconfig "$ifc" 2> /dev/null | awk '$1 == "inet" && $2 ~ /^10\.173\.189\./ { print $2; exit }')
    if [ -n "$a" ]; then ip=$a; break; fi
done
unit=""
if [ -n "$ip" ]; then
    unit="${ip%.*}.1"
    echo "This computer on the car hotspot: $ip (the unit's Wi-Fi is $unit)"
else
    echo "This computer is not on the car hotspot (no address 10.173.189.x). Connect to the car's Wi-Fi first."
fi

log="wifi-test-mac-$(date +%Y%m%d-%H%M%S).log"
echo "Log: $PWD/$log"
echo "Servers: TCP 5001 and UDP 5001 (unit to laptop); clients to the unit (TCP 49152, UDP 49153) start by themselves. Press the Wi-Fi test button in the car now. Ctrl-C stops."

iperf -s -i 2 -f m > >(tee -a "$log") 2>&1 &
tcp_pid=$!
iperf -s -u -i 2 -f m > >(tee -a "$log") 2>&1 &
udp_pid=$!

# laptop -> unit: the unit opens its servers one after the other (TCP, UDP 8M, UDP 16M, about 25 s each) during the test.
# Here the three clients are tried in that order, every 2 s while there is no server (connection refused / no server report).
# A run counts when iperf exits 0 and printed its result (UDP: and the server's report); it goes into the log.
client_loop() {
    local n=0 miss=0 name out
    local -a cmd
    out=$(mktemp "${TMPDIR:-/tmp}/wifi-test-mac.XXXXXX") || return
    while :; do
        case $n in
            0) name="TCP"; cmd=(iperf -c "$unit" -p 49152 -t 10 -i 2 -f m) ;;
            1) name="UDP 8M"; cmd=(iperf -u -c "$unit" -p 49153 -b 8M -l 1200 -t 10 -i 2 -f m) ;;
            *) name="UDP 16M"; cmd=(iperf -u -c "$unit" -p 49153 -b 16M -l 1200 -t 10 -i 2 -f m) ;;
        esac
        if "${cmd[@]}" > "$out" 2>&1 && grep -q "Mbits/sec" "$out" \
            && { [ "$n" = 0 ] || { grep -Eq 'Server Report|[0-9] ms +[0-9]+/ *[0-9]+' "$out" && ! grep -q "did not receive ack" "$out"; }; }; then
            {
                echo "=== laptop to unit $name $(date)"
                echo "$ ${cmd[*]}"
                cat "$out"
                echo "=== end laptop to unit $name"
            } | tee -a "$log"
            n=$(( (n + 1) % 3 )); miss=0
            # the unit's server window for this run is still open for a while: wait for the next one
            if [ "$n" != 0 ]; then sleep 14; else sleep 2; fi
        else
            # UDP is only sent right after a counted TCP run; a few misses (the unit's window is over) and the loop waits
            # for the next TCP window, so no UDP load runs into the unit-to-laptop measurements of the next test
            if [ "$n" != 0 ]; then miss=$((miss + 1)); [ "$miss" -ge 3 ] && { n=0; miss=0; }; fi
            sleep 2
        fi
    done
}
cli_pid=""
if [ -n "$unit" ]; then
    client_loop &
    cli_pid=$!
fi

stop() {
    trap - INT TERM
    [ -n "$cli_pid" ] && pkill -P "$cli_pid" 2> /dev/null
    kill "$tcp_pid" "$udp_pid" $cli_pid 2> /dev/null
    sleep 1
    echo
    echo "Servers stopped. Log: $PWD/$log"
    exit 0
}
trap stop INT TERM
wait

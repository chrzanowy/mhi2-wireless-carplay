#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Laptop side of the wlcp firewall test (GEM screen wl_diagnostics: "Firewall ..."): with this computer on the car's hotspot,
# it tries every CarPlay port of the unit and says, per port, what the unit's filter does with it:
#   connected  the port is open and something listens (TCP 5000 is the stock AirPlay receiver: it also answers GET /info)
#   refused    the filter lets it through, nothing listens there now (5001 6030 7001 only listen during a session)
#   timeout    the filter drops it (the stock rules drop every CarPlay port on the hotspot)
# Run it before "Firewall: open ...", after it, and after "Firewall: back ...":  fw-test-mac.sh before|open|closed
# What it sends: TCP connects that are closed at once (nc -z) to the ports below, ping to the unit, one multicast ping6 to
# find the unit's IPv6 link-local address (matched by its MAC; no other device is probed), one GET /info to port 5000, and
# 5 s of Bonjour browsing (_airplay._tcp: mDNS queries). Port 49152 is the stock-open reference port (the telnet-wifi button
# puts the unit's telnetd there: a bare connect, nothing typed). Everything goes to fw-test-mac-<label>-<time>.log in the current
# directory; the /info answer (it holds the unit's hotspot MAC as deviceid) stays in that folder: private, mask before sharing.
set -u
UNIT=10.173.189.1
LABEL=${1:-run}
case "$LABEL" in *[!A-Za-z0-9_-]*) echo "label: letters, digits, - and _ only"; exit 1 ;; esac
TS=$(date +%Y%m%d-%H%M%S)
LOG="fw-test-mac-$LABEL-$TS.log"
exec > >(tee "$LOG") 2>&1

echo "=== fw-test-mac $LABEL $(date)"
IF=$(route -n get "$UNIT" 2>/dev/null | awk '/interface:/ { print $2 }')
echo "route to $UNIT: interface ${IF:-none}"
if ! ping -c 2 -t 4 "$UNIT" > /dev/null 2>&1; then
    echo "RESULT=NO_UNIT ($UNIT does not answer ping: is this computer on the car's hotspot, and is the hotspot above other networks?)"
    exit 1
fi
echo "ping $UNIT: ok"

probe() {   # HOST PORT -> connected | refused | timeout (a TCP connect and close, nothing is sent)
    out=$(nc -z -v -G 4 "$1" "$2" 2>&1); rc=$?
    if [ $rc = 0 ]; then echo connected
    else case "$out" in *refused*) echo refused ;; *) echo timeout ;; esac; fi
}

echo "--- IPv4 TCP"
OPEN=0; DROP=0
for p in 5000 5001 6030 6031 7001; do
    r=$(probe "$UNIT" "$p"); echo "  tcp $p: $r"
    case "$r" in timeout) DROP=$((DROP + 1)) ;; connected|refused) OPEN=$((OPEN + 1)) ;; esac
done
for p in 49152; do r=$(probe "$UNIT" "$p"); echo "  tcp $p (stock open port, reference): $r"; done

echo "--- GET /info on $UNIT:5000"
INFO="fw-info-$LABEL-$TS"
code=$(curl -s -D "$INFO.headers" -o "$INFO.bin" -w '%{http_code}' --connect-timeout 4 --max-time 8 "http://$UNIT:5000/info")
echo "  http status: ${code:-none}, body $(wc -c < "$INFO.bin" 2>/dev/null | tr -d ' ') bytes (headers: $INFO.headers)"
if [ -s "$INFO.bin" ] && plutil -p "$INFO.bin" > "$INFO.txt" 2>/dev/null; then
    echo "  body is a property list: $INFO.txt (keys: $(grep -o '^  "[A-Za-z]*"' "$INFO.txt" | tr -d ' "' | tr '\n' ' '))"
fi

echo "--- IPv6 link-local (the unit only, found by the MAC address of $UNIT)"
MAC=$(arp -n "$UNIT" 2>/dev/null | awk '{ for (i = 1; i <= NF; i++) if ($i == "at") print $(i + 1) }')
V6=""
if [ -n "$IF" ] && [ -n "$MAC" ]; then
    ping6 -c 2 -i 1 "ff02::1%$IF" > /dev/null 2>&1      # fills the neighbour table (one multicast echo request)
    V6=$(ndp -an 2>/dev/null | awk -v i="$IF" -v m="$MAC" '$3 == i && $2 == m && $1 ~ /^fe80/ { split($1, x, "%"); print x[1]; exit }')
fi
if [ -n "$V6" ]; then r=$(probe "$V6%$IF" 5000); echo "  $V6 tcp 5000: $r"; else echo "  the unit's IPv6 link-local address was not found: skipped"; fi

echo "--- Bonjour _airplay._tcp for 5 s (the stock receiver registers on the cable interface only: none expected here)"
dns-sd -B _airplay._tcp local. > "$INFO.bonjour" 2>&1 & BP=$!
sleep 5; kill $BP 2>/dev/null; wait $BP 2>/dev/null
grep -E ' Add ' "$INFO.bonjour" | sed 's/^/  /' || true
grep -q ' Add ' "$INFO.bonjour" || echo "  nothing seen"

echo "RESULT=FW_TEST_MAC $LABEL: IPv4 CarPlay ports through the filter $OPEN of 5, dropped $DROP of 5, /info http ${code:-none}"
case "$LABEL" in
    before|closed) [ $DROP = 5 ] && echo "  as expected for the stock rules" || echo "  NOT as expected for the stock rules (some port is open)" ;;
    open) [ $OPEN = 5 ] && [ "$code" = 200 ] && echo "  as expected: the filter is open and the stock receiver answers" || echo "  NOT as expected: look at the lines above" ;;
esac

# SPDX-License-Identifier: GPL-3.0-or-later
# The automatic firewall bt/wlcp-fw.sh: a fake pfctl and the stock pf.conf, helpers to read what is live.
use guard
# ---- fw helpers: a fake pfctl and the stock pf.conf of the unit (with its load anchor lines), helpers to read what is live
PF="$W/pf"
export WLCP_FW_WATCH_INT=0.1 WLCP_FW_WATCH_WAIT=250
# the watcher (fw-watch) runs as a background job of the test shell: a fast interval, and every one ends before the next fake unit
fww_reap() {
    local p; p=$(cat "$RD/fw-watch.pid" 2>/dev/null)
    [ -n "$p" ] && kill "$p" 2>/dev/null
    for p in $(cat "$W/fww.pids" 2>/dev/null); do kill "$p" 2>/dev/null; done; rm -f "$W/fww.pids"; sleep 0.1
}
fww_pid() { local p; p=$(cat "$RD/fw-watch.pid" 2>/dev/null); [ -n "$p" ] && echo "$p" >> "$W/fww.pids"; echo "$p"; }
fww_alive() { local p; p=$(fww_pid); [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
fw_fakes() {   # a unit with the stock pf.conf live; $PF/current names the loaded file
    fww_reap; fresh_unit; rm -rf "$PF"; mkdir -p "$PF" "$W/unit/etc"
    cat > "$W/unit/etc/pf.conf" <<'PEOF'
# stock filter (test copy)
wlan_if = "uap0"
ext_if = "ppp0"
table <blacklist> persist
scrub in all
nat on $ext_if from ($wlan_if:network) to any -> ($ext_if)
pass quick on mmx0 all allow-opts
block in quick on $wlan_if from <blacklist> to any
pass in quick on $wlan_if proto udp from any port = bootpc to any port = bootp keep state (if-bound) allow-opts
block in quick on $wlan_if inet from ! ($wlan_if:network) to any
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port = 49152 keep state (if-bound) allow-opts
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port { 7500, 7501 } allow-opts
anchor "EXLAP" in on $wlan_if proto tcp from any to ($wlan_if) port = 25010
block in quick on $wlan_if from any to ($wlan_if)
pass in quick on $wlan_if from ($wlan_if:network) to ($wlan_if:network) keep state (if-bound) allow-opts
pass out quick on $wlan_if all keep state (if-bound) allow-opts
block in quick on $ext_if all
pass in quick on en0 proto tcp from any to (en0) port = 23 allow-opts
anchor "dns_data" out on $ext_if from ($ext_if) to any
load anchor dns_data from "/etc/pf.data.default"
anchor "wlan_data" in on $wlan_if from ($wlan_if:network) to any
load anchor wlan_data from "/etc/pf.data.default"
anchor "mmi_data" out on $ext_if from ($ext_if) to any
load anchor mmi_data from "/etc/pf.data.default"
PEOF
    echo "block return-icmp (host-unr) quick all" > "$W/unit/etc/pf.data.default"
    echo "$W/unit/etc/pf.conf" > "$PF/current"
    cat > "$W/unit/mnt/app/armle/sbin/pfctl" <<FEOF
#!/bin/sh
# fake pfctl: -sr, -sn, -nvf FILE, -f FILE, -a wlan_data -sr, -t blacklist -T show. "Parsing": macros replaced, block -> block
# drop, port lists expanded, nat lines only for -sn; knob port-names prints some ports by name (like /etc/services)
echo "\$*" >> "$PF/calls"
parse() {   # FILE MODE(rules|nat)
    grep -q SYNTAX_ERROR "\$1" && { echo "pfctl: syntax error in \$1" >&2; return 1; }
    awk -v mode="\$2" -v names="\`[ -e "$PF/port-names" ] && echo 1\`" '/^[ \t]*#/ || /^[ \t]*\$/ || /^[ \t]*load anchor / { next }
         /^[A-Za-z_][A-Za-z_0-9]* = / { v = \$3; gsub(/"/, "", v); mac["\\\$" \$1] = v; next }
         /^table / { next }
         { for (k in mac) gsub("\\\\" k, mac[k]); sub(/^block in /, "block drop in "); sub(/return-icmp \(host-unr\)/, "return-icmp(host-unr, port-unr)")
           if ((mode == "nat") != (\$1 == "nat")) next
           if (match(\$0, /port \{ [^}]* \}/)) { pre = substr(\$0, 1, RSTART - 1); post = substr(\$0, RSTART + RLENGTH)
               lst = substr(\$0, RSTART + 7, RLENGTH - 9); n = split(lst, p, /, */)
               for (i = 1; i <= n; i++) out(pre "port = " p[i] post); next }
           out(\$0) }
         function out(s) { if (names) { sub(/port = 7001 /, "port = afs3-callback ", s); sub(/port = 5353 /, "port = mdns ", s); sub(/port = 23 /, "port = telnet ", s) } print s }' "\$1"
}
cur=\`cat "$PF/current"\`
case "\$1" in
-sr) parse "\$cur" rules ;;
-sn) parse "\$cur" nat; [ -e "$PF/nat-changed" ] && case "\`cat "$PF/current-src" 2>/dev/null\`" in */ramdisk/*) echo "nat on uap0 from any to any -> (ppp0)" ;; esac; true ;;
-nvf) case "\$2" in */ramdisk/*) [ -e "$PF/reject-new" ] && { echo "pfctl: rules rejected" >&2; exit 1; } ;; esac
      # like the unit (2026-11-22): macros, then the NAT/rdr rules, the filter rules, then the rules of each "load anchor" line
      # (its "Loading anchor" line on stderr); PF_MAINONLY=1 (test helpers): the main ruleset only
      echo 'wlan_if = "uap0"'; parse "\$2" nat || exit 1
      case "\$2" in */ramdisk/*) [ -e "$PF/nat-new" ] && echo "nat on uap0 from any to any -> (ppp0)" ;; esac
      if [ -e "$PF/truncate-new" ] && case "\$2" in */ramdisk/*) true ;; *) false ;; esac; then parse "\$2" rules | sed '\$d'
      else parse "\$2" rules || exit 1; fi
      [ -n "\$PF_MAINONLY" ] && exit 0
      awk '/^load anchor / { f = \$5; gsub(/"/, "", f); print \$3, f }' "\$2" | while read an af; do
          printf '\nLoading anchor %s from %s\n' "\$an" "\$af" >&2
          [ -e "$PF/anchor-extra" ] && echo "pass in quick on uap0 all"
          case "\$2" in */ramdisk/*) [ -e "$PF/anchor-extra-new" ] && echo "pass in quick on uap0 all" ;; esac
          parse "$W/unit\$af" rules || exit 1
      done || exit 1 ;;
-f) [ -e "$PF/fail-load-all" ] && { echo "pfctl: load failed" >&2; exit 1; }
    case "\$2" in */ramdisk/*) [ -e "$PF/fail-load" ] && { echo "pfctl: load failed" >&2; exit 1; }
                               [ -e "$PF/ignore-load" ] && exit 0 ;; esac
    parse "\$2" rules > /dev/null || exit 1
    cp "\$2" "$PF/loaded-\$\$" && echo "$PF/loaded-\$\$" > "$PF/current" && echo "\$2" > "$PF/current-src" ;;
-a) echo "block return-icmp (host-unr) quick all" ;;
-t) cat "$PF/blacklist" 2>/dev/null; true ;;
*) echo "fake pfctl: unexpected \$*" >&2; exit 2 ;;
esac
FEOF
    chmod 755 "$W/unit/mnt/app/armle/sbin/pfctl"
}
pf_loads() { grep -c '^-f ' "$PF/calls" 2>/dev/null || true; }
pf_live() { sh "$W/unit/mnt/app/armle/sbin/pfctl" -sr 2>/dev/null; }
pf_stock() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$W/unit/etc/pf.conf" 2>/dev/null | awk '$1 == "pass" || $1 == "block" || $1 == "anchor" || $1 == "scrub"'; }
# our block: TCP 5000 5001 6030 6031 7001 and UDP 5353 6020 7010 7070-7075 for IPv4 and IPv6 (port lists expanded) + 2 mDNS groups
NRULES=30
L5000="pass in quick on uap0 inet proto tcp from (uap0:network) to (uap0) port = 5000 allow-opts"
BLK="block drop in quick on uap0 from any to (uap0)"
fw_bases() {   # pf.mlan0.conf / pf.ecm0.conf: other uplinks (other filter lines); pf.ppp0.conf: the filter of pf.conf with other NAT rules
    sed -e 's/^ext_if = "ppp0"/ext_if = "mlan0"/' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.mlan0.conf"
    sed -e 's/^ext_if = "ppp0"/ext_if = "ecm0"/' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.ecm0.conf"
    awk '{ print } /^nat on / { print "nat on ecm0 from ($wlan_if:network) to any -> (ecm0)" }' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.ppp0.conf"
}
pf_nat() { sh "$W/unit/mnt/app/armle/sbin/pfctl" -sn 2>/dev/null; }
pf_reload() { echo "$1" > "$PF/current"; echo "$1" > "$PF/current-src"; }   # what the connectionmanager does: a base file loaded
pf_base_nat() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$1" 2>/dev/null | awk '$1 == "nat" || $1 == "rdr" || $1 == "binat"'; }
pf_base_rules() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$1" 2>/dev/null | awk '$1 == "pass" || $1 == "block" || $1 == "anchor" || $1 == "scrub"'; }
# live = BASE + $NRULES pass rules directly above the uap0 block line, nothing else
pf_is_open_on() {
    pf_base_rules "$1" > "$W/b.txt"; pf_live > "$W/l.txt"
    awk -v b="$BLK" -v k=$NRULES 'NR == FNR { s[++n] = $0; next } { l[++m] = $0 } END { i = 1; while (s[i] == l[i]) i++; if (s[i] != b) exit 1; for (j = i; j < i + k; j++) if (l[j] !~ /^pass in quick on uap0 /) exit 1; if (l[i + k] != b || m != n + k) exit 1; for (j = i; j <= n; j++) if (s[j] != l[j + k]) exit 1 }' "$W/b.txt" "$W/l.txt"
}
export WLCP_TEST_SH="$SH"
fwauto() { sed -e "s#^WR=.*#WR='$W/unit'#" -e "s#^INT=.*#INT='0.1'#" -e "s#^DFB=.*#DFB='$W/fakebin/df'#" "$WD/payload/bt/wlcp-fw.sh" > "$W/fw-auto.sh"; }
fw_start() { fwauto; mkdir -p "$RD" "$LG"; [ -n "${FW_NOLOGOK:-}" ] || touch "$RD/log-space-ok"; ( cd "$W" && exec $SH "$W/fw-auto.sh" watch ) > /dev/null 2>&1 & echo "$!" >> "$W/fww.pids"; wait_file "$RD/fw-watch.pid" 10; }
fw_close() { ( cd "$W" && $SH "$W/fw-auto.sh" close ) > /dev/null 2>&1; }
g_files() { rm -rf "$WDREC"; mkdir -p "$WDREC" "$U/wlcp/bt" "$P" "$RD"; touch "$P/ENABLED"; id_put
    cp "$BUILD/fake-wlcpd" "$U/wlcp/bt/wlcpd"; cp "$BUILD/fake-rxd" "$U/wlcp/bt/airplayd"; cp "$BUILD/fake-rxd" "$U/wlcp/bt/wlcp-bonjour"
    chmod 755 "$U/wlcp/bt/wlcpd" "$U/wlcp/bt/airplayd" "$U/wlcp/bt/wlcp-bonjour"; for f in wlcpd airplayd wlcp-bonjour; do echo "# test" > "$U/wlcp/bt/$f.conf"; done; }
FWL="$LG/fw-watch.log"

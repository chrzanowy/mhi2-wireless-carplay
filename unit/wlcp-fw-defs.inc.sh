# SPDX-License-Identifier: GPL-3.0-or-later
# The hotspot firewall definitions of wireless CarPlay. Not a script of its own: card/wlcp_card.py copies the block between the
# markers verbatim into bt/wlcp-fw.sh (the watcher that wlcp-guard runs, with unit/wlcp-fw-watch.inc.sh as its body), and reads
# FW_TCP / FW_UDP from it (the card builder refuses an airplayd config whose phone-facing ports are not opened here).
# The ports (README "Firewall"): the ONE list for the watcher and the card builder, which refuses an airplayd config whose
# phone-facing ports are not in it (card/wlcp_card.py rx_fw_check). Only what the phone starts needs a rule: TCP 5000 control, 5001
# event channel, 6030 / 6031 screens 110 / 111, 7001 iAP2 data stream (also the ports of the stock receiver's wired session);
# UDP 5353 mDNS, 6020 keep-alive, 7010 timing (airplayd also answers the phone's requests), 7070-7075 audio 100 / 101 / 102 data
# and control. What the unit starts (its NTP requests, the microphone uplink, wlcp-bonjour's _carplay-ctrl connect, mDNS answers)
# goes out through the base's "pass out quick on uap0 all keep state" and its replies come back through that state.
# >>> fw definitions (the card builder copies this block verbatim into bt/wlcp-fw.sh)
FW_TCP='5000, 5001, 6030, 6031, 7001'
FW_UDP='5353, 6020, 7010, 7070, 7071, 7072, 7073, 7074, 7075'
FW_RULES="pass in quick on uap0 inet proto tcp from (uap0:network) to (uap0) port { $FW_TCP } allow-opts
pass in quick on uap0 inet proto udp from (uap0:network) to (uap0) port { $FW_UDP } allow-opts
pass in quick on uap0 inet proto udp from (uap0:network) to 224.0.0.251 port = 5353 allow-opts
pass in quick on uap0 inet6 proto tcp from any to (uap0) port { $FW_TCP } allow-opts
pass in quick on uap0 inet6 proto udp from any to (uap0) port { $FW_UDP } allow-opts
pass in quick on uap0 inet6 proto udp from any to ff02::fb port = 5353 allow-opts"
FW_BLOCK="block drop in quick on uap0 from any to (uap0)"
FW_CANDS="/etc/pf.conf /etc/pf.mlan0.conf /etc/pf.ecm0.conf /etc/pf.ppp0.conf"
# awk: the rule lines of pfctl output (every interface), blanks collapsed
# Only the filter rules: -sr prints no NAT/rdr (those are compared through -sn), and -nvf on the unit (2026-11-20) prints them before the
# filter rules. -nvf output is cut to the main ruleset first (FW_MAIN): the rules of the "load anchor" lines come after it.
FW_SEL='{ s = $0; gsub(/[ \t]+/, " ", s); sub(/^ /, "", s); sub(/ $/, "", s)
  if (s ~ /^(pass|block|anchor|match|scrub|antispoof) /) print s }'
# awk: the NAT rules of -sn or -nvf output, blanks collapsed, in one order (nat, rdr, binat; -nvf prints rdr first, -sn nat first)
FW_NATSEL='{ s = $0; gsub(/[ \t]+/, " ", s); sub(/^ /, "", s); sub(/ $/, "", s); t = s; sub(/ .*/, "", t); sub(/-anchor$/, "", t)
  if (t == "nat") a[++na] = s; else if (t == "rdr") b[++nb] = s; else if (t == "binat") c[++nc] = s }
END { for (i = 1; i <= na; i++) print a[i]; for (i = 1; i <= nb; i++) print b[i]; for (i = 1; i <= nc; i++) print c[i] }'
# awk: BASE NEW -> "same", "ours N" (NEW = BASE with N lines "pass in quick on uap0 ..." directly above the uap0 block line,
# nothing else different) or "other"; then up to 8 lines "> x" / "< x" that differ, for the log
FW_SHAPE='FILENAME == ARGV[1] { b[++nb] = $0; next } { l[++nl] = $0 }
END { i = 1; while (i <= nb && i <= nl && b[i] == l[i]) i++
  if (i > nb && i > nl) { print "same"; exit }
  k = nl - nb; ok = (k > 0 && b[i] == blk && l[i + k] == blk)
  for (j = i; ok && j < i + k; j++) if (l[j] !~ /^pass in quick on uap0 /) ok = 0
  for (j = i; ok && j <= nb; j++) if (b[j] != l[j + k]) ok = 0
  if (ok) { print "ours " k; exit }
  print "other"
  for (j = 1; j <= nl; j++) inb[l[j]]; for (j = 1; j <= nb; j++) inl[b[j]]
  for (j = 1; j <= nl && c < 8; j++) if (!(l[j] in inl)) { print "> " l[j]; c++ }
  for (j = 1; j <= nb && c < 8; j++) if (!(b[j] in inb)) { print "< " b[j]; c++ } }'
# the uap0 block line of a base file (macros allowed), and the awk that writes RULES BASE with the rules just above it
FW_RE='^block (drop |return )?in quick on ([$][A-Za-z_][A-Za-z_0-9]*|uap0) from any to [(]([$][A-Za-z_][A-Za-z_0-9]*|uap0)[)]$'   # no backslash: awk -v would eat it
FW_INS='FILENAME == ARGV[1] { r[++nr] = $0; next }
{ s = $0; sub(/#.*/, "", s); gsub(/[ \t]+/, " ", s); sub(/^ /, "", s); sub(/ $/, "", s)
  if (s ~ re) { print "# --- wlcp: wireless CarPlay on the hotspot (until the next restart) ---"; for (i = 1; i <= nr; i++) print r[i]; print "# --- end wlcp ---" }
  print }'
# "load anchor" (car 2026-11-22): `pfctl -nvf BASE` prints, after the main ruleset, the rules of every `load anchor NAME from "FILE"`
# line of BASE (the stock pf.conf: dns_data, wlan_data, mmi_data from /etc/pf.data.default, one block rule each). In the running
# unit they live inside their anchors, so -sr does not print them. Its "Loading anchor ..." lines go to stderr (lost, or mixed
# anywhere into the output), so they are no marker: the rules are cut by content. The -nvf rule lines of each FILE (pfctl -nvf
# FILE, in the order of the load lines) must be exactly the last rule lines of BASE's -nvf output; then they are cut off, else
# the base is not compared at all (unknown).
# awk: the FILE of every "load anchor" line of a pf file, one per line in file order; a load line it cannot read -> "?"
FW_LOADS='{ s = $0; sub(/#.*/, "", s); gsub(/[ \t]+/, " ", s); sub(/^ /, "", s); sub(/ $/, "", s)
  if (s !~ /^load( |$)/) next
  if (s ~ /^load anchor [^ ]+ from "?[^" ]+"?$/) { f = s; sub(/^load anchor [^ ]+ from "?/, "", f); sub(/"$/, "", f); print f } else print "?" }'
# awk: ANCHORS NVF -> NVF without the rule lines of the anchor files at its end (and every line after its last main rule);
# exit 1 when its last rule lines are not exactly those of ANCHORS (the -nvf output of the anchor files, in order)
FW_MAIN='function norm(x) { gsub(/[ \t]+/, " ", x); sub(/^ /, "", x); sub(/ $/, "", x); return x }
function isr(x) { return x ~ /^(pass|block|anchor|match|scrub|antispoof|nat|rdr|binat|no|nat-anchor|rdr-anchor|binat-anchor) / }
FILENAME == ARGV[1] { s = norm($0); if (isr(s)) a[++na] = s; next }
{ l[++nl] = $0; if (isr(norm($0))) r[++nr] = nl }
END { if (na > nr) exit 1
  for (j = 1; j <= na; j++) if (norm(l[r[nr - na + j]]) != a[j]) exit 1
  c = nl; if (na > 0) c = r[nr - na + 1] - 1
  for (i = 1; i <= c; i++) print l[i] }'
# <<< fw definitions

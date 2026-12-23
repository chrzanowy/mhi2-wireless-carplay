# SPDX-License-Identifier: GPL-3.0-or-later
# title: a second inetd on TCP 49152 with fakes: on, off, refusals, time limit, sessions, logs-clear
# runs: every shell
# quick: no
use fake_unit
FK="$W/fk"
tel_base() {   # a fresh unit with an ifconfig that shows the hotspot address
    fresh_unit; rm -rf "${FK:?}"; mkdir -p "$FK" "$W/unit/sbin" "$W/unit/usr/bin"
    printf '#!/bin/sh\necho "uap0: flags=8843<UP,BROADCAST,RUNNING> mtu 1500"; echo "        inet 10.173.189.1 netmask 0xffffff00"\n' > "$W/unit/sbin/ifconfig"; chmod 755 "$W/unit/sbin/ifconfig"
}
export WLCP_WT_TICK=0.02 WLCP_WT_WAIT=10 WLCP_WT_LIM_PROBE=150 WLCP_TEL_POLLS=40
export WLCP_TEL_TICK=2 WLCP_TEL_MINUTES=60       # the timer wakes every 2 s here and ends after 60 "minutes" of 3 ticks: no timer fires in the ordinary tests
TELLINE="49152 stream tcp nowait root /usr/sbin/telnetd in.telnetd"
tel_fakes() {
    tel_base; mkdir -p "$W/unit/usr/sbin" "$W/unit/etc"
    cat > "$W/unit/etc/inetd.conf" <<'FEOF'
# stock services
ftp     stream  tcp     nowait  root    /usr/sbin/ftpd          ftpd
telnet  stream  tcp     nowait  root    /usr/sbin/telnetd       in.telnetd
FEOF
    echo '#!/bin/sh' > "$W/unit/usr/sbin/telnetd"; chmod 755 "$W/unit/usr/sbin/telnetd"
    echo "100 usr/sbin/inetd /etc/inetd.conf" > "$FK/pidin.extra"
    cat > "$W/unit/usr/sbin/inetd" <<FEOF
#!/bin/sh
echo "\$*" >> "$FK/inetd.calls"
echo "\$\$ usr/sbin/inetd \$*" > "$FK/proc.\$\$"
[ -f "$FK/nolisten" ] || touch "$FK/listen"
trap 'rm -f "$FK/proc.\$\$" "$FK/listen"; exit 0' TERM
while :; do sleep 0.05; done
FEOF
    cat > "$W/unit/usr/bin/pidin" <<FEOF
#!/bin/sh
if [ "\$1" = family ]; then
    if [ -f "$FK/nofam" ]; then echo "     pid Name"; else echo "     pid     Ppid     Pgrp Name"; fi
    cat "$FK"/fam.* 2>/dev/null
    exit 0
fi
echo "     pid Arguments"
cat "$FK/pidin.extra" "$FK"/proc.* 2>/dev/null
exit 0
FEOF
    cat > "$W/unit/usr/bin/netstat" <<FEOF
#!/bin/sh
echo "Active Internet connections (including servers)"
echo "Proto Recv-Q Send-Q  Local Address          Foreign Address        State"
echo "tcp        0      0  *.23                   *.*                    LISTEN"
[ -f "$FK/listen" ] || [ -f "$FK/busytcp" ] && echo "tcp        0      0  *.49152                *.*                    LISTEN"
exit 0
FEOF
    cat > "$W/unit/sbin/pfctl" <<FEOF
#!/bin/sh
echo "\$*" >> "$FK/pfctl.calls"
FEOF
    chmod 755 "$W/unit/usr/sbin/inetd" "$W/unit/usr/bin/pidin" "$W/unit/usr/bin/netstat" "$W/unit/sbin/pfctl"
}
tel_reap() { for f in "$FK"/proc.*; do [ -f "$f" ] && kill "${f##*proc.}" 2>/dev/null; done; sleep 0.2; }
tel_fakes
base=$(snap_unit)
run telnet-wifi-on; rc_is 0
expect_out "RESULT=TELNET_WIFI_ON pid=" "on: result line"
[ "$(cat "$RD/inetd-wifi.conf")" = "$TELLINE" ] && ok "config: the stock telnet line with only the service field 49152" || bad "config: $(cat "$RD/inetd-wifi.conf" 2>&1)"
TP=$(cat "$RD/telnet-wifi.pid" 2>/dev/null)
[ -n "$TP" ] && [ -f "$FK/proc.$TP" ] && kill -0 "$TP" 2>/dev/null && ok "pid file holds the pid of the started inetd" || bad "pid file: '$TP'"
[ -e "$RD/telnet-wifi.on" ] && ok "marker written" || bad "marker missing"
[ "$(cat "$FK/inetd.calls")" = "$W/unit/ramdisk/wlcp/inetd-wifi.conf" ] && ok "inetd started once, with our config path as its only argument" || bad "inetd calls: $(cat "$FK/inetd.calls")"
expect_out "telnet 10.173.189.1 49152" "prints the uap0 address and the port"
expect_out "WARNING: .*root password gets a root shell" "prints the root shell warning"
expect_out "should close by itself 60 minutes after" "F9: the screen says that it closes by itself, and when"
expect_out "also end the sessions opened through it" "F9: and that off also ends the sessions"
[ "$(ls "$RD" | tr '\n' ' ')" = "inetd-wifi.conf telnet-wifi.on telnet-wifi.pid " ] && ok "only the three files in /ramdisk/wlcp" || bad "ramdisk: $(ls "$RD")"
[ "$base" = "$(snap_unit)" ] && ok "nothing written outside /ramdisk" || bad "on wrote outside /ramdisk"
[ ! -e "$FK/pfctl.calls" ] && ok "pfctl not called" || bad "pfctl called: $(cat "$FK/pfctl.calls")"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ALREADY_ON" "already on: refused"
[ "$(wc -l < "$FK/inetd.calls" | tr -d ' ')" = 1 ] && [ "$(cat "$RD/telnet-wifi.pid")" = "$TP" ] && ok "already on: nothing started, pid file unchanged" || bad "second start happened"
run verify; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): ON, pid $TP" "verify shows it is on"
run wl-status; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): ON" "WL status shows it is on"
# logs-clear leaves it alone
run logs-clear; rc_is 0
[ -e "$RD/inetd-wifi.conf" ] && [ -e "$RD/telnet-wifi.pid" ] && [ -e "$RD/telnet-wifi.on" ] && kill -0 "$TP" 2>/dev/null && expect_out "Telnet on Wi-Fi is on: its process and its files" "logs-clear: process and the three files left alone" || bad "logs-clear touched the telnet service"
# off
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped" "off: result line"
kill -0 "$TP" 2>/dev/null && bad "inetd still running" || ok "off: the process is gone"
[ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/telnet-wifi.on" ] && ok "off: config, pid and marker removed" || bad "files left: $(ls "$RD")"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_RUNNING" "off when nothing runs: safe"
run verify; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): off" "verify shows it is off"
[ ! -e "$FK/pfctl.calls" ] && ok "pfctl never called (on, off, status)" || bad "pfctl called"
tel_reap
# ---- F9: time limit and sessions
# a one minute limit with 0.05 s ticks (3 ticks): the timer ends it by itself, nothing is left behind
tel_fakes; export WLCP_TEL_MINUTES=1 WLCP_TEL_TICK=0.3
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ON pid=[0-9]* port=49152 minutes=1" "F9: on with a one minute limit"
TP=$(cat "$RD/telnet-wifi.pid" 2>/dev/null); wait_file "$RD/telnet-wifi.last" 60
kill -0 "$TP" 2>/dev/null && bad "F9: inetd still running after the limit" || ok "F9: the timer ended our inetd by itself"
[ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/inetd-wifi.conf" ] && grep -q "auto-off after 1 minutes: ok, inetd pid $TP stopped" "$RD/telnet-wifi.last" && ok "F9: files removed, the automatic stop is recorded" || bad "F9 files after the timer: $(ls "$RD" | tr '\n' ' ') $(cat "$RD/telnet-wifi.last" 2>/dev/null)"
run verify; expect_out "last automatic stop: auto-off after 1 minutes" "F9: verify names the automatic stop"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_RUNNING" "F9: off after the automatic stop: nothing to do"
tel_reap
# the timer of an instance that was switched off must not touch a NEWER instance (2 minutes of 0.3 s ticks = 1.8 s)
# (the newer instance has a long limit of its own, so that a slow machine cannot make ITS timer fire during the wait)
tel_fakes; export WLCP_TEL_MINUTES=2 WLCP_TEL_TICK=0.3
run telnet-wifi-on; rc_is 0; TP1=$(cat "$RD/telnet-wifi.pid"); run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE" "F9: off right after on"
export WLCP_TEL_MINUTES=60
run telnet-wifi-on; rc_is 0; TP2=$(cat "$RD/telnet-wifi.pid"); sleep 1.5
[ "$TP1" != "$TP2" ] && kill -0 "$TP2" 2>/dev/null && [ -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.last" ] && ok "F9: the old timer ended quietly, the newer instance is still on" || bad "F9 old timer touched the new instance"
run telnet-wifi-off; rc_is 0; tel_reap
export WLCP_TEL_MINUTES=60 WLCP_TEL_TICK=2
# sessions: children (and their children) of OUR inetd end with it; a process of another parent and the stock inetd's sessions stay
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; sleep 60 & SES2=$!; sleep 60 & FSES=$!; disown $SES1 $SES2 $FSES 2>/dev/null
echo "$TP 1 1 inetd" > "$FK/fam.$TP"; echo "$SES1 $TP 1 telnetd" > "$FK/fam.$SES1"; echo "$SES2 $SES1 1 login" > "$FK/fam.$SES2"; echo "$FSES 100 1 telnetd" > "$FK/fam.$FSES"; echo "100 1 1 inetd" > "$FK/fam.100"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped; 2 session process(es) of this instance ended" "F9: off ends our inetd and its two session processes"
sleep 0.3
kill -0 $SES1 2>/dev/null && bad "F9: session telnetd survived" || ok "F9: the session child (telnetd) is gone"
kill -0 $SES2 2>/dev/null && bad "F9: session grandchild survived" || ok "F9: the session grandchild (login) is gone"
kill -0 $FSES 2>/dev/null && ok "F9: a process whose parent is the stock inetd is left running" || bad "F9: a foreign session was killed"
kill $FSES $SES1 $SES2 2>/dev/null; rm -f "$FK"/fam.*
# the same through the timer
# (the fake session can only be created after the start, because its parent is the new inetd's pid: a 9 s limit, 3 ticks of 3 s, leaves room
# for that on a loaded machine; then the test waits for the timer's record instead of a fixed time)
tel_fakes; export WLCP_TEL_MINUTES=1 WLCP_TEL_TICK=3
run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; disown $SES1 2>/dev/null; echo "$SES1 $TP 1 telnetd" > "$FK/fam.$SES1"; wait_file "$RD/telnet-wifi.last" 90
kill -0 $SES1 2>/dev/null && { bad "F9: the timer left an open session running"; kill $SES1; } || ok "F9: the timer also ends the sessions of our instance"
grep -q "1 session process(es) of this instance ended" "$RD/telnet-wifi.last" && ok "F9: recorded" || bad "F9 timer record: $(cat "$RD/telnet-wifi.last" 2>/dev/null)"
rm -f "$FK"/fam.*; tel_reap; export WLCP_TEL_MINUTES=60 WLCP_TEL_TICK=2
# pidin family without a parent column: sessions cannot be identified, they are NOT touched
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; disown $SES1 2>/dev/null; echo "$SES1 $TP telnetd" > "$FK/fam.$SES1"; touch "$FK/nofam"
run telnet-wifi-off; rc_is 0; expect_out "sessions could not be identified (pidin family shows no parent column): not touched" "F9: no parent column: said so on the result line"
kill -0 $SES1 2>/dev/null && ok "F9: the session was left alone" || bad "F9: a process was killed without being identified"
kill $SES1 2>/dev/null; rm -f "$FK"/fam.* "$FK/nofam"
# kill: not found on the node (127) -> through ksh -c; fails altogether -> TELNET_WIFI_OFF_FAILED and the files stay
killrun() {   # MODE ARGS...: wlcp.sh with a kill function that fails like a missing executable (127) or like a failing one (1) for every signal except 0
    local rcv=$1; shift
    awk -v rcv="$rcv" '{ print } /^unset LD_PRELOAD$/ && !d { print "kill() { case \"$1\" in -0) command kill \"$@\" ;; *) return " rcv " ;; esac; }"; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp-kill.sh"
    WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/wlcp-kill.sh" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"
}
if command -v ksh >/dev/null 2>&1; then
    tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
    killrun 127 telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped" "F9: kill not found on the node: the stop goes through ksh -c kill"
    kill -0 "$TP" 2>/dev/null && bad "F9: inetd survived the ksh -c kill" || ok "F9: inetd ended through the fallback"
else echo "  skip F9 kill fallback (no ksh on this host)"; fi
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
killrun 1 telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_FAILED (pid $TP does not end; files kept)" "F9: kill fails altogether: TELNET_WIFI_OFF_FAILED"
[ -e "$RD/telnet-wifi.on" ] && [ -e "$RD/telnet-wifi.pid" ] && kill -0 "$TP" 2>/dev/null && ok "F9: the files stay and the process is still there (the button can be pressed again)" || bad "F9: state after a failed kill"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE" "F9: a later off with a working kill ends it"
tel_reap
# port busy by something else
tel_fakes; touch "$FK/busytcp"; base=$(snap_unit)
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_PORT_BUSY" "port busy: refused"
[ ! -e "$FK/inetd.calls" ] && [ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/inetd-wifi.conf" ] && [ "$base" = "$(snap_unit)" ] && ok "port busy: nothing started or written" || bad "port busy left traces"
# no stock telnet line
tel_fakes; echo "ftp stream tcp nowait root /usr/sbin/ftpd ftpd" > "$W/unit/etc/inetd.conf"; echo "# telnet stream tcp nowait root /usr/sbin/telnetd in.telnetd" >> "$W/unit/etc/inetd.conf"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_NO_STOCK_TELNET_LINE" "no stock telnet line: refused"
[ ! -e "$FK/inetd.calls" ] && [ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.on" ] && ok "no telnet line: nothing started" || bad "traces"
rm -f "$W/unit/etc/inetd.conf"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_STOCK_TELNET_LINE" "no inetd.conf at all: refused"
# the telnet line is found through the config file the running stock inetd was started with
tel_fakes; rm -f "$W/unit/etc/inetd.conf"; mkdir -p "$W/unit/mnt/app/x"
echo "telnet stream tcp nowait root /usr/sbin/telnetd telnetd -x" > "$W/unit/mnt/app/x/own.conf"; echo "100 usr/sbin/inetd /mnt/app/x/own.conf" > "$FK/pidin.extra"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ON" "stock inetd's own config file used"
[ "$(cat "$RD/inetd-wifi.conf")" = "49152 stream tcp nowait root /usr/sbin/telnetd telnetd -x" ] && ok "same binary and arguments as the stock line" || bad "conf: $(cat "$RD/inetd-wifi.conf")"
run telnet-wifi-off; tel_reap
# telnetd binary missing
tel_fakes; rm "$W/unit/usr/sbin/telnetd"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_TELNETD" "telnetd binary missing: refused"
[ ! -e "$FK/inetd.calls" ] && ok "telnetd missing: nothing started" || bad "started"
# inetd started but the port does not listen
tel_fakes; touch "$FK/nolisten"; run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_LISTENING" "not listening: reported"
sleep 0.2; ls "$FK"/proc.* >/dev/null 2>&1 && bad "the inetd that did not listen was left running" || ok "not listening: what was started is stopped again"
[ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/inetd-wifi.conf" ] && ok "not listening: files removed" || bad "files left"
# off: a foreign pid in the file is never killed
tel_fakes; mkdir -p "$RD"; sleep 30 & LP=$!; disown $LP
echo "$TELLINE" > "$RD/inetd-wifi.conf"; echo "$LP" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"
echo "$LP usr/bin/sleep 30" >> "$FK/pidin.extra"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (no process was stopped" "foreign pid: nothing stopped"
kill -0 $LP 2>/dev/null && ok "foreign process (other name) left running" || bad "foreign process killed"
[ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/inetd-wifi.conf" ] && ok "foreign pid: our files removed anyway" || bad "files left"
echo "$LP" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"; echo "$LP usr/sbin/inetd /etc/inetd.conf" > "$FK/pidin.extra"
run telnet-wifi-off; kill -0 $LP 2>/dev/null && ok "an inetd with another config (the stock one) is left running" || bad "stock inetd killed"
echo "not-a-number" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"; run telnet-wifi-off; rc_is 0; expect_out "no usable pid" "garbage pid file: nothing killed"
kill $LP 2>/dev/null
# logs-clear without the marker: leftovers of ours go
tel_fakes; mkdir -p "$RD"; echo "$TELLINE" > "$RD/inetd-wifi.conf"; echo 123 > "$RD/telnet-wifi.pid"
run logs-clear; rc_is 0; [ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.pid" ] && ok "logs-clear without marker: leftover config and pid file removed" || bad "leftovers stay"
# no pidin / netstat / inetd: refused, nothing written
tel_fakes; rm "$W/unit/usr/bin/netstat"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_NETSTAT" "no netstat: refused"
tel_fakes; rm "$W/unit/usr/sbin/inetd"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_INETD" "no inetd: refused"
tel_fakes; dfset ram 500; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_RAM_SPACE" "ramdisk short of space: refused"
tel_reap
part_end

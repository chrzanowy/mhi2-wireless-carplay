# SPDX-License-Identifier: GPL-3.0-or-later
# A fake unit tree in $W/unit with the card in $W/sd, and what runs and reads the card's wlcp.sh on it.
BTP=/mnt/app/eso/bin/apps/btstack
export WLCP_TEST_GEMLOG="$W/gem.log"
export WLCP_TEST_DF="$W/fakebin/df" WLCP_FAKE_DF_DIR="$W/df"
# the unit-side sha1 of the tests: openssl starts fastest (its -r output is "sha1 *file": the first word is used, as from sha1sum)
if command -v openssl >/dev/null 2>&1 && [ "$(echo x | openssl dgst -sha1 -r 2>/dev/null | awk '{print $1}')" = 6fcf9dfbd479ed82697fee719b9f8c610a11ff2a ]; then export WLCP_TEST_SHA1="openssl dgst -sha1 -r"
elif command -v shasum >/dev/null 2>&1; then export WLCP_TEST_SHA1="shasum -a 1"; else export WLCP_TEST_SHA1="sha1sum"; fi
read S1 S256 SZ < "$BUILD/pin"
snap_unit() { snapshot "$W/unit" | grep -v '/ramdisk/'; }
U="$W/unit/mnt/app"; P="$W/unit/mnt/persist/wlcp"; RD="$W/unit/ramdisk/wlcp"; BTS="$W/unit$BTP"; BTD="$U/wlcp/bt"
LG="$W/unit/mnt/ota/wlcp/logs"   # every WL log since 2026-11-28 (/mnt/ota/wlcp/logs); /ramdisk/wlcp holds only state, pid files and the marker log-space-ok
MMAN() { sed -n "/^MANIFEST='/,/^'/p" "$W/sd/wlcp/wlcp.sh"; }
# the per-car identity of the tests: the test unit's Bluetooth address and what it becomes (wlcp_card.identity_from_bt -> $BUILD/idref)
TADDR=02:00:00:00:00:01; TDEV=02:5A:5A:5A:5A:5B; TSER=WL020000000001
IDKEYS_W="name|model|manufacturer|serial|firmware|hardware|bt_addr|start_device_id"; IDKEYS_A="name|model|manufacturer|device_id|bt_id"; IDKEYS_B="name|device_id|host_name"
id_put() { mkdir -p "$P"; rm -rf "$P/identity"; cp -R "$BUILD/idref" "$P/identity"; chmod 700 "$P/identity"; chmod 600 "$P/identity"/*.conf; }
id_lines() { grep -E "^[[:space:]]*($2)[[:space:]]*=" "$1"; }   # FILE KEYS: its identity lines as they are
# no value of the test identity (or of the old placeholder configs) in output, logs or saved files; identity/ and run/ hold them on purpose
id_leak() { grep -rlE "$TADDR|$TDEV|$TSER|02:00:00:00:00:55|02:00:00:00:00:42|PLACEHOLDERSERIAL0001|Placeholder (Maker|Car|Unit)" --exclude-dir=identity --exclude-dir=run --exclude-dir=idsave "$@" 2>/dev/null; }

mkfakes() {
    mkdir -p "$W/fakebin" "$W/df"
    cat > "$W/fakebin/df" <<'FEOF'
#!/bin/sh
for a in "$@"; do p=$a; done
case "$p" in */ramdisk*) f=ram ;; */mnt/persist*) f=persist ;; */mnt/ota*) f=ota ;; */mnt/app*) f=app ;; *) f=other ;; esac
v=`cat "$WLCP_FAKE_DF_DIR/$f" 2>/dev/null`
[ -n "$v" ] || v=100000
if [ "$v" = garbage ]; then echo "df: cannot read"; exit 1; fi
# the unit's df -k prints no header (car 2026-11-16); a header only when the test asks for one
[ -e "$WLCP_FAKE_DF_DIR/header" ] && echo "Filesystem  1024-blocks      Used Available Capacity Mounted on"
if [ -e "$WLCP_FAKE_DF_DIR/wrap" ]; then echo "/net/mmx/dev/a-very-long-device-name0t177"; echo "               200000      1000 $v     1% /$f"
else echo "/dev/hd0t177   200000      1000 $v     1% /$f"; fi
FEOF
    chmod 755 "$W/fakebin/df"
}
dfset() { echo "$2" > "$W/df/$1"; }
mkfakes

fresh_unit() {
    rm -rf "$W/unit" "$W/sd" "$W/df"; mkdir -p "$W/df"
    mkdir -p "$W/unit/ramdisk" "$W/unit/mnt/app/eso/bin/apps" "$W/unit/mnt/persist/etc" "$W/unit/mnt/app/armle/usr/bin" "$W/unit/mnt/app/armle/sbin"
    cp "$FAKEBT" "$BTS"; chmod 755 "$BTS"
    echo "factory persist content" > "$W/unit/mnt/persist/etc/ffs3.2ver"
    cp -R "$WD" "$W/sd"; mkdir -p "$W/sd"; mv "$W/sd" "$W/sd.tmp"; mkdir "$W/sd"; mv "$W/sd.tmp" "$W/sd/wlcp"
    rm -f "$W/gem.log" "$W/gem.log.1"
    # a unit without printf, tr, cut: stand-ins that fail like the unit
    awk '{print} /^unset LD_PRELOAD$/ && !d {
        print "printf() { echo \"printf: cannot execute\" >&2; return 1; }"
        print "tr() { echo \"tr: cannot execute\" >&2; return 1; }"
        print "cut() { echo \"cut: cannot execute\" >&2; return 1; }"
        print "rmdir() { echo \"rmdir: cannot execute\" >&2; return 1; }"; d=1}' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"
    grep -q '^printf() {' "$W/sd/wlcp/wlcp.sh" || { echo "stand-ins not applied"; exit 99; }
    new_start
}
new_start() { rm -rf "$W/unit/ramdisk"; mkdir -p "$W/unit/ramdisk"; }
run() { WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/wlcp.sh" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"; grep "cannot execute" "$W/out" | sed "s|^|$*: |" >> "$W/noexec"; }
# at the end of a part that ran wlcp.sh: nothing called a command the unit does not have
check_noexec() {
    [ -e "$W/noexec" ] || return 0
[ -s "$W/noexec" ] && { bad "wlcp.sh called a command the unit does not have ($(wc -l < "$W/noexec" | tr -d ' ') runs)"; sort -u "$W/noexec" | head -5 | sed 's/^/       | /'; } \
    || ok "no run of wlcp.sh called printf, tr, cut or rmdir"
}
END_CHECKS="$END_CHECKS check_noexec"
VER=$(sed -n 's/^WLCP_VERSION="\(.*\)"$/\1/p' "$WD/wlcp.sh")
mval() { MMAN | sed -n "s/^$1 \([0-9a-f]*\) .*/\1/p"; }
export WLCP_WT_TICK=0.02 WLCP_WT_LIM_PROBE=150 BTG=0.3
WDREC="$W/wdrec"; export WLCP_FAKE_WD_REC="$WDREC" WLCP_FAKE_WD_DIR="$RD" WLCP_FAKE_WD_LOGDIR="$LG"
pidof_d() { cat "$RD/$1.pid" 2>/dev/null; }
reap() {   # every process a test left: the guard of the pid file, the fake daemons, the fake guard
    local p
    p=$(cat "$RD/wlcp-guard.pid" 2>/dev/null); [ -n "$p" ] && kill "$p" 2>/dev/null
    for p in $(cat "$WDREC/pids" 2>/dev/null) $(cat "$W/fg.pids" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
    rm -f "$W/fg.pids"; sleep 0.1
}
wl_unit() {   # a fresh unit, the card in the slot, a uaputl in /mnt/app/armle/sbin, an empty record folder
    reap; fresh_unit; rm -rf "$WDREC"; mkdir -p "$WDREC"
    printf '#!/bin/sh\nexit 0\n' > "$W/unit/mnt/app/armle/sbin/uaputl"; chmod 755 "$W/unit/mnt/app/armle/sbin/uaputl"
}
inject() {   # SHELLTEXT OUT: the card's wlcp.sh with SHELLTEXT right after "unset LD_PRELOAD" -> $W/sd/wlcp/OUT
    T="$1" awk '{ print } /^unset LD_PRELOAD$/ && !d { print ENVIRON["T"]; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/$2"
}
runx() {   # SCRIPT ARGS...: a variant of wlcp.sh made by inject
    local s=$1; shift
    WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/$s" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"
}
cutrun() {   # PATTERN ARGS...: wlcp.sh in which a mv whose arguments match the glob PATTERN is the last thing that happens (exit 99)
    local pat=$1; shift
    inject "mv() { command mv \"\$@\" || return \$?; case \"\$*\" in $pat) exit 99 ;; esac; return 0; }" wlcp-cut.sh
    runx wlcp-cut.sh "$@"
}
flip() { python3 -I -c 'import sys; b = bytearray(open(sys.argv[1], "rb").read()); b[int(sys.argv[2])] ^= 1; open(sys.argv[1], "wb").write(b)' "$1" "${2:-100}"; }
# a staged install from before visit 4, made by hand: an old wrapper, level markers, trial and confirm markers, BT_BOOT, the old
# libraries, the 2b test knob; switches, pairing and a saved log that must stay
old_install() {
    mkdir -p "$BTD/real" "$P/pairing" "$RD" "$U/wlcp/logs"
    cp "$FAKEBT" "$BTD/real/btstack"; chmod 755 "$BTD/real/btstack"
    printf '#!/bin/sh\n# wlcp wrapper of an earlier card\nexec /mnt/app/wlcp/bt/real/btstack "$@"\n' > "$BTS"; chmod 755 "$BTS"
    echo "bt-bridge-11111111-22222222-33333333 bridge" > "$BTD/BT_BOOT"
    for f in libwlcp_bthook.so libwlcp_bthook_probe.so libwlcp_bthook_reg.so wlcpd wlcpd.conf airplayd wlcp-guard.sh; do echo "old $f" > "$BTD/$f"; done
    for l in plain log probe arm register bridge; do echo "bt-$l-x" > "$P/stage-ok.$l"; done
    touch "$P/bt-ok.bt-bridge-11111111-22222222-33333333" "$P/bt-trial.bt-bridge-11111111-22222222-33333333" "$P/BT_ACCEPT_NO_DAEMON" "$P/ENABLED" "$RD/bt-trial.bt-bridge-x"
    echo set > "$P/RECEIVER_DISABLED"; echo set > "$P/METADATA_TRIAL"
    echo keep-pi > "$P/pairing/pi"; echo keep-ltsk > "$P/pairing/ltsk"
    echo "saved log" > "$U/wlcp/logs/bt-1.txt"
}
is_installed() {   # every installed file of this card in place, nothing left over
    local k h s p e=0
    [ "$(h "$BTS")" = "$(mval BT_WRAPPER)" ] && [ -x "$BTS" ] && cmp -s "$BTD/real/btstack" "$FAKEBT" && [ -x "$BTD/real/btstack" ] || e=1
    while read k h s p; do
        case $k in BT_WRAPPER|WLCPD_CONF|"") continue ;; esac
        cmp -s "$W/sd/wlcp/payload/$p" "$BTD/${p#bt/}" || { e=1; echo "     differs: $p"; }
    done <<EOF
$(MMAN | sed '1d;$d')
EOF
    { cat "$W/sd/wlcp/payload/bt/wlcpd.conf"; echo "uaputl_path = /mnt/app/armle/sbin/uaputl"; } | cmp -s - "$BTD/wlcpd.conf" || e=1
    [ -x "$BTD/wlcpd" ] && [ -x "$BTD/airplayd" ] && [ -x "$BTD/wlcp-bonjour" ] && [ -x "$BTD/wlcp-guard.sh" ] || e=1
    [ ! -e "$U/wlcp/.bt-new" ] && [ ! -e "$U/wlcp/.bt-old" ] && [ ! -e "$BTS.wlcp-new" ] && [ ! -e "$BTS.wlcp-restore" ] || e=1
    [ -e "$P/ENABLED" ] || e=1
    return $e
}
no_old() { [ -z "$(ls "$P" "$RD" 2>/dev/null | grep '^stage-ok\.\|^bt-ok\.\|^bt-trial\.\|^BT_ACCEPT_NO_DAEMON$')" ] && [ ! -e "$BTD/BT_BOOT" ] && [ ! -e "$BTD/libwlcp_bthook_reg.so" ]; }

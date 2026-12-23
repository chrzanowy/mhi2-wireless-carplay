# SPDX-License-Identifier: GPL-3.0-or-later
# title: unit-side scripts and C sources: log names, syntax, forbidden commands, namespaces, protected files
# runs: once
# quick: yes
# every log a component writes (since 2026-11-28 in /mnt/ota/wlcp/logs; older ones in /ramdisk/wlcp) is named *.log (rotated:
# *.log.1, *.log.old): logs-clear and the logs card take every one of them by that pattern (log-space-ok is the guard's marker, no log)
n=$(grep -rhoE '/ramdisk/wlcp/[A-Za-z0-9_.-]*log[A-Za-z0-9_.-]*|/mnt/ota/wlcp/logs/[A-Za-z0-9_.-]+' "$R/unit" "$R/card/wlcp.sh.in" "$R/airplayd/src" "$R/airplayd/airplayd.conf.example" \
    "$R/common" "$R/wlcpd" "$R/bthook" "$R/bonjour" "$R/cluster/src" "$R/cluster/cluster.conf.example" "$R/hmi/src" "$R/audio" --include='*.c' --include='*.h' \
    --include='*.sh' --include='*.in' --include='*.java' --include='*.example' 2>/dev/null | sort -u)
e=$(echo "$n" | grep -Ev '\.log$|\.log\.1$|\.log\.old$|^/ramdisk/wlcp/hmi$|^/ramdisk/wlcp/log-space-ok$')
echo "$n" | grep -q '^/mnt/ota/wlcp/logs/' || e="$e (no /mnt/ota/wlcp/logs path found)"
[ -n "$n" ] && [ -z "$e" ] && ok "every log path of the sources ($(echo "$n" | wc -l | tr -d ' ') names) is *.log, *.log.1 or *.log.old" || bad "log names outside the pattern: $e"
UNIT_SCRIPTS=("$WD/wlcp.sh" "$R/unit/btstack.wrapper.sh" "$R/card/service/wlcp-service.sh" "$WD"/menu/*.sh "$R/unit/wlcp-guard.sh"
              "$WD/payload/bt/wlcp-fw.sh" "$BUILD/wlcp-mac/wlcp.sh" "$BUILD/wlcp-mac/menu/wl-mac-test.sh")
# syntax in every available shell
for sh in bash ksh mksh; do
    command -v $sh >/dev/null 2>&1 || continue
    e=0; for f in "${UNIT_SCRIPTS[@]}"; do $sh -n "$f" >/dev/null 2>&1 || { e=1; echo "     syntax: $sh $f"; }; done
    [ $e = 0 ] && ok "$sh -n: wlcp.sh, wrapper, guard, firewall, service script, menu scripts (${#UNIT_SCRIPTS[@]} files)" || bad "$sh -n"
done
e=0; for f in "${UNIT_SCRIPTS[@]}"; do bash --posix -n "$f" >/dev/null 2>&1 || { e=1; echo "     syntax: bash --posix $f"; }; done
[ $e = 0 ] && ok "bash --posix -n: all ${#UNIT_SCRIPTS[@]} unit-side files" || bad "bash --posix -n"
# no printf, tr, cut, rmdir as commands (the unit has none of them)
n=0
for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" "$R/unit/wlcp-fw-defs.inc.sh" "$R/unit/wlcp-fw-watch.inc.sh"; do
    grep -v '^[[:space:]]*#' "$f" | grep -Eq '(^|[ ;|&(`{])(printf|tr|cut|rmdir)([ ;|&)`]|$)' && { n=$((n+1)); echo "     uses printf/tr/cut/rmdir: $f"; }
done
[ $n = 0 ] && ok "no unit-side script calls printf, tr, cut or rmdir" || bad "forbidden command in $n unit-side script(s)"
# ":" is a special builtin: a redirection of it that fails ends a POSIX shell, whatever "||" follows. Only in a subshell: ( : > FILE )
e=$(grep -nE '(^|[^(]) *: *>' "$R"/unit/*.sh "$R/card/wlcp.sh.in" "$R/card/service/wlcp-service.sh" | grep -vE '^[^:]*:[0-9]*:[[:space:]]*#|\( *: *>')
[ -z "$e" ] && ok "every ': > FILE' of the unit-side scripts is in a subshell (a failed one would end the script)" || { bad "': > FILE' outside a subshell"; echo "$e" | sed 's/^/     /'; }
grep -q '\${[A-Za-z_]*:-[^}]*'"'" "$WD/wlcp.sh" "$R/unit/btstack.wrapper.sh" "$R/unit/wlcp-guard.sh" "$WD/payload/bt/wlcp-fw.sh" && bad "an apostrophe inside \${x:-..}" || ok "no apostrophe inside \${x:-..} (the unit's ksh trips on it)"
# namespaces: the only AID path that appears is the one read of /mnt/persist/pmcp/DISABLED
CSRC=("$R"/common/*.c "$R"/common/*.h "$R"/bthook/*.c "$R"/bthook/*.h "$R"/wlcpd/*.c "$R"/wlcpd/*.h)
n=0
for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" "${CSRC[@]}"; do
    if grep -En '/mnt/persist/pmcp|/mnt/app/carplaymaps|/ramdisk/pmcp|/ramdisk/carplay|pmcp|carplaymaps' "$f" | grep -v 'persist/pmcp/DISABLED' | grep -vq '^[0-9]*:[[:space:]]*#\|^[0-9]*:[[:space:]]*\*\|^[0-9]*:[[:space:]]*/\*'; then
        n=$((n+1)); echo "     AID name in $f:"; grep -En 'pmcp|carplaymaps|/ramdisk/carplay' "$f" | grep -v 'persist/pmcp/DISABLED' | head -3
    fi
    grep -v '^[[:space:]]*#' "$f" | grep -o '/mnt/persist/pmcp[^ "]*' | grep -vx '/mnt/persist/pmcp/DISABLED' && n=$((n+1))
    grep -v '^[[:space:]]*#' "$f" | grep '/mnt/persist/pmcp/DISABLED' | grep -Evq '(test|\[) +-e +[^ ]*/mnt/persist/pmcp/DISABLED|AID_OFF=' && { n=$((n+1)); echo "     DISABLED not a read-only test in $f"; }
done
[ $n = 0 ] && ok "namespace: no AID path in unit-side scripts or C sources except one read of /mnt/persist/pmcp/DISABLED" || bad "AID namespace ($n problems)"
PYC "$R/test/check_backticks.py" "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" > "$W/bt.out" 2>&1 && ok "no unit-side script nests a double quote inside backticks inside double quotes" || { bad "nested quotes in backticks"; cat "$W/bt.out"; }
printf 'x="`echo "a"`"\n' > "$W/bt-selftest.sh"; PYC "$R/test/check_backticks.py" "$W/bt-selftest.sh" >/dev/null 2>&1 && bad "check_backticks.py missed the bad form" || ok "check_backticks.py finds the bad form"
# AID-pinned factory files are never a write target
n=0
for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in"; do
    for name in ipod-drvr-iap2.so iap2.cfg lsd.sh dio_manager '/gal'; do
        if grep -v '^[[:space:]]*#' "$f" | grep -E "(>>?|cp|mv|rm|chmod|touch|ln|mkdir|dd of=|sed -i|slay|kill)[^;|&]*$name" | grep -Ev '^\s*(wl|say|glog) ' | grep -q .; then
            n=$((n+1)); echo "     $name as a write target in $f"; fi
    done
done
[ $n = 0 ] && ok "no unit-side script writes ipod-drvr-iap2.so, iap2.cfg, lsd.sh, dio_manager or gal" || bad "protected file as write target"
# slay/pkill/killall: never; kill never names an AID process
n=0
for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in"; do
    grep -Ev '^[[:space:]]*#' "$f" | grep -E '\b(slay|pkill|killall)\b' && n=$((n+1))
    grep -Ev '^[[:space:]]*#' "$f" | grep -E '(slay|pkill|killall|kill)\b.*(carplay|dio_manager|altscreen|rgi-observer|[^a-z]gal[^a-z]|pmcp)' && n=$((n+1))
done
[ $n = 0 ] && ok "no slay, pkill or killall; kill never names an AID process" || bad "slay/kill pattern ($n)"
part_end

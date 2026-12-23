# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp.sh as sub-installer of the joint installer: one result line per action, exit status
# runs: every shell
# quick: yes
use fake_unit
wl_unit
# the sub-installer contract of the joint installer: the tree under pmcp/payload/wlcp/, one result line per action, exit 0
rm -rf "$W/jc"; mkdir -p "$W/jc/pmcp/payload"; cp -R "$W/sd/wlcp" "$W/jc/pmcp/payload/wlcp"
jrun() { WLCP_TEST_ROOT="$W/unit" $SH "$W/jc/pmcp/payload/wlcp/wlcp.sh" "$@" > "$W/out" 2>&1 < /dev/null; echo $? > "$W/rc"; }
nres() { grep -Ec '^WLCP_FAIL=|_OK$|_OK ' "$W/out"; }
wl_unit; e=0
for a in wl-uninstall wl-status logs-clear wl-install wl-status logs-clear wl-install wl-uninstall wl-uninstall; do
    jrun $a; [ "$(cat "$W/rc")" = 0 ] && [ "$(nres)" = 1 ] || { e=1; echo "     $a: rc $(cat "$W/rc"), $(nres) result lines: $(grep -E '^WLCP_FAIL=|_OK$|_OK ' "$W/out" | tr '\n' '|')"; }
done
[ $e = 0 ] && cmp -s "$BTS" "$FAKEBT" && ok "joint installer: wlcp.sh from pmcp/payload/wlcp/ (no card root), every action exit 0 with exactly one result line (uninstall on a unit without WL, install, update, status, logs-clear)" || bad "sub-installer contract"
jrun wl-install; grep -q '^WL_INSTALL_OK ' "$W/out" && is_installed && ok "  ... WL_INSTALL_OK, everything installed from that path" || bad "install from pmcp/payload/wlcp"
jrun bogus; [ "$(cat "$W/rc")" = 1 ] && [ "$(nres)" = 1 ] && grep -q '^WLCP_FAIL=UNKNOWN_ACTION_bogus$' "$W/out" && ok "  ... a failure: exit 1, one WLCP_FAIL= line" || bad "failure contract: $(cat "$W/out")"
part_end

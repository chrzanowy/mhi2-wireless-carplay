# SPDX-License-Identifier: GPL-3.0-or-later
# title: the ducking mode: duck soft|factory|off and airplayd's tuning overlay
# runs: every shell
# quick: yes
use fake_unit bplist_tool
# ---- the ducking mode (user decision 2026-12-21): duck soft|factory|off edits only the line duck_mode of airplayd's tuning overlay
TF="$P/airplayd-tune.conf"
# airplayd's own parser of the overlay (bplist_tool tune: ap_conf_load_tune as at airplayd's start), over the card's airplayd.conf
build_bplist_tool
if "$BPT" tune /dev/null /dev/null 2>&1 | grep -q "usage"; then BPT_TUNE=no; bad "bplist_tool without the tune mode (build it: make -C airplayd \$PWD/airplayd/build/bplist_tool SODIUM=.. CODECS=..): the overlay is not checked by airplayd's parser"
else BPT_TUNE=yes; fi
wl_unit   # the card with its airplayd.conf
{ cat "$W/sd/wlcp/payload/bt/airplayd.conf"; echo "name = Tune Test"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"
  echo "device_id = 02:11:22:33:44:55"; echo "bt_id = 00:11:22:33:44:55"; } > "$W/tune-base.conf"
tune_is() {   # MODE WORD: airplayd's parser takes the overlay ($TF) with ducking MODE (WORD: applied, absent)
    [ $BPT_TUNE = yes ] || return 0
    _o=$("$BPT" tune "$W/tune-base.conf" "$TF" 2>&1); [ "$_o" = "$2 ducking=$1" ] || { echo "     parser: $_o"; return 1; }
}
no_new() { [ ! -e "$TF.new" ]; }
wl_unit; run wl-install; rc_is 0; rm -f "$TF"
run duck factory; rc_is 0; expect_out "RESULT=DUCK_factory effective=factory (v2.2.2 behaviour: the car's factory ducking, CarPlay music pauses under prompts; applies at the next start of airplayd: after WL Reset Wireless CarPlay or the next unit restart)" "duck factory from no file: factory, said when it applies"
[ "$(cat "$TF")" = "duck_mode = factory" ] && [ "$(wc -l < "$TF" | tr -d ' ')" = 1 ] && no_new && tune_is factory applied \
    && ok "  ... the overlay holds exactly 'duck_mode = factory', no .new left; airplayd's parser applies it: factory" || bad "duck factory: $(cat "$TF" 2>&1)"
expect_out "ducking: factory (tune overlay)" "  ... the mode in force shown"
cp "$TF" "$W/tf.1"; run duck factory; rc_is 0; expect_out "already gives duck_mode factory: nothing changed" "duck factory again: idempotent"
cmp -s "$TF" "$W/tf.1" && ok "  ... the file unchanged" || bad "duck factory twice changed the file"
run duck off; rc_is 0; expect_out "RESULT=DUCK_off effective=off (no ducking" "duck off: off"
[ "$(cat "$TF")" = "duck_mode = off" ] && tune_is off applied && ok "  ... 'duck_mode = off', airplayd's parser applies it" || bad "duck off: $(cat "$TF")"
run duck soft; rc_is 0; expect_out "RESULT=DUCK_soft effective=soft (CarPlay music is lowered" "duck soft: soft (the default)"
[ ! -e "$TF" ] && no_new && expect_out "airplayd-tune.conf deleted (it held only the duck_mode line)" "  ... the overlay that held only duck_mode is deleted" || bad "duck soft left $(ls "$P" | grep tune)"
run duck soft; rc_is 0; expect_out "nothing changed" "duck soft without an overlay: nothing changed"; [ ! -e "$TF" ] && ok "  ... no file made" || bad "duck soft made a file"
expect_out "ducking: soft (default)" "  ... shown as the default"
# an overlay with other keys (a CRLF comment, quotes, two duck_mode lines, no line end at the end): only duck_mode lines change
printf '# my tuning\r\nprio_audio = 20\n  duck_mode = "off"  \naudio_latency_ms=120\nduck_mode = soft\nmain_fps = 30' > "$TF"
cp "$TF" "$W/tf.0"; run duck factory; rc_is 0; expect_out "RESULT=DUCK_factory effective=factory" "duck factory over an overlay with other keys"
printf '# my tuning\r\nprio_audio = 20\nduck_mode = factory\naudio_latency_ms=120\nmain_fps = 30\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && no_new && tune_is factory applied && expect_out "duck_mode = factory written in /mnt/persist/wlcp/airplayd-tune.conf (other lines kept as they were: 4)" \
    "  ... the first duck_mode line replaced in place, the second dropped, every other line byte for byte (CRLF too), parser: factory" || bad "duck factory over keys: $(od -c "$TF" | head -5)"
run duck soft; rc_is 0; printf '# my tuning\r\nprio_audio = 20\naudio_latency_ms=120\nmain_fps = 30\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && no_new && tune_is soft applied && expect_out "duck_mode line removed in /mnt/persist/wlcp/airplayd-tune.conf (other lines kept as they were: 4)" \
    "duck soft over other keys: only the duck_mode line removed, the file stays, parser: soft with the other keys applied" || bad "duck soft over keys: $(cat "$TF")"
run duck off; rc_is 0; printf '# my tuning\r\nprio_audio = 20\naudio_latency_ms=120\nmain_fps = 30\nduck_mode = off\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && tune_is off applied && ok "duck off over other keys: the line appended at the end, parser: off" || bad "duck off over keys: $(cat "$TF")"
run wl-status; rc_is 0; expect_out "ducking: off (tune overlay) - no ducking" "WL status: ducking off (tune overlay)"
mkdir -p "$LG"; echo "[5] INFO ducking: off (logged only)" > "$LG/airplayd.log"; run wl-status; expect_out "airplayd at its last start: \[5\] INFO ducking: off (logged only)" "  ... and airplayd's own line of its last start"; rm -f "$LG/airplayd.log"
# refusals: nothing written
cp "$TF" "$W/tf.1"
run duck loud; rc_is 1; expect_out "WLCP_FAIL=DUCK_MODE_UNKNOWN_loud (soft, factory or off)" "duck with an unknown mode: refused (fail closed)"
run duck; rc_is 1; expect_out "WLCP_FAIL=DUCK_MODE_UNKNOWN_none" "  ... no mode: refused"
run duck off now; rc_is 1; expect_out "WLCP_FAIL=DUCK_ARGUMENT_UNKNOWN_now" "  ... an extra argument: refused"
cmp -s "$TF" "$W/tf.1" && no_new && ok "  ... the overlay unchanged" || bad "a refused duck changed the overlay"
printf 'prio_audio 20\nduck_mode = off\n' > "$TF"; cp "$TF" "$W/tf.1"; run duck factory; rc_is 1
expect_out "WLCP_FAIL=TUNE_FILE_DAMAGED_LINE_1" "an overlay airplayd ignores (a line without =): refused untouched"; cmp -s "$TF" "$W/tf.1" && no_new && ok "  ... unchanged" || bad "damaged overlay changed"
run wl-status; expect_out "ducking: soft (default: the tuning overlay is damaged, airplayd ignores all of it)" "  ... WL status: soft, the overlay damaged"
[ $BPT_TUNE = no ] || { "$BPT" tune "$W/tune-base.conf" "$TF" | grep -q "^ignored ducking=soft" && ok "  ... airplayd's parser agrees: ignored, soft" || bad "parser on a damaged overlay"; }
awk 'BEGIN { for (i = 0; i < 200; i++) print "# filler line of the tuning overlay test, long enough" }' > "$TF"; run duck off; rc_is 1
expect_out "WLCP_FAIL=TUNE_FILE_TOO_BIG_" "an overlay over 4096 bytes: refused"
rm -f "$TF"; mkdir "$TF"; run duck off; rc_is 1; expect_out "WLCP_FAIL=TUNE_FILE_NOT_A_FILE" "an overlay that is a directory: refused"; rm -rf "$TF"
printf 'duck_mode = loud\n' > "$TF"; run wl-status; expect_out "ducking: soft (default: a bad duck_mode value" "WL status: a bad duck_mode value means soft (the overlay ignored)"
run duck off; rc_is 0; [ "$(cat "$TF")" = "duck_mode = off" ] && ok "  ... duck off repairs it" || bad "duck off over a bad value"
dfset persist 100; rm -f "$TF"; run duck factory; rc_is 1; expect_out "LOW_SPACE_PERSIST" "duck on a full persist: refused"; [ ! -e "$TF" ] && ok "  ... nothing written" || bad "full persist wrote"; dfset persist 100000
echo "duck_relay = no" >> "$BTD/airplayd.conf"; run duck factory; rc_is 0
expect_out "RESULT=DUCK_factory effective=off" "duck_relay = no in airplayd.conf wins: effective off, said so"; expect_out "ducking: off (duck_relay = no in airplayd.conf wins)" "  ... named"
part_end

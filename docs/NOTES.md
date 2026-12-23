# Notes: where the code came from, and the unit paths

## Origin

This repository was split out of the branch `wireless` of the head unit project "mhi2-aid-carplay" (tip a4b7c9e) so that the
wireless stack is a separate project that cannot collide with that project's installer or tests. Code and tests were copied,
renamed (`pmcp` -> `wlcp`, `wcpd` -> `wlcpd`) and adapted; nothing else of that project is needed to build, test or use this one.

Commits of that branch the code came from:

| commit | what |
|---|---|
| 563be8e | wireless: bthook stage 3a, log-only LD_PRELOAD library for btstack (RFCOMM slot table), build script and host test |
| 99dcafb | experimental installer: Bluetooth stack wrapper (bt-on plain/log/register, confirm, retry, status, log save, remove), wl_diagnostics screen |
| e929d76 | wireless: bthook stage 3b, register mode (RFCOMM channel 4, iAP2 + CarPlay SDP records, localhost bridge), kill switches, guard marker, host tests |
| 7717fad | wcpd: transport-independent iAP2 link, message, authentication and identification pieces with host tests |
| a4b7c9e | bthook: logCV interposer as ARM tail-jump thunk (no argument copying), build-time disassembly check |
| 0b80841 | Wi-Fi test: measure laptop to unit with iperf servers on the pf-open ports, strip CPU prefix, one pidin fds in wl-diag |
| 7d17225 | wifi-test-mac: give up UDP after three misses and wait for the next TCP window |
| 6da577c | wl-diag: firewall rules and RFCOMM server slot table of the Bluetooth stack (read-only) |
| b9c02d5 | wl-diag: read-only CarPlay cable diagnostics button |
| a4f5e93 | wifi-test: hotspot throughput measurement buttons |

What was taken from where: `wireless/bthook/`, `wireless/wcpd/`, `wireless/unit/btstack.wrapper.sh`, `scripts/wifi-test-mac.sh`;
from `installer/template/pmcp.sh.in` only the wireless actions (wifi-test and channel variants, wl-diag, bt-on/confirm/retry/
status/log-save/remove) and their helpers (watchdog `wt_*`, hash and size checks, remount); from `installer/test/run_tests.sh`
sections 53, 54 and 56 the test logic; from `installer/build_sd.py` and `installer/build_card_install.py` and the rescue and log
cards the GEM screen format and the M.I.B. autorun handling.

Changes made on the way (all deliberate): the AID-specific parts of wl-diag (pairing helper directory, pairing process,
`7012` port) were removed, the bridge port `57342` is watched instead; the iap2.log excerpt is capped at 120 matching lines
(was 600) and the logs at 100 KB (was 200 KB) because of the unit's small filesystems; BT logs go to `/mnt/app/wlcp/logs`;
the wrapper acts only with `ENABLED`; two libraries (log and register) with the right one preloaded per level; BT actions no
longer need any other project's install state; no log folder and nothing else is written to the SD card.

## Unit paths used by this project

| path | use |
|---|---|
| `/mnt/app/eso/bin/apps/btstack` | the stock btstack (sha256 77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708, 1846500 bytes, MU1161) replaced by the wrapper, put back verified |
| `/mnt/app/wlcp/bt/real/btstack` | kept copy of the stock btstack (same file name: it is the process name) |
| `/mnt/app/wlcp/bt/libwlcp_bthook.so`, `libwlcp_bthook_reg.so`, `BT_BOOT` | library of the active level, "set-id level" line |
| `/mnt/app/wlcp/bt/wlcpd`, `wlcpd.conf` | level 2c on a card with the daemon: the daemon and its config (card config + one `uaputl_path` line) |
| `/mnt/app/wlcp/logs/bt-N.txt` | saved BT logs, at most 5 |
| `/mnt/app/wlcp/.bt-new` | staging, only while bt-on runs |
| `/mnt/persist/wlcp/` | `ENABLED`, `BT_DISABLED`, `bt-trial.<set>`, `bt-ok.<set>`, `wifi-test.log(.1)`, `wifi-test.count`, `gem.log(.1)` |
| `/ramdisk/wlcp/` | `wlcpd.log`, `wlcpd.pid`, `wlcpd.started`, `bt-wrapper.log`, `bthook.log`, `bt-pending`, `bt-off`, `bt-registering`, `bt-trial.<set>`, `bt-last`, `bt-count`, `bt-probe-ok`, `telnet-wifi.*`, `tel-timer.*`, `wt-run.log`, `wt.tmp`, `wt-running`, `bt-op.pid` |
| `/ramdisk/wlcp/dnsmasq-auth`, `.pidin`, `.orig`, `.restarting` | wlcp-guard: marker of the dnsmasq change of this unit start (state, dnsmasq pid, redo count), its process list, the include as it was, the old pid during a restart (RAM, gone at the next unit start) |
| `/tmp/dnsmasq.sdis.conf` | factory include of `/etc/dnsmasq.conf` (touched by startup.sh, written by the connection manager's SDIS feature): wlcp-guard appends the one line `dhcp-authoritative` in place (inode, owner, mode kept) and restarts the factory dnsmasq, only in its first 120 rounds of the first guard of a unit start (RAM, factory state at the next unit start; OFF by default since 2026-12-20 (every install creates the kill switch `/mnt/persist/wlcp/DNSMASQ_AUTH_OFF`; two dnsmasq processes seen in the car, one-process path untested), card `switch dnsmasq-auth`, acts from the next unit start) |
| `/mnt/persist/wlcp/ext-disabled.path` | the path of another installer's switch file (WL off while that exists), read only |
| `/dev/shmem/iap2.log` (MMX) | factory iAP2 driver log, read for the wl-diag excerpt |
| `/proc/<btstack pid>/as` | RFCOMM slot table read by wl-diag (dd/xxd from the M.I.B. tree on the card; read only) |
| `127.0.0.1:57342` | bridge between the library and the daemon `wlcpd` |
| `/net/mmx/fs/sda0/wlcp/` | this project's folder on the SD card |

## Rules kept in code and tests

* Joint experimental card: the companion project copies `wlcp/` and `WLCP_CARD_MANIFEST.txt` of the WL card byte for byte and builds a
  "WL" sub-screen from `wlcp/menu/wl-screen.json` (`{"v":1,"screen":"WL","version","notes","buttons":[{"id","script","rel","label"}]}`,
  generated by `card/wlcp_card.py` from the same source as the menu file, buttons in the menu file's order and wording). The only
  shared file is `esd/Launcher-sda0.esd` (the companion project owns the screen header and the line ends there). The WL screen
  exists on experimental cards only, never on release cards.
* `wlcp/package.json` (WL package descriptor, interface v1 with the CP installer; `card/wlcp_card.py` `wl_package_json`): version and
  build equal what `wlcp.sh` prints in `WL_INSTALL_OK`, prefixes `WL_INSTALL_OK `/`WLCP_FAIL=`/`WLCP_UNINSTALL_OK`, listed in the manifest.
  `shell` + `command`/`uninstall_command` and each `wl-screen.json` button's `rel` are relative to the card root; the CP installer
  adds the medium (`sda0`, `sdb0`, `usb0_0`); the absolute `script` stays for v1 consumers.
* Ducking mode without telnet (2026-12-21): GEM buttons "WL ducking: soft / factory / off" (`wlcp.sh duck MODE`) edit only the `duck_mode` line of `/mnt/persist/wlcp/airplayd-tune.conf` (atomic, checked with airplayd's overlay rules); applies at airplayd's next start (WL Reset or unit restart); FLAGS lists `duck_mode` from that file.
* `/mnt/app/wlcp/bt/FLAGS` (flag list, contract `FLAGS 1` with the CP and AA projects, `card/wlcp_card.py` `flags_file`): every WL switch file, known file, safe conf key and feature token; README "Flag list".

* No file pinned as factory by the other project (`ipod-drvr-iap2.so`, `iap2.cfg`, `lsd.sh`, the `dio_manager` launcher target,
  `gal`) is a write target. The later CarPlay work starts its own `dio_manager` instance instead of wrapping the launcher's.
* No `slay`/`kill` pattern that could match another project's processes; the only kills are the watchdog's own tool and a leftover
  `iperf` that this script started (named in its own marker file).
* The unit has no `printf`, `tr` or `cut`; awk is gawk 3.1.5 without interval expressions; no backtick with double quotes inside
  double quotes in unit-side scripts (enforced by `test/check_backticks.py`; the older lines were rewritten through variables).

## BT path review (2026-11-13) and what was done

Independent review of the Bluetooth path; every finding was fixed or answered in commits named with the finding ids (F1..F14). Levels:
0 plain, 1 log, 1.5 probe, 2a arm, 2b register, 2c bridge, each needing the previous one confirmed with log evidence. Not verifiable on a
host: the QNX ksh (host tests use ksh93 and mksh), `dlsym(RTLD_NEXT)` and `dladdr` on the unit (the probe tests them in the car), the
real RFCOMM stack behaviour (the fake stack writes what the binary says it writes), whether the launcher starts btstack once per boot,
whether a background timer of a GEM script survives the end of the script, filesystem behaviour of /mnt/app after a power cut.

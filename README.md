# mhi2-wireless-carplay

Native wireless CarPlay inside the VW MHI2 head unit (MU1161, the Passat B8 P4512 class unit; QNX 6.5 ARMv7). No dongle: the
phone talks to our own AirPlay/CarPlay receiver running on the unit, a Bluetooth bridge library in the factory `btstack` handles
the iAP2 phase, the unit's own Wi-Fi is the hotspot, and an HMI package integrates it into the radio's menus.

Also known as: VW MIB2 High / MIB2.5 High, Discover Pro, wireless CarPlay without an adapter.

**Where to get it:** the ready-to-use SD card installer is in the releases of the companion project,
[chrzanowy/mhi2-aid-carplay](https://github.com/chrzanowy/mhi2-aid-carplay/releases) (since v2.1.0). Current stable:
[v2.2.3](https://github.com/chrzanowy/mhi2-aid-carplay/releases/tag/v2.2.3) (WL `wl-202612231936`). One card installs the
CarPlay map in the instrument cluster, Android Auto in the cluster and this wireless CarPlay together: button
"1. Install all". This repository is the source of the wireless part, for building and reviewing.

**Supported firmware: MU1161.** Experimental, not yet confirmed in a car: MU1367, MU1418 and MU1427 (`firmware/README.md`). Other firmware on
the same MHI2 hardware is not supported. The Bluetooth bridge library
is matched to the exact `btstack` of the firmware it was built for (it stays passive on any other file), and the HMI package checks a
fingerprint of that firmware's HMI classes (it switches itself off on a difference). A port to another firmware needs new matches for both and a
tester with that unit; the receiver (airplayd) and the hotspot side are expected to need fewer changes.

## Status

Released as part of the companion project's installer since v2.1.0 (2026-12-13) and in daily use in more than one car: the
author's Passat B8 since late November 2026 and other users' MU1161 units, who report in the companion project's issues. Last
full car test by the author: 2026-12-23.

Confirmed in the car:

* automatic wireless connect after Bluetooth, no cable and no tap on the phone;
* the main screen at 1264x640 with touch (touch-to-picture latency about 35-95 ms, median about 63 ms);
* the CarPlay map in the instrument cluster (AID), through the companion project's bridge;
* music and navigation prompts, Siri, and phone calls through CarPlay (an optional switch drops the phone's HFP link during a
  wireless session);
* route guidance data for the cluster;
* the cable wins: plugging in a cable hands over to wired CarPlay, and wireless comes back after unplugging;
* an in-radio settings page (status, paired phones, switches) through the companion project's settings extension API;
* "delete all" Bluetooth pairings on the radio also removes the CarPlay pairings;
* the CarPlay OEM icon (a car with Wi-Fi arcs) returns to the radio's App-Connect screen;
* since v2.2.1 (car test 2026-12-17): CarPlay follows the car's day/night (lights) also during a session; the phone's
  Bluetooth audio (A2DP) is dropped during a wireless session so all audio stays on CarPlay; the radio's Wi-Fi client is
  switched off while wireless CarPlay runs (it moved the hotspot channel); with two paired phones the iPhone still connects
  automatically;
* since v2.2.2 (car test 2026-12-20): day/night also switches the Google map in the instrument cluster (AID) with the
  lights, which wired CarPlay on this unit does not do (there it stays in night mode); navigation prompts while the car's
  own radio plays: the radio is muted for the prompt and gets its sound back after it; with CarPlay music the music is
  paused briefly for a prompt, the same as with wired CarPlay (the factory audio connection for prompts).

New since v2.2.2 (car tests 2026-12-23):

* soft ducking: CarPlay music is lowered under a navigation prompt to the level the phone asks for (25 % when it asks none) and comes
  back after it. Confirmed with Waze and Apple Maps; Google Maps pauses the music itself, by cable too. airplayd lowers the music it
  decodes, nothing goes to the car's audio management. When the car's own source plays (radio, USB, car Bluetooth), the prompt goes to the
  car as before, so the radio is muted for it. `duck_mode = factory` in airplayd's config brings back the v2.2.2 behaviour
  (`airplayd/IPC.md`, "Ducking");
* the first wireless session after a short stop of the unit works (4 of 4 starts): the factory hotspot's dnsmasq is made authoritative at
  every start of the unit (switch `dnsmasq-auth`, on by default now);
* every wireless session starts with the music paused; the play button starts it.

In the code, not confirmed in a car on their own: any RFCOMM channel the Bluetooth stack gives is used (after a reset of the Bluetooth chip
wireless CarPlay stayed off until a restart); a phone that stops answering commands is noticed after 15 s and the session ends, never
during a phone call. Off by default until tested more: after a lost session the car calls the phone once over Bluetooth, so that CarPlay
comes back by itself (switch file `BT_PAGE_ON`, `bthook/README.md`, "Page after a lost session").

Also in v2.2.2: CarPlayStartSession is sent again over Bluetooth when a wireless session ends before the phone starts
streaming, and the MFi certificate is read ahead while no phone is connected.

Known limits:

* the release card supports MU1161 only. Experimental profiles for MU1367, MU1418 and MU1427 are in the source (`firmware/README.md`); they build,
  but have not been confirmed in a car yet, testers are welcome;
* a second iPhone may take over the wireless session;
* after a lost session (not one that the phone or the user ended) CarPlay may stay away until the car is tapped in the iPhone's Bluetooth
  settings, see `BT_PAGE_ON` above;
* it needs the companion project (below): the HMI package is loaded through its boot list, and the cluster map and the
  settings page use its bridge and its extension API.

## Requirements and the companion project

This project works together with [chrzanowy/mhi2-aid-carplay](https://github.com/chrzanowy/mhi2-aid-carplay): the AID cluster
map, the MOST bridge, the `pmcp-ui` settings extension API and the HMI boot list. Since v2.1.0 the companion project's
installer card installs both (it pins a bundle built from this repository). The GEM menu used by the cards needs
M.I.B. - More Incredible Bash on the unit. For development the wireless part can also be built and installed from its own
SD card; see "Build the cards" below. The companion project is required: its HMI boot list
loads this project's HMI package, which the radio needs to show wireless CarPlay at all.

## Licensing, disclaimer, privacy

* The source code is GPL-3.0-or-later (see "License" and "Credits"). The HMI package patches one factory class at build time,
  so built JARs and cards are never committed to this repository. Built artifacts are published only as installer artifacts of
  the companion project. Everyone can build from source against their own unit's files.
* This project is not affiliated with Volkswagen, Apple or any other vendor. CarPlay, iPhone and Siri are trademarks of
  Apple Inc. Modifying a head unit is at your own risk. The design is fail-closed (see "Safety model"), but there is no warranty.
* Privacy: logs stay on the unit; nothing is sent anywhere.

## Design rule

**Rule: this project never modifies or replaces a file that another project pins as factory: `ipod-drvr-iap2.so`,
`iap2.cfg`, `lsd.sh`, the `dio_manager` launcher target, `gal`.** The only factory file it ever replaces is `btstack`, and only
by a verified copy of the exact MU1161 file (path `/mnt/app/eso/bin/apps/btstack`, sha256
`77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708`, size 1846500). Any other content is refused (fail closed).
Later CarPlay work will start its own separate `dio_manager` instance instead of wrapping the launcher's one. A test greps the
unit-side scripts for those paths as write targets.

## Layout

```
common/      wl_clock.h, the clock and deadline type of the C parts (header only); wl_file.c, small files replaced as a whole
             (temporary file + rename, every step checked); host tests
bthook/      LD_PRELOAD library for btstack (the bridge build is the one on the card; log, probe and register builds of the
             earlier development levels), build.sh, check_thunk.py, gen_ids.py, host tests
wlcpd/       the daemon wlcpd (iAP2 link, messages, authentication, identification, phase state machine, MFi signer, bridge
             server, config, log), wlcpd.conf.example, build.sh, host tests
unit/        btstack.wrapper.sh, the script that replaces btstack on the unit (one wrapper: kill switches, crash guard, the start of
             wlcp-guard, the bridge library); wlcp-guard.sh, the supervisor of wlcpd, airplayd and wlcp-bonjour; wlcp-fw-defs.inc.sh
             (the hotspot firewall rules and ports) and wlcp-fw-watch.inc.sh (the watcher body), from which the card builder makes
             bt/wlcp-fw.sh; the car probes nvsstest/ and textprobe/ with build-probes.sh (no card carries them now)
hmi/         the HMI package "wl" (Java, patched SI HsmTarget + helpers), build.sh, host tests, DESIGN.md
card/        wlcp.sh.in (dispatcher template), gen_wlcp.py, build_card.py, build_service_card.py, verify_card.py, write_card.py,
             service/wlcp-service.sh (rescue and logs modes of the service card)
firmware/    one profile per head unit firmware: hashes, Bluetooth addresses, HMI pins, screen, the cross-built Bluetooth libraries
             (README.md there: how to add one)
prebuilt/    the cross-built wlcpd, airplayd and wlcp-bonjour (the ones a card carries), the car probes + SHA256SUMS
scripts/     wifi-test-mac.sh (laptop side of the Wi-Fi test of earlier cards)
test/        test_wlcp.sh (runner of parts/, one file per area: unit-side scripts and card tools against a fake unit tree; --quick: the
             subset every card build runs), lib/ (what the parts share), test_write_card.py, fixtures/
test.sh      runs everything (also: make test)
docs/        NOTES.md (origin of the code, unit paths)
```

## wlcpd (the Bluetooth-phase daemon)

`wlcpd/` is the daemon that terminates the phone's iAP2 link coming through the localhost bridge of the bthook library. The WL
card carries it (see "The WL card" below).

```
wlcpd [-c /mnt/app/wlcp/bt/wlcpd.conf] [-o OVERLAY] [-n]  # -n: check the configuration and exit; foreground, SIGTERM stops it
make -C wlcpd test                           # host build and tests (also part of ./test.sh)
bash wlcpd/build.sh OUT                      # QNX 6.5 ARMv7 cross build (docker image qnx65-armv7-toolchain:8.5), two identical
                                             # builds; OUT must not exist; prints sha256, size and NEEDED
```

The prebuilt daemon: `prebuilt/wlcpd`, sha256 `ca323bba18a24ef306374280d22296292cffcfb442b272a1f30cb3743d4d30aa`, 172746 bytes,
NEEDED `libsocket.so.3` and `libc.so.3` (output of `bash wlcpd/build.sh OUT`). A new build is copied to `prebuilt/`,
added to `SHA256SUMS` and to `PINNED_WLCPD` in `card/wlcp_card.py` on purpose: a card is built only from the pinned file.

* **Bridge:** listens on `127.0.0.1:57342` (`bridge_addr`, `bridge_port`), one connection = one phone link; a new connection
  replaces a stale one; partial writes are queued; every disconnect frees the link and the next connection starts clean.
  `bridge_addr` must lie in 127.0.0.0/8 (anything else is a configuration error: the bridge is a signing oracle and, with
  `wifi_source = uaputl`, hands out the hotspot credentials). At start wlcpd closes every descriptor from 3 to 255 it inherited.
* **Overlay** (`-o FILE`): a second config read after `-c` (last value wins), only `send_start_session`, `start_ip` and
  `start_port` (any other key, or a missing file, is an error); a `start_ip` there replaces the main file's list or `auto`.
  Validation runs on the merged result. The card's Mac test mode uses it (below).
* **Metadata trial** (`-m`): `send_subscriptions = yes` whatever the config says. After AuthenticationSucceeded wlcpd asks for
  now playing (0x5000), route guidance (0x5200), power (0xAE00), communications (0x4157) and call state (0x4154); the identification
  then also declares those ids and the answers 0x5001, 0x5201, 0x5202, 0xAE01, 0x4158, 0x4155. The answers are logged as structure
  only: `metadata 0x5001 NowPlayingUpdate #n, N bytes, params (id:len, values never logged) 0:28{ 1:16 4:4 } ...` (groups one level
  deep), the first 5 of each kind, then every 200th; never a value (titles, streets, contacts, numbers) and never a byte dump. If the
  phone rejects that identification, it is sent once more without the subscription ids (not counted as a retry) and no subscription
  follows, so the Bluetooth to Wi-Fi handover is not put at risk. Manual use only: the card has no metadata switch any more (2026-12-16)
  and the guard never adds `-m`.
* **Gate of 0x4301** (`receiver_gate`, default `/ramdisk/wlcp/receiver-ready`): wlcpd only checks that the path exists (every 200 ms
  while a CarPlayStartSession is wanted); content, size and mode are ignored, and it waits again if the file goes before the send.
  On a card with the receiver wlcp-guard manages it (below); the card refuses a config that moves it.
* **bt-phone identity file** (`bt_phone_path`, default `/ramdisk/wlcp/bt-phone`, empty = off; the contract with airplayd): ONE line
  `v=1 bt=<AA:BB:CC:DD:EE:FF> id=<id> ts_ms=<CLOCK_MONOTONIC ms>`. `bt` = the phone's Bluetooth address from
  DeviceTransportIdentifierNotification 0x4E0E parameter 0 (upper case, colons), `id` = parameter 1 (USB identifier) limited to
  `[0-9A-Za-z._:-]` and 64 characters; both `-` while unknown. Written at iAP2 authentication success (`bt=- id=-` before 0x4E0E),
  rewritten when 0x4E0E arrives and refreshed every 5 s while that Bluetooth link is up; atomic (`<path>.tmp`, then rename), mode
  0600; removed at wlcpd's start and clean exit, left as it is when the link closes (the reader judges the age of `ts_ms`). In logs
  the address is masked (`AA:BB:..:..:..:FF`) and both values are scrubbed. The card refuses a config that moves it. Two optional
  tail keys (review B-R2): ` wifi_ts_ms=<ms>`, the time of the first Wi-Fi reply 0x5703 on the link (fixed for the link; airplayd's
  pairing window of 120 s runs from it, at most three pairings per handover), and ` mac=<aa:bb:cc:dd:ee:ff>`, the hotspot MAC of the one station
  that joined after that reply (join watch on `uaputl sta_list`; only when exactly one new station appeared; never logged).
* **Phases** (`wlcp_phase.c`, stage-4 report section 4): `LINK_SYNC` (phone SYN first, or ours after `link_wait_ms`, or at once with
  `link_start=accessory`) -> `IDENT_WAIT` (1D00 -> 1D01, 1D03 re-sends up to `ident_retries`, rejected parameter ids are logged) ->
  `AUTH_WAIT` (AA00/AA01, AA02/AA03 through the signer, AA05) -> `WIFI_WAIT` (5702 -> 5703 from the config) -> `AVAIL_WAIT`
  (0x4300 logged; 0x4301 only with `send_start_session=yes` AND the gate file `receiver_gate`; default off) -> `START_SENT` ->
  `HANDOVER`. Link dead, a phase timeout, AA04, a signer failure and too many rejections close the bridge connection with the reason
  in the log. Every unhandled message id is logged with its length and first 32 bytes.
* **MFi signer** (`mfi_signer.c`, QNX devctl layer only in `mfi_i2c_qnx.c`): `/dev/i2c8`, address 0x11, registers as in the research
  notes; cooperative bus lock around each whole sequence, retries, time budget; host-tested against a register-level fake device.
  The daemon refuses to run on a host without a signer. `mfi_budget_ms` (default 4000, 500..30000) is a hard bound for one signing
  or certificate read including retries: no transaction, lock wait or pause goes past it (at most the budget plus one I2C operation).
* **MFi bus lock: what is known and what the car must show (review A S5).** Known: `mfi_i2c_qnx.c` takes `DCMD_LOCK` (0x508) on the
  I2C device around each whole sequence, the same devctl the factory `mm-ipod` uses; the factory `mm-ipod` does not lock in its
  init; another head-unit implementation adds a named semaphore `/mfi_acp`; on our side wlcpd and airplayd's `/auth-setup`
  can both use the chip. NOT known: whether a second `DCMD_LOCK` waits or fails at once, whether the lock is released when the fd is
  closed (a killed holder), and whether the chip state survives an interleaved sequence from mm-ipod. To check in the car (read only,
  no chip register written): two processes locking `/dev/i2c8` at once (does the second wait, how long, which errno), a holder killed
  with SIGKILL (is the lock released), and one wlcpd signing while CarPlay runs on the cable (does mm-ipod's next authentication
  still pass). Until then: no `/auth-setup` of airplayd while an iPhone is on the cable.
* **Config:** `wlcpd.conf.example` (placeholders only; the real file lives on the unit, never in the repository). String values
  (names, serial, Bluetooth address, SSID, passphrase) are never logged, and are scrubbed from every log line as a second guard.
  `wifi_source = uaputl` reads the unit's real hotspot settings at every 0x5702 request by running `uaputl sys_cfg_ssid`,
  `sys_cfg_wpa_passphrase`, `sys_cfg_channel` and `sys_cfg_protocol` (fork + execv, no shell; `uaputl_timeout_ms`, default 2000,
  is ONE limit for all the calls of a request; 4 KB output cap per call; a child that does not end after SIGKILL is waited for at most
  500 ms, then left with a log line and collected later; the value is what follows the first ` = ` on the line with the configured label). It never runs `uaputl sys_config` without
  an argument and never reads `/tmp/uaputl.cfg` (both contain the password). SSID and passphrase are scrubbed from the log from the
  moment they are read, only lengths and set/missing are logged, the buffers are wiped after use, and a failed read sends nothing
  (no fallback to static values; the phone may ask again).
* **Hotspot checks (wifi_source = uaputl).** The line that reports the Wi-Fi reply also says whether `uap0` has an IPv4 address
  (yes/no only, `getifaddrs`; never the address). After the reply wlcpd reads `uaputl sta_list` (same runner; only the line
  `Number of STA = N` is parsed, nothing else of that output is kept or logged) every `wifi_chan_poll_ms` for at most
  `wifi_join_watch_ms` (default 30000, 0 = off): a count above the one at the reply is logged once as "phone joined the hotspot
  (N stations)", none gives one warning to check that "WLAN hotspot" is switched on in the car's menu (uap0 can look up and keep its
  address while the hotspot is off). Nothing else is done; the watch ends with the Bluetooth link.
* **CarPlayStartSession sent again (Bluetooth link kept).** In `HANDOVER`, 0x4301 goes out once more, through the same gates
  as the first one, when (a) no new hotspot station appeared `start_join_retry_ms` (default 20000) after it (join watch on; not
  while airplayd's session file shows a session `offered` or `up`: a phone that joined before the Wi-Fi reply is no new station,
  and its live session must not get 0x4301 again; a session that reached `up` (RECORD) counts the link as joined, so its end
  brings no re-send from this rule either), or
  (b) an AirPlay session of airplayd ended without RECORD: wlcpd reads airplayd's session file `airplay_session_path` (default
  `/ramdisk/wlcp/hmi/session`, airplayd/IPC.md "Session file") every 500 ms while the link waits in `HANDOVER`; a session seen as
  `offered` that is gone without having been `up` sends 0x4301 again `start_resend_on_session_end_ms` (default 1500, 0 = off)
  after the end, unless a new session shows first (car 2026-12-17, 3 of 4 boots: the iPhone joined the hotspot before the
  Bluetooth handshake, its first AirPlay session stayed silent after `/info` and ended ~10 s later without RECORD, and only rule
  (a) brought it back, 20 s after 0x4301). Both count together, at most `start_join_retries` (default 3) per link; a re-send
  restarts the clock of rule (a). Log: `AirPlay session <id> ended without RECORD while the Bluetooth link waits in HANDOVER:
  CarPlayStartSession is sent again in <ms> ms ...`, then `CarPlayStartSession sent again (<n> of <max>): the AirPlay session had
  ended without RECORD` (or `... not sent again, the <max> re-sends of this link (start_join_retries) are used up`).
* **Channel gate and uptime (review A S4).** Besides the stability of the hotspot channel (`wifi_chan_settle_ms`, counted from the
  first read in the session), the Wi-Fi reply 0x5703 and CarPlayStartSession are held until the unit has run
  `wifi_chan_min_uptime_ms` (default 25000, 0 = off; CLOCK_MONOTONIC counts from boot), because the hotspot channel follows the
  uplink and can move about 15 s after the start; still bounded by `wifi_chan_max_wait_ms`, one log line says why it waits.
  The uptime rule is skipped while `wifi_chan_uptime_skip_file` exists (default empty = never; meant for `/ramdisk/wlcp/client-paused`,
  the guard's marker that it switched the radio's Wi-Fi client off; off by default since that marker does not prove the client is
  off at boot, where it may still be joining: check a boot log first) and the settle rule is on: without an uplink nothing is left that
  moves the channel, so the settle rule alone decides (car 2026-12-17: the reply waited for uptime 25 s although the channel had
  long been stable). Log: `wifi reply at system uptime <ms> ms, before wifi_chan_min_uptime_ms <ms>: the radio's Wi-Fi client is
  off (<file>) and the hotspot channel was stable for <ms> ms`. A move after the reply still re-sends 0x4301 (`start_resend_on_chan`).
* **Log scrubbing.** 24 entries, deduplicated; the current SSID, passphrase and the phone's address and id have their own slots
  (replaced when they change), the other 20 are recycled oldest first with one warning line (never a value).
* **Settings app, daemon side** (`wlcp_app.c`, `hmi/APP-DESIGN.md` sections 2 and 3, phase A). At most once a second from the main
  loop, small files only, nothing that waits:
  * reads `/mnt/persist/wlcp/settings` (`v=1` as the first physical line, `seq`, `wireless`, `auto_connect`, `phones`,
    `hotspot_start`; LF only, no control character, at most 1 KB; the guard's shell parser applies the same rules, both tested
    against `test/fixtures/settings`) only when the guard's RAM file `/ramdisk/wlcp/app-state` (its live pid, `wireless`,
    `receiver` = RECEIVER_DISABLED, `settings=absent|ok|bad`, `sig`) shows a changed signature, or every 30 s while the file exists;
    without a live guard it looks every 30 s (inode, size, mtime, ctime) and reads again every 60 s. No settings file and no
    `bt-trusted`: no flash I/O at all in the loop. Missing = the defaults = the behaviour without the app; damaged or larger =
    the defaults and `E_SETTINGS` (never rewritten by a reader); a read error keeps the last settings;
  * writes `/ramdisk/wlcp/status` every second (`v=1`, `writer=wlcpd`, `hb` +1 per write, `ver`, `state=off|waiting|connecting|
    connected|cable`, `name` (percent-encoded, of the session), `applied` (the settings `seq`, 0 for the defaults), `err`,
    `err_ts_ms`, `now_ms`, both CLOCK_MONOTONIC ms); removed at a clean exit (the guard then writes its own);
  * keeps `/mnt/persist/wlcp/phones` (map Bluetooth address -> pairing; written with fsync, only on a change, and only once a
    `bt-trusted` list was seen or the file already exists): entries from the Bluetooth link (`bt-phone`, the live link), pairings
    from airplayd's `peer-seen` (taken only for a phone known from Bluetooth, and only while that phone has a link or when the
    same mapping comes twice); nothing is written to the flash while a Bluetooth link is between accept and 0x4301 or the
    session link is being set up (at most 60 s per link);
  * automatic forget (`APP-DESIGN.md` 2.6): a phone missing from 3 confirmed (`complete=1`, `n >= 1`, new `(hmi, seq)`, counted
    once also across restarts) trusted lists of at least 2 HMI starts AND 2 unit boots (wlcpd's own `/ramdisk/wlcp/boot-id`, made
    once per boot), that was in such a list before, with no Bluetooth link, no session and no cable: `forget <pairing>` to
    airplayd's command port (`app_ctl_port`, the answer collected in later rounds, 3 s) when airplayd runs (its pid file + kill 0),
    else or without an answer `forget.pending` (`peer=` plus a `bt=` line per phone; taken out again when such a phone or its
    pairing is seen again); a pairing shared by several phones only when all are due; then the
    entry goes and `bt-last-phone` when it names that phone (either byte order). Never `pi`, `pk.hex`, `ltsk`, never the peers file
    itself;
  * policy (`phones=default`): 0x4301 only for the factory default telephone of `bt-trusted` (held, the phone stays on Bluetooth,
    asked again every 200 ms, `E_POLICY`), and only once that default phone was seen on our own Bluetooth link (an entry of the
    phones map or a link now; addresses compared in either byte order): no verified default = every phone (`E_NO_DEFAULT`); a
    phone whose address is not known (no 0x4E0E) is held 10 s, then let through; `/ramdisk/wlcp/policy` (`allow=<bt>`, our form)
    for airplayd while one phone is allowed, removed otherwise and at wlcpd's exit (the guard removes it too while wlcpd does not
    run);
  * error codes for the status: its own `E_AUTH`, `E_MFI`, `E_PHONE_GONE`, `E_POLICY`, `E_SETTINGS`, `E_NO_DEFAULT`; airplayd's
    `airplayd.err`; the guard's `wlcp-guard.err` (`E_LATCHED`, `E_STUCK`); `E_NO_HOTSPOT` from `receiver-state` `idle`.
  Default off: without `settings` and `bt-trusted` every phone is allowed and no policy, phones or forget file is written (host
  tests: the daemon tests run with the app layer on; `tests/test_app.c` "default off"; `test/app_e2e.py`). Keys `app_persist_dir`,
  `app_ram_dir` (empty = the layer off), `app_ctl_port`.
* **Log and pid:** `/mnt/ota/wlcp/logs/wlcpd.log` (64 KB, then it becomes `wlcpd.log.1`: 128 KB in all; a log above half
  the cap moves to `.1` at start, so the previous run survives a restart; written only with 1024 KB free on `/mnt/ota`, no
  log = no run), `/ramdisk/wlcp/wlcpd.pid` (a second instance is refused, a stale pid file is replaced, removed at clean exit).
  The log budget is in "Unit paths" below.

### The WL card: one install button

Design decision (2026-11-22): no staged levels, no trials, no confirmation, no set ids, no forced remove before an
update. ONE button installs or updates everything in place; what protects the car at run time stays in the installed files.

* **Card.** `card/build_card.py OUT [--no-auto-fw] [--start-target IP:PORT]` (OUT must lie outside this repository). Nothing
  private is on the card: the daemons' configs are the neutral templates `card/templates/wlcpd.conf` and
  `card/templates/airplayd.conf` (wlcp-bonjour's is made from airplayd's); the per-car identity is made on the unit (see
  "Per-car identity" below). The card carries `wlcp/payload/bt/`: `btstack.wrapper.sh`
  (`unit/btstack.wrapper.sh`, one wrapper for everything), `libwlcp_bthook_bridge.so` (`PINNED_BRIDGE_LIB`), `wlcpd` (`PINNED_WLCPD`),
  `wlcpd.conf`, `wlcp-guard.sh`, `airplayd` (`PINNED_AIRPLAYD`), `airplayd.conf`, `wlcp-bonjour` (`PINNED_BONJOUR`),
  `wlcp-bonjour.conf` (picture, sound and mic always on in `airplayd.conf`), by default `wlcp-fw.sh` (the automatic firewall;
  `--no-auto-fw` leaves it out) and, with `--start-target IP:PORT`, `wlcpd-mac.conf` (the Mac test). The templates are checked
  without ever printing a value; a template that sets an identity key (`card/wlcp_card.py` `IDENTITY_KEYS`) or a Wi-Fi secret is
  refused. wlcpd's like wlcpd reads it (the card keeps it at most 16384 bytes with the added line, wlcpd itself reads up to 32768; lines below 298 characters,
  `key = value`; `log_path`, `pid_path`, `bridge_addr`, `bridge_port`, `receiver_gate`, `bt_phone_path` may only repeat their
  defaults); airplayd's and wlcp-bonjour's get the card's lines appended (logs in `/mnt/ota/wlcp/logs`, pid files in `/ramdisk/wlcp`, the pairing identity
  in `/mnt/persist/wlcp/pairing/`, the HMI paths, media off in the base config; for wlcp-bonjour port, `txt.features`, `txt.srcvers`
  from airplayd's) and refuse a card line set to another value, an unknown key, a test feature (`test_hooks`, `auth_signer`,
  `cluster_create_ring`, `allow_ephemeral_ports`)
  and any phone-facing port the hotspot firewall does not open. The in-session iAP2 link may be on in the templates
  (`session_port`, `ident_route_guidance` in wlcpd's, `iap2_session` in airplayd's): when airplayd's `iap2_session` is on, wlcpd's
  `session_port` must equal airplayd's `iap2_session_port` (default 57343) and never the bridge port.
* **Per-car identity.** Never on a card or in this repository. On the unit, `/mnt/persist/wlcp/identity/{wlcpd,airplayd,
  wlcp-bonjour}.conf` (mode 0600) hold only its lines: wlcpd `name model manufacturer serial firmware hardware bt_addr
  start_device_id`, airplayd `name model manufacturer device_id bt_id`, wlcp-bonjour `name device_id` (and `host_name` when set).
  `wlcp-guard` writes `/ramdisk/wlcp/run/<name>.conf` (0600) = the installed template + those lines before every start of a daemon
  and starts it with `-c` on that file. On a fresh unit the guard waits for `/mnt/persist/wlcp/bt-local-addr` (the unit's Bluetooth
  address, written by the bridge library inside btstack) and then makes the identity itself: name `MHI2 CarPlay`, model `MHI2-WCP`,
  manufacturer `mhi2-wireless-carplay`, serial `WL` + the 12 hex digits, firmware `1.0`, hardware `MHI2`, `bt_addr` = `bt_id` = the
  address, `device_id` = `start_device_id` = a locally administered unicast MAC derived from it (first octet AND 0xFC OR 0x02, the
  other five XOR 0x5A; `wlcp_card.identity_from_bt` is the reference). Until then, or with a malformed address file or identity,
  wlcpd, airplayd and wlcp-bonjour do not start (the factory side of btstack runs as always; one log line, never a value). Once per
  guard start the log says whether `bt-local-addr` and the identity's `bt_addr` are the same, reversed or different. WL install
  over an earlier install whose configs still carry the identity copies those lines byte for byte into `identity/` first (only
  when `identity/` does not exist), so the phones stay paired; an existing `identity/` is never changed (one exception: a
  `bt_addr`/`bt_id` other than the unit's own address, e.g. a made-up one of earlier cards, is set to it once, only when
  `bt-local-addr` and the Wi-Fi chip address `mlan0` - 1 agree; the phones then pair CarPlay once more), and the uninstall keeps
  it. **Recovery from a wrong identity:** delete `/mnt/persist/wlcp/identity/` and restart the unit; the guard makes it again from
  `bt-local-addr` (the phones then pair again).
* **WL bundle** for the joint installer of the companion project: `card/build_bundle.py OUT --jar pmcp-wl.jar [--allow-dirty]
  [--skip-tests]` writes `OUT/wl-bundle-YYYYMMDDHHMM.tar` (format 1: `MANIFEST`, the same `wlcp/` tree as the card, `jar/pmcp-wl.jar`,
  `NOTICE/`), deterministic, and prints its sha256 and size for the pin. There `wlcp.sh` runs from `pmcp/payload/wlcp/` as
  `/bin/ksh .../wlcp.sh wl-install|wl-uninstall|wl-status|logs-clear`: non-interactive, exit status 0 when done, exactly one result
  line (`..._OK` or `WLCP_FAIL=REASON`).
* **WL install** (`wlcp.sh wl-install`, button "WL install: ..."), from zero or over ANY earlier WL install (an install of an earlier
  development level, the current one, a half-finished one), in this order; running it again finishes any interrupted
  run:
  1. checks, nothing written: tools and self test of `sha1sum`, every payload file of the card, free space, and a verified factory
     btstack: the live btstack when it is the factory file, else `/mnt/app/wlcp/bt/real/btstack` (neither: refused, nothing changed);
  2. staging `/mnt/app/wlcp/.bt-new` (the factory copy, every bt/ file, `wlcpd.conf` = the card's config + one line
     `uaputl_path = DIR/uaputl` for the first of `/mnt/app/armle/sbin /sbin /usr/sbin /bin /usr/bin` that holds an executable uaputl,
     pinned per folder at build time; the install record `INSTALLED`) and `btstack.wlcp-new` (the wrapper); every staged file verified
     against the card; until here the running install is untouched and a failure removes only the staging;
  3. `ENABLED` deleted (the wrapper does nothing from now on), wlcp-guard stopped (it ends by itself without ENABLED; its stop file),
     then any daemon it left, by its two pid files;
  4. btstack back to the factory file when it is not (staged from the kept copy, verified, renamed), `bt/` -> `.bt-old`, `.bt-new` ->
     `bt/`, `.bt-old` deleted, `btstack.wlcp-new` -> btstack, the switch-over checked;
  5. the markers of the staged installs deleted (`stage-ok.*`, `bt-ok.*`, `bt-trial.*`, `BT_ACCEPT_NO_DAEMON`; `BT_BOOT` and the old
     libraries went with the old `bt/`), `BT_DISABLED` (the rescue card's switch) deleted, the default switches, `ENABLED` last.
  A failure after step 3 leaves WL switched off (no ENABLED: every start is the factory btstack) and says so. Never touched: switches
  (except the defaults and the files of removed switches, below), `/mnt/persist/wlcp/pairing`, `/mnt/app/wlcp/logs`, any file of another project. Then: restart the unit.
* **Default switches (MVP defaults).** A NEW install (no earlier WL install on the unit: btstack is the factory file and there is no
  `/mnt/app/wlcp/bt`) creates `BT_CLIENT_ON` and `BT_RELEASE_ON`. An install over an earlier one keeps every switch as it is,
  except that it creates those two when absent and deletes a `DNSMASQ_AUTH_OFF` that an install of 2026-12-20 to 2026-12-23 created by itself (one written by the switch since then holds `hand` and stays): whoever wants `BT_CLIENT_ON` off switches it off after each
  install. One line per created file. An uninstall followed by an install is a new install (BT_CLIENT_ON on again). `BT_RELEASE_ON`
  has no button since 2026-12-17: always on (whoever deletes it by hand gets it back with the next install).
  **No media switches** (user decision 2026-12-16): picture, sound and microphone are always on (`video_backend = nvss`,
  `audio_sink = nvaudio`, `mic_source = nvaudio` in the installed `airplayd.conf`); the display context switch (`video_dmdt`) and the
  metadata trial are gone. Every install deletes the files of those removed switches (`VIDEO_ON`, `AUDIO_ON`, `MIC_ON`, `DISPLAY_ON`,
  `METADATA_TRIAL` and the old marker `MEDIA_DEFAULTS_2`), one line per deleted file.
* **The install record** `/mnt/app/wlcp/bt/INSTALLED`: `version`, `date` and one `file SHA1 SIZE PATH` line per installed file. Used
  only by "Check card and unit" and "WL status" (which file differs), never to refuse anything.
* **Flag list** `/mnt/app/wlcp/bt/FLAGS` (contract `FLAGS 1`, agreed with the companion project 2026-12-20; generated by
  `flags_file` in `card/wlcp_card.py` from `SWITCHES`, `INVERTED`, `DEFAULT_ON_FRESH` and its own tables, installed, verified and
  recorded like every other `bt/` file, deleted by the uninstall). ASCII, LF, one record per line, fields split by `|`:
  `pkg|wl|VERSION`, `feature|TOKEN` (only features this build has, e.g. `soft-duck`), `dir|/mnt/persist/wlcp`,
  `flag|NAME|FILE|kill or enable|state after a fresh install|short text` for every switch file (the GEM switches and those without
  a button: `ENABLED`, `BT_DISABLED`, `BT_RELEASE_ON`, `HMI_APP_DISABLED`, `BT_TRACE_OFF`, `HFP_DROP_ON`, `SI_SEED_OFF`,
  `RG_SAMPLE_ON`, `WLDRV_TRIAL`), `known|FILE` for every other file WL keeps there (a trailing `*` = a file family such as
  `gem.log*`), and `conf|CONFIG|KEY|DEFAULT` for a fixed list of safe settings of the installed `airplayd.conf` and `wlcpd.conf` (and `duck_mode`
  of airplayd's tuning overlay `/mnt/persist/wlcp/airplayd-tune.conf`, the one file the ducking buttons edit)
  (never an address, key, SSID, passphrase, serial or identity; the host tests check this and each default against the daemons'
  sources). The companion project's read-only "Flags and settings" view reads it; "WL status" shows `flag list: FLAGS 1, N flags`.
* **Uninstall** (button "WL uninstall: ..."): ENABLED deleted first (always safe), the guard and its daemons stopped, the factory
  btstack back (verified; refused when neither the live file nor the kept copy is the factory one, with ENABLED already gone),
  `/mnt/app/wlcp/bt` and the staging deleted, the old markers and `BT_DISABLED` deleted. Switches, pairing and logs stay.
* **The wrapper at run time** (`unit/btstack.wrapper.sh`). Without ENABLED, with `BT_DISABLED`, the AID project's `DISABLED`, or no
  usable `/ramdisk/wlcp`: `exec` of the factory btstack, untouched environment, nothing written. Otherwise, unless the crash guard
  says no: wlcp-guard starts detached (no preload, descriptors 3..9 closed), the wrapper waits at most about 3 s for the guard's wlcpd
  to listen (logged), then btstack starts with `LD_PRELOAD=bt/libwlcp_bthook_bridge.so` (before the launcher's preload) and
  `WLCP_BTHOOK=bridge`. The library checks btstack's identity itself and stays passive on another build. Crash guard: at most 3
  hooked starts per boot (`bt-count`), a hooked start that does not survive 90 s leaves `bt-pending` (removed only after `sleep 90 && kill -0`),
  and the guard's tools (`sleep`, `kill`, `rm`) must be on the launcher's PATH; any of these: `bt-off` and the factory btstack until the
  next boot, and the running guard gets its stop file (a gone guard's daemons are sent SIGTERM by their two pid files).
* **The bridge library** (`firmware/MU1161/prebuilt/libwlcp_bthook_bridge.so`): the register source built with `-DWLCP_BTHOOK_REGISTER
  -DWLCP_BTHOOK_BRIDGE` (review B S7): it resolves the real tracing symbols, then reads mode and kill switches and decides: both found =
  register and bridge; neither found (a process without `libiplcommon`) = passive, no `_exit`; only one, or its own interposer =
  `_exit(70)` (then the crash guard takes over). Its own switches: `BT_CLIENT_ON` (it opens the iAP2 channel to the phone itself) and
  `BT_RELEASE_ON` (it drops the phone's Bluetooth iAP2 channel on disableBluetooth) and `BT_PAGE_ON` (after a lost session it calls
  the phone once), see `bthook/README.md`.

### wlcp-guard (the supervisor)

* **Start.** By the wrapper, on every hooked start of btstack (above). It starts wlcpd, then airplayd, then wlcp-bonjour, each with an
  empty preload, by absolute path, stdin/stdout/stderr on `/dev/null`; then, on a card with the automatic firewall, `wlcp-fw.sh`.
* **Supervision.** Identity = the pid from `$!` (`<name>.started`), never a pidin name. A daemon that ends is started again after
  1, 2, 4 .. 60 s (back to 1 s after a run of 60 s). 5 ends within 10 minutes latch it until the reset or the next boot
  (`LATCHED: <name> ...` in the log). State: `wlcp-guard.state` (pid, starts, latched, missing), shown by "WL status".
* **Stop.** The stop file `/ramdisk/wlcp/wlcp-guard.stop`, SIGTERM, a missing `ENABLED`, `BT_DISABLED` or the AID project's `DISABLED`:
  SIGTERM to the three daemons, SIGKILL after 5 s, the guard ends. WL install and the uninstall delete ENABLED first and wait for it
  (20 s counted in real time, each check of the process included; the screen says so and names the worst case when the unit answers
  slowly), then end any daemon that still runs by its two pid files; a guard that did not end keeps its stop file. The rescue card
  writes the stop file, signals by the two pid files and deletes the files of wlcpd, the receiver and the guard.
* **Never blocked (hang review 2026-11-22).** The guard waits for no process that still lives: a daemon that survives SIGKILL (on QNX:
  blocked in a hung resource manager) gets one log line and `stuck=<pid>` in the state file, and is not started again until that pid is
  gone. A reset request file that cannot be removed is handled once. A failing `sleep` is retried and the guard then waits longer.
* **Kill switches** read by the guard: `RECEIVER_DISABLED` (airplayd and wlcp-bonjour off, wlcpd keeps running), `MDNSD_DISABLED` (no
  mdnsd for the hotspot), `AUTO_FW_DISABLED` and `FW_WATCH_DISABLED` (firewall), `CLIENT_PAUSE_DISABLED` (client Wi-Fi, below),
  `DNSMASQ_AUTH_OFF` (dnsmasq left as the factory started it, from the next unit start; absent = on, the default since 2026-12-23; below).
  The guard gives wlcpd no `-m` and airplayd no overlay.
* **Client Wi-Fi off while WL runs** (2026-12-17). The radio's Wi-Fi client (wpa_supplicant 0.6.4 on `mlan0`) shares the chip with
  the hotspot and its scans go off the hotspot channel (picture gaps, lost audio). While the receiver may run, the guard reads
  `wpa_cli status` every 5 s and sends `wpa_cli disconnect` (what the factory connection manager sends for WLAN client off): the first
  time whatever the state (also a connected client), later whenever the client is not DISCONNECTED again (a profile change, a restarted
  wpa_supplicant), at most once a minute. Nothing is written to any file of the unit; the car's menu still shows the client as it was;
  a restart of the unit is the factory state. `wpa_cli reconnect` when the receiver goes off, on `CLIENT_PAUSE_DISABLED` and when the
  guard stops, only when the client was active before the first disconnect and is still DISCONNECTED. RAM marker
  `/ramdisk/wlcp/client-paused`. Every change is one line in `wlcp-guard.log`, with the state read. wpa_cli runs in the background
  and is ended after 3 s, so a hanging wpa_supplicant never blocks the guard.
  Limits: (1) a client WL never saw active (it read DISCONNECTED or INACTIVE every time: off in the menu, nothing to search, or
  between two searches) stays off until the next restart of the unit, also after WL is switched off; once the car switches it on
  again during WL it is given back when WL stops. (2) wpa_supplicant 0.6.4 cannot tell a client switched off in the car's menu
  during the pause from the pause itself: WL may then switch it on again when it stops (until the next restart or menu change).
  (3) While WL runs the radio uses no Wi-Fi network as a client (online services through another hotspot).
* **dnsmasq authoritative on the hotspot** (2026-12-17; **on by default since 2026-12-23**, switch `dnsmasq-auth`: the unit shows two dnsmasq processes, the server and its child that runs the `dhcp-script` (car 2026-12-23), so until then the guard never applied it ("2 processes run: left untouched"); now the child is told by its parent and not counted. Car 2026-12-23, MU1161: 3 of 3 starts connected at the first attempt, 33 to 35 s after the start, before that the first attempt failed and it took 45 to 46 s). After a unit start the iPhone joins
  the remembered hotspot by itself and asks for its old address (DHCP INIT-REBOOT); the factory dnsmasq has lost its leases
  (`/ramdisk/dnsmasq.leases`) and is not authoritative, so it stays silent, and ~9 s later the phone drops its address and with it
  the AirPlay session being set up (`work/reviews/first-session-10s-20261217.md`). Once per unit start, in the guard's first rounds
  (the guard starts at ~10-15 s of uptime, phones join at ~20 s) and only while the receiver may run: when `pidin -p dnsmasq arg`
  shows exactly one dnsmasq server (with more than one process, `pidin -p dnsmasq family` tells which is a child of another) started
  without arguments (the factory start; the ULP start `-C /etc/dnsmasq_ulp.conf` or several servers are left untouched) and its include `/tmp/dnsmasq.sdis.conf` (written by the factory startup and the connection manager's
  SDIS feature) has no `dhcp-authoritative` line, that one line is appended in place (`>>`: the include keeps its inode, owner and
  mode; a copy of the old content in `/ramdisk/wlcp/dnsmasq-auth.orig`), read back, and that dnsmasq is restarted: SIGTERM to its
  pid (SIGKILL after 3 s), `/eso/bin/apps/dnsmasq` started again without arguments and with no preload; unlike the factory
  `restart_dnsmasq.sh` no station is deauthenticated and the lease file is kept. The new dnsmasq must show in the process list
  within 10 s; otherwise the include is put back as it was (in place), dnsmasq is started once more and a `WARNING` line says so
  (dnsmasq is also the radio's DNS: never left down). The restart marker `dnsmasq-auth.restarting` (the old pid and its children, never taken for a new server) exists until the
  new dnsmasq was seen: a guard that stops then starts dnsmasq and checks it before it ends (the marker gets `state=ok` only with the
  pid of a dnsmasq seen running, else `state=failed`); the orphan watch of a guard that died starts it; a guard that finds the file
  at its start (an earlier guard died) starts dnsmasq once and checks it if none runs (also when the list shows only the old pid
  and it is gone when looked at); when the old pid still runs it gets SIGTERM (that guard may have died before sending it), SIGKILL
  after 3 s, then dnsmasq is started and checked. A dnsmasq that does not run is otherwise
  never started by the guard (looked for every 2 s during 60 s). Races with the connection manager, which may rewrite the include
  and restart dnsmasq at any time: an append whose line is gone when read back is not followed by a restart (the writer's content
  is kept, looked at again, at most 3 times); a SIGTERM to a pid that ended meanwhile starts nothing (the list is read again); a new
  dnsmasq whose include lost the line again is logged as not authoritative and handled like an SDIS restart. When the connection
  manager restarts dnsmasq after an SDIS change without our line, it is added and dnsmasq restarted again, at most 3 times per unit
  start. **Only early:** the first restart is done only within the guard's first 120 rounds (~2 minutes) and only by the first
  guard of the unit start (no `wlcp-guard.state` of an earlier one); later the guard logs one line "too late in this unit start:
  left factory" and does nothing (a restart in the middle of a drive would cut DHCP/DNS for a second). RAM marker
  `/ramdisk/wlcp/dnsmasq-auth` (a restarted guard does not do it twice; shown by WL status). Kill switch `DNSMASQ_AUTH_OFF`
  (card: "WL switch dnsmasq-auth", `wlcp.sh switch dnsmasq-auth` toggles; `wlcp.sh switch dnsmasq-auth off` / `on` sets it without
  toggling, `RESULT=SWITCH_dnsmasq-auth_OFF` / `_ON`: **the RC rescue button should call `switch dnsmasq-auth off`**, so pressing it
  twice never switches it back on): it acts from the next restart of the unit; nothing is undone
  when it is set or when WL stops: an authoritative server is right for the radio's own hotspot, where it is the only DHCP server,
  and the next unit start is the factory state (`/tmp` and `/ramdisk` are RAM).
* **mdnsd for the hotspot.** Without a wired iPhone the factory never starts mdnsd; the guard starts one like the factory does (uap0,
  probe count 0) only while airplayd listens and no mdnsd and no dio_manager run. After a yield to the cable it starts none while
  dio_manager runs, and starts it 3 rounds after the process list first shows no dio_manager and no mdnsd of any kind again (until
  then a process list every round); when dio_manager was never seen after the yield, 3 rounds after airplayd listens again. After
  its own start it waits 10 rounds before it looks again. The process list comes from `pidin -f an` in the background (ended after
  10 s); a pidin that is missing, fails, does not answer or prints a list without the guard's own pid means UNKNOWN: nothing is
  started (one log line). The guard adopts the mdnsd it started only when mdnsd's pid file names it and a later process list shows
  that pid as mdnsd (not once the pid file vanished or names another pid), and stops that one when it ends, unless dio_manager runs
  then (the uninstall ends the guard).
* **Gate of CarPlayStartSession.** `/ramdisk/wlcp/receiver-ready` exists exactly while airplayd's receiver state says
  `state=listening` with the pid the guard started and that pid is alive (checked every round; `yielded` closes it).
* **Hang watchdog.** airplayd, wlcpd and wlcp-bonjour rewrite `/ramdisk/wlcp/<name>.hb` every 2 s; unchanged for 15 s (30 s after a
  start): SIGTERM, SIGKILL after 5 s, counted towards the latch. wlcpd and wlcp-bonjour are judged only once their file was seen after
  that start (an older binary without a heartbeat is never killed for it).
* **Pairing backup.** `ltsk.bak` / `pi.bak` (and `peers.bak`) follow the identity in `/mnt/persist/wlcp/pairing`; a missing or empty
  `ltsk`/`pi` comes back from them before airplayd starts (a new identity makes every phone pass pair-verify but never send SETUP).
* **Automatic firewall (review A W2).** `bt/wlcp-fw.sh` (the definitions of `unit/wlcp-fw-defs.inc.sh` + the watcher body
  `unit/wlcp-fw-watch.inc.sh`) is started right after wlcpd as `wlcp-fw.sh watch <guard pid> auto`: exactly one live base found by its
  rules (NAT deciding between equal ones), empty blacklist, the rebuilt file checked with `-nvf` (shape "base + one block above the
  uap0 block line", NAT unchanged, the rules of its `load anchor` lines as in the anchor files), loaded, checked again (else the base
  again). Every 3 s it looks again and re-applies after the connectionmanager reloads a base (at most 20 applies per boot). Every
  refusal is one line in `fw-watch.log`. When the guard ends: `wlcp-fw.sh close` (watcher stopped, base loaded again and checked); a
  watcher whose guard pid is gone, whose own script is gone or (under the guard) whose `ENABLED` is gone closes by itself. The guard
  never waits on a live watcher: 15 s after close, SIGTERM, then SIGKILL; a close that cannot run (exit status 126/127) makes the
  guard write `fw-watch.stop`. Right before each load the live rules and NAT are read once more. The GEM firewall buttons are gone;
  "WL status" shows the watcher.
* **Mac test (V3-5).** `--start-target IP:PORT` (the wlcpd template sets `start_public_key_file` and `start_source_version`) adds `bt/wlcpd-mac.conf` and the button "WL Mac test". The button (guard running)
  writes `/ramdisk/wlcp/mac-test`; the guard stops airplayd and wlcp-bonjour, starts `wlcpd -c wlcpd.conf -o wlcpd-mac.conf`, creates
  `receiver-ready` itself and writes `mode=mac`; a restart ends the mode. On the Mac: `python3 -I pairing/test/mac_receiver.py --port
  <port> --mode homekit` before the phone connects.
* **Orphans and descriptors (review A S1, S2).** The guard closes descriptors 3..9. A background watch of the guard's pid ends the
  daemons by their two pid files, removes hint and gate and closes the firewall if the guard disappears without its own stop.
* **Reset.** "WL Reset Wireless CarPlay ..." writes `/ramdisk/wlcp/reset.request` (the file the HMI package can write too) and waits up
  to 30 s for `reset.result`; the guard stops the three daemons, clears every latch and backoff, deletes the HMI session file and
  starts them again. Bluetooth is never touched. Refused when no guard runs (`RESET_GUARD_NOT_RUNNING`).
* **HMI package `wl` (`hmi/`, review A W5, W6).** At its start it compares a fingerprint of the 20 factory classes it relies on with
  the MU1161 value built into the JAR; any difference switches it off for that start (`HMI_DISABLED`: nothing installed). While the
  receiver may run the guard keeps `/ramdisk/wlcp/hmi-hint` = `hotspot=want`; airplayd carries it into the session file.
* **Logs.** `wlcp-guard.log` (8 KB, then `.1`), `airplayd.log` (128 KB), `wlcp-bonjour.log` (64 KB with its `.old`), `wlcpd.log`
  (128 KB), `fw-watch.log` (8 KB + `.1`), `bt-wrapper.log` (32 KB), `bthook.log` (64 KB): all in "WL save logs", the service card's
  logs mode and "Delete all WL logs"; pid, state, `.started` and hint files are state and stay.

## Unit paths (everything this project touches)

| where | what |
|---|---|
| `/mnt/app/wlcp/` | installed files: `bt/real/btstack` (kept factory copy), `bt/libwlcp_bthook_bridge.so`, `bt/wlcpd`, `bt/wlcpd.conf`, `bt/wlcp-guard.sh`, `bt/airplayd`, `bt/airplayd.conf`, `bt/wlcp-bonjour`, `bt/wlcp-bonjour.conf`, `bt/wlcp-fw.sh` (automatic firewall), `bt/wlcpd-mac.conf` (Mac test card only), `bt/oem-icon.png`, `bt/wlcp-wldrv.sh`, `bt/FLAGS` (flag list), `bt/INSTALLED` (install record); `logs/` (at most 5 saved WL logs); `.bt-new` / `.bt-old` only while installing |
| `/mnt/persist/wlcp/` | switches and markers (no logs: those are in `/mnt/ota/wlcp/logs`): `ENABLED`, `BT_DISABLED` (rescue card), the switch files `RECEIVER_DISABLED`, `AUTO_FW_DISABLED`, `FW_WATCH_DISABLED`, `MDNSD_DISABLED`, `HMI_DISABLED`, `BT_DELETE_WATCH_OFF`, `BT_PRIO_OFF`, `CLIENT_PAUSE_DISABLED`, `BT_TRACE_OFF`, `SI_SEED_OFF`, `DNSMASQ_AUTH_OFF` (exists = off) and `BT_CLIENT_ON`, `BT_RELEASE_ON` (exists = on); `gem.log` (+ `.1`); `pairing/` (`pi`, `pk.hex`, `ltsk`, `peers` and the guard's `.bak` copies: the receiver's identity, written by airplayd; never deleted by a button); `bt-last-phone` (the last iAP2 phone of the bridge library, 0600); `telnet-minutes` (optional, read only). Left by earlier cards and deleted by WL install: `stage-ok.*`, `bt-ok.*`, `bt-trial.*`, `BT_ACCEPT_NO_DAEMON`, and the files of the removed switches `VIDEO_ON`, `AUDIO_ON`, `MIC_ON`, `DISPLAY_ON`, `METADATA_TRIAL`, `MEDIA_DEFAULTS_2`; logs of earlier cards (`wifi-test.log`, `probe.log`) are deleted by "Delete all WL logs" |
| `/mnt/ota/wlcp/logs/` | every WL log (design decision 2026-11-28: no logs in `/ramdisk`): `wlcpd.log`, `airplayd.log`, `airplayd-stats.log`, `wlcp-bonjour.log` (+ `.old`), `bthook.log` (bridge library), `wlcp-guard.log`, `hmi.log`, `bt-wrapper.log`, `fw-watch.log`, each with its `.1`; made by the guard |
| `/ramdisk/wlcp/` | volatile files only, no logs: `log-space-ok` (the guard's marker: `/mnt/ota` has 1024 KB free, the scripts and the HMI package log only while it exists); the wrapper's `bt-pending`, `bt-off`, `bt-last`, `bt-count`; the library's markers (`bt-registering`, `bt-release`, `bt-release-trying`, `bt-client-trying`, `bt-reopen`); `wlcpd.pid`, `bt-phone`, `phone-gone`; the guard's `wlcp-guard.pid`, `.state`, `.stop`, `.pidin` (+ `.r`), `<name>.started`; `wlcpd.hb`; `airplayd.pid`, `receiver-state`, `airplayd.hb`; `wlcp-bonjour.pid`, `wlcp-bonjour.hb`; `receiver-ready`, `mac-test`, `hmi-hint`, `hmi/session`, `hmi/request`, `reset.request`, `reset.result`; the watcher's `fw-watch.pid`, `.count`, `.stop`, `.rules`, `fw-watch.tmp.*`; telnet's `inetd-wifi.conf`, `telnet-wifi.pid`, `telnet-wifi.on`, `telnet-wifi.last`; `bt-op.pid` while installing; `client-paused` (the guard switched the Wi-Fi client off); `dnsmasq-auth` (+ `.pidin`, `.orig`, `.restarting`: the guard's dnsmasq change of this unit start) |
| `/mnt/app/eso/bin/apps/btstack` | replaced by the wrapper script (factory file kept verified); the one factory file touched on flash |
| `/tmp/dnsmasq.sdis.conf` | factory dnsmasq include (RAM): the guard appends the one line `dhcp-authoritative` and restarts the factory dnsmasq `/eso/bin/apps/dnsmasq` once per unit start (kill switch `DNSMASQ_AUTH_OFF`) |
| `127.0.0.1:57342` | localhost bridge port between the library and `wlcpd` |
| TCP 5000 5001 6030 6031 7001, UDP 6020 7010 7070-7075, `127.0.0.1:57343..57345` | airplayd (route B): fixed ports the phone reaches on the hotspot (the firewall opens exactly these), loopback HMI ports (`airplayd/IPC.md`) |
| `/mnt/persist/wlcp/ext-disabled.path` | a kill switch for another installer: one line, the absolute path of its switch file; WL is off while that file exists (and when the line is no plain path, `A-Za-z0-9/._-`); the switch file belongs under `/mnt/persist`, which is mounted when `btstack` starts; never made or deleted by this project |

Storage budgets (checked with `df -k` before every write; a write below the floor is refused with a clear result line; the daemons
check their own log floor of 1024 KB free):

| where | item | at most |
|---|---|---|
| `/ramdisk/wlcp` | tool output | 128 KB |
| | fw-watch rules and rule copies while it runs | ~100 KB |
| | pid, state, `.started`, hint, HMI session and request, reset files, `log-space-ok` | < 4 KB |
| | **in all** (written only with 1024 KB free on /ramdisk) | **about 240 KB** |
| `/mnt/ota/wlcp/logs` | wlcpd / airplayd (each log + `.1`) | 2 x 64 / 2 x 64 KB |
| | airplayd stats / wlcp-bonjour (log + `.old` together) / bthook (bridge library) | 2 x 16 / 32 / 2 x 32 KB |
| | wlcp-guard / hmi / bt-wrapper / fw-watch | 2 x 32 / 2 x 24 / 2 x 4 / 2 x 4 KB |
| | **in all** (written only with 1024 KB free on /mnt/ota) | **512 KB** |
| `/mnt/persist/wlcp` | GEM log + one copy / switches and markers | 16 KB / empty files |
| | pairing identity (`pi`, `pk.hex`, `ltsk`, `peers`, `ltsk.bak`, `pi.bak`, `peers.bak`) | < 4 KB |
| | **in all** (only with 512 KB free) | **< 32 KB** |
| `/mnt/app/wlcp` | the factory btstack copy, the bridge library, wlcpd + config | 1846500 + 46062 + 92858 bytes + 16 KB |
| | airplayd / wlcp-bonjour / wlcp-guard.sh / two configs / overlays / wlcp-fw.sh / install record | 808619 / 45044 bytes / ~24 KB / 2 x < 17 KB / < 1 KB / ~20 KB / < 2 KB |
| | 5 saved WL logs (every log of /mnt/ota/wlcp/logs) | about 520 KB each |
| | (only with 4096 KB free; saving a 6th deletes the oldest) | |

## Safety model

* **Default off.** The wrapper does anything at all (log, guard, preload) only while `/mnt/persist/wlcp/ENABLED` exists and neither
  `/mnt/persist/wlcp/BT_DISABLED` nor the switch file named in `ext-disabled.path` does. Without ENABLED, with a wiped `/mnt/persist/wlcp`, or when
  `/ramdisk/wlcp` cannot be made, it `exec`s the factory btstack with an untouched environment and writes nothing. WL install
  creates ENABLED as its last step after everything is verified; WL install and the uninstall delete it before anything that is
  live changes. The other project's "remove everything" deletes its whole persist folder, so the absence of its DISABLED file proves
  nothing: ENABLED is the positive proof.
* **The library checks btstack itself.** The bridge library resolves the real functions of the MU1161 btstack and stays passive on
  any other build (bthook/README.md).
* **Crash guard (review F2, F3).** (1) At most 3 hooked starts per boot: a hooked start that finds `bt-count >= 3` writes
  `bt-off` and runs the factory btstack (covers repeated crashes after 90 s and hangs the launcher killed; car 2026-12-17: one late
  crash left WL off until the next restart). (2) A hooked start writes
  `/ramdisk/wlcp/bt-pending`; the background subshell removes it only after `sleep 90 && kill -0 <pid>` succeeded, so a btstack that
  dies within 90 s, or a missing or failing `sleep`, leaves the marker and the next start is factory. (3) Before hooking the wrapper
  checks with `type` that sleep, kill and rm exist on the launcher's PATH; otherwise the factory btstack starts and nothing is marked.
  The next boot tries the library again. Unverified: that a healthy btstack is started once per boot. The unrecoverable-by-card case is
  the wrapper's `exit 127` when the kept copy is not executable: only the uninstall or the rescue card help.
* **Kill switches** (factory btstack, no preload, no guard): no `ENABLED`, the switch file named in `/mnt/persist/wlcp/ext-disabled.path`, `/mnt/persist/wlcp/BT_DISABLED`,
  `/ramdisk/wlcp/bt-off`. The guard's own: `RECEIVER_DISABLED`, `MDNSD_DISABLED`, `AUTO_FW_DISABLED`, `FW_WATCH_DISABLED`.
* **Verified install and removal.** Every file is hashed against the card before use and again after it is staged; the factory btstack
  is put back only from a copy that verifies (sha1 and size: the unit has sha1sum only; the build maps the sha256 pin to the sha1 of
  the same bytes); every switch-over is a rename; an interrupted run is finished by running the button again. Nothing of another
  project is needed or touched.
* **Nothing is written to the SD card from the menu** (it is read-only in GEM). Logs stay on the unit.
* **Rescue card.** `card/build_service_card.py --mode rescue` builds a card whose M.I.B. autorun script deletes ENABLED, writes
  BT_DISABLED, ends the guard and the daemons of this boot, deletes their files and, if btstack is not the factory file while the kept
  copy is exactly the factory file, puts it back with a temp file + rename and verifies it; every run also hashes the live btstack
  read only and logs whether `sha1sum` works in update mode and whether the file equals the pin (review F10), so the dry run on a clean
  unit proves the tool (`UNSURE_` when not). It writes `WLCP_RESCUE_RESULT.txt` to the card. WL install deletes `BT_DISABLED` again.
  **No WL install in a car before a rescue card has been built and verified.**

## Tests

```
./test.sh                        # or: make test.  bthook + wlcpd + unit scripts in ksh and mksh + the GEM card tools
bash test/test_wlcp.sh           # the FULL unit-script run: every part, ksh and mksh in parallel
bash test/test_wlcp.sh --quick   # the QUICK subset (the parts marked quick; one shell): card/build_card.py runs it first
bash test/test_wlcp.sh --list    # the parts: name, once or in every shell, quick or not, title
bash test/test_wlcp.sh --part guard_dnsmasq        # one part (or several: --part again), in ksh and mksh
bash test/test_wlcp.sh --part guard_dnsmasq mksh   # ... in one shell
WLCP_MIB=/path/to/M.I.B._More-Incredible-Bash-3.6.0 ./test.sh   # also builds and verifies the two service cards
python3 -I test/test_write_card.py   # write_card.py on fake card folders (test_wlcp.sh runs it too)
```

The unit-script tests run against a fake unit tree in a temp dir with fake tools (uaputl, netstat, pidin, inetd, pfctl, df, sysctl,
mdnsd ...), a fake btstack (the test build pins it; no firmware file is needed) and fake daemons. Every file `test/parts/NAME.sh` is a
part: it runs alone or in any order, in its own process and directory, and what it leaves running is killed. To add one, add the file:
three header lines (`# title:`, `# runs: once` or `every shell`, `# quick: yes` or `no`), `use` of the libraries it needs
(`fake_unit`, `wrapper`, `guard`, `receiver`, `firewall`, `build`, `bplist_tool`), the checks (`ok`, `bad`, `expect_out`, `rc_is`), and
`part_end` as the last line. A part that ends before that line, or runs no check, fails the run. The parts of one shell run one after
the other, because the guard tests measure rounds of 50 ms against wall-clock limits. What the parts cover:

* **generator, builder, pins, unit_rules, cards, bundle** (run once): the generator (reproducible version, exactly the 24 buttons with their labels, the payload and manifest, the switch
  table), the builder's refusals of the templates (identity keys, secrets; no value ever printed; the in-session link keys
  accepted, a mismatch refused), the identity derivation, the bundle (checked with the companion project's loader), the pins of the prebuilt files, every log name of the sources matching the patterns of logs-clear, and the unit-side rules:
  `bash --posix -n`, `ksh -n`, `mksh -n`; no printf, tr, cut, rmdir; no double quote in backticks inside double quotes
  (`test/check_backticks.py`); no apostrophe in `${x:-..}`; no path of another project; no
  write to the protected factory files; no slay, pkill, killall.
* **install, update, uninstall, install_identity, joint_installer, logs, switches, duck, wldrv:** WL install from zero, over the current install, over an install of an earlier development level (old wrapper, BT_BOOT,
  old libraries, stage-ok / bt-ok / bt-trial markers), over a factory btstack with an old `bt/`, after a power cut at each step of
  the switch-over (WL is off, running it again finishes), a failure while staging (nothing changed), the refusals (no verified factory
  btstack, a corrupt card file, low space, unreadable df), the default switches (new install, update), BT_DISABLED, the uninstall
  (also of an old install, refused with a corrupt copy but ENABLED gone first), WL save logs (every log, 5 files), logs-clear (every
  log of every component goes, every state file stays, the staging of a running install stays), every switch button.
* **wrapper:** default off (no ENABLED, AID DISABLED, BT_DISABLED, wiped persist, no ramdisk), the hooked start (guard first without
  preload, wlcpd listening before btstack), the crash guard (second start, death within 90 s, missing tools, logs-clear in between,
  the next boot), no library, no guard, a wlcpd that does not listen, a gone guard's daemons, the log cap.
* **service:** the rescue card (with a running guard and wlcpd, corrupt or missing copy, low space, unwritable switch, the hash check
  of a clean unit, a cut install) and WL install after it; the logs card.
* FULL only: **telnet** (on, off, refusals, timer, sessions, failing kill), **guard_\*, receiver** (wlcp-guard with fake daemons: start order, no
  preload, backoff, latch, stop file, SIGTERM/SIGKILL, kill switches, reset, mdnsd rules, pairing backup, gate, hang watchdog,
  descriptors, Mac mode, old switch files ignored; the receiver end to end through the installed wrapper: status, reset button,
  latch, logs, factory start, WL install over a RUNNING install, uninstall, orphans, rescue), **firewall_guard, firewall_watcher** (the automatic firewall under the
  guard and the watcher alone: reloads of every base, NAT tie-break, unknown and ambiguous rules, the limit, kill switch, one
  instance, close, log cap, load anchors of the car's pf.conf), **mac_test** (the Mac test card), **rcc** (awk through `on -f mmx`, the exit status
  probe, df with a header or a wrapped row).

The last line gives the number of passed checks and the duration. On the author's Mac the quick run takes about 1.5 minutes and the full run a few minutes.

## Audio relay (audio/)

The phone sends wireless CarPlay audio as encrypted UDP (`[RTP 12][ChaCha20-Poly1305 ciphertext][tag 16][counter 8 LE]`, see
`pairing/src/audio.h`): media (stream 102) as AAC-LC 48 kHz stereo, speech/Siri/telephony as Opus mono 16/24/48 kHz, 20 ms. The
relay (`audio/src/relay.c`) opens the packets with the stream key, checks sequence numbers (duplicates, reorder, late, gaps), holds
them in a jitter buffer (`jitter.c`: fixed 1000 ms for media, small adaptive buffer for speech, concealment by Opus PLC/FEC or a
faded repeat for AAC), decodes (`codec*.c`: FAAD2 AAC-LC fixed point; Opus; an NvMedia AAC backend is a stub chosen at run time)
and hands PCM to a sink (`sink*.c`): a WAV file, or route A = 16-bit big-endian PCM in RTP (at most 1472 bytes, 352 frames) paced
to the factory receiver's audio socket, or route B = libnvaudio named connections (`sink_nvaudio.c`, with a microphone source;
the library's prototypes are an assumption until the factory calls are analysed). PCM streams (16-bit big endian) are passed
through. `mic.c` sends the
microphone as Opus 16 kHz mono 20 ms sealed with the input key. `audio_relay` is a small test daemon (`audio_relay.conf.example`).

```
audio/fetch-codecs.sh        # libopus 1.5.2 + FAAD2 2.11.4: pinned sha256, licence check, compiled directly (no configure/CMake)
make -C audio test           # needs ../pairing/build/sodium and ffmpeg (aac + libopus encoders); about 10 s
```

Codecs: libopus (BSD-3-Clause, `audio/vendor/opus-COPYING`) and FAAD2 (GPL-2.0-or-later, `audio/vendor/faad2-COPYING`), both
unmodified, built with our `audio/codec-config/*/config.h`. The tests make AAC/Opus streams with ffmpeg from a synthetic signal,
packetise them as the phone does and compare the relay's output with ffmpeg's decode (SNR, length), inject loss, reordering,
duplicates, late packets, a wrong key and malformed datagrams, check the route-A packets (size, byte order, RTP numbering,
pacing), round-trip the microphone through ffmpeg, run the daemon in real time, and run under `leaks` and UBSan.

## Cluster producer (cluster/)

The instrument-cluster map comes from the phone as the alt-screen stream (SETUP stream type 111): TCP, screen records
`[128-byte clear header][body]` (`pairing/src/screen.h`), opcode 0 = an H.264 access unit in AVCC sealed with the per-stream key,
1 = VideoConfig (the avcC), 2 = KeepAlive, timestamp in header bytes 8..15. `cluster_rx.c` assembles and opens the records (pure,
no sockets; a bad tag ends the stream); `cluster_producer.c` writes them into the AID video ring of the MOST bridge as producer
`wireless` (kind=in) of the pmcp-most contract, only through its producer library (`cluster/vendor/pmcp-contract`, copied
unchanged, pinned in `PROVENANCE`): owner taken only when free, dead or ours; the cable (`wired`) preempts us and writing stops
at once (session stop `reason=preempted`, retry while the connection lasts); `wireless.session` start/stop; the ring is opened,
never created; avcC first and again after a ring generation change; frames before the first config and non-IDR frames while
waiting for a keyframe are dropped; the bridge's IDR request file and our own needs become a `want_keyframe()` callback (at most
once per second; the receiver turns it into forceKeyFrame on the event channel). It does not touch the wired producer's files
(no `carplay-dio-manager.pid`, no `altstream.ready`) and never forces periodic IDRs. `wlcp-cluster` is a test daemon around it
(`cluster.conf.example`: port, test key, paths, capped log, pid file, SIGTERM).

```
make -C cluster test     # needs ../pairing/build/sodium and ffmpeg with libx264; about 20 s; CLUSTER_ASAN=1 adds an ASan run
```

The tests make a real H.264 stream with ffmpeg, convert it to AVCC + avcC as the phone sends it, and check the ring contents
(avcC first, order, bytes, timestamps, keyframe hint), preemption within 100 ms, IDR requests and their rate limit, a ring
generation bump, the drop rules, bad tags and malformed/oversized records, the session lines (with the library's parser), the
vendored-file hashes, and the daemon in real time against the contract's `fake_consumer`; UBSan always.

## Own receiver, route B (airplayd/)

`airplayd` is our own wireless CarPlay receiver: the AirPlay side that the factory receiver would otherwise be, written for the
unit (C99, one `poll()` loop for control and the phone's sockets plus three media threads, see below; no malloc in the protocol
code except one set of buffers per control connection).
**Milestone 1 (written and tested on the host first; the whole receiver has since run on the unit and with iPhones in a car):** pairing (`pairing/src`, linked unchanged), the encrypted
control channel, `/info`, `/auth-setup`, session and stream SETUP (110, 111, 100, 101, 102, 130 with the iAP2 UUID), RECORD,
TEARDOWN of the session or of single streams, `/feedback` (empty, or `streams [{type, sr}]` while an audio stream exists, as the
phone parsed it from a Carlinkit adapter), `/command` from the phone (logged; `disableBluetooth` never touches the unit's
Bluetooth), the NTP client towards the phone's timing port, the event channel (`POST /command` with our CSeq: forceKeyFrame,
requestUI, setNightMode, uiAppearanceUpdate, mapAppearanceUpdate, changeModes, hidSendReport), a loopback UDP command port for the HMI side, persistent identity (the
`pi` and `pk.hex` files wlcp-bonjour advertises), capped log without keys or full addresses, pid file, SIGTERM. Stream data is
accepted, counted and logged only: decoding is milestone 2.

**Milestone 2 (likewise):** the streams go to the existing modules, linked as libraries
(`media.c` holds the glue). Main screen 110: records opened, avcC to SPS/PPS, AVCC to Annex B, into a `video_sink`:
`video_nvss.c` (the unit's libKD + libnvss_video by dlopen, the `unit/nvsstest` call order: decoder opened at the first picture
after a config, layer shown after the first decoded picture, reset after 10 decode errors with an IDR request, a busy decoder
reported once and frames dropped until it opens, released at TEARDOWN and SIGTERM; rectangle, layer, output device and the dmdt
context switch are config keys, the switch off by default: the HMI owns the context) or `video_file.c` (the Annex B stream into
a file). Alt screen 111: `cluster_rx` + `cluster_producer` into the AID ring as `src=wireless`; the ring's IDR request becomes
forceKeyFrame for the alt display (at most once per second, as for the main display). Audio 100/101/102: one relay of `audio/`
per stream with the key, ports, codec (AAC-LC, Opus, PCM) and latency of its SETUP; sink `nvaudio` (`audio/src/sink_nvaudio.c`:
libnvaudio by dlopen with the ABI read from the K4525 firmware, a writer thread feeding whole fragments with a 30 ms timeout;
connections as the factory receiver: MPL5 media, ANN3 alternate, TEL2 telephony, ANN4 speech), `wav` or `none`; the microphone
uplink of stream 100 (Opus, `audio/mic.c`) from a source (`nvaudio` MIC2 in its own format on the unit, a WAV file in tests).
Navigation prompt ducking (`duck_mode`, default `soft`): while CarPlay music plays, a gain stage in front of the music's sink
(`src/softduck.c`) lowers the music under a prompt, timed by each frame's play-out time; while the car's own source plays the
prompt is relayed to the HMI package as in v2.2.2 (chosen per prompt); `factory` always relays the phone's duckAudio /
unduckAudio to the HMI package, `off` only logs (`airplayd/IPC.md`, "Ducking").
The phone's `modesChanged` is logged and exposed (session file, `status`); no unit-side focus calls yet. Input: the command port
(`ctl.c`, format in `airplayd/IPC.md`) turns touch, knob, buttons, Siri, night mode and "show UI" into `hidSendReport` per the
`/info` descriptors (`hid.c`), `requestSiri`, `setNightMode` (plus `uiAppearanceUpdate` / `mapAppearanceUpdate` per display on a change) and `requestUI`. HMI: the session file (`offered` at the session
SETUP, `up` after RECORD, refreshed, removed at the end) and the request file (`connect` = requestUI, `disconnect` = TEARDOWN and
drop, reconnects refused for a while), with the UDP 57343 wake-up (`hmi_ipc.c`). A supervisor's hint file
(`hmi_hint_path`, default `/ramdisk/wlcp/hmi-hint`, only `hotspot=want`) is carried into the session file, or without a session
into a `v=1` + `hotspot=want` file (`airplayd/IPC.md`, "Hint file"). Each screen stream (110, 111) takes exactly one connection per
SETUP and the event channel one per pair-verify (no key and nonce is used twice); when the phone closes a stream connection the
stream ends as at its TEARDOWN (decoder released, layer hidden, loop priority dropped, ring owner given back; `airplayd/IPC.md`,
"Screen and event connections"). The phone-facing sockets bind only the hotspot address, and the cable wins: with a wired
iPhone present airplayd closes everything and wlcp-bonjour withdraws its advertisement (`airplayd/IPC.md`, "Receiver state").
New pairings are accepted only in the window after the Bluetooth handover of the phone wlcpd saw (`airplayd/IPC.md`,
"Bluetooth phone record").

Defaults of `airplayd.conf.example` (review A-K2): `audio_sink = none` and `mic_source = none`, so a fresh config takes video only.
For sound set `audio_sink = nvaudio` (and `mic_source = nvaudio` for calls and Siri) in `airplayd.conf`
(`airplayd/airplayd.conf.example`); the card's `airplayd.conf` always sets all three (no media switches since 2026-12-16).

Media threads (`src/media.h`, `src/mworker.h`): the `poll()` loop keeps control, pairing, events and touch, HMI, the iAP2 link,
heartbeat and the receive of the two TCP screen streams; three threads do the heavy work: video (110: decrypt, records, H.264,
NvSS decode and show; every libKD / NvSS / dmdt call), cluster (111 into the AID ring, owner timers) and audio (reads the UDP
sockets of 100/101/102 itself: decrypt, jitter buffer, decode, the libnvaudio sink, microphone pacing). Each has an explicit stack
(`thread_stack_kb`, 256 KB). The screen bytes go through bounded queues (`video_queue_kb` 512, `cluster_queue_kb` 128); a full
queue stops the loop reading that socket, so TCP holds the phone back. Queued screen data older than `queue_max_age_ms` (250) is
still parsed but its pictures are dropped ("stale" in the statistics) and a keyframe is requested through the wait-for-IDR
logic, so a slow decoder never shows old pictures. On the main screen the time the data waited only while the video thread
opened the decoder (the item that opened it, ~480 ms with NVSS) does not count. The threads log through a bounded queue the loop writes in order (`tlog.h`).
A thread stuck in one step (`thread_stuck_s`, 5 s) ends the sessions on its path and refuses new SETUPs of that stream type at
once (503) instead of queueing them behind it; still the same step `thread_stuck_exit_s` (10 s) later, or at the first such
SETUP, airplayd stops by itself with exit status 4 (`E_STUCK`) and the supervisor restarts it (its latch bounds a loop). At
exit all threads are stopped in parallel under one 2.5 s deadline (inside the supervisor's 5 s SIGTERM-to-SIGKILL window); a
thread that does not end is left running with what it uses, the display context is restored from the loop all the same. Before
the receiver reports `yielded` to a wired iPhone it waits at most 500 ms for the threads to give back decoder, ring owner and
audio. `airplayd/IPC.md` ("Media threads") has the details and the log lines.

Thread priorities (QNX only; `prio_*` keys, 0 = unchanged, at most 63, at most 30 in the tuning overlay). The factory receiver's
values from the unit's `dio_manager.json` (object `airplay`: `SCREEN_RECEIVER_THREAD_PRIO=17`, `AUDIO_RECEIVER_THREAD_PRIO=18`,
`TIME_SYNC_CLIENT_THREAD_PRIO=19`; its other threads run at 10, the QNX default) were the reference; the defaults are the author's
choice: the loop `prio_main` 13, the video thread `prio_video_thread` 13, the cluster thread `prio_cluster` 13, the audio thread
`prio_audio` 18, the libnvaudio writers `prio_audio_writer` 18 and the microphone reader `prio_audio_reader` 18 (a 0 writer or
reader key means `prio_audio`; these threads are created at that priority, not at the loop's). `prio_video` is no longer used.
dmdt, spawned from the video thread, starts at the loop's priority. Every thread sets its own priority at start; a failure is
logged and never stops the daemon. On other systems nothing is set and one line at start says so. A tuning overlay
(`tune_path`, default `/mnt/persist/wlcp/airplayd-tune.conf`) changes the priorities, `audio_latency_ms`, `audio_jitter_ms`,
`keyframe_min_ms`, `alt_keyframe_frames`, `main_keyframe_frames`, `queue_max_age_ms`, `main_fps`, `alt_fps` (the frame rates the
phone is offered in `/info`), `cluster_owner_idle_ms` (no AID frames this long: the map is given back; default 30000),
`duck_mode`, `duck_soft_level` and `duck_soft_max_ms` (ducking) without a card: read once at start (not by `airplayd -n`), regular files only, each
applied `key=value` logged, a damaged file changes nothing. Per-session statistics go to `stats_log_path` (one line every
`stats_log_interval_s`, a summary at the session end; the fields, including the latency ones `touch_ms`, `age110_ms`, `age111_ms`
and `rtt_ms`, are listed in `airplayd/IPC.md`).

| file | content |
|---|---|
| `src/bplist.*` | binary plist reader (zero copy, depth / visit / object limits, every offset checked) and writer (root at offset 8, negative integers as 8 bytes, 16-byte integers above 2^63) |
| `src/rtsp.*` | RTSP/1.0 and HTTP/1.x requests and responses, several per buffer, body limit |
| `src/ctrl_conn.*` | one control connection: clear until pair-verify M4, then sealed frames; 470 before pairing, 404 for the rest |
| `src/info.*`, `src/setup.*`, `src/events.*` | `/info`, SETUP / RECORD / TEARDOWN / feedback with their sockets, event channel |
| `src/timing.*` | NTP client (offset filter from UxPlay), also answers the phone's timing requests |
| `src/media.*` | milestone 2 glue: session callbacks -> video, cluster ring, audio relays, microphone, modes, HMI files |
| `src/video.*`, `video_sink.h`, `video_nvss.c`, `video_file.c`, `h264.*` | main-screen path, its two backends, avcC / SPS / Annex B helpers |
| `src/hid.*`, `src/ctl.*`, `src/modes.*`, `src/hmi_ipc.*` | HID reports, the command port, the phone's modes, the HMI session, request and hint files |
| `src/prio.*` | thread priorities (the loop at prio_main; each media thread sets its own) |
| `src/mworker.*`, `src/tlog.*`, `src/statlog.*` | one media thread (queue, tick, liveness stamp, bounded stop), logging from the threads, the statistics log |
| `IPC.md` | the local interfaces: ports, session file keys, command port format |
| `src/ap_conf.*`, `ap_ident.*`, `ap_net.*`, `airplayd_main.c` | config, identity files, sockets and poll set, the daemon |
| `airplayd.conf.example` | every key with its default; unverified values are marked |

```
make -C airplayd test        # needs ../pairing/build/sodium, ../audio/build/host (audio/fetch-codecs.sh) and ffmpeg; about 10 s
AIRPLAYD_SAILPLAY_DIR=<your checkout of harbour-sailplay> make -C airplayd test    # adds the two end-to-end sessions; about 20 s
```

Tests (UBSan always; `SAN="-fsanitize=address,undefined"` where ASan works): C unit tests (bplist known answers, limits,
malformed documents, a mutation fuzz; RTSP edge cases; timing against a simulated phone clock and a fake NTP server on a
loopback socket; config, identity files, `/info`, the event channel against an in-process phone, SETUP / TEARDOWN / feedback);
plistlib cross-checks with fixtures made at test time (reader text equal, writer bytes equal to plistlib's where plistlib shares
no object); and the daemon in a full session against a simulated iPhone made of harbour-sailplay's phone-side modules (copied
into a temporary directory at run time, as in `pairing/test/interop_sailplay.py`): requests before pairing, pair-setup, pair-verify,
`/auth-setup` with a test signer, SETUP, protected `/info`, RECORD, NTP polling, keep-alive, phone commands, four stream SETUPs
with data, `/feedback` with the audio stream, six event commands decrypted on the phone side, TEARDOWN, reconnect with pair-verify
only, replacement of a lingering connection, SIGTERM, and a log check for secrets. Milestone 2: `test_media` (x264 streams made by
ffmpeg: SPS sizes with cropping, avcC and Annex B; the main-screen path against a recording sink with a virtual clock: lifecycle,
keyframe rate limit, busy decoder, 10 errors, size change, bad tag, oversize record; `video_file` byte for byte; `video_nvss` and
`sink_nvaudio` against stand-in libraries loaded by dlopen, checking the call order and fields; HID reports decoded with a
report-descriptor parser over the descriptors of `info.c`; the command port to an event channel decrypted on the phone side;
modes, HMI files and the hint file, the media threads' priorities (a recorder in place of the system call), the media threads
(bounded queues, ticks, stale data, the two stuck stages on each path, the parallel stop with a slow nvaudio close and a thread
that never ends, the yield's wait, the fixed audio ports), the audio threads' priority outcome, PCM, config) and `media_sim.py`, the daemon in a media session against the
simulated iPhone: 110 records -> the video file identical in Annex B (and a P-frame first -> forceKeyFrame, after a hung
connection that the phone's connection replaces), 111 -> the ring read back by the contract's
`fake_consumer` (frames, sizes, keyframe hints, timestamps) and its IDR requests -> forceKeyFrame at most once per second, AAC-LC
102 and Opus 101 -> WAV compared with ffmpeg's decode, the microphone uplink decrypted on the phone side and decoded by ffmpeg,
input commands -> reports decoded with the descriptors the phone got in `/info`, the session file lifecycle and both requests,
the hint file with and without a session.

Open items of the receiver: the exact role of the MFi chip as `/auth-setup` signer next to the factory `mm-ipod` (see "MFi bus
lock"), the check of the libnvaudio ABI against the K4525 library it follows (`audio/src/nvaudio.h`), unit-side audio focus, the
phone address for the HMI file (SETUP `deviceID` is taken today) and iAP2 over AirPlay (`iAPChannel`, `iAPSendMessage`, stream
130). All sources of the link set pass a `-fsyntax-only` compile with the QNX 6.5 toolchain.

### Credits

Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later. `airplayd/src/info.*`, `setup.*`, `events.*`,
`ctrl_conn.*`, `hid.*`, `modes.*`, `media.c` and `ctl.c` are translated from LIVI's `livi-cp`, and `pairing/src/authsetup.c` and `authsetup.h` are based on LIVI as well; all of them carry this line in their headers (full list in `NOTICE`). `airplayd/src/timing.c` is ported
from UxPlay `lib/raop_ntp.c` (https://github.com/FDH2/UxPlay) and keeps its LGPL-2.1-or-later notice.

The prebuilt `airplayd` links libsodium (ISC), libopus (BSD-3-Clause) and FAAD2 (GPL-2.0-or-later) statically, unmodified. The exact
sources are the pinned tarballs of `pairing/fetch-libsodium.sh` and `audio/fetch-codecs.sh` (URLs and sha256 are in `NOTICE`); their
licence texts are in `pairing/vendor/` and `audio/vendor/`.

## Build the libraries

```
bash bthook/build.sh /path/to/new-dir          # needs docker with the qnx65-armv7-toolchain:8.5 image; OUT must not exist
```

Two identical builds are compared byte for byte, the export lists are checked (plain library: none; register and bridge
libraries: exactly the two interposed C++ symbols), the ARM thunk is checked structurally (`check_thunk.py`). The btstack identity table
(`firmware/MU1161/bthook_ids*.h`) is checked against a research copy of the MU1161 btstack when `WLCP_BTSTACK` (a path you set; there is no
default inside the repository) exists; that file is never committed. Copy the results to `firmware/MU1161/prebuilt/`, update
its `SHA256SUMS` and `bridge_lib` (the one library a card carries) in `firmware/MU1161/profile.json` on purpose: a card is built only from
the pinned hashes.

```
bash airplayd/build.sh OUT                  # airplayd for the unit; docker image as above; OUT must not exist; about 5 min
bash bonjour/build.sh OUT                   # wlcp-bonjour for the unit
```

Both build twice from scratch with the source tree mounted read-only and fail unless the two results are byte-identical; they
print sha256, size, NEEDED and the ELF header. airplayd is linked statically against libsodium 1.0.20 (its configure with
`--enable-minimal --disable-shared`, flags in `OUT/sodium-configure.txt`) and the codecs of `audio/fetch-codecs.sh` (run with
the QNX compiler), both from the pinned tarballs (sha256 and licence checked), plus the MFi signer of `wlcpd/` (auth_signer =
mfi). NEEDED: airplayd `libm.so.2`, `libsocket.so.3`, `libc.so.3`; wlcp-bonjour `libsocket.so.3`, `libc.so.3`. Loaded at run
time: libKD.so, libnvss_video.so, `/mnt/app/armle/usr/lib/libnvaudio.so` (airplayd), libdns_sd.so.1 (wlcp-bonjour). Copy the
results to `prebuilt/` and update `SHA256SUMS`, `PINNED_AIRPLAYD` and `PINNED_BONJOUR` in `card/wlcp_card.py` on purpose.

```
bash unit/build-probes.sh OUT               # wlcp_nvsstest and wlcp_textprobe for the unit (NEEDED libc.so.3 only); docker as above
```

The car probes (and the clip `prebuilt/testclip-800x480.h264`) stay in `prebuilt/` and `SHA256SUMS`; no card carries them
since the later simplification.

## Build the cards

The WL (GEM) card is slim: it holds only our own menu file `esd/Launcher-sda0.esd`, `wlcp/`, `WLCP_README.txt` and
`WLCP_CARD_MANIFEST.txt`; no M.I.B. file is read or copied to build it. GEM reads only `esd/Launcher-sda0.esd` from the card,
through the link `engdefs/z_Launcher-sda0.esd` that M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL) made on the unit
the first time it ran there; our file defines `screen   =>M.I.B.<= main` (M.I.B.'s screen name and place under GEM main) with
the version line, the notes and every button directly on it (ASCII, CRLF). **Caveat: the menu shows only on a unit where M.I.B.
has run once.** The generated `wlcp/` also carries `wlcp/menu/wl-screen.json` (interface v1, written from the same
version line, notes and button list as the menu file, so the two cannot drift): the joint experimental card of the companion
project copies `wlcp/` and `WLCP_CARD_MANIFEST.txt` byte for byte and builds a "WL" sub-screen from it (release cards never show
it). It also carries `wlcp/package.json`, the WL package descriptor (interface v1 with the CP installer: version, build, the
`wl-install`/`wl-uninstall` commands and their result prefixes, same constants as `wlcp.sh`). Its commands and each button's `rel`
in `wl-screen.json` are relative to the card root (`wlcp/...`); the CP installer adds the medium (`sda0`, `sdb0`, `usb0_0`). The two service cards still need your copy of the M.I.B. 3.6.0 tool tree (third
party, not in this repository; unzip `MIB_V3.6.0.zip`, give the folder that holds `esd/`, `Launcher/`, `apps/`): their autorun
chain is M.I.B.'s. Their builder refuses a tree whose menu file, `stuff.sh` or `finalScript.sh` differ from the pinned hashes.

```
python3 -I card/build_card.py OUT [--no-auto-fw] [--start-target IP:PORT] [--skip-tests]   # the WL card (OUT outside the repo; quick tests first)
python3 -I card/build_bundle.py OUT --jar pmcp-wl.jar [--allow-dirty] [--skip-tests]       # the WL bundle for the joint installer
python3 -I card/verify_card.py OUT                                      # check a built or written card against its manifest
python3 -I card/write_card.py OUT CARD ARCHIVE [--write]                # move an existing WL card to the tree OUT (dry run without --write)
python3 -I card/build_service_card.py OUT2 --mib MIB_TREE --mode rescue # autorun card: rescue (own card, keep out of the car)
python3 -I card/build_service_card.py OUT3 --mib MIB_TREE --mode logs   # autorun card: copy the logs to WLCP_LOGS/
```

Write the tree to a FAT SD card; macOS adds `._*` files: delete them, remount and run `verify_card.py` on the mounted card
before ejecting (verify fails on any extra or AppleDouble file). The card is a SEPARATE physical card from any other
project's cards: never keep two projects' menus on one card, and never expect another project's menu entries while this card
is in the slot. Volume label: anything; the unit mounts it as `sda0` and the menu scripts use `/net/mmx/fs/sda0/wlcp/`.
`verify_card.py` leaves two places alone: a folder of the builder's own private test files (each checked against its `.sha1`) and
unlisted files in `backup/` (M.I.B.'s backup folder on a card that once held the M.I.B. tree).

An existing WL card (for example one that still holds the full M.I.B. tree of earlier builds) moves to a new tree with
`write_card.py`: it refuses unless the card is a WL GEM card whose files match its own manifest exactly, archives every file it
overwrites or removes (and the old manifest) to ARCHIVE under the same paths, writes the new files (temp file, fsync, rename),
deletes the files the old manifest lists and the new one does not, removes a folder only when it then holds nothing but `._*` /
`.DS_Store` (never the card root or above), never touches `backup/` or the builder's private test folder, writes the manifest last and ends with the
checks of `verify_card.py`. Without `--write` it only prints the plan.

GEM buttons, directly on the screen `=>M.I.B.<=` (hold MENU ~10 s -> =>M.I.B.<=), exact texts:

1. "Check card and unit (read-only)"
2. "WL install: everything in place, from zero or over any earlier WL install (keeps switches, pairing, logs)"
3. "WL status (read-only): install, Bluetooth wrapper, daemons, switches, last log lines"
4. "WL Reset Wireless CarPlay (restarts receiver, wlcpd, Bonjour and the HMI session; Bluetooth stays)"
5. (Mac test card only) "WL Mac test: send the phone to the Mac (IP:PORT from the card) until the next restart; receiver off meanwhile"
6. "WL save logs: keep this start's WL logs on the unit (at most 5 files)"
7. "Delete all WL logs and temporary files on the unit"
8. "Telnet on Wi-Fi, closes by itself after 60 minutes (diagnostics; port 49152)" and "Telnet on Wi-Fi off (also ends its open sessions)"
9. "WL Wi-Fi driver rx3: one trial start (copies the driver from this card; the next restart loads it before Bluetooth, once)" and
   "WL Wi-Fi driver: stock (deletes the trial switch and the driver file)" (the driver file is supplied by whoever builds the card and is not part of this repository)
10. "WL uninstall: factory Bluetooth stack back (verified); switches, pairing and logs stay"
11. "WL switch NAME on/off (toggles /mnt/persist/wlcp/FILE; shows every switch)" for NAME / FILE: receiver / RECEIVER_DISABLED,
    auto-fw / AUTO_FW_DISABLED (not on a `--no-auto-fw` card), fw-watch / FW_WATCH_DISABLED, mdnsd / MDNSD_DISABLED, hmi /
    HMI_DISABLED, bt-delete / BT_DELETE_WATCH_OFF, bt-prio / BT_PRIO_OFF, client-wifi / CLIENT_PAUSE_DISABLED, bt-client /
    BT_CLIENT_ON, bt-page / BT_PAGE_ON (off by default), dnsmasq-auth / DNSMASQ_AUTH_OFF (on by default; OFF by hand stays over an install; from the next restart)
    (BT_RELEASE_ON has no button: always on, created by every install). Without a button: `wlcp.sh switch NAME on` / `off` sets
    that state without toggling (idempotent, nothing written when it is already so; any other third argument is refused with
    `WLCP_FAIL=SWITCH_ARGUMENT_UNKNOWN_...`), for scripts and other cards such as the RC rescue button (`switch dnsmasq-auth off`)
12. The ducking mode of airplayd (user decision 2026-12-21), one button per mode:
    "WL ducking: soft - lower music under prompts (default; from the next WL Reset or restart)",
    "WL ducking: factory - v2.2.2, music pauses (from the next WL Reset or restart)",
    "WL ducking: off - no ducking (from the next WL Reset or restart)".
    `wlcp.sh duck soft|factory|off` edits only the line `duck_mode` of airplayd's tuning overlay
    `/mnt/persist/wlcp/airplayd-tune.conf` (soft = no such line, the default; factory / off = `duck_mode = factory|off`, the first
    such line replaced in place, any further one dropped, or appended at the end); every other line stays byte for byte, a file
    left with no line is deleted. Written as `.new`, checked as airplayd reads it (a line without `=`, a line over 510 bytes,
    more than 4096 bytes), synced, renamed and read back; an overlay airplayd would already ignore is refused untouched
    (`WLCP_FAIL=TUNE_FILE_DAMAGED_LINE_N`, `TUNE_FILE_TOO_BIG_N`, ...), an unknown mode too (`WLCP_FAIL=DUCK_MODE_UNKNOWN_...`).
    Idempotent (nothing written when the overlay already gives that mode). airplayd reads the overlay once at its start: the mode
    applies after "WL Reset Wireless CarPlay" (it restarts airplayd) or the next unit restart. Result line:
    `RESULT=DUCK_MODE effective=MODE (...)`; `effective` is `off` whatever the button when the installed `airplayd.conf` says
    `duck_relay = no`. "WL status" shows `ducking: MODE (tune overlay|default...)` and airplayd's own `ducking:` line of its
    last start; the flag list carries `conf|/mnt/persist/wlcp/airplayd-tune.conf|duck_mode|soft` (the installed `airplayd.conf`
    never sets `duck_mode`, so that is the mode in force).

Gone since the later simplification: the Wi-Fi tests, CarPlay cable diagnostics, the BT level buttons and BT confirm / try
again, the firewall buttons (the automatic firewall stays), WL wifi shape, the video and code probes and display back.

## Diagnostics over Wi-Fi

The two buttons "Telnet on Wi-Fi for this unit start (diagnostics; port 49152, off after restart)" and "Telnet on Wi-Fi off" give a
telnet login to the unit through the car's own hotspot, without a USB-Ethernet adapter. It is for READING only: changes to the
unit go through the SD card or the cable connection, never through this shell.

How it works: the button starts a second `inetd` on the node that owns the hotspot interface `uap0`, with a private one-line
configuration `/ramdisk/wlcp/inetd-wifi.conf`. That line is the unit's own telnet line, read from the unit's `inetd.conf` at run
time, with only the service field replaced by `49152`. The unit's packet filter already lets hotspot clients reach TCP 49152, so no
firewall rule is changed (the card never calls `pfctl` for this). Next to the configuration it keeps the pid of what it started
(`telnet-wifi.pid`) and a marker (`telnet-wifi.on`), all in `/ramdisk/wlcp`. Nothing persistent is written: after a restart of
the unit it is gone by itself. The button refuses when TCP 49152 is already in use, when it is already on, or when no telnet line can be found. After
starting, it checks that the port listens and prints the address to use (the hotspot address of the unit, port 49152).
"Telnet on Wi-Fi off" stops only the process of the pid file, and only when `pidin` shows it is an `inetd` started with that
configuration path, and with it every descendant of that pid in `pidin family` (its telnetd / login / shell sessions; without a parent
column they are left alone and the result says so). **Time limit (review F9):** it closes by itself after 60 minutes
(`/mnt/persist/wlcp/telnet-minutes`, if present, may hold 1..720; read only) by a background timer that checks every 20 s that the marker
still names the same pid; nothing persistent. Still open: port 49152 is bound on every interface (the packet filter elsewhere was
not checked), a session accepted between the scan and the kill is not seen, a missing `kill` executable on MMX is worked around with
`ksh -c kill`, and that a background timer survives the end of the GEM script is not car-tested. "Delete all WL logs" leaves the service and its three files alone while it is on. "Check card and unit" and
"WL status" say whether it is on.

Security: while it is on, anyone connected to the hotspot who knows the unit's root password gets a root shell. Switch it off when
you are done, and do not leave the hotspot on in a place where others can join it.

Not fully tested in a car. Still to confirm: (1) the unit lets a second `inetd` instance run next to the stock one (no lock,
no exclusive resource); (2) its `inetd` accepts the numeric port `49152` in the service field (otherwise the button reports
`TELNET_WIFI_NOT_LISTENING` and stops what it started); (3) the telnet line and the telnetd binary are where the card looks:
the file named by the running stock `inetd` (from `pidin arg`), else `/etc/inetd.conf` and a few other paths, the telnetd path
in field 6 of that line; (4) `pidin arg` shows the config path as an argument of our `inetd`, and `on -f mmx kill PID` works.

## Logs

The SD card is read-only in the head unit's menu (GEM) on MU1161 (earlier diagnostics: "Can't remount ... Read-only file
system", also through `on -f mmx`); it is writable only in the software update mode the M.I.B. autorun chain uses
(`Swdlautorun.txt` -> update mode -> `finalScript.sh` -> `Launcher/stuff.sh`). So the menu only saves logs ON the unit, and the
service card in mode `logs` copies them to `WLCP_LOGS/` on the card (read-only on the unit, never overwrites a card file, result
file last). The logs are in `/mnt/ota/wlcp/logs` and survive the restart that enters update mode: the service card copies
them directly (`logs-<name>.txt`).
Alternatively read everything over the USB-Ethernet telnet connection to the unit, without any card.

## Open questions

Most of what this document says about the unit was first checked on the host and has since run in a car. What is still open:

* **MFi bus lock.** Whether a second `DCMD_LOCK` on `/dev/i2c8` waits or fails, whether the lock is released when a holder is
  killed, and whether the chip survives an interleaved sequence from the factory `mm-ipod` (see "MFi bus lock" above). Until
  then: no `/auth-setup` of airplayd while an iPhone is on the cable.
* **Unit tools.** The scripts assume `df -k` prints the free space in the column before the one ending in `%`, `ls -ln` prints
  the size in field 5, `sha1sum` is in `/usr/bin` on RCC, `awk` is gawk 3.1.5, and `sleep` accepts whole seconds. If a tool
  differs the actions refuse to write, which blocks them but cannot hurt the unit.
* **Service cards.** The rescue and logs cards use M.I.B.'s autorun chain (update mode is another boot, so `/ramdisk` of the
  normal run is gone); how they behave on every unit is not established.
* **bthook details.** Layouts and call details of the MU1161 `btstack` come from static reading (see `bthook/README.md`); the
  CarPlay SDP record content (UUID `EC884348-CD41-40A2-9727-575D50BF1FD3`) is from public wireless CarPlay work, not from a
  capture. The hand written ARM tail-jump thunk for the variadic `logCV` is verified by disassembly (`check_thunk.py`) and by
  the cars that ran it; the host tests use a C stand-in. If the real functions cannot be resolved the library stays passive
  or ends the process once (`_exit(70)`); the launcher then restarts btstack, the crash guard finds `bt-pending`, writes
  `bt-off` and runs the factory btstack, so at most one such death per boot, never a loop.
* **Wrapper and launcher.** That the launcher accepts the up to 3 s the wrapper waits for the guard's wlcpd, and that btstack
  has the rights to read the 644 config.
* **Telnet on Wi-Fi.** That the auto-off timer (a background subshell of the GEM script) survives the end of the button
  script, that the unit lets a second `inetd` run, that its `inetd` accepts the numeric port, and that the session kill names
  the right pids (`tel_descendants` reads `pidin family`; no name check is done before the kill). Use it attended and press
  "off" when done. Port 49152 is bound on every interface; the packet filter elsewhere was not checked.
* **Firewall watcher.** The factory connectionmanager reloads one of the `pf` base files whenever the WLAN state changes, which
  drops our rules; the watcher of the guard (`bt/wlcp-fw.sh`) re-applies them every 3 s (at most 20 applies per boot, see
  "Automatic firewall"). Open: whether 3 s is always soon enough for a phone that joins and connects at once (it retries),
  and that a hanging `pfctl` cannot stall the watcher (it has no watchdog of its own). The six rules and their ports
  (`unit/wlcp-fw-defs.inc.sh`, `airplayd/IPC.md` "Ports") are the one static list the card builder checks the receiver's config
  against; whether the phone also sends its own timing requests (airplayd answers them) is not known.
* **Hotspot switched off.** `uap0` can be UP and RUNNING with its address while "WLAN hotspot" is off in the car's menu, so the
  interface flags prove nothing; "WL status" shows the station count and a hint, and wlcpd warns when no station joins within
  30 s after the Wi-Fi reply.
* `logs-clear` never deletes the wrapper's state (`bt-count`, `bt-last`, `bt-pending`, `bt-off`), and `/mnt/app` stays mounted
  read-write after a write action.

## License

GPL-3.0-or-later, see `LICENSE`; every source file carries an SPDX header.

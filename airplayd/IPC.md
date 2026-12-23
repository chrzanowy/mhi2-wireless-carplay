# airplayd: local interfaces

What other processes on the unit (the HMI package `wl`, test tools, diagnostics) exchange with `airplayd`, and, first, the ports
the phone reaches on the hotspot. Everything after that table is loopback or a RAM file; nothing there is reachable from the
phone's network.

## Ports the phone reaches (hotspot firewall)

airplayd binds them only on the hotspot address (the IPv4 address of `listen_if`, `uap0`; never the wildcard 0.0.0.0) and only
while no wired iPhone has the unit (section "Receiver state"). It binds exactly these configured ports (`airplayd.conf.example`); 0 (any free port) is refused unless
`allow_ephemeral_ports = yes` (host tests only; the card builder refuses it). The card's hotspot firewall (`card/wlcp.sh.in`
`FW_TCP` / `FW_UDP`, loaded by `fw-open` and put back by fw-watch) opens TCP 5000 5001 6030 6031 7001 and UDP 5353 6020 7010
7070-7075 on `uap0`, and the card builder refuses an airplayd config with a port outside that list. No two TCP (or two UDP)
sockets may share a port (the loopback UDP ports below included); a TCP and a UDP socket may.

| Port | Key | Protocol, direction | Purpose |
|---|---|---|---|
| 5000 | `listen_port` | TCP, phone → unit | AirPlay control channel (RTSP/HTTP: pairing, `/info`, SETUP, RECORD, `/feedback`); also the SRV port of wlcp-bonjour and wlcpd's 0x4301 port |
| 5001 | `event_port` | TCP, phone → unit | event channel (opened by the session SETUP; airplayd sends `POST /command` on it) |
| 6030 | `screen_port` | TCP, phone → unit | main screen, stream 110 |
| 6031 | `alt_screen_port` | TCP, phone → unit | alt screen (instrument cluster), stream 111 |
| 7001 | `data_port` | TCP, phone → unit | iAP2 data stream (stream 130, only with `feature_iap_channel`) |
| 6020 | `keepalive_port` | UDP, phone → unit | keep-alive beacons (`keepAliveLowPower`), counted only |
| 7010 | `timing_port` | UDP, both | NTP timing: airplayd sends the requests to the phone's `timingPort` (the replies come back through the state of the outgoing packet) and answers requests the phone sends here |
| 7070 / 7071 | `audio_port_base` + 0 / + 1 | UDP, phone → unit | audio stream 100 (main: telephony, Siri) data / control; the microphone uplink leaves from 7070 to the phone's `dataPort` (unit → phone) |
| 7072 / 7073 | `audio_port_base` + 2 / + 3 | UDP, phone → unit | audio stream 101 (alt: alerts, navigation prompts) data / control |
| 7074 / 7075 | `audio_port_base` + 4 / + 5 | UDP, phone → unit | audio stream 102 (buffered media) data / control |
| 5353 | (wlcp-bonjour, the unit's mdnsd) | UDP, both | mDNS: queries to 224.0.0.251 / ff02::fb and unicast; answers go out |
| phone's port | (wlcp-bonjour) | TCP, unit → phone | `_carplay-ctrl` connect (`GET /ctrl-int/1/connect`); needs no inbound rule (state of the outgoing connection) |

Unit → phone traffic (NTP requests, microphone, `_carplay-ctrl`, mDNS answers) leaves through the base rule
`pass out quick on uap0 all keep state`; the replies match that state. Only what the phone starts needs the pass rules above.

## Receiver state (the cable wins)

The factory wired receiver (dio_manager, AirTunes/210.81) listens on 5000 during a wired CarPlay session, and its other ports
overlap ours. airplayd therefore gives everything back while a wired iPhone is there (review A-K1):

- Checked every 500 ms in the loop: the wired iPhone detection of wlcpd (`wired_ipod_dev` `/dev/ipod0` exists, an `ipod-*`
  entry in `wired_fs_dir` `/fs`, a regular file in `wired_pps_dir` `/ramdisk/pps/device` holding `vendor_id::0x05ac`; an empty
  path turns that check off). The checks run in a thread of their own; the loop reads the last result.
- A wired iPhone: airplayd tears down every session (streams, decoder, video layer, loop priority, ring owner, audio, HMI session
  file: as at a TEARDOWN), closes every control connection and the control listener, and binds nothing phone-facing until no
  wired iPhone was seen for `wired_quiet_s` (6 s). The loopback ports (`ctl_port`, `hmi_nudge_port`)
  stay: they are ours, not the factory receiver's.
- Without a cable it binds the control listener on the current IPv4 address of `listen_if` (resolved every 500 ms; none =
  nothing bound, a new address = everything closed and bound again); session sockets bind the same address.
- Residual window: the check runs every 500 ms, so a dio_manager that binds the port within 500 ms of the iPhone appearing
  could still meet our listener on the hotspot address (a wildcard bind without SO_REUSEADDR then fails). [unverified: how
  long dio_manager takes after the cable is plugged in; the factory iAP2 authentication alone takes longer than that]

Log lines (for people; the supervisor keys the gate on the state file below): `airplayd started: port <listen_port> (listening
on <listen_if>|the configured address)` after every successful listen (at start
and after every return), and `airplayd stopped listening: <reason>` whenever the listener is closed, `<reason>` one of `wired
iPhone: device node`, `wired iPhone: /fs entry`, `wired iPhone: PPS device object`, `no address on the hotspot interface`, `daemon stops`. (A changed hotspot address rebinds without these lines.)

State file `receiver_state_path` (default `/ramdisk/wlcp/receiver-state`, empty = not written), written by airplayd with
`.new` + rename at every change (a failed write is tried again every 500 ms), removed at exit, at most 256 bytes, `key=value` lines, LF, unknown keys to be ignored:

    v=1
    state=listening|yielded|idle
    pid=<airplayd pid, decimal>
    addr=<the IPv4 address listened on; only with state=listening>
    port=<listen_port>

`listening` = the control listener is bound on the hotspot address; `yielded` = the cable wins, nothing phone-facing is bound;
`idle` = no hotspot address (or the bind failed), nothing bound. wlcp-bonjour keeps its `_airplay._tcp` registration and its
`_carplay-ctrl` connects only while the file says `listening` and the pid is alive; anything else (missing, malformed, other
state, dead pid after a SIGKILL) withdraws them (bonjour/README.md, `receiver_state_path`).

The supervisor (unit/wlcp-guard.sh) keys the 0x4301 gate file `/ramdisk/wlcp/receiver-ready` on the same file, every round
(1 s) for the whole run (review A-R3): the gate exists exactly while `state=listening`, `pid=` is the airplayd it started and
that pid is alive. A hotspot that comes up late opens it then; `yielded` (the cable wins) or `idle` removes it at once.

## Heartbeat

airplayd rewrites `heartbeat_path` (default `/ramdisk/wlcp/airplayd.hb`, `.new` + rename, empty = off) every 2 s from its main
loop with a counter (`<n>` LF; removed at exit). The supervisor restarts airplayd (SIGTERM, SIGKILL after 5 s) when the counter
has not moved for 15 rounds (30 after a start); that end counts towards its crash latch like any other (review A-K2).

## Bluetooth phone record (pairing window)

Every hotspot client knows the setup code 3939, so pair-setup alone does not say which phone may use the receiver (reviews
A-W4, B-W3). New pairings are bound to the phone wlcpd authenticated over Bluetooth/iAP2. wlcpd writes the file `bt_phone_path`
(default `/ramdisk/wlcp/bt-phone`; wlcpd/wlcp_btphone.h): one line, atomically (`.tmp` + rename), at iAP2 authentication
success, again when 0x4E0E arrives, at the first Wi-Fi reply, when the phone's hotspot station is known, and every 5 s while
the Bluetooth link is up (mode 0600):

    v=1 bt=<AA:BB:CC:DD:EE:FF or -> id=<the 0x4E0E identifier or -> ts_ms=<CLOCK_MONOTONIC ms>[ wifi_ts_ms=<ms>][ mac=<aa:bb:..>]

`wifi_ts_ms` is the time of the first Wi-Fi reply (0x5703) on this Bluetooth link and stays fixed for the link; `mac` is the
hotspot MAC of the station that joined after that reply: wlcpd's join watch reads `uaputl sta_list` (every
`wifi_chan_poll_ms`, 2 s, for `wifi_join_watch_ms`) and adds it only when the count rose by exactly one and exactly one MAC
is new against the list at the reply (otherwise one log line and no `mac=`). The MAC is kept in memory and in this file only,
never logged (also registered with the log scrubber).

airplayd (src/guard.c) reads `key=value` tokens separated by blanks or line ends (at most 512 bytes, unknown keys ignored, `-` =
unknown), also accepts `t=` for `ts_ms=` and an optional `ip=<the phone's IPv4 on the hotspot>`.

pair-setup M1 is answered only when the record parses with `v=1` and a time, has `wifi_ts_ms` with `now - wifi_ts_ms <=
pair_window_s` (120 s, not in the future: the window opens once per Bluetooth handover and does NOT stay open while the link
lives; the refreshed `ts_ms` does not extend it), that handover was not used by an earlier successful pair-setup, and the peer
is the phone: with `ip=` the connection's address must equal it; else with `mac=` the MAC of the connection's address in the
ARP table (routing sysctl NET_RT_FLAGS/RTF_LLINFO, the same code on the host and on QNX 6.5 io-pkt; the host tests replace the
lookup) must equal it (no ARP entry = refused); with neither (two stations joined at once, or the pair-setup came before the
join watch saw the station) any hotspot client within the window. A refusal is the pairing reply State 2 + Error Unavailable
(6), the connection is closed and one line is logged (`pair-setup from x.x.x.N refused: <reason>`).
Pair-verify of a stored phone needs no record (its long-term key proves it). An empty `bt_phone_path` switches the binding
off; the configuration accepts that only with `test_hooks` (host tests).

Further limits of the guard, all per peer address (review B-R2: a client with the Wi-Fi password cannot lock out the phone):
pair-setup M1 3 per address per 10 s, pair-verify M1 6; after a failed step that address waits 2, 4, 8 .. 60 s (Error Backoff
with RetryDelay) and the connection is closed. Failures of one address never hold another. Over all addresses only a high
safety ceiling stays (pair-setup 12, pair-verify 40 per 10 s); a known peer (an address that paired or verified in this run;
kept in the 16-entry table, new addresses push out unknown ones first) is never held by the pair-verify ceiling. A connection
not verified within `preverify_timeout_s` (10 s) is closed. `/auth-setup` is answered only after pair-verify, once per
connection, at most once per `auth_setup_gap_s` (5 s) per peer address (review B N-R7; else 503); the certificate is read from
the chip once, ahead of the first phone while the receiver listens with no connection (`mfi_cert_prefetch`, default yes; the
signature itself depends on the phone's key and is always asked for at `/auth-setup`). A stored phone identifier never gets a new key and a full peer table (16) refuses new phones; nobody is
pushed out.

## Audio packets: sequence number and nonce counter

The relay (audio/src/relay.h) drops replays by the authenticated nonce counter (window of 256), always. Whether the phone also
raises the RTP sequence number by exactly one per packet together with the counter is NOT verified against a real iPhone
(review B-R4): `audio_strict_seq = no` (default) only counts a packet whose sequence number does not follow the counter, keeps
it and follows the new offset; one line `audio: stream N: K RTP sequence number(s) did not follow the nonce counter` at most
once per second. `yes` drops such packets (relearned after 8 agreeing ones). To be checked in the car (visit 3, first stream
with audio): if that line never appears in a long session, `yes` can be considered; if it appears, `no` must stay.

## After the end of airplayd

- SIGTERM / SIGINT: the loop ends; sessions are torn down (decoder closed, video layer hidden, `dmdt` context restored when it
  was switched, ring owner given back, nvaudio connections closed, at most 500 ms per libnvaudio thread); the three media
  threads are stopped in parallel under one deadline of 2.5 s (inside the supervisor's 5 s from SIGTERM to SIGKILL); a thread
  that does not end is left running with everything it uses (logged: `media: <name> thread did not end within 2500 ms at exit:
  left running, its objects not freed`), the display context is then restored from the loop (`video nvss: display context
  restored from the main loop`). The session, receiver state and pid files are removed. Exit status 0.
- A stuck media thread (stage 2, section "Media threads"): the same, started by airplayd itself; the receiver state file says
  `idle` before the threads are stopped and is removed at the end; exit status 4 (`E_STUCK`). The supervisor counts it like any
  other end (restart with backoff, latched after 5 ends in 10 minutes). Exit statuses: 0 stopped by a signal, 1 usage, 2
  configuration (`E_CONFIG`), 3 runtime start failure (`E_RUNTIME`), 4 media thread stuck (`E_STUCK`).
- SIGKILL / a crash: nothing of ours runs. The kernel closes our sockets (the ports are free at once; connections the phone
  had are reset) and ends our threads, so the raised priorities go with them. The receiver state file stays with a dead pid:
  wlcp-bonjour withdraws its advertisement on the pid check. The session file stays until the HMI's own staleness check
  (hmi/DESIGN.md). The ring owner file keeps our dead pid: the ring contract
  (cluster/vendor/pmcp-contract/pmcp_most_contract.h) treats an owner whose pid is dead (kill(pid, 0) = ESRCH) as free, so the
  next producer takes it at once. The NvSS video layer: [unverified] whether the driver hides layer 59 when its owner
  process dies; it may keep showing the last frame until the next NvSSVideoOpen of that layer. The supervisor (wlcp-guard,
  unit/) should run a restore helper after any end other than SIGTERM (review A-W1, open there).

## Local ports and files

| Port / path | Direction | Purpose |
|---|---|---|
| TCP `listen_port` (5000) | phone → airplayd | AirPlay control channel (not local; table above) |
| UDP `127.0.0.1:57343` (`hmi_nudge_port`) | `wl` → daemons | HMI wake-up `WLHMI 1 <seq> <req> <id>`, defined in `hmi/DESIGN.md`; airplayd reads the request file at once |
| UDP `127.0.0.1:57344` (`ctl_port`) | `wl`, tests → airplayd | command port, this document; every datagram is answered |
| UDP `127.0.0.1:57345` (`hmi_audio_port`) | airplayd → `wl` | audio source wants and ducking, sections "Audio source" and "Ducking"; `wl` binds it, airplayd sends from an unbound loopback socket |
| TCP `127.0.0.1:57343` (`iap2_session_port`) | airplayd → wlcpd | in-session iAP2 link, section "In-session iAP2 link"; wlcpd listens, airplayd connects (only with `iap2_session = yes`). TCP, so it does not clash with the UDP `hmi_nudge_port` of the same number |
| `/ramdisk/wlcp/hmi/session` (`hmi_session_path`) | airplayd → `wl`, wlcpd | session file, `hmi/DESIGN.md`; wlcpd reads it while a Bluetooth link waits in HANDOVER (below) |
| `/ramdisk/wlcp/hmi/request` (`hmi_request_path`) | `wl` → airplayd | connect / disconnect request, `hmi/DESIGN.md` |
| `/ramdisk/wlcp/hmi-hint` (`hmi_hint_path`) | supervisor → airplayd | hint file, section "Hint file"; airplayd carries `hotspot=want` into the session file |
| `/ramdisk/wlcp/peer-seen` (`peer_seen_path`) | airplayd → wlcpd | which pairing a phone uses, section "Settings app files" |
| `/ramdisk/wlcp/policy` (`policy_path`) | wlcpd → airplayd | the one phone allowed, section "Settings app files" |
| `/mnt/persist/wlcp/phones` (`phones_path`) | wlcpd → airplayd | wlcpd's map Bluetooth address → pairing, read at a session SETUP |
| `/mnt/persist/wlcp/forget.pending` (`forget_pending_path`) | wlcpd → airplayd | pairings to remove at the next start |
| `/ramdisk/wlcp/airplayd.err` (`err_path`) | airplayd → wlcpd | the last error for the settings app |
| `/mnt/persist/pmcp/AID_SCALE_CP` (`aid_scale_path`) | CP settings page → airplayd | AID map scale, section "AID map scale"; read once at start, never written |

57343, 57344 and 57345 are the ports of our own range; the configuration refuses a `ctl_port` equal to `hmi_nudge_port` or
`listen_port`, and a `hmi_audio_port` equal to any of the three. Datagrams from any address other than 127.0.0.1 are ignored on both ports.

## Session file (what airplayd writes)

The keys of `hmi/DESIGN.md` (`v=1`, `id`, `state=offered|up`, `name`, `bt`), one per line, `.new` + rename, at most 1024 bytes:

- `offered` after the phone's session SETUP on a verified control connection (that is when its name and address are known),
  `up` after RECORD; a new SETUP gets a new `id`.
- `bt` is the phone's `deviceID` from the session SETUP when it is a 12-hex-digit address, else its `macAddress`, else empty (the
  HMI then ignores the file). [unverified: which address a real iPhone sends there]
- Rewritten every `hmi_refresh_ms` (default 2000, at most 5000); removed at the session TEARDOWN, when the control connection ends
  and when airplayd exits.
- wlcpd reads it too (its `airplay_session_path`, every 500 ms while a Bluetooth link waits in HANDOVER after 0x4301): a session
  seen `offered` that is gone without having been `up` (no RECORD) makes wlcpd send CarPlayStartSession again
  `start_resend_on_session_end_ms` later (README, wlcpd). So the file must keep being removed when a session ends, and `up` must
  stay tied to RECORD; the hint-only file (no `id`, no `state`) counts as no session. A phone that leaves between SETUP and RECORD
  often closes nothing we can see (car 2026-12-17: its Wi-Fi address went away); such a session ends `gone_after_events_s` (3)
  after the phone closed the event channel, and, only when `setup_gone_miss` is set (default 0 = off), after `setup_gone_s` (4)
  with nothing from the phone and `setup_gone_miss` timing requests unanswered in a row once it answered at least one, instead of
  at the TCP level, so the file goes early. On the observed 2026-12-17 trace the setup rule would have gained ~1.5 s; it is off by
  default since the dnsmasq fix of wlcp-guard (dhcp-authoritative) removes the main trigger.
- Extra keys: `route=b` (always: airplayd is route B's receiver; the HMI package registers its stand-in `DSICarplay` only then),
  and the phone's modes from `modesChanged`, `screen=`, `audio=`, `call=`, `turns=` with `phone`, `car`, `none` or `?` (not reported
  yet), and `speech=none|speaking|recognizing|?`. The HMI package turns them into `updateMode` (hmi/DESIGN.md, "Phase 2").
  `hotspot=want` while the supervisor's hint file asks for it (section "Hint file"). `modereq=prio` in every session file: the
  `modes` command takes the priority word (section "Command port"); the HMI package sends it, and echoes the phone's answer to
  a screen take, only when it sees this key (an older airplayd would refuse the 4-word command).

## Hint file

airplayd owns the session file, so a supervisor script that wants the HMI to switch the hotspot on does not write it; it
writes `hmi_hint_path` (default `/ramdisk/wlcp/hmi-hint`, empty = off) and airplayd carries the hint over:

- At most 256 bytes (a larger file is ignored), lines `key=value`, CR/LF or LF. Only `hotspot=want` is taken; any other line is
  ignored and logged once at debug level (again only after the file was gone). Write it with `.new` + rename.
- airplayd reads it at every write of the session file (each change and every `hmi_refresh_ms`) and, without a session, every
  `hmi_refresh_ms` (and at start).
- With a session: the session file gets the line `hotspot=want`; it disappears at the first refresh after the hint is gone.
- Without a session: airplayd writes a file that is no session at `hmi_session_path`, exactly `v=1` and `hotspot=want`
  (hmi/DESIGN.md honours `hotspot=want` in such a file), `.new` + rename, rewritten every `hmi_refresh_ms` so that it stays
  fresh for the HMI. It is removed when the hint goes away and when airplayd exits; a session replaces it, and when the session
  ends it comes back at once while the hint is there.
- Changes are logged (`hmi: hint hotspot=want set: passed on to the HMI`, `hmi: hint hotspot=want gone`).

Requests (`req=connect|disconnect`) are acted on only for the current `id`; the `(hmi, seq)` pair present when airplayd starts
counts as already seen. `connect` sends `requestUI` to the phone. `disconnect` ends the session (the streams are torn down as at a
TEARDOWN) and closes the control connection; connections from that phone are then refused for `hmi_disconnect_hold_s`
(default 30 s) so that it does not come straight back. [unverified: what the phone does during the hold]

## Command port

One command per datagram: ASCII words separated by spaces, an optional `WC ` prefix, an optional trailing CR/LF, at most 255 bytes.
The answer is one datagram back to the sender: `ok`, `err <reason>` (`err no session`, `err queue`, `err usage: ...`,
`err ... device off`, `err unknown command`), or the status line. A command for the phone goes to the newest active session; it
is queued when the phone has not connected the event channel yet (`err queue` when that queue is full).

Coordinates are pixels of the main display as announced in `/info` (`main_width` × `main_height`, 1264 × 640 by default; the touch
descriptor's logical maximum is the width and the height); values outside are clamped to 0..width and 0..height.

| Command | Sent to the phone |
|---|---|
| `touch down X Y` | touch report (contact 0, tip 1, X, Y) |
| `touch move X Y` | touch report with the new place (only while down, else `err touch not down`) |
| `touch up [X Y]` | touch report with tip 0 at the last (or the given) place |
| `knob rotate N` | knob report with wheel N (-127..127, not 0), then a report with 0 |
| `knob nudge DX DY` | knob report with X/Y (-127..127), then 0 |
| `knob press` | knob select down, then up |
| `knob down` / `knob up` | knob select held / released (one report each) |
| `button play` `pause` `playpause` `next` `prev` `nav` | media report with the index (1, 2, 3, 4, 5, 6), then 0 |
| `button hook` `flash` `drop` `mute` | telephony report with the index (1, 2, 3, 4), then 0 |
| `button home` / `button back` | knob report with AC Home / AC Back, then 0 |
| `button siri` | `requestSiri` siriAction 2 (down) then 3 (up) |
| `siri [down\|up]` | `requestSiri` 2 and 3; or only 2 or only 3 |
| `night 0\|1` | the car's day/night: kept (also without a session: answer `ok`) for the next `/info` (`nightMode`, the displays' `uiAppearanceMode`/`mapAppearanceMode`; until the first `night` after a start, the config's `night_mode`), and with a session sent as `setNightMode` nightMode false / true (every time). When the value differs from what the phone last got on that control connection (the `/info` value, or the last change; unknown = differs), also `uiAppearanceUpdate` and `mapAppearanceUpdate` `{uuid, appearanceMode 0 light / 1 dark, appearanceSetting 1}` for every display `/info` declares (main; alt when `alt_enable`), with the uuids of `/info`: the displays declare their appearance in `/info`, and `setNightMode` alone changed nothing on the phone (car 2026-12-17). Command names and params from the stock CarPlay SDK on MIB2 (reverse-engineering notes, not yet confirmed by a phone). Log: one INFO line `night N: setNightMode + uiAppearanceUpdate/mapAppearanceUpdate ...` per change, and the phone's reply to each of these three commands by name (`events: phone answered <status> to <type> cseq <n>`, INFO for 200, WARN otherwise). `status` ends in `night=0\|1\|? aidscale=100\|90\|80` (section "AID map scale") |
| `ui [URL]`, `showui [URL]` | `requestUI` (params.url when given) |
| `keyframe [alt]` | `forceKeyFrame` for the main (or the alt) display |
| `zoom in\|out` | `changeMapZoomLevel` (zoomDirection 0 in, 1 out, from LIVI; [unverified] in the car) for the map on the alt display (CP's ZoomHook, steering-wheel zoom, issue #13); `err no map stream` without one |
| `modes screen\|audio take\|untake\|borrow\|unborrow [user\|nice]` | `changeModes` for that resource; the optional word is the HMI's transfer priority (`user` → transferPriority 500 userInitiated, `nice` → 100 niceToHave); without it a take is 100 and a borrow 500 (as before). Constraints unchanged (take: take/borrow/unborrow 100; borrow: unborrow 500) |
| `hid touch\|knob\|media\|telephony HEX` | `hidSendReport` with these report bytes (diagnostics) |
| `status` | nothing; the answer is `session=none\|offered\|up screen=.. audio=.. speech=.. call=.. turns=.. video=off\|waiting\|open\|busy cluster=off\|idle\|active\|busy\|preempted audio=<stream types or none> mic=on\|off hmiaudio=<wants or none>/<granted> hmi=started\|stopped duck=soft\|factory\|off ducked=on\|off duckpath=soft\|factory\|none` (`duck` = the mode in force, `ducked` = a duck in force now, `duckpath` = the path the last duck took, section "Ducking") |
| `audio granted KIND [SEQ]` | nothing (from `wl`, accepted without a session): the HMI's audio grant, KIND `media`, `alert`, `phone`, `speech` or `none`; logged, in `status` |
| `audio want KIND on\|off` | nothing (tests, diagnostics): a want added to those of the streams, sent to `wl` like them |
| `hmi start W H` / `hmi stop` | nothing (from `wl`, accepted without a session): the HMI called `startService` on the stand-in (its canvas W × H) / the stand-in was withdrawn; logged, in `status` |
| `stats` | nothing; the counters go to the log |
| `forget all` | nothing (from wlcpd, accepted without a session): every pairing is removed (delete-all or Bluetooth factory reset in the car); answer `ok` (also when none was stored), `err peers file not written`, `err forget not available` |
| `forget PEER` | nothing (from wlcpd, accepted without a session; section "Settings app files"): the pairing PEER (lower-case hex of its identifier, as in the peers file) is removed; answer `ok`, `err not found`, `err peers file not written`, `err usage: ...` |

Reports (`hidSendReport`, `uuid` in lower-case hex, `hidReport` = the bytes) follow the descriptors of `src/info.c`, with
the layout of `src/hid.h`: touch `2a2a2a2a` 12 bytes (two contacts of id, tip, X LE16, Y LE16), knob `2a2a2a2b` 4 bytes
(buttons: select, AC Home, AC Back; X, Y, wheel signed), media `2a2a2a2c` 1 byte, telephony `2a2a2a2d` 1 byte. A device turned off
in the configuration (`hid_touch`, `hid_knob`, `hid_media`, `hid_telephony` = no) is not in `/info`, and its commands are refused.

Only the first word of a command and the answer are logged: touch and knob commands at debug level (a moving finger would flood
the capped log), the rest at info level.

## Settings app files (hmi/APP-DESIGN.md, phase A)

airplayd's part of the settings app. Every file: `key=value` lines, LF, first line `v=1`, unknown keys ignored, written `.new` +
rename; an empty path in the configuration switches that part off. Identifiers and names never go into the log.

- **peer-seen** (D1, `peer_seen_path`, mode 0600): written at each session SETUP (no `streams` array) on a verified control
  connection, at most 512 bytes:

      v=1
      peer=<lower-case hex of the phone's pairing identifier, as in the peers file>
      bt=<AA:BB:CC:DD:EE:FF>|-
      name=<the SETUP name, percent-encoded outside [A-Za-z0-9._~-]>|-
      ts_ms=<CLOCK_MONOTONIC ms>

  `bt` is never a guess: the Bluetooth phone record when its Wi-Fi handover lies within `pair_window_s` and it is bound to this
  connection (`ip=` equal, or `mac=` equal to the connection's ARP entry), else the SETUP's `deviceID` when that is an address,
  else `-`. wlcpd maps it only to a phone it knows from its own Bluetooth link, and only while that phone has a link or when the
  same mapping comes twice (addresses compared in either byte order).
- **policy** (D3, `policy_path`, written by wlcpd only while one phone is allowed, i.e. `phones=default` and the factory default
  phone was seen on wlcpd's own Bluetooth link; removed at wlcpd's exit and by the guard while wlcpd does not run): `v=1` and
  `allow=<AA:BB:CC:DD:EE:FF>` (`allow=all` is read as every phone). At a session SETUP the phone passes when the allowed address,
  in either byte order, is among what is known of it: the bound record (as above), the SETUP's `deviceID`, and every `pN.bt` of
  wlcpd's phones file (`phones_path`) whose `pN.peer` is this pairing. Nothing known of the phone: it passes (fail open; one INFO
  line `SETUP from x.x.x.N allowed: no Bluetooth address known of the phone, the setting Phones not applied`, at most one a
  minute with the number held back). Otherwise: `403`, the connection is closed after the reply, the refusal counts as a failure
  of that address for the pair-verify backoff (as a failed pair-verify), error `E_POLICY`, and one log line `SETUP from x.x.x.N
  refused: not the phone the setting Phones allows (...)`, at most one a minute with the number refused since. No file,
  `allow=all`, or a damaged file (logged): every phone. Stream SETUPs and sessions already running are never refused.
- **forget** (D2): the command `forget PEER` on the command port removes the pairing from the table and rewrites the peers file
  (a temporary file, fsync, rename, as every write of it); the last pairing leaves an **empty** peers file, never a deleted one
  (the supervisor restores only a missing peers file from `peers.bak`). Every control connection verified with that pairing is closed in the same loop round.
  `pi`, `pk.hex` and `ltsk` are never touched. A peers file that cannot be rewritten leaves the table as it was (`err peers file
  not written`). `forget_pending_path` (`v=1`, one `peer=<hex>` line per pairing, each
  followed by `bt=<AA:BB:CC:DD:EE:FF>` lines for the phones that named it; at most 1024 bytes) is written by wlcpd while airplayd
  does not run (judged by airplayd's pid file and kill 0); wlcpd takes a pairing out again when one of its phones or the pairing
  itself is seen again. At start, before anything listens, airplayd first applies a leftover `forget.pending.work` (a start that
  stopped mid-apply), but keeps every pairing that wlcpd's phones file names again in a `pN.peer`, or whose `bt=` phones it names
  in a `pN.bt` (either byte order; the phone came back; no phones file means nothing names it), and deletes the `.work`. Then
  `forget.pending` is claimed by `rename` to `forget.pending.work`, applied without re-validation (wlcpd wrote it just now) and
  the `.work` deleted. A damaged file (not starting with `v=1\n`, unreadable or over 1024 bytes) stays where it is, is not
  renamed and nothing is removed; a failed rename applies nothing. If the peers file cannot be rewritten, the `.work` is kept
  and the later step is skipped for that start. Only `peer=<hex>` lines are applied; `bt=` lines and CR line endings are
  ignored. wlcpd touches a leftover `.work` (taking out a pairing seen again) only while airplayd does not run.
  `forget all` (exactly two words; `forget ALL` and `forget all x` are usage errors) empties the table and rewrites the peers file
  once, leaving an **empty** file as for the last pairing; it ends every verified control connection and never touches `pi`,
  `pk.hex` or `ltsk`; a peers file that cannot be rewritten leaves the table as it was (`err peers file not written`). The line
  `all=1` (exactly) of `forget.pending` means the same and is applied after the `peer=` lines: at a fresh claim every pairing
  goes, for a leftover `.work` every pairing that the phones file names in a `pN.peer` line is kept (`all=0`, `all=yes` are ignored).
  While the GEM switch file `BT_DELETE_WATCH_OFF` exists in the directory of `forget_pending_path`, a `forget.pending` or
  leftover `.work` holding an `all=1` line is left as it is and nothing of it is applied (its `peer=` lines wait too); the next
  start without the switch applies it (hmi/APP-DESIGN.md 2.6, emergency stop).
  wlcpd sends it only after a confirmed delete-all or Bluetooth factory reset in the car (hmi/APP-DESIGN.md 2.6), never while a
  session runs, the cable has the unit or a phone has a Bluetooth link.
- **err file** (D4, `err_path`): the last error for the settings app, rewritten at most once a second for the same code:

      v=1
      code=E_PAIR_REFUSED|E_UNKNOWN_PEER|E_SESSION_TIMEOUT|E_POLICY
      ts_ms=<CLOCK_MONOTONIC ms>
      detail=window|failed|verify|idle|setup

  `E_PAIR_REFUSED`: pair-setup refused by the pairing window (`window`) or failed (`failed`); `E_UNKNOWN_PEER`: pair-verify named
  a pairing that is not stored (the phone knows another identity of the car); `E_SESSION_TIMEOUT`: a connection that began
  pair-verify was not verified within `preverify_timeout_s` (`verify`), or a session without RECORD went idle (`idle`);
  `E_POLICY`: a session SETUP refused by the policy. Removed at every RECORD (CarPlay runs).

## Audio source (route B)

The factory receiver asks the HMI for the audio source before it opens main audio (dio_manager: `updateMainAudioType`, then it
waits for the HMI's acknowledgement); a libnvaudio connection the HMI has not routed stays inactive (status 4). airplayd does the
same through the HMI package (`src/hmi_audio.h`):

- When stream 100 is set up, airplayd sends `WLAUDIO 1 <seq> want <kind> on` to `127.0.0.1:hmi_audio_port`, kind by its audioType
  as the factory picks the main audio type: `telephony` → `phone`, `speechRecognition` → `speech`, `alert` → `alert`, anything else
  → `media`; stream 102 → `media`; 101 (alternate audio) asks nothing, as in the factory. At the stream's teardown (and at the
  session end, and at exit) `want <kind> off`. One datagram per kind that changed; `<seq>` counts every datagram.
- Every `hmi_refresh_ms` while anything is wanted, and three times after the set became empty: `WLAUDIO 1 <seq> wants
  <kind,...|none>` (a lost datagram heals).
- `wl` answers on the command port: `audio granted <kind|none> <seq>` when the HMI answered (`responseUpdateMainAudioType`), when
  it did not answer within 5 s (`none`), in reply to every `want` datagram, and `none` when its stand-in goes away.
- Nothing waits for the grant: the streams open at once (as before); the grant is logged (`hmi audio: granted ...`, a warning
  when `none` while something is wanted) and shown in `status`. [unverified: whether the connection runs once granted]
- A main audio stream that starts while its kind is wanted already (music 102 while a voice message's 100 holds `media`) sends
  `want <kind> on` once more. `wl` asks the HMI again (`updateMainAudioType`) only while the phone's modes say it owns main
  audio (`audio=phone`; the car's own use, a traffic announcement or a call on another phone, is never interrupted): on such a
  `want <wanted kind> on` even when granted, as the factory asks before every main audio open (not within 2 s of the last
  request); while not granted, at once when main audio comes back to the phone, else 10 s after the last request, then 15, 25,
  45, 65 s (issue #11 tester 2026-12-16: music silent after a voice message; before, a kind once asked was never asked again
  while it stayed wanted).

## Ducking (navigation prompts)

When a navigation prompt starts (stream 101, alternate audio, played on the alert channel ANN3) the phone sends `POST /command`
`duckAudio` with params `durationMs` and `volume`, and `unduckAudio` (`durationMs`) when it ends. airplayd logs both
(`/command duckAudio durationMs=500 volume=-20.0 dB (level 0.100)`, `/command unduckAudio durationMs=..`) and acts on them by
`duck_mode`.

The `volume` is in dB, not a linear gain: iOS sends `durationMs = 500`, `volume = -20.0` and Apple's reference receiver ramps
the main audio to 0.1 (luka-mib2q, an Audi MHI2Q CarPlay project: its notes say iOS sends volume -20.0 dB); LIVI computes the level as
10^(volume/20) clamped to 0..1 (LIVI, github.com/f-io/LIVI, livi-cp stack/commands.rs); hypercar sends
-12.0. Until the RC after v2.2.2 airplayd clamped it as linear 0..1, so -20 became 0 and the soft duck went to its floor 0.05
(music nearly silent). airplayd reads it as the level (`hmi_audio_duck_params`, `src/hmi_audio.h`):

| `volume` from the phone | level | log `volume=` |
|---|---|---|
| < 0 | 10^(v/20) clamped to 0.05..1.0 (-20 → 0.100, -12 → 0.251, -144 or -inf → 0.05) | `-20.0 dB (level 0.100)` |
| 0 | 1.0: 0 dB means no lowering asked for (Apple's semantics: unchanged), not "no value" | `0.0 dB (level 1.000)` |
| 0 < v ≤ 1 | v as a linear level (clamped to 0.05..1.0); not what iOS sends, kept for robustness, named once per run (WARN `/command duckAudio: volume 0.250 read as linear (the phone sends dB; logged once)`) | `0.250 linear (level 0.250)` |
| > 1, not a number, absent | none: soft uses `duck_soft_level`, the factory relay sends `-` | `5.000 invalid (none)` / `(none)` |

Everything after this point (soft gain, factory datagram, logs, status) works with the level, never with the raw dB.

| `duck_mode` | what happens |
|---|---|
| `soft` (default since the RC after v2.2.2) | mixed, chosen per prompt (below): while CarPlay music plays airplayd lowers its own music and nothing goes to the HMI (connection 155 not used); otherwise (the car's own source) the prompt is relayed to the HMI as with `factory`, so the car's source is muted for it |
| `factory` | relayed to the HMI package, which calls the factory `duckAudio` / `unduckAudio` (exactly v2.2.2; on this VW the factory path pauses the music briefly, car test 2026-12-20) |
| `off` | only logged |

`duck_relay` (v2.2.2's switch) still works: `duck_relay = no` means `off` whatever `duck_mode` says; `yes` (the default) leaves
the choice to `duck_mode`. airplayd logs the mode in force at start: `ducking: soft|factory|off (...)`. A command of a session
the HMI does not follow is logged and not acted on, in every mode. `status` shows `duck=soft|factory|off ducked=on|off
duckpath=soft|factory|none` (`duckpath` = the path the last duck took, `none` before the first).

### The choice in soft mode

Why mixed: the factory relay (connection 155) is what mutes the car's own source (FM radio, USB, car Bluetooth) for a CarPlay
prompt (car test 2026-12-20: radio muted for the prompt, then back), but with CarPlay music it pauses the music briefly. A
pure soft duck would leave the radio playing at full level under the prompt (a regression against v2.2.2). So at each
`duckAudio` of the session the HMI follows, airplayd asks whether CarPlay music is what the car plays now; all three must hold:

1. a music stream of that session is set up: 102, or 100 with a media audioType (`hmi_audio_kind` = media; the same streams
   the soft gain lowers);
2. the phone's own modes (`modesChanged`) do not put main audio at the car (`audio=car` while the car's source plays);
3. the HMI's last audio grant (`audio granted media` from `wl`, its `responseUpdateMainAudioType`) is media. This is the best
   signal airplayd has for "the car gave CarPlay the main audio": `wl` drops it to `none` when main audio leaves the phone,
   when the HMI refuses or does not answer within 5 s, and when its stand-in goes away; a call (`phone`) or Siri (`speech`)
   holding main audio is not media either. (The `want media` airplayd sends is only its own request, not the car's answer.)

Yes: the soft path (below), log `duck soft (CarPlay music): ...`, no datagram. No: the factory path (as `factory`), log
`duck factory (car source): <ms> <volume|-> to the HMI (<first condition that failed>)`, then `hmi audio: duck ...`.

A prompt keeps the path it started with until it ends: a second `duckAudio` while ducked goes the same way (`(again while
ducked)`), the `unduckAudio` undoes that path only (`unduck soft over ..` or `unduck factory (car source): <ms> to the HMI`
then `hmi audio: unduck ..`), so music starting or stopping in the middle of a prompt never leaves a factory duck without
its unduck or a soft gain low. The next prompt chooses again. An `unduckAudio` with no duck in force does nothing (`unduck
over <ms> ms: no duck in force, nothing to do`; no datagram, `wl` would ignore it anyway). Safety ways back (101 teardown,
session end, shutdown/exit, `duck_soft_max_ms` after a duck without its unduck) end the duck on its own path: the gain back
to 1.0, or airplayd's own `unduck <the duck's ms>` to the HMI (`wl` also has its own 20 s timer).

### Soft path (duck_mode = soft, CarPlay music plays)

- Which audio: the music path only, i.e. stream 102 (buffered media, AAC-LC) and stream 100 when its audioType is media (not
  `telephony`, `speechRecognition` or `alert`; `hmi_audio_kind` = media). Never the prompt itself (101, ANN3), calls (TEL2) or
  Siri (ANN4). With `factory` or `off` the music path has no gain stage at all (as v2.2.2).
- `duckAudio`: the music goes to the level read from the phone's `volume` (dB, above; clamped to 0.05..1.0; absent or invalid: `duck_soft_level` percent,
  default 25) in a linear ramp over `durationMs` (clamped to 50..1000 ms; absent or 0: 250 ms). Log `duck soft (CarPlay music):
  <gain> over <ms> ms` (with `(no usable volume from the phone: duck_soft_level)` / `(again while ducked)`). A duck while ducked retargets from
  the gain the music has at that moment (no jump).
- `unduckAudio`: back to 1.0 over its `durationMs` (same clamp). Log `unduck soft over <ms> ms`.
- Safety (the music must never stay low): back to 1.0, with the duck's ramp, at the teardown of stream 101 of that session,
  at the session end, when the media side shuts down (exit), and `duck_soft_max_ms`
  (default 20000, 1000..600000) after a duck without an unduck. Log `unduck soft (safety: <reason>) over <ms> ms`. A music
  stream's teardown does not end the duck: the gain stage dies with its stream, the duck state stays, and a new stream 102
  (re-SETUP during a prompt) opens at the duck's gain and comes back with the unduck (a new one outside a duck starts at 1.0). There is no FLUSH handling in airplayd to hook
  (the phone's FLUSH changes nothing in the relay), so no flush path exists.
- The duck lines of soft mode (both paths) are limited to 8 per 10 s; the rest are counted and named in the next line
  (`(N soft duck lines left out before)`; counts still open when a duck ends for safety are named in a line of their own). At a music stream's close: `audio: stream N soft duck: <frames> frames lowered,
  gain at close <q15>/32768` (only when something was lowered).
- `duck_soft_level`, `duck_soft_max_ms` and `duck_mode` are in the tuning overlay (`tune_path`), so they can be changed without a
  card (the overlay is applied before the media start reads `duck_mode`). `duck_relay = no` (config only) still wins: `off`,
  whatever the overlay says.

Where the gain is applied and when it is heard (`src/softduck.h`): the jitter buffer holds the music for its latency (1000 ms
for 102) as packets, before decoding; the relay decodes a packet when it is due for play-out and hands the PCM, with that due
time, to the stream's sink. The gain stage sits in front of that sink (nvaudio MPL5): it changes the samples at the hand-off
from the relay to the nvaudio writer, never audio that is already queued. A change carries the main loop's time of the command
and starts at the first frame due at or after it (sample exact inside a block as it is handed over), so the 1000 ms of the jitter
buffer adds no delay to the duck. It is not sample-aligned at play-out: after the hand-off come our nvaudio sample ring
(normally near empty, at most `ring_ms`, default 500 ms) and libnvaudio's own queue (`fragments` x `fragment_frames` of the
connection, in the stream's close line). The prompt (stream 101) goes through a similar sink, so the relative alignment of music
and prompt should hold; the absolute delay is not measured.
The prompt itself is held at least `alt_audio_min_ms` (150) in its own jitter buffer before ANN3, so the music starts going
down about 100 ms or more before the prompt is heard, and the ramp (the phone's `durationMs`) ends near its start. The gain is
fixed point (Q15 per frame, int32 multiply, symmetric rounding), at most 1.0 (never louder, no clipping possible), changes by
one ramp step per frame (no click); at 1.0 with nothing pending the block passes untouched (no copy).

### Factory (duck_mode = factory)

The factory receiver passes the two commands to the HMI (DSICarplayListener `duckAudio(int durationMs, double volume)` /
`unduckAudio(int durationMs)`; the factory HMI then opens / releases its audio connection 155; it does not use the two
values). airplayd does the same through the HMI package, on the audio source port (`src/hmi_audio.h`):

- `WLAUDIO 1 <seq> duck <durationMs> <volume>`: the phone's `duckAudio` of the session the HMI follows. `durationMs` as an
  integer (clamped to 0..60000, absent 0), `volume` = the linear level read from the phone's dB (above) with three decimals
  (0.050..1.000; iOS -20 dB → `0.100`) or `-` when the phone sent none or an invalid one. The format is unchanged since
  v2.2.2 (then it was the raw value clamped to 0..1, so iOS's -20 went out as `0.000`); `wl` accepts any 0..1 value and the
  factory HMI uses neither number.
- `WLAUDIO 1 <seq> unduck <durationMs>`: the phone's `unduckAudio` (always relayed; `wl` ignores an unduck while not ducked),
  and airplayd's own while a duck is outstanding: at the teardown of stream 101 of that session, at the session end and when
  the media side shuts down or airplayd exits (then with the duck's `durationMs`).
- `<seq>` is the same counter as the `want` datagrams. Nothing is answered and nothing is repeated: `wl` undoes a duck itself
  when its stand-in goes away and 20 s after a duck without an unduck (hmi/DESIGN.md "Ducking").
- airplayd logs `hmi audio: duck|unduck ...`. Car test 2026-12-20: connection 155 pauses CarPlay music briefly on this VW
  (as wired CarPlay) and mutes the car's own radio for the prompt.
- An older `wl` ignores the two datagrams (it refuses any verb but `want` and `wants`). In `off` no duck datagram is ever sent;
  in `soft` only on the factory path (the car's own source, above).

## Screen and event connections

Each TCP stream (110 main screen, 111 alt screen, 130 iAP2 data) takes exactly one connection per SETUP, and the event channel
exactly one per pair-verify (review B-W1): their keys come from the SETUP's streamConnectionID or the pair-verify secret and
their nonces count from 0 on every connection, so a second connection would reuse (key, nonce) pairs and allow a replay. A
further connection is refused; a new SETUP (new streamConnectionID, which must be unique) gives a new key, a new control
connection with pair-verify new event keys. When the phone closes a stream connection, or it fails, the stream ends as at its
TEARDOWN (review A-W1): for 110 the decoder is released, the layer hidden and the loop priority dropped; for 111 the ring
owner is given back. [unverified: whether a real phone reconnects 110/111 without a new SETUP after a Wi-Fi drop; if it does,
the stream stays dark until the phone sets it up again]

The event channel's queue and loss (issue #11 tester 2026-12-16: touch and the AID map froze while picture and sound went on):

- Commands wait in a queue as plist bodies; the request line, headers and CSeq are written when a command is sealed, so the
  CSeq the phone sees has no gaps. Sealed bytes are never dropped (the nonces count on); commands are sealed only while fewer
  than `EV_OUT_SOFT` (16 KiB) sealed bytes wait for the socket, so on a slow channel they wait unsealed.
- A stale command gives way only to a newer one of the same kind and target: `forceKeyFrame` keeps the newest per display and
  `setNightMode` the newest, `uiAppearanceUpdate` and `mapAppearanceUpdate` the newest per display (each kind on its own); a `hidSendReport` drops an older report of the same HID device only while the reports hold more than
  `EV_DROP_PEND_MAX` (4 KiB). The newest report of each device and the newest night mode are never dropped; in a backlog over
  4 KiB an older release between two taps can go (two taps then read as a drag). Counted; one warning per connection,
  the count in the channel's end lines. `changeModes`, `requestUI`, `requestSiri` and `iAPSendMessage` are never dropped.
- Fail fast: a frame that does not open, a message that does not parse, a send error or an input overflow drop the channel
  (`events: <why>, channel dropped ...`); the phone closing it, or the socket taking none of our bytes for `events_stall_s`
  (10 s), and a second session SETUP on the same pair-verify (the phone's new connection would be refused), too. Each marks the
  channel lost (a lost channel takes no more commands): the phone cannot reopen it on the same pair-verify, so a recorded session ends
  `events_lost_end_s` (3 s) later (`control ...: the event channel is lost (<why>, <ms> ms ago) ...: session ended`) and the
  phone starts a new one. [unverified: that a real phone starts a new session at once after we close the control connection]

## In-session iAP2 link (airplayd ↔ wlcpd)

iAP2 inside the AirPlay session (clean-room report `iap2-in-airplay-20261122.md`): a second, complete iAP2 link that the
accessory starts inside the encrypted session. wlcpd runs the accessory; airplayd only carries the bytes (`src/iaps.h`).
Off unless `iap2_session = yes` (the card switches it on with an overlay).

- Transport: wlcpd listens on TCP `127.0.0.1:iap2_session_port` (57343; wlcpd's `session_port` is 0 = off by default, the card
  overlay sets it to 57343 together with `iap2_session = yes` here). One connection = one in-session iAP2 link. Raw iAP2
  link bytes in both directions, no framing of our own. wlcpd (the accessory) sends DETECT and its SYN as soon as the connection
  is up; airplayd never makes up iAP2 bytes itself.
- When: for the active session (newest verified control connection with a session) once it has had RECORD **and** its event
  channel is connected and keyed, in either order. airplayd connects non-blocking; refused or not done within 2 s = retried
  every 2 s while that session lives (logged once per session). One link at a time.
- Closed by airplayd when the session ends (TEARDOWN, control connection closed, phone gone, HMI disconnect, cable, daemon
  stop), when its event channel closes, or when another session becomes active. A new session gets a new connection. Every
  closed session (active or not) drops the phone bytes kept for it, so a later session in the same control connection slot
  never inherits them. The link closing mid-session (wlcpd closed it, read/write error, stall): airplayd connects again 2 s
  later (a new link, wlcpd starts with DETECT again); every further link in a row that ends within 60 s of connecting doubles
  the wait (4, 8, 16 s, at most 30 s; logged once per session), a link that lived longer resets it to 2 s.
- wlcpd → phone: the byte stream is split into link packets: DETECT = exactly `FF 55 02 00 EE 10`; a link packet = `FF 5A`,
  total length u16 big endian (header + payload + payload checksum, 9 or 11..65535), control, seq, ack, session id, header
  checksum (the 9 header bytes sum to 0 mod 256). The payload checksum is not checked (the phone does). Anything else is dropped
  byte by byte up to the next `FF 55` / `FF 5A` that parses (counted as resyncs and bytes). Each packet goes to the phone as one
  `POST /command` on the event channel with bplist `{type: "iAPSendMessage", params: {data: <packet>}}`; airplayd never waits
  for the reply of the previous one, every reply is read and discarded by the event channel reader (a non-200 reply to an
  iAPSendMessage is counted: the first one logged, then one summary line at most every 30 s and when the link closes; other
  commands' non-200 replies are logged each as before). Back-pressure: while the event queue has no room, airplayd stops
  reading the socket (at most about 68 KB wait in airplayd); if no packet could be queued for 10 s the link is closed ("event
  channel cannot keep up") and opened again 2 s later (see the back-off above). Fairness: 8 KB of the queue stay reserved for
  HID, keyframes and modes, and the iAP requests not yet sealed for the channel hold at most 16 KB, or one request of any size
  (up to a 65 535-byte packet) when none waits: a small command waits behind at most that much iAP data.
- phone → wlcpd: every control-channel `/command` `iAPSendMessage` with a non-empty `params.data` of that session is written to
  the socket as it is (answered 200 at once; empty or missing data is a no-op, also 200). Up to 256 KB may wait for wlcpd to
  read; more closes the link ("wlcpd does not read"). Before the first link of a session is connected up to 64 KB are kept
  for the session and written first once it connects; beyond that the bytes are dropped (logged once). A closed link drops
  what was waiting, and while airplayd reconnects after a link of that session was up, the phone's bytes belong to the dead
  link: they are dropped and counted, never written into the next one.
- Not used: `iAPChannel` is never put in `enabledFeatures`; a stream 130 SETUP is answered and its bytes only counted, as before.
- Log lines (counts only, never payload bytes): `iAP2 session link on: wlcpd on TCP port <p>, ...` at start;
  `iAP2 session link: wlcpd not reachable on port <p> (errno <e>), retried every 2 s while the session lives`;
  `iAP2 session link connected to wlcpd (port <p>, link <n>, <b> phone bytes waiting)`;
  `iAP2 session link closed (<reason>): to phone <n> packets / <b> bytes, from phone <n> messages / <b> bytes, <r> resyncs
  (<g> bytes dropped), <d> phone bytes dropped`, `<reason>` one of `session ended`, `event channel closed`, `another session is
  active`, `wlcpd closed the connection`, `read from wlcpd failed`, `write to wlcpd failed`, `wlcpd does not read`, `event
  channel cannot keep up`, `event channel not usable`, `daemon stops`; `iAP2 session link: not connected, <n> phone bytes
  dropped (<k> kept)`; `iAP2 session link: the event channel took no packet for 10 s`; `iAP2 session link: <m> phone
  messages / <b> bytes for the link that ended were dropped while reconnecting` (at the next connect); `iAP2 session link: <n>
  links in a row ended within 60 s, the next connect waits longer (<s> s, doubled up to 30 s; logged once per session)`;
  `events: phone answered <status> to iAPSendMessage cseq <n> (more such replies are summed up, at most one line per 30 s)`,
  `events: <n> more non-200 replies to iAPSendMessage (last status <s>), <t> in all on this channel`.

## Media threads

Not an interface; listed because the log lines and the exit status are seen from outside (`src/media.h`, `src/mworker.h`).

- Threads: the `poll()` loop (control, pairing, events and touch, HMI, iAP2 link, heartbeat, presence, the command ports, and the
  receive of the two TCP screen streams), video (110: decrypt, records, H.264, every libKD / NvSS / dmdt call), cluster (111
  into the AID ring, owner idle / retake timers) and audio (reads the UDP data sockets of 100/101/102 itself through a dup:
  decrypt, jitter buffer, decode, the sink; microphone pacing and send). Each media thread has an explicit stack
  (`thread_stack_kb`, default 256, 64..4096) and blocks every signal.
- Queues: the screen bytes go to their thread through a bounded queue (`video_queue_kb` 512, 128..16384; `cluster_queue_kb` 128,
  32..4096). A full queue stops the loop reading that socket until the thread brought it below 3/4: TCP holds the phone back,
  nothing is dropped there. Queued data older than `queue_max_age_ms` (250, 0 = off) is still parsed and decrypted (the record
  stream must stay in step), but its pictures are dropped (video: counted as `stale` in the stream-end line and the statistics,
  one log line per stream `video: queued screen data older than N ms: its pictures dropped, waiting for a keyframe`; cluster:
  `stale` in the statistics) and a keyframe is requested through the wait-for-IDR logic (rate limit `keyframe_min_ms`).
- Timers: a thread's tick also runs between two queued items once it is due; the video thread ticks every 20 ms while dmdt calls
  wait in the backend's queue.
- Audio close: a TEARDOWN never waits for the audio thread. The thread closes its dup of the stream's socket first, then (once
  its queue is empty) decoder, sink and microphone (a libnvaudio close may take up to 500 ms). The UDP ports are fixed
  (`audio_port_base`): only a new SETUP of the same stream type waits, at most 300 ms, until that socket is closed
  (`audio: SETUP of stream N: the audio thread has not closed the previous stream's socket within 300 ms (the fixed port may not
  bind)` when it does not). The audio thread's packet / byte counts are added to the stream's own (the `stats` lines and the
  `stream N (...) closed:` line).
- Stuck, stage 1: a step longer than `thread_stuck_s` (5, 2..60): `media: <name> thread stuck for <ms> ms in one step: <n>
  session(s) ended, new <name> streams refused, the receiver goes on; it restarts if that step has not ended <s> s from now`.
  The sessions with streams on that path are ended (their control connections closed); a new SETUP of that stream type is
  answered 503 at once (`SETUP of stream N refused (503): the <name> thread is stuck, not queued behind it`). The flag clears
  only when the busy stamp of the stuck step changed (`media: <name> thread moves again ...`), not merely because the thread
  looks idle. `ctl status` shows `video=stuck` / `cluster=stuck`.
- Stuck, stage 2: the same step still runs `thread_stuck_exit_s` (10, 1..300) after stage 1, or a new SETUP needed the stuck
  path: `media: <name> thread still stuck (...): airplayd stops (exit status 4), the supervisor restarts it`, then the QNX
  caveat `a thread blocked in a call to a hung resource manager (REPLY-blocked) may keep the process alive after exit; the
  supervisor's SIGKILL and stuck-pid handling cover that`. The loop ends, the receiver state goes to `idle`, the threads are
  stopped as at SIGTERM (2.5 s in all), `airplayd exits with status 4 (media thread stuck): the supervisor restarts it`.
- Yield: when the cable wins, the sessions are closed and the loop waits at most 500 ms for the threads to give back decoder, ring
  owner and audio before it writes `state=yielded` (`media: decoder, ring owner and audio released (N ms)` or `media: not
  released within 500 ms: <which> (yielded all the same)`).
- Logging: the threads queue their lines (64 lines of 512 bytes; a loss is counted in one line); every line the loop writes
  first writes the queued ones, so the log stays in order; the queue is also written while the threads are stopped.

## Thread priorities

Not an interface, listed because other processes compete with it. On QNX airplayd sets its own threads' priorities; the factory
receiver's values (MU1161 `dio_manager.json`, object `airplay`: `SCREEN_RECEIVER_THREAD_PRIO=17`, `AUDIO_RECEIVER_THREAD_PRIO=18`,
`TIME_SYNC_CLIENT_THREAD_PRIO=19`, the rest at 10) were the reference. Defaults (the owner's choice, 2026-11-22): the loop
`prio_main` 13, the video thread `prio_video_thread` 13, the cluster thread `prio_cluster` 13, the audio thread `prio_audio` 18,
the libnvaudio writer threads `prio_audio_writer` 18 and the microphone reader `prio_audio_reader` 18 (0 there = `prio_audio`;
they are created at that priority with explicit scheduling, not at the loop's, which opens the streams). dmdt, spawned from the
video thread, starts at `prio_main`. `prio_video` is no longer used. 0 leaves a priority unchanged, 63 is the most a config takes,
30 the most the tuning overlay takes. Each thread sets its own priority at start; the start line says which
(`media threads: video on (priority 13), cluster on (13), audio on (18; nvaudio writer 18, microphone reader 18); ...`), the audio
threads' outcome is in their stats lines at close (`writer priority 18 set|failed|ignored on this system|not asked`). A failure
is logged and never stops the daemon. On other systems nothing is set and one line at start says so.

## Tuning overlay and statistics log

- `tune_path` (default `/mnt/persist/wlcp/airplayd-tune.conf`, "" = off): read once at start after the config and the `-o`
  overlays (`airplayd -n` does not read it). Only `prio_main`, `prio_video_thread`, `prio_cluster`, `prio_audio`,
  `prio_audio_writer`, `prio_audio_reader` (at most 30 each), `audio_latency_ms`, `audio_jitter_ms`, `alt_audio_min_ms`, `call_audio_min_ms`, `music_servo_max_ppm`, `keyframe_min_ms`,
  `alt_keyframe_frames`, `queue_max_age_ms`, `main_keyframe_frames`, `main_fps`, `alt_fps`, `cluster_owner_idle_ms`, `duck_soft_level`, `duck_soft_max_ms` and `duck_mode` (`soft`, `factory` or `off`; a bad value damages the file like any bad value) are taken: `tuning overlay applied: key=value key=value ...` (all numbers, none private). Other keys:
  `tuning overlay: keys not tunable there, ignored: <names>` (never their values). Only a regular file is read, opened without
  blocking. A damaged file (a bad value, a priority above 30, a line without `=`, a line too long, more than 4 KB, not a regular
  file, or a result that does not validate) changes nothing: `tuning overlay ignored, nothing of it applied (<why>)`.
  The WL card's buttons "WL ducking: soft / factory / off" (`wlcp.sh duck MODE`) edit only the `duck_mode` line of this file
  (soft = the line removed; every other line kept byte for byte; refused when the file is already damaged in a way the script
  can see) and take effect at airplayd's next start ("WL Reset Wireless CarPlay" or a unit restart). The host test tool
  `build/bplist_tool tune CONF TUNE` applies an overlay exactly as here and prints the ducking mode in force.
- `stats_log_path` (default `/mnt/ota/wlcp/logs/airplayd-stats.log`, "" = off; moves to `.1` at `stats_log_kb`, 16, so
  32 KB in all; not written while its directory has less than `log_floor_kb`, 1024, free): per session a
  `session <id> start` line, one line every `stats_log_interval_s` (10) with video frames received / decoded / dropped / stale,
  keyframe requests, decode time p50 / p95 / max, receive gap, bitrate, queue size and wait, per audio stream packets, jitter
  depth, underruns and losses, input commands and their delay, cluster state, frames, keyframes, stale frames and queue, the
  longest loop round, then the latency fields (statistics only, nothing acts on them; `n` = samples, `out` = samples outside the
  plausible range, not counted; p50 / p95 are 1 ms buckets, 500 = 500 ms and more):
  - `touch_ms n p50 p95 max out`: a `touch down` from the HMI (the real touchscreen path: `postTouchEvent` of the stand-in →
    the command port; `hid` counts every touch / knob / button command) that came after 250 ms without main-screen data, to the
    first stream-110 frame received after it (receive time of the frame's last bytes); one touch at a time, more than 5 s = out.
    It is the phone's reaction plus Wi-Fi both ways, not the time to the picture on the screen (decode and display come on top).
  - `age110_ms` / `age111_ms n p50 p95 max out`: the phone's frame time (record header bytes 8..15, its NTP clock) against our
    receive time moved into the phone's clock with the timing offset (only while timing is synced); below -1000 or above
    10000 ms = out, below 0 counts as 0. Includes the phone's encode-to-send time, Wi-Fi and the offset error (about half the
    asymmetry of the timing round trip); on 110 one sample per queue item (its last complete frame).
  - `rtt_ms n p50 max`: the raw delay (round trip less the phone's own time) of each timing response.
  A `session <id> end:` summary (without the latency fields).

## AID map scale

The CP project's settings page (pmcp-ui) lets the driver choose how large the map on the instrument cluster (AID) is drawn. The
phone draws the cluster map at the scale the alt display's physical size gives, so a larger declared size = a smaller map
(more map on the same pixels). Contract with the CP project (user decisions 2026-12-20):

- File `/mnt/persist/pmcp/AID_SCALE_CP` (`aid_scale_path`), written only by CP: one line `100`, `90` or `80`. `100` is written
  too (the file is not deleted when the driver goes back to 100). The same file drives the wired path (CP) and wireless
  (airplayd). airplayd only reads it and never writes anything under `/mnt/persist/pmcp`.
- Absent file, unreadable, not a regular file, more than 64 bytes, or any other content = 100. Strict parse: exactly `100`,
  `90` or `80`, followed only by CR, LF, blanks or tabs (`100\r\n` is 100; `070`, `9 0`, ` 90`, `70`, empty = 100).
- airplayd declares the alt display (type 111) in `/info` with `widthPhysical` / `heightPhysical` = base × 100 / percent,
  rounded to the nearest mm. The base is the configuration's `alt_width_mm` × `alt_height_mm` (default 240 × 144, the wired
  path's value), so a configuration override is still the 100 % base: 100 → 240 × 144, 90 → 267 × 160, 80 → 300 × 180.
- Only that physical size changes. The pixels (`alt_width` × `alt_height`, 800 × 480), the safe area (`alt_safe_*`), the
  cluster video path (stream 111 into the AID ring: it uses pixels only), the main display and every other key stay as
  configured. Nothing else in airplayd reads `alt_width_mm` / `alt_height_mm` (only `/info`, info.c).
- Read once at airplayd start, after the configuration, the `-o` overlays and the tuning overlay (`airplayd -n` does not read
  it). A change on the settings page applies at the next airplayd start (the next unit start, or when the supervisor restarts
  airplayd); a running session keeps the size it was given. Not a tuning-overlay key.
- `aid_scale_path = ""` switches the feature off (always 100).
- Log, one line at start: `aid scale: 90% from /mnt/persist/pmcp/AID_SCALE_CP -> alt 267x160 mm (800x480 px)`,
  `aid scale: 100% (no file) -> alt 240x144 mm (800x480 px)`, `aid scale: 100% (aid_scale_path empty: off) -> ...` (INFO);
  what was found but not taken as a WARN, the content shown as printable ASCII (others as `?`), at most 16 characters:
  `aid scale: 100% (<path> holds "070", not 100/90/80) -> alt 240x144 mm (800x480 px)`, `... unreadable, errno N`,
  `... is not a regular file`. The command port's `status` ends in `aidscale=<percent in force>`.

Configuration example:

```
# AID map scale: the CP settings file (one line 100 / 90 / 80); "" = off (always 100)
aid_scale_path = /mnt/persist/pmcp/AID_SCALE_CP
# the 100 % base (the phone gets base * 100 / percent mm)
alt_width_mm = 240
alt_height_mm = 144
```

## Not here (yet)

- The stand-in `DSICarplay` of `wl` maps the HMI's calls onto these commands (the full table is in hmi/DESIGN.md, "Phase 2"):
  `postTouchEvent` → `touch`, `postRotaryEvent` → `knob rotate`, `postButtonEvent` → `button`/`knob`/`siri`, `requestNightMode` →
  `night`, `requestSIRIAction` → `siri`, `requestUI`/`requestUI2` → `showui`, `requestModeChange` → `modes`, `startService` →
  `hmi start`, then `night 1|0` from its `startInNightMode` (the factory sends `requestNightMode` only on a change while connected).
- Holding stream 100 back until the HMI granted the source: not done; the car will show whether it is needed.

# Cross-check of wlcpd and pairing against two open receiver stacks

What this is: a field-by-field comparison of our Bluetooth-phase daemon (`wlcpd/`) and our pair-setup / pair-verify prototype
(`pairing/`) with two independent public implementations of the receiver (car) side of wireless CarPlay, plus one phone-side
(sender) implementation as a third reader. Nothing here was run against an iPhone or a car.

## Sources (read only, nothing executed from them except as described in the test-peer section)

| short | project | licence | clone | commit |
|---|---|---|---|---|
| LIVI | github.com/f-io/LIVI (Rust) | GPL-3.0-or-later, attribution term in its NOTICE | `/tmp/wlcp-survey/LIVI` | `748ec9420b719e5949b0d36a78d3f812738612e5` |
| xcert | github.com/shilapi/xcertplay (Kotlin) | GPL-3.0, no "or later" grant found | `/tmp/wlcp-survey/xcertplay` | `1298fb35e29ee30e7bd849cb0e751b52aa22a13f` |
| sailplay | github.com/0312birdzhang/harbour-sailplay (Python, phone side) | GPL-3.0-or-later | `/tmp/wlcp-survey/0312birdzhang_harbour-sailplay` | `21e419f722fa2c7014d1f18ff666dcab6d079822` |

A third reference was added on 2026-11-20: **O** = observed in a working implementation (a private clean-room behaviour report of 2026-11-20 on another team's
Bluetooth library for wireless CarPlay on VW MHI2 head units (MU1102/MU1367) that works in cars. Only facts were taken from it (ids,
layouts, values, order); there was no code to take. It is quoted as "O:" in the verdict column of the rows it touches.

Paths inside LIVI are relative to `native/crates/`, inside xcert to `shared/src/main/java/com/shilapi/xcertplay/`, inside sailplay to
`carplay_proto/`. Quotes are short protocol facts (ids, labels, numbers), not code. Line numbers are those of the commits above.
The survey that led here: a private survey of open CarPlay projects.

Verdicts: **match** (ours agrees), **differs** (ours differs from what the references show; where they disagree among themselves this
is said), **we lack it** (a reference has it and we did not). "Action" is what was done in this change. Where a reference deviates from
the unit's own driver (the unit's USB driver and its real log, the source of our earlier defaults) that is stated.

All defaults that changed stay overridable in `wlcpd.conf` (keys named in the action column); see `wlcpd/wlcpd.conf.example`.

## 1. wlcpd

Our files: `wlcpd/iap2_link.c`, `iap2_ident.c`, `iap2_auth.c`, `iap2_carplay.c`, `wlcp_conf.c`, `wlcp_phase.c`.

### 1.1 Link layer

| # | item | ours (file:line) | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| L1 | Detect bytes `FF 55 02 00 EE 10`: accessory sends them first, repeated every 1000 ms until the peer's arrive | before: only echoed the phone's (`iap2_link.c:439-442`); now `iap2_link_detect_start` `iap2_link.c:219-224`, repeat `:482-490`, enabled `wlcp_phase.c:435` | `iap2-link/src/lib.rs:11,19,301-310`: `start()` writes the marker, `DETECT_RESEND_MS = 1000` | `transport/Iap2LinkEngine.kt:169-175,647,663` (same, `MARKER_RESEND_MILLIS = 1_000L`) | we lack it | implemented, `link_detect = yes` default; the unit's own USB log agrees that the phone echoes the bytes |
| L2 | Who starts the SYN over Bluetooth | `link_start = auto`: wait `link_wait_ms` for the phone, then ours (`wlcp_phase.c:432-445`); with detect mode ours goes out on the peer's marker | `lib.rs:301-310,434-440`: SYN starts when the peer's marker arrives; BT passes `initiate_negotiate = false` (`livi-helper/src/wireless.rs:191`, `bluez.rs:228`) | `transport/Iap2LinkChannel.kt:421-427` `openWireless(... initiateNegotiation = false)`, `Iap2LinkEngine.kt:270-280` | differs (partly) | marker-triggered SYN added; `link_start` kept as before |
| L3 | SYN payload layout: version 1, max outstanding u8, max length u16, retransmission u16 ms, cumulative ack u16 ms, max retransmissions u8, max cumulative acks u8, then 3 bytes per session | `iap2_link.c:141-160` | `lib.rs:109-135` | `Iap2LinkEngine.kt:56-102` | match | none |
| L4 | max outstanding packets = 4 on Bluetooth | `iap2_link.c:34-40` (bt profile) | `livi-helper-stack/src/livi_sock.rs:289-293` (`max_outgoing: 4`; the engine default 30 is overridden) | `Iap2LinkChannel.kt:408-411` (`maxOutgoing = 4`) | match | none (earlier value also 4) |
| L5 | max packet length 0xFFFF | was 4096 (`iap2_link_default_params`), bt profile `iap2_link.c:34-40` | `lib.rs:228` `max_len: 65535` | `Iap2LinkEngine.kt:651,583` `MAX_WIRE_FRAME_BYTES = 0xffff` | differs | bt profile (default); key `link_profile = driver` brings the old values back |
| L6 | retransmission 4000 ms, cumulative ack 500 ms, max retransmissions 4, max cumulative acks 3 | was 2000 / 22 / 30 / 1 (the unit driver's values) | `lib.rs:229-232`, 500 ms from `LinkConfig` default `lib.rs:164-173` | `Iap2LinkEngine.kt:586-589,665-667`, `707` | differs (also from the unit's driver) | bt profile default; keys `retrans_ms`, `cumack_ms`, `max_retrans`, `max_cumack`, `max_outstanding` override either profile |
| L7 | Session list: control id 10 type 0 version 2, external accessory 11 type 2 version 1, file transfer 12 type 1 version 2 | was one control session id 1 type 0 version 2; now `iap2_link.c:34-56` | `lib.rs:233-249` (control version 2 via `run_bluetooth`, `livi_sock.rs:289-293`) | `Iap2LinkEngine.kt:590-595`, `Iap2LinkChannel.kt:408-411` | differs | bt profile default. When the phone sends its SYN first we still answer with its session ids (`answer_syn`, `iap2_link.c:240`) |
| L8 | Initial sequence number 99 | random per run (`wlcp_session_open` argument) | `lib.rs:252` | `Iap2LinkEngine.kt` `INITIAL_SEQUENCE = 99` | differs | none; any value is legal and fixed 99 is not needed (kept random) |
| L9 | A phone SYN without ACK is answered with ACK only (SYN, ACK, then the phone's ACK of ours) | answered with SYN+ACK and the link is up at once (`iap2_link.c:240-279`) | `lib.rs:568-575`, test `iap2-link/tests/engine.rs:84-105` | `Iap2LinkEngine.kt:331-345` | differs | none: ours follows the unit driver's real log; which a phone prefers is unverified (both forms are accepted when the phone sends SYN+ACK to our SYN, `iap2_link.c:281`) |
| L10 | Control messages when the send window is full | before: send failed and closed the link (found while raising the SYN window to 4: a burst of five requests overflowed it) | `lib.rs:472-480` `queued_packets` | `Iap2LinkEngine.kt` queue (`maximumQueuedPackets = 64`) | we lack it | queue of 16 messages in `wlcp_phase.c` (`send_msg`, `sendq_flush`) |

### 1.2 IdentificationInformation (0x1D01) for a wireless CarPlay accessory

Ids and types in both references: 0 name, 1 model, 2 manufacturer, 3 serial, 4 firmware, 5 hardware (strings, UTF-8 plus NUL),
6 messages sent by accessory (u16 list), 7 messages received (u16 list), 8 power capability (u8), 9 maximum current (u16),
10 external accessory protocol (group), 12 current language, 13 supported language, 17 Bluetooth transport component (group),
24 wireless CarPlay transport component (group). LIVI `iap2-csm/src/messages/identification.rs:207-233`, `livi-helper-stack/src/ident.rs:69-212`;
xcert `transport/Iap2IdentificationClient.kt:183-271`.

| # | item | ours (file:line) | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| I1 | Message flow 1D00, 1D01, 1D02 / 1D03 | `wlcp_phase.c:260-276` | `livi-helper-stack/src/bringup.rs:183-245` | `Iap2IdentificationClient.kt:145-157` | match | none |
| I2 | Rejection (1D03): parameter ids as flags | we re-send the same message `ident_retries` times (`wlcp_phase.c:267-273`) | drops the droppable components (20, 21, 22, 30) once, then fails (`bringup.rs:196-215`) | fails with the rejected ids (`:151-155`) | differs | none: we send none of the droppable components |
| I3 | Strings 0-5, 12, 13 | `iap2_ident.c:50-72` | `ident.rs:81-90,103-104` | `:184-189,214-215` | match | none |
| I4 | Param 6 sent list | was `0x5703` only; now `wlcp_conf.c:477-482` `0x5703, 0x4301` | `ident.rs:50-53` (`0xA101, 0x5703, 0x5000 ... 0x4301`) | `:281-297,311-315` (`... 0x4301 ... 0x5703`) | differs | default `0x5703, 0x4301` (both declare `0x4301` whether or not sent); `msgs_sent` overrides. `0xA101, 0xFFFB, 0xAE00..` etc. are for data we do not send |
| I5 | Param 7 received list | `wlcp_conf.c:489-496`: `0x4300, 0x5702, 0x4E09..0x4E0E` | `ident.rs:55-58`: includes `0x4E0D, 0x4E0E, 0x5702, 0x4E0B, 0x4300` | `:298-309,315`: `0x4300`, `0x4E0D, 0x4E0E, 0x5702` | match | none (ours is a superset of both) |
| I6 | Param 8 power capability | was 2 (the unit's wired USB log) | `ident.rs:89-93`: 0 for wireless | `:207`: 0 for wireless | differs (and from the unit's wired log) | default 0, key `power_source` |
| I7 | Param 9 max current drawn, u16 | was 0 | `ident.rs:94`: 20 | `:208`: 20 | differs | default 20, key `max_current` |
| I8 | Param 10 external accessory protocol group `{0: u8 id = 1, 1: name, 2: u8 match action}` | absent | `ident.rs:95-101`, match action 4 (no action, no communication) | `:209-213`, match action 0 | we lack it. O: declared, `{0: u8 1, 1: its protocol name, 2: u8 0}` (match action 0, as xcert) | `iap2_ident.c:61-67`, off unless `ea_protocol = name`; `ea_match` (default 4); the two references differ in the match action; the observed profile in `wlcpd.conf.example` uses `ea_match = 0` |
| I9 | Bluetooth component 17 | was `{0 id u16, 1 name, 2 flag, 3 mac(6)}`; now `iap2_ident.c:18-40` adds `4 name, 5 flag` | `ident.rs:124-133`, layout via the macro `identification.rs:59-107`: 0, 1, 2, 3 mac, 4 name again, 5 flag again; id 0, name "blue" | `:225-232`: same order and extra 4/5 | differs. O: `{0 u16 1236, 1 "Bluetooth", 2 flag, 3 local BD_ADDR (6), 4 "Bluetooth", 5 flag}`, the same order and duplicates; the component is sent only when the local BD_ADDR is known (ours: `bt_addr` is mandatory, so always) | `ident_dup_params = yes` default; ids and names stay config values (`bt_component_id/name`, ours default 1 / "Bluetooth", both references 0 / "blue") |
| I10 | Wireless CarPlay component 24 | was `{0 id, 1 name, 2 flag (off by default), 4 CarPlay flag}`; now adds `3 id u16` and `5 flag` and the iAP2 flag on | `ident.rs:186-196`: 0 id (=1), 1 name (=SSID), 2 flag, 3 id again, 4 CarPlay flag, 5 flag again, 6 theme string optional | `:261-270`: same, `u16(3, 1)` | differs (and from the unit's driver, which sets 2 only for a Wi-Fi transport). O: `{0 u16 1235, 1 name = hotspot SSID, 2 flag, 3 u16 = 1, 4 flag, 5 flag}`; no USB component. Note: with id 1235, O's sub-parameter 3 is the constant 1, not the id again (ours repeats the id; both coincide only for id 1). Not changed here: open | `ident_wifi_iap2 = yes`, `ident_dup_params = yes` defaults; CarPlay flag id stays 4 (`carplay_sub_id`), id 4 also agrees with the unit's driver. 2026-12-14: the card's template sets `ident_dup_params = no`: luka-dev mib2q-carplay-rgi 5de7216 dropped the 3..5 repeats because iOS 27 reads a void sub-parameter 5 here as SupportsThemeAssets ("CarPlay Ultra" prompt) |
| I11 | Wireless component name = the SSID | config `wifi_component_name` (default "Wi-Fi") | `ident.rs:191` `name: id.ssid` | `:264` `string(1, wireless.ssid)` | differs. O: the hotspot SSID too (all three agree) | `wifi_component_name = @ssid`: the configured SSID, or with `wifi_source = uaputl` the SSID read at identification time (registered with the log scrubber, never logged); a failed read falls back to the literal name with a warning (`wlcp_phase.c` `send_ident`). Default stays the literal "Wi-Fi"; `wifi_component_id = 1235` (O's value) is documented in the example config, default unchanged |
| I12 | Theme asset id in component 24 (sub-parameter 6) | absent | `identification.rs:126-130`, `ident.rs:194` | absent | we lack it | `iap2_ident.c:36-37`, key `ident_theme_asset`, off |
| I13 | HID component 18 (`{0 id, 1 "Media Playback Remote", 2 u8 1}`) and `0x6800/6802/6803` media remote | absent | absent | `:234-238`, `Iap2WirelessControlClient.kt:87-96`, `Iap2Messages.kt:429-478` | we lack it | none: only xcert, and it is a media-key feature, not part of the Bluetooth phase |
| I14 | Vehicle information 20, vehicle status 21, location 22, route guidance display 30 | absent | sent, each droppable (`ident.rs:134-211`) | 20/21/22 only when providers exist (`:239-260`) | we lack it | none: needs a vehicle data source on the bridge; not required by the phase |
| I15 | Product-plan / UUID style parameters | none | none | none | match | none: neither reference sends any |
| I16 | USB host / device / serial components 14, 15, 16 | absent | 16 only wired (`ident.rs:107-123`) | 16 only wired (`:216-223`) | match | none |
| I17 | `supportedLanguage` as list | one parameter 13 per language (`iap2_ident.c:71-72`) | `list str`: all languages in one parameter 13, NUL separated (`lib.rs:298-310` encoder, one language in `ident.rs:104` gives `en` and `de` there) | `strings(13, listOf(language))`, one language | match | none: with one language the bytes are identical; with several, LIVI packs them into one parameter and we repeat the parameter |

### 1.3 Authentication (0xAA00..0xAA05)

| # | item | ours | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| A1 | AA00 request certificate (no params) -> AA01 with param 0 = certificate (bytes) | `iap2_auth.c:20-39` | `iap2-csm/src/messages/authentication.rs:7-15`, `bringup.rs:258-267` | `Iap2Messages.kt:208-213`, `Iap2MfiAuthenticationClient.kt:46-48` | match | none |
| A2 | AA02 challenge in param 0 -> AA03 param 0 = response (signature) | `iap2_auth.c:40-65` | `authentication.rs:17-27`, `bringup.rs:268-279` | `Iap2Messages.kt:235-245` | match | none |
| A3 | AA04 failed, AA05 succeeded, no parameters | `iap2_auth.c:66-71` | `authentication.rs:29-35`, `bringup.rs:280-289` | `Iap2MfiAuthenticationClient.kt:61`, `:108-109` | match | none |
| A4 | Challenge length | exactly 20 (`wlcp_phase.c:432`, this unit's MFi 2.0C chip) | any; the chip decides (`auth_setup.rs:44-45` digest SHA-1 for major 2, SHA-256 otherwise) | any | differs (by hardware) | none |
| A5 | Certificate package of a BAA-type chip (`0: leaf bytes, 1: u8 1, 2: intermediate`) | absent | absent | `Iap2Messages.kt:228-233` | we lack it | none: our chip returns a 908-byte DER certificate |

### 1.4 Wi-Fi configuration (0x5702 / 0x5703)

| # | item | ours | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| W1 | 0x5702 (no params) -> 0x5703 | `wlcp_phase.c:233-235`, `iap2_ident.c:210-225` | `wifi.rs:27-46`, `bringup.rs:580-590` | `Iap2WirelessControlClient.kt:131-166` | match | none |
| W2 | Param ids: 1 SSID (str), 2 passphrase (str), 3 security (u8), 4 channel (u8) | `iap2_ident.h:37` | `wifi.rs:39-46` | `Iap2Messages.kt:155-167` | match | none |
| W3 | Param 0 = BSSID (6 bytes), optional | absent | absent | `Iap2Messages.kt:162` (`optionalBytes(0, bssid)`) | we lack it | `iap2_ident.c:210-218`, key `wifi_bssid`, off |
| W4 | Security numbering | was `none 0, wep 1, wpa 2, wpa2 3` (the unit's own driver) | `wifi.rs:31-37`: None 0, WEP 1, WPA2-or-WPA3-transition 2; `bringup.rs:312-318` always sends 2 | `Iap2Messages.kt` / `Iap2WirelessControlClient.kt:359-365`: 0, 1, 2 = WPA/WPA2, 3 = WPA3 transition, 4 = WPA3 only | differs (the references agree; the unit's driver differs for WPA2). O: 0x5703 always carries security 2 for the WPA2 hotspot (agrees with both references) | `iap2_ident.h:41`: `wpa2` = 2, `wpa3t` = 3, `wpa3` = 4; `wpa2_driver` = 3 and any number 0..255 accepted by `wifi_security` |
| W5 | Channel: channel number as u8 | `iap2_ident.c` | `bringup.rs:312-320` | `Iap2WirelessControlClient.kt:310-316` | match | none |
| W6 | Send 0x5703 again after each 0x4E0E (pre-transport up to 5, post-transport up to 2) | once per request | not done | `Iap2WirelessControlClient.kt:182-212,305-306` | we lack it (xcert only) | `wlcp_phase.c:272-278`, key `wifi_resend_on_transport_id`, off, at most 2 |
| W7 | Passphrase for an open network | omitted | sent | refused: a secured network needs one (`:385-387`) | match (secured case) | none |

### 1.4a CarPlayAvailability / CarPlayStartSession and the 0x4E0x notifications

| # | item | ours | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| C1 | 0x4300 layout: group 0 wired `{0 u8 available, 1 USB id}`, group 1 wireless `{0 u8 available, 1 phone Bluetooth address text}`, group 2 theme assets (xcert only) | was: only the length logged | `car_play.rs:27-46` | `Iap2Messages.kt:102-151` | we lack it | `iap2_carplay.c:29-47` parser, logged without identifiers (`wlcp_phase.c:239-249`) |
| C2 | 0x4301 parameters | was: "UNVERIFIED LAYOUT", only a raw `start_param` list | `car_play.rs:48-90` | `Iap2Messages.kt:55-100`, catalog `iap2/catalog/Iap2Endpoint.kt:290-330` | we lack it | `iap2_carplay.c:49-91`: group 1 wireless `{0 SSID, 1 passphrase, 2 channel u8, 3 IP address string (one parameter each), 4 security u8}`, 2 port u32, 3 device id, 4 key / id string, 5 source version, 6 SDK version (opt), 7 asset group `{0 id string, 1 version u32}` (opt), 8 mutual auth u8 (opt). Raw mode kept when `start_param` lines exist |
| C3 | 0x4301 group 0 (wired attributes: IPv6 addresses) | absent | present for wired | present (+ reserved u32) | we lack it | none: wireless only |
| C4 | Parameter 4 content | config string `start_public_key` | `bringup.rs:351,371` with `livi-helper/src/lib.rs:58`: the pairing id (a UUID string) | `Iap2WirelessControlClient.kt:326-332`, `orchestration/CarPlayController.kt:1041`: the Ed25519 public key as hex | settled 2026-11-17: the pairing id `pi` (luka-dev docs), LIVI is right. O: the receiver's public key as hex, read from a file at send time; left out (parameter 4 absent) when the file cannot be read | set `start_public_key` to the receiver's `pi` (the same string as in TXT and `/info`), or `start_public_key_file` (64 hex digits, read at send time; missing or invalid = parameter 4 left out with a warning, `wlcp_phase.c` `build_start`). Which one our receiver needs depends on its pairing |
| C5 | Parameter 3 device id | `start_device_id` | accessory id = Wi-Fi AP MAC text (`bringup.rs:349,370`, `livi-cp/src/identity.rs:84-110`) | `deviceIdentifier` | match (a string, ours from config) | none |
| C6 | Wireless IP address format | `start_ip` (text, up to 4, one parameter 3 each) | link-local IPv6 text of the Wi-Fi interface (`bringup.rs:361`) | the hotspot address text (`CarPlayController.kt:1033-1036`) | match | none |
| C7 | Parameter 4 of the wireless group (security) | `start_security`: auto = only 3 / 4 as LIVI; `start_security_always` as xcert | only for 3 (WPA3 transition) / 4 (WPA3 only) (`bringup.rs:294-299`) | always the 0x5703 value (`Iap2Messages.kt:84`) | differs (the references disagree). O: always, the constant 2 (= the 0x5703 value of a WPA2 hotspot), as xcert | default now `start_security_always = yes` with the 0x5703 value (2 for WPA2); `start_security_always = no` gives the LIVI form |
| C8 | Port: u32 big endian, the AirPlay TCP port | `start_port` | `car_play.rs:82` | `Iap2Messages.kt:87` | match | none |
| C9 | Parameter 8 mutual authentication | `start_mutual_auth`, off | only for an MFi 3.0 chip (`bringup.rs:329-331`) | optional (`:98`) | match (our chip is major 2: off) | none |
| C10 | When the accessory sends 0x4301 | only after 0x4300 and only with `send_start_session = yes` and the gate file; the phase must be past the Wi-Fi reply (`wlcp_phase.c:74-101`); once per link | on every 0x4300 after identification, authentication and the subscriptions; waits up to 30 s for the access point; not when the phone is on the cable (`bringup.rs:591-628`); again on request (`start_again`, `:520-526`) | on every 0x4300 immediately (`Iap2WirelessControlClient.kt:168-174`) | differs (by design) | default stays off: both references run their own AirPlay receiver at the address and port they announce, while the factory unit already does; turning it on needs one of ours. The builder is ready |
| C11 | 0x4E0D WirelessCarPlayUpdate: param 0 u8, 0 unavailable / 1 available | logged only (ids and lengths) | `device_notifications.rs:14-25` | `Iap2Messages.kt:184-193` | we lack it (the parse) | `iap2_carplay.c:165-173`, logged as available / unavailable |
| C12 | 0x4E0E DeviceTransportIdentifierNotification: param 0 Bluetooth address text, param 1 USB identifier text | logged only | `device_notifications.rs:7-12`, `bringup.rs:550-557` | `Iap2Messages.kt:195-204` | we lack it (the parse) | `iap2_carplay.c:175-190`, presence logged, never the values |
| C13 | 0x4E09 name, 0x4E0A language (strings), 0x4E0B time (`0 u64/i64 seconds since reference, 1 i16 time zone minutes, 2 i8 DST minutes`), 0x4E0C UUID (string) | logged by id and parameter lengths, no values | only 0x4E0B (`device_notifications.rs` / `identification` recv list) | catalog `iap2/catalog/Iap2Endpoint.kt:480-525` | match | none: nothing has to be answered; values are identifiers and are not logged |
| C14 | Messages the accessory must send in addition: five update subscriptions after AA05 (`0x5000, 0x5200, 0xAE00, 0x4157, 0x4154`) | absent | `bringup.rs:115-161,481-486` | `Iap2Messages.kt:278-306`, `Iap2WiredControlClient.kt:64-68` | we lack it | `iap2_carplay.c:201-232`, `wlcp_phase.c` `send_subscriptions`, key `send_subscriptions`, off (nothing in the Bluetooth phase needs them); the two references differ in the optional flags of 0x5000 (playback group `0,1,7` / `0,1,2,3,7`), 0x5200 (flags 1-4 / empty) and 0x4154 (flag sets), ours takes the smaller set |
| C15 | Power updates (0xAE03 PowerSourceUpdate), Bluetooth connection updates, app launch (0xEA..) | none | wired only (`bringup.rs:468-479`) | wired only | match | none |
| C16 | Wired iPhone guard for 0x4301 | none | not when the phone is on the cable (`bringup.rs:591-628`) | none | we lack it. O: not sent while `/dev/ipod0` exists, a `/fs/ipod-*` entry exists or a PPS object in `/ramdisk/pps/device/` contains `vendor_id::0x05ac`, nor within 6 000 ms after one was seen | `start_block_wired = auto` (default) / `no`, `start_wired_quiet_ms = 6000`, paths `wired_ipod_dev`, `wired_fs_dir`, `wired_pps_dir`; logged by kind only (`wlcp_phase.c` `wired_hold`, `wlcp_wifi_rt.c` `wlcp_wired_present`) |
| C17 | 0x4301 address (group 1, sub-parameter 3) | literal `start_ip` lines | link-local IPv6 of the Wi-Fi interface | the hotspot address text | we lack it (taken at send time). O: one IPv4 string, the hotspot address (default `10.173.189.1`); no IPv6, no parameter 0 | `start_ip = auto`: the IPv4 address of `start_ip_interface` (default `uap0`) at send time; none = not sent, one warning, retried; logged only as `a.b.c.x` |
| C18 | 0x4301 again when the hotspot channel moves | once per link | `start_again` on request (`bringup.rs:520-526`) | none | we lack it. O: sent again with the new channel without dropping the Bluetooth link (further triggers there: cable removed, no CarPlay session) | `start_resend_on_channel_change = yes` (default): with `wifi_source = uaputl` and the channel watch on, once per link when the watched channel differs from the one sent, through the same channel gate as 0x5702; the wireless group is always read fresh from uaputl at send time |

## 2. pairing

Our files: `pairing/src/pair.c`, `srp.c`, `frame.c`, `authsetup.c`, `audio.c`, `pcrypto.c`. LIVI files in `livi-cp/src/`.

| # | item | ours (file:line) | LIVI | xcert | verdict | action |
|---|---|---|---|---|---|---|
| P1 | SRP group RFC 5054 3072 bit, g = 5, hash SHA-512 | `src/srp_group.h`, `srp.c:7-26` | `srp.rs:5-24,28-30` | `airplay/Srp6a.kt` | match | none |
| P2 | Username `Pair-Setup`, PIN `3939` | `pair.c:71` (PIN is a parameter, default in callers) | `pair_setup.rs:24,68` | `airplay/PairSetup.kt:125-126` | match | none |
| P3 | Salt 16 random bytes, server secret b 32 random bytes | `pair.c:69-71` | `srp.rs:70-76` | `Srp6a.kt:20-28` | match | none |
| P4 | `x = H(salt, H(user ":" pin))`, `v = g^x` (a comma means concatenation) | `srp.c:27-35` | `srp.rs:78-82` | `Srp6a.kt:24` | match | none |
| P5 | `k = H(N, pad(g))` (both to 384 bytes), `B = k v + g^b`, B sent as 384 bytes | `srp.c:19-20,51-65` | `srp.rs:53-55,83-90` | `Srp6a.kt:18` | match | none |
| P6 | `u = H(pad(A), pad(B))`, `S = (A v^u)^b`, `K = SHA-512(S)` with S as minimal-length bytes (64-byte K) | `srp.c:36-37,66-80` | `srp.rs:99-106` | `Srp6a.kt:82-90` | match | none |
| P7 | `M1 = H(H(N) xor H(g), H(I), salt, A, B, K)`; A and B left-padded to 384 bytes | was minimal-length A and B (`bn_to_min_bytes`) | `srp.rs:111-118` (`&pad(&a)`, `&self.public`) | `Srp6a.kt:97-106` (`pad(a)`, `pad(publicKeyB)`) | differs | `srp.c:39-48` now pads; test vector with a zero leading byte in both A and B (`test/vectors2.h`, `W_M1` vs `W_M1_MINIMAL`); only about 1 in 128 handshakes was affected |
| P8 | `M2 = H(pad(A), M1, K)` | was minimal A | `srp.rs:122` | `Srp6a.kt:107` | differs | fixed together with P7 |
| P9 | `A mod N == 0` refused | `srp.c:68-71` | `srp.rs:100-102` | `Srp6a.kt:83-86` | match | none |
| P10 | TLV types 0 method, 1 identifier, 2 salt, 3 public key, 4 proof, 5 encrypted data, 6 state, 7 error, 0x0A signature; flags 0x13 | `src/tlv8.h` | `pair_setup.rs:15-22`, flags read at `airplay.rs:474` | `PairSetup.kt:116-124` | match | none |
| P11 | TLV8 fragments of 255 bytes joined on reading | `src/tlv8.c` | `tlv8.rs:7-50` (separator `FF 00` only between two items of the same type) | `Tlv8Codec.kt` | match | none (no pairing message has two same-type neighbours) |
| P12 | M2: state 2, public key (384), salt (16); M4: state 4, proof (64); errors: state + error 2 | `pair.c:60-96` | `pair_setup.rs:67-91` | `PairSetup.kt` | match | none |
| P13 | M5 encryption: key = HKDF-SHA512(K, salt `Pair-Setup-Encrypt-Salt`, info `Pair-Setup-Encrypt-Info`, 32 bytes), nonce 4 zero bytes + `PS-Msg05` | `pair.c:102-103` | `pair_setup.rs:103-104` | `PairSetup.kt:67-68,128-134` | match | none |
| P14 | M5 sub-TLV: 1 controller id, 3 controller LTPK, 10 signature; signed data = HKDF(K, `Pair-Setup-Controller-Sign-Salt`, `...-Info`), then id, then LTPK | `pair.c:104-112` | `pair_setup.rs:105-125` | `PairSetup.kt:74-82` | match | none |
| P15 | M6: nonce `PS-Msg06`; sub-TLV 1 accessory id, 3 accessory LTPK, 10 signature; signed data = HKDF(K, `Pair-Setup-Accessory-Sign-Salt`, `...-Info`), then id, then LTPK | `pair.c:113-137` | `pair_setup.rs:127-147` | `PairSetup.kt:84-98` | match | none |
| P16 | Pair-setup method 1 (MFi) | `pair.c` M3 -> M4: certificate (TLV 9) and signature (TLV 10) sealed with the Pair-Setup-Encrypt key, nonce `PS-Msg04`; M6 unchanged | absent | absent | settled 2026-11-17 by the luka-dev docs (M4, not M6); sub-item order undocumented | moved from M6 to M4 |
| P17 | Transient pair-setup (Flags 0x10): done after M4, SRP key used directly | `pair.c:94` | `airplay.rs:33,474,334-340` (control keys from the SRP key) | absent | match (LIVI) | none |
| P18 | Pair-verify M2: state 2, ephemeral X25519 (32), encrypted `{1 id, 10 signature}`; enc key = HKDF(shared, `Pair-Verify-Encrypt-Salt`, `...-Info`), nonces `PV-Msg02`, `PV-Msg03` | `pair.c:155-176` | `pair_verify.rs:87-128` | `PairVerify.kt:54-94,119-125` | match | none |
| P19 | Pair-verify signed data: accessory signs `eph_acc, acc id, eph_ctrl` (concatenated), controller signs `eph_ctrl, ctrl id, eph_acc` | `pair.c:163-165,189-191` | `pair_verify.rs:108-112,150-152` | `PairVerify.kt:54-56,93` | match | none |
| P20 | Control keys: HKDF-SHA512(shared 32, `Control-Salt`, `Control-{Read,Write}-Encryption-Key`); accessory reads with the `Write` label and writes with the `Read` label | `pair.c:209` | `session_keys.rs:10-15`, `pair_verify.rs:160` | `PairVerify.kt:121-123` + `ControlCipher(readKey, writeKey)`; sailplay `pairverify.py:76-98` (controller: reverse) | match | none |
| P21 | Event channel keys: `Events-Salt`, accessory reads with `Events-Read-Encryption-Key` and writes with `Events-Write-Encryption-Key` (not swapped, unlike control) | was swapped like control (`pair.c` events: read = `Events-Write`) | `session_keys.rs:17-22` (returns read = `Events-Read`, write = `Events-Write`), `airplay.rs:563-573` | `airplay/AirPlaySession.kt:640-655` (`ControlCipher(readKey = Events-Read, writeKey = Events-Write)`); sailplay `videodemo.py:129-130` (phone side reads `Write`, writes `Read`) | differs | `pair.c:210-213` fixed; test `W_EVENTS_READ/WRITE`; interop with sailplay |
| P22 | Which secret feeds the keys | caller passes it (`pair_verify.shared` 32 bytes; transient: `pair_setup.shared` 64 bytes) | control and events: verify secret, or the SRP key when transient (`airplay.rs:327-340,563-573`) | verify secret (`AirPlaySession.kt:94,641`) | match | none |
| P23 | Frame: `[len u16 LE][ciphertext][tag 16]`, AAD = the two length bytes | `frame.c:10-19` | `control_cipher.rs:29-69` | `ControlCipher.kt:26-53` | match | none |
| P24 | Maximum frame payload | was 1024 | `control_cipher.rs:7` `MAX_PAYLOAD = 0x4000` | `ControlCipher.kt:53` `MAX_PAYLOAD = 0x4000` | differs | `frame.h` `FRAME_MAX_PLAIN = 0x4000`; `frame_dir_set_max(d, FRAME_HAP_MAX_PLAIN)` gives 1024 |
| P25 | Nonce: 4 zero bytes + 64-bit little-endian counter, one counter per direction, starts at 0, +1 per frame; a bad tag does not advance it | `frame.c:7-8,19,40` | `livi-crypto/src/lib.rs:75-79` `nonce64` | `AirPlayCrypto.nonce64` | match | none |
| P26 | `/auth-setup` request: 1 byte version = 1, controller X25519 public key (32) | absent | `auth_setup.rs:19-33` | `MfiSapAuthSetup.kt:29-33` | we lack it | `authsetup.c:12-17` |
| P27 | Our ephemeral X25519 key, shared secret; zero secret refused | absent | `auth_setup.rs:26-33` | `MfiSapAuthSetup.kt:33-37` | we lack it | `authsetup.c:16`; test with a low-order point |
| P28 | Signed digest: SHA-1 of `our pk, controller pk` (concatenated) for an MFi chip of major version 2, SHA-256 otherwise | absent | `auth_setup.rs:42-46` | `MfiSapAuthSetup.kt:42-47` | we lack it | `authsetup.c:19-23`; the signer is the abstract `auth_setup_signer` (certificate, sign, protocol_major); no chip access in this tree |
| P29 | Signature encrypted with AES-128-CTR; key = first 16 bytes of SHA-1(`AES-KEY` + shared), iv = first 16 bytes of SHA-1(`AES-IV` + shared) | absent | `auth_setup.rs:35-47` | `MfiSapAuthSetup.kt:39-40,49-52` | we lack it | `authsetup.c:17-18,27`; own AES-128 in `pcrypto.c:48-110` (S-box generated from its definition, FIPS 197 and SP 800-38A known answers) |
| P30 | Response: our public key (32), u32 BE certificate length, certificate, u32 BE signature length, encrypted signature | absent | `auth_setup.rs:54-60` | `MfiSapAuthSetup.kt:64-76` | we lack it | `authsetup.c:28-31`, independent Python oracle (`test/vectors2.h`, `W_AS_RESP`) |
| P31 | BAA variant of the response (three fields, OPACK `{"baIC": ...}` wrapper) | absent | absent | `MfiSapAuthSetup.kt:54-60,78-100,102-150` | we lack it | none: for BAA certificates, not for this unit's MFi 2.0C chip |
| P32 | Data-stream keys: HKDF-SHA512(secret, salt `DataStream-Salt` + decimal unsigned 64-bit id, info `DataStream-Output-Encryption-Key` (read, what the phone sends) / `DataStream-Input-Encryption-Key` (write, what we send)) | `pair.c:216-221` | `session_keys.rs:7-26`, `iap_tunnel.rs:45,68-69` | `CarPlayMediaEngine.kt:189-203,423-436,448-449` | match | test with an id above 2^63 |
| P33 | Secret for the data-stream key | caller passes it | pair-setup SRP key `K` (64 bytes): `airplay.rs:575-578` `stream_key` | pair-verify shared secret (32 bytes): `CarPlayMediaEngine.kt:423-436` with `AirPlaySession.kt:94` | settled 2026-11-17: the pair-verify secret (luka-dev docs; their receiver decoded real iPhone video with it) | callers pass `pair_verify.shared` |
| P34 | A stream dictionary may carry a ready-made 32-byte key `shk` that replaces the derivation | absent | `airplay.rs:600-604` | absent | we lack it (LIVI only) | none needed: `audio_pkt_open` takes any key |
| P35 | Audio packet: `[RTP 12 clear][ciphertext][Poly1305 tag 16][counter 8 LE]`, ChaCha20-Poly1305, nonce = 4 zero bytes + counter, AAD = RTP bytes 4..11, counter independent of the RTP sequence | absent | `livi-audio/src/stream.rs:8-10,36-49` | `airplay/AudioStream.kt:103-111`; sailplay `audio.py:19-33` | we lack it | `src/audio.c`, test vectors from an independent pure-Python oracle; interop with sailplay's sealing layout |
| P36 | Minimal packet: header + 24 bytes (empty ciphertext) | `audio.c:15` | `stream.rs:37-39` | `AudioStream.kt:96-103` | match | none |
| P37 | Microphone packet: header `0x80`, payload type = stream type, sequence +1, timestamp += samples, sealed with the Input key, counter +1 | `audio_pkt_seal` (caller builds the header) | `livi-audio` uplink (`setup.rs` notes in the survey) | `airplay/MicrophonePacketizer.kt:48-79` | match | none (header building stays with the caller) |

## 3. Verdict counts

| table | match | differs | we lack it |
|---|---|---|---|
| wlcpd (L, I, A, W, C rows) | 21 | 18 | 18 |
| pairing (P rows) | 23 | 6 | 8 |

## 4. Where the references disagree with each other or with the unit's own driver

* Link: LIVI's engine default (30 outstanding, control version 1) is overridden for Bluetooth by `run_bluetooth` to 4 and 2, which is what xcert uses; the first reading of `lib.rs` alone gives the wrong values.
* 0x4301 parameter 4: LIVI sends its pairing id, xcert the Ed25519 public key in hex (C4).
* 0x4301 wireless security: LIVI only for WPA3, xcert always (C7). Match action of the external accessory group: 4 / 0 (I8).
* Sets of optional flags in the subscription requests (C14).
* Data-stream key secret: LIVI SRP key, xcert pair-verify secret (P33).
* Unit driver versus both references: WPA2 as 3 (W4), power capability 2 and current 0 (I6, I7), iAP2 flag only for a Wi-Fi transport (I10), SYN timings (L6), control session id 1 (L7). The references were followed; each is a config key.
* O (observed working implementation) sides with xcert on 0x4301 parameter 4 (a hex public key) and the wireless security (always 2), and with
  xcert on the EA match action (0). Its wireless component sub-parameter 3 is the constant 1 even with id 1235 (I10).
* 0x4E0B time zone type: LIVI `i64` seconds, xcert `u64` (we only log lengths).

## 5. Licence hygiene

Only protocol facts (message and parameter ids, layouts, key labels, constants) were taken. No code, comments, tables, certificates or
identities were copied from LIVI, xcertplay, sailplay or any other project. The AES-128, SHA-256 wrapper, `/auth-setup`, audio codec and
all iAP2 builders and parsers were written fresh from the layouts above. **Nothing was ported from LIVI**, so no addition to a NOTICE file
is required and no `NOTICE` file was created. The known-answer vectors were produced by independent Python code written for this change
(standard library only, each primitive checked against RFC 8439, RFC 7748, FIPS 197 and SP 800-38A vectors). The short hex strings
quoted in the tests that LIVI prints for its default link engine are protocol constants and are only used as a consistency assertion.
Nothing was used from the projects the survey flags (no licence, extracted identities, firmware dumps).

## 6. Test peer (a phone without an iPhone)

* **harbour-sailplay** (`carplay_proto/`, GPL-3.0-or-later, pure Python standard library, no Bluetooth, no MFi chip) plays the phone.
  The pairing side is exercised end to end by `pairing/test/interop_sailplay.py` (run with `PAIR_SAILPLAY_DIR=<checkout> pairing/run_tests.sh`):
  its controller does pair-setup with PIN 3939, pair-verify, control frames up to 0x4000 bytes, derives the event and data-stream keys and
  seals an audio packet the way its sender does; all of it is accepted by the C receiver. It needs no authentication stub: pair-setup and
  verify do not involve the MFi chip, and `/auth-setup` is not performed by sailplay (it only has its own certificate-pinning logic in
  `accessoryauth.py`, not a verifier of the chip signature), so `/auth-setup` is checked against the independent oracle only.
* For wlcpd, `wlcpd/tests/interop_sailplay.py` (run with `make -C wlcpd test WLCP_SAILPLAY_DIR=<checkout>`) feeds our SYN packet, 0x1D01, 0x5703
  and 0x4301 to the phone-side parsers of sailplay (`iap2link.py`, `wire.py`, `body.py`, `wireless.py`), which accept them. A full run of the
  daemon against a simulated phone through the TCP bridge is also feasible (the phone side only needs the link framing and the message
  builders; authentication can be stubbed on our side for a host test by the fake signer that `tests/test_daemon.c` already uses, with the daemon
  built on the host through `wlcpd_run`), but it would repeat what `test_daemon.c` already does with our own link layer; the independent value was in the parsers and is covered.
* Licence: sailplay is GPL-3.0-or-later (compatible); we use it only at run time from the caller's own checkout and never copy it. The harnesses
  copy seven pure modules into a fresh temporary directory (so that its `__init__`, which imports ctypes based modules, is not executed) and delete it afterwards.
* hypercar (Kotlin + Rust core, GPLv3) and CarPToCarL (Kotlin, MIT) are also senders but need an Android or JVM build; not tried (more effort, nothing gained over sailplay for these layers).

## 7. What only a phone can settle

* Whether a phone accepts our SYN set when it is the one answering (SYN+ACK versus ACK only, L9), and whether it wants our detect bytes before its own (L1).
* Whether the phone expects the wireless component to carry its SSID as the name (I11), the duplicated sub-parameters (I9, I10), and the match action (I8).
* The exact numbering the phone accepts for WPA2 in 0x5703 (2 per both references, 3 in the unit's driver; W4).
* Which string the phone wants in 0x4301 parameter 4 (C4), and whether a factory unit that already runs its own AirPlay receiver wants 0x4301 from us at all (C10).
* Which secret the data-stream keys derive from (P33), and whether the MFi variant of pair-setup M6 (P16) exists in the form we guessed.
* Opus timestamp clock and AAC details are outside this change (see the survey).

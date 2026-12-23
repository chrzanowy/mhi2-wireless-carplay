# Wireless CarPlay settings app: design (production HMI, MU1161)

Status: phase A (daemon side) implemented and host-tested (2026-11-22, review fixes 2026-11-23): sections 2 and 3 describe the
files as implemented;
phases B and C open. Scope: the user-facing settings app in the factory Java HMI (J9) of MU1161 for
wireless CarPlay: five user settings, a status page with a restart button, persistence, and automatic clean-up of CarPlay
pairings of phones removed from the car's Bluetooth. It builds on the HMI package `wl` (`hmi/DESIGN.md`: virtual SI
device 0x574C, stand-in `DSICarplay`, session / request / reset files) and on the daemons `wlcpd`, `airplayd`,
`wlcp-bonjour`, `wlcp-guard` and the bridge library (`bthook`).

Owner's requirements (2026-11-17, refined 2026-11-22): a production app, not a test screen; English only; exactly five rows
on the main page; settings persist and apply by themselves (no SD card, no GEM confirm); no forget button and no phone list
(pairings of phones removed from Bluetooth are cleaned up automatically); engineering switches (mdnsd, firewall, receiver, client Wi-Fi, …)
stay GEM-only (since 2026-12-16/17 sound, microphone, video, display, metadata and bt-release are no switches any more); no cable-takeover or connection-type setting; the
AID map is not part of this app.

Ground rules:
- Each daemon exposes clean state and reads persisted settings. The app only reads state files and writes `settings` and
  `reset.request`; it never edits a daemon's own data (`peers`, `phones`, `bt-last-phone`) and never decides policy.
  Everything that matters works (and is testable) without the app.
- One writer per file. Every file is versioned `key=value` (first line `v=1`, LF only, unknown keys ignored, size-capped),
  written `.new` + rename (files in `/mnt/persist` also fsync'd).
- The factory SI device list stays where the user picks the phone for a drive (`wl` phase 1).
- Behaviour lessons come from observing another wireless CarPlay receiver package; no code of that package is used.

---

## 1. User-facing app

### 1.1 Menu placement (agreed with CP, 2026-11-22)

CP's pmcp-ui already replaces the one factory class that carries menus, `de.vw.mib.view.internal.AbstractViewHandler`
(byte-patched; guarded calls into `com.pmcp.ui.MenuHook`: init → attach, activate → refresh, deinit/destroy → detach,
fatalError → failure). Its attach acts only on view `SMI_SETUP_MAIN` on the 1280×640 canvas, finds every factory widget by
targetId first, stays factory if any is missing, and adds "AID navigation configuration" under **App-Connect → Settings**.
Only one JAR may carry `AbstractViewHandler`, so `wl` never patches it.

Chosen: an **extension point in pmcp-ui** (4.1). pmcp-ui looks up our optional class, which adds a second entry
"Wireless CarPlay" next to CP's and fills one page. Fallbacks (another view handler hooked by `wl`, a telephone menu item,
a hard key) are rejected: each adds a replaced or patched factory class. The factory Connection manager (SI list) stays the
per-drive selector.

Widgets are what CP clones from `SMI_SETUP_MAIN`: rows (label + value), drop-downs (at most 6 items), one popup, back.
One page of at most 6 rows (API 1, no scrolling) or 24 rows (API 2, a scrolling page, see 4.1a), no nested pages. The main page uses 5 (owner, 2026-11-22: the "Hide hotspot
active note" row was dropped; no factory class needs to be replaced for the app).

### 1.2 Main page "Wireless CarPlay" (6 rows)

| # | Label | Control | Values (default first) | Backing |
|---|---|---|---|---|
| 1 | Status | pressable row, value = one-line state (1.4) | – | opens the status view (1.3) |
| 2 | Wireless CarPlay | drop-down | On / Off | `settings` `wireless` |
| 3 | Connect automatically | drop-down | On / Off | `settings` `auto_connect` (the car opens iAP2 itself after ignition; today's `BT_CLIENT_ON` behaviour) |
| 4 | Phones | drop-down | All phones / Default phone only | `settings` `phones` (default phone = the factory Bluetooth "default telephone"; no picker) |
| 5 | Wi-Fi hotspot on at start | drop-down | On / Off | `settings` `hotspot_start` |
| 6 | Paired phones | pressable row, value = "CarPlay N, Bluetooth M" | – | opens the phones view (1.7), read only |

The setup-list entry shows the one-line state as its value. A choice shows the new value at once (the app's pending value);
the applied value comes from the files on the next refresh or user action; a failed write shows the old value and the
reason "Settings could not be saved." on the Status row. `Wireless CarPlay = Off` while a session runs asks first (popup
"This ends the running CarPlay." OK / Cancel).

What each setting does:
- Wireless CarPlay Off: the guard stops the receiver (as `RECEIVER_DISABLED`); wlcpd keeps running without the 0x4301
  start, so the phone stays on Bluetooth. Cable CarPlay is unaffected.
- Connect automatically Off: the car no longer opens the iAP2 channel to the last phone itself; the phone still connects
  when it opens Bluetooth on its own.
- Phones = Default phone only: only the factory default telephone gets wireless CarPlay; others stay on Bluetooth. If the
  car has no default telephone, or it is not known yet, or it was never seen on wlcpd's own Bluetooth link (so its address
  cannot be trusted), all phones are allowed and the status reason says "No default phone set - all phones allowed."
  (locking everyone out is worse). A phone whose own Bluetooth address is not known is let through after 10 s.
- Wi-Fi hotspot on at start Off: the guard no longer asks `wl` to switch the hotspot on; the user switches it in the factory
  Wi-Fi menu. `wl` never switches the hotspot off.

### 1.3 Status view

Pressing Status rebuilds the same page (no nested page): title "Wireless CarPlay status", rows:

| Label | Value |
|---|---|
| State | Off / Waiting for phone / Connecting / Connected / Cable (1.4) |
| Phone | phone name, or "-" |
| Reason | error text (1.5), or "-" |
| Version | `wl` JAR sha8 + daemon version from the status file |
| Licence | read-only: "GPL-3.0-or-later. Based on LIVI by Lasse Heitgres (github.com/f-io/LIVI)" (LIVI asks for the attribution in the Appropriate Legal Notices) |
| Restart wireless CarPlay | pressable; popup "Restart wireless CarPlay? A running CarPlay ends." Restart / Cancel → `reset.request` with `from=hmi` (same as the GEM button "WL Reset Wireless CarPlay") |

Back returns to the main page (handled in our model, 4.1). After Restart the Reason row reads "Restarting..." until a
refresh shows `reset.result` with our `seq` or 30 s pass ("No answer from the service.").

### 1.4 States

The app shows `state` from the status file (2.3), never its own guess:

| state | Text (main page value / State row) |
|---|---|
| off | Off (`wireless=off`, or the receiver switched off by GEM) |
| waiting | Waiting for phone |
| connecting | Connecting: <name> (BT link, Wi-Fi join, session offered) |
| connected | Connected: <name> |
| cable | iPhone on cable - wireless paused |

An error is shown in the Reason row and, while current or newer than 5 minutes, after the state on the main page
("Waiting for phone - Car Wi-Fi hotspot is off"). Status file missing → "Off" with reason "Wireless CarPlay is not
running."; heartbeat unchanged for 5 s → reason "Status not updated (service stopped?)."

### 1.5 Error texts (English, ASCII)

| Code | Source | Text |
|---|---|---|
| E_LATCHED | guard | Service stopped after repeated faults. Use Restart. |
| E_STUCK | guard | Service does not respond. Switch the ignition off and on. |
| E_NO_HOTSPOT | airplayd | Car Wi-Fi hotspot is off. |
| E_MFI | wlcpd | Authentication chip did not answer. |
| E_AUTH | wlcpd | iPhone refused authentication. |
| E_PAIR_REFUSED | airplayd | Pairing refused - reconnect over Bluetooth and try again. |
| E_UNKNOWN_PEER | airplayd | iPhone knows another car identity. On the iPhone: Settings > General > CarPlay > this car > Forget This Car. |
| E_POLICY | wlcpd | <name> is not the default phone. |
| E_NO_DEFAULT | wlcpd | No default phone set - all phones allowed. |
| E_SESSION_TIMEOUT | airplayd | iPhone joined but CarPlay did not start. |
| E_PHONE_GONE | wlcpd | iPhone left the car Wi-Fi. |
| E_SETTINGS | wlcpd / guard / app | Settings file damaged - defaults used. / Settings could not be saved. |
| E_TIMEOUT | app | No answer from the service. |
| E_STALE | app | Status not updated (service stopped?). |

All texts live in one `Texts` class keyed by id, ASCII only.

### 1.6 Special situations

- **HMI restart**: the app holds no state of its own; at attach it reads settings and status. The daemons keep running; a
  running session continues and `wl` reports it on attach (`hmi/DESIGN.md`).
- **deinit → init without a new setup** (CP lesson): attach comes again; the entry comes back with the last snapshot.
- **No guard running** (BT wrapper off, `BT_DISABLED`, install incomplete): no status file → "Off" + not-running reason;
  settings can still be changed and are read at the next start.
- **Kill switches**: `HMI_DISABLED` → nothing of `wl` loads. New `HMI_APP_DISABLED` → `wl` phase 1/2 run, no entry is
  added. CP's `/ramdisk/pmcp-ui-off` (one boot) switches off pmcp-ui and with it our entry.

---

### 1.7 Phones view (diagnostic, read only; user request 2026-11-29)

Purpose: the user sees side by side what our CarPlay code knows and what the car's Bluetooth list holds, so that a drift
between the two shows at once (also the fallback if a deletion in the Bluetooth menu cannot be observed directly).
Nothing on this view changes anything; there is no Forget (deleting a phone in the car's Bluetooth menu is the way).

Rows (Page.MAX_ROWS = 6; one row per phone, our phones file order, newest first):

| Label | Value |
|---|---|
| phone name (`pN.name`; else "Phone" + the last 2 bytes of its address, `..:E3`) | `CP yes/no  BT yes/no/?  <hint>` |

- `CP yes`: the phone has a CarPlay pairing (`pN.peer` not `-` and that peer is in airplayd's peers file); `CP no`: Bluetooth
  only so far.
- `BT yes/no`: in the last confirmed `bt-trusted` list (2.4); `?` while there is no confirmed list in this HMI start.
- hint: `default` (the factory default telephone), `forget 1/3` / `2/3` while auto-forget counts misses (2.6), `forget now`
  while it is marked deleted by `bt-deleted` and waits for rules 4-6 (2.6), `connected` while it has the session (the GEM
  table has no `connected`). While a forget all waits (`fall=1`, 2.6) every pairing goes at the next idle second; the GEM
  table does not show that yet.
- More rows than fit (API 1: 6 with the consent button, API 2: 24): the row before the button reads "+K more (see GEM
  status)"; the factory consent list page likewise ends in "+K more" (API 2 shows all of the factory's at most 10 entries). No phones: one row "No phones known yet".
- Pairings with no phones entry (peers only, e.g. made before the app existed): one row "Other CarPlay pairings: K".
- The main page's row 6 value: "CarPlay N, Bluetooth M" (N = pairings, M = phones in the last confirmed list, `?` unknown).
- Back returns to the main page. The same table is printed by the GEM status for the time before pmcp-ui has the page.

Data: `phones` (2.5) plus `pN.name=<percent-encoded, at most 32 bytes>` that wlcpd copies from `peer-seen` (the name
the phone gives in its CarPlay session); `bt-trusted` (2.4); airplayd's `peers` (only the count and the peer ids, read only).
The GEM status (`card/wlcp.sh.in`, `phones_table`, done 2026-11-30) prints this table in that format: the name decoded
(non-ASCII as one `?`) or `Phone ..:E3` (the last byte only), every phone (no 6-row limit), then `Other CarPlay pairings: K`
and `CarPlay N, Bluetooth M`; identifiers and addresses are never printed.

## 2. Files

### 2.1 `/mnt/persist/wlcp/settings` (writer: app; GEM may write it for recovery; readers: guard, wlcpd, airplayd, `wl`)

```
v=1
seq=5                        (each write: read, seq+1, write .new, rename)
wireless=on|off              (default on)
auto_connect=on|off          (default on)
phones=all|default           (default all)
hotspot_start=on|off         (default on)
```

Absent file or absent key = default = today's behaviour. Malformed file (the first physical line not exactly `v=1`, a line
without `=`, an empty key, a second `v=`, a bad value of a known key, a TAB, CR or other control character, empty, larger than
1 KB) → defaults + E_SETTINGS (readers never rewrite it); guard and wlcpd apply the same rules, and both parsers are tested
against the same fixture files (`test/fixtures/settings`). The guard reads it every round (counting the bytes while reading, no
fork) and publishes what it found in `/ramdisk/wlcp/app-state` (2.7); wlcpd reads the flash file only when that signature
changes, or every 30 s while the file exists; without a live guard wlcpd looks every 30 s (inode, size, mtime, ctime) and
reads it again every 60 s. A read error (not a missing file) keeps the last settings. Write rule (CP's for settings files): lock
`settings.lock` (create-exclusive; stale after 5 s, or dated 5 s or more ahead of a clock read after its date: the clock was set
back), write `settings.new`, fsync, rename, read back and compare; the HMI's own writers take turns (a mutex); on mismatch
the old file stays and E_SETTINGS is shown. Size ≤ 1 KB, readers refuse larger. Install and uninstall never touch `settings`,
`phones` or `pairing/`. The GEM status button ("WL status") lists `settings`, `status` (without the name) and the number of
`phones` entries (never an address).

`auto_connect` and the marker: bthook reads `BT_CLIENT_ON`. Once `settings` has `auto_connect`, the guard is the marker's
writer and keeps it in step with the key every round (one write per change; a marker made by hand while the key says off goes
again); the GEM button "bt-client" then writes the key, not the marker (one source of truth; card side, not done yet). Without
the key, or with a damaged file, the marker stays GEM-managed as today.

### 2.2 `/ramdisk/wlcp/status` (writer: wlcpd; guard only while wlcpd is not running; readers: app, GEM status)

```
v=1
writer=wlcpd|guard
hb=1234                      (+1 per write; wlcpd writes every second, the guard every round)
ver=<daemon version line>    (wlcpd: "wlcpd 2026-11-22 app-1"; guard: "wlcp-guard")
state=off|waiting|connecting|connected|cable
name=<pct-encoded UTF-8>|-   (phone of the session; "-" without one: the Bluetooth link has no name)
applied=<settings seq>       (0 = defaults: no file or a damaged one)
err=<code>|-
err_ts_ms=<monotonic ms>     (0 with err=-, and from the guard)
now_ms=<monotonic ms>        (wlcpd only: the time of this write, so the app can age err_ts_ms)
```

Rewritten every 1 s (RAM, `.new` + rename); wlcpd removes it at a clean exit. `state` comes from one pure C function
`wlcp_status_state()` (inputs: wireless, RECEIVER_DISABLED, the guard's err file, receiver-state, hmi/session, the Bluetooth
link, bt-phone age, E_SETTINGS, no default) → state + err, host-tested by table: `off` (wireless=off, RECEIVER_DISABLED, or the
guard reports E_LATCHED / E_STUCK of airplayd or wlcp-bonjour), `cable` (receiver-state `yielded`), `connected` (session file
`up`), `connecting` (session `offered`, a Bluetooth link, or bt-phone younger than 15 s), else `waiting`. err priority:
E_SETTINGS, E_NO_HOTSPOT (receiver-state `idle`), the newest event error (wlcpd's own or `airplayd.err`; not shown while
connected, cleared when a session comes up, E_POLICY also when the setting no longer refuses anybody), E_NO_DEFAULT. The guard
writes the file (`writer=guard`, `state=off`, `err=E_LATCHED|E_STUCK|-`, `name=-`, `applied=0`) every round while wlcpd does
not run, and removes it when it ends.

### 2.3 Commands: `reset.request` only

The app writes the existing `/ramdisk/wlcp/reset.request` (`v=1`, `seq`, `from=hmi`; `hmi/DESIGN.md` "Reset request")
and reads `reset.result`. No other command file: connect and disconnect of a session stay in the factory SI list.

### 2.4 Bluetooth trusted list `/ramdisk/wlcp/bt-trusted` (writer: `wl` Java; reader: wlcpd)

```
v=1
hmi=<HMI start ms>           (identifies this HMI start)
seq=<n>                      (+1 per published list)
complete=1                   (only written after a full list arrived from the factory service)
default=<bt>|-               (factory "default telephone"; - = none or unknown)
n=2
t0=aa:bb:cc:dd:ee:ff
t1=...
```

Reader rules (wlcpd): at most 2 KB; `v=1`, `hmi` (digits), `seq`, `n` (at most 32) and exactly `t0..t(n-1)` required,
`complete` and `default` optional (absent = 0 / unknown); anything else malformed = list unknown. `default` is used for the
policy from any well-formed file; misses only from a confirmed one (2.6). The first well-formed file switches the phones map on.

Source (as built 2026-11-30, `BtTrustedPublisher`; review fixes R1): the phone module's own full list, the map
`HsmPhoneBluetoothServiceConnect.connectedDevicesTrusted` (the same map object the factory assigns to
`ASLPhoneData.trustedBTDevices`), read by reflection on the class of the registered phone target 5259 (`BtPort.trusted()`,
`hmi/DESIGN.md` "Bluetooth delete watch and bt-trusted": never `ASLPhoneData.getInstance()`, never a class initialised by
`wl`), on `wl`'s poll thread once a second, starting 30 s after target 5259 was first seen. The factory clears that map and
refills it **in place** at every `updateTrustedDevices`, so a single read can be empty or partial. `wl` calls nothing that
changes Bluetooth state. The file is written only from a non-null read in which every address is well-formed, with `n` 1..32,
after the same content (sorted, normalised `AA:BB:CC:DD:EE:FF`) was read twice in a row (an empty or partial read in the
middle of the factory's refill is never published), and only when that content differs from the last file written; an empty
list is never published. `default=-` always: the default telephone is not read yet. A stable empty list removes the file. No
listener data (phone module not up, `wl` off or detached, `HMI_DISABLED`, the switch `BT_DELETE_WATCH_OFF`, a fault of the
publisher) = no file = list unknown. Addresses only, no names; RAM only; `hmi` = `wl`'s start time, `seq` goes on over
detach/attach.

Why this source: the factory Bluetooth service is the owner of the trusted list and the default telephone and already
publishes both to the HMI. The alternative, reading btstack's persisted device database from the bridge library, would
need an undocumented, firmware-specific format and a bridge library change; rejected.

### 2.5 `/mnt/persist/wlcp/phones` (writer: wlcpd; readers: airplayd, GEM status)

Only what auto-forget needs, the map from Bluetooth address to AirPlay peer:

```
v=1
n=2
lhmi=<hmi of the last counted list>|-   (a list is counted once, also across restarts of wlcpd)
lseq=<its seq>
lboot=<boot id of the unit boot in which the last list was counted>|-
p0.bt=AA:BB:CC:DD:EE:FF
p0.peer=3f2a...|-            (peer identifier, lower-case hex as in the peers file; - = no CarPlay pairing seen yet)
p0.miss=0                    (confirmed lists without this phone, 2.6)
p0.miss0=<hmi of the first counted miss>|-
p0.miss0boot=<boot id of the first counted miss>|-   (files without lboot / miss0boot are read; the boot is set from the next miss)
p0.listed=0|1                (seen in a confirmed list at least once; only such a phone can miss)
p0.del=1                     (optional, only when set: deleted in the car's Bluetooth menu, bt-deleted; due at once, 2.6)
p0.name=<pct, <= 32 bytes>   (optional: the name of its last peer-seen, cut at a whole escape; a bad value is dropped)
dhmi=<hmi>  dseq=<seq>       (optional, file level: the (hmi, seq) of the last bt-deleted handled; a file is handled once)
fall=1                       (optional, file level, only when set: a delete all / factory reset was handled and "forget all"
                              is still to be done, 2.6)
```

Readers accept files without the optional keys (airplayd reads only `pN.bt` and `pN.peer`). When 16 entries with long pairing
identifiers would not fit in 4 KB, the `pN.name` lines are left out.

At most 16 entries (= airplayd's peer limit), oldest first; a new one replaces the oldest without a peer, none is pushed out
when all have one. Written (mode 0600, fsync) only on change and only once a well-formed `bt-trusted` was seen or the file
already exists (without the app nothing is written to flash); never while a Bluetooth link is between accept and 0x4301 or
the session link is being set up (at most 60 s per link; written in the next idle second); at most 4 KB. A damaged file is started empty (nothing is
forgotten on its account). Peer per Apple ID: several phones may name one peer. Entries come from the Bluetooth link
(`bt-phone` younger than 15 s, or wlcpd's live link); `peer` only from a `peer-seen` whose `bt` names an entry that exists
and that has a link at that moment, or when the same mapping comes in two `peer-seen` events (addresses compared in either
byte order: the factory HMI and the Bluetooth stack may not agree on it).

### 2.6 Automatic forget (wlcpd decides, airplayd removes)

When a phone is removed from the car's Bluetooth trusted list, its CarPlay pairing entry in `peers` is removed. Never
`pi`, `pk.hex` or `ltsk`. Two paths make a phone due:

- **Immediate (2026-11-30, user decision 2026-11-29, also for "delete all" and the Bluetooth factory reset):** `wl` sees
  the user delete phones in the car's Bluetooth menu (`hmi/DESIGN.md` "Bluetooth delete watch": request, response with
  result 0, then two equal trusted-list reads without the phones, all within 30 s) and writes `/ramdisk/wlcp/bt-deleted`:

  ```
  v=1
  hmi=<HMI start ms>
  seq=<n>                    (+1 per event of this HMI start; each event replaces the file, .new + rename)
  why=one|all|factory        (one: exactly n=1)
  n=<1..32>
  t0=AA:BB:CC:DD:EE:FF       (one: the requested address; all / factory: the stable trusted list read before the request)
  ```

  wlcpd reads it when it changes and takes it only when well-formed (the first line exactly `v=1`, `hmi` digits, `seq`,
  `why`, `n`, exactly `t0..t(n-1)`, no control characters, at most 2 KB) and new. **Never replayed** (review F7): a file is
  new only when its `(hmi, seq)` is neither the `(dhmi, dseq)` of `phones` nor the one in `/ramdisk/wlcp/bt-deleted.done`
  (another `hmi`, or a higher `seq` of the same one). wlcpd writes `bt-deleted.done` (`v=1`, `hmi`, `seq`; RAM, so it lives
  exactly one unit boot like `bt-deleted` itself; retried every second when the write fails) as soon as it handled a file, so
  a restart of wlcpd in the same boot never handles it again, also when `phones` was not written (no `bt-trusted` seen yet, a
  write error). A file whose `hmi` is older (numerically smaller) than the newest HMI start wlcpd saw in this boot (`bt-trusted`,
  `bt-deleted.done`) is ignored. wlcpd does not delete `bt-deleted`: `wl` may have replaced it between wlcpd's read and a
  delete, and the event would be lost.

  A `why=all|factory` file is taken only when at least one of its addresses is a `phones` entry (either byte order, case
  ignored; review N3): a real delete all names phones that had a Bluetooth link here. Otherwise it is ignored with one log line
  (`names no phone known here: ignored`) and recorded in `bt-deleted.done`, so it is not taken later either.

  Every `phones` entry whose address is listed (either byte order) gets `del=1` and is due at once: no miss count, no HMI-start
  or boot rule, `listed` not needed. Rules 4-6 below still apply (link, session, cable, shared peer, airplayd or
  `forget.pending`).

  **Delete all and the Bluetooth factory reset remove every wireless CarPlay pairing** (user decision 2026-11-29, review F9):
  also pairings no `phones` entry names (made before the app, or never mapped) and pairings shared with phones outside the
  snapshot. wlcpd sets `fall=1` in `phones` and, once the single forgets of the marked phones are done and rule 4 holds (no
  session, the cable does not have the unit, **no** phone has a Bluetooth link), sends `forget all` to airplayd's command port
  (airplayd/IPC.md: the table emptied, an **empty** peers file, every verified connection ended, never `pi`, `pk.hex` or
  `ltsk`). Answer `ok` = done; no answer within 3 s or airplayd not running: an `all=1` line in `forget.pending`, applied at
  airplayd's next start (after the `peer=` lines; a leftover `.work` keeps the pairings `phones` names again); any other answer:
  tried again in 60 s. Done: the marked entries are dropped (and `bt-last-phone` when it holds one of them), every other entry
  keeps its phone with `peer=-`, `fall` goes.

  **Seen again = cancelled** (review F8; also with no `bt-trusted` at all): a phone marked `del` keeps its pairing when, after
  the mark, (a) a later `bt-trusted` (another `(hmi, seq)` than the one current when the event was taken; the first list a
  restarted wlcpd reads does not count) lists it, (b) it has a Bluetooth link (`bt-phone` or wlcpd's live link) after a second
  without one since the mark (a link from before the deletion may still be ending), or (c) a `peer-seen` names it (`bt`) with a
  `ts_ms` newer than the mark (the mark time of an entry read at wlcpd's start is that start) **while that phone has a
  Bluetooth link of its own** (`bt-phone` or wlcpd's live link) at that moment (review N1: a session alone proves only that the
  phone still holds its CarPlay pairing, and a phone without a Bluetooth bond may still join the hotspot over Wi-Fi; a re-paired
  phone always has a link). A session without that link is logged (`has a CarPlay session but no Bluetooth link: not taken as
  paired again`) and changes nothing. A waiting forget all (`fall`, or the `all=1` line wlcpd wrote or found in
  `forget.pending`) is given up when any phone is seen in that way: a later list with any phone, any link after a second without
  one, a newer `peer-seen` whose phone has its own link at that moment; the `all=1` line is then taken out of
  `forget.pending` (the single `peer=` lines follow their own rule). A damaged file, an old `(hmi, seq)` or an address with no
  entry changes nothing.

  **Deliberate exception** (review F10): the immediate path gives up the slow path's rule "the HMI writer alone cannot make a
  phone due" (rule 3, two HMI starts and two unit boots). One well-formed, new `bt-deleted` in `/ramdisk/wlcp/` (root-only RAM
  directory; written by `wl`, or by any root process on the unit) makes the listed phones due at the next idle second, and a
  `why=all|factory` one removes every pairing. This is accepted because the event is an explicit user deletion in the car's
  menu that `wl` confirms three ways (request, response 0, two equal list reads without the phones) and wlcpd validates strictly
  (format, known phones only, a forget all only when the file names at least one known phone (N3), rules 4 and 5 for single
  phones, rule 4 for forget all, never replayed).

  **Emergency stop** (review N2): the GEM switch `BT_DELETE_WATCH_OFF` stops `wl` (`hmi/DESIGN.md`) and also the daemons'
  immediate path. While `/mnt/persist/wlcp/BT_DELETE_WATCH_OFF` exists, wlcpd accepts no `bt-deleted` (one log line; recorded in
  `bt-deleted.done`, so it is not taken after the switch either) and acts on no `del=1` mark and no `fall=1`: the marks stay in
  `phones`, and once the file is gone they go on under the rules above. wlcpd looks at the file (one stat) at most once a second
  and only while a `bt-deleted` is to be accepted or a mark or `fall` waits. A forget already sent to airplayd is not called
  back. airplayd, at its start, leaves a `forget.pending` (or a leftover `.work`) holding an `all=1` line as it is and applies
  nothing of it while the file exists (its `peer=` lines wait too); the next airplayd start without the switch applies it. The
  switch does **not** stop the slow path: a phone due by rule 3 still goes (no new misses are counted without bt-trusted). Nothing may rely on the
  old two-boot guarantee for phones that have a `del` mark or while `fall` is set.
- **Slow (backstop for removals with no event: `wl` not attached, the watch off, a native removal):** rules 1-3 below.

Safety rules (all must hold):
1. Only a list with `v=1`, `complete=1`, `n ≥ 1` and a new `(hmi, seq)` counts (same `hmi` and a `seq` not above the last
   counted one = not new). Missing, partial, empty, malformed or oversize file = list unknown = nothing changes. (An empty list is never trusted, so deleting the last phone from
   Bluetooth leaves its pairing; harmless.)
2. A counted list without the phone adds one miss, only for a phone that was in a confirmed list before (`listed`); any list
   (also a partial one) or link that shows the phone (in the list, `bt-phone`, the live link, a `peer-seen`) sets `miss=0`.
3. Slow path only: remove only after **N = 3** misses that come from at least **2 different HMI starts** (`miss0` differs from the `hmi` of the
   last counted list) AND at least **2 unit boots** (`miss0boot` differs from `lboot`), so one bad start cannot remove anything
   and the HMI writer alone cannot either: the boot id is wlcpd's own, `/ramdisk/wlcp/boot-id`, made once per boot (no boot id:
   no list is counted).
4. Never while the phone has a Bluetooth link; never while any session runs (hmi/session) or the cable has the unit
   (receiver-state `yielded`): a session or the cable cannot be tied to one phone, so nothing is done then. A due phone is
   handled at the next idle second.
5. A peer is removed only when every `phones` entry naming it is due (shared Apple ID); entries without a peer are just
   dropped. A peer with no `phones` entry is never touched, except by the forget all of a delete all / Bluetooth factory reset
   (immediate path above).
6. Removal: wlcpd sends `forget <peer>` (one UDP datagram) to airplayd's command port when airplayd runs (its pid file
   `/ramdisk/wlcp/airplayd.pid` names a live process); `ok` or `err not found` = done; no answer within 3 s, or airplayd not
   running: the peer is appended to `/mnt/persist/wlcp/forget.pending` (`v=1`, one `peer=<hex>` line each followed by a
   `bt=<bt>` line per phone that named it, ≤ 1 KB, fsync; not while a link is being set up), which airplayd claims at its next
   start (rename to `forget.pending.work`, apply, delete; a leftover `.work` is re-validated against `phones`, airplayd/IPC.md);
   a pairing whose phone is seen again (a link, any list showing it, its pairing in a new `peer-seen`) is taken out of the file
   before that; any other answer or a failed write: tried again in 60 s (one log line per failure streak). wlcpd then drops the entries and removes
   `bt-last-phone` when it holds this address (12 hex digits, either byte order). airplayd's peers file keeps an empty file for
   the last pairing (never deleted), and the guard restores only a missing peers file from `peers.bak` and copies an empty one.
   One log line per step in `wlcpd.log` / `airplayd.log`.

### 2.7 Other small files

| File | Writer → reader | Content |
|---|---|---|
| `/ramdisk/wlcp/bt-deleted` | `wl` → wlcpd | phones deleted in the car's Bluetooth menu (2.6, immediate path) |
| `/ramdisk/wlcp/bt-deleted.done` | wlcpd → wlcpd | `v=1`, `hmi`, `seq` of the last `bt-deleted` handled in this unit boot (2.6: never replayed after a restart of wlcpd) |
| `/ramdisk/wlcp/peer-seen` | airplayd → wlcpd | `v=1`, `peer=<hex>`, `bt=<bt>\|-`, `name=<pct>\|-`, `ts_ms=` (lines; mode 0600) at each verified session SETUP (fills `phones`); `bt` only from a Bluetooth record bound to that connection or an address-shaped `deviceID`, never guessed (airplayd/IPC.md) |
| `/ramdisk/wlcp/policy` | wlcpd → airplayd | `v=1`, `allow=<bt>`: written only while one phone is allowed (no file = every phone; `allow=all` read the same), so airplayd refuses a non-default phone that returns over Bonjour (SETUP 403, E_POLICY) |
| `/ramdisk/wlcp/airplayd.err` | airplayd → wlcpd | `v=1`, `code=`, `ts_ms=`, `detail=`; E_PAIR_REFUSED, E_UNKNOWN_PEER, E_SESSION_TIMEOUT, E_POLICY; removed at RECORD |
| `/ramdisk/wlcp/app-state` | guard → wlcpd | `v=1`, `pid=<guard>`, `wireless=on\|off`, `receiver=on\|off` (RECEIVER_DISABLED), `settings=absent\|ok\|bad`, `sig=<seq>/<wireless>/<auto_connect>/<hotspot_start>/<phones>/<bytes>` (`-` without a file); rewritten only when it changes, removed at the guard's end; wlcpd believes it only while that pid lives |
| `/ramdisk/wlcp/boot-id` | wlcpd → wlcpd | made once per unit boot (hex), for rule 3 of 2.6 |
| `/ramdisk/wlcp/wlcp-guard.err` | guard → wlcpd | `v=1`, `code=E_LATCHED\|E_STUCK`, `ts_ms=0`, `detail=<daemon>` while airplayd or wlcp-bonjour is latched or stuck |

The switch markers of `card/wlcp_card.py` `SWITCHES` stay GEM-only and unchanged, except `BT_CLIENT_ON` (2.1). New marker
`HMI_APP_DISABLED` is added to `SWITCHES`. No log of its own is added (it writes into `hmi.log` in `/mnt/ota/wlcp/logs`, 2 x 24 KB).

---

## 3. Daemon-side changes (each small, each with its own host test)

### 3.1 airplayd
- **D1 peer-seen** at each verified session SETUP. Test: `test_units` file content, `phone_sim` real SETUP → file.
- **D2 `forget <peer>`** on the command port: drop from the table, rewrite `peers` (`.new` + rename; the last peer leaves an
  **empty** file, never a deleted one, so the guard's restore from `peers.bak` cannot bring it back), end that peer's
  sessions, answer `ok` / `err not found`. At start, apply `forget.pending` before loading peers, then delete it. Test:
  3-peer fixture, forget middle, `.bak` rule, pending path.
- **D2b `forget all`** (2026-11-30, review F9) on the command port: every pairing out of the table, an **empty** `peers` file,
  every verified connection ended, `pi` / `pk.hex` / `ltsk` untouched; answer `ok` / `err peers file not written`. An `all=1`
  line in `forget.pending` does the same at start (a leftover `.work`: except the pairings `phones` names again). Test:
  `test_units` (3 peers, empty table, kept by `phones`, unwritable file, pending and `.work` with `all=1`), `test_media` ctl
  (`forget all`, usage errors), `app_e2e.py` (delete all end to end with the real wlcpd).
- **D3 policy gate** at SETUP: refuse a phone not in `allow`; no `policy` file = allow. Test: fixtures × SETUP.
- **D4 error file** for E_PAIR_REFUSED, E_UNKNOWN_PEER, E_SESSION_TIMEOUT (and E_POLICY of D3). Test: one per code
  (`test_units`), refused pair-setup / unknown phone / RECORD clears (`phone_sim`).

### 3.2 wlcpd
- **W1 settings reader**: re-read when the guard's `app-state` signature changes (or every 30 s while the file exists; without
  a live guard: a look every 30 s with inode/size/mtime/ctime, a read every 60 s), validate (malformed = defaults), keep the
  last settings on a read error, report `applied=`. No settings and no `bt-trusted`: no flash I/O in the loop.
  Test: parser table incl. garbage, oversize, missing keys; the shared fixtures; flash I/O counted (0 per round).
- **W2 phones + auto-forget**: merge `bt-phone` and `peer-seen` into `phones`; read `bt-trusted`; apply 2.6. Test: rule
  table (unknown list, partial, empty, 3 misses in one HMI start = no removal, many lists over several HMI starts in one boot =
  no removal, 3 misses over 2 starts and 2 boots = removal, reappear resets, shared peer, linked phone kept, receiver off →
  pending, a phone seen again leaves pending, nothing written while a link is set up).
- **W3 policy at 0x4301**: pure `policy_allows(settings, default, bt)`: `wireless=off` → no; `phones=all` → yes; default
  unknown or not seen on our own link → yes + E_NO_DEFAULT; the phone's address unknown → held at most 10 s, then yes; else
  bt == default (either byte order). Refused: no 0x4301, E_POLICY, the phone stays on Bluetooth; write
  `policy`. Running sessions are never ended by a policy change. Test: truth table.
- **W4 status writer** (2.2) with `status_state()`. Test: state table, hb, stale inputs.

### 3.3 wlcp-guard (ksh, no printf/tr/cut, `while read`)
- **G1** `wireless=off` → receiver off as with `RECEIVER_DISABLED`.
- **G2** fallback status while wlcpd is latched, stuck or not started (`writer=guard`, `err=E_LATCHED|E_STUCK`).
- **G3** `hotspot_start=off` → no `hmi-hint` `hotspot=want`; on (default) = today.
- **G4** keep `BT_CLIENT_ON` in step with `auto_connect` when the key exists (2.1).
- The guard's peers backup: an empty peers file is copied to `peers.bak` like any other, only a missing one is restored (2.6).
- `app-state` for wlcpd (2.7); `policy` removed while wlcpd does not run; the receiver-off reason names both causes when
  `RECEIVER_DISABLED` and `wireless=off` hold together.
Test: the guard's shell harness (`test/test_wlcp.sh`, ksh and mksh), one case per item, plus default off.

### 3.4 wlcp-bonjour
No change: it withdraws while `receiver-state` is not `listening` (covers `wireless=off` and the cable).

### 3.5 Bridge library (bthook), optional
- **B1** check `BT_CLIENT_ON` and `bt-last-phone` at each client-open decision instead of only at library start, so
  "Connect automatically" and auto-forget act in the same drive. Without B1 they act from the next ignition (bthook
  reads at btstack start); the app shows this as normal behaviour, no warning. Under `#ifdef WLCP_BTHOOK_BRIDGE` only.

---

## 4. Java side

### 4.1 The pmcp-ui extension point (CP's review applied, API 1)

CP owns the hook and widget cloning; WL owns the page content. CP ships the interfaces in package `com.pmcp.ui.ext` in the
pmcp-ui JAR, frozen per API number. API 1 = one setup-list entry + ONE page + one popup. Nested pages may come as API 2.

**4.1a API 2 (2026-12-12, CP prototype on branch `ui-scroll`, `ui/SCROLLING.md`).** `MenuHost.API_2 = 2`, `Page2` (24
rows, 16 popup items, `reveal`). One wl JAR for both pmcp-ui versions: `SettingsEntry.apiVersion()` returns 2 when
`Class.forName("com.pmcp.ui.ext.Page2")` succeeds, else 1 (an API 1 pmcp-ui skips an extension that says 2). wl names
`Page2` only as that string; the row limit comes from the agreed API (`AppModel.Ui.maxRows`). hmi.log: "attach: entry added
(api N)". An API 2 pmcp-ui that cannot make its extra slots skips the extension (then no wl entry for that HMI start).

**Lookup (CP, in `MenuHook.attach`, after CP's own entry exists):**

```
Class c = Class.forName("com.wlcp.hmi.SettingsEntry");   // guarded: Throwable -> no extension, one log line
Object o = c.newInstance();                               // guarded
if (o instanceof MenuExtension && ((MenuExtension) o).apiVersion() == MenuHost.API)
    ext.attach(host);                                     // guarded; other API -> skipped, one log line
```

Order: our attach after CP's entry exists; our detach before CP restores the factory widgets. `wl` not installed → the
lookup fails quietly; pmcp-ui not installed → `SettingsEntry` is never loaded.

**Interfaces (CP's source is authoritative; summary):**

```java
public interface MenuExtension {
    int apiVersion();                 // 1
    String id();                      // "wlcp"
    void attach(MenuHost host);       // every init, also deinit->init without setup
    void refresh();                   // activate of the view
    void detach();                    // deinit/destroy; drop every Entry/Page/Row reference
    void failure();                   // factory fatalError on the view; stop until next attach
}
public interface MenuHost {
    int API = 1;
    Entry addEntry(String label, String value, Runnable onOpen);
    Page  openPage(String title);     // on an open page: replaces its content (our in-app navigation)
    boolean canPost();                // false in API 1
    void  post(Runnable r);           // runs nothing in API 1
    void  log(String line);
}
public interface Entry { void setValue(String v); void setEnabled(boolean on); }
public interface Page {
    int TEXT = 0, BUTTON = 1, CHOICE = 2;
    int MAX_ROWS = 6, MAX_CHOICES = 6;
    Row  addRow(int kind, String label, String value, Runnable onPress);   // null beyond MAX_ROWS
    void setChoices(Row r, String[] items, int selected, ChoiceListener l); // same drop-down popup
    void confirm(String text, String ok, String cancel, Runnable onOk);
    void onBack(Runnable r);          // back key; our model decides (status view -> main, main -> host closes)
    void close();
    boolean isOpen();
}
public interface Row { void setLabel(String s); void setValue(String s); void setEnabled(boolean on); }
public interface ChoiceListener { void chosen(int index); }
```

Rules both sides keep:
- **Threading, no dispatcher**: `Entry.setValue` and `Row.*` are called only inside CP's callbacks (`attach`, `refresh`,
  `onPress`, `chosen`, `onBack`, `onOk`) on the HMI thread. Shown values are as of the last refresh or user action; this
  is acceptable because every row is rebuilt from the latest snapshot at each callback. Callbacks only read the snapshot
  and enqueue work: no file I/O, no waits, no sockets.
- **Navigation**: one page; Status rebuilds it via `openPage` on the open page; back is handled in our model.
- **Widgets**: WL sees only these interfaces; CP restores everything at detach.
- **Failure**: CP wraps every call in `catch Throwable`; one Throwable → CP logs `ext wlcp off: <Throwable>`, removes our
  entry and calls nothing of ours until the next boot. Our own guards come first.
- **Isolation**: `SettingsEntry` is the only class that references `com.pmcp.ui.ext` (`wl` must run without pmcp-ui). It
  has no static initializer or static fields, an empty constructor, and touches `wl` internals only inside method bodies.
- **hmi_startup.json**: CP does not touch it; neither does WL.
- **Timing**: the extension point goes into CP's RC after their v2.0 (owner agreed).

### 4.2 Classes (`com.wlcp.hmi`, same JAR `pmcp-wl-<sha8>.jar`)

| Class | Role |
|---|---|
| `SettingsEntry` | implements `MenuExtension`; load-safe shell that creates `AppView` by name (phase B) |
| `AppView` | the page logic behind it: checks kill switches; rebuilds rows from `AppModel` in each callback |
| `AppRuntime` | one instance per JVM: worker thread, snapshot (one volatile reference), work queue |
| `Clock`, `MonoClock` | time for timers that no change of the unit's clock moves (`AppRuntime`, `AppView`, `WlRuntime`); file dates and log stamps stay on wall time |
| `AppModel` | pure: `(Status, Settings, pending choices, view)` → rows (label, kind, value, enabled, action id); host-tested |
| `SettingsFile`, `StatusFile`, `ResetPort` | parsers / writers on a shared `KvFile` (versioned key=value, size cap, `.new` + rename) extending `WlFiles` |
| `BtTrustedPublisher` | `BtPort.trusted()` (phone module's full list, read 30 s after its target appeared) → `bt-trusted` (2.4); its own guard; off with `BT_DELETE_WATCH_OFF` (done 2026-11-30) |
| `BtDeleteWatch`, `BtDeletePort`, `FactoryBtDsi` | read-only interceptors on the factory Bluetooth DSI (lock-free filter) → `bt-deleted` (2.6); switch `BT_DELETE_WATCH_OFF` for the whole feature (GEM "WL switch bt-delete") (done 2026-11-30) |
| `BtReconnect`, `BtReconnectPort`, `FactoryBtReconnect` | Bluetooth reconnect trace (read-only listener interceptor and attributes 10, 17 → `hmi.log` ` btrc `; switch `BT_TRACE_OFF`) and the priorised device (the session phone named to btstack; switch `BT_PRIO_OFF`, GEM "WL switch bt-prio"); `hmi/DESIGN.md` "Bluetooth reconnect" (done 2026-12-12) |
| `Texts` | English ASCII strings by id |

Existing `WlRuntime` / `WlState` / `CpRuntime` stay unchanged (the hotspot switch stays in phase 2's rules).

### 4.3 Threading and lifecycle

- Worker `wlcp-app` (daemon, minimum priority) starts at attach and stops at detach and at failure (interrupt + bounded
  join). Never two `AppRuntime`s or workers: attach stops a leftover worker first (generation counter), since
  deinit → init without setup happens.
- Per tick (2 s while attached, idle after 60 s without a callback): stat `status`, `settings`, `reset.result`; parse what
  changed; publish a new snapshot. Settings writes and `reset.request` are queued by callbacks and done by the worker.
- Staleness: `hb` unchanged for 5 s → E_STALE; no status file → not running.

### 4.4 Failure isolation and build

- Any Throwable in app code switches the app off for this HMI start; `wl` phase 1/2 go on. `BtTrustedPublisher` failing
  only stops the file (list unknown → no auto-forget).
- Kill switches `HMI_DISABLED`, `HMI_APP_DISABLED` (read at attach and every tick), `/ramdisk/pmcp-ui-off` (CP).
- No replaced factory class is added; `wl` keeps exactly one (SI `HsmTarget`). Classes replaced by CP JARs are never
  touched (list in `hmi/DESIGN.md`).
- Build (CP rules): package `com.wlcp.*`; RefCheck against the unit's `lsd.jar` plus a `com.pmcp.ui.ext` stub; class
  version 46; reproducible JAR; J9 CDC 1.1 rules of `hmi/DESIGN.md`.
- Budget: `wl` is 37 KB; the app adds at most 20 KB (JAR ≤ 57 KB, build-checked). Heap (`-Xmx46m` for the whole HMI): no
  static caches, snapshot ≤ 8 KB, one extra thread, no allocation per idle tick.

---

## 5. Lessons from the comparable app (what we do better)

1. Heartbeat and staleness in the status file; theirs leaves a ghost device when the daemon dies.
2. Clear errors with reasons instead of factory states only.
3. Pairing clean-up tied to the factory Bluetooth list with confirmation rules, never touching the identity (`pi`/`ltsk`),
   empty-file rule against `.bak` resurrection.
4. One policy function with a real owner (wlcpd), mirrored to airplayd.
5. Feature-off means off: no replaced factory class for the app; kill switches checked every tick.
6. Fail closed to factory: the host finds every widget first; `SettingsEntry` is load-safe by construction.
7. Bounded log: `/mnt/ota/wlcp/logs/hmi.log` (2 x 24 KB) with an `app ` prefix.

---

## 6. Delivery through CP's card

- The app ships inside `pmcp-wl-<sha8>.jar` (no new JAR, no `lsd.sh` change), reaching the unit only through a CP card
  (`HMI_BOOT`, sha-pinned, button 4 trial start + Confirm). Few JAR releases, each a tested batch.
- Settings change at any time without a card. The daemon changes of section 3 ship with the WL install (WL repo, own card).
- Compatibility: the JAR tolerates older daemons (no status file → not running, hint "update wireless CarPlay"; unknown
  keys ignored both ways); pmcp-ui without the extension point never loads `SettingsEntry`; another API number skips it.
- Logs: none persistent; nothing new for CP's main-menu-9 log-clear.

---

## 7. Phased plan

### Phase A – daemon side (host only)
Order: W1 settings → W4 status (+ G2) → D1 + W2 phones → D2 + auto-forget (2.6) → W3/D3 policy → D4 errors → G1/G3/G4 →
(B1 optional, separate review; not done). Tests: unit tests per item (section 3), plus one end-to-end host script
(`test/app_e2e.py`, run by `airplayd/test/run_tests.sh`): fake bt-phone →
peer-seen → phones entry → state connected → `bt-trusted` without the phone over 2 fake HMI starts → peer removed,
`bt-last-phone` removed, state waiting. Targeted tests only, no card build. Exit: formats documented in `airplayd/IPC.md`
and the wlcpd README; GEM status lists settings, phones, status. A GEM-only car check is possible (write `settings` by
hand, read `status`).

Phase A as done (2026-11-22): D1-D4 (`airplayd/src/appfiles.c`, `ap_ident.c`, `ctrl_conn.c`, `ctl.c`), W1-W4
(`wlcpd/wlcp_app.c`, hooks in `wlcp_phase.c` and `wlcpd_core.c`), G1-G4 and the empty-peers backup rule (`unit/wlcp-guard.sh`),
WL status lists the files (`card/wlcp.sh.in`), the card keeps wlcpd's `app_*` keys at their defaults. Not done in phase A:
B1; the GEM button "bt-client" writing the key instead of the marker; the marker `HMI_APP_DISABLED` in `SWITCHES` (with
phase B). Default off: without `settings` and `bt-trusted` every phone is allowed, no policy, phones or forget file is written,
`BT_CLIENT_ON` and the hint are untouched; the only new outputs are RAM files (`status`, `peer-seen`, `airplayd.err`,
`wlcp-guard.err`). Tests: `wlcpd/tests/test_app.c`, the policy and note hooks in `tests/test_daemon.c` (whose daemon tests now
run with the app layer on and no files), `airplayd/test/test_units.c` and `phone_sim.py`, `test/test_wlcp.sh` (guard),
`test/app_e2e.py`.

### Phase B – Java against a fake host (host only)
`AppModel` table tests (every state × view, pending/applied values, 6-row limit), file classes on the phase A fixtures,
`SettingsEntry` + `AppRuntime` against a fake `MenuHost` from CP's interface source (records calls, asserts that widgets
are touched only inside callbacks, `canPost()` false, `addRow` null at 7, `openPage` replace, back, Throwable injection,
deinit → init without setup, no second worker), class-load test of `SettingsEntry` with `wl` internals missing,
`BtTrustedPublisher` against fake factory Bluetooth events (full list, delta ignored, no list = no file). Find in
`lsd.jar` the Bluetooth DSI attribute names and the hotspot notice path (open point 1). RefCheck, class version 46,
reproducible JAR, size check in the build.

Phase B as done (2026-12-04, against CP's frozen API 1 sources `ui/src/com/pmcp/ui/ext`, build-only class path via
`PMCP_EXT_SRC` in `hmi/build.sh`, never in the wl JAR): `SettingsEntry` (load-safe shell: no wl type at all, creates
`AppView` by name and uses it as a `MenuExtension`; the class-version-46 verifier loads the types it merges, so a wl type in
the shell failed the load without wl), `AppView` (pages, choices, back, Throwable -> off), `AppRuntime` (worker
`wlcp-app`, generation, volatile snapshot, job queue, `hmi.log` lines with the `app ` prefix), `AppModel` (pure rows),
`KvFile`, `SettingsFile`, `StatusFile`, `PhonesFile`, `ResetPort`, `Texts`; `WlRuntime.startedAtIfAny()` (bt-trusted `hmi`
check without creating wl). CP's host facts honoured: one entry inside attach only, `openPage` may return null,
`setChoices` from the CHOICE row's onPress, back = headline button (our handler closes on main), and the confirm note is
shown only on a page of at most 4 rows: both questions (Restart, Wireless CarPlay Off during a session) open a question page
(question row + Cancel row; OK in the popup). Tests: `hmi/test/com/wlcp/hmi/TestApp.java` (settings fixtures shared with
wlcpd and the guard, write rule with fresh and stale lock, files, AppModel tables, phones view limits, a fake API 1 host that
fails any widget call outside a callback, deinit -> init, one worker, Throwable -> off, class load without wl). Open: the OEM
icon is not wired to `Pages.open`: CP's `Pages.open` must run on the HMI thread and runs onOpen directly, but wl sees the tap
on its own poll thread (`wlcp-hmi`, session file); it stays log-only until a call on the HMI thread exists. `HMI_APP_DISABLED`
is read by the app but not yet a GEM switch. JAR size above the 57 KB budget of 4.4 (see the build output).

### Phase C – car (after CP's v2.0, with CP's experimental card)
Ask before building any card. WL hands CP the JAR + sha; CP builds the card with the extension point. `HMI_APP_DISABLED`
first, then:
1. Entry under App-Connect → Settings, five rows, Status view and back; HMI restart with and without a session.
2. Each setting applies without a card (wireless off/on, connect automatically, default phone only, hotspot at start).
3. Restart wireless CarPlay matches the GEM reset (`reset.result`).
4. Remove a phone from the car's Bluetooth menu: the pairing is removed at once (`btdel confirmed` in `hmi.log`,
   `bt-deleted` and `forget` in `wlcpd.log`); delete all and the Bluetooth factory reset remove every CarPlay pairing
   (`forget all`, an empty peers file); re-pair works. With `BT_DELETE_WATCH_OFF`: nothing new is removed (no bt-trusted, so
   the slow path counts no new misses), and a deletion wlcpd took before is held until the switch is on again; a phone already
   due on the slow path still goes. A deleted phone that comes back on wireless CarPlay without a Bluetooth re-pair keeps the
   deletion (N1).
6. `/ramdisk/pmcp-ui-off` and a forced app Throwable leave the factory page intact (`ext wlcp off:` in CP's log).

---

## 8. Open points

1. The default telephone attribute (bt-trusted `default=` is `-` until then). The trusted list itself: the phone module's
   full map (research `bt-delete-event-20261129.md`, section 2 rank 3).
2. Whether the factory SI list shows our device once per phone (`hmi/DESIGN.md` point 5).

- 2026-12-04: the OEM icon now opens the page through `Pages.request("wlcp")` (CP's thread-safe request; replaces the open point above).

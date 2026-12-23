# bthook (log, probe and register levels)

An `LD_PRELOAD` library for `btstack`, the Bluetooth stack process of the MU1161. It exists in three builds, selected by the wrapper's
level (`card/wlcp.sh bt-on <level>`), each level needing the previous one confirmed (see "Levels" below):

| level | `WLCP_BTHOOK=` | library | what it does |
|---|---|---|---|
| 0 | (none) | none (the wrapper only logs) | |
| 1 | `log` | `libwlcp_bthook.so` | only looks: identity check, RFCOMM slot table in a log; exports nothing |
| 1.5 | `probe` | `libwlcp_bthook_probe.so` | self-test of `dlsym(RTLD_NEXT)` and of everything the register mode relies on; interposes nothing, calls nothing in btstack |
| 2a | `arm` | `libwlcp_bthook_reg.so` | the two interposers and the start-up trigger are live; NO btstack function is called |
| 2b | `register` | `libwlcp_bthook_reg.so` | registers an RFCOMM channel (the lowest free one, normally 4) and two SDP records; the phone's RFCOMM open is refused |
| 2c | `bridge` | `libwlcp_bthook_bridge.so` | as 2b, plus the daemon bridge: a phone connection is accepted only when the daemon is reachable |
| 2c + client | `bridge` and `/mnt/persist/wlcp/BT_CLIENT_ON` | `libwlcp_bthook_bridge.so` | as 2c, plus the car opens the iAP2 channel to the last iAP2 phone itself (see "Client open"); default off |
| 2c + release | `bridge` and `/mnt/persist/wlcp/BT_RELEASE_ON` | `libwlcp_bthook_bridge.so` | as 2c, plus the car closes the open iAP2 channel (the phone's or our own client channel) when the phone asks for it in a wireless session (see "BT release"); the card has no button for it since 2026-12-17: every WL install creates the file (always on) |

Not installed anywhere yet: nothing here has been run in a car.

## What it does (stage 3a, `WLCP_BTHOOK=log`)

Only when `WLCP_BTHOOK=log` is in btstack's environment (otherwise the constructor returns at once):

1. Opens `/ramdisk/wlcp/bthook.log` (RAM, append, at most 64 KB, lines `[<monotonic ms>] text`). No log, no action. This is the log of
   `libwlcp_bthook.so`, `libwlcp_bthook_probe.so` and `libwlcp_bthook_reg.so` (unchanged); `libwlcp_bthook_bridge.so` logs to the eMMC
   flash instead, see "Log of the bridge library" below.
2. Identity check against the known btstack (sha256 `77d99b88...`, ET_EXEC at fixed addresses): ELF magic at `0x100000`,
   8 bytes of the internal RFCOMM registrar at `0x2035c0`, and the first **32** bytes of `RF_RegisterServerChannel`,
   `RF_DeregisterServerChannel`, `RF_SendData`, `RF_RespondChannel`, `RF_CloseChannel`, `SDP_AddRecord`,
   `SDP_RemoveRecord` (table `bthook_ids.h`, generated from the binary by `gen_ids.py`; all generated headers are in `firmware/<NAME>/`). Any difference: one line
   `identity mismatch at 0x...` and nothing else, ever. **Review F8:** the register mode (and the probe) additionally compare
   (`bthook_ids_reg.h`) `RF_FrameSize`, `RF_AdvanceCredit`, the RFCOMM frame builder `0x20b278` and event notifier `0x203ce4` (32 bytes
   each), the two PLT stubs (logCV, Channel constructor), the three trigger call sites with the threshold gates in front of them
   (windows of 12..48 bytes around `0x11ed10`, `0x11edac`, `0x11ee10`, the `ldrsh r3,[r0,#0x38]` readers at `0x11ecec`, `0x11ed88`,
   `0x11ec54`), the constructor call of `CON_BTSTACK_BTSERVICES` at `0x11e698` with its literal, and the address of the channel object
   itself (`dlsym(RTLD_DEFAULT, "__tracing__channel_CON_BTSTACK_BTSERVICES")` must be `0x2c2ffc`). Finally every mode that trusts the
   image checks, in its worker thread (slow: thousands of 256 byte reads, never in the constructor), the FNV-1a 64 hash of the whole first
   load segment (`0x100000`, 0x1b981c bytes: code, dynamic symbols, relocation tables; `bthook_text.h`): a mismatch is one log line and
   the mode does nothing further (log mode: no slot dump; register mode: no btstack call).
3. If it matches: one detached, low-priority thread logs the 6 server slots (16 bytes each at `0x494adc`, in use = bit 0
   of byte 13, slot n = channel n+1) 20 s after start and then once a minute, 6 times in all, then ends.

## Safety properties

- (plain library) No interposed symbol (the library exports nothing), no patched code, no write to btstack memory, no call into btstack.
- btstack memory is read through `write()` into a pipe, so an unreadable address gives an error, not a signal (also
  protects child processes that inherit `LD_PRELOAD`).
- The thread blocks all signals, lowers its priority to at most 5, and never touches stack state.
- Every failure path is silent: the library then does nothing. Every descriptor the library keeps (log, read-check pipe, wake pipe,
  bridge socket) is close-on-exec and **never 0, 1 or 2** (review F7): the constructor runs before `main`, and if the launcher started
  btstack with a closed standard descriptor the log file or a pipe end would otherwise become btstack's stdout/stderr (a log past its cap,
  or a pipe whose writer can block). Descriptors are moved with `fcntl(F_DUPFD, 16)`; one that cannot be moved is closed and the mode stays passive.

## Kill switches and guard marker (every mode)

- `/mnt/persist/wlcp/BT_DISABLED` or `/ramdisk/wlcp/bt-off` exists: the constructor returns at once, nothing is opened or written.
- `/ramdisk/wlcp/bt-registering` exists at start (an earlier registration died between its first btstack call and its end): the library
  stays passive, creates `/ramdisk/wlcp/bt-off` and logs one line. (`/ramdisk` is RAM: a reboot clears the marker and the switch;
  `BT_DISABLED` on `/mnt/persist` survives.)
- Both apply to every mode; with the variable unset or any other value nothing happens and no file is touched. After the mode is read, both
  `WLCP_BTHOOK` and `LD_PRELOAD` are removed from the process environment (review F13: a child of btstack must not load the library).

## Stage 3b: the register library (`WLCP_BTHOOK=arm`, `register`, `bridge`)

**Four libraries from one source** (the fourth, `libwlcp_bthook_bridge.so`, is described at the end of this section). `libwlcp_bthook.so` is stage 3a (exports nothing; `arm`, `register`, `bridge` and `probe` are ignored
there: one log line "<mode> mode is not built into this library"). `libwlcp_bthook_reg.so` (built with `-DWLCP_BTHOOK_REGISTER`)
contains the register modes and exports exactly two symbols, the two interposed C++ functions
`_ZN7tracing7Channel5logCVEsPKcz` (`tracing::Channel::logCV(short,const char*,...)`) and
`_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj` (the `tracing::Channel` constructor). In
that library the interposers only forward unless a register mode is armed, so `log` mode there is still passive (a pure
pass-through), but a deployment that wants zero interposition uses the plain library. It links `libsocket`.

**`libwlcp_bthook_bridge.so` (level 2c, review B-S7).** Same source, built with `-DWLCP_BTHOOK_REGISTER -DWLCP_BTHOOK_BRIDGE`; same exports,
flags and thunk check as the register library, but a different start-up rule. `libwlcp_bthook_reg.so` ends the process (`_exit(70)`) when the
real tracing symbols cannot be resolved, even before the mode and the kill switches are read. The bridge library resolves first, then decides:
both found, continue (kill switch: passive, forwarding works); neither found and no self answer (no `libiplcommon`, e.g. a child that inherited
`LD_PRELOAD`): passive, variables removed, one log line, no `_exit`; only one found, or a self answer: fatal as before.
Worker priority: the register library lowers its worker to priority 5 (as the plain and probe libraries); the bridge library does not:
its worker answers btstack's deferred RFCOMM open indications and pumps the data, so it keeps the priority it inherited from the btstack
thread that created it (never lowered) and only an inherited priority below 10 is raised to 10; the log says which (`bridge worker: ...`).
`libwlcp_bthook_probe.so` (`-DWLCP_BTHOOK_PROBE`) is level 1.5, see below.

**Log of the bridge library.** `libwlcp_bthook_bridge.so` writes `/mnt/ota/wlcp/logs/bthook.log` (eMMC, QNX6 filesystem `/mnt/ota`, writable while driving; all WL logs share
that directory and a 512 KB budget), at most 32 KB, plus one older copy `bthook.log.1`, so at most 2 x 32 KB. At start a file above
16 KB is renamed to `bthook.log.1` (replacing an older one) and a fresh file is started; while running, the line that would pass 32 KB
first moves the full file to `bthook.log.1` and goes into a fresh file. No log is opened when the filesystem of the directory has less
than 1024 KB free, or the directory does not exist (btstack never creates it; the installer / guard does): no log = no action, exactly
as when the log cannot be opened. The floor is checked again at every rotation; below it, or on any rotation error, only the logging
stops for this run, the library keeps working. `statvfs` and `rename` are found by name (`dlsym`, as `dladdr`), so the library imports
nothing beyond the probe's list. The other three libraries keep `/ramdisk/wlcp/bthook.log` and 64 KB, byte for byte as before; the
lines `FATAL: ...` and `no tracing library in this process` of the bridge library go to the same eMMC path (without the floor
check: one line, only if the directory exists).

**Levels 2a / 2b / 2c are the same library, three modes**, so that the first run with the interposers (2a) can be judged without any call
into the stack, the first call into the stack (2b: registration) without any phone data, and only then the daemon traffic (2c):
`arm` stops after the trigger (identity, text hash and threshold restore are logged; no btstack function is called); `register` registers and
then does nothing more (the worker ends; every open indication is refused unless the config marker `/mnt/persist/wlcp/BT_ACCEPT_NO_DAEMON`
existed at registration: then the phone is accepted, its data is dropped and counted, credits are advanced, no daemon connection is made);
`bridge` is the full bridge described below.

What it does, in order:

1. **Constructor** (before btstack's own static constructors): kill switch / guard checks, log, identity check (the 3a table plus
   the register-mode table `bthook_ids_reg.h` and the channel symbol, see above), resolves the real `logCV` and Channel constructor with
   `dlsym(RTLD_NEXT)`, starts one detached worker thread, then sets the armed flag. Any failure: passive.
2. **Threshold.** `startBtStack` only emits "Primary DID registered" if the channel threshold (`short` at `channel+0x38`) is `<= 1`,
   and `CON_BTSTACK_BTSERVICES` is constructed with 7. The Channel-constructor interposer calls the real constructor and then, if
   `this` is `__tracing__channel_CON_BTSTACK_BTSERVICES` (`0x2c2ffc`), writes 1 to `+0x38` (never raises it). Side effect: that
   channel logs everything it has, also lower levels, into btstack's normal trace output. (The channel object cannot be changed from
   the constructor of the library: it is built later, and its constructor would overwrite the value.) **The lowering is temporary
   (review F4):** the original value is saved, written back by the worker as soon as the start-up trigger has fired, when it gives up
   after 10 minutes, and on every other way out of the worker (only when the value is still the 1 we wrote), so the exposure is the
   start-up only. The worker thread has a 256 KB stack (it calls into the stack's sender and trace code).
3. **Trigger.** `logCV` is variadic, so its interposer is not a C function (a C wrapper cannot know how many stack words to pass on, and
   copying a fixed number would hand the real function truncated arguments for a longer call). It is a hand written ARM tail-jump
   thunk (file-scope `__asm__`, ARM mode, PIC: one pc-relative word to a hidden state struct, no GOT, no text relocation). It never
   touches r0-r3, sp or the stacked arguments and ends in `bx ip` to the real `logCV`, which therefore sees exactly the caller's
   registers and stack and returns straight to btstack. Scratch: `ip`, and `lr`, which is lowered by `0x11ed00` for three compares and
   raised back before the jump. When the return address is `0x11ed14` (the `bl` at `0x11ed10`, "Primary DID registered"), `0x11edb0`
   ("Failed to register primary DID record", site `0x11edac`) or `0x11ee14` ("DID disabled by configuration", site `0x11ee10`) it
   stores a non-zero word for that site (`streq lr, [ip, #8/12/16]`). The armed flag is NOT checked in the thunk (no spare register to
   load it with): the worker applies it (`trig_seen()`: nothing counts unless armed; first site in order wins). Slow path only if the
   real pointer is still NULL (resolved by the constructor normally): push r0-r3,r4,lr (24 bytes, alignment kept), call
   `wlcp_resolve_real` (dlsym RTLD_NEXT), pop, jump; if still NULL it returns 0 to the caller. The worker polls the sites every 50 ms
   (gives up after 10 min). Before the constructor ran the state is zero: the thunk resolves lazily and forwards.
   **Verification (review F5 and its list of missing tests):** the assembly lives in `logcv_thunk.h` and is executed, as it is, by
   `test/thunk_arm_test.sh`: a freestanding ARM harness (`test/thunk_arm_harness.c`) is built with the QNX cross compiler and run in a
   `linux/arm/v7` container (docker emulation; skipped with a note when docker or an image is missing, nothing is pulled). The harness
   is linked so that its own `bl` instructions sit at exactly `0x11ed10`, `0x11edac`, `0x11ee10`; it checks that the real function sees
   exactly the caller's r0-r3, six stacked words, sp and lr and that its result comes back, that r4-r11 survive, that exactly the matching
   site word is set (and none for six other return addresses), the slow path (resolver called with an aligned stack, installs the pointer,
   arguments still exact) and an unresolvable real function (returns 0, calls nobody). Two deliberately broken thunks (a changed site
   constant; a push list without r4) are caught. The host tests (x86_64/arm64) use a C stand-in (`wlcp_logcv_impl`, `-DWLCP_BTHOOK_TEST`)
   for the library logic around it. `build.sh` also runs `check_thunk.py` on the disassembly of the built library and fails the build unless
   the fast path has only ldr/add/sub/cmp/streq/bxne on ip/lr, no push/pop/bl/sp, no write to r0-r3, the three constants are exactly
   0x14 / 0xb0 / 0x114 with their stores, lr shifts by 0x11ed00 and back, the slow path has exactly the shape above with its `bl` on
   `wlcp_resolve_real`, the constructor interposer is one `b wlcp_ctor_c` and the two address helpers return the interposers' own
   addresses; the listing is written to `<out>/logcv_thunk.dis`.
   **Channel constructor:** its signature is fixed (`this`, `const string &`, `short`, `unsigned`; returns `this`), so a normal C
   wrapper is used: it calls the real constructor and then lowers the threshold, which needs code after the call.
4. **Worker, 300 ms after the trigger**: kill switch re-check, identity check again, text segment hash, then
   write guard marker `/ramdisk/wlcp/bt-registering` -> `RF_RegisterServerChannel(chan, svc, 7)` with a static zeroed 0x100-byte
   RfChannel (callback, `maxFrameSize` 0x13ab, priority 0) and a one-byte RfService 0 (auto) -> read back the id (4 after a unit start, 5 seen after a chip reset): if not 1 to 30,
   `RF_DeregisterServerChannel` and stop -> `SDP_AddRecord` iAP2 (`00000000-DECA-FADE-DECA-DEAFDECACAFF`, attribute `0x0004` patched
   with the id, name "Wireless iAP") -> `SDP_AddRecord` CarPlay (`EC884348-CD41-40A2-9727-575D50BF1FD3`, name "Wireless CarPlay") ->
   remove the guard marker. Any failure rolls back in reverse order (`SDP_RemoveRecord` for every record that was handed to
   `SDP_AddRecord`, also the one whose add returned non-zero after the stack had already inserted it (**review F11**: `0x2072cc`
   inserts, `0x204a58` can still fail); `RF_DeregisterServerChannel`) and also removes the marker. Every step and return code goes to the log. Class of Device is left alone (`cod` 0). All structures are
   static, writable (`.data`/`.bss`), never const and never on the stack, and are never freed (the library is never unloaded).
   The id check means an explicit id is never requested: the stack would not check the slot's in-use bit for it.
5. **RFCOMM callback** (runs in the stack's thread under its recursive lock; takes only a short mutex of its own, never a socket):
   event 1 (open indication, **review F6**): refused with `RF_RespondChannel(chan, 0)` when a connection is open or pending, and in mode
   `register` unless the config marker allows it; in mode `bridge` it is NOT answered in the callback: the worker connects to the daemon
   first (a fresh connection per phone link) and answers from its own thread, `1` when the daemon is reachable, `0` otherwise, so a phone
   is never accepted just to be dropped (an accepted-but-never-opened indication is forgotten after 30 s); 2 (open): reset the ring,
   flag open, wake the worker; 3 (close indication): ignored; 4 (closed): flag closed, wake the worker; 5 (data):
   `RF_AdvanceCredit(chan, 1)` first (always, even when the data is dropped), then the bytes are copied into a 16 KB ring;
   6 (packet handled): the packet goes back into the pool of 4. The ring has a generation counter (**review F12**): the worker discards
   the result of a send that raced with a reset, so a close + reopen can no longer leave the tail ahead of the head.
6. **Bridge** (mode `bridge`; worker thread only touches sockets): it connects (non-blocking) to `127.0.0.1:57342` as a
   client when a phone's open indication arrives, and again every second while the channel is open and the daemon went away; the ring is written to the socket as raw bytes (no framing), and bytes read from the socket go to
   the phone as `RF_SendData` packets: one `BtPacket` per `recv`, at most `min(RF_FrameSize, 1008)` bytes, from a static pool of 4
   packets (0x80 bytes each, see assumption 10) with their own data buffers. A packet is INUSE (`flags` bit 0) from before the call until event 6; with all 4 in flight the socket is not read
   (TCP back-pressure to the daemon). Return codes other than 2 from `RF_SendData` free the packet and count an error.

Limits (by design, kept simple): the daemon disappears while the channel is open: received RFCOMM frames are dropped whole and counted
(logged when the socket closes), the channel stays up; one connection at a time (a second open indication is rejected); no framing, so the daemon cannot see connect/close of the phone
except as socket close; the RFCOMM channel is not closed by the library when the daemon goes away; a packet whose event 6 never
arrives stays out of the pool; car-initiated iAP2 (`RF_OpenClientChannel`) only in the client open mode (below, default off); registration
happens once per process start.

### Client open (`libwlcp_bthook_bridge.so`, mode `bridge`, switch `/mnt/persist/wlcp/BT_CLIENT_ON`)

**Why.** When the car (re)connects the phone over Bluetooth (ignition on: the radio pages the known phone), the iPhone does not open the
iAP2 RFCOMM channel itself; the accessory has to. Behaviour observed on two other working receivers describes the same remedy, which this mode implements in our own code: SDP-query the phone for
its iAP2 service, open the RFCOMM channel it names, then bridge as for a phone-initiated channel.

**Switch.** On only when `/mnt/persist/wlcp/BT_CLIENT_ON` exists when the library starts (the card button "switch bt-client" toggles it;
btstack has to restart for "on" to take effect). Removing the file stops new attempts at once (checked before every attempt). The log says
which it is, right after "register mode armed": `client open mode off (no /mnt/persist/wlcp/BT_CLIENT_ON)` or `client open mode ON (...)`.
Off is the bridge of level 2c unchanged: none of the client code runs (only its read-only identity check, which the BT release shares), no
btstack function beyond the bridge's is called, nothing is read from or written to `/mnt/persist` by it (the bridged channel stays the server
channel; the only difference is that one log line). The mode is
not in `libwlcp_bthook_reg.so` (levels 2a/2b): every client addition is under `#ifdef WLCP_BTHOOK_BRIDGE`, so none of it is in the
other three libraries, and the client code imports nothing beyond the probe's existing list. The log and probe libraries are unchanged
(car-confirmed levels 1 and 1.5 stay valid). `libwlcp_bthook_reg.so` is not: the pending-open fixes of 2026-12 changed its RFCOMM callback and
worker, so the car results for levels 2a and 2b belong to the earlier build and **2a/2b are not confirmed for a new build of it**.

**It stays off** (one log line `client open mode off: ...`, the bridge runs normally) when: the file is missing; the marker
`/ramdisk/wlcp/bt-client-trying` exists (an attempt was running when btstack ended: crash guard for this boot); any entry of
`bthook_ids_client.h` differs (23 functions, code windows and literal words, `gen_ids.py --set client`); `dlsym(RTLD_DEFAULT, "bt")` is not
`0x2d5914`. The whole-text-segment hash of the worker still guards everything (a mismatch there stops the whole library, as before).

**Which phone.** The stored last iAP2 phone (or a new one, below): when a phone opens our server channel (event 2) while the
mode is on, its BD_ADDR is stored in `/mnt/persist/wlcp/bt-last-phone` (old file removed, new one created 0600; 12 hex digits in the byte
order the stack keeps, then a newline). The
log never shows an address: a phone is `#xxxx`, a 16-bit FNV-1a of its address.

**New phones (issue #11).** An iPhone does not always open its own iAP2 channel after a fresh pairing, so waiting for that could last for
hours: on a new install (no `bt-last-phone`), after a change of phone, or for the owner's phone after a passenger's. So, whenever the phone
of the client mode is not connected, it is chosen again: the stored phone when it is connected; otherwise the only device in the table in
state 3 (connected), with no other entry being set up or torn down, is tried as an iAP2 phone (a candidate, in memory only; log `... phone
#xxxx is the only connected device: tried as the first iAP2 phone` with nothing stored, `... tried as a new iAP2 phone` when the stored
phone is away). The attempt is the normal one (the delay, the phone wins, SDP, open). The candidate is stored in `bt-last-phone` (and
replaces the stored phone) only when an iAP2 channel to it opens: ours (`accepted our iAP2 channel: stored as the last iAP2 phone`) or the
phone's own. Two or more connected devices besides the stored phone: none is guessed; the stored phone connected: always that one. The
candidate's link goes down first: dropped. It answers the SDP query with no iAP2 service (an Android phone, a headset): dropped and not
tried again until btstack restarts (the last 4 such devices are kept), and it no longer counts as connected, so a headset that stays
connected does not keep a phone from being tried. The phone of the client mode is chosen only while no attempt, channel or daemon
connection of the bridge exists, so it never changes while an attempt runs (supervisor review F1). A passenger's iPhone that is the only
connected device gets our channel too; the policy of the settings app (only the default phone) still decides in airplayd whether it may
start a session, and the owner's phone, once it is the only connected device again, is tried and stored back.

**Trigger: the stack's remote device table, read only.** Chosen because it needs no new interposition, no lowered trace threshold, no
CMGR handler (a handler would be associated with the link and hold it, and its event layout is unverified) and no link of our own
(`CMGR_CreateDataLink` would page the phone when it is not connected). Every 500 ms the worker reads (through the pipe, like every other read)
the 4 entries of `BtRemoteDevice` at `bt+0x360` (stride `0x234`): state byte `+0x26`, address `+0x13`. The phone's entry in state 3
(connected) is "link up". Our attempt starts when
- the link of the last iAP2 phone has been up for 2 s (4 s before visit 5),
- no channel exists or was opened during this link-up (the phone's own open indication, our own channel),
- no other entry is in a transitional state (1, 2: being set up; > 3: being torn down). Behaviour report: two link set-ups at once crash the
  stack's Device ID client, so ours waits until the stack is quiet (`attempt deferred`, logged once per link-up),
- the daemon is reachable (we connect first, as the server path does before it accepts: a phone is never opened without a daemon),
- no kill switch, `BT_CLIENT_ON` still there, the marker `/ramdisk/wlcp/bt-client-trying` can be written,
- fewer than 3 attempts in this link-up, 5 s since the last failed one, 30 s since the phone said it has no iAP2 service.

**Sequence** (all calls from the worker thread, except `SDP_ParseAttributes`, see below):
1. marker `bt-client-trying` written, daemon socket connected (kept; nothing is read or written on it until our channel opens);
2. `SDP_Query(token, 0)` with a static 0x100-byte `SdpQueryToken`: `+8` the phone's `BtRemoteDevice*` (the table entry), `+0xc` type 6
   (service search attribute request, as SimClient and HF), `+0x10/+0x14` parameters (26 bytes: pattern { UUID128
   `00000000-DECA-FADE-DECA-DEAFDECACAFE` }, the phone's iAP2 service (our own record is `...CAFF`), at most 100 bytes, attribute list
   { `0x0004` }), `+0x18` our callback, `+0x36` = 4, `+0x3a` = 0. Expected 2 (pending);
3. SDP callback (stack thread, `event +0`, `token +8`): on 0x46 (response) it sets attribute 4 / UUID 3 / mode 0 and calls
   `SDP_ParseAttributes(token)` there, because the result buffer only lives inside the callback (every stock client does the same): 0 with
   `+0x3c` == 1 and `+0x40` == 1 gives the channel byte at `*(+0x44)` (1..30); 1 = "no iAP2 service" (30 s block; the parser's result
   starts as 1 at `0x1d0418` and stays 1 when attribute 4 with UUID 3 is not in the answer); 0x18 = the answer carries a continuation state
   (`0x1d0a68`: more parts would need `SDP_Query(token, 1)`, as SimClient does from its callback): not followed up, logged as
   `answer in several parts`, failed attempt (with at most 100 attribute bytes for one attribute this should not occur); anything else, 0x47
   or 0x48 (also: link gone) = failed attempt;
4. worker: the phone's entry still connected with the same address -> static 0x100-byte client `RfChannel` (separate from the registered
   server channel: a registered channel object cannot also be an outgoing one), zeroed, callback `+8`, `maxFrameSize` 0x13ab, priority 0 ->
   `RF_OpenClientChannel(rm, channel, chan, 7)`, expected 2 (skipped, the phone wins, when a phone indication is pending by then). Every
   other answer except 5 leaves nothing linked (0x12 parameters `0x277544`; 0x13 / 1 mux not ready `0x277654`; 0xc no mux / slot `0x2777f8`,
   `0x27799c`; a failed SABM send unlinks again `0x277720`): no `RF_CloseChannel`, failed attempt, retry. 5 = our object is already in a mux's
   channel list (`0x27789c`): the mode stops;
5. event 2 on our channel: the bridge now moves data on our channel (`RF_SendData`, `RF_FrameSize`, `RF_AdvanceCredit` on it, same packet
   pool, same ring), marker removed. Event 4 later: socket closed, no new attempt until the phone's link goes down and up again.

**Time limits and give-up.** 12 s per attempt. SDP not answered: the attempt is given up, but the token stays on the stack's list until
the stack answers (it is never reused or zeroed before that: no new attempt meanwhile; the late answer frees it). Open not completed:
`RF_CloseChannel(chan)`, then wait for event 4 before the object is reused. Note: a pending open has channel state 6 (`0x277908`) and
`RF_CloseChannel` only starts a disconnect in states 1/2, so for it the answer is 1 and nothing is cancelled: we then wait for the stack's
own event 2 (our channel is closed again at once, never bridged) or 4. The state is re-checked under our mutex right before every
`RF_CloseChannel`; the call is skipped when event 4 already arrived (remaining window: event 4 between check and call, then the stack finds an
empty slot and answers 1 without touching anything). Failed attempt: retry after 5 s, 3 attempts per link-up, then
none until the link goes down and up. "No service": 30 s block. No channel is ever guessed (one of the reports falls back to channel 1 when
SDP gives nothing; we do not: a wrong channel would open some other service of the phone). Codes that leave a stack object in an unknown
state stop the mode for the rest of the btstack run (`client mode stops`): `SDP_Query` other than 2 / 0x12 / 0x15 / 0x11 (those three come
before the token is queued: `0x1d0c98..0x1d0d74`; 1 at `0x1d0db8` means the token is already queued or in flight), `RF_OpenClientChannel` 5,
`RF_CloseChannel` 0x12 (only from the index check `0x202628`: impossible for our object). Even then, an open of ours that completes later
(event 2) is still closed once. Never more than one attempt, one token, one client channel.

**The phone always wins** over an attempt of ours that is not open yet: its open indication on our server channel is handled as before
(daemon first, then accepted); our SDP query is abandoned (its answer ignored) or our pending open is closed with `RF_CloseChannel`; if our
channel still reaches event 2 after the phone's indication, it is closed again and never bridged. Once our channel is open, a phone
indication is refused as busy (one bridge connection at a time, as before).

**Addresses and layouts used** (MU1161 btstack sha256 `77d99b88...`; disassembled with rizin; `bthook_ids_client.h` holds the bytes):

| what | where | status |
|---|---|---|
| `SDP_Query(token, mode)` | `0x1d0c20` | verified: checks token `+8` rm (rm `+0xc` == 1), `+0x18`, `+0x10`, `+0x14`, mode <= 1, type 2/4/6; rm state `+0x26` == 3 else 0x11; queues on rm `+0x1b8`; UUID128 in the pattern accepted (`0x1d13b0`) |
| `SDP_ParseAttributes(token)` | `0x1d0228` | verified entry checks (`+0x30`, `+0x34`, `+0x3a`); output fields `+0x3c/+0x40/+0x44` from the stock callers SimClient `0x24b5d4..0x24b648` and HF `0x246f08..0x246f88`; return 1 = "not found" (result starts as 1, `0x1d0418`), 0x18 = continuation state (`0x1d0a68`, token `+0x93` = 2) |
| SDP result dispatcher | `0x1cfdf0` | verified: event type `+0`, token `+8`, `token+0x18` called, rm `+0x22c` cleared first; 0x48 on L2CAP loss for the token in flight (`0x1d0118`) |
| `RF_OpenClientChannel(rm, id, chan, credit)` | `0x2774dc` | verified checks (id 1..30, `+8`, `+0xe` <= 0x3f, `+0xc` 23..0x13ab); 2 = linked and pending (state 6 at `0x277908`), as all 5 stock callers test; failure paths above verified to unlink or never link, 5 = already linked |
| `RF_CloseChannel(chan)` | `0x277410` | verified: 0x12 only for mux index `+0x5d` > 3 or slot `+0x5e` > 0x10 (`0x202628`); empty slot -> 1 (`0x2774ac`); state `+0x5c` 2, or 1 in our slot -> disconnect (`0x2032d0`); 4 -> 0x13; any other state (pending open = 6) -> 1 |
| `bt` (stack context) | `0x2d5914` | verified (exported data symbol, GOT slot `0x2c19a4`; every function above reaches it through that slot) |
| remote device table | `bt+0x360`, 4 x `0x234`, state `+0x26`, address `+0x13` | verified from the stack's own lookup `0x1d9b68` and ME_CreateLink `0x1dd4e4` (3 = connected, > 3 = in progress); states 1/2 = being set up inferred (ME_CreateLink sets 1 for an outgoing link) |
| remote device of a server open | RFCOMM event parms `+0xc` for events 1..4 | verified: notifier `0x203db4..0x203e10` puts the mux's remote device (`bt+0x1bc6ec+0xaf8*mux`, the same field the mux lookup `0x2026cc` compares) there |
| `SdpQueryToken` size | <= 0xb0 | inferred (SimClient's token at `+0x138`, its next own field at `+0x1e8`); we give 0x100 |
| rm `+0xc` == 1 | | unknown meaning (SDP_Query requires it); logged at link-up |

**Car test, what to look for in `/mnt/ota/wlcp/logs/bthook.log` (and `bthook.log.1`)**: `client open mode ON`; once, after the phone connected by itself:
`phone #xxxx opened its own iAP2 channel: stored as the last iAP2 phone`; then, after ignition off/on: `link of the last iAP2 phone #xxxx is up
(... byte +0xc = 1)`, 2 s later `attempt 1 of 3 ... SDP query`, `SDP_Query rc=2`, `SDP answer, event 0x46, SDP_ParseAttributes rc=0, phone's
iAP2 RFCOMM channel N`, `RF_OpenClientChannel(phone #xxxx, channel N) rc=2`, `client: rfcomm open (our channel)`, `our channel to phone #xxxx is
open ... bridging`. Anything else (`deferred`, `failed`, `no SDP answer`, `client mode stops`) is the information for the next step.

#### Reopen after the cable

**Why.** After a wired CarPlay session ends the phone stays connected over Bluetooth (calls, audio) but does not come back to wireless
CarPlay by itself; another receiver opens the Bluetooth iAP2 channel again a few seconds after the wired session. The rules above cannot:
during this link-up a channel already existed (or the 3 attempts were used), and the link never went down. airplayd therefore writes the
request file `/ramdisk/wlcp/bt-reopen` (`v=1`, `ts_ms=<airplayd monotonic ms>`, `.new` + rename) when the receiver listens again after it
gave way to the cable.

**What the library does** (worker thread, bridge mode): it looks for the file at most every 500 ms and removes it every time it sees it (one
request = one decision = one log line `bt reopen: request (airplayd ts_ms N) accepted: ...` or `... ignored: <why>`). It is accepted only as a
`v=1` request, with the client open mode on, the last iAP2 phone known and its link up, and NO iAP2 channel right now (neither the phone's
server channel nor our client channel, no open indication pending, no attempt of ours running, no earlier request still waiting, no kill
switch, `BT_CLIENT_ON` still there). With the client mode off the file is still removed (`ignored: client open mode is off`), nothing else.
Two more conditions for acceptance:
- **the receiver listens** (review F4): airplayd's state file `/ramdisk/wlcp/receiver-state` (`v=1`, `state=idle|listening|yielded`,
  `pid=`, `port=`) must be a `v=1` file with `state=listening`. Missing, another state, another format: `ignored: the receiver is not
  listening (...)`. It is read again right before the attempt starts; if a cable session took the receiver meanwhile, the armed request is
  dropped (`dropped: the receiver is not listening any more (...)`, gates back as on expiry);
- **rate limit** (review F3): at most one accepted request per 60 s (`ignored: rate limit: one accepted request per 60 s (the last one N ms
  ago)`) and at most 2 per link-up of the phone (`ignored: rate limit: 2 requests were accepted during this link-up already`; the count
  starts again at the next link-up). Ignored requests do not count.

Accepted: the two per-link-up gates are reset (the "a channel existed during this link-up" flag and the attempt counter) and the BT release
latch is cleared (see "BT release"). Everything else stays as in the list above, **including the 2 s link-up delay** (review F2: an armed
request waits until the link has been up 2 s; after a cable session the link is normally up much longer, so this costs nothing then): the
stack must be quiet (no other entry in a transitional state), the daemon reachable, the marker writable, 5 s after a failed attempt, and the
30 s "no iAP2 service" block is **not** reset (the phone said so less than 30 s ago; asking again sooner would only get the same answer, and
the armed request then simply waits for the block to end). The new round is an ordinary round: at most 3 attempts, then none until the link
goes down and up again or a new request comes. A request that cannot start an attempt at once (link up less than 2 s, stack not quiet,
daemon away, ...) stays armed for at most 30 s; it is dropped when the phone's link goes down (the normal link-up path takes over) or the
phone opens its own channel, and expires otherwise (`expired after 30 s without an attempt (last reason: ...)`); on expiry the two gates go
back to what they were before the request.

**Files of other processes** (review F6, request and state files alike, also `bt-last-phone`): read only as a regular file, opened with
`O_NONBLOCK` (a FIFO cannot block the worker) and, where the system has it, `O_NOFOLLOW`; at most 63 / 127 bytes. QNX 6.5 has no
`O_NOFOLLOW` (not in its `fcntl.h`): on the unit a symlink to a regular file is followed for reading, the regular-file check (`fstat`)
still refuses FIFOs, devices and directories. A request that is not a regular file is removed unread (`ignored: not a regular file (FIFO,
symlink, ...): removed unread`). The markers `bt-client-trying`, `bt-release-trying`, `bt-registering` (bridge library only; not in the plain, probe and register
libraries) and the file `bt-last-phone` are created fresh: the old entry is removed, then `O_CREAT | O_EXCL` (never
follows a symlink, never opens a FIFO; if something is put there in between, the marker is not created and the step is not done). No new
import.

**Known limit** (review F7, not fixed): a request file is renamed into place whole and taken by one reader; `bt-reopen` is written by airplayd,
`bt-release` by airplayd (`.new`) and wlcpd (`.wlcpd.new`, so neither can publish a half-written file of the other). Two requests at the
same moment can make one replace the other (one decision instead of two). Harmless for these requests (each is idempotent and rate
limited).

**Car test, what to look for** (after unplugging the cable, with `BT_CLIENT_ON`): airplayd's line `back from the cable: Bluetooth reopen
request written`, then in `bthook.log` `bt reopen: request (airplayd ts_ms N) accepted: link of phone #xxxx is up, no iAP2 channel (this
link-up had a channel, K attempts)`, `bt reopen: request ...: our attempt starts N ms after it`, and the usual sequence `attempt 1 of 3`,
`SDP_Query rc=2`, `RF_OpenClientChannel(...) rc=2`, `our channel to phone #xxxx is open`. `ignored: ...` says why nothing was tried (for
example `the phone's iAP2 channel is open`, `the link of the last iAP2 phone is not up`, `client open mode is off`); `expired` gives the last
reason the attempt could not start.

#### Page after a lost session

**Why.** The phone drops its Bluetooth link when a wireless session begins. When such a session is lost (the phone went silent, airplayd ended
it), the link is still down, no link-up comes and CarPlay stays away until somebody taps the car in the phone's Bluetooth settings (car
2026-12-23). airplayd's reopen request then has the line `page=1`; never for a session that the phone or the user ended.

**Switch.** `/mnt/persist/wlcp/BT_PAGE_ON` (card: "switch bt-page"), **off by default** until tested in a car, read for every request; needs
the client open mode. Unavailable in a btstack run (one log line at start) when a code window of `bthook_ids_page.h` differs or the marker
`/ramdisk/wlcp/bt-page-trying` exists (btstack ended during a page).

**What the library does.** A request with `page=1` while the stored phone has no link: one page of that phone, never a retry. Only with the
receiver listening, no kill switch, no channel or attempt of ours, at most one page per 120 s, none after 3 pages in a row without an iAP2
channel. Two link set-ups at once crash the stack's Device ID client, so the stack must be ready (`bt+0x271` <= 1) and every entry of the
device table free or connected, looked at under the stack's own lock, which is held until the page is queued. A busy stack: the request waits
at most 30 s. Another device that connects during the page (up to 5 s) cannot be excluded.

**Calls** (the stack's connection manager; the handler is 0x7c bytes, cleared by the stack, static here with a guard area behind it):
`CMGR_RegisterHandler` 0, `CMGR_CreateDataLink` 2 = page started / 0 = link is there, then event 1 (status 0 = link up, else failed, error at
+0x10, 4 = page timeout after 5.12 s) or event 3 (link gone). Failed: `CMGR_DeregisterHandler`. Up: the ordinary client open follows; our
handler stays until the iAP2 channel has come and gone (or none came for 60 s), then `CMGR_RemoveDataLink`, `CMGR_DeregisterHandler`: without
another channel (calls, audio) the link ends then. No event for 12 s: the same. A handler that cannot be removed is left alone, no page any more.

**Car test, what to look for** in `bthook.log`: `bt page: phone #xxxx is paged once ...`, `the link is up N ms after the page`, `our channel to
phone #xxxx is open`; or `the phone did not answer (error 4, page timeout)`, then look whether the radio shows a message. [unverified: that the
iPhone accepts the page; what the radio shows after a failed one: the stack reports it to the `bluetooth` application as "not found"]

### BT release (`libwlcp_bthook_bridge.so`, mode `bridge`, switch `/mnt/persist/wlcp/BT_RELEASE_ON`)

**Why.** Inside a running wireless AirPlay session the iPhone sends `/command disableBluetooth`. Every working receiver then drops the
phone's Bluetooth iAP2 link (Carlinkit about 2 s later); while the link stays up, the iPhone keeps showing "Connecting...". airplayd writes
the request file `/ramdisk/wlcp/bt-release` (`v=1`, `ts_ms=<airplayd monotonic ms>`, written as `.new` and renamed) when it gets that
command, and wlcpd writes the same file (through `.wlcpd.new`) when the Bluetooth link is still open a while after the session link
authenticated; this library then closes the iAP2 RFCOMM channel the phone opened to our registered server channel.

**Switch.** On when `/mnt/persist/wlcp/BT_RELEASE_ON` exists. It is read for every request (by hand it can be turned on or off without
restarting btstack; the card has no button for it since 2026-12-17 and every WL install creates it). Whether a release is possible at all is decided once, at library start, and logged right after the client line:
`bt release: available (switch read per request)` or `bt release: unavailable: <reason>`. Reasons: the client identity check failed (the
same 23 entries of `bthook_ids_client.h` and the `bt` symbol as "Client open"; that check now runs in bridge mode whether the client switch
is on or not, read only), or the marker `/ramdisk/wlcp/bt-release-trying` exists (a release was running when btstack ended: crash guard for
this boot). Everything is under `#ifdef WLCP_BTHOOK_BRIDGE`: nothing of it is in the other three libraries, and no new import is added.

**Sequence** (worker thread only):
1. the bridge loop looks for the request file at most every 500 ms (it wakes at least once a second). The file is read and removed every
   time, whatever the decision, so one request gives exactly one decision and one log line;
2. the request is accepted only when it is a `v=1` request (a regular file, see "Files of other processes" above), the switch exists, release
   is possible, no kill switch is present, an iAP2 channel is open, no release is pending or running, and this open of the channel was not
   released already. Otherwise: `bt release: request (airplayd ts_ms N) ignored: <why>`. The open channel is either the phone's server
   channel or (review F1) **our own client channel** (client open mode: at ignition and after the cable it is usually ours); for ours it must
   also be in the open state. The line says which: `accepted: RF_CloseChannel on the phone's iAP2 channel in N ms` or `... on our own iAP2
   client channel to the phone in N ms`;
3. accepted: `RF_CloseChannel` is due at once, in the next worker round (`WLCP_BTHOOK_RELEASE_DELAY_MS`, default 0 as another receiver; the tests use 300 ms). If the phone closes the channel first, or another
   connection opens meanwhile, the pending release is dropped (`pending release dropped: ...`);
4. when due, the channel is checked again (still open, still the same open), the marker `bt-release-trying` is written and
   `RF_CloseChannel(server channel)` is called, at most once per open. Answers as in the client table above: 2 (or 0) disconnect started,
   0x13 already being disconnected: wait for the close event 4; 1 the stack started nothing: marker removed, nothing more for this
   connection; 0x12 index check failed (impossible for a channel the stack opened): release stops for this btstack run; any other answer:
   logged, wait for event 4 as for 2;
5. event 4: handled as a phone-initiated close (daemon socket closed, nothing deregistered), marker removed
   (`the phone's iAP2 channel is closed (the server channel stays registered), marker removed`). If no event 4 comes within 60 s, one line;
   the marker stays, so after a btstack restart in this boot the release stays unavailable.

**Our own client channel** (review F1): the same steps, but step 4 goes through the client mode's own close (`cl_close`, log `client:
RF_CloseChannel (bt release) rc=N`): the channel state is re-checked under the mutex right before `RF_CloseChannel(client channel)`, the call
is skipped when its event 4 already came, 0x12 stops the client mode for this btstack run (marker removed), 1 = nothing started (marker
removed, nothing more for this open), otherwise the release waits for event 4 (`bt release: our iAP2 client channel to the phone is closed,
marker removed`). At most once per open of our channel (a counter of our opens, as for the server channel). The client mode then does not
open again in this link-up (its "a channel existed during this link-up" gate stays set), and the latch below keeps it from doing so after a
new link-up too.

**Latch** (review F1b, client open mode only): an accepted release sets it (`bt release latch set: no automatic client attempt until ...`,
once). While it is set the client mode makes no attempt of its own, also not after the phone's Bluetooth link went down and came back
during the running wireless session (`client: no attempt: a BT release in this wireless session holds the client mode back (...)`, once per
link-up). It is cleared (`bt release latch cleared: <why>`, once) by
- an accepted bt-reopen request ("Reopen after the cable"),
- the end of the wireless session: wlcpd's state file `/ramdisk/wlcp/session-iap2` (`v=1`, `state=identified|authenticated|restarting|closed`,
  `ts_ms=`) is gone or is a `v=1` file with `state=closed`. Read only, at most every 500 ms while the latch is set, a regular file only (as
  above). Any other content keeps the latch (a session state, an unknown format, a FIFO),
- a btstack restart (the latch lives in memory only).
Clearing the latch does not start anything by itself: an attempt still needs a link-up without a channel (or an accepted reopen request).

**Known limits** (not fixed): the release does not check which phone the open channel belongs to (review F5); with one phone connected over
Bluetooth that is the phone of the wireless session, with two phones a request from one session would close the other phone's iAP2 channel.
Two requests (airplayd and wlcpd) at the same moment: see "Known limit" under "Reopen after the cable" (review F7).

**The channel stays registered.** The stack has one channel close routine (`0x203794`, used for a local and a remote disconnect alike); for
a server channel (`+0x60` bit 0x200, server id <= 6) it puts the channel object back on its server's list (`0x203a5c`). The server slot is
only freed by `RF_DeregisterServerChannel` (`0x2042d4`, called only from `0x2779cc`), which the release never calls. So the phone can open
iAP2 again later, exactly as after it closed the channel itself.

**Car test, what to look for**: `bt release: available`; in a wireless session `bt release: request (airplayd ts_ms N) accepted`, right after it
`bt release: RF_CloseChannel rc=2: disconnect started`, then `rfcomm closed, reason N`, `the phone's iAP2 channel is closed`, `daemon socket
closed (rfcomm closed)`. The log never shows a Bluetooth address.

### Level 1.5: the probe (`libwlcp_bthook_probe.so`, `WLCP_BTHOOK=probe`)

Everything the register modes stake btstack's start on, and that no earlier level exercises (level 1 has no `dlsym` and no interposer),
is checked here without interposing anything. The probe defines neither `logCV` nor the constructor (its only export is the decoy function
`wlcp_probe_decoy`), so btstack's own calls go to the real functions. In the library constructor and again from a worker thread
(5 s later) it logs and checks:

- `dlsym(RTLD_NEXT)` answers for the real `tracing::Channel::logCV` and constructor: not NULL, the same as `RTLD_DEFAULT` (which cannot be
  ours), addresses, the object each lives in (`dladdr`) and the first 16 bytes of each function; neither lies inside the probe library;
- the semantics the interposers depend on: `dlsym(RTLD_NEXT, "wlcp_probe_decoy")` must be NULL (RTLD_NEXT has to SKIP the calling
  library; the failure mode "first definition in the global scope" would answer with the decoy) and `RTLD_DEFAULT` must find it;
- the constructor's and the worker thread's answers are identical;
- the whole identity check of the register mode (functions, code windows, channel symbol) and the text segment hash;
- every libc / libsocket function the register library imports can be found (its imports are bound lazily; `build.sh` fails when the
  register library imports something that is not in the probe's list).

Only when all of it passes the probe writes `/ramdisk/wlcp/bt-probe-ok`; `wlcp.sh bt-confirm` for level 1.5 requires that file, and level
2a cannot be installed before level 1.5 is confirmed. Any failure is a `FAIL:` line and a final `PROBE FAILED` line in `bthook.log`
(`BT save log` keeps it): level 2 must then not be installed. What the probe cannot show: that the interposers, once they DO define the
symbols, still get the real functions from `RTLD_NEXT` (it can only show that the lookup skips the calling object and finds the real
functions behind it), and that `dladdr` works at all on this unit (it says so when it does not).

### Assumptions only a car test can confirm

Taken from `bthook-3b-contracts.md` (static reading, no run) or about the platform:

1. `dlsym(RTLD_NEXT, ...)` finds the real `logCV` and Channel constructor behind the preloaded library on QNX 6.5 (review F5). Nothing
   proves it yet. The library can NOT degrade to pass-through without them: the exported constructor interposer has to build the 71 static
   trace channels, which only the real constructor can do (its code is in a library that is not in the research data). What the library
   does instead: it resolves both in its constructor, before btstack builds any channel; an answer that is NULL or equal to the library's
   own interposer (compared with pc relative own addresses: the thunk can never jump to itself) counts as "not resolved", and then the
   process ends with `_exit(70)` BEFORE `main`, after one `FATAL` line in the log (the crash guard of the wrapper then runs the factory
   btstack at the next start). The first level that loads the interposers (2a) therefore must not run before the probe (level 1.5, see
   below) has shown on the unit that both symbols resolve and that `RTLD_NEXT` really skips the calling library.
2. The Channel constructor returns `this` (ARM C++ ABI) and `short`/`unsigned` are passed as plain words; the threshold is the signed
   16-bit value at `channel+0x38`; `__tracing__channel_CON_BTSTACK_BTSERVICES` is at `0x2c2ffc` (exported data symbol, size 68).
3. `startBtStack` logs "Primary DID registered" only through the call at `0x11ed10`, return address `0x11ed14`; likewise the two
   fallback sites. The trigger fires on the first of the three, also on "DID registration failed" and "DID disabled".
4. After that point the stack is initialised enough for the RF/SDP API, and its API is callable from our own thread (each call takes
   the recursive stack lock itself); 300 ms is enough margin.
5. `RF_RegisterServerChannel(chan, svc, credit)`: `RfChannel` callback at `+8`, `maxFrameSize` at `+0xc` (23..0x13ab), priority at `+0xe`,
   sizeof about 0xb0 (we give 0x100, zeroed); `RfService` is one byte `serviceId`, 0 = auto-allocate lowest free, written back.
   Return 0 = success. Normally id 4 (slots 1-3 in use per the 3a log of the car); any id from 1 to 30 is used.
6. Deregister: `RF_DeregisterServerChannel(chan, svc)` works for rollback (returns 0xb while the channel is attached).
7. RfCallbackParms: event byte at `+0`, reason at `+4`, data length u16 at `+8`, union pointer at `+0xc` (data / BtPacket*); events
   1 open indication, 2 open, 3 close indication, 4 closed, 5 data, 6 packet handled.
8. The callback may call `RF_RespondChannel` and `RF_AdvanceCredit` directly (recursive lock; the stock callbacks do); open
   indication needs `RF_RespondChannel(chan, 1)`, 0 or 2 = ok; `RF_AdvanceCredit(chan, 1)` per data event keeps the phone's credits.
9. The data pointer of event 5 is valid only inside the callback (we copy it out at once).
10. `BtPacket`: data pointer `+8`, length u16 `+0xc` (must be `<= RF_FrameSize(chan)`, which returns 0 when closed), flags u16 `+0xe`
    bit 0 INUSE managed by the caller, header length byte `+0x10` = 0, node `+0` and `+0x14` owned by the stack; `RF_SendData` returns
    2 = queued and event 6 with the packet pointer follows; the data is not copied. **sizeof(BtPacket) is 0x64** in this build (review F1,
    from the binary: the mux initialises its own 20 packets with stride 0x64 at `0x202ccc`, and the RFCOMM frame builder `0x20b278`
    writes into the CALLER's packet: headerLen `+0x45`, FCS `+0x46`, tail pointer `+0x18`, tail length `+0x1c`, flags `+0xe`, the
    RFCOMM address / control / length bytes and the credit byte at `+0x5e..+0x62`, and the L2CAP layer prepends four more bytes
    below them). Every packet the library owns is 0x80 bytes (compile-time checked `>= 0x64`), zeroed before each use, in a pool
    between two guard areas; the worker checks guards and the 0x64..0x7f tails before every send and stops sending for good (one log
    line) if anything was written outside the 0x64 bytes. An earlier version of this library gave 0x30 bytes: the stack's header
    bytes then landed in the neighbouring packets and, from the fourth packet on, in the library's own SDP record.
11. `SdpRecord`: attribute count byte `+8`, attribute table pointer `+0xc`, class-of-device word `+0x10` (0 = unchanged), sizeof
    about 0x22 (we give 0x40); `SdpAttribute` = `{u16 id, u16 len, u32 value, u16 flags, u16 pad}` (12 bytes); first attribute id 1, ids
    ascending, flags are written by the stack; `SDP_AddRecord` returns 0 on success and refreshes the EIR itself.
12. Byte strings of both records are standard SDP encodings (128-bit UUID `1c` + 16 bytes; `0x0004` L2CAP + RFCOMM channel; string
    attribute with trailing NUL counted). No 128-bit record exists in this binary to compare with.
13. The CarPlay record content (UUID `EC884348-CD41-40A2-9727-575D50BF1FD3`, only attributes 1, 5, 6, 0x100) is enough for the phone;
    the UUID is from memory of public wireless CarPlay implementations, not from a capture.
14. A second registration of the same id does not happen: the library registers once; a btstack restart starts a new process and
    with it the library again.
15. A phone connects to channel 4 with the iAP2 service UUID, and the first bytes it sends are valid iAP2 for the daemon; nothing in the
    library parses them.

## Files

- `wlcp_bthook.c` source; `bthook_ids.h` generated function table; `gen_ids.py` regenerates / checks it
- `bthook_ids_client.h` the functions, code windows and literal words of the client open mode (`gen_ids.py --firmware NAME --set client --btstack FILE`)
- `bthook_ids_reg.h` the extra functions and code windows of the register mode (`gen_ids.py --firmware NAME --set reg --btstack FILE`); `bthook_text.h` the
  hash of the first load segment (`--set text`)
- `logcv_thunk.h` the two interposers as ARM assembly (included by the library and by the ARM test)
- `check_thunk.py` structural check of the interposers' disassembly (run by `build.sh`)
- `build.sh <out dir>` (firmware: `WLCP_FIRMWARE`) cross-build of the four libraries in the `qnx65-armv7-toolchain:8.5` docker image (as `aa/hook/build.sh`), twice,
  byte-identical; checks the export lists (plain: none; reg: exactly the two interposed symbols; probe: only `wlcp_probe_decoy`), that
  the probe's import list covers every import of the register and the bridge library, the identity tables (also the client one) against the
  binary and the thunk
- `test/bthook_probe_test.c` probe host test (fake `dlsym` / `dladdr`): a pass, and every kind of failure must withhold the marker
- `test/thunk_arm_test.sh`, `test/thunk_arm_harness.c` run the interposer assembly on armv7 (docker), see above
- `test/bthook_reg_test.c` register-mode host test (fake btstack, local test daemon), one process per scenario; the `client_*` cases
  (bridge library build) drive the client open mode against a fake remote device table, fake `SDP_Query` / `SDP_ParseAttributes` /
  `RF_OpenClientChannel` / `RF_CloseChannel` and short time limits: off (no client call, nothing stored), learning the last phone (file 0600,
  never in the log), identity / `bt` symbol / leftover marker (off), the full sequence and both data directions on our channel, the phone
  first, the phone winning during SDP and during the open, retries (3, then none), no service (block), SDP and open time-outs, open refused,
  return codes that stop the mode, serialization behind another link, another phone, kill switch / switch removed, no daemon, link lost,
  open codes that link nothing (3 retries, no close), open 5 (stop), a late event 2 after the stop (closed), continuation answer, phone
  indication during the parse. The `release_*` cases drive the BT release: switch off (request removed, no call), one
  `RF_CloseChannel` on the server channel after the delay with the marker written before it, a second request ignored, event 4, channel
  still registered (the phone opens again and is released again), request with nothing open or in a bad format (ignored, removed), the
  phone closing first (dropped), answers 1 / 0x13 / 0x12, marker at start, identity / `bt` symbol mismatch, kill switch, switch turned on
  without a restart, our own client channel open (released through the client close once, marker before the call, no new attempt in that
  link-up: `release_client`; answer 1 and a second request for the same open: `release_client_once`), the latch (server channel released, link
  down and up mid-session: no attempt while the session file says `authenticated` / `restarting`, attempt after `state=closed`:
  `release_latch`; our channel released, attempt once the session file is gone: `release_latch_gone`; cleared by an accepted reopen request:
  `release_latch_reopen`), a FIFO as the request file (no blocking, removed, the next request works: `release_fifo`) and a symlink planted as
  the release marker (replaced, its target never created: `release_marker_link`). The `reopen_*` cases drive "Reopen after the cable": client
  mode off (ignored, file removed, also a bad format), one new attempt (SDP query then open) after the phone's own channel in the same
  link-up, a channel open (ignored), link down (ignored, the normal link-up still works), a request that waits behind a busy stack and an
  absent daemon and then starts, expiry after the wait (gates back, a new request works), the 3-attempt cap of the new round, the link-up
  delay for an armed request (log timestamps: the attempt never starts before the link has been up for the delay: `reopen_delay`), the rate
  limit (one per gap, 2 per link-up, count starts again at the next link-up: `reopen_rate`), the receiver state (missing, `yielded`, unknown
  format: ignored; an armed request dropped when the receiver stops listening before the attempt: `reopen_receiver`) and symlinks / FIFOs as
  request and state files (`reopen_symlink`). `client_marker_link` / `client_last_link`: a dangling symlink as the attempt marker is replaced
  (its target never created); the last-phone file as a symlink is not read and is replaced by a regular file when the phone is stored. The client fakes answer with the binary's codes (`SDP_Query` 1 while the token is queued; `RF_OpenClientChannel`
  5 while linked; `RF_CloseChannel` 1 for a pending open or an unlinked object, 2 for an open one, 0x13 while disconnecting). The fake `RF_SendData`
  performs the writes the real stack performs into the caller's packet (offsets above) and the test checks canaries between packets
  and after the pool (`pkt_layout`); `run_test.sh` also builds the old 0x30 byte pool and requires that test to FAIL (mutation check)
- `test/run_test.sh` host test (cc only): identity ok / mismatch, slot decode of a real car reading, log cap, env switch,
  and, if the real btstack is at `WLCP_BTSTACK` (no default, the check is skipped when it is unset; the binary is a local copy that is never committed), the table and identity
  check against it. The test compiles the same source with the fixed addresses mapped into a buffer
  (`-DWLCP_BTHOOK_TEST`).

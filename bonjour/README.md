# wlcp-bonjour

Fallback helper for wireless CarPlay discovery on the hotspot interface (`uap0`). **Status: host-tested on macOS, cross-built
for QNX 6.5 (`prebuilt/wlcp-bonjour`), never run on a car.**

It does three things:

1. registers `_airplay._tcp` on `uap0` (SRV to port 5000, TXT from the config, optionally its own A record);
2. browses `_carplay-ctrl._tcp` on the same interface; for each new phone instance it resolves the service, looks up the
   IPv4 address, opens TCP (3 s timeout), sends the connect request with the receiver's device ID, reads the status line,
   logs and closes (send and status line share one deadline of `io_timeout_ms`). One attempt plus at most 2 retries 1 s apart. `connect = no` turns this part off;
3. keeps the registration only while the receiver state file (`receiver_state_path`, default `/ramdisk/wlcp/receiver-state`,
   written by airplayd) exists with `v=1`, `state=listening` and a live `pid` (cable wins: a wired iPhone makes airplayd
   write `yielded`). In every other case (missing, unreadable, over 256 bytes, other state, dead pid) it withdraws the
   registration and stops connecting; it registers again when the file says `listening`. Checked every second, each
   transition is logged once. Empty path = off (always advertise);
4. contacts a phone only at an IPv4 address in 169.254/16 or in the subnet of the interface (read at the time of the
   connect), never loopback, 0/8, multicast, broadcast, the subnet broadcast, its own address or port 0 (refused with one
   log line). `test_hooks = yes` skips this check (the host tests connect to 127.0.0.1);
5. watches its connections to mdnsd: if one closes or fails (mdnsd restarted), it tears everything down and registers
   again with backoff 1, 2, 4 .. 30 s. Phones already contacted are not contacted again after the reconnect, unless they
   disappear for more than 5 s.

```
wlcp-bonjour [-c /mnt/app/wlcp/wlcp-bonjour.conf] [-n]   # -n: check the config and exit; foreground, SIGTERM stops it
make -C bonjour test                                     # unit tests + integration tests against macOS mDNSResponder
bash bonjour/build.sh OUT                                # QNX 6.5 ARMv7 cross build (docker image qnx65-armv7-toolchain:8.5), two
                                                         # identical builds; OUT must not exist; prints sha256, size and NEEDED
```

The QNX build links only `-lsocket` (NEEDED `libsocket.so.3`, `libc.so.3`); `device_id = auto` uses the `getifaddrs`/`AF_LINK`
path there too (build.sh checks that it is compiled in). A new build is copied to `prebuilt/` and added to `SHA256SUMS` on
purpose.

The DNS-SD library is loaded at run time (`dlopen`: `libdns_sd.so.1`, then `libdns_sd.so`; macOS:
`/usr/lib/system/libsystem_dnssd.dylib`); the functions are declared in `dnssd_api.h`, written from the public DNS-SD C
API documentation (not a copy of Apple's header). Needed: RefSockFD, ProcessResult, RefDeallocate, Register, Browse,
Resolve, and GetAddrInfo or QueryRecord; CreateConnection + RegisterRecord only for `host_name`, UpdateRecord for a pk change.

Log: `/mnt/ota/wlcp/logs/wlcp-bonjour.log` (`log_path`; the single directory level is created), at most `log_cap_kb`
(default 32, at most 128) KB together with `.old`. No line is written while the log directory has less than 1024 KB free (checked
at start, before every rotation and every 4 KB of lines); the daemon keeps running without a log then. Phone addresses appear as `*.*.*.N`, names
as the first 3 characters + `...`; the device ID, pi and pk are never logged. Pid file `/ramdisk/wlcp/wlcp-bonjour.pid`.

Heartbeat: `/ramdisk/wlcp/wlcp-bonjour.hb` (`heartbeat_path`, empty = off) holds a counter rewritten every 2 s from the select
loop (`.new` + rename, as airplayd and wlcpd; removed at exit); the guard restarts the daemon when it stops moving. The longest
legitimate stall of one loop round is one connect attempt (`connect_timeout_ms` + `io_timeout_ms`, each at most 4000; at most one
attempt per round, other phones wait for the next 250 ms tick). The DNS-SD calls are synchronous requests to mdnsd without a
timeout of their own: a hung mdnsd stalls the loop, which is accepted; the missing heartbeat lets the guard recover.

## Files

`wlcp_bonjour.c` (daemon, select loop), `wb_conf.c` (config), `wb_util.c` (TXT, request, masking, pi/pk, interface
lookups), `wb_ctrl.c` (one TCP attempt), `wb_log.c`, `wb_dl.c` + `dnssd_api.h` (run-time loading),
`wlcp-bonjour.conf.example`, `tests/test_units.c`, `tests/run_tests.sh`, `tests/fake_phone.py`.

The integration tests use per-run service types (`_wa<N>._tcp`, `_wc<N>._tcp`) on `lo0`, so they never reach real
AirPlay/CarPlay devices; the fake phones are registered with `dns-sd -R`. All background processes are killed on exit.

## Facts and sources

| Fact | Source |
|---|---|
| Phone browses only `_airplay._tcp`, registers its own `_carplay-ctrl._tcp` on an ephemeral port, does not connect until the accessory opens TCP to that port and sends `connect` (127 bytes in; phone logs `command 'connect' received for deviceID`, ID length 17); the accessory closes; then the phone connects to SRV port 5000 over IPv4 | our own phone captures (private notes), section 2 |
| Request `GET /ctrl-int/1/connect` after Browse, Resolve, GetAddrInfo on `uap0` with the firmware's `libdns_sd.so.1` | luka-dev/mib2q-carplay-rgi `docs/wireless-carplay/IAP2_DAEMON.md` ("CarPlay Control discovery"), `docs/wireless-carplay/HARDWARE_AND_DONORS.md` |
| Header `AirPlay-Receiver-Device-ID` carries the receiver device ID; the ID must match the stock Bonjour / `/info` value, not be inferred from the AP MAC | luka-dev `docs/wireless-carplay/history/RECEIVER_IDENTITY.md` |
| Stock 210.81 TXT: `deviceid=02:00:00:00:00:01` (QEMU value), `srcvers=210.81`, `features=0x44440B80,0x21`, `flags=0x4`, `model=AirPlayGeneric1,1` (with their feature-37 patch on); no `pi`/`pk` | luka-dev `RECEIVER_IDENTITY.md` |
| `pi` (pairing identifier) required in the TXT for wireless CarPlay per MFi spec R29 as they quote it; `pi` differs from `pk`; their receiver appends `pi`, sends no `pk` | luka-dev `RECEIVER_IDENTITY.md`, `docs/wireless-carplay/STOCK210_RECEIVER_LIFECYCLE.md` |
| Stock mdnsd registers `uap0` too (`MDNS_DIRECTLINK_IFACE=carplay0` does not exclude it); PF blocks inbound `uap0`; whether mdnsd is alive at the needed time is open | luka-dev `docs/wireless-carplay/FIREWALL.md`, `docs/wireless-carplay/WIFI_AND_DISCOVERY.md` |
| dio_manager kills mdnsd on media teardown, they keep it alive | our summary `external-wireless-repos-20261117.md` (exact wording not found again in the docs read on 2026-11-20; nearest: `TODO.md` on mdnsd re-registering each dio generation) |

Only luka-dev's documentation was read (GitHub API, GET); none of their code.

## Unverified (needs the car)

- **TXT keys the phone needs**: which of deviceid/features/flags/model/srcvers/pi/pk it checks, and the right `features`
  for our receiver (must match its `/info`). The default `features` is the stock capture, not tuned for pairing.
- **Device ID**: equal to what the receiver on 5000 reports? Text format in the header and TXT (`colon_upper` default;
  the phone logging length 17 suggests the colon form).
- **Request layout**: only the request line and the Device-ID header name are sourced. `Host` and `Content-Length`, the
  order and HTTP/1.1 are guesses. Our default gives 128 bytes for a phone at `192.168.50.x:49443` (one-digit x) against
  127 observed, so at least one detail differs. All headers are configurable (`header.1..8`, `id_format`).
- **Coexistence with the factory mdnsd**: whether our client connection is accepted, whether `uap0` is registered at the
  time, whether PF lets mDNS/TCP through on `uap0`; the dlopen names on MU1161 (`libdns_sd.so.1` was seen on MU1316).
- **mdnsd restart by dio_manager**: whether it drops our registration (expected: our socket closes and we re-register
  after 1 s; tested only with a simulated drop, `test_hooks` + SIGUSR1).
- `getifaddrs`/`AF_LINK` for `device_id = auto` compiles for QNX 6.5 but is untested on the unit (whether `uap0` reports its
  MAC as an `AF_LINK` entry there).

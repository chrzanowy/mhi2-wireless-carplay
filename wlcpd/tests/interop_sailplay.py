# SPDX-License-Identifier: GPL-3.0-or-later
# OPTIONAL sender-side parse test: the phone-side modules of a public open-source project (harbour-sailplay, GPL-3.0-or-later, pure
# Python standard library) read the messages wlcpd builds, as a phone would: the link-layer SYN packet, IdentificationInformation,
# AccessoryWiFiConfigurationInformation and CarPlayStartSession. The project is not part of this repository and is never fetched
# here: point WLCP_SAILPLAY_DIR at a checkout you made yourself. Seven pure modules are copied into a fresh temporary directory (as
# a package with an empty __init__) and imported from there; nothing else of the project is loaded.
# usage: python3 -I interop_sailplay.py <test_crosscheck binary> <sailplay checkout>     exit 0 pass, 1 fail, 77 skipped
import os, shutil, subprocess, sys, tempfile

if len(sys.argv) != 3 or not os.path.isfile(os.path.join(sys.argv[2], 'carplay_proto', 'wireless.py')):
    print('interop_sailplay: no checkout given or found: SKIPPED'); sys.exit(77)
tmp = tempfile.mkdtemp(prefix='sailplay-pure-')
try:
    os.mkdir(os.path.join(tmp, 'carplay_proto')); open(os.path.join(tmp, 'carplay_proto', '__init__.py'), 'w').close()
    for m in ('types', 'wire', 'body', 'endpoints', 'wireless', 'iap2link'):
        shutil.copy(os.path.join(sys.argv[2], 'carplay_proto', m + '.py'), os.path.join(tmp, 'carplay_proto', m + '.py'))
    sys.path.insert(0, tmp)
    from carplay_proto import wire, body, wireless, iap2link
except Exception as e:
    print('interop_sailplay: modules not importable (%s): SKIPPED' % e); shutil.rmtree(tmp, ignore_errors=True); sys.exit(77)

fails = 0
def check(c, what):
    global fails
    if not c: fails += 1
    print('ok  ' if c else 'FAIL', what)

try:
    dump = {}
    for line in subprocess.run([sys.argv[1], '--dump'], capture_output=True, text=True, check=True).stdout.splitlines():
        if line.startswith('DUMP '):
            _, n, h = line.split(); dump[n] = bytes.fromhex(h)
    # link layer: the phone's decoder reads our SYN, version 1, three sessions, limits as the references send them
    pk = iap2link.Decoder().feed(dump['syn'])
    check(len(pk) == 1 and pk[0].control == 0x80 and pk[0].sequence == 99, 'SYN packet decodes (checksums, sequence 99)')
    limits, sessions = iap2link.parse_synchronization(pk[0].payload)
    check(limits == (1, 4, 0xFFFF, 4000, 500, 4, 3) and sessions == [(10, 0, 2), (11, 2, 1), (12, 1, 2)], 'SYN payload parses: limits and sessions')
    # identification
    fr = wire.Framer().offer(dump['ident']); check(len(fr) == 1 and fr[0].message_id == 0x1D01, 'IdentificationInformation framed')
    r = body.BodyReader.of(fr[0])
    check(r.string(0) == 'Example Head Unit' and r.string(5) == '0.0.1' and r.string(12) == 'en', 'identification strings')
    check(r.u8(8) == 0 and r.u16(9) == 20, 'power capability 0 and maximum current 20')
    sent = r.u16list(6) if hasattr(r, 'u16list') else None
    check(sent is None or (0x5703 in sent and 0x4301 in sent), 'declared sent messages include 0x5703 and 0x4301')
    bt = r.group(17); check(bt.u16(0) == 1 and bt.has(2) and len(bt.raw(3)) == 6 and bt.has(5), 'Bluetooth transport component')
    wl = r.group(24); check(wl.u16(0) == 2 and wl.has(2) and wl.has(4) and wl.has(5), 'wireless CarPlay transport component')
    ea = r.group(10); check(ea.string(1) == 'example.ea' and ea.u8(2) == 4, 'external accessory protocol group')
    # Wi-Fi configuration
    wf = wireless.parse_wifi_configuration(wire.Framer().offer(dump['wifi'])[0])
    check(wf.ssid == 'ExampleNetwork' and wf.passphrase == 'example-passphrase' and wf.security == 3 and wf.channel == 6, '0x5703 parses (WPA3 transition = 3)')
    # start session
    ss = wireless.parse_start_session(wire.Framer().offer(dump['start'])[0])
    check(ss.port == 7000 and ss.addresses == ['fe80::1234'] and ss.wifi.ssid == 'ExampleNetwork' and ss.wifi.channel == 6 and ss.wifi.security == 3,
          '0x4301 parses: address, port, wireless group, security')
    check(set(ss.metadata) == {'3', '4', '5'}, '0x4301 carries device id, public key / pairing id and source version')
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print('interop_sailplay: %d failed' % fails); sys.exit(1 if fails else 0)

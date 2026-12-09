# SPDX-License-Identifier: GPL-3.0-or-later
# OPTIONAL interop test of the session link (the iAP2 link inside the AirPlay session, session_port): the phone side is played
# with the pure phone-side modules of a public open-source project (harbour-sailplay, GPL-3.0-or-later, Python standard library
# only): its link framing (iap2link), message framing (wire, body), Wi-Fi reply parser (wireless) and route guidance subscription
# check (navigation). The daemon is our own: test_crosscheck --serve-session runs wlcpd_run with a fake signer. Nothing of the
# project is executed except these modules, copied into a fresh temporary directory (as a package with an empty __init__) and
# imported from there. The project is not part of this repository and never fetched here: point WLCP_SAILPLAY_DIR at a checkout.
# usage: python3 -I interop_session.py <test_crosscheck binary> <sailplay checkout>     exit 0 pass, 1 fail, 77 skipped
import os, shutil, socket, subprocess, sys, tempfile, time

if len(sys.argv) != 3 or not os.path.isfile(os.path.join(sys.argv[2], 'carplay_proto', 'navigation.py')):
    print('interop_session: no checkout given or found: SKIPPED'); sys.exit(77)
tmp = tempfile.mkdtemp(prefix='sailplay-pure-')
run = tempfile.mkdtemp(prefix='wlcpd-session-')
try:
    os.mkdir(os.path.join(tmp, 'carplay_proto')); open(os.path.join(tmp, 'carplay_proto', '__init__.py'), 'w').close()
    for m in ('types', 'wire', 'body', 'wireless', 'iap2link', 'navigation'):
        shutil.copy(os.path.join(sys.argv[2], 'carplay_proto', m + '.py'), os.path.join(tmp, 'carplay_proto', m + '.py'))
    sys.path.insert(0, tmp)
    from carplay_proto import wire, body, wireless, iap2link, navigation
except Exception as e:
    print('interop_session: modules not importable (%s): SKIPPED' % e)
    shutil.rmtree(tmp, ignore_errors=True); shutil.rmtree(run, ignore_errors=True); sys.exit(77)

fails = 0
def check(c, what):
    global fails
    if not c: fails += 1
    print('ok  ' if c else 'FAIL', what)

def slurp(name):
    try:
        with open(os.path.join(run, name)) as f: return f.read()
    except OSError:
        return ''

class Phone:
    """The phone's end of the link, built on sailplay's link decoder and CSM framer; answers our SYN by echoing its values."""
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=3)
        self.dec, self.framer = iap2link.Decoder(), wire.Framer()
        self.items, self.frames = [], []
        self.seq, self.rx_seq, self.session, self.syn = 0x40, None, None, None
    def pump(self, secs, until=None):
        end = time.time() + secs
        while time.time() < end:
            if until and until(): return True
            self.s.settimeout(max(0.01, min(0.1, end - time.time())))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            if not d: return bool(until and until())
            for it in self.dec.feed(d):
                self.items.append(it)
                if it == iap2link.DETECT: continue
                if it.control & iap2link.SYN and not it.control & iap2link.ACK:
                    self.syn = it
                elif it.payload is not None and self.session is not None and it.session == self.session:
                    self.rx_seq = it.sequence
                    self.frames += self.framer.offer(it.payload)
        return bool(until and until())
    def answer_syn(self):
        limits, sessions = iap2link.parse_synchronization(self.syn.payload)
        self.session = [s for s in sessions if s[1] == 0][0][0]
        self.rx_seq = self.syn.sequence
        self.s.sendall(iap2link.DETECT)  # the phone's echo, as its emulator does; must be harmless
        self.s.sendall(iap2link.encode(iap2link.Packet(iap2link.SYN | iap2link.ACK, self.seq, self.syn.sequence, 0, self.syn.payload)))
        return limits, sessions
    def send(self, frame):
        self.seq = (self.seq + 1) & 255
        self.s.sendall(iap2link.encode(iap2link.Packet(iap2link.ACK, self.seq, self.rx_seq, self.session, frame.encoded())))
    def wait(self, mid, secs=2.0):
        self.pump(secs, lambda: any(f.message_id == mid for f in self.frames))
        return [f for f in self.frames if f.message_id == mid]

proc = None
try:
    proc = subprocess.Popen([sys.argv[1], "--serve-session", run], stdout=subprocess.PIPE, text=True)
    line = proc.stdout.readline().split()
    check(len(line) == 2 and line[0] == 'PORT', 'daemon started with a session port')
    port = int(line[1])
    for _ in range(100):
        if 'listening on session link port' in slurp('wlcpd.log'): break
        time.sleep(0.03)
    ph = Phone(port)
    # 1. we start: detect bytes, then a SYN with the Wi-Fi (zero-ack) values
    ph.pump(1.0, lambda: ph.syn is not None)
    check(ph.items and ph.items[0] == iap2link.DETECT and ph.syn is not None, 'detect bytes, then our SYN, without waiting for the phone')
    limits, sessions = ph.answer_syn()
    check(limits == (1, 4, 0xFFFF, 0, 0, 0, 0), 'SYN values: version 1, 4 outstanding, 65535, zero-ack (sailplay parser)')
    check((10, 0, 2) in sessions, 'control session 10, version 2')
    ph.pump(0.3)
    check(any(it != iap2link.DETECT and it.control == iap2link.ACK and it.acknowledgement == ph.seq for it in ph.items), 'our ACK of the SYN+ACK')
    n_syn = sum(1 for it in ph.items if it != iap2link.DETECT and it.control == iap2link.SYN)
    # 2. identification
    ph.send(wire.Frame(0x1D00, b''))
    idf = ph.wait(0x1D01)
    check(len(idf) == 1, 'IdentificationInformation on the session link')
    if idf:
        r = body.BodyReader.of(idf[0])
        check(r.string(0) == 'Example Head Unit' and r.group(17).has(2) and r.group(24).has(4), 'name, Bluetooth and wireless CarPlay components')
        rg = r.group(30)
        check(rg.u16(0) == 3 and rg.string(1) == 'Example Head Unit' and rg.u16(2) == 128, 'RouteGuidanceDisplayComponent (param 30)')
        sent = [int.from_bytes(r.first(6).payload[i:i + 2], 'big') for i in range(0, len(r.first(6).payload), 2)]
        recv = [int.from_bytes(r.first(7).payload[i:i + 2], 'big') for i in range(0, len(r.first(7).payload), 2)]
        check({0x5200, 0x5203, 0x5703}.issubset(sent) and {0x5201, 0x5202, 0x5204}.issubset(recv), 'route guidance message ids declared')
        check(wireless.peer_supports_wifi_configuration_request(recv), '0x5702 declared as received (sailplay check)')
    # 3. authentication
    ph.send(wire.Frame(0x1D02, b''))
    ph.send(wire.Frame(0xAA00, b''))
    cert = ph.wait(0xAA01)
    check(len(cert) == 1 and len(cert[0].parameters()[0].payload) == 908, 'AuthenticationCertificate (fake, 908 bytes)')
    ph.send(wire.Frame(0xAA02, wire.encode_param(0, bytes(range(20)))))
    rsp = ph.wait(0xAA03)
    check(len(rsp) == 1 and len(rsp[0].parameters()[0].payload) == 64, 'AuthenticationResponse to a 20-byte challenge (the size this chip generation signs)')
    ph.send(wire.Frame(0xAA05, b''))
    st = ph.wait(0x5200)
    check(len(st) == 1, 'subscriptions after AuthenticationSucceeded, 0x5200 among them')
    if st:
        sub = navigation.NavigationSubscription()
        check(sub.offer(st[0]) and sub.component == 3 and sub.options == frozenset({1, 2, 3}), '0x5200 accepted by the sailplay parser: component 3')
    for _ in range(50):
        if 'state=authenticated' in slurp('session-iap2'): break
        time.sleep(0.02)
    check(slurp('session-iap2').startswith('v=1\nstate=authenticated\nts_ms='), 'state file: authenticated')
    # 4. Wi-Fi request, answered with the same values as over Bluetooth
    ph.send(wireless.request_wifi_configuration())
    wf = ph.wait(0x5703)
    check(len(wf) == 1, '0x5703 on the session link')
    if wf:
        w = wireless.parse_wifi_configuration(wf[0])
        check(w.ssid == 'ExampleNetwork' and w.passphrase == 'example-passphrase' and w.security == 2 and w.channel == 6, '0x5703 parses (sailplay)')
    # 5. route guidance updates, built by sailplay's encoder: logged as structure only
    ph.send(navigation.route_update(1, 0, 'Hidden Road', 'Secret Place', 600, '1.2', 1, '300', 1, component=3, index=0))
    ph.send(navigation.maneuver_information(2, 'Hidden Road', 1, component=3, index=0))
    ph.send(wire.Frame(0x4300, b''))
    ph.pump(1.5)
    lg = slurp('wlcpd.log')
    check('session link: metadata 0x5201 RouteGuidanceUpdate #1, component 3' in lg and
          'session link: metadata 0x5202 RouteGuidanceManeuverUpdate #1, component 3' in lg, 'route guidance logged on the session link')
    check('Hidden Road' not in lg and 'Secret Place' not in lg and 'example-passphrase' not in lg, 'no values in the log')
    check(not any(f.message_id == 0x4301 for f in ph.frames), 'no 0x4301 on the session link')
    n_syn_end = sum(1 for it in ph.items if it != iap2link.DETECT and it.control == iap2link.SYN)
    check(n_syn == 1 and n_syn_end == 1, 'one SYN (answered within 500 ms), none after the link came up')
    ph.s.close()
    for _ in range(100):
        if 'state=closed' in slurp('session-iap2'): break
        time.sleep(0.02)
    check('state=closed' in slurp('session-iap2') and 'session link: connection closed: closed by airplayd' in slurp('wlcpd.log'), 'close: state file closed')
except Exception as e:
    check(False, 'exception %s: %s' % (type(e).__name__, e))
finally:
    if proc:
        proc.terminate()
        try:
            proc.wait(3)
        except subprocess.TimeoutExpired:
            proc.kill()
    if fails:
        print(slurp('wlcpd.log')[-3000:])
    shutil.rmtree(tmp, ignore_errors=True); shutil.rmtree(run, ignore_errors=True)
print('interop_session: %d failed' % fails); sys.exit(1 if fails else 0)

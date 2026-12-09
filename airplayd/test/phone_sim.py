# SPDX-License-Identifier: GPL-3.0-or-later
# End-to-end session of the airplayd binary against a simulated iPhone on 127.0.0.1.
# The phone side uses harbour-sailplay's phone-side protocol modules (GPL-3.0-or-later, pure Python standard library) from a
# checkout the caller made: ten modules are copied into a fresh temporary directory as a package with an empty __init__ (its
# real __init__ imports ctypes based modules) and imported from there; nothing of that project is fetched or kept.
# Covered with sailplay code: pair-setup M1-M6 (PIN 3939), pair-verify M1-M4, the encrypted control channel (its RTSPClient
# and ControlCipher), the phone's NTP responder (TimingServer), event channel framing (ControlCipher with the Events keys).
# Written here: /auth-setup on the phone side (X25519 from sailplay's pubkey, AES-128-CTR below), the event channel server
# loop (sailplay's DemoEvents needs TCP_KEEPIDLE, absent on macOS), the stream senders, request order checks, the log checks.
# usage: python3 -I phone_sim.py <airplayd binary> <sailplay checkout> <scratch dir>     exit 0 pass, 1 fail, 77 skipped
import hashlib, os, plistlib, shutil, signal, socket, struct, subprocess, sys, tempfile, threading, time

if len(sys.argv) != 4 or not os.path.isfile(os.path.join(sys.argv[2], 'carplay_proto', 'pairsetup.py')):
    print('phone_sim: no sailplay checkout given: SKIPPED')
    sys.exit(77)
BIN, SAIL, WORK = sys.argv[1], sys.argv[2], sys.argv[3]
MODS = ('crypto', 'pubkey', 'srp6a', 'tlv8', 'pairsetup', 'pairverify', 'controlcipher', 'rtspclient', 'airplaypair', 'airplaytiming')
pkg = tempfile.mkdtemp(prefix='sailplay-pure-')
try:
    os.mkdir(os.path.join(pkg, 'carplay_proto'))
    open(os.path.join(pkg, 'carplay_proto', '__init__.py'), 'w').close()
    for m in MODS:
        shutil.copy(os.path.join(SAIL, 'carplay_proto', m + '.py'), os.path.join(pkg, 'carplay_proto', m + '.py'))
    sys.path.insert(0, pkg)
    from carplay_proto import crypto, pubkey, controlcipher, rtspclient, airplaypair, airplaytiming
except Exception as e:
    print('phone_sim: sailplay modules not importable (%s): SKIPPED' % e)
    shutil.rmtree(pkg, ignore_errors=True)
    sys.exit(77)

fails = 0
passed = 0


def check(cond, what):
    global fails, passed
    if cond:
        passed += 1
    else:
        fails += 1
    print('ok  ' if cond else 'FAIL', what, flush=True)


# ---- AES-128 (FIPS 197) for the /auth-setup signature, phone side ----
def _sbox():
    s, p, q = [0] * 256, 1, 1
    while True:
        p = p ^ ((p << 1) & 0xff) ^ (0x1b if p & 0x80 else 0)
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xff
        if q & 0x80:
            q ^= 0x09
        x = q ^ ((q << 1) | (q >> 7)) ^ ((q << 2) | (q >> 6)) ^ ((q << 3) | (q >> 5)) ^ ((q << 4) | (q >> 4))
        s[p] = (x ^ 0x63) & 0xff
        if p == 1:
            break
    s[0] = 0x63
    return s


SBOX = _sbox()


def _xt(a):
    return ((a << 1) ^ (0x1b if a & 0x80 else 0)) & 0xff


def aes128_block(key, block):
    w = [list(key[i:i + 4]) for i in range(0, 16, 4)]
    rc = 1
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = [SBOX[b] for b in t[1:] + t[:1]]
            t[0] ^= rc
            rc = _xt(rc)
        w.append([a ^ b for a, b in zip(w[i - 4], t)])
    s = [b ^ k for b, k in zip(block, sum(w[0:4], []))]
    for rnd in range(1, 11):
        s = [SBOX[b] for b in s]
        s = [s[((c + r) % 4) * 4 + r] for c in range(4) for r in range(4)]  # ShiftRows, column-major state
        if rnd != 10:
            n = []
            for c in range(4):
                a = s[c * 4:c * 4 + 4]
                n += [_xt(a[0]) ^ _xt(a[1]) ^ a[1] ^ a[2] ^ a[3], a[0] ^ _xt(a[1]) ^ _xt(a[2]) ^ a[2] ^ a[3],
                      a[0] ^ a[1] ^ _xt(a[2]) ^ _xt(a[3]) ^ a[3], _xt(a[0]) ^ a[0] ^ a[1] ^ a[2] ^ _xt(a[3])]
            s = n
        s = [b ^ k for b, k in zip(s, sum(w[rnd * 4:rnd * 4 + 4], []))]
    return bytes(s)


def aes128_ctr(key, iv, data):
    out, ctr = bytearray(), int.from_bytes(iv, 'big')
    for i in range(0, len(data), 16):
        ks = aes128_block(key, (ctr % (1 << 128)).to_bytes(16, 'big'))
        out += bytes(a ^ b for a, b in zip(data[i:i + 16], ks))
        ctr += 1
    return bytes(out)


check(aes128_block(bytes.fromhex('000102030405060708090a0b0c0d0e0f'), bytes.fromhex('00112233445566778899aabbccddeeff')).hex() ==
      '69c4e0d86a7b0430d8cdb78070b4c55a', 'own AES-128 matches FIPS 197 C.1')


def free_port(kind=socket.SOCK_STREAM):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def raw_request(port, text, body=b''):
    s = socket.create_connection(('127.0.0.1', port), timeout=5)
    s.sendall(text.encode() + body)
    data = b''
    while b'\r\n\r\n' not in data:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    head, _, rest = data.partition(b'\r\n\r\n')
    lines = head.decode().split('\r\n')
    hdr = {k.lower(): v.strip() for k, v in (l.split(':', 1) for l in lines[1:])}
    n = int(hdr.get('content-length', '0'))
    while len(rest) < n:
        rest += s.recv(4096)
    s.close()
    return int(lines[0].split()[1]), hdr, rest[:n]


def wait_for_state(state, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if rstate().get('state') == state:
            return True
        time.sleep(0.05)
    return False


def wait_log(path, needle, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with open(path, errors='replace') as f:
                if needle in f.read():
                    return True
        except FileNotFoundError:
            pass
        time.sleep(0.05)
    return False


PORT, CTL, IAPP = free_port(), free_port(socket.SOCK_DGRAM), free_port()
LOG, PID = os.path.join(WORK, 'airplayd.log'), os.path.join(WORK, 'airplayd.pid')
PAIRDIR = os.path.join(WORK, 'pairing')
BTPHONE = os.path.join(WORK, 'bt-phone')
GONE = os.path.join(WORK, 'phone-gone')
BTREL = os.path.join(WORK, 'bt-release')
BTRO = os.path.join(WORK, 'bt-reopen')
FSDIR, PPSDIR, RSTATE = os.path.join(WORK, 'fs'), os.path.join(WORK, 'pps'), os.path.join(WORK, 'receiver-state')
# the settings app's files (APP-DESIGN.md 3.1): D1 peer-seen, D3 policy + phones, D2 forget.pending, D4 error file
SEEN, POLICY, PHONES = os.path.join(WORK, 'peer-seen'), os.path.join(WORK, 'policy'), os.path.join(WORK, 'phones')
PENDING, ERRF = os.path.join(WORK, 'forget.pending'), os.path.join(WORK, 'airplayd.err')


def kv(path):
    try:
        with open(path) as f:
            return dict(l.split('=', 1) for l in f.read().split('\n') if '=' in l)
    except OSError:
        return {}


def put(path, text):
    with open(path + '.new', 'w') as f:
        f.write(text)
    os.rename(path + '.new', path)
os.makedirs(FSDIR, exist_ok=True)
os.makedirs(PPSDIR, exist_ok=True)


def rstate():
    try:
        with open(RSTATE) as f:
            return dict(l.split('=', 1) for l in f.read().split() if '=' in l)
    except OSError:
        return {}


def port_free(port):
    # a listener of our own on the same address and port: possible only when nobody else listens there (BSD rules)
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(('127.0.0.1', port))
        s.listen(1)
        return True
    except OSError:
        return False
    finally:
        s.close()


def local_ipv4():
    # a local non-loopback IPv4 address (UDP connect sends nothing), or None
    try:
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.connect(('10.255.255.255', 9))
        a = u.getsockname()[0]
        u.close()
        return None if a.startswith('127.') or a == '0.0.0.0' else a
    except OSError:
        return None


# ---- iAP2 inside the session: a stand-in for wlcpd's session-link listener (IPC.md "In-session iAP2 link") ----
DETECT = bytes.fromhex('ff550200ee10')


def iap2_pkt(ctrl, payload=b'', seq=0x2B, ack=0):
    total = 9 + (len(payload) + 1 if payload else 0)
    h = bytes([0xFF, 0x5A, total >> 8, total & 0xFF, ctrl, seq, ack, 0])
    h += bytes([(-sum(h)) & 0xFF])
    return h + (payload + bytes([(-sum(payload)) & 0xFF]) if payload else b'')


class FakeWlcpd:
    """Listens on 127.0.0.1:IAPP, sends DETECT + SYN on every accepted connection (as the accessory), records what comes in."""
    SYN = iap2_pkt(0x80, bytes([1, 4, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 10, 0, 2]))

    def __init__(self, port):
        self.ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ls.bind(('127.0.0.1', port))
        self.ls.listen(2)
        self.conns = []  # [socket, bytearray received, eof flag]
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                c, _ = self.ls.accept()
            except OSError:
                return
            rec = [c, bytearray(), False]
            self.conns.append(rec)
            c.sendall(DETECT + self.SYN)
            threading.Thread(target=self._read, args=(rec,), daemon=True).start()

    def _read(self, rec):
        try:
            while True:
                b = rec[0].recv(65536)
                if not b:
                    break
                rec[1] += b
        except OSError:
            pass
        rec[2] = True

    def wait(self, cond, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            time.sleep(0.02)
        return cond()

    def close(self):
        self.ls.close()
        for c in self.conns:
            c[0].close()


def event_channel(shared, port, seen):
    """Connect the phone's event channel and serve POST /command in a thread; every request lands in seen, answered 200."""
    rk = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Write-Encryption-Key', 32)
    wk = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Read-Encryption-Key', 32)
    raw = socket.create_connection(('127.0.0.1', port), timeout=10)
    es = rtspclient.EncryptedSocket(raw, controlcipher.ControlCipher(rk, wk))

    def serve():
        buf = b''
        try:
            while True:
                while b'\r\n\r\n' not in buf:
                    blk = es.recv(65536)
                    if not blk:
                        return
                    buf += blk
                head, buf = buf.split(b'\r\n\r\n', 1)
                lines = head.decode('ascii').split('\r\n')
                h = {k.lower(): v.strip() for k, v in (l.split(':', 1) for l in lines[1:])}
                n = int(h.get('content-length', '0'))
                while len(buf) < n:
                    blk = es.recv(65536)
                    if not blk:
                        return
                    buf += blk
                body, buf = buf[:n], buf[n:]
                seen.append((lines[0], int(h.get('cseq', '0')), plistlib.loads(body) if body else None))
                es.sendall(('RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n' % h.get('cseq', '0')).encode())
        except Exception as e:
            seen.append(('error', 0, repr(e)))

    threading.Thread(target=serve, daemon=True).start()
    return raw


def iap_data(seen):
    """The params.data of every iAPSendMessage the phone got, in order (None for anything else)."""
    return [e[2]['params']['data'] if isinstance(e[2], dict) and e[2].get('type') == 'iAPSendMessage' else None for e in seen]


def bt_record(ip='127.0.0.1', age_s=0.0):
    # what wlcpd writes after the Bluetooth handover (IPC.md "Bluetooth phone record"); times = CLOCK_MONOTONIC in ms. The link
    # is alive (t refreshed now); the handover (wifi_ts_ms, the 0x5703 reply) was age_s ago: only that opens the pairing window.
    now = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)
    w = int(now - age_s * 1000)
    with open(BTPHONE + '.new', 'w') as f:
        f.write('v=1\nt=%d\nwifi_ts_ms=%d\nbt=0200000000aa\n%s' % (now, w, ('ip=%s\n' % ip) if ip else ''))
    os.rename(BTPHONE + '.new', BTPHONE)


M1 = bytes([6, 1, 1, 0, 1, 0])  # TLV State 1, Method 0


def tlv_error(body):
    i = 0
    while i + 2 <= len(body):
        t, n = body[i], body[i + 1]
        if t == 7 and n == 1:
            return body[i + 2]
        i += 2 + n
    return None
with open(GONE, 'w') as f:  # an old notice from before the start: must not end anything
    f.write('v=1\nts_ms=1\n')
conf = os.path.join(WORK, 'airplayd.conf')
with open(conf, 'w') as f:
    f.write('\n'.join([
        'log_path = ' + LOG, 'pid_path = ' + PID, 'log_level = 3', 'log_floor_kb = 0', 'stats_interval_s = 1',
        'listen_addr = 127.0.0.1', 'listen_port = %d' % PORT, 'ctl_port = %d' % CTL, 'idle_timeout_s = 20',
        'pi_file = %s/pi' % PAIRDIR, 'pk_file = %s/pk.hex' % PAIRDIR, 'ltsk_file = %s/ltsk' % PAIRDIR,
        'peers_file = %s/peers' % PAIRDIR, 'bt_phone_path = ' + BTPHONE, 'wired_ipod_dev = ', 'wired_fs_dir = ' + FSDIR,
        'iap2_session = yes', 'iap2_session_port = %d' % IAPP,  # nobody listens there until the in-session iAP2 part
        'phone_gone_path = ' + GONE, 'bt_release_path = ' + BTREL, 'bt_reopen_path = ' + BTRO, 'wired_pps_dir = ' + PPSDIR, 'wired_quiet_s = 1', 'receiver_state_path = ' + RSTATE, 'auth_signer = fake', 'test_hooks = yes', 'name = Sim Car',
        'device_id = 02:00:00:00:00:01', 'timing_burst = 3', 'timing_burst_gap_ms = 50', 'timing_interval_ms = 300',
        # any free port for the session sockets (media_sim checks the fixed ones)
        'allow_ephemeral_ports = yes', 'event_port = 0', 'timing_port = 0', 'keepalive_port = 0', 'screen_port = 0',
        'alt_screen_port = 0', 'audio_port_base = 0', 'data_port = 0',
        'peer_seen_path = ' + SEEN, 'policy_path = ' + POLICY, 'phones_path = ' + PHONES, 'forget_pending_path = ' + PENDING,
        'err_path = ' + ERRF, '']))
daemon = subprocess.Popen([BIN, '-c', conf], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
events_seen = []
try:
    check(wait_log(LOG, 'airplayd started'), 'daemon started')
    check(os.path.isfile(PID) and open(PID).read().strip() == str(daemon.pid), 'pid file written')
    second = subprocess.run([BIN, '-c', conf], capture_output=True, text=True, timeout=5)
    check(second.returncode != 0 and 'already running' in second.stderr, 'a second instance refuses to start')

    # ---- before pairing (clear text) ----
    st, hdr, _ = raw_request(PORT, 'OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n')
    check(st == 200 and 'SETUP' in hdr.get('public', '') and hdr.get('cseq') == '1' and hdr.get('server', '').startswith('AirTunes/'),
          'OPTIONS: 200, Public, CSeq echoed, Server AirTunes')
    st, _, _ = raw_request(PORT, 'SETUP rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 2\r\nContent-Length: 0\r\n\r\n')
    check(st == 470, 'SETUP before pair-verify: 470')
    st, _, _ = raw_request(PORT, 'POST /feedback RTSP/1.0\r\nCSeq: 3\r\n\r\n')
    check(st == 470, '/feedback before pair-verify: 470')
    st, _, _ = raw_request(PORT, 'GET_PARAMETER rtsp://127.0.0.1/1 RTSP/1.0\r\nCSeq: 4\r\n\r\n')
    check(st == 470, 'GET_PARAMETER before pair-verify: 470')
    ask = plistlib.dumps({'qualifier': ['txtAirPlay']}, fmt=plistlib.FMT_BINARY)
    st, hdr, body = raw_request(PORT, 'GET /info RTSP/1.0\r\nCSeq: 5\r\nContent-Type: application/x-apple-binary-plist\r\n'
                                      'Content-Length: %d\r\n\r\n' % len(ask), ask)
    info_clear = plistlib.loads(body) if st == 200 else {}
    check(st == 200 and hdr.get('content-type') == 'application/x-apple-binary-plist' and info_clear.get('name') == 'Sim Car',
          'GET /info with a plist question before pairing: 200 bplist')
    pi_file = open(os.path.join(PAIRDIR, 'pi')).read().strip()
    check(info_clear.get('pi') == pi_file, '/info pi equals the pi file (the one wlcp-bonjour advertises)')
    st, _, _ = raw_request(PORT, 'SETUP /info RTSP/1.0\r\nCSeq: 6\r\nContent-Length: 0\r\n\r\n')
    check(st == 470, 'SETUP with an /info path before pair-verify: 470')
    st, _, _ = raw_request(PORT, 'POST /pair-setup RTSP/1.0\r\nCSeq: 6\r\nContent-Length: 3\r\n\r\n', b'\x06\x01\x09')
    check(st == 400, 'pair-setup with an unknown state: 400')
    st, _, _ = raw_request(PORT, 'POST /auth-setup RTSP/1.0\r\nCSeq: 7\r\nContent-Length: 33\r\n\r\n', b'\x01' + bytes(32))
    check(st == 470, '/auth-setup before pair-verify: 470 (the MFi chip is not asked)')
    # the pairing guard: no Bluetooth phone record yet, transient flavour, a stale record, another address
    hdr_ps = 'POST /pair-setup RTSP/1.0\r\nCSeq: 8\r\nContent-Type: application/pairing+tlv8\r\nContent-Length: %d\r\n\r\n'
    st, _, body = raw_request(PORT, hdr_ps % len(M1), M1)
    check(st == 200 and tlv_error(body) == 6, 'pair-setup M1 without a Bluetooth phone record: Error Unavailable')
    check(wait_log(LOG, 'refused: no Bluetooth phone record'), 'refusal logged')
    e = kv(ERRF)
    check(e.get('v') == '1' and e.get('code') == 'E_PAIR_REFUSED' and e.get('detail') == 'window' and e.get('ts_ms', '').isdigit(),
          'D4: refused pair-setup -> error file E_PAIR_REFUSED (v=1, ts_ms, detail)')
    bt_record(age_s=200)
    st, _, body = raw_request(PORT, hdr_ps % len(M1), M1)
    check(st == 200 and tlv_error(body) == 6, 'pair-setup M1 with a record older than the window: refused')
    bt_record(ip='127.0.0.2')
    st, _, body = raw_request(PORT, hdr_ps % len(M1), M1)
    check(st == 200 and tlv_error(body) == 6 and wait_log(LOG, 'not the address of the Bluetooth phone'),
          'pair-setup M1 from another address than the Bluetooth phone: refused')
    tm1 = M1 + bytes([0x13, 1, 0x10])
    st, _, body = raw_request(PORT, hdr_ps % len(tm1), tm1)
    check(st == 200 and tlv_error(body) == 6 and wait_log(LOG, 'transient flavour refused'), 'transient pair-setup: refused')
    bt_record()

    # ---- pairing with sailplay ----
    seed = bytes(range(0x40, 0x60))
    pid = '11111111-2222-4333-8444-555555555555'
    client = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    client.sock.settimeout(10)
    paired = airplaypair.pair_setup(client, pid, seed)
    check(paired.is_paired, 'pair-setup M1..M6 (sailplay controller, PIN 3939)')
    pk_file = open(os.path.join(PAIRDIR, 'pk.hex')).read().strip()
    check(paired.peer_long_term_public_key.hex() == pk_file, 'accessory key from M6 equals pk.hex')
    check(wait_log(os.path.join(PAIRDIR, 'peers'), bytes(pid, 'ascii').hex()), 'phone stored in the peers file')
    verified = airplaypair.pair_verify(client, pid, seed, paired)
    check(verified.is_verified, 'pair-verify M1..M4, control channel encrypted on both sides')
    shared = verified.shared

    # ---- /auth-setup over the encrypted channel ----
    kp = pubkey.x25519_generate()
    st, hdr, body = client.request('POST', '/auth-setup', b'\x01' + kp.public, {'Content-Type': 'application/octet-stream'})
    ok = st == 200 and len(body) > 40
    if ok:
        our_pk = body[:32]
        cl = int.from_bytes(body[32:36], 'big')
        cert = body[36:36 + cl]
        sl = int.from_bytes(body[36 + cl:40 + cl], 'big')
        enc = body[40 + cl:40 + cl + sl]
        sh = pubkey.x25519_shared(kp.secret, our_pk)
        key = hashlib.sha1(b'AES-KEY' + sh).digest()[:16]
        iv = hashlib.sha1(b'AES-IV' + sh).digest()[:16]
        sig = aes128_ctr(key, iv, enc)
        dig = hashlib.sha1(our_pk + kp.public).digest()
        ok = cert.startswith(b'airplayd fake MFi') and sig == bytes(dig[i % 20] ^ 0x5a for i in range(128)) and 40 + cl + sl == len(body)
    check(ok, '/auth-setup: key, certificate and the AES-CTR hidden signature over SHA-1(our pk | phone pk) verify')
    st, _, _ = client.request('POST', '/auth-setup', b'\x01' + kp.public, {'Content-Type': 'application/octet-stream'})
    check(st == 400, '/auth-setup a second time on the connection: 400')

    # ---- session SETUP (timing, events) ----
    timing = airplaytiming.TimingServer(client.sock.sock)
    setup = {'deviceID': 'AA:BB:CC:DD:EE:FF', 'macAddress': 'AA:BB:CC:DD:EE:FF', 'model': 'iPhone14,6', 'name': 'Sim Phone',
             'osBuildVersion': '23A1', 'sourceVersion': '980.77.1', 'sessionUUID': '4f0e8c2a-3a6f-4c1b-9d55-2b7c1a0e9f11',
             'timingPort': timing.port, 'features': ['viewAreas', 'altScreen', 'iAPChannel'], 'keepAliveLowPower': True}
    st, hdr, body = client.request('SETUP', 'rtsp://127.0.0.1/4242', plistlib.dumps(setup, fmt=plistlib.FMT_BINARY),
                                   {'Content-Type': 'application/x-apple-binary-plist'})
    sr = plistlib.loads(body) if st == 200 else {}
    check(st == 200 and all(k in sr for k in ('timingPort', 'eventPort', 'keepAlivePort')) and sr.get('enabledFeatures') == ['altScreen'],
          'session SETUP: timingPort, eventPort, keepAlivePort, enabledFeatures [altScreen]')
    ps = kv(SEEN)
    check(ps == {'v': '1', 'peer': bytes(pid, 'ascii').hex(), 'bt': '02:00:00:00:00:AA', 'name': 'Sim%20Phone', 'ts_ms': ps.get('ts_ms', 'x')}
          and ps['ts_ms'].isdigit() and (os.stat(SEEN).st_mode & 0o777) == 0o600,
          'D1: peer-seen at the verified session SETUP: the pairing, the Bluetooth address of the record bound to this address, the name (%s)' % ps)

    # event channel: the phone connects to eventPort and serves POST /command
    ev_read = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Write-Encryption-Key', 32)
    ev_write = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Read-Encryption-Key', 32)
    evsock = socket.create_connection(('127.0.0.1', sr['eventPort']), timeout=10)
    ev = rtspclient.EncryptedSocket(evsock, controlcipher.ControlCipher(ev_read, ev_write))

    def event_server():
        buf = b''
        try:
            while True:
                while b'\r\n\r\n' not in buf:
                    blk = ev.recv(16384)
                    if not blk:
                        return
                    buf += blk
                head, buf = buf.split(b'\r\n\r\n', 1)
                lines = head.decode('ascii').split('\r\n')
                h = {k.lower(): v.strip() for k, v in (l.split(':', 1) for l in lines[1:])}
                n = int(h.get('content-length', '0'))
                while len(buf) < n:
                    buf += ev.recv(16384)
                body, buf = buf[:n], buf[n:]
                events_seen.append((lines[0], int(h.get('cseq', '0')), h.get('content-type'), plistlib.loads(body) if body else None))
                ev.sendall(('RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n' % h.get('cseq', '0')).encode())
        except Exception as e:
            events_seen.append(('error', 0, None, repr(e)))

    evt = threading.Thread(target=event_server, daemon=True)
    evt.start()

    st, hdr, body = client.request('GET', '/info', b'')
    info = plistlib.loads(body) if st == 200 else {}
    check(st == 200 and info == info_clear, 'protected GET /info after SETUP: same dictionary as in clear')
    st, _, _ = client.request('RECORD', 'rtsp://127.0.0.1/4242')
    check(st == 200, 'RECORD: 200')
    check(not os.path.exists(ERRF), 'D4: RECORD (CarPlay runs) removes the error file')
    check(wait_log(LOG, 'iAP2 session link: wlcpd not reachable on port %d' % IAPP),
          'iAP2 session link: RECORD with the event channel up -> connect to wlcpd, refused, logged')
    end = time.time() + 3
    while time.time() < end and timing.responses < 4:
        time.sleep(0.05)
    check(timing.responses >= 4 and timing.rejected == 0, 'receiver polls the phone NTP server (%d answered)' % timing.responses)
    check(wait_log(LOG, 'timing: synced'), 'timing client synced on the phone clock')

    # keep-alive, commands from the phone
    for i in range(3):
        st, _, body = client.request('POST', '/feedback', b'')
        check(st == 200 and body == b'', 'keep-alive %d: /feedback 200, empty body (no audio stream)' % (i + 1))
    for cmd in ({'type': 'modesChanged', 'params': {'appStates': [], 'resources': []}},
                {'type': 'disableBluetooth', 'params': {'deviceID': 'AA:BB:CC:DD:EE:FF'}}, {'type': 'futureCommand'}):
        st, _, _ = client.request('POST', '/command', plistlib.dumps(cmd, fmt=plistlib.FMT_BINARY),
                                  {'Content-Type': 'application/x-apple-binary-plist'})
        check(st == 200, 'POST /command %s from the phone: 200' % cmd['type'])
    check(wait_log(LOG, 'disableBluetooth: release request written for the bridge library'), 'disableBluetooth: release request logged')
    try:
        with open(BTREL) as f:
            rel = f.read()
    except OSError:
        rel = ''
    check(rel.startswith('v=1\nts_ms=') and rel.endswith('\n') and not os.path.exists(BTREL + '.new'),
          'disableBluetooth: request file v=1 ts_ms for the bridge library, written through .new')
    # one iAPSendMessage with a whole iAP2 packet (65 535 B of data plus plist): needs the full body_max after pair-verify
    big = {'type': 'iAPSendMessage', 'params': {'data': bytes(range(256)) * 256 + bytes(255)}}
    st, _, _ = client.request('POST', '/command', plistlib.dumps(big, fmt=plistlib.FMT_BINARY),
                              {'Content-Type': 'application/x-apple-binary-plist'})
    check(st == 200, 'POST /command iAPSendMessage with 65 535 B of data: 200, the connection stays')

    # stream SETUP: main screen, alt screen, media audio, iAP2 data stream
    sid110, sid111, sid102 = 0x1122334455667, 0x7766554433221, 18446744073709551000
    streams = [{'type': 110, 'streamConnectionID': sid110, 'latencyMs': 100, 'uuid': info['displays'][0]['uuid']},
               {'type': 111, 'streamConnectionID': sid111, 'uuid': info['displays'][1]['uuid']},
               {'type': 102, 'streamConnectionID': sid102, 'audioType': 'media', 'audioFormat': 0x800000, 'audioLatencyMs': 1000,
                'framesPerPacket': 1024},
               {'type': 130, 'clientTypeUUID': 'e9459fd0-bcad-4c45-820f-1e72447ef2f2', 'seed': 12345}]
    st, _, body = client.request('SETUP', 'rtsp://127.0.0.1/4242', plistlib.dumps({'streams': streams}, fmt=plistlib.FMT_BINARY),
                                 {'Content-Type': 'application/x-apple-binary-plist'})
    rs = {s['type']: s for s in plistlib.loads(body)['streams']} if st == 200 else {}
    check(st == 200 and sorted(rs) == [102, 110, 111, 130], 'stream SETUP 110, 111, 102, 130: four entries')
    check(rs.get(102, {}).get('streamConnectionID') == sid102 and rs[102].get('controlPort'), 'audio reply: id above 2^63 echoed, controlPort')
    check(rs.get(130, {}).get('streamID') == 1 and rs[130].get('dataPort'), 'data stream reply: streamID, dataPort')

    def ds_key(sid):
        return crypto.hkdf_sha512(shared, ('DataStream-Salt%d' % sid).encode(), b'DataStream-Output-Encryption-Key', 32)

    for typ, sid in ((110, sid110), (111, sid111)):
        v = socket.create_connection(('127.0.0.1', rs[typ]['dataPort']), timeout=5)
        cfgb = b'\x01\x64\x00\x1f\xff\xe1\x00\x04\x67\x64\x00\x1f\x01\x00\x04\x68\xee\x3c\x80'
        hdr1 = bytearray(128)
        struct.pack_into('<IB', hdr1, 0, len(cfgb), 1)
        v.sendall(bytes(hdr1) + cfgb)
        for ctr in range(2):
            frame = b'\x00\x00\x00\x05\x65\x88\x84\x00\x10' * 3
            h = bytearray(128)
            struct.pack_into('<IB', h, 0, len(frame) + 16, 0)
            v.sendall(bytes(h) + crypto.chacha_seal(ds_key(sid), crypto.nonce64(ctr), frame, bytes(h)))
        ka = bytearray(128)
        struct.pack_into('<IB', ka, 0, 0, 2)
        v.sendall(bytes(ka))
        time.sleep(0.1)
        v.close()
    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for i in range(3):
        a.sendto(struct.pack('>BBHII', 0x80, 0x60, i, 1024 * i, 1) + b'\x00' * 40, ('127.0.0.1', rs[102]['dataPort']))
    a.sendto(b'\x80\xd5' + b'\x00' * 18, ('127.0.0.1', rs[102]['controlPort']))
    d = socket.create_connection(('127.0.0.1', rs[130]['dataPort']), timeout=5)
    d.sendall(b'\x00' * 50)
    time.sleep(0.2)
    st, _, body = client.request('POST', '/feedback', b'')
    fb = plistlib.loads(body) if st == 200 and body else {}
    check(fb.get('streams') == [{'type': 102, 'sr': 48000.0}], '/feedback with the audio stream: streams [{type 102, sr 48000.0}]')

    # receiver -> phone commands through the loopback command port
    ctl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ctl.settimeout(3)
    answers = []
    for c in ('keyframe', 'keyframe alt', 'ui', 'WC night 1', 'modes screen take', 'hid touch 000120030e0100000000000000',
              'hid nothing 00', 'bogus'):
        ctl.sendto(c.encode(), ('127.0.0.1', CTL))
        answers.append(ctl.recv(256).decode())
    check(answers[:6] == ['ok'] * 6 and answers[6].startswith('err') and answers[7].startswith('err'),
          'ctl port: six commands accepted, two refused (%s)' % answers)
    end = time.time() + 3
    while time.time() < end and len(events_seen) < 6:
        time.sleep(0.05)
    types = [e[3].get('type') if isinstance(e[3], dict) else e[3] for e in events_seen]
    check(types == ['forceKeyFrame', 'forceKeyFrame', 'requestUI', 'setNightMode', 'changeModes', 'hidSendReport'],
          'event channel: the phone decrypted six POST /command (%s)' % types)
    check([e[1] for e in events_seen] == [1, 2, 3, 4, 5, 6] and all(e[0] == 'POST /command RTSP/1.0' for e in events_seen) and
          all(e[2] == 'application/x-apple-binary-plist' for e in events_seen), 'event requests: POST /command, CSeq 1..6, bplist')
    if len(events_seen) >= 6:
        check(events_seen[0][3]['params']['uuid'] == info['displays'][0]['uuid'] and
              events_seen[1][3]['params']['uuid'] == info['displays'][1]['uuid'], 'forceKeyFrame for the main and the alt display')
        check(events_seen[3][3]['params'] == {'nightMode': True}, 'setNightMode true')
        check(events_seen[4][3]['params']['resources'][0]['resourceID'] == 1 and events_seen[4][3]['params']['resources'][0]['transferType'] == 1,
              'changeModes: take the screen')
        check(events_seen[5][3]['uuid'] == '2a2a2a2a' and events_seen[5][3]['hidReport'] == bytes.fromhex('000120030e0100000000000000'),
              'hidSendReport: touch uuid and report bytes')

    # TEARDOWN of one stream, then of the session
    st, _, _ = client.request('TEARDOWN', 'rtsp://127.0.0.1/4242', plistlib.dumps({'streams': [{'type': 110}]}, fmt=plistlib.FMT_BINARY),
                              {'Content-Type': 'application/x-apple-binary-plist'})
    check(st == 200 and wait_log(LOG, 'stream 110 (main screen) closed:'), 'TEARDOWN of stream 110 only')
    with open(LOG) as f:
        lg = f.read()
    screen_bytes = (128 + 19) + 2 * (128 + 27 + 16) + 128
    check('stream 110 (main screen) closed: %d bytes, 0 packets, 4 records (2 frames, 1 config, 1 keep-alive), 0 bad' % screen_bytes in lg,
          'screen records counted: %d bytes, 2 frames, 1 config, 1 keep-alive' % screen_bytes)
    st, _, _ = client.request('GET_PARAMETER', 'rtsp://127.0.0.1/4242', b'')
    check(st == 404, 'GET_PARAMETER after pairing: 404')
    st, _, _ = client.request('TEARDOWN', 'rtsp://127.0.0.1/4242', b'')
    check(st == 200 and wait_log(LOG, 'session ended'), 'TEARDOWN of the session')
    with open(LOG) as f:
        lg = f.read()
    check('stream 102 (main high audio) closed: 156 bytes, 3 packets' in lg, 'audio datagrams counted (3 x 52 bytes)')
    check('stream 130 (data stream) closed: 50 bytes' in lg, 'data stream bytes counted (50)')
    check('stream 111 (alt screen) closed: %d bytes, 0 packets, 4 records' % screen_bytes in lg, 'alt screen records counted')
    st, _, body = client.request('POST', '/feedback', b'')
    check(st == 200 and body == b'', 'control channel still usable after the session TEARDOWN')
    client.sock.close()
    evsock.close()
    timing.close()

    # reconnect: the stored phone runs pair-verify only
    c2 = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    c2.sock.settimeout(10)
    v2 = airplaypair.pair_verify(c2, pid, seed, paired)
    check(v2.is_verified, 'reconnect: pair-verify only against the stored identity')
    st, _, _ = c2.request('OPTIONS', '*', b'')
    check(st == 200, 'reconnect: encrypted request answered')
    c3 = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    c3.sock.settimeout(10)
    airplaypair.pair_verify(c3, pid, seed, paired)
    check(wait_log(LOG, 'replaced by a newer connection from the same phone'), 'a newer verified connection retires the old one')
    try:
        c2.request('OPTIONS', '*', b'')
        check(False, 'the retired connection is closed')
    except Exception:
        check(True, 'the retired connection is closed')
    c2.sock.close()
    c3.sock.close()
    st, _, body = raw_request(PORT, hdr_ps % len(M1), M1)
    check(st == 200 and tlv_error(body) == 6 and wait_log(LOG, 'already used by a pairing'),
          'a second pair-setup on the same Bluetooth handover: refused')
    stranger = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    try:
        airplaypair.pair_verify(stranger, '99999999-2222-4333-8444-555555555555', bytes(32), paired)
        check(False, 'unknown phone refused at pair-verify')
    except Exception:
        check(True, 'unknown phone refused at pair-verify')
    stranger.sock.close()
    check(kv(ERRF).get('code') == 'E_UNKNOWN_PEER', 'D4: a phone that names a pairing we do not have -> E_UNKNOWN_PEER')

    # ---- phone-gone (wlcpd saw the bound phone leave the hotspot): a verified session ends within about a second ----
    time.sleep(2.5)  # the stranger's failed pair-verify put 127.0.0.1 on a 2 s backoff
    gone = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    gone.sock.settimeout(5)
    airplaypair.pair_verify(gone, pid, seed, paired)
    time.sleep(1.5)
    check(not wait_log(LOG, 'the phone left the hotspot', 0.1), 'the phone-gone file from before the start ended nothing')
    with open(GONE + '.new', 'w') as f:
        f.write('v=1\nts_ms=987654\n')
    os.rename(GONE + '.new', GONE)
    try:
        dead = gone.sock.recv(1) == b''
    except OSError:
        dead = True
    check(dead and wait_log(LOG, 'the phone left the hotspot (wlcpd phone-gone)'), 'phone-gone: the verified session closed at once, logged')
    gone.sock.close()

    # ---- the cable wins (review A-K1): a wired iPhone appears -> everything closed, ports free, state yielded ----
    st0 = rstate()
    check(st0.get('state') == 'listening' and st0.get('pid') == str(daemon.pid) and st0.get('addr') == '127.0.0.1' and
          st0.get('port') == str(PORT), 'receiver state file: listening, pid, addr, port (%s)' % st0)
    time.sleep(2.5)  # the stranger's failed pair-verify put 127.0.0.1 on a 2 s backoff
    held = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    held.sock.settimeout(5)
    airplaypair.pair_verify(held, pid, seed, paired)
    os.mkdir(os.path.join(FSDIR, 'ipod-0'))
    check(wait_for_state('yielded', 3) and wait_log(LOG, 'airplayd stopped listening: wired iPhone: /fs entry'),
          'wired iPhone (/fs ipod-0): yielded, "airplayd stopped listening: wired iPhone: /fs entry" logged')
    try:
        dead = held.sock.recv(1) == b''
    except OSError:
        dead = True
    check(dead, 'the verified control connection was closed')
    held.sock.close()
    check(port_free(PORT) and 'addr' not in rstate(), 'control port free while the cable is there; no addr in the state file')
    try:
        socket.create_connection(('127.0.0.1', PORT), timeout=2).close()
        check(False, 'nothing answers on the control port while yielded')
    except OSError:
        check(True, 'nothing answers on the control port while yielded')
    n_started = open(LOG, errors='replace').read().count('airplayd started: port')
    os.rmdir(os.path.join(FSDIR, 'ipod-0'))
    with open(os.path.join(PPSDIR, 'dev1'), 'w') as f:
        f.write('[n]\nvendor_id::0x05ac\n')
    time.sleep(1.6)
    check(rstate().get('state') == 'yielded', 'a PPS device object with the Apple vendor id keeps it yielded')
    os.unlink(os.path.join(PPSDIR, 'dev1'))
    check(not os.path.exists(BTRO), 'no Bluetooth reopen request while the cable is there')
    check(wait_for_state('listening', 4) and open(LOG, errors='replace').read().count('airplayd started: port') == n_started + 1,
          'cable gone for wired_quiet_s: listening again, "airplayd started: port" logged again')
    try:
        with open(BTRO) as f:
            ro = f.read()
    except OSError:
        ro = ''
    check(ro.startswith('v=1\nts_ms=') and wait_log(LOG, 'back from the cable: Bluetooth reopen request written'),
          'back from the cable: Bluetooth reopen request for the bridge library written (v=1, ts_ms)')
    os.unlink(BTRO)
    # another receiver (the factory dio_manager) listening on the control port: yield as well. The probe connects (it never
    # binds) to 127.0.0.1 and the other local addresses except ours; here ours is 127.0.0.1, so the wildcard stand-in is seen
    # on another local IPv4 address only (on the unit ours is the uap0 address and loopback is probed)
    if local_ipv4():
        fake = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        fake.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        fake.bind(('0.0.0.0', PORT))
        fake.listen(1)
        check(wait_for_state('yielded', 4) and wait_log(LOG, 'another receiver listens on the control port'),
              'a wildcard listener of another process on the control port: yielded')
        fake.close()
        check(wait_for_state('listening', 6), 'the other listener gone: listening again')
    else:
        print('skipped: no local IPv4 address besides loopback for the other-listener check')

    # ---- iAP2 inside the session (IPC.md "In-session iAP2 link"): wlcpd's link carried on the event and control channels ----
    with open(LOG, errors='replace') as f:
        check(f.read().count('wlcpd not reachable') == 1, 'iAP2 session link: the refused connect was logged once (retries silent)')
    wl = FakeWlcpd(IAPP)

    def iap_cmd(cl, data):
        return cl.request('POST', '/command', plistlib.dumps({'type': 'iAPSendMessage', 'params': {'data': data}}, fmt=plistlib.FMT_BINARY),
                          {'Content-Type': 'application/x-apple-binary-plist'})[0]

    # a verified control connection without a session sends phone bytes and closes: they go with it (a later connection in the
    # same slot must not inherit them)
    ca = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    ca.sock.settimeout(10)
    airplaypair.pair_verify(ca, pid, seed, paired)
    check(iap_cmd(ca, b'\xff\x5a stale bytes of a closed connection') == 200, 'iAP2 session: iAPSendMessage on a connection without a session: 200')
    ca.sock.close()
    time.sleep(0.3)
    ci = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    ci.sock.settimeout(10)
    vi = airplaypair.pair_verify(ci, pid, seed, paired)
    ti = airplaytiming.TimingServer(ci.sock.sock)
    st, _, body = ci.request('SETUP', 'rtsp://127.0.0.1/4243', plistlib.dumps(dict(setup, timingPort=ti.port), fmt=plistlib.FMT_BINARY),
                             {'Content-Type': 'application/x-apple-binary-plist'})
    si = plistlib.loads(body) if st == 200 else {}
    check(st == 200 and 'iAPChannel' not in si.get('enabledFeatures', []), 'iAP2 session: SETUP 200, no iAPChannel in enabledFeatures')
    st, _, _ = ci.request('RECORD', 'rtsp://127.0.0.1/4243')
    check(st == 200, 'iAP2 session: RECORD before the event channel')

    # the phone's DETECT before the link exists: kept (up to 64 KB) and written once connected; empty data is a no-op
    check(iap_cmd(ci, DETECT) == 200 and iap_cmd(ci, b'') == 200, 'iAP2 session: iAPSendMessage (DETECT, empty) before the link: 200')
    st, _, _ = ci.request('POST', '/command', plistlib.dumps({'type': 'iAPSendMessage'}, fmt=plistlib.FMT_BINARY),
                          {'Content-Type': 'application/x-apple-binary-plist'})
    check(st == 200, 'iAP2 session: iAPSendMessage without params: 200')
    time.sleep(0.3)
    check(not wl.conns, 'iAP2 session: no link while the event channel is not connected')
    seen = []
    evi = event_channel(vi.shared, si['eventPort'], seen)
    check(wl.wait(lambda: len(wl.conns) == 1) and wait_log(LOG, 'iAP2 session link connected to wlcpd (port %d, link 1, 6 phone bytes waiting)' % IAPP),
          'iAP2 session: event channel up -> one connection to wlcpd, logged with the waiting bytes')
    w1 = wl.conns[0] if wl.conns else [None, bytearray(), True]
    check(wl.wait(lambda: bytes(w1[1]) == DETECT), 'iAP2 session: the buffered phone DETECT reached wlcpd byte for byte')
    check(wl.wait(lambda: len(seen) >= 2) and iap_data(seen)[:2] == [DETECT, FakeWlcpd.SYN] and
          all(e[0] == 'POST /command RTSP/1.0' for e in seen[:2]),
          'iAP2 session: DETECT and SYN from wlcpd arrived as two iAPSendMessage events with the exact bytes')
    # garbage, a packet split over two writes, the largest packet, two packets glued together
    ack = iap2_pkt(0x40, seq=0x2B, ack=0x10)
    data = iap2_pkt(0x40, bytes(range(256)) * 40 + b'csm', seq=0x2C)
    big = iap2_pkt(0x40, bytes((i * 13) & 0xFF for i in range(65535 - 10)), seq=0x2D)
    w1[0].sendall(b'\x00\x13\x37' + ack[:5])
    time.sleep(0.1)
    w1[0].sendall(ack[5:] + data[:100])
    time.sleep(0.1)
    w1[0].sendall(data[100:] + big + DETECT)
    want = [DETECT, FakeWlcpd.SYN, ack, data, big, DETECT]
    check(wl.wait(lambda: len(seen) >= 6) and iap_data(seen)[:6] == want,
          'iAP2 session: garbage dropped, split and glued packets and a 65 535-byte packet arrive whole, one per event')
    # a burst far beyond what fits in the event queue at once: nothing waits for the phone's replies, nothing is lost
    burst = [iap2_pkt(0x40, bytes([i & 0xFF]) * (200 + i), seq=i & 0xFF) for i in range(300)]
    w1[0].sendall(b''.join(burst))
    check(wl.wait(lambda: len(seen) >= 306, 10) and iap_data(seen)[6:306] == burst,
          'iAP2 session: a burst of 300 packets arrives complete and in order (%d events)' % len(seen))
    check([e[1] for e in seen[:306]] == list(range(1, 307)), 'iAP2 session: CSeq 1..306 without gaps')
    # phone -> wlcpd on the control channel, byte for byte
    p1, p2 = iap2_pkt(0xC0, bytes([1, 4, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 10, 0, 2]), seq=0x10, ack=0x2B), iap2_pkt(0x40, b'\x40\x40' * 30000, seq=0x11)
    check(iap_cmd(ci, p1) == 200 and iap_cmd(ci, p2) == 200 and iap_cmd(ci, b'') == 200, 'iAP2 session: phone iAPSendMessage x3: 200')
    check(wl.wait(lambda: bytes(w1[1]) == DETECT + p1 + p2), 'iAP2 session: wlcpd got the phone bytes exactly (%d)' % len(w1[1]))
    # the session ends: the link closes with one line of counts
    st, _, _ = ci.request('TEARDOWN', 'rtsp://127.0.0.1/4243', b'')
    to_phone = len(DETECT) * 2 + len(FakeWlcpd.SYN) + len(ack) + len(data) + len(big) + sum(len(b) for b in burst)
    from_phone = len(DETECT) + len(p1) + len(p2)
    check(st == 200 and wl.wait(lambda: w1[2]), 'iAP2 session: TEARDOWN closes the connection to wlcpd')
    check(wait_log(LOG, 'iAP2 session link closed (session ended): to phone 306 packets / %d bytes, from phone 3 messages / %d bytes, '
                   '1 resyncs (3 bytes dropped), 0 phone bytes dropped' % (to_phone, from_phone)),
          'iAP2 session: close logged with counts (306 packets, %d / %d bytes, 1 resync of 3 bytes)' % (to_phone, from_phone))
    check(not [e for e in seen if e[0] == 'error'], 'iAP2 session: the phone side saw no protocol error')
    evi.close()
    ti.close()
    ci.sock.close()

    # a new session gets a new link; the event channel dropping closes it
    cj = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    cj.sock.settimeout(10)
    vj = airplaypair.pair_verify(cj, pid, seed, paired)
    tj = airplaytiming.TimingServer(cj.sock.sock)
    st, _, body = cj.request('SETUP', 'rtsp://127.0.0.1/4244', plistlib.dumps(dict(setup, timingPort=tj.port), fmt=plistlib.FMT_BINARY),
                             {'Content-Type': 'application/x-apple-binary-plist'})
    sj = plistlib.loads(body) if st == 200 else {}
    seen2 = []
    evj = event_channel(vj.shared, sj['eventPort'], seen2)
    time.sleep(0.3)
    check(len(wl.conns) == 1, 'iAP2 session: no link before RECORD')
    st, _, _ = cj.request('RECORD', 'rtsp://127.0.0.1/4244')
    check(st == 200 and wl.wait(lambda: len(wl.conns) == 2), 'iAP2 session: RECORD with the event channel up -> a new connection')
    check(wl.wait(lambda: iap_data(seen2)[:2] == [DETECT, FakeWlcpd.SYN]), 'iAP2 session: the new link starts with DETECT + SYN')
    w2 = wl.conns[1] if len(wl.conns) > 1 else [None, bytearray(), True]
    # wlcpd closes the link mid-session: phone bytes for the dead link are dropped (counted), not handed to the next link; the
    # next connect follows 2 s later, after a second short link 4 s later (back-off, logged once)
    t0 = time.time()
    w2[0].shutdown(socket.SHUT_RDWR)
    check(wait_log(LOG, 'iAP2 session link closed (wlcpd closed the connection)'), 'iAP2 reconnect: wlcpd closing the link is logged')
    check(iap_cmd(cj, iap2_pkt(0x40, b'old', seq=0x12)) == 200, 'iAP2 reconnect: phone bytes while reconnecting: 200')
    check(wl.wait(lambda: len(wl.conns) == 3, 4) and 1.5 < time.time() - t0 < 3.5,
          'iAP2 reconnect: a new link 2 s after the first short link (%.1f s)' % (time.time() - t0))
    w3 = wl.conns[2] if len(wl.conns) > 2 else [None, bytearray(), True]
    check(wait_log(LOG, 'iAP2 session link: 1 phone messages / 13 bytes for the link that ended were dropped while reconnecting'),
          'iAP2 reconnect: the dropped phone bytes are logged at the next connect')
    time.sleep(0.3)
    check(bytes(w3[1]) == b'', 'iAP2 reconnect: the new link gets none of the dead link\'s phone bytes')
    t0 = time.time()
    w3[0].shutdown(socket.SHUT_RDWR)
    check(wait_log(LOG, 'iAP2 session link: 2 links in a row ended within 60 s, the next connect waits longer (4 s'),
          'iAP2 reconnect: the back-off is logged')
    time.sleep(3.0)
    check(len(wl.conns) == 3, 'iAP2 reconnect: no connect before the 4 s back-off')
    check(wl.wait(lambda: len(wl.conns) == 4, 3) and time.time() - t0 < 5.5,
          'iAP2 reconnect: the next link after 4 s (%.1f s)' % (time.time() - t0))
    w4 = wl.conns[3] if len(wl.conns) > 3 else [None, bytearray(), True]
    evj.close()
    check(wl.wait(lambda: w4[2]) and wait_log(LOG, 'iAP2 session link closed (event channel closed): to phone 2 packets'),
          'iAP2 session: the event channel closed -> the link closed, logged')
    time.sleep(2.5)
    check(len(wl.conns) == 4, 'iAP2 session: no reconnect without an event channel')
    with open(LOG, errors='replace') as f:
        check(f.read().count('links in a row ended within') == 1, 'iAP2 reconnect: the back-off logged once')
    tj.close()
    cj.sock.close()

    # a phone that stops reading the event channel: the link stalls (wlcpd's socket is no longer read), the small commands still
    # find room in the queue, and after 10 s the link is closed and opened again
    ck = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    ck.sock.settimeout(10)
    airplaypair.pair_verify(ck, pid, seed, paired)
    tk = airplaytiming.TimingServer(ck.sock.sock)
    st, _, body = ck.request('SETUP', 'rtsp://127.0.0.1/4245', plistlib.dumps(dict(setup, timingPort=tk.port), fmt=plistlib.FMT_BINARY),
                             {'Content-Type': 'application/x-apple-binary-plist'})
    sk = plistlib.loads(body) if st == 200 else {}
    deaf = socket.create_connection(('127.0.0.1', sk['eventPort']), timeout=10)
    deaf.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
    st, _, _ = ck.request('RECORD', 'rtsp://127.0.0.1/4245')
    check(st == 200 and wl.wait(lambda: len(wl.conns) == 5), 'iAP2 stall: link connected for a phone that will not read events')
    w5 = wl.conns[4] if len(wl.conns) > 4 else [None, bytearray(), True]
    flood = iap2_pkt(0x40, b'\x55' * 60000) * 80

    def pour():
        try:
            w5[0].sendall(flood)
        except OSError:
            pass
    t0 = time.time()
    threading.Thread(target=pour, daemon=True).start()
    time.sleep(1.5)
    ctl.sendto(b'keyframe', ('127.0.0.1', CTL))
    check(ctl.recv(256).decode() == 'ok', 'iAP2 stall: a keyframe request still finds room in the event queue')
    check(wait_log(LOG, 'iAP2 session link closed (event channel cannot keep up)', 15) and wl.wait(lambda: w5[2]),
          'iAP2 stall: after the stall limit the link is closed, logged (%.1f s)' % (time.time() - t0))
    check(wait_log(LOG, 'iAP2 session link: the event channel took no packet for 10 s', 1), 'iAP2 stall: the reason logged')
    check(wl.wait(lambda: len(wl.conns) == 6, 4), 'iAP2 stall: a new link 2 s later (a new session: no back-off from the last one)')
    deaf.close()
    check(wl.wait(lambda: len(wl.conns) == 6 and wl.conns[5][2]), 'iAP2 stall: the event channel closed -> link closed')
    tk.close()
    ck.sock.close()
    wl.close()

    # ---- settings app (APP-DESIGN.md 3.1): D3 policy at the session SETUP, D2 forget on the command port ----
    pidhex = bytes(pid, 'ascii').hex()
    def sess_plist(dev):
        return plistlib.dumps(dict(setup, deviceID=dev), fmt=plistlib.FMT_BINARY)
    sess_setup = sess_plist('77:88:99:AA:BB:CC')  # an address of the phone that is not the allowed one

    def try_setup(tag, body=None):
        cp = rtspclient.connect('127.0.0.1', PORT, 'lo0')
        cp.sock.settimeout(10)
        airplaypair.pair_verify(cp, pid, seed, paired)
        st, _, _ = cp.request('SETUP', 'rtsp://127.0.0.1/%d' % tag, body or sess_setup, {'Content-Type': 'application/x-apple-binary-plist'})
        return cp, st
    bt_record(age_s=500)  # an old handover: the record names nobody
    put(POLICY, 'v=1\nallow=11:22:33:44:55:66\n')
    cp, st = try_setup(5001)
    check(st == 403 and wait_log(LOG, 'refused: not the phone the setting Phones allows') and kv(ERRF).get('code') == 'E_POLICY',
          'D3: policy allows one phone, this one is not known as it: SETUP 403, logged, error file E_POLICY')
    cp.sock.close()
    # M9: the refusal counts as a failure for the pairing guard (the next pair-verify meets its backoff); a second refusal
    # within 60 s is not logged again
    probe = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    probe.sock.settimeout(10)
    try:
        airplaypair.pair_verify(probe, pid, seed, paired)
        check(False, 'M9: a refused SETUP puts the address on the pair-verify backoff')
    except Exception:
        check(wait_log(LOG, 'pair-verify from x.x.x.1 refused: too many attempts'), 'M9: a refused SETUP puts the address on the pair-verify backoff')
    probe.sock.close()
    time.sleep(2.5)
    cp, st = try_setup(5005)
    with open(LOG, errors='replace') as f:
        nref = f.read().count('refused: not the phone the setting Phones allows')
    check(st == 403 and nref == 1, 'M9: a second refusal within 60 s is not logged again (%d line(s))' % nref)
    cp.sock.close()
    time.sleep(2.5)
    # D3: the allowed address reported in the reversed byte order still matches; nothing known of the phone: fail open, logged
    cp, st = try_setup(5006, sess_plist('66:55:44:33:22:11'))
    check(st == 200, 'D3: the allowed address in the reversed byte order: SETUP 200')
    cp.sock.close()
    cp, st = try_setup(5007, sess_plist('not-an-address'))
    check(st == 200 and wait_log(LOG, 'allowed: no Bluetooth address known of the phone'), 'D3: nothing known of the phone: SETUP 200 (fail open), logged')
    cp.sock.close()
    put(PHONES, 'v=1\nn=1\nlhmi=-\nlseq=0\np0.bt=11:22:33:44:55:66\np0.peer=%s\np0.miss=0\np0.miss0=-\np0.listed=1\n' % pidhex)
    cp, st = try_setup(5002)
    check(st == 200, 'D3: the phones map names this pairing for the allowed phone: SETUP 200')
    cp.sock.close()
    time.sleep(10.5)  # the pair-verify budget of one address is 6 per 10 s
    put(POLICY, 'v=1\nallow=all\n')
    os.unlink(PHONES)
    cp, st = try_setup(5003)
    check(st == 200, 'D3: allow=all: every phone')
    cp.sock.close()
    os.unlink(POLICY)
    cp, st = try_setup(5004)
    check(st == 200, 'D3: no policy file: every phone')
    # D2: forget ends that pairing's connections; the peers file is left EMPTY (never deleted); pi, pk.hex, ltsk untouched
    ident0 = [open(os.path.join(PAIRDIR, n)).read() for n in ('pi', 'pk.hex', 'ltsk')]
    ctl.sendto(b'forget ABCD', ('127.0.0.1', CTL))
    check(ctl.recv(256).decode().startswith('err usage: forget PEER'), 'D2: forget with upper-case hex: usage')
    ctl.sendto(('forget ' + pidhex).encode(), ('127.0.0.1', CTL))
    check(ctl.recv(256).decode() == 'ok', 'D2: forget <peer>: ok')
    try:
        dead = cp.sock.recv(1) == b''
    except OSError:
        dead = True
    check(dead and wait_log(LOG, 'forget: a pairing removed'), 'D2: the connection verified with that pairing was closed')
    cp.sock.close()
    pf = os.path.join(PAIRDIR, 'peers')
    check(os.path.exists(pf) and os.path.getsize(pf) == 0, 'D2: the last pairing leaves an empty peers file (not a deleted one)')
    check([open(os.path.join(PAIRDIR, n)).read() for n in ('pi', 'pk.hex', 'ltsk')] == ident0, 'D2: pi, pk.hex and ltsk unchanged')
    ctl.sendto(('forget ' + pidhex).encode(), ('127.0.0.1', CTL))
    check(ctl.recv(256).decode() == 'err not found', 'D2: forget again: err not found')
    time.sleep(2.5)  # a failed pair-verify below puts 127.0.0.1 on a backoff; let the earlier ones run out first
    gone_phone = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    try:
        airplaypair.pair_verify(gone_phone, pid, seed, paired)
        check(False, 'D2: the forgotten phone cannot verify any more')
    except Exception:
        check(True, 'D2: the forgotten phone cannot verify any more')
    gone_phone.sock.close()
finally:
    if daemon.poll() is None:
        daemon.send_signal(signal.SIGTERM)
    try:
        rc = daemon.wait(timeout=5)
    except subprocess.TimeoutExpired:
        daemon.kill()
        rc = -9
    shutil.rmtree(pkg, ignore_errors=True)
check(rc == 0, 'SIGTERM: clean exit (%s)' % rc)
check(not os.path.exists(PID), 'pid file removed')
check(not os.path.exists(RSTATE), 'receiver state file removed at exit')
with open(LOG, errors='replace') as f:
    lg = f.read()
secrets = [open(os.path.join(PAIRDIR, 'ltsk')).read().strip(), seed.hex(), shared.hex(), pid, pi_file,
           'AA:BB:CC:DD:EE:FF', 'Sim Phone', '127.0.0.1']
check(not any(s.lower() in lg.lower() for s in secrets), 'log holds no seed, secret, identifier, phone name or full address')
check('x.x.x.1' in lg, 'addresses masked as x.x.x.N')
check(os.path.getsize(LOG) < 128 * 1024, 'log within its cap')
print('phone_sim: %d passed, %d failed' % (passed, fails))
sys.exit(1 if fails else 0)

# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 2 end to end: the airplayd binary in a media session against a simulated iPhone on 127.0.0.1.
# The phone side uses harbour-sailplay's phone-side protocol modules exactly as phone_sim.py does (copied into a temporary package
# at run time from a checkout the caller made; nothing is fetched or kept) for pair-setup, pair-verify, the encrypted control
# channel, the NTP responder and the event channel framing. The stream senders are the other modules' test programs, built by
# the Makefile from their sources: cluster/test/fakephone.c (alt screen records), audio/test/fakephone.c (sealed AAC/Opus
# datagrams, and the phone side of the microphone uplink: it opens the packets with the input key), cluster/test/fake_consumer.c
# (the MOST bridge reading the ring), test/ap_testtool.c (main screen records, expected Annex B, WAV comparison).
# Covered: 110 -> video_file identical to the expected Annex B (a second connection that starts with a P-frame gets forceKeyFrame
# for the main display and resumes at the IDR; it replaces a hung connection, which the receiver closes); 111 -> ring frames, sizes, keyframe hints and timestamps as sent, the bridge's
# IDR requests -> forceKeyFrame for the alt display at most once per second; 102 AAC-LC and 101 Opus -> WAV sink compared with
# ffmpeg's decode; 100 microphone uplink decrypted on the phone side, decoded by ffmpeg, compared with the source; input commands
# on the command port -> hidSendReport decoded with the descriptors the phone got in /info, requestSiri, setNightMode, requestUI;
# modesChanged -> session file and status; the HMI session file (offered, up, heartbeat, removed) and the request file (connect ->
# requestUI, disconnect -> TEARDOWN and drop, reconnect refused during the hold); the supervisor's hint file (hotspot=want alone
# in a file without a session, in the session file during one, removed with the hint and at exit); SIGTERM.
# usage: python3 -I media_sim.py <airplayd> <sailplay checkout> <scratch dir> <build dir> <reference dir>   exit 0, 1 fail, 77 skip
import os, plistlib, shutil, signal, socket, subprocess, sys, tempfile, threading, time

if len(sys.argv) != 6 or not os.path.isfile(os.path.join(sys.argv[2], 'carplay_proto', 'pairsetup.py')):
    print('media_sim: no sailplay checkout given: SKIPPED')
    sys.exit(77)
BIN, SAIL, WORK, BUILD, REF = sys.argv[1:6]
MODS = ('crypto', 'pubkey', 'srp6a', 'tlv8', 'pairsetup', 'pairverify', 'controlcipher', 'rtspclient', 'airplaypair', 'airplaytiming')
pkg = tempfile.mkdtemp(prefix='sailplay-pure-')
try:
    os.mkdir(os.path.join(pkg, 'carplay_proto'))
    open(os.path.join(pkg, 'carplay_proto', '__init__.py'), 'w').close()
    for m in MODS:
        shutil.copy(os.path.join(SAIL, 'carplay_proto', m + '.py'), os.path.join(pkg, 'carplay_proto', m + '.py'))
    sys.path.insert(0, pkg)
    from carplay_proto import crypto, controlcipher, rtspclient, airplaypair, airplaytiming
except Exception as e:
    print('media_sim: sailplay modules not importable (%s): SKIPPED' % e)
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


def free_port(kind=socket.SOCK_STREAM):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def read(path):
    try:
        with open(path, 'rb') as f:
            return f.read()
    except OSError:
        return None


def wait_for(fn, timeout=5.0, step=0.05):
    end = time.time() + timeout
    while time.time() < end:
        r = fn()
        if r:
            return r
        time.sleep(step)
    return fn()


def wait_log(path, needle, timeout=5.0):
    return wait_for(lambda: needle.encode() in (read(path) or b''), timeout)


def session_file(path):
    b = read(path)
    if b is None:
        return None
    return dict(l.split('=', 1) for l in b.decode('utf-8', 'replace').splitlines() if '=' in l)


# ---- HID report descriptors, as the phone parses them ----
def hid_layout(desc):
    page = size = count = bit = 0
    lmin = lmax = 0
    us, fields, i = [], [], 0
    while i < len(desc):
        b = desc[i]
        sz = 4 if b & 3 == 3 else b & 3
        v = int.from_bytes(desc[i + 1:i + 1 + sz], 'little')
        sv = v - (1 << (8 * sz)) if sz and v >= 1 << (8 * sz - 1) else v
        tag = b & 0xfc
        if tag == 0x04:
            page = v
        elif tag == 0x14:
            lmin = sv
        elif tag == 0x24:
            lmax = sv
        elif tag == 0x74:
            size = v
        elif tag == 0x94:
            count = v
        elif tag == 0x08:
            us.append((page, v))
        elif tag == 0xa0:
            us = []
        elif tag == 0x80:
            if v & 1:
                bit += size * count
            elif v & 2:
                for c in range(count):
                    u = us[min(c, len(us) - 1)] if us else (page, 0)
                    fields.append({'page': u[0], 'usage': u[1], 'bit': bit, 'size': size, 'lmin': lmin, 'lmax': lmax, 'array': False})
                    bit += size
            else:
                fields.append({'array': True, 'bit': bit, 'size': size, 'usages': list(us), 'lmin': lmin})
                bit += size * count
            us = []
        i += 1 + sz
    return fields


def fval(rep, f):
    v = 0
    for k in range(f['size']):
        v |= ((rep[(f['bit'] + k) // 8] >> ((f['bit'] + k) % 8)) & 1) << k
    if f['lmin'] < 0 and v >= 1 << (f['size'] - 1):
        v -= 1 << f['size']
    return v


def field(fields, page, usage, nth=0):
    for f in fields:
        if not f['array'] and f['page'] == page and f['usage'] == usage:
            if nth == 0:
                return f
            nth -= 1
    return None


def free_udp_run(n):
    """a base port whose n consecutive UDP ports are free on 127.0.0.1 now"""
    for _ in range(200):
        base = free_port(socket.SOCK_DGRAM)
        if base + n > 65535:
            continue
        socks = []
        try:
            for i in range(n):
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                socks.append(s)
                s.bind(('127.0.0.1', base + i))
            return base
        except OSError:
            pass
        finally:
            for s in socks:
                s.close()
    raise RuntimeError('no run of %d free UDP ports' % n)


# ---- configuration and the bridge stand-in ----
PORT, CTL, NUDGE = free_port(), free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM)
# fixed session ports, as on the unit (the hotspot firewall opens exactly the configured ones): every listener must use them
FIX = {'event_port': free_port(), 'screen_port': free_port(), 'alt_screen_port': free_port(), 'data_port': free_port(),
       'timing_port': free_port(socket.SOCK_DGRAM), 'keepalive_port': free_port(socket.SOCK_DGRAM), 'audio_port_base': free_udp_run(6)}
# the HMI package's audio port (hmi_audio.h): a socket of this test stands in for it
HAU = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
HAU.bind(('127.0.0.1', 0))
HAU.settimeout(3)
LOG, PID = os.path.join(WORK, 'airplayd.log'), os.path.join(WORK, 'airplayd.pid')
PAIRDIR, HMI, WAV, SRC = (os.path.join(WORK, d) for d in ('pairing', 'hmi', 'wav', 'most-src'))
for d in (WAV, SRC):
    os.makedirs(d, exist_ok=True)
RING, IDR = os.path.join(WORK, 'ring.bin'), os.path.join(WORK, 'idr.request')
SESSION, REQUEST = os.path.join(HMI, 'session'), os.path.join(HMI, 'request')
HINT = os.path.join(WORK, 'hmi-hint')
VIDEO = os.path.join(WORK, 'main_out.h264')
STATS, TUNE = os.path.join(WORK, 'stats', 'airplayd-stats.log'), os.path.join(WORK, 'airplayd-tune.conf')
# the tuning overlay (ap_conf_load_tune): whitelisted keys applied, others ignored with one log line
with open(TUNE, 'w') as f:
    f.write('# tuning\naudio_latency_ms = 40\nprio_audio = 20\nlisten_port = 1\nbogus_key = 7\n')
conf = os.path.join(WORK, 'airplayd.conf')
with open(conf, 'w') as f:
    f.write('\n'.join([
        'log_path = ' + LOG, 'pid_path = ' + PID, 'log_level = 3', 'log_floor_kb = 0', 'stats_interval_s = 2',
        'listen_addr = 127.0.0.1', 'listen_port = %d' % PORT, 'ctl_port = %d' % CTL, 'hmi_nudge_port = %d' % NUDGE,
        'idle_timeout_s = 30', 'pi_file = %s/pi' % PAIRDIR, 'pk_file = %s/pk.hex' % PAIRDIR, 'ltsk_file = %s/ltsk' % PAIRDIR,
        'peers_file = %s/peers' % PAIRDIR, 'bt_phone_path = ' + os.path.join(WORK, 'bt-phone'), 'auth_signer = fake', 'test_hooks = yes', 'name = Sim Car', 'device_id = 02:00:00:00:00:01',
        'timing_burst = 3', 'timing_burst_gap_ms = 50', 'timing_interval_ms = 300',
        'video_backend = file', 'video_file = ' + VIDEO, 'keyframe_min_ms = 1000',
        'alt_enable = yes', 'cluster_src_dir = ' + SRC, 'cluster_ring_path = ' + RING, 'cluster_idr_path = ' + IDR, 'cluster_owner_idle_ms = 3000',
        'audio_sink = wav', 'audio_wav_dir = ' + WAV, 'mic_source = wav', 'mic_wav = ' + os.path.join(REF, 'mic_in.wav'),
        'hmi_session_path = ' + SESSION, 'hmi_request_path = ' + REQUEST, 'hmi_hint_path = ' + HINT, 'hmi_refresh_ms = 1000', 'hmi_disconnect_hold_s = 3', 'hmi_audio_port = %d' % HAU.getsockname()[1],
        'stats_log_path = ' + STATS, 'stats_log_kb = 8', 'stats_log_interval_s = 1', 'tune_path = ' + TUNE]
        + ['%s = %d' % kv for kv in sorted(FIX.items())] + ['']))
procs = []
consumer = subprocess.Popen([os.path.join(BUILD, 'fake_consumer'), '--dir', SRC, '--ring', RING, '--idr', IDR, '--idr-every', '1',
                             '--duration', '120'], stdout=open(os.path.join(WORK, 'fc.out'), 'w'), stderr=subprocess.STDOUT)
procs.append(consumer)
check(wait_log(os.path.join(WORK, 'fc.out'), 'event=start', 10), 'bridge stand-in (fake_consumer) made the ring')
daemon = subprocess.Popen([BIN, '-c', conf], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
events = []          # (time, plist)
ev_lock = threading.Lock()


def events_of(t, since=0):
    with ev_lock:
        return [(ts, e) for ts, e in events[since:] if isinstance(e, dict) and e.get('type') == t]


def event_server(ev):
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
            with ev_lock:
                events.append((time.time(), plistlib.loads(body) if body else None))
            ev.sendall(('RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n' % h.get('cseq', '0')).encode())
    except Exception as e:
        with ev_lock:
            events.append((time.time(), repr(e)))


def bplist(d):
    return plistlib.dumps(d, fmt=plistlib.FMT_BINARY)


PL = {'Content-Type': 'application/x-apple-binary-plist'}


def connect_session(pid, seed, paired, name='Sim Phone'):
    """pair-verify, session SETUP, event channel; returns (client, shared, timing, event socket, SETUP reply)"""
    c = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    c.sock.settimeout(10)
    v = airplaypair.pair_verify(c, pid, seed, paired)
    timing = airplaytiming.TimingServer(c.sock.sock)
    setup = {'deviceID': 'AA:BB:CC:DD:EE:FF', 'macAddress': '11:22:33:44:55:66', 'model': 'iPhone14,6', 'name': name,
             'sessionUUID': '4f0e8c2a-3a6f-4c1b-9d55-2b7c1a0e9f11', 'timingPort': timing.port, 'keepAliveLowPower': True}
    st, _, body = c.request('SETUP', 'rtsp://127.0.0.1/4242', bplist(setup), PL)
    sr = plistlib.loads(body) if st == 200 else {}
    rd = crypto.hkdf_sha512(v.shared, b'Events-Salt', b'Events-Write-Encryption-Key', 32)
    wr = crypto.hkdf_sha512(v.shared, b'Events-Salt', b'Events-Read-Encryption-Key', 32)
    es = socket.create_connection(('127.0.0.1', sr['eventPort']), timeout=10)
    ev = rtspclient.EncryptedSocket(es, controlcipher.ControlCipher(rd, wr))
    threading.Thread(target=event_server, args=(ev,), daemon=True).start()
    return c, v.shared, timing, es, sr


def ctl(cmd):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(3)
    s.sendto(cmd.encode(), ('127.0.0.1', CTL))
    try:
        return s.recv(512).decode()
    finally:
        s.close()


def tool(*args):
    return subprocess.run([os.path.join(BUILD, 'ap_testtool')] + list(args), capture_output=True, text=True, timeout=60)


rc = None
try:
    check(wait_log(LOG, 'airplayd started', 10), 'daemon started (video file, audio wav, mic wav, cluster on)')
    check(session_file(SESSION) is None, 'no session file before a phone')

    # ---- the supervisor's hint (hotspot=want) without a session: a file that is not a session ----
    def put_hint(text):
        with open(HINT + '.new', 'w') as f:
            f.write(text)
        os.rename(HINT + '.new', HINT)

    put_hint('hotspot=want\n')
    check(wait_for(lambda: session_file(SESSION) == {'v': '1', 'hotspot': 'want'}, 3),
          'hint without a session: v=1 + hotspot=want (%s)' % session_file(SESSION))
    put_hint('foo=bar\nhotspot=maybe\n')
    check(wait_for(lambda: session_file(SESSION) is None, 3), 'hint without hotspot=want: the file removed')
    put_hint('hotspot=want\n')
    check(wait_for(lambda: session_file(SESSION) is not None, 3), 'hint back')
    os.unlink(HINT)
    check(wait_for(lambda: session_file(SESSION) is None, 3), 'hint removed: the file removed')
    seed, pid = bytes(range(0x40, 0x60)), '11111111-2222-4333-8444-555555555555'
    with open(os.path.join(WORK, 'bt-phone'), 'w') as f:  # wlcpd's record after the Bluetooth handover (IPC.md)
        now_ms = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)
        f.write('v=1\nt=%d\nwifi_ts_ms=%d\nip=127.0.0.1\n' % (now_ms, now_ms))
    c0 = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    c0.sock.settimeout(10)
    paired = airplaypair.pair_setup(c0, pid, seed)
    c0.sock.close()
    check(paired.is_paired, 'pair-setup')
    client, shared, timing, evsock, sr = connect_session(pid, seed, paired)
    check(sr.get('eventPort') and sr.get('timingPort'), 'session SETUP')
    check(sr.get('eventPort') == FIX['event_port'] and sr.get('timingPort') == FIX['timing_port'] and
          sr.get('keepAlivePort') == FIX['keepalive_port'], 'session SETUP: event, timing and keep-alive ports are the configured ones (%s)' %
          dict((k, sr.get(k)) for k in ('eventPort', 'timingPort', 'keepAlivePort')))

    # ---- HMI session file: offered, then up ----
    sf = wait_for(lambda: session_file(SESSION), 3)
    check(sf and sf.get('v') == '1' and sf.get('state') == 'offered' and sf.get('name') == 'Sim Phone' and
          sf.get('bt') == 'AA:BB:CC:DD:EE:FF' and 1 <= len(sf.get('id', '')) <= 32, 'session file: v=1, offered, name, bt, id (%s)' % sf)
    check((sf or {}).get('route') == 'b', 'session file: route=b (the HMI runs its stand-in DSICarplay)')
    sid = (sf or {}).get('id')
    st, _, body = client.request('GET', '/info', b'')
    info = plistlib.loads(body) if st == 200 else {}
    hid = {d['uuid']: hid_layout(d['hidDescriptor']) for d in info.get('hidDevices', [])}
    check(sorted(hid) == ['2a2a2a2a', '2a2a2a2b', '2a2a2a2c', '2a2a2a2d'], '/info: four HID devices with descriptors')
    lats = {d.get('outputLatencyMicros') for d in info.get('audioLatencies', [])}
    check(lats == {40000}, '/info: outputLatencyMicros from audio_latency_ms of the tuning overlay (%s)' % lats)
    lg0 = (read(LOG) or b'').decode('utf-8', 'replace')
    check('tuning overlay applied: audio_latency_ms=40 prio_audio=20' in lg0 and 'keys not tunable there, ignored: listen_port,bogus_key' in lg0 and
          'audio on (20; nvaudio writer 18, microphone reader 18)' in lg0,
          'tuning overlay: whitelisted keys applied (each key=value logged), the others named once and ignored')
    main_uuid, alt_uuid = info['displays'][0]['uuid'], info['displays'][1]['uuid']
    st, _, _ = client.request('RECORD', 'rtsp://127.0.0.1/4242')
    check(st == 200 and wait_for(lambda: (session_file(SESSION) or {}).get('state') == 'up', 3), 'RECORD: session file state=up')
    m0 = os.stat(SESSION).st_mtime_ns
    check(wait_for(lambda: os.path.exists(SESSION) and os.stat(SESSION).st_mtime_ns != m0, 3), 'session file refreshed (heartbeat)')
    check('hotspot' not in (session_file(SESSION) or {}), 'no hint: no hotspot key in the session file')
    put_hint('hotspot=want\n')
    check(wait_for(lambda: (session_file(SESSION) or {}).get('hotspot') == 'want', 3) and
          (session_file(SESSION) or {}).get('id') == sid and (session_file(SESSION) or {}).get('state') == 'up',
          'hint during the session: hotspot=want in the session file, same id, state=up')
    os.unlink(HINT)
    check(wait_for(lambda: 'hotspot' not in (session_file(SESSION) or {'hotspot': 1}), 3) and (session_file(SESSION) or {}).get('id') == sid,
          'hint removed: the key gone, the session file stays')

    # ---- the phone's modes ----
    modes = {'type': 'modesChanged', 'params': {'resources': [{'resourceID': 1, 'entity': 1}, {'resourceID': 2, 'entity': 2}],
                                                'appStates': [{'appStateID': 1, 'speechMode': -1}, {'appStateID': 2, 'entity': 0},
                                                              {'appStateID': 3, 'entity': 1}]}}
    st, _, _ = client.request('POST', '/command', bplist(modes), PL)
    check(st == 200 and wait_for(lambda: (session_file(SESSION) or {}).get('screen') == 'phone', 3),
          'modesChanged: screen=phone in the session file')
    sf = session_file(SESSION) or {}
    check(sf.get('audio') == 'car' and sf.get('speech') == 'none' and sf.get('call') == 'none' and sf.get('turns') == 'phone' and
          sf.get('id') == sid, 'modes in the session file: audio=car speech=none call=none turns=phone, same id')
    check('screen=phone audio=car' in ctl('status'), 'ctl status shows the modes')

    # ---- streams ----
    def ds_key(sid_, kind=b'DataStream-Output-Encryption-Key'):
        return crypto.hkdf_sha512(shared, ('DataStream-Salt%d' % (sid_ & 0xFFFFFFFFFFFFFFFF)).encode(), kind, 32)

    mic_port = free_port(socket.SOCK_DGRAM)
    # as a real iPhone: random 64-bit ids, written as signed plist integers, so some are "negative" (car 2026-11-22)
    ids = {110: 0x1110, 111: -0x5A5A5A5A5A5A5A5B, 102: -0x1102, 101: 0x1101, 100: 0x1100}
    for t, i in ids.items():
        with open(os.path.join(WORK, 'k%d.hex' % t), 'w') as f:
            f.write(ds_key(i).hex() + '\n')
    with open(os.path.join(WORK, 'kmic.hex'), 'w') as f:
        f.write(ds_key(ids[100], b'DataStream-Input-Encryption-Key').hex() + '\n')
    mic = subprocess.Popen([os.path.join(BUILD, 'au_fakephone'), 'recv-mic', str(mic_port), os.path.join(WORK, 'kmic.hex'), '15',
                            os.path.join(WORK, 'mic_out.ogg')], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    procs.append(mic)
    check(mic.stdout.readline().strip() == 'ready', 'phone microphone receiver ready')
    streams = [{'type': 110, 'streamConnectionID': ids[110], 'uuid': main_uuid},
               {'type': 111, 'streamConnectionID': ids[111], 'uuid': alt_uuid},
               {'type': 102, 'streamConnectionID': ids[102], 'audioType': 'media', 'audioFormat': 0x800000, 'audioLatencyMs': 400,
                'framesPerPacket': 1024},
               {'type': 101, 'streamConnectionID': ids[101], 'audioType': 'default', 'audioFormat': 0x10000000, 'audioLatencyMs': 60,
                'framesPerPacket': 320},
               {'type': 100, 'streamConnectionID': ids[100], 'audioType': 'telephony', 'audioFormat': 0x10000000, 'audioLatencyMs': 60,
                'framesPerPacket': 320, 'dataPort': mic_port}]
    st, _, body = client.request('SETUP', 'rtsp://127.0.0.1/4242', bplist({'streams': streams}), PL)
    rs = {s['type']: s for s in plistlib.loads(body)['streams']} if st == 200 else {}
    check(sorted(rs) == [100, 101, 102, 110, 111], 'stream SETUP 110, 111, 102, 101, 100')
    want = {110: (FIX['screen_port'], None), 111: (FIX['alt_screen_port'], None)}
    for at in (100, 101, 102):
        want[at] = (FIX['audio_port_base'] + 2 * (at - 100), FIX['audio_port_base'] + 2 * (at - 100) + 1)
    got = dict((t_, (s.get('dataPort'), s.get('controlPort'))) for t_, s in rs.items())
    check(got == want, 'stream SETUP: screen 110/111 and audio 100/101/102 data and control ports are the configured ones (%s)' % got)
    check(wait_log(LOG, 'audio: microphone uplink Opus 16000 Hz mono 20 ms from wav'), 'microphone uplink started on stream 100')
    wants, hau_from = [], set()
    try:
        while len(wants) < 2:
            dg, src = HAU.recvfrom(256)
            hau_from.add(src[1])
            wants.append(dg.decode().split(' ', 3)[3].strip())
    except socket.timeout:
        pass
    check(sorted(wants) == ['want media on', 'want phone on'], 'HMI audio: stream 102 -> want media, 100 telephony -> want phone (%s)' % wants)
    check(ctl('audio granted phone 2') == 'ok' and 'hmiaudio=media,phone/phone' in ctl('status'), 'HMI audio grant recorded (ctl status)')

    def send_records(port, path):
        s = socket.create_connection(('127.0.0.1', port), timeout=10)
        data = read(path)
        for o in range(0, len(data), 16384):
            s.sendall(data[o:o + 16384])
        time.sleep(0.3)
        s.close()

    r = tool('records', ds_key(ids[110]).hex(), os.path.join(REF, 'main.h264'), os.path.join(WORK, 'main_rec.bin'))
    check(r.returncode == 0, 'main screen records made (%s)' % r.stdout.strip())
    n_ev0 = len(events)
    t_start = time.time()
    senders = [
        subprocess.Popen([os.path.join(BUILD, 'cl_fakephone'), str(rs[111]['dataPort']), ds_key(ids[111]).hex(),
                          os.path.join(REF, 'alt.h264'), '--fps', '30', '--expect', os.path.join(WORK, 'exp_alt.txt')],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True),
        subprocess.Popen([os.path.join(BUILD, 'au_fakephone'), 'send', 'aac', os.path.join(REF, 'media.aac'), os.path.join(WORK, 'k102.hex'),
                          str(rs[102]['dataPort']), '48000', '1024'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True),
        subprocess.Popen([os.path.join(BUILD, 'au_fakephone'), 'send', 'opus', os.path.join(REF, 's16.ogg'), os.path.join(WORK, 'k101.hex'),
                          str(rs[101]['dataPort']), '48000', '960'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)]
    procs.extend(senders)
    vt = threading.Thread(target=send_records, args=(rs[110]['dataPort'], os.path.join(WORK, 'main_rec.bin')))
    vt.start()

    # ---- input while the streams run ----
    answers = [ctl(c) for c in ('touch down 120 200', 'touch move 130 210', 'touch up', 'knob rotate -3', 'knob press',
                                'button playpause', 'button next', 'button prev', 'button hook', 'button drop', 'button home',
                                'button siri', 'night 1', 'ui')]
    check(answers == ['ok'] * len(answers), 'command port: input commands accepted (%s)' % answers)

    # ---- every socket of the daemon in the full session: only configured ports (no ephemeral bind facing the phone) ----
    lsof = shutil.which('lsof') or ('/usr/sbin/lsof' if os.path.exists('/usr/sbin/lsof') else None)
    if lsof:
        out = subprocess.run([lsof, '-nP', '-a', '-p', str(daemon.pid), '-i'], capture_output=True, text=True, timeout=30).stdout
        socks = []
        for line in out.splitlines()[1:]:
            f = line.split()
            proto = next((x for x in f if x in ('TCP', 'UDP')), None)
            name = f[f.index(proto) + 1] if proto else ''
            socks.append((proto, int(name.split('->')[0].rsplit(':', 1)[1]), '(LISTEN)' in line))
        tcp_ok = {PORT, FIX['event_port'], FIX['screen_port'], FIX['alt_screen_port'], FIX['data_port']}
        udp_ok = ({CTL, NUDGE, FIX['timing_port'], FIX['keepalive_port']} | set(range(FIX['audio_port_base'], FIX['audio_port_base'] + 6))
                  | hau_from)
        odd = [s for s in socks if not ((s[0] == 'TCP' and s[1] in tcp_ok) or (s[0] == 'UDP' and s[1] in udp_ok))]
        listen = set(s[1] for s in socks if s[0] == 'TCP' and s[2])
        udp = set(s[1] for s in socks if s[0] == 'UDP')
        check(socks and not odd, 'lsof: all %d sockets of the daemon on configured ports (other: %s)' % (len(socks), odd))
        check({PORT, FIX['event_port']} <= listen <= {PORT, FIX['event_port'], FIX['screen_port'], FIX['alt_screen_port']},
              'lsof: TCP listeners = control, event (110, 111 only until their one connection came) (%s)' % sorted(listen))
        check(udp >= {FIX['timing_port'], FIX['keepalive_port']} | set(range(FIX['audio_port_base'], FIX['audio_port_base'] + 6)),
              'lsof: UDP timing, keep-alive and the six audio ports bound (%s)' % sorted(udp))
    else:
        print('note: lsof not found, the socket listing is not checked')
    vt.join()
    outs = [p.communicate(timeout=30)[0] for p in senders]
    check(all(p.returncode == 0 for p in senders), 'senders finished (%s)' % [o.strip()[-60:] for o in outs])
    t_end = time.time()
    time.sleep(1.0)  # audio playout (latency 400 ms for media) and the last ring frames

    hidr = [(e['uuid'], e['hidReport']) for _, e in events_of('hidSendReport', n_ev0)]
    th = hid['2a2a2a2a']
    x, y, tip = field(th, 1, 0x30), field(th, 1, 0x31), field(th, 0x0d, 0x33)
    touches = [(fval(r, x), fval(r, y), fval(r, tip)) for u, r in hidr if u == '2a2a2a2a']
    check(touches == [(120, 200, 1), (130, 210, 1), (130, 210, 0)], 'touch reports decoded with the /info descriptor: %s' % touches)
    kh = hid['2a2a2a2b']
    knob = [(fval(r, field(kh, 1, 0x38)), fval(r, field(kh, 9, 1)), fval(r, field(kh, 0x0c, 0x223))) for u, r in hidr if u == '2a2a2a2b']
    check(knob == [(-3, 0, 0), (0, 0, 0), (0, 1, 0), (0, 0, 0), (0, 0, 1), (0, 0, 0)],
          'knob: wheel -3 and back, select down/up, AC Home down/up: %s' % knob)
    marr, tarr = [f for f in hid['2a2a2a2c'] if f['array']][0], [f for f in hid['2a2a2a2d'] if f['array']][0]
    media = [marr['usages'][r[0]][1] for u, r in hidr if u == '2a2a2a2c']
    tel = [tarr['usages'][r[0]][1] for u, r in hidr if u == '2a2a2a2d']
    check(media == [0xcd, 0, 0xb5, 0, 0xb6, 0] and tel == [0x20, 0, 0x26, 0],
          'media keys play/pause, next, previous and telephony hook, drop (usages %s %s)' % ([hex(v) for v in media], [hex(v) for v in tel]))
    siri = [e['params']['siriAction'] for _, e in events_of('requestSiri', n_ev0)]
    check(siri == [2, 3], 'requestSiri 2 then 3 (%s)' % siri)
    check([e['params'] for _, e in events_of('setNightMode', n_ev0)] == [{'nightMode': True}], 'setNightMode true')
    check(len(events_of('requestUI', n_ev0)) == 1, 'requestUI')

    # ---- 111 -> ring ----
    fc = (read(os.path.join(WORK, 'fc.out')) or b'').decode()
    got = []
    for line in fc.splitlines():
        if line.startswith('frame '):
            kv = dict(p.split('=', 1) for p in line.split()[1:])
            got.append('size=%s key=%s ts=%s' % (kv['size'], kv['key'], kv['ts']))
    exp = (read(os.path.join(WORK, 'exp_alt.txt')) or b'').decode().split('\n')[:-1]
    check(len(exp) == 90 and got == exp, '111 -> ring: %d frames, sizes, keyframe hints and timestamps as sent (%d read)' % (len(exp), len(got)))
    check('event=session src=wireless state=start' in fc and not any(w in fc for w in ('event=drop', 'bad-frame', 'bad-config', 'overrun')),
          'ring: session start, no drops or bad frames at the bridge')
    alt_kf = [ts for ts, e in events_of('forceKeyFrame', n_ev0) if e.get('params', {}).get('uuid') == alt_uuid]
    gaps = [b - a for a, b in zip(alt_kf, alt_kf[1:])]
    check(len(alt_kf) >= 2 and all(g >= 0.9 for g in gaps), "bridge IDR requests -> forceKeyFrame(alt) at most once per second "
          "(%d in %.1f s, gaps %s)" % (len(alt_kf), t_end - t_start, ['%.2f' % g for g in gaps]))
    check(wait_log(LOG, 'keyframe request (consumer)'), 'the IDR request file of the bridge was read')

    # ---- 111: the phone closed its connection: the stream ended as at a TEARDOWN (ring owner given back); a second
    #      connection under the same SETUP (same key, nonce from 0) is refused; a new SETUP gives a new key ----
    def log_count(needle):
        return (read(LOG) or b'').count(needle.encode())

    def fc_lines():
        return (read(os.path.join(WORK, 'fc.out')) or b'').decode().splitlines()

    check(wait_log(LOG, 'stream 111 (alt screen): phone closed the connection, stream ended'),
          '111 closed by the phone without TEARDOWN: stream ended')
    check(wait_for(lambda: any('src=wireless state=stop' in l for l in fc_lines()), 3) and
          wait_for(lambda: not os.path.exists(os.path.join(SRC, 'owner')), 3), '111 ended: ring owner given back at once')
    try:
        again = socket.create_connection(('127.0.0.1', rs[111]['dataPort']), timeout=2)
        again.settimeout(2)
        try:
            refused = again.recv(1) == b''
        except OSError:
            refused = True
        again.close()
    except OSError:
        refused = True
    check(refused, '111: no second connection under the same SETUP')
    n_conn = log_count('cluster: alt screen connected')
    st, _, body = client.request('SETUP', 'rtsp://127.0.0.1/4242', bplist({'streams': [{'type': 111, 'streamConnectionID': 0x2111,
                                                                                         'uuid': alt_uuid}]}), PL)
    p111 = plistlib.loads(body)['streams'][0]['dataPort'] if st == 200 else 0
    hung = socket.create_connection(('127.0.0.1', p111), timeout=5)
    check(wait_for(lambda: log_count('cluster: alt screen connected') > n_conn, 3), '111: new SETUP, its one connection accepted')
    fc0 = len(fc_lines())
    # ---- owner idle: no frame for cluster_owner_idle_ms -> session stop reason=idle, owner file removed ----
    check(wait_for(lambda: any('src=wireless state=stop' in l and 'reason=idle' in l for l in fc_lines()[fc0:]), 6),
          '111: no frames for 3 s: session stop reason=idle at the bridge')
    check(wait_log(LOG, 'session stop (idle), owner released') and not os.path.exists(os.path.join(SRC, 'owner')),
          '111: owner file removed after the idle time')
    check('cluster=released' in ctl('status'), 'ctl status: cluster released')
    hung.close()

    # ---- 110 -> video file; then a second connection starting with a P-frame ----
    main_kf0 = len([1 for _, e in events_of('forceKeyFrame', n_ev0) if e.get('params', {}).get('uuid') == main_uuid])
    check(main_kf0 == 0, 'clean main stream: no keyframe request')
    n_ev1 = len(events)
    st, _, body = client.request('SETUP', 'rtsp://127.0.0.1/4242', bplist({'streams': [{'type': 110, 'streamConnectionID': 0x2110}]}), PL)
    p110 = plistlib.loads(body)['streams'][0]['dataPort'] if st == 200 else 0
    r = tool('records', ds_key(0x2110).hex(), os.path.join(REF, 'main.h264'), os.path.join(WORK, 'main_rec2.bin'), '1')
    # ---- 110: one connection, starting with a P-frame; the phone closes it without TEARDOWN: the stream ends ----
    n_vconn = log_count('video: main screen connected')
    log1 = len(read(LOG) or b'')
    send_records(p110, os.path.join(WORK, 'main_rec2.bin'))
    check(wait_for(lambda: log_count('video: main screen connected') > n_vconn, 3), '110: the connection accepted')
    check(wait_log(LOG, 'stream 110 (main screen): phone closed the connection, stream ended'),
          '110 closed by the phone without TEARDOWN: stream ended')
    wait_for(lambda: b'video: stream end (teardown)' in (read(LOG) or b'')[log1:], 3)
    log_d = (read(LOG) or b'')[log1:].decode('utf-8', 'replace')
    stat110 = ctl('status')
    check('video: stream end (teardown)' in log_d and 'bad tag' not in log_d and 'video=off' in stat110,
          '110 closed: decoder released as at a TEARDOWN (ctl status video=off) (%s)' % stat110.split(' cluster')[0])
    try:
        again = socket.create_connection(('127.0.0.1', p110), timeout=2)
        again.settimeout(2)
        try:
            refused = again.recv(1) == b''
        except OSError:
            refused = True
        again.close()
    except OSError:
        refused = True
    check(refused, '110: no second connection under the same SETUP')
    main_kf = wait_for(lambda: [e for _, e in events_of('forceKeyFrame', n_ev1) if e.get('params', {}).get('uuid') == main_uuid], 3)
    check(main_kf and wait_log(LOG, 'video: keyframe request (waiting for IDR)'), 'P-frame first: forceKeyFrame for the main display')
    st, _, _ = client.request('TEARDOWN', 'rtsp://127.0.0.1/4242', bplist({'streams': [{'type': 110}]}), PL)
    check(st == 200, 'TEARDOWN of 110 after its end: 200')
    tool('expect-annexb', os.path.join(REF, 'main.h264'), os.path.join(WORK, 'exp1.h264'))
    tool('expect-annexb', os.path.join(REF, 'main.h264'), os.path.join(WORK, 'exp2.h264'), '30')
    exp_video = read(os.path.join(WORK, 'exp1.h264')) + read(os.path.join(WORK, 'exp2.h264'))
    got_video = read(VIDEO) or b''
    check(got_video == exp_video, '110 -> video_file: Annex B identical to the phone stream, then the second stream from its IDR '
          '(%d vs %d bytes)' % (len(got_video), len(exp_video)))

    # ---- HMI connect request -> requestUI ----
    n_ev2 = len(events)
    with open(REQUEST + '.new', 'w') as f:
        f.write('v=1\nhmi=4711\nseq=1\nreq=connect\nid=%s\n' % sid)
    os.rename(REQUEST + '.new', REQUEST)
    socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(('WLHMI 1 1 connect %s\n' % sid).encode(), ('127.0.0.1', NUDGE))
    check(wait_for(lambda: events_of('requestUI', n_ev2), 2), 'HMI connect request -> requestUI to the phone')

    # ---- end of the session: audio and microphone results ----
    st, _, _ = client.request('TEARDOWN', 'rtsp://127.0.0.1/4242', b'')
    check(st == 200 and wait_log(LOG, 'session ended') and wait_for(lambda: session_file(SESSION) is None, 2),
          'session TEARDOWN: session file removed')
    # the cluster gave the owner back already (reason=idle, above); the TEARDOWN must not leave or re-open a session
    ws = [l for l in (read(os.path.join(WORK, 'fc.out')) or b'').decode().splitlines() if 'event=session src=wireless' in l]
    check(ws and 'state=stop' in ws[-1] and not os.path.exists(os.path.join(SRC, 'owner')),
          'ring session stopped, no owner left after the TEARDOWN (%s)' % (ws[-1][-40:] if ws else 'none'))
    r = tool('wavcmp', os.path.join(REF, 'media_ref.wav'), os.path.join(WAV, 'audio-102-media.wav'), '30', '2048', '2048')
    check(r.returncode == 0, '102 AAC-LC -> WAV sink vs ffmpeg decode: %s' % r.stdout.strip())
    r = tool('wavcmp', os.path.join(REF, 's16_ref16.wav'), os.path.join(WAV, 'audio-101-default.wav'), '15', '960', '1920')
    check(r.returncode == 0, '101 Opus 16 kHz -> WAV sink vs ffmpeg decode: %s' % r.stdout.strip())
    mo = mic.communicate(timeout=20)[0]
    check(mic.returncode == 0 and 'bad 0' in mo, 'microphone uplink opened on the phone side (%s)' % mo.strip())
    dec = subprocess.run(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-y', '-i', os.path.join(WORK, 'mic_out.ogg'),
                          '-ar', '16000', '-c:a', 'pcm_s16le', os.path.join(WORK, 'mic_dec.wav')], capture_output=True)
    r = tool('wavcmp', os.path.join(REF, 'mic_in.wav'), os.path.join(WORK, 'mic_dec.wav'), '10', '320', '2000')
    check(dec.returncode == 0 and r.returncode == 0, 'microphone: ffmpeg decode of the uplink vs the source: %s' % r.stdout.strip())

    # ---- HMI disconnect: TEARDOWN and drop, reconnect refused during the hold ----
    client.sock.close()
    evsock.close()
    timing.close()
    client, shared, timing, evsock, sr = connect_session(pid, seed, paired)
    sf2 = wait_for(lambda: session_file(SESSION), 3) or {}
    check(sf2.get('state') == 'offered' and sf2.get('id') and sf2.get('id') != sid, 'a new session gets a new id (%s)' % sf2.get('id'))
    with open(REQUEST + '.new', 'w') as f:
        f.write('v=1\nhmi=4711\nseq=2\nreq=disconnect\nid=%s\n' % sf2.get('id'))
    os.rename(REQUEST + '.new', REQUEST)
    socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b'WLHMI 1 2 disconnect x\n', ('127.0.0.1', NUDGE))
    check(wait_log(LOG, 'HMI disconnect') and wait_for(lambda: session_file(SESSION) is None, 2), 'HMI disconnect: session dropped, file removed')
    try:
        client.request('OPTIONS', '*', b'')
        check(False, 'the control connection is closed')
    except Exception:
        check(True, 'the control connection is closed')
    t_disc = time.time()
    try:
        c4 = rtspclient.connect('127.0.0.1', PORT, 'lo0')
        c4.sock.settimeout(3)
        airplaypair.pair_verify(c4, pid, seed, paired)
        check(False, 'reconnect within the hold refused')
    except Exception:
        check(wait_log(LOG, 'refused (HMI disconnect'), 'reconnect within the hold refused')
    time.sleep(max(0.0, 3.2 - (time.time() - t_disc)))
    c5 = rtspclient.connect('127.0.0.1', PORT, 'lo0')
    c5.sock.settimeout(10)
    check(airplaypair.pair_verify(c5, pid, seed, paired).is_verified, 'after the hold the phone connects again')
    c5.sock.close()
    st_line = ctl('status')
    check(st_line.startswith('session=') and 'video=off' in st_line, 'status after the session: %s' % st_line)
    put_hint('hotspot=want\n')
    check(wait_for(lambda: session_file(SESSION) == {'v': '1', 'hotspot': 'want'}, 3), 'hint after the session: v=1 + hotspot=want')
    timing.close()
finally:
    if daemon.poll() is None:
        daemon.send_signal(signal.SIGTERM)
    try:
        rc = daemon.wait(timeout=10)
    except subprocess.TimeoutExpired:
        daemon.kill()
        rc = -9
    for p in procs:
        if p.poll() is None:
            p.kill()
            p.wait()
    shutil.rmtree(pkg, ignore_errors=True)
check(rc == 0, 'SIGTERM: clean exit (%s)' % rc)
check(not os.path.exists(PID) and not os.path.exists(SESSION), 'pid file and session file removed')
lg = (read(LOG) or b'').decode('utf-8', 'replace')
secrets = [read(os.path.join(PAIRDIR, 'ltsk')).decode().strip(), seed.hex(), shared.hex(), pid, 'AA:BB:CC:DD:EE:FF', 'Sim Phone',
           '127.0.0.1', ds_key(0x1110).hex()[:16]]
check(not any(s.lower() in lg.lower() for s in secrets), 'log holds no key, seed, identifier, phone name or full address')
check('runtime error' not in lg, 'no sanitizer report in the log')
# the media statistics log: a start line, interval lines with the media numbers, a summary at the session end, bounded files
stl = ((read(STATS + '.1') or b'') + (read(STATS) or b'')).decode('utf-8', 'replace').splitlines()
iv = [l for l in stl if ' video rx ' in l and ' end: ' not in l]
ends = [l for l in stl if ' end: ' in l]
check(any(l.split(' ', 1)[1].startswith('session ') and l.endswith(' start') for l in stl) and len(iv) >= 3 and len(ends) >= 2,
      'stats log: start lines, %d interval lines, %d session summaries' % (len(iv), len(ends)))
check(any(' audio 102 pk ' in l for l in iv) and sum(int(l.split(' hid ')[1].split()[0]) for l in iv) >= 12 and any('dec_ms p50 ' in l for l in iv) and
      any(' cluster active frames ' in l for l in iv), 'stats log: audio, input, decode and cluster numbers')
mx = [int(x.split(' rx ')[1].split()[0]) for x in ends]
check(max(mx) > 0 and all('dec_ms p50' in x and 'loop_max_ms' in x for x in ends), 'stats log summary: frames received %s' % mx)
check(all(os.path.getsize(f) <= 8192 for f in (STATS, STATS + '.1') if os.path.exists(f)), 'stats log files within stats_log_kb')
print('media_sim: %d passed, %d failed' % (passed, fails))
sys.exit(1 if fails else 0)

# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end host test of the settings app's daemon side (hmi/APP-DESIGN.md, phase A): the real wlcpd main loop (wlcpd/app_host,
a fake MFi signer) and the real airplayd (host build) on loopback, files in a temp directory. What the HMI package and the phone
would do is faked by writing their files:

  default off -> fake bt-phone -> peer-seen -> phones entry -> status connected -> bt-trusted without the phone over 2 fake HMI
  starts in ONE unit boot (kept) -> a new unit boot (wlcpd restarted without its RAM boot-id) and one more list -> airplayd
  removes the pairing (peers file, never pi / pk.hex / ltsk), bt-last-phone removed, status waiting; the same with the receiver
  stopped (no live airplayd pid file) -> forget.pending with the phone's address -> applied at airplayd's next start ->
  delete all in the car's Bluetooth menu (bt-deleted why=all) naming no known phone -> ignored; naming a known phone -> "forget
  all": every pairing goes, an empty peers file.

  python3 -I test/app_e2e.py WLCPD_APP_HOST AIRPLAYD [WORKDIR]
"""
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

APP_HOST, AIRPLAYD = sys.argv[1], sys.argv[2]
WORK = sys.argv[3] if len(sys.argv) > 3 else tempfile.mkdtemp(prefix='app-e2e.')
passed = fails = 0


def check(cond, what):
    global passed, fails
    if cond:
        passed += 1
        print('ok   ' + what)
    else:
        fails += 1
        print('FAIL ' + what)


def free_port(kind=socket.SOCK_STREAM):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def put(path, text):
    with open(path + '.new', 'w') as f:
        f.write(text)
    os.rename(path + '.new', path)


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def kv(path):
    t = read(path) or ''
    return dict(l.split('=', 1) for l in t.split('\n') if '=' in l)


def wait(cond, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


PERSIST, RAM = os.path.join(WORK, 'persist'), os.path.join(WORK, 'ram')
PAIR = os.path.join(PERSIST, 'pairing')
for d in (PERSIST, RAM, os.path.join(RAM, 'hmi'), PAIR, os.path.join(WORK, 'fs'), os.path.join(WORK, 'pps')):
    os.makedirs(d, exist_ok=True)
STATUS, TRUSTED, BTPHONE = os.path.join(RAM, 'status'), os.path.join(RAM, 'bt-trusted'), os.path.join(RAM, 'bt-phone')
SEEN, SESSION, RSTATE = os.path.join(RAM, 'peer-seen'), os.path.join(RAM, 'hmi', 'session'), os.path.join(RAM, 'receiver-state')
PHONES, PENDING, LASTPHONE = os.path.join(PERSIST, 'phones'), os.path.join(PERSIST, 'forget.pending'), os.path.join(PERSIST, 'bt-last-phone')
PEERS = os.path.join(PAIR, 'peers')
A1, A2, A3 = 'AA:AA:AA:AA:AA:01', 'AA:AA:AA:AA:AA:02', 'AA:AA:AA:AA:AA:03'
PEER = [('%08d-2222-4333-8444-555555555555' % i).encode().hex() for i in (1, 2, 3)]
PK = ['%064x' % (0x1111 * (i + 1)) for i in range(3)]
put(PEERS, ''.join('%s %s\n' % (PEER[i], PK[i]) for i in range(3)))
os.chmod(PEERS, 0o600)

PORT, CTL, BRIDGE = free_port(), free_port(socket.SOCK_DGRAM), free_port()
AP_LOG, WD_LOG = os.path.join(WORK, 'airplayd.log'), os.path.join(WORK, 'wlcpd.log')
ap_conf = os.path.join(WORK, 'airplayd.conf')
put(ap_conf, '\n'.join([
    'log_path = ' + AP_LOG, 'pid_path = ' + os.path.join(RAM, 'airplayd.pid'), 'log_level = 3', 'log_floor_kb = 0',
    'listen_addr = 127.0.0.1', 'listen_port = %d' % PORT, 'ctl_port = %d' % CTL, 'hmi_nudge_port = 0', 'hmi_audio_port = 0',
    'pi_file = %s/pi' % PAIR, 'pk_file = %s/pk.hex' % PAIR, 'ltsk_file = %s/ltsk' % PAIR, 'peers_file = ' + PEERS,
    'bt_phone_path = ' + BTPHONE, 'wired_ipod_dev = ', 'wired_fs_dir = ' + os.path.join(WORK, 'fs'),
    'wired_pps_dir = ' + os.path.join(WORK, 'pps'), 'wired_probe = no', 'receiver_state_path = ' + RSTATE,
    'heartbeat_path = ' + os.path.join(WORK, 'airplayd.hb'), 'phone_gone_path = ', 'bt_release_path = ', 'bt_reopen_path = ',
    # airplayd's own HMI session file stays out of the way: the test fakes the one wlcpd reads
    'hmi_session_path = ' + os.path.join(WORK, 'air-session'), 'hmi_request_path = ' + os.path.join(WORK, 'air-request'),
    'hmi_hint_path = ', 'peer_seen_path = ' + SEEN, 'policy_path = ' + os.path.join(RAM, 'policy'), 'phones_path = ' + PHONES,
    'forget_pending_path = ' + PENDING, 'err_path = ' + os.path.join(RAM, 'airplayd.err'),
    'auth_signer = fake', 'test_hooks = yes', 'name = E2E Car', 'device_id = 02:00:00:00:00:01',
    'allow_ephemeral_ports = yes', 'event_port = 0', 'timing_port = 0', 'keepalive_port = 0', 'screen_port = 0',
    'alt_screen_port = 0', 'audio_port_base = 0', 'data_port = 0', '']))
wd_conf = os.path.join(WORK, 'wlcpd.conf')
put(wd_conf, '\n'.join([
    'name = E2E Unit', 'model = E2E-1', 'manufacturer = Test', 'serial = E2E0001', 'firmware = 1.0', 'hardware = 1.0',
    'bt_addr = 00:11:22:33:44:55', 'wifi_ssid = E2ENet', 'wifi_passphrase = e2e-passphrase', 'wifi_channel = 6',
    'log_path = ' + WD_LOG, 'pid_path = ' + os.path.join(WORK, 'wlcpd.pid'), 'log_level = debug', 'bridge_port = %d' % BRIDGE,
    'receiver_gate = ' + os.path.join(RAM, 'receiver-ready'), 'bt_phone_path = ' + BTPHONE,
    'heartbeat_path = ' + os.path.join(WORK, 'wlcpd.hb'), 'session_state_path = ', 'bt_release_path = ', 'phone_gone_path = ',
    'wired_ipod_dev = ' + os.path.join(WORK, 'none/ipod0'), 'wired_fs_dir = ' + os.path.join(WORK, 'fs'),
    'wired_pps_dir = ' + os.path.join(WORK, 'pps'),
    'app_persist_dir = ' + PERSIST, 'app_ram_dir = ' + RAM, 'app_ctl_port = %d' % CTL, '']))


def start_airplayd():
    p = subprocess.Popen([AIRPLAYD, '-c', ap_conf], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    wait(lambda: kv(RSTATE).get('state') == 'listening' and kv(RSTATE).get('pid') == str(p.pid))
    return p


def stop(p):
    if p and p.poll() is None:
        p.send_signal(signal.SIGTERM)
        try:
            return p.wait(timeout=10)
        except subprocess.TimeoutExpired:
            p.kill()
            return -9
    return p.returncode if p else None


def bt_phone(bt):
    put(BTPHONE, 'v=1 bt=%s id=- ts_ms=%d\n' % (bt, mono_ms()))


def trusted(hmi, seq, *bts):
    t = 'v=1\nhmi=%s\nseq=%d\ncomplete=1\ndefault=%s\nn=%d\n' % (hmi, seq, bts[0] if bts else '-', len(bts))
    put(TRUSTED, t + ''.join('t%d=%s\n' % (i, b) for i, b in enumerate(bts)))
    time.sleep(1.3)  # wlcpd reads the files once a second


def start_wlcpd():
    p = subprocess.Popen([APP_HOST, '-c', wd_conf], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    wait(lambda: kv(STATUS).get('writer') == 'wlcpd' and os.path.exists(os.path.join(RAM, 'boot-id')))
    return p


def new_boot(p):
    """a new unit boot as wlcpd sees it: its RAM boot-id is gone when it starts again"""
    rc = stop(p)
    os.unlink(os.path.join(RAM, 'boot-id'))
    return rc, start_wlcpd()


def status():
    return kv(STATUS)


def peers():
    return [l.split(' ')[0] for l in (read(PEERS) or '').split('\n') if l]


ap = wd = None
try:
    ap = start_airplayd()
    check(kv(RSTATE).get('state') == 'listening', 'airplayd listens (receiver-state)')
    ident0 = [read(os.path.join(PAIR, n)) for n in ('pi', 'pk.hex', 'ltsk')]
    wd = start_wlcpd()
    check(status().get('writer') == 'wlcpd', 'wlcpd writes the status file')
    st = status()
    check(st.get('v') == '1' and st.get('state') == 'waiting' and st.get('applied') == '0' and st.get('err') == '-' and
          st.get('hb', '').isdigit(), 'status: v=1, waiting, applied=0, no error (%s)' % st)
    hb0 = int(st.get('hb', '0'))
    check(wait(lambda: int(status().get('hb', '0')) >= hb0 + 2, 4), 'status: heartbeat +1 every second')
    # default off: a phone on Bluetooth before any trusted list -> no phones file, no policy file
    bt_phone(A1)
    check(wait(lambda: status().get('state') == 'connecting', 4), 'fake bt-phone: state connecting')
    time.sleep(1.2)
    check(not os.path.exists(PHONES) and not os.path.exists(os.path.join(RAM, 'policy')),
          'default off: no settings, no bt-trusted -> no phones file, no policy file')
    # the HMI publishes the car's Bluetooth list: the phone map is kept from now on
    put(LASTPHONE, '01AAAAAAAAAA\n')  # the bridge library's last phone: phone 1, in the stack's byte order
    trusted('1000', 1, A1, A2)
    bt_phone(A1)
    check(wait(lambda: 'p0.bt=%s\n' % A1 in (read(PHONES) or '')), 'phones: entry for the Bluetooth phone')
    put(SEEN, 'v=1\npeer=%s\nbt=%s\nname=Phone%%20A\nts_ms=%d\n' % (PEER[1], A1, mono_ms()))
    check(wait(lambda: 'p0.peer=%s\n' % PEER[1] in (read(PHONES) or '')), 'peer-seen -> phones: the phone uses pairing 2')
    put(SESSION, 'v=1\nid=ap1\nstate=up\nname=Phone A\nbt=\nroute=b\n')
    check(wait(lambda: status().get('state') == 'connected' and status().get('name') == 'Phone%20A', 4), 'status: connected, name')
    os.unlink(SESSION)
    os.unlink(BTPHONE)
    check(wait(lambda: status().get('state') == 'waiting', 4), 'session over, no Bluetooth link: waiting')
    # phone 1 removed from the car's Bluetooth: HMI start 2000 (two lists), HMI start 3000 (one list)
    trusted('2000', 1, A2)
    trusted('2000', 2, A2, A3)
    check(PEER[1] in peers(), 'two confirmed lists in one HMI start: pairing kept')
    trusted('3000', 1, A2)
    time.sleep(1.2)
    check(PEER[1] in peers() and 'p0.miss=3\n' in (read(PHONES) or ''),
          'third list, second HMI start, the same unit boot: pairing kept (the HMI alone cannot make it due)')
    rc0, wd = new_boot(wd)
    check(rc0 == 0, 'wlcpd restarted as in a new unit boot')
    trusted('3000', 2, A2, A3)
    check(wait(lambda: PEER[1] not in peers()), 'a list in the second unit boot: airplayd removed the pairing (forget)')
    check(peers() == [PEER[0], PEER[2]], 'peers file: the other two pairings stay, in order')
    check([read(os.path.join(PAIR, n)) for n in ('pi', 'pk.hex', 'ltsk')] == ident0, 'pi, pk.hex, ltsk unchanged')
    check(wait(lambda: not os.path.exists(LASTPHONE)), 'bt-last-phone (this phone) removed')
    check(wait(lambda: 'n=0\n' in (read(PHONES) or '')), 'phones: the entry dropped')
    check(status().get('state') == 'waiting' and status().get('err') == '-', 'status: waiting, no error')
    check('forget: a pairing removed' in (read(AP_LOG) or '') and 'removed by airplayd' in (read(WD_LOG) or ''),
          'one log line each in airplayd.log and wlcpd.log')
    check(not os.path.exists(PENDING), 'no forget.pending while the receiver runs')
    # receiver off: phone 2 (pairing 3) removed while airplayd does not run -> forget.pending, applied at its next start
    bt_phone(A2)
    time.sleep(1.2)
    put(SEEN, 'v=1\npeer=%s\nbt=%s\nname=Phone%%20B\nts_ms=%d\n' % (PEER[2], A2, mono_ms()))
    check(wait(lambda: 'peer=%s\n' % PEER[2] in (read(PHONES) or '')), 'phone 2 uses pairing 3')
    os.unlink(BTPHONE)
    check(stop(ap) == 0 and not os.path.exists(RSTATE), 'airplayd stopped (receiver state gone)')
    ap = None
    check(not os.path.exists(os.path.join(RAM, 'airplayd.pid')), 'airplayd\'s pid file gone')
    trusted('4000', 1, A3)
    trusted('4000', 2, A3, 'AA:AA:AA:AA:AA:07')
    rc0, wd = new_boot(wd)
    trusted('5000', 1, A3)
    check(wait(lambda: read(PENDING) == 'v=1\npeer=%s\nbt=%s\n' % (PEER[2], A2)),
          'receiver off: the pairing put in forget.pending, with its phone (%r)' % read(PENDING))
    check(PEER[2] in peers(), '  ... the peers file is airplayd\'s: untouched by wlcpd')
    ap = start_airplayd()
    check(peers() == [PEER[0]] and not os.path.exists(PENDING) and not os.path.exists(PENDING + '.work'),
          'airplayd start: forget.pending claimed, applied and deleted (no .work left)')
    check([read(os.path.join(PAIR, n)) for n in ('pi', 'pk.hex', 'ltsk')] == ident0, 'pi, pk.hex, ltsk still unchanged')
    check(status().get('state') == 'waiting', 'status: waiting')
    # delete all in the car's Bluetooth menu (wl's bt-deleted): every CarPlay pairing goes, also one no phone entry names
    check(peers() == [PEER[0]] and PEER[0] not in (read(PHONES) or ''), 'one pairing left that no phone entry names')
    # a delete all naming no phone wlcpd knows: ignored (review N3)
    put(os.path.join(RAM, 'bt-deleted'), 'v=1\nhmi=5000\nseq=1\nwhy=all\nn=1\nt0=%s\n' % A3)
    check(wait(lambda: 'names no phone known here: ignored' in (read(WD_LOG) or '')) and peers() == [PEER[0]],
          'delete all naming only unknown phones: ignored, the pairing stays')
    # phone 3 becomes known (a Bluetooth link), then the car's delete all names it
    bt_phone(A3)
    check(wait(lambda: 'bt=%s\n' % A3 in (read(PHONES) or '')), 'phones: an entry for phone 3 (no pairing)')
    os.unlink(BTPHONE)
    time.sleep(1.2)
    put(os.path.join(RAM, 'bt-deleted'), 'v=1\nhmi=5000\nseq=2\nwhy=all\nn=1\nt0=%s\n' % A3)
    check(wait(lambda: peers() == [] and os.path.exists(PEERS) and os.path.getsize(PEERS) == 0),
          'delete all: airplayd removed every pairing ("forget all"), the peers file is left empty')
    check([read(os.path.join(PAIR, n)) for n in ('pi', 'pk.hex', 'ltsk')] == ident0, 'pi, pk.hex, ltsk unchanged by forget all')
    check(wait(lambda: 'forget all: 1 pairing(s) removed' in (read(AP_LOG) or '') and
               'every CarPlay pairing removed by airplayd' in (read(WD_LOG) or '')), 'forget all: one line each in both logs')
    check(wait(lambda: os.path.exists(os.path.join(RAM, 'bt-deleted.done')) and 'fall=' not in (read(PHONES) or '')),
          'bt-deleted handled once (bt-deleted.done), no forget all left in the phones file')
finally:
    rc_wd = stop(wd)
    rc_ap = stop(ap)
check(rc_wd == 0 and not os.path.exists(STATUS), 'wlcpd: clean exit, status file removed')
check(rc_ap in (0, None), 'airplayd: clean exit')
if not fails and len(sys.argv) <= 3:
    shutil.rmtree(WORK, ignore_errors=True)
print('app_e2e: %d passed, %d failed' % (passed, fails))
sys.exit(1 if fails else 0)

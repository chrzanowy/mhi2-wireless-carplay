# SPDX-License-Identifier: GPL-3.0-or-later
# OPTIONAL interop test: the phone-side (controller / sender) protocol modules of a public open-source project (harbour-sailplay,
# GPL-3.0-or-later, pure Python standard library) play the iPhone against the C receiver in build/pair_cli, with no hardware:
# pair-setup (PIN 3939), pair-verify, control-channel frames up to 0x4000 bytes, event-channel key direction, data-stream key and an
# audio packet sealed the way its sender seals them. The project is NOT part of this repository and is never fetched here: point
# PAIR_SAILPLAY_DIR at a checkout you made yourself. Only six pure modules are copied into a fresh temporary directory (as a package
# with an empty __init__, so nothing else of the project is imported) and imported from there.
# usage: python3 -I interop_sailplay.py <build/pair_cli> <sailplay checkout>      exit 0 pass, 1 fail, 77 skipped
import os, shutil, struct, subprocess, sys, tempfile

if len(sys.argv) != 3 or not os.path.isfile(os.path.join(sys.argv[2], 'carplay_proto', 'pairsetup.py')):
    print('interop_sailplay: no checkout given or found: SKIPPED'); sys.exit(77)
MODS = ('crypto', 'pubkey', 'srp6a', 'tlv8', 'pairsetup', 'pairverify', 'controlcipher')
tmp = tempfile.mkdtemp(prefix='sailplay-pure-')
try:
    os.mkdir(os.path.join(tmp, 'carplay_proto')); open(os.path.join(tmp, 'carplay_proto', '__init__.py'), 'w').close()
    for m in MODS:
        shutil.copy(os.path.join(sys.argv[2], 'carplay_proto', m + '.py'), os.path.join(tmp, 'carplay_proto', m + '.py'))
    sys.path.insert(0, tmp)
    from carplay_proto import crypto, pairsetup, pairverify, controlcipher
except Exception as e:
    print('interop_sailplay: modules not importable (%s): SKIPPED' % e); shutil.rmtree(tmp, ignore_errors=True); sys.exit(77)

p = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
def call(cmd, data=b''):
    p.stdin.write('%s %s\n' % (cmd, data if isinstance(data, str) else data.hex())); p.stdin.flush()
    return p.stdout.readline().split()
def rl(): return p.stdout.readline().split()
fails = 0
def check(c, what):
    global fails
    if not c: fails += 1
    print('ok  ' if c else 'FAIL', what)
def reply(cmd, body):
    r = call(cmd, body); assert r[0] == 'R', r
    return dict(failed=int(r[2]), done=int(r[3]), body=bytes.fromhex(r[4] if len(r) > 4 else ''))

try:
    seed = bytes(range(0x40, 0x60)); pid = '11111111-2222-4333-8444-555555555555'
    su = pairsetup.PairSetup(pairsetup.ROLE_CONTROLLER, pid, seed)
    m2 = reply('setup', su.begin()); check(m2['failed'] == 0, 'M1 accepted, M2 produced')
    m3 = su.handle(m2['body']); m4 = reply('setup', m3); check(m4['failed'] == 0, 'sailplay M3 (SRP, padded A and B) accepted by the C server')
    su.handle(m4['body']); check(su.session_key is not None, 'sailplay checked the server proof M2')
    m6 = reply('setup', su.m5()); rl()
    su.handle(m6['body']); check(su.paired and m6['done'] == 1, 'pair-setup M1..M6 completed, sailplay stored the accessory key')
    pv = pairverify.PairVerify(pairverify.ROLE_CONTROLLER, pid, seed, su.peer_long_term_public_key)
    v2 = reply('verify', pv.begin()); v3 = pv.handle(v2['body']); v4 = reply('verify', v3)
    check(v4['done'] == 1 and not v4['failed'] and pv.verified, 'pair-verify M1..M4 completed')
    k = rl(); ck = pv.control_keys
    check(k[0] == 'KEYS' and bytes.fromhex(k[1]) == ck.write_key and bytes.fromhex(k[2]) == ck.read_key, 'control keys: C read = sailplay write, C write = sailplay read')
    cc = controlcipher.ControlCipher(ck.read_key, ck.write_key)
    big = bytes((i * 3) & 0xff for i in range(20000))
    r = call('open', cc.encrypt(big[:0x4000])); check(r[0] == 'P' and r[1] == '0' and bytes.fromhex(r[2]) == big[:0x4000], 'a 0x4000-byte frame from sailplay opens in C')
    f = call('seal', b'x' * 3000); check(f[0] == 'F' and cc.decrypt(bytes.fromhex(f[1])).data == b'x' * 3000, 'a frame from C opens in sailplay')
    shared = pv.shared
    r = call('events', b'')
    sp_read = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Write-Encryption-Key', 32)    # the phone side of the event channel (carplay_proto/
    sp_write = crypto.hkdf_sha512(shared, b'Events-Salt', b'Events-Read-Encryption-Key', 32)    # videodemo.py) reads with "Write", writes with "Read"
    check(r[0] == 'EV' and bytes.fromhex(r[1]) == sp_write and bytes.fromhex(r[2]) == sp_read, 'event keys: C read = sailplay write ("Events-Read"), C write = sailplay read ("Events-Write")')
    sid = 18446744073709551000
    r = call('ds', str(sid)); out_key = crypto.hkdf_sha512(shared, ('DataStream-Salt' + str(sid)).encode(), b'DataStream-Output-Encryption-Key', 32)
    in_key = crypto.hkdf_sha512(shared, ('DataStream-Salt' + str(sid)).encode(), b'DataStream-Input-Encryption-Key', 32)
    check(r[0] == 'DS' and bytes.fromhex(r[1]) == out_key and bytes.fromhex(r[2]) == in_key, 'data-stream keys (unsigned 64-bit id in the salt)')
    hdr = struct.pack('>BBHII', 128, 96, 7, 1024, 0); ctr = (5).to_bytes(8, 'little'); payload = bytes(range(100))
    pkt = hdr + crypto.chacha_seal(out_key, bytes(4) + ctr, payload, hdr[4:12]) + ctr     # layout of the sender's AudioEncoder.encoded_packet
    r = call('audio', pkt); check(r[0] == 'A' and r[1] == '0' and bytes.fromhex(r[2]) == hdr + payload, 'an audio packet sealed like sailplay seals it opens in C')
    r = call('micseal', hdr + payload); mp = bytes.fromhex(r[1]); mc = mp[-8:]
    check(r[0] == 'M' and crypto.chacha_open(in_key, bytes(4) + mc, mp[12:-8], mp[4:12]) == payload, 'a microphone packet from C opens with the Input key in sailplay')
finally:
    p.stdin.close(); p.wait(); shutil.rmtree(tmp, ignore_errors=True)
print('interop_sailplay: %d failed' % fails); sys.exit(1 if fails else 0)

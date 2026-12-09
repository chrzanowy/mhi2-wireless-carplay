# SPDX-License-Identifier: GPL-3.0-or-later
# Optional interop test: a public HomeKit-style client (pyatv's SRPAuthHandler, installed by the caller into a throwaway virtualenv)
# drives the C server through pair-setup (normal and transient) and pair-verify, then exchanges encrypted frames.
# usage: <venv>/bin/python3 -I interop_pyatv.py <path to build/pair_cli>     exit 0 pass, 1 fail, 77 pyatv not importable (skipped)
import subprocess, sys, os, binascii
try:
    from pyatv.auth.hap_srp import SRPAuthHandler, hkdf_expand
    from pyatv.auth.hap_tlv8 import read_tlv, write_tlv, TlvValue
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
except Exception as e:
    print('interop: pyatv not available (%s): SKIPPED' % e); sys.exit(77)

p = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
def call(cmd, data=b''):
    p.stdin.write('%s %s\n' % (cmd, data.hex())); p.stdin.flush()
    first = p.stdout.readline().split()
    extra = None
    if first[0] == 'R':
        res = dict(r=int(first[1]), failed=int(first[2]), done=int(first[3]), body=bytes.fromhex(first[4] if len(first) > 4 else ''))
        return res
    return first
def line():
    return p.stdout.readline().split()
fails = 0
def check(c, what):
    global fails
    if not c: fails += 1; print('FAIL', what)
    else: print('ok  ', what)

def setup(transient, pin='3939'):
    h = SRPAuthHandler(); h.initialize(); h.step1(pin)
    t = {TlvValue.SeqNo: b'\x01', TlvValue.Method: b'\x00'}
    if transient: t[TlvValue.Flags] = b'\x10'
    m2 = call('setup', write_tlv(t)); check(m2['r'] == 0 and m2['failed'] == 0, 'M2 produced')
    tl = read_tlv(m2['body'])
    pub, proof = h.step2(tl[TlvValue.PublicKey], tl[TlvValue.Salt])
    m4 = call('setup', write_tlv({TlvValue.SeqNo: b'\x03', TlvValue.PublicKey: pub, TlvValue.Proof: proof}))
    if m4['failed']: return h, None, m4
    tl4 = read_tlv(m4['body'])
    exp = h._session.key_proof_hash
    exp = exp.decode() if isinstance(exp, bytes) else exp
    check(binascii.hexlify(tl4[TlvValue.Proof]).decode() == exp, 'server proof M2 equals the public client expectation')
    if transient:
        done = m4['done']; line()  # SHARED line
        return h, None, m4
    m6 = call('setup', write_tlv({TlvValue.SeqNo: b'\x05', TlvValue.EncryptedData: h.step3()}))
    line()  # SHARED
    tl6 = read_tlv(m6['body'])
    return h, h.step4(tl6[TlvValue.EncryptedData]), m6

def frame(key, ctr, data):
    ln = len(data).to_bytes(2, 'little')
    return ln + ChaCha20Poly1305(key).encrypt(b'\0\0\0\0' + ctr.to_bytes(8, 'little'), data, ln)
def unframe(key, ctr, f):
    n = int.from_bytes(f[:2], 'little')
    return ChaCha20Poly1305(key).decrypt(b'\0\0\0\0' + ctr.to_bytes(8, 'little'), f[2:2 + n + 16], f[:2])

# wrong PIN first: must be refused
h, c, m = setup(False, pin='1111'); check(m['failed'] == 1 and read_tlv(m['body']).get(TlvValue.Error) == b'\x02', 'wrong PIN rejected with Error=Authentication')
# normal pair-setup (M1..M6)
h, creds, m6 = setup(False)
check(creds is not None and m6['done'] == 1, 'pair-setup M1..M6 completed with the public client')
# pair-verify
h2 = SRPAuthHandler(); h2.pairing_id = h.pairing_id
auth_pub, vpub = h2.initialize()
m2 = call('verify', write_tlv({TlvValue.SeqNo: b'\x01', TlvValue.PublicKey: vpub})); check(m2['r'] == 0 and not m2['failed'], 'verify M2 produced')
tl = read_tlv(m2['body'])
class Cr: pass
cr = Cr(); cr.atv_id = creds.identifier if hasattr(creds, 'identifier') else creds.atv_id
cr.ltpk = creds.ltpk; cr.ltsk = creds.ltsk; cr.client_id = creds.client_id if hasattr(creds, 'client_id') else h.pairing_id
enc3 = h2.verify1(cr, tl[TlvValue.PublicKey], tl[TlvValue.EncryptedData])
m4 = call('verify', write_tlv({TlvValue.SeqNo: b'\x03', TlvValue.EncryptedData: enc3}))
check(m4['done'] == 1 and not m4['failed'], 'pair-verify M1..M4 completed with the public client')
k = line()  # KEYS <server read> <server write>
out_key, in_key = h2.verify2('Control-Salt', 'Control-Write-Encryption-Key', 'Control-Read-Encryption-Key')
check(k[0] == 'KEYS' and bytes.fromhex(k[1]) == out_key and bytes.fromhex(k[2]) == in_key, 'control keys equal on both sides (server read = client write)')
f = frame(out_key, 0, b'POST /pair-verify done, hello over the encrypted control channel')
call_r = call('open', f); check(call_r[0] == 'P' and call_r[1] == '0' and bytes.fromhex(call_r[2]) == b'POST /pair-verify done, hello over the encrypted control channel', 'C server decrypts a frame sealed by the public side')
call_s = call('seal', b'RTSP/1.0 200 OK\r\n'); check(call_s[0] == 'F' and unframe(in_key, 0, bytes.fromhex(call_s[1])) == b'RTSP/1.0 200 OK\r\n', 'public side decrypts a frame sealed by the C server')
# transient flavour
p.stdin.close(); p.wait()
p = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
h, _, m4 = setup(True)
check(m4['done'] == 1 and not m4['failed'], 'transient pair-setup (Flags 0x10) done after M4')
p.stdin.close(); p.wait()
print('interop: %d failed' % fails); sys.exit(1 if fails else 0)

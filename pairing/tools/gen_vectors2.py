# SPDX-License-Identifier: GPL-3.0-or-later
# Second set of known answers, again with no code shared with the C implementation (Python integers, hashlib, hmac and small
# pure-Python AES-128, X25519 and ChaCha20-Poly1305 that check themselves against the RFC / FIPS / NIST vectors before use).
# Covers: SRP proofs with a leading zero byte in A and B (padded form, as LIVI and xcertplay), control/events/data-stream key
# labels, /auth-setup responses (SHA-1 and SHA-256 digest variants) and audio packets.
# usage: python3 -I gen_vectors2.py ../src/srp_group.h > ../test/vectors2.h
import hashlib, hmac, re, struct, sys

# ---------------- primitives, each checked against a published vector ----------------
def aes_encrypt_block(key, block):
    sbox = []
    for i in range(256):
        inv = 0
        if i:
            for j in range(1, 256):
                p, a, b = 0, i, j
                while b:
                    if b & 1: p ^= a
                    a = ((a << 1) ^ (0x11b if a & 0x80 else 0)) & 0xff; b >>= 1
                if p == 1: inv = j; break
        x = s = inv
        for _ in range(4):
            x = ((x << 1) | (x >> 7)) & 0xff; s ^= x
        sbox.append(s ^ 0x63)
    xt = lambda a: ((a << 1) ^ (0x1b if a & 0x80 else 0)) & 0xff
    w = [list(key[4 * i:4 * i + 4]) for i in range(4)]
    rc = 1
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = [sbox[t[1]] ^ rc, sbox[t[2]], sbox[t[3]], sbox[t[0]]]; rc = xt(rc)
        w.append([w[i - 4][j] ^ t[j] for j in range(4)])
    rk = [sum((w[4 * r + c] for c in range(4)), []) for r in range(11)]
    s = [block[i] ^ rk[0][i] for i in range(16)]
    for r in range(1, 11):
        s = [sbox[b] for b in s]
        s = [s[4 * ((c + row) % 4) + row] for c in range(4) for row in range(4)]
        if r < 10:
            n = []
            for c in range(4):
                a = s[4 * c:4 * c + 4]
                n += [xt(a[0]) ^ xt(a[1]) ^ a[1] ^ a[2] ^ a[3], a[0] ^ xt(a[1]) ^ xt(a[2]) ^ a[2] ^ a[3],
                      a[0] ^ a[1] ^ xt(a[2]) ^ xt(a[3]) ^ a[3], xt(a[0]) ^ a[0] ^ a[1] ^ a[2] ^ xt(a[3])]
            s = n
        s = [s[i] ^ rk[r][i] for i in range(16)]
    return bytes(s)

def aes_ctr(key, iv, data):
    out = bytearray(); ctr = int.from_bytes(iv, 'big')
    for off in range(0, len(data), 16):
        ks = aes_encrypt_block(key, ctr.to_bytes(16, 'big')); ctr = (ctr + 1) % (1 << 128)
        out += bytes(a ^ b for a, b in zip(data[off:off + 16], ks))
    return bytes(out)

assert aes_encrypt_block(bytes.fromhex('000102030405060708090a0b0c0d0e0f'), bytes.fromhex('00112233445566778899aabbccddeeff')).hex() == '69c4e0d86a7b0430d8cdb78070b4c55a'   # FIPS 197 C.1
assert aes_ctr(bytes.fromhex('2b7e151628aed2a6abf7158809cf4f3c'), bytes.fromhex('f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff'),
               bytes.fromhex('6bc1bee22e409f96e93d7e117393172a')).hex() == '874d6191b620e3261bef6864990db6ce'                    # SP 800-38A F.5.1

P25519 = 2 ** 255 - 19
def x25519(k, u):
    k = bytearray(k); k[0] &= 248; k[31] &= 127; k[31] |= 64
    k = int.from_bytes(k, 'little'); x1 = int.from_bytes(u, 'little') & ((1 << 255) - 1)
    x2, z2, x3, z3, sw = 1, 0, x1, 1, 0
    for t in reversed(range(255)):
        kt = (k >> t) & 1; sw ^= kt
        if sw: x2, x3, z2, z3 = x3, x2, z3, z2
        sw = kt
        A = (x2 + z2) % P25519; AA = A * A % P25519; B = (x2 - z2) % P25519; BB = B * B % P25519; E = (AA - BB) % P25519
        C = (x3 + z3) % P25519; D = (x3 - z3) % P25519; DA = D * A % P25519; CB = C * B % P25519
        x3 = pow(DA + CB, 2, P25519); z3 = x1 * pow(DA - CB, 2, P25519) % P25519
        x2 = AA * BB % P25519; z2 = E * (AA + 121665 * E) % P25519
    if sw: x2, x3, z2, z3 = x3, x2, z3, z2
    return (x2 * pow(z2, P25519 - 2, P25519) % P25519).to_bytes(32, 'little')

assert x25519(bytes.fromhex('a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4'),
              bytes.fromhex('e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c')).hex() == 'c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552'   # RFC 7748 5.2
BASE = (9).to_bytes(32, 'little')

def _rotl(v, n): return ((v << n) & 0xffffffff) | (v >> (32 - n))
def chacha_block(key, ctr, nonce):
    st = list(struct.unpack('<4I', b'expand 32-byte k')) + list(struct.unpack('<8I', key)) + [ctr] + list(struct.unpack('<3I', nonce))
    w = list(st)
    def qr(a, b, c, d):
        w[a] = (w[a] + w[b]) & 0xffffffff; w[d] = _rotl(w[d] ^ w[a], 16); w[c] = (w[c] + w[d]) & 0xffffffff; w[b] = _rotl(w[b] ^ w[c], 12)
        w[a] = (w[a] + w[b]) & 0xffffffff; w[d] = _rotl(w[d] ^ w[a], 8); w[c] = (w[c] + w[d]) & 0xffffffff; w[b] = _rotl(w[b] ^ w[c], 7)
    for _ in range(10):
        qr(0, 4, 8, 12); qr(1, 5, 9, 13); qr(2, 6, 10, 14); qr(3, 7, 11, 15); qr(0, 5, 10, 15); qr(1, 6, 11, 12); qr(2, 7, 8, 13); qr(3, 4, 9, 14)
    return struct.pack('<16I', *[(w[i] + st[i]) & 0xffffffff for i in range(16)])
def chacha_xor(key, ctr, nonce, data):
    out = bytearray()
    for i in range(0, len(data), 64):
        ks = chacha_block(key, ctr + i // 64, nonce); out += bytes(a ^ b for a, b in zip(data[i:i + 64], ks))
    return bytes(out)
def poly1305(key, msg):
    r = int.from_bytes(key[:16], 'little') & 0x0ffffffc0ffffffc0ffffffc0fffffff; s = int.from_bytes(key[16:], 'little'); acc = 0
    for i in range(0, len(msg), 16):
        blk = msg[i:i + 16] + b'\x01'; acc = (acc + int.from_bytes(blk, 'little')) * r % (2 ** 130 - 5)
    return ((acc + s) % (1 << 128)).to_bytes(16, 'little')
def aead_seal(key, nonce, aad, pt):
    otk = chacha_block(key, 0, nonce)[:32]; ct = chacha_xor(key, 1, nonce, pt)
    pad = lambda b: b + bytes((-len(b)) % 16)
    tag = poly1305(otk, pad(aad) + pad(ct) + struct.pack('<QQ', len(aad), len(ct)))
    return ct, tag
_ct, _tag = aead_seal(bytes(range(0x80, 0xa0)), bytes.fromhex('070000004041424344454647'), bytes.fromhex('50515253c0c1c2c3c4c5c6c7'),
                      b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.")
assert _tag.hex() == '1ae10b594f09e26a7e902ecbd0600691'                                                                              # RFC 8439 2.8.2

# ---------------- SRP with leading zero bytes ----------------
t = open(sys.argv[1]).read()
Nb = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', t)); N = int.from_bytes(Nb, 'big'); g = 5
H = lambda *a: hashlib.sha512(b''.join(a)).digest()
mb = lambda i: i.to_bytes((i.bit_length() + 7) // 8, 'big')
pad = lambda i: i.to_bytes(384, 'big')
fromb = lambda b: int.from_bytes(b, 'big')
user, pw = b'Pair-Setup', b'3939'
salt = bytes(range(0x30, 0x40))
k = fromb(H(Nb, pad(g))); x = fromb(H(salt, H(user, b':', pw))); v = pow(g, x, N)
def find(tag, want_B):
    for i in range(1, 100000):
        sec = hashlib.sha256(tag + i.to_bytes(4, 'big')).digest()
        pub = ((k * v + pow(g, fromb(sec), N)) % N) if want_B else pow(g, fromb(sec), N)
        if pub < (1 << (8 * 383)):
            return sec, pub
bsec, B = find(b'srp-b-', True); asec, A = find(b'srp-a-', False)
assert len(mb(A)) < 384 and len(mb(B)) < 384
u = fromb(H(pad(A), pad(B))); S = pow(A * pow(v, u, N) % N, fromb(bsec), N); K = H(mb(S))
hxor = bytes(p ^ q for p, q in zip(H(Nb), H(mb(g))))
M1 = H(hxor, H(user), salt, pad(A), pad(B), K); M2 = H(pad(A), M1, K)
M1_min = H(hxor, H(user), salt, mb(A), mb(B), K)
assert M1 != M1_min

def arr(name, d): return 'static const unsigned char %s[%d] = {%s};\n' % (name, len(d), ','.join('0x%02x' % c for c in d))
def hkdf(ikm, salt_, info, n=32):
    prk = hmac.new(salt_, ikm, hashlib.sha512).digest(); out = b''; tt = b''; c = 1
    while len(out) < n:
        tt = hmac.new(prk, tt + info + bytes([c]), hashlib.sha512).digest(); out += tt; c += 1
    return out[:n]

out = ['/* SPDX-License-Identifier: GPL-3.0-or-later */\n', '/* generated by tools/gen_vectors2.py, do not edit */\n']
for n_, d in (('W_SALT', salt), ('W_B_SECRET', bsec), ('W_A_SECRET', asec), ('W_B_PUB', pad(B)), ('W_A_PUB', pad(A)), ('W_K', K), ('W_M1', M1), ('W_M2', M2), ('W_M1_MINIMAL', M1_min)):
    out.append(arr(n_, d))

# ---------------- channel keys ----------------
shared32 = bytes((i * 5 + 1) & 0xff for i in range(32))
out.append(arr('W_SHARED', shared32))
for nm, salt_, lab in (('W_CONTROL_READ', b'Control-Salt', b'Control-Write-Encryption-Key'), ('W_CONTROL_WRITE', b'Control-Salt', b'Control-Read-Encryption-Key'),
                       ('W_EVENTS_READ', b'Events-Salt', b'Events-Read-Encryption-Key'), ('W_EVENTS_WRITE', b'Events-Salt', b'Events-Write-Encryption-Key')):
    out.append(arr(nm, hkdf(shared32, salt_, lab)))
SID = 18446744073709551000                         # an unsigned 64-bit streamConnectionID above 2^63
out.append('#define W_STREAM_ID 18446744073709551000ULL\n')
dsalt = b'DataStream-Salt' + str(SID).encode()
dkey_out = hkdf(shared32, dsalt, b'DataStream-Output-Encryption-Key'); dkey_in = hkdf(shared32, dsalt, b'DataStream-Input-Encryption-Key')
out.append(arr('W_DS_OUT', dkey_out)); out.append(arr('W_DS_IN', dkey_in))

# ---------------- /auth-setup ----------------
eph_sk = bytes((0x21 + i) & 0xff for i in range(32)); peer_sk = bytes((0x61 + 3 * i) & 0xff for i in range(32))
peer_pk = x25519(peer_sk, BASE); our_pk = x25519(eph_sk, BASE); sh = x25519(eph_sk, peer_pk); assert sh == x25519(peer_sk, our_pk)
cert = bytes((0xc0 + i) & 0xff for i in range(40)); sig = bytes((0x10 + 7 * i) & 0xff for i in range(64))
aeskey = hashlib.sha1(b'AES-KEY' + sh).digest()[:16]; aesiv = hashlib.sha1(b'AES-IV' + sh).digest()[:16]
def auth_resp(dig):
    return our_pk + struct.pack('>I', len(cert)) + cert + struct.pack('>I', 64) + aes_ctr(aeskey, aesiv, sig)
out.append(arr('W_AS_EPH_SK', eph_sk)); out.append(arr('W_AS_REQ', b'\x01' + peer_pk)); out.append(arr('W_AS_CERT', cert)); out.append(arr('W_AS_SIG', sig))
out.append(arr('W_AS_DIGEST_SHA1', hashlib.sha1(our_pk + peer_pk).digest())); out.append(arr('W_AS_DIGEST_SHA256', hashlib.sha256(our_pk + peer_pk).digest()))
out.append(arr('W_AS_RESP', auth_resp(None)))

# ---------------- audio packet ----------------
hdr = bytes([0x80, 0x66, 0x12, 0x34, 0x00, 0x00, 0x3c, 0x00, 0xde, 0xad, 0xbe, 0xef])
payload = bytes((i * 13 + 5) & 0xff for i in range(37)); ctr = 0x0102030405060708
ct, tag = aead_seal(dkey_out, b'\0\0\0\0' + struct.pack('<Q', ctr), hdr[4:12], payload)
out.append(arr('W_AU_HDR', hdr)); out.append(arr('W_AU_PAYLOAD', payload)); out.append(arr('W_AU_PKT', hdr + ct + tag + struct.pack('<Q', ctr)))
out.append('#define W_AU_CTR 0x0102030405060708ULL\n')

# ---------------- screen record (stream 110): xcertplay/PlayPort ScreenStream.kt and the luka-dev docs ----------------
# 128-byte header (bodySize u32 LE at 0 incl. the tag, opcode byte at 4 = 0, a timestamp at 8), body = ChaCha20-Poly1305 with the
# DataStream output key, nonce = 4 zero bytes || counter u64 LE, AAD = the whole header. Second frame of the stream: counter 1.
spay = bytes((i * 7 + 3) & 0xff for i in range(53))
shdr = bytearray(128); shdr[0:4] = struct.pack('<I', len(spay) + 16); shdr[4] = 0; shdr[5] = 0x40; shdr[6:8] = b'\x01\x00'
shdr[8:16] = struct.pack('<Q', 0x00000102030405); shdr[100] = 0x5a
sct, stag = aead_seal(dkey_out, b'\0\0\0\0' + struct.pack('<Q', 1), bytes(shdr), spay)
out.append(arr('W_SC_PAYLOAD', spay)); out.append(arr('W_SC_REC', bytes(shdr) + sct + stag))
sys.stdout.write(''.join(out))

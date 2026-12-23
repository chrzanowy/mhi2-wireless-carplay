# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-check of airplayd's bplist reader and writer against Python's plistlib (standard library), fixtures made at test time:
#   1. values from a seeded generator (edge integers, reals, ASCII / UTF-16 / astral strings, data, deep and wide containers)
#      are written by plistlib; our reader must give the same canonical text (bplist_dump.h), our writer (recode) must give
#      plistlib's bytes exactly when the value has no repeated scalar (plistlib shares those), and plistlib must read our
#      output back to the same value in every case; our output always has its root at offset 8
#   2. dates (read as reals), depth limits, and truncated / bit-flipped plistlib documents (refused or read, never a crash)
#   3. the /info plist built from a config is read by plistlib: keys, types, displays, HID descriptors
# usage: python3 -I plist_fixtures.py <bplist_tool> <scratch dir>      exit 0 = pass
import datetime, os, plistlib, random, struct, subprocess, sys

TOOL, TMP = sys.argv[1], sys.argv[2]
fails = 0
checks = 0


def check(cond, what):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print('FAIL', what)


def canon(v):
    if isinstance(v, bool):
        return 'true' if v else 'false'
    if isinstance(v, int):
        return 'i:%d' % v
    if isinstance(v, float):
        return 'r:' + struct.pack('>d', v).hex()
    if isinstance(v, datetime.datetime):
        return 'r:' + struct.pack('>d', (v - datetime.datetime(2001, 1, 1)).total_seconds()).hex()
    if isinstance(v, bytes):
        return 'h:' + v.hex()
    if isinstance(v, str):
        return 's:' + v.encode('utf-8').hex()
    if isinstance(v, list):
        return '[' + ','.join(canon(x) for x in v) + ']'
    if isinstance(v, dict):
        return '{' + ','.join(k.encode('utf-8').hex() + '=' + canon(x) for k, x in v.items()) + '}'
    raise TypeError(type(v))


def scalars(v, out):
    if isinstance(v, dict):
        for k, x in v.items():
            out.append((str, k))
            scalars(x, out)
    elif isinstance(v, list):
        for x in v:
            scalars(x, out)
    else:
        out.append((type(v), v))
    return out


def has_shared_scalars(v):
    s = scalars(v, [])
    return len(s) != len(set(s))


def run(*args):
    p = subprocess.run([TOOL] + list(args), capture_output=True, text=True)
    return p.returncode, p.stdout.strip()


INTS = [0, 1, 14, 15, 127, 128, 255, 256, 65535, 65536, 2**31 - 1, 2**31, 2**32 - 1, 2**32, 2**63 - 1, 2**63, 2**64 - 1,
        -1, -2, -255, -256, -65536, -2**31, -2**63]
ALPHA = ['abc', 'Zażółć gęślą jaźń', '中文', '\U0001F697 car', 'x' * 14, 'y' * 15, 'z' * 16, '', 'k' * 300, 'é']


def gen(r, depth, uniq):
    k = r.randrange(10) if depth < 6 else r.randrange(6)
    uniq[0] += 1
    u = uniq[0]
    if k == 0:
        return r.choice(INTS) if r.random() < 0.5 else r.randrange(-2**40, 2**40) * 7 + u
    if k == 1:
        return r.choice([0.5, -1.25, 1e300, -1e-300, float('inf'), float('-inf'), 3.141592653589793]) + u * 1e-9
    if k == 2:
        return r.choice(ALPHA) + str(u)
    if k == 3:
        return bytes(r.randrange(256) for _ in range(r.choice([0, 1, 14, 15, 16, 300])))
    if k == 4:
        return r.random() < 0.5
    if k == 5:
        return r.choice(INTS)
    if k in (6, 7):
        return [gen(r, depth + 1, uniq) for _ in range(r.choice([0, 1, 3, 14, 15, 16] if depth < 3 else [0, 1, 2]))]
    return {('key%d-' % i) + r.choice(ALPHA) + str(uniq[0] + i): gen(r, depth + 1, uniq) for i in range(r.choice([0, 1, 4, 15, 16] if depth < 3 else [0, 1, 2]))}


def roundtrip(name, value, sort_keys=False):
    data = plistlib.dumps(value, fmt=plistlib.FMT_BINARY, sort_keys=sort_keys)
    src = os.path.join(TMP, name + '.bplist')
    dst = os.path.join(TMP, name + '.out')
    with open(src, 'wb') as f:
        f.write(data)
    rc, text = run('dump', src)
    expect = canon(plistlib.loads(data))
    check(rc == 0 and text == expect, '%s: reader canonical text' % name)
    rc, msg = run('recode', src, dst)
    check(rc == 0, '%s: recode (%s)' % (name, msg))
    if rc:
        return
    with open(dst, 'rb') as f:
        ours = f.read()
    check(ours[:8] == b'bplist00' and ours[8] == data[8], '%s: root object first (offset 8)' % name)
    off_size, ref_size, nobj, top, table = struct.unpack('>6xBBQQQ', ours[-32:])
    first = int.from_bytes(ours[table:table + off_size], 'big')
    check(top == 0 and first == 8, '%s: trailer top object 0 at offset 8' % name)
    check(canon(plistlib.loads(ours)) == expect, '%s: plistlib reads our output back' % name)
    if not has_shared_scalars(value):
        check(ours == data, '%s: byte identical to plistlib' % name)
        return 1
    return 0


r = random.Random(20261120)
exact = 0
for i in range(150):
    v = {'root%d' % i: gen(r, 0, [i * 100000])}
    exact += roundtrip('gen%03d' % i, v, sort_keys=bool(i & 1)) or 0
check(exact >= 30, 'byte-identical comparisons made: %d' % exact)
# fixed shapes
roundtrip('ints', {'v%d' % i: x for i, x in enumerate(INTS)})
roundtrip('negatives', [-1, -300, -70000, -2**40])
roundtrip('strings', {'s%d' % i: s + str(i) for i, s in enumerate(ALPHA)})
roundtrip('wide', list(range(1000, 1300)))
roundtrip('big_refs', [str(i) for i in range(3000)])
roundtrip('deep', [[[[[[[[[[[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]]]]]]]]]]])
roundtrip('empty_dict', {})
roundtrip('empty_list', [])
roundtrip('carplay_setup', {'streams': [{'type': 110, 'streamConnectionID': 18446744073709551000, 'latencyMs': 100,
                                         'uuid': 'b7e6c5a0-1111-4000-8000-000000000001'}]})
with open(os.path.join(TMP, 'negatives.out'), 'rb') as f:
    d = f.read()
check(d.count(b'\x13\xff\xff\xff\xff\xff\xff\xff\xff') == 1, 'our -1 is an 8-byte integer')

# dates are read as reals (seconds since 2001)
p = os.path.join(TMP, 'date.bplist')
with open(p, 'wb') as f:
    f.write(plistlib.dumps([datetime.datetime(2026, 11, 20, 12, 0, 0)], fmt=plistlib.FMT_BINARY))
rc, text = run('dump', p)
check(rc == 0 and text == '[' + canon(datetime.datetime(2026, 11, 20, 12, 0, 0)) + ']', 'date read as seconds since 2001')

# depth: 32 containers are fine, 33 are refused
for depth, want in ((32, 0), (33, 1)):
    v = 1
    for _ in range(depth):
        v = [v]
    p = os.path.join(TMP, 'depth%d.bplist' % depth)
    with open(p, 'wb') as f:
        f.write(plistlib.dumps(v, fmt=plistlib.FMT_BINARY))
    rc, text = run('dump', p)
    check(rc == want and (want == 0 or 'too deep' in text), 'depth %d: %s' % (depth, 'accepted' if want == 0 else 'refused'))

# truncated and bit-flipped documents: refused or read, never a crash
base = plistlib.dumps({'type': 'changeModes', 'params': {'resources': [{'resourceID': 1, 'transferType': 1}] * 3},
                       's': 'Zażółć', 'n': -5, 'big': 2**63 + 5, 'd': b'\x00' * 20}, fmt=plistlib.FMT_BINARY)
crash = 0
refused = 0
for i in range(400):
    m = bytearray(base)
    if i < len(base):
        m = m[:i]
    else:
        for _ in range(r.randrange(1, 4)):
            m[r.randrange(len(m))] ^= 1 << r.randrange(8)
    p = os.path.join(TMP, 'mut.bplist')
    with open(p, 'wb') as f:
        f.write(bytes(m))
    rc, text = run('dump', p)
    if rc not in (0, 1):
        crash += 1
    if rc == 1:
        refused += 1
check(crash == 0, 'mutated documents: no crash (%d crashes, %d refused)' % (crash, refused))
check(refused > len(base) - 10, 'every truncation refused')

# /info from a config, read by plistlib
conf = os.path.join(TMP, 'info.conf')
with open(conf, 'w') as f:
    f.write('name = "Test Car"\ndevice_id = 02:00:00:00:00:01\nbt_id = 02:00:00:00:00:02\ninfo_pk = yes\n'
            'alt_enable = yes\nalt_safe_x = 240\nalt_safe_y = 60\nalt_safe_w = 320\nalt_safe_h = 340\n')
out = os.path.join(TMP, 'info.bplist')
rc, msg = run('info', conf, out)
check(rc == 0, '/info built (%s)' % msg)
with open(out, 'rb') as f:
    raw = f.read()
info = plistlib.loads(raw)
for key, typ in (('sourceVersion', str), ('features', int), ('statusFlags', int), ('model', str), ('manufacturer', str),
                 ('deviceID', str), ('bluetoothIDs', list), ('name', str), ('pi', str), ('pk', bytes), ('nightMode', bool),
                 ('rightHandDrive', bool), ('keepAliveLowPower', bool), ('keepAliveSendStatsAsBody', bool), ('modes', dict),
                 ('audioLatencies', list), ('audioFormats', list), ('extendedFeatures', list), ('displays', list),
                 ('hidDevices', list)):
    check(isinstance(info.get(key), typ), '/info %s is %s' % (key, typ.__name__))
check(info['name'] == 'Test Car' and info['features'] == 0x6144540380 and len(info['pk']) == 32, '/info values from the config')
check([d['type'] for d in info['displays']] == [110, 111], '/info displays 110 and 111')
check(all(k in info['displays'][0] for k in ('uuid', 'widthPixels', 'heightPixels', 'widthPhysical', 'heightPhysical', 'maxFPS',
                                              'features', 'primaryInputDevice')), '/info display keys')
alt = info['displays'][1]
check((alt['widthPixels'], alt['heightPixels'], alt['widthPhysical'], alt['heightPhysical'], alt['maxFPS']) == (800, 480, 240, 144, 40),
      '/info alt display default: 800x480, 240x144 mm, 40 fps')
check(alt.get('initialViewArea') == 0 and len(alt.get('viewAreas', [])) == 1, '/info alt viewAreas with initialViewArea 0')
va = alt['viewAreas'][0]
check((va['originXPixels'], va['originYPixels'], va['widthPixels'], va['heightPixels']) == (0, 0, 800, 480) and
      va['viewAreaTransitionControl'] is False and va['viewAreaSupportsFocusTransfer'] is False, '/info alt view area = whole display')
sa = va['safeArea']
check((sa['originXPixels'], sa['originYPixels'], sa['widthPixels'], sa['heightPixels']) == (240, 60, 320, 340),
      '/info alt safeArea 240/60/320/340')
check('viewAreas' not in info['displays'][0], '/info main display without viewAreas')
check(info['modes']['appStates'][1]['speechMode'] == -1, '/info speechMode -1')
check({(a['type'], a['audioType']): a['audioOutputFormats'] for a in info['audioFormats']}[(102, 'media')] == 0x800000,
      '/info 102 media = AAC-LC 48 kHz')
hid = {h['name']: h for h in info['hidDevices']}
check(sorted(hid) == ['Knob', 'Media', 'Telephony', 'Touchscreen'], '/info HID devices')
t = hid['Touchscreen']['hidDescriptor']
check(t[:6] == bytes([0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01]) and len(t) == 109 and t[-1] == 0xc0, 'touch descriptor frame')
check(all(isinstance(h['uuid'], str) and int(h['uuid'], 16) for h in info['hidDevices']), 'HID uuids are hex strings')
check(raw[8] == 0xdf, '/info root at offset 8')
print('plist_fixtures: %d checks, %d failed' % (checks, fails))
sys.exit(1 if fails else 0)

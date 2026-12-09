# SPDX-License-Identifier: GPL-3.0-or-later
# Checks src/srp_group.h: N must equal 2^3072 - 2^3008 - 1 + 2^64 * (floor(2^2942 * pi) + 1690314) (RFC 3526 group 15).
# usage: python3 -I check_group.py ../src/srp_group.h
import re, sys
t = open(sys.argv[1]).read()
b = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', t))
assert len(b) == 384, len(b)
N = int.from_bytes(b, 'big')
sc = 1 << (2942 + 64)
def at(x):
    s = u = sc // x; x2 = x * x; n = 3; sg = -1
    while u:
        u //= x2; s += sg * (u // n); sg = -sg; n += 2
    return s
pi = 4 * (4 * at(5) - at(239))
F = (1 << 3072) - (1 << 3008) - 1 + (1 << 64) * ((pi >> 64) + 1690314)
assert F == N, 'group constant differs from the formula'
print('srp_group.h: OK (N matches the RFC 3526 formula)')

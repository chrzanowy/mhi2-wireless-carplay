#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_thunk.py <firmware name> <objdump -d output> <listing out>

Structural check of the ARM interposers in libwlcp_bthook_reg.so (bthook/logcv_thunk.h). Fails (exit 1) unless:
  * _ZN7tracing7Channel5logCVEsPKcz (the variadic tracing::Channel::logCV interposer, a tail-jump thunk):
      - the fast path (up to the first `bxne ip`) uses only ldr / add / sub / cmp / streq / bxne, no push, pop, bl, ldm/stm, no instruction
        that names sp, no write to r0-r3 (destination register or load target), and ends in `bxne ip` (a tail jump, never `bl`);
      - the three compared constants are exactly the profile's (MU1161: 0x14, 0xb0, 0x114 for the return addresses 0x11ed14 / 0x11edb0 / 0x11ee14 once lr is shifted
        down by 0x11ed00), each followed by a store of lr into state word +8 / +12 / +16 and by nothing else; the two shifts of lr add up
        to 0x11ed00 and cancel exactly before the jump;
      - the slow path (real pointer not resolved) is exactly: push {r0-r3,r4,lr}; bl wlcp_resolve_real; mov ip, r0; pop {same}; cmp ip, #0;
        bxne ip; mov r0, #0; bx lr  (the bl really targets the symbol wlcp_resolve_real);
  * _ZN7tracing7ChannelC1... (the constructor interposer) is exactly one instruction: a branch to wlcp_ctor_c;
  * wlcp_self_logcv / wlcp_self_ctor are `adr r0, <interposer>; bx lr` and the computed address is the interposer's own address.
Writes the logCV thunk's listing to the second file."""
import pathlib, re, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "firmware"))
import fw_profile  # noqa: E402

FW = fw_profile.load(sys.argv[1])
SHIFT = sum(FW.shift)

def die(m):
    print("check_thunk: FAIL: " + m, file=sys.stderr)
    sys.exit(1)

SYM = "_ZN7tracing7Channel5logCVEsPKcz"
CTOR = "_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj"
lines = open(sys.argv[2]).read().splitlines()

def symbol_body(sym):
    """(address of the symbol, [raw body lines])"""
    try:
        i0 = next(i for i, l in enumerate(lines) if l.rstrip().endswith("<%s>:" % sym))
    except StopIteration:
        die("symbol %s not found in the disassembly" % sym)
    addr = int(lines[i0].split()[0], 16)
    body = []
    for l in lines[i0 + 1:]:
        if re.match(r"^[0-9a-f]+ <.*>:\s*$", l):
            break
        if l.strip():
            body.append(l)
    return addr, body

def parse(body):
    ins = []
    for l in body:
        m = re.match(r"^\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+(.*)$", l)
        if not m:
            die("unparsable line: " + l)
        txt = re.sub(r"\s*;.*$", "", m.group(3)).strip()
        parts = txt.split(None, 1)
        ins.append((int(m.group(1), 16), m.group(2), parts[0], parts[1] if len(parts) > 1 else "", m.group(3).strip()))
    return ins

addr, body = symbol_body(SYM)
ins = parse(body)
if not ins:
    die("empty body")
# the trailing literal word is data, not code: the last entry is `.word` (objdump shows it as .word)
if ins[-1][2] != ".word":
    die("expected the literal pool word at the end, got: " + ins[-1][4])
code = ins[:-1]
ops = [c[2] for c in code]
if "bxne" not in ops:
    die("no `bxne ip` tail jump")
k = ops.index("bxne")
if code[k][3].strip() != "ip":
    die("first bxne is not `bxne ip`")
fast, slow = code[:k + 1], code[k + 1:]
for a, w, mn, op, txt in fast:
    if mn not in ("ldr", "add", "sub", "cmp", "streq", "bxne"):
        die("fast path: instruction not allowed: " + txt)
    if re.search(r"\b(sp|r13)\b", op) or re.search(r"\bpc\b", op) and mn not in ("ldr", "add"):
        die("fast path: names sp/pc: " + txt)
    if mn in ("ldr", "add", "sub") and re.split(r",", op)[0].strip() in ("r0", "r1", "r2", "r3", "sp", "r13", "pc"):
        die("fast path: writes a protected register: " + txt)
    if mn in ("ldr", "add", "sub") and re.split(r",", op)[0].strip() not in ("ip", "lr", "r12"):
        die("fast path: destination is not ip/lr: " + txt)
    if mn == "streq" and not re.match(r"^lr, \[ip, #(8|12|16)\]$", op):
        die("fast path: unexpected store: " + txt)
# lr arithmetic: the two shifts add up to 0x11ed00 and cancel
net = 0
down = 0
for a, w, mn, op, txt in fast:
    m = re.match(r"^lr, lr, #(\d+|0x[0-9a-f]+)$", op) if mn in ("add", "sub") else None
    if m:
        v = int(m.group(1), 0)
        net += v if mn == "add" else -v
        if mn == "sub":
            down += v
    elif mn in ("add", "sub") and op.startswith("lr"):
        die("fast path: unexpected lr arithmetic: " + txt)
if net != 0:
    die("lr is not restored before the jump (net %#x)" % net)
if down != SHIFT:
    die("lr is shifted down by %#x, expected %#x" % (down, SHIFT))
# the three compared constants, in order, each directly followed by its store
seq = [(c[2], c[3]) for c in fast if c[2] in ("cmp", "streq")]
want_cmp = [v - SHIFT for _, v in FW.returns]
want_store = ["lr, [ip, #8]", "lr, [ip, #12]", "lr, [ip, #16]"]
sites = []
for idx, (mn, op) in enumerate(seq):
    m = re.match(r"^lr, #(\d+|0x[0-9a-f]+)$", op) if mn == "cmp" else None
    if m:
        if idx + 1 >= len(seq) or seq[idx + 1][0] != "streq":
            die("a compare of lr is not followed by its store")
        sites.append((int(m.group(1), 0), seq[idx + 1][1]))
if [s[0] for s in sites] != want_cmp or [s[1] for s in sites] != want_store:
    die("compared constants / stores are %s, expected %s with %s" % (sites, want_cmp, want_store))
if not any(c[2] == "ldr" and c[3].startswith("ip, [ip]") for c in fast):
    die("fast path does not load the real pointer through ip")
want = ["push", "bl", "mov", "pop", "cmp", "bxne", "mov", "bx"]
if [c[2] for c in slow] != want:
    die("slow path shape: %s" % [c[4] for c in slow])
rl = "{r0, r1, r2, r3, r4, lr}"
if slow[0][3] != rl or slow[3][3] != rl:
    die("slow path push/pop register list is not %s" % rl)
if "<wlcp_resolve_real>" not in slow[1][4]:
    die("slow path bl does not target wlcp_resolve_real: " + slow[1][4])
if slow[2][3] != "ip, r0" or slow[4][3] != "ip, #0" or slow[5][3] != "ip" or slow[6][3] != "r0, #0" or slow[7][3] != "lr":
    die("slow path tail operands unexpected")

# the constructor interposer: one branch
caddr, cbody = symbol_body(CTOR)
cins = parse(cbody)
if len(cins) != 1 or cins[0][2] != "b" or "<wlcp_ctor_c>" not in cins[0][4]:
    die("constructor interposer is not a single `b wlcp_ctor_c`: %s" % [c[4] for c in cins])

# the two address helpers: adr r0, <interposer>; bx lr
for helper, target in (("wlcp_self_logcv", addr), ("wlcp_self_ctor", caddr)):
    haddr, hbody = symbol_body(helper)
    h = parse(hbody)
    if len(h) != 2 or h[1][2] != "bx" or h[1][3] != "lr":
        die("%s is not `adr r0, ...; bx lr`: %s" % (helper, [c[4] for c in h]))
    m = re.match(r"^r0, pc, #(\d+|0x[0-9a-f]+)$", h[0][3]) if h[0][2] in ("add", "sub") else None
    if not m:
        die("%s: first instruction is not a pc relative adr: %s" % (helper, h[0][4]))
    v = int(m.group(1), 0)
    got = h[0][0] + 8 + (v if h[0][2] == "add" else -v)
    if got != target:
        die("%s computes %#x, the interposer is at %#x" % (helper, got, target))
with open(sys.argv[3], "w") as f:
    f.write("\n".join(body) + "\n")
print("check_thunk: ok (%d fast path instructions, %d slow path instructions, 1 literal word; constructor stub and address helpers checked)" % (len(fast), len(slow)))

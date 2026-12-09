#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes the identity tables of the hook: what the library compares in the running btstack before it trusts any address, read from the
# MU1161 btstack (sha256 77d99b88...). Usage: gen_ids.py <btstack> [--set base|reg|text|client] [--check <header>]   (--check: do not write, compare
# with the file). Sets: "base" = bthook_ids.h (the API functions every mode relies on, 32 bytes each), "reg" = bthook_ids_reg.h (the two
# extra API functions of the register mode and the code regions it relies on: the three trigger call sites, the code that reads the trace
# threshold at channel+0x38, the constructor call that makes CON_BTSTACK_BTSERVICES and its literal, the two PLT stubs),
# "text" = bthook_text.h (FNV-1a 64 of the whole first, read-only load segment: code, dynamic symbols, relocation tables),
# "client" = bthook_ids_client.h (the client open mode of the bridge library: SDP_Query, SDP_ParseAttributes, RF_OpenClientChannel, the SDP
# result dispatcher, the RFCOMM event notifier part that hands over the remote device, the mux lookup, the remote device table lookup and
# the link state test of ME_CreateLink; windows of at most 48 bytes, literal words included).
import hashlib, struct, sys

SHA = "77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708"
FUNCLEN = 32
FUNCS = [
    ("RF_RegisterServerChannel", 0x277a30),
    ("RF_DeregisterServerChannel", 0x2779cc),
    ("RF_SendData", 0x277210),
    ("RF_RespondChannel", 0x277354),
    ("RF_CloseChannel", 0x277410),
    ("SDP_AddRecord", 0x20725c),
    ("SDP_RemoveRecord", 0x2071dc),
]

# second set, used by the register mode only: (name, address, length)
FUNCS_REG = [
    ("RF_FrameSize", 0x27708c, FUNCLEN),
    ("RF_AdvanceCredit", 0x277174, FUNCLEN),
    ("RFCOMM frame builder", 0x20b278, FUNCLEN),          # writes into the caller's BtPacket: the layout of review F1
    ("RFCOMM event notifier", 0x203ce4, FUNCLEN),
    ("PLT stub logCV", 0x116e44, 12),
    ("PLT stub Channel ctor", 0x1175b8, 12),
    ("trigger 1 threshold gate and call (bl at 0x11ed10)", 0x11ecec, 44),
    ("trigger 2 threshold gate and call (bl at 0x11edac)", 0x11ed84, 48),
    ("trigger 3 threshold gate (0x11ec54)", 0x11ec54, 12),
    ("trigger 3 call (bl at 0x11ee10)", 0x11edf8, 32),
    ("BTSERVICES channel constructor call (bl at 0x11e698)", 0x11e680, 32),
    ("BTSERVICES channel literal", 0x11e7c8, 4),
]

# third set, used by the client open mode of the bridge library only (README "Client open"): (name, address, length)
FUNCS_CLIENT = [
    ("SDP_Query", 0x1d0c20, FUNCLEN),
    ("SDP_Query token checks (rm +8, rm+0xc, callback +0x18, parms +0x10)", 0x1d0c80, 48),
    ("SDP_Query token checks (plen +0x14, mode, insert on rm+0x1b8)", 0x1d0cb0, 48),
    ("SDP_Query link state check (rm+0x26 == 3)", 0x1d0d64, 12),
    ("SDP_Query literals (GOT slot of bt)", 0x1d0dd0, 8),
    ("SDP_ParseAttributes", 0x1d0228, FUNCLEN),
    ("SDP_ParseAttributes token checks (+0x30, +0x34, +0x3a)", 0x1d0248, 48),
    ("SDP result dispatcher (event +0, token +8, callback token+0x18)", 0x1cfdf0, 48),
    ("SDP result dispatcher call", 0x1cfe20, 28),
    ("SDP result dispatcher literals", 0x1cfe54, 8),
    ("RF_OpenClientChannel", 0x2774dc, FUNCLEN),
    ("RF_OpenClientChannel checks (+8, +0xe, +0xc)", 0x2774fc, 48),
    ("RF_OpenClientChannel literals", 0x2779b8, 8),
    ("RFCOMM event notifier events 1-4 (remote device at parms+0xc)", 0x203db4, 48),
    ("RFCOMM event notifier events 1-4 (mux remote device)", 0x203de4, 48),
    ("RFCOMM event notifier literals", 0x20404c, 8),
    ("RFCOMM mux lookup by remote device", 0x2026cc, 48),
    ("RFCOMM mux lookup by remote device (end, literals)", 0x2026fc, 48),
    ("remote device table lookup (bt+0x360, 4 x 0x234, state +0x26, address +0x13)", 0x1d9b68, 48),
    ("remote device table lookup (loop)", 0x1d9b98, 48),
    ("remote device table lookup (result, literals)", 0x1d9bc8, 36),
    ("ME_CreateLink link state (+0x26: 3 connected, > 3 in progress)", 0x1dd4e4, 48),
    ("ME_CreateLink link state (end)", 0x1dd514, 24),
]

TEXT_ADDR = 0x100000


def load_segment(elf):
    """first PT_LOAD of the ELF32 LE file: (vaddr, file offset, filesz)"""
    phoff, = struct.unpack_from("<I", elf, 0x1c)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x2a)
    for i in range(phnum):
        t, off, vaddr, _p, filesz, memsz, _f, _a = struct.unpack_from("<8I", elf, phoff + i * phentsize)
        if t == 1:
            return vaddr, off, filesz
    raise SystemExit("no PT_LOAD")


def vaddr_to_off(elf, va, n):
    phoff, = struct.unpack_from("<I", elf, 0x1c)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x2a)
    for i in range(phnum):
        t, off, vaddr, _p, filesz, memsz, _f, _a = struct.unpack_from("<8I", elf, phoff + i * phentsize)
        if t == 1 and vaddr <= va and va + n <= vaddr + filesz:
            return off + (va - vaddr)
    raise SystemExit("address 0x%x (+%d) not in a file-backed segment" % (va, n))


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


def render(elf, funcs):
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later",
           " * Generated by gen_ids.py from the MU1161 btstack (sha256 %s). Do not edit. */" % SHA]
    for name, va, n in funcs:
        o = vaddr_to_off(elf, va, n)
        b = elf[o:o + n]
        out.append("{ 0x%06xu, \"%s\", %d, { %s } }," % (va, name, n, ", ".join("0x%02x" % x for x in b)))
    return "\n".join(out) + "\n"


def render_text(elf):
    va, off, fsz = load_segment(elf)
    if va != TEXT_ADDR:
        raise SystemExit("first load segment is not at 0x%x" % TEXT_ADDR)
    h = fnv1a64(elf[off:off + fsz])
    return ("/* SPDX-License-Identifier: GPL-3.0-or-later\n"
            " * Generated by gen_ids.py from the MU1161 btstack (sha256 %s). Do not edit. */\n"
            "#define WLCP_TEXT_ADDR  0x%06xu\n#define WLCP_TEXT_LEN   0x%06xu\n#define WLCP_TEXT_FNV64 0x%016xull\n" % (SHA, va, fsz, h))


def main():
    a = sys.argv[1:]
    which = "base"
    if len(a) >= 3 and a[1] == "--set" and a[2] in ("base", "reg", "text", "client"):
        which = a[2]
        a = [a[0]] + a[3:]
    if not a or (len(a) not in (1, 3)) or (len(a) == 3 and a[1] != "--check"):
        raise SystemExit("usage: gen_ids.py <btstack> [--set base|reg|text|client] [--check <header>]")
    elf = open(a[0], "rb").read()
    if hashlib.sha256(elf).hexdigest() != SHA:
        raise SystemExit("FAIL: %s is not the MU1161 btstack (sha256 mismatch)" % a[0])
    if which == "base":
        text = render(elf, [(n, v, FUNCLEN) for n, v in FUNCS])
    elif which == "reg":
        text = render(elf, FUNCS_REG)
    elif which == "client":
        text = render(elf, FUNCS_CLIENT)
    else:
        text = render_text(elf)
    if len(a) == 3:
        if open(a[2]).read() != text:
            raise SystemExit("FAIL: %s differs from the binary" % a[2])
        print("ok    %s matches the binary" % a[2])
    else:
        sys.stdout.write(text)


main()

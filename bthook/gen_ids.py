#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes the firmware headers of the hook from a firmware profile (firmware/<NAME>/btstack.json, README there) and its btstack:
# what the library compares in the running btstack before it trusts any address, and the addresses themselves.
# Usage: gen_ids.py --firmware <NAME> --set addrs|base|reg|text|client|page [--btstack <file>] [--check]
#   Writes the header to stdout; --check compares it with firmware/<NAME>/<header> instead. Every set but "addrs" needs the btstack
#   (its sha256 must be the profile's, and verify() below must accept every address). Sets: "addrs" = bthook_addrs.h (addresses, trigger return addresses, the shift of the logCV
#   thunk), "base" = bthook_ids.h (the API functions every mode relies on, 32 bytes each), "reg" = bthook_ids_reg.h (the two
# extra API functions of the register mode and the code regions it relies on: the three trigger call sites, the code that reads the trace
# threshold at channel+0x38, the constructor call that makes CON_BTSTACK_BTSERVICES and its literal, the two PLT stubs),
# "text" = bthook_text.h (FNV-1a 64 of the whole first, read-only load segment: code, dynamic symbols, relocation tables),
# "client" = bthook_ids_client.h (the client open mode of the bridge library: SDP_Query, SDP_ParseAttributes, RF_OpenClientChannel, the SDP
# result dispatcher, the RFCOMM event notifier part that hands over the remote device, the mux lookup, the remote device table lookup and
# the link state test of ME_CreateLink; windows of at most 48 bytes, literal words included),
# "page" = bthook_ids_page.h (paging the phone after a lost session: the connection manager's calls, the stack lock).
import argparse, hashlib, pathlib, re, struct, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "firmware"))
import fw_profile  # noqa: E402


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


REGISTRAR = bytes((0xf0, 0x4f, 0x2d, 0xe9, 0x00, 0x50, 0xd1, 0xe5))      # g_registrar in wlcp_bthook.c
CHANNEL = b"__tracing__channel_CON_BTSTACK_BTSERVICES"
# windows whose instructions the reference btstack has more than once (checked when it is verified itself)
AMBIGUOUS = {"CMGR_DeregisterHandler", "OS_LockStack", "OS_UnlockStack", "SDP_RemoveRecord", "RF_FrameSize", "trigger 3 threshold gate (ADDR)"}


def words(data):
    """The instructions of DATA without what moves with the code: branch offsets and offsets of pc-relative loads."""
    out = []
    for w in struct.unpack("<%dI" % (len(data) // 4), data[:len(data) // 4 * 4]):
        if (w >> 25) & 7 == 5:
            w &= 0xff000000
        elif w & 0x0f7f0000 == 0x051f0000:
            w &= 0xff7ff000
        out.append(w)
    return out


def lineless(ws):
    """WORDS without the source line numbers of the trace calls: r12 = the line (mov or movw, whichever encodes it), stored for the
    call. The MU1427 btstack was built from other line numbers than the MU1161 one, with the same instructions."""
    return [0xe300c000 if w & 0xfff0f000 == 0xe300c000 or w & 0xfffff000 == 0xe3a0c000 else w for w in ws]


def symbol(elf, name):
    """The value of a dynamic symbol."""
    phoff, = struct.unpack_from("<I", elf, 0x1c)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x2a)
    dyn = {}
    for i in range(phnum):
        t, off, _v, _p, filesz = struct.unpack_from("<5I", elf, phoff + i * phentsize)
        if t == 2:
            dyn = dict(struct.unpack_from("<2I", elf, off + k) for k in range(0, filesz, 8))
    if not all(k in dyn for k in (4, 5, 6)):
        raise SystemExit("FAIL: the btstack has no dynamic symbol table")
    count, = struct.unpack_from("<I", elf, vaddr_to_off(elf, dyn[4], 8) + 4)
    sym, text = vaddr_to_off(elf, dyn[6], 16 * count), vaddr_to_off(elf, dyn[5], 1)
    for i in range(count):
        at, value = struct.unpack_from("<2I", elf, sym + 16 * i)
        if value and elf[text + at:elf.index(b"\0", text + at)] == name:
            return value
    raise SystemExit("FAIL: the btstack has no symbol %s" % name.decode())


def verify(fw, elf):
    """The addresses of the profile are the right places of this btstack, not just any place: a table made from wrong addresses would
    match the running btstack as well. Every code window has the instructions of the reference profile's."""
    def bad(msg):
        raise SystemExit("FAIL: %s: %s" % (fw.name, msg))

    def word(va):
        return struct.unpack_from("<I", elf, vaddr_to_off(elf, va, 4))[0]

    def bl_target(va):
        w = word(va)
        if w & 0xff000000 != 0xeb000000:
            bad("no bl at 0x%06x" % va)
        return va + 8 + (((w & 0xffffff) ^ 0x800000) - 0x800000) * 4

    data = dict(fw.data)
    for key, name in (("A_BT", b"bt"), ("A_CHAN_BTSERV", CHANNEL)):
        if symbol(elf, name) != data[key]:
            bad("%s is not the symbol %s (0x%06x)" % (key, name.decode(), symbol(elf, name)))
    if elf[vaddr_to_off(elf, data["A_REGISTRAR"], 8):][:8] != REGISTRAR:
        bad("A_REGISTRAR is not the RFCOMM registrar")
    for c, va in fw.called:
        if all(word(a) & 0xffff4000 != 0xe92d4000 for a in (va, va + 4)):     # (one tests an argument first)
            bad("%s (0x%06x) is not the start of a function (push {.., lr})" % (c, va))
    reg = dict((n, (a, size)) for n, a, size in fw.table("reg"))
    for k, ra in fw.returns:
        if bl_target(ra - 4) != reg["PLT stub logCV"][0]:
            bad("%s: the call before it is not the one to logCV" % k)
    (at, size), = [v for n, v in reg.items() if n.startswith("BTSERVICES channel constructor call")]
    if reg["PLT stub Channel ctor"][0] not in [bl_target(a) for a in range(at, at + size, 4) if word(a) & 0xff000000 == 0xeb000000]:
        bad("the BTSERVICES constructor call does not call the Channel constructor")
    # the windows of code (not those of literal words and import stubs, whose content is an address)
    ref = fw_profile.load(fw_profile.DEFAULT)
    _va, off, filesz = load_segment(elf)
    image = lineless(words(elf[off:off + filesz]))
    found = []                                  # (address in the reference, shift, only place with these instructions)
    for which in ("base", "reg", "client", "page"):
        rows, refs = fw.table(which), ref.header_rows(which)
        if len(rows) != len(refs):
            bad("the %s header of %s is damaged (%d rows, not %d)" % (which, ref.name, len(refs), len(rows)))
        for (name, va, size), (_n, rva, _s, rbytes) in zip(rows, refs):
            if "literal" in name or name.startswith("PLT stub"):
                continue
            want = lineless(words(rbytes))
            n = len(want)
            i = (va - TEXT_ADDR) // 4
            if image[i:i + n] != want:
                bad("%s at 0x%06x: not the instructions of %s" % (name, va, ref.name))
            at = -1
            hits = 0
            while hits < 2:
                try:
                    at = image.index(want[0], at + 1)
                except ValueError:
                    break
                hits += image[at:at + n] == want
            (generic, _size), = fw_profile.window_names([(name, va, size)])
            if fw.name == ref.name and (hits == 1) == (generic in AMBIGUOUS):
                bad("%s: found %s, AMBIGUOUS is out of date" % (name, "once" if hits == 1 else "more than once"))
            found.append((rva, va - rva, hits == 1 and generic not in AMBIGUOUS, name))
    for rva, shift, unique, name in found:      # short or common code: it must have moved with its nearest unique neighbour
        if not unique:
            near = min((f for f in found if f[2]), key=lambda f: abs(f[0] - rva))
            if near[1] != shift:
                bad("%s: such code is there more than once, and this is not at the distance from %s it has in %s" % (name, near[3], ref.name))


def intro(fw):
    return ("/* SPDX-License-Identifier: GPL-3.0-or-later\n"
            " * Generated by gen_ids.py from the %s btstack (sha256 %s). Do not edit. */\n" % (fw.name, fw.bt_sha256))


def render(fw, elf, which):
    out = []
    for name, va, n in fw.table(which):
        o = vaddr_to_off(elf, va, n)
        b = elf[o:o + n]
        out.append("{ 0x%06xu, \"%s\", %d, { %s } },\n" % (va, name, n, ", ".join("0x%02x" % x for x in b)))
    return intro(fw) + "".join(out)


def render_text(fw, elf):
    va, off, fsz = load_segment(elf)
    if va != TEXT_ADDR:
        raise SystemExit("first load segment is not at 0x%x" % TEXT_ADDR)
    h = fnv1a64(elf[off:off + fsz])
    return intro(fw) + ("#define WLCP_TEXT_ADDR  0x%06xu\n#define WLCP_TEXT_LEN   0x%06xu\n#define WLCP_TEXT_FNV64 0x%016xull\n" % (va, fsz, h))


def render_addrs(fw):
    rows = [(k, "0x%06xu" % v) for k, v in fw.data] + [(k, "0x%06xu" % v) for k, v in fw.returns]
    rows += [(c, "0x%06xu" % a) for c, a in fw.called]
    # plain numbers (no u suffix): logcv_thunk.h also pastes them into assembly text
    rows += [("THUNK_SHIFT_HI", "0x%x" % fw.shift[0]), ("THUNK_SHIFT_LO", "0x%x" % fw.shift[1])]
    rows += [("THUNK_%s" % k[3:], "0x%x" % (v - sum(fw.shift))) for k, v in fw.returns]
    return intro(fw) + "".join("#define %-16s %s\n" % r for r in rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--firmware", required=True)
    ap.add_argument("--set", required=True, choices=sorted(fw_profile.HEADERS))
    ap.add_argument("--btstack")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    fw = fw_profile.load(a.firmware)
    if a.set == "addrs":
        text = render_addrs(fw)
    else:
        if not a.btstack:
            raise SystemExit("--set %s needs --btstack" % a.set)
        elf = open(a.btstack, "rb").read()
        if hashlib.sha256(elf).hexdigest() != fw.bt_sha256:
            raise SystemExit("FAIL: %s is not the %s btstack (sha256 mismatch)" % (a.btstack, fw.name))
        verify(fw, elf)
        text = render_text(fw, elf) if a.set == "text" else render(fw, elf, a.set)
    header = fw.dir / fw_profile.HEADERS[a.set]
    if not a.check:
        sys.stdout.write(text)
    elif header.read_text() != text:
        raise SystemExit("FAIL: %s differs from the profile or the binary" % header)
    else:
        print("ok    %s matches the %s" % (header, "profile" if a.set == "addrs" else "binary"))


main()

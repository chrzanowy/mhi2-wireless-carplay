# SPDX-License-Identifier: GPL-3.0-or-later
"""radioctl: the only sanctioned way to send commands to the head unit.

Four-eyes gate for a telnet root shell on the unit.  See README.md.
Run as:  python3 -I radioctl.py <verb> ...   (standard library only)
"""

import argparse
import codecs
import datetime
import fcntl
import getpass
import hashlib
import ipaddress
import json
import os
import posixpath
import re
import secrets
import select
import signal
import socket
import sys
import time

STATE_ENV = "WLCP_RADIO_STATE"
TEST_ENV = "WLCP_RADIOCTL_TEST"
APPROVAL_TTL = 900  # seconds
MAX_CMD = 600
ID_RE = re.compile(r"^[0-9a-f]{8}$")
ORDER = {"R": 0, "V": 1, "P": 2, "F": 3}


def test_mode():
    return os.environ.get(TEST_ENV) == "1"


def _max(a, b):
    return a if ORDER[a] >= ORDER[b] else b


# ---------------------------------------------------------------------------
# Parser (just enough shell lexing to classify one command line)
# ---------------------------------------------------------------------------

class ParseError(ValueError):
    pass


class Word:
    __slots__ = ("text", "glob", "tilde")

    def __init__(self, text, glob=False, tilde=False):
        self.text = text
        self.glob = glob
        self.tilde = tilde


class Seg:
    def __init__(self):
        self.words = []
        self.redirs = []  # [op, Word|None]


class Parsed:
    def __init__(self, segs, ops, dirty, trailing):
        self.segs = segs
        self.ops = ops
        self.dirty = dirty
        self.trailing = trailing


def parse(cmd):
    segs = [Seg()]
    ops = []
    dirty = []
    st = {"buf": [], "has": False, "glob": False, "tilde": False, "pending": None}

    def flush():
        if not st["has"]:
            return
        w = Word("".join(st["buf"]), st["glob"], st["tilde"])
        if st["pending"] is not None:
            st["pending"][1] = w
            st["pending"] = None
        else:
            segs[-1].words.append(w)
        st["buf"] = []
        st["has"] = False
        st["glob"] = False
        st["tilde"] = False

    def reset():
        st["buf"] = []
        st["has"] = False
        st["glob"] = False
        st["tilde"] = False

    def end_seg(op):
        flush()
        if st["pending"] is not None:
            raise ParseError("redirection without target")
        if not segs[-1].words and not segs[-1].redirs:
            raise ParseError("empty command before operator")
        ops.append(op)
        segs.append(Seg())

    def start_redir(op):
        if st["pending"] is not None:
            raise ParseError("redirection without target")
        r = [op, None]
        segs[-1].redirs.append(r)
        st["pending"] = r

    i, n = 0, len(cmd)
    while i < n:
        c = cmd[i]
        if c in " \t":
            flush()
            i += 1
        elif c == "'":
            j = cmd.find("'", i + 1)
            if j < 0:
                raise ParseError("unterminated single quote")
            st["buf"].append(cmd[i + 1:j])
            st["has"] = True
            i = j + 1
        elif c == '"':
            j = i + 1
            while True:
                if j >= n:
                    raise ParseError("unterminated double quote")
                d = cmd[j]
                if d == "\\" and j + 1 < n:
                    e = cmd[j + 1]
                    st["buf"].append(e if e in '$"\\`' else "\\" + e)
                    j += 2
                    continue
                if d == '"':
                    break
                if d in "$`":
                    dirty.append("expansion")
                st["buf"].append(d)
                j += 1
            st["has"] = True
            i = j + 1
        elif c == "\\":
            if i + 1 >= n:
                raise ParseError("trailing backslash")
            st["buf"].append(cmd[i + 1])
            st["has"] = True
            i += 2
        elif c in "$`":
            dirty.append("expansion")
            st["buf"].append(c)
            st["has"] = True
            i += 1
        elif c in "()":
            flush()
            dirty.append("subshell/parenthesis")
            i += 1
        elif c == "#" and not st["has"]:
            dirty.append("comment")
            st["buf"].append(c)
            st["has"] = True
            i += 1
        elif c == ";":
            if cmd[i + 1:i + 2] == ";":
                raise ParseError("';;'")
            end_seg(";")
            i += 1
        elif c == "&":
            nx = cmd[i + 1:i + 2]
            if nx == "&":
                end_seg("&&")
                i += 2
            elif nx == ">":
                flush()
                op = "&>"
                i += 2
                if cmd[i:i + 1] == ">":
                    op = "&>>"
                    i += 1
                start_redir(op)
            else:
                end_seg("&")
                i += 1
        elif c == "|":
            nx = cmd[i + 1:i + 2]
            if nx == "|":
                end_seg("||")
                i += 2
            elif nx == "&":
                end_seg("|")
                i += 2
            else:
                end_seg("|")
                i += 1
        elif c in "<>":
            if st["has"] and "".join(st["buf"]).isdigit():
                reset()  # file descriptor prefix like 2>
            else:
                flush()
            op = c
            i += 1
            nx = cmd[i:i + 1]
            if c == ">":
                if nx == ">":
                    op = ">>"
                    i += 1
                elif nx == "|":
                    op = ">|"
                    i += 1
                elif nx == "&":
                    op = ">&"
                    i += 1
            else:
                dirty.append("input redirection")
                if nx == "<":
                    op = "<<"
                    i += 1
                    dirty.append("here-document")
                    if cmd[i:i + 1] in ("-", "<"):
                        i += 1
                elif nx == "&":
                    op = "<&"
                    i += 1
                elif nx == ">":
                    op = "<>"
                    i += 1
            start_redir(op)
        else:
            if c in "*?[":
                st["glob"] = True
            if c == "~" and not st["has"]:
                st["tilde"] = True
            st["buf"].append(c)
            st["has"] = True
            i += 1
    flush()
    if st["pending"] is not None:
        raise ParseError("redirection without target")
    trailing = None
    if not segs[-1].words and not segs[-1].redirs:
        if ops and ops[-1] == "&":
            ops.pop()
            segs.pop()
            trailing = "&"
        else:
            raise ParseError("empty command or trailing operator")
    return Parsed(segs, ops, dirty, trailing)


# ---------------------------------------------------------------------------
# Classifier
# ---------------------------------------------------------------------------

class Result:
    def __init__(self, cls, reasons):
        self.cls = cls
        self.reasons = reasons

    @property
    def reason(self):
        return "; ".join(self.reasons)

    def __repr__(self):
        return "Result(%s, %r)" % (self.cls, self.reasons)


FORBIDDEN_WORDS = (
    "flashit", "flashunlock", "flashlock", "fdisk", "mkqnx6fs", "mkdosfs",
    "dinit", "shutdown", "halt", "poweroff", "passwd", "shadow", "sshd",
    "dropbear", "uaputl.cfg", "identity.bin",
)
SENSITIVE_RE = re.compile("|".join([
    r"/dev/fs0", r"/dev/mnand", r"/dev/hd", r"/mnt/system", r"/mnt/efs-system",
    r"/mnt/efs-persist", r"\.ifs", r"ipod-drvr-iap2\.so", r"iap2\.cfg",
    r"lsd\.sh", r"eso/bin/apps/dio_manager", r"eso/bin/apps/gal",
    r"/mnt/persist/pmcp", r"/mnt/app/carplaymaps", r"/ramdisk/pmcp",
]))
SECRET_SUBSTR = ("key", "pass", "shadow", ".pem", "identity.bin", "uaputl.cfg")
FETCH_TOOLS = {"wget", "curl", "ftp", "ftpget", "tftp", "nc", "ncat", "netcat",
               "telnet", "scp", "ssh", "socat"}
EXEC_WORDS = {"sh", "ksh", "bash", "eval", "exec", "source", ".", "xargs"}
SYSDIRS = ("/bin", "/usr/bin", "/sbin", "/usr/sbin", "/proc/boot")
PIPE_OK = {"grep", "awk", "head", "tail", "wc", "sort"}
R_SIMPLE = {"ls", "pidin", "df", "uname", "which", "use", "id", "ps", "echo"}
R_NOARGS = {"date", "hostname", "env", "set", "mount"}
R_TOOLS = R_SIMPLE | R_NOARGS | {
    "cat", "sha256sum", "sha1sum", "cksum", "cmp", "find", "grep", "awk", "ifconfig",
    "netstat", "pfctl", "sloginfo", "route", "arp", "uaputl", "uaputl.exe",
    "sysctl", "head", "tail", "wc", "sort",
}
W_TOOLS = {"cp", "mv", "rm", "mkdir", "touch", "ln", "chmod", "dd", "tee"}


def _norm(p):
    q = posixpath.normpath(p)
    if q.startswith("//"):
        q = "/" + q.lstrip("/")
    return q


def in_v(p):
    if not p.startswith("/"):
        return False
    q = _norm(p)
    return (q == "/ramdisk/wlcp" or q.startswith("/ramdisk/wlcp/")
            or q.startswith("/tmp/wlcp") or q.startswith("/dev/shmem/wlcp"))


def secret_hit(text):
    t = text.lower()
    return any(s in t for s in SECRET_SUBSTR)


def sens_hit(text):
    t = text.lower()
    if SENSITIVE_RE.search(t):
        return True
    if t.startswith("/") and SENSITIVE_RE.search(_norm(t)):
        return True
    return False


def _split_opts(args):
    opts, ops, end = [], [], False
    for a in args:
        t = a.text
        if not end and t == "--":
            end = True
        elif not end and t.startswith("-") and len(t) > 1:
            opts.append(t)
        else:
            ops.append(t)
    return opts, ops


def _r_check(name, args, has_input):
    """Return (class, reason, skip-index-set) for a read-only candidate."""
    texts = [a.text for a in args]
    skip = set()
    if any(a.tilde for a in args) or (name != "ls" and any(a.glob for a in args)):
        return "P", "%s: unquoted glob or tilde in arguments" % name, skip
    opts, operands = _split_opts(args)
    if name in R_SIMPLE:
        return "R", "", skip
    if name in R_NOARGS:
        if texts:
            return "P", "%s with arguments" % name, skip
        return "R", "", skip
    if name == "cat":
        if (not operands and not has_input) or ("-" in operands and not has_input):
            return "P", "cat would read stdin", skip
        return "R", "", skip
    if name == "cmp":
        if len(operands) != 2 or any(not re.match(r"^-[ls]+$", o) for o in opts):
            return "P", "cmp form not understood", skip
        return "R", "", skip
    if name in ("sha256sum", "sha1sum", "cksum"):
        if not operands and not has_input:
            return "P", "%s needs a file" % name, skip
        return "R", "", skip
    if name == "find":
        bad = {"-exec", "-execdir", "-ok", "-okdir", "-delete", "-fprint",
               "-fprint0", "-fprintf", "-fls"}
        if any(t in bad for t in texts):
            return "P", "find with an action that executes or writes", skip
        return "R", "", skip
    if name == "grep":
        for o in opts:
            if re.match(r"^-[A-Za-z]*[rRd]", o) or o.startswith("--recursive") \
                    or o.startswith("--dereference-recursive") or o.startswith("--directories"):
                return "P", "grep recursion", skip
        nonopt = [i for i, a in enumerate(args)
                  if not (a.text.startswith("-") and len(a.text) > 1)]
        if "-e" in texts:
            skip.add(texts.index("-e") + 1)
            files = [i for i in nonopt if i not in skip]
        else:
            if nonopt:
                skip.add(nonopt[0])
            files = [i for i in nonopt if i not in skip]
        if not files and not has_input:
            return "P", "grep would read stdin", skip
        if not nonopt:
            return "P", "grep without a pattern", skip
        return "R", "", skip
    if name == "awk":
        prog_i = None
        i = 0
        while i < len(texts):
            t = texts[i]
            if t in ("-F", "-v"):
                skip.add(i + 1)
                i += 2
                continue
            if (t.startswith("-F") or t.startswith("-v")) and len(t) > 2:
                skip.add(i)
                i += 1
                continue
            if t == "--":
                i += 1
                continue
            if t.startswith("-") and len(t) > 1:
                return "P", "awk option %s" % t, skip
            if prog_i is None:
                prog_i = i
            i += 1
        if prog_i is None:
            return "P", "awk without a program", skip
        skip.add(prog_i)
        prog = texts[prog_i]
        stripped = prog.replace("||", "")
        low = prog.lower()
        if "system" in low or "getline" in low or "|" in stripped or ">" in prog \
                or "@" in prog or "/inet" in low or "close(" in low:
            return "P", "awk program may write, execute or read commands", skip
        files = [t for j, t in enumerate(texts) if j > prog_i and j not in skip
                 and not (t.startswith("-") and len(t) > 1)]
        if not files and not has_input:
            return "P", "awk would read stdin", skip
        return "R", "", skip
    if name in ("head", "tail", "wc", "sort"):
        if not operands and not has_input:
            return "P", "%s would read stdin" % name, skip
        for o in opts:
            if name == "tail" and re.match(r"^-[A-Za-z]*[fF]", o):
                return "P", "tail -f never returns", skip
            if name == "sort" and not re.match(r"^-[nrukbfdiV]+$", o):
                return "P", "sort option %s" % o, skip
            if name in ("head", "tail") and not re.match(r"^-(\d+|[nc]\d*|[qv]+)$", o):
                return "P", "%s option %s" % (name, o), skip
        return "R", "", skip
    if name == "sloginfo":
        if any(re.match(r"^-[A-Za-z]*[cCw]", o) for o in opts):
            return "P", "sloginfo option that clears or blocks", skip
        return "R", "", skip
    if name == "ifconfig":
        if texts == [] or texts == ["-a"] or (
                len(texts) == 1 and re.match(r"^[a-z]+[0-9]+$", texts[0])):
            return "R", "", skip
        return "P", "ifconfig other than listing", skip
    if name == "netstat":
        if any(re.match(r"^-[A-Za-z]*[zw]", o) for o in opts):
            return "P", "netstat option that resets or blocks", skip
        return "R", "", skip
    if name == "pfctl":
        i = 0
        noload = any(re.match(r"^-[A-Za-z]*n[A-Za-z]*$", t) for t in texts)
        while i < len(texts):
            t = texts[i]
            if t in ("-a", "-t") and i + 1 < len(texts) and re.match(r"^[A-Za-z0-9_./*-]+$", texts[i + 1]):
                i += 2
                continue
            if t == "-T" and i + 1 < len(texts) and texts[i + 1] == "show":
                i += 2
                continue
            if noload and re.match(r"^-[nv]*f$", t) and i + 1 < len(texts):
                i += 2
                continue
            if noload and re.match(r"^-[nv]+$", t):
                i += 1
                continue
            if t == "-s":
                if i + 1 >= len(texts) or not re.match(r"^[a-z]+$", texts[i + 1]):
                    return "P", "pfctl -s without a plain word", skip
                i += 2
                continue
            if re.match(r"^-s[A-Za-z]+$", t) or re.match(r"^-v+$", t):
                i += 1
                continue
            return "P", "pfctl argument %s is not a -s query" % t, skip
        if not texts:
            return "P", "pfctl without arguments", skip
        return "R", "", skip
    if name == "route":
        ok = (texts == ["show"] or texts == ["-n", "show"]
              or (len(texts) == 2 and texts[0] == "get" and not texts[1].startswith("-"))
              or (len(texts) == 3 and texts[:2] == ["-n", "get"]
                  and not texts[2].startswith("-")))
        return ("R", "", skip) if ok else ("P", "route other than show/get", skip)
    if name == "arp":
        ok = texts in (["-an"], ["-a"], ["-na"], ["-n", "-a"], ["-a", "-n"])
        return ("R", "", skip) if ok else ("P", "arp other than -an", skip)
    if name == "sysctl":
        if any("=" in t for t in texts) or any(re.match(r"^-[A-Za-z]*[wfp]", o) for o in opts):
            return "P", "sysctl that sets", skip
        return "R", "", skip
    if name in ("uaputl", "uaputl.exe"):
        t = list(texts)
        if len(t) >= 2 and t[0] == "-i" and re.match(r"^[a-z]+[0-9]+$", t[1]):
            t = t[2:]
        if len(t) != 1:
            return "P", "uaputl needs exactly one getter and no value", skip
        g = t[0]
        if not re.match(r"^(sys_cfg_[a-z0-9_]+|sta_list|bss_status)$", g):
            return "P", "uaputl command %s is not an allowed getter" % g, skip
        if re.search(r"restore|reset|default|start|stop|reboot|deauth|set|write|"
                     r"save|load|apply|config", g):
            return "P", "uaputl command %s may change state" % g, skip
        return "R", "", skip
    return "P", "unknown read-only tool %s" % name, skip


def _w_check(name, args):
    if any(a.glob or a.tilde for a in args):
        return "P", "%s: unquoted glob or tilde" % name
    texts = [a.text for a in args]
    opts, ops = _split_opts(args)

    def allv(paths):
        bad = [p for p in paths if not in_v(p)]
        return ("V", "") if not bad else ("P", "%s writes outside wlcp dirs: %s" % (name, bad[0]))

    def optok(rx):
        return all(re.match(rx, o) for o in opts)

    if name == "cp":
        if not optok(r"^-[rRpfaivn]+$") or len(ops) < 2:
            return "P", "cp form not understood"
        return allv([ops[-1]])
    if name == "mv":
        if not optok(r"^-[fiv]+$") or len(ops) < 2:
            return "P", "mv form not understood"
        return allv(ops)
    if name == "rm":
        if not optok(r"^-[rRfiv]+$") or not ops:
            return "P", "rm form not understood"
        return allv(ops)
    if name == "mkdir":
        if not optok(r"^-p$") or not ops:
            return "P", "mkdir form not understood"
        return allv(ops)
    if name == "touch":
        if not optok(r"^-c$") or not ops:
            return "P", "touch form not understood"
        return allv(ops)
    if name == "ln":
        if not optok(r"^-[sfv]+$") or len(ops) < 2:
            return "P", "ln form not understood"
        return allv(ops)
    if name == "chmod":
        if not optok(r"^-R$") or len(ops) < 2:
            return "P", "chmod form not understood"
        if not re.match(r"^([0-7]{3}|[ugoa]*[-+=][rwxX]+)$", ops[0]):
            return "P", "chmod mode not plain"
        return allv(ops[1:])
    if name == "tee":
        if not optok(r"^-a$") or not ops:
            return "P", "tee form not understood"
        return allv(ops)
    if name == "dd":
        outs = []
        for t in texts:
            m = re.match(r"^(if|of|bs|count|skip|seek|conv|ibs|obs|status)=(.*)$", t)
            if not m:
                return "P", "dd operand not understood"
            if m.group(1) == "of" and m.group(2) != "/dev/null":
                outs.append(m.group(2))
        return allv(outs)
    return "P", "unknown writer"


def seg_class(seg, expect):
    """Classify one segment.  Returns (cls, reasons, sensitive_hit).
    The caller supplies has_input via seg.has_input."""
    words = list(seg.words)
    reasons = []
    env = False
    while words and re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0].text):
        env = True
        words.pop(0)
    on_prefix = False
    while words and words[0].text == "on":
        if (len(words) >= 4 and words[1].text == "-f"
                and words[2].text in ("mmx", "rcc")):
            words = words[3:]
            on_prefix = True
        else:
            words = []
            reasons.append("'on' form not understood")
            break
    texts = [w.text for w in words] + [t.text for _, t in seg.redirs if t is not None]
    sens = any(sens_hit(t) for t in texts)
    cls = "R"
    if env:
        cls = "P"
        reasons.append("environment assignment prefix")
    # redirections
    for op, t in seg.redirs:
        if op in ("<", "<<", "<&", "<>"):
            cls = _max(cls, "P")
            reasons.append("input redirection")
            continue
        if t is None:
            cls = _max(cls, "P")
            continue
        tx = t.text
        if op == ">&" and (tx.isdigit() or tx == "-"):
            continue
        if t.glob or t.tilde:
            cls = _max(cls, "P")
            reasons.append("redirect target with glob/tilde")
        elif tx == "/dev/null":
            continue
        elif in_v(tx):
            cls = _max(cls, "V")
        else:
            cls = _max(cls, "P")
            reasons.append("redirect target outside wlcp dirs: " + tx)
        if secret_hit(tx):
            cls = "F"
            reasons.append("secret-like redirect target")
    if not words:
        return _max(cls, "P"), reasons + ["no command"], sens
    prog_w = words[0]
    prog = prog_w.text
    args = words[1:]
    start_prog = False
    if prog_w.glob or prog_w.tilde:
        return _max(cls, "P"), reasons + ["program with glob/tilde"], sens
    if "/" in prog:
        if not prog.startswith("/"):
            return _max(cls, "P"), reasons + ["relative program path"], sens
        np = _norm(prog)
        if in_v(np):
            start_prog = True
        elif (posixpath.dirname(np) in SYSDIRS
              or (np.startswith("/net/rcc/") and posixpath.dirname(np[8:]) in SYSDIRS)):
            prog = posixpath.basename(np)
        else:
            return _max(cls, "P"), reasons + ["program path not recognised"], sens
    skip = set()
    ccls, why = "P", "unrecognised command %s" % prog
    if start_prog:
        ccls, why = "V", ""
    elif prog == "reboot":
        if args:
            ccls, why = "F", "reboot with arguments"
        else:
            ccls, why = "P", "reboot"
    elif prog in R_TOOLS:
        ccls, why, skip = _r_check(prog, args, getattr(seg, "has_input", False))
        # tools that are R but stand after a pipe and are not listed
        if (ccls == "R" and getattr(seg, "after_pipe", False)
                and prog not in PIPE_OK):
            ccls, why = "V", "%s after a pipe" % prog
    elif prog in W_TOOLS:
        ccls, why = _w_check(prog, args)
    elif prog == "slay":
        names, ok = [], True
        i = 0
        t = [a.text for a in args]
        while i < len(t):
            if t[i] == "-s":
                i += 2
                continue
            if re.match(r"^-(f|Q|q|[0-9]{1,2}|[A-Z]{3,7})$", t[i]):
                i += 1
                continue
            if t[i].startswith("-"):
                ok = False
                break
            names.append(t[i])
            i += 1
        if any(a.glob or a.tilde for a in args):
            ok = False
        if ok and names and all(re.match(r"^wlcp[A-Za-z0-9._-]*$", n) for n in names):
            ccls, why = "V", ""
        else:
            ccls, why = "P", "slay of other than wlcp* process names"
    elif prog == "kill":
        t = [a.text for a in args]
        i = 0
        if t and re.match(r"^-([0-9]{1,2}|[A-Z]{3,7})$", t[0]):
            i = 1
        elif len(t) >= 2 and t[0] == "-s":
            i = 2
        pids = t[i:]
        if (pids and all(re.match(r"^[0-9]{1,7}$", p) and int(p) > 1 for p in pids)
                and re.search(r"wlcp[A-Za-z0-9._-]*", expect or "")
                and not any(a.glob or a.tilde for a in args)):
            ccls, why = "V", ""
        else:
            ccls, why = "P", "kill needs numeric pids and --expect naming a wlcp process"
    if why:
        reasons.append(why)
    cls = _max(cls, ccls)
    # secrets
    if prog != "echo" and not start_prog:
        for idx, a in enumerate(args):
            if idx in skip:
                continue
            if secret_hit(a.text):
                cls = "F"
                reasons.append("argument looks like a secret: " + a.text)
                break
    return cls, reasons, sens


def _views(cmd, parsed):
    v1 = cmd.lower()
    v2 = re.sub(r"['\"\\]", "", cmd).lower()
    v3 = ""
    if parsed is not None:
        parts = []
        for s in parsed.segs:
            parts += [w.text for w in s.words]
            parts += [t.text for _, t in s.redirs if t is not None]
        v3 = " ".join(parts).lower()
    return v1, v2, v3


def classify(cmd, expect=""):
    reasons = []
    if re.search(r"[^\x20-\x7e\t]", cmd):
        return Result("F", ["control or non-ASCII character in command"])
    try:
        parsed = parse(cmd)
        perr = None
    except ParseError as e:
        parsed = None
        perr = str(e)
    views = _views(cmd, parsed)
    for v in views:
        for wd in FORBIDDEN_WORDS:
            if wd in v:
                return Result("F", ["forbidden word: " + wd])
        if re.search(r"(?<![\w/.-])reboot\s+[-\w]", v):
            return Result("F", ["reboot with arguments"])
    if parsed is None:
        v2 = views[1]
        if re.search(r"(?<![\w-])(%s)(?![\w-])" % "|".join(FETCH_TOOLS), v2) and \
                re.search(r"[|;&`$]|\b(sh|ksh|bash|eval|exec)\b", v2):
            return Result("F", ["fetch-and-execute"])
        if any(SENSITIVE_RE.search(v) for v in views):
            return Result("F", ["unparseable command mentions protected area"])
        return Result("P", ["cannot parse: " + perr])
    # fetch and execute
    words_all = [w.text for s in parsed.segs for w in s.words]
    fetch = any(posixpath.basename(w) in FETCH_TOOLS for w in words_all)
    execi = (len(parsed.segs) > 1 or parsed.dirty
             or any(w in EXEC_WORDS for w in words_all))
    if fetch and execi:
        return Result("F", ["fetch-and-execute pattern"])
    overall = "R"
    for i, seg in enumerate(parsed.segs):
        seg.after_pipe = i > 0 and parsed.ops[i - 1] == "|"
        seg.has_input = seg.after_pipe
        c, rs, sens = seg_class(seg, expect)
        if sens and c != "R":
            return Result("F", rs + ["touches a protected system area or pinned file"])
        overall = _max(overall, c)
        reasons += rs
    if parsed.dirty:
        if any(SENSITIVE_RE.search(v) for v in views):
            return Result("F", ["expansion/subshell near a protected path"])
        overall = _max(overall, "P")
        reasons.append("shell expansion or subshell: " + ",".join(sorted(set(parsed.dirty))))
    if parsed.trailing == "&" or "&" in parsed.ops:
        overall = _max(overall, "P")
        reasons.append("background execution")
    if any(o != "|" for o in parsed.ops):
        overall = _max(overall, "V")
        reasons.append("compound command")
    if overall == "F":
        return Result("F", reasons)
    default = {"R": "single read-only command", "V": "writes only under volatile wlcp dirs"}
    return Result(overall, [r for r in reasons if r] or [default.get(overall, "")])


def classify_cls(cmd, expect=""):
    return classify(cmd, expect).cls


# Class P needs the owner only when the change is "hard": the supervisor says
# so (severity) or the command has one of these features, which force it.
PROJECT_PERSIST = ("/mnt/persist/wlcp", "/mnt/app/wlcp")
VOLATILE_ROOTS = ("/ramdisk", "/tmp", "/dev/shmem")
HARD_PROGS = {"reboot", "mount", "umount", "uaputl"}


def _persistent_outside(p):
    if not p.startswith("/"):
        return True
    q = _norm(p)
    if q == "/dev/null":
        return False
    for r in VOLATILE_ROOTS + PROJECT_PERSIST:
        if q == r or q.startswith(r + "/"):
            return False
    return True


def hard_floor(cmd):
    """Reasons that make a class P request hard whatever the supervisor says."""
    try:
        parsed = parse(cmd)
    except ParseError:
        return []
    out = []
    for seg in parsed.segs:
        for op, t in seg.redirs:
            if t is None or op in ("<", "<<", "<&") or (op == ">&" and (t.text.isdigit() or t.text == "-")):
                continue
            if _persistent_outside(t.text):
                out.append("persistent write outside project dirs: " + t.text)
        words = [w.text for w in seg.words]
        while words and re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]):
            words.pop(0)
        while len(words) >= 3 and words[0] == "on" and words[1] == "-f":
            words = words[3:]
        if not words:
            continue
        prog = posixpath.basename(words[0])
        args = words[1:]
        if prog in HARD_PROGS and (args or prog == "reboot"):
            out.append("%s changes the unit itself" % prog)
        if prog in W_TOOLS:
            ops = [a for a in args if not a.startswith("-")]
            if prog == "dd":
                ops = [a[3:] for a in args if a.startswith("of=")]
            elif prog == "cp":
                ops = ops[-1:]
            elif prog == "chmod":
                ops = ops[1:]
            for o in ops:
                if _persistent_outside(o):
                    out.append("%s writes persistently outside project dirs: %s" % (prog, o))
    return out


# ---------------------------------------------------------------------------
# Request validation
# ---------------------------------------------------------------------------

def validate_command(cmd):
    """Raise ValueError when the command line cannot even be requested."""
    if not isinstance(cmd, str) or not cmd.strip():
        raise ValueError("empty command")
    if len(cmd) > MAX_CMD:
        raise ValueError("command longer than %d characters" % MAX_CMD)
    if "\n" in cmd or "\r" in cmd:
        raise ValueError("multi-line commands are refused: one request, one line")
    if re.search(r"[^\x20-\x7e\t]", cmd):
        raise ValueError("control or non-ASCII characters are refused")
    try:
        parse(cmd)
    except ParseError as e:
        raise ValueError("command does not parse cleanly: %s" % e)


def wire_command(cmd, nonce):
    p = parse(cmd)
    marker = "echo wlcp-done-%s-$?" % nonce
    if p.trailing == "&":
        return cmd.rstrip() + " " + marker
    return cmd.rstrip() + "; " + marker


# ---------------------------------------------------------------------------
# State directory, journal, requests
# ---------------------------------------------------------------------------

class StateError(RuntimeError):
    pass


def iso(t=None):
    return datetime.datetime.fromtimestamp(
        time.time() if t is None else t, datetime.timezone.utc
    ).strftime("%Y-%m-%dT%H:%M:%SZ")


def _inside_git(path):
    p = os.path.realpath(path)
    while True:
        if os.path.exists(os.path.join(p, ".git")):
            return True
        q = os.path.dirname(p)
        if q == p:
            return False
        p = q


class Store:
    def __init__(self, path=None):
        path = path or os.environ.get(STATE_ENV) or os.path.expanduser("~/.wlcp-radio")
        self.dir = os.path.abspath(path)
        self.req_dir = os.path.join(self.dir, "requests")
        self.tx_dir = os.path.join(self.dir, "transcripts")
        self.sock = os.path.join(self.dir, "sock")
        self.journal_path = os.path.join(self.dir, "journal.jsonl")

    def ensure(self):
        os.umask(0o077)
        if _inside_git(os.path.dirname(self.dir) if not os.path.exists(self.dir) else self.dir):
            raise StateError("state directory must not be inside a git work tree")
        for d in (self.dir, self.req_dir, self.tx_dir):
            os.makedirs(d, mode=0o700, exist_ok=True)
            os.chmod(d, 0o700)
        st = os.stat(self.dir)
        if st.st_uid != os.getuid():
            raise StateError("state directory not owned by current user")

    # -- journal --
    def _read_locked(self, fd):
        size = os.fstat(fd).st_size
        data = b""
        while len(data) < size:
            chunk = os.pread(fd, size - len(data), len(data))
            if not chunk:
                break
            data += chunk
        return data

    @staticmethod
    def _verify(data):
        """Return (events, last_hash, error-or-None)."""
        prev = "0" * 64
        events = []
        for n, line in enumerate(data.split(b"\n")):
            if not line:
                continue
            try:
                ev = json.loads(line.decode("utf-8"))
            except ValueError:
                return events, prev, "line %d is not JSON" % (n + 1)
            if ev.get("prev") != prev:
                return events, prev, "hash chain broken at line %d" % (n + 1)
            events.append(ev)
            prev = hashlib.sha256(line).hexdigest()
        return events, prev, None

    def events(self):
        if not os.path.exists(self.journal_path):
            return []
        fd = os.open(self.journal_path, os.O_RDONLY)
        try:
            fcntl.flock(fd, fcntl.LOCK_SH)
            data = self._read_locked(fd)
        finally:
            os.close(fd)
        ev, _, _err = self._verify(data)
        return ev

    def verify_chain(self):
        if not os.path.exists(self.journal_path):
            return None
        fd = os.open(self.journal_path, os.O_RDONLY)
        try:
            fcntl.flock(fd, fcntl.LOCK_SH)
            data = self._read_locked(fd)
        finally:
            os.close(fd)
        return self._verify(data)[2]

    def append(self, ev, **fields):
        self.ensure()
        fd = os.open(self.journal_path, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            data = self._read_locked(fd)
            events, prev, err = self._verify(data)
            if err:
                raise StateError("journal integrity failure: " + err)
            entry = {"seq": len(events) + 1, "t": round(fields.pop("t", time.time()), 3),
                     "ev": ev}
            entry["ts"] = iso(entry["t"])
            entry.update(fields)
            entry["prev"] = prev
            line = json.dumps(entry, sort_keys=True, separators=(",", ":")).encode("utf-8")
            os.write(fd, line + b"\n")
            return entry
        finally:
            os.close(fd)

    # -- requests --
    def req_path(self, rid):
        if not ID_RE.match(rid):
            raise StateError("bad request id")
        return os.path.join(self.req_dir, rid + ".json")

    def load_request(self, rid):
        try:
            with open(self.req_path(rid), "r", encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None


CORE = ("cmd", "sha256", "cls", "purpose", "rollback", "expect", "timeout",
        "allow_interrupt")


def create_request(store, cmd, purpose, rollback="", expect="", timeout=30,
                   allow_interrupt=False, now=None):
    store.ensure()
    try:
        validate_command(cmd)
    except ValueError as e:
        store.append("request-refused", reason=str(e), cmd=cmd[:MAX_CMD])
        raise
    if len(purpose.strip()) < 10:
        raise ValueError("--purpose is mandatory (at least 10 characters)")
    if not 1 <= int(timeout) <= 300:
        raise ValueError("--timeout must be 1..300 seconds")
    res = classify(cmd, expect)
    t = time.time() if now is None else now
    for _ in range(20):
        rid = secrets.token_hex(4)
        if not os.path.exists(store.req_path(rid)):
            break
    sha = hashlib.sha256(cmd.encode("utf-8")).hexdigest()
    req = {"id": rid, "cmd": cmd, "sha256": sha, "cls": res.cls,
           "class_reasons": res.reasons, "purpose": purpose, "rollback": rollback,
           "expect": expect, "timeout": int(timeout),
           "allow_interrupt": bool(allow_interrupt), "created": iso(t), "t": t}
    store.append("request", id=rid, t=t, **{k: req[k] for k in CORE},
                 class_reasons=res.reasons)
    fd = os.open(store.req_path(rid), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(req, f, indent=1, sort_keys=True)
    if res.cls == "R":
        store.append("approval", id=rid, t=t, by="policy", verdict="approve",
                     reason="read-only class approved by policy", sha256=sha)
    return req


class Eval:
    def __init__(self, state, req, eff, reasons, verdicts):
        self.state = state
        self.req = req
        self.eff = eff
        self.reasons = reasons
        self.verdicts = verdicts

    @property
    def runnable(self):
        return self.state == "approved"


REQUIRED = {"R": ["policy"], "V": ["supervisor"], "P": ["supervisor", "owner"]}


def evaluate(store, rid, now=None):
    now = time.time() if now is None else now
    req = store.load_request(rid)
    if req is None:
        return Eval("missing", None, "F", ["no such request"], {})
    evs = [e for e in store.events() if e.get("id") == rid]
    req_ev = next((e for e in evs if e["ev"] == "request"), None)
    reasons = []
    if req_ev is None:
        return Eval("tampered", req, "F", ["request not in journal"], {})
    for k in CORE:
        if req.get(k) != req_ev.get(k):
            return Eval("tampered", req, "F", ["request file differs from journal in " + k], {})
    if hashlib.sha256(str(req.get("cmd", "")).encode("utf-8")).hexdigest() != req.get("sha256"):
        return Eval("tampered", req, "F", ["command does not match its sha256"], {})
    recomputed = classify(req["cmd"], req.get("expect", "")).cls
    stored = req_ev.get("cls", "P")
    if stored not in ORDER:
        stored = "P"
    eff = _max(stored, recomputed)
    if recomputed != stored:
        reasons.append("class recomputed as %s (stored %s): stricter applies" % (recomputed, stored))
    verdicts = {}
    for e in evs:
        if e["ev"] != "approval":
            continue
        if e.get("sha256") != req["sha256"]:
            return Eval("tampered", req, eff, ["approval bound to a different hash"], {})
        by = e.get("by")
        if by in ("policy", "supervisor", "owner") and by not in verdicts:
            verdicts[by] = e
    if eff == "F":
        return Eval("forbidden", req, eff, reasons + ["forbidden class can never run"], verdicts)
    if any(e["ev"] == "run-start" for e in evs):
        return Eval("used", req, eff, reasons + ["already run (single use)"], verdicts)
    if any(v.get("verdict") == "reject" for v in verdicts.values()):
        return Eval("rejected", req, eff, reasons + ["rejected (final)"], verdicts)
    missing, expired = [], False
    needed = list(REQUIRED[eff])
    if eff == "P":
        floor = hard_floor(req["cmd"])
        sv = verdicts.get("supervisor")
        sev = sv.get("severity") if sv else None
        if floor:
            reasons.append("hard by rule: " + "; ".join(floor))
        elif sv is not None and sev == "moderate":
            needed.remove("owner")
            reasons.append("supervisor rated moderate: owner approval not needed")
    for r in needed:
        v = verdicts.get(r)
        if v is None or v.get("verdict") != "approve":
            missing.append(r)
        elif now - v["t"] > APPROVAL_TTL:
            expired = True
    if expired:
        return Eval("expired", req, eff, reasons + ["an approval is older than %d s" % APPROVAL_TTL], verdicts)
    if missing:
        return Eval("awaiting-" + missing[0], req, eff, reasons, verdicts)
    return Eval("approved", req, eff, reasons, verdicts)


def record_verdict(store, rid, by, verdict, reason, reviewer=None, sha_prefix=None,
                   now=None, extra=None, severity=None):
    if by not in ("supervisor", "owner"):
        raise ValueError("only supervisor or owner verdicts can be recorded")
    if verdict not in ("approve", "reject"):
        raise ValueError("verdict must be approve or reject")
    reason = (reason or "").strip()
    if len(reason) < (20 if by == "supervisor" else 5):
        raise ValueError("reason too short (supervisor: at least 20 characters)")
    if reviewer is not None and not re.match(r"^[A-Za-z0-9 ._@-]{1,40}$", reviewer):
        raise ValueError("bad reviewer name")
    ev = evaluate(store, rid, now)
    if ev.state in ("missing", "tampered", "forbidden", "used", "rejected", "expired"):
        raise ValueError("cannot record a verdict: request is %s (%s)" %
                         (ev.state, "; ".join(ev.reasons)))
    if ev.eff == "R":
        raise ValueError("class R is approved by policy; no verdict needed")
    if by in ev.verdicts:
        raise ValueError("%s has already given a verdict on this request" % by)
    if by == "owner" and ev.eff != "P":
        raise ValueError("owner approval is only for class P")
    if severity is not None:
        if severity not in ("moderate", "hard"):
            raise ValueError("severity must be moderate or hard")
        if by != "supervisor" or verdict != "approve" or ev.eff != "P":
            raise ValueError("severity is given only with a supervisor approval of class P")
    if verdict == "approve":
        want = "awaiting-" + by
        if ev.state != want:
            raise ValueError("request is %s; %s approval is not due" % (ev.state, by))
    sha = ev.req["sha256"]
    if sha_prefix and not sha.startswith(sha_prefix.lower()):
        raise ValueError("--sha256 prefix does not match the request")
    fields = dict(extra or {})
    if severity is not None:
        fields["severity"] = severity
    if reviewer:
        fields["reviewer"] = reviewer
    return store.append("approval", id=rid, t=time.time() if now is None else now,
                        by=by, verdict=verdict, reason=reason, sha256=sha, **fields)


# ---------------------------------------------------------------------------
# Telnet
# ---------------------------------------------------------------------------

IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240


class ConnLost(Exception):
    pass


class TelnetConn:
    def __init__(self, sock):
        self.s = sock
        self.state = "data"
        self.opt_cmd = 0
        self.prev_cr = False
        self.dec = codecs.getincrementaldecoder("utf-8")("replace")
        self.log = None  # Transcript, set after login
        self.sent = 0
        self.received = 0

    def send_raw(self, data):
        self.s.sendall(data)

    def send_line(self, text):
        data = text.encode("ascii").replace(b"\xff", b"\xff\xff") + b"\r\n"
        self.sent += len(data)
        if self.log:
            self.log.write("TX", text)
        self.send_raw(data)

    def send_byte(self, b):
        self.sent += 1
        if self.log:
            self.log.write("TX", "<0x%02x>" % b[0])
        self.send_raw(b)

    def _process(self, data):
        out = bytearray()
        for b in data:
            st = self.state
            if st == "data":
                if b == IAC:
                    self.state = "iac"
                elif b == 0 and self.prev_cr:
                    self.prev_cr = False
                else:
                    self.prev_cr = b == 13
                    out.append(b)
            elif st == "iac":
                if b in (WILL, WONT, DO, DONT):
                    self.opt_cmd = b
                    self.state = "opt"
                elif b == SB:
                    self.state = "sb"
                elif b == IAC:
                    out.append(255)
                    self.state = "data"
                else:
                    self.state = "data"
            elif st == "opt":
                if self.opt_cmd == WILL:
                    self.send_raw(bytes([IAC, DONT, b]))
                elif self.opt_cmd == DO:
                    self.send_raw(bytes([IAC, WONT, b]))
                self.state = "data"
            elif st == "sb":
                if b == IAC:
                    self.state = "sb_iac"
            elif st == "sb_iac":
                self.state = "data" if b == SE else "sb"
        return self.dec.decode(bytes(out))

    def read(self, timeout):
        r, _, _ = select.select([self.s], [], [], timeout)
        if not r:
            return ""
        try:
            d = self.s.recv(4096)
        except OSError:
            d = b""
        if not d:
            raise ConnLost()
        self.received += len(d)
        text = self._process(d)
        if text and self.log:
            self.log.write("RX", text)
        return text

    def read_until(self, rx, timeout):
        """Read until regex matches the accumulated text; return it or None."""
        buf = ""
        end = time.time() + timeout
        pat = re.compile(rx)
        while time.time() < end:
            buf += self.read(min(0.3, max(0.0, end - time.time())))
            if pat.search(buf):
                return buf
        return None

    def quiet(self, quiet_for, maxwait):
        buf = ""
        end = time.time() + maxwait
        last = time.time()
        while time.time() < end and time.time() - last < quiet_for:
            d = self.read(0.1)
            if d:
                buf += d
                last = time.time()
        return buf


class Transcript:
    def __init__(self, path):
        self.path = path
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        self.f = os.fdopen(fd, "ab")
        self.size = os.fstat(fd).st_size

    def write(self, direction, text):
        text = text.replace("\r\n", "\n").replace("\r", "")
        lines = text.split("\n")
        if lines and lines[-1] == "" and len(lines) > 1:
            lines.pop()
        for ln in lines:
            ln = re.sub(r"[^\x20-\x7e\t]", lambda m: "\\x%02x" % ord(m.group(0))
                        if ord(m.group(0)) < 256 else "\\u%04x" % ord(m.group(0)), ln)
            rec = ("%s %s %s\n" % (iso(), direction, ln)).encode("ascii")
            self.f.write(rec)
            self.size += len(rec)
        self.f.flush()

    def note(self, text):
        self.write("--", text)

    def close(self):
        self.f.close()


class LoginError(Exception):
    pass


def telnet_login(conn, user, password):
    if conn.read_until(r"(?i)login:\s*$", 20) is None:
        raise LoginError("no login prompt")
    conn.send_line(user)
    if conn.read_until(r"(?i)password:\s*$", 15) is None:
        raise LoginError("no password prompt")
    conn.send_line(password)
    after = conn.quiet(0.7, 10)
    if re.search(r"(?i)incorrect|denied|failed|login:\s*$", after):
        raise LoginError("login refused by the unit")
    conn.send_line("echo wlcp-ready-$$")
    got = conn.read_until(r"wlcp-ready-\d+", 15)
    if got is None:
        raise LoginError("no shell prompt marker after login")
    conn.quiet(0.4, 3)


WIFI_HOST, WIFI_PORT = "10.173.189.1", 49152
TRANSPORT_ENV = "WLCP_RADIOCTL_TEST_TRANSPORT"


def validate_target(host, port):
    """Return the transport name ('cable' or 'wifi') or raise ValueError."""
    try:
        ip = ipaddress.ip_address(host)
    except ValueError:
        raise ValueError("host must be an IP address literal")
    if test_mode() and str(ip) == "127.0.0.1":
        return "wifi" if os.environ.get(TRANSPORT_ENV) == "wifi" else "cable"
    if str(ip) == WIFI_HOST:
        if port != WIFI_PORT:
            raise ValueError("the wifi transport uses port %d only" % WIFI_PORT)
        return "wifi"
    if ip not in ipaddress.ip_network("172.16.250.0/24"):
        raise ValueError("host must be inside 172.16.250.0/24 (cable) or %s (wifi)" % WIFI_HOST)
    if port not in (23, 123):
        raise ValueError("port must be 23 or 123")
    return "cable"


# ---------------------------------------------------------------------------
# Session (daemon side)
# ---------------------------------------------------------------------------

class Session:
    def __init__(self, conn, store, transcript, info):
        self.conn = conn
        self.store = store
        self.tx = transcript
        self.info = info
        self.pending = None  # nonce of a command that timed out
        self.stale = ""
        self.runs = 0
        self.since = time.time()

    def drain(self):
        while True:
            d = self.conn.read(0.05)
            if not d:
                break
            self.stale = (self.stale + d)[-20000:]

    def clear_pending_if_returned(self):
        if self.pending is None:
            return True
        self.drain()
        if re.search(r"wlcp-done-%s-\d+" % self.pending, self.stale):
            self.pending = None
            self.stale = ""
            return True
        return False

    def run_command(self, cmd, timeout, allow_interrupt):
        self.drain()
        nonce = secrets.token_hex(4)
        wire = wire_command(cmd, nonce)
        sent0, recv0 = self.conn.sent, self.conn.received
        t0 = time.time()
        self.conn.send_line(wire)
        pat = re.compile(r"wlcp-done-%s-(\d+)" % nonce)
        echo_marker = "wlcp-done-%s-$?" % nonce
        buf = ""
        status, code, interrupted = None, None, False
        end = t0 + timeout
        while status is None:
            now = time.time()
            if now >= end:
                if allow_interrupt and not interrupted:
                    self.conn.send_byte(b"\x03")
                    interrupted = True
                    end = now + 5
                    continue
                status = "interrupt-failed" if interrupted else "timeout"
                break
            buf += self.conn.read(min(0.3, end - now))
            buf = buf.replace("\r\n", "\n")
            m = pat.search(buf)
            if m:
                status = "done" if not interrupted else "interrupted"
                code = int(m.group(1))
                out = buf[:m.start()]
                break
        if status in ("timeout", "interrupt-failed"):
            out = buf
            self.pending = nonce
        k = out.find(echo_marker)
        if k >= 0:
            nl = out.find("\n", k)
            out = out[nl + 1:] if nl >= 0 else ""
        out = out.replace("\r", "")
        if status not in ("timeout", "interrupt-failed"):
            self.conn.quiet(0.2, 1.5)
        self.runs += 1
        return {"status": status, "exit": code, "output": out,
                "bytes_sent": self.conn.sent - sent0,
                "bytes_received": self.conn.received - recv0,
                "seconds": round(time.time() - t0, 2)}


def daemon_run(store, sess, rid):
    err = store.verify_chain()
    if err:
        return {"ok": False, "status": "refused", "msg": "journal integrity failure: " + err}
    ev = evaluate(store, rid)
    if ev.runnable and sess.info["transport"] == "wifi" and ev.eff != "R":
        msg = "changes go through the cable connection or the SD card (wifi session runs class R only)"
        store.append("run-refused", id=rid, state="wifi-read-only", reasons=[msg],
                     transport="wifi", cls=ev.eff)
        return {"ok": False, "status": "refused", "msg": "request %s is class %s: %s" % (rid, ev.eff, msg)}
    if not ev.runnable:
        store.append("run-refused", id=rid, state=ev.state, reasons=ev.reasons,
                     transport=sess.info["transport"])
        return {"ok": False, "status": "refused",
                "msg": "request %s is %s: %s" % (rid, ev.state, "; ".join(ev.reasons) or "approvals missing")}
    if not sess.clear_pending_if_returned():
        store.append("run-refused", id=rid, state="session-busy",
                     reasons=["a previous command timed out and has not returned"])
        return {"ok": False, "status": "refused",
                "msg": "a previous command timed out and has not returned; "
                       "nothing further is sent until it does (owner must intervene)"}
    req = ev.req
    store.append("run-start", id=rid, sha256=req["sha256"], cls=ev.eff,
                 transport=sess.info["transport"],
                 transcript=os.path.basename(sess.tx.path), tx_start=sess.tx.size)
    sess.tx.note("run %s class %s: %s" % (rid, ev.eff, req["cmd"]))
    try:
        res = sess.run_command(req["cmd"], req["timeout"], req.get("allow_interrupt", False))
    except (ConnLost, OSError):
        store.append("run-end", id=rid, status="connection-lost", exit=None,
                     transport=sess.info["transport"],
                     tx_end=sess.tx.size, transcript=os.path.basename(sess.tx.path))
        return {"ok": False, "status": "connection-lost", "msg": "connection to the unit was lost",
                "fatal": True}
    sess.tx.note("run %s end status=%s exit=%s" % (rid, res["status"], res["exit"]))
    store.append("run-end", id=rid, status=res["status"], exit=res["exit"],
                 transport=sess.info["transport"],
                 bytes_sent=res["bytes_sent"], bytes_received=res["bytes_received"],
                 output_chars=len(res["output"]), seconds=res["seconds"],
                 transcript=os.path.basename(sess.tx.path), tx_start=None,
                 tx_end=sess.tx.size)
    res.update({"ok": res["status"] == "done", "msg": ""})
    return res


def serve(store, sess):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(store.sock)
    os.chmod(store.sock, 0o600)
    srv.listen(1)
    srv.settimeout(0.5)
    stop = {"v": False, "why": "close"}

    def onsig(signum, frame):
        stop["v"] = True
        stop["why"] = "signal %d" % signum

    signal.signal(signal.SIGTERM, onsig)
    signal.signal(signal.SIGHUP, onsig)
    try:
        while not stop["v"]:
            try:
                c, _ = srv.accept()
            except socket.timeout:
                continue
            except KeyboardInterrupt:
                stop["v"] = True
                stop["why"] = "interrupt"
                break
            try:
                c.settimeout(5)
                line = b""
                while b"\n" not in line and len(line) < 64:
                    d = c.recv(64)
                    if not d:
                        break
                    line += d
                text = line.decode("ascii", "replace").strip()
                c.settimeout(None)
                m = re.match(r"^run ([0-9a-f]{8})$", text)
                if m:
                    resp = daemon_run(store, sess, m.group(1))
                    if resp.get("fatal"):
                        stop["v"], stop["why"] = True, "connection-lost"
                elif text == "status":
                    resp = {"ok": True, "status": "open", "host": sess.info["host"], "transport": sess.info["transport"],
                            "port": sess.info["port"], "user": sess.info["user"],
                            "since": iso(sess.since), "runs": sess.runs,
                            "busy": sess.pending is not None,
                            "transcript": sess.tx.path}
                elif text == "close":
                    resp = {"ok": True, "status": "closing"}
                    stop["v"], stop["why"] = True, "close"
                else:
                    resp = {"ok": False, "status": "refused",
                            "msg": "only 'run ID', 'status' and 'close' are accepted"}
                c.sendall((json.dumps(resp) + "\n").encode("utf-8"))
            except (OSError, StateError) as e:
                try:
                    c.sendall((json.dumps({"ok": False, "status": "error", "msg": str(e)}) + "\n").encode())
                except OSError:
                    pass
            finally:
                c.close()
    finally:
        srv.close()
        try:
            os.unlink(store.sock)
        except OSError:
            pass
    return stop["why"]


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def die(msg, code=2):
    print("radioctl: " + msg, file=sys.stderr)
    return code


def have_tty():
    try:
        return sys.stdin.isatty() and sys.stdout.isatty()
    except (ValueError, OSError):
        return False


def ask_daemon(store, line, timeout=None):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.settimeout(5)
        s.connect(store.sock)
    except OSError:
        s.close()
        return None
    s.settimeout(timeout)
    s.sendall(line.encode("ascii") + b"\n")
    data = b""
    while True:
        d = s.recv(65536)
        if not d:
            break
        data += d
    s.close()
    try:
        return json.loads(data.decode("utf-8"))
    except ValueError:
        return {"ok": False, "status": "error", "msg": "bad daemon reply"}


def cmd_open(a):
    if not sys.stdin.isatty():
        return die("open must be run by the owner in a real terminal (stdin is not a TTY)")
    try:
        transport = validate_target(a.host, a.port)
    except ValueError as e:
        return die(str(e))
    store = Store()
    try:
        store.ensure()
    except StateError as e:
        return die(str(e))
    if len(store.sock.encode()) > 100:
        return die("state directory path too long for a UNIX socket")
    if ask_daemon(store, "status") is not None:
        return die("a session is already open")
    try:
        os.unlink(store.sock)
    except OSError:
        pass
    if test_mode():
        print("radioctl: TEST MODE enabled", file=sys.stderr)
    password = getpass.getpass("Password for %s@%s:%d (not stored): " % (a.user, a.host, a.port))
    try:
        s = socket.create_connection((a.host, a.port), timeout=10)
        s.settimeout(None)
    except OSError as e:
        return die("cannot connect: %s" % e)
    conn = TelnetConn(s)
    try:
        telnet_login(conn, a.user, password)
    except (LoginError, ConnLost, OSError) as e:
        s.close()
        return die("login failed: %s" % e)
    finally:
        password = None
    name = "session-%s-%s.log" % (time.strftime("%Y%m%d-%H%M%S", time.gmtime()), secrets.token_hex(2))
    tx = Transcript(os.path.join(store.tx_dir, name))
    conn.log = tx
    tx.note("session start host=%s port=%d user=%s (login traffic is not recorded)" % (a.host, a.port, a.user))
    info = {"host": a.host, "port": a.port, "user": a.user, "transport": transport}
    store.append("session-open", host=a.host, port=a.port, user=a.user, transport=transport,
                 transcript=name, pid=os.getpid(), test_mode=test_mode())
    print("radioctl: session open (shell verified). Leave this running; "
          "'radioctl.py close' or Ctrl-C ends it.")
    sess = Session(conn, store, tx, info)
    why = serve(store, sess)
    tx.note("session end: %s" % why)
    store.append("session-close", reason=why, runs=sess.runs,
                 transcript=name, bytes_sent=conn.sent, bytes_received=conn.received)
    tx.close()
    s.close()
    print("radioctl: session closed (%s)" % why)
    return 0


def cmd_close(a):
    r = ask_daemon(Store(), "close")
    if r is None:
        return die("no open session", 1)
    print("radioctl: closing")
    return 0


def cmd_status(a):
    store = Store()
    r = ask_daemon(store, "status")
    if r is None:
        print("session: none")
    else:
        print("session: open to %s:%s (%s) as %s since %s, runs=%s%s" % (
            r["host"], r["port"], r["transport"], r["user"], r["since"], r["runs"],
            " (BUSY: a timed-out command has not returned)" if r["busy"] else ""))
        print("transcript:", r["transcript"])
    n = {}
    for rid in _all_ids(store):
        n[evaluate(store, rid).state] = n.get(evaluate(store, rid).state, 0) + 1
    print("requests:", ", ".join("%s=%d" % kv for kv in sorted(n.items())) or "none")
    err = store.verify_chain()
    print("journal:", "chain OK" if err is None else "BROKEN: " + err)
    return 0


def _all_ids(store):
    try:
        names = sorted(os.listdir(store.req_dir))
    except OSError:
        return []
    ids = [n[:-5] for n in names if n.endswith(".json") and ID_RE.match(n[:-5])]
    ids.sort(key=lambda i: (store.load_request(i) or {}).get("t", 0))
    return ids


def cmd_request(a):
    cmds = a.command
    if len(cmds) != 1:
        return die("give exactly one COMMAND argument after '--'")
    store = Store()
    try:
        req = create_request(store, cmds[0], a.purpose, a.rollback or "", a.expect or "",
                             a.timeout, a.allow_interrupt)
    except (ValueError, StateError) as e:
        return die("request refused: %s" % e)
    ev = evaluate(store, req["id"])
    print("id=%s" % req["id"])
    print("class=%s" % req["cls"])
    print("state=%s" % ev.state)
    print("sha256=%s" % req["sha256"])
    print("why=%s" % "; ".join(req["class_reasons"]))
    if not req["rollback"] and req["cls"] in ("V", "P"):
        print("warning: no rollback plan given")
    return 3 if req["cls"] == "F" else 0


def cmd_approve(a):
    if a.by != "supervisor":
        return die("approve records supervisor verdicts only (--by supervisor)")
    try:
        record_verdict(Store(), a.id, "supervisor", a.verdict, a.reason,
                       a.reviewer or "supervisor", a.sha256, severity=a.severity)
    except (ValueError, StateError) as e:
        return die(str(e), 1)
    print("recorded: supervisor %s on %s" % (a.verdict, a.id))
    return 0


def show_text(store, rid):
    ev = evaluate(store, rid)
    req = ev.req
    if req is None:
        return "no such request"
    out = ["id:        %s" % rid, "created:   %s" % req.get("created"),
           "command:   %s" % req["cmd"], "sha256:    %s" % req["sha256"],
           "class:     %s (stored %s)" % (ev.eff, req["cls"]),
           "why:       %s" % "; ".join(req.get("class_reasons", [])),
           "purpose:   %s" % req["purpose"],
           "rollback:  %s" % (req["rollback"] or "(none given)"),
           "expect:    %s" % (req["expect"] or "(none given)"),
           "timeout:   %s s%s" % (req["timeout"], ", interrupt allowed" if req.get("allow_interrupt") else ""),
           "state:     %s" % ev.state]
    for r in ev.reasons:
        out.append("note:      " + r)
    for by in ("policy", "supervisor", "owner"):
        v = ev.verdicts.get(by)
        if v:
            out.append("verdict:   %s %s%s%s at %s: %s" % (
                by, v["verdict"], " (%s)" % v["reviewer"] if v.get("reviewer") else "",
                " [%s]" % v["severity"] if v.get("severity") else "",
                v["ts"], v.get("reason", "")))
    for e in store.events():
        if e.get("id") == rid and e["ev"] in ("run-start", "run-end", "run-refused"):
            out.append("%s %s %s" % (e["ts"], e["ev"], {k: e[k] for k in e if k in (
                "status", "exit", "state", "bytes_sent", "bytes_received", "output_chars")}))
    return "\n".join(out)


def cmd_show(a):
    store = Store()
    if not ID_RE.match(a.id):
        return die("bad id")
    print(show_text(store, a.id))
    return 0


def cmd_approve_owner(a):
    if not have_tty():
        return die("approve-owner requires a real terminal; refusing")
    store = Store()
    if not ID_RE.match(a.id):
        return die("bad id")
    ev = evaluate(store, a.id)
    print(show_text(store, a.id))
    if ev.state != "awaiting-owner":
        return die("request is %s; owner approval is not due" % ev.state, 1)
    print()
    pre = ev.req["sha256"][:6]
    ans = input("Type the first 6 characters of the sha256 to APPROVE, 'reject' to reject, "
                "anything else aborts: ").strip().lower()
    try:
        if ans == pre:
            record_verdict(store, a.id, "owner", "approve", "owner confirmed sha256 prefix %s" % pre,
                           extra={"tty": os.ttyname(0)})
            print("recorded: owner approve on %s" % a.id)
        elif ans == "reject":
            why = input("Reason: ").strip() or "owner rejected"
            record_verdict(store, a.id, "owner", "reject", why, extra={"tty": os.ttyname(0)})
            print("recorded: owner reject on %s" % a.id)
        else:
            print("aborted, nothing recorded")
            return 1
    except (ValueError, StateError, OSError) as e:
        return die(str(e), 1)
    return 0


def cmd_run(a):
    store = Store()
    if not ID_RE.match(a.id):
        return die("bad id")
    req = store.load_request(a.id)
    wait = (req or {}).get("timeout", 30) + 60
    r = ask_daemon(store, "run " + a.id, wait)
    if r is None:
        return die("no open session (the owner must run 'open')", 1)
    if r.get("output"):
        sys.stdout.write(r["output"])
        if not r["output"].endswith("\n"):
            sys.stdout.write("\n")
    st = r.get("status")
    if st == "refused" or st == "error" or st == "connection-lost":
        print("radioctl: %s" % r.get("msg"), file=sys.stderr)
        return 1
    print("radioctl: status=%s exit=%s bytes_sent=%s bytes_received=%s" % (
        st, r.get("exit"), r.get("bytes_sent"), r.get("bytes_received")), file=sys.stderr)
    if st in ("timeout", "interrupt-failed", "interrupted"):
        print("radioctl: %s (%s)" % (st, "nothing further was sent" if st == "timeout"
              else "one interrupt (Ctrl-C) was sent as allowed by the request"), file=sys.stderr)
        return 3
    return 0


def cmd_pending(a):
    store = Store()
    n = 0
    for rid in _all_ids(store):
        ev = evaluate(store, rid)
        if ev.state.startswith("awaiting") or ev.state == "approved":
            n += 1
            print("%s  %s  %-18s %s" % (rid, ev.eff, ev.state, ev.req["cmd"][:70]))
    if not n:
        print("nothing pending")
    return 0


def _parse_since(store, s):
    if ID_RE.match(s):
        for e in store.events():
            if e.get("id") == s and e["ev"] == "request":
                return e["t"]
        raise ValueError("unknown request id")
    try:
        return float(s)
    except ValueError:
        pass
    d = datetime.datetime.fromisoformat(s.replace("Z", "+00:00"))
    if d.tzinfo is None:
        d = d.replace(tzinfo=datetime.timezone.utc)
    return d.timestamp()


def cmd_report(a):
    store = Store()
    err = store.verify_chain()
    print("journal chain: %s" % ("OK" if err is None else "BROKEN: " + err))
    try:
        since = _parse_since(store, a.since) if a.since else 0
    except ValueError as e:
        return die(str(e))
    for e in store.events():
        if e["t"] < since:
            continue
        k = e["ev"]
        rid = e.get("id", "")
        if k == "request":
            print("%s REQUEST %s class=%s timeout=%s" % (e["ts"], rid, e["cls"], e["timeout"]))
            print("    cmd:      %s" % e["cmd"])
            print("    sha256:   %s" % e["sha256"][:16])
            print("    purpose:  %s" % e["purpose"])
            print("    rollback: %s" % (e["rollback"] or "(none)"))
            print("    why:      %s" % "; ".join(e.get("class_reasons", [])))
        elif k == "approval":
            print("%s VERDICT %s %s%s%s: %s" % (e["ts"], rid, e["by"] + " " + e["verdict"],
                  " (%s)" % e["reviewer"] if e.get("reviewer") else "",
                  " [%s]" % e["severity"] if e.get("severity") else "", e["reason"]))
        elif k == "run-start":
            print("%s RUN-START %s class=%s transport=%s" % (e["ts"], rid, e["cls"], e.get("transport")))
        elif k == "run-end":
            print("%s RUN-END %s transport=%s status=%s exit=%s sent=%s recv=%s seconds=%s" % (
                e["ts"], rid, e.get("transport"), e["status"], e["exit"], e.get("bytes_sent"),
                e.get("bytes_received"), e.get("seconds")))
            if not a.brief and e.get("transcript"):
                start = next((x.get("tx_start") for x in store.events()
                              if x.get("id") == rid and x["ev"] == "run-start"), None)
                p = os.path.join(store.tx_dir, os.path.basename(e["transcript"]))
                try:
                    with open(p, "rb") as f:
                        f.seek(start or 0)
                        chunk = f.read(max(0, (e.get("tx_end") or 0) - (start or 0)))
                    text = chunk.decode("utf-8", "replace")
                    if len(text) > 6000:
                        text = text[:6000] + "\n    ... (truncated)\n"
                    for ln in text.splitlines():
                        print("    | " + ln)
                except OSError:
                    print("    | (transcript not readable)")
        else:
            rest = {x: e[x] for x in e if x not in ("seq", "t", "ts", "ev", "prev")}
            print("%s %s %s" % (e["ts"], k.upper(), json.dumps(rest, sort_keys=True)))
    return 0


def build_parser():
    p = argparse.ArgumentParser(prog="radioctl.py", description="Four-eyes gate for the head unit shell.")
    sub = p.add_subparsers(dest="verb", required=True)
    o = sub.add_parser("open", help="owner only: log in and hold the session")
    o.add_argument("--host", required=True)
    o.add_argument("--port", type=int, required=True)
    o.add_argument("--user", required=True)
    o.set_defaults(fn=cmd_open)
    sub.add_parser("close", help="end the session").set_defaults(fn=cmd_close)
    sub.add_parser("status", help="session and request summary").set_defaults(fn=cmd_status)
    r = sub.add_parser("request", help="store a request for one command line")
    r.add_argument("--purpose", required=True)
    r.add_argument("--rollback")
    r.add_argument("--expect")
    r.add_argument("--timeout", type=int, default=30)
    r.add_argument("--allow-interrupt", action="store_true")
    r.add_argument("command", nargs="*")
    r.set_defaults(fn=cmd_request)
    ap = sub.add_parser("approve", help="supervisor verdict")
    ap.add_argument("id")
    ap.add_argument("--by", required=True)
    ap.add_argument("--verdict", required=True, choices=["approve", "reject"])
    ap.add_argument("--reason", required=True)
    ap.add_argument("--reviewer")
    ap.add_argument("--sha256", help="optional sha256 prefix the verdict must match")
    ap.add_argument("--severity", choices=["moderate", "hard"],
                    help="class P approvals: moderate runs without the owner, hard (or none) needs the owner")
    ap.set_defaults(fn=cmd_approve)
    ao = sub.add_parser("approve-owner", help="owner approval for class P (TTY only)")
    ao.add_argument("id")
    ao.set_defaults(fn=cmd_approve_owner)
    ru = sub.add_parser("run", help="run an approved request through the open session")
    ru.add_argument("id")
    ru.set_defaults(fn=cmd_run)
    sh = sub.add_parser("show", help="show one request")
    sh.add_argument("id")
    sh.set_defaults(fn=cmd_show)
    sub.add_parser("pending", help="list requests awaiting approval or run").set_defaults(fn=cmd_pending)
    rp = sub.add_parser("report", help="human-readable journal summary")
    rp.add_argument("--since", help="request ID or ISO time or epoch seconds")
    rp.add_argument("--brief", action="store_true", help="omit transcript excerpts")
    rp.set_defaults(fn=cmd_report)
    return p


def main(argv=None):
    os.umask(0o077)
    a = build_parser().parse_args(argv)
    try:
        return a.fn(a)
    except StateError as e:
        return die(str(e))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())

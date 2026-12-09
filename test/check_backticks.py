# SPDX-License-Identifier: GPL-3.0-or-later
"""check_backticks.py FILE...  -- flags the shell form that the unit's ksh is not trusted with: a double quote INSIDE a `...` command
substitution that itself sits INSIDE double quotes (e.g.  [ "`size_of "$1"`" = "$3" ]). Write the inner call to a variable first.
Single quotes, comments, \\ escapes and here-documents are skipped (heredoc bodies are not scanned). Exit 1 and print file:line on a hit."""
import re, sys

def scan(path):
    bad = []
    heredoc = None
    for no, line in enumerate(open(path, encoding="utf-8", errors="replace").read().splitlines(), 1):
        if heredoc is not None:
            if line.strip() == heredoc:
                heredoc = None
            continue
        m = re.search(r"<<-?\s*\\?(['\"]?)([A-Za-z_][A-Za-z_0-9]*)\1", line)
        if m:
            heredoc = m.group(2)
        if line.lstrip().startswith("#"):
            continue
        dq = False          # inside "..."
        bt = False          # inside `...`
        bt_in_dq = False    # the backtick was opened while inside double quotes
        sq = False
        i = 0
        while i < len(line):
            c = line[i]
            if sq:
                if c == "'":
                    sq = False
            elif c == "\\":
                i += 1
            elif c == "'" and not dq and not bt:
                sq = True
            elif c == "`":
                if bt:
                    bt = False
                else:
                    bt = True
                    bt_in_dq = dq
            elif c == '"':
                if bt and bt_in_dq:
                    bad.append((no, line.strip()))
                    break
                if not bt:
                    dq = not dq
                # a quote inside a backtick that is not inside double quotes toggles nothing for us
            elif c == "#" and not dq and not bt and (i == 0 or line[i - 1] in " \t;"):
                break
            i += 1
    return bad

rc = 0
for f in sys.argv[1:]:
    for no, text in scan(f):
        print("%s:%d: %s" % (f, no, text[:140]))
        rc = 1
sys.exit(rc)

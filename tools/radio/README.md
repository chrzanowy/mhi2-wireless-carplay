<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# radioctl: four-eyes gate for the head unit shell

`radioctl.py` is the only sanctioned way commands go from this Mac to the head
unit's root shell over telnet. Nothing is sent without an approval bound to
the exact command, and everything sent or received is recorded.

Python 3, standard library only, always run with `-I`:

```
python3 -I radioctl.py <verb> ...
python3 -I -m unittest          # in this directory
```

## Roles

- owner: the car owner. Opens the session, gives the final approval for hard class P changes.
- operator: whoever works on the unit. Creates requests and runs approved ones.
- supervisor: a second, independent reviewer. See `SUPERVISOR.md`.

## Usage

```
radioctl.py open --host H --port P --user U     owner, real terminal only
radioctl.py close
radioctl.py status
radioctl.py request --purpose TEXT [--rollback TEXT] [--expect TEXT]
                    [--timeout SEC] [--allow-interrupt] -- 'COMMAND'
radioctl.py show ID
radioctl.py pending
radioctl.py approve ID --by supervisor --verdict approve|reject
                    --reason TEXT [--reviewer NAME] [--sha256 PREFIX]
                    [--severity moderate|hard]
radioctl.py approve-owner ID                    owner, real terminal only
radioctl.py run ID
radioctl.py report [--since ID|time] [--brief]
```

`open` refuses without a TTY, reads the password with `getpass` (never stored,
logged or passed on a command line), logs in, verifies a shell with an
`echo wlcp-ready-$$` marker, and stays in the foreground as a small daemon on
a UNIX socket in a private directory. The daemon only accepts the verbs
`run ID`, `status`, `close`.

State lives in `~/.wlcp-radio` (override with `WLCP_RADIO_STATE`; mode 0700,
files 0600; refused when inside a git work tree): `journal.jsonl`,
`requests/ID.json`, `transcripts/session-*.log`, `sock`. Keep it out of the
repository.

## Transports

| Transport | Host and port | Runs |
|-----------|---------------|------|
| cable | any host in 172.16.250.0/24, port 23 (MMX) or 123 (RCC) | every approved class |
| wifi | 10.173.189.1 (the unit's hotspot), port 49152 (temporary telnet service on a firewall-open port) | class R only |

On a wifi session the daemon refuses V and P requests at `run` time with
"changes go through the cable connection or the SD card". They can still be
created and reviewed. The transport is recorded in the journal for every run
(`run-start`, `run-end`, `run-refused`, `session-open`).

## Classes

- F forbidden: flash and erase tools, `shutdown`/`halt`, `reboot` with flags,
  anything writing or mounting boot/system areas (`/dev/fs0`, `/dev/mnand`,
  `/dev/hd*`, `/mnt/system`, `/mnt/efs-*`, `*.ifs`), the files and directories
  the sister project pins as factory, fetch-and-execute, `passwd`/`shadow`,
  `sshd`, and anything touching secrets (`uaputl.cfg`, `identity.bin`,
  `*.pem`, `*key*`, `*pass*` in arguments of read tools). Never approvable,
  never runs.
- R read-only: one simple allowlisted command, optionally piped into
  grep/awk/head/tail/wc/sort. Approved by policy at request time.
- V volatile write: every write target under `/ramdisk/wlcp/`, `/tmp/wlcp*`,
  `/dev/shmem/wlcp*`, starting programs there, `slay`/`kill` of `wlcp*`
  processes. Needs a supervisor approval. `on -f mmx|rcc` is transparent.
- P persistent or system-affecting: everything else that is not F, including
  anything the classifier cannot parse. Needs a supervisor approval with a
  severity. `--severity moderate` runs on the supervisor's approval alone;
  `hard`, or no severity, also needs the owner. Some features force hard
  regardless of the rating (`hard_floor`): writes that survive a reboot
  outside `/mnt/persist/wlcp` and `/mnt/app/wlcp`, relative write targets,
  `reboot`, `mount`, `umount`, `uaputl` with arguments.

Approvals bind to the sha256 of the exact command, expire after 15 minutes,
and each approved request runs once. A reject is final. Class is recomputed in
the daemon at run time and the stricter of stored and recomputed class applies.

The owner's approval for class P is mechanically bound to a TTY: it shows the
full request and the supervisor's verdict, and requires typing the first six
characters of the sha256.

Each command runs as `COMMAND; echo wlcp-done-NONCE-$?` so the end of output
and the exit status can be detected without relying on the prompt. On timeout
the daemon reports "timeout" and sends nothing more (no Ctrl-C unless the
request had `--allow-interrupt`) and refuses later runs until the timed-out
command has returned.

## Honest limits

- Supervisor approvals are records written through the same tool, by whoever
  runs `approve`. The separation between operator and supervisor is
  procedural (a different reviewer, named and journaled), not mechanical. An
  operator with shell access on this Mac could call `approve` itself.
- Only the owner approval for class P is mechanically bound to a real terminal.
  A process with the owner's account can still read or edit the state
  directory; the journal hash chain makes edits of past entries detectable
  (`report` prints the chain status, and the daemon refuses to run on a broken
  chain) but it cannot stop someone appending valid entries.
- Nothing stops other tools from reaching the unit. Suggested optional hook:
  in a shell wrapper or pre-command hook on this computer, deny any shell command that matches
  `telnet|nc |ncat|netcat|socat|/dev/tcp` together with `172\.16\.250\.` or
  `10\.173\.189\.`, unless the command is a `radioctl.py` invocation.
- The classifier is a lexer plus allowlists, not a shell. See "known gaps"
  below.

## Known gaps

- Variable expansion, command substitution and `sh -c` can hide forbidden
  words; they are forced to class P (never R or V) so the owner sees them, but
  they are not recognised as F.
- Symlinks under `/ramdisk/wlcp` pointing elsewhere are not known to the
  classifier. A program started from a V directory can do anything its code
  does; the classifier trusts the program.
- Shell aliases, functions and the unit's PATH are unknown; programs are
  matched by name.
- Wildcard arguments to write tools are forced to P, and F patterns match on
  the text, so a glob that expands to a protected path is not seen.
- Allowlist details for QNX tools (`sloginfo`, `netstat`, `uaputl`) are
  guesses about their option sets and are deliberately narrow.

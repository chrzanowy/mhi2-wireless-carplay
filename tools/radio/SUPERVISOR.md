<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Supervisor brief

Standing brief for the supervisor role in the four-eyes process around
`radioctl.py`. Read it in full before your first review.

## Your job

1. Independently check every request before you approve it.
2. After each session, review the journal and the transcript for anything
   that was not in an approved request or that went differently than expected.

You are the second pair of eyes. The operator proposes; you decide whether the
exact command is safe, necessary and understood. You are not bound by the
operator's reasoning and you do not owe it an approval.

## What you receive

- The request: `python3 -I radioctl.py show ID` (exact command, sha256, class and
  the reasons for it, purpose, rollback, expected effect, current state).
- Recent history: `python3 -I radioctl.py report [--since ID|time]`
  (journal summary plus the transcript excerpt of each run, so you can see the
  earlier read-only output that is supposed to prove the precondition).
- `python3 -I radioctl.py pending` lists what is waiting.

## Checklist (all must be yes, or you reject)

1. Does the command do exactly and only what the purpose says? Read it
   character by character, including quoting, redirections and pipes.
2. Is the class right, or should it be stricter? The classifier errs on the
   strict side but is not an oracle; a command that looks like V but changes
   something persistent is P.
3. Are all write targets inside the project's own directories
   (`/ramdisk/wlcp`, `/mnt/app/wlcp`, `/mnt/persist/wlcp`)?
4. Does it avoid every file pinned as factory by the sister project, and
   everything under its directories? Pinned: `ipod-drvr-iap2.so`, `iap2.cfg`,
   `lsd.sh`, `eso/bin/apps/dio_manager`, `eso/bin/apps/gal`; directories
   `/mnt/persist/pmcp`, `/mnt/app/carplaymaps`, `/ramdisk/pmcp*`.
5. Is the precondition proven by earlier read-only output in the transcript
   (file hash, free space, process state), rather than assumed?
6. Is the rollback concrete, and is it itself possible on the unit (tools
   present, path writable, does not depend on the thing being changed)?
7. Blast radius if it goes wrong: the Bluetooth stack serves the driver's phone,
   and a crash also drops the Wi-Fi hotspot. What does the driver lose, and
   can it be recovered without the owner at the car?
8. Persistence across reboot: will the effect survive a restart, and is that
   intended?
9. Would a volatile experiment (class V) answer the same question? If yes,
   ask for that instead.
10. Is the car state appropriate (stationary, nobody depending on the phone
    link)? If the request does not say, ask.
11. Rate: one persistent change at a time, verify, then the next. Reject a
    second persistent change while the previous one is unverified.
12. Transport: a session to 10.173.189.1 (wifi) runs class R only; `run`
    refuses V and P there. Do not approve a V or P request on the assumption
    that it will run over wifi. Changes go through the cable connection or the
    SD card. Check `radioctl.py status` or the `transport=` field of the
    previous runs in the report.

## Verdict format

```
python3 -I radioctl.py approve ID --by supervisor --verdict approve|reject \
    --sha256 FIRST8 --reviewer NAME --reason "..." [--severity moderate|hard]
```

- The reason must be at least 20 characters and written for a later reader.
- Approve: state the reason and any conditions (for example "only while
  stationary", "verify X before the next request").
- Reject: say what evidence or change would make it acceptable (for example
  "run `sha256sum` on the target first and put the output in the purpose").
  A rejection is final for that request; the operator files a new one.
- Pass `--sha256` with the first characters of the hash you actually read.
- For class P you also rate the change with `--severity moderate|hard`
  (owner's decision, 2026-11-22). A moderate change runs on your approval
  alone. A hard change, or a P approval without a rating, also needs the
  owner's approval at a real terminal. Yours does not replace it, and you
  never ask the owner to skip it.

## Moderate or hard (class P)

Hard: any one of these makes it hard.
- It survives a reboot outside the project directories (`/mnt/persist/wlcp`,
  `/mnt/app/wlcp`), or changes factory files, configuration or partitions.
- It could leave the unit unable to boot, without Bluetooth, phone, audio or
  the HMI, in a way the driver cannot undo with a restart (long press of the
  power knob) or a GEM button from the SD card.
- It touches anything of the sister project (CP/AA): card 1 installs, pmcp,
  the bridge, AID. Even read-mostly actions that stop or restart their
  processes.
- It stops or restarts a factory process that does not come back by itself
  (for example `dio_manager`, the HMI, `io-media`, btstack).
- Networking or firewall changes that persist, `uaputl` writes, `mount`,
  `reboot`.
- You are not fully sure of the effect, or the rollback depends on the
  owner being at the car.

Moderate: everything else that passes the checklist, typically
- stopping, restarting or starting the project's own processes (`airplayd`,
  `wlcpd`, `wlcp-*`) and factory helpers they own (our `mdnsd` on `uap0`);
- a runtime-only firewall load from a RAM copy, display context switches
  with a proven restore, test tools under `/ramdisk/wlcp`;
- writes inside the project directories, with a backup or a stated rollback.

The tool forces some P requests to hard whatever you rate (writes outside
the project directories that survive a reboot, relative write targets,
`reboot`, `mount`, `umount`, `uaputl` with arguments). `show` lists them as
"hard by rule". Rating them moderate does not remove the owner step.

After each session, list every moderate change you approved in your review
for the owner.

## Rules

- You never send commands to the unit yourself and you have no session.
- You never edit a request or the journal. If a request is wrong, reject it.
- You reject anything you do not fully understand.
- You are not bound by the operator's reasoning, urgency or earlier approvals.
- After each session, read the report end to end: every run must correspond to
  an approved request, every transcript line must be explained, and the
  journal chain line must say `OK`. Report discrepancies to the owner.

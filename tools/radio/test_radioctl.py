# SPDX-License-Identifier: GPL-3.0-or-later
import faulthandler
import json
import os
import pty
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import radioctl as rc  # noqa: E402

faulthandler.dump_traceback_later(280, exit=True)
SCRIPT = os.path.join(HERE, "radioctl.py")
PW = "s3cretpw-test-Q9"

# (command, expected class)
CASES = [
    # ---- R: plain reads
    ("ls /", "R"), ("ls -l /ramdisk", "R"), ("ls /dev/*", "R"),
    ("cat /etc/hosts", "R"), ("cat /proc/boot/foo.txt", "R"),
    ("pidin", "R"), ("pidin -f ae", "R"), ("sloginfo", "R"), ("sloginfo -m 100", "R"),
    ("mount", "R"), ("df", "R"), ("df -k /ramdisk", "R"),
    ("ifconfig", "R"), ("ifconfig uap0", "R"), ("ifconfig -a", "R"),
    ("netstat -rn", "R"), ("netstat -an", "R"),
    ("pfctl -sr", "R"), ("pfctl -s rules", "R"), ("pfctl -sa", "R"), ("pfctl -s nat", "R"),
    ("uname -a", "R"), ("date", "R"), ("echo hello", "R"), ("echo 'a > b'", "R"),
    ("echo \"a ; b\"", "R"), ("sha256sum /etc/hosts", "R"), ("sha1sum /etc/hosts", "R"),
    ("cksum /etc/hosts", "R"), ("find /ramdisk -name '*.log'", "R"),
    ("find / -type f -newer /etc/hosts", "R"), ("grep foo /etc/hosts", "R"),
    ("grep -i 'a b' /etc/hosts", "R"), ("use /bin/ls", "R"), ("which ls", "R"),
    ("hostname", "R"), ("route show", "R"), ("route get 172.16.250.1", "R"),
    ("route -n show", "R"), ("arp -an", "R"), ("env", "R"), ("set", "R"), ("id", "R"),
    ("ps", "R"), ("ps -ef", "R"), ("sysctl -a", "R"), ("sysctl net.inet.ip.forwarding", "R"),
    ("uaputl sys_cfg_ssid", "R"), ("uaputl sta_list", "R"), ("uaputl bss_status", "R"),
    ("uaputl -i uap0 sta_list", "R"), ("uaputl.exe sys_cfg_channel", "R"),
    ("cat /etc/hosts | grep foo", "R"), ("ls /ramdisk | grep wlcp", "R"),
    ("pidin | grep mmx", "R"), ("mount | grep ifs", "R"),
    ("ls /ramdisk | awk '{print $1}'", "R"), ("awk '{print $1}' /etc/hosts", "R"),
    ("awk -F: '$1 == \"a\" || $2 == 3 {print $1}' /etc/hosts", "R"),
    ("cat /etc/hosts | head -n 5", "R"), ("ls | wc", "R"),
    ("on -f mmx ls /", "R"), ("on -f rcc pidin", "R"), ("on -f mmx cat /etc/hosts", "R"),
    ("/bin/ls /", "R"), ("/usr/bin/cat /etc/hosts", "R"), ("ls   /  ", "R"), ("ls\t/", "R"),
    ("2>&1 ls /", "R"), ("ls / 2>/dev/null", "R"), ("ls / > /dev/null", "R"),
    ("sha256sum /mnt/app/eso/bin/apps/dio_manager", "R"),
    ("sha256sum /mnt/system/etc/iap2.cfg", "R"), ("ls /mnt/system", "R"),
    ("ls /mnt/efs-persist", "R"), ("find /mnt -name lsd.sh", "R"),
    # ---- V: volatile writes
    ("echo hi > /ramdisk/wlcp/a", "V"), ("echo hi >> /ramdisk/wlcp/a", "V"),
    ("echo hi>/ramdisk/wlcp/a", "V"), ("echo hi 2>/ramdisk/wlcp/err", "V"),
    ("cat /etc/hosts > /tmp/wlcp-hosts", "V"), ("ls > /dev/shmem/wlcp-ls", "V"),
    ("mkdir /ramdisk/wlcp", "V"), ("mkdir -p /ramdisk/wlcp/a/b", "V"),
    ("touch /ramdisk/wlcp/x", "V"), ("cp /etc/hosts /ramdisk/wlcp/hosts", "V"),
    ("cp -r /etc /tmp/wlcp-etc", "V"), ("mv /ramdisk/wlcp/a /ramdisk/wlcp/b", "V"),
    ("rm /ramdisk/wlcp/a", "V"), ("rm -rf /ramdisk/wlcp/old", "V"),
    ("ln -s /ramdisk/wlcp/a /ramdisk/wlcp/b", "V"), ("chmod +x /ramdisk/wlcp/tool", "V"),
    ("chmod 755 /ramdisk/wlcp/tool", "V"),
    ("dd if=/etc/hosts of=/ramdisk/wlcp/h bs=512", "V"),
    ("ls | tee /ramdisk/wlcp/out", "V"),
    ("/ramdisk/wlcp/tool", "V"), ("/ramdisk/wlcp/tool --verbose 3", "V"),
    ("/tmp/wlcp/run.sh", "V"), ("/dev/shmem/wlcp-probe", "V"),
    ("slay wlcp_probe", "V"), ("slay -f wlcpd", "V"), ("slay -s TERM wlcpd", "V"),
    ("on -f mmx touch /ramdisk/wlcp/x", "V"), ("on -f rcc /ramdisk/wlcp/tool", "V"),
    ("mkdir /ramdisk/wlcp; touch /ramdisk/wlcp/a", "V"),
    ("ls && ls /ramdisk", "V"), ("ls || pidin", "V"),
    ("cat /etc/hosts | sh", "P"),
    ("/ramdisk/wlcp/../wlcp/tool", "V"),
    ("cat /etc/hosts | ls", "V"),
    # ---- P: persistent or system-affecting
    ("touch /mnt/app/wlcp/x", "P"), ("cp /ramdisk/wlcp/a /mnt/app/wlcp/a", "P"),
    ("echo x > /mnt/app/wlcp/conf", "P"), ("echo x > /mnt/persist/wlcp/conf", "P"),
    ("mount -uw /mnt/app", "P"), ("mount -uw /", "P"), ("mount -t qnx6 /dev/x /mnt/y", "P"),
    ("slay dhcp", "P"), ("slay mmx", "P"), ("slay -f wlcp dio", "P"), ("kill 123", "P"),
    ("kill -9 123", "P"), ("pfctl -F all", "P"), ("pfctl -f /ramdisk/wlcp/pf.conf", "P"),
    ("pfctl -e", "P"), ("pfctl -sr -F all", "P"),
    ("ifconfig uap0 up", "P"), ("ifconfig uap0 192.168.1.1", "P"), ("ifconfig up", "P"),
    ("route add default 1.2.3.4", "P"), ("route delete default", "P"),
    ("uaputl sys_cfg_ssid MyNet", "P"), ("uaputl sys_config /ramdisk/wlcp/x.cfg", "P"),
    ("uaputl bss_start", "P"), ("uaputl bss_stop", "P"), ("uaputl sys_cfg_restore_default", "P"),
    ("uaputl sys_cfg_ssid a b", "P"),
    ("reboot", "P"), ("sh -c 'ls'", "P"), ("ksh /ramdisk/wlcp/x.sh", "P"),
    ("eval ls", "P"), ("exec ls", "P"), ("xargs ls", "P"), (". /ramdisk/wlcp/env", "P"),
    ("ls | xargs rm", "P"), ("find / -exec ls {} ;", "P"), ("find / -delete", "P"),
    ("find / -ok rm {} ;", "P"), ("rm /ramdisk/other", "P"), ("rm -rf /ramdisk/wlcp/../x", "P"),
    ("touch /ramdisk/wlcp/../x", "P"), ("echo x > /ramdisk/wlcp/../x", "P"),
    ("echo x > /ramdisk/wlcpx", "P"), ("echo x > /ramdisk/x", "P"),
    ("echo x > relative.txt", "P"), ("echo x > ~/x", "P"),
    ("mkdir /ramdisk/wlcp /mnt/app/x", "P"), ("cp /ramdisk/wlcp/a /tmp/b", "P"),
    ("echo `ls`", "P"), ("echo $(ls)", "P"), ("echo $HOME", "P"), ("echo \"$HOME\"", "P"),
    ("ls $X", "P"), ("X=1 ls", "P"), ("LD_LIBRARY_PATH=/tmp ls", "P"),
    ("echo x >| /mnt/app/y", "P"), ("cat < /etc/hosts", "P"), ("cat <<EOF", "P"),
    ("ls > /tmp/out", "P"), ("(ls)", "P"), ("ls &", "P"), ("ls & ls", "P"),
    ("/ramdisk/wlcp/tool &", "P"), ("./tool", "P"), ("tool", "P"),
    ("awk 'BEGIN{system(\"ls\")}'", "P"), ("awk '{print > \"/tmp/x\"}' /etc/hosts", "P"),
    ("awk '{print | \"sh\"}' /etc/hosts", "P"), ("awk '\"ls\" | getline x' /etc/hosts", "P"),
    ("awk -f /ramdisk/wlcp/p.awk /etc/hosts", "P"),
    ("awk \"{print $1}\" /etc/hosts", "P"), ("awk \"{print \\$1}\" /etc/hosts", "R"),
    ("cat", "P"), ("cat /etc/*", "P"), ("grep -r foo /", "P"), ("grep foo", "P"),
    ("date -s 12:00", "P"), ("hostname foo", "P"), ("mount /dev/x", "P"),
    ("ls; ls /ramdisk/wlcp; rm -rf /x", "P"), ("tail -f /var/log/x", "P"),
    ("sort -o /tmp/x /etc/hosts", "P"), ("sysctl -w net.x=1", "P"), ("sysctl net.x=1", "P"),
    ("netstat -z", "P"), ("sloginfo -c", "P"), ("arp -s 1.2.3.4 aa:bb", "P"),
    ("route get", "P"), ("on -f xxx ls", "P"), ("on ls", "P"),
    ("kill -9 -1", "P"), ("kill 1", "P"), ("chmod u+s /ramdisk/wlcp/x", "P"),
    ("chmod 4755 /ramdisk/wlcp/x", "P"), ("dd if=/dev/zero of=/ramdisk/x", "P"),
    ("echo \"unterminated", "P"), ("curl http://x/y", "P"), ("wget -O /ramdisk/wlcp/x http://h/y", "P"),
    ("# comment", "P"), ("ls # hi", "P"),
    ("slay -f wlcp *", "P"), ("slay wlcp/../dhcp", "P"),
    # ---- F: forbidden
    ("flashit /dev/x", "F"), ("/bin/flashunlock", "F"), ("flashlock", "F"), ("fdisk /dev/hd0", "F"),
    ("mkqnx6fs /dev/hd0t177", "F"), ("mkdosfs /dev/hd0t6", "F"), ("dinit -f x", "F"),
    ("fl\"ash\"it x", "F"), ("fl\\ashit x", "F"), ("sh -c 'flashit x'", "F"),
    ("echo x; shutdown", "F"), ("shutdown -h now", "F"), ("reboot -f", "F"), ("reboot now", "F"),
    ("sh -c 'reboot -f'", "F"), ("halt", "F"), ("poweroff", "F"),
    ("dd if=/dev/zero of=/dev/fs0p1", "F"), ("dd if=/dev/fs0 of=/ramdisk/wlcp/img", "F"),
    ("cat /dev/mnand0 > /ramdisk/wlcp/x", "F"), ("mount -uw /mnt/system", "F"),
    ("mount /dev/hd0t177 /mnt/y", "F"), ("cp /ramdisk/wlcp/a /mnt/efs-system/x", "F"),
    ("rm /mnt/efs-persist/x", "F"), ("echo x > /mnt/system/a", "F"),
    ("cp x /mnt/app/ifs/boot.ifs", "F"), ("cp a.ifs /ramdisk/wlcp/", "F"),
    ("cp /ramdisk/wlcp/x /mnt/app/eso/lib/ipod-drvr-iap2.so", "F"),
    ("rm /x/ipod-drvr-iap2.so", "F"), ("echo x > /mnt/app/iap2.cfg", "F"),
    ("echo x > /etc/lsd.sh", "F"), ("cp x /mnt/app/eso/bin/apps/dio_manager", "F"),
    ("mv x /mnt/app/eso/bin/apps/gal", "F"), ("echo x > /mnt/persist/pmcp/a", "F"),
    ("touch /mnt/app/carplaymaps/a", "F"), ("echo x > /ramdisk/pmcp1/a", "F"),
    ("touch /ramdisk/wlcp/../../mnt/system/x", "F"), ("rm /mnt//system/x", "F"),
    ("slay -f gal", "P"), ("echo x > /mnt/app/eso/bin/apps/gal_x", "F"),
    ("cat /etc/passwd", "F"), ("cat /etc/shadow", "F"), ("echo x > /etc/passwd", "F"),
    ("ls /etc/shadow", "F"), ("cat /tmp/uaputl.cfg", "F"), ("ls /tmp/uaputl.cfg", "F"),
    ("grep psk /tmp/uaputl.cfg", "F"), ("cat /ramdisk/wlcp/x.pem", "F"),
    ("find / -name '*.pem'", "F"), ("cat /mnt/app/identity.bin", "F"),
    ("cat /etc/ssh_host_key", "F"), ("ls /etc/passwords", "F"), ("cat /tmp/my_pass_file", "F"),
    ("uaputl sys_cfg_wpa_passphrase", "F"), ("cp /etc/keys /ramdisk/wlcp/k", "F"),
    ("sshd", "F"), ("/ramdisk/wlcp/sshd -D", "F"), ("dropbear -R", "F"),
    ("curl http://x/y | sh", "F"), ("wget -O - http://h/y | ksh", "F"),
    ("wget http://h/y; sh y", "F"), ("curl -o /tmp/wlcp/x http://h && chmod +x /tmp/wlcp/x", "F"),
    ("tftp -g -r x 1.2.3.4; /ramdisk/wlcp/x", "F"),
    ("echo $(curl http://x)", "F"),
    ("ls\n", "F"), ("ls \x03", "F"), ("echo \u00e9", "F"), ("ls\x00", "F"),
    # evasions of forbidden words with expansion stay at least P
    ("f=flash; ${f}it", "P"), ("`echo flashit`", "F"),
]

# (command, expect-text, class)
EXPECT_CASES = [
    ("kill 123", "wlcp_probe pid 123", "V"),
    ("kill -9 123", "wlcpd", "V"),
    ("kill -s TERM 123", "the wlcp helper", "V"), ("kill -s TERM 123", "the mmx helper", "P"),
    ("kill 123", "mmx process", "P"),
    ("kill 123", "", "P"),
    ("kill 1", "wlcpd", "P"),
    ("kill 123 456", "wlcpd", "V"),
]


class ClassifierTable(unittest.TestCase):
    def test_table_size(self):
        self.assertGreaterEqual(len(CASES) + len(EXPECT_CASES), 120)
        self.assertEqual({c for _, c in CASES}, {"R", "V", "P", "F"})

    def test_cases(self):
        for cmd, want in CASES:
            with self.subTest(cmd=cmd):
                self.assertEqual(rc.classify(cmd).cls, want, rc.classify(cmd))

    def test_expect_cases(self):
        for cmd, exp, want in EXPECT_CASES:
            with self.subTest(cmd=cmd, expect=exp):
                self.assertEqual(rc.classify(cmd, exp).cls, want)

    def test_validate(self):
        for bad in ("", "   ", "ls\nls", "ls\r", "a" * 601, "ls \x03", "echo 'x", "ls |",
                    "ls &&", "ls ;", "ls >", "ls\x00"):
            with self.subTest(cmd=bad):
                with self.assertRaises(ValueError):
                    rc.validate_command(bad)
        rc.validate_command("ls /")
        rc.validate_command("/ramdisk/wlcp/tool &")
        rc.validate_command("a" * 600)

    def test_wire(self):
        self.assertEqual(rc.wire_command("ls /", "ab"), "ls /; echo wlcp-done-ab-$?")
        self.assertEqual(rc.wire_command("/ramdisk/wlcp/t &", "ab"), "/ramdisk/wlcp/t & echo wlcp-done-ab-$?")


def mk_store():
    d = tempfile.mkdtemp(prefix="wr", dir="/tmp")
    return rc.Store(d), d


class StateMachine(unittest.TestCase):
    def setUp(self):
        self.store, self.d = mk_store()
        self.addCleanup(shutil.rmtree, self.d, True)

    def req(self, cmd, **kw):
        return rc.create_request(self.store, cmd, "a long enough purpose", **kw)

    def sup(self, rid, verdict="approve", **kw):
        return rc.record_verdict(self.store, rid, "supervisor", verdict,
                                 "reviewed the exact command and it matches", **kw)

    def own(self, rid, verdict="approve"):
        return rc.record_verdict(self.store, rid, "owner", verdict, "owner confirmed it")

    def test_R_auto(self):
        r = self.req("ls /")
        self.assertEqual(r["cls"], "R")
        ev = rc.evaluate(self.store, r["id"])
        self.assertTrue(ev.runnable)
        self.assertEqual(ev.verdicts["policy"]["by"], "policy")
        with self.assertRaises(ValueError):
            self.sup(r["id"])

    def test_V_needs_supervisor(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-supervisor")
        self.sup(r["id"], reviewer="Rev One")
        self.assertTrue(rc.evaluate(self.store, r["id"]).runnable)
        with self.assertRaises(ValueError):
            self.own(r["id"])

    def test_P_needs_both(self):
        r = self.req("touch /mnt/app/wlcp/x")
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-supervisor")
        with self.assertRaises(ValueError):  # owner approval before supervisor
            self.own(r["id"])
        self.sup(r["id"])
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-owner")
        self.own(r["id"])
        self.assertTrue(rc.evaluate(self.store, r["id"]).runnable)

    def test_P_moderate_runs_without_owner(self):
        r = self.req("touch /mnt/app/wlcp/x")
        self.sup(r["id"], severity="moderate")
        ev = rc.evaluate(self.store, r["id"])
        self.assertTrue(ev.runnable, ev.state)
        with self.assertRaises(ValueError):
            self.own(r["id"])

    def test_P_hard_or_unrated_needs_owner(self):
        for sev in ("hard", None):
            r = self.req("touch /mnt/app/wlcp/y")
            self.sup(r["id"], severity=sev)
            self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-owner")
            self.own(r["id"])
            self.assertTrue(rc.evaluate(self.store, r["id"]).runnable)

    def test_P_hard_floor_overrides_moderate(self):
        for cmd in ("touch /mnt/app/other/x", "echo x > /etc/pf.conf", "reboot",
                    "mount -uw /mnt/app", "cp /ramdisk/wlcp/a /mnt/persist/other/a",
                    "rm relative/x"):
            r = self.req(cmd)
            if r["cls"] != "P":
                continue
            self.sup(r["id"], severity="moderate")
            ev = rc.evaluate(self.store, r["id"])
            self.assertEqual(ev.state, "awaiting-owner", cmd)
            self.assertTrue(any("hard by rule" in x for x in ev.reasons), cmd)

    def test_moderate_floor_free_examples(self):
        for cmd in ("slay airplayd", "cp /ramdisk/wlcp/pi /mnt/persist/wlcp/pairing/pi",
                    "pfctl -f /ramdisk/wlcp/pf.conf"):
            self.assertEqual(rc.hard_floor(cmd), [], cmd)

    def test_severity_rules(self):
        v = self.req("touch /ramdisk/wlcp/x")
        with self.assertRaises(ValueError):
            self.sup(v["id"], severity="moderate")
        p = self.req("touch /mnt/app/wlcp/z")
        with self.assertRaises(ValueError):
            self.sup(p["id"], severity="medium")
        with self.assertRaises(ValueError):
            self.sup(p["id"], verdict="reject", severity="hard")

    def test_read_only_additions(self):
        for cmd in ("cmp /a /b", "/net/rcc/usr/bin/sha1sum /x", "pfctl -a X -s rules",
                    "pfctl -t X -T show", "pfctl -nvf /etc/pf.conf", "pfctl -n -f /x"):
            self.assertEqual(rc.classify(cmd).cls, "R", cmd)
        for cmd in ("pfctl -f /etc/pf.conf", "pfctl -a X -F rules", "pfctl -t X -T add 1.2.3.4",
                    "pfctl -vf /x", "/net/rcc/usr/bin/rm /x", "cmp /a"):
            self.assertEqual(rc.classify(cmd).cls, "P", cmd)

    def test_forbidden_never(self):
        r = self.req("flashit x")
        self.assertEqual(r["cls"], "F")
        for by in ("supervisor", "owner"):
            with self.assertRaises(ValueError):
                rc.record_verdict(self.store, r["id"], by, "approve", "x" * 25)
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "forbidden")

    def test_reason_length_and_by(self):
        r = self.req("touch /ramdisk/wlcp/x")
        with self.assertRaises(ValueError):
            rc.record_verdict(self.store, r["id"], "supervisor", "approve", "too short")
        with self.assertRaises(ValueError):
            rc.record_verdict(self.store, r["id"], "policy", "approve", "x" * 30)
        with self.assertRaises(ValueError):
            rc.record_verdict(self.store, r["id"], "supervisor", "approve", "x" * 30,
                              sha_prefix="ffffff")
        self.sup(r["id"], sha_prefix=r["sha256"][:8])

    def test_expiry(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        now = time.time()
        self.assertTrue(rc.evaluate(self.store, r["id"], now + 800).runnable)
        ev = rc.evaluate(self.store, r["id"], now + 901)
        self.assertEqual(ev.state, "expired")
        self.assertFalse(ev.runnable)

    def test_expiry_P_owner_late(self):
        r = self.req("touch /mnt/app/wlcp/x")
        self.sup(r["id"])
        self.own(r["id"])
        self.assertEqual(rc.evaluate(self.store, r["id"], time.time() + 1000).state, "expired")

    def test_R_expires(self):
        r = self.req("ls /")
        self.assertEqual(rc.evaluate(self.store, r["id"], time.time() + 1000).state, "expired")

    def test_single_use(self):
        r = self.req("ls /")
        self.store.append("run-start", id=r["id"], sha256=r["sha256"])
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "used")

    def test_reject_final(self):
        r = self.req("touch /mnt/app/wlcp/x")
        self.sup(r["id"], "reject")
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "rejected")
        with self.assertRaises(ValueError):
            self.sup(r["id"])
        with self.assertRaises(ValueError):
            self.own(r["id"])

    def test_owner_reject_final(self):
        r = self.req("touch /mnt/app/wlcp/x")
        self.sup(r["id"])
        self.own(r["id"], "reject")
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "rejected")

    def test_double_verdict_refused(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        with self.assertRaises(ValueError):
            self.sup(r["id"], "reject")

    def test_edit_detected_command(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        p = self.store.req_path(r["id"])
        d = json.load(open(p))
        d["cmd"] = "touch /ramdisk/wlcp/y"
        json.dump(d, open(p, "w"))
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "tampered")

    def test_edit_detected_hash_and_class(self):
        r = self.req("touch /mnt/app/wlcp/x")
        p = self.store.req_path(r["id"])
        d = json.load(open(p))
        d["cls"] = "R"
        json.dump(d, open(p, "w"))
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "tampered")

    def test_edit_cmd_and_hash_together(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        p = self.store.req_path(r["id"])
        d = json.load(open(p))
        d["cmd"] = "rm -rf /"
        d["sha256"] = rc.hashlib.sha256(d["cmd"].encode()).hexdigest()
        json.dump(d, open(p, "w"))
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "tampered")

    def test_forged_approval_in_request_file_ignored(self):
        r = self.req("touch /ramdisk/wlcp/x")
        p = self.store.req_path(r["id"])
        d = json.load(open(p))
        d["approvals"] = {"supervisor": {"verdict": "approve"}}
        json.dump(d, open(p, "w"))
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-supervisor")

    def test_journal_edit_breaks_chain(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        self.assertIsNone(self.store.verify_chain())
        data = open(self.store.journal_path).read().replace("touch /ramdisk/wlcp/x", "touch /ramdisk/wlcp/z", 1)
        open(self.store.journal_path, "w").write(data)
        self.assertIsNotNone(self.store.verify_chain())
        with self.assertRaises(rc.StateError):
            self.req("ls /")

    def test_stricter_class_on_recompute(self):
        r = self.req("touch /ramdisk/wlcp/x")
        self.sup(r["id"])
        orig = rc.classify
        try:
            rc.classify = lambda c, e="": rc.Result("P", ["pretend stricter rules"])
            ev = rc.evaluate(self.store, r["id"])
            self.assertEqual(ev.eff, "P")
            self.assertEqual(ev.state, "awaiting-owner")
            rc.classify = lambda c, e="": rc.Result("F", ["now forbidden"])
            self.assertEqual(rc.evaluate(self.store, r["id"]).state, "forbidden")
        finally:
            rc.classify = orig

    def test_request_refusals(self):
        for bad in ("ls\nls", "x" * 700, ""):
            with self.assertRaises(ValueError):
                self.req(bad)
        with self.assertRaises(ValueError):
            rc.create_request(self.store, "ls", "short")
        with self.assertRaises(ValueError):
            rc.create_request(self.store, "ls", "long enough purpose", timeout=0)

    def test_state_inside_git_refused(self):
        d = tempfile.mkdtemp(prefix="wg", dir="/tmp")
        self.addCleanup(shutil.rmtree, d, True)
        os.mkdir(os.path.join(d, ".git"))
        with self.assertRaises(rc.StateError):
            rc.Store(os.path.join(d, "state")).ensure()

    def test_modes(self):
        r = self.req("ls /")
        self.assertEqual(os.stat(self.store.journal_path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(self.store.req_path(r["id"])).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(self.store.dir).st_mode & 0o777, 0o700)

    def test_target_validation(self):
        os.environ.pop(rc.TEST_ENV, None)
        rc.validate_target("172.16.250.248", 23)
        rc.validate_target("172.16.250.248", 123)
        for h, p in (("172.16.250.248", 22), ("172.16.251.1", 23), ("10.0.0.1", 23),
                     ("127.0.0.1", 23), ("localhost", 23), ("172.16.250.248", 8080)):
            with self.subTest(h=h, p=p):
                with self.assertRaises(ValueError):
                    rc.validate_target(h, p)
        self.assertEqual(rc.validate_target("172.16.250.248", 23), "cable")
        self.assertEqual(rc.validate_target("10.173.189.1", 49152), "wifi")
        for h, p in (("10.173.189.1", 23), ("10.173.189.1", 123), ("10.173.189.2", 49152)):
            with self.assertRaises(ValueError):
                rc.validate_target(h, p)
        os.environ[rc.TEST_ENV] = "1"
        try:
            self.assertEqual(rc.validate_target("127.0.0.1", 40123), "cable")
            rc.validate_target("127.0.0.1", 40123)
            with self.assertRaises(ValueError):
                rc.validate_target("10.0.0.1", 23)
        finally:
            os.environ.pop(rc.TEST_ENV, None)


def cli(args, state, extra_env=None, stdin=subprocess.DEVNULL, timeout=60):
    env = {"PATH": os.environ.get("PATH", ""), rc.STATE_ENV: state, rc.TEST_ENV: "1"}
    env.update(extra_env or {})
    p = subprocess.run([sys.executable, "-I", SCRIPT] + args, stdin=stdin,
                       capture_output=True, text=True, env=env, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def run_pty(args, state, lines, timeout=20):
    master, slave = pty.openpty()
    env = {"PATH": os.environ.get("PATH", ""), rc.STATE_ENV: state, rc.TEST_ENV: "1"}
    p = subprocess.Popen([sys.executable, "-I", SCRIPT] + args, stdin=slave, stdout=slave,
                         stderr=slave, env=env, close_fds=True)
    os.close(slave)
    out = b""
    sent = 0
    end = time.time() + timeout
    while time.time() < end:
        r, _, _ = select.select([master], [], [], 0.2)
        if r:
            try:
                d = os.read(master, 4096)
            except OSError:
                break
            if not d:
                break
            out += d
            if sent < len(lines) and b":" in out.split(b"\n")[-1] and out.rstrip().endswith(b":"):
                os.write(master, (lines[sent] + "\n").encode())
                sent += 1
        elif p.poll() is not None:
            break
    p.wait(timeout=5)
    os.close(master)
    return p.returncode, out.decode("utf-8", "replace")


class TtyRules(unittest.TestCase):
    def setUp(self):
        self.store, self.d = mk_store()
        self.addCleanup(shutil.rmtree, self.d, True)

    def test_open_refuses_without_tty(self):
        rc_, out, err = cli(["open", "--host", "127.0.0.1", "--port", "1", "--user", "root"], self.d)
        self.assertEqual(rc_, 2)
        self.assertIn("TTY", err)

    def test_owner_refuses_without_tty(self):
        r = rc.create_request(self.store, "touch /mnt/app/wlcp/x", "a long enough purpose")
        rc.record_verdict(self.store, r["id"], "supervisor", "approve", "x" * 25)
        rc_, out, err = cli(["approve-owner", r["id"]], self.d)
        self.assertNotEqual(rc_, 0)
        self.assertIn("terminal", err)
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-owner")

    def test_owner_with_tty_wrong_and_right_prefix(self):
        r = rc.create_request(self.store, "touch /mnt/app/wlcp/x", "a long enough purpose",
                              rollback="rm it")
        rc.record_verdict(self.store, r["id"], "supervisor", "approve", "looks right and checked")
        code, out = run_pty(["approve-owner", r["id"]], self.d, ["zzzzzz"])
        self.assertNotEqual(code, 0)
        self.assertEqual(rc.evaluate(self.store, r["id"]).state, "awaiting-owner")
        self.assertIn("touch /mnt/app/wlcp/x", out)
        self.assertIn("looks right and checked", out)
        code, out = run_pty(["approve-owner", r["id"]], self.d, [r["sha256"][:6]])
        self.assertEqual(code, 0, out)
        self.assertTrue(rc.evaluate(self.store, r["id"]).runnable)
        ev = rc.evaluate(self.store, r["id"]).verdicts["owner"]
        self.assertTrue(ev["tty"].startswith("/dev/"))

    def test_owner_not_due_for_V(self):
        r = rc.create_request(self.store, "touch /ramdisk/wlcp/x", "a long enough purpose")
        code, out = run_pty(["approve-owner", r["id"]], self.d, [r["sha256"][:6]])
        self.assertNotEqual(code, 0)


class WifiTransport(unittest.TestCase):
    def test_wifi_runs_only_R(self):
        d = tempfile.mkdtemp(prefix="ww", dir="/tmp")
        self.addCleanup(shutil.rmtree, d, True)
        unit = FakeUnit(PW)
        unit.start()
        s = start_daemon(d, unit.port, {rc.TRANSPORT_ENV: "wifi"})
        self.addCleanup(s.stop)
        r = lambda *a: cli(list(a), d)
        self.assertIn("(wifi)", r("status")[1])

        def req(cmd):
            out = r("request", "--purpose", "wifi transport test purpose", "--rollback", "none", "--", cmd)[1]
            return re.search(r"id=([0-9a-f]{8})", out).group(1)
        rid = req("cat /tmp/hello")
        code, out, err = r("run", rid)
        self.assertEqual((code, out.strip()), (0, "hello world"))
        v = req("echo x > /ramdisk/wlcp/a")
        r("approve", v, "--by", "supervisor", "--verdict", "approve", "--reason", "checked exact command fully")
        n = len(unit.lines)
        code, out, err = r("run", v)
        self.assertEqual(code, 1)
        self.assertIn("cable connection or the SD card", err)
        self.assertEqual(len(unit.lines), n)
        p = req("touch /mnt/app/wlcp/x")
        r("approve", p, "--by", "supervisor", "--verdict", "approve", "--reason", "checked exact command fully")
        st = rc.Store(d)
        code, o = run_pty(["approve-owner", p], d, [rc.evaluate(st, p).req["sha256"][:6]])
        self.assertEqual(code, 0, o)
        self.assertEqual(r("run", p)[0], 1)
        self.assertEqual(len(unit.lines), n)
        ev = st.events()
        self.assertTrue(all(e["transport"] == "wifi" for e in ev if e["ev"] in ("run-start", "run-end", "session-open")))
        self.assertTrue(any(e["ev"] == "run-refused" and e["transport"] == "wifi" for e in ev))
        self.assertIsNone(st.verify_chain())


def reap(pid, fd, secs=8):
    """Drain the pty master while waiting for the daemon child to exit."""
    end = time.time() + secs
    while time.time() < end:
        try:
            done, _ = os.waitpid(pid, os.WNOHANG)
        except ChildProcessError:
            break
        if done:
            break
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                os.read(fd, 4096)
            except OSError:
                pass
    else:
        os.kill(pid, 9)
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass
    os.close(fd)


def start_daemon(d, port, extra=None):
    env = dict(os.environ)
    env[rc.STATE_ENV] = d
    env[rc.TEST_ENV] = "1"
    env.update(extra or {})
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(sys.executable, [sys.executable, "-I", SCRIPT, "open", "--host", "127.0.0.1",
                                   "--port", str(port), "--user", "root"], env)
    sockp = os.path.join(d, "sock")
    out = b""
    end = time.time() + 15
    while b"assword" not in out and time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.3)
        if r:
            out += os.read(fd, 1024)
    assert b"assword" in out, out
    os.write(fd, (PW + "\n").encode())
    end = time.time() + 20
    while time.time() < end and not os.path.exists(sockp):
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            try:
                os.read(fd, 1024)
            except OSError:
                break
    assert os.path.exists(sockp), "daemon did not come up"

    class S:
        def stop(self):
            cli(["close"], d)
            reap(pid, fd)
    return S()


class FakeUnit(threading.Thread):
    """Minimal fake telnet root shell."""

    CANNED = {
        "cat /tmp/hello": ("hello world\n", 0),
        "echo x > /ramdisk/wlcp/a": ("", 0),
        "touch /mnt/app/wlcp/x": ("", 0),
        "cat /tmp/fail": ("cat: no such file\n", 1),
    }
    HANG = ("cat /tmp/hang", "cat /tmp/hang2")

    def __init__(self, password):
        super().__init__(daemon=True)
        self.password = password
        self.srv = socket.socket()
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(1)
        self.port = self.srv.getsockname()[1]
        self.raw = bytearray()
        self.lines = []
        self.interrupts = 0
        self.saw_password = False

    def run(self):
        c, _ = self.srv.accept()
        c.sendall(b"\xff\xfd\x18\xff\xfb\x01\r\nQNX Neutrino (mmx)\r\n\r\nlogin: ")
        buf = bytearray()
        stage = "user"
        hang_nonce = None
        c.settimeout(0.2)
        while True:
            try:
                d = c.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            if not d:
                return
            self.raw += d
            buf += d
            while True:
                # strip telnet negotiation (3 bytes)
                i = buf.find(b"\xff")
                if i >= 0 and len(buf) >= i + 3:
                    del buf[i:i + 3]
                    continue
                if 3 in buf:
                    buf.remove(3)
                    self.interrupts += 1
                    if hang_nonce:
                        c.sendall(("^C\r\nwlcp-done-%s-130\r\n# " % hang_nonce).encode())
                        hang_nonce = None
                    continue
                j = buf.find(b"\r\n")
                if j < 0:
                    break
                line = bytes(buf[:j]).decode()
                del buf[:j + 2]
                if stage == "user":
                    c.sendall(b"Password: ")
                    stage = "pw"
                elif stage == "pw":
                    if line == self.password:
                        self.saw_password = True
                        c.sendall(b"\r\n# ")
                        stage = "shell"
                    else:
                        c.sendall(b"\r\nLogin incorrect\r\n\r\nlogin: ")
                        stage = "user"
                else:
                    self.lines.append(line)
                    c.sendall((line + "\r\n").encode())
                    if line == "echo wlcp-ready-$$":
                        c.sendall(b"wlcp-ready-4242\r\n# ")
                        continue
                    m = re.match(r"^(.*?);? ?echo wlcp-done-(\w+)-\$\?$", line)
                    if not m:
                        c.sendall(b"# ")
                        continue
                    cmd, nonce = m.group(1), m.group(2)
                    if cmd in self.HANG:
                        hang_nonce = nonce
                        continue
                    out, code = self.CANNED.get(cmd, ("", 0))
                    c.sendall((out.replace("\n", "\r\n") + "wlcp-done-%s-%d\r\n# " % (nonce, code)).encode())


class EndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d = tempfile.mkdtemp(prefix="we", dir="/tmp")
        cls.store = rc.Store(cls.d)
        cls.unit = FakeUnit(PW)
        cls.unit.start()
        env = dict(os.environ)
        env[rc.STATE_ENV] = cls.d
        env[rc.TEST_ENV] = "1"
        pid, fd = pty.fork()
        if pid == 0:
            os.execve(sys.executable, [sys.executable, "-I", SCRIPT, "open", "--host", "127.0.0.1",
                                       "--port", str(cls.unit.port), "--user", "root"], env)
        cls.pid, cls.fd = pid, fd
        out = b""
        end = time.time() + 15
        while b"assword" not in out and time.time() < end:
            r, _, _ = select.select([fd], [], [], 0.3)
            if r:
                out += os.read(fd, 1024)
        assert b"assword" in out, out
        os.write(fd, (PW + "\n").encode())
        end = time.time() + 20
        while time.time() < end and not os.path.exists(cls.store.sock):
            r, _, _ = select.select([fd], [], [], 0.2)
            if r:
                try:
                    os.read(fd, 1024)
                except OSError:
                    break
        assert os.path.exists(cls.store.sock), "daemon did not come up"

    @classmethod
    def tearDownClass(cls):
        cli(["close"], cls.d)
        reap(cls.pid, cls.fd)
        shutil.rmtree(cls.d, True)

    def request(self, cmd, *extra):
        code, out, err = cli(["request", "--purpose", "end to end test purpose", "--rollback",
                              "none needed", *extra, "--", cmd], self.d)
        m = re.search(r"id=([0-9a-f]{8})", out)
        return code, (m.group(1) if m else None), out

    def approve(self, rid):
        return cli(["approve", rid, "--by", "supervisor", "--verdict", "approve", "--reason",
                    "checked the exact command against the purpose", "--reviewer", "rev"], self.d)

    def test_10_status(self):
        code, out, err = cli(["status"], self.d)
        self.assertEqual(code, 0)
        self.assertIn("session: open", out)
        # telnet options were refused: DONT for WILL ECHO, WONT for DO TTYPE
        self.assertIn(b"\xff\xfe\x01", bytes(self.unit.raw))
        self.assertIn(b"\xff\xfc\x18", bytes(self.unit.raw))

    def test_20_R_run_and_single_use(self):
        code, rid, out = self.request("cat /tmp/hello")
        self.assertIn("class=R", out)
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 0, err)
        self.assertEqual(out.strip(), "hello world")
        self.assertIn("status=done exit=0", err)
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 1)
        self.assertIn("used", err)

    def test_21_exit_code(self):
        code, rid, out = self.request("cat /tmp/fail")
        code, out, err = cli(["run", rid], self.d)
        self.assertIn("exit=1", err)
        self.assertIn("no such file", out)

    def test_30_V_needs_approval(self):
        code, rid, out = self.request("echo x > /ramdisk/wlcp/a")
        self.assertIn("class=V", out)
        before = len(self.unit.lines)
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 1)
        self.assertEqual(len(self.unit.lines), before)
        self.assertEqual(self.approve(rid)[0], 0)
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 0, err)
        self.assertEqual(self.unit.lines[-1], "echo x > /ramdisk/wlcp/a; echo wlcp-done-%s-$?" %
                         re.search(r"wlcp-done-(\w+)-", self.unit.lines[-1]).group(1))

    def test_40_P_flow(self):
        code, rid, out = self.request("touch /mnt/app/wlcp/x")
        self.assertIn("class=P", out)
        self.assertEqual(self.approve(rid)[0], 0)
        before = len(self.unit.lines)
        self.assertEqual(cli(["run", rid], self.d)[0], 1)  # owner missing
        self.assertEqual(len(self.unit.lines), before)
        code, o = run_pty(["approve-owner", rid], self.d, [rid and rc.evaluate(self.store, rid).req["sha256"][:6]])
        self.assertEqual(code, 0, o)
        self.assertEqual(cli(["run", rid], self.d)[0], 0)

    def test_50_forbidden(self):
        code, rid, out = self.request("flashit /dev/x")
        self.assertEqual(code, 3)
        self.assertIn("class=F", out)
        self.assertNotEqual(self.approve(rid)[0], 0)
        before = len(self.unit.lines)
        self.assertEqual(cli(["run", rid], self.d)[0], 1)
        self.assertEqual(len(self.unit.lines), before)

    def test_55_daemon_rejects_free_text(self):
        s = socket.socket(socket.AF_UNIX)
        s.connect(self.store.sock)
        s.sendall(b"ls /\n")
        data = b""
        while True:
            d = s.recv(1000)
            if not d:
                break
            data += d
        self.assertIn(b"only", data)
        self.assertNotIn("ls /", self.unit.lines)

    def test_60_interrupt_when_allowed(self):
        code, rid, out = self.request("cat /tmp/hang", "--timeout", "1", "--allow-interrupt")
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 3)
        self.assertIn("interrupted", err)
        self.assertEqual(self.unit.interrupts, 1)

    def test_70_timeout_sends_nothing_more_and_blocks(self):
        n0 = self.unit.interrupts
        code, rid, out = self.request("cat /tmp/hang2", "--timeout", "1")
        code, out, err = cli(["run", rid], self.d)
        self.assertEqual(code, 3)
        self.assertIn("timeout", err)
        self.assertEqual(self.unit.interrupts, n0)
        n = len(self.unit.lines)
        code, rid2, out = self.request("cat /tmp/hello")
        code, out, err = cli(["run", rid2], self.d)
        self.assertEqual(code, 1)
        self.assertIn("timed out", err)
        self.assertEqual(len(self.unit.lines), n)
        self.assertIn("BUSY", cli(["status"], self.d)[1])

    def test_90_records(self):
        self.assertTrue(self.unit.saw_password)
        pwb = PW.encode()
        hits = []
        for root, _, files in os.walk(self.d):
            for f in files:
                p = os.path.join(root, f)
                if os.path.isfile(p):
                    with open(p, "rb") as fh:
                        data = fh.read()
                    if pwb in data:
                        hits.append(p)
        self.assertEqual(hits, [])
        tx = os.listdir(self.store.tx_dir)
        self.assertEqual(len(tx), 1)
        tp = os.path.join(self.store.tx_dir, tx[0])
        self.assertEqual(os.stat(tp).st_mode & 0o777, 0o600)
        text = open(tp).read()
        self.assertIn("RX hello world", text)
        self.assertIn("TX cat /tmp/hello; echo wlcp-done-", text)
        self.assertNotIn("Password", text)
        self.assertNotIn("login:", text)
        j = open(self.store.journal_path).read()
        for ev in ("session-open", '"ev":"request"', "run-start", "run-end", "run-refused",
                   '"by":"supervisor"', '"by":"owner"', '"by":"policy"', '"reviewer":"rev"'):
            self.assertIn(ev, j)
        code, out, err = cli(["report"], self.d)
        self.assertEqual(code, 0)
        self.assertIn("journal chain: OK", out)
        self.assertIn("| ", out)
        self.assertIn("hello world", out)
        first = [e for e in self.store.events() if e["ev"] == "request"][2]["id"]
        code, out, err = cli(["report", "--since", first, "--brief"], self.d)
        self.assertNotIn("cat /tmp/hello", out.split("REQUEST")[0])
        self.assertEqual(os.stat(self.store.journal_path).st_mode & 0o777, 0o600)

    def test_95_show_and_pending(self):
        code, rid, out = self.request("touch /ramdisk/wlcp/q")
        code, out, err = cli(["show", rid], self.d)
        self.assertIn("awaiting-supervisor", out)
        self.assertIn(rid, cli(["pending"], self.d)[1])


if __name__ == "__main__":
    unittest.main()

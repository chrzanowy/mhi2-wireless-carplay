# SPDX-License-Identifier: GPL-3.0-or-later
# title: the builder's refusals, the identity derivation, what a real build carries
# runs: once
# quick: yes
use build; build_inputs "$W"
# the builder: refusals that never print a value of a template; the in-session link keys; the pins; never into the repository
PYC - "$R" "$W" <<'PYEOF' && ok "builder: templates with an identity key or a secret, that move a card path, turn a test feature on, name an unknown key, disagree with each other (session port) or use a port the firewall does not open are refused without any value; other templates for test builds only; the identity derivation; session_port, ident_route_guidance and iap2_session accepted" || bad "builder refusals"
import os, pathlib, re, shutil, sys
R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
SECRET = "SeCrEtVaLuE4242"
wbase = (R / "card/templates/wlcpd.conf").read_bytes(); abase = (R / "card/templates/airplayd.conf").read_bytes()
fk = dict(test_build=True, wlcpd_bin=W / "fake-wlcpd", airplayd_bin=W / "fake-rxd", bonjour_bin=W / "fake-rxd", bridge_lib=W / "fake-lib")
def gen(wconf=wbase, aconf=abase, **kw):
    a = W / "t-ap.conf"; a.write_bytes(aconf); w = W / "t-wd.conf"; w.write_bytes(wconf)
    o = W / "never"; shutil.rmtree(o, ignore_errors=True)
    args = dict(fk); args.update(kw)
    C.generate(o, wlcpd_tpl=args.pop("wlcpd_tpl", w), airplayd_tpl=args.pop("airplayd_tpl", a), **args)
    return o
def refused(want, **kw):
    try:
        gen(**kw)
    except SystemExit as e:
        m = str(e); assert want in m and SECRET not in m, (want, m); return
    raise AssertionError("accepted: " + want)
S = SECRET.encode()
for k in C.IDENTITY_KEYS["wlcpd"]:
    refused("sets %s, a key of the per-car identity" % k, wconf=wbase + b"%s = %s\n" % (k.encode(), S))
for k in C.IDENTITY_KEYS["airplayd"]:
    refused("sets %s, a key of the per-car identity" % k, aconf=abase + b"%s = %s\n" % (k.encode(), S))
for k in C.NEVER_IN_TEMPLATE["wlcpd"]:
    refused("sets %s, a secret" % k, wconf=wbase + b"  %s=%s\n" % (k.encode(), S))
refused("sets pid_path", wconf=wbase + b"pid_path = /tmp/%s\n" % S)
refused("sets bridge_port", wconf=wbase + b"bridge_port = 4242\n")
refused("has no '='", wconf=wbase + b"%s\n" % S)
refused("too large", wconf=wbase + b"# " + b"x" * 290 + b"\n" + (b"# " + b"y" * 200 + b"\n") * 75)
refused("session_port equals bridge_port", wconf=wbase + b"session_port = 57342\n")
refused("session_port is not airplayd's iap2_session_port", wconf=wbase + b"session_port = 0\n")
refused("session_port is not airplayd's iap2_session_port", aconf=abase + b"iap2_session_port = 57399\n")
refused("a placeholder without a value", aconf=abase + b"main_fps = @@main_fps@@\n")
refused("sets pi_file", aconf=abase + b"pi_file = /mnt/app/wlcp/pairing/%s\n" % S)
refused("sets hmi_session_path", aconf=abase + b"hmi_session_path = /ramdisk/%s\n" % S)
refused("test setting", aconf=abase + b"test_hooks = yes\n")
refused("test setting", aconf=abase + b"auth_signer = fake\n")
refused("test setting", aconf=abase + b"allow_ephemeral_ports = yes\n")
refused("unknown key secret_key_x", aconf=abase + b"secret_key_x = 1\n")
refused("has no '='", aconf=abase + b"%s\n" % S)
refused("event_port is not a TCP port the hotspot firewall opens", aconf=abase + b"event_port = 5002\n")
refused("screen_port is not a TCP port", aconf=abase + b"screen_port = 0\n")
refused("keepalive_port is not a UDP port", aconf=abase + b"keepalive_port = 5020\n")
refused("audio_port_base is not a UDP port", aconf=abase + b"audio_port_base = 7071\n")
refused("data_port is not a TCP port", aconf=abase + b"data_port = 6020\n")
refused("test builds only", test_build=False)
refused("test builds only", test_build=False, bridge_lib=None, wlcpd_bin=None, airplayd_bin=None, bonjour_bin=None)
# accepted: the in-session link off on both sides, on with another port
gen(wconf=wbase.replace(b"session_port = 57343\n", b""), aconf=abase.replace(b"iap2_session = yes\n", b"iap2_session = no\n"))
o = gen(wconf=wbase + b"session_port = 57400\nident_route_guidance_bt = no\n", aconf=abase + b"iap2_session_port = 57400\n")
bj = (o / "payload/bt/wlcp-bonjour.conf").read_text()
assert "\ntxt.features = 0x44540380,0x61\n" in bj and not re.search(r"(?m)^(name|device_id|host_name) *=", bj), bj
assert C.fw_ports() == ({5000, 5001, 6030, 6031, 7001}, {5353, 6020, 7010, 7070, 7071, 7072, 7073, 7074, 7075}), C.fw_ports()
tpl = W / "fw-tpl.sh"
for bad_tpl, want in ((b"FW_UDP='5353'\n", "FW_TCP must be set exactly once"), (b"FW_TCP='5000, 5000'\nFW_UDP='5353'\n", "bad or repeated"),
                      (b"FW_TCP='5000, 5001, 6030, 6031, 7001'\nFW_UDP='6020, 7010, 7070, 7071, 7072, 7073, 7074, 7075'\n", "lacks 5353")):
    tpl.write_bytes(bad_tpl)
    try:
        C.rx_fw_check({}, tpl); raise AssertionError("accepted template: " + want)
    except SystemExit as e:
        assert want in str(e), str(e)
nokey = re.sub(rb"(?m)^start_public_key_file = .*\n", b"", wbase)
for tgt, conf, want in (("127.0.0.1:7100", wbase, "not a usable"), ("10.173.189.20", wbase, "IPv4:PORT"), ("10.173.189.20:7100", nokey, "start_public_key")):
    try:
        gen(wconf=conf, start_target=tgt); raise AssertionError("accepted " + tgt)
    except SystemExit as e:
        assert want in str(e), (tgt, str(e))
# the identity of a fresh unit: the derivation (locally administered unicast, XOR 0x5A), refusals of bad addresses
i = C.identity_from_bt("02:00:00:00:00:01")
assert i["wlcpd"] == (b"name = MHI2 CarPlay\nmodel = MHI2-WCP\nmanufacturer = mhi2-wireless-carplay\nserial = WL020000000001\nfirmware = 1.0\n"
                      b"hardware = MHI2\nbt_addr = 02:00:00:00:00:01\nstart_device_id = 02:5A:5A:5A:5A:5B\n"), i["wlcpd"]
assert i["airplayd"] == b"name = MHI2 CarPlay\nmodel = MHI2-WCP\nmanufacturer = mhi2-wireless-carplay\ndevice_id = 02:5A:5A:5A:5A:5B\nbt_id = 02:00:00:00:00:01\n"
assert i["wlcp-bonjour"] == b"name = MHI2 CarPlay\ndevice_id = 02:5A:5A:5A:5A:5B\n"
assert C.identity_from_bt("FD:FF:00:A5:5A:10")["airplayd"].split(b"device_id = ")[1][:17] == b"FE:A5:5A:FF:00:4A"
assert C.identity_from_bt("FD:FF:00:A5:5A:10")["airplayd"].split(b"bt_id = ")[1][:17] == b"FD:FF:00:A5:5A:10"
for bad in ("02:00:00:00:00:0g", "02:00:00:00:00:01\n", "02-00-00-00-00-01", "00:00:00:00:00:00", "FF:FF:FF:FF:FF:FF", "02:00:00:00:00:0a"):
    try:
        C.identity_from_bt(bad); raise AssertionError("accepted " + repr(bad))
    except ValueError:
        pass
# never into the repository; a real build carries exactly the pinned prebuilt files and the templates
try:
    C.generate(R / "card/never-out"); raise AssertionError("output inside the repository accepted")
except SystemExit as e:
    assert "outside the repository" in str(e) and not (R / "card/never-out").exists()
for pin in (C.PINNED_BRIDGE_LIB, C.PINNED_WLCPD, C.PINNED_AIRPLAYD, C.PINNED_BONJOUR):
    ld = W / ("libs-" + pin[0]); shutil.rmtree(ld, ignore_errors=True); shutil.copytree(R / "prebuilt", ld); shutil.copy(C.FW.prebuilt / C.PINNED_BRIDGE_LIB[0], ld)
    (ld / pin[0]).write_bytes(b"x" + (ld / pin[0]).read_bytes())
    try:
        C.generate(W / ("never-" + pin[0]), libdir=ld); raise AssertionError("unpinned " + pin[0])
    except SystemExit as e:
        assert "is not the pinned" in str(e), str(e)
os.environ["WLCP_STAMP"] = "202611282145"   # a real build from a tree under test may be uncommitted
C.generate(W / "real")
for n in ("airplayd", "wlcp-bonjour", "wlcpd", "libwlcp_bthook_bridge.so"):
    assert (W / "real/payload/bt" / n).read_bytes() == ((C.FW.prebuilt if n.endswith(".so") else R / "prebuilt") / n).read_bytes(), n
assert (W / "real/payload/bt/wlcpd.conf").read_bytes() == wbase
_v = (W / "real/wlcp.sh").read_text().split('WLCP_VERSION="', 1)[1].split('"', 1)[0]
assert re.match(r"^wlcp-20[0-9]{10}$", _v), _v
PYEOF
part_end

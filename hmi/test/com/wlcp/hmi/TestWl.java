/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import java.io.File;
import java.io.FileOutputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import org.dsi.ifc.smartphoneintegration.Device;

/**
 * Host tests of package wl with the real factory classes Device and DSIProxyInterceptor from the converted MU1161 jar and
 * a fake SiPort in place of the factory DSI proxy. Usage: TestWl (class path: tests, wl jar, stock jar).
 */
public final class TestWl {
    static int checks;
    static final String SI = FactorySi.SI;
    static final String SIL = FactorySi.SIL;
    static final int ID_CONNECT = 11, ID_DISCONNECT = 12, ID_LIST = 21, ID_STATE = 22;

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    /** The factory side: records what reaches the HMI and calls the listener interceptor like the factory does. */
    static final class FakePort implements SiPort {
        final List<String> events = new ArrayList<>();
        DSIProxyInterceptor service, listener;
        boolean reentrant = true;
        RuntimeException failPublish;
        int[] ids = {ID_CONNECT, ID_DISCONNECT, ID_LIST, ID_STATE};

        public int[] resolveIds() {
            return ids;
        }

        public void install(DSIProxyInterceptor s, DSIProxyInterceptor l) {
            service = s;
            listener = l;
            events.add("install");
        }

        public void uninstall(DSIProxyInterceptor s, DSIProxyInterceptor l) {
            check(s == service && l == listener, "uninstall the installed interceptors");
            service = null;
            listener = null;
            events.add("uninstall");
        }

        public void publishDevices(Device[] list) {
            if (failPublish != null) throw failPublish;
            Object[] args = {list, 1};
            if (reentrant && listener != null) {
                // the factory notification path passes our own update through the listener interceptors again
                check(listener.before(SIL, 0, ID_LIST, args), "own list passes");
                check(args[0] == list, "own list unchanged by our interceptor");
            }
            events.add("list " + describe(list));
        }

        final List<String> seeds = new ArrayList<>();
        RuntimeException failSeed;

        public String ensureKnown(int deviceId, String name, int type, String address, int method) {
            if (failSeed != null) throw failSeed;
            seeds.add(deviceId + ":" + name + ":" + type + ":" + address + ":" + method + " before list " + events.size());
            return "added with last method " + method;
        }

        public void reportState(int deviceId, int state, int method) {
            Object[] args = {deviceId, state, method, 1};
            if (reentrant && listener != null) check(listener.before(SIL, 0, ID_STATE, args), "own state passes");
            events.add("state " + deviceId + " " + state + " " + method);
        }

        String take() {
            String s = String.join("; ", events);
            events.clear();
            return s;
        }
    }

    static String describe(Device[] list) {
        StringBuilder b = new StringBuilder("[");
        for (Device d : list) {
            if (b.length() > 1) b.append(',');
            b.append(d.deviceID).append(':').append(d.deviceName).append(':').append(d.connectionType).append(':')
                    .append(d.deviceAddress).append(':').append(d.connectionMethod);
        }
        return b.append(']').toString();
    }

    static final class Env {
        final File dir;
        final File session, request, state, kill, log;
        final FakePort port = new FakePort();
        final WlRuntime rt;
        final WlFiles files;
        final int udpPort;
        final DatagramSocket udp;
        long now = 1_000_000L;

        Env() throws Exception {
            this(null, null);
        }

        Env(Identity.Probe identity, String expected) throws Exception {
            dir = Files.createTempDirectory("wlhmi").toFile();
            new File(dir, "ramdisk/wlcp/hmi").mkdirs();
            new File(dir, "persist").mkdirs();
            session = new File(dir, "ramdisk/wlcp/hmi/session");
            request = new File(dir, "ramdisk/wlcp/hmi/request");
            state = new File(dir, "ramdisk/wlcp/hmi/state");
            kill = new File(dir, "persist/HMI_DISABLED");
            log = new File(dir, "ramdisk/wlcp/hmi.log");
            udp = new DatagramSocket(0, java.net.InetAddress.getByName("127.0.0.1"));
            udp.setSoTimeout(2000);
            udpPort = udp.getLocalPort();
            files = new WlFiles(session.getPath(), request.getPath(), state.getPath(), kill.getPath(), log.getPath(), udpPort);
            rt = new WlRuntime(port, null, files, now, identity, expected);
        }

        void writeSession(String text) throws Exception {
            File tmp = new File(session.getPath() + ".new");
            try (FileOutputStream o = new FileOutputStream(tmp)) {
                o.write(text.getBytes(StandardCharsets.UTF_8));
            }
            check(tmp.renameTo(session), "session rename");
            session.setLastModified(System.currentTimeMillis() - 1000L * (sessionWrites++ % 7)); // a new mtime each write
        }

        int sessionWrites;

        void step() {
            now += 500;
            rt.step(now);
        }

        String nativeList(Device... list) {
            Object[] args = {list, 1};
            check(port.listener.before(SIL, 0, ID_LIST, args), "native list passes");
            return describe((Device[]) args[0]);
        }

        boolean hmi(int method, int... ints) {
            Object[] args = new Object[ints.length];
            for (int i = 0; i < ints.length; i++) args[i] = ints[i];
            return port.service.before(SI, 0, method, args);
        }

        String udp() throws Exception {
            DatagramPacket p = new DatagramPacket(new byte[256], 256);
            udp.receive(p);
            return new String(p.getData(), 0, p.getLength(), StandardCharsets.UTF_8);
        }

        String read(File f) throws Exception {
            return f.exists() ? new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8) : "";
        }
    }

    static final String OFFER = "v=1\nid=s1\nstate=offered\nname=Test iPhone\nbt=a1b2c3d4e5f6\n";
    static final String UP = "v=1\nid=s1\nstate=up\nname=Test iPhone\nbt=A1:B2:C3:D4:E5:F6\n";
    static final String OURS = "22348:Test iPhone:2:02:57:4C:43:50:01:4";

    public static void main(String[] args) throws Exception {
        sessionParsing();
        stateMachine();
        noSessionNothingHappens();
        fullSession();
        userDisconnect();
        wiredWins();
        killSwitch();
        staleSession();
        clash();
        faults();
        sameAddress();
        identity();
        hfpDrop();
        a2dpDrop();
        factoryBt();
        logFiles();
        consentSeed();
        factoryConsent();
        System.out.println("WL_HOST_TESTS_PASS " + checks);
    }

    static Session parse(String s) {
        byte[] b = s.getBytes(StandardCharsets.UTF_8);
        return Session.parse(b, b.length);
    }

    static void sessionParsing() {
        Session s = parse(OFFER);
        check(s != null && !s.up && s.id.equals("s1") && s.name.equals("Test iPhone") && s.address.equals("A1:B2:C3:D4:E5:F6"),
                "offered session");
        check(parse(UP.replace("\n", "\r\n")).up, "CRLF, up");
        check(parse("v=2\nid=s1\nstate=up\nbt=a1b2c3d4e5f6\n") == null, "unknown version");
        check(parse("v=1\nid=s 1\nstate=up\nbt=a1b2c3d4e5f6\n") == null, "bad id");
        check(parse("v=1\nid=s1\nstate=maybe\nbt=a1b2c3d4e5f6\n") == null, "bad state");
        check(parse("v=1\nid=s1\nstate=up\nbt=a1b2c3d4e5\n") == null, "short bt");
        check(parse("v=1\nid=s1\nstate=up\nbt=a1b2c3d4e5fg\n") == null, "bad bt");
        check(parse("v=1\nid=s1\nstate=up\n") == null, "missing bt");
        check(parse("v=1\nid=s1\nstate=up\nbt=a1-b2-c3-d4-e5-f6\nfuture=x\n").name.equals("iPhone"), "default name, extra key");
        check(parse("v=1\nid=s1\nstate=up\nbt=a1b2c3d4e5f6\nname=\u0001A\u007fB\n").name.equals("AB"), "control chars dropped");
        StringBuilder big = new StringBuilder(OFFER);
        while (big.length() <= Session.MAX_BYTES) big.append("pad=xxxxxxxxxxxxxxxxxxxxxxxx\n");
        check(parse(big.toString()) == null, "oversize");
        String longName = "v=1\nid=s1\nstate=up\nbt=a1b2c3d4e5f6\nname=" + "x".repeat(100) + "\n";
        check(parse(longName).name.length() == Session.MAX_NAME, "name cut");
        check(Session.parse(new byte[0], 0) == null && Session.parse(null, 5) == null, "empty");
    }

    static void stateMachine() {
        WlState m = new WlState();
        WlState.Out o = new WlState.Out();
        Session off = parse(OFFER), up = parse(UP);
        m.onSession(off, 0, o);
        check(m.state() == WlState.OFFERED && o.publish && o.reportCount == 0 && m.visible(), "offered: listed");
        o.clear();
        m.onSession(off, 500, o);
        check(!o.publish && o.reportCount == 0, "same snapshot: nothing");
        m.onHmiConnect(1000, o);
        check(m.state() == WlState.CONNECTING && "connect".equals(o.request) && "s1".equals(o.requestSession), "connect request");
        o.clear();
        m.onHmiConnect(1100, o);
        check(o.request == null, "second connect ignored");
        m.onSession(up, 1500, o);
        check(m.state() == WlState.CONNECTED && o.reportCount == 2 && o.reports[0] == 2 && o.reports[1] == 1, "STARTED then CONNECTED");
        o.clear();
        m.onSession(off, 2000, o);
        check(m.state() == WlState.OFFERED && o.reportCount == 1 && o.reports[0] == 0 && m.visible(), "receiver down, phone offered");
        o.clear();
        m.onHmiConnect(3000, o);
        m.onTick(3000 + WlState.CONNECT_TIMEOUT_MS + 1, o);
        check(m.state() == WlState.OFFERED && o.reportCount == 1 && o.reports[0] == WlState.DSI_FAILED_TIMEOUT, "connect timeout");
        o.clear();
        m.onSession(null, 40000, o);
        check(m.state() == WlState.NONE && o.publish && !m.visible() && o.reportCount == 0, "gone while offered: hidden, no report");
        o.clear();
        m.onSession(up, 41000, o);
        check(m.state() == WlState.CONNECTED && o.publish && o.reportCount == 2, "phone comes up directly (no HMI connect)");
        o.clear();
        m.onSession(parse(UP.replace("id=s1", "id=s2")), 42000, o);
        check(m.state() == WlState.CONNECTED && o.reportCount == 3 && o.reports[0] == 0 && o.reports[1] == 2, "new session id: old ended first");
        o.clear();
        m.onSession(null, 43000, o);
        check(m.state() == WlState.NONE && o.reportCount == 1 && o.reports[0] == 0 && o.publish, "gone while connected");
    }

    static void noSessionNothingHappens() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        check(e.port.take().equals("install"), "attach installs the interceptors");
        for (int i = 0; i < 5; i++) e.step();
        check(e.port.take().isEmpty(), "no session: nothing reaches the HMI");
        Device usb = new Device(3, "USB phone", 1, "usb-serial", 4);
        check(e.nativeList(usb).equals("[3:USB phone:1:usb-serial:4]"), "no session: native list unchanged");
        check(e.hmi(ID_CONNECT, 3, 4), "native connectDevice passes");
        check(e.hmi(ID_DISCONNECT, 3), "native disconnectDevice passes");
        check(!e.request.exists() && !e.state.exists(), "no session: no files written");
        e.rt.detach();
        check(e.port.take().equals("uninstall"), "detach uninstalls");
    }

    static void fullSession() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.port.take();
        Device usb = new Device(3, "Other", 1, "usb-serial", 8);
        e.nativeList(usb);
        e.writeSession(OFFER);
        e.step();
        check(e.port.take().equals("list [3:Other:1:usb-serial:8," + OURS + "]"), "offered: list with our device after native");
        check(e.read(e.state).contains("state=OFFERED") && e.read(e.state).contains("listed=1"), "state file OFFERED");
        check(e.nativeList(usb).equals("[3:Other:1:usb-serial:8," + OURS + "]"), "native list update merged");
        check(e.nativeList(usb, new Device(WlRuntime.DEVICE_ID + 1, "x", 1, "y", 4)).endsWith(OURS + "]"), "merged at the end");
        e.nativeList(usb);
        check(!e.hmi(ID_CONNECT, WlRuntime.DEVICE_ID, 4), "connectDevice(our id) swallowed");
        e.step();
        String req = e.read(e.request);
        check(req.contains("seq=1\nreq=connect\nid=s1\n") && req.startsWith("v=1\nhmi="), "request file connect");
        check(e.udp().equals("WLHMI 1 1 connect s1\n"), "UDP nudge");
        check(e.read(e.state).contains("state=CONNECTING"), "state file CONNECTING");
        check(e.port.take().isEmpty(), "connecting: nothing to the HMI yet");
        e.writeSession(UP);
        e.step();
        check(e.port.take().equals("state 22348 2 4; state 22348 1 4"), "STARTED, CONNECTED after the receiver is up");
        check(e.rt.stateCode() == WlState.CONNECTED, "CONNECTED");
        e.session.delete();
        e.step();
        check(e.port.take().equals("state 22348 0 4; list [3:Other:1:usb-serial:8]"), "session file gone: DISCONNECTED, then list without ours");
        check(e.rt.stateCode() == WlState.NONE && !e.rt.listed(), "NONE");
    }

    static void userDisconnect() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.writeSession(UP);
        e.step();
        check(e.port.take().equals("install; list [" + OURS + "]; state 22348 2 4; state 22348 1 4"), "up at once: list, then states");
        check(!e.hmi(ID_DISCONNECT, WlRuntime.DEVICE_ID), "disconnectDevice(our id) swallowed");
        e.step();
        check(e.port.take().equals("state 22348 0 4; list []"), "user disconnect: DISCONNECTED, device hidden");
        check(e.read(e.request).contains("req=disconnect\nid=s1"), "disconnect request");
        check(e.udp().equals("WLHMI 1 1 disconnect s1\n"), "UDP disconnect");
        e.writeSession(UP);
        e.step();
        check(e.port.take().isEmpty() && e.rt.stateCode() == WlState.ENDED, "same session id stays ENDED");
        check(!e.hmi(ID_CONNECT, WlRuntime.DEVICE_ID, 4), "stale connect for our id still swallowed");
        e.step();
        check(e.port.take().isEmpty() && !e.request.getPath().isEmpty() && e.read(e.request).contains("seq=1"), "ENDED: no new request");
        e.writeSession(OFFER.replace("id=s1", "id=s2"));
        e.step();
        check(e.port.take().equals("list [" + OURS + "]") && e.rt.stateCode() == WlState.OFFERED, "new session id: offered again");
    }

    static void wiredWins() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.writeSession(UP);
        e.step();
        e.port.take();
        Object[] st = {3, 1, 4, 1};
        check(e.port.listener.before(SIL, 0, ID_STATE, st), "native state passes");
        e.step();
        check(e.port.take().equals("state 22348 0 4; list []"), "USB device CONNECTED: ours ends and hides");
        check(e.read(e.request).contains("req=disconnect"), "daemons told to disconnect");
        Object[] st2 = {3, 0, 4, 1};
        e.port.listener.before(SIL, 0, ID_STATE, st2);
        e.step();
        check(e.port.take().equals("list [" + OURS + "]; state 22348 2 4; state 22348 1 4"), "USB gone: ours back (session still up)");
    }

    static void killSwitch() throws Exception {
        Env e = new Env();
        e.kill.createNewFile();
        e.rt.attach(false);
        check(e.port.take().isEmpty() && e.rt.isOff() && e.port.service == null, "kill switch at start: nothing installed");
        e.writeSession(UP);
        e.step();
        check(e.port.take().isEmpty(), "kill switch: nothing ever");

        Env f = new Env();
        f.rt.attach(false);
        f.writeSession(UP);
        f.step();
        f.port.take();
        DSIProxyInterceptor svc = f.port.service, lst = f.port.listener;
        f.kill.createNewFile();
        f.step();
        check(f.port.take().equals("state 22348 0 4; list []; uninstall"), "kill switch later: DISCONNECTED, hidden, uninstalled");
        check(f.rt.isOff() && f.read(f.state).contains("state=OFF"), "off, state file");
        Object[] a = {WlRuntime.DEVICE_ID, 4};
        check(svc.before(SI, 0, ID_CONNECT, a), "after off: our id passes (interceptor left over in a factory copy)");
        Device[] l = {new Device(1, "a", 1, "b", 4)};
        Object[] b = {l, 1};
        check(lst.before(SIL, 0, ID_LIST, b) && b[0] == l, "after off: list unchanged");
        f.kill.delete();
        f.rt.attach(false);
        check(f.port.take().isEmpty(), "off until the next start");
    }

    static void staleSession() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.writeSession(UP);
        e.step();
        e.port.take();
        for (int i = 0; i < 29; i++) e.step();   // 14.5 s without a new mtime
        check(e.port.take().isEmpty(), "within 15 s: still up");
        e.step();
        e.step();
        check(e.port.take().equals("state 22348 0 4; list []"), "stale: ended");
        check(e.read(e.log).contains("stale"), "stale logged");
        e.writeSession(UP);
        e.step();
        check(e.port.take().equals("list [" + OURS + "]; state 22348 2 4; state 22348 1 4"), "fresh again: back");
    }

    static void clash() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.writeSession(OFFER);
        e.step();
        e.port.take();
        Device[] l = {new Device(WlRuntime.DEVICE_ID, "native", 1, "x", 4)};
        Object[] a = {l, 1};
        check(e.port.listener.before(SIL, 0, ID_LIST, a) && a[0] == l, "clash: native list passes unchanged");
        e.step();
        check(e.rt.isOff() && e.rt.offReason().contains("our id"), "clash: off");
        check(e.port.take().equals("list []; uninstall"), "clash: ours removed, uninstalled");
    }

    static void faults() throws Exception {
        Env e = new Env();
        e.port.ids = new int[] {1, 1, 2, 3};
        e.rt.attach(false);
        check(e.rt.isOff() && e.port.take().isEmpty(), "unusable method ids: nothing installed");

        Env f = new Env();
        f.rt.attach(false);
        f.writeSession(OFFER);
        f.port.failPublish = new IllegalStateException("no SI notification listener yet");
        f.step();
        check(!f.rt.isOff() && f.read(f.log).contains("publish failed"), "publish failure: logged, still on");
        f.rt.fault("test", new RuntimeException("boom"));
        Object[] a = {WlRuntime.DEVICE_ID, 4};
        check(f.port.service.before(SI, 0, ID_CONNECT, a), "fault: passes at once (before the cleanup)");
        f.port.failPublish = null;
        f.step();
        check(f.rt.isOff() && f.port.take().endsWith("uninstall"), "fault: off and uninstalled on the poll thread");

        Env g = new Env();
        g.rt.attach(false);
        g.writeSession(OFFER);
        g.step();
        Object[] bad = {"not a device list", 1};
        check(g.port.listener.before(SIL, 0, ID_LIST, bad) && "not a device list".equals(bad[0]), "odd arguments pass");
        check(g.port.listener.before("org.other.Listener", 0, ID_LIST, new Object[] {new Device[0], 1}), "other interface passes");
        check(g.port.service.before(SI, 1, ID_CONNECT, new Object[] {WlRuntime.DEVICE_ID, 4}), "other instance passes");
        check(!g.rt.isOff(), "odd arguments are no fault");
    }

    static void sameAddress() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.writeSession(OFFER);
        e.step();
        e.port.take();
        Device same = new Device(5, "Test wired", 1, "a1:b2:c3:d4:e5:f6", 4);
        check(e.nativeList(same).equals("[5:Test wired:1:a1:b2:c3:d4:e5:f6:4]"), "native device with the same address: ours not added");
    }

    /** Run-time firmware identity: the classes of this VM are the stock MU1161 ones (the build fails otherwise), a
     *  different fingerprint or any Throwable while computing it switches wl off before it touches anything. */
    static void identity() throws Exception {
        String actual;
        try {
            actual = Identity.LOADED.fingerprint();
        } catch (Throwable t) {
            throw new AssertionError("FAIL identity of the stock classes: " + t);
        }
        System.out.println("WL_IDENTITY " + actual);
        check(Identity.EXPECTED.equals(actual), "identity: EXPECTED " + Identity.EXPECTED + " is the value of the stock classes " + actual);

        Env e = new Env(Identity.LOADED, Identity.EXPECTED);
        e.rt.attach(false);
        check(!e.rt.isOff() && e.port.take().equals("install"), "identity match: attached");

        Env m = new Env(Identity.LOADED, "0000000000000000");
        m.rt.attach(false);
        check(m.rt.isOff() && m.port.take().isEmpty() && m.port.service == null, "identity mismatch: off, nothing installed");
        check(m.rt.offReason().equals("identity mismatch: expected 0000000000000000 actual " + actual), "mismatch reason");
        String lg = m.read(m.log);
        int at = lg.indexOf("identity mismatch");
        check(at >= 0 && lg.indexOf("identity mismatch", at + 1) < 0 && lg.indexOf("expected 0000000000000000 actual " + actual) >= 0,
                "exactly one log line naming expected and actual");
        m.writeSession(UP);
        m.step();
        m.rt.attach(false);
        check(m.port.take().isEmpty() && m.rt.isOff(), "mismatch: nothing ever, no re-attach");

        Env f = new Env(new Identity.Probe() {
            public String fingerprint() {
                return "feedfeedfeedfeed";
            }
        }, Identity.EXPECTED);
        f.rt.attach(false);
        check(f.rt.isOff() && f.port.take().isEmpty() && f.rt.offReason().contains("actual feedfeedfeedfeed"), "injected fingerprint: off");

        Env x = new Env(new Identity.Probe() {
            public String fingerprint() throws Throwable {
                throw new NoClassDefFoundError("de/vw/mib/Gone");
            }
        }, Identity.EXPECTED);
        x.rt.attach(false);
        check(x.rt.isOff() && x.port.take().isEmpty() && x.rt.offReason().startsWith("identity check failed"), "exception: fail closed");
        check(x.read(x.log).contains("NoClassDefFoundError"), "exception logged");
        x.rt.attach(false);
        check(x.port.take().isEmpty(), "exception: stays off");

        Env n = new Env(new Identity.Probe() {
            public String fingerprint() {
                return null;
            }
        }, Identity.EXPECTED);
        n.rt.attach(false);
        check(n.rt.isOff() && n.port.take().isEmpty(), "null fingerprint: off");

        // the fingerprint is order-independent and sensitive to members
        check(Identity.fingerprint(new Class[] {String.class}).equals(Identity.fingerprint(new Class[] {String.class}))
                && !Identity.fingerprint(new Class[] {String.class}).equals(Identity.fingerprint(new Class[] {Integer.class})),
                "fingerprint deterministic and class specific");
        check(Identity.verify("a", new Identity.Probe() {
            public String fingerprint() {
                return "a";
            }
        }) == null, "verify: match");

        // review A-R5: the check never runs a static initializer (no factory code on the HMI thread)
        String marker = TestWl.class.getName() + "$InitMarker";
        Class mc = Identity.load(marker, Identity.LOADED.getClass().getClassLoader());
        String d1 = Identity.describe(mc);
        String fp = Identity.fingerprint(new Class[] {mc});
        check(!markerInitialized && d1.indexOf("F value int") >= 0 && fp.length() == 16,
                "identity: loading and describing a class does not initialize it");
        check(InitMarker.value == 7 && markerInitialized, "the marker's initializer runs only at its first real use");
    }

    static boolean markerInitialized;

    /** The factory phone module (V5-10): trusted devices {address as the HMI keeps it, HFP "1"/"0"}; records requests. */
    static final class FakeBt implements BtPort {
        final List<String[]> devices = new ArrayList<>();
        final List<String> sent = new ArrayList<>();
        boolean ready = true, call, throwRead, throwSend;
        int reads;

        public boolean ready() {
            return ready;
        }

        public String[][] trusted() throws Exception {
            reads++;
            if (throwRead) throw new java.util.ConcurrentModificationException();
            if (!ready) return null;
            String[][] r = new String[devices.size()][];
            for (int i = 0; i < r.length; i++) r[i] = devices.get(i).clone();
            return r;
        }

        public boolean callActive() {
            return call;
        }

        public void disconnectBt(String address, boolean media, boolean phone) {
            if (throwSend) throw new IllegalStateException("send broken");
            sent.add(address + " media=" + media + " phone=" + phone);
        }

        void hfp(int i, boolean on) {
            devices.get(i)[1] = on ? "1" : "0";
        }

        void a2dp(int i, boolean on) {
            devices.get(i)[2] = on ? "1" : "0";
        }
    }

    static Env hfpEnv(FakeBt bt, boolean on) throws Exception {
        Env e = new Env();
        if (on) new File(e.dir, "persist/HFP_DROP_ON").createNewFile();
        e.rt.setHfpDrop(HfpDrop.hfp(bt, e.files));
        e.rt.attach(false);
        e.port.take();
        return e;
    }

    /** n polls; a live session file is rewritten every 10 polls (the daemons refresh it; 15 s without = stale). */
    static void steps(Env e, int n) throws Exception {
        for (int i = 0; i < n; i++) {
            if (i % 10 == 9 && e.session.exists()) e.writeSession(e.read(e.session));
            e.step();
        }
    }

    static String a2dpLog(Env e) throws Exception {
        StringBuilder b = new StringBuilder();
        for (String l : e.read(e.log).split("\n")) if (l.contains("| a2dp ")) b.append(l, l.indexOf("| a2dp ") + 7, l.length()).append('\n');
        return b.toString();
    }

    static Env a2dpEnv(FakeBt bt) throws Exception {
        Env e = new Env();
        e.rt.setHfpDrop(HfpDrop.hfp(bt, e.files));
        e.rt.setA2dpDrop(HfpDrop.a2dp(bt, e.files));
        e.rt.attach(false);
        e.port.take();
        return e;
    }

    /** issue #11 (vitor 2026-12-17): the car reconnected A2DP to the iPhone mid-session; A2DP of the session phone is
     *  dropped while a session lives, always (no switch), the HFP drop stays behind its switch. */
    static void a2dpDrop() throws Exception {
        final String ph = "phone#" + HfpDrop.hash("A1:B2:C3:D4:E5:F6");
        FakeBt b = new FakeBt();
        b.devices.add(new String[] {"00:11:22:33:44:55", "1", "1"});
        b.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1", "0"});
        Env e = a2dpEnv(b);
        e.writeSession(OFFER);
        steps(e, 20);
        check(b.sent.isEmpty(), "a2dp: offered only (not live): nothing");
        e.writeSession(UP);
        steps(e, 20);
        check(b.sent.isEmpty() && a2dpLog(e).contains(ph + ": A2DP not connected: nothing to drop, watching"),
                "a2dp: live, A2DP not connected (HFP is, switch absent): nothing: " + b.sent + " " + a2dpLog(e));
        check(hfpLog(e).isEmpty(), "a2dp: the HFP drop stays off without its switch");
        b.call = true;
        b.a2dp(1, true);   // the car reconnects A2DP mid-session (issue #11), during a call too
        steps(e, 3);
        check(b.sent.size() == 1 && b.sent.get(0).equals("a1:b2:c3:d4:e5:f6 media=true phone=false"),
                "a2dp: connected mid-session: one ASL_PHONE_DISCONNECT_BT, P1 media=true, P2 phone=false, not held by a call: " + b.sent);
        b.call = false;
        b.a2dp(1, false);
        steps(e, 30);
        check(b.sent.size() == 1, "a2dp: gone: no further request");
        b.a2dp(1, true);
        steps(e, 6);
        check(b.sent.size() == 2, "a2dp: back while the session lives: one retry");
        b.a2dp(1, false);
        steps(e, 6);
        b.a2dp(1, true);
        steps(e, 60);
        check(b.sent.size() == 2, "a2dp: at most two requests a session");
        String log = a2dpLog(e);
        check(log.contains("asked the phone module to drop A2DP of " + ph + " (ASL_PHONE_DISCONNECT_BT, phone profiles kept)")
                && log.contains("A2DP connected again (back): asked once more for " + ph) && log.contains("request limit reached"),
                "a2dp: requests logged with the hash: " + log);
        check(!e.read(e.log).toLowerCase().contains("a1:b2"), "a2dp: the address is never logged");
        e.session.delete();
        e.step();
        check(a2dpLog(e).contains("session ended: A2DP not restored") && b.sent.size() == 2, "a2dp: session end: nothing restored");
        e.writeSession(UP.replace("id=s1", "id=s2"));
        steps(e, 8);
        check(b.sent.size() == 3, "a2dp: a new session: asked again");

        // first request without effect: one more after 10 s, then nothing
        FakeBt bn = new FakeBt();
        bn.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "0", "1"});
        Env en = a2dpEnv(bn);
        en.writeSession(UP);
        steps(en, 8);
        check(bn.sent.size() == 1, "a2dp: connected at the start: dropped after the settle time");
        steps(en, 17);
        check(bn.sent.size() == 1, "a2dp: no retry within 10 s");
        steps(en, 4);
        check(bn.sent.size() == 2 && a2dpLog(en).contains("first request had no effect"), "a2dp: one retry when A2DP never went");
        steps(en, 60);
        check(bn.sent.size() == 2, "a2dp: then nothing");

        // both drops: with HFP_DROP_ON two requests, each for its own profile
        FakeBt bb = new FakeBt();
        bb.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1", "1"});
        Env eb = a2dpEnv(bb);
        new File(eb.dir, "persist/HFP_DROP_ON").createNewFile();
        eb.writeSession(UP);
        steps(eb, 8);
        check(bb.sent.size() == 2 && bb.sent.contains("a1:b2:c3:d4:e5:f6 media=false phone=true")
                && bb.sent.contains("a1:b2:c3:d4:e5:f6 media=true phone=false"), "a2dp + hfp: each its own request: " + bb.sent);

        // a device row without the A2DP column (older reads): never connected
        FakeBt bo = new FakeBt();
        bo.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        Env eo = a2dpEnv(bo);
        eo.writeSession(UP);
        steps(eo, 20);
        check(bo.sent.isEmpty(), "a2dp: no A2DP column: nothing");

        // kill switch: nothing
        FakeBt bk = new FakeBt();
        bk.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "0", "1"});
        Env ek = a2dpEnv(bk);
        ek.writeSession(UP);
        ek.step();
        ek.kill.createNewFile();
        steps(ek, 40);
        check(ek.rt.isOff() && bk.sent.isEmpty(), "a2dp: kill switch: nothing sent");

        // a send fault switches only this part off
        FakeBt bf = new FakeBt();
        bf.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "0", "1"});
        bf.throwSend = true;
        Env ef = new Env();
        HfpDrop hfOk = HfpDrop.hfp(bf, ef.files);
        HfpDrop afault = HfpDrop.a2dp(bf, ef.files);
        ef.rt.setHfpDrop(hfOk);
        ef.rt.setA2dpDrop(afault);
        ef.rt.attach(false);
        ef.port.take();
        ef.writeSession(UP);
        steps(ef, 10);
        check(a2dpLog(ef).contains("OFF for this start") && afault.isOff() && !hfOk.isOff() && !ef.rt.isOff()
                && ef.rt.stateCode() == WlState.CONNECTED, "a2dp: send fault: only the A2DP drop off, the HFP drop stays on");

        // the HMI keeps the address in the other byte order: matched, sent exactly as the HMI keeps it
        FakeBt br = new FakeBt();
        br.devices.add(new String[] {"F6:E5:D4:C3:B2:A1", "0", "1"});
        Env er = a2dpEnv(br);
        er.writeSession(UP);
        steps(er, 8);
        check(br.sent.size() == 1 && br.sent.get(0).equals("F6:E5:D4:C3:B2:A1 media=true phone=false"),
                "a2dp: reversed byte order: matched, the HMI's own string sent: " + br.sent);

        // per-start cap (supervisor 2026-12-17): A2DP never goes, sessions come and go: 8 requests a start, then none
        FakeBt bc = new FakeBt();
        bc.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "0", "1"});
        Env ec = a2dpEnv(bc);
        for (int i = 1; i <= 6; i++) {
            ec.writeSession(UP.replace("id=s1", "id=c" + i));
            steps(ec, 30);
            ec.session.delete();
            steps(ec, 2);
        }
        check(bc.sent.size() == HfpDrop.MAX_PER_START && a2dpLog(ec).contains("request limit reached"),
                "a2dp: at most 8 requests a start over 6 sessions (" + bc.sent.size() + ")");
    }

    static String hfpLog(Env e) throws Exception {
        StringBuilder b = new StringBuilder();
        for (String l : e.read(e.log).split("\n")) if (l.contains("| hfp ")) b.append(l, l.indexOf("| hfp ") + 6, l.length()).append('\n');
        return b.toString();
    }

    static void hfpDrop() throws Exception {
        final String ph = "phone#" + HfpDrop.hash("A1:B2:C3:D4:E5:F6");
        check(HfpDrop.reversed("A1:B2:C3:D4:E5:F6").equals("F6:E5:D4:C3:B2:A1") && HfpDrop.reversed("x") == null, "reversed address");
        check(HfpDrop.hash("A1:B2:C3:D4:E5:F6").length() == 8 && !HfpDrop.hash("A1:B2:C3:D4:E5:F6").equals(HfpDrop.hash("F6:E5:D4:C3:B2:A1")),
                "address hash: 8 hex digits, order specific");

        // switch absent (default): nothing is read or sent, however long the session lives
        FakeBt b0 = new FakeBt();
        b0.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        Env e0 = hfpEnv(b0, false);
        e0.writeSession(UP);
        steps(e0, 40);
        check(e0.rt.stateCode() == WlState.CONNECTED && b0.sent.isEmpty() && b0.reads == 0, "switch off: nothing sent, phone data not read " + e0.rt.stateCode() + " " + b0.sent + " " + b0.reads + " " + e0.read(e0.log));
        check(hfpLog(e0).isEmpty(), "switch off: no hfp log");

        // switch on, one trusted phone (the HMI keeps lower case): one request after the settle time, exact address
        FakeBt b = new FakeBt();
        b.devices.add(new String[] {"00:11:22:33:44:55", "1"});
        b.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        Env e = hfpEnv(b, true);
        e.writeSession(OFFER);
        steps(e, 20);
        check(b.sent.isEmpty() && b.reads == 0, "offered only (not live): nothing");
        e.writeSession(UP);
        e.step();
        check(e.rt.stateCode() == WlState.CONNECTED && b.sent.isEmpty(), "live: nothing before the settle time");
        steps(e, 6);
        check(b.sent.size() == 1 && b.sent.get(0).equals("a1:b2:c3:d4:e5:f6 media=false phone=true"),
                "session live: exactly one ASL_PHONE_DISCONNECT_BT, the HMI's own address, P1 media=false, P2 phone=true: " + b.sent);
        b.hfp(1, false);
        steps(e, 40);
        check(b.sent.size() == 1, "HFP gone: no further request");
        b.hfp(1, true);
        steps(e, 6);
        check(b.sent.size() == 2 && b.sent.get(1).equals(b.sent.get(0)), "HFP back while the session lives: one retry");
        b.hfp(1, false);
        steps(e, 6);
        b.hfp(1, true);
        steps(e, 60);
        check(b.sent.size() == 2, "at most two requests a session");
        String log = hfpLog(e);
        check(log.contains("asked the phone module to drop HFP of " + ph) && log.contains("HFP connected again (back): asked once more for " + ph)
                && log.contains("request limit reached"), "requests logged with the hash: " + log);
        check(!e.read(e.log).toLowerCase().contains("a1:b2") && !e.read(e.log).toLowerCase().contains("a1b2"), "the address is never logged");
        e.session.delete();
        e.step();
        check(hfpLog(e).contains("session ended: HFP not restored") && b.sent.size() == 2, "session end: nothing restored");
        e.writeSession(UP.replace("id=s1", "id=s2"));
        steps(e, 8);
        check(b.sent.size() == 3, "a new session: asked again");

        // first request without effect: one more after RETRY_MS, then nothing
        FakeBt bn = new FakeBt();
        bn.devices.add(new String[] {"A1B2C3D4E5F6", "1"});
        Env en = hfpEnv(bn, true);
        en.writeSession(UP);
        steps(en, 8);
        check(bn.sent.size() == 1 && bn.sent.get(0).startsWith("A1B2C3D4E5F6 "), "plain hex form matched and sent as kept");
        steps(en, 17);
        check(bn.sent.size() == 1, "no retry within 10 s");
        steps(en, 4);
        check(bn.sent.size() == 2 && hfpLog(en).contains("first request had no effect"), "one retry when HFP never went");
        steps(en, 60);
        check(bn.sent.size() == 2, "then nothing");

        // the HMI keeps the address in the other byte order (bt-last-phone style): still exactly one device
        FakeBt br = new FakeBt();
        br.devices.add(new String[] {"F6:E5:D4:C3:B2:A1", "1"});
        Env er = hfpEnv(br, true);
        er.writeSession(UP);
        steps(er, 8);
        check(br.sent.size() == 1 && br.sent.get(0).startsWith("F6:E5:D4:C3:B2:A1 "), "reversed byte order matched");

        // ambiguous: both byte orders are trusted devices -> nothing, logged
        FakeBt ba = new FakeBt();
        ba.devices.add(new String[] {"F6:E5:D4:C3:B2:A1", "1"});
        ba.devices.add(new String[] {"A1:B2:C3:D4:E5:F6", "1"});
        Env ea = hfpEnv(ba, true);
        ea.writeSession(UP);
        steps(ea, 40);
        check(ba.sent.isEmpty() && hfpLog(ea).contains("matches 2 trusted devices") && hfpLog(ea).contains("nothing sent"),
                "ambiguous address: nothing sent, logged");

        // unknown: the session phone is not a trusted device -> nothing, logged once; sent once it appears
        FakeBt bu = new FakeBt();
        bu.devices.add(new String[] {"00:11:22:33:44:55", "1"});
        bu.devices.add(new String[] {"", "1"});
        Env eu = hfpEnv(bu, true);
        eu.writeSession(UP);
        steps(eu, 40);
        String lu = hfpLog(eu);
        check(bu.sent.isEmpty() && lu.contains("not among the 2 trusted devices (address forms 17:,0)") && lu.indexOf("not among") == lu.lastIndexOf("not among"),
                "unknown address: nothing sent, logged once: " + lu);
        bu.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        steps(eu, 5);
        check(bu.sent.size() == 1 && bu.sent.get(0).startsWith("a1:b2:c3:d4:e5:f6 "), "sent once the phone module knows the phone");

        // HFP not connected, phone module not ready, read failure, call in progress: wait, then send
        FakeBt bw = new FakeBt();
        bw.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "0"});
        bw.ready = false;
        Env ew = hfpEnv(bw, true);
        ew.writeSession(UP);
        steps(ew, 10);
        bw.ready = true;
        bw.throwRead = true;
        steps(ew, 10);
        bw.throwRead = false;
        steps(ew, 10);
        bw.hfp(0, true);
        bw.call = true;
        steps(ew, 20);
        check(bw.sent.isEmpty(), "not ready / read failure / no HFP / call: nothing");
        String lw = hfpLog(ew);
        check(lw.contains("phone module not ready") && lw.contains("not readable now") && lw.contains("HFP not connected")
                && lw.contains("call in progress"), "waits logged: " + lw);
        bw.call = false;
        steps(ew, 5);
        check(bw.sent.size() == 1, "sent after the call");

        // kill switch: wl is off, nothing is sent
        FakeBt bk = new FakeBt();
        bk.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        Env ek = hfpEnv(bk, true);
        ek.writeSession(UP);
        ek.step();
        ek.kill.createNewFile();
        steps(ek, 40);
        check(ek.rt.isOff() && bk.sent.isEmpty(), "kill switch: nothing sent");
        Env ek2 = new Env();
        ek2.kill.createNewFile();
        new File(ek2.dir, "persist/HFP_DROP_ON").createNewFile();
        ek2.rt.setHfpDrop(HfpDrop.hfp(bk, ek2.files));
        ek2.rt.attach(false);
        ek2.writeSession(UP);
        steps(ek2, 40);
        check(bk.sent.isEmpty() && bk.reads == 0, "kill switch at start: nothing read or sent");

        // switch removed during the session: no further request; a send fault switches only this part off
        FakeBt bs = new FakeBt();
        bs.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        Env es = hfpEnv(bs, true);
        es.writeSession(UP);
        steps(es, 8);
        new File(es.dir, "persist/HFP_DROP_ON").delete();
        bs.hfp(0, false);
        es.step();
        bs.hfp(0, true);
        steps(es, 40);
        check(bs.sent.size() == 1, "switch removed: no retry");

        FakeBt bf = new FakeBt();
        bf.devices.add(new String[] {"a1:b2:c3:d4:e5:f6", "1"});
        bf.throwSend = true;
        Env ef = hfpEnv(bf, true);
        HfpDrop hf = HfpDrop.hfp(bf, ef.files);
        ef.rt.setHfpDrop(hf);
        ef.writeSession(UP);
        steps(ef, 10);
        check(hf.isOff() && !ef.rt.isOff() && ef.rt.stateCode() == WlState.CONNECTED && hfpLog(ef).contains("OFF for this start"),
                "send fault: HFP drop off, wl goes on");
    }

    /** FactoryBt against the stock event classes: the service event 3600032 with (address, false, true) through the ASL
     *  event dispatcher; no phone target 5259: the trusted list is not read (null) and no call is assumed. */
    static void factoryBt() throws Exception {
        final List<de.vw.mib.genericevents.EventGeneric> out = new ArrayList<>();
        Class<?> disp = de.vw.mib.genericevents.EventDispatcherHSM.class;
        final Object[] target = {null};
        Object dispatcher = java.lang.reflect.Proxy.newProxyInstance(TestWl.class.getClassLoader(), new Class<?>[] {disp}, (p, m, a) -> {
            if (m.getName().equals("sendSafe")) out.add((de.vw.mib.genericevents.EventGeneric) a[0]);
            if (m.getName().equals("getTarget") && a != null && a.length == 1 && Integer.valueOf(5259).equals(a[0])) return target[0];
            return null;
        });
        Object main = java.lang.reflect.Proxy.newProxyInstance(TestWl.class.getClassLoader(),
                new Class<?>[] {de.vw.mib.genericevents.GenericEvents.class}, (p, m, a) -> m.getName().equals("getEventDispatcher") ? dispatcher : null);
        Object factory = java.lang.reflect.Proxy.newProxyInstance(TestWl.class.getClassLoader(),
                new Class<?>[] {de.vw.mib.genericevents.EventFactory.class}, (p, m, a) -> {
                    if (m.getName().equals("newEvent") && a != null && a.length == 1 && a[0] instanceof Integer) {
                        de.vw.mib.genericevents.EventGeneric g = new de.vw.mib.genericevents.EventGeneric();
                        g.setServiceId((Integer) a[0]);
                        return g;
                    }
                    throw new AssertionError("unexpected " + m);
                });
        de.vw.mib.asl.framework.internal.framework.ServiceManager.eventMain = (de.vw.mib.genericevents.GenericEvents) main;
        de.vw.mib.asl.framework.internal.framework.ServiceManager.mGenericEventFactory = (de.vw.mib.genericevents.EventFactory) factory;
        FactoryBt f = new FactoryBt();
        check(!f.ready() && f.trusted() == null && f.callActive(), "no phone target 5259: not ready, no list, a call assumed");
        // target 5259 registered: the list comes from its own class's static map (refilled in place by the factory),
        // ASLPhoneData is never touched for it (getInstance would create it; its static initializer needs the factory)
        java.lang.reflect.Field uf = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        uf.setAccessible(true);
        sun.misc.Unsafe unsafe = (sun.misc.Unsafe) uf.get(null);
        Class<?> hc = Class.forName(FactoryBt.PHONE_BT_TARGET_CLASS);
        target[0] = unsafe.allocateInstance(hc);
        java.lang.reflect.Field mf = hc.getDeclaredField(FactoryBt.TRUSTED_FIELD);
        mf.setAccessible(true);
        @SuppressWarnings("unchecked")
        java.util.HashMap<Object, Object> map = (java.util.HashMap<Object, Object>) mf.get(null);
        check(f.ready() && f.trusted().length == 0 && f.callActive(), "target up, empty map: empty list, a call still assumed");
        de.vw.mib.asl.internal.phone.bluetooth.ConnectedDevice cd = new de.vw.mib.asl.internal.phone.bluetooth.ConnectedDevice();
        cd.device = new org.dsi.ifc.bluetooth.TrustedDevice();
        cd.device.deviceAddress = "a1:b2:c3:d4:e5:f6";
        cd.connectedServices = new int[] {1, 2};
        map.put("k", cd);
        String[][] tl = f.trusted();
        check(tl.length == 1 && tl[0][0].equals("a1:b2:c3:d4:e5:f6") && tl[0][1].equals("1") && tl[0][2].equals("0"),
                "the target's map read: address, HFP, no A2DP");
        cd.connectedServices = new int[] {65536};
        tl = f.trusted();
        check(tl[0][1].equals("0") && tl[0][2].equals("1") && org.dsi.ifc.bluetooth.DSIBluetooth.SERVICETYPE_A2DP_AVRCP_SOURCE == 65536,
                "A2DP/AVRCP source (stock constant 65536) read");
        cd.connectedServices = new int[] {1, 2};
        boolean callThrew = false;
        try {
            f.callActive();   // on the host ASLPhoneData cannot be initialised (no factory): proves the reflective path ran
        } catch (Throwable x) {
            callThrew = true;
        }
        check(callThrew, "callActive reads ASLPhoneData.instance only after a device was listed");
        map.clear();
        target[0] = null;
        f.disconnectBt("a1:b2:c3:d4:e5:f6", false, true);
        check(out.size() == 1, "one event sent");
        de.vw.mib.genericevents.EventGeneric g = out.get(0);
        check(g.getServiceId() == 3600032 && g.getReceiverTargetId() == 0 && "a1:b2:c3:d4:e5:f6".equals(g.getString(0))
                && !g.getBoolean(1) && g.getBoolean(2), "ASL_PHONE_DISCONNECT_BT (3600032): P0 address, P1 false, P2 true");
        f.disconnectBt("a1:b2:c3:d4:e5:f6", true, false);
        check(out.size() == 2 && out.get(1).getServiceId() == 3600032 && out.get(1).getBoolean(1) && !out.get(1).getBoolean(2),
                "the A2DP drop: P1 media true, P2 phone false");
        out.remove(1);
        check(de.vw.mib.asl.api.phone.ASLPhoneServiceIds.ASL_PHONE_DISCONNECT_BT == FactoryBt.ASL_PHONE_DISCONNECT_BT,
                "service id equals the stock constant");
        boolean refused = false;
        try {
            f.disconnectBt(" ", false, true);
        } catch (IllegalArgumentException x) {
            refused = true;
        }
        check(refused && out.size() == 1, "an empty address (= every trusted phone) is never sent");
        de.vw.mib.asl.framework.internal.framework.ServiceManager.eventMain = null;
        de.vw.mib.asl.framework.internal.framework.ServiceManager.mGenericEventFactory = null;
    }

    /** A class whose static initializer records that it ran (stand-in for a factory class with a side-effect initializer). */
    static final class InitMarker {
        static int value;
        static {
            markerInitialized = true;
            value = 7;
        }

        private InitMarker() {
        }
    }

    /** The log on persistent storage: only with the guard's free-space marker; at LOG_CAP it becomes .1, so 2 x LOG_CAP. */
    static void logFiles() throws Exception {
        File dir = Files.createTempDirectory("wllog").toFile();
        File logs = new File(dir, "logs");
        File ok = new File(dir, "log-space-ok");
        File log = new File(logs, "hmi.log");
        WlFiles f = new WlFiles("s", "r", "t", new File(dir, "k").getPath(), log.getPath(), ok.getPath(), 0);
        f.log("no directory");
        check(!log.exists(), "log: no directory, nothing written");
        logs.mkdirs();
        f.log("no marker");
        check(!log.exists(), "log: no free-space marker, nothing written");
        new FileOutputStream(ok).close();
        f.log("first");
        check(log.length() == 6, "log: written with the marker");
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < 99; i++) b.append('x');
        String line = b.toString();
        for (int i = 0; i < (WlFiles.LOG_CAP / 100) + 5; i++) f.log(line);
        File one = new File(logs, "hmi.log.1");
        check(one.exists() && one.length() >= WlFiles.LOG_CAP && one.length() < WlFiles.LOG_CAP + 100, "log: rotated to .1 at the cap");
        check(log.length() > 0 && log.length() < WlFiles.LOG_CAP, "log: a fresh file after the rotation");
        for (int i = 0; i < 3 * (WlFiles.LOG_CAP / 100); i++) f.log(line);
        check(log.length() <= WlFiles.LOG_CAP && one.length() < WlFiles.LOG_CAP + 100 && logs.list().length == 2,
                "log: never more than two files of the cap");
        ok.delete();
        long before = log.length();
        f.log("gone");
        check(log.length() == before, "log: marker gone, nothing written");
    }

    /** Car 2026-12-11: the factory "new device" popup after every restart; since 2026-12-12 our device has one fixed
     *  address (WlRuntime.CONSENT_ADDRESS) and is made known in the factory last-connected list (SiPort.ensureKnown) before
     *  it is listed, once per session, switch SI_SEED_OFF. */
    static void consentSeed() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.port.take();
        e.writeSession(OFFER);
        e.step();
        check(e.port.seeds.size() == 1 && e.port.seeds.get(0).equals(WlRuntime.DEVICE_ID + ":Test iPhone:2:02:57:4C:43:50:01:4 before list 0"),
                "seed: the fixed address with method 4, before the list: " + e.port.seeds);
        check(e.port.take().equals("list [" + OURS + "]"), "seed: our device listed with the fixed address");
        check(e.read(e.log).contains("consent list: added with last method 4") && !e.read(e.log).contains("A1:B2")
                && !e.read(e.log).contains("4C:43"), "seed: logged, no address");
        e.writeSession(UP);
        e.step();
        check(e.port.seeds.size() == 1, "seed: once per session (offered -> up)");
        e.session.delete();
        e.step();
        e.writeSession(OFFER.replace("id=s1", "id=s2"));
        e.step();
        check(e.port.seeds.size() == 2 && e.port.seeds.get(1).contains(":02:57:4C:43:50:01:4 "), "seed: again for a new session: " + e.port.seeds);
        e.session.delete();
        e.step();
        e.writeSession(OFFER.replace("id=s1", "id=s3").replace("bt=a1b2c3d4e5f6", "bt=0a0b0c0d0e0f").replace("Test iPhone", "Other"));
        e.step();
        check(e.port.seeds.size() == 3 && e.port.seeds.get(2).startsWith(WlRuntime.DEVICE_ID + ":Other:2:02:57:4C:43:50:01:4 before list "),
                "seed: another phone, the same fixed address: " + e.port.seeds);

        Env f = new Env();
        new File(f.kill.getParentFile(), WlRuntime.SEED_SWITCH).createNewFile();
        f.rt.attach(false);
        f.port.take();
        f.writeSession(OFFER);
        f.step();
        check(f.port.seeds.isEmpty() && f.port.take().equals("list [" + OURS + "]") && f.read(f.log).contains("SI_SEED_OFF"),
                "seed switch off: nothing added, list as before");

        Env g = new Env();
        g.port.failSeed = new IllegalStateException("factory says no");
        g.rt.attach(false);
        g.port.take();
        g.writeSession(OFFER);
        g.step();
        check(g.port.take().equals("list [" + OURS + "]") && g.read(g.log).contains("consent list: failed: java.lang.IllegalStateException"),
                "seed failure: logged, our device listed as before");
    }

    /** FactorySi.ensureKnown and ConsentList.read against the real factory SmartPhoneIntegrationPersistence (10 slots,
     *  placeholder "empty", newest first): add once, leave a known entry unwritten, repair a blacklisted one in place. */
    static void factoryConsent() throws Exception {
        java.lang.reflect.Field uf = sun.misc.Unsafe.class.getDeclaredField("theUnsafe");
        uf.setAccessible(true);
        sun.misc.Unsafe unsafe = (sun.misc.Unsafe) uf.get(null);
        FactorySi si = new FactorySi();
        de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationHelper.setTarget(null);
        check(si.ensureKnown(WlRuntime.DEVICE_ID, "x", 2, WlRuntime.CONSENT_ADDRESS, 4).startsWith("no SI target yet")
                && ConsentList.read() == null, "no SI target: nothing done, page n/a");
        // the factory's write trigger: count writeViaDsi calls
        final int[] writes = {0};
        Object api = java.lang.reflect.Proxy.newProxyInstance(TestWl.class.getClassLoader(),
                new Class<?>[] {de.vw.mib.asl.framework.api.persistence.ASLPersistenceAPI.class}, (o, m, a) -> {
                    if (m.getName().equals("writeViaDsi")) writes[0]++;
                    return null;
                });
        java.lang.reflect.Field pf = de.vw.mib.asl.framework.api.persistence.ASLPersistenceFactory.class.getDeclaredField("persistenceApiInstance");
        pf.setAccessible(true);
        pf.set(null, api);
        de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget t =
                (de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget) unsafe.allocateInstance(
                        de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget.class);
        // the target's logger (a field of a framework superclass): tracing off
        Object logger = java.lang.reflect.Proxy.newProxyInstance(TestWl.class.getClassLoader(),
                new Class<?>[] {de.vw.mib.log4mib.Logger.class}, (o, m, a) -> m.getReturnType() == boolean.class ? Boolean.FALSE : null);
        boolean loggerSet = false;
        for (Class<?> k = t.getClass(); k != null && !loggerSet; k = k.getSuperclass()) {
            for (java.lang.reflect.Field lf : k.getDeclaredFields()) {
                if (lf.getName().equals("logger") && !java.lang.reflect.Modifier.isStatic(lf.getModifiers())) {
                    lf.setAccessible(true);
                    lf.set(t, logger);
                    loggerSet = true;
                }
            }
        }
        check(loggerSet, "the target's logger field found");
        // MU1418: a list entry asks the factory's global state for the SI target when its method is set (and tells the App-Connect
        // adapters). Its constructor needs the whole HMI, so the test puts in an empty one: no target there, nobody told.
        java.lang.reflect.Field state = null;
        for (java.lang.reflect.Method m : de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended.class.getDeclaredMethods()) {
            if (!m.getName().equals("getGlobalProperties")) continue;
            state = m.getReturnType().getDeclaredField("instance");
            state.setAccessible(true);
            state.set(null, unsafe.allocateInstance(m.getReturnType()));
        }
        de.vw.mib.asl.internal.smartphoneintegration.persistence.SmartPhoneIntegrationPersistence p =
                new de.vw.mib.asl.internal.smartphoneintegration.persistence.SmartPhoneIntegrationPersistence(t);
        java.lang.reflect.Field sp = de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget.class.getDeclaredField("persistence");
        sp.setAccessible(true);
        sp.set(null, p);
        de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationHelper.setTarget(t);
        try {
            check(ConsentList.read().length == 0 && p.getLastConnectedDevicesList().length == 10, "fresh list: 10 placeholder slots, none shown");
            // a wired phone known before
            de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended wired =
                    new de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended(
                            new org.dsi.ifc.smartphoneintegration.Device(7, "Wired", 1, "usb-serial-1", 4));
            KnownPhone.setLastMethod(wired, 4);
            p.updateLastConnectedDevices(wired);
            writes[0] = 0;
            String r = si.ensureKnown(WlRuntime.DEVICE_ID, "Test iPhone", 2, WlRuntime.CONSENT_ADDRESS, 4);
            de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended[] l = p.getLastConnectedDevicesList();
            check(r.equals("added with last method 4 (1 other entries)") && l.length == 10 && l[0].getDeviceAddress().equals(WlRuntime.CONSENT_ADDRESS)
                    && KnownPhone.lastMethod(l[0]) == 4 && !KnownPhone.blocked(l[0]) && l[1] == wired && writes[0] == 1,
                    "added at the front, wired kept, the factory write started: " + r + " writes " + writes[0]);
            r = si.ensureKnown(WlRuntime.DEVICE_ID, "Other", 2, WlRuntime.CONSENT_ADDRESS, 4);
            check(r.equals("already listed with last method 4") && writes[0] == 1, "known: nothing written: " + r);
            // the HMI moved the wired phone to the front, then blacklisted ours (e.g. "No" in some factory popup)
            p.updateLastConnectedDevices(wired);
            l = p.getLastConnectedDevicesList();
            KnownPhone.setBlocked(l[1], true);
            KnownPhone.setLastMethod(l[1], 8);   // (the factory stores 2 as 4)
            writes[0] = 0;
            r = si.ensureKnown(WlRuntime.DEVICE_ID, "Test iPhone", 2, WlRuntime.CONSENT_ADDRESS, 4);
            l = p.getLastConnectedDevicesList();
            check(r.equals("repaired (was last method 8, blacklisted; now 4)") && l[0] == wired && l[1].getDeviceAddress().equals(WlRuntime.CONSENT_ADDRESS)
                    && !KnownPhone.blocked(l[1]) && KnownPhone.lastMethod(l[1]) == 4 && writes[0] == 1 && p.isDirty(),
                    "repaired in place, order kept, written: " + r);
            ConsentList.Entry[] c = ConsentList.read();
            check(c.length == 2 && c[0].address.equals("usb-serial-1") && c[1].address.equals(WlRuntime.CONSENT_ADDRESS) && c[1].lastMethod == 4
                    && !c[1].blacklisted, "the page reads the two real entries");
            check(AppModel.consentLabel(c[1]).equals("Wireless CarPlay (all phones)"), "our entry has its own label");
        } finally {
            de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationHelper.setTarget(null);
            sp.set(null, null);
            pf.set(null, null);
            if (state != null) state.set(null, null);
        }
    }

}

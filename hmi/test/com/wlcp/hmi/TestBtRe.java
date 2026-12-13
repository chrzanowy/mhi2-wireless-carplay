/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import java.io.File;
import java.util.ArrayList;
import java.util.List;
import org.dsi.ifc.bluetooth.ReconnectInfo;

/**
 * Host tests of the Bluetooth reconnect trace and priorised device (DESIGN.md "Bluetooth reconnect") inside a real
 * WlRuntime: a fake SI port (TestWl.FakePort), a fake phone module (TestWl.FakeBt) and a fake Bluetooth DSI that feeds the
 * interceptor like the factory proxy does. Usage: TestBtRe (class path: tests, wl jar, stock jar).
 */
public final class TestBtRe {
    static int checks;
    static final int[] IDS = {3001, 3010, 3017, 2015, 2000, 2003};
    static final String PHONE = "a1:b2:c3:d4:e5:f6", OTHER = "00:11:22:33:44:55";

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    static final class FakeRe implements BtReconnectPort {
        DSIProxyInterceptor listener;
        int installs, uninstalls, subscribes;
        boolean subscribeOk = true, setOk = true;
        RuntimeException failSubscribe, failSet, failInstall;
        Error failResolve;
        int[] ids = IDS.clone();
        final List<String> set = new ArrayList<>();

        public int[] resolveIds() {
            if (failResolve != null) throw failResolve;
            return ids;
        }

        public void install(DSIProxyInterceptor l) {
            if (failInstall != null) throw failInstall;
            listener = l;
            installs++;
        }

        public void uninstall(DSIProxyInterceptor l) {
            check(l == listener, "uninstall the installed interceptor");
            listener = null;
            uninstalls++;
        }

        public boolean subscribe() {
            subscribes++;
            if (failSubscribe != null) throw failSubscribe;
            return subscribeOk;
        }

        public boolean setPriorized(boolean on, String address) {
            if (failSet != null) throw failSet;
            if (!setOk) return false;
            set.add(on + " " + address);
            return true;
        }

        /** One listener call like the factory proxy: true = passed on; the args are never changed. */
        boolean event(int kind, Object... args) {
            return eventOn(FactoryBtDsi.BTL, 0, ids[kind], args);
        }

        boolean eventOn(String iface, int instance, int method, Object... args) {
            Object[] copy = args.clone();
            boolean r = listener == null || listener.before(iface, instance, method, args);
            for (int i = 0; i < args.length; i++) check(args[i] == copy[i], "args untouched");
            return r;
        }
    }

    static final class Env {
        final TestWl.Env w;
        final TestWl.FakeBt bt = new TestWl.FakeBt();
        final FakeRe re = new FakeRe();
        final BtReconnect r;

        Env(String... switches) throws Exception {
            this(true, switches);
        }

        Env(boolean attach, String... switches) throws Exception {
            w = new TestWl.Env();
            for (String s : switches) new File(w.dir, "persist/" + s).createNewFile();
            r = new BtReconnect(re, bt, w.files);
            r.upDelayMs = 0L;
            r.attrWaitMs = 0L;
            w.rt.setBtReconnect(r);
            if (attach) {
                w.rt.attach(false);
                w.port.take();
            }
        }

        void phones(String... addrs) {
            bt.devices.clear();
            for (String a : addrs) bt.devices.add(new String[] {a, "1"});
        }

        void steps(int n) {
            for (int i = 0; i < n; i++) w.step();
        }

        void live() throws Exception {
            w.writeSession(TestWl.UP);
            w.step();
            check(w.rt.stateCode() == WlState.CONNECTED, "session live");
        }

        String log() throws Exception {
            StringBuilder b = new StringBuilder();
            for (String l : w.read(w.log).split("\n")) if (l.contains("| btrc ")) b.append(l, l.indexOf("| btrc ") + 7, l.length()).append('\n');
            return b.toString();
        }

        void sw(String name, boolean on) throws Exception {
            File f = new File(w.dir, "persist/" + name);
            if (on) f.createNewFile();
            else f.delete();
        }
    }

    public static void main(String[] args) throws Exception {
        helpers();
        trace();
        subscribe();
        prio();
        prioOrderAndLimits();
        prioSwitch();
        traceSwitch();
        faults();
        killSwitch();
        reviewCases();
        System.out.println("BTRE_HOST_TESTS_PASS " + checks);
    }

    static void helpers() {
        check(BtReconnect.usable(IDS) && !BtReconnect.usable(null) && !BtReconnect.usable(new int[] {1, 2, 3, 4, 5})
                && !BtReconnect.usable(new int[] {1, 2, 3, 4, 5, 1}) && !BtReconnect.usable(new int[] {1, 2, 3, 4, 5, -1}), "usable ids");
        check(BtReconnect.same(PHONE, "F6:E5:D4:C3:B2:A1") && BtReconnect.same(PHONE, "A1B2C3D4E5F6") && !BtReconnect.same(PHONE, OTHER)
                && !BtReconnect.same(null, PHONE), "same address in either byte order");
        check(BtReconnect.name("My\u0001 'Phone'").equals("'My Phone'") && BtReconnect.name(null).equals("-"), "name cleaned and quoted");
        check(BtReconnect.name("0123456789012345678901234567890123456789").length() <= BtReconnect.MAX_NAME + 2, "name capped");
        String[] a = new String[1];
        boolean[] on = new boolean[1];
        String t = BtReconnect.describe(BtReconnectPort.DISCONNECTION_INFO, new Object[] {PHONE, "iPhone", 2}, a, on);
        check(t.equals("disconnect info: A1:B2:..:..:..:F6 name='iPhone' reason=2 (by the phone)") && a[0] == PHONE, "disconnect info: " + t);
        t = BtReconnect.describe(BtReconnectPort.DISCONNECTION_INFO, new Object[] {PHONE, "x"}, a, on);
        check(t.equals("disconnect info: unexpected arguments (2)"), "wrong argument count: " + t);
        t = BtReconnect.describe(BtReconnectPort.RECONNECT_INDICATOR,
                new Object[] {new ReconnectInfo(1, new String[] {"iPhone", "Pixel"}, new int[] {2, 0x10000}), 1}, a, on);
        check(t.equals("reconnect indicator: 1 devices=['iPhone' svc=0x2, 'Pixel' svc=0x10000] validity=1"), "indicator: " + t);
        a[0] = null;
        boolean[] ov = new boolean[2];
        t = BtReconnect.describe(BtReconnectPort.PRIO_UPDATE, new Object[] {true, PHONE, 1}, a, ov);
        check(t.equals("priorised device: on A1:B2:..:..:..:F6 validity=1") && ov[0] && ov[1] && a[0] == PHONE, "prio update: " + t);
        t = BtReconnect.describe(BtReconnectPort.PRIO_UPDATE, new Object[] {true, PHONE, 2}, a, ov);
        check(t.endsWith("validity=2") && !ov[1], "invalid prio update: " + t);
        t = BtReconnect.describe(BtReconnectPort.PRIO_UPDATE, new Object[] {false, null, 1}, a, on);
        check(t.equals("priorised device: off none validity=1") && !on[0], "prio update off: " + t);
        t = BtReconnect.describe(BtReconnectPort.CONNECT_RESPONSE, new Object[] {PHONE, "iPhone", 2, 1, 8}, a, on);
        check(t.equals("connect answer: A1:B2:..:..:..:F6 svc=0x2 role=1 result=8"), "connect answer: " + t);
        t = BtReconnect.describe(BtReconnectPort.DISCONNECT_RESPONSE, new Object[] {"bogus", 4, 0}, a, on);
        check(t.equals("disconnect answer: form?5 svc=0x4 result=0"), "disconnect answer, odd address: " + t);
        t = BtReconnect.describe(BtReconnectPort.PRIO_RESPONSE, new Object[] {0}, a, on);
        check(t.equals("set priorised answer: result=0"), "prio answer: " + t);
    }

    static void trace() throws Exception {
        Env e = new Env();
        check(e.re.installs == 1 && e.re.listener != null, "trace interceptor installed at attach");
        check(e.log().contains("trace on, ids=3001,3010,3017,2015,2000,2003"), "attach logged: " + e.log());
        // only the six methods of the listener interface on instance 0
        check(e.re.eventOn(FactoryBtDsi.BTL, 0, 9999, PHONE) && e.re.eventOn(FactoryBtDsi.BTL, 1, IDS[0], PHONE, "x", 1)
                && e.re.eventOn(FactoryBtDsi.BT, 0, IDS[0], PHONE, "x", 1), "other methods, instances, interfaces pass");
        e.steps(1);
        check(!e.log().contains("disconnect info"), "nothing recorded from them");
        // a session phone goes away by the phone (airplane mode)
        e.phones(PHONE, OTHER);
        e.live();
        e.w.session.delete();
        e.steps(2);
        check(e.re.event(BtReconnectPort.DISCONNECTION_INFO, PHONE, "Test iPhone", 2), "disconnect info passes");
        check(e.re.event(BtReconnectPort.DISCONNECTION_INFO, OTHER, "Pixel", 1), "other phone passes");
        check(e.re.event(BtReconnectPort.RECONNECT_INDICATOR, new ReconnectInfo(1, new String[] {"Test iPhone"}, new int[] {2}), 1), "indicator passes");
        check(e.re.event(BtReconnectPort.CONNECT_RESPONSE, "F6:E5:D4:C3:B2:A1", "Test iPhone", 2, 1, 8), "connect answer passes");
        e.steps(1);
        String l = e.log();
        check(l.contains("disconnect info: A1:B2:..:..:..:F6 name='Test iPhone' reason=2 (by the phone) [session phone]"), "session phone marked: " + l);
        check(l.contains("disconnect info: 00:11:..:..:..:55 name='Pixel' reason=1 (link loss)\n"), "other phone not marked: " + l);
        check(l.contains("reconnect indicator: 1 devices=['Test iPhone' svc=0x2] validity=1"), "indicator logged: " + l);
        check(l.contains("connect answer: F6:E5:..:..:..:A1 svc=0x2 role=1 result=8 [session phone]"), "reversed byte order marked: " + l);
        String all = e.w.read(e.w.log).toLowerCase();
        check(!all.contains("a1:b2:c3") && !all.contains("c3:d4:e5") && !all.contains("22:33:44"), "no address in clear");
        // a full queue loses events, counted
        for (int i = 0; i < BtReconnect.QUEUE_MAX + 5; i++) e.re.event(BtReconnectPort.PRIO_RESPONSE, 0);
        e.steps(1);
        check(e.log().contains("queue full: 5 events lost"), "lost events counted: " + e.log());
        // the per-start log limit
        for (int k = 0; k < 20; k++) {
            for (int i = 0; i < 15; i++) e.re.event(BtReconnectPort.PRIO_RESPONSE, 3);
            e.steps(1);
        }
        int n = e.log().split("set priorised answer").length - 1;
        check(n < BtReconnect.LOG_EVENTS && e.log().contains("further events not logged this start (limit 200)"), "log limit: " + n);
        check(e.log().split("further events not logged").length == 2, "the limit is logged once");
        // detach removes it; attach installs it again
        e.w.rt.detach();
        check(e.re.listener == null && e.re.uninstalls == 1 && e.log().contains("trace detached"), "detach");
        e.w.rt.attach(false);
        check(e.re.listener != null && e.re.installs == 2, "attach again");
    }

    static void subscribe() throws Exception {
        Env e = new Env();
        e.r.upDelayMs = 30000L;
        e.bt.ready = false;
        e.steps(10);
        check(e.re.subscribes == 0, "phone module not up: no subscription");
        e.bt.ready = true;
        e.steps(59);
        check(e.re.subscribes == 0, "up, but not for 30 s yet");
        e.steps(2);
        check(e.re.subscribes == 1 && e.log().contains("subscribed reconnect indicator (10) and priorised device (17)"), "subscribed once");
        e.steps(40);
        check(e.re.subscribes == 1, "only once");

        Env f = new Env();
        f.re.subscribeOk = false;
        f.steps(1);
        check(f.re.subscribes == 1, "tried");
        f.steps(9);
        check(f.re.subscribes == 1, "not before 5 s");
        f.steps(1);
        check(f.re.subscribes == 2, "retried after 5 s");
        f.re.subscribeOk = true;
        f.steps(11);
        check(f.re.subscribes == 3 && f.log().contains("subscribed"), "subscribed on retry");

        Env g = new Env();
        g.re.failSubscribe = new IllegalStateException("no field");
        g.steps(30);
        check(g.re.subscribes == 1 && g.log().contains("subscribe failed: java.lang.IllegalStateException: no field"), "a failure is not retried");
        check(!g.r.traceIsOff() && g.re.listener != null, "the trace goes on");
    }

    static void prio() throws Exception {
        Env e = new Env();
        e.phones(OTHER, PHONE);
        e.live();
        e.steps(5);
        check(e.re.set.isEmpty(), "not before the settle time");
        e.steps(6);
        check(e.re.set.size() == 1 && e.re.set.get(0).equals("true " + PHONE), "named once, the phone module's own address: " + e.re.set);
        String ph = "phone#" + HfpDrop.hash("A1:B2:C3:D4:E5:F6");
        check(e.log().contains("priorised device: asked the stack to reconnect " + ph + " first"), "logged with hash: " + e.log());
        e.steps(40);
        check(e.re.set.size() == 1, "once a session");
        // the attribute confirms; a new session of the same phone: nothing
        e.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 1);
        e.w.session.delete();
        e.steps(2);
        e.w.writeSession(TestWl.UP.replace("id=s1", "id=s2"));
        e.steps(30);
        check(e.re.set.size() == 1 && e.log().contains("priorised device: " + ph + " already named"), "already named: " + e.log());

        // the attribute names another phone: ours is named (once a start per address)
        Env f = new Env();
        f.phones(PHONE);
        f.re.event(BtReconnectPort.PRIO_UPDATE, true, OTHER, 1);
        f.live();
        f.steps(15);
        check(f.re.set.size() == 1 && f.re.set.get(0).equals("true " + PHONE), "another phone named before: ours named");
        f.w.session.delete();
        f.steps(2);
        f.w.writeSession(TestWl.UP.replace("id=s1", "id=s2"));
        f.steps(30);
        check(f.re.set.size() == 1, "the same address not named twice a start");

        // the phone module not up / not answering: waits
        Env g = new Env();
        g.phones(PHONE);
        g.re.setOk = false;
        g.live();
        g.steps(20);
        check(g.re.set.isEmpty(), "module gone: nothing");
        g.re.setOk = true;
        g.steps(5);
        check(g.re.set.size() == 1, "named once it is back");

        // not live: nothing
        Env h = new Env();
        h.phones(PHONE);
        h.w.writeSession(TestWl.OFFER);
        h.steps(40);
        check(h.re.set.isEmpty() && h.bt.reads == 0, "offered only: nothing read or named");
    }

    static void prioOrderAndLimits() throws Exception {
        Env e = new Env();
        e.phones("F6:E5:D4:C3:B2:A1");
        e.live();
        e.steps(15);
        check(e.re.set.size() == 1 && e.re.set.get(0).equals("true F6:E5:D4:C3:B2:A1"), "reversed byte order: exact address sent");

        Env f = new Env();
        f.phones(PHONE, "F6:E5:D4:C3:B2:A1");
        f.live();
        f.steps(40);
        check(f.re.set.isEmpty() && f.log().contains("byte order ambiguous"), "ambiguous: nothing");

        Env g = new Env();
        g.phones(OTHER);
        g.live();
        g.steps(20);
        check(g.re.set.isEmpty() && g.log().split("not among the 1 trusted devices").length == 2, "not trusted: logged once");
        g.phones(OTHER, PHONE);
        g.steps(3);
        check(g.re.set.size() == 1, "named once it appears");

        // at most MAX_PRIO_PER_START requests a start: four sessions of four phones
        Env h = new Env();
        String[] bts = {"A1B2C3D4E5F1", "A1B2C3D4E5F2", "A1B2C3D4E5F3", "A1B2C3D4E5F4"};
        h.phones("A1:B2:C3:D4:E5:F1", "A1:B2:C3:D4:E5:F2", "A1:B2:C3:D4:E5:F3", "A1:B2:C3:D4:E5:F4");
        for (int i = 0; i < bts.length; i++) {
            h.w.writeSession("v=1\nid=x" + i + "\nstate=up\nname=P\nbt=" + bts[i] + "\n");
            h.steps(15);
            h.w.session.delete();
            h.steps(2);
        }
        check(h.re.set.size() == BtReconnect.MAX_PRIO_PER_START && h.log().contains("request limit of this start reached"), "limit: " + h.re.set);
    }

    static void prioSwitch() throws Exception {
        Env e = new Env(BtReconnect.PRIO_SWITCH);
        e.phones(PHONE);
        e.live();
        e.steps(30);
        check(e.re.set.isEmpty() && e.log().contains("switch BT_PRIO_OFF: not set by wl (cleared only once the attribute names one)"), "switch: not named");
        e.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 1);
        e.steps(2);
        check(e.re.set.size() == 1 && e.re.set.get(0).equals("false " + PHONE) && e.log().contains("asked the stack to clear A1:B2:..:..:..:F6"), "cleared once: " + e.re.set);
        e.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 1);
        e.steps(10);
        check(e.re.set.size() == 1, "cleared only once a start");
        // the switch removed while the session lives: named at the next session
        e.sw(BtReconnect.PRIO_SWITCH, false);
        e.steps(2);
        check(e.log().contains("switch BT_PRIO_OFF removed"), "removal logged");

        Env f = new Env(BtReconnect.PRIO_SWITCH);
        f.re.event(BtReconnectPort.PRIO_UPDATE, false, null, 1);
        f.steps(20);
        check(f.re.set.isEmpty(), "nothing named: nothing cleared");
    }

    static void traceSwitch() throws Exception {
        Env e = new Env(BtReconnect.TRACE_SWITCH);
        check(e.re.installs == 0 && e.r.traceIsOff() && e.log().contains("trace OFF for this start: switch BT_TRACE_OFF"), "trace switch at attach");
        e.phones(PHONE);
        e.live();
        e.steps(20);
        check(e.re.subscribes == 0, "no subscription without the trace");
        check(e.re.set.size() == 1, "the priorised device works without the trace");

        Env f = new Env();
        f.steps(2);
        f.sw(BtReconnect.TRACE_SWITCH, true);
        f.steps(1);
        check(f.re.listener == null && f.re.uninstalls == 1 && f.r.traceIsOff(), "switch seen later: interceptor removed");
        check(f.re.event(BtReconnectPort.DISCONNECTION_INFO, PHONE, "x", 1), "after removal: nothing intercepted");
    }

    static void faults() throws Exception {
        Env e = new Env(false);
        e.re.failResolve = new NoSuchMethodError("deviceDisonnectionInfo");
        e.w.rt.attach(false);
        e.w.port.take();
        check(e.r.traceIsOff() && e.re.installs == 0 && e.log().contains("trace OFF for this start: fault at attach: java.lang.NoSuchMethodError"), "resolve fault: trace off");
        e.phones(PHONE);
        e.live();
        e.steps(15);
        check(e.re.set.size() == 1, "the priorised device goes on");

        Env f = new Env(false);
        f.re.ids = new int[] {1, 2, 3, 4, 5, 1};
        f.w.rt.attach(false);
        f.w.port.take();
        check(f.r.traceIsOff() && f.log().contains("method ids not usable"), "duplicate ids: trace off");

        Env g = new Env();
        g.phones(PHONE);
        g.re.failSet = new IllegalStateException("dsi gone");
        g.live();
        g.steps(30);
        check(g.r.prioIsOff() && !g.r.isDead() && g.re.listener != null && g.log().contains("request failed (java.lang.IllegalStateException: dsi gone)"), "request failures: part B off, trace on");
        check(g.w.rt.stateCode() == WlState.CONNECTED, "phase 1 goes on");
        g.re.failSet = null;
        g.w.session.delete();
        g.steps(2);
        g.w.writeSession(TestWl.UP.replace("id=s1", "id=s2"));
        g.steps(20);
        check(g.re.set.isEmpty(), "off until the next start");

        Env h = new Env(false);
        h.re.failInstall = new IllegalStateException("no skeleton");
        h.w.rt.attach(false);
        h.w.port.take();
        check(h.r.traceIsOff() && h.re.listener == null, "install fault: trace off");

        // no phone module access at all (FactoryBt not available)
        TestWl.Env w = new TestWl.Env();
        FakeRe re = new FakeRe();
        BtReconnect r = new BtReconnect(re, null, w.files);
        w.rt.setBtReconnect(r);
        w.rt.attach(false);
        w.port.take();
        w.writeSession(TestWl.UP);
        for (int i = 0; i < 20; i++) w.step();
        check(re.set.isEmpty() && re.subscribes == 0 && re.listener != null, "no BtPort: trace only, nothing named, no subscription");
    }

    static void killSwitch() throws Exception {
        Env e = new Env();
        e.phones(PHONE);
        e.w.kill.createNewFile();
        e.steps(2);
        check(e.re.listener == null && e.r.isDead(), "kill switch: interceptor removed, off");
        e.w.writeSession(TestWl.UP);
        e.steps(20);
        check(e.re.set.isEmpty(), "nothing named after the kill switch");
    }

    static void reviewCases() throws Exception {
        // review F1: with the trace on, naming waits for attribute 17 (or attrWaitMs after the subscription)
        Env e = new Env();
        e.r.attrWaitMs = 10000L;
        e.phones(PHONE);
        e.live();
        e.steps(15);
        check(e.re.subscribes == 1 && e.re.set.isEmpty(), "waits for attribute 17 after the subscription");
        e.re.event(BtReconnectPort.PRIO_UPDATE, true, "F6:E5:D4:C3:B2:A1", 1);
        e.steps(6);
        check(e.re.set.isEmpty() && e.log().contains("already named"), "the attribute names it (other byte order, F9): nothing sent");

        Env f = new Env();
        f.r.attrWaitMs = 10000L;
        f.phones(PHONE);
        f.live();
        f.steps(12);
        check(f.re.set.isEmpty(), "no attribute yet");
        f.steps(10);
        check(f.re.set.size() == 1, "no attribute within the wait: named");

        // review F2: an invalid attribute is logged, not believed
        Env g = new Env();
        g.phones(PHONE);
        g.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 2);
        g.live();
        g.steps(15);
        check(g.re.set.size() == 1 && g.log().contains("validity=2"), "invalid attribute: still named");
        Env h = new Env(BtReconnect.PRIO_SWITCH);
        h.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 0);
        h.steps(10);
        check(h.re.set.isEmpty(), "invalid attribute: nothing cleared");

        // review F4: transient failures: counted, part B off after three, the trace goes on
        Env k = new Env();
        k.phones(PHONE);
        k.re.failSet = new IllegalStateException("MethodException");
        k.live();
        k.steps(10);
        check(!k.r.isDead() && !k.r.prioIsOff() && k.log().contains("priorised device: request failed"), "one failure: retried");
        k.re.failSet = null;
        k.steps(5);
        check(k.re.set.size() == 1, "named after a transient failure");
        Env m = new Env();
        m.phones(PHONE);
        m.re.failSet = new IllegalStateException("dsi gone");
        m.live();
        m.steps(30);
        check(m.r.prioIsOff() && !m.r.isDead() && !m.r.traceIsOff() && m.re.listener != null && m.log().contains("OFF for this start after 3 failures"), "three failures: B off, trace on");

        // review F5: wl switched off directly (another thread in the unit): nothing named afterwards
        Env n = new Env();
        n.phones(PHONE);
        n.r.switchOff("test");
        n.live();
        n.steps(20);
        check(n.r.isDead() && n.re.set.isEmpty() && n.re.listener == null, "dead: nothing named");

        // review F8: the attribute is forgotten across detach / attach
        Env q = new Env();
        q.phones(PHONE);
        q.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 1);
        q.steps(1);
        q.w.rt.detach();
        q.w.rt.attach(false);
        q.w.port.take();
        q.live();
        q.steps(15);
        check(q.re.set.size() == 1, "attribute forgotten after detach: named");

        // the clear path when the module is away first
        Env c = new Env(BtReconnect.PRIO_SWITCH);
        c.re.setOk = false;
        c.re.event(BtReconnectPort.PRIO_UPDATE, true, PHONE, 1);
        c.steps(5);
        check(c.re.set.isEmpty(), "module away: not cleared yet");
        c.re.setOk = true;
        c.steps(2);
        check(c.re.set.size() == 1 && c.re.set.get(0).equals("false " + PHONE), "cleared once it is back");

    }
}

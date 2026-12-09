/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import java.io.File;

/**
 * Host tests of the bt-trusted publisher (APP-DESIGN.md 2.4) and the Bluetooth delete watch (DESIGN.md "Bluetooth delete
 * watch") inside a real WlRuntime: a fake SI port (TestWl.FakePort), a fake phone module (TestWl.FakeBt) and a fake
 * Bluetooth DSI that feeds the watch's interceptors like the factory proxy does. Usage: TestBt (class path: tests, wl jar,
 * stock jar).
 */
public final class TestBt {
    static int checks;
    static final int ID_REQ_REMOVE = 1010, ID_REQ_FACTORY = 1014, ID_RSP_REMOVE = 2009, ID_RSP_FACTORY = 2012;
    static final String A = "a1:b2:c3:d4:e5:f6", B = "00:11:22:33:44:55";
    static final String AN = "A1:B2:C3:D4:E5:F6", BN = "00:11:22:33:44:55";

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    /** The factory Bluetooth DSI proxy: keeps the installed interceptors and calls them like the factory does. */
    static final class FakeDel implements BtDeletePort {
        DSIProxyInterceptor service, listener;
        int installs, uninstalls;
        Error failResolve; RuntimeException failInstall, failUninstall;
        int[] ids = {ID_REQ_REMOVE, ID_REQ_FACTORY, ID_RSP_REMOVE, ID_RSP_FACTORY};

        public int[] resolveIds() {
            if (failResolve != null) throw failResolve;
            return ids;
        }

        public void install(DSIProxyInterceptor s, DSIProxyInterceptor l) {
            if (failInstall != null) throw failInstall;
            service = s;
            listener = l;
            installs++;
        }

        public void uninstall(DSIProxyInterceptor s, DSIProxyInterceptor l) {
            check(s == service && l == listener, "uninstall the installed interceptors");
            service = null;
            listener = null;
            uninstalls++;
            if (failUninstall != null) throw failUninstall;
        }

        /** One call through the service side; true = passed on (always, or no interceptor installed). */
        boolean request(String addr) {
            Object[] args = {addr};
            boolean r = service == null || service.before(FactoryBtDsi.BT, 0, ID_REQ_REMOVE, args);
            check(args.length == 1 && args[0] == addr, "request args untouched");
            return r;
        }

        boolean requestFactory() {
            Object[] args = {};
            return service == null || service.before(FactoryBtDsi.BT, 0, ID_REQ_FACTORY, args);
        }

        boolean response(String addr, String name, int result) {
            Object[] args = {addr, name, result};
            boolean r = listener == null || listener.before(FactoryBtDsi.BTL, 0, ID_RSP_REMOVE, args);
            check(args[0] == addr && args[1] == name && ((Integer) args[2]) == result, "response args untouched");
            return r;
        }

        boolean responseFactory(int result) {
            Object[] args = {result};
            return listener == null || listener.before(FactoryBtDsi.BTL, 0, ID_RSP_FACTORY, args);
        }
    }

    static final class Env {
        final TestWl.Env w;
        final TestWl.FakeBt bt = new TestWl.FakeBt();
        final FakeDel del = new FakeDel();
        final File trusted, deleted, sw;
        final BtTrustedPublisher pub;
        final BtDeleteWatch watch;

        Env(boolean switchOff) throws Exception {
            w = new TestWl.Env();
            trusted = new File(w.dir, "ramdisk/wlcp/bt-trusted");
            deleted = new File(w.dir, "ramdisk/wlcp/bt-deleted");
            sw = new File(w.dir, "persist/" + BtDeleteWatch.SWITCH);
            if (switchOff) sw.createNewFile();
            pub = new BtTrustedPublisher(w.files, trusted.getPath(), 777L);
            watch = new BtDeleteWatch(del, w.files, deleted.getPath(), w.files.switchPath(BtDeleteWatch.SWITCH), 777L);
            check(w.files.switchPath(BtDeleteWatch.SWITCH).equals(sw.getPath()), "switch next to HMI_DISABLED");
            w.rt.setBt(bt, pub, watch);
            w.rt.btReadDelayMs = 0L;   // the 30 s start delay has its own test (readDelay)
            w.rt.attach(false);
            w.port.take();
        }

        void phones(String... addrs) {
            bt.devices.clear();
            for (String a : addrs) bt.devices.add(new String[] {a, "0"});
        }

        void steps(int n) {
            for (int i = 0; i < n; i++) w.step();
        }

        String read(File f) throws Exception {
            return w.read(f);
        }

        String btlog() throws Exception {
            StringBuilder b = new StringBuilder();
            for (String l : w.read(w.log).split("\n")) if (l.contains("| btdel ")) b.append(l, l.indexOf("| btdel ") + 8, l.length()).append('\n');
            return b.toString();
        }
    }

    public static void main(String[] args) throws Exception {
        publisher();
        readDelay();
        lockFree();
        deleteOne();
        failures();
        deleteAll();
        factoryReset();
        killSwitch();
        faults();
        concurrentDetach();
        partialReads();
        System.out.println("BT_HOST_TESTS_PASS " + checks);
    }

    static void publisher() throws Exception {
        Env e = new Env(false);
        e.phones(A, B);
        e.steps(1);
        check(!e.trusted.exists(), "one read only: not yet published");
        e.steps(2);
        String f = e.read(e.trusted);
        check(f.equals("v=1\nhmi=777\nseq=1\ncomplete=1\ndefault=-\nn=2\nt0=" + BN + "\nt1=" + AN + "\n"),
                "bt-trusted: sorted, normalised, complete, no default, no names: " + f);
        long m = e.trusted.lastModified();
        e.trusted.setLastModified(m - 10000);
        e.bt.hfp(0, true);
        e.phones(B, A);   // another map order, the same content
        e.steps(10);
        check(e.pub.seq() == 1 && e.trusted.lastModified() == m - 10000, "same content: not written again");
        // a transient read (one poll) is never published
        e.phones(A);
        e.steps(2);
        e.phones(A, B);
        e.steps(6);
        check(e.pub.seq() == 1, "a one-read change is not published");
        // not ready / unreadable: nothing changes
        e.bt.ready = false;
        e.steps(6);
        e.bt.ready = true;
        e.bt.throwRead = true;
        e.steps(6);
        e.bt.throwRead = false;
        check(e.pub.seq() == 1 && e.read(e.trusted).equals(f), "null or failed reads: the file stays");
        // a real change: published once with the next seq
        e.phones(A, B, "aa-bb-cc-dd-ee-ff");
        e.steps(4);
        check(e.pub.seq() == 2 && e.read(e.trusted).contains("seq=2\ncomplete=1\ndefault=-\nn=3\nt0=" + BN + "\nt1=" + AN
                + "\nt2=AA:BB:CC:DD:EE:FF\n"), "change: seq 2, 3 phones: " + e.read(e.trusted));
        // an address of unknown form: the list is not published
        e.phones(A, "xyz");
        e.steps(6);
        check(e.pub.seq() == 2 && e.read(e.trusted).contains("n=3"), "bad address: nothing published");
        // stable empty list: the file goes (n >= 1 only)
        e.phones();
        e.steps(4);
        check(!e.trusted.exists() && e.pub.seq() == 2, "empty list: no file");
        e.phones(A);
        e.steps(4);
        check(e.read(e.trusted).contains("seq=3\n") && e.read(e.trusted).contains("n=1\nt0=" + AN + "\n"), "back: seq 3");
        // more than 32: not published
        String[] many = new String[33];
        for (int i = 0; i < 33; i++) many[i] = String.format("00:00:00:00:00:%02X", i);
        e.phones(many);
        e.steps(4);
        check(e.pub.seq() == 3, "33 phones: not published");
        // detach: the file goes; attach again: published with the next seq
        e.phones(A);
        e.steps(4);
        e.w.rt.detach();
        check(!e.trusted.exists(), "detach: bt-trusted removed");
        e.w.rt.attach(false);
        e.steps(4);
        check(e.read(e.trusted).contains("seq=4\n"), "re-attach: published again, seq goes on");
        // wl kill switch: the file goes
        e.w.kill.createNewFile();
        e.steps(2);
        check(e.w.rt.isOff() && !e.trusted.exists(), "HMI_DISABLED: no bt-trusted");
        check(!e.read(e.w.log).toLowerCase().contains("a1:b2:c3"), "addresses never in the log in full");
    }

    /** prime: the trusted list read a few times (the watch has a list before the request). */
    static Env primed(String... phones) throws Exception {
        Env e = new Env(false);
        e.phones(phones);
        e.steps(4);
        check(e.watch.installed() && e.del.installs == 1, "watch installed at attach");
        return e;
    }

    static void deleteOne() throws Exception {
        Env e = primed(A, B);
        check(e.del.request(A), "request passes");
        e.steps(1);
        check(e.del.response(A.toUpperCase(), "iPhone", 0), "response passes");
        e.steps(1);
        check(!e.deleted.exists(), "not before the list confirms it");
        e.phones(B);
        e.steps(2);
        String f = e.read(e.deleted);
        check(f.equals("v=1\nhmi=777\nseq=1\nwhy=one\nn=1\nt0=" + AN + "\n"), "bt-deleted one: " + f);
        String l = e.btlog();
        check(l.contains("call requestRemoveAuthentication(A1:B2:..:..:..:F6) thread=main")
                && l.contains("call responseRemoveAuthentication(A1:B2:..:..:..:F6, name, 0) thread=main")
                && l.contains("confirmed: bt-deleted seq=1 why=one n=1 A1:B2:..:..:..:F6"), "logged: " + l);
        check(!l.contains("iPhone") && !l.toLowerCase().contains("c3:d4"), "no name, masked address");
        // the publisher follows: the new list without A
        e.steps(2);
        check(e.read(e.trusted).contains("n=1\nt0=" + BN + "\n"), "bt-trusted without the deleted phone");
        // a second event replaces the file with the next seq
        e.del.request(B);
        e.steps(1);
        e.del.response(B, null, 0);
        e.phones();
        e.steps(3);
        check(e.read(e.deleted).equals("v=1\nhmi=777\nseq=2\nwhy=one\nn=1\nt0=" + BN + "\n"), "second event: seq 2");

        // the response arrives in the same poll as the request; the list changes at once: still confirmed
        Env q = primed(A, B);
        q.del.request(A);
        q.del.response(A, "x", 0);
        q.phones(B);
        q.steps(3);
        check(q.read(q.deleted).contains("why=one\nn=1\nt0=" + AN), "request+response in one poll: confirmed");
    }

    static void failures() throws Exception {
        // a failed result
        Env f = primed(A, B);
        f.del.request(A);
        f.steps(1);
        f.del.response(A, "n", 3);
        f.phones(B);
        f.steps(4);
        check(!f.deleted.exists() && f.btlog().contains("unexpected, nothing written: one: result 3 (not OK)"), "result 3: nothing");

        // a response without a request
        Env r = primed(A, B);
        r.del.response(A, "n", 0);
        r.phones(B);
        r.steps(4);
        check(!r.deleted.exists() && r.btlog().contains("responseRemoveAuthentication without a request"), "no request: nothing");

        // the response names another address
        Env o = primed(A, B);
        o.del.request(A);
        o.steps(1);
        o.del.response(B, "n", 0);
        o.phones(B);
        o.steps(4);
        check(!o.deleted.exists() && o.btlog().contains("the response names another address"), "other address: nothing");

        // the address is still listed: nothing, after 30 s one line
        Env s = primed(A, B);
        s.del.request(A);
        s.steps(1);
        s.del.response(A, "n", 0);
        s.steps(70);
        check(!s.deleted.exists() && s.btlog().contains("still holds the phone(s) 30 s after the response"), "still listed: nothing");
        s.phones(B);   // too late
        s.steps(4);
        check(!s.deleted.exists(), "removed after the window: nothing");

        // no response within 30 s
        Env n = primed(A, B);
        n.del.request(A);
        n.phones(B);
        n.steps(62);
        n.del.response(A, "n", 0);
        n.steps(4);
        check(!n.deleted.exists() && n.btlog().contains("one: no response within 30 s"), "no response: nothing");

        // a requested address that is not in the last list, and one of unknown form
        Env u = primed(B);
        u.del.request(A);
        u.steps(1);
        u.del.response(A, "n", 0);
        u.steps(4);
        u.del.request("garbage");
        u.steps(1);
        u.del.response("garbage", "n", 0);
        u.steps(4);
        check(!u.deleted.exists() && u.btlog().contains("is not in the last trusted list") && u.btlog().contains("unknown form"),
                "unknown address: nothing");

        // wrong argument types: passed on, nothing written
        Env w = primed(A, B);
        Object[] bad = {Integer.valueOf(5)};
        check(w.del.service.before(FactoryBtDsi.BT, 0, ID_REQ_REMOVE, bad) && bad[0].equals(5), "bad request passes untouched");
        Object[] bad2 = {A, "n", "0"};
        check(w.del.listener.before(FactoryBtDsi.BTL, 0, ID_RSP_REMOVE, bad2), "bad response passes");
        check(w.del.listener.before(FactoryBtDsi.BTL, 0, ID_RSP_REMOVE, null), "null args pass");
        check(w.del.listener.before(FactoryBtDsi.BTL, 1, ID_RSP_REMOVE, new Object[] {A, "n", 0}), "instance 1 ignored");
        check(w.del.listener.before("other.Listener", 0, ID_RSP_REMOVE, new Object[] {A, "n", 0}), "another interface ignored");
        check(w.del.listener.before(FactoryBtDsi.BTL, 0, 9999, new Object[] {A, "n", 0}), "another method ignored");
        w.phones(B);
        w.steps(4);
        check(!w.deleted.exists() && w.btlog().contains("unexpected argument types"), "bad types: nothing");

        // a new request abandons the earlier one; the queue overflows: nothing
        Env q = primed(A, B);
        for (int i = 0; i < BtDeleteWatch.QUEUE_MAX + 3; i++) q.del.request(A);
        q.del.response(A, "n", 0);
        q.phones(B);
        q.steps(4);
        check(!q.deleted.exists() && q.btlog().contains("queue full, 4 call(s) not seen"), "queue full: nothing");

        // the trusted list unreadable after the response: nothing until a real read confirms
        Env t = primed(A, B);
        t.del.request(A);
        t.steps(1);
        t.del.response(A, "n", 0);
        t.bt.throwRead = true;
        t.steps(10);
        check(!t.deleted.exists() && !t.watch.isOff(), "failed reads: nothing, watch on");
        t.bt.throwRead = false;
        t.phones(B);
        t.steps(2);
        check(t.read(t.deleted).contains("why=one"), "a later real read confirms");
    }

    static void deleteAll() throws Exception {
        Env e = primed(A, B);
        e.del.request(null);
        e.steps(1);
        e.del.response(null, null, 0);
        e.steps(1);
        check(!e.deleted.exists(), "all: not before the list confirms it");
        e.phones(B);
        e.steps(3);
        check(!e.deleted.exists(), "all: one phone still listed: not yet");
        e.phones();
        e.steps(2);
        check(e.read(e.deleted).equals("v=1\nhmi=777\nseq=1\nwhy=all\nn=2\nt0=" + BN + "\nt1=" + AN + "\n"), "all: " + e.read(e.deleted));
        check(e.btlog().contains("call requestRemoveAuthentication(null)") && e.btlog().contains("responseRemoveAuthentication(null, name, 0)"),
                "all: calls logged");

        // per-device responses with an address of the list, and an empty one: accepted
        Env p = primed(A, B);
        p.del.request(null);
        p.del.response(A, "n", 0);
        p.del.response("", "n", 0);
        p.phones();
        p.steps(3);
        check(p.read(p.deleted).contains("why=all\nn=2"), "all: per-device responses accepted");

        // car 2026-12-04: the factory answers a delete all with the zero address
        Env zr = primed(A, B);
        zr.del.request(null);
        zr.del.response("00:00:00:00:00:00", "name", 0);
        zr.phones();
        zr.steps(3);
        check(zr.read(zr.deleted).contains("why=all\nn=2"), "all: zero-address response accepted");
        check(!BtDeleteWatch.zeroAddress("00:00:00:00:00:01") && BtDeleteWatch.zeroAddress("000000000000"), "zero address test");

        // a response naming an address outside the list
        Env x = primed(A);
        x.del.request(null);
        x.del.response(B, "n", 0);
        x.phones();
        x.steps(3);
        check(!x.deleted.exists() && x.btlog().contains("outside the last trusted list"), "all: foreign address: nothing");

        // without a prior list (phone module never ready): nothing
        Env n = new Env(false);
        n.bt.ready = false;
        n.steps(4);
        n.del.request(null);
        n.steps(1);
        n.del.response(null, null, 0);
        n.bt.ready = true;
        n.phones();
        n.steps(4);
        check(!n.deleted.exists() && n.btlog().contains("all: no trusted list was read twice the same before the request"), "all without a list: nothing");

        // with an empty prior list: nothing
        Env z = primed();
        z.del.request(null);
        z.del.response(null, null, 0);
        z.steps(4);
        check(!z.deleted.exists() && z.btlog().contains("all: the last trusted list was empty"), "all with an empty list: nothing");

        // failed delete-all
        Env f = primed(A, B);
        f.del.request(null);
        f.del.response(null, null, 2);
        f.phones();
        f.steps(4);
        check(!f.deleted.exists(), "all with result 2: nothing");
    }

    static void factoryReset() throws Exception {
        Env e = primed(A, B);
        check(e.del.requestFactory(), "factory request passes");
        e.steps(1);
        check(e.del.responseFactory(0), "factory response passes");
        e.phones();
        e.steps(3);
        check(e.read(e.deleted).equals("v=1\nhmi=777\nseq=1\nwhy=factory\nn=2\nt0=" + BN + "\nt1=" + AN + "\n"), "factory: " + e.read(e.deleted));
        check(e.btlog().contains("call requestRestoreFactorySettings() thread=") && e.btlog().contains("call responseRestoreFactorySettings(0)"),
                "factory calls logged");

        // a remove response does not answer a factory request, nor the other way round
        Env m = primed(A, B);
        m.del.requestFactory();
        m.del.response(null, null, 0);
        m.phones();
        m.steps(3);
        check(!m.deleted.exists() && m.btlog().contains("does not answer the request (factory)"), "mismatched response: nothing");
        Env m2 = primed(A, B);
        m2.del.request(A);
        m2.del.responseFactory(0);
        m2.phones(B);
        m2.steps(3);
        check(!m2.deleted.exists(), "factory response for a remove request: nothing");

        // RESULT_INTERMEDIATE (1): logged and ignored; the final result decides (review F6)
        Env f = primed(A, B);
        f.del.requestFactory();
        f.del.responseFactory(1);
        f.phones();
        f.steps(3);
        check(!f.deleted.exists() && f.btlog().contains("factory: intermediate result (1): waiting for the final result"),
                "factory with result 1 only: nothing, waiting");
        f.del.responseFactory(0);
        f.steps(3);
        check(f.read(f.deleted).contains("why=factory\nn=2"), "factory: result 1 then 0: confirmed");
        Env i1 = primed(A, B);
        i1.del.request(A);
        i1.del.response(A, "n", 1);
        i1.steps(1);
        i1.del.response(A, "n", 0);
        i1.phones(B);
        i1.steps(3);
        check(i1.read(i1.deleted).contains("why=one") && i1.btlog().contains("one: intermediate result (1)"), "one: result 1 then 0");
        Env i2 = primed(A, B);
        i2.del.request(A);
        i2.del.response(A, "n", 1);
        i2.phones(B);
        i2.steps(70);
        check(!i2.deleted.exists() && i2.btlog().contains("one: no response within 30 s"), "result 1 and no final: nothing");
        Env r = primed(A, B);
        r.del.responseFactory(0);
        r.phones();
        r.steps(3);
        check(!r.deleted.exists(), "factory response without a request: nothing");
    }

    static void killSwitch() throws Exception {
        // present at attach: nothing installed, the rest of wl and the publisher run
        Env e = new Env(true);
        e.phones(A, B);
        e.steps(4);
        check(e.del.installs == 0 && e.del.service == null && e.watch.isOff(), "switch at attach: nothing installed");
        check(!e.trusted.exists() && e.pub.isOff() && e.bt.reads == 0 && !e.w.rt.isOff(),
                "switch: wl goes on; no bt-trusted and no trusted-list read at all");
        check(e.read(e.w.log).contains("bt: switch ") && e.read(e.w.log).contains("bttrusted OFF for this start: switch"), "switch logged");
        e.w.writeSession(TestWl.UP);
        e.steps(2);
        check(e.w.rt.listed(), "switch: the SI device still works");

        // appears later: uninstalled at the next poll, events no longer recorded
        Env l = primed(A, B);
        l.del.request(A);
        l.sw.createNewFile();
        l.steps(1);
        check(l.del.uninstalls == 1 && l.del.service == null && l.watch.isOff(), "switch later: uninstalled");
        int readsAtSwitch = l.bt.reads;
        check(!l.trusted.exists() && l.pub.isOff(), "switch later: bt-trusted removed, the publisher off");
        l.phones(B);
        l.steps(4);
        check(!l.deleted.exists() && l.btlog().contains("OFF for this start: switch "), "switch later: nothing written");
        check(l.bt.reads == readsAtSwitch, "switch later: no further trusted-list read");
        l.sw.delete();
        l.w.rt.detach();
        l.w.rt.attach(false);
        check(l.del.installs == 1, "off until the next start (no re-install at re-attach)");

        // detach / attach of SI: uninstalled and installed again, state forgotten
        Env d = primed(A, B);
        d.del.request(A);
        d.steps(1);
        DSIProxyInterceptor oldListener = d.del.listener;
        d.w.rt.detach();
        check(d.del.uninstalls == 1 && d.del.service == null, "detach: interceptors removed");
        d.w.rt.attach(false);
        check(d.del.installs == 2, "attach: installed again");
        check(oldListener.before(FactoryBtDsi.BTL, 0, ID_RSP_REMOVE, new Object[] {A, "n", 0}), "an old interceptor still passes");
        d.del.response(A, "n", 0);
        d.phones(B);
        d.steps(4);
        check(!d.deleted.exists(), "a request from before the detach does not count");

        // HMI_DISABLED: the watch goes with wl
        Env h = primed(A, B);
        h.w.kill.createNewFile();
        h.steps(1);
        check(h.w.rt.isOff() && h.watch.isOff() && h.del.service == null, "HMI_DISABLED: watch off and uninstalled");
    }

    static void faults() throws Exception {
        // install throws: the watch is off, wl goes on
        TestWl.Env w = new TestWl.Env();
        FakeDel del = new FakeDel();
        del.failInstall = new IllegalStateException("install broken");
        BtDeleteWatch watch = new BtDeleteWatch(del, w.files, new File(w.dir, "ramdisk/wlcp/bt-deleted").getPath(),
                w.files.switchPath(BtDeleteWatch.SWITCH), 1L);
        TestWl.FakeBt bt = new TestWl.FakeBt();
        bt.devices.add(new String[] {A, "0"});
        w.rt.setBt(bt, new BtTrustedPublisher(w.files, new File(w.dir, "ramdisk/wlcp/bt-trusted").getPath(), 1L), watch);
        w.rt.btReadDelayMs = 0L;
        w.rt.attach(false);
        w.writeSession(TestWl.UP);
        for (int k = 0; k < 4; k++) w.step();
        check(watch.isOff() && !w.rt.isOff() && w.rt.listed() && new File(w.dir, "ramdisk/wlcp/bt-trusted").exists(),
                "install fault: watch off, SI and bt-trusted on");
        check(w.read(w.log).contains("btdel OFF for this start: fault at attach"), "install fault logged");

        // resolve throws, unusable ids
        TestWl.Env w2 = new TestWl.Env();
        FakeDel d2 = new FakeDel();
        d2.failResolve = new NoClassDefFoundError("org/dsi/ifc/bluetooth/DSIBluetooth");
        BtDeleteWatch watch2 = new BtDeleteWatch(d2, w2.files, "x", w2.files.switchPath(BtDeleteWatch.SWITCH), 1L);
        w2.rt.setBt(bt, null, watch2);
        w2.rt.btReadDelayMs = 0L;
        w2.rt.attach(false);
        check(watch2.isOff() && !w2.rt.isOff() && w2.port.service != null, "linkage error at resolve: watch off, SI installed");
        TestWl.Env w3 = new TestWl.Env();
        FakeDel d3 = new FakeDel();
        d3.ids = new int[] {5, 5, 7, 8};
        BtDeleteWatch watch3 = new BtDeleteWatch(d3, w3.files, "x", w3.files.switchPath(BtDeleteWatch.SWITCH), 1L);
        w3.rt.setBt(bt, null, watch3);
        w3.rt.btReadDelayMs = 0L;
        w3.rt.attach(false);
        check(watch3.isOff() && d3.installs == 0 && w3.read(w3.log).contains("method ids not usable 5,5,7,8"), "same ids: off");

        // uninstall throws at the switch: logged, off, wl on
        Env u = primed(A, B);
        u.del.failUninstall = new IllegalStateException("gone");
        u.sw.createNewFile();
        u.steps(2);
        check(u.watch.isOff() && !u.w.rt.isOff() && u.btlog().contains("uninstall failed"), "uninstall fault: off, wl on");

        // a throwing phone module during an operation: no write, nothing switched off; the interceptors never throw
        Env t = primed(A, B);
        t.bt.throwRead = true;
        t.del.request(A);
        t.del.response(A, "n", 0);
        t.steps(70);
        check(!t.deleted.exists() && !t.watch.isOff() && !t.w.rt.isOff(), "throwing reads: nothing, nothing off");

        // the publisher: a fault switches only it off
        TestWl.Env w4 = new TestWl.Env();
        BtPort b4 = new BtPort() {
            public boolean ready() {
                return true;
            }

            public String[][] trusted() {
                return new String[][] {null};   // a broken row: not a list (nothing published)
            }

            public boolean callActive() {
                return false;
            }

            public void disconnectBt(String address, boolean media, boolean phone) {
                throw new AssertionError("never called");
            }
        };
        File t4 = new File(w4.dir, "ramdisk/wlcp/bt-trusted");
        BtTrustedPublisher p4 = new BtTrustedPublisher(w4.files, t4.getPath(), 1L);
        w4.rt.setBt(b4, p4, null);
        w4.rt.btReadDelayMs = 0L;
        w4.rt.attach(false);
        for (int k = 0; k < 6; k++) w4.step();
        check(!t4.exists() && !p4.isOff() && !w4.rt.isOff(), "broken row: nothing published");
    }

    /** R1: no trusted-list read before the phone module's target is up, and none for 30 s after it was first seen. */
    static void readDelay() throws Exception {
        TestWl.Env w = new TestWl.Env();
        TestWl.FakeBt bt = new TestWl.FakeBt();
        bt.devices.add(new String[] {A, "0"});
        bt.ready = false;
        File t = new File(w.dir, "ramdisk/wlcp/bt-trusted");
        w.rt.setBt(bt, new BtTrustedPublisher(w.files, t.getPath(), 1L), null);
        check(w.rt.btReadDelayMs == 30000L, "default delay 30 s");
        w.rt.attach(false);
        for (int k = 0; k < 20; k++) w.step();
        check(bt.reads == 0, "phone module not up: no read");
        bt.ready = true;
        w.step();
        for (int k = 0; k < 58; k++) w.step();   // 29.5 s after the target was seen
        check(bt.reads == 0 && !t.exists(), "within 30 s of the target: no read");
        w.step();
        w.step();
        check(bt.reads >= 1, "30 s after the target: read");
        for (int k = 0; k < 4; k++) w.step();
        check(t.exists() && w.read(w.log).contains("bt: phone module up: trusted-list reads start in 30 s"), "then published");
    }

    /** R2: a call that is not one of the four methods never takes the watch's lock. */
    static void lockFree() throws Exception {
        Env e = primed(A, B);
        final DSIProxyInterceptor s = e.del.service, l = e.del.listener;
        final Object[][] calls = {
            {l, FactoryBtDsi.BTL, 0, 9999}, {s, FactoryBtDsi.BT, 0, 4242}, {l, FactoryBtDsi.BTL, 1, ID_RSP_REMOVE},
            {s, FactoryBtDsi.BT, 1, ID_REQ_REMOVE}, {l, "other.Listener", 0, ID_RSP_REMOVE}, {s, FactoryBtDsi.BTL, 0, ID_REQ_REMOVE},
            {l, FactoryBtDsi.BT, 0, ID_RSP_FACTORY}, {s, FactoryBtDsi.BT, 0, ID_RSP_REMOVE}};
        final boolean[] passed = new boolean[calls.length];
        synchronized (e.watch.lockForTest()) {   // the poll thread holding the lock
            Thread th = new Thread(() -> {
                for (int i = 0; i < calls.length; i++) {
                    Object[] c = calls[i];
                    passed[i] = ((DSIProxyInterceptor) c[0]).before((String) c[1], (Integer) c[2], (Integer) c[3], new Object[] {A, "n", 0});
                }
            });
            th.start();
            th.join(3000);
            check(!th.isAlive(), "foreign calls return at once while the lock is held");
            for (int i = 0; i < passed.length; i++) check(passed[i], "foreign call " + i + " passed");
            // one of the four methods does wait for the lock (the lock really is the one the record takes)
            Thread m = new Thread(() -> l.before(FactoryBtDsi.BTL, 0, ID_RSP_REMOVE, new Object[] {A, "n", 0}));
            m.start();
            m.join(300);
            check(m.isAlive(), "a recorded method waits for the lock");
            e.watch.lockForTest().notifyAll();
        }
        Thread.sleep(50);
        e.steps(2);
        check(e.btlog().contains("responseRemoveAuthentication without a request"), "and is recorded once the lock is free");
    }

    /** F4: detach / attach on another thread while the poll thread works: no fault, the watch stays on. */
    static void concurrentDetach() throws Exception {
        final Env e = primed(A, B);
        final boolean[] stop = {false};
        Thread hmi = new Thread(() -> {
            for (int i = 0; i < 300 && !stop[0]; i++) {
                e.watch.detach();
                e.watch.attach();
            }
        });
        hmi.start();
        for (int i = 0; i < 300 && hmi.isAlive(); i++) {
            e.del.request(A);
            e.del.response(A, "n", 0);
            e.steps(1);
        }
        stop[0] = true;
        hmi.join(5000);
        check(!hmi.isAlive() && !e.watch.isOff() && !e.btlog().contains("fault"), "concurrent detach/attach: no fault, watch on");
    }

    /** F5: an empty or partial read never confirms alone, and never becomes the list before a request. */
    static void partialReads() throws Exception {
        // delete all: one empty read after the response (the factory mid-refill), then the full list again: nothing
        Env e = primed(A, B);
        e.del.request(null);
        e.del.response(null, null, 0);
        e.steps(1);
        e.phones();
        e.steps(1);
        e.phones(A, B);
        e.steps(1);
        e.phones();
        e.steps(1);
        e.phones(A, B);
        e.steps(4);
        check(!e.deleted.exists(), "all: single empty reads between full ones: not confirmed");
        // the list before a request: a single partial read does not replace the stable one
        Env p = primed(A, B);
        p.phones(A);
        p.steps(2);   // one read of a partial list
        p.phones(A, B);
        p.del.request(null);
        p.del.response(null, null, 0);
        p.steps(1);
        p.phones();
        p.steps(3);
        check(p.read(p.deleted).contains("why=all\nn=2\nt0=" + BN + "\nt1=" + AN), "all: the snapshot is the stable list: " + p.read(p.deleted));
        // delete one: the same two-reads rule
        Env o = primed(A, B);
        o.del.request(A);
        o.del.response(A, "n", 0);
        o.steps(1);
        o.phones(B);
        o.steps(1);
        check(!o.deleted.exists(), "one: a single read without it: not yet");
        o.steps(1);
        check(o.read(o.deleted).contains("why=one"), "one: the second equal read confirms");
    }
}

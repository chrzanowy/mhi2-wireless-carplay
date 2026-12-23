/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
package com.wlcp.hmi;

import com.pmcp.ui.ext.ChoiceListener;
import com.pmcp.ui.ext.Entry;
import com.pmcp.ui.ext.MenuHost;
import com.pmcp.ui.ext.Page;
import com.pmcp.ui.ext.Row;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.List;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;

/**
 * Host tests of the settings app (hmi/APP-DESIGN.md phase B): the settings parser on the shared fixtures, the write rule,
 * the status, phones and reset files, AppModel by table, SettingsEntry + AppRuntime against a fake pmcp-ui host that
 * follows CP's API 1 semantics, and loading SettingsEntry without the rest of wl.
 * Usage: TestApp <test/fixtures/settings> <wl jar> <ext classes dir> (class path: tests, wl jar, stock jar, ext classes).
 */
public final class TestApp {
    static int checks;

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    static File tmp;

    static File dir(String name) throws Exception {
        File d = new File(tmp, name);
        d.mkdirs();
        return d;
    }

    static void put(File d, String name, String text) throws Exception {
        File f = new File(d, name);
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8));
    }

    static String get(File d, String name) throws Exception {
        return new String(Files.readAllBytes(new File(d, name).toPath()), StandardCharsets.UTF_8);
    }

    /** pmcp-ui's API 2 interface on the test class path (built against CP's API 2 sources). */
    static boolean page2() {
        try {
            Class.forName("com.pmcp.ui.ext.Page2");
            return true;
        } catch (ClassNotFoundException e) {
            return false;
        }
    }

    public static void main(String[] a) throws Exception {
        tmp = Files.createTempDirectory("wlapp").toFile();
        fixtures(new File(a[0]));
        settingsWrite();
        statusAndFiles();
        monoClock();
        staleClock();
        model();
        phonesView();
        consentView();
        entryFlow();
        api2Flow();
        failures();
        classLoad(new File(a[1]), new File(a[2]));
        System.out.println("TestApp OK " + checks + " checks");
    }

    // ---- the settings parser against the files shared with wlcpd and the guard
    static void fixtures(File dir) throws Exception {
        int n = 0;
        for (String line : Files.readAllLines(new File(dir, "expect").toPath())) {
            if (line.startsWith("#") || line.trim().isEmpty()) continue;
            String[] f = line.trim().split("\\s+");
            byte[] b = Files.readAllBytes(new File(dir, f[0]).toPath());
            SettingsFile s = SettingsFile.parse(b);
            if (f[1].equals("bad")) {
                check(!s.ok && s.wireless && s.autoConnect == -1 && !s.phonesDefault && s.hotspotStart, f[0] + " bad");
            } else {
                check(s.ok, f[0] + " ok");
                check(s.seq == Long.parseLong(f[2]), f[0] + " seq");
                check(s.wireless == f[3].equals("on"), f[0] + " wireless");
                check(s.autoConnect == (f[4].equals("-") ? -1 : f[4].equals("on") ? 1 : 0), f[0] + " auto_connect");
                check(s.hotspotStart == f[5].equals("on"), f[0] + " hotspot_start");
                check(s.phonesDefault == f[6].equals("default"), f[0] + " phones");
            }
            n++;
        }
        check(n >= 27, "all fixtures read");
        SettingsFile none = SettingsFile.parse(null);
        check(none.ok && !none.present && none.wireless, "no file = defaults, not damaged");
    }

    static void settingsWrite() throws Exception {
        File d = dir("write");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_WIRELESS, 0), "first write");
        check(get(d, "settings").equals("v=1\nseq=1\nwireless=off\nphones=all\nhotspot_start=on\n"), "first file: no auto_connect key");
        check(!new File(d, "settings.lock").exists() && !new File(d, "settings.new").exists(), "lock and .new gone");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_AUTO, 1), "second write");
        SettingsFile s = SettingsFile.parse(Files.readAllBytes(new File(d, "settings").toPath()));
        check(s.ok && s.seq == 2 && !s.wireless && s.autoConnect == 1, "seq + 1, earlier key kept");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_PHONES, 1)
                && SettingsFile.parse(Files.readAllBytes(new File(d, "settings").toPath())).phonesDefault, "phones=default");
        // a fresh lock of another writer: not saved, file unchanged
        String before = get(d, "settings");
        File lock = new File(d, "settings.lock");
        put(d, "settings.lock", "");
        check(!SettingsFile.write(d.getPath(), SettingsFile.K_HOTSPOT, 0), "fresh lock: refused");
        check(get(d, "settings").equals(before) && lock.exists(), "fresh lock: file unchanged, lock kept");
        // the same lock 6 s old is stale
        check(lock.setLastModified(System.currentTimeMillis() - 6000L), "lock dated back");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_HOTSPOT, 0), "stale lock taken");
        check(!lock.exists(), "stale lock removed after the write");
        // the clock was set back an hour after a lock was left behind: it never got old enough, every save failed
        put(d, "settings.lock", "");
        check(lock.setLastModified(System.currentTimeMillis() + 3600000L), "lock dated ahead");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_HOTSPOT, 1), "lock an hour ahead: stale");
        check(!lock.exists(), "future lock removed after the write");
        long t = 1700000000000L;
        check(!SettingsFile.lockStale(t, t) && !SettingsFile.lockStale(t - 4999L, t) && !SettingsFile.lockStale(t + 4999L, t),
                "less than 5 s old or ahead: live");
        check(SettingsFile.lockStale(t - 5000L, t) && SettingsFile.lockStale(t + 5000L, t), "5 s old or ahead: stale");
        // two workers at once (an old one is waited for 500 ms only): they take turns, no save is lost
        final int[] ok = new int[2];
        Thread[] w = new Thread[2];
        long seq = SettingsFile.parse(Files.readAllBytes(new File(d, "settings").toPath())).seq;
        for (int k = 0; k < 2; k++) {
            final int me = k;
            w[k] = new Thread(() -> {
                for (int i = 0; i < 50; i++) if (SettingsFile.write(d.getPath(), SettingsFile.K_HOTSPOT, i & 1)) ok[me]++;
            });
            w[k].start();
        }
        for (Thread x : w) x.join();
        check(ok[0] == 50 && ok[1] == 50, "two writers: every save done (" + ok[0] + ", " + ok[1] + ")");
        check(SettingsFile.parse(Files.readAllBytes(new File(d, "settings").toPath())).seq == seq + 100, "two writers: no save lost");
        // a damaged file is replaced by defaults + the change
        put(d, "settings", "v=1\nwireless=maybe\n");
        check(SettingsFile.write(d.getPath(), SettingsFile.K_HOTSPOT, 0), "write over a damaged file");
        check(get(d, "settings").equals("v=1\nseq=1\nwireless=on\nphones=all\nhotspot_start=off\n"), "damaged: defaults + change");
        SettingsFile m = SettingsFile.parse(null);
        check(m.value(SettingsFile.K_AUTO, true) == 1 && m.value(SettingsFile.K_AUTO, false) == 0, "no key: the marker decides");
    }

    static void statusAndFiles() throws Exception {
        StatusFile st = StatusFile.parse(("v=1\nwriter=wlcpd\nhb=12\nver=wlcpd 2026-11-22 app-1\nstate=connected\n"
                + "name=Jan%27s%20iPhone\napplied=3\nerr=E_PHONE_GONE\nerr_ts_ms=1000\nnow_ms=2000\n").getBytes());
        check(st.present && !st.bad && st.hb == 12 && st.state.equals("connected") && "Jan's iPhone".equals(st.name), "status parsed");
        check(st.errRecent(), "error 1 s old: recent");
        st.nowMs = 1000 + 300000;
        check(!st.errRecent(), "error 5 min old: not shown");
        check(StatusFile.parse("v=1\nhb=1\nstate=flying\n".getBytes()).bad, "unknown state: bad");
        check(!StatusFile.parse(null).present, "no file");
        check(StatusFile.parse("x".getBytes()).bad, "garbage: bad");
        File r = dir("reset");
        check(ResetPort.request(r.getPath(), 42), "reset request written");
        check(get(r, "reset.request").equals("v=1\nseq=42\nfrom=hmi\n"), "reset request content");
        check(ResetPort.resultSeq("v=1\nseq=42\nresult=ok\n".getBytes()) == 42, "reset result seq");
        check(ResetPort.resultSeq(null) == -1, "no reset result");
        String id = "0123456789abcdef0123456789abcdef01234567";
        String key = "a".repeat(64);
        String[] peers = PhonesFile.peers((id + " " + key + "\nbad line\n" + "ABCD " + key + "\r\n").getBytes());
        check(peers.length == 2 && peers[0].equals(id) && peers[1].equals("abcd"), "peers: two valid lines, lower case");
        check(PhonesFile.peers(null).length == 0 && PhonesFile.peers(KvFile.IO_ERROR) == null, "peers: none / unknown");
        String tr = "v=1\nhmi=77\nseq=1\ncomplete=1\ndefault=-\nn=2\nt0=02:00:00:00:10:e3\nt1=00:11:22:33:44:55\n";
        String[] t = PhonesFile.trusted(tr.getBytes(), 77);
        check(t != null && t.length == 2 && t[0].equals("02:00:00:00:10:E3"), "bt-trusted confirmed");
        check(PhonesFile.trusted(tr.getBytes(), 78) == null, "bt-trusted of another HMI start: unknown");
        check(PhonesFile.trusted(tr.getBytes(), 0) != null, "wl start unknown: any complete list");
        check(PhonesFile.trusted(tr.replace("complete=1\n", "").getBytes(), 77) == null, "not complete: unknown");
        check(PhonesFile.listed(t, "E3:10:00:00:00:02"), "either byte order");
        check(KvFile.bt("0200000010e3").equals("02:00:00:00:10:E3") && KvFile.bt("02:00-00:00:10:e3") == null, "bt normalise");
    }

    static AppModel.Snapshot snap(String state, String name) {
        AppModel.Snapshot s = new AppModel.Snapshot();
        if (state != null) {
            s.status = StatusFile.parse(("v=1\nhb=1\nstate=" + state + "\nname=" + (name == null ? "-" : name) + "\n").getBytes());
        }
        return s;
    }

    static List<String> texts(AppModel.RowSpec[] r) {
        List<String> l = new ArrayList<>();
        for (AppModel.RowSpec x : r) l.add(x.label + "=" + x.value);
        return l;
    }

    // ---- AppModel by table: every state x view
    /** The app's clock: a change of the unit's clock, back or forward, is no time; a normal step up to the longest one is. */
    static void monoClock() {
        final int[] n = {0};
        MonoClock c = new MonoClock(120000L, 0L) {
            void changed(long ms) {
                n[0]++;
            }
        };
        long t = 1700000000000L;
        check(c.at(t) == t && c.at(t + 60000L) == t + 60000L && n[0] == 0, "idle step counted");
        check(c.at(t - 3600000L) == t + 60000L && n[0] == 1, "clock set back an hour: no time passed");
        check(c.at(t - 3595000L) == t + 65000L, "then it goes on");
        check(c.at(t) == t + 65000L && n[0] == 2, "clock set forward: no time passed");
        long a = AppRuntime.CLOCK.now();
        check(AppRuntime.CLOCK.now() >= a, "the app's clock does not go back");
    }

    /** The "service stopped" watch on hb when the unit's clock is set back: it does not wait for the clock. */
    static void staleClock() throws Exception {
        String p0 = AppRuntime.persistDir, r0 = AppRuntime.ramDir;
        AppRuntime.persistDir = dir("stale/p").getPath();
        File r = dir("stale/r");
        AppRuntime.ramDir = r.getPath();
        put(r, "status", "v=1\nwriter=wlcpd\nhb=12\nver=x\nstate=waiting\nname=-\napplied=0\nerr=-\nerr_ts_ms=0\nnow_ms=1\n");
        AppRuntime rt = AppRuntime.start(false);
        long t = 1700000000000L;
        MonoClock c = new MonoClock(120000L, 0L);
        rt.tick(c.at(t));
        check(rt.snapshot().status.present && !rt.snapshot().stale, "first hb: not stale");
        rt.tick(c.at(t - 3600000L));
        check(!rt.snapshot().stale, "clock set back: not stale at once");
        rt.tick(c.at(t - 3600000L + 5000L));
        check(rt.snapshot().stale, "same hb 5 s after the clock was set back: stale");
        // a tick whose clock is 10 s old (earlier jobs took that long): a lock made meanwhile is a live writer's
        File p = new File(AppRuntime.persistDir);
        put(p, "settings.lock", "");
        long id = rt.enqueueWrite(SettingsFile.K_WIRELESS, 0);
        rt.tick(System.currentTimeMillis() - 10000L);
        check(rt.snapshot().writeFailed[SettingsFile.K_WIRELESS] == id && new File(p, "settings.lock").exists()
                && !new File(p, "settings").exists(), "old tick clock: the live lock is kept, not saved");
        rt.stop(false);
        AppRuntime.resetForTests();
        AppRuntime.persistDir = p0;
        AppRuntime.ramDir = r0;
    }

    static void model() {
        AppModel.Ui ui = new AppModel.Ui();
        long now = 1000000;
        String[][] states = {
            {null, null, "Off", "Off - Wireless CarPlay is not running."},
            {"off", null, "Off", "Off"},
            {"waiting", null, "Waiting for phone", "Waiting for phone"},
            {"connecting", "iPhone", "Connecting: iPhone", "Connecting: iPhone"},
            {"connecting", null, "Connecting", "Connecting"},
            {"connected", "iPhone", "Connected: iPhone", "Connected: iPhone"},
            {"cable", null, "iPhone on cable - wireless paused", "iPhone on cable - wireless paused"}};
        for (String[] c : states) {
            AppModel.Snapshot s = snap(c[0], c[1]);
            check(AppModel.entryValue(s).equals(c[2]), "entry " + c[2]);
            ui.view = AppModel.VIEW_MAIN;
            AppModel.RowSpec[] m = AppModel.rows(s, ui, now);
            check(m.length == 6 && m[0].value.equals(c[3]), "main status row " + c[3] + " got " + m[0].value);
            check(m[1].label.equals("Wireless CarPlay") && m[1].kind == AppModel.CHOICE && m[1].value.equals("On"), "wireless On");
            check(m[2].label.equals("Connect automatically") && m[2].value.equals("Off"), "auto: no key, no marker = Off");
            check(m[3].value.equals("All phones") && m[4].value.equals("On"), "phones, hotspot defaults");
            check(m[5].label.equals("Paired phones") && m[5].value.equals("CarPlay 0, Bluetooth ?"), "paired row");
            ui.view = AppModel.VIEW_STATUS;
            AppModel.RowSpec[] st = AppModel.rows(s, ui, now);
            check(texts(st).get(0).equals("State=" + c[2]), "status view state " + c[2]);
            check(st.length == 6 && st[5].kind == AppModel.BUTTON && st[5].label.equals("Restart wireless CarPlay"), "restart row");
            check(st[4].kind == AppModel.TEXT && st[4].label.equals("Licence") && st[4].value.equals("GPL-3.0-or-later. Based on LIVI by Lasse Heitgres (github.com/f-io/LIVI)"), "licence row (LIVI 7(b) notice)");
            check(st[1].value.equals(c[1] == null ? "-" : c[1]), "phone row");
            ui.view = AppModel.VIEW_PHONES;
            check(texts(AppModel.rows(s, ui, now)).equals(List.of("No phones known yet=", "CarPlay consent list (car)=")), "phones view empty");
        }
        ui.view = AppModel.VIEW_MAIN;
        // errors and app reasons
        AppModel.Snapshot e = snap("waiting", null);
        e.status.err = "E_NO_HOTSPOT";
        check(AppModel.rows(e, ui, now)[0].value.equals("Waiting for phone - Car Wi-Fi hotspot is off."), "error after state");
        e.stale = true;
        check(AppModel.reason(e, ui, now).equals("Status not updated (service stopped?)."), "stale wins");
        AppModel.Snapshot d = snap("waiting", null);
        d.settings = SettingsFile.parse("v=1\nwireless=maybe\n".getBytes());
        check(AppModel.reason(d, ui, now).equals("Settings file damaged - defaults used."), "damaged settings");
        AppModel.Snapshot p = snap("waiting", null);
        p.status.err = "E_POLICY";
        p.status.name = "Anna";
        check(AppModel.reason(p, ui, now).equals("Anna is not the default phone."), "policy text with name");
        // pending vs applied
        AppModel.Snapshot s = snap("waiting", null);
        s.btClientOn = true;
        check(AppModel.rows(s, ui, now)[2].value.equals("On"), "auto: marker = On");
        ui.pending[SettingsFile.K_WIRELESS] = 0;
        ui.pendingId[SettingsFile.K_WIRELESS] = 5;
        check(AppModel.rows(s, ui, now)[1].value.equals("Off") && AppModel.rows(s, ui, now)[1].selected == 1, "pending shown");
        s.writeDone = 4;
        AppModel.reconcile(s, ui, now);
        check(ui.pending[SettingsFile.K_WIRELESS] == 0, "older write done: still pending");
        s.writeDone = 5;
        s.writeFailed[SettingsFile.K_WIRELESS] = 5;
        AppModel.reconcile(s, ui, now);
        check(ui.pending[SettingsFile.K_WIRELESS] == -1 && AppModel.rows(s, ui, now)[1].value.equals("On"), "failed: old value");
        check(AppModel.rows(s, ui, now)[0].value.equals("Waiting for phone - Settings could not be saved."), "save failed shown");
        check(AppModel.reason(s, ui, now + 61000) == null, "save failed gone after a minute");
        ui.saveFailedAt = -1;
        // restart
        ui.restartSeq = 9;
        ui.restartAt = now;
        check(AppModel.reason(s, ui, now + 1000).equals("Restarting..."), "restarting");
        check(AppModel.reason(s, ui, now + 31000).equals("No answer from the service."), "no answer after 30 s");
        s.resetDone = 9;
        AppModel.reconcile(s, ui, now);
        check(ui.restartSeq == 0 && AppModel.reason(s, ui, now) == null, "answer ends the restart");
        check(AppModel.valueOf(SettingsFile.K_PHONES, 1) == 1 && AppModel.valueOf(SettingsFile.K_WIRELESS, 1) == 0
                && AppModel.index(SettingsFile.K_HOTSPOT, 1) == 0, "choice index mapping");
    }

    /** Car 2026-12-11: the factory CarPlay consent list, read only (newest first, 6-row limit, method names, blocked). */
    static void consentView() {
        AppModel.Ui ui = new AppModel.Ui();
        ui.view = AppModel.VIEW_CONSENT;
        AppModel.Snapshot s = snap("waiting", null);
        check(AppModel.title(AppModel.VIEW_CONSENT).equals("CarPlay consent list"), "consent title");
        ui.consent = null;
        check(texts(AppModel.rows(s, ui, 0)).equals(List.of("Not available yet=")), "consent n/a");
        ui.consent = new ConsentList.Entry[0];
        check(texts(AppModel.rows(s, ui, 0)).equals(List.of("The list is empty=")), "consent empty");
        ui.consent = new ConsentList.Entry[] {
            new ConsentList.Entry("iPhone A", "02:00:00:00:00:7A", 4, false),
            new ConsentList.Entry(null, "02:00:00:00:00:E3", 4, true),
            new ConsentList.Entry("", "usb-serial-x9", 8, false),
            new ConsentList.Entry(null, null, 64, false),
            new ConsentList.Entry("", "02:57:4C:43:50:01", 4, false)};
        List<String> t = texts(AppModel.rows(s, ui, 0));
        check(t.equals(List.of("iPhone A ..:7A=CarPlay", "Phone ..:E3=CarPlay  blocked", "Phone ..:x9=Android Auto",
                "Phone ..:?=method 64", "Wireless CarPlay (all phones)=CarPlay")), "consent rows " + t);
        check(ConsentList.free("empty") && ConsentList.free("") && ConsentList.free(null) && !ConsentList.free("02:57:4C:43:50:01"),
                "free factory slots are not shown");
        ConsentList.Entry[] ten = new ConsentList.Entry[10];
        for (int i = 0; i < 10; i++) ten[i] = new ConsentList.Entry(null, "00:00:00:00:00:0" + i, 2, false);
        ui.consent = ten;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 6 && t.get(0).equals("Phone ..:00=CarPlay (unverified)") && t.get(5).equals("+5 more="), "consent 6-row limit " + t);
        for (AppModel.RowSpec r : AppModel.rows(s, ui, 0)) check(r.kind == AppModel.TEXT && r.action == AppModel.A_NONE, "consent rows read only");
        // API 2 (scrolling page, 24 rows): the factory's 10 entries all shown, no "+K more"
        ui.maxRows = AppModel.MAX_ROWS_2;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 10 && t.get(9).equals("Phone ..:09=CarPlay (unverified)"), "consent api 2: all ten " + t);
        ConsentList.Entry[] many = new ConsentList.Entry[30];
        for (int i = 0; i < 30; i++) many[i] = new ConsentList.Entry(null, "00:00:00:00:00:" + (10 + i), 4, false);
        ui.consent = many;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 24 && t.get(22).equals("Phone ..:32=CarPlay") && t.get(23).equals("+7 more="), "consent api 2: 24-row limit " + t);
    }

    static void phonesView() {
        AppModel.Ui ui = new AppModel.Ui();
        ui.view = AppModel.VIEW_PHONES;
        String key = "a".repeat(64);
        AppModel.Snapshot s = snap("connected", "My%20iPhone");
        s.phones = PhonesFile.parse(("v=1\nn=3\np0.bt=00:11:22:33:44:55\np0.peer=aa\np0.miss=1\n"
                + "p1.bt=66:77:88:99:AA:BB\np1.peer=-\np1.del=1\n"
                + "p2.bt=02:00:00:00:10:E3\np2.peer=bb\np2.name=My%20iPhone\n").getBytes());
        s.peers = PhonesFile.peers(("aa " + key + "\nbb " + key + "\ncc " + key + "\n").getBytes());
        s.trusted = new String[] {"02:00:00:00:10:E3", "55:44:33:22:11:00"};
        List<String> t = texts(AppModel.rows(s, ui, 0));
        check(t.equals(List.of("My iPhone=CP yes  BT yes  connected", "Phone ..:BB=CP no  BT no  forget now",
                "Phone ..:55=CP yes  BT yes  forget 1/3", "Other CarPlay pairings: 1=", "CarPlay consent list (car)=")), "phones view rows " + t);
        check(AppModel.rows(s, ui, 0)[4].kind == AppModel.BUTTON && AppModel.rows(s, ui, 0)[4].action == AppModel.A_CONSENT, "consent button");
        ui.view = AppModel.VIEW_MAIN;
        check(AppModel.rows(s, ui, 0)[5].value.equals("CarPlay 3, Bluetooth 2"), "paired counts");
        // more than 6 rows: 5 and "+K more"
        StringBuilder b = new StringBuilder("v=1\nn=8\n");
        for (int i = 0; i < 8; i++) b.append("p").append(i).append(".bt=00:00:00:00:00:0").append(i).append("\n");
        s.phones = PhonesFile.parse(b.toString().getBytes());
        ui.view = AppModel.VIEW_PHONES;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 6 && t.get(0).startsWith("Phone ..:07=") && t.get(4).equals("+7 more (see GEM status)=") && t.get(5).equals("CarPlay consent list (car)="),
                "6-row limit " + t);
        // API 2: all eight phones, then the consent button
        ui.maxRows = AppModel.MAX_ROWS_2;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 12 && t.get(0).startsWith("Phone ..:07=") && t.get(7).startsWith("Phone ..:00=") && t.get(10).equals("Other CarPlay pairings: 3=")
                && t.get(11).equals("CarPlay consent list (car)="), "api 2: all phones " + t);
        // 16 phones (the phones file's limit), 12 Bluetooth-only, other pairings: 29 rows -> 22 and "+7 more", the button
        StringBuilder b16 = new StringBuilder("v=1\nn=16\n");
        for (int i = 0; i < 16; i++) b16.append("p").append(i).append(".bt=00:00:00:00:00:").append(10 + i).append("\n");
        s.phones = PhonesFile.parse(b16.toString().getBytes());
        String[] tr = s.trusted;
        s.trusted = new String[12];
        for (int i = 0; i < 12; i++) s.trusted[i] = "02:00:00:00:30:" + (10 + i);
        t = texts(AppModel.rows(s, ui, 0));
        check(t.size() == 24 && t.get(0).startsWith("Phone ..:25=") && t.get(16).equals("Phone ..:10=CP no  BT yes")
                && t.get(22).equals("+7 more (see GEM status)=") && t.get(23).equals("CarPlay consent list (car)="), "api 2: 24-row limit " + t);
        s.trusted = tr;
        ui.maxRows = AppModel.MAX_ROWS;
        s.phones = new PhonesFile();
        check(texts(AppModel.rows(s, ui, 0)).equals(List.of("Phone ..:E3=CP no  BT yes", "Phone ..:00=CP no  BT yes",
                "Other CarPlay pairings: 3=", "CarPlay consent list (car)=")), "pairings without phones entries " + texts(AppModel.rows(s, ui, 0)));
        // car 2026-12-04: iPhone known to wlcpd, an Android paired by Bluetooth only: both rows
        s.phones = PhonesFile.parse("v=1\nn=1\np0.bt=02:00:00:00:10:E3\np0.peer=bb\np0.name=My%20iPhone\n".getBytes());
        s.peers = PhonesFile.peers(("bb " + key + "\n").getBytes());
        s.trusted = new String[] {"02:00:00:00:20:56", "02:00:00:00:10:E3"};
        t = texts(AppModel.rows(s, ui, 0));
        check(t.equals(List.of("My iPhone=CP yes  BT yes  connected", "Phone ..:56=CP no  BT yes", "CarPlay consent list (car)=")), "bluetooth-only phone row " + t);
        s.trusted = null;
        t = texts(AppModel.rows(s, ui, 0));
        check(t.equals(List.of("My iPhone=CP yes  BT ?  connected", "CarPlay consent list (car)=")), "trusted unknown: no extra rows " + t);
        s.trusted = new String[] {"02:00:00:00:10:E3", "55:44:33:22:11:00"};
        s.peers = null;
        ui.view = AppModel.VIEW_MAIN;
        check(AppModel.rows(s, ui, 0)[5].value.equals("CarPlay ?, Bluetooth 2"), "peers unreadable: ?");
    }

    // ---- a fake pmcp-ui host with CP's API 1 semantics; widgets may only be touched inside a callback on the HMI thread
    static final class FakeHost implements MenuHost {
        boolean inCallback;
        Thread hmi = Thread.currentThread();
        int entries, pagesOpened, closes;
        String entryLabel;
        Runnable entryOpen;
        FakePage page;
        boolean noPage;
        /** Rows a page takes: 6 (API 1) or 24 (API 2). */
        int rowLimit = Page.MAX_ROWS;
        RuntimeException throwOnAddRow;
        final List<String> log = new ArrayList<>();

        void widget() {
            check(inCallback && Thread.currentThread() == hmi, "widget touched outside a callback");
        }

        void cb(Runnable r) {
            inCallback = true;
            try {
                r.run();
            } finally {
                inCallback = false;
            }
        }

        public Entry addEntry(String label, String value, Runnable onOpen) {
            widget();
            if (entries++ > 0) return null;
            entryLabel = label;
            entryOpen = onOpen;
            return new Entry() {
                public void setValue(String v) {
                    widget();
                }

                public void setEnabled(boolean on) {
                    widget();
                }
            };
        }

        public Page openPage(String title) {
            widget();
            if (noPage) return null;
            pagesOpened++;
            if (page == null || !page.open) page = new FakePage(this);
            page.title = title;
            page.rows.clear();
            page.back = null;
            page.note = null;
            return page;
        }

        public boolean canPost() {
            return false;
        }

        public void post(Runnable r) {
        }

        public void log(String line) {
            log.add(line);
        }
    }

    static final class FakeRow implements Row {
        final FakeHost h;
        String label, value;
        Runnable press;
        int kind;

        FakeRow(FakeHost h) {
            this.h = h;
        }

        public void setLabel(String s) {
            h.widget();
            label = s;
        }

        public void setValue(String s) {
            h.widget();
            value = s;
        }

        public void setEnabled(boolean on) {
            h.widget();
        }
    }

    static final class FakePage implements Page {
        final FakeHost h;
        String title, note;
        boolean open = true;
        final List<FakeRow> rows = new ArrayList<>();
        Runnable back, ok;
        ChoiceListener choice;
        String[] items;
        int selected = -2;

        FakePage(FakeHost h) {
            this.h = h;
        }

        public Row addRow(int kind, String label, String value, Runnable onPress) {
            h.widget();
            if (h.throwOnAddRow != null) throw h.throwOnAddRow;
            if (rows.size() >= h.rowLimit) return null;
            FakeRow r = new FakeRow(h);
            r.kind = kind;
            r.label = label;
            r.value = value;
            r.press = onPress;
            rows.add(r);
            return r;
        }

        public void setChoices(Row r, String[] its, int sel, ChoiceListener l) {
            h.widget();
            check(rows.contains(r), "setChoices on a row of this page");
            items = its;
            selected = sel;
            choice = l;
        }

        public void confirm(String text, String okText, String cancel, Runnable onOk) {
            h.widget();
            note = text;
            ok = onOk;
        }

        public void onBack(Runnable r) {
            h.widget();
            back = r;
        }

        public void close() {
            h.widget();
            open = false;
            h.closes++;
        }

        public boolean isOpen() {
            return open;
        }

        // the driver's actions (the host calls our callbacks like pmcp-ui does)
        void tap(int i) {
            h.cb(rows.get(i).press);
        }

        void pick(int i) {
            ChoiceListener l = choice;
            choice = null;
            h.cb(() -> l.chosen(i));
        }

        void okay() {
            Runnable r = ok;
            ok = null;
            h.cb(r);
        }

        void goBack() {
            if (back == null) {
                close();
                return;
            }
            h.cb(back);
        }

        List<String> texts() {
            List<String> l = new ArrayList<>();
            for (FakeRow r : rows) l.add(r.label + "=" + r.value);
            return l;
        }
    }

    static File[] appDirs(String name) throws Exception {
        File p = dir(name + "/persist");
        File r = dir(name + "/ram");
        AppRuntime.persistDir = p.getPath();
        AppRuntime.ramDir = r.getPath();
        AppRuntime.logPath = new File(dir(name + "/logs"), "hmi.log").getPath();
        AppRuntime.logOkPath = null;
        AppRuntime.resetForTests();
        return new File[] {p, r};
    }

    static AppRuntime runtime(SettingsEntry e) throws Exception {
        java.lang.reflect.Field v = SettingsEntry.class.getDeclaredField("view");
        v.setAccessible(true);
        java.lang.reflect.Field f = AppView.class.getDeclaredField("rt");
        f.setAccessible(true);
        return (AppRuntime) f.get(v.get(e));
    }

    static void waitFor(java.util.function.BooleanSupplier c, String what) throws Exception {
        for (int i = 0; i < 300 && !c.getAsBoolean(); i++) Thread.sleep(10);
        check(c.getAsBoolean(), what);
    }

    /** API 2 (pmcp-ui with scrolling pages): a page takes 24 rows; the phones page lists all phones, no "+K more". An API 1
     *  host with the same app keeps 6 (entryFlow). */
    static void api2Flow() throws Exception {
        File[] d = appDirs("api2");
        put(d[1], "status", "v=1\nwriter=wlcpd\nhb=1\nver=wlcpd x\nstate=waiting\napplied=0\nerr=-\n");
        StringBuilder b = new StringBuilder("v=1\nn=8\n");
        for (int i = 0; i < 8; i++) b.append("p").append(i).append(".bt=00:00:00:00:00:0").append(i).append("\n");
        put(d[0], "phones", b.toString());
        AppView v1 = new AppView(1);
        check(v1.apiVersion() == 1, "app view api 1");
        AppView v = new AppView(2);
        check(v.apiVersion() == 2, "app view api 2");
        FakeHost h = new FakeHost();
        h.rowLimit = AppModel.MAX_ROWS_2;
        h.cb(() -> v.attach(h));
        check(h.entries == 1, "api 2: entry added");
        java.lang.reflect.Field f = AppView.class.getDeclaredField("rt");
        f.setAccessible(true);
        AppRuntime rt = (AppRuntime) f.get(v);
        waitFor(() -> rt.snapshot().phones.n == 8, "api 2: worker read the phones");
        h.cb(h.entryOpen);
        FakePage p = h.page;
        check(p.rows.size() == 6, "api 2: main page unchanged");
        p.tap(5);
        List<String> t = p.texts();
        check(p.title.equals("Paired phones") && t.size() == 9 && t.get(8).equals("CarPlay consent list (car)=")
                && !String.join(",", t).contains("more"), "api 2: all phones on one page " + t);
        p.tap(8);
        check(p.title.equals("CarPlay consent list"), "api 2: consent button is row 8");
        h.cb(v::detach);
        waitFor(() -> AppRuntime.liveWorkers() == 0, "api 2: detach stops the worker");
    }

    static void entryFlow() throws Exception {
        File[] d = appDirs("flow");
        put(d[1], "status", "v=1\nwriter=wlcpd\nhb=1\nver=wlcpd x\nstate=connected\nname=iPhone\napplied=0\nerr=-\n");
        FakeHost h = new FakeHost();
        SettingsEntry e = new SettingsEntry();
        int want = page2() ? MenuHost.API + 1 : MenuHost.API;
        check(e.apiVersion() == want && SettingsEntry.hostApi() == want && e.id().equals("wlcp"), "api (Page2 present: 2, else 1) and id");
        h.cb(() -> e.attach(h));
        check(h.entries == 1 && h.entryLabel.equals("Wireless CarPlay"), "entry added");
        AppRuntime rt = runtime(e);
        waitFor(() -> rt.snapshot().status.present, "worker read the status");
        check(AppRuntime.liveWorkers() == 1, "one worker");
        // deinit -> init without setup: attach again, still one worker, the host refuses a second entry (null handled)
        h.cb(e::detach);
        h.cb(() -> e.attach(h));
        AppRuntime rt2 = runtime(e);
        check(rt2 != rt && rt2.generation() > rt.generation(), "new generation");
        waitFor(() -> AppRuntime.liveWorkers() == 1 && rt2.snapshot().status.present, "still one worker after re-attach");
        h.entries = 0;
        h.cb(e::detach);
        h.cb(() -> e.attach(h));
        AppRuntime rt3 = runtime(e);
        waitFor(() -> rt3.snapshot().status.present, "third worker read");
        // open the page
        h.cb(h.entryOpen);
        FakePage p = h.page;
        check(p.title.equals("Wireless CarPlay") && p.rows.size() == 6, "main page 6 rows");
        check(p.rows.get(0).value.equals("Connected: iPhone"), "status row");
        // Status view replaces the content, back returns
        p.tap(0);
        check(h.page == p && p.title.equals("Wireless CarPlay status") && p.rows.size() == 6, "status view");
        check(p.texts().get(3).startsWith("Version=wl ") && p.texts().get(3).endsWith(" / wlcpd x"), "version row");
        p.goBack();
        check(p.title.equals("Wireless CarPlay") && p.rows.size() == 6 && p.open, "back to main");
        // phones view
        p.tap(5);
        check(p.title.equals("Paired phones") && p.texts().equals(List.of("No phones known yet=", "CarPlay consent list (car)=")), "phones view");
        // the consent list: no factory SI on the host -> "Not available yet"; back returns to the phones page
        p.tap(1);
        check(p.title.equals("CarPlay consent list") && p.texts().equals(List.of("Not available yet=")) && p.open, "consent view on the host");
        p.goBack();
        check(p.title.equals("Paired phones"), "back from the consent list to the phones page");
        p.goBack();
        // choice: Off while connected asks first
        p.tap(1);
        check(p.items != null && p.items.length == 2 && p.selected == 0, "drop-down opened from onPress");
        p.pick(1);
        check(p.note.equals("This ends the running CarPlay.") && p.ok != null, "confirm before ending the session");
        check(p.rows.size() <= 4 && p.texts().get(0).equals("This ends the running CarPlay.="), "question on a page of <= 4 rows");
        check(!new File(d[0], "settings").exists(), "nothing written before OK");
        p.okay();
        check(p.rows.get(1).value.equals("Off"), "pending value shown at once");
        waitFor(() -> new File(d[0], "settings").exists(), "settings written by the worker");
        check(SettingsFile.parse(Files.readAllBytes(new File(d[0], "settings").toPath())).wireless == false, "wireless=off saved");
        waitFor(() -> rt3.snapshot().writeDone == 1, "write done in the snapshot");
        h.cb(e::refresh);
        check(p.rows.get(1).value.equals("Off"), "applied value after refresh");
        // the phones setting without a question
        p.tap(3);
        p.pick(1);
        check(p.note == null && p.rows.get(3).value.equals("Default phone only"), "phones choice pending");
        waitFor(() -> rt3.snapshot().writeDone == 2, "second write");
        // a tap outside the popup: no call, nothing changes
        p.tap(4);
        p.choice = null;
        // restart
        p.tap(0);
        p.tap(5);
        check(p.note.equals("Restart wireless CarPlay? A running CarPlay ends.") && p.rows.size() == 2, "restart question");
        p.ok = null;          // the popup closed by Cancel (no call); the Cancel row returns
        p.tap(1);
        check(p.title.equals("Wireless CarPlay status") && p.rows.size() == 6 && p.note == null, "cancel row returns");
        check(!new File(d[1], "reset.request").exists(), "cancel: no request");
        p.tap(5);
        p.goBack();
        check(p.title.equals("Wireless CarPlay status"), "back from the question returns");
        p.tap(5);
        p.okay();
        check(p.texts().get(2).equals("Reason=Restarting..."), "restarting shown");
        waitFor(() -> new File(d[1], "reset.request").exists(), "reset.request written");
        String req = get(d[1], "reset.request");
        String seq = req.substring(req.indexOf("seq=") + 4, req.indexOf("\nfrom"));
        put(d[1], "reset.result", "v=1\nseq=" + seq + "\nresult=ok\n");
        put(d[1], "status", "v=1\nwriter=wlcpd\nhb=2\nver=wlcpd x\nstate=connected\nname=iPhone\napplied=2\nerr=-\n");
        waitFor(() -> rt3.snapshot().resetDone == Long.parseLong(seq) && rt3.snapshot().status.hb == 2, "reset.result read");
        h.cb(e::refresh);
        check(p.texts().get(2).equals("Reason=-"), "restart answered");
        p.goBack();
        p.goBack();
        check(!p.open && h.closes == 1, "back on main closes the page");
        // no page can be shown: handled
        h.noPage = true;
        h.cb(h.entryOpen);
        check(AppRuntime.liveWorkers() == 1 && !AppRuntime.isOff(), "null page: still on");
        h.noPage = false;
        // the log
        waitFor(() -> new File(AppRuntime.logPath).exists(), "hmi.log written");
        check(get(new File(AppRuntime.logPath).getParentFile(), "hmi.log").contains(" | app setting 0=0 saved"), "log line");
        h.cb(e::detach);
        waitFor(() -> AppRuntime.liveWorkers() == 0, "detach stops the worker");
    }

    static void failures() throws Exception {
        // HMI_APP_DISABLED: no entry
        File[] d = appDirs("killed");
        put(d[0], "HMI_APP_DISABLED", "");
        FakeHost h = new FakeHost();
        SettingsEntry e = new SettingsEntry();
        h.cb(() -> e.attach(h));
        check(h.entries == 0 && AppRuntime.liveWorkers() == 0, "HMI_APP_DISABLED: no entry, no worker");
        // a Throwable from the host: off for this HMI start, nothing touched again
        d = appDirs("throw");
        FakeHost h2 = new FakeHost();
        SettingsEntry e2 = new SettingsEntry();
        h2.cb(() -> e2.attach(h2));
        h2.throwOnAddRow = new IllegalStateException("boom");
        h2.cb(h2.entryOpen);
        check(AppRuntime.isOff() && h2.log.size() == 1 && h2.log.get(0).startsWith("app off: "), "Throwable: off, logged");
        waitFor(() -> AppRuntime.liveWorkers() == 0, "Throwable: worker stopped");
        h2.throwOnAddRow = null;
        int opened = h2.pagesOpened;
        h2.cb(h2.entryOpen);
        h2.cb(e2::refresh);
        check(h2.pagesOpened == opened, "off: no widget touched any more");
        h2.entries = 0;
        h2.cb(() -> e2.attach(h2));
        check(h2.entries == 0, "off: no entry until the next HMI start");
        AppRuntime.resetForTests();
    }

    // ---- SettingsEntry loads and fails closed without the rest of wl
    static void classLoad(File jar, File ext) throws Exception {
        File only = dir("classload");
        try (JarFile j = new JarFile(jar)) {
            for (Enumeration<JarEntry> en = j.entries(); en.hasMoreElements();) {
                JarEntry x = en.nextElement();
                if (!x.getName().startsWith("com/wlcp/hmi/SettingsEntry")) continue;
                File f = new File(only, x.getName());
                f.getParentFile().mkdirs();
                try (InputStream in = j.getInputStream(x); FileOutputStream out = new FileOutputStream(f)) {
                    in.transferTo(out);
                }
            }
        }
        check(new File(only, "com/wlcp/hmi/SettingsEntry.class").exists(), "SettingsEntry in the JAR");
        try (URLClassLoader cl = new URLClassLoader(new URL[] {only.toURI().toURL(), ext.toURI().toURL()},
                ClassLoader.getPlatformClassLoader())) {
            Class<?> c = Class.forName("com.wlcp.hmi.SettingsEntry", true, cl);
            Object o = c.getDeclaredConstructor().newInstance();
            Class<?> me = cl.loadClass("com.pmcp.ui.ext.MenuExtension");
            check(me.isInstance(o), "a MenuExtension");
            int wantApi = new File(ext, "com/pmcp/ui/ext/Page2.class").exists() ? 2 : 1;
            check(((Integer) me.getMethod("apiVersion").invoke(o)) == wantApi, "apiVersion without wl internals");
            check("wlcp".equals(me.getMethod("id").invoke(o)), "id without wl internals");
            Class<?> hostType = cl.loadClass("com.pmcp.ui.ext.MenuHost");
            final List<String> calls = new ArrayList<>();
            Object host = Proxy.newProxyInstance(cl, new Class<?>[] {hostType}, new InvocationHandler() {
                public Object invoke(Object proxy, Method m, Object[] args) {
                    calls.add(m.getName() + (args != null && args.length > 0 ? ":" + args[0] : ""));
                    return m.getReturnType() == boolean.class ? Boolean.FALSE : null;
                }
            });
            me.getMethod("attach", hostType).invoke(o, host);
            me.getMethod("refresh").invoke(o);
            me.getMethod("detach").invoke(o);
            check(calls.size() == 1 && calls.get(0).startsWith("log:app off: java.lang.ClassNotFoundException: com.wlcp.hmi.AppView"),
                    "wl internals missing: no entry, one log line, no exception " + calls);
        }
    }
}

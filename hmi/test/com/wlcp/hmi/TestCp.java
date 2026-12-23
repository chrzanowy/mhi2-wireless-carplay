/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
package com.wlcp.hmi;

import java.io.File;
import java.io.FileOutputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.Resource;
import org.dsi.ifc.carplay.ResourceRequest;
import org.dsi.ifc.carplay.ServiceConfiguration;
import org.dsi.ifc.carplay.TouchEvent;

/**
 * Host tests of phase 2 (CpRuntime, StandIn) with the real factory DSICarplay types from the converted MU1161 jar, the
 * phase-1 fake SiPort (TestWl.FakePort), a fake CpPort in place of OSGi / the DSI listener path / the WLAN target, and a
 * UDP socket in place of airplayd's command port. Usage: TestCp (class path: tests, wl jar, stock jar).
 */
public final class TestCp {
    static int checks;

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    static void checkEq(String got, String want, String what) {
        check(want.equals(got), what + " (got: " + got + ")");
    }

    static final DSIListener GIVEN = new DSIListener() {
        public void asyncException(int a, String b, int c) {
        }
    };

    /** The factory side of phase 2; writes into the SI fake's event list, so the order of both is visible. */
    static final class FakeCp implements CpPort {
        final List<String> ev;
        boolean nativeUp, raceOnce;
        Object handle;
        DSICarplay registered;
        RuntimeException failUpdate, failAudio, failUnregister;
        int[] hs = {0, 2, 0};
        boolean hsFail;
        int hsReads, toggles;

        FakeCp(List<String> ev) {
            this.ev = ev;
        }

        public Object register(DSICarplay standIn) {
            check(handle == null, "one registration at a time");
            registered = standIn;
            handle = new Object();
            ev.add("cp register");
            if (raceOnce) {
                raceOnce = false;
                nativeUp = true;
            }
            return handle;
        }

        public void unregister(Object h, boolean hide) {
            check(h == handle && h != null, "unregister our handle");
            handle = null;
            registered = null;
            ev.add(hide ? "cp unregister hidden" : "cp unregister");
            if (failUnregister != null) throw failUnregister;
        }

        public boolean nativePresent(Object own) {
            check(own == null || own == handle, "own handle");
            return nativeUp;
        }

        public void reannounceNative(Object own) {
            ev.add("cp reannounce");
        }

        public void updateMode(DSIListener given, Resource[] r, AppState[] a) {
            if (failUpdate != null) throw failUpdate;
            ev.add("cp updateMode " + desc(r, a) + (given == GIVEN ? " (given)" : ""));
        }

        public void oemAppSelected(DSIListener given) {
            ev.add("cp oemAppSelected" + (given == GIVEN ? " (given)" : ""));
        }

        public void updateMainAudioType(DSIListener given, int type) {
            if (failAudio != null) throw failAudio;
            ev.add("cp audioType " + type);
        }

        RuntimeException failDuck;

        public void duckAudio(DSIListener given, int durationMs, double volume) {
            if (failDuck != null) throw failDuck;
            ev.add("cp duck " + durationMs + " " + volume + (given == GIVEN ? " (given)" : ""));
        }

        public void unduckAudio(DSIListener given, int durationMs) {
            if (failDuck != null) throw failDuck;
            ev.add("cp unduck " + durationMs + (given == GIVEN ? " (given)" : ""));
        }

        public void responseModeChange(Resource[] r, AppState[] a) {
            ev.add("cp responseModeChange " + desc(r, a));
        }

        public int[] hotspot() {
            hsReads++;
            if (hsFail) throw new IllegalStateException("target 7800 is not HsmTargetWLAN");
            return hs.clone();
        }

        public void toggleHotspot() {
            toggles++;
            ev.add("cp toggle");
        }

        int dn;                          // 0 unknown (the default: no day/night datagrams in the other tests)
        boolean dnFail;
        int dnReads;

        public int dayNight() {
            dnReads++;
            if (dnFail) throw new IllegalStateException("no day/night service");
            return dn;
        }
    }

    static String desc(Resource[] r, AppState[] a) {
        StringBuilder b = new StringBuilder();
        for (Resource x : r) b.append(x.resourceID == 2 ? "S" : "A").append(x.owner).append(' ');
        b.append('|');
        for (AppState x : a) b.append(' ').append(x.appStateID).append('/').append(x.owner).append('/').append(x.speechMode);
        return b.toString();
    }

    static final class Env {
        final File dir, session, request, state, kill, log;
        final TestWl.FakePort si = new TestWl.FakePort();
        final FakeCp cp = new FakeCp(si.events);
        final DatagramSocket airplayd;
        final int audioPort;
        final CpRuntime cpr;
        final WlRuntime rt;
        long now = 1_000_000L;
        int writes;

        Env() throws Exception {
            dir = Files.createTempDirectory("wlcp").toFile();
            new File(dir, "ramdisk/wlcp/hmi").mkdirs();
            new File(dir, "persist").mkdirs();
            session = new File(dir, "ramdisk/wlcp/hmi/session");
            request = new File(dir, "ramdisk/wlcp/hmi/request");
            state = new File(dir, "ramdisk/wlcp/hmi/state");
            kill = new File(dir, "persist/HMI_DISABLED");
            log = new File(dir, "ramdisk/wlcp/hmi.log");
            airplayd = new DatagramSocket(0, InetAddress.getByName("127.0.0.1"));
            DatagramSocket probe = new DatagramSocket(0, InetAddress.getByName("127.0.0.1"));
            audioPort = probe.getLocalPort();
            probe.close();
            DatagramSocket nudge = new DatagramSocket(0, InetAddress.getByName("127.0.0.1"));
            WlFiles f = new WlFiles(session.getPath(), request.getPath(), state.getPath(), kill.getPath(), log.getPath(),
                    nudge.getLocalPort());
            cpr = new CpRuntime(cp, f, airplayd.getLocalPort(), audioPort);
            rt = new WlRuntime(si, cpr, f, now);
        }

        void write(String text) throws Exception {
            File tmp = new File(session.getPath() + ".new");
            try (FileOutputStream o = new FileOutputStream(tmp)) {
                o.write(text.getBytes(StandardCharsets.UTF_8));
            }
            check(tmp.renameTo(session), "session rename");
            touch();
        }

        void touch() {
            session.setLastModified(System.currentTimeMillis() - 1000L * (writes++ % 7));
        }

        /** airplayd repeats "wants" every 2 s while any is on (hmi_refresh_ms); off: airplayd gone (review M2 tests) */
        boolean refresh = true;
        long refreshedAt;
        int refreshSeq = 1000;

        void step() {
            now += 500;
            if (refresh && now - refreshedAt >= 2000) {
                refreshedAt = now;
                int m = cpr.wants();
                if (m != 0) {
                    StringBuilder b = new StringBuilder();
                    for (int k = 1; k < CpRuntime.KIND.length; k++) if ((m & (1 << k)) != 0) b.append(b.length() > 0 ? "," : "").append(CpRuntime.KIND[k]);
                    cpr.onAudio("WLAUDIO 1 " + (++refreshSeq) + " wants " + b);
                }
            }
            rt.step(now);
        }

        /** Steps for ms milliseconds, keeping the session file fresh. */
        void run(long ms) {
            for (long t = 0; t < ms; t += 500) {
                if (session.exists()) touch();
                step();
            }
        }

        String ev() {
            return si.take();
        }

        /** wl's own pauses at the start of a session (MusicPause): counted here, left out of cmds() */
        int ownPauses;

        /** Every datagram airplayd got so far, "; "-joined, without wl's own pause. */
        String cmds() throws Exception {
            StringBuilder b = new StringBuilder();
            airplayd.setSoTimeout(150);
            while (true) {
                DatagramPacket p = new DatagramPacket(new byte[512], 512);
                try {
                    airplayd.receive(p);
                } catch (SocketTimeoutException e) {
                    return b.toString();
                }
                String s = new String(p.getData(), 0, p.getLength(), StandardCharsets.UTF_8);
                check(s.endsWith("\n"), "one line per datagram");
                if (s.equals("button pause\n")) {
                    ownPauses++;
                    continue;
                }
                if (b.length() > 0) b.append("; ");
                b.append(s.trim());
            }
        }

        String logText() throws Exception {
            return log.exists() ? new String(Files.readAllBytes(log.toPath()), StandardCharsets.UTF_8) : "";
        }

        StandIn standIn() {
            check(cp.registered instanceof StandIn, "the stand-in is registered");
            return (StandIn) cp.registered;
        }

        boolean night;

        void start() throws Exception {
            standIn().setNotification(new int[] {9, 12}, GIVEN);
            ServiceConfiguration c = new ServiceConfiguration();
            c.xResolution = 800;
            c.yResolution = 480;
            c.startInNightMode = night;
            standIn().startService(c);
            step();
        }
    }

    static final String MODES = "screen=phone\naudio=car\nspeech=none\ncall=none\nturns=phone\n";
    static final String OFFER_B = "v=1\nid=s1\nstate=offered\nname=Test iPhone\nbt=a1b2c3d4e5f6\nroute=b\n" + MODES;
    static final String UP_B = "v=1\nid=s1\nstate=up\nname=Test iPhone\nbt=a1b2c3d4e5f6\nroute=b\n" + MODES;
    static final String UP_A = "v=1\nid=s1\nstate=up\nname=Test iPhone\nbt=a1b2c3d4e5f6\nroute=a\n" + MODES;
    static final String OURS = TestWl.OURS;
    static final String MODE_KEYS = "S2 A1 | 3/0/1 1/0/0 2/2/0";

    public static void main(String[] args) throws Exception {
        sessionKeys();
        routeGate();
        registrationOrder();
        startNight();
        sensorNight();
        nativeWins();
        registrationRace();
        everyMethod();
        modeChanges();
        screenEcho();
        oemIcon();
        audioExchange();
        audioVoiceMessage();
        audioReask();
        audioReaskCarOwns();
        audioReaskPending();
        audioOverUdp();
        ducking();
        duckingSafety();
        musicPause();
        hotspot();
        killSwitch();
        guards();
        reviewH1PollThread();
        reviewH2AudioHold();
        reviewH2Bridge();
        reviewM1Held();
        reviewM2Wants();
        reviewM3Clock();
        reviewM5Queue();
        reviewL1Drain();
        reviewL2Untake();
        reviewL4Bind();
        reviewL5Shutdown();
        reviewL6Failures();
        supH2Take();
        supH1Kicks();
        supL3Reannounce();
        supM3Missing();
        supL6Both();
        factoryDayNightGuard();
        supUntilFull();
        supRaceOnce();
        System.out.println("WL_CP_TESTS_PASS " + checks);
    }

    static Session parse(String s) {
        byte[] b = s.getBytes(StandardCharsets.UTF_8);
        return Session.parse(b, b.length);
    }

    static void sessionKeys() {
        Session s = parse(UP_B);
        check(s.routeB() && s.screen.equals("phone") && s.audio.equals("car") && s.speech.equals("none") && s.turns.equals("phone"),
                "route and modes parsed");
        check(!parse(UP_A).routeB() && parse(TestWl.UP).route.equals("") && parse(TestWl.UP).screen.equals("?"), "no route: not b");
        check(parse(UP_B.replace("screen=phone", "screen=Phone!")).screen.equals("?"), "odd mode word: unknown");
        byte[] h = "v=1\nhotspot=want\n".getBytes(StandardCharsets.UTF_8);
        check(Session.hotspotWanted(h, h.length) && Session.parse(h, h.length) == null, "hotspot=want without a session");
        byte[] h2 = "v=2\nhotspot=want\n".getBytes(StandardCharsets.UTF_8);
        byte[] h3 = "v=1\nhotspot=wanted\n".getBytes(StandardCharsets.UTF_8);
        check(!Session.hotspotWanted(h2, h2.length) && !Session.hotspotWanted(h3, h3.length), "hotspot: v=1 and the exact word");
    }

    static void routeGate() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.ev();
        e.write(UP_A);
        e.step();
        check(!e.ev().contains("cp "), "route a: no stand-in");
        e.write(TestWl.UP);
        e.step();
        check(!e.ev().contains("cp ") && !e.cpr.registered(), "no route key: no stand-in");
        e.write(UP_B);
        e.step();
        check(e.ev().startsWith("cp register") && e.cpr.registered(), "route b: stand-in registered");
        e.write(UP_A);
        e.step();
        checkEq(e.ev(), "cp unregister", "route back to a: withdrawn (plain)");
        check(!e.cpr.registered(), "route back to a: not registered");
    }

    /** The car's day/night at the start of a session: ServiceConfiguration.startInNightMode -> "night 1|0" after "hmi start"
     *  (the factory calls requestNightMode only on a change while connected). */
    static void startNight() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(OFFER_B);
        e.step();
        e.write(UP_B);
        e.step();
        e.ev();
        e.night = true;
        e.start();
        check(e.cmds().equals("hmi start 800 480; night 1"), "started at night: night 1 after hmi start");
        StandIn s = e.standIn();
        s.requestNightMode(false);
        e.step();
        check(e.cmds().equals("night 0"), "a later change as before");
    }

    /** The car's day/night from the factory DayNightService, also without a session (airplayd keeps it for the /info the
     *  phone reads before startService): on a change, again every DAYNIGHT_RESEND_MS, also during a session; the HMI's own
     *  value only while the sensor is unknown (not resent); three failed reads pause the reads for 30 s. */
    static void sensorNight() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.cmds();
        e.cp.dn = 2;
        e.step();
        checkEq(e.cmds(), "night 1", "no session: the sensor's night goes to airplayd at once");
        check(e.logText().contains("day/night: night (the car's sensor)"), "the change is logged");
        int reads = e.cp.dnReads;
        e.step();
        check(e.cp.dnReads == reads, "read at most once per DAYNIGHT_PERIOD_MS");
        e.run(10000);
        checkEq(e.cmds(), "", "unchanged: nothing before the resend time");
        e.run(21000);
        checkEq(e.cmds(), "night 1", "unchanged: sent again after DAYNIGHT_RESEND_MS (a restarted airplayd learns it)");
        int lines = e.logText().split("day/night: night", -1).length - 1;
        check(lines == 1, "the resend is not logged");
        e.cp.dn = 1;
        e.run(1000);
        checkEq(e.cmds(), "night 0", "day: night 0");
        e.cp.dn = 0;
        e.run(31000);
        checkEq(e.cmds(), "", "unknown sensor value: nothing sent");

        // a session: the car's sensor stays the source (as the native wired CarPlay, dio_manager, attribute 16); the HMI's
        // own value (from processDayNight with a fixed coded default it said day all night, car 2026-12-17) is only logged
        e.cp.dn = 2;
        e.run(1000);
        checkEq(e.cmds(), "night 1", "sensor night again");
        e.write(OFFER_B);
        e.step();
        e.write(UP_B);
        e.step();
        e.ev();
        e.night = false;
        e.start();
        checkEq(e.cmds(), "hmi start 800 480", "startService says day: not sent, the sensor's night is kept");
        check(e.logText().contains("day/night: the HMI says day, the car's sensor (night) is kept"), "the HMI's value is logged");
        e.run(31000);
        String c = e.cmds();
        check(c.equals(""), "during the session the sensor's night is not resent (only on a change, as wired CarPlay): " + c);
        e.cp.dn = 1;
        e.run(1000);
        checkEq(e.cmds(), "night 0", "the lights go off during the session: day at once");
        int said = e.logText().split("the HMI says day, the car's sensor \\(day\\) is kept", -1).length - 1;
        e.standIn().requestNightMode(false);
        e.step();
        e.standIn().requestNightMode(false);
        e.step();
        checkEq(e.cmds(), "", "the HMI says day as the sensor: nothing sent");
        check(e.logText().split("the HMI says day, the car's sensor \\(day\\) is kept", -1).length - 1 <= said + 1,
                "the HMI says the same as the sensor twice: at most one log line (none when its value was logged already)");
        e.standIn().requestNightMode(true);
        e.step();
        checkEq(e.cmds(), "", "requestNightMode(night) while the sensor says day: not sent");
        e.cp.dn = 0;
        e.run(1500);
        checkEq(e.cmds(), "night 1", "sensor unknown (value 0) during the session: the HMI's value counts");
        check(e.logText().contains("day/night: night (the HMI's; the car's sensor is unknown)"), "logged as the HMI's");
        e.run(31000);
        checkEq(e.cmds(), "", "the HMI's value is not resent");
        e.cp.dn = 1;
        e.run(1000);
        checkEq(e.cmds(), "night 0", "sensor known again (day): sent");
        // failures during the session: after 3 the HMI's value counts while the reads pause
        e.cp.dnFail = true;
        e.run(3500);
        checkEq(e.cmds(), "night 1", "reads failing in a session: the HMI's night is sent during the backoff");
        e.cp.dnFail = false;
        e.run(31000);
        checkEq(e.cmds(), "night 0", "readable again after the pause: the sensor's day");
        e.cp.dn = 2;
        e.run(1000);
        checkEq(e.cmds(), "night 1", "sensor night");
        e.session.delete();
        e.run(1500);
        c = e.cmds();
        check(c.equals("hmi stop"), "session end: no resend before 30 s: " + c);
        e.run(31000);
        checkEq(e.cmds(), "night 1", "outside the session the sensor's value is resent after 30 s");

        // failures: three in a row pause the reads for 30 s (review M4: no longer off for the whole start), then read again
        e.cp.dnFail = true;
        e.run(5000);
        check(e.logText().contains("day/night: the factory service is not readable, read again every 30 s"), "paused after 3 failures");
        reads = e.cp.dnReads;
        e.cp.dnFail = false;
        e.cp.dn = 1;
        e.run(5000);
        check(e.cp.dnReads == reads && e.cmds().equals(""), "paused: no reads or datagrams within the 30 s");
        e.run(30000);
        check(e.cp.dnReads > reads && e.logText().contains("day/night: readable again") && e.cmds().contains("night 0"),
                "after the pause: read again, day sent");
    }

    static void registrationOrder() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.ev();
        e.write(OFFER_B);
        e.step();
        check(e.ev().equals("cp register; list [" + OURS + "]"), "registered before the device is listed");
        e.write(UP_B);
        e.step();
        check(e.ev().equals("state 22348 2 4; state 22348 1 4"), "the CarPlay service exists before SI says CONNECTED");
        e.start();
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "startService: the modes to the HMI through the given listener");
        check(e.cmds().equals("hmi start 800 480; night 0"), "startService -> hmi start, then the car's day/night (day)");
        e.session.delete();
        e.step();
        check(e.ev().equals("state 22348 0 4; list []; cp unregister"), "session end: SI ends first, then the stand-in goes");
        check(e.cmds().equals("hmi stop"), "-> hmi stop");
        check(e.logText().contains("stand-in DSICarplay withdrawn: no session"), "withdrawal logged");
    }

    static void nativeWins() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.cp.nativeUp = true;
        e.write(UP_B);
        e.step();
        check(!e.ev().contains("cp register") && e.logText().contains("a native DSICarplay is registered"), "native present: none");
        e.cp.nativeUp = false;
        e.run(1000);
        check(e.ev().contains("cp register"), "native gone: registered");
        e.cp.nativeUp = true;
        e.step();
        checkEq(e.ev(), "cp unregister hidden", "native appeared: withdrawn, hidden from the skeleton");
        e.run(2000);
        check(!e.ev().contains("cp register"), "not again while the native is there");
        e.cp.nativeUp = false;
        e.run(1000);
        check(e.ev().contains("cp register"), "back after the native left");

        // cable (native DSICarplay) while the daemons report a wireless session with the phone keeping the screen: the
        // HMI's requestModeChange (take/borrow on entering GEM) goes to the native DSICarplay, never to wl; wl sends no
        // updateMode, no modes and no showui, and its SI interceptors pass every DSICarplay call unchanged
        Env c = new Env();
        c.rt.attach(false);
        c.cp.nativeUp = true;
        c.write(UP_P);
        c.run(CpRuntime.ECHO_MS * 4);
        String ev = c.ev(), cmds = c.cmds();
        check(!ev.contains("cp register") && !ev.contains("updateMode") && !ev.contains("responseModeChange"),
                "cable: no stand-in, nothing to the HMI's CarPlay (" + ev + ")");
        check(!cmds.contains("modes") && !cmds.contains("showui"), "cable: nothing about the screen to the phone (" + cmds + ")");
        Object[] mc = {new Object()};
        check(c.rt.serviceBefore("org.dsi.ifc.carplay.DSICarplay", 0, 1, mc)
                && c.rt.listenerBefore("org.dsi.ifc.carplay.DSICarplayListener", 0, 1, mc), "cable: DSICarplay calls pass the interceptors");
    }

    static void registrationRace() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.ev();
        e.cp.raceOnce = true;
        e.write(UP_B);
        e.step();
        String ev = e.ev();
        check(ev.startsWith("cp register; cp unregister hidden; cp reannounce"), "race: withdrawn at once, native announced again (" + ev + ")");
        check(!e.cpr.registered(), "race: not registered");
    }

    static void everyMethod() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.start();
        e.ev();
        e.cmds();
        StandIn s = e.standIn();
        // postButtonEvent
        s.postButtonEvent(DSICarplay.BUTTON_HOME, DSICarplay.BUTTONSTATE_PRESSED);
        s.postButtonEvent(DSICarplay.BUTTON_HOME, DSICarplay.BUTTONSTATE_RELEASED);
        s.postButtonEvent(DSICarplay.BUTTON_SELECT, DSICarplay.BUTTONSTATE_PRESSED);
        s.postButtonEvent(DSICarplay.BUTTON_SELECT, DSICarplay.BUTTONSTATE_RELEASED);
        s.postButtonEvent(DSICarplay.BUTTON_VOICE, DSICarplay.BUTTONSTATE_PRESSED);
        s.postButtonEvent(DSICarplay.BUTTON_VOICE, DSICarplay.BUTTONSTATE_RELEASED);
        s.postButtonEvent(DSICarplay.BUTTON_LEFT, DSICarplay.BUTTONSTATE_PRESSED);
        s.postButtonEvent(DSICarplay.BUTTON_PLAY_PAUSE, DSICarplay.BUTTONSTATE_RELEASED);
        s.postButtonEvent(DSICarplay.BUTTON_ACCEPT_CALL, DSICarplay.BUTTONSTATE_RELEASED);
        s.postButtonEvent(DSICarplay.BUTTON_PRIMARY, DSICarplay.BUTTONSTATE_RELEASED);
        e.step();
        check(e.cmds().equals("button home; knob down; knob up; siri down; siri up; knob nudge -1 0; button playpause; button hook"),
                "postButtonEvent");
        check(e.logText().contains("postButtonEvent(16, 1) not mapped"), "unmapped button logged");
        check(StandIn.buttonCommand(DSICarplay.BUTTON_BACK, 1).equals("button back")
                && StandIn.buttonCommand(DSICarplay.BUTTON_SKIP_FORWARD, 1).equals("button next")
                && StandIn.buttonCommand(DSICarplay.BUTTON_SEEK_BACKWARD, 1).equals("button prev")
                && StandIn.buttonCommand(DSICarplay.BUTTON_END_CALL, 1).equals("button drop")
                && StandIn.buttonCommand(DSICarplay.BUTTON_FLASH_CALL, 1).equals("button flash")
                && StandIn.buttonCommand(DSICarplay.BUTTON_PLAY, 1).equals("button play")
                && StandIn.buttonCommand(DSICarplay.BUTTON_PAUSE, 1).equals("button pause")
                && StandIn.buttonCommand(DSICarplay.BUTTON_DOWN, 0).equals("knob nudge 0 1")
                && StandIn.buttonCommand(DSICarplay.BUTTON_HOME, 7) == null, "button table");
        // postTouchEvent (the factory: source 1, state 1 pressed / 0 released)
        s.postTouchEvent(1, 0, new TouchEvent[] {new TouchEvent(1, 1)});
        s.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(10, 20)});
        s.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(15, 25)});
        s.postTouchEvent(1, 0, new TouchEvent[] {new TouchEvent(15, 26)});
        s.postTouchEvent(1, 1, new TouchEvent[0]);
        // postRotaryEvent
        s.postRotaryEvent(-1);
        s.postRotaryEvent(0);
        s.postRotaryEvent(500);
        e.step();
        check(e.cmds().equals("touch down 10 20; touch move 15 25; touch up 15 26; knob rotate -1; knob rotate 127"),
                "postTouchEvent, postRotaryEvent");
        // postCharacterEvent, responseUpdateMode, responseBTDeactivation, requestSIRIAction(PREWARM): logged only
        s.postCharacterEvent(0, new String[] {"a"});
        s.responseUpdateMode(new Resource[0], new AppState[0]);
        s.responseBTDeactivation();
        s.requestSIRIAction(DSICarplay.SIRIACTION_PREWARM);
        e.step();
        String log = e.logText();
        check(e.cmds().isEmpty() && log.contains("postCharacterEvent(0, 1 strings)") && log.contains("responseUpdateMode(0 resources")
                && log.contains("responseBTDeactivation()") && log.contains("requestSIRIAction(0)"), "logged-only methods");
        // requestNightMode, requestSIRIAction, requestUI, requestUI2
        s.requestNightMode(true);
        s.requestNightMode(false);
        s.requestSIRIAction(DSICarplay.SIRIACTION_START);
        s.requestSIRIAction(DSICarplay.SIRIACTION_STOP);
        s.requestUI(DSICarplay.UI_NAVIGATION);
        s.requestUI(DSICarplay.UI_HOME);
        s.requestUI2("maps:?q=x");
        s.requestUI2("bad url");
        e.ev();
        e.step();
        check(e.cmds().equals("night 1; night 0; siri down; siri up; showui maps:; showui; showui maps:?q=x; showui"),
                "requestNightMode, requestSIRIAction, requestUI, requestUI2");
        checkEq(e.ev(), "", "requestUI: no confirm before the phone answered");
        e.run(CpRuntime.ECHO_MS + 200);
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "requestUI: updateMode confirmed again (phone unchanged, after ECHO_MS)");
        // requestModeChange (sync in the factory: answered with responseModeChange)
        s.requestModeChange(new ResourceRequest[] {new ResourceRequest(2, 1, 1, 0, 0, 0)}, new AppStateRequest[0], "User initiated");
        e.step();
        check(e.cmds().equals("modes screen take"), "requestModeChange -> modes screen take");
        checkEq(e.ev(), "cp responseModeChange S1 A1 | 3/0/1 1/0/0 2/2/0", "answered: screen at the main unit");
        // responseUpdateMainAudioType
        s.responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cmds().equals("audio granted media 0"), "responseUpdateMainAudioType -> audio granted");
        // clearNotification: accepted, nothing sent
        s.clearNotification(GIVEN);
        s.clearNotification(9, GIVEN);
        s.clearNotification(new int[] {9}, GIVEN);
        e.step();
        check(e.cmds().isEmpty(), "clearNotification: nothing");
        // a withdrawn stand-in ignores everything
        e.cp.nativeUp = true;
        e.step();
        e.ev();
        e.cmds();
        s.requestNightMode(true);
        s.postRotaryEvent(1);
        e.step();
        check(e.cmds().isEmpty() && !s.isActive(), "withdrawn: calls ignored");
        check(StandIn.uiUrl(DSICarplay.UI_PHONE).equals("mobilephone:") && StandIn.uiUrl(DSICarplay.UI_MEDIA).equals("music:")
                && StandIn.uiUrl(DSICarplay.UI_MEDIA_NOWPLAYING).equals("nowplaying:") && StandIn.safeUrl("x".repeat(201)) == null,
                "requestUI URLs");
    }

    static void modeChanges() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.ev();
        e.run(1000);
        check(e.ev().isEmpty(), "no updateMode before startService");
        e.start();
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "after startService");
        e.run(1000);
        check(e.ev().isEmpty(), "unchanged: not sent again");
        e.write(UP_B.replace("speech=none", "speech=recognizing").replace("audio=car", "audio=phone"));
        e.step();
        checkEq(e.ev(), "cp updateMode S2 A2 | 3/2/3 1/0/0 2/2/0 (given)", "phone took audio, Siri listening");
        e.write(UP_B.replace(MODES, "screen=?\n"));
        e.step();
        checkEq(e.ev(), "cp updateMode S2 A2 | (given)", "unknown modes: the screen and audio owners reported last are kept (review M1), unknown app states left out");
        e.cp.failUpdate = new IllegalStateException("no CarPlay notification listener yet");
        e.write(UP_B);
        e.step();
        check(!e.cpr.isOff() && e.logText().contains("updateMode failed"), "factory call failure: logged, still on");
        e.cp.failUpdate = null;
        e.step();
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "retried at the next poll");
        StandIn s = e.standIn();
        s.requestModeChange(new ResourceRequest[] {new ResourceRequest(1, 4, 1, 0, 0, 0), new ResourceRequest(7, 1, 1, 0, 0, 0)},
                null, null);
        e.step();
        check(e.cmds().contains("modes audio unborrow") && e.ev().equals("cp responseModeChange S2 A2 | 3/0/1 1/0/0 2/2/0")
                && e.logText().contains("resource 7 transfer 1 not forwarded"), "unborrow audio; unknown resource logged");
    }

    static final String UP_P = UP_B + "modereq=prio\n";
    static final String CANVAS_LEFT = "Take Screen: Carplay canvas was left";

    static ResourceRequest screenReq(int transfer) {
        return new ResourceRequest(DSICarplay.RESOURCE_MAIN_SCREEN, transfer, DSICarplay.RESOURCETRANSFERPRIORITY_USER_INITIATED, 1, 1, 1);
    }

    static void ask(StandIn s, int transfer, String reason) {
        s.requestModeChange(new ResourceRequest[] {screenReq(transfer)}, new AppStateRequest[0], reason);
    }

    static Env screenEnv(String session) throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(session);
        e.step();
        e.start();
        e.ev();
        e.cmds();
        return e;
    }

    /** V5-6 / V5-5 (visit 4): the HMI learns the phone's answer to a screen request only from updateMode. */
    static void screenEcho() throws Exception {
        // the HMI leaves its canvas (nav prompt, drive profile), the phone keeps the screen -> the car keeps it: wl never
        // takes the screen from the car (user decision 2026-11-28)
        Env e = screenEnv(UP_P);
        StandIn s = e.standIn();
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_TAKE, CANVAS_LEFT);
        e.step();
        checkEq(e.cmds(), "modes screen take user", "canvas left: take with the HMI's priority (user) to the phone");
        checkEq(e.ev(), "cp responseModeChange S1 A1 | 3/0/1 1/0/0 2/2/0", "answered at once (the HMI ignores the answer)");
        e.step();
        checkEq(e.ev(), "", "waiting for the phone's answer");
        e.run(CpRuntime.ECHO_MS);
        checkEq(e.ev(), "", "the phone kept the screen: nothing reported, the car keeps its screen");
        check(e.logText().contains("screen take (" + CANVAS_LEFT + "): the phone did not give the screen (phone); the car keeps it"),
                "refused take logged");
        e.run(3000);
        checkEq(e.ev(), "", "never restored");
        check(e.cmds().isEmpty(), "nothing more to the phone");
        // while the car holds the screen, a change of the phone's modes never reports the screen at the device
        e.write(UP_P.replace("call=none", "call=phone"));
        e.step();
        checkEq(e.ev(), "cp updateMode S1 A1 | 3/0/1 1/2/0 2/2/0 (given)", "call while the car holds: screen reported at the car");
        e.write(UP_P);
        e.step();
        e.ev();
        // the car ends its use: untake, the phone has the screen -> reported at the device
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_UNTAKE, "Untake Screen");
        e.step();
        checkEq(e.cmds(), "modes screen untake", "car done: untake");
        e.ev();
        e.run(CpRuntime.ECHO_MS + 200);
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "after the car's untake: CarPlay reported");
        check(e.cmds().isEmpty(), "the phone had the screen: no showui");

        // HOME/MENU: the phone gives the screen (screen=car) -> reported, the HMI stays where the user went
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_TAKE, CANVAS_LEFT);
        e.step();
        checkEq(e.cmds(), "modes screen take user", "HOME: take to the phone");
        e.ev();
        e.write(UP_P.replace("screen=phone", "screen=car"));
        e.step();
        checkEq(e.ev(), "cp updateMode S1 A1 | 3/0/1 1/0/0 2/2/0 (given)", "HOME: the phone gave the screen, reported at once");
        e.run(5000);
        check(e.ev().isEmpty() && e.cmds().isEmpty(), "HOME: the car keeps the screen, no restore, no showui");
        check(e.logText().contains("(screen take answered: car)"), "HOME: answer logged");
        // back to CarPlay from the HMI menu: requestUI -> showui, confirmed after the phone's answer
        s.requestUI(DSICarplay.UI_HOME);
        e.step();
        checkEq(e.cmds(), "showui", "back to CarPlay: showui");
        checkEq(e.ev(), "", "no stale confirm (the phone has not answered yet)");
        e.write(UP_P);
        e.step();
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "the phone took the screen: reported");

        // the HMI's order reaches the phone unchanged: take, then requestUI in the same poll (44131 of visit 4)
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_TAKE, CANVAS_LEFT);
        s.requestUI(DSICarplay.UI_HOME);
        e.step();
        checkEq(e.cmds(), "modes screen take user; showui", "take before showui, as the HMI called them");
        e.ev();
        e.run(CpRuntime.ECHO_MS + 200);
        checkEq(e.ev(), "cp updateMode " + MODE_KEYS + " (given)", "re-entered canvas: one confirm");
        check(count(e.logText(), "the phone did not give the screen") == 1, "the requestUI replaced the waiting take");

        // V5-5: popup (phone call) borrows the screen, the phone gives it; popup closed -> unborrow; the phone keeps it at
        // the car -> showui, then reported once the phone took it
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_BORROW, "Borrow Screen: Popup was opended");
        e.step();
        checkEq(e.cmds(), "modes screen borrow user", "popup: borrow with the HMI's priority");
        e.ev();
        e.write(UP_P.replace("screen=phone", "screen=car").replace("call=none", "call=phone"));
        e.step();
        checkEq(e.ev(), "cp updateMode S1 A1 | 3/0/1 1/2/0 2/2/0 (given)", "borrow answered: screen at the car");
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_UNBORROW, "Unborrow Screen: Popup was closed");
        e.step();
        checkEq(e.cmds(), "modes screen unborrow", "popup closed: unborrow (no priority word)");
        checkEq(e.ev(), "cp responseModeChange S2 A1 | 3/0/1 1/2/0 2/2/0", "unborrow answered");
        e.run(CpRuntime.ECHO_MS + 200);
        checkEq(e.cmds(), "showui", "the phone kept the screen at the car: showui");
        check(e.logText().contains("screen given back (Unborrow Screen: Popup was closed) but the phone keeps it at the car: showui"),
                "showui after unborrow logged");
        checkEq(e.ev(), "", "nothing reported before the phone answers the showui");
        e.write(UP_P.replace("call=none", "call=phone"));
        e.step();
        checkEq(e.ev(), "cp updateMode S2 A1 | 3/0/1 1/2/0 2/2/0 (given)", "CarPlay back after the popup: screen at the device");
        e.run(3000);
        check(e.cmds().isEmpty() && e.ev().isEmpty(), "after the popup: nothing more");
        // unborrow the phone answers at once: no showui
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_BORROW, "Borrow Screen: Popup was opended");
        e.step();
        e.write(UP_P.replace("screen=phone", "screen=car"));
        e.step();
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_UNBORROW, "Unborrow Screen: Popup was closed");
        e.step();
        e.write(UP_P);
        e.step();
        e.run(2000);
        checkEq(e.cmds(), "modes screen borrow user; modes screen unborrow", "unborrow answered by the phone: no showui");

        // a full queue (touch flood) still takes a mode request, and the order is kept
        for (int i = 0; i < CpRuntime.QUEUE_MAX; i++) s.postRotaryEvent(1);
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_TAKE, CANVAS_LEFT);
        e.step();
        String flood = e.cmds();
        check(flood.endsWith("knob rotate 1; modes screen take user")
                && count(flood, "knob rotate 1") == CpRuntime.QUEUE_MAX - CpRuntime.MODE_RESERVE, "touch flood: the mode request kept, last");
        check(e.ev().startsWith("cp responseModeChange") && e.logText().contains("stand-in queue full: "
                + (CpRuntime.MODE_RESERVE) + " calls dropped"), "flood: answered, the dropped commands logged");
        e.write(UP_P.replace("screen=phone", "screen=car"));
        e.step();
        e.write(UP_P);
        e.run(2000);
        e.ev();
        e.cmds();

        // an untake loop of the HMI the phone keeps at the car: at most SHOWUI_MAX showui per SHOWUI_WINDOW_MS
        e = screenEnv(UP_P.replace("screen=phone", "screen=car"));
        s = e.standIn();
        for (int i = 0; i < CpRuntime.SHOWUI_MAX + 1; i++) {
            ask(s, DSICarplay.RESOURCETRANSFERTYPE_UNTAKE, "Untake Screen");
            e.run(CpRuntime.ECHO_MS + 500);
            e.run(CpRuntime.ECHO_MS + 500);
        }
        e.ev();
        check(count(e.cmds(), "showui") == CpRuntime.SHOWUI_MAX, "showui SHOWUI_MAX times");
        check(e.logText().contains("no showui (already 3 within the window)"), "limit logged");
        e.run(CpRuntime.SHOWUI_WINDOW_MS);
        e.cmds();
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_UNTAKE, "Untake Screen");
        e.run(CpRuntime.ECHO_MS + 500);
        check(e.cmds().contains("showui"), "after the window: showui again");

        // airplayd without modereq=prio (older build): three words; the refused take is left with the car as well
        e = screenEnv(UP_B);
        s = e.standIn();
        ask(s, DSICarplay.RESOURCETRANSFERTYPE_TAKE, CANVAS_LEFT);
        e.run(3000);
        checkEq(e.cmds(), "modes screen take", "old airplayd: take without the priority word");
        check(!e.ev().contains("cp updateMode") && e.logText().contains("the car keeps it, nothing reported"),
                "old airplayd: nothing reported");
        check(parse(UP_P).modePrio && !parse(UP_B).modePrio && !parse(UP_B + "modereq=yes\n").modePrio, "modereq=prio parsed");
        check("user".equals(CpRuntime.priorityWord(1)) && "nice".equals(CpRuntime.priorityWord(2)) && CpRuntime.priorityWord(0) == null,
                "priority words");
    }

    static int count(String text, String part) {
        int n = 0;
        for (int i = text.indexOf(part); i >= 0; i = text.indexOf(part, i + 1)) n++;
        return n;
    }

    /** Visit 5: the phone's OEM icon -> requestUI -> oemui= -> logged once per tap; the factory oemAppSelected (App-Connect,
     *  as with a cable; user decision 2026-12-04). */
    static void oemIcon() throws Exception {
        check(parse(UP_P + "oemui=7\n").oemUi == 7 && parse(UP_P).oemUi == 0 && parse(UP_P + "oemui=x1\n").oemUi == 0
                && parse(UP_P + "oemui=1234567890\n").oemUi == 0, "oemui= parsed (digits, 1..9)");
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_P + "oemui=3\n");
        e.step();
        e.ev();
        e.write(UP_P + "oemui=4\n");
        e.step();
        check(!e.ev().contains("oemAppSelected") && e.logText().contains("before the HMI started the service"),
                "before startService: not forwarded");
        e.start();
        e.ev();
        e.cmds();
        e.run(1000);
        checkEq(e.ev(), "", "an old count is never replayed");
        e.write(UP_P + "oemui=5\n");
        e.step();
        checkEq(e.ev(), "cp oemAppSelected (given)", "a tap: oemAppSelected as with a cable");
        String oc = e.cmds();
        check(oc.startsWith("modes screen take"), "a tap: the phone is asked to give the screen back (" + oc + ")");
        check(count(e.logText(), "OEM icon tapped") == 1, "a tap: logged once");
        e.write(UP_P + "oemui=6\n");
        e.step();
        e.write(UP_P + "oemui=7\n");
        e.step();
        check(count(e.logText(), "OEM icon tapped") == 1 && !e.ev().contains("oemAppSelected"), "the rest of the burst within 2 s: nothing");
        e.run(CpRuntime.OEM_UI_GAP_MS);
        e.write(UP_P + "oemui=8\n");
        e.step();
        check(count(e.logText(), "OEM icon tapped") == 2 && e.ev().contains("oemAppSelected"), "the next tap after 2 s: again");
        e.write(UP_P.replace("id=s1", "id=s2") + "oemui=9\n");
        e.step();
        check(count(e.logText(), "OEM icon tapped") == 2 && !e.ev().contains("oemAppSelected"), "a new session: its first count is only remembered");
        // requestPage (pmcp-ui Pages.request, kept for later) by reflection: three outcomes
        com.pmcp.ui.ext.Pages.mode = 1;
        check(e.cpr.requestPage() == 1 && "wlcp".equals(com.pmcp.ui.ext.Pages.last), "requestPage: recorded");
        com.pmcp.ui.ext.Pages.mode = 0;
        check(e.cpr.requestPage() == 0, "requestPage: refused");
        e.cpr.pagesClass = "com.pmcp.ui.ext.NoSuchPages";
        check(e.cpr.requestPage() == -1, "requestPage: no class");
    }

    /** Navigation prompt ducking (DESIGN.md "Ducking"): airplayd's duck / unduck -> DSICarplayListener.duckAudio /
     *  unduckAudio through the listener the HMI gave; a duck while ducked only restarts the timer, an unduck while not
     *  ducked does nothing; malformed datagrams are refused. */
    static void ducking() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.ev();
        check(e.cpr.onAudio("WLAUDIO 1 1 duck 500 0.200\n"), "duck parsed");
        e.step();
        check(!e.ev().contains("cp duck") && !e.cpr.ducked() && e.logText().contains("before the HMI started the CarPlay service: ignored"),
                "before startService: no duck");
        e.start();
        e.ev();
        e.cmds();
        check(e.cpr.onAudio("WLAUDIO 1 2 duck 500 0.200"), "duck");
        e.step();
        checkEq(e.ev(), "cp duck 500 0.2 (given)", "duckAudio on the given listener");
        check(e.cpr.ducked() && e.logText().contains("cp duckAudio(500 0.2)"), "ducked, logged");
        check(e.cmds().isEmpty(), "nothing answered to airplayd");
        check(e.cpr.onAudio("WLAUDIO 1 3 duck 700 0.300"), "second duck");
        e.step();
        check(e.ev().isEmpty() && e.logText().contains("while ducked: safety timer restarted"), "duck while ducked: no second call");
        check(e.cpr.onAudio("WLAUDIO 1 4 unduck 300"), "unduck");
        e.step();
        checkEq(e.ev(), "cp unduck 300 (given)", "unduckAudio");
        check(!e.cpr.ducked() && e.logText().contains("cp unduckAudio(300)"), "not ducked, logged");
        check(e.cpr.onAudio("WLAUDIO 1 5 unduck 300"), "unduck again");
        e.step();
        check(e.ev().isEmpty() && e.logText().contains("unduckAudio(300) while not ducked: nothing to do"), "unduck while not ducked: no-op");
        check(e.cpr.onAudio("WLAUDIO 1 6 duck 800 -"), "duck without a volume");
        e.step();
        checkEq(e.ev(), "cp duck 800 0.0 (given)", "no volume: 0.0");
        check(e.cpr.onAudio("WLAUDIO 1 7 unduck 99999999"), "unduck with a long duration");
        e.step();
        checkEq(e.ev(), "cp unduck 60000 (given)", "duration clamped");
        // duck and unduck before one poll: the newest wins (not ducked: nothing)
        e.cpr.onAudio("WLAUDIO 1 8 duck 500 0.5");
        e.cpr.onAudio("WLAUDIO 1 9 unduck 500");
        e.step();
        check(e.ev().isEmpty() && !e.cpr.ducked(), "duck + unduck in one poll: nothing");
        check(!e.cpr.onAudio("WLAUDIO 1 10 duck 500") && !e.cpr.onAudio("WLAUDIO 1 10 duck x 0.2")
                && !e.cpr.onAudio("WLAUDIO 1 10 duck 500 -0.2") && !e.cpr.onAudio("WLAUDIO 1 10 duck 500 0.2.1")
                && !e.cpr.onAudio("WLAUDIO 1 10 duck 500 1e3") && !e.cpr.onAudio("WLAUDIO 1 10 unduck")
                && !e.cpr.onAudio("WLAUDIO 1 10 unduck 5 6") && !e.cpr.onAudio("WLAUDIO 2 10 duck 500 0.2")
                && !e.cpr.onAudio("WLAUDIO 1 10 duck 500 ."), "malformed duck datagrams refused");
        e.step();
        check(e.ev().isEmpty(), "nothing from the refused ones");
        check(e.cpr.onAudio("WLAUDIO 1 11 duck 500 7"), "volume above 1");
        e.step();
        checkEq(e.ev(), "cp duck 500 1.0 (given)", "volume clamped to 1");
        // the session ends while ducked: unduck before the stand-in is withdrawn
        e.session.delete();
        e.step();
        String ev = e.ev();
        check(ev.contains("cp unduck 500 (given)") && ev.contains("cp unregister") && ev.indexOf("cp unduck") < ev.indexOf("cp unregister"),
                "session end: unduck first, then the withdrawal (" + ev + ")");
        check(!e.cpr.ducked() && e.logText().contains("cp unduck (safety: stand-in withdrawn: no session)"), "safety logged");
        // without a stand-in: a duck datagram is dropped
        check(e.cpr.onAudio("WLAUDIO 1 12 duck 500 0.2"), "duck without a stand-in");
        e.step();
        check(!e.ev().contains("cp duck") && !e.cpr.ducked(), "no stand-in: no duck");
        e.write(UP_B);
        e.step();
        e.start();
        check(!e.ev().contains("cp duck"), "the dropped duck does not come back with the next stand-in");
    }

    /** The 20 s safety timer, a failing factory call, and the kill switch while ducked. */
    static void duckingSafety() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.start();
        e.ev();
        e.cpr.onAudio("WLAUDIO 1 1 duck 500 0.2");
        e.step();
        checkEq(e.ev(), "cp duck 500 0.2 (given)", "duck");
        e.run(15000);
        e.cpr.onAudio("WLAUDIO 1 2 duck 500 0.2");   // a repeated duck restarts the timer
        e.step();
        e.run(15000);
        check(!e.ev().contains("cp unduck") && e.cpr.ducked(), "timer restarted by the repeated duck: still ducked after 30 s");
        e.run(6000);
        check(e.ev().contains("cp unduck 500 (given)") && !e.cpr.ducked()
                && e.logText().contains("cp unduck (safety: no unduck within 20 s)"), "20 s without an unduck: unduck by wl");
        e.cpr.onAudio("WLAUDIO 1 3 unduck 500");
        e.step();
        check(e.ev().isEmpty(), "the late unduck: nothing");
        e.cp.failDuck = new IllegalStateException("no CarPlay notification listener yet");
        e.cpr.onAudio("WLAUDIO 1 4 duck 500 0.2");
        e.step();
        check(e.cpr.ducked() && e.logText().contains("duckAudio failed: java.lang.IllegalStateException"),
                "failed duck: still held (the factory may have set 155), logged");
        e.cpr.onAudio("WLAUDIO 1 5 unduck 500");
        e.step();
        check(!e.cpr.ducked() && e.logText().contains("unduckAudio(500) failed"), "failed duck: the phone's unduck is still attempted");
        e.cpr.onAudio("WLAUDIO 1 6 duck 500 0.2");
        e.step();
        check(e.cpr.ducked(), "failed duck again: held");
        e.run(21000);
        check(!e.cpr.ducked() && e.logText().contains("cp unduck (safety") || e.logText().contains("(safety: no unduck within 20 s)"),
                "failed duck: the safety timer releases it");
        e.cp.failDuck = null;
        e.cpr.onAudio("WLAUDIO 1 7 duck 500 0.2");
        e.step();
        check(e.cpr.ducked() && e.ev().endsWith("cp duck 500 0.2 (given)"), "duck works again");
        e.cpr.shutdown("kill switch");
        String ev = e.ev();
        check(ev.contains("cp unduck 500 (given)") && ev.indexOf("cp unduck") < ev.indexOf("cp unregister") && !e.cpr.ducked(),
                "shutdown while ducked: unduck before the withdrawal (" + ev + ")");
    }

    static void audioExchange() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.ev();
        check(e.cpr.onAudio("WLAUDIO 1 3 want phone on\n"), "want parsed");
        e.step();
        check(e.cmds().equals("audio granted none 3") && e.ev().isEmpty(), "before startService: not granted, nothing asked");
        e.start();
        String ev = e.ev();
        check(ev.equals("cp updateMode S2 A2 | 3/0/1 1/0/0 2/2/0 (given); cp audioType 3"),
                "started: audio resource at the device, then updateMainAudioType(telephony) (" + ev + ")");
        check(e.cmds().equals("hmi start 800 480; night 0"), "no grant yet (pending)");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_TELEPHONY);
        e.step();
        check(e.cmds().equals("audio granted phone 3") && e.cpr.granted() == 3, "the HMI's answer -> audio granted phone");
        check(e.cpr.onAudio("WLAUDIO 1 4 want media on"), "second want");
        e.step();
        check(e.ev().isEmpty() && e.cmds().equals("audio granted phone 4"), "phone keeps priority over media; event answered");
        check(e.cpr.onAudio("WLAUDIO 1 5 want phone off"), "phone off");
        e.step();
        checkEq(e.ev(), "cp audioType 2", "media now");
        e.run(6000);
        check(e.cmds().equals("audio granted none 5") && e.logText().contains("did not answer updateMainAudioType(media) within 5 s"),
                "no answer within 5 s: not granted");
        check(e.cpr.onAudio("WLAUDIO 1 9 wants none"), "refresh: none");
        e.step();
        check(e.ev().equals("cp updateMode " + MODE_KEYS + " (given); cp audioType 0"), "all off: audio back to the car, type none");
        check(!e.cpr.onAudio("WLAUDIO 2 1 want media on") && !e.cpr.onAudio("WLAUDIO 1 x want media on")
                && !e.cpr.onAudio("WLAUDIO 1 1 want loud on") && !e.cpr.onAudio("WLAUDIO 1 1 want media maybe")
                && !e.cpr.onAudio("WLAUDIO 1 1 wants media,loud") && !e.cpr.onAudio("hello")
                && !e.cpr.onAudio("WLAUDIO 1 1 want media on extra x y z w"), "malformed datagrams ignored");
        check(CpRuntime.effective((1 << 1) | (1 << 2)) == 1 && CpRuntime.effective((1 << 4) | (1 << 2)) == 4
                && CpRuntime.effective(0) == 0, "priority phone > speech > alert > media");
    }

    static int pauses(Env e) throws Exception {
        e.cmds();
        int n = e.ownPauses;
        e.ownPauses = 0;
        return n;
    }

    /** Every session starts with the music paused: one pause when CarPlay music starts right after connecting. */
    static void musicPause() throws Exception {
        Env e = started(UP_B);
        e.run(1000);
        check(pauses(e) == 0, "music: no music: nothing");
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(pauses(e) == 1 && e.cpr.granted() == 0 && e.logText().contains("| music music started with the session: pause sent"),
                "music: started with the session: one pause at once, before the HMI's grant");
        e.run(3000);
        e.cpr.onAudio("WLAUDIO 1 2 want media off");
        e.step();
        e.cpr.onAudio("WLAUDIO 1 3 want media on");
        e.run(8000);
        check(pauses(e) == 0, "music: started again in the same session: left alone");
        e.session.delete();
        e.run(3000);
        e.write(UP_B);
        e.step();
        e.cpr.onAudio("WLAUDIO 1 4 want media on");
        e.run(2000);
        check((e.cpr.wants() & 4) != 0 && pauses(e) == 0, "music: the same session id back after not live: not paused twice");
        e.write(UP_B.replace("id=s1", "id=s2"));
        e.run(1000);
        check(pauses(e) == 1, "music: a new session: paused again");

        e = new Env();   // the stream opened before our SI state went live
        e.rt.attach(false);
        e.write(OFFER_B);
        e.step();
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.run(1000);
        check(pauses(e) == 0, "music: not live yet: nothing");
        e.write(UP_B);
        e.step();
        check(pauses(e) == 1, "music: live: paused");

        e = started(UP_B);
        e.run(7000);
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.run(2000);
        check(pauses(e) == 0, "music: started later: the user's own, nothing");

        for (String c : new String[] {"touch down 5 5", "button play", "knob down", "siri down"}) {
            e = started(UP_B);
            e.cpr.hmiCommand(c);
            e.step();
            e.cpr.onAudio("WLAUDIO 1 1 want media on");
            e.run(2000);
            check(pauses(e) == 0 && e.logText().contains("| music the user touched"), "music: user input first (" + c + "): nothing");
        }

        e = started(UP_B);
        e.cpr.onAudio("WLAUDIO 1 1 want speech on");
        e.run(2000);
        check(pauses(e) == 0, "music: Siri, a call or a prompt: nothing");

        MusicPause f = new MusicPause(new MusicPause.Audio() {
            public int wants() {
                throw new IllegalStateException("broken");
            }

            public int inputs() {
                return 0;
            }

            public void pause() {
            }
        }, new WlFiles(e.session.getPath(), e.request.getPath(), e.state.getPath(), e.kill.getPath(), e.log.getPath(), 9));
        f.poll(parse(UP_B), true, 1000L);
        check(f.isOff() && !e.rt.isOff(), "music: a fault switches only this part off");
    }

    /** Issue #11 tester 2026-12-16: music paused, a WhatsApp voice message recorded (stream 100 with the microphone, audioType
     *  "default" -> media) and played, music resumed: silent, chimes (stream 101, no grant needed) audible. Every media want
     *  after an all-off must ask the HMI again (updateMainAudioType(media)) and
     *  pass the answer on; overlapping streams of the same kind ask nothing new and keep the grant. */
    static void audioVoiceMessage() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B.replace("audio=car", "audio=phone"));
        e.step();
        e.start();
        e.ev();
        e.cmds();
        // music (102)
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "music: updateMainAudioType(media)");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cmds().endsWith("audio granted media 1"), "music: granted");
        // paused: the phone tears 102 down after a while, the phone keeps audio=phone in its modes
        e.cpr.onAudio("WLAUDIO 1 2 want media off");
        e.step();
        check(e.ev().endsWith("cp audioType 0") && e.cpr.granted() == 0, "pause: type none, nothing granted");
        e.cmds();
        // voice message: stream 100 "default" (media) with the microphone
        e.cpr.onAudio("WLAUDIO 1 3 want media on");
        e.step();
        String ev = e.ev();
        check(ev.endsWith("cp audioType 2"), "recording: updateMainAudioType(media) again (" + ev + ")");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cmds().endsWith("audio granted media 3") && e.cpr.granted() == 2, "recording: granted media");
        // music resumed while the voice message stream is still open: same kind, nothing new asked, the grant stays
        e.cpr.onAudio("WLAUDIO 1 4 want media on");
        e.step();
        check(e.ev().isEmpty() && e.cmds().endsWith("audio granted media 4"), "resume overlapping: nothing asked, still granted");
        // the 100 stream ends after 102 started: the set stays {media}
        e.cpr.onAudio("WLAUDIO 1 5 wants media");
        e.step();
        check(e.ev().isEmpty() && e.cpr.granted() == 2, "100 ended, 102 plays: still media, still granted");
        // the other order: everything off between the voice message and the music
        e.cpr.onAudio("WLAUDIO 1 6 wants none");
        e.step();
        check(e.ev().endsWith("cp audioType 0"), "all off again: type none");
        e.cmds();
        e.cpr.onAudio("WLAUDIO 1 7 want media on");
        e.step();
        ev = e.ev();
        check(ev.endsWith("cp audioType 2"), "resume after all off: asked again (" + ev + ")");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cmds().endsWith("audio granted media 7"), "resume after all off: granted again");
    }

    /** Issue #11 tester 2026-12-16: the HMI refused (or did not answer) a media request; the kind stays media, so before the fix
     *  nothing was asked again and the music stayed silent. Now: asked again after AUDIO_TIMEOUT_MS + AUDIO_REASK_MS (then
     *  doubling), at once on a new stream's "want ... on", never while granted. */
    static void audioReask() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B.replace("audio=car", "audio=phone"));
        e.step();
        e.start();
        e.ev();
        e.cmds();
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "reask: asked for media");
        e.standIn().responseUpdateMainAudioType(0);
        e.step();
        check(e.cmds().endsWith("audio granted none 1") && e.cpr.granted() == 0, "reask: the HMI refused");
        e.run(8000);
        check(e.ev().isEmpty(), "reask: not before 10 s after the request");
        e.run(2500);
        check(e.ev().equals("cp audioType 2") && e.logText().contains("asked again: granted none"), "reask: asked again after 10 s");
        e.run(5500);
        check(e.cpr.granted() == 0 && e.cmds().contains("audio granted none"), "reask: no answer within 5 s: still not granted");
        e.ev();
        e.cpr.onAudio("WLAUDIO 1 2 want media on");
        e.step();
        check(e.ev().equals("cp audioType 2") && e.logText().contains("(a new stream)"), "reask: a new media stream asks again at once");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cpr.granted() == 2 && e.cmds().endsWith("audio granted media 2"), "reask: granted now");
        e.cpr.onAudio("WLAUDIO 1 3 want media on");
        e.step();
        check(e.ev().isEmpty(), "reask: a new stream within 2 s of the last request: not asked at once (review M2)");
        e.run(2000);
        check(e.ev().equals("cp audioType 2"), "reask: ... but kept and asked once 2 s passed (re-review M1)");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.run(30000);
        check(e.ev().isEmpty(), "reask: granted: not asked again by time");
        e.cpr.onAudio("WLAUDIO 1 4 want media on");
        e.step();
        check(e.ev().equals("cp audioType 2"), "reask: a new media stream asks again even when granted, as the factory does (review M1)");
    }

    /** Re-review M1/M2: a new stream's "want on" while a request is open (or within 2 s) is kept and asked once the request
     *  ended; a repeated request that gets no answer keeps the earlier grant. */
    static void audioReaskPending() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B.replace("audio=car", "audio=phone"));
        e.step();
        e.start();
        e.ev();
        e.cmds();
        e.cpr.onAudio("WLAUDIO 1 1 want media on");   // the voice message's stream 100
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "pending: asked for media");
        e.cpr.onAudio("WLAUDIO 1 2 want media on");   // the music's 102 while that request is still open
        e.step();
        check(e.ev().isEmpty(), "pending: not asked twice while a request is open");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.run(2500);
        check(e.ev().equals("cp audioType 2") && e.logText().contains("(a new stream)"),
                "pending: the new stream is asked for once the open request ended and 2 s passed, although granted");
        e.cmds();
        e.run(6000);                                    // no answer to the repeated request
        check(e.cpr.granted() == 2 && !e.cmds().contains("audio granted none") && e.logText().contains("the grant stays"),
                "pending: a repeated request without an answer keeps the grant");
        e.run(30000);
        check(e.ev().isEmpty(), "pending: granted, nothing more asked");
    }

    /** Review H1: the car uses main audio itself (its modes audio=car: a traffic announcement, a call on another phone):
     *  a refused request is never repeated; once the phone owns main audio again, asked at once. */
    static void audioReaskCarOwns() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.start();
        e.ev();
        e.cmds();
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "car owns: the first request goes out (as before)");
        e.standIn().responseUpdateMainAudioType(0);
        e.step();
        e.run(70000);
        e.cpr.onAudio("WLAUDIO 1 2 want media on");
        e.run(3000);
        check(!e.ev().contains("cp audioType"), "car owns: refused, not asked again for 70 s, not for a new stream either");
        e.write(UP_B.replace("audio=car", "audio=phone"));
        e.run(1000);
        check(e.ev().contains("cp audioType 2") && e.logText().contains("asked again"),
                "car owns: main audio back at the phone: asked at once");
    }

    static void audioOverUdp() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.start();
        e.ev();
        e.cmds();
        DatagramSocket s = new DatagramSocket();
        byte[] b = "WLAUDIO 1 21 want speech on\n".getBytes(StandardCharsets.UTF_8);
        s.send(new DatagramPacket(b, b.length, InetAddress.getByName("127.0.0.1"), e.audioPort));
        s.close();
        String ev = "";
        for (int i = 0; i < 40 && !ev.contains("cp audioType 4"); i++) {
            Thread.sleep(50);
            e.step();
            ev = ev + e.ev();
        }
        check(ev.contains("cp audioType 4"), "a datagram on the audio port reaches the HMI as updateMainAudioType(speech)");
        e.standIn().responseUpdateMainAudioType(4);
        e.step();
        check(e.cmds().equals("audio granted speech 21"), "granted speech");
        e.kill.createNewFile();
        e.step();
        check(e.cpr.isOff(), "kill switch: phase 2 off, audio port closed");
    }

    static void hotspot() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.run(5000);
        check(e.cp.hsReads == 0, "not wanted: never read");
        e.write("v=1\nhotspot=want\n");
        e.step();
        check(e.cp.hsReads == 1 && e.cp.toggles == 0, "wanted: read, off once");
        e.run(1500);
        check(e.cp.hsReads == 1, "every 2 s");
        e.run(500);
        check(e.cp.toggles == 1 && e.ev().contains("cp toggle"), "off twice in a row: switched on");
        e.cp.hs = new int[] {1, 1, 0};
        e.run(2000);
        check(e.logText().contains("hotspot: on after our switch"), "on: confirmed");
        int reads = e.cp.hsReads;
        e.run(10000);
        check(e.cp.hsReads == reads && e.cp.toggles == 1, "done: no more reads or switches");

        Env f = new Env();
        f.rt.attach(false);
        f.cp.hs = new int[] {1, 4, 0};
        f.write("v=1\nhotspot=want\n");
        f.run(6000);
        check(f.cp.toggles == 0, "already on (combined role): never switched (a toggle would switch it off)");
        Env g = new Env();
        g.rt.attach(false);
        g.cp.hs = new int[] {0, 2, 1};
        g.write("v=1\nhotspot=want\n");
        g.run(6000);
        check(g.cp.toggles == 0, "pending switch-on: never switched");
        Env h = new Env();
        h.rt.attach(false);
        h.cp.hs = new int[] {1, 0, 0};
        h.write("v=1\nhotspot=want\n");
        h.run(6000);
        check(h.cp.toggles == 0, "role unknown: not touched");
        Env k = new Env();
        k.rt.attach(false);
        k.write(UP_B + "hotspot=want\n");
        k.run(60000);
        check(k.cp.toggles == CpRuntime.HOTSPOT_MAX_TOGGLES, "stays off: at most two switches, 20 s apart (" + k.cp.toggles + ")");
        Env m = new Env();
        m.rt.attach(false);
        m.cp.hsFail = true;
        m.write("v=1\nhotspot=want\n");
        m.run(6000);
        check(m.cp.hsReads == 1 && m.cp.toggles == 0 && m.logText().contains("hotspot: state not readable"), "unreadable: nothing");
        // known off: combined role, WLAN off -> switched (at most the limit)
        Env n = new Env();
        n.rt.attach(false);
        n.cp.hs = new int[] {0, 4, 0};
        n.write(UP_B + "hotspot=want\n");
        n.run(60000);
        check(n.cp.toggles == CpRuntime.HOTSPOT_MAX_TOGGLES, "combined role, off: switched, at most the limit (" + n.cp.toggles + ")");
        // Wi-Fi client (WLAN activated in client role): never switched
        Env c = new Env();
        c.rt.attach(false);
        c.cp.hs = new int[] {1, 2, 0};
        c.write(UP_B + "hotspot=want\n");
        c.run(60000);
        check(c.cp.toggles == 0 && c.cp.hsReads > 1, "client role with WLAN active: no switch");
        // unknown roles / WLAN states: never switched, logged once
        int[][] unknown = {{0, 0, 0}, {0, 3, 0}, {0, 5, 0}, {0, -1, 0}, {0, 1, 0}, {2, 4, 0}, {-1, 2, 0}, {0, 2, 2}};
        for (int i = 0; i < unknown.length; i++) {
            Env u = new Env();
            u.rt.attach(false);
            u.cp.hs = unknown[i];
            u.write(UP_B + "hotspot=want\n");
            u.run(30000);
            String lg = u.logText();
            int first = lg.indexOf("not switchable");
            check(u.cp.toggles == 0 && u.cp.hsReads > 1, "unknown state " + RuntimeDump.of(unknown[i]) + ": no switch");
            check(first >= 0 && lg.indexOf("not switchable", first + 1) < 0, "unknown state " + RuntimeDump.of(unknown[i]) + ": logged once");
        }
        // short or missing state array: no switch, no exception, phase 2 keeps running
        int[][] shorts = {new int[0], new int[] {0}, new int[] {0, 4}};
        for (int i = 0; i < shorts.length; i++) {
            Env x = new Env();
            x.rt.attach(false);
            x.cp.hs = shorts[i];
            x.write(UP_B + "hotspot=want\n");
            x.run(30000);
            check(x.cp.toggles == 0 && x.cp.hsReads > 1 && !x.cpr.isOff() && x.logText().contains("unexpected shape"),
                    "short state array (" + shorts[i].length + "): no switch, no exception, still running");
        }
    }

    static final class RuntimeDump {
        static String of(int[] a) {
            return java.util.Arrays.toString(a);
        }
    }

    static void killSwitch() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.start();
        e.ev();
        e.kill.createNewFile();
        e.step();
        String ev = e.ev();
        check(e.rt.isOff() && e.cpr.isOff() && ev.equals("state 22348 0 4; list []; uninstall; cp unregister"),
                "kill switch: stand-in withdrawn, SI ended (" + ev + ")");
        e.kill.delete();
        e.write(UP_B);
        e.run(2000);
        check(!e.ev().contains("cp register"), "off until the next start");
        Env f = new Env();
        f.kill.createNewFile();
        f.rt.attach(false);
        f.write(UP_B);
        f.run(2000);
        check(f.ev().isEmpty(), "kill switch at attach: nothing at all");
    }

    static void guards() throws Exception {
        // our code throws on the ASL thread: the factory call returns normally
        StandIn dead = new StandIn(null);
        dead.startService(null);
        dead.postButtonEvent(1, 0);
        dead.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(1, 2)});
        dead.postRotaryEvent(1);
        dead.postCharacterEvent(0, null);
        dead.requestModeChange(null, null, null);
        dead.responseUpdateMode(null, null);
        dead.responseBTDeactivation();
        dead.requestUI(1);
        dead.requestNightMode(true);
        dead.requestSIRIAction(1);
        dead.responseUpdateMainAudioType(2);
        dead.requestUI2("x");
        dead.setNotification(GIVEN);
        dead.setNotification(1, GIVEN);
        dead.setNotification(new int[] {1}, GIVEN);
        check(true, "a broken stand-in never throws into the factory (19 methods)");
        // a Throwable of our own code: phase 2 off, phase 1 goes on
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        e.ev();
        e.cpr.fault("test", new RuntimeException("boom"));
        e.step();
        check(e.cpr.isOff() && !e.rt.isOff() && e.ev().equals("cp unregister"), "phase 2 fault: withdrawn, phase 1 on");
        check(e.logText().contains("phase 2 OFF: fault in test"), "logged");
        e.write(UP_B.replace("state=up", "state=offered"));
        e.step();
        checkEq(e.ev(), "state 22348 0 4", "phase 1 still reacts");
        // the SI service goes away: the stand-in is withdrawn by the poll thread
        Env f = new Env();
        f.rt.attach(false);
        f.write(UP_B);
        f.step();
        f.ev();
        f.rt.detach();
        f.step();
        check(f.ev().equals("uninstall; cp unregister"), "SI detach: interceptors removed, stand-in withdrawn");
    }

    // ---- the independent review of 2026-12-17 ---------------------------------------------------------------------

    static ResourceRequest audioReq(int transfer) {
        return new ResourceRequest(DSICarplay.RESOURCE_MAIN_AUDIO, transfer, DSICarplay.RESOURCETRANSFERPRIORITY_USER_INITIATED, 1, 1, 1);
    }

    static void askAudio(StandIn s, int transfer, String reason) {
        s.requestModeChange(new ResourceRequest[] {audioReq(transfer)}, new AppStateRequest[0], reason);
    }

    static Env started(String session) throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(session);
        e.step();
        e.start();
        e.ev();
        e.cmds();
        return e;
    }

    /** H1: the real poll thread; a release posted while it works on earlier touches goes out at once, not after POLL_MS. */
    static void reviewH1PollThread() throws Exception {
        Env e = new Env();
        e.write(UP_B);
        e.rt.attach(true);
        long until = System.currentTimeMillis() + 5000;
        while (e.cp.registered == null && System.currentTimeMillis() < until) Thread.sleep(20);
        check(e.cp.registered instanceof StandIn, "H1: the poll thread registered the stand-in");
        StandIn s = (StandIn) e.cp.registered;
        s.setNotification(new int[] {9, 12}, GIVEN);
        ServiceConfiguration c = new ServiceConfiguration();
        c.xResolution = 800;
        c.yResolution = 480;
        s.startService(c);
        Thread.sleep(700);
        e.cmds();
        Thread poll = null;
        for (Thread t : Thread.getAllStackTraces().keySet()) if ("wlcp-hmi".equals(t.getName())) poll = t;
        check(poll != null && poll.getPriority() == Thread.NORM_PRIORITY, "H1: normal priority while the stand-in is registered");
        long worst = 0;
        e.airplayd.setSoTimeout(2000);
        for (int r = 0; r < 25; r++) {
            s.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(10, 10)});
            for (int i = 0; i < 5; i++) s.postTouchEvent(1, 2, new TouchEvent[] {new TouchEvent(10 + i, 10)});
            long t0 = System.nanoTime();
            s.postTouchEvent(1, 0, new TouchEvent[] {new TouchEvent(20, 10)});
            while (true) {
                DatagramPacket p = new DatagramPacket(new byte[512], 512);
                e.airplayd.receive(p);
                if (new String(p.getData(), 0, p.getLength(), StandardCharsets.UTF_8).startsWith("touch up")) break;
            }
            worst = Math.max(worst, (System.nanoTime() - t0) / 1000000L);
            Thread.sleep(r % 5 * 7);
        }
        check(worst < 250, "H1: touch up within 250 ms in 25 gestures (worst " + worst + " ms; POLL_MS is 500)");
        e.rt.switchOff("test end");
        Thread.sleep(700);
        check(e.cpr.isOff() && e.cp.registered == null, "H1/L5: switched off from the test thread: the poll thread withdrew before it ended");
    }

    /** H2: the HMI borrows main audio (its own prompt) while the phone still says audio=phone: the HMI is told the car has
     *  it, nothing is asked again; the phone giving audio away drops the grant; its return on the same stream asks again. */
    static void reviewH2AudioHold() throws Exception {
        Env e = started(UP_B.replace("audio=car", "audio=phone"));
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "H2: media asked");
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        check(e.cpr.granted() == 2, "H2: granted");
        e.cmds();
        askAudio(e.standIn(), 3, "nav prompt");
        e.step();
        String ev = e.ev();
        check(ev.contains("cp responseModeChange S2 A1 ") && e.cmds().contains("modes audio borrow"), "H2: the borrow answered with main audio at the car: " + ev);
        e.run(20000);
        ev = e.ev();
        check(!ev.contains("cp audioType") && !ev.contains(" A2 "), "H2: while the HMI holds main audio: never reported at the device, never asked again: " + ev);
        e.write(UP_B);   // the phone gives main audio to the car
        e.step();
        check(e.cpr.granted() == 0 && e.logText().contains("main audio left the phone (audio=car): grant dropped")
                && e.cmds().contains("audio granted none"), "H2: main audio left the phone: grant dropped");
        askAudio(e.standIn(), 4, "nav prompt done");
        e.step();
        check(e.cmds().contains("modes audio unborrow"), "H2: the unborrow reaches the phone");
        e.ev();
        e.write(UP_B.replace("audio=car", "audio=phone"));   // the phone plays on, same stream, no new want
        e.run(1000);
        check(e.ev().contains("cp audioType 2"), "H2: main audio back at the phone on the same stream: asked again at once");
    }

    /** H2: the device bridge only lasts until the phone first says audio=phone; then the phone's own answer is reported. */
    static void reviewH2Bridge() throws Exception {
        Env e = started(UP_B);
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().startsWith("cp updateMode S2 A2 "), "H2 bridge: want on, phone still audio=car: main audio reported at the device");
        e.write(UP_B.replace("audio=car", "audio=phone"));
        e.step();
        e.ev();
        e.write(UP_B);
        e.step();
        check(e.ev().contains("cp updateMode S2 A1 "), "H2 bridge: after audio=phone, the phone giving audio to the car is reported (A1)");
    }

    /** M1: no updateMode before the phone told its screen and audio owners. */
    static void reviewM1Held() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.write(UP_B.replace(MODES, "screen=?\n"));
        e.step();
        e.start();
        check(!e.ev().contains("updateMode") && e.logText().contains("updateMode held"), "M1: startService before the phone's modes: no updateMode with left-out resources");
        e.write(UP_B);
        e.step();
        check(e.ev().contains("cp updateMode " + MODE_KEYS), "M1: the first known modes go out at once");
    }

    /** M2: wants expire when airplayd stops repeating them; a session end clears them. */
    static void reviewM2Wants() throws Exception {
        Env e = started(UP_B.replace("audio=car", "audio=phone"));
        e.refresh = false;
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        check(e.ev().endsWith("cp audioType 2"), "M2: asked");
        e.run(8000);
        check(e.cpr.wants() != 0, "M2: 8 s silent: still on (window 16 s, airplayd may refresh every 5 s)");
        e.run(9000);
        check(e.cpr.wants() == 0 && e.logText().contains("audio wants cleared: no datagram from airplayd for 16 s")
                && e.ev().contains("cp audioType 0"), "M2: airplayd silent for 16 s with a want on: cleared, audio type none");
        Env f = started(UP_B.replace("audio=car", "audio=phone"));
        f.cpr.onAudio("WLAUDIO 1 1 want media on");
        f.step();
        f.session.delete();
        f.run(1000);
        check(!f.cpr.registered() && f.cpr.wants() == 0, "M2: a session end clears the wants");
    }

    /** M3: a wall-clock jump is one poll; one damaged session file keeps the session for that poll. */
    static void reviewM3Clock() throws Exception {
        Env e = new Env();
        WlRuntime rt = e.rt;
        check(rt.clock(1000L) == 1000L && rt.clock(1500L) == 1500L && rt.clock(3601500L) == 2000L && rt.clock(3602000L) == 2500L
                && rt.clock(5000L) == 3000L && rt.clock(5400L) == 3400L, "M3: clock jumps forward and back counted as one poll");
        Env f = started(UP_B);
        f.write("v=1\nid=s1\nstate=up\nroute=b\nbroken line without equals\n");
        f.step();
        check(f.cpr.registered() && !f.ev().contains("cp unregister"), "M3: one damaged session file: the session is kept for that poll");
        f.write(UP_B);
        f.step();
        f.write("garbage\n");
        f.step();
        f.step();
        check(!f.cpr.registered() && f.ev().contains("cp unregister"), "M3: damaged twice in a row: ended");
    }

    /** M5: moves coalesce; a release is queued even when the queue is full of other calls. */
    static void reviewM5Queue() throws Exception {
        Env e = started(UP_B);
        StandIn s = e.standIn();
        s.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(10, 10)});
        for (int i = 0; i < 100; i++) s.postTouchEvent(1, 2, new TouchEvent[] {new TouchEvent(i, i)});
        e.step();
        checkEq(e.cmds(), "touch down 10 10; touch move 99 99", "M5: 100 moves coalesce into the newest");
        s.postTouchEvent(1, 0, new TouchEvent[] {new TouchEvent(99, 99)});
        e.step();
        e.cmds();
        s.postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(5, 5)});
        for (int i = 0; i < 100; i++) s.postRotaryEvent(1);
        s.postTouchEvent(1, 0, new TouchEvent[] {new TouchEvent(6, 6)});
        e.step();
        String c = e.cmds();
        check(c.startsWith("touch down 5 5") && c.endsWith("touch up 6 6") && e.logText().contains("calls dropped"),
                "M5: a full queue drops knob steps, never the touch up");
    }

    /** L1: a requestModeChange queued when the session ends is answered before the stand-in is withdrawn. */
    static void reviewL1Drain() throws Exception {
        Env e = started(UP_B);
        ask(e.standIn(), 1, "popup");
        e.session.delete();
        e.step();
        String ev = e.ev();
        int a = ev.indexOf("cp responseModeChange"), u = ev.indexOf("cp unregister");
        check(a >= 0 && u > a, "L1: answered, then withdrawn: " + ev);
    }

    /** L2: after an untake the phone's screen (it kept it) is reported at once, not after ECHO_MS. */
    static void reviewL2Untake() throws Exception {
        Env e = started(UP_B);
        ask(e.standIn(), 1, "popup");
        e.step();
        e.run(3000);
        e.ev();
        ask(e.standIn(), 2, "popup closed");
        e.step();
        check(e.ev().contains("cp updateMode S2 "), "L2: untake, the phone kept the screen: updateMode at once");
    }

    /** L4: a failed bind of the audio port is tried again. */
    static void reviewL4Bind() throws Exception {
        Env e = new Env();
        DatagramSocket block = new DatagramSocket(e.audioPort, InetAddress.getByName("127.0.0.1"));
        e.rt.attach(false);
        e.write(UP_B);
        e.step();
        check(e.logText().contains("audio port not bound (no audio grants), tried again every 10 s"), "L4: bind failed, logged");
        block.close();
        e.run(11000);
        check(e.logText().contains("audio port " + e.audioPort + " bound"), "L4: bound on a later try");
    }

    /** L5: a switch-off asked from another thread is done by the poll thread. */
    static void reviewL5Shutdown() throws Exception {
        Env e = started(UP_B);
        e.cpr.requestShutdown("test");
        check(e.cpr.registered(), "L5: nothing done on the asking thread");
        e.step();
        check(e.cpr.isOff() && !e.cpr.registered() && e.logText().contains("withdrawn: off: test"), "L5: the next poll withdraws");
    }

    /** L6: a factory call that keeps failing is logged once. */
    static void reviewL6Failures() throws Exception {
        Env e = started(UP_B);
        e.cp.failUpdate = new IllegalStateException("no CarPlay notification listener yet");
        for (int i = 0; i < 4; i++) {
            e.write(UP_B.replace("turns=phone", i % 2 == 0 ? "turns=car" : "turns=phone"));
            e.step();
        }
        String log = e.logText();
        int n = 0;
        for (int i = log.indexOf("updateMode failed"); i >= 0; i = log.indexOf("updateMode failed", i + 1)) n++;
        check(n == 1, "L6: the same failure logged once (" + n + ")");
    }


    // ---- the supervisor review of 53df494 (2026-12-17) -------------------------------------------------------------

    /** The HMI takes main audio (the user picked FM; the stock HMI never sends an audio untake): the hold ends when the
     *  phone answers; the phone taking audio back later is reported at the device and asked for. */
    static void supH2Take() throws Exception {
        Env e = started(UP_B.replace("audio=car", "audio=phone"));
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        e.step();
        e.standIn().responseUpdateMainAudioType(DSICarplay.AUDIOTYPE_MEDIA);
        e.step();
        e.ev();
        e.cmds();
        askAudio(e.standIn(), 1, "FM");
        e.step();
        check(e.cmds().contains("modes audio take"), "sup H2: the take reaches the phone");
        e.write(UP_B);   // the phone answers: audio at the car
        e.step();
        check(e.logText().contains("audio hold of the HMI ended: the phone answered the take"), "sup H2: the phone's answer ends the hold");
        e.run(10000);
        e.ev();
        e.write(UP_B.replace("audio=car", "audio=phone"));   // play pressed in CarPlay
        e.run(1000);
        String ev = e.ev();
        check(ev.contains("cp updateMode S2 A2 ") && ev.contains("cp audioType 2"), "sup H2: the phone takes audio back: at the device, asked: " + ev);

        Env f = started(UP_B.replace("audio=car", "audio=phone"));
        askAudio(f.standIn(), 1, "FM");
        f.step();
        f.run(3000);
        check(f.logText().contains("audio hold of the HMI ended: no answer to the take"), "sup H2: no answer within ECHO_MS: hold ends");

        Env g = started(UP_B.replace("audio=car", "audio=phone"));
        askAudio(g.standIn(), 3, "nav prompt");
        g.step();
        g.write(UP_B);
        g.run(5000);
        check(!g.logText().contains("audio hold of the HMI ended"), "sup H2: a borrow holds while the phone is at the car");
        g.ev();
        g.write(UP_B.replace("audio=car", "audio=phone"));   // a call: the phone takes it back
        g.step();
        check(g.logText().contains("audio hold of the HMI ended: the phone took main audio back") && g.ev().contains(" A2 "),
                "sup H2: borrow, the phone takes main audio back: hold ends, reported at the device");
    }

    /** Wakes are never lost; the stand-in's own wakes drain only the queue. */
    static void supH1Kicks() throws Exception {
        Env e = started(UP_B);
        e.rt.wake();
        check(e.rt.kicked(), "sup H1: a wake is remembered");
        e.step();
        check(!e.rt.kicked(), "sup H1: the step serves it");
        e.standIn().postTouchEvent(1, 1, new TouchEvent[] {new TouchEvent(3, 4)});
        check(!e.rt.kicked(), "sup H1: a stand-in call asks for the fast drain only");
        e.cpr.fast(null, e.now);
        checkEq(e.cmds(), "touch down 3 4", "sup H1: the fast drain sends the queue");
    }

    /** The hidden unregister failed: the native DSICarplay is announced to the skeleton again. */
    static void supL3Reannounce() throws Exception {
        Env e = started(UP_B);
        e.cp.failUnregister = new IllegalStateException("setProperties failed");
        e.cp.nativeUp = true;
        e.step();
        String ev = e.ev();
        check(ev.contains("cp unregister hidden; cp reannounce"), "sup L3: failed hidden withdrawal: reannounced (" + ev + ")");
    }

    /** Re-review: the full-step deadline; a clock set back makes the full step due at once. */
    static void supUntilFull() {
        check(WlRuntime.untilFull(1000L, -1L) == 500L && WlRuntime.untilFull(1200L, 1000L) == 300L
                && WlRuntime.untilFull(1600L, 1000L) == 0L && WlRuntime.untilFull(900L, 1000L) == 0L,
                "sup H1: full step due after POLL_MS, at once after a clock set back");
    }

    /** Re-review: the native-race withdrawal with a failed unregister reannounces once. */
    static void supRaceOnce() throws Exception {
        Env e = new Env();
        e.rt.attach(false);
        e.cp.raceOnce = true;
        e.cp.failUnregister = new IllegalStateException("setProperties failed");
        e.write(UP_B);
        e.step();
        String ev = e.ev();
        check(ev.indexOf("cp reannounce") >= 0 && ev.indexOf("cp reannounce") == ev.lastIndexOf("cp reannounce"),
                "sup L3: race + failed unregister: one reannounce (" + ev + ")");
    }

    /** A missing session file ends the session in the same poll (no hysteresis). */
    static void supM3Missing() throws Exception {
        Env e = started(UP_B);
        e.session.delete();
        e.step();
        check(!e.cpr.registered(), "sup M3: session file gone: withdrawn in the same poll");
    }

    /** Both factory calls failing: each logged once. */
    static void supL6Both() throws Exception {
        Env e = started(UP_B.replace("audio=car", "audio=phone"));
        e.cp.failUpdate = new IllegalStateException("no listener");
        e.cp.failAudio = new IllegalStateException("no listener");
        e.cpr.onAudio("WLAUDIO 1 1 want media on");
        for (int i = 0; i < 8; i++) {
            e.write(UP_B.replace("audio=car", "audio=phone").replace("turns=phone", i % 2 == 0 ? "turns=car" : "turns=phone"));
            e.step();
        }
        String log = e.logText();
        int a = 0, b = 0;
        for (int i = log.indexOf("updateMode failed"); i >= 0; i = log.indexOf("updateMode failed", i + 1)) a++;
        for (int i = log.indexOf("updateMainAudioType failed"); i >= 0; i = log.indexOf("updateMainAudioType failed", i + 1)) b++;
        check(a == 1 && b == 1, "sup L6: each failing call logged once (" + a + ", " + b + ")");
    }


    /** Supervisor 2026-12-17: FactoryCp never creates the factory system API or its day/night service on our thread. */
    static void factoryDayNightGuard() throws Exception {
        java.lang.reflect.Field f = Class.forName("de.vw.mib.asl.api.system.ASLSystemFactory").getDeclaredField("systemApiInstance");
        f.setAccessible(true);
        Object before = f.get(null);
        try {
            f.set(null, null);
            FactoryCp fc = new FactoryCp();
            check(fc.dayNight() == 0 && f.get(null) == null, "factory guard: no system API yet: unknown, nothing created");
            Object other = java.lang.reflect.Proxy.newProxyInstance(TestCp.class.getClassLoader(),
                    new Class<?>[] {Class.forName("de.vw.mib.asl.api.system.ASLSystemAPI")}, (pr, m, args) -> {
                        throw new AssertionError("FAIL factory guard: the system API was called: " + m.getName());
                    });
            f.set(null, other);
            check(fc.dayNight() == CpPort.DAYNIGHT_NO_FIELDS, "factory guard: an unexpected system API class: unknown for good");
            check(fc.dayNight() == CpPort.DAYNIGHT_NO_FIELDS, "factory guard: stays unknown");
        } finally {
            f.set(null, before);
        }
    }

}

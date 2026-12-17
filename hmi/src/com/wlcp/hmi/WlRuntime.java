/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import org.dsi.ifc.smartphoneintegration.Device;

/**
 * The virtual wireless CarPlay device in the factory Smartphone Integration (SI) DSI of MU1161 (DESIGN.md).
 *
 * attach() (from the patched SI HsmTarget.initializeDSI) installs one service and one listener interceptor on the SI
 * DSI; detach() (from deInitializeDSI) removes them. A poll thread (500 ms) reads the session file of our daemons and
 * drives WlState; the interceptors only update state under the lock and wake the thread. Every factory call and every
 * file write happens on the poll thread, outside the lock.
 *
 * Fail-safe: without a valid, fresh session file nothing is added, dropped or reported (the interceptors pass every
 * call unchanged and only keep a copy of the last native device list). The kill switch file switches everything off
 * within a second (until the next start). Any unexpected Throwable latches the runtime off for this start.
 *
 * Phase 2 (CpRuntime: stand-in DSICarplay of route B, audio grants, hotspot) runs on the same poll thread: beforeSi
 * before the SI reports of a poll, afterSi after them; it is switched off together with this runtime.
 */
public final class WlRuntime implements Runnable {
    /** Our virtual device id: 0x574C ("WL"). Not -1 (the factory INVALID id), not 0, not 200 or 22339 (other wireless
     *  implementations), 16-bit; a native device with this id switches us off (clash). */
    public static final int DEVICE_ID = 0x574C;
    /** org.dsi.ifc.smartphoneintegration.Constants: CONNECTIONTYPE_WLAN, CONNECTIONMETHOD_CARPLAYVERIFIED. */
    public static final int TYPE_WLAN = 2;
    public static final int METHOD_CARPLAY_VERIFIED = 4;
    static final String SEED_SWITCH = "SI_SEED_OFF";
    /** The factory device address of our wireless device, the same for every phone and unit (locally administered,
     *  "WLCP"): the factory consent list (SiPort.ensureKnown) compares by address only, so one entry, kept known at each
     *  session, means no "new device" popup for any wireless session. The phone's own address stays in Session (HFP drop,
     *  the same-address check against native devices). */
    static final String CONSENT_ADDRESS = "02:57:4C:43:50:01";
    private String seededSession;

    public static final String SESSION = "/ramdisk/wlcp/hmi/session";
    public static final String REQUEST = "/ramdisk/wlcp/hmi/request";
    public static final String STATE = "/ramdisk/wlcp/hmi/state";
    public static final String KILL = "/mnt/persist/wlcp/HMI_DISABLED";
    /** Logs live on persistent storage (user decision 2026-11-28: no logs in /ramdisk; all WL logs in /mnt/ota/wlcp/logs,
     *  512 KB together, nothing written with less than 1024 KB free: LOG_OK is the guard's marker for that). */
    public static final String LOG = "/mnt/ota/wlcp/logs/hmi.log";
    public static final String LOG_OK = "/ramdisk/wlcp/log-space-ok";
    public static final int UDP_PORT = 57343;

    static final long POLL_MS = 500L;
    static final long STALE_MS = 15000L;
    /** The poll clock (now()) is built from the wall clock (CDC has no monotonic one): a step outside 0..JUMP_MS between two
     *  polls is a clock change (time sync, the user setting the clock), counted as POLL_MS (review M3: a jump forward read as
     *  a stale session ended everything; a jump back stopped the timers). */
    static final long JUMP_MS = 10000L;
    /** The trusted-list reads (bt-trusted, the delete watch) start this long after the phone module's Bluetooth target was
     *  first seen: margin for the phone module's own start (review 2026-11-29 F1). */
    static final long BT_READ_DELAY_MS = 30000L;

    private static WlRuntime instance;

    private final Object lock = new Object();
    private final SiPort port;
    private final CpRuntime cp;          // phase 2; null: phase 1 only
    private HfpDrop hfp;                 // V5-10; null: not available
    private HfpDrop a2dp;                // issue #11: A2DP of the session phone off while a session lives; null: not available
    private BtPort bt;                   // trusted-list reads for btPub and btWatch; null: neither runs
    private BtTrustedPublisher btPub;    // APP-DESIGN 2.4; null: not available
    private BtDeleteWatch btWatch;       // DESIGN "Bluetooth delete watch"; null: not available
    private BtReconnect btRe;            // DESIGN "Bluetooth reconnect"; null: not available
    private String btSwitch;             // BT_DELETE_WATCH_OFF: the watch, bt-trusted and the trusted-list reads
    private boolean btSwitched;          // that switch was seen: none of them runs until the next start
    private long btUpAt = -1L;           // when the phone module's Bluetooth target was first seen; -1: not yet
    long btReadDelayMs = BT_READ_DELAY_MS;   // tests shorten it
    private long btReadAt;
    private boolean btReadLogged;
    private final WlFiles files;
    private final WlState state = new WlState();
    private final WlState.Out pending = new WlState.Out();
    private final WlState.Out work = new WlState.Out();
    private final long startedAt;
    private final Identity.Probe identity;   // run-time firmware identity; null: not checked (host tests)
    private final String expectedIdentity;

    private int[] ids;
    private SiInterceptor service;
    private SiInterceptor listener;
    private boolean attached;
    private boolean off;                 // kill switch seen or fault: off until the next start
    private String offReason;
    private String offRequest;           // set on a DSI thread; the poll thread switches off (no factory calls there)
    private Device[] lastNative;         // last native list without our entries; null: none seen since attach
    private volatile Thread injecting;   // our thread while it calls into the SI notification path
    private Thread thread;
    /** under lock: wake() was called since the poll thread last looked (review H1: a bare notify during step() was lost) */
    private boolean kick;
    /** under lock: wakeFast() (the stand-in queued something): the poll thread only drains phase 2's queue, the full
     *  step stays at POLL_MS (supervisor 2026-12-17: a full step per touch was too much) */
    private boolean kickFast;
    private long fullAt = -1L;           // poll thread: wall time of the last full step
    private long wallLast = -1L;         // poll thread: now()
    private long mono;
    /** poll thread: the last valid session and whether the poll before already read a damaged file (review M3: one
     *  unreadable or invalid read of an existing file keeps the last session for that poll, the second ends it; a missing
     *  file, a stale one and a hotspot-only one end it at once: airplayd writes .new + rename, so it is never missing by
     *  accident) */
    private Session lastGood;
    private int misses;
    private boolean readBad;
    private int otherId = -1;            // native device that reported CONNECTED/STARTED
    private long clock;                  // time of the last poll; the interceptors use it (one clock for WlState)
    private long lastMtime;
    private long lastChange;
    private boolean staleLogged;
    private boolean hotspotWant;         // hotspot=want in the fresh session file (valid session or not)
    private int requestSeq;
    private int lastStateWritten = -1;

    WlRuntime(SiPort port, WlFiles files, long now) {
        this(port, null, files, now);
    }

    WlRuntime(SiPort port, CpRuntime cp, WlFiles files, long now) {
        this(port, cp, files, now, null, null);
    }

    WlRuntime(SiPort port, CpRuntime cp, WlFiles files, long now, Identity.Probe identity, String expectedIdentity) {
        this.identity = identity;
        this.expectedIdentity = expectedIdentity;
        this.port = port;
        this.cp = cp;
        this.files = files;
        this.startedAt = now;
        this.clock = now;
        if (cp != null) cp.setWaker(this);
    }

    /** The start time of wl in this JVM (the hmi= of bt-trusted), 0 while wl has not started; never creates it. */
    static synchronized long startedAtIfAny() {
        return instance == null ? 0L : instance.startedAt;
    }

    static synchronized WlRuntime instance() {
        if (instance == null) {
            WlFiles f = new WlFiles(SESSION, REQUEST, STATE, KILL, LOG, LOG_OK, UDP_PORT);
            CpRuntime cp = null;
            try {
                cp = new CpRuntime(new FactoryCp(), f, CpRuntime.CTL_PORT, CpRuntime.AUDIO_PORT);
            } catch (Throwable t) {
                // phase 2 unavailable: phase 1 (the SI device) does not depend on it
            }
            instance = new WlRuntime(new FactorySi(), cp, f, System.currentTimeMillis(), Identity.LOADED, Identity.EXPECTED);
            BtPort fbt = null;
            try {
                fbt = new FactoryBt();
                instance.setHfpDrop(HfpDrop.hfp(fbt, f));
                instance.setA2dpDrop(HfpDrop.a2dp(fbt, f));
            } catch (Throwable t) {
                // HFP/A2DP drop unavailable: nothing else depends on it
            }
            try {
                long hmi = instance.startedAt;
                instance.setBt(fbt, new BtTrustedPublisher(f, BtTrustedPublisher.PATH, hmi),
                        new BtDeleteWatch(new FactoryBtDsi(), f, BtDeleteWatch.PATH, f.switchPath(BtDeleteWatch.SWITCH), hmi));
            } catch (Throwable t) {
                // bt-trusted and the delete watch unavailable: nothing else depends on them
            }
            try {
                instance.setBtReconnect(new BtReconnect(new FactoryBtReconnect(), fbt, f));
            } catch (Throwable t) {
                // reconnect trace and priorised device unavailable: nothing else depends on them
            }
        }
        return instance;
    }

    /** Before attach: the V5-10 HFP drop (HfpDrop), run on the poll thread after the SI reports. */
    void setHfpDrop(HfpDrop h) {
        hfp = h;
    }

    /** Before attach: the A2DP drop (HfpDrop.a2dp), run on the poll thread right after the HFP drop. */
    void setA2dpDrop(HfpDrop h) {
        a2dp = h;
    }

    /** Before attach: the Bluetooth reconnect trace and priorised device (null: none). */
    void setBtReconnect(BtReconnect r) {
        btRe = r;
    }

    /** Before attach: the trusted-list publisher and the Bluetooth delete watch (either may be null). */
    void setBt(BtPort port, BtTrustedPublisher pub, BtDeleteWatch watch) {
        bt = port;
        btPub = port == null ? null : pub;
        btWatch = port == null ? null : watch;
        btSwitch = files.switchPath(BtDeleteWatch.SWITCH);
    }

    /** Any thread: run the poll thread now (phase 2 queued something). */
    void wake() {
        synchronized (lock) {
            kick = true;
            lock.notifyAll();
        }
    }

    /** Any thread: the stand-in queued a call; the poll thread drains it now (no full step). */
    void wakeFast() {
        synchronized (lock) {
            kickFast = true;
            lock.notifyAll();
        }
    }

    /** ms until the next full step is due; wall time w, last full step at fullAt (-1: none yet). A clock set back makes
     *  it due at once (supervisor 2026-12-17: else a stream of stand-in calls could hold the full step off). */
    static long untilFull(long w, long fullAt) {
        if (fullAt < 0L) return POLL_MS;
        if (w < fullAt) return 0L;
        long left = POLL_MS - (w - fullAt);
        return left < 0L ? 0L : left;
    }

    /** test access: a wake is pending (the poll thread would not wait) */
    boolean kicked() {
        synchronized (lock) {
            return kick;
        }
    }

    // ---- lifecycle (patched HsmTarget) -------------------------------------------------------------------------

    public void attach() {
        attach(true);
    }

    void attach(boolean startThread) {
        synchronized (lock) {
            if (attached || off) return;
        }
        if (files.killSwitch()) {
            switchOff("kill switch ".concat(KILL));
            return;
        }
        if (identity != null) {
            // before anything of wl touches a factory class: on another firmware wl's hooks stay off (the replaced HsmTarget is kept off other firmware by the installer gate, DESIGN.md)
            String bad = Identity.verify(expectedIdentity, identity);
            if (bad != null) {
                switchOff(bad);
                return;
            }
        }
        int[] r;
        try {
            r = port.resolveIds();
        } catch (Throwable t) {
            fault("resolve", t);
            return;
        }
        if (r == null || r.length != 4 || r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] < 0 || r[0] == r[1] || r[2] == r[3]) {
            switchOff("method ids not usable ".concat(ints(r)));
            return;
        }
        SiInterceptor s = new SiInterceptor(this, false);
        SiInterceptor l = new SiInterceptor(this, true);
        try {
            port.install(s, l);
        } catch (Throwable t) {
            fault("install", t);
            return;
        }
        synchronized (lock) {
            ids = r;
            service = s;
            listener = l;
            attached = true;
            lastNative = null;
            if (startThread && thread == null) {
                thread = new Thread(this, "wlcp-hmi");
                thread.setDaemon(true);
                thread.setPriority(Thread.MIN_PRIORITY);
                thread.start();
            }
        }
        log("attach ids=".concat(ints(r)));
        if (btWatch != null) btWatch.attach();   // next to the SI pair; guarded inside: a failure switches only the watch off
        if (btRe != null) btRe.attach();         // the same; a failure switches only the reconnect trace off
    }

    public void detach() {
        SiInterceptor s, l;
        synchronized (lock) {
            if (!attached) return;
            attached = false;
            s = service;
            l = listener;
            service = null;
            listener = null;
            lastNative = null;
            otherId = -1;
            state.onOtherActive(false, clock, new WlState.Out());
            // the SI service is gone: no reports to the HMI, forget the session state (a new attach starts clean)
            state.onSession(null, clock, new WlState.Out());
            pending.clear();
        }
        try {
            port.uninstall(s, l);
        } catch (Throwable t) {
            fault("uninstall", t);
        }
        btDetach();
        log("detach");
    }

    // ---- interceptors (DSI threads) ----------------------------------------------------------------------------

    boolean serviceBefore(String name, int instance, int method, Object[] args) {
        synchronized (lock) {
            if (!active() || instance != 0 || !FactorySi.SI.equals(name) || args == null || args.length < 1) return true;
            boolean connect = method == ids[SiPort.CONNECT];
            boolean disconnect = method == ids[SiPort.DISCONNECT];
            if (!connect && !disconnect) return true;
            if (!(args[0] instanceof Integer) || ((Integer) args[0]).intValue() != DEVICE_ID) return true;
            if (connect) state.onHmiConnect(clock, pending);
            else state.onHmiDisconnect(clock, pending);
            kick = true;
            lock.notifyAll();
        }
        log(method == ids[SiPort.CONNECT] ? "hmi connectDevice(our id): swallowed" : "hmi disconnectDevice(our id): swallowed");
        return false;   // never reaches the native SI: it does not know our id
    }

    boolean listenerBefore(String name, int instance, int method, Object[] args) {
        String clash = null;
        synchronized (lock) {
            if (!active() || instance != 0 || !FactorySi.SIL.equals(name) || args == null || args.length < 1) return true;
            if (Thread.currentThread() == injecting) return true;   // our own notification
            if (method == ids[SiPort.LIST] && args[0] instanceof Device[]) {
                Device[] list = (Device[]) args[0];
                for (int i = 0; i < list.length; i++) {
                    if (list[i] != null && list[i].deviceID == DEVICE_ID) clash = "native device list uses our id";
                }
                if (clash == null) {
                    lastNative = strip(list);
                    args[0] = merged(lastNative);
                }
            } else if (method == ids[SiPort.STATE] && args.length >= 4 && args[0] instanceof Integer && args[1] instanceof Integer) {
                int id = ((Integer) args[0]).intValue();
                int st = ((Integer) args[1]).intValue();
                if (id == DEVICE_ID) {
                    clash = "native connection state for our id";
                } else if (st == WlState.DSI_CONNECTED || st == WlState.DSI_STARTED) {
                    otherId = id;
                    state.onOtherActive(true, clock, pending);
                    kick = true;
                    lock.notifyAll();
                } else if (id == otherId) {
                    otherId = -1;
                    state.onOtherActive(false, clock, pending);
                    kick = true;
                    lock.notifyAll();
                }
            }
        }
        if (clash != null) requestOff(clash);
        return true;
    }

    // ---- poll thread -------------------------------------------------------------------------------------------

    public void run() {
        while (true) {
            try {
                boolean end = false, fast = false;
                synchronized (lock) {
                    if (off) {
                        thread = null;
                        end = true;
                    } else if (!kick) {
                        long left = untilFull(System.currentTimeMillis(), fullAt);
                        if (left > 0L && !kickFast) {
                            lock.wait(left);
                            left = untilFull(System.currentTimeMillis(), fullAt);
                        }
                        fast = !kick && kickFast && left > 0L;
                    }
                    kickFast = false;
                    if (!fast) kick = false;
                }
                if (end) {
                    if (cp != null) cp.finishShutdown();   // a switch-off requested from another thread (review L5)
                    return;              // off for this start: the thread ends
                }
                if (fast) {
                    if (cp != null) cp.fast(lastGood, now());
                    continue;
                }
                fullAt = System.currentTimeMillis();
                step(now());
                // review H1: while the stand-in serves the HMI (touch, mode answers) the thread runs at normal priority
                int want = cp != null && cp.registered() ? Thread.NORM_PRIORITY : Thread.MIN_PRIORITY;
                Thread me = Thread.currentThread();
                if (me.getPriority() != want) me.setPriority(want);
            } catch (Throwable t) {
                fault("loop", t);
            }
        }
    }

    /** One poll: kill switch, session file, timeouts; then the actions, outside the lock. */
    void step(long now) {
        boolean wasAttached;
        String offNow;
        synchronized (lock) {
            wasAttached = attached && !off;
            offNow = offRequest;
            kick = false;        // this step serves every wake until now
            kickFast = false;
        }
        if (!wasAttached) {
            if (cp != null && !isOff()) cp.detached(now);
            return;
        }
        if (offNow != null) {
            switchOff(offNow);
            return;
        }
        if (files.killSwitch()) {
            switchOff("kill switch ".concat(KILL));
            return;
        }
        Session s = readSession(now);
        if (s != null) {
            lastGood = s;
            misses = 0;
        } else if (readBad && lastGood != null && misses == 0) {
            misses = 1;
            s = lastGood;        // one poll without a valid session file: keep the session for this poll
        } else {
            lastGood = null;
            misses = 2;
        }
        boolean visible;
        boolean live;
        Session held;
        synchronized (lock) {
            if (!active()) return;
            clock = now;
            work.clear();
            state.onSession(s, now, pending);
            state.onTick(now, pending);
            copy(pending, work);
            pending.clear();
            visible = state.visible();
            held = state.session();
            live = state.state() == WlState.CONNECTED && held != null && held.up;
        }
        if (cp != null) cp.beforeSi(s, now);
        execute(work, visible);
        if (cp != null) cp.afterSi(s, hotspotWant, now);
        if (hfp != null) hfp.poll(held, live, now);
        if (a2dp != null) a2dp.poll(held, live, now);
        btStep(now);
        if (btRe != null) btRe.poll(held, live, now);
        writeStateFile();
    }

    /** The switch BT_DELETE_WATCH_OFF (every poll: one stat), then the trusted list read once (every second, every poll
     *  while the watch waits for a confirmation; only from BT_READ_DELAY_MS after the phone module's Bluetooth target was
     *  first seen), then the publisher and the delete watch. Each catches its own faults; a read failure is a missing read. */
    private void btStep(long now) {
        if (bt == null || btSwitched) return;
        if (files.exists(btSwitch)) {
            btSwitched = true;
            log("bt: switch ".concat(btSwitch).concat(": delete watch, bt-trusted and the trusted-list reads off until the next start"));
            try {
                if (btWatch != null) btWatch.switchOff("switch ".concat(btSwitch));
                if (btPub != null) btPub.switchOff();
            } catch (Throwable t) {
                // never
            }
            return;
        }
        if (btUpAt < 0L || now < btUpAt) {
            boolean up = false;
            try {
                up = bt.ready();
            } catch (Throwable t) {
                // not up
            }
            if (up && btUpAt < 0L) log("bt: phone module up: trusted-list reads start in 30 s");
            btUpAt = up ? now : -1L;
        }
        String[][] list = null;
        boolean due = btUpAt >= 0L && now - btUpAt >= btReadDelayMs;
        boolean want = due && ((btWatch != null && btWatch.busy()) || now - btReadAt >= 1000L || now < btReadAt);
        if (want) {
            btReadAt = now;
            try {
                list = bt.trusted();
            } catch (Throwable t) {
                if (!btReadLogged) log("bt: trusted list not readable now (".concat(String.valueOf(t)).concat("): read again"));
                btReadLogged = true;
            }
        }
        if (btPub != null) btPub.poll(list);
        if (btWatch != null) btWatch.poll(list, now);
    }

    private void btDetach() {
        try {
            if (btWatch != null) btWatch.detach();
            if (btPub != null) btPub.clear();
            if (btRe != null) btRe.detach();
        } catch (Throwable t) {
            // never
        }
    }

    private boolean invalidLogged;      // "session file not valid" logged; again only after a valid file

    private Session readSession(long now) {
        long m = files.sessionMtime();
        hotspotWant = false;
        readBad = false;
        if (m == 0L) {
            lastMtime = 0L;
            staleLogged = false;
            return null;
        }
        if (m != lastMtime || now < lastChange) {
            lastMtime = m;
            lastChange = now;
            staleLogged = false;
        }
        if (now - lastChange > STALE_MS) {
            if (!staleLogged) log("session file stale (no update for 15 s): treated as no session");
            staleLogged = true;
            return null;
        }
        int n = files.readSession();
        hotspotWant = Session.hotspotWanted(files.buffer(), n);
        Session s = Session.parse(files.buffer(), n);
        // car 2026-12-04: wlcpd rewrites a hotspot-only file every 2 s; log a not-valid file once until a valid one
        if (s == null && n > 0 && !hotspotWant && !invalidLogged) {
            log("session file not valid: ignored");
            invalidLogged = true;
        }
        if (s != null) invalidLogged = false;
        readBad = s == null && !hotspotWant;
        return s;
    }

    private void execute(WlState.Out out, boolean visible) {
        // a device appears before its states; states end before the device goes away
        if (out.publish && visible) publish();
        for (int i = 0; i < out.reportCount; i++) report(out.reports[i]);
        if (out.publish && !visible) publish();
        if (out.request != null) request(out.request, out.requestSession);
    }

    private void publish() {
        Device[] list;
        boolean ours;
        Session s;
        synchronized (lock) {
            list = merged(lastNative == null ? new Device[0] : lastNative);
            ours = state.visible();
            s = state.session();
        }
        if (ours && s != null) seed(s);
        injecting = Thread.currentThread();
        try {
            port.publishDevices(list);
            log(new StringBuffer("published device list, ").append(list.length).append(" entries, ours ")
                    .append(ours ? "listed" : "not listed").toString());
        } catch (Throwable t) {
            log("publish failed: ".concat(String.valueOf(t)));
        } finally {
            injecting = null;
        }
    }

    /** Before our device is listed: the factory last-connected list holds our device (CONSENT_ADDRESS) as a known,
     *  not blacklisted CarPlay device (SiPort.ensureKnown), checked once per session; switch SI_SEED_OFF next to the kill
     *  switch turns it off. A failure only logs. */
    private void seed(Session s) {
        if (s.id.equals(seededSession)) return;
        seededSession = s.id;
        if (files.exists(files.switchPath(SEED_SWITCH))) {
            log("consent list: SI_SEED_OFF: not touched");
            return;
        }
        try {
            log("consent list: ".concat(String.valueOf(port.ensureKnown(DEVICE_ID, s.name, TYPE_WLAN, CONSENT_ADDRESS,
                    METHOD_CARPLAY_VERIFIED))));
        } catch (Throwable t) {
            log("consent list: failed: ".concat(String.valueOf(t)));
        }
    }

    private void report(int dsiState) {
        injecting = Thread.currentThread();
        try {
            port.reportState(DEVICE_ID, dsiState, METHOD_CARPLAY_VERIFIED);
            log(new StringBuffer("reported updateDeviceConnectionState(").append(DEVICE_ID).append(", ").append(dsiState)
                    .append(", ").append(METHOD_CARPLAY_VERIFIED).append(", 1)").toString());
        } catch (Throwable t) {
            log("report failed: ".concat(String.valueOf(t)));
        } finally {
            injecting = null;
        }
    }

    private void request(String what, String sessionId) {
        requestSeq++;
        String text = new StringBuffer("v=1\nhmi=").append(startedAt).append("\nseq=").append(requestSeq).append("\nreq=")
                .append(what).append("\nid=").append(sessionId).append('\n').toString();
        boolean ok = files.writeRequest(text);
        files.nudge(new StringBuffer("WLHMI 1 ").append(requestSeq).append(' ').append(what).append(' ').append(sessionId)
                .append('\n').toString());
        log(new StringBuffer("request ").append(what).append(" seq=").append(requestSeq).append(" id=").append(sessionId)
                .append(ok ? "" : " (request file write FAILED)").toString());
    }

    private void writeStateFile() {
        int st;
        String id;
        boolean visible;
        synchronized (lock) {
            st = state.state();
            Session s = state.session();
            id = s == null ? "" : s.id;
            visible = state.visible();
        }
        int code = st * 2 + (visible ? 1 : 0);
        if (code == lastStateWritten || (lastStateWritten < 0 && st == WlState.NONE)) return;
        lastStateWritten = code;
        files.writeState(new StringBuffer("v=1\nhmi=").append(startedAt).append("\nstate=").append(WlState.name(st))
                .append("\nlisted=").append(visible ? 1 : 0).append("\nid=").append(id).append('\n').toString());
        log("state ".concat(WlState.name(st)).concat(visible ? " (listed)" : ""));
    }

    // ---- fail-safe ---------------------------------------------------------------------------------------------

    /** Unexpected Throwable anywhere in our code: off for this start. Never throws. */
    void fault(String where, Throwable t) {
        try {
            requestOff("fault in ".concat(where).concat(": ").concat(String.valueOf(t)));
        } catch (Throwable ignored) {
            off = true;
        }
    }

    /** From any thread: the interceptors pass everything at once; the cleanup with factory calls runs on the poll
     *  thread (never inside a factory before() call). Not attached: nothing to clean up, off at once. */
    void requestOff(String reason) {
        boolean now;
        synchronized (lock) {
            if (off || offRequest != null) return;
            now = !attached;
            if (!now) {
                offRequest = reason;
                kick = true;
                lock.notifyAll();
            }
        }
        if (now) switchOff(reason);
    }

    /** Off until the next start: end what we reported (best effort), remove our device and the interceptors. */
    void switchOff(String reason) {
        WlState.Out out = new WlState.Out();
        SiInterceptor[] installed = takeOff(reason, out);
        log("OFF: ".concat(reason));
        try {
            if (btWatch != null) btWatch.switchOff("wl off");
            if (btPub != null) btPub.clear();
            if (btRe != null) btRe.switchOff("wl off");
        } catch (Throwable t) {
            // never
        }
        if (installed == null) {
            cpShutdown(reason);
            return;
        }
        for (int i = 0; i < out.reportCount; i++) report(out.reports[i]);
        if (out.publish) publishNativeOnly();
        try {
            port.uninstall(installed[0], installed[1]);
        } catch (Throwable t) {
            log("off: uninstall failed: ".concat(String.valueOf(t)));
        }
        synchronized (lock) {
            attached = false;
        }
        cpShutdown(reason);   // after SI ended what it reported: the same order as at a session end
        writeStateFileOff();
    }

    /** Phase 2 off: on the poll thread (or with no poll thread) at once; from another thread only requested, the poll
     *  thread does it before it ends (review L5: the stand-in is withdrawn on the poll thread only). */
    private void cpShutdown(String reason) {
        if (cp == null) return;
        boolean direct;
        synchronized (lock) {
            direct = thread == null || thread == Thread.currentThread();
        }
        if (direct) {
            cp.shutdown(reason);
            return;
        }
        cp.requestShutdown(reason);
        boolean gone;
        synchronized (lock) {
            gone = thread == null;
        }
        // supervisor 2026-12-17: the poll thread may have ended between the two looks; then nobody else would do it
        // (finishShutdown takes the request once: only one of the two runs it)
        if (gone) cp.finishShutdown();
    }

    /** Marks off; returns the installed interceptors (null: none installed or already off) and the cleanup in out. */
    private SiInterceptor[] takeOff(String reason, WlState.Out out) {
        synchronized (lock) {
            if (off) return null;
            off = true;
            offReason = reason;
            offRequest = null;
            lock.notifyAll();
            if (!attached) return null;
            boolean wasVisible = state.visible();
            state.onSession(null, clock, out);
            out.publish = wasVisible;
            SiInterceptor[] r = {service, listener};
            return r;
        }
    }

    private void publishNativeOnly() {
        Device[] base;
        synchronized (lock) {
            base = lastNative == null ? new Device[0] : lastNative;
        }
        injecting = Thread.currentThread();
        try {
            port.publishDevices(base);
        } catch (Throwable t) {
            log("off: publish failed: ".concat(String.valueOf(t)));
        } finally {
            injecting = null;
        }
    }

    private void writeStateFileOff() {
        files.writeState(new StringBuffer("v=1\nhmi=").append(startedAt).append("\nstate=OFF\nlisted=0\nid=\n").toString());
    }

    // ---- helpers -----------------------------------------------------------------------------------------------

    private boolean active() {
        return attached && !off && offRequest == null;
    }

    /** The list without our own entries (and without nulls). */
    static Device[] strip(Device[] list) {
        int n = 0;
        for (int i = 0; i < list.length; i++) if (list[i] != null && list[i].deviceID != DEVICE_ID) n++;
        Device[] out = new Device[n];
        n = 0;
        for (int i = 0; i < list.length; i++) if (list[i] != null && list[i].deviceID != DEVICE_ID) out[n++] = list[i];
        return out;
    }

    /** base + our device (address CONSENT_ADDRESS), when it is visible and no native device has the phone's address.
     *  Caller holds the lock. */
    Device[] merged(Device[] base) {
        Session s = state.session();
        if (!state.visible() || s == null) return base;
        for (int i = 0; i < base.length; i++) {
            if (base[i] != null && Session.sameAddress(base[i].deviceAddress, s.address)) return base;
        }
        Device[] out = new Device[base.length + 1];
        System.arraycopy(base, 0, out, 0, base.length);
        out[base.length] = new Device(DEVICE_ID, s.name, TYPE_WLAN, CONSENT_ADDRESS, METHOD_CARPLAY_VERIFIED);
        return out;
    }

    private static void copy(WlState.Out from, WlState.Out to) {
        to.publish = from.publish;
        to.reportCount = 0;
        for (int i = 0; i < from.reportCount; i++) to.report(from.reports[i]);
        to.request = from.request;
        to.requestSession = from.requestSession;
    }

    static String ints(int[] a) {
        if (a == null) return "null";
        StringBuffer b = new StringBuffer();
        for (int i = 0; i < a.length; i++) b.append(i == 0 ? "" : ",").append(a[i]);
        return b.toString();
    }

    private long now() {
        return clock(System.currentTimeMillis());
    }

    /** The poll clock for wall time w (package access: the host tests). */
    long clock(long w) {
        if (wallLast < 0L) {
            mono = w;
        } else {
            long d = w - wallLast;
            if (d < 0L || d > JUMP_MS) {
                log(new StringBuffer("clock changed by ").append(d / 1000L).append(" s: counted as ").append(POLL_MS)
                        .append(" ms").toString());
                d = POLL_MS;
            }
            mono += d;
        }
        wallLast = w;
        return mono;
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | ").append(text).toString());
        } catch (Throwable t) {
            // never
        }
    }

    // ---- test access -------------------------------------------------------------------------------------------

    boolean isOff() {
        synchronized (lock) {
            return off;
        }
    }

    String offReason() {
        synchronized (lock) {
            return offReason;
        }
    }

    int stateCode() {
        synchronized (lock) {
            return state.state();
        }
    }

    boolean listed() {
        synchronized (lock) {
            return state.visible();
        }
    }
}

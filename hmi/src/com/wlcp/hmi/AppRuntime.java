/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.File;
import java.net.URL;
import java.util.Vector;

/**
 * The settings app's worker (hmi/APP-DESIGN.md 4.3): one per JVM, thread "wlcp-app" at minimum priority. Every 2 s while
 * the page is used (60 s after the last callback it only waits for the next one) it reads the files, does the queued
 * settings writes and restart requests, and publishes one Snapshot through a volatile reference. The HMI callbacks only
 * read that snapshot and enqueue work: no file I/O, no waits on the HMI thread. Any Throwable switches the app off for
 * this HMI start (wl's other parts go on).
 */
final class AppRuntime implements Runnable {
    static final String PERSIST = "/mnt/persist/wlcp", RAM = "/ramdisk/wlcp";
    static final long TICK_MS = 2000L, IDLE_MS = 60000L, STALE_MS = 5000L, JOIN_MS = 500L;

    /** Directories (tests point them elsewhere). */
    static String persistDir = PERSIST, ramDir = RAM;
    /** The app's timers. The worker reads it at least every IDLE_MS; a change of the unit's clock counts as no time. */
    static final Clock CLOCK = new MonoClock(2L * IDLE_MS, 0L);
    static String logPath = WlRuntime.LOG, logOkPath = WlRuntime.LOG_OK;

    private static AppRuntime current;
    private static int generations;
    private static boolean off;
    private static int liveWorkers;

    private final int gen;
    private final String pdir, rdir;
    private final Vector jobs = new Vector();
    private final Vector logs = new Vector();
    private final WlFiles logFile;
    private volatile AppModel.Snapshot snap = new AppModel.Snapshot();
    private volatile boolean stopping;
    private volatile long touched;
    private Thread thread;
    private long nextId;
    private long lastHb = -1L, hbChangedAt;
    private String version;

    private AppRuntime(int gen) {
        this.gen = gen;
        this.pdir = persistDir;
        this.rdir = ramDir;
        this.logFile = new WlFiles("", "", "", "", logPath, logOkPath, 0);
        this.touched = CLOCK.now();
    }

    /** true: the app must not add its entry (HMI_DISABLED, HMI_APP_DISABLED, or off after a Throwable). Two stats. */
    static boolean disabled() {
        synchronized (lock()) {
            if (off) return true;
        }
        return new File(persistDir, "HMI_DISABLED").exists() || new File(persistDir, "HMI_APP_DISABLED").exists();
    }

    static boolean isOff() {
        synchronized (lock()) {
            return off;
        }
    }

    /** A Throwable anywhere in the app: off until the next HMI start; the worker ends. */
    static void markOff(Throwable t) {
        AppRuntime r;
        synchronized (AppRuntime.lock()) {
            off = true;
            r = current;
            current = null;
        }
        if (r != null) {
            r.log("off: ".concat(String.valueOf(t)));
            r.stop(false);
        }
    }

    private static final Object lockObject = new Object();

    private static Object lock() {
        return lockObject;
    }

    /** Starts a fresh worker; a leftover one (deinit -> init without setup) is stopped first. thread = false: no thread
     *  (tests drive tick()). */
    static AppRuntime start(boolean thread) {
        AppRuntime old;
        AppRuntime r;
        synchronized (lock()) {
            old = current;
            current = null;
        }
        if (old != null) old.stop(true);
        synchronized (lock()) {
            if (off) return null;
            r = new AppRuntime(++generations);
            current = r;
        }
        if (thread) {
            Thread t = new Thread(r, "wlcp-app");
            t.setDaemon(true);
            t.setPriority(Thread.MIN_PRIORITY);
            r.thread = t;
            t.start();
        }
        return r;
    }

    /** Stops this worker (detach, failure). join: wait at most JOIN_MS for it. */
    void stop(boolean join) {
        stopping = true;
        synchronized (lock()) {
            if (current == this) current = null;
        }
        synchronized (jobs) {
            jobs.notifyAll();
        }
        Thread t = thread;
        if (t != null && t != Thread.currentThread()) {
            t.interrupt();
            if (join) {
                try {
                    t.join(JOIN_MS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }
    }

    static int liveWorkers() {
        synchronized (lock()) {
            return liveWorkers;
        }
    }

    /** Host tests only: a fresh JVM state (no worker, not off). */
    static void resetForTests() {
        synchronized (lock()) {
            off = false;
            current = null;
        }
    }

    int generation() {
        return gen;
    }

    AppModel.Snapshot snapshot() {
        return snap;
    }

    /** A callback happened: tick again soon (the 60 s idle rule restarts). */
    void touch() {
        touched = CLOCK.now();
        synchronized (jobs) {
            jobs.notifyAll();
        }
    }

    /** One settings choice to write; its id comes back in Snapshot.writeDone / writeFailed. */
    long enqueueWrite(int key, int value) {
        long id;
        synchronized (jobs) {
            id = ++nextId;
            jobs.addElement(new long[] {id, key, value});
            jobs.notifyAll();
        }
        touched = CLOCK.now();
        return id;
    }

    /** The restart request with this seq (1..999999999). */
    void enqueueRestart(long seq) {
        synchronized (jobs) {
            jobs.addElement(new long[] {0L, -1L, seq});
            jobs.notifyAll();
        }
        touched = CLOCK.now();
    }

    /** A line for hmi.log ("app " prefix); written by the worker. */
    void log(String line) {
        synchronized (jobs) {
            if (logs.size() < 32) logs.addElement(line);
            jobs.notifyAll();
        }
    }

    public void run() {
        synchronized (lock()) {
            liveWorkers++;
        }
        try {
            while (!stopping) {
                tick(CLOCK.now());
                synchronized (jobs) {
                    if (!stopping && jobs.isEmpty() && logs.isEmpty()) {
                        long idle = CLOCK.now() - touched;
                        jobs.wait(idle > IDLE_MS ? IDLE_MS : TICK_MS);
                    }
                }
            }
        } catch (InterruptedException e) {
            // stopped
        } catch (Throwable t) {
            markOff(t);
        } finally {
            flushLogs();
            synchronized (lock()) {
                liveWorkers--;
            }
        }
    }

    /** One round: logs, jobs, files, snapshot. Package-private for the host tests (now = CLOCK ms). */
    void tick(long now) {
        flushLogs();
        if (new File(pdir, "HMI_APP_DISABLED").exists()) {
            AppModel.Snapshot s = copy(snap);
            s.appDisabled = true;
            snap = s;
            return;
        }
        AppModel.Snapshot s = copy(snap);
        for (;;) {
            long[] job;
            synchronized (jobs) {
                if (jobs.isEmpty()) break;
                job = (long[]) jobs.elementAt(0);
                jobs.removeElementAt(0);
            }
            if (job[1] < 0) {
                boolean ok = ResetPort.request(rdir, job[2]);
                writeLog(new StringBuffer("restart requested (seq ").append(job[2]).append(ok ? ")" : ", not written)")
                        .toString());
            } else {
                int key = (int) job[1];
                boolean ok = SettingsFile.write(pdir, key, (int) job[2]);
                if (!ok) s.writeFailed[key] = job[0];
                s.writeDone = job[0];
                writeLog(new StringBuffer("setting ").append(key).append('=').append(job[2]).append(ok ? " saved" : " NOT saved")
                        .toString());
            }
        }
        read(s, now);
        snap = s;
    }

    private void read(AppModel.Snapshot s, long now) {
        byte[] set = KvFile.read(new File(pdir, "settings").getPath(), SettingsFile.MAX);
        if (set != KvFile.IO_ERROR) s.settings = SettingsFile.parse(set);
        s.btClientOn = new File(pdir, "BT_CLIENT_ON").exists();
        s.status = StatusFile.parse(KvFile.read(new File(rdir, "status").getPath(), StatusFile.MAX));
        if (s.status.hb != lastHb) {
            lastHb = s.status.hb;
            hbChangedAt = now;
        }
        s.stale = s.status.present && now - hbChangedAt >= STALE_MS;
        s.phones = PhonesFile.parse(KvFile.read(new File(pdir, "phones").getPath(), PhonesFile.MAX));
        s.peers = PhonesFile.peers(KvFile.read(new File(pdir, "pairing/peers").getPath(), PhonesFile.MAX_PEERS));
        s.trusted = PhonesFile.trusted(KvFile.read(new File(rdir, "bt-trusted").getPath(), PhonesFile.MAX_TRUSTED),
                hmiStart());
        s.resetDone = ResetPort.resultSeq(KvFile.read(new File(rdir, "reset.result").getPath(), 512));
        s.appDisabled = false;
        if (version == null) version = jarVersion();
        s.version = version;
    }

    /** wl's start time (the hmi= of bt-trusted), 0 when wl does not run here (then any complete list counts). */
    private static long hmiStart() {
        try {
            return WlRuntime.startedAtIfAny();
        } catch (Throwable t) {
            return 0L;
        }
    }

    /** "wl YYYYMMDDHHMM" from the name of the JAR this class came from; "wl ?" otherwise. */
    private String jarVersion() {
        try {
            URL u = getClass().getResource("AppRuntime.class");
            String p = u == null ? "" : u.toString();
            int a = p.indexOf("pmcp-wl-");
            int b = a < 0 ? -1 : p.indexOf(".jar", a);
            if (a >= 0 && b > a) return "wl ".concat(p.substring(a + 8, b));
        } catch (Throwable t) {
            // unknown
        }
        return "wl ?";
    }

    private static AppModel.Snapshot copy(AppModel.Snapshot o) {
        AppModel.Snapshot s = new AppModel.Snapshot();
        s.settings = o.settings;
        s.btClientOn = o.btClientOn;
        s.status = o.status;
        s.stale = o.stale;
        s.phones = o.phones;
        s.peers = o.peers;
        s.trusted = o.trusted;
        s.version = o.version;
        s.appDisabled = o.appDisabled;
        s.writeDone = o.writeDone;
        System.arraycopy(o.writeFailed, 0, s.writeFailed, 0, 4);
        s.resetDone = o.resetDone;
        return s;
    }

    private void flushLogs() {
        for (;;) {
            String l;
            synchronized (jobs) {
                if (logs.isEmpty()) return;
                l = (String) logs.elementAt(0);
                logs.removeElementAt(0);
            }
            writeLog(l);
        }
    }

    private void writeLog(String line) {
        logFile.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | app ").append(line)
                .toString());
    }
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;

/**
 * The Bluetooth delete watch (DESIGN.md "Bluetooth delete watch", APP-DESIGN.md 2.6): when the user deletes a phone in
 * the car's Bluetooth menu ("delete one", "delete all") or the Bluetooth part of the factory reset runs, wl writes
 * /ramdisk/wlcp/bt-deleted for wlcpd, which then removes the phones' CarPlay pairings at once.
 *
 * Observation (research report bt-delete-event-20261129.md): one service and one listener interceptor on the factory
 * Bluetooth DSI (type index 8, instance 0), installed next to the SI pair. They always return true without touching args:
 * they never drop, change or make a Bluetooth call. Every Bluetooth DSI call and notification passes through them (the
 * factory takes its wrapped path for any interface with interceptors), so each one filters first, without any lock, on
 * final copies of its ids (instance 0, its interface name, its two method ids); only the four methods below enter the
 * watch's lock, to put a copy into a small bounded queue.
 *
 * Decision (poll thread, once per WlRuntime.step, after the trusted list was read). The factory refills its trusted map
 * in place, so a single read can be empty or partial: the watch believes only a list read the same twice in a row.
 * - the list before a request ("stable") is the last list that two successive reads agreed on, from polls before the
 *   request was drained;
 * - delete one: a request with address A, A is in the stable list, a response with result 0 and the same address
 *   (equalsIgnoreCase) within WINDOW_MS of the request, then two successive reads (polls after the response) that are equal
 *   and no longer contain A, within WINDOW_MS of the response;
 * - delete all (request address null) and the factory reset: the addresses are the stable list (non-empty); a response with
 *   result 0 (delete all: address null or empty, or one of those addresses), then two equal successive reads that contain
 *   none of them;
 * - a response with RESULT_INTERMEDIATE (1, DSIBluetoothListener) is logged and ignored: the final result is awaited.
 * Anything else (wrong argument types, a response with no request or of another kind, another non-zero result, a timeout,
 * no stable list before the request, a full queue) writes nothing and logs one line. One operation is tracked at a time;
 * a new request abandons the old one.
 *
 * bt-deleted: v=1, hmi=<HMI start ms>, seq=<n>, why=one|all|factory, n=<count>, t0..=AA:BB:CC:DD:EE:FF; .new + rename;
 * each event replaces the file (wlcpd remembers the (hmi, seq) it handled).
 *
 * Switch BT_DELETE_WATCH_OFF next to HMI_DISABLED (one switch for the whole feature: the interceptors, bt-trusted and the
 * trusted-list reads): at attach nothing is installed; seen later (WlRuntime checks it every poll) the interceptors are
 * removed; off until the next start. Any Throwable switches only this part off (phases 1 and 2 go on).
 * Every observed call is logged (method, masked address, result, thread name), at most LOG_CALLS lines a start.
 *
 * Threads: attach / detach / switchOff may run on the HMI thread; they touch only the fields under the lock and ask the
 * poll thread to reset its own state (resetRequested), which it does at the start of its next poll.
 */
final class BtDeleteWatch {
    static final String PATH = "/ramdisk/wlcp/bt-deleted";
    static final String SWITCH = "BT_DELETE_WATCH_OFF";
    static final long WINDOW_MS = 30000L;
    static final int QUEUE_MAX = 8;
    static final int LOG_CALLS = 40;
    static final int RESULT_INTERMEDIATE = 1;   // org.dsi.ifc.bluetooth.DSIBluetoothListener (javap)
    static final int ONE = 1, ALL = 2, FACTORY = 3;
    static final String[] WHY = {"-", "one", "all", "factory"};
    static final String[] METHOD = {"requestRemoveAuthentication", "requestRestoreFactorySettings",
        "responseRemoveAuthentication", "responseRestoreFactorySettings"};

    private final BtDeletePort port;
    private final WlFiles files;
    private final String path;
    private final String killPath;
    private final long hmi;

    private final Object lock = new Object();
    // ---- under lock (DSI threads write, the poll thread drains)
    private Interceptor service, listener;
    private final int[] qKind = new int[QUEUE_MAX];
    private final String[] qAddr = new String[QUEUE_MAX];
    private final int[] qResult = new int[QUEUE_MAX];
    private final String[] qThread = new String[QUEUE_MAX];
    private final String[] qBad = new String[QUEUE_MAX];   // non-null: unexpected argument types
    private int qn;
    private int dropped;
    private String faultRequest;     // a Throwable on a DSI thread: the poll thread switches off
    private boolean resetRequested;  // attach / detach / off: the poll thread forgets its state at its next poll
    private volatile boolean off;    // written under the lock; read without it by the interceptors' filter

    // ---- poll thread only
    private final int[] dKind = new int[QUEUE_MAX];          // the drained queue (no allocation per idle poll)
    private final String[] dAddr = new String[QUEUE_MAX];
    private final int[] dResult = new int[QUEUE_MAX];
    private final String[] dThread = new String[QUEUE_MAX];
    private final String[] dBad = new String[QUEUE_MAX];
    private String[] last;          // the last non-null trusted read (normalised); null: none yet
    private String[] stable;        // the last list two successive reads agreed on; null: none yet
    private int op;                 // 0 none, ONE, ALL, FACTORY
    private String opRaw;           // ONE: the address exactly as requested
    private String[] opAddrs;       // the addresses this operation removes
    private String[] confirmCand;   // a read after the response without them: confirmed when the next read equals it
    private long opAt, respAt;
    private boolean responded;
    private int respStep;
    private int step;
    private int seq;
    private int callLines;

    BtDeleteWatch(BtDeletePort port, WlFiles files, String path, String killPath, long hmi) {
        this.port = port;
        this.files = files;
        this.path = path;
        this.killPath = killPath;
        this.hmi = hmi;
    }

    // ---- lifecycle (the HMI thread at attach / detach, any thread at switchOff) -----------------------------------

    /** Next to the SI pair in WlRuntime.attach. Never throws. */
    void attach() {
        try {
            synchronized (lock) {
                if (off || service != null) return;
            }
            if (files.exists(killPath)) {
                switchOff("switch ".concat(killPath));
                return;
            }
            int[] r = port.resolveIds();
            if (r == null || r.length != 4 || r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] < 0 || r[0] == r[1] || r[2] == r[3]) {
                switchOff("method ids not usable ".concat(WlRuntime.ints(r)));
                return;
            }
            Interceptor s = new Interceptor(false, FactoryBtDsi.BT, r[BtDeletePort.REQ_REMOVE], r[BtDeletePort.REQ_FACTORY]);
            Interceptor l = new Interceptor(true, FactoryBtDsi.BTL, r[BtDeletePort.RSP_REMOVE], r[BtDeletePort.RSP_FACTORY]);
            synchronized (lock) {
                qn = 0;
                dropped = 0;
                resetRequested = true;
            }
            port.install(s, l);
            synchronized (lock) {
                service = s;
                listener = l;
            }
            log("watch on, ids=".concat(WlRuntime.ints(r)));
        } catch (Throwable t) {
            switchOff("fault at attach: ".concat(String.valueOf(t)));
        }
    }

    /** SI deinit: the interceptors go, the state is forgotten (a new attach starts clean). Never throws. */
    void detach() {
        try {
            if (uninstall()) log("watch detached");
        } catch (Throwable t) {
            // nothing may reach the HMI
        }
    }

    /** Off for this start: interceptors removed. Never throws. */
    void switchOff(String reason) {
        try {
            synchronized (lock) {
                if (off) return;
                off = true;
                qn = 0;
                resetRequested = true;
            }
            uninstall();
            log("OFF for this start: ".concat(reason));
        } catch (Throwable t) {
            // never
        }
    }

    private boolean uninstall() {
        Interceptor s, l;
        synchronized (lock) {
            s = service;
            l = listener;
            service = null;
            listener = null;
            qn = 0;
            resetRequested = true;
        }
        if (s == null) return false;
        try {
            port.uninstall(s, l);
        } catch (Throwable t) {
            log("uninstall failed: ".concat(String.valueOf(t)));
        }
        return true;
    }

    // ---- interceptors (DSI threads): filter without a lock, record only the four methods, always true ------------

    final class Interceptor implements DSIProxyInterceptor {
        private final boolean isListener;
        private final String iface;
        private final int idRemove, idFactory;

        Interceptor(boolean isListener, String iface, int idRemove, int idFactory) {
            this.isListener = isListener;
            this.iface = iface;
            this.idRemove = idRemove;
            this.idFactory = idFactory;
        }

        public boolean before(String name, int instance, int method, Object[] args) {
            try {
                // every Bluetooth call passes here: nothing but final fields and a volatile read before the filter matched
                if (instance != 0 || (method != idRemove && method != idFactory) || off || !iface.equals(name)) return true;
                int kind = method == idRemove ? (isListener ? BtDeletePort.RSP_REMOVE : BtDeletePort.REQ_REMOVE)
                        : (isListener ? BtDeletePort.RSP_FACTORY : BtDeletePort.REQ_FACTORY);
                record(this, kind, args);
            } catch (Throwable t) {
                try {
                    synchronized (lock) {
                        if (faultRequest == null) faultRequest = "fault in interceptor: ".concat(String.valueOf(t));
                    }
                } catch (Throwable ignored) {
                    // never
                }
            }
            return true;
        }

        public void after(String name, int instance, int method, Object[] args) {
        }
    }

    /** One of the four methods: its arguments copied (outside the lock), then queued under the lock. */
    void record(Interceptor from, int kind, Object[] args) {
        String addr = null;
        int result = 0;
        String bad = null;
        int len = args == null ? 0 : args.length;
        if (kind == BtDeletePort.REQ_REMOVE) {
            if (len != 1 || (args[0] != null && !(args[0] instanceof String))) bad = "arguments";
            else addr = (String) args[0];
        } else if (kind == BtDeletePort.REQ_FACTORY) {
            if (len != 0) bad = "arguments";
        } else if (kind == BtDeletePort.RSP_REMOVE) {
            if (len != 3 || (args[0] != null && !(args[0] instanceof String))
                    || (args[1] != null && !(args[1] instanceof String)) || !(args[2] instanceof Integer)) {
                bad = "arguments";
            } else {
                addr = (String) args[0];
                result = ((Integer) args[2]).intValue();
            }
        } else {
            if (len != 1 || !(args[0] instanceof Integer)) bad = "arguments";
            else result = ((Integer) args[0]).intValue();
        }
        String thread = Thread.currentThread().getName();
        synchronized (lock) {
            if (off || (from != service && from != listener)) return;   // an interceptor of an earlier attach: ignored
            if (qn >= QUEUE_MAX) {
                dropped++;
                return;
            }
            qKind[qn] = kind;
            qAddr[qn] = addr;
            qResult[qn] = result;
            qBad[qn] = bad;
            qThread[qn] = thread;
            qn++;
        }
    }

    // ---- poll thread -------------------------------------------------------------------------------------------

    /** true while an operation waits: the caller reads the trusted list every step then. */
    boolean busy() {
        return !off && op != 0;
    }

    /** One poll. raw: this step's BtPort.trusted() read (null: not read or not readable). Never throws. */
    void poll(String[][] raw, long now) {
        int n;
        int[] k = dKind;
        String[] a = dAddr;
        int[] r = dResult;
        String[] th = dThread;
        String[] bad = dBad;
        int lost;
        String fault;
        boolean installed;
        boolean reset;
        synchronized (lock) {
            if (off) return;
            fault = faultRequest;
            installed = service != null;
            reset = resetRequested;
            resetRequested = false;
            n = qn;
            for (int i = 0; i < n; i++) {
                k[i] = qKind[i];
                a[i] = qAddr[i];
                r[i] = qResult[i];
                th[i] = qThread[i];
                bad[i] = qBad[i];
                qAddr[i] = null;
                qThread[i] = null;
                qBad[i] = null;
            }
            qn = 0;
            lost = dropped;
            dropped = 0;
        }
        try {
            if (reset) {   // attach, detach: what this thread knew belongs to the time before
                resetOp();
                last = null;
                stable = null;
            }
            if (fault != null) {
                switchOff(fault);
                return;
            }
            if (!installed) return;
            step++;
            String[] cur = raw == null ? null : BtTrustedPublisher.normalise(raw);
            if (lost > 0) unexpected(new StringBuffer("queue full, ").append(lost).append(" call(s) not seen").toString());
            for (int i = 0; i < n; i++) {
                logCall(k[i], a[i], r[i], th[i], bad[i]);
                handle(k[i], a[i], r[i], bad[i], now);
                a[i] = null;
                th[i] = null;
                bad[i] = null;
            }
            check(cur, now);
            if (cur != null) {
                if (last != null && BtTrustedPublisher.same(cur, last)) stable = cur;
                last = cur;
            }
        } catch (Throwable t) {
            switchOff("fault ".concat(String.valueOf(t)));
        }
    }

    private void handle(int kind, String addr, int result, String bad, long now) {
        if (bad != null) {
            unexpected(METHOD[kind].concat(": unexpected argument types"));
            return;
        }
        if (kind == BtDeletePort.REQ_REMOVE || kind == BtDeletePort.REQ_FACTORY) {
            if (op != 0) unexpected("a new request before the last one was confirmed");
            int what = kind == BtDeletePort.REQ_FACTORY ? FACTORY : addr == null ? ALL : ONE;
            if (stable == null) {
                log(WHY[what].concat(": no trusted list was read twice the same before the request: nothing written"));
                return;
            }
            if (what == ONE) {
                String norm = Session.normalizeAddress(addr);
                if (norm == null) {
                    log("one: the requested address has an unknown form: nothing written");
                    return;
                }
                if (!contains(stable, norm)) {
                    log("one: ".concat(mask(norm)).concat(" is not in the last trusted list: nothing written"));
                    return;
                }
                String[] one = {norm};
                start(ONE, addr, one, now);
            } else {
                if (stable.length == 0) {
                    log(WHY[what].concat(": the last trusted list was empty: nothing written"));
                    return;
                }
                start(what, null, stable, now);
            }
            return;
        }
        // responses
        boolean factory = kind == BtDeletePort.RSP_FACTORY;
        if (op == 0) {
            log(METHOD[kind].concat(" without a request: nothing written"));
            return;
        }
        if (factory != (op == FACTORY)) {
            unexpected(METHOD[kind].concat(" does not answer the request (").concat(WHY[op]).concat(")"));
            return;
        }
        if (result == RESULT_INTERMEDIATE) {
            log(WHY[op].concat(": intermediate result (1): waiting for the final result"));
            return;
        }
        if (result != 0) {
            unexpected(new StringBuffer(WHY[op]).append(": result ").append(result).append(" (not OK)").toString());
            return;
        }
        if (now - opAt > WINDOW_MS) {
            unexpected(WHY[op].concat(": the response came later than 30 s after the request"));
            return;
        }
        if (op == ONE) {
            if (addr == null || !addr.equalsIgnoreCase(opRaw)) {
                unexpected("one: the response names another address");
                return;
            }
        } else if (op == ALL && addr != null && addr.length() > 0 && !zeroAddress(addr)) {
            // car 2026-12-04: the factory answers a delete all with 00:00:00:00:00:00, which means no address
            String norm = Session.normalizeAddress(addr);
            if (norm == null || !contains(opAddrs, norm)) {
                unexpected("all: the response names an address outside the last trusted list");
                return;
            }
        }
        if (!responded) {
            responded = true;
            respAt = now;
            respStep = step;
        }
    }

    /** Confirmation by two equal later reads without the phones, timeouts. */
    private void check(String[] cur, long now) {
        if (op == 0) return;
        if (!responded) {
            if (now - opAt > WINDOW_MS) unexpected(WHY[op].concat(": no response within 30 s"));
            return;
        }
        if (cur != null && step > respStep) {
            boolean gone = true;
            for (int i = 0; i < opAddrs.length; i++) if (contains(cur, opAddrs[i])) gone = false;
            if (!gone) {
                confirmCand = null;
            } else if (confirmCand != null && BtTrustedPublisher.same(cur, confirmCand)) {
                confirm();
                return;
            } else {
                confirmCand = cur;
            }
        }
        if (now - respAt > WINDOW_MS) unexpected(WHY[op].concat(": the trusted list still holds the phone(s) 30 s after the response"));
    }

    private void confirm() {
        int why = op;
        String[] list = opAddrs;
        resetOp();
        seq++;
        StringBuffer b = new StringBuffer("v=1\nhmi=").append(hmi).append("\nseq=").append(seq).append("\nwhy=").append(WHY[why])
                .append("\nn=").append(list.length).append('\n');
        for (int i = 0; i < list.length; i++) b.append('t').append(i).append('=').append(list[i]).append('\n');
        boolean ok = files.writeAtomic(path, b.toString());
        StringBuffer m = new StringBuffer(ok ? "confirmed: bt-deleted seq=" : "confirmed, but bt-deleted NOT written: seq=").append(seq)
                .append(" why=").append(WHY[why]).append(" n=").append(list.length);
        for (int i = 0; i < list.length && i < 4; i++) m.append(i == 0 ? " " : ",").append(mask(list[i]));
        if (list.length > 4) m.append(",...");
        log(m.toString());
    }

    private void start(int what, String raw, String[] addrs, long now) {
        op = what;
        opRaw = raw;
        opAddrs = addrs;
        opAt = now;
        confirmCand = null;
        responded = false;
        respAt = 0L;
        respStep = 0;
    }

    private void unexpected(String why) {
        log("unexpected, nothing written: ".concat(why));
        resetOp();
    }

    private void resetOp() {
        op = 0;
        opRaw = null;
        opAddrs = null;
        confirmCand = null;
        responded = false;
    }

    private void logCall(int kind, String addr, int result, String thread, String bad) {
        if (callLines > LOG_CALLS) return;
        callLines++;
        if (callLines > LOG_CALLS) {
            log("further Bluetooth calls are not logged in this start");
            return;
        }
        StringBuffer b = new StringBuffer("call ").append(METHOD[kind]).append('(');
        if (bad != null) b.append("unexpected argument types");
        else if (kind == BtDeletePort.REQ_REMOVE) b.append(addr == null ? "null" : maskRaw(addr));
        else if (kind == BtDeletePort.RSP_REMOVE) b.append(addr == null ? "null" : maskRaw(addr)).append(", name, ").append(result);
        else if (kind == BtDeletePort.RSP_FACTORY) b.append(result);
        b.append(") thread=").append(thread);
        log(b.toString());
    }

    /** 00:00:00:00:00:00 (any separators, any case): the factory's "no address". */
    static boolean zeroAddress(String a) {
        int digits = 0;
        for (int i = 0; i < a.length(); i++) {
            char c = a.charAt(i);
            if (c == '0') digits++;
            else if (c != ':' && c != '-') return false;
        }
        return digits == 12;
    }

    static boolean contains(String[] list, String a) {
        for (int i = 0; i < list.length; i++) if (list[i].equals(a)) return true;
        return false;
    }

    /** "AA:BB:CC:DD:EE:FF" -> "AA:BB:..:..:..:FF" (wlcpd's mask). */
    static String mask(String norm) {
        if (norm == null || norm.length() != 17) return "-";
        return norm.substring(0, 5).concat(":..:..:..:").concat(norm.substring(15));
    }

    /** A raw address as the factory gave it: masked when it is one, else only its length ("" is shown as empty). */
    static String maskRaw(String raw) {
        if (raw.length() == 0) return "empty";
        String n = Session.normalizeAddress(raw);
        return n != null ? mask(n) : new StringBuffer("form?").append(raw.length()).toString();
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | btdel ").append(text)
                    .toString());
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

    Object lockForTest() {
        return lock;
    }

    boolean installed() {
        synchronized (lock) {
            return service != null;
        }
    }

    DSIProxyInterceptor serviceInterceptor() {
        synchronized (lock) {
            return service;
        }
    }

    DSIProxyInterceptor listenerInterceptor() {
        synchronized (lock) {
            return listener;
        }
    }
}

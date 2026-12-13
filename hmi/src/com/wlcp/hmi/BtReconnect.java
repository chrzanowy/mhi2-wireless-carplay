/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import org.dsi.ifc.bluetooth.ReconnectInfo;

/**
 * Bluetooth reconnect (DESIGN.md "Bluetooth reconnect"; backlog items 6 and 7). The factory reconnect policy lives in the
 * native Bluetooth stack: the stock Java HMI never subscribes the reconnect indicator, never reads why a device went and
 * never names a priorised device. Two parts, each with its own switch next to the kill switch:
 *
 * A. Trace (switch BT_TRACE_OFF): one listener interceptor on the factory Bluetooth DSI (instance 0) that only observes,
 *    like the delete watch's: why a device disconnected (deviceDisonnectionInfo: 0 other, 1 link loss, 2 by the phone),
 *    the reconnect indicator, the priorised device, the answers to connect / disconnect / set-priorised; plus, once the
 *    phone module has been up UP_DELAY_MS, the subscription of the two attributes the stock HMI never subscribes (10, 17)
 *    with the phone module's own listener. Everything goes to hmi.log (" | btrc "), at most LOG_EVENTS lines a start;
 *    addresses masked, the phone of the last wireless session marked.
 * B. Priorised device (switch BT_PRIO_OFF): SETTLE_MS after a wireless session went live, the session phone (exactly one
 *    trusted device, either byte order, as HfpDrop) is named to the stack as the device to reconnect first
 *    (requestSetPriorizedDeviceReconnect(true, its address as the phone module keeps it)). Once per address a start, at
 *    most MAX_PRIO_PER_START requests; nothing when the attribute already names that phone. With the switch present: when
 *    the attribute names a priorised device, it is cleared once (false, that address); otherwise nothing.
 *
 * Threads: the interceptor (DSI threads) filters on final fields and a volatile flag, formats the event outside the lock
 * and queues it (QUEUE_MAX); everything else runs on the poll thread (WlRuntime.step). Any Throwable switches only this
 * class off for the start (the interceptor removed); phases 1 and 2, HFP drop and the delete watch go on.
 */
final class BtReconnect {
    static final String TRACE_SWITCH = "BT_TRACE_OFF";
    static final String PRIO_SWITCH = "BT_PRIO_OFF";
    static final long UP_DELAY_MS = 30000L;     // after the phone module's target was first seen (as WlRuntime's reads)
    static final long SETTLE_MS = 5000L;        // after the session went live
    static final long CHECK_MS = 2000L;
    static final long SUBSCRIBE_RETRY_MS = 5000L;
    static final int MAX_PRIO_PER_START = 3;
    static final int MAX_PRIO_FAILURES = 3;     // exceptions from setPriorized: part B off for the start, the trace goes on
    static final long ATTR_WAIT_MS = 10000L;    // after the subscription: wait this long for attribute 17 before naming
    static final int VALID = 1;                 // DSIListener.ATTRVALIDFLAG_VALID
    static final int QUEUE_MAX = 16;
    static final int LOG_EVENTS = 200;
    static final int MAX_NAME = 32;
    static final String[] KIND = {"disconnect info", "reconnect indicator", "priorised device", "set priorised answer",
        "connect answer", "disconnect answer"};
    static final String[] REASON = {"other", "link loss", "by the phone"};

    private final BtReconnectPort port;
    private final BtPort bt;              // trusted list and ready(); null: part B never runs
    private final WlFiles files;
    long upDelayMs = UP_DELAY_MS;         // tests shorten it
    long attrWaitMs = ATTR_WAIT_MS;       // tests shorten it

    private final Object lock = new Object();
    // ---- under lock (DSI threads write, the poll thread drains)
    private Interceptor listener;
    private final int[] qKind = new int[QUEUE_MAX];
    private final String[] qText = new String[QUEUE_MAX];
    private final String[] qAddr = new String[QUEUE_MAX];
    private final boolean[] qOn = new boolean[QUEUE_MAX];
    private final boolean[] qValid = new boolean[QUEUE_MAX];
    private int qn;
    private int dropped;
    private String faultRequest;
    private volatile boolean traceOff;    // part A off for this start (read without the lock by the interceptor)

    // ---- poll thread only
    private volatile boolean dead;        // a fault or wl off: everything off for this start (set from any thread)
    private final int[] dKind = new int[QUEUE_MAX];
    private final String[] dText = new String[QUEUE_MAX];
    private final String[] dAddr = new String[QUEUE_MAX];
    private final boolean[] dOn = new boolean[QUEUE_MAX];
    private final boolean[] dValid = new boolean[QUEUE_MAX];
    private int logged;
    private int suppressed;
    private long upAt = -1L;
    private boolean subscribed;           // subscribe() returned true, or failed once (not tried again)
    private long attrWaitEnd = -1L;       // naming waits for attribute 17 until then; -1: not subscribed yet
    private long nextSubscribe;
    private boolean prioKnown, prioKnownOn;
    private String prioKnownAddr;         // the address the attribute names, raw
    private String lastPhone;             // normalised address of the last live session's phone (kept after it ends)
    private String sessionId;
    private long nextCheck;
    private boolean sessionDone;
    private boolean loggedMiss, loggedRead, loggedNoBt;
    private int prioRequests;
    private String prioSent;              // raw address named this start; null: none
    private boolean prioOffSeen, released;
    private int prioFailures;
    private boolean prioDead;             // MAX_PRIO_FAILURES reached: part B off for this start

    BtReconnect(BtReconnectPort port, BtPort bt, WlFiles files) {
        this.port = port;
        this.bt = bt;
        this.files = files;
    }

    // ---- lifecycle (HMI thread at attach / detach) -----------------------------------------------------------

    /** Next to the SI pair in WlRuntime.attach. Never throws. */
    void attach() {
        try {
            synchronized (lock) {
                if (traceOff || listener != null) return;
            }
            if (files.exists(files.switchPath(TRACE_SWITCH))) {
                traceSwitchOff("switch ".concat(TRACE_SWITCH));
                return;
            }
            int[] r = port.resolveIds();
            if (!usable(r)) {
                traceSwitchOff("method ids not usable ".concat(WlRuntime.ints(r)));
                return;
            }
            Interceptor l = new Interceptor(r);
            synchronized (lock) {
                if (traceOff) return;
                qn = 0;
                dropped = 0;
                listener = l;          // before install: no event is lost, and a switch-off meanwhile removes it
            }
            try {
                port.install(l);
            } catch (Throwable t) {
                synchronized (lock) {
                    if (listener == l) listener = null;
                }
                throw t;
            }
            boolean gone;
            synchronized (lock) {
                gone = listener != l;   // switched off between the two steps: its uninstall ran before our install
            }
            if (gone) {
                port.uninstall(l);
                return;
            }
            log("trace on, ids=".concat(WlRuntime.ints(r)));
        } catch (Throwable t) {
            traceSwitchOff("fault at attach: ".concat(String.valueOf(t)));
        }
    }

    /** SI deinit: the interceptor goes (a new attach installs it again). Never throws. */
    void detach() {
        try {
            if (uninstall()) log("trace detached");
            prioKnown = false;     // events of the gap are missed: the attribute is believed again only when it comes
            prioKnownOn = false;
            prioKnownAddr = null;
        } catch (Throwable t) {
            // nothing may reach the HMI
        }
    }

    /** wl off (kill switch, fault): everything off for this start. Never throws. */
    void switchOff(String reason) {
        dead = true;
        traceSwitchOff(reason);
    }

    static boolean usable(int[] r) {
        if (r == null || r.length != BtReconnectPort.COUNT) return false;
        for (int i = 0; i < r.length; i++) {
            if (r[i] < 0) return false;
            for (int j = 0; j < i; j++) if (r[i] == r[j]) return false;
        }
        return true;
    }

    private void traceSwitchOff(String reason) {
        try {
            synchronized (lock) {
                if (traceOff) return;
                traceOff = true;
                qn = 0;
            }
            uninstall();
            log("trace OFF for this start: ".concat(reason));
        } catch (Throwable t) {
            // never
        }
    }

    private boolean uninstall() {
        Interceptor l;
        synchronized (lock) {
            l = listener;
            listener = null;
            qn = 0;
        }
        if (l == null) return false;
        try {
            port.uninstall(l);
        } catch (Throwable t) {
            log("uninstall failed: ".concat(String.valueOf(t)));
        }
        return true;
    }

    // ---- interceptor (DSI threads): filter without a lock, never changes args, always true --------------------

    final class Interceptor implements de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor {
        private final int[] ids;

        Interceptor(int[] ids) {
            this.ids = (int[]) ids.clone();
        }

        public boolean before(String name, int instance, int method, Object[] args) {
            try {
                if (instance != 0 || traceOff) return true;
                int k = -1;
                for (int i = 0; i < BtReconnectPort.COUNT; i++) {
                    if (ids[i] == method) {
                        k = i;
                        break;
                    }
                }
                if (k < 0 || !FactoryBtDsi.BTL.equals(name)) return true;
                record(this, k, args);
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

    /** One event: described outside the lock, queued under it. */
    void record(Interceptor from, int kind, Object[] args) {
        String[] addr = new String[1];
        boolean[] on = new boolean[2];
        String text = describe(kind, args, addr, on);
        synchronized (lock) {
            if (traceOff || from != listener) return;
            if (qn == QUEUE_MAX) {
                dropped++;
                return;
            }
            qKind[qn] = kind;
            qText[qn] = text;
            qAddr[qn] = addr[0];
            qOn[qn] = on[0];
            qValid[qn] = on.length > 1 && on[1];
            qn++;
        }
    }

    /** The log text of one event (no address in clear); addr[0] / on[0] carry what the poll thread needs. */
    static String describe(int kind, Object[] a, String[] addr, boolean[] on) {
        int n = a == null ? 0 : a.length;
        StringBuffer b = new StringBuffer(KIND[kind]).append(": ");
        if (kind == BtReconnectPort.DISCONNECTION_INFO && n == 3 && str(a[0]) && str(a[1]) && a[2] instanceof Integer) {
            int r = ((Integer) a[2]).intValue();
            addr[0] = (String) a[0];
            b.append(maskRaw(addr[0])).append(" name=").append(name((String) a[1])).append(" reason=").append(r);
            if (r >= 0 && r < REASON.length) b.append(" (").append(REASON[r]).append(')');
        } else if (kind == BtReconnectPort.RECONNECT_INDICATOR && n == 2 && (a[0] == null || a[0] instanceof ReconnectInfo)
                && a[1] instanceof Integer) {
            ReconnectInfo ri = (ReconnectInfo) a[0];
            if (ri == null) {
                b.append("none");
            } else {
                b.append(ri.reconnectIndicator).append(" devices=[");
                String[] names = ri.deviceNameList;
                int[] svc = ri.serviceTypeList;
                int m = names == null ? 0 : names.length;
                for (int i = 0; i < m && i < 8; i++) {
                    if (i > 0) b.append(", ");
                    b.append(name(names[i]));
                    if (svc != null && i < svc.length) b.append(" svc=0x").append(Integer.toHexString(svc[i]));
                }
                if (m > 8) b.append(", +").append(m - 8);
                b.append(']');
            }
            b.append(" validity=").append(((Integer) a[1]).intValue());
        } else if (kind == BtReconnectPort.PRIO_UPDATE && n == 3 && a[0] instanceof Boolean && str(a[1]) && a[2] instanceof Integer) {
            on[0] = ((Boolean) a[0]).booleanValue();
            addr[0] = (String) a[1];
            int v = ((Integer) a[2]).intValue();
            if (on.length > 1) on[1] = v == VALID;
            b.append(on[0] ? "on " : "off ").append(addr[0] == null ? "none" : maskRaw(addr[0])).append(" validity=").append(v);
        } else if (kind == BtReconnectPort.PRIO_RESPONSE && n == 1 && a[0] instanceof Integer) {
            b.append("result=").append(((Integer) a[0]).intValue());
        } else if (kind == BtReconnectPort.CONNECT_RESPONSE && n == 5 && str(a[0]) && str(a[1]) && a[2] instanceof Integer
                && a[3] instanceof Integer && a[4] instanceof Integer) {
            addr[0] = (String) a[0];
            b.append(maskRaw(addr[0])).append(" svc=0x").append(Integer.toHexString(((Integer) a[2]).intValue())).append(" role=")
                    .append(((Integer) a[3]).intValue()).append(" result=").append(((Integer) a[4]).intValue());
        } else if (kind == BtReconnectPort.DISCONNECT_RESPONSE && n == 3 && str(a[0]) && a[1] instanceof Integer
                && a[2] instanceof Integer) {
            addr[0] = (String) a[0];
            b.append(maskRaw(addr[0])).append(" svc=0x").append(Integer.toHexString(((Integer) a[1]).intValue())).append(" result=")
                    .append(((Integer) a[2]).intValue());
        } else {
            b.append("unexpected arguments (").append(n).append(')');
        }
        return b.toString();
    }

    private static boolean str(Object o) {
        return o == null || o instanceof String;
    }

    /** "AA:BB:..:..:..:FF" for an address, "none" for null, else the form's length only. */
    static String maskRaw(String raw) {
        if (raw == null) return "none";
        return BtDeleteWatch.maskRaw(raw);
    }

    /** Printable, at most MAX_NAME, quoted. */
    static String name(String s) {
        if (s == null) return "-";
        StringBuffer b = new StringBuffer("'");
        for (int i = 0; i < s.length() && b.length() <= MAX_NAME; i++) {
            char c = s.charAt(i);
            if (c < 0x20 || c == 0x7f || c == '\'') continue;
            b.append(c);
        }
        return b.append('\'').toString();
    }

    // ---- poll thread -----------------------------------------------------------------------------------------

    /** One poll. held: the session WlState holds; live: our SI state is CONNECTED with it. Never throws. */
    void poll(Session held, boolean live, long now) {
        if (dead) return;
        try {
            step(held, live, now);
        } catch (Throwable t) {
            boolean wasOff = traceOff;
            switchOff("fault ".concat(String.valueOf(t)));
            if (wasOff) log("OFF for this start: fault ".concat(String.valueOf(t)));
        }
    }

    private void step(Session s, boolean live, long now) throws Exception {
        String fault;
        int n;
        int lost;
        synchronized (lock) {
            fault = faultRequest;
            faultRequest = null;
            n = qn;
            for (int i = 0; i < n; i++) {
                dKind[i] = qKind[i];
                dText[i] = qText[i];
                dAddr[i] = qAddr[i];
                dOn[i] = qOn[i];
                dValid[i] = qValid[i];
                qText[i] = null;
                qAddr[i] = null;
            }
            qn = 0;
            lost = dropped;
            dropped = 0;
        }
        if (fault != null) traceSwitchOff(fault);
        if (!traceOff && files.exists(files.switchPath(TRACE_SWITCH))) traceSwitchOff("switch ".concat(TRACE_SWITCH));
        if (live && s != null && s.address != null) lastPhone = s.address;
        for (int i = 0; i < n; i++) {
            if (dKind[i] == BtReconnectPort.PRIO_UPDATE && dValid[i]) {
                prioKnown = true;
                prioKnownOn = dOn[i] && dAddr[i] != null && dAddr[i].trim().length() > 0;
                prioKnownAddr = prioKnownOn ? dAddr[i] : null;
            }
            event(dText[i].concat(mark(dAddr[i])));
            dText[i] = null;
            dAddr[i] = null;
        }
        if (lost > 0) event(new StringBuffer("queue full: ").append(lost).append(" events lost").toString());

        boolean up = moduleUp(now);
        if (!traceOff && !subscribed && up && now >= nextSubscribe) subscribe(now);
        prio(s, live, up, now);
    }

    /** The phone module has been up for upDelayMs (as WlRuntime's trusted reads). */
    private boolean moduleUp(long now) throws Exception {
        if (bt == null) return false;
        if (upAt < 0L || now < upAt) {
            boolean r = false;
            try {
                r = bt.ready();
            } catch (Exception e) {
                // not up
            }
            upAt = r ? now : -1L;
        }
        return upAt >= 0L && now - upAt >= upDelayMs;
    }

    private void subscribe(long now) {
        try {
            if (port.subscribe()) {
                subscribed = true;
                attrWaitEnd = now + attrWaitMs;
                log("subscribed reconnect indicator (10) and priorised device (17)");
            } else {
                nextSubscribe = now + SUBSCRIBE_RETRY_MS;
            }
        } catch (Throwable t) {
            subscribed = true;   // not tried again this start; the trace goes on without the two attributes
            attrWaitEnd = now;
            log("subscribe failed: ".concat(String.valueOf(t)).concat(": trace goes on without attributes 10 and 17"));
        }
    }

    private void prio(Session s, boolean live, boolean up, long now) throws Exception {
        if (prioDead) return;
        if (bt == null) {
            if (!loggedNoBt) log("priorised device: no phone module access: off");
            loggedNoBt = true;
            return;
        }
        if (files.exists(files.switchPath(PRIO_SWITCH))) {
            if (!prioOffSeen) log("priorised device: switch ".concat(PRIO_SWITCH).concat(": not set by wl")
                    .concat(prioKnown ? "" : " (cleared only once the attribute names one)"));
            prioOffSeen = true;
            if (prioKnownOn && !released && up && !dead && setPriorized(false, prioKnownAddr)) {
                released = true;
                log("priorised device: asked the stack to clear ".concat(maskRaw(prioKnownAddr)).concat(" (switch ")
                        .concat(PRIO_SWITCH).concat(")"));
            }
            return;
        }
        if (prioOffSeen) {
            prioOffSeen = false;
            log("priorised device: switch ".concat(PRIO_SWITCH).concat(" removed"));
        }
        if (!live || s == null || !s.up) {
            sessionId = null;
            return;
        }
        if (!s.id.equals(sessionId)) {
            sessionId = s.id;
            nextCheck = now + SETTLE_MS;
            sessionDone = false;
            loggedMiss = loggedRead = false;
        }
        if (sessionDone || now < nextCheck || !up) return;
        // with the trace on, attribute 17 says whether the phone is already named: wait for it (or ATTR_WAIT_MS)
        if (!traceOff && !prioKnown && (attrWaitEnd < 0L || now < attrWaitEnd)) return;
        nextCheck = now + CHECK_MS;
        String ph = "phone#".concat(HfpDrop.hash(s.address));
        if (prioRequests >= MAX_PRIO_PER_START) {
            sessionDone = true;
            log("priorised device: request limit of this start reached: ".concat(ph).concat(" not named"));
            return;
        }
        String[][] list;
        try {
            list = bt.trusted();
        } catch (Exception e) {
            if (!loggedRead) log("priorised device: trusted devices not readable now (".concat(String.valueOf(e)).concat("): retried"));
            loggedRead = true;
            return;
        }
        if (list == null) return;
        String rev = HfpDrop.reversed(s.address);
        int matches = 0;
        String raw = null;
        for (int i = 0; i < list.length; i++) {
            String[] d = list[i];
            if (d == null || d.length < 1 || d[0] == null) continue;
            String nn = Session.normalizeAddress(d[0]);
            if (nn == null || !(nn.equals(s.address) || nn.equals(rev))) continue;
            matches++;
            raw = d[0];
        }
        if (matches > 1) {
            sessionDone = true;
            log(new StringBuffer("priorised device: session ").append(ph).append(" matches ").append(matches)
                    .append(" trusted devices (byte order ambiguous): not named").toString());
            return;
        }
        if (matches == 0) {
            if (!loggedMiss) log(new StringBuffer("priorised device: session ").append(ph).append(" not among the ")
                    .append(list.length).append(" trusted devices: watching").toString());
            loggedMiss = true;
            return;
        }
        if (prioKnown && prioKnownOn && same(prioKnownAddr, raw)) {
            sessionDone = true;
            log("priorised device: ".concat(ph).concat(" already named"));
            return;
        }
        if (raw.equalsIgnoreCase(prioSent)) {
            sessionDone = true;
            return;
        }
        if (dead || !setPriorized(true, raw)) return;   // the phone module went away or failed: next check
        prioSent = raw;
        prioRequests++;
        sessionDone = true;
        log("priorised device: asked the stack to reconnect ".concat(ph).concat(" first (requestSetPriorizedDeviceReconnect)"));
    }

    /** port.setPriorized; an exception is counted (false), MAX_PRIO_FAILURES of them switch part B off for the start. */
    private boolean setPriorized(boolean on, String raw) {
        try {
            return port.setPriorized(on, raw);
        } catch (Throwable t) {
            prioFailures++;
            log("priorised device: request failed (".concat(String.valueOf(t)).concat(")"));
            if (prioFailures >= MAX_PRIO_FAILURES) {
                prioDead = true;
                log("priorised device: OFF for this start after ".concat(String.valueOf(prioFailures)).concat(" failures (the trace goes on)"));
            }
            return false;
        }
    }

    /** Same address in either byte order. */
    static boolean same(String a, String b) {
        String x = Session.normalizeAddress(a), y = Session.normalizeAddress(b);
        return x != null && y != null && (x.equals(y) || x.equals(HfpDrop.reversed(y)));
    }

    /** " [session phone]" when the address is the last wireless session's phone (either byte order). */
    private String mark(String raw) {
        if (raw == null || lastPhone == null) return "";
        String nn = Session.normalizeAddress(raw);
        if (nn == null) return "";
        return nn.equals(lastPhone) || nn.equals(HfpDrop.reversed(lastPhone)) ? " [session phone]" : "";
    }

    private void event(String text) {
        if (logged < LOG_EVENTS) {
            logged++;
            log(text);
            return;
        }
        if (suppressed++ == 0) log("further events not logged this start (limit ".concat(String.valueOf(LOG_EVENTS)).concat(")"));
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | btrc ").append(text)
                    .toString());
        } catch (Throwable t) {
            // never
        }
    }

    // ---- test access -----------------------------------------------------------------------------------------

    boolean traceIsOff() {
        return traceOff;
    }

    boolean isDead() {
        return dead;
    }

    boolean prioIsOff() {
        return prioDead;
    }
}

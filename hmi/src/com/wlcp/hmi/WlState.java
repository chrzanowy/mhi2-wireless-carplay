/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * The virtual-device state machine, without any factory type and without I/O (host-tested as it is).
 *
 * Inputs: the session snapshot from our daemons (or null), the HMI asking connect/disconnect for our device id, another
 * (native) device becoming active, and the clock. Outputs are collected in {@link Out} and executed by {@link WlRuntime}
 * outside every lock: publish the device list again, report connection states (in order), send a request to the daemons.
 *
 * States: NONE (no session) -> OFFERED (device listed) -> CONNECTING (HMI asked, request sent) -> STARTED -> CONNECTED;
 * ENDED (the user disconnected this session id: device hidden until the daemons offer a new session id or the session
 * file goes away). STARTED is reported to the HMI and immediately followed by CONNECTED, in the order the working
 * implementation uses (open point for the car).
 *
 * Not thread-safe: WlRuntime calls it under its lock.
 */
public final class WlState {
    public static final int NONE = 0;
    public static final int OFFERED = 1;
    public static final int CONNECTING = 2;
    public static final int STARTED = 3;
    public static final int CONNECTED = 4;
    public static final int ENDED = 5;

    /** org.dsi.ifc.smartphoneintegration.Constants CONNECTIONSTATE_* (MU1161). */
    public static final int DSI_DISCONNECTED = 0;
    public static final int DSI_CONNECTED = 1;
    public static final int DSI_STARTED = 2;
    public static final int DSI_FAILED_TIMEOUT = 8;

    public static final long CONNECT_TIMEOUT_MS = 30000L;

    static final String[] NAMES = {"NONE", "OFFERED", "CONNECTING", "STARTED", "CONNECTED", "ENDED"};

    /** Actions of one step, in order. */
    public static final class Out {
        public boolean publish;
        public final int[] reports = new int[8];
        public int reportCount;
        public String request;          // "connect" / "disconnect" / null
        public String requestSession;   // session id the request is about

        void report(int dsiState) {
            if (reportCount < reports.length) reports[reportCount++] = dsiState;
        }

        public void clear() {
            publish = false;
            reportCount = 0;
            request = null;
            requestSession = null;
        }
    }

    private int state = NONE;
    private Session session;            // current valid snapshot or null
    private String endedSession;        // session id the user ended (ENDED)
    private boolean otherActive;
    private boolean lastVisible;
    private String lastName = "";
    private String lastAddress = "";
    private long connectingSince;

    public int state() {
        return state;
    }

    public static String name(int s) {
        return s >= 0 && s < NAMES.length ? NAMES[s] : "?";
    }

    public Session session() {
        return session;
    }

    /** Our device is in the list the HMI sees. */
    public boolean visible() {
        return session != null && !otherActive && state >= OFFERED && state <= CONNECTED;
    }

    /** A new snapshot (null: no session, stale, or the kill switch). */
    public void onSession(Session s, long now, Out out) {
        Session old = session;
        session = s;
        if (s == null) {
            endedSession = null;
            if (state == STARTED || state == CONNECTED || state == CONNECTING) out.report(DSI_DISCONNECTED);
            state = NONE;
        } else if (state == ENDED) {
            if (!s.id.equals(endedSession)) {   // the daemons offer a new session: start over
                endedSession = null;
                state = NONE;
            }
        } else if (old != null && !old.id.equals(s.id) && state != NONE) {
            // a different session id behind our back: end the old one cleanly first
            if (state == STARTED || state == CONNECTED || state == CONNECTING) out.report(DSI_DISCONNECTED);
            state = NONE;
        }
        if (s != null) {
            if (state == NONE) state = OFFERED;
            if (s.up && !otherActive && (state == OFFERED || state == CONNECTING)) {
                state = STARTED;
                out.report(DSI_STARTED);
                state = CONNECTED;
                out.report(DSI_CONNECTED);
            } else if (!s.up && (state == STARTED || state == CONNECTED)) {
                // receiver session ended, phone still offered: the device stays in the list
                out.report(DSI_DISCONNECTED);
                state = OFFERED;
            }
        }
        checkPublish(out);
    }

    /** HMI called connectDevice(our id, method). Always swallowed by the caller. */
    public void onHmiConnect(long now, Out out) {
        if (session == null || otherActive || state != OFFERED) return;   // stale id or already on the way: ignore
        state = CONNECTING;
        connectingSince = now;
        out.request = "connect";
        out.requestSession = session.id;
        if (session.up) onSession(session, now, out);
    }

    /** HMI called disconnectDevice(our id). Always swallowed by the caller. */
    public void onHmiDisconnect(long now, Out out) {
        if (session == null) return;
        if (state == CONNECTING || state == STARTED || state == CONNECTED) out.report(DSI_DISCONNECTED);
        if (state != ENDED) {
            out.request = "disconnect";
            out.requestSession = session.id;
        }
        endedSession = session.id;
        state = ENDED;
        checkPublish(out);
    }

    /** A native device reported CONNECTED/STARTED (true) or went away (false): the wired path wins. */
    public void onOtherActive(boolean active, long now, Out out) {
        if (active == otherActive) return;
        otherActive = active;
        if (active && session != null && (state == CONNECTING || state == STARTED || state == CONNECTED)) {
            out.report(DSI_DISCONNECTED);
            out.request = "disconnect";
            out.requestSession = session.id;
            state = OFFERED;
        }
        checkPublish(out);
    }

    public void onTick(long now, Out out) {
        if (state == CONNECTING && (now - connectingSince > CONNECT_TIMEOUT_MS || now < connectingSince)) {
            out.report(DSI_FAILED_TIMEOUT);
            state = OFFERED;
        }
        checkPublish(out);
    }

    public boolean otherActive() {
        return otherActive;
    }

    private void checkPublish(Out out) {
        boolean v = visible();
        String n = v ? session.name : "";
        String a = v ? session.address : "";
        if (v != lastVisible || !n.equals(lastName) || !a.equals(lastAddress)) {
            out.publish = true;
            lastVisible = v;
            lastName = n;
            lastAddress = a;
        }
    }
}

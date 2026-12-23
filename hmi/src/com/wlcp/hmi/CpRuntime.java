/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.Resource;
import org.dsi.ifc.carplay.ResourceRequest;

/**
 * Phase 2 of package wl (DESIGN.md "Phase 2"): the stand-in DSICarplay of route B, the audio grant exchange with
 * airplayd and the hotspot switch. Driven by WlRuntime's poll thread (beforeSi / afterSi / detached / shutdown); every
 * factory call and every datagram to airplayd happens there. The stand-in (ASL thread) and the audio receive thread only
 * queue under this object's lock and wake the poll thread.
 *
 * Fail-safe: nothing is registered unless the session file says route=b; the stand-in is withdrawn when a native
 * DSICarplay appears (the wire wins), when the session ends, and on the kill switch; the hotspot is only ever switched
 * on (never off). A Throwable of our own code switches phase 2 off for this start (phase 1 goes on); a failing factory
 * call is logged.
 */
final class CpRuntime implements MusicPause.Audio, Runnable {
    public static final int CTL_PORT = 57344;
    public static final int AUDIO_PORT = 57345;
    static final int QUEUE_MAX = 80;
    /** Queue slots only mode requests may use (note + request each; RELEASE_RESERVE of them may also take releases, so
     *  at least 5 requests always fit): a flood of touch moves never drops a requestModeChange, whose missing answer would
     *  block the HMI's DSI queue until its timeout. */
    static final int MODE_RESERVE = 16;
    static final long AUDIO_TIMEOUT_MS = 5000L;
    /** Main audio wanted but not granted (the HMI answered otherwise, or not within AUDIO_TIMEOUT_MS): asked again this long
     *  after the last request, doubling up to AUDIO_REASK_MAX_MS; at once when a new stream of that kind starts (issue #11
     *  tester 2026-12-16: music silent after a voice message, nothing asked again because the kind stayed "media"). */
    static final long AUDIO_REASK_MS = 5000L;
    static final long AUDIO_REASK_MAX_MS = 60000L;
    static final long AUDIO_NEWSTREAM_GAP_MS = 2000L;
    static final long HOTSPOT_PERIOD_MS = 2000L;
    static final long HOTSPOT_SETTLE_MS = 20000L;
    static final int HOTSPOT_MAX_TOGGLES = 2;
    /** How long a screen request or a requestUI waits for the phone's answer (the session file's screen= changing) before
     *  the phone's screen owner is reported to the HMI anyway (updateMode, also when unchanged: what the factory DSICarplay
     *  does on every modesChanged). */
    static final long ECHO_MS = 2500L; /* review 2026-11-28: 1 s could take a slow phone answer for a refusal */
    /** A showui after the HMI gave the screen back (the phone kept it at the car) is sent at most this often per
     *  SHOWUI_WINDOW_MS (an untake loop of the HMI must not bounce for ever). */
    static final int SHOWUI_MAX = 3;
    static final long SHOWUI_WINDOW_MS = 60000L;
    /** The car's day/night (CpPort.dayNight) is read this often, also without a session, and sent to airplayd as
     *  "night 0|1" on a change and again every DAYNIGHT_RESEND_MS (a restarted airplayd learns it again): airplayd keeps it
     *  for the next /info, which the phone reads before the HMI's startService (car test 2026-12-13: the phone started in
     *  day mode at night because "night 1" came only after startService). */
    static final long DAYNIGHT_PERIOD_MS = 1000L;
    static final long DAYNIGHT_RESEND_MS = 30000L;
    static final int DAYNIGHT_MAX_FAILURES = 3;
    /** After DAYNIGHT_MAX_FAILURES failed reads in a row the day/night read pauses this long (review M4: it used to stop
     *  for the whole start), then tries again. */
    static final long DAYNIGHT_BACKOFF_MS = 30000L;
    /** airplayd repeats its wants every hmi_refresh_ms (2 s) while any is on: no datagram for this long while a want is
     *  on = airplayd is gone without its "off" (review M2), the wants are cleared. */
    static final long WANT_EXPIRE_MS = 16000L;   // supervisor 2026-12-17: 3 x the longest hmi_refresh_ms (5 s)
    /** A failed bind of the audio port is tried again this often while the stand-in is registered (review L4). */
    static final long RX_RETRY_MS = 10000L;
    /** A duck with no unduck for this long is undone by wl itself (DESIGN.md "Ducking"): the car's audio must never stay
     *  lowered because a datagram was lost or airplayd went away. A repeated duck while ducked restarts the timer. */
    static final long DUCK_SAFETY_MS = 20000L;
    static final int DUCK_MAX_MS = 60000;
    /** Queue slots a release (touch up, knob up, siri up) may still use when the rest is full (review M5); the last
     *  MODE_RESERVE - RELEASE_RESERVE stay for mode requests. */
    static final int RELEASE_RESERVE = 6;
    static final int ECHO_NONE = 0, ECHO_UI = 1, ECHO_TAKE = 2, ECHO_BORROW = 3, ECHO_GIVE = 4, ECHO_SHOWUI = 5;

    /** Audio kinds on the wire, indexed by DSICarplay AUDIOTYPE_* (0 none, 1 alert, 2 media, 3 telephony, 4 speech). */
    static final String[] KIND = {"none", "alert", "media", "phone", "speech"};
    /** Which want wins when several are on (the factory has one main audio type at a time). */
    static final int[] PRIORITY = {3, 4, 1, 2};

    private final CpPort port;
    private final WlFiles files;
    private final int ctlPort;
    private final int audioPort;
    private final Object lock = new Object();
    private WlRuntime waker;

    // ---- under lock: written by the ASL thread (stand-in) and the audio receive thread ----
    /** The stand-in's calls in arrival order: a String (command, "#" note) or {ResourceRequest[], reason} (mode request). */
    private final Object[] queue = new Object[QUEUE_MAX];
    private int queued;
    private int dropped;
    private DSIListener listener;
    private boolean started;
    private boolean startNew;
    private int startW, startH;
    private int audioAnswer = -1;
    private int wantMask;
    private String wantSeq = "0";
    private boolean wantEvent;
    /** the kind of the last "want KIND on" not yet handled (0 none): a new stream of that kind */
    private int wantOnKind;
    /** datagrams of airplayd on the audio port so far (review M2: the poll thread sees whether any came) */
    private int rxCount;
    private String faultReason;
    /** a switch-off asked from another thread (review L5), done by the poll thread */
    private String shutdownReason;
    /** the last duck datagram not yet handled: 0 none, 1 duck, 2 unduck (the newest wins), its durationMs and volume */
    private int duckReq;
    private int duckReqMs;
    private double duckReqVol;

    // ---- poll thread only ----
    private boolean off;
    private StandIn standIn;
    private Object reg;
    private boolean nativeLogged;
    private String lastModeKey;
    private int echoKind;
    private String echoScreen = "?";
    private String echoReason = "";
    private long echoSince;
    private final long[] showuis = new long[SHOWUI_MAX];
    private int showuiNext;
    /** The HMI holds the screen: it took or borrowed it and has not given it back (untake, unborrow) nor asked for CarPlay
     *  (requestUI). Meanwhile wl never reports the screen at the device (user decision 2026-11-28: wl never takes the
     *  screen from the car; it only brings CarPlay back once the car ended its own use). */
    private boolean hmiHolds;
    /** The HMI took or borrowed main audio and has not given it back (review H2): meanwhile the HMI is told main audio is
     *  at the car, as it set itself, and no audio request is repeated; its unborrow / untake then reaches the phone. */
    private boolean hmiAudioHolds;
    /** The hold came from a take (the stock HMI never sends an audio untake: supervisor 2026-12-17), the phone's audio=
     *  when it was asked, when, and whether the phone said audio=car since. A take holds until the phone answers (its
     *  audio= changes) or ECHO_MS; any hold ends when the phone takes main audio back (car, then phone). */
    private boolean holdTake;
    private String holdFrom;
    private long holdAt;
    private boolean holdSawCar;
    /** The phone's modes said audio=phone since the current wants came on: until then the HMI is told main audio is at the
     *  device (it only asks for a source then), afterwards the phone's own answer (review H2). */
    private boolean audioSeenPhone;
    /** The owners last reported to the HMI (updateMode / responseModeChange), -1 none yet (review M1: a resource is never
     *  left out once reported; the HMI reads a missing one as owner 0). */
    private int repScreen = -1, repAudio = -1;
    private boolean heldLogged;
    private int rxSeen;
    private long rxSeenAt;
    private long rxRetryAt;
    private boolean rxFailLogged;
    private long dnPauseUntil = -1L;
    /** review L6: the last failure logged per factory call (logged again only when it changes): 0 updateMode,
     *  1 updateMainAudioType, 2 duckAudio */
    private final String[] failLogged = new String[3];
    /** poll thread: duckAudio went to the HMI and no unduckAudio since; when (the safety timer) and its durationMs */
    private boolean ducked;
    private long duckAt;
    private int duckMs;
    private int sentType;
    private int granted;
    private boolean audioPending;
    private long audioSince;
    private long reaskMs = AUDIO_REASK_MS;
    private boolean lastPhoneOwns;
    /** poll thread: a new stream of this kind still to be asked for (kept until the gap and any open request allow it) */
    private int pendingNew;
    /** poll thread: main audio came back to the phone without a grant: ask at once when possible */
    private boolean ownBackPending;
    /** poll thread: the grant held when the open request went out (a repeated request that gets no answer keeps it) */
    private int grantBeforeAsk;
    private boolean hsWant;
    private boolean hsDone;
    private boolean hsBroken;
    private int hsToggles;
    private int hsOffCount;
    private long hsLastCheck = -1L;
    private long hsToggledAt = -1L;
    private boolean dnRead;
    private long dnReadAt;
    private int dnSent = -1;
    private long dnSentAt;
    private int dnHmi = -1;              // the HMI's own night (startService / requestNightMode) of this session: logged; sent
                                         // only while the car's sensor is unknown (see dayNight)
    private int dnSensor = -1;           // the car's DisplayDayNightDesign (CpPort.dayNight) last read, -1 unknown
    private int dnHmiLogged = -1;
    private int dnFailures;
    private boolean dnOff;
    private String hsLast = "";
    private DatagramSocket tx;
    private int sendErrors;
    /** poll thread: the user's touches, knob, siri and button commands so far (MusicPause) */
    private int inputs;

    // ---- audio receive thread ----
    private DatagramSocket rx;
    private Thread rxThread;
    private volatile boolean closed;

    CpRuntime(CpPort port, WlFiles files, int ctlPort, int audioPort) {
        this.port = port;
        this.files = files;
        this.ctlPort = ctlPort;
        this.audioPort = audioPort;
    }

    void setWaker(WlRuntime w) {
        waker = w;
    }

    // ---- from the stand-in (ASL thread): queue only ---------------------------------------------------------------

    /** Queues one command; false when it was dropped (queue full). A touch move replaces a touch move queued last (only
     *  the newest position matters); a release (touch up, knob up, siri up) is never dropped while there is room in its
     *  reserve, and replaces a touch move queued last when not (review M5). */
    boolean hmiCommand(String line) {
        boolean ok = true;
        boolean move = line.startsWith("touch move ");
        boolean release = line.startsWith("touch up") || line.equals("knob up") || line.equals("siri up");
        synchronized (lock) {
            Object last = queued > 0 ? queue[queued - 1] : null;
            boolean lastMove = last instanceof String && ((String) last).startsWith("touch move ");
            if (move && lastMove) queue[queued - 1] = line;
            else if (queued < QUEUE_MAX - MODE_RESERVE) queue[queued++] = line;
            else if (release && lastMove && line.startsWith("touch up")) queue[queued - 1] = line;
            else if (release && queued < QUEUE_MAX - MODE_RESERVE + RELEASE_RESERVE) queue[queued++] = line;
            else {
                dropped++;
                ok = false;
            }
        }
        wake();
        return ok;
    }

    void hmiNote(String line) {
        hmiCommand("#".concat(line));
    }

    void hmiStarted(int w, int h) {
        synchronized (lock) {
            started = true;
            startNew = true;
            startW = w;
            startH = h;
        }
        wake();
    }

    /** requestUI / requestUI2: "showui [URL]"; the poll thread then reports the phone's screen again once the phone answered
     *  (the HMI waits for updateMode with the screen at the device). */
    void hmiRequestUi(String showui) {
        hmiCommand(showui);
    }

    /** requestModeChange: queued behind the calls before it (the HMI's order reaches the phone unchanged). */
    void hmiModeChange(ResourceRequest[] resources, AppStateRequest[] appStates, String reason) {
        String note = new StringBuffer("#requestModeChange(").append(resources == null ? 0 : resources.length).append(" resources, ")
                .append(appStates == null ? 0 : appStates.length).append(" app states, ").append(String.valueOf(reason))
                .append(')').toString();
        synchronized (lock) {
            if (queued + 2 <= QUEUE_MAX) {
                queue[queued++] = note;
                queue[queued++] = new Object[] {resources == null ? new ResourceRequest[0] : resources, reason == null ? "" : reason};
            } else {
                dropped++;
            }
        }
        wake();
    }

    void hmiAudioAnswer(int type) {
        synchronized (lock) {
            audioAnswer = type < 0 || type >= KIND.length ? 0 : type;
        }
        wakeFull();
    }

    void hmiListener(DSIListener l) {
        synchronized (lock) {
            listener = l;
        }
    }

    /** A Throwable of our own code on any thread: phase 2 off for this start (the poll thread withdraws). */
    void fault(String where, Throwable t) {
        try {
            synchronized (lock) {
                if (faultReason == null) faultReason = "fault in ".concat(where).concat(": ").concat(String.valueOf(t));
            }
            wake();
        } catch (Throwable ignored) {
            // nothing may reach the HMI
        }
    }

    private void wake() {
        WlRuntime w = waker;
        if (w != null) w.wakeFast();
    }

    /** An audio answer or want: the full step now (audio() runs there, not in the fast drain). */
    private void wakeFull() {
        WlRuntime w = waker;
        if (w != null) w.wake();
    }

    // ---- poll thread -----------------------------------------------------------------------------------------------

    /** Before the SI reports of this poll: register the stand-in when route B starts (the CarPlay target finds the
     *  service before SI says CONNECTED). */
    void beforeSi(Session s, long now) {
        try {
            checkFault();
            if (off || reg != null || s == null || !s.routeB()) return;
            boolean nat;
            try {
                nat = port.nativePresent(null);
            } catch (Throwable t) {
                log("native DSICarplay lookup failed: ".concat(String.valueOf(t)));
                return;
            }
            if (nat) {
                if (!nativeLogged) log("route b: a native DSICarplay is registered, no stand-in (the wire wins)");
                nativeLogged = true;
                return;
            }
            register(now);
        } catch (Throwable t) {
            selfFault("beforeSi", t);
        }
    }

    /** After the SI reports: withdraw when needed, then the stand-in's queue, modes, audio and the hotspot. */
    void afterSi(Session s, boolean hotspotWant, long now) {
        try {
            lastNow = now;
            checkFault();
            if (off) return;
            dayNight(now);
            expireWants(now);
            trackAudio(s, now);
            boolean want = s != null && s.routeB();
            if (reg != null) {
                boolean nat = false;
                try {
                    nat = port.nativePresent(reg);
                } catch (Throwable t) {
                    log("native DSICarplay lookup failed: ".concat(String.valueOf(t)));
                }
                if (nat) {
                    nativeLogged = true;
                    withdraw(true, "a native DSICarplay appeared (the wire wins)", s, now);
                } else if (!want) {
                    withdraw(false, s == null ? "no session" : "route is not b", s, now);
                }
            } else if (want && nativeLogged) {
                try {
                    if (!port.nativePresent(null)) {
                        nativeLogged = false;
                        log("native DSICarplay gone");
                    }
                } catch (Throwable t) {
                    // logged at the next registration attempt
                }
            }
            drain(s, now);
            if (reg != null) {
                if (rx == null && !closed && audioPort > 0 && (now - rxRetryAt >= RX_RETRY_MS || now < rxRetryAt)) {
                    rxRetryAt = now;
                    startRx();
                }
                modes(s, now);
                oemUi(s, now);
                audio(s, now);
                duck(now);
            } else {
                audioIdle();
            }
            hotspot(hotspotWant, now);
        } catch (Throwable t) {
            selfFault("afterSi", t);
        }
    }

    /** Poll thread, woken by the stand-in between polls (review H1): only the queue (touch, keys, mode requests) and a
     *  requested switch-off; everything else waits for the next full poll. s: the last valid session (may be null). */
    void fast(Session s, long now) {
        try {
            lastNow = now;
            checkFault();
            if (off) return;
            drain(s, now);
        } catch (Throwable t) {
            selfFault("fast", t);
        }
    }

    /** The SI service is gone (WlRuntime detached): withdraw, keep the rest. */
    void detached(long now) {
        try {
            if (reg != null) withdraw(false, "SI service gone", null, now);
        } catch (Throwable t) {
            selfFault("detached", t);
        }
    }

    /** From another thread (review L5): the poll thread switches phase 2 off at its next poll, or before it ends. */
    void requestShutdown(String reason) {
        synchronized (lock) {
            if (shutdownReason == null) shutdownReason = reason == null ? "off" : reason;
        }
        wake();
    }

    /** Poll thread, as it ends: a requested switch-off. */
    void finishShutdown() {
        String r;
        synchronized (lock) {
            r = shutdownReason;
            shutdownReason = null;
        }
        if (r != null && !off) shutdown(r);
    }

    /** Kill switch, fault of wl, or phase 2 fault: off for this start. Poll thread (or no poll thread). */
    void shutdown(String reason) {
        try {
            off = true;
            if (reg != null) withdraw(false, "off: ".concat(reason), null, lastNow);
        } catch (Throwable t) {
            log("off: withdrawal failed: ".concat(String.valueOf(t)));
        }
        closed = true;
        DatagramSocket r = rx;
        if (r != null) r.close();
        if (tx != null) tx.close();
        tx = null;
    }

    private long lastNow;

    /** review M2: wants on but no datagram from airplayd for WANT_EXPIRE_MS: cleared. */
    private void expireWants(long now) {
        int mask, count;
        synchronized (lock) {
            mask = wantMask;
            count = rxCount;
        }
        if (count != rxSeen) {
            rxSeen = count;
            rxSeenAt = now;
            return;
        }
        if (mask == 0 || (now - rxSeenAt < WANT_EXPIRE_MS && now >= rxSeenAt)) return;
        synchronized (lock) {
            if (rxCount != count) return;
            wantMask = 0;
            wantOnKind = 0;
        }
        log("audio wants cleared: no datagram from airplayd for ".concat(String.valueOf(WANT_EXPIRE_MS / 1000L))
                .concat(" s (airplayd gone without its off)"));
    }

    /** review H2: the phone's audio=phone seen since the current wants came on. */
    private void trackAudio(Session s, long now) {
        if (currentWants() == 0) audioSeenPhone = false;
        else if (s != null && "phone".equals(s.audio)) audioSeenPhone = true;
        if (!hmiAudioHolds || s == null) return;
        String a = s.audio;
        String why = null;
        if (holdSawCar && "phone".equals(a)) why = "the phone took main audio back";
        else if (holdTake && (a == null ? holdFrom != null : !a.equals(holdFrom))) why = "the phone answered the take";
        else if (holdTake && (now - holdAt >= ECHO_MS || now < holdAt)) why = "no answer to the take";
        if ("car".equals(a)) holdSawCar = true;
        if (why == null) return;
        hmiAudioHolds = false;
        audioSeenPhone = true;   // from now on the phone's own audio= (no device bridge)
        log("audio hold of the HMI ended: ".concat(why));
    }

    private void checkFault() {
        finishShutdown();
        String f;
        synchronized (lock) {
            f = faultReason;
        }
        if (f != null && !off) {
            log("phase 2 OFF: ".concat(f));
            shutdown(f);
        }
    }

    private void selfFault(String where, Throwable t) {
        log("phase 2 OFF: fault in ".concat(where).concat(": ").concat(String.valueOf(t)));
        shutdown("fault");
    }

    private void register(long now) throws Exception {
        StandIn si = new StandIn(this);
        synchronized (lock) {
            for (int i = 0; i < queued; i++) queue[i] = null;
            queued = 0;
            listener = null;
            started = false;
            startNew = false;
            audioAnswer = -1;
        }
        lastModeKey = null;
        echoKind = ECHO_NONE;
        for (int i = 0; i < SHOWUI_MAX; i++) showuis[i] = -1L;
        showuiNext = 0;
        hmiHolds = false;
        hmiAudioHolds = false;
        audioSeenPhone = false;
        repScreen = -1;
        repAudio = -1;
        heldLogged = false;
        sentType = 0;
        pendingNew = 0;
        ownBackPending = false;
        grantBeforeAsk = 0;
        granted = 0;
        audioPending = false;
        Object r;
        try {
            r = port.register(si);
        } catch (Throwable t) {
            log("stand-in DSICarplay not registered: ".concat(String.valueOf(t)));
            return;
        }
        standIn = si;
        reg = r;
        log("stand-in DSICarplay registered (route b)");
        startRx();
        boolean race = false;
        try {
            race = port.nativePresent(r);
        } catch (Throwable t) {
            log("native DSICarplay lookup failed: ".concat(String.valueOf(t)));
        }
        if (race) {
            nativeLogged = true;
            if (!withdraw(true, "a native DSICarplay was registered at the same time", null, now)) {
                try {
                    port.reannounceNative(null);
                    log("native DSICarplay announced to the DSI skeleton again");
                } catch (Throwable t) {
                    log("native DSICarplay not announced again: ".concat(String.valueOf(t)));
                }
            }
        }
    }

    /** true: the native DSICarplay was announced again here (a failed hidden withdrawal) */
    private boolean withdraw(boolean hide, String why, Session s, long now) {
        boolean again = false;
        StandIn si = standIn;
        Object r = reg;
        boolean wasStarted;
        if (si != null) si.deactivate();
        // review L1: the queue first (a requestModeChange in it gets its answer while the response listener still exists)
        try {
            drain(s, now);
        } catch (Throwable t) {
            log("withdrawal: queue not drained: ".concat(String.valueOf(t)));
        }
        standIn = null;
        reg = null;
        DSIListener l;
        synchronized (lock) {
            wasStarted = started;
            started = false;
            l = listener;
            listener = null;
            duckReq = 0;
        }
        // the listener path still exists: the car's audio must not stay lowered after the session
        if (ducked) unduck(l, duckMs, "stand-in withdrawn: ".concat(why));
        try {
            port.unregister(r, hide);
            log("stand-in DSICarplay withdrawn: ".concat(why).concat(hide ? " (hidden from the DSI skeleton)" : ""));
        } catch (Throwable t) {
            log("stand-in DSICarplay withdrawal failed (".concat(why).concat("): ").concat(String.valueOf(t)));
            if (hide) {
                // supervisor 2026-12-17: the hide may have failed and the unregister gone out unhidden: the skeleton
                // may have dropped the native service's slot
                again = true;
                try {
                    port.reannounceNative(null);
                    log("native DSICarplay announced to the DSI skeleton again");
                } catch (Throwable u) {
                    log("native DSICarplay not announced again: ".concat(String.valueOf(u)));
                }
            }
        }
        if (wasStarted) send("hmi stop");
        dnHmi = -1;
        dnHmiLogged = -1;
        if (granted != 0 || audioPending) {
            granted = 0;
            audioPending = false;
            sendGrant();
        }
        sentType = 0;
        pendingNew = 0;
        ownBackPending = false;
        grantBeforeAsk = 0;
        lastModeKey = null;
        echoKind = ECHO_NONE;
        hmiHolds = false;
        hmiAudioHolds = false;
        holdTake = false;
        holdSawCar = false;
        audioSeenPhone = false;
        repScreen = -1;
        repAudio = -1;
        heldLogged = false;
        synchronized (lock) {
            // review M2: no session, no streams: a want airplayd could not take back (it died) must not reach the next one
            wantMask = 0;
            wantOnKind = 0;
            wantEvent = false;
        }
        return again;
    }

    /** The stand-in's queue in arrival order: commands to airplayd, notes to the log, mode changes answered to the HMI. */
    private void drain(Session s, long now) {
        Object[] items;
        int n, lost, startedW = -1, startedH = -1;
        synchronized (lock) {
            n = queued;
            lost = dropped;
            items = new Object[n];
            System.arraycopy(queue, 0, items, 0, n);
            for (int i = 0; i < n; i++) queue[i] = null;
            queued = 0;
            dropped = 0;
            if (startNew) {
                startNew = false;
                startedW = startW;
                startedH = startH;
            }
        }
        if (lost > 0) log(new StringBuffer("stand-in queue full: ").append(lost).append(" calls dropped").toString());
        if (startedW >= 0) {
            log(new StringBuffer("HMI startService (").append(startedW).append('x').append(startedH).append(')').toString());
            send(new StringBuffer("hmi start ").append(startedW).append(' ').append(startedH).toString());
            lastModeKey = null;
        }
        for (int i = 0; i < n; i++) {
            if (items[i] instanceof String) {
                String line = (String) items[i];
                if (line.startsWith("#")) {
                    log("hmi ".concat(line.substring(1)));
                } else {
                    if (line.equals("night 0") || line.equals("night 1")) {
                        hmiNight(line.charAt(6) - '0', now);
                        continue;
                    }
                    if (userInput(line)) inputs++;
                    send(line);
                    if (line.startsWith("showui")) {
                        hmiHolds = false;   // the HMI itself asks for CarPlay
                        startEcho(ECHO_UI, s, now, "requestUI");
                    }
                }
            } else {
                Object[] mr = (Object[]) items[i];
                modeChange(s, (ResourceRequest[]) mr[0], (String) mr[1], now);
            }
        }
    }

    static boolean userInput(String line) {
        return line.startsWith("touch ") || line.startsWith("knob ") || line.startsWith("button ") || line.startsWith("siri ");
    }

    // ---- MusicPause.Audio (poll thread) ----

    public int inputs() {
        return inputs;
    }

    public void pause() {
        send("button pause");
    }

    /** The streams airplayd wants now (bit = AUDIOTYPE_*). */
    public int wants() {
        synchronized (lock) {
            return wantMask;
        }
    }

    /** The HMI's transfer priority as airplayd's 4th word (DSICarplay RESOURCETRANSFERPRIORITY_*); null: none. */
    static String priorityWord(int p) {
        return p == 1 ? "user" : p == 2 ? "nice" : null;
    }

    private void modeChange(Session s, ResourceRequest[] req, String reason, long now) {
        int screenOwner = s == null ? -1 : hmiScreen(s);
        int audioOwner = hmiAudio(s);
        boolean screenAsked = false;
        for (int i = 0; i < req.length; i++) {
            ResourceRequest r = req[i];
            if (r == null) continue;
            String res = r.resourceID == R_SCREEN ? "screen" : r.resourceID == R_AUDIO ? "audio" : null;
            String tt = r.transferType == 1 ? "take" : r.transferType == 2 ? "untake" : r.transferType == 3 ? "borrow"
                    : r.transferType == 4 ? "unborrow" : null;
            if (res == null || tt == null) {
                log(new StringBuffer("requestModeChange: resource ").append(r.resourceID).append(" transfer ")
                        .append(r.transferType).append(" not forwarded").toString());
                continue;
            }
            // The factory HMI asks with RESOURCETRANSFERPRIORITY_USER_INITIATED; airplayd's default for a take is niceToHave,
            // which the phone refused at every take of visit 4. Only the screen gets the HMI's priority (airplayd with
            // modereq=prio); the audio requests stay as before.
            String word = r.resourceID == R_SCREEN && s != null && s.modePrio && (r.transferType == 1 || r.transferType == 3)
                    ? priorityWord(r.transferPriority) : null;
            send("modes ".concat(res).concat(" ").concat(tt).concat(word == null ? "" : " ".concat(word)));
            int after = r.transferType == 1 || r.transferType == 3 ? MAINUNIT : DEVICE;
            if (r.resourceID == R_SCREEN) {
                screenOwner = after;
                hmiHolds = after == MAINUNIT;
                screenAsked = true;
                startEcho(r.transferType == 1 ? ECHO_TAKE : r.transferType == 3 ? ECHO_BORROW : ECHO_GIVE, s, now, reason);
            } else {
                audioOwner = after;
                hmiAudioHolds = after == MAINUNIT;
                holdTake = r.transferType == 1;
                holdFrom = s == null ? null : s.audio;
                holdAt = now;
                holdSawCar = false;
            }
        }
        try {
            if (screenOwner < 0) screenOwner = repScreen;
            if (audioOwner < 0) audioOwner = repAudio;
            port.responseModeChange(resources(screenOwner, audioOwner), appStates(s));
            if (screenOwner >= 0) repScreen = screenOwner;
            if (audioOwner >= 0) repAudio = audioOwner;
            // the HMI set its own screen source when it took or borrowed: no updateMode merely to repeat it (the screen
            // the HMI is told while it holds is the car's, hmiScreen); the echo reports the phone's answer. Only then
            // (review L2: after a give-back the phone's answer is reported at once, not after ECHO_MS)
            if (s != null && screenAsked && hmiHolds) lastModeKey = modeKey(hmiScreen(s), hmiAudio(s), s);
            log(new StringBuffer("responseModeChange(screen ").append(screenOwner).append(", audio ").append(audioOwner)
                    .append(", 1)").toString());
        } catch (Throwable t) {
            log("responseModeChange failed: ".concat(String.valueOf(t)));
        }
    }

    /** The phone's OEM icon (visit 5): airplayd counts its requestUI commands in oemui=. A tap calls the factory
     *  DSICarplayListener.oemAppSelected() (HMI event 6100007: App-Connect, as with a wired phone; user decision 2026-12-04,
     *  replacing the settings-page decision of 2026-11-26). requestPage (pmcp-ui Pages.request) stays for later, unused. The phone sends a burst per tap: one tap per OEM_UI_GAP_MS.
     *  The first value seen for a session is only remembered (no replay of an older tap). */
    static final long OEM_UI_GAP_MS = 2000;
    private String oemId;
    private int oemSeen;
    private long oemAt = -OEM_UI_GAP_MS;

    private void oemUi(Session s, long now) {
        boolean st;
        DSIListener l;
        synchronized (lock) {
            st = started;
            l = listener;
        }
        if (s == null) return;
        if (!s.id.equals(oemId)) {
            oemId = s.id;
            oemSeen = s.oemUi;
            return;
        }
        if (s.oemUi == oemSeen) return;
        oemSeen = s.oemUi;
        if (!st) {
            log("requestUI from the phone before the HMI started the service: not forwarded");
            return;
        }
        if (now - oemAt < OEM_UI_GAP_MS && now >= oemAt) return; // the rest of the burst of one tap
        oemAt = now;
        // user decision 2026-12-04 (in the car): the icon behaves as with a wired phone: the factory oemAppSelected() shows
        // App-Connect (HsmTarget, HMI event 6100007). The WL page stays reachable there; Pages.request is kept for later.
        try {
            port.oemAppSelected(l);
            log(new StringBuffer("OEM icon tapped (requestUI #").append(s.oemUi).append("): oemAppSelected, as with a cable")
                    .toString());
        } catch (Throwable t) {
            log("oemAppSelected failed: ".concat(String.valueOf(t)));
        }
        // car 2026-12-04: oemAppSelected alone changed nothing on the screen (the factory only notes event 6100007). As with
        // a cable, the phone has to give the screen back: ask it as the HMI does when it leaves the CarPlay canvas; the
        // phone's answer (screen car) goes to the HMI as updateMode and the HMI shows its own UI. Giving the screen to the
        // car on the user's tap, never taking it from the car.
        send(s.modePrio ? "modes screen take user" : "modes screen take");
        hmiHolds = true;
        startEcho(ECHO_TAKE, s, now, "OEM icon");
        log("OEM icon: screen handed back to the car (modes screen take)");
    }

    /** pmcp-ui's class for page requests; the host tests point it elsewhere. */
    String pagesClass = "com.pmcp.ui.ext.Pages";

    /**
     * Asks pmcp-ui to open the WL settings page: com.pmcp.ui.ext.Pages.request("wlcp"), callable from any thread (it only
     * records the request; pmcp-ui opens the page on the HMI thread). By reflection, looked up at every tap and nothing
     * kept: wl runs without pmcp-ui. 1 recorded, 0 refused (pmcp-ui off, page not attached), -1 no such class or method
     * (or it failed).
     */
    int requestPage() {
        try {
            Class c = Class.forName(pagesClass);
            java.lang.reflect.Method m = c.getMethod("request", new Class[] {"".getClass()});
            Object r = m.invoke(null, new Object[] {"wlcp"});
            return r instanceof Boolean && ((Boolean) r).booleanValue() ? 1 : 0;
        } catch (Throwable t) {
            return -1;
        }
    }

    private int currentWants() {
        synchronized (lock) {
            return wantMask;
        }
    }

    /** updateMode when the modes (or the audio wants) changed, after the HMI started the service; also, unchanged, once the
     *  phone answered a screen request or a requestUI (echo). */
    private void modes(Session s, long now) {
        boolean st;
        DSIListener l;
        synchronized (lock) {
            st = started;
            l = listener;
        }
        if (!st || s == null) return;
        String why = echo(s, now);
        int screen = hmiScreen(s), audio = hmiAudio(s);
        // review M1: a resource the phone has not told yet keeps the value reported last; with none reported yet no
        // updateMode at all (the HMI reads a missing resource as owner 0 and then misses the switch to CarPlay)
        if (screen < 0) screen = repScreen;
        if (audio < 0) audio = repAudio;
        if (screen < 0 || audio < 0) {
            if (!heldLogged) log("updateMode held: the phone has not told its screen and audio owners yet");
            heldLogged = true;
            return;
        }
        String key = modeKey(screen, audio, s);
        if (key.equals(lastModeKey) && why == null) return;
        try {
            port.updateMode(l, resources(screen, audio), appStates(s));
            lastModeKey = key;
            repScreen = screen;
            repAudio = audio;
            failLogged[0] = null;
            log("updateMode ".concat(key).concat(why != null ? " (".concat(why).concat(")") : ""));
        } catch (Throwable t) {
            logFail(0, "updateMode failed: ".concat(String.valueOf(t)));
        }
    }

    /** A screen request or requestUI went to the phone: wait for its answer (screen= changes) or ECHO_MS. A newer one
     *  replaces an older one that is still waiting. */
    private void startEcho(int kind, Session s, long now, String reason) {
        echoKind = kind;
        echoScreen = s == null ? "?" : s.screen;
        echoSince = now;
        echoReason = reason == null ? "" : reason;
    }

    /** The screen owner the HMI is told: the phone's, except while the HMI holds the screen, then the car's (what the
     *  HMI set itself when it asked; the phone keeping or taking the screen meanwhile is never reported). */
    private int hmiScreen(Session s) {
        int o = owner(s.screen);
        return hmiHolds && o != -1 ? MAINUNIT : o;
    }

    /** The main audio owner the HMI is told (review H2): the car's while the HMI holds main audio (what it set itself, so
     *  its unborrow / untake goes out); the device while airplayd wants main audio and the phone has not said audio=phone
     *  yet (the HMI only asks for a source when main audio is at the device); else the phone's own answer. */
    private int hmiAudio(Session s) {
        int o = owner(s == null ? "?" : s.audio);
        if (hmiAudioHolds) return o != -1 ? MAINUNIT : o;
        return audioOwner(o, currentWants(), audioSeenPhone);
    }

    private static String modeKey(int screen, int audio, Session s) {
        return new StringBuffer().append(screen).append(',').append(audio).append(',').append(s.speech).append(',')
                .append(s.call).append(',').append(s.turns).toString();
    }

    /**
     * The factory HMI ignores responseModeChange (DSIHandler "dont react") and sets its own screen source when it asks; it
     * learns the phone's real answer only from updateMode. User decision 2026-11-28: wl never takes the screen from the car
     * (notifications, drive profile, nav prompts have their own priority); it only makes sure CarPlay comes back once the
     * car ended its own use, so the screen is never left black. So:
     * - take or borrow (the car uses the screen): the phone's answer is reported only when it gave the screen (screen=car);
     *   a phone that kept it is left alone and never reported while the HMI holds the screen (hmiHolds);
     * - untake/unborrow (the car ended its use, popup closed) kept at the car by the phone: "showui" to the phone (what the
     *   HMI's own sync watchdog and the user's way back do, V5-5), then reported after its answer; at most SHOWUI_MAX per
     *   SHOWUI_WINDOW_MS;
     * - requestUI (the HMI asks for CarPlay): confirmed after the phone's answer.
     * Returns the reason for a forced updateMode, null for none.
     */
    private String echo(Session s, long now) {
        if (echoKind == ECHO_NONE) return null;
        boolean answered = !s.screen.equals(echoScreen);
        if (!answered && now - echoSince < ECHO_MS && now >= echoSince) return null;
        int kind = echoKind;
        echoKind = ECHO_NONE;
        if (kind == ECHO_TAKE || kind == ECHO_BORROW) {
            String what = kind == ECHO_TAKE ? "screen take" : "screen borrow";
            if ("car".equals(s.screen)) return what.concat(" answered: car");
            log(what.concat(" (").concat(echoReason).concat("): the phone did not give the screen (").concat(s.screen)
                    .concat("); the car keeps it, nothing reported (wl never takes the screen)"));
            return null;
        }
        if (kind == ECHO_GIVE) {
            if ("car".equals(s.screen)) {
                if (!capShowui(now)) {   /* review 2026-11-28: capped (an untake loop of the HMI) */
                    log("screen given back (".concat(echoReason).concat(") but the phone keeps it at the car; no showui (already ")
                            .concat(String.valueOf(SHOWUI_MAX)).concat(" within the window)"));
                    return "screen given back: car";
                }
                log("screen given back (".concat(echoReason).concat(") but the phone keeps it at the car: showui"));
                send("showui");
                startEcho(ECHO_SHOWUI, s, now, "showui after ".concat(echoReason));
                return null;
            }
            return "screen given back: ".concat(s.screen);
        }
        if (kind == ECHO_SHOWUI) return "after showui: ".concat(s.screen);
        return "confirm after requestUI";
    }

    /** A showui after a give-back: at most SHOWUI_MAX per SHOWUI_WINDOW_MS. true = allowed and counted. */
    private boolean capShowui(long now) {
        int recent = 0;
        for (int i = 0; i < SHOWUI_MAX; i++) {
            long t = showuis[i];
            if (t >= 0 && now >= t && now - t < SHOWUI_WINDOW_MS) recent++;
        }
        if (recent >= SHOWUI_MAX) return false;
        showuis[showuiNext] = now;
        showuiNext = (showuiNext + 1) % SHOWUI_MAX;
        return true;
    }

    /** The audio grant exchange: wants from airplayd -> updateMainAudioType -> the HMI's responseUpdateMainAudioType ->
     *  "audio granted KIND SEQ" to airplayd. */
    private void audio(Session s, long now) {
        int mask, answer, onKind;
        boolean st, event;
        String seq;
        DSIListener l;
        synchronized (lock) {
            mask = wantMask;
            answer = audioAnswer;
            audioAnswer = -1;
            st = started;
            event = wantEvent;
            wantEvent = false;
            onKind = wantOnKind;
            wantOnKind = 0;
            seq = wantSeq;
            l = listener;
        }
        // review H1: asked again only while the phone's modes say it owns main audio; the car's own use (a traffic
        // announcement, a call on another phone, its navigation prompt) is never interrupted by a repeated request
        boolean phoneOwns = s != null && "phone".equals(s.audio);
        if (phoneOwns && !lastPhoneOwns) {
            ownBackPending = true;
            reaskMs = AUDIO_REASK_MS;
        }
        if (!phoneOwns) ownBackPending = false;
        if (!phoneOwns && lastPhoneOwns && s != null && granted != 0) {
            // review H2: main audio left the phone: the grant is gone with it (a later return asks again)
            granted = 0;
            log("main audio left the phone (audio=".concat(s.audio).concat("): grant dropped"));
            sendGrant();
        }
        lastPhoneOwns = phoneOwns;
        if (onKind != 0) pendingNew = onKind;
        if (answer >= 0) {
            granted = answer;
            if (answer == sentType) reaskMs = AUDIO_REASK_MS;
            if (!audioPending) audioSince = now;   // review H2: an unsolicited answer restarts the re-ask timer
            audioPending = false;
            log("HMI audio answer: ".concat(KIND[answer]));
            sendGrant();
            event = false;
        }
        if (!st) {
            if (event) {
                log("audio want before the HMI started the CarPlay service: not granted yet");
                sendGrant();
            }
            return;
        }
        int eff = effective(mask);
        // a new stream of the wanted kind asks again even when granted, as the factory receiver asks before every main audio
        // open (review M1), but not within AUDIO_NEWSTREAM_GAP_MS of the last request (review M2: no burst); the timer and the
        // audio coming back to the phone ask again only while not granted
        if (pendingNew != 0 && pendingNew != eff) pendingNew = 0; // the wanted kind changed: that asks anyway
        boolean newStream = pendingNew != 0 && (now - audioSince >= AUDIO_NEWSTREAM_GAP_MS || now < audioSince);
        boolean ownBack = ownBackPending && granted != eff;
        boolean reask = eff != 0 && eff == sentType && !audioPending && phoneOwns && !hmiAudioHolds
                && (newStream || (granted != eff && (ownBack || now - audioSince >= AUDIO_TIMEOUT_MS + reaskMs || now < audioSince)));
        if (eff != sentType || reask) {
            try {
                grantBeforeAsk = granted;
                port.updateMainAudioType(l, eff);
                pendingNew = 0;
                ownBackPending = false;
                if (reask) {
                    log(new StringBuffer("updateMainAudioType(").append(eff).append(" ").append(KIND[eff])
                            .append(", 1) asked again: granted ").append(KIND[granted])
                            .append(newStream ? " (a new stream)" : ownBack ? " (main audio back at the phone)" : "")
                            .append(", next check in ").append((AUDIO_TIMEOUT_MS + Math.min(reaskMs * 2, AUDIO_REASK_MAX_MS)) / 1000)
                            .append(" s, seq ").append(seq).toString());
                    reaskMs = Math.min(reaskMs * 2, AUDIO_REASK_MAX_MS);
                } else {
                    log(new StringBuffer("updateMainAudioType(").append(eff).append(" ").append(KIND[eff]).append(", 1) seq ")
                            .append(seq).toString());
                    failLogged[1] = null;
                    reaskMs = AUDIO_REASK_MS;
                }
                sentType = eff;
                audioPending = eff != 0;
                audioSince = now;
                if (eff == 0 && granted != 0) {
                    granted = 0;
                    sendGrant();
                }
                event = false;
            } catch (Throwable t) {
                logFail(1, "updateMainAudioType failed: ".concat(String.valueOf(t)));
            }
        }
        if (audioPending && (now - audioSince > AUDIO_TIMEOUT_MS || now < audioSince)) {
            audioPending = false;
            if (grantBeforeAsk == sentType && sentType != 0) {
                // a repeated request while granted got no answer: the HMI may not answer when the source is at the device
                // already; the grant stays (re-review M2)
                log("HMI did not answer the repeated updateMainAudioType(".concat(KIND[sentType]).concat(") within 5 s: the grant stays"));
            } else {
                granted = 0;
                log("HMI did not answer updateMainAudioType(".concat(KIND[sentType]).concat(") within 5 s: not granted"));
                sendGrant();
                event = false;
            }
        }
        if (event && !audioPending) sendGrant();
    }

    /** Ducking (DESIGN.md "Ducking"): airplayd's duck / unduck (the phone's duckAudio / unduckAudio of a navigation
     *  prompt) -> DSICarplayListener.duckAudio / unduckAudio. A duck while ducked only restarts the safety timer; an unduck
     *  while not ducked does nothing; DUCK_SAFETY_MS after the last duck without an unduck wl undoes it itself. */
    private void duck(long now) {
        int req, ms;
        double vol;
        boolean st;
        DSIListener l;
        synchronized (lock) {
            req = duckReq;
            duckReq = 0;
            ms = duckReqMs;
            vol = duckReqVol;
            st = started;
            l = listener;
        }
        if (req == 1) {
            if (!st) {
                log(new StringBuffer("duckAudio(").append(ms).append(' ').append(vol)
                        .append(") before the HMI started the CarPlay service: ignored").toString());
            } else if (ducked) {
                duckAt = now;
                log(new StringBuffer("duckAudio(").append(ms).append(' ').append(vol)
                        .append(") while ducked: safety timer restarted").toString());
            } else {
                // held before the call: a throw may come after the factory set connection 155, so the
                // phone's unduck, the safety timer and the withdrawal must still release it
                ducked = true;
                duckAt = now;
                duckMs = ms;
                try {
                    port.duckAudio(l, ms, vol);
                    failLogged[2] = null;
                    log(new StringBuffer("duckAudio(").append(ms).append(' ').append(vol).append(')').toString());
                } catch (Throwable t) {
                    logFail(2, "duckAudio failed: ".concat(String.valueOf(t)));
                }
            }
        } else if (req == 2) {
            if (ducked) unduck(l, ms, null);
            else log("unduckAudio(".concat(String.valueOf(ms)).concat(") while not ducked: nothing to do"));
        }
        if (ducked && (now - duckAt >= DUCK_SAFETY_MS || now < duckAt)) {
            unduck(l, duckMs, "no unduck within ".concat(String.valueOf(DUCK_SAFETY_MS / 1000L)).concat(" s"));
        }
    }

    /** why null: airplayd's unduck; else wl's own (safety). Not ducked afterwards, also when the call failed (no retry loop). */
    private void unduck(DSIListener l, int ms, String why) {
        ducked = false;
        if (why != null) log("unduck (safety: ".concat(why).concat(")"));
        try {
            port.unduckAudio(l, ms);
            if (why == null) log("unduckAudio(".concat(String.valueOf(ms)).concat(")"));
        } catch (Throwable t) {
            log("unduckAudio(".concat(String.valueOf(ms)).concat(") failed: ").concat(String.valueOf(t)));
        }
    }

    private void audioIdle() {
        boolean event;
        synchronized (lock) {
            event = wantEvent;
            wantEvent = false;
            wantOnKind = 0;
            audioAnswer = -1;
            duckReq = 0;
        }
        if (event) {
            log("audio want without a stand-in DSICarplay: not granted");
            sendGrant();
        }
    }

    private void sendGrant() {
        String seq;
        synchronized (lock) {
            seq = wantSeq;
        }
        send("audio granted ".concat(KIND[granted]).concat(" ").concat(seq));
    }

    static int effective(int mask) {
        for (int i = 0; i < PRIORITY.length; i++) if ((mask & (1 << PRIORITY[i])) != 0) return PRIORITY[i];
        return 0;
    }

    /** The hotspot: only switched on, only when the daemons want it, only when it is off twice in a row (2 s apart)
     *  in a known switchable state (see below), at most twice per HMI start and never again within 20 s of our last switch. */
    private void hotspot(boolean want, long now) {
        if (!want) {
            if (hsWant) log("hotspot: no longer wanted");
            hsWant = false;
            hsDone = false;
            hsOffCount = 0;
            return;
        }
        if (!hsWant) log("hotspot: wanted by the daemons");
        hsWant = true;
        if (hsDone || hsBroken) return;
        if (hsLastCheck >= 0 && now - hsLastCheck < HOTSPOT_PERIOD_MS && now >= hsLastCheck) return;
        hsLastCheck = now;
        int[] st;
        try {
            st = port.hotspot();
        } catch (Throwable t) {
            hsBroken = true;
            log("hotspot: state not readable, nothing switched: ".concat(String.valueOf(t)));
            return;
        }
        if (st == null || st.length < 3) {
            hsOffCount = 0;
            String bad = new StringBuffer("state of unexpected shape (length ").append(st == null ? -1 : st.length)
                    .append("), nothing switched").toString();
            if (!bad.equals(hsLast)) log("hotspot: ".concat(bad));
            hsLast = bad;
            return;
        }
        boolean on = st[2] == 1 || (st[0] == 1 && (st[1] == 1 || st[1] == 4));
        // Switchable: the hotspot is off, nothing is pending and WLAN is not activated (so the unit is no Wi-Fi client
        // right now), in a role where the factory toggle (StateWLANMain.handle 1073941842) ends in setRoleAP: combined
        // (4) or client role with WLAN off (2). Role 1 (the toggle does nothing there), 0 (unknown), any other role and a
        // WLAN state other than 0/1 are not touched; WLAN activated in client role is never touched (the toggle would
        // switch the client link off).
        boolean eligible = !on && st[2] == 0 && st[0] == 0 && (st[1] == 2 || st[1] == 4);
        String desc = new StringBuffer("wlan=").append(st[0]).append(" role=").append(st[1]).append(" pending=").append(st[2])
                .append(on ? " (on)" : eligible ? " (off)" : " (off, not switchable: not touched)").toString();
        if (!desc.equals(hsLast)) log("hotspot: ".concat(desc));
        hsLast = desc;
        if (on) {
            hsOffCount = 0;
            if (hsToggledAt >= 0) log("hotspot: on after our switch");
            hsDone = true;
            return;
        }
        if (!eligible) {
            hsOffCount = 0;
            return;
        }
        if (hsToggles >= HOTSPOT_MAX_TOGGLES) return;
        if (hsToggledAt >= 0 && now - hsToggledAt < HOTSPOT_SETTLE_MS && now >= hsToggledAt) return;
        if (++hsOffCount < 2) return;
        try {
            port.toggleHotspot();
            hsToggles++;
            hsToggledAt = now;
            hsOffCount = 0;
            log(new StringBuffer("hotspot: off twice in a row, switched on (toggle event 0/7800/1073941842, ").append(hsToggles)
                    .append(" of ").append(HOTSPOT_MAX_TOGGLES).append(')').toString());
        } catch (Throwable t) {
            hsBroken = true;
            log("hotspot: switch failed: ".concat(String.valueOf(t)));
        }
    }

    // ---- modes -> DSI ----------------------------------------------------------------------------------------------

    /** org.dsi.ifc.carplay.DSICarplay constants: RESOURCE_MAIN_AUDIO/SCREEN, RESOURCEOWNER_MAINUNIT/DEVICE (the same
     *  values as APPLICATIONOWNER_*), APPLICATIONID_PHONE/NAVIGATION/SPEECH, SPEECHMODE_NONE/SPEAKING/RECOGNIZING. */
    static final int R_AUDIO = 1, R_SCREEN = 2, MAINUNIT = 1, DEVICE = 2;
    static final int APP_PHONE = 1, APP_NAV = 2, APP_SPEECH = 3;
    static final int SPEECH_NONE = 1, SPEECH_SPEAKING = 2, SPEECH_RECOGNIZING = 3;

    /** phone -> DEVICE, car -> MAINUNIT, none -> 0 (UNDEFINED), ? -> -1 (not reported: left out). */
    static int owner(String mode) {
        if ("phone".equals(mode)) return DEVICE;
        if ("car".equals(mode)) return MAINUNIT;
        if ("none".equals(mode)) return 0;
        return -1;
    }

    /** While airplayd wants main audio the phone plays it: the HMI only asks for an audio source when the main audio
     *  resource is at the device (DSIHandler.handledsiCarPlayUpdateMainAudioType checks currentMainAudioSource == 2). */
    static int audioOwner(int phone, int wants, boolean seenPhone) {
        if (wants != 0 && !seenPhone) return DEVICE;
        return phone;
    }

    static Resource[] resources(int screen, int audio) {
        int n = (screen >= 0 ? 1 : 0) + (audio >= 0 ? 1 : 0);
        Resource[] r = new Resource[n];
        n = 0;
        if (screen >= 0) r[n++] = new Resource(R_SCREEN, screen);
        if (audio >= 0) r[n++] = new Resource(R_AUDIO, audio);
        return r;
    }

    static AppState[] appStates(Session s) {
        if (s == null) return new AppState[0];
        AppState[] tmp = new AppState[3];
        int n = 0;
        if ("speaking".equals(s.speech)) tmp[n++] = new AppState(APP_SPEECH, DEVICE, SPEECH_SPEAKING);
        else if ("recognizing".equals(s.speech)) {
            tmp[n++] = new AppState(APP_SPEECH, DEVICE, SPEECH_RECOGNIZING);
        } else if ("none".equals(s.speech)) tmp[n++] = new AppState(APP_SPEECH, 0, SPEECH_NONE);
        int call = owner(s.call), turns = owner(s.turns);
        if (call >= 0) tmp[n++] = new AppState(APP_PHONE, call, 0);
        if (turns >= 0) tmp[n++] = new AppState(APP_NAV, turns, 0);
        AppState[] r = new AppState[n];
        System.arraycopy(tmp, 0, r, 0, n);
        return r;
    }

    /** The HMI's requestNightMode / startService night (car 2026-12-17: the stock HMI derives it from
     *  processDayNight(getSystemDayNightModeDefault()), a FIXED day or night when the coded default is not "auto", so it
     *  said day all night long). Logged; sent only while the car's sensor is unknown. */
    private void hmiNight(int night, long now) {
        dnHmi = night;
        if (dnSensor >= 0) {
            if (dnHmiLogged != night) log(new StringBuffer("day/night: the HMI says ").append(night == 1 ? "night" : "day")
                    .append(", the car's sensor (").append(dnSensor == 1 ? "night" : "day").append(") is kept").toString());
            dnHmiLogged = night;
            return;
        }
        dnHmiLogged = -1;
        if (night != dnSent) log(new StringBuffer("day/night: ").append(night == 1 ? "night" : "day")
                .append(" (the HMI's; the car's sensor is unknown)").toString());
        dnSent = night;
        dnSentAt = now;
        send(night == 1 ? "night 1" : "night 0", false);
    }

    /** The car's day/night to airplayd, read every DAYNIGHT_PERIOD_MS, also during a session: the car's DisplayDayNightDesign
     *  (DSIGeneralVehicleStates attribute 16, through DayNightService; 2 = night, 1 = day), the value the native wired
     *  CarPlay (dio_manager, ATTR_DISPLAYDAYNIGHTDESIGN) follows. The HMI's own value counts only while the sensor is
     *  unknown (system API or its day/night service not made yet, a value other than 1/2, or reads failing). Sent on a
     *  change; outside a session the sensor's value again every DAYNIGHT_RESEND_MS (a restarted airplayd learns it again). Three failed reads in a row: no reads for
     *  DAYNIGHT_BACKOFF_MS, then again. */
    private boolean dnNoFieldsLogged;

    private void dayNight(long now) {
        if (dnRead && now - dnReadAt < DAYNIGHT_PERIOD_MS && now >= dnReadAt) return;
        if (dnPauseUntil >= 0L && now < dnPauseUntil && now >= dnPauseUntil - DAYNIGHT_BACKOFF_MS) return;
        dnRead = true;
        dnReadAt = now;
        int v;
        try {
            v = port.dayNight();
            dnFailures = 0;
        } catch (Throwable t) {
            if (++dnFailures >= DAYNIGHT_MAX_FAILURES) {
                dnFailures = 0;
                dnPauseUntil = now + DAYNIGHT_BACKOFF_MS;
                dnSensor = -1;   // unknown until readable again: the HMI's value may count meanwhile
                if (!dnOff) log("day/night: the factory service is not readable, read again every "
                        .concat(String.valueOf(DAYNIGHT_BACKOFF_MS / 1000L)).concat(" s: ").concat(String.valueOf(t)));
                dnOff = true;   // logged; cleared by the next good read
                fromHmi(now);
            }
            return;
        }
        if (dnOff) log("day/night: readable again");
        dnOff = false;
        dnPauseUntil = -1L;
        if (v != 1 && v != 2) {
            if (v == CpPort.DAYNIGHT_NO_FIELDS && !dnNoFieldsLogged) {
                dnNoFieldsLogged = true;
                log("day/night: the factory fields of the day/night service are not found: the car's sensor stays unknown");
            }
            dnSensor = -1;
            fromHmi(now);
            return;
        }
        dnSensor = v == 2 ? 1 : 0;
        int night = dnSensor;
        boolean session;
        synchronized (lock) {
            session = started;
        }
        if (night != dnSent) {
            log(new StringBuffer("day/night: ").append(night == 1 ? "night" : "day").append(" (the car's sensor)").toString());
        } else if (session || (now - dnSentAt < DAYNIGHT_RESEND_MS && now >= dnSentAt)) {
            // supervisor 2026-12-17: in a session only on a change (as wired CarPlay; airplayd passes every night command to
            // the phone); the resend is for an airplayd restarted outside a session (a restart ends the session anyway)
            return;
        }
        dnSent = night;
        dnSentAt = now;
        send(night == 1 ? "night 1" : "night 0", false);
    }

    /** The sensor is unknown: the HMI's value of this session, if any and not sent yet (no resend). */
    private void fromHmi(long now) {
        if (dnHmi < 0 || dnHmi == dnSent) return;
        log(new StringBuffer("day/night: ").append(dnHmi == 1 ? "night" : "day")
                .append(" (the HMI's; the car's sensor is unknown)").toString());
        dnSent = dnHmi;
        dnSentAt = now;
        send(dnHmi == 1 ? "night 1" : "night 0", false);
    }

    // ---- UDP ------------------------------------------------------------------------------------------------------

    /** One command datagram to airplayd's command port (its "ok"/"err" answers are not read). */
    private void send(String line) {
        send(line, true);
    }

    private void send(String line, boolean logIt) {
        try {
            if (tx == null) tx = new DatagramSocket();
            byte[] b = line.concat("\n").getBytes("UTF-8");
            tx.send(new DatagramPacket(b, b.length, InetAddress.getByName("127.0.0.1"), ctlPort));
            if (logIt && !line.startsWith("touch ") && !line.startsWith("knob ")) log("-> airplayd: ".concat(line));
        } catch (IOException e) {
            if (sendErrors++ < 5) log("-> airplayd failed: ".concat(String.valueOf(e)));
        }
    }

    private void startRx() {
        if (rxThread != null || closed || audioPort <= 0) return;
        try {
            rx = new DatagramSocket(audioPort, InetAddress.getByName("127.0.0.1"));
            rx.setSoTimeout(1000);
        } catch (IOException e) {
            if (!rxFailLogged) log("audio port not bound (no audio grants), tried again every "
                    .concat(String.valueOf(RX_RETRY_MS / 1000L)).concat(" s: ").concat(String.valueOf(e)));
            rxFailLogged = true;
            rx = null;
            return;
        }
        rxThread = new Thread(this, "wlcp-hmi-audio");
        rxThread.setDaemon(true);
        rxThread.setPriority(Thread.NORM_PRIORITY);   // supervisor 2026-12-17: not starved below the poll thread (M2)
        rxThread.start();
        rxFailLogged = false;
        log("audio port ".concat(String.valueOf(audioPort)).concat(" bound"));
    }

    /** Audio receive thread: "WLAUDIO 1 <seq> want <kind> on|off", "WLAUDIO 1 <seq> wants <kind,...|none>",
     *  "WLAUDIO 1 <seq> duck <ms> <volume|->" and "WLAUDIO 1 <seq> unduck <ms>". */
    public void run() {
        byte[] buf = new byte[256];
        while (!closed) {
            try {
                DatagramPacket p = new DatagramPacket(buf, buf.length);
                rx.receive(p);
                if (p.getAddress() == null || !"127.0.0.1".equals(p.getAddress().getHostAddress())) continue;
                if (onAudio(new String(p.getData(), 0, p.getLength(), "UTF-8"))) wakeFull();
            } catch (java.io.InterruptedIOException timeout) {
                // poll closed
            } catch (Throwable t) {
                if (closed) break;
                fault("audio port", t);
                break;
            }
        }
    }

    /** Parses one datagram; true when it was ours. */
    boolean onAudio(String text) {
        String t = text.trim();
        String[] w = split(t);
        if (w.length < 4 || !w[0].equals("WLAUDIO") || !w[1].equals("1") || !digits(w[2])) return false;
        if (w[3].equals("duck") || w[3].equals("unduck")) return onDuck(w);
        int mask;
        boolean event;
        synchronized (lock) {
            mask = wantMask;
        }
        int on = 0;
        if (w[3].equals("want") && w.length == 6) {
            int k = kind(w[4]);
            if (k <= 0 || !(w[5].equals("on") || w[5].equals("off"))) return false;
            mask = w[5].equals("on") ? mask | (1 << k) : mask & ~(1 << k);
            event = true;
            on = w[5].equals("on") ? k : 0;
        } else if (w[3].equals("wants") && w.length == 5) {
            mask = 0;
            if (!w[4].equals("none")) {
                String rest = w[4];
                while (rest.length() > 0) {
                    int c = rest.indexOf(',');
                    String one = c < 0 ? rest : rest.substring(0, c);
                    rest = c < 0 ? "" : rest.substring(c + 1);
                    int k = kind(one);
                    if (k <= 0) return false;
                    mask |= 1 << k;
                }
            }
            event = false;
        } else {
            return false;
        }
        synchronized (lock) {
            rxCount++;
            if (mask != wantMask || event) {
                wantMask = mask;
                wantSeq = w[2];
            }
            wantEvent |= event;
            if (on != 0) wantOnKind = on;
        }
        return true;
    }

    /** "WLAUDIO 1 <seq> duck <ms> <volume|->" / "WLAUDIO 1 <seq> unduck <ms>"; true when well formed. */
    private boolean onDuck(String[] w) {
        boolean duck = w[3].equals("duck");
        if (w.length != (duck ? 6 : 5) || !digits(w[4])) return false;
        long msL = Long.parseLong(w[4]);
        int ms = msL > DUCK_MAX_MS ? DUCK_MAX_MS : (int) msL;
        double vol = 0.0;   // "-": the phone sent no volume (the factory HMI uses neither value)
        if (duck && !w[5].equals("-")) {
            String v = w[5];
            if (v.length() > 12) return false;
            int dots = 0;
            for (int i = 0; i < v.length(); i++) {
                char c = v.charAt(i);
                if (c == '.') dots++;
                else if (c < '0' || c > '9') return false;
            }
            if (dots > 1 || v.equals(".")) return false;
            vol = Double.parseDouble(v);
            if (vol > 1.0) vol = 1.0;
        }
        synchronized (lock) {
            rxCount++;
            duckReq = duck ? 1 : 2;
            duckReqMs = ms;
            duckReqVol = vol;
        }
        return true;
    }

    static int kind(String name) {
        for (int i = 1; i < KIND.length; i++) if (KIND[i].equals(name)) return i;
        return -1;
    }

    private static boolean digits(String s) {
        if (s.length() < 1 || s.length() > 10) return false;
        for (int i = 0; i < s.length(); i++) if (s.charAt(i) < '0' || s.charAt(i) > '9') return false;
        return true;
    }

    private static String[] split(String s) {
        String[] tmp = new String[8];
        int n = 0, i = 0;
        while (i < s.length() && n < tmp.length) {
            while (i < s.length() && s.charAt(i) == ' ') i++;
            int st = i;
            while (i < s.length() && s.charAt(i) != ' ') i++;
            if (i > st) tmp[n++] = s.substring(st, i);
        }
        if (i < s.length()) return new String[0];
        String[] r = new String[n];
        System.arraycopy(tmp, 0, r, 0, n);
        return r;
    }

    /** review L6: a factory call that keeps failing is logged once per distinct failure. */
    private void logFail(int call, String text) {
        if (text.equals(failLogged[call])) return;
        failLogged[call] = text;
        log(text);
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | cp ").append(text).toString());
        } catch (Throwable t) {
            // never
        }
    }

    // ---- test access -----------------------------------------------------------------------------------------------

    boolean registered() {
        return reg != null;
    }

    boolean isOff() {
        return off;
    }

    StandIn standIn() {
        return standIn;
    }

    int granted() {
        return granted;
    }

    boolean ducked() {
        return ducked;
    }
}

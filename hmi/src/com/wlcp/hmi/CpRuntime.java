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
final class CpRuntime implements Runnable {
    public static final int CTL_PORT = 57344;
    public static final int AUDIO_PORT = 57345;
    static final int QUEUE_MAX = 80;
    /** Queue slots only mode requests may use (8 requests, note + request each): a flood of touch moves never drops a
     *  requestModeChange, whose missing answer would block the HMI's DSI queue until its timeout. */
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
    private String faultReason;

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
    private int dnHmi = -1;              // the HMI's own night (startService / requestNightMode) of this session: it wins
    private int dnFailures;
    private boolean dnOff;
    private String hsLast = "";
    private DatagramSocket tx;
    private int sendErrors;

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

    void hmiCommand(String line) {
        synchronized (lock) {
            if (queued < QUEUE_MAX - MODE_RESERVE) queue[queued++] = line;
            else dropped++;
        }
        wake();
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
        wake();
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
            checkFault();
            if (off) return;
            dayNight(now);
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
                    withdraw(true, "a native DSICarplay appeared (the wire wins)");
                } else if (!want) {
                    withdraw(false, s == null ? "no session" : "route is not b");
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
                modes(s, now);
                oemUi(s, now);
                audio(s, now);
            } else {
                audioIdle();
            }
            hotspot(hotspotWant, now);
        } catch (Throwable t) {
            selfFault("afterSi", t);
        }
    }

    /** The SI service is gone (WlRuntime detached): withdraw, keep the rest. */
    void detached(long now) {
        try {
            if (reg != null) withdraw(false, "SI service gone");
        } catch (Throwable t) {
            selfFault("detached", t);
        }
    }

    /** Kill switch, fault of wl, or phase 2 fault: off for this start. */
    void shutdown(String reason) {
        try {
            off = true;
            if (reg != null) withdraw(false, "off: ".concat(reason));
        } catch (Throwable t) {
            log("off: withdrawal failed: ".concat(String.valueOf(t)));
        }
        closed = true;
        DatagramSocket r = rx;
        if (r != null) r.close();
        if (tx != null) tx.close();
        tx = null;
    }

    private void checkFault() {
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
            withdraw(true, "a native DSICarplay was registered at the same time");
            try {
                port.reannounceNative(null);
                log("native DSICarplay announced to the DSI skeleton again");
            } catch (Throwable t) {
                log("native DSICarplay not announced again: ".concat(String.valueOf(t)));
            }
        }
    }

    private void withdraw(boolean hide, String why) {
        StandIn si = standIn;
        Object r = reg;
        boolean wasStarted;
        standIn = null;
        reg = null;
        if (si != null) si.deactivate();
        synchronized (lock) {
            wasStarted = started;
            started = false;
            listener = null;
        }
        try {
            port.unregister(r, hide);
            log("stand-in DSICarplay withdrawn: ".concat(why).concat(hide ? " (hidden from the DSI skeleton)" : ""));
        } catch (Throwable t) {
            log("stand-in DSICarplay withdrawal failed (".concat(why).concat("): ").concat(String.valueOf(t)));
        }
        if (wasStarted) send("hmi stop");
        dnHmi = -1;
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
                    send(line);
                    if (line.equals("night 0") || line.equals("night 1")) {
                        dnHmi = line.charAt(6) - '0';
                        dnSent = dnHmi;
                        dnSentAt = now;
                    }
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

    /** The HMI's transfer priority as airplayd's 4th word (DSICarplay RESOURCETRANSFERPRIORITY_*); null: none. */
    static String priorityWord(int p) {
        return p == 1 ? "user" : p == 2 ? "nice" : null;
    }

    private void modeChange(Session s, ResourceRequest[] req, String reason, long now) {
        int screenOwner = owner(s == null ? "?" : s.screen);
        int audioOwner = audioOwner(s, currentWants());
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
            }
        }
        try {
            port.responseModeChange(resources(screenOwner, audioOwner), appStates(s));
            // the HMI set its own screen source when it took or borrowed: no updateMode merely to repeat it (the screen
            // the HMI is told while it holds is the car's, hmiScreen); the echo reports the phone's answer
            if (s != null && screenAsked) lastModeKey = modeKey(hmiScreen(s), audioOwner(s, currentWants()), s);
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
        int screen = hmiScreen(s), audio = audioOwner(s, currentWants());
        String key = modeKey(screen, audio, s);
        if (key.equals(lastModeKey) && why == null) return;
        try {
            port.updateMode(l, resources(screen, audio), appStates(s));
            lastModeKey = key;
            log("updateMode ".concat(key).concat(why != null ? " (".concat(why).concat(")") : ""));
        } catch (Throwable t) {
            log("updateMode failed: ".concat(String.valueOf(t)));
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
        lastPhoneOwns = phoneOwns;
        if (onKind != 0) pendingNew = onKind;
        if (answer >= 0) {
            granted = answer;
            if (answer == sentType) reaskMs = AUDIO_REASK_MS;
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
        boolean reask = eff != 0 && eff == sentType && !audioPending && phoneOwns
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
                log("updateMainAudioType failed: ".concat(String.valueOf(t)));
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

    private void audioIdle() {
        boolean event;
        synchronized (lock) {
            event = wantEvent;
            wantEvent = false;
            wantOnKind = 0;
            audioAnswer = -1;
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
    static int audioOwner(Session s, int wants) {
        if (wants != 0) return DEVICE;
        return owner(s == null ? "?" : s.audio);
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

    /** The car's day/night to airplayd (DAYNIGHT_PERIOD_MS). While a session's HMI has said its own day/night, that one is
     *  kept (it may follow a display setting the sensor does not) and not resent. A failing read three times in a row: off for this start. */
    private void dayNight(long now) {
        if (dnOff || (dnRead && now - dnReadAt < DAYNIGHT_PERIOD_MS)) return;
        dnRead = true;
        dnReadAt = now;
        int night = dnHmi;
        if (night < 0) {
            int v;
            try {
                v = port.dayNight();
                dnFailures = 0;
            } catch (Throwable t) {
                if (++dnFailures >= DAYNIGHT_MAX_FAILURES) {
                    dnOff = true;
                    log("day/night: the factory service is not readable, off for this start: ".concat(String.valueOf(t)));
                }
                return;
            }
            if (v != 1 && v != 2) return;
            night = v == 2 ? 1 : 0;
        }
        if (night != dnSent) {
            log(new StringBuffer("day/night: ").append(night == 1 ? "night" : "day").append(dnHmi >= 0 ? " (the HMI's)" : " (the car's sensor)").toString());
        } else if (dnHmi >= 0 || now - dnSentAt < DAYNIGHT_RESEND_MS) {
            return;   // the HMI's value went out with its session (an airplayd restart ends the session): no resend
        }
        dnSent = night;
        dnSentAt = now;
        send(night == 1 ? "night 1" : "night 0", false);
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
            log("audio port not bound (no audio grants): ".concat(String.valueOf(e)));
            rx = null;
            return;
        }
        rxThread = new Thread(this, "wlcp-hmi-audio");
        rxThread.setDaemon(true);
        rxThread.setPriority(Thread.MIN_PRIORITY);
        rxThread.start();
        log("audio port ".concat(String.valueOf(audioPort)).concat(" bound"));
    }

    /** Audio receive thread: "WLAUDIO 1 <seq> want <kind> on|off" and "WLAUDIO 1 <seq> wants <kind,...|none>". */
    public void run() {
        byte[] buf = new byte[256];
        while (!closed) {
            try {
                DatagramPacket p = new DatagramPacket(buf, buf.length);
                rx.receive(p);
                if (p.getAddress() == null || !"127.0.0.1".equals(p.getAddress().getHostAddress())) continue;
                if (onAudio(new String(p.getData(), 0, p.getLength(), "UTF-8"))) wake();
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
            if (mask != wantMask || event) {
                wantMask = mask;
                wantSeq = w[2];
            }
            wantEvent |= event;
            if (on != 0) wantOnKind = on;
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
}

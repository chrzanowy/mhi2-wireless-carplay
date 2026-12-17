/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.Resource;
import org.dsi.ifc.carplay.ResourceRequest;
import org.dsi.ifc.carplay.ServiceConfiguration;
import org.dsi.ifc.carplay.TouchEvent;

/**
 * The stand-in org.dsi.ifc.carplay.DSICarplay of route B (DESIGN.md "Phase 2"). The factory DSI skeleton calls these
 * methods on the ASL thread (DSISkeletonTarget.serviceInvoke). Each one only turns the call into a command line for
 * airplayd's command port (airplayd/IPC.md) or a state change and queues it in CpRuntime: no I/O, no factory call, no
 * lock other than CpRuntime's queue; every Throwable is caught here. A withdrawn stand-in ignores every call.
 *
 * The 13 DSICarplay methods (MU1161 has no stopService and no postRotaryEventWithEvents):
 *   startService            "hmi start W H"; from then on the modes go to the HMI (updateMode)
 *   postButtonEvent         button / knob / siri commands (buttonCommand)
 *   postTouchEvent          "touch down|move|up X Y" (the first TouchEvent; state 1/2 pressed, 0 released)
 *   postRotaryEvent         "knob rotate N"
 *   postCharacterEvent      logged only (airplayd has no keyboard input)
 *   requestModeChange       "modes screen|audio take|untake|borrow|unborrow" + responseModeChange to the HMI
 *   responseUpdateMode      logged (the HMI's acknowledgement of our updateMode)
 *   responseBTDeactivation  logged (we never ask for it)
 *   requestUI               "showui [URL]"
 *   requestNightMode        "night 0|1"
 *   requestSIRIAction       "siri down" (START) / "siri up" (STOP); PREWARM logged
 *   responseUpdateMainAudioType  the HMI's audio grant: "audio granted KIND SEQ" (CpRuntime)
 *   requestUI2              "showui URL"
 * DSIBase setNotification/clearNotification: the listener is kept for updateMode/updateMainAudioType.
 */
public final class StandIn implements DSICarplay {
    private final CpRuntime rt;
    private volatile boolean active = true;
    private boolean touchDown;          // ASL thread only

    StandIn(CpRuntime rt) {
        this.rt = rt;
    }

    /** The catch of every method: report to CpRuntime, never throw into the factory. */
    private void fail(String where, Throwable t) {
        try {
            rt.fault(where, t);
        } catch (Throwable ignored) {
            // nothing may reach the HMI
        }
    }

    void deactivate() {
        active = false;
    }

    boolean isActive() {
        return active;
    }

    private boolean cmd(String line) {
        return active && rt.hmiCommand(line);
    }

    private void note(String line) {
        if (active) rt.hmiNote(line);
    }

    public void startService(ServiceConfiguration c) {
        try {
            if (!active) return;
            int w = c == null ? 0 : c.xResolution, h = c == null ? 0 : c.yResolution;
            rt.hmiStarted(w, h);
            // the car's day/night at the start: the factory sends requestNightMode only on a change while connected
            // (ASLHandler.handleDayNightMode), the current state only here (ServiceConfiguration.startInNightMode)
            if (c != null) cmd(c.startInNightMode ? "night 1" : "night 0");
        } catch (Throwable t) {
            fail("startService", t);
        }
    }

    public void postButtonEvent(int button, int state) {
        try {
            String c = buttonCommand(button, state);
            if (c != null) cmd(c);
            else note(new StringBuffer("postButtonEvent(").append(button).append(", ").append(state).append(") not mapped").toString());
        } catch (Throwable t) {
            fail("postButtonEvent", t);
        }
    }

    public void postTouchEvent(int source, int state, TouchEvent[] events) {
        try {
            if (!active) return;
            TouchEvent e = events != null && events.length > 0 ? events[0] : null;
            String c = touchCommand(state, e, touchDown);
            if (c == null) return;
            if (cmd(c)) touchDown = !c.startsWith("touch up");   // review M5: only a queued command changes the finger state
        } catch (Throwable t) {
            fail("postTouchEvent", t);
        }
    }

    public void postRotaryEvent(int steps) {
        try {
            if (steps == 0) return;
            int n = steps < -127 ? -127 : steps > 127 ? 127 : steps;
            cmd("knob rotate ".concat(String.valueOf(n)));
        } catch (Throwable t) {
            fail("postRotaryEvent", t);
        }
    }

    public void postCharacterEvent(int kind, String[] text) {
        try {
            note(new StringBuffer("postCharacterEvent(").append(kind).append(", ").append(text == null ? 0 : text.length)
                    .append(" strings): not supported, ignored").toString());
        } catch (Throwable t) {
            fail("postCharacterEvent", t);
        }
    }

    public void requestModeChange(ResourceRequest[] resources, AppStateRequest[] appStates, String reason) {
        try {
            if (active) rt.hmiModeChange(resources, appStates, reason);
        } catch (Throwable t) {
            fail("requestModeChange", t);
        }
    }

    public void responseUpdateMode(Resource[] resources, AppState[] appStates) {
        try {
            note(new StringBuffer("responseUpdateMode(").append(resources == null ? 0 : resources.length).append(" resources, ")
                    .append(appStates == null ? 0 : appStates.length).append(" app states)").toString());
        } catch (Throwable t) {
            fail("responseUpdateMode", t);
        }
    }

    public void responseBTDeactivation() {
        try {
            note("responseBTDeactivation()");
        } catch (Throwable t) {
            fail("responseBTDeactivation", t);
        }
    }

    public void requestUI(int ui) {
        try {
            String url = uiUrl(ui);
            if (active) rt.hmiRequestUi(url == null ? "showui" : "showui ".concat(url));
        } catch (Throwable t) {
            fail("requestUI", t);
        }
    }

    public void requestNightMode(boolean night) {
        try {
            cmd(night ? "night 1" : "night 0");
        } catch (Throwable t) {
            fail("requestNightMode", t);
        }
    }

    public void requestSIRIAction(int action) {
        try {
            if (action == SIRIACTION_START) cmd("siri down");
            else if (action == SIRIACTION_STOP) cmd("siri up");
            else note("requestSIRIAction(".concat(String.valueOf(action)).concat("): prewarm/other, ignored"));
        } catch (Throwable t) {
            fail("requestSIRIAction", t);
        }
    }

    public void responseUpdateMainAudioType(int granted) {
        try {
            if (active) rt.hmiAudioAnswer(granted);
        } catch (Throwable t) {
            fail("responseUpdateMainAudioType", t);
        }
    }

    public void requestUI2(String url) {
        try {
            String u = safeUrl(url);
            if (active) rt.hmiRequestUi(u == null ? "showui" : "showui ".concat(u));
        } catch (Throwable t) {
            fail("requestUI2", t);
        }
    }

    public void setNotification(int[] attributes, DSIListener listener) {
        listen(listener);
    }

    public void setNotification(int attribute, DSIListener listener) {
        listen(listener);
    }

    public void setNotification(DSIListener listener) {
        listen(listener);
    }

    public void clearNotification(int[] attributes, DSIListener listener) {
    }

    public void clearNotification(int attribute, DSIListener listener) {
    }

    public void clearNotification(DSIListener listener) {
    }

    private void listen(DSIListener listener) {
        try {
            if (active && listener != null) rt.hmiListener(listener);
        } catch (Throwable t) {
            fail("setNotification", t);
        }
    }

    // ---- mapping (static, host-tested) ---------------------------------------------------------------------------

    /** DSICarplay BUTTON_* with BUTTONSTATE_PRESSED (0) / RELEASED (1) -> an airplayd command, or null (not mapped or
     *  the half of the press that sends nothing). Clicks go out on the release, held keys on both halves. */
    static String buttonCommand(int button, int state) {
        boolean pressed = state == BUTTONSTATE_PRESSED;
        boolean released = state == BUTTONSTATE_RELEASED;
        if (!pressed && !released) return null;
        switch (button) {
            case BUTTON_SELECT: return pressed ? "knob down" : "knob up";
            case BUTTON_VOICE: return pressed ? "siri down" : "siri up";
            case BUTTON_LEFT: return pressed ? "knob nudge -1 0" : null;
            case BUTTON_RIGHT: return pressed ? "knob nudge 1 0" : null;
            case BUTTON_UP: return pressed ? "knob nudge 0 -1" : null;
            case BUTTON_DOWN: return pressed ? "knob nudge 0 1" : null;
            default: break;
        }
        if (!released) return null;
        switch (button) {
            case BUTTON_HOME: return "button home";
            case BUTTON_BACK: return "button back";
            case BUTTON_SKIP_FORWARD: case BUTTON_SEEK_FORWARD: return "button next";
            case BUTTON_SKIP_BACKWARD: case BUTTON_SEEK_BACKWARD: return "button prev";
            case BUTTON_ACCEPT_CALL: return "button hook";
            case BUTTON_END_CALL: return "button drop";
            case BUTTON_FLASH_CALL: return "button flash";
            case BUTTON_PLAY_PAUSE: return "button playpause";
            case BUTTON_PLAY: return "button play";
            case BUTTON_PAUSE: return "button pause";
            default: return null;   // BUTTON_PRIMARY/SECONDARY/UNKNOWN: no counterpart
        }
    }

    /** The factory ASLHandler.handleHmiSimpleTouchEvent sends postTouchEvent(1, 1 pressed or 0 released, {x, y});
     *  2 = two fingers pressed (the first finger is used). A press while down is a move. */
    static String touchCommand(int state, TouchEvent e, boolean down) {
        if (e == null) return null;
        String xy = String.valueOf(e.x).concat(" ").concat(String.valueOf(e.y));
        if (state == 1 || state == 2) return (down ? "touch move " : "touch down ").concat(xy);
        if (state == 0) return down ? "touch up ".concat(xy) : null;
        return null;
    }

    /** UI_* -> the requestUI URL of the phone (null: home, no URL). [unverified: the URLs a real phone accepts] */
    static String uiUrl(int ui) {
        switch (ui) {
            case UI_PHONE: return "mobilephone:";
            case UI_NAVIGATION: return "maps:";
            case UI_MEDIA: return "music:";
            case UI_MEDIA_NOWPLAYING: return "nowplaying:";
            default: return null;
        }
    }

    /** A URL for one command word: printable ASCII without spaces, at most 200 characters; else null. */
    static String safeUrl(String url) {
        if (url == null || url.length() == 0 || url.length() > 200) return null;
        for (int i = 0; i < url.length(); i++) {
            char c = url.charAt(i);
            if (c <= ' ' || c > '~') return null;
        }
        return url;
    }
}

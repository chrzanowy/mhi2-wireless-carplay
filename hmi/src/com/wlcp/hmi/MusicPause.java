/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * Every wireless session starts with the music paused (user decision 2026-12-23). Without this the music started in CarPlay
 * and stopped about 5 s later: iOS pauses the playing app when wl drops Bluetooth audio (HfpDrop.a2dp, which has to stay).
 * DESIGN.md "Music paused at the start of a session". One "button pause" to the phone when CarPlay music starts within
 * WINDOW_MS of the session going live; on 2026-12-23 the stream opened about 2 s before the HMI granted it the speakers.
 *
 * At most one pause per session id; none once the user touched the screen, a knob or a button in this session (it could
 * have been a play). Nothing is ever started again by wl. Poll thread only; any unexpected Throwable switches this part
 * off for the start.
 */
final class MusicPause {
    static final long WINDOW_MS = 6000L;

    /** What this part needs of the CarPlay side (CpRuntime). */
    interface Audio {
        /** Bit mask of the streams airplayd wants, by DSICarplay AUDIOTYPE_*. */
        int wants();

        /** Touches, knob, siri and button commands of the user so far. */
        int inputs();

        void pause();
    }

    private static final int MEDIA = 1 << 2;   // DSICarplay.AUDIOTYPE_MEDIA

    private final Audio audio;
    private final WlFiles files;
    private boolean off;
    private String sessionId;     // the last live session; kept while not live: the same id never pauses twice
    private long since;
    private int inputs;
    private boolean done;

    MusicPause(Audio audio, WlFiles files) {
        this.audio = audio;
        this.files = files;
    }

    /** One poll. s: the session WlState holds; live: our SI state is CONNECTED. Never throws. */
    void poll(Session s, boolean live, long now) {
        if (off) return;
        try {
            step(s, live, now);
        } catch (Throwable t) {
            off = true;
            log("OFF for this start: fault ".concat(String.valueOf(t)));
        }
    }

    private void step(Session s, boolean live, long now) {
        if (!live || s == null) return;
        if (!s.id.equals(sessionId)) {
            sessionId = s.id;
            since = now;
            inputs = audio.inputs();
            done = false;
        }
        if (done) return;
        if (now - since > WINDOW_MS || now < since) {
            done = true;
            return;
        }
        if (audio.inputs() != inputs) {
            done = true;
            log("the user touched the screen or a button first: the music is left alone");
            return;
        }
        if ((audio.wants() & MEDIA) == 0) return;
        done = true;
        audio.pause();
        log(new StringBuffer("music started with the session: pause sent to the phone, ").append(now - since)
                .append(" ms after the session went live").toString());
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | music ").append(text).toString());
        } catch (Throwable t) {
            // never
        }
    }

    boolean isOff() {
        return off;
    }
}

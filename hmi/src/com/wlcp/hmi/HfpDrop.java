/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * One profile (HFP or A2DP) of the session phone dropped while a wireless session lives, through the stock phone module.
 * Two uses:
 * HFP (hfp(), below) and A2DP (a2dp(): always on, no switch; issue #11 2026-12-17: the car reconnected A2DP and HFP to the
 * iPhone in the middle of a wireless session, iOS then sent the music to Bluetooth audio, which was not the car's source:
 * silence; DESIGN.md "A2DP drop"). For A2DP the switch and the call check below do not apply and the event keeps the
 * phone profiles (media true, phone false).
 *
 * HFP (V5-10, calls through CarPlay during a wireless session): with the switch file HFP_DROP_ON (next to the kill switch,
 * default absent = off) the session phone's hands-free profile is dropped once the session is live (BtPort.disconnectBt:
 * ASL_PHONE_DISCONNECT_BT, media kept). DESIGN.md "HFP drop". Rules for both (the switch and the call check: HFP only):
 *
 * - live = our SI state CONNECTED with a session (state=up); the first request goes SETTLE_MS after that;
 * - the address is the session file's bt= (the session phone), compared in both byte orders with the trusted devices
 *   of the HMI's phone module; only exactly one matching device counts, and its address is sent exactly as the HMI
 *   keeps it. No match: nothing (logged once, watched on); more than one: nothing for this session (logged);
 * - only while the profile is connected to that device (HFP: and no call line is in use);
 * - at most MAX_PER_SESSION (2) requests a session: the second only when the profile is seen connected again RETRY_MS after the
 *   first (back after it went away, or never went away), at most MAX_PER_START a start, MIN_GAP_MS apart;
 * - session end: nothing is restored (the profile comes back at the next ignition or when the phone connects again);
 * - poll thread only (WlRuntime.step); any unexpected Throwable switches this part off for the start; a failed read of
 *   the trusted list is retried next time; the address is never logged, only a short hash.
 */
final class HfpDrop {
    static final long SETTLE_MS = 3000L;
    static final long CHECK_MS = 2000L;
    static final long RETRY_MS = 10000L;
    static final long MIN_GAP_MS = 10000L;
    static final int MAX_PER_SESSION = 2;
    static final int MAX_PER_START = 8;

    private final BtPort bt;
    private final WlFiles files;
    /** true: A2DP (always on, column 2 of BtPort.trusted, event media=true phone=false, log "a2dp"); false: HFP */
    private final boolean media;
    private final String name;           // "HFP" / "A2DP" in the log text
    private final String tag;            // " | hfp " / " | a2dp "

    private boolean off;
    private String sessionId;        // the live session we act for; null: none
    private long liveSince;
    private long nextCheck;
    private int sent;                // requests this session
    private int sentTotal;           // requests this start
    private long lastSent = -1L;
    private boolean sawGone;         // the profile seen down after a request
    private boolean done;            // nothing more this session (ambiguous, limit)
    private boolean loggedSwitch, loggedMiss, loggedNotReady, loggedCall, loggedNotOn, loggedRead;

    private HfpDrop(BtPort bt, WlFiles files, boolean media) {
        this.bt = bt;
        this.files = files;
        this.media = media;
        this.name = media ? "A2DP" : "HFP";
        this.tag = media ? " | a2dp " : " | hfp ";
    }

    /** V5-10: HFP, behind HFP_DROP_ON (default off). */
    static HfpDrop hfp(BtPort bt, WlFiles files) {
        return new HfpDrop(bt, files, false);
    }

    /** A2DP: always on while WL runs (issue #11). */
    static HfpDrop a2dp(BtPort bt, WlFiles files) {
        return new HfpDrop(bt, files, true);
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

    private void step(Session s, boolean live, long now) throws Exception {
        if (!live || s == null || !s.up) {
            if (sessionId != null) {
                if (sent > 0) log("session ended: ".concat(name).concat(" not restored by wl (next ignition or the phone reconnects it)"));
                sessionId = null;
            }
            return;
        }
        if (!s.id.equals(sessionId)) {
            sessionId = s.id;
            liveSince = now;
            nextCheck = now + SETTLE_MS;
            sent = 0;
            sawGone = false;
            done = false;
            loggedSwitch = loggedMiss = loggedNotReady = loggedCall = loggedNotOn = loggedRead = false;
        }
        if (done || now < nextCheck) return;
        nextCheck = now + CHECK_MS;
        if (!media && !files.hfpDropOn()) {
            if (sent > 0 && !loggedSwitch) log("switch HFP_DROP_ON removed: no further request this session");
            loggedSwitch = true;
            return;
        }
        String[][] list;
        try {
            list = bt.trusted();
        } catch (Exception e) {
            if (!loggedRead) log("trusted devices not readable now (".concat(String.valueOf(e)).concat("): retried"));
            loggedRead = true;
            return;
        }
        if (list == null) {
            if (!loggedNotReady) log("phone module not ready: waiting");
            loggedNotReady = true;
            return;
        }
        String addr = s.address;
        String rev = reversed(addr);
        int matches = 0;
        String[] hit = null;
        for (int i = 0; i < list.length; i++) {
            String[] d = list[i];
            if (d == null || d.length < 2 || d[0] == null) continue;
            String n = Session.normalizeAddress(d[0]);
            if (n == null || !(n.equals(addr) || n.equals(rev))) continue;
            matches++;
            hit = d;
        }
        String ph = "phone#".concat(hash(addr));
        if (matches > 1) {
            done = true;
            log(new StringBuffer("session ").append(ph).append(" matches ").append(matches)
                    .append(" trusted devices (byte order ambiguous): nothing sent").toString());
            return;
        }
        if (matches == 0) {
            if (!loggedMiss) {
                log(new StringBuffer("session ").append(ph).append(" not among the ").append(list.length)
                        .append(" trusted devices (address forms ").append(shapes(list)).append("): nothing sent, watching")
                        .toString());
            }
            loggedMiss = true;
            return;
        }
        String raw = hit[0];
        int col = media ? 2 : 1;
        boolean on = hit.length > col && "1".equals(hit[col]);   // the profile of this drop is connected
        if (raw.trim().length() == 0) {   // cannot happen after normalizeAddress; an empty address means every phone
            done = true;
            log("empty trusted address: nothing sent");
            return;
        }
        if (!on) {
            if (sent > 0 && !sawGone) log(ph.concat(": ").concat(name).concat(" disconnected"));
            if (sent > 0) sawGone = true;
            else if (!loggedNotOn) log(ph.concat(": ").concat(name).concat(" not connected: nothing to drop, watching"));
            loggedNotOn = true;
            return;
        }
        if (sent >= MAX_PER_SESSION || sentTotal >= MAX_PER_START) {
            if (!done) log(ph.concat(": ").concat(name).concat(" connected again, request limit reached: left as it is this session"));
            done = true;
            return;
        }
        if (sent > 0 && now - lastSent < RETRY_MS) return;
        if (lastSent >= 0 && now - lastSent < MIN_GAP_MS) return;
        boolean call = false;
        if (!media) {   // A2DP carries no call: dropped under a call too
            try {
                call = bt.callActive();
            } catch (Exception e) {
                call = true;
            }
        }
        if (call) {
            if (!loggedCall) log(ph.concat(": call in progress (or unknown): waiting"));
            loggedCall = true;
            return;
        }
        bt.disconnectBt(raw, media, !media);
        sent++;
        sentTotal++;
        lastSent = now;
        log(new StringBuffer(sent == 1 ? "asked the phone module to drop ".concat(name).concat(" of ") : name.concat(" connected again (")
                .concat(sawGone ? "back" : "first request had no effect").concat("): asked once more for "))
                .append(ph).append(media ? " (ASL_PHONE_DISCONNECT_BT, phone profiles kept), " : " (ASL_PHONE_DISCONNECT_BT, media kept), ")
                .append(now - liveSince)
                .append(" ms after the session went live").toString());
        sawGone = false;
    }

    /** "AA:BB:CC:DD:EE:FF" -> "FF:EE:DD:CC:BB:AA". */
    static String reversed(String a) {
        if (a == null || a.length() != 17) return null;
        StringBuffer b = new StringBuffer();
        for (int i = 15; i >= 0; i -= 3) {
            if (b.length() > 0) b.append(':');
            b.append(a.charAt(i)).append(a.charAt(i + 1));
        }
        return b.toString();
    }

    /** FNV-1a 32 of the normalised address, 8 hex digits (logs never carry an address). */
    static String hash(String a) {
        int h = 0x811c9dc5;
        String n = a == null ? "" : a;
        for (int i = 0; i < n.length(); i++) {
            h ^= n.charAt(i);
            h *= 0x01000193;
        }
        String x = Integer.toHexString(h);
        while (x.length() < 8) x = "0".concat(x);
        return x;
    }

    /** The address forms of the trusted list without the digits, e.g. "17:,12" (length and separator). */
    static String shapes(String[][] list) {
        StringBuffer b = new StringBuffer();
        for (int i = 0; i < list.length && i < 6; i++) {
            String a = list[i] == null ? null : list[i][0];
            if (b.length() > 0) b.append(',');
            if (a == null) {
                b.append('-');
                continue;
            }
            b.append(a.length());
            for (int j = 0; j < a.length(); j++) {
                char c = a.charAt(j);
                boolean hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                if (!hex) {
                    b.append(c == ':' || c == '-' || c == ' ' || c == '.' ? c : '?');
                    break;
                }
            }
        }
        return b.length() == 0 ? "none" : b.toString();
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(tag).append(text)
                    .toString());
        } catch (Throwable t) {
            // never
        }
    }

    // ---- test access -------------------------------------------------------------------------------------------

    boolean isOff() {
        return off;
    }

    int sentTotal() {
        return sentTotal;
    }
}

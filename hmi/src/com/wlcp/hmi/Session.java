/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.UnsupportedEncodingException;

/**
 * One snapshot of the session file our daemons write (/ramdisk/wlcp/hmi/session, see DESIGN.md "IPC"):
 *
 *     v=1
 *     id=<session id, 1..32 of [A-Za-z0-9._-]>
 *     state=offered|up
 *     name=<phone name, UTF-8>
 *     bt=<phone Bluetooth address, 12 hex digits, ':' or '-' separators allowed>
 *
 * Anything else (unknown version, missing or bad id/state/bt, more than MAX_BYTES) is not a session. Unknown keys are
 * ignored, so the daemons can add keys without a new HMI package.
 *
 * Phase 2 keys (optional): route=a|b (b: our own receiver, the stand-in DSICarplay runs only then); the phone's modes as
 * airplayd writes them: screen=, audio=, call=, turns= (phone|car|none|?), speech= (none|speaking|recognizing|?); and
 * hotspot=want, which is also read from a file that is not a session (hotspotWanted), because the phone needs the hotspot
 * before it can start one; modereq=prio: airplayd's "modes" command takes the HMI's transfer priority as a 4th word;
 * oemui=N: how many requestUI commands the phone sent (its OEM icon tapped; 0 when absent or not 1..9 digits).
 */
public final class Session {
    public static final int MAX_BYTES = 1024;
    public static final int MAX_NAME = 48;

    public final String id;
    public final boolean up;
    public final String name;
    public final String address;
    /** Phase 2: "b" only when the daemons say route=b; the modes ("?" when not reported). */
    public String route = "";
    public String screen = "?", audio = "?", speech = "?", call = "?", turns = "?";
    /** airplayd takes "modes RES TYPE user|nice" (modereq=prio); older airplayd: only the three words. */
    public boolean modePrio;
    /** oemui=: the phone's requestUI count (OEM icon); 0 when absent. */
    public int oemUi;

    Session(String id, boolean up, String name, String address) {
        this.id = id;
        this.up = up;
        this.name = name;
        this.address = address;
    }

    public boolean routeB() {
        return "b".equals(route);
    }

    /** hotspot=want in a v=1 file of at most MAX_BYTES (a session or not). */
    public static boolean hotspotWanted(byte[] data, int length) {
        if (data == null || length <= 0 || length > MAX_BYTES) return false;
        String text;
        try {
            text = new String(data, 0, length, "UTF-8");
        } catch (UnsupportedEncodingException e) {
            return false;
        }
        String norm = "\n".concat(text.replace('\r', '\n')).concat("\n");
        return norm.indexOf("\nv=1\n") >= 0 && norm.indexOf("\nhotspot=want\n") >= 0;
    }

    static String word(String v) {
        if (v == null || v.length() == 0 || v.length() > 16) return "?";
        for (int i = 0; i < v.length(); i++) {
            char c = v.charAt(i);
            if (c < 'a' || c > 'z') return "?";
        }
        return v;
    }

    /** Parses the file content; null when it is not a valid session. */
    public static Session parse(byte[] data, int length) {
        if (data == null || length <= 0 || length > MAX_BYTES) return null;
        String text;
        try {
            text = new String(data, 0, length, "UTF-8");
        } catch (UnsupportedEncodingException e) {
            return null;
        }
        String v = null, id = null, state = null, name = null, bt = null;
        String route = null, screen = null, audio = null, speech = null, call = null, turns = null, modereq = null, oemui = null;
        int pos = 0;
        while (pos < text.length()) {
            int end = text.indexOf('\n', pos);
            if (end < 0) end = text.length();
            String line = text.substring(pos, end);
            pos = end + 1;
            if (line.endsWith("\r")) line = line.substring(0, line.length() - 1);
            int eq = line.indexOf('=');
            if (eq <= 0) continue;
            String key = line.substring(0, eq);
            String value = line.substring(eq + 1);
            if (key.equals("v")) v = value;
            else if (key.equals("id")) id = value;
            else if (key.equals("state")) state = value;
            else if (key.equals("name")) name = value;
            else if (key.equals("bt")) bt = value;
            else if (key.equals("route")) route = value;
            else if (key.equals("screen")) screen = value;
            else if (key.equals("audio")) audio = value;
            else if (key.equals("speech")) speech = value;
            else if (key.equals("call")) call = value;
            else if (key.equals("turns")) turns = value;
            else if (key.equals("modereq")) modereq = value;
            else if (key.equals("oemui")) oemui = value;
        }
        if (!"1".equals(v) || !validId(id)) return null;
        boolean up;
        if ("up".equals(state)) up = true;
        else if ("offered".equals(state)) up = false;
        else return null;
        String address = normalizeAddress(bt);
        if (address == null) return null;
        Session s = new Session(id, up, cleanName(name), address);
        s.route = "b".equals(route) ? "b" : "a".equals(route) ? "a" : "";
        s.screen = word(screen);
        s.audio = word(audio);
        s.speech = word(speech);
        s.call = word(call);
        s.turns = word(turns);
        s.modePrio = "prio".equals(modereq);
        s.oemUi = count(oemui);
        return s;
    }

    static int count(String v) {
        if (v == null || v.length() < 1 || v.length() > 9) return 0;
        for (int i = 0; i < v.length(); i++) {
            char c = v.charAt(i);
            if (c < '0' || c > '9') return 0;
        }
        return Integer.parseInt(v);
    }

    static boolean validId(String id) {
        if (id == null || id.length() < 1 || id.length() > 32) return false;
        for (int i = 0; i < id.length(); i++) {
            char c = id.charAt(i);
            boolean ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_'
                    || c == '-';
            if (!ok) return false;
        }
        return true;
    }

    /** 12 hex digits (separators ':' or '-' allowed) -> "AA:BB:CC:DD:EE:FF"; anything else -> null. */
    static String normalizeAddress(String bt) {
        if (bt == null || bt.length() > 17) return null;
        StringBuffer hex = new StringBuffer();
        for (int i = 0; i < bt.length(); i++) {
            char c = bt.charAt(i);
            if (c == ':' || c == '-') continue;
            if (c >= 'a' && c <= 'f') c = (char) (c - 'a' + 'A');
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return null;
            hex.append(c);
        }
        if (hex.length() != 12) return null;
        StringBuffer out = new StringBuffer();
        for (int i = 0; i < 12; i += 2) {
            if (i > 0) out.append(':');
            out.append(hex.charAt(i)).append(hex.charAt(i + 1));
        }
        return out.toString();
    }

    /** Printable characters only, at most MAX_NAME, trimmed; empty -> "iPhone". */
    static String cleanName(String name) {
        if (name == null) return "iPhone";
        StringBuffer out = new StringBuffer();
        for (int i = 0; i < name.length() && out.length() < MAX_NAME; i++) {
            char c = name.charAt(i);
            if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) || c == 0xfffd) continue;
            out.append(c);
        }
        String s = out.toString().trim();
        return s.length() == 0 ? "iPhone" : s;
    }

    /** Same address, ignoring case and separators. */
    static boolean sameAddress(String a, String b) {
        String x = normalizeAddress(a), y = normalizeAddress(b);
        return x != null && x.equals(y);
    }
}

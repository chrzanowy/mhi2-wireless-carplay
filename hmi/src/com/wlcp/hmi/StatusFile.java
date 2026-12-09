/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/** /ramdisk/wlcp/status (hmi/APP-DESIGN.md 2.2), written by wlcpd every second (or by the guard while wlcpd is down). */
final class StatusFile {
    static final int MAX = 2048;

    /** false: no status file (Off, "not running"). */
    boolean present;
    /** true: present but malformed (shown like a stale status). */
    boolean bad;
    String writer = "-";
    long hb = -1L;
    String ver = "-";
    /** off, waiting, connecting, connected or cable (anything else: off). */
    String state = "off";
    /** Decoded phone name or null. */
    String name;
    long applied;
    /** Error code or null. */
    String err;
    long errTsMs;
    long nowMs;

    static StatusFile parse(byte[] b) {
        StatusFile s = new StatusFile();
        if (b == null) return s;
        s.present = true;
        KvFile kv = KvFile.parse(b, MAX);
        if (kv == null) {
            s.bad = true;
            return s;
        }
        s.hb = KvFile.digits(kv.get("hb"), 18);
        if (s.hb < 0) s.bad = true;
        String w = kv.get("writer");
        if (w != null) s.writer = w;
        String v = kv.get("ver");
        if (v != null && v.length() > 0) s.ver = v;
        String st = kv.get("state");
        if (st != null && (st.equals("off") || st.equals("waiting") || st.equals("connecting") || st.equals("connected")
                || st.equals("cable"))) {
            s.state = st;
        } else {
            s.bad = true;
        }
        s.name = KvFile.pct(kv.get("name"));
        long a = KvFile.digits(kv.get("applied"), 9);
        s.applied = a < 0 ? 0 : a;
        String e = kv.get("err");
        s.err = e == null || e.equals("-") || e.length() == 0 ? null : e;
        long ts = KvFile.digits(kv.get("err_ts_ms"), 18);
        s.errTsMs = ts < 0 ? 0 : ts;
        long now = KvFile.digits(kv.get("now_ms"), 18);
        s.nowMs = now < 0 ? 0 : now;
        return s;
    }

    /** true while the error is current or younger than 5 minutes (guard errors carry no time: always current). */
    boolean errRecent() {
        if (err == null) return false;
        if (errTsMs == 0 || nowMs == 0) return true;
        return nowMs - errTsMs < 300000L;
    }
}

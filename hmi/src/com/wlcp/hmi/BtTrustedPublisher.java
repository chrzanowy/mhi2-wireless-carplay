/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * APP-DESIGN.md 2.4: the car's Bluetooth trusted list for wlcpd, /ramdisk/wlcp/bt-trusted.
 *
 *   v=1, hmi=<HMI start ms>, seq=<n>, complete=1, default=-, n=<count>, t0..t(n-1)=AA:BB:CC:DD:EE:FF
 *
 * - source: BtPort.trusted() (the phone module's trusted map, which the factory clears and refills IN PLACE at every
 *   updateTrustedDevices), read on the wl poll thread by WlRuntime, starting 30 s after the phone module's Bluetooth
 *   target was first seen; nothing here calls into Bluetooth;
 * - written only from a non-null read in which every address is well-formed, with 1..MAX addresses, after the same
 *   content was read twice in a row (an empty or partial read in the middle of the factory's refill is never published),
 *   and only when that content differs from the file written last (sorted, normalised addresses: the map order does not
 *   count);
 * - a stable empty list removes the file (list unknown: wlcpd never trusts an empty list, 2.6 rule 1);
 * - RAM file, addresses only, never a name; the factory default telephone is not read yet: default=-;
 * - wl off or detached: the file is removed (no listener data = no file). The switch BT_DELETE_WATCH_OFF (switchOff) and
 *   any Throwable switch this part off for the start and remove the file.
 */
final class BtTrustedPublisher {
    static final String PATH = "/ramdisk/wlcp/bt-trusted";
    static final int MAX = 32;   // wlcpd's WLCP_TRUSTED_MAX

    private final WlFiles files;
    private final String path;
    private final long hmi;

    private boolean off;
    private int seq;
    private String[] last;          // the previous read (normalised, sorted); null: none or unusable
    private String[] published;     // the content of the file written last; null: no file of ours
    private boolean removed;        // no file at path (false at start: a file of an earlier HMI start goes at clear)
    private boolean loggedBad;

    BtTrustedPublisher(WlFiles files, String path, long hmi) {
        this.files = files;
        this.path = path;
        this.hmi = hmi;
    }

    /** One read of the poll thread: raw = BtPort.trusted() (null: not readable now). Never throws. */
    void poll(String[][] raw) {
        if (off || raw == null) return;
        try {
            String[] cur = normalise(raw);
            if (cur == null) {
                if (!loggedBad) log("trusted list with an address of unknown form or more than 32 entries: not published");
                loggedBad = true;
                last = null;
                return;
            }
            boolean stable = last != null && same(cur, last);
            last = cur;
            if (!stable) return;
            if (cur.length == 0) {
                if (!removed) {
                    files.delete(path);
                    removed = true;
                    published = null;
                    log("trusted list empty: bt-trusted removed (list unknown)");
                }
                return;
            }
            if (published != null && same(cur, published)) return;
            seq++;
            StringBuffer b = new StringBuffer("v=1\nhmi=").append(hmi).append("\nseq=").append(seq)
                    .append("\ncomplete=1\ndefault=-\nn=").append(cur.length).append('\n');
            for (int i = 0; i < cur.length; i++) b.append('t').append(i).append('=').append(cur[i]).append('\n');
            if (files.writeAtomic(path, b.toString())) {
                published = cur;
                removed = false;
                log(new StringBuffer("bt-trusted seq=").append(seq).append(", ").append(cur.length).append(" phone(s)").toString());
            } else {
                log("bt-trusted not written: tried again at the next read");
            }
        } catch (Throwable t) {
            off = true;
            log("OFF for this start: fault ".concat(String.valueOf(t)));
            removeQuietly();
        }
    }

    /** The switch BT_DELETE_WATCH_OFF: off for this start, the file goes. */
    void switchOff() {
        if (off) return;
        off = true;
        last = null;
        published = null;
        removeQuietly();
        log("OFF for this start: switch BT_DELETE_WATCH_OFF");
    }

    /** wl detached or off: no listener data any more = no file. The next attach publishes again (seq goes on). */
    void clear() {
        last = null;
        published = null;
        removeQuietly();
    }

    private void removeQuietly() {
        try {
            if (!removed) files.delete(path);
            removed = true;
        } catch (Throwable t) {
            // nothing
        }
    }

    /** Normalised (AA:BB:CC:DD:EE:FF), unique, sorted; null when an address is not one or the list is too long. */
    static String[] normalise(String[][] raw) {
        String[] out = new String[raw.length];
        int n = 0;
        for (int i = 0; i < raw.length; i++) {
            if (raw[i] == null || raw[i].length < 1) return null;
            String a = Session.normalizeAddress(raw[i][0]);
            if (a == null) return null;
            boolean dup = false;
            for (int j = 0; j < n; j++) if (out[j].equals(a)) dup = true;
            if (!dup) out[n++] = a;
        }
        if (n > MAX) return null;
        String[] r = new String[n];
        System.arraycopy(out, 0, r, 0, n);
        for (int i = 1; i < n; i++) {   // insertion sort (no java.util.Arrays needed)
            String x = r[i];
            int j = i - 1;
            while (j >= 0 && r[j].compareTo(x) > 0) {
                r[j + 1] = r[j];
                j--;
            }
            r[j + 1] = x;
        }
        return r;
    }

    static boolean same(String[] a, String[] b) {
        if (a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) if (!a[i].equals(b[i])) return false;
        return true;
    }

    private void log(String text) {
        try {
            files.log(new StringBuffer().append(System.currentTimeMillis() % 100000000L).append(" | bttrusted ").append(text)
                    .toString());
        } catch (Throwable t) {
            // never
        }
    }

    // ---- test access -------------------------------------------------------------------------------------------

    boolean isOff() {
        return off;
    }

    int seq() {
        return seq;
    }
}

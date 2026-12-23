/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.File;

/**
 * /mnt/persist/wlcp/settings (hmi/APP-DESIGN.md 2.1): the same parser rules as wlcpd and the guard (shared fixtures in
 * test/fixtures/settings), and the app's write rule (lock, .new, fsync, rename, read back).
 */
final class SettingsFile {
    static final int MAX = 1024;
    static final long LOCK_STALE_MS = 5000L;

    static final int K_WIRELESS = 0, K_AUTO = 1, K_PHONES = 2, K_HOTSPOT = 3;

    /** false: the file is there but damaged (defaults are in use, E_SETTINGS). */
    boolean ok = true;
    /** false: no file (defaults, today's behaviour). */
    boolean present;
    long seq;
    boolean wireless = true;
    /** 1 on, 0 off, -1 no key (the BT_CLIENT_ON marker stays GEM-managed). */
    int autoConnect = -1;
    boolean phonesDefault;
    boolean hotspotStart = true;

    /** null = no file; KvFile.IO_ERROR = unreadable (treated as damaged here; the runtime keeps its last settings). */
    static SettingsFile parse(byte[] b) {
        SettingsFile s = new SettingsFile();
        if (b == null) return s;
        s.present = true;
        KvFile kv = KvFile.parse(b, MAX);
        SettingsFile t = new SettingsFile();
        t.present = true;
        if (kv == null || kv.keyCount("v") != 0 || !t.apply(kv)) {
            s.ok = false;
            return s;
        }
        return t;
    }

    private boolean apply(KvFile kv) {
        for (int i = 0; i < kv.count; i++) {
            String k = kv.keys[i];
            String v = kv.values[i];
            if (k.equals("seq")) {
                long n = KvFile.digits(v, 9);
                if (n < 0) return false;
                seq = n;
            } else if (k.equals("wireless")) {
                int o = onOff(v);
                if (o < 0) return false;
                wireless = o == 1;
            } else if (k.equals("auto_connect")) {
                int o = onOff(v);
                if (o < 0) return false;
                autoConnect = o;
            } else if (k.equals("hotspot_start")) {
                int o = onOff(v);
                if (o < 0) return false;
                hotspotStart = o == 1;
            } else if (k.equals("phones")) {
                if (v.equals("all")) phonesDefault = false;
                else if (v.equals("default")) phonesDefault = true;
                else return false;
            }
        }
        return true;
    }

    private static int onOff(String v) {
        if (v.equals("on")) return 1;
        if (v.equals("off")) return 0;
        return -1;
    }

    /** The value of one key as the app shows it: 1 = On / Default phone only, 0 = Off / All phones. */
    int value(int key, boolean btClientOn) {
        switch (key) {
            case K_WIRELESS: return wireless ? 1 : 0;
            case K_AUTO: return autoConnect >= 0 ? autoConnect : btClientOn ? 1 : 0;
            case K_PHONES: return phonesDefault ? 1 : 0;
            default: return hotspotStart ? 1 : 0;
        }
    }

    String text() {
        StringBuffer b = new StringBuffer(160);
        b.append("v=1\nseq=").append(seq);
        b.append("\nwireless=").append(wireless ? "on" : "off");
        if (autoConnect >= 0) b.append("\nauto_connect=").append(autoConnect == 1 ? "on" : "off");
        b.append("\nphones=").append(phonesDefault ? "default" : "all");
        b.append("\nhotspot_start=").append(hotspotStart ? "on" : "off");
        return b.append('\n').toString();
    }

    /**
     * One user choice written to dir/settings: lock dir/settings.lock (create-exclusive; a stale one, see lockStale, is
     * removed once), read the current file (damaged or missing: defaults), seq + 1, the change, settings.new, fsync, rename,
     * read back and compare. false = not saved (the old file stays). One write at a time in this HMI (writeMutex): called by
     * the app's worker threads only, never by a thread of the HMI, which must not wait for the flash.
     */
    static boolean write(String dir, int key, int value) {
        synchronized (writeMutex) {
            return writeLocked(dir, key, value);
        }
    }

    private static final Object writeMutex = new Object();

    private static boolean writeLocked(String dir, int key, int value) {
        File lock = new File(dir, "settings.lock");
        if (!takeLock(lock)) return false;
        try {
            String path = new File(dir, "settings").getPath();
            byte[] cur = KvFile.read(path, MAX);
            if (cur == KvFile.IO_ERROR) return false;
            SettingsFile s = parse(cur);
            if (!s.ok) s = new SettingsFile();
            s.seq = s.seq >= 999999999L ? 1 : s.seq + 1;
            switch (key) {
                case K_WIRELESS: s.wireless = value == 1; break;
                case K_AUTO: s.autoConnect = value == 1 ? 1 : 0; break;
                case K_PHONES: s.phonesDefault = value == 1; break;
                default: s.hotspotStart = value == 1; break;
            }
            byte[] data = KvFile.ascii(s.text());
            if (!KvFile.writeAtomic(path, data)) return false;
            byte[] back = KvFile.read(path, MAX);
            if (back == null || back.length != data.length) return false;
            for (int i = 0; i < data.length; i++) {
                if (back[i] != data[i]) return false;
            }
            return true;
        } finally {
            lock.delete();
        }
    }

    /**
     * 5 s old or older, or dated 5 s or more in the future: the unit's clock was set back after it was made, and without this
     * rule it would block every save until the clock catches up. Less than 5 s ahead (rounded mtime) counts as live. now must
     * be read after mtime: an old now makes a lock made meanwhile look like one of the future.
     */
    static boolean lockStale(long mtime, long now) {
        long age = now - mtime;
        return age >= LOCK_STALE_MS || age <= -LOCK_STALE_MS;
    }

    private static boolean takeLock(File lock) {
        for (int i = 0; i < 2; i++) {
            try {
                if (lock.createNewFile()) return true;
            } catch (java.io.IOException e) {
                return false;
            }
            long m = lock.lastModified();
            if (i > 0 || m == 0L || !lockStale(m, System.currentTimeMillis())) return false;
            lock.delete();
        }
        return false;
    }
}

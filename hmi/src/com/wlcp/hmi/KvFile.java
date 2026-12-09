/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;

/**
 * The versioned key=value files of the settings app (hmi/APP-DESIGN.md section 2): reading with a size cap, the strict
 * line rules of wlcpd's parser (wlcpd/wlcp_app.c kv_v1/kv_next), writing as .new + fsync + rename. J9 CDC 1.1 only.
 */
final class KvFile {
    /** Result of read() for a file that exists but cannot be read (not the same as a missing file). */
    static final byte[] IO_ERROR = new byte[0];

    final String[] keys;
    final String[] values;
    final int count;

    private KvFile(String[] keys, String[] values, int count) {
        this.keys = keys;
        this.values = values;
        this.count = count;
    }

    /** The value of the first line with this key, or null. */
    String get(String key) {
        for (int i = 0; i < count; i++) {
            if (keys[i].equals(key)) return values[i];
        }
        return null;
    }

    /** The whole file when it has at most max bytes; a larger one: max + 1 bytes (callers refuse it); null: no file;
     *  IO_ERROR: it exists but could not be read. */
    static byte[] read(String path, int max) {
        File f = new File(path);
        if (!f.exists()) return null;
        FileInputStream in = null;
        try {
            in = new FileInputStream(f);
            byte[] buf = new byte[max + 1];
            int n = 0;
            while (n < buf.length) {
                int r = in.read(buf, n, buf.length - n);
                if (r < 0) break;
                n += r;
            }
            byte[] out = new byte[n];
            System.arraycopy(buf, 0, out, 0, n);
            return out;
        } catch (IOException e) {
            return f.exists() ? IO_ERROR : null;
        } finally {
            if (in != null) {
                try {
                    in.close();
                } catch (IOException e) {
                    // nothing to do
                }
            }
        }
    }

    /**
     * Parses with wlcpd's rules: the first physical line exactly "v=1" (no blank line or CR before it), no NUL anywhere,
     * blank lines skipped, every other line has a '=' after a non-empty key and no control character (TAB, CR...).
     * null = malformed. A second "v" line is kept as a key; callers that forbid it check keyCount("v").
     */
    static KvFile parse(byte[] b, int max) {
        if (b == null || b == IO_ERROR || b.length > max) return null;
        int n = b.length;
        for (int i = 0; i < n; i++) {
            if (b[i] == 0) return null;
        }
        int off;
        if (n == 3 && b[0] == 'v' && b[1] == '=' && b[2] == '1') off = 3;
        else if (n >= 4 && b[0] == 'v' && b[1] == '=' && b[2] == '1' && b[3] == '\n') off = 4;
        else return null;
        int lines = 1;
        for (int i = off; i < n; i++) {
            if (b[i] == '\n') lines++;
        }
        String[] k = new String[lines];
        String[] v = new String[lines];
        int c = 0;
        while (off < n) {
            int s = off;
            int e = s;
            while (e < n && b[e] != '\n') e++;
            off = e < n ? e + 1 : e;
            if (e == s) continue;
            int eq = -1;
            for (int i = s; i < e; i++) {
                int ch = b[i] & 0xff;
                if (ch < 0x20 || ch == 0x7f) return null;
                if (ch == '=' && eq < 0) eq = i;
            }
            if (eq <= s) return null;
            k[c] = latin1(b, s, eq - s);
            v[c] = latin1(b, eq + 1, e - eq - 1);
            c++;
        }
        return new KvFile(k, v, c);
    }

    int keyCount(String key) {
        int r = 0;
        for (int i = 0; i < count; i++) {
            if (keys[i].equals(key)) r++;
        }
        return r;
    }

    private static String latin1(byte[] b, int off, int len) {
        char[] c = new char[len];
        for (int i = 0; i < len; i++) c[i] = (char) (b[off + i] & 0xff);
        return new String(c);
    }

    /** Decimal digits only, 1..maxLen of them, as a long; -1 otherwise. */
    static long digits(String v, int maxLen) {
        if (v == null || v.length() == 0 || v.length() > maxLen) return -1L;
        long r = 0;
        for (int i = 0; i < v.length(); i++) {
            char ch = v.charAt(i);
            if (ch < '0' || ch > '9') return -1L;
            r = r * 10 + (ch - '0');
        }
        return r;
    }

    /** Writes path.new, fsync, renames it over path; true when the rename worked. */
    static boolean writeAtomic(String path, byte[] data) {
        File tmp = new File(path.concat(".new"));
        FileOutputStream out = null;
        try {
            out = new FileOutputStream(tmp);
            out.write(data);
            out.getFD().sync();
            out.close();
            out = null;
            return tmp.renameTo(new File(path));
        } catch (IOException e) {
            return false;
        } finally {
            if (out != null) {
                try {
                    out.close();
                } catch (IOException e) {
                    // nothing to do
                }
            }
        }
    }

    static byte[] ascii(String s) {
        byte[] b = new byte[s.length()];
        for (int i = 0; i < b.length; i++) b[i] = (byte) s.charAt(i);
        return b;
    }

    /** Percent-decoded UTF-8 (the name values of status, phones and peer-seen); a bad escape -> null. */
    static String pct(String v) {
        if (v == null || v.equals("-")) return null;
        byte[] out = new byte[v.length()];
        int n = 0;
        for (int i = 0; i < v.length(); i++) {
            char ch = v.charAt(i);
            if (ch == '%') {
                if (i + 2 >= v.length()) return null;
                int h = hex(v.charAt(i + 1));
                int l = hex(v.charAt(i + 2));
                if (h < 0 || l < 0) return null;
                out[n++] = (byte) (h << 4 | l);
                i += 2;
            } else {
                out[n++] = (byte) ch;
            }
        }
        try {
            return new String(out, 0, n, "UTF-8");
        } catch (IOException e) {
            return null;
        }
    }

    static int hex(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    /** "AA:BB:CC:DD:EE:FF" from 12 hex digits or 6 pairs with ':' or '-'; null otherwise. */
    static String bt(String in) {
        if (in == null) return null;
        int step;
        if (in.length() == 12) step = 2;
        else if (in.length() == 17) step = 3;
        else return null;
        char[] o = new char[17];
        for (int i = 0; i < 6; i++) {
            int p = i * step;
            int h = hex(in.charAt(p));
            int l = hex(in.charAt(p + 1));
            if (h < 0 || l < 0) return null;
            if (step == 3 && i < 5 && in.charAt(p + 2) != in.charAt(2)) return null;
            if (step == 3 && i < 5 && in.charAt(p + 2) != ':' && in.charAt(p + 2) != '-') return null;
            o[i * 3] = "0123456789ABCDEF".charAt(h);
            o[i * 3 + 1] = "0123456789ABCDEF".charAt(l);
            if (i < 5) o[i * 3 + 2] = ':';
        }
        return new String(o);
    }

    /** The same address with the byte order reversed (normalised form in and out). */
    static String btReversed(String norm) {
        StringBuffer b = new StringBuffer(17);
        for (int i = 5; i >= 0; i--) {
            b.append(norm.substring(i * 3, i * 3 + 2));
            if (i > 0) b.append(':');
        }
        return b.toString();
    }
}

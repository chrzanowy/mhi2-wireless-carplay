/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * The data of the phones view (hmi/APP-DESIGN.md 1.7), read only: wlcpd's /mnt/persist/wlcp/phones (2.5), airplayd's
 * peers file (count and identifiers only) and wl's own /ramdisk/wlcp/bt-trusted (2.4).
 */
final class PhonesFile {
    static final int MAX = 4096, MAX_PEERS = 8192, MAX_TRUSTED = 2048, MAX_ENTRIES = 16;

    int n;
    final String[] bt = new String[MAX_ENTRIES];
    final String[] peer = new String[MAX_ENTRIES];
    final String[] name = new String[MAX_ENTRIES];
    final int[] miss = new int[MAX_ENTRIES];
    final boolean[] del = new boolean[MAX_ENTRIES];
    boolean fall;

    /** null bytes (no file) or a damaged file: no entries. */
    static PhonesFile parse(byte[] b) {
        PhonesFile p = new PhonesFile();
        KvFile kv = KvFile.parse(b, MAX);
        if (kv == null) return p;
        long n = KvFile.digits(kv.get("n"), 2);
        if (n < 0) return p;
        if (n > MAX_ENTRIES) n = MAX_ENTRIES;
        for (int i = 0; i < n; i++) {
            String pre = "p".concat(String.valueOf(i)).concat(".");
            String a = KvFile.bt(kv.get(pre.concat("bt")));
            if (a == null) continue;
            int j = p.n++;
            p.bt[j] = a;
            String pe = kv.get(pre.concat("peer"));
            p.peer[j] = pe == null || pe.equals("-") || pe.length() == 0 ? null : pe.toLowerCase();
            long m = KvFile.digits(kv.get(pre.concat("miss")), 3);
            p.miss[j] = m < 0 ? 0 : (int) m;
            p.del[j] = "1".equals(kv.get(pre.concat("del")));
            p.name[j] = KvFile.pct(kv.get(pre.concat("name")));
        }
        p.fall = "1".equals(kv.get("fall"));
        return p;
    }

    /** The identifiers (lower-case hex) of airplayd's peers file, one "<hex id> <64 hex key>" per line; no file: none;
     *  null: the file exists but cannot be read (count unknown). */
    static String[] peers(byte[] b) {
        if (b == KvFile.IO_ERROR) return null;
        if (b == null) return new String[0];
        if (b.length > MAX_PEERS) return null;
        String[] ids = new String[32];
        int c = 0;
        int off = 0;
        while (off < b.length && c < ids.length) {
            int s = off;
            int e = s;
            while (e < b.length && b[e] != '\n') e++;
            off = e + 1;
            int end = e;
            if (end > s && b[end - 1] == '\r') end--;
            int sp = -1;
            for (int i = s; i < end; i++) {
                if (b[i] == ' ') {
                    sp = i;
                    break;
                }
            }
            if (sp <= s || (sp - s) % 2 != 0 || end - sp - 1 != 64 || !hex(b, s, sp) || !hex(b, sp + 1, end)) continue;
            char[] id = new char[sp - s];
            for (int i = 0; i < id.length; i++) id[i] = Character.toLowerCase((char) b[s + i]);
            ids[c++] = new String(id);
        }
        String[] out = new String[c];
        System.arraycopy(ids, 0, out, 0, c);
        return out;
    }

    private static boolean hex(byte[] b, int from, int to) {
        for (int i = from; i < to; i++) {
            if (KvFile.hex((char) b[i]) < 0) return false;
        }
        return true;
    }

    /** The normalised addresses of a well-formed bt-trusted with complete=1 whose hmi is this HMI start (hmi 0: any);
     *  null = no confirmed list (the view shows "?"). */
    static String[] trusted(byte[] b, long hmi) {
        KvFile kv = KvFile.parse(b, MAX_TRUSTED);
        if (kv == null || !"1".equals(kv.get("complete"))) return null;
        long h = KvFile.digits(kv.get("hmi"), 18);
        if (h < 0 || (hmi != 0 && h != hmi)) return null;
        long n = KvFile.digits(kv.get("n"), 2);
        if (n < 0 || n > 32) return null;
        String[] out = new String[(int) n];
        for (int i = 0; i < n; i++) {
            out[i] = KvFile.bt(kv.get("t".concat(String.valueOf(i))));
            if (out[i] == null) return null;
        }
        return out;
    }

    /** Whether the list holds the address in either byte order. */
    static boolean listed(String[] list, String a) {
        String r = KvFile.btReversed(a);
        for (int i = 0; i < list.length; i++) {
            if (list[i].equals(a) || list[i].equals(r)) return true;
        }
        return false;
    }
}

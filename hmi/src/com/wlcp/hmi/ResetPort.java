/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.io.File;

/**
 * "Restart wireless CarPlay": the guard's reset request (hmi/DESIGN.md "Reset request", the same file the GEM button
 * "WL Reset Wireless CarPlay" writes): reset.request.new with v=1, seq, from=hmi, renamed to reset.request; the answer
 * reset.result carries the seq.
 */
final class ResetPort {
    private ResetPort() {
    }

    /** true when the request file is in place. seq: 1..999999999. */
    static boolean request(String ramDir, long seq) {
        String path = new File(ramDir, "reset.request").getPath();
        String text = new StringBuffer("v=1\nseq=").append(seq).append("\nfrom=hmi\n").toString();
        return KvFile.writeAtomic(path, KvFile.ascii(text));
    }

    /** The seq of reset.result, -1 without a well-formed one. */
    static long resultSeq(byte[] b) {
        KvFile kv = KvFile.parse(b, 512);
        if (kv == null) return -1L;
        return KvFile.digits(kv.get("seq"), 9);
    }
}

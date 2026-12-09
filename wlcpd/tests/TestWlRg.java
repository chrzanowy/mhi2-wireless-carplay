/* SPDX-License-Identifier: GPL-3.0-or-later
 * Semantic check of wlcpd's route guidance mailbox (wlcp_rg.c) through the rg bridge's own reader: test_rg's step-N.bin are
 * read with MailboxReader + LiveModel (the classes of pmcp-rg.jar) and the frames checked for arrow, distance, destination,
 * road name and lanes, as TestAaRg does for the Android Auto hook. Run by tests/run_rg_consumer.sh. */
package com.cpmap.rgi;

import java.io.*;
import java.nio.file.*;

public final class TestWlRg {
    static int fails, checks;
    static void check(boolean c, String m) { checks++; System.out.println((c ? "ok     " : "FAILED ") + m); if (!c) fails++; }
    public static void main(String[] a) throws Exception {
        String dir = a[0];
        Path cur = Paths.get(dir, "cur.bin");
        MailboxReader r = new MailboxReader(cur.toString());
        final int N = 8;
        LiveModel.Frame[] f = new LiveModel.Frame[N];
        boolean[] fresh = new boolean[N];
        for (int i = 0; i < N; i++) {
            Files.copy(Paths.get(dir, "step-" + i + ".bin"), cur, StandardCopyOption.REPLACE_EXISTING);
            f[i] = r.next(1000L * (i + 1));
            fresh[i] = f[i] != null;
            if (f[i] == null) f[i] = r.model.frame();
            System.out.println("step " + i + (fresh[i] ? "" : " (same serial)") + ": active=" + f[i].active + " main=" + f[i].main
                + " dir=" + f[i].direction + " m=" + f[i].meters + " rem=" + f[i].remainingMeters + "/" + f[i].remainingSeconds
                + " road='" + f[i].currentRoad + "' lanes=" + f[i].lanes.length + " progress=" + f[i].progress);
        }
        for (int i = 0; i < N; i++) check(fresh[i], i + " every step is a new serial (no file rejected)");
        check(!f[0].active, "0 baseline: not active");
        check(f[1].active && f[1].main == 13 && f[1].direction == 64 && f[1].meters == 250
            && f[1].remainingMeters == 12000 && f[1].remainingSeconds == 900, "1 left turn arrow, 250 m, destination 12000 m / 900 s");
        check(f[2].active && f[2].main == 13 && f[2].direction == 64 && f[2].meters == 120
            && f[2].remainingMeters == 11870 && f[2].remainingSeconds == 890, "2 same arrow, 120 m, 11870 m / 890 s");
        check(f[3].active && f[3].main == 13 && f[3].meters == 120 && f[3].progress == f[2].progress, "3 heartbeat: same frame, no progress");
        check(f[4].active && f[4].main == 13 && f[4].direction == 192 && f[4].meters == 300 && "Main Street".equals(f[4].currentRoad)
            && f[4].remainingMeters == 11500, "4 right turn, 300 m, road name");
        check(f[5].active && f[5].main == 13 && f[5].direction == 192 && f[5].meters == 200 && f[5].lanes.length == 2
            && f[5].lanes[0].direction == 64 && f[5].lanes[0].recommendation == 0
            && f[5].lanes[1].direction == 0 && f[5].lanes[1].recommendation == 2, "5 lanes: left, straight preferred");
        check(f[6].active && f[6].main == 21 && f[6].direction == 192 && f[6].meters == 80 && f[6].lanes.length == 0,
            "6 roundabout exit to the right, 80 m, lanes off");
        check(!f[7].active && f[7].remainingMeters == -1, "7 session end: route state 0, not active");
        System.out.println("WLRG checks=" + checks + " failed=" + fails);
        System.exit(fails == 0 ? 0 : 1);
    }
}

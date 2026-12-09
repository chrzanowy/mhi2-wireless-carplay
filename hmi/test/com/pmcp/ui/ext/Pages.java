/* SPDX-License-Identifier: GPL-3.0-or-later. Host test only: a fake of pmcp-ui's Pages (request) for TestCp. Never in the
   wl JAR. */
package com.pmcp.ui.ext;

public final class Pages {
    /** 0 refused, 1 recorded, 2 throws. */
    public static int mode;
    public static int calls;
    public static String last;

    private Pages() {
    }

    public static boolean request(String id) {
        calls++;
        last = id;
        if (mode == 2) throw new IllegalStateException("boom");
        return mode == 1;
    }
}

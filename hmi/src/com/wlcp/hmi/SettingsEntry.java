/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import com.pmcp.ui.ext.MenuExtension;
import com.pmcp.ui.ext.MenuHost;

/**
 * The "Wireless CarPlay" entry under App-Connect -> Settings through pmcp-ui's extension point (hmi/APP-DESIGN.md
 * 4.1), found by pmcp-ui with Class.forName. API 2 (scrolling pages, up to 24 rows) when the pmcp-ui on the unit has it
 * (its interface com.pmcp.ui.ext.Page2 loads), else API 1: one wl JAR for both pmcp-ui versions (an API 1 pmcp-ui
 * skips an extension that says 2). Load-safe by construction: no static fields, no static initializer, an
 * empty constructor, and no wl type anywhere in it: the page logic AppView is created by name and used only as a
 * MenuExtension (the class-version-46 verifier loads classes it has to merge or check, so a wl type here could fail the
 * load itself). Loading it and apiVersion()/id() never need the rest of wl. Any
 * Throwable, also a missing wl class, switches the app off for this HMI start and logs one line through the host.
 */
public final class SettingsEntry implements MenuExtension {
    private MenuExtension view;

    public SettingsEntry() {
    }

    public int apiVersion() {
        return hostApi();
    }

    /** 2 when pmcp-ui's API 2 interface Page2 is on the class path, else 1 (also on any Throwable). By name only: no
     *  Page2 type is referenced anywhere in wl, so an API 1 pmcp-ui never has to resolve it. */
    static int hostApi() {
        try {
            Class.forName("com.pmcp.ui.ext.Page2");
            return 2;
        } catch (Throwable t) {
            return 1;
        }
    }

    public String id() {
        return "wlcp";
    }

    public void attach(MenuHost h) {
        try {
            MenuExtension v = (MenuExtension) Class.forName("com.wlcp.hmi.AppView").newInstance();
            view = v;
            v.attach(h);
        } catch (Throwable t) {
            view = null;
            try {
                h.log("app off: ".concat(String.valueOf(t)));
            } catch (Throwable ignored) {
                // the host's log is best effort
            }
        }
    }

    public void refresh() {
        MenuExtension v = view;
        if (v != null) v.refresh();
    }

    public void detach() {
        MenuExtension v = view;
        view = null;
        if (v != null) v.detach();
    }

    public void failure() {
        MenuExtension v = view;
        view = null;
        if (v != null) v.failure();
    }
}

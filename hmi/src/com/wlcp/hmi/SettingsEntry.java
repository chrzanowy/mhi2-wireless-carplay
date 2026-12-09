/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import com.pmcp.ui.ext.MenuExtension;
import com.pmcp.ui.ext.MenuHost;

/**
 * The "Wireless CarPlay" entry under App-Connect -> Settings through pmcp-ui's extension point API 1 (hmi/APP-DESIGN.md
 * 4.1), found by pmcp-ui with Class.forName. Load-safe by construction: no static fields, no static initializer, an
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
        return 1;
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

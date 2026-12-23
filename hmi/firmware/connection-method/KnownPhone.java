/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended;

/**
 * The entries of the factory's list of known phones, whose accessors have other names on other firmwares. One source per naming
 * (hmi/firmware/), chosen by hmi.api of the firmware profile; all have the same four methods.
 * This one: getLastConnectionMethod / isBlacklisted (MU1161, MU1367).
 */
final class KnownPhone {
    private KnownPhone() {
    }

    /** The connection method used last (4 = CarPlay). */
    static int lastMethod(DeviceASLExtended d) {
        return d.getLastConnectionMethod();
    }

    static void setLastMethod(DeviceASLExtended d, int method) {
        d.setLastConnectionMethod(method);
    }

    static boolean blocked(DeviceASLExtended d) {
        return d.isBlacklisted();
    }

    static void setBlocked(DeviceASLExtended d, boolean blocked) {
        d.setBlacklisted(blocked);
    }
}

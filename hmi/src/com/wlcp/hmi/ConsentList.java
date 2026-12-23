/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended;
import de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationHelper;
import de.vw.mib.asl.internal.smartphoneintegration.persistence.SmartPhoneIntegrationPersistence;
import de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget;

/**
 * Read only: the factory SI last-connected list (the CarPlay consent list, newest first, at most 10) for the settings app's
 * "CarPlay consent list" page. Factory API as in FactorySi.ensureKnown (javap, lsd-mu1161.jar):
 * SmartPhoneIntegrationHelper.getTarget().getPersistence().getLastConnectedDevicesList() returns a copy (ArrayList.toArray).
 * Nothing is changed. The persisted entries carry no name (fromStreamInternal reads address and methods only).
 */
final class ConsentList {
    private ConsentList() {
    }

    static final class Entry {
        final String name;
        final String address;
        final int lastMethod;
        final boolean blacklisted;

        Entry(String name, String address, int lastMethod, boolean blacklisted) {
            this.name = name;
            this.address = address;
            this.lastMethod = lastMethod;
            this.blacklisted = blacklisted;
        }
    }

    /** The list, or null when the factory SI is not there yet (no target or persistence). */
    /** A free slot: the factory fills its 10 slots with a placeholder device whose address is "empty" (also after a load:
     *  persisted as is) or, from DeviceASLExtended(), "". */
    static boolean free(String address) {
        return address == null || address.length() == 0 || address.equals("empty");
    }

    static Entry[] read() {
        HsmTarget t = SmartPhoneIntegrationHelper.getTarget();
        if (t == null) return null;
        SmartPhoneIntegrationPersistence p = t.getPersistence();
        if (p == null) return null;
        DeviceASLExtended[] l = p.getLastConnectedDevicesList();
        if (l == null) return new Entry[0];
        Entry[] tmp = new Entry[l.length];
        int n = 0;
        for (int i = 0; i < l.length; i++) {
            if (l[i] == null) continue;
            String name = l[i].getDsiDevice() == null ? null : l[i].getDeviceName();
            String a = l[i].getDsiDevice() == null ? null : l[i].getDeviceAddress();
            if (free(a)) continue;
            tmp[n++] = new Entry(name, a, KnownPhone.lastMethod(l[i]), KnownPhone.blocked(l[i]));
        }
        Entry[] out = new Entry[n];
        System.arraycopy(tmp, 0, out, 0, n);
        return out;
    }
}

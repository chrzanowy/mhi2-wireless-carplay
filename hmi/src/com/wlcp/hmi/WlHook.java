/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * The only entry points of the factory code into package wl. The patched copy of the MU1161 class
 * de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget calls (each call wrapped in catch Throwable by the
 * build, hmi/buildtools/Guard.java):
 *
 *   initializeDSI()V    first instruction     WlHook.attach(this)   (before the factory registers its SI listener)
 *   deInitializeDSI()V  before its one RETURN WlHook.detach(this)
 *
 * The argument is the HsmTarget; it is not used (Object keeps this class free of the factory target type).
 */
public final class WlHook {
    private WlHook() {
    }

    public static void attach(Object target) {
        try {
            WlRuntime.instance().attach();
        } catch (Throwable t) {
            // nothing may reach the HMI
        }
    }

    public static void detach(Object target) {
        try {
            WlRuntime.instance().detach();
        } catch (Throwable t) {
            // nothing may reach the HMI
        }
    }
}

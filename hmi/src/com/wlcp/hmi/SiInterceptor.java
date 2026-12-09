/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;

/**
 * One factory DSIProxyInterceptor (service side: HMI -> SI calls; listener side: SI -> HMI notifications). The factory
 * calls before(interface name, instance, method id, args) on the DSI threads; returning false drops the call. Every
 * Throwable is caught here (the factory Utils.before catches as well, but we never rely on it): on any fault the call
 * passes unchanged and WlRuntime latches itself off for this start.
 */
final class SiInterceptor implements DSIProxyInterceptor {
    private final WlRuntime runtime;
    private final boolean listener;

    SiInterceptor(WlRuntime runtime, boolean listener) {
        this.runtime = runtime;
        this.listener = listener;
    }

    public boolean before(String name, int instance, int method, Object[] args) {
        try {
            return listener ? runtime.listenerBefore(name, instance, method, args)
                    : runtime.serviceBefore(name, instance, method, args);
        } catch (Throwable t) {
            runtime.fault("interceptor", t);
            return true;
        }
    }

    public void after(String name, int instance, int method, Object[] args) {
    }
}

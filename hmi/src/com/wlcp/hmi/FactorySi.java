/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxy;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyFactory;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.smartphoneintegration.Device;
import org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegrationListener;

/**
 * The unit side of SiPort, built only from factory API of MU1161 (all checked with javap on lsd-mu1161.jar, see
 * DESIGN.md "Verified on MU1161"):
 *
 * - method ids: the factory helper class DSIInterceptor (getDSIServiceMethodId / getDSIListenerMethodId, the same
 *   lookup the DSI proxy uses); we extend it only for these protected helpers and never register this object;
 * - interceptors: DSIProxyFactory.getDSIProxyAPI().getDSIProxy().add/removeServiceInterceptor and
 *   add/removeListenerInterceptor, instance 0;
 * - notifications to the HMI: the skeleton notification listener of the SI listener type (DSIInterceptor
 *   .getNotificationListener), i.e. the same object the native SI calls; so validity flag, tracing and every other
 *   listener interceptor behave as for a native update.
 *
 * No class literal (J9 class version 46): Class.forName.
 */
final class FactorySi extends DSIInterceptor implements SiPort {
    static final String SI = "org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegration";
    static final String SIL = "org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegrationListener";

    public int[] resolveIds() throws Exception {
        Class s = Class.forName(SI);
        Class l = Class.forName(SIL);
        int[] ids = new int[4];
        ids[CONNECT] = getDSIServiceMethodId(s, "connectDevice");
        ids[DISCONNECT] = getDSIServiceMethodId(s, "disconnectDevice");
        ids[LIST] = getDSIListenerMethodId(l, "updateDiscoveredDevices");
        ids[STATE] = getDSIListenerMethodId(l, "updateDeviceConnectionState");
        return ids;
    }

    public void install(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        p.addServiceInterceptor(Class.forName(SI), 0, service);
        try {
            p.addListenerInterceptor(Class.forName(SIL), 0, listener);
        } catch (Throwable t) {
            p.removeServiceInterceptor(Class.forName(SI), 0, service);
            throw new IllegalStateException("listener interceptor: ".concat(String.valueOf(t)));
        }
    }

    public void uninstall(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        try {
            p.removeListenerInterceptor(Class.forName(SIL), 0, listener);
        } finally {
            p.removeServiceInterceptor(Class.forName(SI), 0, service);
        }
    }

    private DSISmartphoneIntegrationListener listener() throws Exception {
        DSIListener l = getNotificationListener(Class.forName(SIL), 0);
        if (!(l instanceof DSISmartphoneIntegrationListener)) {
            throw new IllegalStateException("no SI notification listener yet");
        }
        return (DSISmartphoneIntegrationListener) l;
    }

    public void publishDevices(Device[] list) throws Exception {
        listener().updateDiscoveredDevices(list, 1);
    }

    public void reportState(int deviceId, int state, int method) throws Exception {
        listener().updateDeviceConnectionState(deviceId, state, method, 1);
    }
}

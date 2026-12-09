/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxy;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyFactory;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor;

/**
 * The unit side of BtDeletePort, from factory API of MU1161 (javap on lsd-mu1161.jar, research report
 * bt-delete-event-20261129.md):
 *
 * - org.dsi.ifc.bluetooth.DSIBluetooth: requestRemoveAuthentication(String) (RT 1010), requestRestoreFactorySettings()
 *   (RT 1014); org.dsi.ifc.bluetooth.DSIBluetoothListener: responseRemoveAuthentication(String, String, int) (RP 2009),
 *   responseRestoreFactorySettings(int) (RP 2012). None of the four names is overloaded;
 * - method ids from the factory helper DSIInterceptor, as FactorySi does; this object is never registered;
 * - interceptors on instance 0 through DSIProxyFactory.getDSIProxyAPI().getDSIProxy(), next to the SI pair.
 *
 * Nothing here calls a Bluetooth method. No class literal (J9 class version 46): Class.forName.
 */
final class FactoryBtDsi extends DSIInterceptor implements BtDeletePort {
    static final String BT = "org.dsi.ifc.bluetooth.DSIBluetooth";
    static final String BTL = "org.dsi.ifc.bluetooth.DSIBluetoothListener";

    public int[] resolveIds() throws Exception {
        Class s = Class.forName(BT);
        Class l = Class.forName(BTL);
        int[] ids = new int[4];
        ids[REQ_REMOVE] = getDSIServiceMethodId(s, "requestRemoveAuthentication");
        ids[REQ_FACTORY] = getDSIServiceMethodId(s, "requestRestoreFactorySettings");
        ids[RSP_REMOVE] = getDSIListenerMethodId(l, "responseRemoveAuthentication");
        ids[RSP_FACTORY] = getDSIListenerMethodId(l, "responseRestoreFactorySettings");
        return ids;
    }

    public void install(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        p.addServiceInterceptor(Class.forName(BT), 0, service);
        try {
            p.addListenerInterceptor(Class.forName(BTL), 0, listener);
        } catch (Throwable t) {
            p.removeServiceInterceptor(Class.forName(BT), 0, service);
            throw new IllegalStateException("listener interceptor: ".concat(String.valueOf(t)));
        }
    }

    public void uninstall(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        try {
            p.removeListenerInterceptor(Class.forName(BTL), 0, listener);
        } finally {
            p.removeServiceInterceptor(Class.forName(BT), 0, service);
        }
    }
}

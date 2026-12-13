/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxy;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyFactory;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor;
import de.vw.mib.genericevents.Target;
import java.lang.reflect.Field;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.bluetooth.DSIBluetooth;

/**
 * The unit side of BtReconnectPort, from the factory API of MU1161 (javap on the MU1161 lsd.jar, private
 * research notes):
 *
 * - the listener interceptor goes on instance 0 next to the delete watch's (DSISkeletonTarget keeps a copy-on-write
 *   array of interceptors per interface and instance: several interceptors are fine); method ids from the factory helper
 *   DSIInterceptor, as FactoryBtDsi; none of the six names is overloaded;
 * - the phone module's Bluetooth target HsmPhoneBluetoothServiceConnect (target 5259, FactoryBt.phoneTarget) holds
 *   protected DSIBluetooth dsiBluetooth and protected DSIListener dsiBluetoothListener (its method adapter, also its
 *   response listener), both set in init() before the target subscribes {12, 6, 14};
 * - subscribe: dsiBluetooth.setNotification({10, 17}, dsiBluetoothListener). The adapter hands updateReconnectIndicator /
 *   updatePriorizedDeviceReconnect to the target's states, which do not handle them (as today with deviceDisonnectionInfo,
 *   which the stock states do not handle either); the interceptor sees them first;
 * - setPriorized: dsiBluetooth.requestSetPriorizedDeviceReconnect(on, address) (RT 1017, answered by RP 2015); the stock
 *   HMI never calls it. Both are plain DSI calls (an IPC message), which the stock HMI makes from several ASL threads.
 */
final class FactoryBtReconnect extends DSIInterceptor implements BtReconnectPort {
    static final String FIELD_DSI = "dsiBluetooth";
    static final String FIELD_LISTENER = "dsiBluetoothListener";
    static final int ATTR_RECONNECTINDICATOR = 10;
    static final int ATTR_PRIORIZEDDEVICERECONNECT = 17;
    static final String[] METHODS = {"deviceDisonnectionInfo", "updateReconnectIndicator", "updatePriorizedDeviceReconnect",
        "responseSetPriorizedDeviceReconnect", "responseConnectService", "responseDisconnectService"};

    public int[] resolveIds() throws Exception {
        Class l = Class.forName(FactoryBtDsi.BTL);
        int[] ids = new int[COUNT];
        for (int i = 0; i < COUNT; i++) ids[i] = getDSIListenerMethodId(l, METHODS[i]);
        return ids;
    }

    public void install(DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        p.addListenerInterceptor(Class.forName(FactoryBtDsi.BTL), 0, listener);
    }

    public void uninstall(DSIProxyInterceptor listener) throws Exception {
        DSIProxy p = DSIProxyFactory.getDSIProxyAPI().getDSIProxy();
        p.removeListenerInterceptor(Class.forName(FactoryBtDsi.BTL), 0, listener);
    }

    public boolean subscribe() throws Exception {
        Target t = FactoryBt.phoneTarget();
        if (t == null) return false;
        DSIBluetooth d = (DSIBluetooth) field(t, FIELD_DSI);
        DSIListener l = (DSIListener) field(t, FIELD_LISTENER);
        if (d == null || l == null) return false;
        d.setNotification(new int[] {ATTR_RECONNECTINDICATOR, ATTR_PRIORIZEDDEVICERECONNECT}, l);
        return true;
    }

    public boolean setPriorized(boolean on, String address) throws Exception {
        if (address == null || address.trim().length() == 0) throw new IllegalArgumentException("empty address");
        Target t = FactoryBt.phoneTarget();
        if (t == null) return false;
        DSIBluetooth d = (DSIBluetooth) field(t, FIELD_DSI);
        if (d == null) return false;
        d.requestSetPriorizedDeviceReconnect(on, address);
        return true;
    }

    /** A protected field of the target's own class (FactoryBt.phoneTarget checks the class name). */
    private static Object field(Target t, String name) throws Exception {
        Field f = t.getClass().getDeclaredField(name);
        f.setAccessible(true);
        return f.get(t);
    }
}

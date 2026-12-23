/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxy;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyFactory;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor;
import de.vw.mib.asl.internal.smartphoneintegration.common.DeviceASLExtended;
import de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationHelper;
import de.vw.mib.asl.internal.smartphoneintegration.persistence.SmartPhoneIntegrationPersistence;
import de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget;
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

    /** Factory API (javap, lsd-mu1161.jar): SmartPhoneIntegrationHelper.getTarget() (public static), HsmTarget
     *  .getPersistence(), SmartPhoneIntegrationPersistence.getLastConnectedDevicesList() / updateLastConnectedDevices
     *  (DeviceASLExtended) (marks the persistence dirty) / markDirty(Z) (AbstractSharedPersistable: starts the factory's
     *  5 s write timer), DeviceASLExtended(Device) / setLastConnectionMethod(I) / setBlacklisted(Z) (KnownPhone). The HMI
     *  finds a known device with SmartPhoneIntegrationHelper.findFirstCommonDeviceByAdress (String.compareTo of the
     *  addresses) and connects it without the popup when its lastConnectionMethod is 4 (CarPlay) and it is not
     *  blacklisted (DSIHandler.handleDsiApiupdateDiscoveredDevices). */
    public String ensureKnown(int deviceId, String name, int type, String address, int method) throws Exception {
        HsmTarget t = SmartPhoneIntegrationHelper.getTarget();
        if (t == null) return "no SI target yet: nothing added";
        SmartPhoneIntegrationPersistence p = t.getPersistence();
        if (p == null) return "no SI persistence: nothing added";
        DeviceASLExtended[] l = p.getLastConnectedDevicesList();
        int n = 0;
        for (int i = 0; l != null && i < l.length; i++) {
            if (l[i] == null || l[i].getDsiDevice() == null) continue;
            String a = l[i].getDeviceAddress();
            if (ConsentList.free(a)) continue;
            n++;
            if (a.equals(address)) {
                int was = KnownPhone.lastMethod(l[i]);
                boolean blocked = KnownPhone.blocked(l[i]);
                if (was == method && !blocked) return "already listed with last method ".concat(String.valueOf(method));
                // the array holds the live entries (ArrayList.toArray): repair this one, then let the factory save it
                KnownPhone.setBlocked(l[i], false);
                KnownPhone.setLastMethod(l[i], method);
                p.markDirty(true);
                return new StringBuffer("repaired (was last method ").append(was).append(blocked ? ", blacklisted" : "")
                        .append("; now ").append(method).append(")").toString();
            }
        }
        DeviceASLExtended d = new DeviceASLExtended(new Device(deviceId, name, type, address, method));
        KnownPhone.setLastMethod(d, method);
        p.updateLastConnectedDevices(d);
        return new StringBuffer("added with last method ").append(method).append(" (").append(n)
                .append(" other entries)").toString();
    }
}

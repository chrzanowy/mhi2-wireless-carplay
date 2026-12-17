/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.internal.framework.ServiceManager;
import de.vw.mib.asl.internal.phone.ASLPhoneData;
import de.vw.mib.asl.internal.phone.bluetooth.ConnectedDevice;
import de.vw.mib.genericevents.EventGeneric;
import de.vw.mib.genericevents.Target;
import java.lang.reflect.Field;
import java.util.HashMap;
import org.dsi.ifc.bluetooth.TrustedDevice;

/**
 * The unit side of BtPort, from factory API of MU1161 (javap on lsd-mu1161.jar, DESIGN.md "HFP drop" and "Bluetooth delete
 * watch"):
 *
 * - the phone module's Bluetooth target HsmPhoneBluetoothServiceConnect is target 5259 (getDefaultTargetId) and the
 *   only receiver of the service event 3600032 (ASLPhoneAPIImpl pre-registers service 3600032 for target 5259);
 * - wl never calls ASLPhoneData.getInstance() (an unsynchronised lazy singleton: a call from our thread could create a
 *   second instance while the factory creates its own) and never makes the JVM initialise ASLPhoneData (its static
 *   initializer reads ServiceManager.configManagerDiag and calls PhonePersistence.getInstance(), another lazy singleton).
 *   Reflection on a static field initialises its class, so every read here goes through a class that is initialised for
 *   sure;
 * - trusted devices: HsmPhoneBluetoothServiceConnect.connectedDevicesTrusted (protected static java.util.HashMap, made in
 *   its static initializer), read by reflection on the class of the registered target 5259 itself (a live instance: the
 *   class is initialised). The factory handleTrustedDevices clears that map and refills it IN PLACE at every
 *   updateTrustedDevices, then assigns the same map object to ASLPhoneData.trustedBTDevices: a read can see an empty or
 *   partial map or throw ConcurrentModificationException; the callers only believe two equal reads in a row. Values:
 *   ConnectedDevice: device (TrustedDevice: deviceAddress) and connectedServices (int[]; 2 = SERVICETYPE_TELEPHONY_HFP).
 *   The stock handler StateBluetoothServiceConnectInit.disconnectBT walks the same map and compares P0 with
 *   TrustedDevice.getDeviceAddress() (equalsIgnoreCase; an empty P0 matches every device: never sent);
 * - call lines: ASLPhoneData.usedCallLines (CallInformations counts the call lines whose state is not idle), on the
 *   instance in the private static field ASLPhoneData.instance (read by reflection, null = not ready = a call is assumed).
 *   It is read only after a trusted read returned at least one device: handleTrustedDevices calls
 *   ASLPhoneData.getInstance() before it puts the first device into the map, so the class is initialised then;
 * - the event: ServiceManager.mGenericEventFactory.newEvent(serviceId) (a service event: SimpleEventFactory sets only
 *   the service id), setString(0, address), setBoolean(1, media), setBoolean(2, phone), then
 *   eventMain.getEventDispatcher().sendSafe: EventDispatcherImpl.send routes an event with a service id and no receiver
 *   through the ServiceRegister to the registered observer (target 5259). This is the path of an ASL API call
 *   (ASLPhoneServiceIds.ASL_PHONE_DISCONNECT_BT, P0_MAC_ADDRESS_STRING 0, MEDIA_PROFILES_BOOLEAN 1,
 *   PHONE_PROFILES_BOOLEAN 2); the stock handler is the idle state StateBluetoothServiceConnectInit.
 */
final class FactoryBt implements BtPort {
    static final int PHONE_BT_TARGET = 5259;
    static final String PHONE_BT_TARGET_CLASS = "de.vw.mib.asl.internal.phone.bluetooth.HsmPhoneBluetoothServiceConnect";
    static final String TRUSTED_FIELD = "connectedDevicesTrusted";   // protected static java.util.HashMap (javap)
    static final String PHONE_DATA_CLASS = "de.vw.mib.asl.internal.phone.ASLPhoneData";
    static final String PHONE_DATA_INSTANCE = "instance";             // private static ASLPhoneData (javap)
    static final int ASL_PHONE_DISCONNECT_BT = 3600032;
    static final int SERVICETYPE_TELEPHONY_HFP = 2;
    static final int SERVICETYPE_A2DP_AVRCP_SOURCE = 65536;   // DSIBluetooth constant (javap); the stock media drop

    private volatile boolean sawDevice;   // a trusted read returned a device: ASLPhoneData is initialised

    /** The registered phone Bluetooth target, null when the phone module is not up. */
    static Target phoneTarget() {
        if (ServiceManager.eventMain == null) return null;
        Target t = ServiceManager.eventMain.getEventDispatcher().getTarget(PHONE_BT_TARGET);
        return t != null && PHONE_BT_TARGET_CLASS.equals(t.getClass().getName()) ? t : null;
    }

    public boolean ready() {
        return phoneTarget() != null;
    }

    public String[][] trusted() throws Exception {
        Target target = phoneTarget();
        if (target == null) return null;
        Field f = target.getClass().getDeclaredField(TRUSTED_FIELD);
        f.setAccessible(true);
        Object o = f.get(null);
        if (!(o instanceof HashMap)) return null;
        Object[] all = ((HashMap) o).values().toArray();   // may throw while the factory refills the map: read again
        String[][] out = new String[all.length][];
        int n = 0;
        for (int i = 0; i < all.length; i++) {
            if (!(all[i] instanceof ConnectedDevice)) continue;
            ConnectedDevice c = (ConnectedDevice) all[i];
            TrustedDevice t = c.device;
            if (t == null || t.deviceAddress == null) continue;
            boolean hfp = false, a2dp = false;
            int[] s = c.connectedServices;
            for (int j = 0; s != null && j < s.length; j++) {
                if (s[j] == SERVICETYPE_TELEPHONY_HFP) hfp = true;
                if (s[j] == SERVICETYPE_A2DP_AVRCP_SOURCE) a2dp = true;
            }
            String[] e = {t.deviceAddress, hfp ? "1" : "0", a2dp ? "1" : "0"};
            out[n++] = e;
        }
        String[][] r = new String[n][];
        System.arraycopy(out, 0, r, 0, n);
        if (n > 0) sawDevice = true;
        return r;
    }

    /** Unknown (phone module not up, ASLPhoneData possibly not initialised, no instance yet) = a call is assumed. */
    public boolean callActive() throws Exception {
        Target target = phoneTarget();
        if (target == null || !sawDevice) return true;
        Class c = Class.forName(PHONE_DATA_CLASS, false, target.getClass().getClassLoader());
        Field f = c.getDeclaredField(PHONE_DATA_INSTANCE);
        f.setAccessible(true);
        Object d = f.get(null);
        if (!(d instanceof ASLPhoneData)) return true;
        return ((ASLPhoneData) d).usedCallLines > 0;
    }

    public void disconnectBt(String address, boolean media, boolean phone) throws Exception {
        if (address == null || address.trim().length() == 0) throw new IllegalArgumentException("empty address");
        if (ServiceManager.mGenericEventFactory == null || ServiceManager.eventMain == null) {
            throw new IllegalStateException("no event factory");
        }
        EventGeneric e = ServiceManager.mGenericEventFactory.newEvent(ASL_PHONE_DISCONNECT_BT);
        e.setString(0, address);
        e.setBoolean(1, media);
        e.setBoolean(2, phone);
        ServiceManager.eventMain.getEventDispatcher().sendSafe(e);
    }
}

/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;

/**
 * What BtReconnect needs from the factory Bluetooth DSI (DESIGN.md "Bluetooth reconnect"): one listener interceptor that
 * only observes, the subscription of two attributes the stock HMI never subscribes, and one request the stock HMI never
 * makes. The unit side is FactoryBtReconnect; tests use a fake.
 */
public interface BtReconnectPort {
    // listener methods (org.dsi.ifc.bluetooth.DSIBluetoothListener, javap on lsd-mu1161.jar); indexes into resolveIds()
    int DISCONNECTION_INFO = 0;    // deviceDisonnectionInfo(String address, String name, int reason)  (sic: factory spelling)
    int RECONNECT_INDICATOR = 1;   // updateReconnectIndicator(ReconnectInfo info, int validity)
    int PRIO_UPDATE = 2;           // updatePriorizedDeviceReconnect(boolean on, String address, int validity)
    int PRIO_RESPONSE = 3;         // responseSetPriorizedDeviceReconnect(int result)
    int CONNECT_RESPONSE = 4;      // responseConnectService(String address, String name, int service, int role, int result)
    int DISCONNECT_RESPONSE = 5;   // responseDisconnectService(String address, int service, int result)
    int COUNT = 6;

    /** The DSI method ids of the six listener methods above, as the interceptor sees them. */
    int[] resolveIds() throws Exception;

    void install(DSIProxyInterceptor listener) throws Exception;

    void uninstall(DSIProxyInterceptor listener) throws Exception;

    /** setNotification(ATTR_RECONNECTINDICATOR 10, ATTR_PRIORIZEDDEVICERECONNECT 17) on the phone module's own
     *  DSIBluetooth with its own listener, so the interceptor sees them. false: the phone module is not up. */
    boolean subscribe() throws Exception;

    /** requestSetPriorizedDeviceReconnect(on, address) on the phone module's own DSIBluetooth, the address exactly as the
     *  phone module keeps it. false: the phone module is not up. */
    boolean setPriorized(boolean on, String address) throws Exception;
}

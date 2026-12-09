/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import org.dsi.ifc.smartphoneintegration.Device;

/**
 * Everything WlRuntime needs from the factory Smartphone Integration DSI. FactorySi is the unit implementation; the host
 * tests use a fake. Every method may throw; the caller treats any Throwable as a fault (see WlRuntime.fault).
 */
public interface SiPort {
    int CONNECT = 0;            // DSISmartphoneIntegration.connectDevice(II)V
    int DISCONNECT = 1;         // DSISmartphoneIntegration.disconnectDevice(I)V
    int LIST = 2;               // DSISmartphoneIntegrationListener.updateDiscoveredDevices([Device;I)V
    int STATE = 3;              // DSISmartphoneIntegrationListener.updateDeviceConnectionState(IIII)V

    /** The DSI method ids of CONNECT, DISCONNECT, LIST, STATE, as the interceptors see them. */
    int[] resolveIds() throws Exception;

    void install(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception;

    void uninstall(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception;

    /** updateDiscoveredDevices(list, valid=1) to the HMI through the factory notification path. */
    void publishDevices(Device[] list) throws Exception;

    /** updateDeviceConnectionState(deviceId, state, method, valid=1) to the HMI through the factory notification path. */
    void reportState(int deviceId, int state, int method) throws Exception;
}

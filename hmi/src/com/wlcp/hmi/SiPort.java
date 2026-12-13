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

    /**
     * The factory SI last-connected list (SmartPhoneIntegrationPersistence), so the HMI connects our device without the
     * "new device" popup ("always consent"): no entry with this address -> one is added with lastConnectionMethod =
     * method; an entry with this address that is blacklisted or has another last method -> repaired in place (not
     * blacklisted, last method = method; its place in the list is kept); else nothing is written. Returns a short text
     * for the log, never the address.
     * Car 2026-12-11: the popup came at every first connection after a restart. The factory compares entries by address
     * only, and our device's address was the phone's AirPlay deviceID, which need not stay the same; since 2026-12-12 our
     * device always has one fixed address (WlRuntime.CONSENT_ADDRESS), so one entry covers every wireless session.
     */
    String ensureKnown(int deviceId, String name, int type, String address, int method) throws Exception;
}

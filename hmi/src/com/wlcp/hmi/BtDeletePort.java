/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;

/**
 * What BtDeleteWatch needs from the factory Bluetooth DSI (type index 8, instance 0). FactoryBtDsi is the unit
 * implementation; the host tests use a fake. Every method may throw; BtDeleteWatch then switches itself off (never
 * phase 1 or 2).
 */
public interface BtDeletePort {
    int REQ_REMOVE = 0;     // DSIBluetooth.requestRemoveAuthentication(Ljava/lang/String;)V (null = every device)
    int REQ_FACTORY = 1;    // DSIBluetooth.requestRestoreFactorySettings()V
    int RSP_REMOVE = 2;     // DSIBluetoothListener.responseRemoveAuthentication(Ljava/lang/String;Ljava/lang/String;I)V
    int RSP_FACTORY = 3;    // DSIBluetoothListener.responseRestoreFactorySettings(I)V

    /** The DSI method ids of REQ_REMOVE, REQ_FACTORY, RSP_REMOVE, RSP_FACTORY, as the interceptors see them. */
    int[] resolveIds() throws Exception;

    void install(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception;

    void uninstall(DSIProxyInterceptor service, DSIProxyInterceptor listener) throws Exception;
}

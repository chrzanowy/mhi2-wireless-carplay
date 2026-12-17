/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

/**
 * What HfpDrop (V5-10) needs from the factory phone module. FactoryBt is the unit implementation; the host tests use a
 * fake. Every method may throw; HfpDrop treats a throw as "not readable now" or switches itself off (never phase 1/2).
 */
public interface BtPort {
    /** The phone module's Bluetooth target is registered (a cheap check that reads no phone data). WlRuntime starts the
     *  trusted-list reads of the publisher and the delete watch only WlRuntime.BT_READ_DELAY_MS after this is first true. */
    boolean ready() throws Exception;

    /** The trusted Bluetooth devices the HMI's phone module knows: one {address exactly as the HMI keeps it, "1" when
     *  HFP (DSIBluetooth service type 2) is connected to it else "0", the same for A2DP/AVRCP source (service type 65536)}
     *  per device. null: the phone module is not ready. The factory
     *  refills its map in place: a read may be empty or partial; callers believe only two equal reads in a row. */
    String[][] trusted() throws Exception;

    /** A call line is in use (any phone): HFP is never dropped under a running call. Unknown = true. */
    boolean callActive() throws Exception;

    /** The stock ASL service event ASL_PHONE_DISCONNECT_BT (3600032): P0 = address (never empty), P1 = media profiles,
     *  P2 = phone profiles. HfpDrop sends (address, false, true): the stock handler then asks DSIBluetooth to disconnect
     *  HFP (and SIM access) of that device and leaves A2DP/AVRCP; the A2DP drop sends (address, true, false): only
     *  A2DP/AVRCP (requestDisconnectService(address, 65536)). */
    void disconnectBt(String address, boolean media, boolean phone) throws Exception;
}

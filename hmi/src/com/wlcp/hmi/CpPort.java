/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.Resource;

/**
 * Everything CpRuntime needs from the factory HMI (phase 2): the OSGi registration of the stand-in DSICarplay, the
 * DSICarplay listener path back to the HMI, and the WLAN hotspot. FactoryCp is the unit implementation; the host tests
 * use a fake. Every method may throw; CpRuntime logs it and carries on (a fault in phase 2 never stops phase 1).
 */
public interface CpPort {
    /** Registers the stand-in as "org.dsi.ifc.carplay.DSICarplay", DEVICE_INSTANCE 0. Returns the registration handle. */
    Object register(DSICarplay standIn) throws Exception;

    /** Withdraws it. hideFromSkeleton: a native DSICarplay exists, so the factory DSI skeleton must not see our
     *  UNREGISTERING (it would clear the native one's slot): DEVICE_INSTANCE is moved out of range first. */
    void unregister(Object handle, boolean hideFromSkeleton) throws Exception;

    /** A DSICarplay of instance 0 that is not ours (own may be null) is registered. */
    boolean nativePresent(Object own) throws Exception;

    /** Announces the native DSICarplay to the factory DSI skeleton again (only after a registration race). */
    void reannounceNative(Object own) throws Exception;

    /** DSICarplayListener.updateMode(resources, appStates, valid 1) through the notification listener the HMI gave us in
     *  setNotification (null: the factory skeleton's notification listener). */
    void updateMode(DSIListener given, Resource[] resources, AppState[] appStates) throws Exception;

    /** DSICarplayListener.oemAppSelected(), same path: the factory HMI shows the car's own UI (the phone's OEM icon). */
    void oemAppSelected(DSIListener given) throws Exception;

    /** DSICarplayListener.updateMainAudioType(type, valid 1), same path. */
    void updateMainAudioType(DSIListener given, int type) throws Exception;

    /** DSICarplayListener.duckAudio(durationMs, volume), same path: a navigation prompt starts (the factory HMI opens its
     *  audio connection 155, the car's own audio is lowered; it uses neither value). */
    void duckAudio(DSIListener given, int durationMs, double volume) throws Exception;

    /** DSICarplayListener.unduckAudio(durationMs), same path: the prompt ended (the factory releases connection 155). */
    void unduckAudio(DSIListener given, int durationMs) throws Exception;

    /** DSICarplayListener.responseModeChange(resources, appStates, valid 1) through the factory response listener (the
     *  answer the HMI's synchronous requestModeChange waits for). */
    void responseModeChange(Resource[] resources, AppState[] appStates) throws Exception;

    /** {WLAN activated 0/1, wlanRole, pendingHotspotState 0/1} of the factory WLAN target 7800. */
    int[] hotspot() throws Exception;

    /** The factory hotspot toggle (the event of the "WLAN hotspot" setting). Only called while the hotspot is off. */
    void toggleHotspot() throws Exception;

    /** The car's day/night as the factory DayNightService has it (ASLSystemFactory.getSystemApi().getDayNightService()
     *  .getDayNightModeSensorValue(), the source Android Auto uses): MODE_DAY 1, MODE_NIGHT 2, anything else unknown. */
    int dayNight() throws Exception;

    /** dayNight(): the factory fields that tell whether the HMI made its day/night service are not there (another
     *  firmware): unknown for good, never created by us. */
    int DAYNIGHT_NO_FIELDS = -2;
}

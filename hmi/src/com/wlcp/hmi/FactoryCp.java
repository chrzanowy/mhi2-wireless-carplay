/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import de.vw.mib.asl.api.system.ASLSystemAPI;
import de.vw.mib.asl.api.system.ASLSystemFactory;
import de.vw.mib.asl.api.system.daynight.DayNightService;
import de.vw.mib.asl.framework.internal.framework.ServiceManager;
import de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor;
import de.vw.mib.asl.framework.internal.framework.dsi.skeleton.DSISkeletonTarget;
import de.vw.mib.asl.internal.connectivity.ASLWLANData;
import de.vw.mib.genericevents.EventDispatcherHSM;
import de.vw.mib.genericevents.EventGeneric;
import java.lang.reflect.Field;
import java.util.Hashtable;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.DSICarplayListener;
import org.dsi.ifc.carplay.Resource;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceEvent;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;

/**
 * The unit side of CpPort, from factory API of MU1161 (checked with javap on lsd-mu1161.jar, DESIGN.md "Phase 2"):
 *
 * - registration: ServiceManager.bundleContext (the ASL framework bundle's context, public static) .registerService(
 *   "org.dsi.ifc.carplay.DSICarplay", standIn, {DEVICE_NAME, DEVICE_INSTANCE=0}), the same name and properties the
 *   factory provider (esolutions AbstractProvider.registerProvider) uses. The factory DSISkeletonTarget is an OSGi
 *   ServiceListener on "(&(!(objectClass=org.dsi.ifc.base.DSIListener*))(objectClass=org.dsi.ifc.*))": it takes any such
 *   service, whoever registered it. No bundle of our own is needed;
 * - withdrawal next to a native service: the skeleton ignores an UNREGISTERING whose DEVICE_INSTANCE is not below
 *   RuntimeGeneratedConstants.INST_NMBS[27] (= 1), so setProperties(DEVICE_INSTANCE = 0x574C) first keeps the native
 *   service in its slot (setProperties itself is a MODIFIED event, which the skeleton ignores);
 * - notifications: the listener the HMI passed to our setNotification (it is the skeleton notification listener, see
 *   DSIProxyTarget.prepareSetNotification), else DSIInterceptor.getNotificationListener; responses:
 *   DSIInterceptor.getResponseListener (the skeleton response listener the native comm layer calls);
 * - hotspot: EventDispatcherHSM.getTarget(7800) = HsmTargetWLAN, its package-private field stateWLANMain and there the
 *   private fields wlanRole and pendingHotspotState (reflection: read only), ASLWLANData.isWLANActivated(), and the event
 *   (sender 0, target 7800, event 1073941842) that StateWLANMain.handle treats as the hotspot toggle.
 *
 * - day/night: ASLSystemFactory.getSystemApi().getDayNightService().getDayNightModeSensorValue() (DayNightServiceImpl keeps
 *   the value of DSIGeneralVehicleStates; the factory Android Auto ASLHandler reads it the same way; MODE_DAY 1, MODE_NIGHT 2).
 *
 * No class literal (J9 class version 46): Class.forName.
 */
final class FactoryCp extends DSIInterceptor implements CpPort {
    static final String CP = "org.dsi.ifc.carplay.DSICarplay";
    static final String CPL = "org.dsi.ifc.carplay.DSICarplayListener";
    static final String WLAN_TARGET = "de.vw.mib.asl.internal.connectivity.HsmTargetWLAN";
    static final int WLAN_TARGET_ID = 7800;
    static final int EV_TOGGLE_HOTSPOT = 1073941842;
    /** Out of range for the skeleton (INST_NMBS[27] = 1): its UNREGISTERING is ignored. */
    static final int HIDDEN_INSTANCE = 0x574C;

    /** Property of our own registration only (review L3): findNative never takes it for the native DSICarplay, also when
     *  a failed unregister left it registered. */
    static final String OURS = "WLCP_STANDIN";

    private static Hashtable props(int instance) {
        Hashtable p = new Hashtable(4);
        p.put("DEVICE_NAME", CP);
        p.put("DEVICE_INSTANCE", new Integer(instance));
        p.put(OURS, "1");
        return p;
    }

    private static BundleContext context() {
        BundleContext c = ServiceManager.bundleContext;
        if (c == null) throw new IllegalStateException("no ASL bundle context yet");
        return c;
    }

    public Object register(DSICarplay standIn) throws Exception {
        return context().registerService(CP, standIn, props(0));
    }

    public void unregister(Object handle, boolean hideFromSkeleton) throws Exception {
        ServiceRegistration r = (ServiceRegistration) handle;
        try {
            if (hideFromSkeleton) r.setProperties(props(HIDDEN_INSTANCE));
        } finally {
            r.unregister();   // review L3: also when setProperties failed
        }
    }

    private ServiceReference findNative(Object own) throws Exception {
        ServiceReference[] refs = context().getServiceReferences(CP, null);
        ServiceReference mine = own == null ? null : ((ServiceRegistration) own).getReference();
        for (int i = 0; refs != null && i < refs.length; i++) {
            if (refs[i] == null || refs[i].equals(mine) || refs[i].getProperty(OURS) != null) continue;
            Object inst = refs[i].getProperty("DEVICE_INSTANCE");
            if (inst instanceof Integer && ((Integer) inst).intValue() == 0) return refs[i];
        }
        return null;
    }

    public boolean nativePresent(Object own) throws Exception {
        return findNative(own) != null;
    }

    public void reannounceNative(Object own) throws Exception {
        ServiceReference ref = findNative(own);
        if (ref == null) return;
        Field f = Class.forName("de.vw.mib.asl.framework.internal.framework.dsi.DSIServiceLocator")
                .getDeclaredField("skeletonTarget");
        f.setAccessible(true);
        DSISkeletonTarget skeleton = (DSISkeletonTarget) f.get(ServiceManager.dsiServiceLocator);
        skeleton.serviceChanged(new ServiceEvent(ServiceEvent.REGISTERED, ref));
    }

    private DSICarplayListener notifier(DSIListener given) throws Exception {
        DSIListener l = given != null ? given : getNotificationListener(Class.forName(CPL), 0);
        if (!(l instanceof DSICarplayListener)) throw new IllegalStateException("no CarPlay notification listener yet");
        return (DSICarplayListener) l;
    }

    public void updateMode(DSIListener given, Resource[] resources, AppState[] appStates) throws Exception {
        notifier(given).updateMode(resources, appStates, 1);
    }

    public void oemAppSelected(DSIListener given) throws Exception {
        notifier(given).oemAppSelected();
    }

    public void updateMainAudioType(DSIListener given, int type) throws Exception {
        notifier(given).updateMainAudioType(type, 1);
    }

    public void duckAudio(DSIListener given, int durationMs, double volume) throws Exception {
        notifier(given).duckAudio(durationMs, volume);
    }

    public void unduckAudio(DSIListener given, int durationMs) throws Exception {
        notifier(given).unduckAudio(durationMs);
    }

    public void responseModeChange(Resource[] resources, AppState[] appStates) throws Exception {
        DSIListener l = getResponseListener(Class.forName(CPL), 0);
        if (!(l instanceof DSICarplayListener)) throw new IllegalStateException("no CarPlay response listener");
        ((DSICarplayListener) l).responseModeChange(resources, appStates, 1);
    }

    private static EventDispatcherHSM dispatcher() {
        if (ServiceManager.eventMain == null) throw new IllegalStateException("no event main");
        return ServiceManager.eventMain.getEventDispatcher();
    }

    private static Object field(Object owner, String name) throws Exception {
        Field f = owner.getClass().getDeclaredField(name);
        f.setAccessible(true);
        return f.get(owner);
    }

    public int[] hotspot() throws Exception {
        Object target = dispatcher().getTarget(WLAN_TARGET_ID);
        if (target == null || !WLAN_TARGET.equals(target.getClass().getName())) {
            throw new IllegalStateException("target 7800 is not HsmTargetWLAN");
        }
        Object main = field(target, "stateWLANMain");
        if (main == null) throw new IllegalStateException("no stateWLANMain");
        Object role = field(main, "wlanRole");
        Object pending = field(main, "pendingHotspotState");
        if (!(role instanceof Integer) || !(pending instanceof Boolean)) throw new IllegalStateException("wlanRole/pendingHotspotState types");
        int[] r = new int[3];
        r[0] = ASLWLANData.isWLANActivated() ? 1 : 0;
        r[1] = ((Integer) role).intValue();
        r[2] = ((Boolean) pending).booleanValue() ? 1 : 0;
        return r;
    }

    public void toggleHotspot() throws Exception {
        if (ServiceManager.mGenericEventFactory == null) throw new IllegalStateException("no event factory");
        EventGeneric e = ServiceManager.mGenericEventFactory.newEvent(0, WLAN_TARGET_ID, EV_TOGGLE_HOTSPOT);
        dispatcher().sendSafe(e);
    }

    static final String API_IMPL = "de.vw.mib.asl.internal.system.api.impl.ASLSystemAPIImpl";
    static final String SERVICES_IMPL = "de.vw.mib.asl.internal.impl.system.SystemServicesImpl";
    private Field sysApi, apiServices, servicesDn;
    private boolean fieldsMissing;

    public int dayNight() throws Exception {
        // review M4: getSystemApi() creates the factory system API (and its services) when nobody has yet, unsynchronised;
        // that must never happen on our thread: before the HMI made it, the day/night is unknown (0, read again later).
        // Supervisor 2026-12-17: SystemServicesImpl.getDayNightService() also creates DayNightServiceImpl lazily (with its
        // DSI subscription): before the HMI made it, unknown as well. Fields (MU1161 javap): ASLSystemFactory.systemApiInstance,
        // ASLSystemAPIImpl.systemServices, SystemServicesImpl.dayNightService.
        if (fieldsMissing) return DAYNIGHT_NO_FIELDS;
        Object api, services;
        try {
            if (sysApi == null) sysApi = field("de.vw.mib.asl.api.system.ASLSystemFactory", "systemApiInstance");
            api = sysApi.get(null);
            if (api == null) return 0;
            if (!API_IMPL.equals(api.getClass().getName())) throw new NoSuchFieldException(api.getClass().getName());
            if (apiServices == null) apiServices = field(API_IMPL, "systemServices");
            services = apiServices.get(api);
            if (services == null) return 0;
            if (!SERVICES_IMPL.equals(services.getClass().getName())) throw new NoSuchFieldException(services.getClass().getName());
            if (servicesDn == null) servicesDn = field(SERVICES_IMPL, "dayNightService");
            if (servicesDn.get(services) == null) return 0;
        } catch (NoSuchFieldException e) {
            fieldsMissing = true;
            return DAYNIGHT_NO_FIELDS;
        } catch (ClassNotFoundException e) {
            fieldsMissing = true;
            return DAYNIGHT_NO_FIELDS;
        }
        ASLSystemAPI a = ASLSystemFactory.getSystemApi();
        if (a == null) throw new IllegalStateException("no system API");
        DayNightService d = a.getDayNightService();
        if (d == null) throw new IllegalStateException("no day/night service");
        return d.getDayNightModeSensorValue();
    }

    private static Field field(String owner, String name) throws ClassNotFoundException, NoSuchFieldException {
        Field f = Class.forName(owner).getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }
}

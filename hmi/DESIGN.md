# HMI package `wl`: design (phases 1 and 2)

Goal: the factory HMI of MU1161 (`MHI2_ER_VWG13_P4512`) shows and drives a wireless CarPlay session that has no USB
device behind it. Phase 1 is the part common to route A and route B: a virtual device in the factory Smartphone
Integration (SI) DSI, and the IPC with our daemons. Phase 2 (section "Phase 2") adds the stand-in `DSICarplay` of route
B, the audio source exchange with airplayd, and the hotspot switch. Nothing here has run on a unit.

## Delivery and loading (agreed with the sister project, CP)

- One JAR, a regular pmcp package `wl`: `pmcp-wl-<sha8>.jar` on CP's `HMI_BOOT` list, loaded with
  `-Xbootclasspath/p` before J9 starts. No OSGi bundle slot (no Lateload 97–99), no `lsd.sh` change, no system property.
- Needed before J9: only the JAR on `HMI_BOOT`. It has to be on the prepended boot class path because it replaces one
  `lsd.jxe` class. Our daemons create `/ramdisk/wlcp/hmi/` at run time. The HMI needs nothing else.
- Replaced factory class (one): `de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget`. CP's packages replace
  none of the SI classes. They replace these (from the pinned JARs of `installer/build_sd.py`, commit 91d7f2c):
  ui `de.vw.mib.view.internal.AbstractViewHandler`; dn `asl.internal.carplay.target.ASLHandler`; np
  `asl.internal.carplay.target.HsmTarget`, `asl.internal.androidauto.target.AndroidAutoTarget`,
  `bap.mqbab2.audiosd.functions.CurrentStationInfo`; nai `de.esolutions.fw.comm.dsi.carplay.impl.DSICarplayProxy`,
  `asl.internal.carplay.common.CarPlayModeHandling`, `asl.internal.androidauto.target.{NavigationListener,RequestHandler}`,
  `asl.internal.navigation.api.impl.ASLNavigationServices`; zoom `de.esolutions.fw.dsi.keypanel.DSIKeyPanelDispatcher`;
  sl `de.esolutions.fw.dsi.trafficregulation.DSITrafficRegulationDispatcher`, `bap.mqbab2.navsd.functions.CurrentPositionInfo`;
  rg `asl.internal.mostkombi.streamsink.usecases.ChangeDataRate`, `asl.internal.navigation.map.kombi.MapViewerKombiNotifierModel`,
  `bap.mqbab2.navsd.functions.{ActiveRgType,DistanceToDestination,DistanceToNextManeuver,LaneGuidance,ManeuverDescriptor,RGStatus,TimeToDestination,TurnToInfo}`
  (all `de.vw.mib.` unless written in full).
- New classes, all in `com.wlcp.hmi` (no factory package): `WlHook`, `WlRuntime`, `WlState`, `WlState$Out`, `Session`,
  `SiInterceptor`, `SiPort`, `FactorySi`, `WlFiles`, `Identity` (+ `$1`, `$Probe`); phase 2: `StandIn`, `CpRuntime`,
  `CpPort`, `FactoryCp`; V5-10: `HfpDrop`, `BtPort`, `FactoryBt`. Phase 2 and V5-10 replace no further factory class.
  JAR 43 488 bytes (21 entries), sha256 `f8a84c89…` (`pmcp-wl-f8a84c89.jar`, host build 2026-11-28).

## Hook point

The build copies the factory `smartphoneintegration.target.HsmTarget` (sha256 `79d33982…`, class version 49) and adds
two calls, each wrapped in `catch Throwable` (`buildtools/Guard.java`):

| Method | Point | Call |
|---|---|---|
| `initializeDSI()V` | first instruction | `WlHook.attach(this)` |
| `deInitializeDSI()V` | before its one `RETURN` | `WlHook.detach(this)` |

Why this class:
- The factory runs `initializeDSI` from `registered()` when the SI DSI service appears, which is `SERVICE_TS_NS[125]`.
  `deInitializeDSI` runs from `unregistered()` and `shutdown()`. The hook therefore follows the life of the SI service
  exactly, including an SI restart.
- `attach` runs before the factory's `getService`, `addResponseListener` and `setNotification`, so our listener
  interceptor is in place before SI can send its first device list. No list is missed, and there is no window in which
  the HMI holds a list we have not seen.
- No CP package replaces it (list above). CP's np replaces the *carplay* `HsmTarget`, which is a different class. The
  touch class `TouchInputDeviceImpl` (the other working implementation starts there) has nothing to do with SI; phase 2
  does not need it either (touch reaches `DSICarplay.postTouchEvent`, see "Phase 2").
- The hook only installs two factory `DSIProxyInterceptor`s. The SI classes stay factory code.

The build compares every method of the patched class with the factory one (`patcher/TestSiHookPatch.java`). It also
runs the guarded calls without `WlHook`, with a throwing one, and with one that records the call order
(`patcher/TestNoHelper.java`).

## Verified on MU1161

Source: `archives/x-mu1161/jar/lsd-mu1161.jar`, sha256 `a0cc737ce40cf0ef95127fd9bf6d3c21a8ca2edeffe815a5d1adbbd2ae0f2599`
(the first `lsd_jar_sha256` of profile MU1161). Checked with `javap -s -c` (descriptors and call sites only).

| Item | Descriptor / fact |
|---|---|
| `api.dsiproxy.DSIProxy.addServiceInterceptor` | `(Ljava/lang/Class;ILde/vw/mib/asl/framework/api/dsiproxy/DSIProxyInterceptor;)V` (also without `I`) |
| `DSIProxy.addListenerInterceptor` | `(Ljava/lang/Class;ILde/vw/mib/asl/framework/api/dsiproxy/DSIProxyInterceptor;)V` (also without `I`) |
| `DSIProxyInterceptor` | `before(Ljava/lang/String;II[Ljava/lang/Object;)Z`, `after(...)V`; the factory passes (interface name, instance, method id, args). `false` drops the call, and `args` can be changed in place |
| `framework.internal.framework.dsi.proxy.DSIProxyTarget.createNotificationInvocationEvent` | `static (III[Ljava/lang/Object;)Lde/vw/mib/genericevents/EventGeneric;` (type index, instance, method id, args) |
| `genericevents.EventDispatcherHSM.sendSafe` | `(Lde/vw/mib/genericevents/EventGeneric;)V` (interface method) |
| `DSISmartphoneIntegrationListener.updateDeviceConnectionState` | `(IIII)V` = **(deviceId, connectionState, connectionMethod, validFlag)**. Factory proof: SI `HsmTarget.dsiSmartphoneIntegrationUpdateDeviceConnectionState` acts only if arg 4 `== 1`, logs "ID: arg1, DSIconnactionstate: arg2, connectionmethod arg3", and calls `DSIHandler.handleDsiApiUpdateDeviceConnectionState(III)V` with (arg1, arg2, arg3), which switches on arg 2. The skeleton (`DSINotificationListenerInvokationHandler.validUpdate`) treats the last `Integer` as the valid flag. Another working receiver's `(22339, state, 4, 1)` matches this. Our stage5 note `(id, state, ?, method)` was wrong |
| `updateDiscoveredDevices` | `([Lorg/dsi/ifc/smartphoneintegration/Device;I)V` (list, validFlag) |
| `DSICarplayListener.updateMode` | `([Lorg/dsi/ifc/carplay/Resource;[Lorg/dsi/ifc/carplay/AppState;I)V` |
| `DSISmartphoneIntegration` | `connectDevice(II)V`, `disconnectDevice(I)V`, `requestFactorySettings(I)V`, `requestAppConnectContextActive(Z)V` |
| `Device` | fields `deviceID I`, `deviceName`, `connectionType I`, `deviceAddress`, `connectionMethod I`; constructor `(ILjava/lang/String;ILjava/lang/String;I)V`; `Constants`: type WLAN 2, method CARPLAYVERIFIED 4, states 0 DISCONNECTED, 1 CONNECTED, 2 STARTED, 3 STOPPED, 4..10 FAILED_*, 8 FAILED_TIMEOUT |
| `org.dsi.ifc.carplay.DSICarplay` | 13 methods: `startService(ServiceConfiguration)`, `postButtonEvent(II)`, `postTouchEvent(II[TouchEvent)`, `postRotaryEvent(I)`, `postCharacterEvent(I[String)`, `requestModeChange(...)`, `responseUpdateMode(...)`, `responseBTDeactivation()`, `requestUI(I)`, `requestNightMode(Z)`, `requestSIRIAction(I)`, `responseUpdateMainAudioType(I)`, `requestUI2(String)`. There is **no** `postRotaryEventWithEvents` on MU1161 |
| `ServiceManager.bundleContext` | `public static Lorg/osgi/framework/BundleContext;`; `BundleContext.registerService(Ljava/lang/String;Ljava/lang/Object;Ljava/util/Dictionary;)Lorg/osgi/framework/ServiceRegistration;`. Also static `dsiServiceLocator`, `reflectionFactory`, `eventMain`, `eventDispatcher`, `mGenericEventFactory` |
| DSI type indexes (`RuntimeGeneratedConstants`) | `DSICarplay`/`Listener` 27, `DSISmartphoneIntegration`/`Listener` 125 |
| `connectivity.HsmTargetWLAN` | `getDefaultTargetId()` = 7800; field `stateWLANMain` is `final` and **package-private** (not private), type `StateWLANMain`; there `private int wlanRole`, `private boolean pendingHotspotState` |
| `connectivity.ASLWLANData.isWLANActivated` | `static ()Z` (also `isSimOrSurfstickInserted ()Z`) |
| `system.input.TouchInputDeviceImpl` | `protected createKeyPanelListener()Lorg/dsi/ifc/keypanel/DSIKeyPanelListener;`, package-private `updateTouchInput(IIIIIII)V` |
| SI `HsmTarget.initializeDSI` | `private ()V`, one `RETURN`; `deInitializeDSI` `private ()V`, one `RETURN` |
| Factory helper `framework.internal.framework.dsi.DSIInterceptor` | public abstract, implements `DSIProxyInterceptor`; protected `getDSIServiceMethodId(Class,String)I`, `getDSIListenerMethodId(Class,String)I`, `getNotificationListener(Class,int)Lorg/dsi/ifc/base/DSIListener;` |
| Class versions | `lsd-mu1161.jar`: 21644 classes at 46, 4644 at 49. Our output is all 46, as in CP's packages |

## Runtime

`attach` → kill switch? → method ids (`FactorySi.resolveIds`, the factory `DSIInterceptor` lookup) → one service
interceptor and one listener interceptor on SI instance 0 → poll thread `wlcp-hmi` (daemon, minimum priority, 500 ms).
`detach` removes both interceptors and forgets the state without reporting anything, because the SI service is gone.

Notifications to the HMI go through the SI skeleton notification listener (`DSIInterceptor.getNotificationListener`),
which is the same object the native SI calls. The valid flag, tracing and other interceptors therefore behave as they
do for a native update. Our own notifications pass our interceptor unchanged: we compare the calling thread.

### States (`WlState`)

| State | Meaning | Device listed |
|---|---|---|
| NONE | no valid, fresh session file | no |
| OFFERED | daemons offer a phone (`state=offered`) | yes |
| CONNECTING | the HMI called `connectDevice(our id)`; request `connect` sent; 30 s, then `FAILED_TIMEOUT` (8) and back to OFFERED | yes |
| STARTED | reported `2`, immediately followed by CONNECTED | yes |
| CONNECTED | daemons say `state=up`; reported `2` then `1` (this order is what the working implementation uses) | yes |
| ENDED | the user disconnected this session id; reported `0`; the device stays hidden until the daemons offer a new id or the file goes away | no |

Session `up` → `offered`: reports `0`, the device stays listed. Session gone or stale: reports `0` if we had reported
1 or 2, and the device is removed. When the device becomes listed, the list is published before the states. When it
is removed, the states end before the list is published.

### Virtual device

`Device(0x574C = 22348, <name>, 2 WLAN, "02:57:4C:43:50:01", 4 CARPLAYVERIFIED)`. The address is fixed since 2026-12-12
(`WlRuntime.CONSENT_ADDRESS`, locally administered, "WLCP"): it used to be the phone's address from the session file
(the AirPlay SETUP `deviceID`, else `macAddress`), which need not stay the same between sessions. Why 0x574C ("WL"):
the factory uses -1 as its invalid id, so we do not use it; 0 is avoided; 22339 and 200 are taken by the two other
known wireless implementations, so both can stay installed without a clash; the value fits 16 bits; native SI ids are
small counters (assumption). If a native list or state ever uses 22348, `wl` switches itself off until the next start.
The device goes after the native entries. It is not added while a native entry has the same address.

**Consent ("new device" popup).** The factory `SmartPhoneIntegrationPersistence` keeps 10 slots (placeholder address
`"empty"`), newest first, and persists only address, connection method, last method and blacklisted (namespace 5028,
key 200, version 6; a load failure clears it). `DSIHandler.handleDsiApiupdateDiscoveredDevices` takes the first entry
whose address (exact string) is among the discovered devices: last method 4, not blacklisted -> connect without a
popup; no entry -> `connectionHandlingNewDevice` -> the popup (car 2026-12-11: after every restart). Before our
device is listed in a session, `SiPort.ensureKnown` makes sure the fixed address is there: added at the front when
missing; repaired in place (not blacklisted, last method 4) when needed; else nothing is written. One entry thus covers
every phone, and the old per-phone entries roll out. Switch `SI_SEED_OFF` (next to the kill switch) turns it off.
hmi.log: `consent list: added with last method 4 (N other entries)` / `already listed with last method 4` /
`repaired (...)` / `failed: ...`. The settings app shows the list (Paired phones -> CarPlay consent list (car)),
our entry as "Wireless CarPlay (all phones)".

### Intercepted calls (everything else passes unchanged)

- HMI → SI `connectDevice(22348, m)` and `disconnectDevice(22348)`: dropped (the native SI does not know the id) and
  turned into a request to the daemons.
- SI → HMI `updateDiscoveredDevices(list, f)`: our entries are removed from `list`, the result is kept as the native
  base, our device is appended when listed, and `args[0]` is replaced.
- SI → HMI `updateDeviceConnectionState(id ≠ ours, 1 or 2, …)`: a native phone is active and the wire wins. Ours
  reports `0`, asks the daemons to disconnect and is hidden. When that device reports another state, ours comes back.

### IPC with our daemons (our own protocol)

| Path / port | Writer | Content |
|---|---|---|
| `/ramdisk/wlcp/hmi/session` | daemons (wlcpd / receiver), write `.new` + rename | `v=1`, `id=<1..32 of [A-Za-z0-9._-]>`, `state=offered\|up`, `name=<UTF-8 phone name>`, `bt=<12 hex, ':'/'-' allowed>`; ≤ 1024 bytes; unknown keys ignored. Phase 2 keys: `route=b` (airplayd: the stand-in runs), the phone's modes `screen=`, `audio=`, `speech=`, `call=`, `turns=` (see `airplayd/IPC.md`), `hotspot=want` (also honoured in a fresh `v=1` file without a session). Route B: airplayd writes `hotspot=want` from the supervisor's hint file `/ramdisk/wlcp/hmi-hint` (`airplayd/IPC.md`, "Hint file"), into the session file or, without a session, as a `v=1` + `hotspot=want` file it refreshes and removes; nobody else writes this file while airplayd runs. Heartbeat: rewrite at least every 5 s. If the mtime does not change for 15 s (HMI clock), the session counts as gone. No file = no session |
| `/ramdisk/wlcp/hmi/request` | `wl`, `.new` + rename | `v=1`, `hmi=<HMI start ms>`, `seq=<n>`, `req=connect\|disconnect`, `id=<session id>`. A new (hmi, seq) is a new request |
| UDP `127.0.0.1:57343` | `wl` → daemons | `WLHMI 1 <seq> <req> <session id>\n`: a wake-up only, may be lost; the request file counts |
| UDP `127.0.0.1:57344` | `wl` → receiver (route B) | phase 2 only: the stand-in's commands (`touch`, `knob`, `button`, `siri`, `night`, `showui`, `modes`, `hmi start\|stop`) and `audio granted <kind> <seq>`; airplayd answers `ok` / `err ...` (not read). Format: `airplayd/IPC.md` |
| UDP `127.0.0.1:57345` | receiver → `wl` (route B) | phase 2: `WLAUDIO 1 <seq> want <kind> on\|off`, `WLAUDIO 1 <seq> wants <kind,…\|none>`, `WLAUDIO 1 <seq> duck <ms> <volume\|->` and `WLAUDIO 1 <seq> unduck <ms>` (section "Ducking"); bound by `wl` (loopback) from the first stand-in registration; never answered on this port |
| `/ramdisk/wlcp/hmi/state` | `wl`, `.new` + rename | `v=1`, `hmi=`, `state=NONE\|OFFERED\|CONNECTING\|STARTED\|CONNECTED\|ENDED\|OFF`, `listed=0\|1`, `id=` (diagnostics, receiver gating) |
| `/mnt/ota/wlcp/logs/hmi.log` | `wl` | one line per event; at 24 KB it becomes `hmi.log.1` (2 x 24 KB); only when the directory exists and the guard keeps `/ramdisk/wlcp/log-space-ok` (>= 1024 KB free on `/mnt/ota`) |
| `/ramdisk/wlcp/reset.request` | `wl` (later) or the GEM button, `.new` + rename | the reset request, below |
| `/ramdisk/wlcp/reset.result` | `wlcp-guard`, `.new` + rename | `v=1`, `seq=<n>` (of the request), `result=ok`, `started=<wlcpd,airplayd,wlcp-bonjour>`, `receiver=enabled\|disabled` |

#### Reset request

The supervisor `wlcp-guard` (README, "Level 2c with the own receiver") restarts the wireless side on request. The HMI package may use
it later (e.g. a "reconnect" action); the GEM button "WL Reset Wireless CarPlay" writes the same file today.

- Write `/ramdisk/wlcp/reset.request.new` with one key per line, `v=1`, `seq=<1..999999999>`, `from=hmi` (the button writes
  `from=gem`), then rename it to `reset.request`. A file without a valid `seq` is still a reset (seq 0).
- The guard looks for it every second and deletes it, then: SIGTERM to airplayd, wlcp-bonjour and wlcpd, SIGKILL after 5 s; every
  crash latch and backoff cleared; `/ramdisk/wlcp/hmi/session` deleted (airplayd, its only writer, is stopped then: `wl` sees the
  session gone and ends what it reported); the three started again (only wlcpd while `RECEIVER_DISABLED` exists).
- Answer: `reset.result` with the request's `seq` (table above). btstack and the Bluetooth stack are never touched; the phone's next
  RFCOMM open reaches the new wlcpd through the bridge library.
- No guard running (no level 2c trial start in this boot): nothing happens and no answer comes; the request file stays until the next
  boot (`/ramdisk`). A writer should wait at most 30 s for the answer.

Phase 1 opens no listening socket; phase 2 binds 127.0.0.1:57345 only once a route-B stand-in was registered. The poll
thread reads the session file every 500 ms; an interceptor call, a stand-in call or an audio datagram wakes it at once.

### Fail-safe rules

1. Every factory → `wl` call is wrapped in `catch Throwable` by the build. `WlHook` and `SiInterceptor` catch every
   `Throwable` as well. A missing or broken `wl` class leaves the factory method as it was.
2. Without a valid, fresh session file nothing is added, dropped or reported. The interceptors pass every native call
   unchanged and keep only a copy of the last native list. With no session they also drop `connect`/`disconnect` for
   id 22348, which SI does not know anyway.
3. Kill switch `/mnt/persist/wlcp/HMI_DISABLED`: when it is present at `attach`, nothing is installed. When it
   appears later, `wl` ends what it reported (`0`), removes its device, uninstalls both interceptors within 0.5 s and
   stays off until the next HMI start.
4. Any unexpected `Throwable` in `wl`, method ids that cannot be used, or an id clash switches `wl` off for this start.
   The interceptors pass everything at once. The cleanup with factory calls runs on our thread, never inside a factory
   `before()`.
5. Factory calls and file writes run only on the poll thread and outside our lock. The interceptors only change state.
6. J9 CDC 1.1 only: no `StringBuilder`, `java.nio`, `java.util.concurrent`, class literals, lambdas or
   try-with-resources. RefCheck checks every reference against the unit's own class library.

## Route A vs B

- A: the real `DSICarplay` comes from a copy of the factory `dio_manager`. The HMI's CarPlay target then needs only our
  SI device (phase 1) to reach `startService`; audio and touch take the factory path. Phase 2 does nothing in route A
  except the hotspot switch (the stand-in needs `route=b` in the session file).
- B: our own receiver (airplayd). Phase 2 registers the stand-in `DSICarplay`, forwards the HMI's calls to airplayd's
  command port, reports the phone's modes and the audio type to the HMI, and passes the HMI's audio grant back.

## Phase 2

### Stand-in DSICarplay without a bundle (verified on MU1161)

Possible without an OSGi bundle of our own, from the SI hook's poll thread:

| Item | Fact (javap / static tables of `lsd-mu1161.jar`) |
|---|---|
| Who finds DSI services | `framework.internal.framework.dsi.skeleton.DSISkeletonTarget` is an OSGi `ServiceListener` with the filter `(&(!(objectClass=org.dsi.ifc.base.DSIListener*))(objectClass=org.dsi.ifc.*))`; `serviceChanged` takes **any** registered service that is a `DSIBase`, reads `objectClass` and the `Integer` property `DEVICE_INSTANCE` (must be `< RuntimeGeneratedConstants.INST_NMBS[type]`, = 1 for type 27), and on REGISTERED (1) calls `register` (OSGi `DSIListener` proxy with `DEVICE_NAME = LISTENER_TS_NS[27]` = the response listener) and `addService` (slot + `DSIProxyTarget.createServiceRegisteredEvent(27, 0)` → the CarPlay target's `registered()`); on UNREGISTERING (4) `unregister` + `removeService` (slot cleared, `unregistered()`); MODIFIED (2) is ignored |
| How the factory registers | `de.esolutions.fw.dsi.carplay.DSICarplayProvider` (extends `dsi.base.AbstractProvider`) → `registerProvider`: `BundleContext.registerService(getName() = "org.dsi.ifc.carplay.DSICarplay", provider, Properties{DEVICE_NAME = name, DEVICE_INSTANCE = Integer(instance)})` |
| Our registration | `ServiceManager.bundleContext` (`public static BundleContext`, the ASL framework bundle) `.registerService("org.dsi.ifc.carplay.DSICarplay", standIn, Hashtable{DEVICE_NAME, DEVICE_INSTANCE = new Integer(0)})`; `ServiceRegistration.setProperties(Dictionary)`, `.unregister()`, `.getReference()`; `BundleContext.getServiceReferences(String, String)`. A service registered with another bundle's context is an ordinary OSGi service |
| Service calls | HMI → `DSIProxyTarget.handlerInvoke` → `DSISkeletonTarget.serviceInvoke` → generated `lr.mma.LR29f6592c3.invoke` casts to `org.dsi.ifc.carplay.DSICarplay` (ids 77–89: startService, postButtonEvent, postTouchEvent, postRotaryEvent, requestNightMode, postCharacterEvent, requestModeChange, responseUpdateMode, responseBTDeactivation, requestUI, requestSIRIAction, responseUpdateMainAudioType, requestUI2; 90–95 set/clearNotification). Runs on the ASL thread. Our class implements the interface directly (no `java.lang.reflect.Proxy`) |
| Synchronous call | `PTCC.CFG` (host read of the static table): `servicesSyncMsIds[27] = [83]` = `requestModeChange`, its response `listenersSyncMsIds[27] = [[107]]` = `responseModeChange`; every other DSICarplay call is fire-and-forget. A missing response blocks the request queue until the DSI timeout, so the stand-in answers every `requestModeChange` |
| Notifications to the HMI | `DSIProxyTarget.prepareSetNotification` passes `DSISkeletonTarget.getNotificationListener(27, 0)` to the service's `setNotification`; the stand-in keeps it and calls `DSICarplayListener.updateMode(Resource[], AppState[], 1)` / `updateMainAudioType(int, 1)` on it (fallback `DSIInterceptor.getNotificationListener(DSICarplayListener, 0)`), the same object the esolutions provider calls (`AbstractProviderBase.setNotification`). Notified attributes of type 27: `[8, 7, 3, 4, 5, 6, 2, 9, 10, 12]` (9 = ATTR_MODE, 12 = ATTR_MAINAUDIOTYPE) |
| Responses to the HMI | `DSIInterceptor.getResponseListener(DSICarplayListener, 0)` = `Constants.RES_LISTENER_SKELETON_MX[27]` (made by the skeleton's `register`) `.responseModeChange(Resource[], AppState[], 1)`; `HsmTarget.dsiCarplayResponseModeChange` acts only when the last argument is 1 |
| Withdrawal next to a native service | the skeleton ignores an UNREGISTERING whose `DEVICE_INSTANCE` is out of range ("unexpected device instance id and will be ignored"), so `setProperties(DEVICE_INSTANCE = 0x574C)` (a MODIFIED event, ignored) before `unregister()` keeps the native service in its slot. Without a native service the plain `unregister()` tells the HMI the service is gone |
| Registration race | if a native service shows up right after ours, ours is withdrawn the same way and the native one is announced to the skeleton again: `DSISkeletonTarget.serviceChanged(new ServiceEvent(REGISTERED, nativeRef))` on the skeleton taken from the private field `DSIServiceLocator.skeletonTarget` (reflection, this path only) |

### Flows

- Gate: the session file has `route=b` (airplayd writes it). No `route=b`, no stand-in. Kill switch, any `wl` fault and the
  SI service going away withdraw it. A Throwable of phase-2 code switches phase 2 off for this start; phase 1 goes on.
- Register (poll thread, before the SI reports of that poll, so the CarPlay target has its service before SI says
  CONNECTED): only when `getServiceReferences(DSICarplay)` shows no native instance 0. Withdraw: after the SI reports
  (SI ends `0` first). A native service appearing withdraws ours at the next poll (hidden from the skeleton); ours is not
  registered again while a native one exists.
- HMI → airplayd (UDP 127.0.0.1:57344, `airplayd/IPC.md`), queued on the ASL thread and sent from the poll thread:

| DSICarplay call | Command |
|---|---|
| `startService(cfg)` | `hmi start <xResolution> <yResolution>`; `cfg.startInNightMode` is the HMI's day/night (sent only while the car's sensor is unknown, see below); from then on the modes go to the HMI |
| `postButtonEvent(b, s)` | `s` 0 pressed / 1 released. SELECT `knob down`/`knob up`; VOICE `siri down`/`siri up`; LEFT/RIGHT/UP/DOWN (pressed) `knob nudge ±1 0`/`0 ±1`; on release: HOME `button home`, BACK `button back`, SKIP/SEEK_FORWARD `button next`, SKIP/SEEK_BACKWARD `button prev`, ACCEPT_CALL `button hook`, END_CALL `button drop`, FLASH_CALL `button flash`, PLAY_PAUSE / PLAY / PAUSE `button playpause`/`play`/`pause`; PRIMARY, SECONDARY: logged |
| `postTouchEvent(src, st, ev[])` | factory caller `ASLHandler.handleHmiSimpleTouchEvent`: `(1, 1 pressed / 0 released, {TouchEvent(x, y)})`, 2 = two fingers. `touch down X Y`, a press while down `touch move X Y`, `touch up X Y` (first finger) |
| `postRotaryEvent(n)` | `knob rotate n` (clamped ±127, 0 dropped); the factory sends ±1 |
| `postCharacterEvent` | logged (airplayd has no keyboard input) |
| `requestModeChange(rr[], ar[], why)` | per `ResourceRequest`, in the order of the HMI's calls (queued with the other commands): `modes screen\|audio take\|untake\|borrow\|unborrow`, for a screen take/borrow with the HMI's priority as a 4th word (`user` for RESOURCETRANSFERPRIORITY_USER_INITIATED 1, `nice` for 2) when the session file has `modereq=prio`; answered at once with `responseModeChange(resources, appStates, 1)`, take/borrow → owner main unit, untake/unborrow → device, the rest as last reported (the HMI ignores this answer: `DSIHandler.handledsiCarPlayResponseModeChange` "dont react"). A screen request then waits for the phone's answer ("Screen echo" below). App state requests: logged |
| `responseUpdateMode`, `responseBTDeactivation` | logged |
| `requestUI(ui)` | `showui` (HOME), `showui mobilephone:` / `maps:` / `music:` / `nowplaying:`; `updateMode` is sent again once the phone answered (the HMI waits for the screen at the device; "Screen echo") |
| `requestUI2(url)` | `showui <url>` (printable, no spaces, ≤ 200 characters; else `showui`) |
| `requestNightMode(b)` | logged; `night 1` / `night 0` only while the car's sensor is unknown (below) |
| `requestSIRIAction(a)` | START `siri down`, STOP `siri up`, PREWARM logged |
| `responseUpdateMainAudioType(t)` | the audio grant, below |
| `setNotification(…, l)` | `l` kept for the notifications; `clearNotification`: nothing |

- Day/night without a session (car test 2026-12-13: the phone started in day mode at night). The phone reads `/info`
  (`nightMode`, the displays' `uiAppearanceMode` / `mapAppearanceMode`) BEFORE the HMI's `startService`, so the `night`
  from `startService` came too late for it. Now the poll thread also reads the factory `DayNightService`
  (`ASLSystemFactory.getSystemApi().getDayNightService().getDayNightModeSensorValue()`, MODE_DAY 1 / MODE_NIGHT 2; the
  factory Android Auto `ASLHandler` reads it the same way) once per second.
  - It sends `night 0|1` to airplayd on a change, also without a session. Outside a session it is sent again every 30 s
    (airplayd keeps the value for the next `/info`; the resend is for a restarted airplayd). In a session only on a
    change, as wired CarPlay (airplayd passes every `night` to the phone as `setNightMode`, and on a change of the value also as
    `uiAppearanceUpdate` / `mapAppearanceUpdate` per display, airplayd/IPC.md; a restarted airplayd ends the session anyway).
  - The sensor stays the source during a session too (car 2026-12-17: the phone stayed in day mode all night over
    wireless while wired CarPlay went dark). Root cause: a fixed coded default, or a change the factory never forwards to
    the stand-in. The HMI's `requestNightMode` / `startInNightMode` come from
    `AslTargetSystemGeneral.processDayNight(configManagerDiag.getSystemDayNightModeDefault())`, which uses the car's
    DisplayDayNightDesign only when the coded default is 2 (auto); any other default is a FIXED day or night. And the
    factory `ASLHandler.handleDayNightMode` calls `requestNightMode` only when its `properties.isConnected()`, which may
    never be true for the stand-in: the old rule then kept the `startService` value for the whole session. The native
    wired CarPlay (`dio_manager`, strings `ATTR_DISPLAYDAYNIGHTDESIGN`, `<NIGHT_MODE> Flag`) follows
    `DSIGeneralVehicleStates` attribute 16 (DisplayDayNightDesign) directly; `DayNightService.getDayNightModeSensorValue()`
    is that same attribute (`DayNightServiceImpl.updateDisplayDayNightDesign`: true → 2, false → 1; 1 until the first
    update). So wl does what the wired path reportedly does (the strings alone do not prove it; the car showed wired
    CarPlay going dark). Intended: a coded fixed default (for example permanent night) is ignored by wireless CarPlay,
    which follows the sensor; the radio's own skin still follows the coded value.
  - The stock sensor starts at 1 (day) until the first DSI update: a "day" right after boot cannot be told apart from
    "not known yet" (at night a short day phase is possible before the first update).
  - The HMI's own value (`startService`, `requestNightMode`) is logged ("the HMI says day, the car's sensor (night) is
    kept") and sent only while the sensor is unknown (system API not made yet, a value other than 1/2, or reads paused
    after failures); it is not resent.
  - Unknown values (not 1/2) send nothing; before the HMI created the factory system API and its day/night service the value is unknown (read by reflection:
    `ASLSystemFactory.systemApiInstance`, `ASLSystemAPIImpl.systemServices`, `SystemServicesImpl.dayNightService`, MU1161
    javap; never created by us: `getDayNightService()` would create `DayNightServiceImpl` and its DSI subscription on our
    thread). A missing field (another firmware): unknown for good, logged once. Three failed reads in a row: reads pause for 30 s, then go on (logged once, and again when readable).
  - Only the changes are logged ("day/night: night (the car's sensor)").

- Modes → HMI (`updateMode`, after `startService`, when they change): `screen=` → `Resource(2 MAIN_SCREEN, owner)`,
  `audio=` → `Resource(1 MAIN_AUDIO, owner)` with phone → 2 DEVICE, car → 1 MAINUNIT, none → 0, `?` → left out; the audio
  resource is at the device while airplayd wants main audio. App states: `speech=` → `AppState(3, 2, 2 speaking / 3
  recognizing)` or `(3, 0, 1 none)`, `call=` → `AppState(1, owner, 0)`, `turns=` → `AppState(2, owner, 0)`. The HMI
  enters its CarPlay context (71) itself after a screen owner 2; `wl` and airplayd never force a display context (95).
- Screen echo (visit 4, docs/29 V5-5/V5-6; factory facts from `javap -c` of MU1161): the HMI sets its own screen source
  when it asks (`ASLHandler.handleAslApiLeaveCarPlayCanvas`: "Take Screen: Carplay canvas was left", priority
  USER_INITIATED, source → main unit) and learns the phone's answer only from `updateMode`
  (`CarPlayModeHandling.handleModeChanges`: owner DEVICE while the canvas is not visible → observer 6100008, context switch
  to CarPlay; a 300 ms edge-delay timer after a take does the same). The factory DSICarplay sends `updateMode` on every
  `modesChanged`; `wl` sends it only on a change, so after a screen request or `requestUI` it waits for the phone's answer
  (`screen=` changes) or `ECHO_MS` (2.5 s) and then sends `updateMode` also when nothing changed.
  Rule (user decision 2026-11-28, after card 1 a6e484fe): `wl` NEVER takes the screen from the car. The radio has its own
  priority (notifications, drive profile, nav prompts, GEM); `wl` only makes sure CarPlay comes back once the car ended its
  own use, so the screen is never left black. Hence:
  - take or borrow: while the HMI holds the screen (`hmiHolds`: from its take/borrow until its untake/unborrow or a
    `requestUI`), every `updateMode` reports the screen at the main unit, whatever the phone says; the phone's answer is
    reported only when it gave the screen (`screen=car`). A phone that kept it is logged (`cp screen take (<reason>): the
    phone did not give the screen (phone); the car keeps it, nothing reported (wl never takes the screen)`) and left
    alone. The f8a84c89 restore (`updateMode` with the screen at the device after a refused take) and its switch
    `HMI_NO_RESTORE` are gone: such a restore could close GEM and other car screens.
  - untake/unborrow (the car ended its use, e.g. "Unborrow Screen: Popup was closed") but the phone keeps the screen at
    the car: `showui` to the phone (what the HMI's own sync watchdog `ASLHandler.checkForSync` and the user's way back do),
    then reported after its answer; at most `SHOWUI_MAX` (3) per `SHOWUI_WINDOW_MS` (60 s). Log `cp screen given back
    (<reason>) but the phone keeps it at the car: showui`.
  - `requestUI` (the HMI itself asks for CarPlay): confirmed after the phone's answer.
  - Not covered: a car screen the HMI opens without any `requestModeChange` to DSICarplay; then a later change of the
    phone's own modes is reported as it is, like the factory DSICarplay of the cable does.
- Audio source (factory facts: `DSIHandler.handledsiCarPlayUpdateMainAudioType` asks for the source only when
  `CarPlayGlobalProperies.getCurrentMainAudioSource() == 2`, i.e. after `updateMode` put MAIN_AUDIO at the device; it then
  calls `CarPlayAudiohandling.handleAudioSourceChange` and later `DSICarplay.responseUpdateMainAudioType(granted)`,
  `ASLHandler.getAnswerForMainAudioType`: connection 163 → 3 telephony, 162 → 2 media, 152/153 → 4 speech, ringtone → 1
  alert or 3, else 0; otherwise it answers at once with the same type. dio_manager waits for this answer before it opens
  stream 100):
  1. airplayd → `wl`, UDP 127.0.0.1:57345 (`wl` binds it, loopback only, from the first route-B registration):
     `WLAUDIO 1 <seq> want media|alert|phone|speech on|off` when stream 100 (by audioType) or 102 starts/ends, and
     `WLAUDIO 1 <seq> wants <kind,…|none>` every refresh. `wl` never answers on this port.
  2. `wl` → HMI: the wanted kind with the highest priority (phone > speech > alert > media) as
     `updateMainAudioType(type, 1)` (`AUDIOTYPE_*`: alert 1, media 2, telephony 3, speechRecognition 4; none 0 when all
     wants are off).
  3. HMI → `wl`: `responseUpdateMainAudioType(granted)`.
  4. `wl` → airplayd command port: `audio granted <kind|none> <seq>` on the HMI's answer, after 5 s without an answer
     (`none`), in reply to every `want` datagram, and `none` when the stand-in goes away.
- Ducking (navigation prompts), below.
- Hotspot (both routes): when the fresh session file has `hotspot=want` (also a file that is not a session, e.g. `v=1` +
  `hotspot=want` written by the BT side before any phone session; on route B airplayd writes it from the supervisor's hint
  file `/ramdisk/wlcp/hmi-hint`, `airplayd/IPC.md` "Hint file"): every 2 s read `EventDispatcherHSM.getTarget(7800)`
  (must be `connectivity.HsmTargetWLAN`) → package-private `stateWLANMain` → private `wlanRole` (int) and
  `pendingHotspotState` (boolean), plus `ASLWLANData.isWLANActivated()` (reflection, read only). On = pending, or
  activated with role 1 (AP) or 4 (combined) — the same test as `StateWLANMain.isHotspot`. Roles: 0 unknown, 1 AP, 2 client,
  4 combined. Switchable only when off, nothing pending, WLAN not activated and role 4 or 2 (the toggle ends in `setRoleAP`
  there; in role 1 it does nothing, and with WLAN active in role 2 it would switch the client link off, so that is never
  touched); any other role or WLAN value and a state array shorter than 3 are not touched (logged once). Switchable and off twice in a row → `ServiceManager.mGenericEventFactory.newEvent(0, 7800, 1073941842)` + `eventMain.getEventDispatcher()
  .sendSafe` (`StateWLANMain.handle` case 1073941842 flips `pendingHotspotState` and sets the AP/combined role or
  activates WLAN). At most two switches per HMI start, 20 s apart, never while on (the event is a toggle, so it is never
  used to switch off). Every read state change and every switch is logged.

### Ducking

A navigation prompt plays on stream 101 (alternate audio, the alert channel ANN3); the phone sends `duckAudio` (durationMs,
volume) when it starts and `unduckAudio` (durationMs) when it ends. Factory facts (javap): `DSICarplayListener.duckAudio(int,
double)` / `unduckAudio(int)` → `HsmTarget.dsiCarplayDuckAudio` / `dsiCarplayUnduckAudio` → `DSIHandler.handledsiCarPlayDuckAudio`
→ `CarPlayAudiohandling.setAudioConnection(155, true)` (unduck: `releaseAudioConnection(155, true)`); neither value is used.
`wl` makes the same listener call the factory DSICarplay of the cable makes; no factory class is patched for it
(`DSICarplayListener` is in the identity fingerprint already).

1. airplayd → `wl`, UDP 127.0.0.1:57345 (`airplayd/IPC.md` "Ducking", with `duck_mode = factory`, and in `soft` when the car's own source plays, see step 5): `WLAUDIO 1 <seq> duck <ms>
   <volume|->` and `WLAUDIO 1 <seq> unduck <ms>` for the session the HMI follows; airplayd's own unduck at the 101 teardown,
   session end and exit while a duck is outstanding. `<ms>` digits (clamped to 60000), `<volume>` digits with one dot
   (clamped to 1; `-` = none, passed as 0.0); anything else is refused. Nothing is answered. `<volume>` is airplayd's linear
   level (the phone sends dB, airplayd converts: -20 dB → `0.100`; `airplayd/IPC.md` "Ducking"), never negative.
2. The receive thread keeps only the newest of the two (duck, unduck) under the lock; the poll thread calls, on the listener
   `updateMainAudioType` uses (the one the HMI gave in `setNotification`, else the interceptor's):
   - duck while not ducked and the HMI started the service: `duckAudio(ms, volume)`, log `cp duckAudio(<ms> <vol>)`; before
     `startService` ignored (logged); while ducked only the safety timer restarts (no second call);
   - unduck while ducked: `unduckAudio(ms)`, log `cp unduckAudio(<ms>)`; while not ducked nothing (logged).
3. Safety (the car's audio must never stay lowered): `wl` calls `unduckAudio(<the duck's ms>)` itself, log `cp unduck
   (safety: <reason>)`, when the stand-in is withdrawn (session end, route change, native DSICarplay, SI service gone, kill
   switch, fault; before the unregistration, while the listener path exists) and `DUCK_SAFETY_MS` (20 s) after the last duck
   without an unduck (one timer). A failed `duckAudio` still counts as ducked (the factory may already have set connection 155; logged once per distinct failure), so the phone's unduck, the safety timer and the withdrawal release it; after a
   failed `unduckAudio` it counts as not ducked as well (logged; no retry loop). Duck datagrams without a stand-in are dropped.
4. [unverified: whether connection 155 ducks or mutes the car's audio, and whether the HMI needs anything else first; car
   test: a prompt during radio/media of the car, log lines above and airplayd's `hmi audio: duck|unduck`]
5. Since the RC after v2.2.2 airplayd's default is `duck_mode = soft` (`airplayd/IPC.md` "Ducking"), chosen per prompt: while
   CarPlay music plays airplayd lowers its own music and sends no duck / unduck datagram, so `wl` does not call `duckAudio`
   and connection 155 stays untouched (car test 2026-12-20: on this VW it paused CarPlay music briefly, as wired CarPlay);
   while the car's own source plays (radio, USB, car Bluetooth) the prompt comes as above, so connection 155 mutes that
   source for it (car test 2026-12-20: radio muted for the prompt, then back). Nothing changes in `wl`: the safety timer and
   the withdrawal only act after a duck it received.

### Touch without TouchInputDeviceImpl

The factory CarPlay target already sends touch to `DSICarplay.postTouchEvent` with coordinates
(`ASLHandler.handleHmiSimpleTouchEvent`, the only call site), so route B takes touch from the stand-in. `wl` does not
replace `system.input.TouchInputDeviceImpl` (no CP package replaces it either). If the car shows that the simple touch
event never fires for our session, the fallback is a guarded copy with two calls (`createKeyPanelListener`,
`updateTouchInput`), not written now.

### Classes and threads

| Class | Role |
|---|---|
| `StandIn` | `implements org.dsi.ifc.carplay.DSICarplay`; ASL thread; maps each call to a command line or a state change, queues it, catches every Throwable (also when `CpRuntime` is broken), ignores calls after withdrawal |
| `CpRuntime` | phase-2 logic on `WlRuntime`'s poll thread (`beforeSi`, `afterSi`, `detached`, `shutdown`); the audio port thread `wlcp-hmi-audio` (daemon, minimum priority, 1 s receive timeout) only queues |
| `CpPort` / `FactoryCp` | the factory side (OSGi registration, listener path, WLAN target); the host tests use a fake |

The phase-1 rules hold: factory calls and datagrams only on the poll thread, outside every lock; J9 CDC 1.1 API only
(RefCheck). Log lines of phase 2 start with `cp ` in `/mnt/ota/wlcp/logs/hmi.log`.

### Not replaced (CP coordination)

Phase 2 replaces no class: not `DSICarplayProxy` or `CarPlayModeHandling` (CP's nai), not the carplay `HsmTarget` or
`ASLHandler` (CP's np/dn), not `TouchInputDeviceImpl`. nai's `DSICarplayProxy` (the esolutions comm proxy behind the
native provider) is not on the stand-in's path. The CarPlay target handles our `updateMode` with `CarPlayModeHandling`,
so in CP's packages that is nai's copy: route B has to be tried with nai installed.

## HFP drop (V5-10): calls through CarPlay in a wireless session

User decision (docs/29): calls go through CarPlay while a wireless session lives, separate switch, default off. Research:
private research notes (2026-11-28), part B, mechanism B-1 (stock DSI path, no
btstack change, no bthook library touched).

- Switch: `/mnt/persist/wlcp/HFP_DROP_ON` (next to the kill switch; absent = off, the
  default). Checked at every attempt; removing it stops further requests. The kill switch `HMI_DISABLED`, an identity
  mismatch or a `wl` fault stop the poll thread and with it this part.
- Trigger: our SI state CONNECTED with a session `state=up` (the phone is in a wireless CarPlay session), then
  `SETTLE_MS` (3 s); checked every 2 s on the poll thread (`WlRuntime.step` → `HfpDrop.poll`, after the SI reports).
- Address: the session file's `bt=` (the session phone, written by airplayd), compared in **both byte orders** with the
  trusted devices of the HMI's phone module (`ASLPhoneData.trustedBTDevices`: `ConnectedDevice.device.deviceAddress`,
  normalised like `Session.normalizeAddress`). Exactly one matching device: its address is sent **exactly as the HMI keeps
  it** (the stock handler compares with `equalsIgnoreCase`, so the HMI's own string is the safe format). No match: nothing,
  one log line with the address forms of the list (length and separator, no digits), watched on. More than one: nothing
  for this session. An empty address is never sent (`FactoryBt` refuses it; in the stock handler it means every trusted
  phone). `bt-last-phone` is not used: `bt=` is the session's own phone and both byte orders are compared anyway.
- Conditions: HFP (`connectedServices` contains 2) connected to that device and no call line in use
  (`ASLPhoneData.usedCallLines`); otherwise wait (logged once).
- Event (`FactoryBt.disconnectBt`): `ServiceManager.mGenericEventFactory.newEvent(3600032)` (a service event),
  `setString(0, address)`, `setBoolean(1, false)` (media kept), `setBoolean(2, true)` (phone profiles), then
  `eventMain.getEventDispatcher().sendSafe`. `EventDispatcherImpl.send` routes a service event through the
  `ServiceRegister` to its observer; `ASLPhoneAPIImpl` pre-registers service 3600032 for target 5259
  (`HsmPhoneBluetoothServiceConnect`), whose idle state `StateBluetoothServiceConnectInit` calls `disconnectBT(addr,
  phone, media)` → `DSIBluetooth.requestDisconnectService(addr, 2)` (+ `(addr, 4)` SIM access if connected). This is the
  path of an ASL API call; the stock MU1161 code itself never sends 3600032 (only the API constant and the registration
  exist). The phone data is read only after `getTarget(5259)` shows that target (`ASLPhoneData.getInstance()` creates
  its instance lazily and unsynchronised, so it is never called before the phone module is up).
- Limits: at most 2 requests a session (the second only when HFP is seen connected again ≥ 10 s after the first, either
  back after it went away or never gone), at most 8 a start, ≥ 10 s apart. A new session id starts again.
- Session end: nothing is restored (the next ignition or the phone brings HFP back; DiPlay does the same). A restore with
  `DSIBluetooth.requestConnectService(addr, 2, role)` would need the stock `role` and actively pages the phone: not done.
- Fail-safe: a failed read of the trusted list is retried at the next check; any other Throwable switches only this
  part off for the start (`hfp OFF for this start: …`), phase 1 and 2 go on. Log lines start with `hfp ` in
  `/mnt/ota/wlcp/logs/hmi.log` and name the phone only as `phone#<FNV-1a 32 of the address>`.
  The phone module classes are not part of the identity fingerprint: a missing member there ends in a `LinkageError` on
  first use, which switches only this part off.
- Classes: `HfpDrop` (logic), `BtPort` (interface), `FactoryBt` (unit side). Host tests in `TestWl` (`hfpDrop`,
  `factoryBt`: the real stock `EventGeneric` through a fake dispatcher).

## A2DP drop: no Bluetooth audio while a wireless session lives (issue #11)

Reason: issue #11, vitor 2026-12-17 (v2.2.1-rc.1). Music went silent while its progress ran on, Siri was audible. In that
session the phone never set up a CarPlay audio stream. About 50 s after the session went live, the car reconnected HFP
(DSIBluetooth service type 2) and A2DP/AVRCP source (65536) to the iPhone (reconnect indicator 65538 = 0x10002; our iAP2
client channel had been released and the link had gone down). iOS then sent media to Bluetooth A2DP, which was not the
car's source, and Siri to HFP; the HMI answered with "Borrow audio: Audio is not audible but overlain by another audio
source". The stock CarPlay Java code never drops A2DP itself.

- Same class and rules as the HFP drop (`HfpDrop.a2dp`, the HFP drop is `HfpDrop.hfp`): live session, SETTLE_MS, the
  session phone `bt=` in both byte orders, exactly one trusted device, its address exactly as the HMI keeps it, at most 2
  requests a session (the second only when A2DP is seen connected again >= 10 s after the first), >= 10 s apart, at most 8
  a start, a new session id starts again, nothing restored after the session.
- Differences: always on (no switch, user rule 2026-12-16: no media switches); A2DP carries no call, so no call check;
  `BtPort.trusted()` has a third column (A2DP/AVRCP source connected, `FactoryBt`: `connectedServices` contains 65536).
- Event: the same `ASL_PHONE_DISCONNECT_BT` (3600032) with `setBoolean(1, true)` (media profiles) and
  `setBoolean(2, false)` (phone profiles kept). MU1161 (javap of `StateBluetoothServiceConnectInit`, 2026-12-17): case
  3600032 reads P1 into local 4 and P2 into local 5 and calls `disconnectBT(P0, P2, P1)`; there P1 (media) alone guards
  `DSIBluetooth.requestDisconnectService(address, 65536)`, P2 guards HFP (2) and SIM access (4). The stock media source
  handling sends the related `ASL_PHONE_CANCEL_BT_AUDIO` (3600001: every device, media only) when it leaves Bluetooth audio.
- Log: `/mnt/ota/wlcp/logs/hmi.log`, lines ` | a2dp `, the phone as `phone#<FNV-1a 32>`. Any Throwable switches only this
  part off for the start; the kill switch and wl off stop it with the poll thread.
- The stock handler acts on 3600032 only in its idle state (`StateBluetoothServiceConnectInit`); in any other state of the
  Bluetooth HSM (for example during a connect) the event goes to the parent state and is lost without a trace. The retry
  after 10 s ("first request had no effect") covers this once (supervisor 2026-12-17).
- Open (car): whether btstack or the phone connects A2DP again at once (then the second request and the limit show it),
  and whether the bt-prio naming makes btstack reconnect the phone in the session (`btrc reconnect indicator`). If the
  naming is the trigger, the fix is to skip the priorised-device naming while a session is live (not done yet), not to raise
  the A2DP limits.

## Music paused at the start of a session

Car, 2026-12-23: with music playing, CarPlay music started right after connecting and stopped a few seconds later. In 4 of
4 sessions the phone closed the media stream (TEARDOWN 102) 2.41 to 2.48 s after our A2DP request: iOS pauses the playing
app when an audio output goes away. The drop has to stay (issue #11). User decision the same day: no start and stop and no
gap; every wireless session starts paused, the user starts the music.

- `MusicPause` sends one `button pause` (airplayd's media report) when CarPlay music starts within 6 s of the session going
  live. The stream opened 0.1 to 1 s after that; the HMI granted it the speakers about 2 s later, so ideally nothing is heard.
- One pause per session id. Not sent once the user touched the screen, a knob or a button in the session. wl never starts
  the music itself. A session that comes back after a lost connection has a new id and starts paused too.
- Music started by the user in the first seconds (before the A2DP drop took effect, about 5.5 s) is still paused by iOS.
- `CpRuntime` is behind `MusicPause.Audio`. Log: `hmi.log`, ` | music `: `pause sent to the phone`.
- Open (car): that the phone takes the pause this early in a session, and that nothing is heard before it.

## Bluetooth delete watch and bt-trusted (APP-DESIGN.md 2.4, 2.6)

User decision 2026-11-29: a phone deleted in the car's Bluetooth menu loses its wireless CarPlay pairing at once; "delete
all" and the Bluetooth factory reset remove **every** wireless CarPlay pairing (APP-DESIGN 2.6, F9). Research:
private research notes (2026-11-29); supervisor review with fixes R1-R3, F4-F10:
`.../sup-review-btdelete-20261129.md`; second review with fixes N1-N3: `.../sup-review2-btdelete-20261130.md`.

- **Reading the trusted list** (`FactoryBt`, `BtPort.trusted()`): wl never calls `ASLPhoneData.getInstance()` (an
  unsynchronised lazy singleton: a call from our thread could make a second instance while the factory makes its own) and
  never lets the JVM initialise `ASLPhoneData` (its static initializer reads `ServiceManager.configManagerDiag` and calls
  `PhonePersistence.getInstance()`, another lazy singleton; reflection on a static field initialises its class). The list is
  read by reflection from `HsmPhoneBluetoothServiceConnect.connectedDevicesTrusted` (`protected static java.util.HashMap`,
  javap) on the class of the registered target 5259 itself: a live instance, so the class is initialised and nothing is
  created. The factory `handleTrustedDevices` clears that map and **refills it in place** at every `updateTrustedDevices`, then
  assigns the same map object to `ASLPhoneData.trustedBTDevices`; a read can see it empty, partial or throw
  `ConcurrentModificationException`, so both readers believe only two equal reads in a row. `callActive()` (HFP drop) reads the
  private static `ASLPhoneData.instance` (javap: `private static ASLPhoneData instance`) by reflection, null = not ready = a call
  is assumed, and only after a trusted read returned a device (`handleTrustedDevices` calls `getInstance()` before it puts the
  first device, so the class is initialised then); unknown = a call (HFP is then not dropped). `BtPort.ready()` only checks
  that target 5259 is registered.
- **Start**: the trusted-list reads begin `BT_READ_DELAY_MS` = 30 s after target 5259 was first seen (`WlRuntime.btStep`, log
  `bt: phone module up: trusted-list reads start in 30 s`); until then the publisher and the watch get no list.
- **bt-trusted** (`BtTrustedPublisher`): the list read once a second on the poll thread (after the HFP drop), written to
  `/ramdisk/wlcp/bt-trusted` only after two equal reads in a row and only on a change; n 1..32, every address well-formed; an
  empty list is never published (a stable empty list removes the file); no file when `wl` is off or detached, the switch is set,
  or the publisher faulted (that only stops the file).
- **Observation** (`BtDeleteWatch`, `FactoryBtDsi`): one service and one listener interceptor on the factory Bluetooth DSI
  (`org.dsi.ifc.bluetooth.DSIBluetooth` / `DSIBluetoothListener`, type index 8, instance 0), installed in
  `WlRuntime.attach` right after the SI pair, removed at `detach`, at `wl` off and at the watch's own off. Method ids from the
  factory `DSIInterceptor` helper: service `requestRemoveAuthentication(Ljava/lang/String;)V` (RT 1010; null = all) and
  `requestRestoreFactorySettings()V` (RT 1014); listener `responseRemoveAuthentication(Ljava/lang/String;Ljava/lang/String;I)V`
  (RP 2009; result 0 = `RESULT_OK`, 1 = `RESULT_INTERMEDIATE`) and `responseRestoreFactorySettings(I)V` (RP 2012); none
  overloaded (javap, `lsd-mu1161.jar`). With interceptors present the factory sends **every** Bluetooth DSI call and
  notification through them, so each interceptor first filters **without any lock** on final copies of its ids (instance 0, its
  interface name, its two method ids) and a volatile off flag; only the four methods enter the watch's lock, to queue a copy
  (bounded, 8) of the arguments (parsed outside the lock). The interceptors **always return true without touching args** and
  never call anything on Bluetooth; an interceptor of an earlier attach is ignored.
- **Threads** (F4): `attach`, `detach` and `switchOff` (HMI thread or any) touch only the fields under the lock and set
  `resetRequested`; the poll thread forgets its own state (operation, last and stable list) at the start of its next poll.
- **Decision** (poll thread): the trusted list is read before the queue is drained. The list before a request is the
  **stable** list: the last one two successive reads agreed on, from earlier polls (a single empty or partial read never
  counts). One: the requested address is in it, a response with result 0 and the same address (`equalsIgnoreCase`) comes
  within 30 s, then two equal successive reads (polls after the response) no longer hold it, within 30 s of the response. All /
  factory: the addresses are that stable non-empty list; a response with result 0 (all: address null, empty or one of the
  list), then two equal successive reads holding none of them. A response with result 1 (`RESULT_INTERMEDIATE`) is logged
  (`<why>: intermediate result (1): waiting for the final result`) and ignored. Then `/ramdisk/wlcp/bt-deleted` (`v=1`, `hmi`,
  `seq`, `why=one|all|factory`, `n`, `t0..`; `.new` + rename; each event replaces the file). Anything unexpected writes nothing
  and logs one line: wrong argument types, a response with no request or of the other kind, another non-zero result, another
  address, a timeout, no stable list (or an empty one) before the request, a full queue, a new request before the last one was
  confirmed.
- **Switch and faults**: one switch for the whole feature, `/mnt/persist/wlcp/BT_DELETE_WATCH_OFF` (next to `HMI_DISABLED`;
  GEM button "WL switch bt-delete on/off", shown in "WL status"): at attach nothing is installed; `WlRuntime.btStep` looks at it
  every poll (one stat): seen, the interceptors are removed, bt-trusted is removed and the publisher stops, and no trusted list
  is read any more (also not for the watch); off until the next HMI start. `HMI_DISABLED`, an identity mismatch or a `wl` fault
  switch it off with `wl`. Any Throwable in the watch (also on a DSI thread) switches only the watch off; phases 1 and 2, HFP
  drop and bt-trusted go on. The Bluetooth DSI classes are not in the identity fingerprint: a missing member ends in a
  `LinkageError` at resolve, which switches only the watch off. One switch, not two: bt-trusted exists only for the forget paths
  of 2.6, and turning the delete watch off must also stop every new read of the phone module; HFP drop keeps its own
  `HFP_DROP_ON` (its own reads under `HFP_DROP_ON` are not stopped by this switch).
- **Emergency stop beyond wl** (review N2): the same file also stops the daemons' immediate path, so the switch stops a
  deletion that was already taken. wlcpd looks at it (one stat, at most once a second, only while a `bt-deleted` is to be
  accepted or a deletion mark or a forget all waits): while it exists no `bt-deleted` is accepted (one log line; the file is
  recorded as handled in `bt-deleted.done`, so it is not taken later either), and the `pN.del=1` marks and `fall=1` stay in
  `phones` but are not acted on (log `BT_DELETE_WATCH_OFF is set: deletions ... are held`); once the file is gone they go on
  (`BT_DELETE_WATCH_OFF is gone`). airplayd, at its start, leaves a `forget.pending` (or a leftover `.work`) that holds an
  `all=1` line as it is and applies nothing of it while the file exists (the `peer=` lines in that file wait too); the next
  airplayd start without the switch applies it. Not stopped: the slow path of 2.6 (misses over two HMI starts and two unit
  boots); without bt-trusted no new misses are counted, but a phone already due by misses still goes.
- **Log** (`hmi.log`, lines `btdel ...`, `bttrusted ...`, `bt: ...`): every observed call with its method, the address masked
  (`AA:BB:..:..:..:FF`, never the name), the result and the thread name, at most 40 lines a start; `watch on, ids=...`;
  `confirmed: bt-deleted seq=N why=... n=...`; `unexpected, nothing written: ...`; `OFF for this start: ...`.
- **Blind spots**: while SI is detached no event is seen; a removal by the native service itself is no event. The slow path of
  APP-DESIGN 2.6 stays the backstop.
- Tests: `TestBt` (fake Bluetooth DSI feeding the real interceptors inside a real `WlRuntime`): publisher content and the
  content-change rule, the 30 s start delay and no read before target 5259, lock-free filtering (a foreign call returns while
  the lock is held; a recorded method waits for it), delete one, failed result, result 1 then 0 (one, factory) and result 1
  alone, response without a request, another address, still listed, no response, delete all with and without a stable list,
  per-device responses, single empty or partial reads (never confirm, never the list before a request), factory reset,
  mismatched kinds, the switch at attach (no read at all) and later (bt-trusted removed, reads stop), detach/attach (also
  concurrently with the poll thread), `HMI_DISABLED`, install / resolve / uninstall faults, throwing reads. `TestWl`: `FactoryBt`
  reads the map of target 5259's own class by reflection and touches `ASLPhoneData` only after a device was listed.

## Bluetooth reconnect (backlog 6 and 7): trace and priorised device

The factory reconnect policy is native (btstack). The stock Java HMI:
- never subscribes the reconnect indicator (attribute 10) or the priorised device (17); it subscribes only 12, 6 and 14;
- handles `deviceDisonnectionInfo` in no state;
- never calls `requestSetPriorizedDeviceReconnect`.

Research: javap on the MU1161 lsd.jar (private notes). Classes: `BtReconnect`,
`BtReconnectPort`, `FactoryBtReconnect`.

**A. Trace** (switch `BT_TRACE_OFF`, file only):
- One listener interceptor on `DSIBluetoothListener` instance 0. Several interceptors per interface are fine: the skeleton
  keeps a copy-on-write array. It observes six methods and changes nothing:
  - `deviceDisonnectionInfo(address, name, reason)`: 0 other, 1 link loss, 2 by the phone (airplane mode is expected here);
  - `updateReconnectIndicator(ReconnectInfo, validity)`: indicator, device names, service types;
  - `updatePriorizedDeviceReconnect(on, address, validity)`;
  - `responseSetPriorizedDeviceReconnect(result)`;
  - `responseConnectService(address, name, service, role, result)`;
  - `responseDisconnectService(address, service, result)`.
- 30 s after the phone module's target 5259 was first seen, wl calls `dsiBluetooth.setNotification({10, 17},
  dsiBluetoothListener)` with the phone module's own objects (protected fields of `HsmPhoneBluetoothServiceConnect`).
  - The listener is the module's `HsmMethodAdapter`. When no state has the method, the adapter walks up the states and calls
    nothing, which is the path every `deviceDisonnectionInfo` already takes today.
  - If it returns false, the module is not up and it is retried after 5 s. A failure is logged once and not retried; the
    trace goes on without the two attributes.
- Log: `hmi.log`, ` | btrc `, at most 200 events a start.
  - Addresses are masked (`AA:BB:..:..:..:FF`).
  - The phone of the last wireless session is marked `[session phone]` in either byte order.
  - A full queue (16) counts lost events.

**B. Priorised device** (switch `BT_PRIO_OFF`, GEM "WL switch bt-prio"; default on):
- 5 s after a session went live (as HFP drop), wl takes the session phone (`bt=`) and looks for it among the trusted
  devices in both byte orders. Only exactly one match counts.
- It then calls `requestSetPriorizedDeviceReconnect(true, <that address exactly as the phone module keeps it>)`.
- Limits:
  - once per address a start, at most 3 requests a start;
  - nothing when attribute 17 already names that phone (either byte order). With the trace on, naming waits for the first
    attribute 17 or 10 s after the subscription. Only updates with validity 1 (`ATTRVALIDFLAG_VALID`) are believed, and
    the value is forgotten at detach;
  - an exception from the request is counted. After 3, part B is off for the start and the trace goes on.
- With the switch present:
  - nothing is named;
  - when attribute 17 reports a named device, it is cleared once (`false`, that address);
  - without attribute 17 (trace off), nothing can be cleared;
  - whatever the attribute names is cleared, not only what wl named in this start: the stock HMI never names a device, so
    a named device comes from wl (an earlier start) or from btstack itself; the switch means "no priorised device".
- Expected effect, to be confirmed in the car:
  - at the next ignition, btstack reconnects that phone first (item 7);
  - possibly it keeps trying to reach it after the phone turned airplane mode off (item 6).
- Whether btstack on MU1161 implements it at all shows in `set priorised answer: result=N` and in the attribute.

Any Throwable switches only this part off for the start: the interceptor is removed. wl off (the kill switch or a fault)
switches it off too. Phases 1 and 2, HFP drop and the delete watch are independent of it.

Not done (item 6, active reconnect): `requestConnectService` from wl. In the idle state, a failed answer the module did not
ask for is handled like its own failed connect: `setBTBondingError` plus HMI event 133. That is likely the "connection
failed" popup. It is decided only after the trace from the car.

Car checks:
1. Airplane mode on for 1 min, then off. Read the `disconnect info` reason, the `reconnect indicator` lines and whether any
   `connect answer` shows up.
2. A cold start with another phone in range: is the session phone the first to connect?
3. The `set priorised answer` result and the `priorised device` attribute after a session.

## OEM icon (visit 5): the phone's requestUI to the car's UI

airplayd announces the OEM icon in `/info` (`oemIconVisible`, `oemIconLabel`, `oemIcons`). A tap on it makes the phone send
`/command requestUI` (a burst of several). airplayd counts them for the HMI session and writes `oemui=N` into the session file.
A change of `oemui` after the HMI started the service is one tap (at most one per 2 s, `OEM_UI_GAP_MS`; the first count of
a session is only remembered). Today it is only logged. The tap is to open the WL settings page (APP-DESIGN.md; user
decision 2026-11-26: not the radio menu), which needs an "open page" call in CP's pmcp-ui extension point (after v2.0).
Known but unused: the factory `DSICarplayListener.oemAppSelected()` (`CpPort.oemAppSelected`); in MU1161 the listener proxy
forwards it to `HsmTarget.dsiCarplayOemAppSelected` -> `DSIHandler.handledsiCarPlayOemAppSelected` ->
`triggerObserver(6100007)`, the path a wired phone's tap takes (the car's own UI, like MENU).

## Build and tests

`ASM_DIR=…/asm-9.7 hmi/build.sh <lsd-mu1161.jar> <fresh dir>` pins the lsd jar (profile MU1161), ASM 9.7 and the
copied build tools, then: patch + method comparison; deterministic JAR `pmcp-wl.jar` (name for CP `pmcp-wl-<sha8>.jar`);
RefCheck + Verify; host tests `TestWl` (real factory `Device` and `DSIProxyInterceptor`, fake `SiPort`), `TestBt`
(bt-trusted and the Bluetooth delete watch, fake Bluetooth DSI), `TestCp`
(phase 2: real factory `DSICarplay` types, fake `CpPort`, a UDP socket as airplayd: registration and withdrawal, the race,
every DSICarplay method to its command, modes, the audio grant exchange over the real audio port, the hotspot rules,
kill switch, phase-2 fault, a broken stand-in never throwing); `TestNoHelper`. Phase 2 patches no factory class, so the
method comparison is unchanged. The airplayd side of the audio exchange: `make -C airplayd test` (`test_media`
hmi_audio part, `media_sim`).
ASM 9.7 on this machine: `upstream/tools/asm-9.7/`.

Provenance (GPL-3.0-or-later, same owner, sister project at commit 91d7f2c):
`buildtools/Guard.java` (sha256 588cf699…), `buildtools/RefCheck.java` (4b5cacaa…) and `buildtools/Verify.java` (from
`navactiveignore/patcher/`, 613b623e…, header credits its origin) are unchanged copies. `patcher/PatchSiHook.java` and
`patcher/TestSiHookPatch.java` are adapted from `ui/patcher/PatchMenuHook.java` (ce8c1e07…) and `TestMenuHookPatch.java`
(4b577cbd…). `build.sh` follows `ui/build.sh` (edd92b04…). The behaviour facts about another wireless implementation come
from our private notes; none of its code is used.

## Open points for the car

1. Does the HMI accept a device and states that did not come from SI? Check the list, the connect popup and the context switch.
2. The order `STARTED` → `CONNECTED` (both at once), compared with what the native SI sends for a wired phone (capture one wired session first).
3. `getDSIServiceMethodId`/`getDSIListenerMethodId` give usable ids (log line `attach ids=`), and
   `getNotificationListener` is not null when we publish.
4. Does the HMI call `connectDevice` by itself for a known device (persistence of 22348 in the last-connected list),
   and how does it react to `FAILED_TIMEOUT` and to `ENDED` (no auto-reconnect loop)?
5. Since 2026-12-12 the address is fixed (see "Virtual device"): no "new device" popup after a restart, one entry
   "Wireless CarPlay (all phones)" on the consent page, and nothing in the factory relies on it being the phone's.
6. The J9 accepts the version-46 copy of the version-49 SI `HsmTarget` (the same as CP's ui package, which is proven in the car).

Phase 2 (route B):

7. The skeleton accepts the stand-in (log `cp stand-in DSICarplay registered`; the factory trace "The service … was
   registered"), the CarPlay target calls `setNotification` and then `startService` after our SI `CONNECTED`
   (`cp HMI startService (WxH)`).
8. After `updateMode` with the screen at the device the HMI enters its CarPlay context (71) by itself, and our video on
   layer 59 shows; nothing forces context 95.
9. `updateMainAudioType` gets `responseUpdateMainAudioType` (log `cp HMI audio answer`), the libnvaudio connection then
   runs (airplayd: no `inactive` counts); which value the HMI answers for each kind.
10. Touch: `postTouchEvent` arrives (`touch down` in airplayd's log) and in which coordinate space (canvas vs 800×480);
    if it never arrives, the guarded `TouchInputDeviceImpl` copy is next.
11. `requestModeChange` answered at once does not confuse the HMI (no DSI timeout in the trace).
12. Withdrawal while a wired phone appears: the native service keeps working (the skeleton logs "unexpected device
    instance id" for ours, no "unregistered" for the native one).
13. Hotspot: `cp hotspot: wlan=… role=… pending=…` matches the settings screen; one switch turns it on and nothing else.
14. The requestUI URLs (`maps:`, `mobilephone:`, `music:`, `nowplaying:`) open the right app on the phone.

V5-10 (HFP drop, switch `HFP_DROP_ON`):

15. The event reaches the stock handler (`hfp asked the phone module to drop HFP of phone#…`, then `hfp phone#…: HFP
    disconnected`; stock trace `requestDisconnectService` / `dsiBluetoothResponseDisconnectService`). If the Bluetooth
    HSM is not in its idle state at that moment the event is not acted on: then the retry after 10 s shows it.
16. The address form of the HMI's trusted list (log `address forms` if there is no match) and that `bt=` matches it in one
    byte order only.
17. HFP stays off for the session (no reconnect by the iPhone or the stock `bluetooth` app; else the second change
    `requestReconnectSuspend`), calls run over CarPlay with audio both ways, no VW call popup; what the phone menu shows.
18. After the session: when HFP comes back and who brings it (next ignition at the latest).

A2DP drop (always on, issue #11):

A1. Before the session the phone is connected to the car as Bluetooth audio; after the session went live (and whenever the
    car reconnects it mid-session): `a2dp asked the phone module to drop A2DP of phone#…`, then `a2dp phone#…: A2DP
    disconnected`; music and Siri stay on CarPlay (airplayd `SETUP main high audio`), no Bluetooth audio source in the car.
A2. Calls through the car (HFP kept, HFP_DROP_ON absent) still work during the session.
A3. Read the `btrc reconnect indicator` lines together with the `a2dp` lines: an indicator naming the session phone with
    svc=0x10000 right after `btrc priorised device: on …` or after each A2DP drop means the bt-prio naming (or btstack's
    own reconnect) brings A2DP back; with the limit reached the music goes silent again (open point above).
A4. After the session ends, and at the next ignition (wired CarPlay or no CarPlay), Bluetooth audio connects again for that
    phone: the drop leaves no lasting "media off" on the unit or the phone.
A5. Music playing on the phone before it connects: nothing is heard in CarPlay after connecting and the player shows pause
    (`music` line); play starts it and it goes on.

Bluetooth delete watch (switch `BT_DELETE_WATCH_OFF` absent = on; GEM "WL switch bt-delete on/off"). Before the test keep a
copy of `/mnt/persist/wlcp/pairing/peers`, `peers.bak`, `/mnt/persist/wlcp/phones` and `forget.pending` (if present) on the Mac
(C6; files only, the identifiers are not shown). Order (C4): stop at the first anomaly and set the switch: it also holds a
deletion wlcpd already took (`wlcpd.log`: `BT_DELETE_WATCH_OFF is set: deletions ... are held`), but not the slow path.

19. Boot: `bt: phone module up: trusted-list reads start in 30 s`, about 30 s later `btdel watch on, ids=1010,1014,2009,2012`-like
    ids (from the factory lookup; logged at attach) and `bttrusted bt-trusted seq=1, N phone(s)`; N equals the car's
    Bluetooth list. "WL status" shows `switch bt-delete: on`.
20. A normal call over Bluetooth with the CarPlay phone and with a non-CarPlay phone; connect and disconnect both: no factory
    regression, no `btdel call` line other than the four methods.
21. Delete one **non-CarPlay** phone, then one CarPlay phone with no session running: `btdel call
    requestRemoveAuthentication(AA:BB:..:..:..:FF) thread=...`, then `call responseRemoveAuthentication(AA:BB:..:..:..:FF, name,
    0)`, then `confirmed: bt-deleted seq=1 why=one n=1`; in `wlcpd.log` `bt-deleted: ...` and `forget: CarPlay pairing #....
    asked of airplayd`. The response's address must be the request's (else `the response names another address`).
22. Only after 19-21 pass: delete all. Record what arg 0 of the response is (null, empty or one per device), whether it comes
    once, and any `intermediate result (1)` line (C5); `why=all`; in `wlcpd.log` `forget: every CarPlay pairing asked of
    airplayd (delete all / factory reset)`, in `airplayd.log` `forget all: K pairing(s) removed`; the peers file is empty
    afterwards (not missing). Bluetooth factory reset only if the user wants to lose every pairing that day:
    `requestRestoreFactorySettings()` / `responseRestoreFactorySettings(0)`, `why=factory`, the same forget all.
23. Any `responseRemoveAuthentication` without a request (e.g. pairing past the table limit) is logged and ignored.
24. Slow path (C7): no `is not in the car's Bluetooth list` miss is counted in `wlcpd.log` for a phone that is in the menu.
25. Session without re-pair (C8, N1): after deleting the CarPlay phone in 21, do not re-pair it; note whether it starts wireless
    CarPlay again over Wi-Fi alone. Expected in `wlcpd.log`: `... has a CarPlay session but no Bluetooth link: not taken as
    paired again` (one phone) or `forget: a CarPlay session without a Bluetooth link of its phone: not taken as paired again`
    (delete all), and the pairing still goes once the session ends. `(its CarPlay session with a Bluetooth link, paired
    again)` must appear only after a real Bluetooth re-pair.
26. Link flap (C9): after each deletion, no `is back after it was deleted ... (a new Bluetooth link` line unless the phone really
    was re-paired.
27. Emergency stop (N2), only if the user agrees: delete a CarPlay phone while its session runs (rule 4 makes it wait), then
    press "WL switch bt-delete" before the session ends: `BT_DELETE_WATCH_OFF is set: deletions ... are held`, the session
    ends, the `pN.del=1` mark stays in `phones` and no `forget:` line follows; switch it on again: `BT_DELETE_WATCH_OFF is
    gone`, then the forget at the next idle second.
28. A `bt-deleted` with `why=all|factory` that names no phone in `phones` is ignored (`names no phone known here: ignored`,
    N3); a real delete all always names at least one phone that had a Bluetooth link here.
29. Ducking ("Ducking"). Soft (default), two cases. (a) CarPlay music on, Maps route guidance; at a prompt airplayd.log has
    `/command duckAudio ..` then `duck soft (CarPlay music): <gain> over <ms> ms`, `unduck soft over <ms> ms` at its end,
    and no `hmi audio: duck` in airplayd.log and no `cp duckAudio` in hmi.log; by ear: the music goes down (not paused)
    under the prompt and back up. (b) The car's own source on (FM radio, USB or car Bluetooth), CarPlay connected with
    Maps route guidance; at a prompt airplayd.log has `duck factory (car source): <ms> <vol> to the HMI (<reason>)` and
    `hmi audio: duck ..`, hmi.log `cp duckAudio(<ms> <vol>)` then `cp unduckAudio(<ms>)`; by ear: the radio muted for the
    prompt and back afterwards (as v2.2.2). `cp duckAudio` in hmi.log only in case (b). `status`: `duckpath=soft|factory`.
    With `duck_mode = factory` (v2.2.2): car radio or car media on, CarPlay session with Maps route guidance; at a prompt airplayd.log has
    `/command duckAudio durationMs=.. volume=..` and `hmi audio: duck ..`, hmi.log `cp duckAudio(<ms> <vol>)`, then
    `cp unduckAudio(<ms>)` at its end; by ear: the car's audio lowered (not muted) under the prompt and back afterwards. No
    `cp unduck (safety: no unduck within 20 s)` in normal use.

### Run-time identity check

The JAR replaces a factory class, so `WlRuntime.attach` first compares a fingerprint of the classes actually loaded with the
stock MU1161 value (`Identity.EXPECTED`): FNV-1a 64 over the sorted declared fields, methods and constructors (names and
types, no modifiers, no `$` members), superclass and interfaces of HsmTarget (the patch adds no member), ServiceManager,
DSIInterceptor, DSIServiceLocator, DSISkeletonTarget, the DSI proxy API, HsmTargetWLAN, StateWLANMain, ASLWLANData,
EventDispatcherHSM, EventGeneric and the SI and CarPlay DSI types. A difference or any Throwable while computing it switches
wl off for the start (the state of the kill switch: wl's own hooks stay off) with one log line `OFF: identity mismatch:
expected X actual Y`. TestWl recomputes the value from the pinned stock jar, so a stale constant fails the build.
Unverified on the unit: J9 reflection must report the same members as the host JVM; if not, wl stays off and the log line
shows the actual value. The classes are loaded with `Class.forName(name, false, loader)`: the check never links or
initializes a factory class, so no static initializer runs on the HMI thread out of the factory order (review A-R5; TestWl
checks it with a marker class).

What the check cannot do (review A-W5): it only keeps wl's own hooks off. The replaced HsmTarget class is in the JAR and is
loaded on any firmware the JAR is installed on, so on another firmware the patched class still runs; "factory behaviour" is
then not guaranteed. The real protection is the installer gate: the JAR is installed only by the CP installer's MU1161
experimental profile (pinned lsd.jar hash), never on another train or MU. The identity check is a second line behind it.

- 2026-12-04: an OEM icon tap (one per OEM_UI_GAP_MS) calls pmcp-ui `com.pmcp.ui.ext.Pages.request("wlcp")` by reflection (any thread; pmcp-ui opens the WL page on the HMI thread); logs "WL settings page requested", "page request refused ..., log only" or once per HMI start "pmcp-ui without page requests, log only".

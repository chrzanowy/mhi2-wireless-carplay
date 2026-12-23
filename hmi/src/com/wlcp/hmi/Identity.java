/* SPDX-License-Identifier: GPL-3.0-or-later */
package com.wlcp.hmi;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Arrays;

/**
 * Run-time firmware identity (DESIGN.md "Run-time identity check"). The JAR replaces one factory class (the SI
 * HsmTarget), so it must prove it runs on the firmware it was built against. The replaced class is always our own copy
 * and proves nothing; what proves MU1161 are the classes that stay factory ones and that wl uses or reflects on:
 * HsmTarget (the patch adds no member, so its members are the factory ones) and its superclass, the ASL framework
 * (ServiceManager, DSIInterceptor, DSIServiceLocator, DSISkeletonTarget, the DSI proxy API), the WLAN target, the event
 * dispatcher and the DSI types of Smartphone Integration and CarPlay.
 *
 * Fingerprint: per class one text (name, superclass, sorted interface names, sorted declared fields as "name type",
 * sorted declared methods as "name(parameter types)return type", sorted constructors; members whose name contains '$'
 * are compiler artefacts and left out; modifiers are not part of it), all texts of the fixed class list joined and hashed
 * with 64-bit FNV-1a over the UTF-16 chars. EXPECTED is the value of the stock classes of the firmware the JAR is built for; the build recomputes it
 * from the pinned stock jar (hmi/test TestIdentity) and fails on a difference. On the unit any difference or any
 * Throwable while computing it switches wl off for the start (WlRuntime.attach), with one log line.
 *
 * No factory code runs for the check (review A-R5): the classes are loaded with Class.forName(name, false, loader), which
 * neither links nor initializes them (no static initializer runs on the HMI thread, out of the factory order); reflection
 * on the members does not initialize a class either. The check cannot undo the replaced HsmTarget on another firmware: the
 * installer gate (DESIGN.md "Run-time identity check") is the real protection.
 */
final class Identity {
    private Identity() {
    }

    /** Fingerprint of the stock classes: hmi.identity of the firmware profile, put into FirmwareValues by hmi/build.sh
     *  (a compile-time constant: that class is not in the JAR). hmi/test TestWl recomputes it from the pinned jar. */
    static final String EXPECTED = FirmwareValues.IDENTITY;

    static final String[] CLASSES = {
        "de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget",
        "de.vw.mib.asl.framework.internal.framework.ServiceManager",
        "de.vw.mib.asl.framework.internal.framework.dsi.DSIInterceptor",
        "de.vw.mib.asl.framework.internal.framework.dsi.DSIServiceLocator",
        "de.vw.mib.asl.framework.internal.framework.dsi.skeleton.DSISkeletonTarget",
        "de.vw.mib.asl.framework.api.dsiproxy.DSIProxy",
        "de.vw.mib.asl.framework.api.dsiproxy.DSIProxyFactory",
        "de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor",
        "de.vw.mib.asl.internal.connectivity.HsmTargetWLAN",
        "de.vw.mib.asl.internal.connectivity.StateWLANMain",
        "de.vw.mib.asl.internal.connectivity.ASLWLANData",
        "de.vw.mib.genericevents.EventDispatcherHSM",
        "de.vw.mib.genericevents.EventGeneric",
        "org.dsi.ifc.carplay.DSICarplay",
        "org.dsi.ifc.carplay.DSICarplayListener",
        "org.dsi.ifc.carplay.Resource",
        "org.dsi.ifc.carplay.AppState",
        "org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegration",
        "org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegrationListener",
        "org.dsi.ifc.smartphoneintegration.Device",
    };

    /** The actual fingerprint (any Throwable: the caller treats it as a mismatch). */
    interface Probe {
        String fingerprint() throws Throwable;
    }

    /** A class of this VM by name through the given loader, NOT initialized (no static initializer runs). */
    static Class load(String name, ClassLoader loader) throws ClassNotFoundException {
        return Class.forName(name, false, loader);
    }

    /** The probe of the unit: the classes loaded in this VM (never initialized by the probe). The loader is the one of
     *  this JAR's classes (what Class.forName(name) would use here; no class literal: J9 class format 46). */
    static final Probe LOADED = new Probe() {
        public String fingerprint() throws Throwable {
            ClassLoader l = getClass().getClassLoader();
            Class[] cs = new Class[CLASSES.length];
            for (int i = 0; i < cs.length; i++) cs[i] = load(CLASSES[i], l);
            return Identity.fingerprint(cs);
        }
    };

    /** null: the identity matches; else the one log line (expected vs actual, or the failure). Never throws. */
    static String verify(String expected, Probe probe) {
        try {
            String actual = probe.fingerprint();
            if (actual != null && actual.equals(expected)) return null;
            return "identity mismatch: expected ".concat(expected).concat(" actual ").concat(String.valueOf(actual));
        } catch (Throwable t) {
            return "identity check failed (expected ".concat(expected).concat(", actual unknown): ").concat(String.valueOf(t));
        }
    }

    static String fingerprint(Class[] classes) {
        StringBuffer all = new StringBuffer(8192);
        for (int i = 0; i < classes.length; i++) all.append(describe(classes[i])).append('\n');
        return hex(fnv(all.toString()));
    }

    static String describe(Class c) {
        StringBuffer b = new StringBuffer(1024);
        b.append("class ").append(c.getName());
        Class sup = c.getSuperclass();
        b.append(" extends ").append(sup == null ? "-" : sup.getName()).append('\n');
        Class[] ifs = c.getInterfaces();
        String[] in = new String[ifs.length];
        for (int i = 0; i < in.length; i++) in[i] = ifs[i].getName();
        Arrays.sort(in);
        for (int i = 0; i < in.length; i++) b.append("I ").append(in[i]).append('\n');
        Field[] fs = c.getDeclaredFields();
        String[] fl = new String[fs.length];
        int n = 0;
        for (int i = 0; i < fs.length; i++) {
            if (fs[i].getName().indexOf('$') >= 0) continue;
            fl[n++] = new StringBuffer("F ").append(fs[i].getName()).append(' ').append(fs[i].getType().getName()).toString();
        }
        append(b, fl, n);
        Method[] ms = c.getDeclaredMethods();
        String[] ml = new String[ms.length];
        n = 0;
        for (int i = 0; i < ms.length; i++) {
            if (ms[i].getName().indexOf('$') >= 0) continue;
            ml[n++] = new StringBuffer("M ").append(ms[i].getName()).append(params(ms[i].getParameterTypes()))
                    .append(ms[i].getReturnType().getName()).toString();
        }
        append(b, ml, n);
        Constructor[] ks = c.getDeclaredConstructors();
        String[] kl = new String[ks.length];
        for (int i = 0; i < ks.length; i++) kl[i] = "K ".concat(params(ks[i].getParameterTypes()));
        append(b, kl, ks.length);
        return b.toString();
    }

    private static String params(Class[] p) {
        StringBuffer b = new StringBuffer("(");
        for (int i = 0; i < p.length; i++) b.append(i == 0 ? "" : ",").append(p[i].getName());
        return b.append(')').toString();
    }

    private static void append(StringBuffer b, String[] lines, int n) {
        String[] s = new String[n];
        System.arraycopy(lines, 0, s, 0, n);
        Arrays.sort(s);
        for (int i = 0; i < n; i++) b.append(s[i]).append('\n');
    }

    static long fnv(String s) {
        long h = 0xcbf29ce484222325L;
        for (int i = 0; i < s.length(); i++) {
            h ^= s.charAt(i);
            h *= 0x100000001b3L;
        }
        return h;
    }

    static String hex(long v) {
        String h = Long.toHexString(v);
        StringBuffer b = new StringBuffer(16);
        for (int i = h.length(); i < 16; i++) b.append('0');
        return b.append(h).toString();
    }
}

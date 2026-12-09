/* SPDX-License-Identifier: GPL-3.0-or-later. Host test, never installed on the unit. */
import java.lang.reflect.Method;
import java.util.HashMap;
import java.util.Map;
import org.objectweb.asm.ClassWriter;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;

/**
 * The guard around the two WlHook calls, executed (the method comparison only reads them). A stand-in class with the
 * hooked method names and descriptors (initializeDSI()V, deInitializeDSI()V, the factory bodies replaced by a marker) is
 * patched by the same PatchSiHook.patch and run under -Xverify:all with:
 *   1. no WlHook class at all (NoClassDefFoundError at the call site): both methods complete, factory body runs;
 *   2. a WlHook whose methods throw: both methods complete;
 *   3. a WlHook that records the calls: attach before the factory body of initializeDSI, detach after deInitializeDSI's.
 * The real HsmTarget cannot run on the host (it needs the HMI framework); the build verifies its patched bytecode
 * (Verify) and compares it with the factory one (TestSiHookPatch).
 */
public final class TestNoHelper {
    static final String STAND_IN = "test/SiTarget";
    static int checks;

    static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError("FAIL " + what);
    }

    public static void main(String[] args) throws Exception {
        byte[] patched = PatchSiHook.bytes(PatchSiHook.patch(PatchSiHook.read(standIn()), false));
        check(run(patched, null).equals("I;D;"), "no WlHook: both methods complete");
        check(run(patched, hook(true)).equals("I;D;"), "throwing WlHook: both methods complete");
        check(run(patched, hook(false)).equals("attach;I;D;detach;"), "WlHook called first / last");
        System.out.println("WL_NO_HELPER_PASS " + checks);
    }

    static String run(byte[] target, byte[] hook) throws Exception {
        Map<String, byte[]> classes = new HashMap<>();
        classes.put(STAND_IN.replace('/', '.'), target);
        if (hook != null) classes.put("com.wlcp.hmi.WlHook", hook);
        ClassLoader loader = new ClassLoader(ClassLoader.getPlatformClassLoader()) {
            @Override
            protected Class<?> findClass(String name) throws ClassNotFoundException {
                byte[] b = classes.get(name);
                if (b == null) throw new ClassNotFoundException(name);
                return defineClass(name, b, 0, b.length);
            }
        };
        Class<?> c = loader.loadClass(STAND_IN.replace('/', '.'));
        Object o = c.getConstructor().newInstance();
        System.setProperty("wl.trace", "");
        Method init = c.getDeclaredMethod("initializeDSI");
        Method deinit = c.getDeclaredMethod("deInitializeDSI");
        init.setAccessible(true);
        deinit.setAccessible(true);
        init.invoke(o);
        deinit.invoke(o);
        return System.getProperty("wl.trace");
    }

    /** public class SiTarget { private void initializeDSI() { mark "I" } private void deInitializeDSI() { mark "D" } } */
    static byte[] standIn() {
        ClassWriter w = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        w.visit(49, Opcodes.ACC_PUBLIC | Opcodes.ACC_SUPER, STAND_IN, null, "java/lang/Object", null);
        MethodVisitor m = w.visitMethod(Opcodes.ACC_PUBLIC, "<init>", "()V", null, null);
        m.visitCode();
        m.visitVarInsn(Opcodes.ALOAD, 0);
        m.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Object", "<init>", "()V", false);
        m.visitInsn(Opcodes.RETURN);
        m.visitMaxs(0, 0);
        m.visitEnd();
        for (String[] b : new String[][] {{"initializeDSI", "I"}, {"deInitializeDSI", "D"}}) {
            m = w.visitMethod(Opcodes.ACC_PRIVATE, b[0], "()V", null, null);
            m.visitCode();
            mark(m, b[1]);
            m.visitInsn(Opcodes.RETURN);
            m.visitMaxs(0, 0);
            m.visitEnd();
        }
        w.visitEnd();
        return w.toByteArray();
    }

    /** System.setProperty("wl.trace", System.getProperty("wl.trace", "").concat(text).concat(";")) */
    static void mark(MethodVisitor m, String text) {
        m.visitLdcInsn("wl.trace");
        m.visitLdcInsn("wl.trace");
        m.visitLdcInsn("");
        m.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/System", "getProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", false);
        m.visitLdcInsn(text);
        m.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", false);
        m.visitLdcInsn(";");
        m.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", false);
        m.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/System", "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", false);
        m.visitInsn(Opcodes.POP);
    }

    /** com.wlcp.hmi.WlHook with attach/detach(Object) that throw, or that record into the system property wl.trace. */
    static byte[] hook(boolean throwing) {
        ClassWriter w = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        w.visit(46, Opcodes.ACC_PUBLIC | Opcodes.ACC_SUPER, "com/wlcp/hmi/WlHook", null, "java/lang/Object", null);
        for (String name : new String[] {"attach", "detach"}) {
            MethodVisitor m = w.visitMethod(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC, name, "(Ljava/lang/Object;)V", null, null);
            m.visitCode();
            if (throwing) {
                m.visitTypeInsn(Opcodes.NEW, "java/lang/IllegalStateException");
                m.visitInsn(Opcodes.DUP);
                m.visitLdcInsn("hook fails");
                m.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/IllegalStateException", "<init>", "(Ljava/lang/String;)V", false);
                m.visitInsn(Opcodes.ATHROW);
            } else {
                mark(m, name);
                m.visitInsn(Opcodes.RETURN);
            }
            m.visitMaxs(0, 0);
            m.visitEnd();
        }
        w.visitEnd();
        return w.toByteArray();
    }
}

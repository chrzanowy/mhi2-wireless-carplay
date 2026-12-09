/* SPDX-License-Identifier: GPL-3.0-or-later. Host build tool, never installed on the unit.
 * Adapted from PatchMenuHook.java of the sister project (ui/patcher/PatchMenuHook.java at commit 91d7f2c,
 * sha256 ce8c1e073adfcc87a6f524bc838499d7a6f9ff95f1715772bb67cdd531fe719a, GPL-3.0-or-later, same owner): same reading,
 * pinning, guarding, helper copy and modern-instruction checks; other target class, other hooks. */
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.stream.Stream;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassWriter;
import org.objectweb.asm.Opcodes;
import org.objectweb.asm.Type;
import org.objectweb.asm.tree.AbstractInsnNode;
import org.objectweb.asm.tree.ClassNode;
import org.objectweb.asm.tree.InsnList;
import org.objectweb.asm.tree.InvokeDynamicInsnNode;
import org.objectweb.asm.tree.LdcInsnNode;
import org.objectweb.asm.tree.MethodInsnNode;
import org.objectweb.asm.tree.MethodNode;
import org.objectweb.asm.tree.VarInsnNode;

/**
 * Package wl: two guarded calls into com.wlcp.hmi.WlHook in a copy of the factory
 * de.vw.mib.asl.internal.smartphoneintegration.target.HsmTarget of MU1161 (sha256 79d33982, class version 49):
 *
 *   initializeDSI()V     first                   WlHook.attach(this)   (before the factory getService/addResponseListener)
 *   deInitializeDSI()V   before its one RETURN   WlHook.detach(this)
 *
 * Nothing else in the class changes; TestSiHookPatch compares every method with the factory one. The output class is
 * written as version 46, like every class of the sister project's packages (RefCheck requires 46).
 *
 * Usage: PatchSiHook <stockClassesDir> <helperClassesDir> <outDir>
 */
public final class PatchSiHook {
    static final String HELPER = "com/wlcp/hmi/WlHook";
    static final String HELPER_PACKAGE = "com/wlcp/hmi/";
    static final String TARGET = "de/vw/mib/asl/internal/smartphoneintegration/target/HsmTarget";
    static final String TARGET_SHA256 = "79d339826da467420f7250922007684a39b86e6d36f501ad16ed48175696a960";
    static final int FACTORY_VERSION = 46;
    static final String HOOK_DESC = "(Ljava/lang/Object;)V";
    /** {method, descriptor, helper method}: call before the one RETURN */
    static final String[][] RETURN_HOOKS = {
        {"deInitializeDSI", "()V", "detach"},
    };
    /** {method, descriptor, helper method}: call as the first instruction */
    static final String[][] START_HOOKS = {
        {"initializeDSI", "()V", "attach"},
    };
    static final int HOOKS = 2;

    public static void main(String[] args) throws Exception {
        expect(args.length == 3, "usage: PatchSiHook <stock> <helpers> <output>");
        Path stock = Paths.get(args[0]);
        Path helpers = Paths.get(args[1]);
        Path output = Paths.get(args[2]);
        expect(!stock.toAbsolutePath().normalize().equals(output.toAbsolutePath().normalize()), "output equals stock");
        byte[] bytes = Files.readAllBytes(stock.resolve(TARGET + ".class"));
        expect(sha256(bytes).equals(TARGET_SHA256), "stock hash " + TARGET);
        write(output, patch(read(bytes), true));
        copyHelpers(helpers, output);
        System.out.println("SI hooks built");
    }

    static void expect(boolean condition, String message) {
        if (!condition) {
            throw new IllegalStateException("SI hook patch mismatch: " + message);
        }
    }

    /** Patches the given class; factory = false only for the host test's stand-in class (no name/version pin). */
    static ClassNode patch(ClassNode node, boolean factory) throws Exception {
        if (factory) {
            expect(node.name.equals(TARGET), "class name " + node.name);
            expect(node.version == 46 || node.version == 49, "class version " + node.version);
        }
        rejectModernInstructions(node);
        node.version = FACTORY_VERSION;
        for (String[] hook : RETURN_HOOKS) {
            MethodNode method = method(node, hook[0], hook[1]);
            expect((method.access & Opcodes.ACC_STATIC) == 0, hook[0] + " instance method");
            int returns = 0;
            for (AbstractInsnNode insn : method.instructions.toArray()) {
                if (insn.getOpcode() == Opcodes.RETURN) {
                    InsnList call = new InsnList();
                    call.add(new VarInsnNode(Opcodes.ALOAD, 0));
                    MethodInsnNode invoke = new MethodInsnNode(Opcodes.INVOKESTATIC, HELPER, hook[2], HOOK_DESC, false);
                    call.add(invoke);
                    method.instructions.insertBefore(insn, call);
                    Guard.wrapCall(node.name, method, invoke, Guard.popArgsReturnZero(invoke.desc));
                    returns++;
                }
            }
            expect(returns == 1, hook[0] + " RETURN count " + returns);
        }
        for (String[] hook : START_HOOKS) {
            MethodNode method = method(node, hook[0], hook[1]);
            expect((method.access & Opcodes.ACC_STATIC) == 0, hook[0] + " instance method");
            InsnList call = new InsnList();
            call.add(new VarInsnNode(Opcodes.ALOAD, 0));
            MethodInsnNode invoke = new MethodInsnNode(Opcodes.INVOKESTATIC, HELPER, hook[2], HOOK_DESC, false);
            call.add(invoke);
            method.instructions.insert(call);
            Guard.wrapCall(node.name, method, invoke, Guard.popArgsReturnZero(invoke.desc));
        }
        int calls = 0;
        for (MethodNode method : node.methods) {
            for (AbstractInsnNode insn : method.instructions) {
                if (insn instanceof MethodInsnNode && ((MethodInsnNode) insn).owner.startsWith(HELPER_PACKAGE)) {
                    calls++;
                }
            }
        }
        expect(calls == HOOKS, "helper call count " + calls);
        Guard.checkAllGuarded(node, HELPER_PACKAGE);
        return node;
    }

    static ClassNode read(byte[] bytes) {
        ClassNode node = new ClassNode();
        new ClassReader(bytes).accept(node, ClassReader.SKIP_FRAMES);
        return node;
    }

    static String sha256(byte[] bytes) throws Exception {
        byte[] digest = MessageDigest.getInstance("SHA-256").digest(bytes);
        StringBuilder text = new StringBuilder();
        for (byte value : digest) {
            text.append(String.format("%02x", value & 255));
        }
        return text.toString();
    }

    static MethodNode method(ClassNode node, String name, String descriptor) {
        MethodNode found = null;
        for (MethodNode candidate : node.methods) {
            if (candidate.name.equals(name) && candidate.desc.equals(descriptor)) {
                expect(found == null, "duplicate " + node.name + "." + name);
                found = candidate;
            }
        }
        expect(found != null, "missing " + node.name + "." + name + descriptor);
        return found;
    }

    static void copyHelpers(Path helpers, Path output) throws IOException {
        Path root = helpers.resolve("com/wlcp/hmi");
        List<Path> files = new ArrayList<Path>();
        try (Stream<Path> paths = Files.walk(root)) {
            paths.filter(path -> path.toString().endsWith(".class"))
                    .sorted(Comparator.comparing(Path::toString)).forEach(files::add);
        }
        expect(!files.isEmpty(), "no helper classes");
        boolean mainFound = false;
        for (Path path : files) {
            ClassNode node = read(Files.readAllBytes(path));
            expect(node.name.startsWith(HELPER_PACKAGE) && node.name.indexOf('/', HELPER_PACKAGE.length()) < 0,
                    "unexpected helper " + node.name);
            mainFound |= node.name.equals(HELPER);
            expect(node.version == 52, "helper must be compiled with --release 8");
            rejectModernInstructions(node);
            for (MethodNode method : node.methods) {
                method.localVariables = null;
            }
            node.version = FACTORY_VERSION;
            write(output, node);
        }
        expect(mainFound, "WlHook missing");
    }

    static void rejectModernInstructions(ClassNode node) {
        for (MethodNode method : node.methods) {
            for (AbstractInsnNode instruction : method.instructions) {
                expect(!(instruction instanceof InvokeDynamicInsnNode), node.name + "." + method.name + " invokedynamic");
                if (instruction instanceof LdcInsnNode) {
                    Object constant = ((LdcInsnNode) instruction).cst;
                    expect(!(constant instanceof Type), node.name + "." + method.name + " class literal");
                }
                if (instruction instanceof MethodInsnNode) {
                    String owner = ((MethodInsnNode) instruction).owner;
                    expect(!owner.equals("java/lang/StringBuilder"), node.name + "." + method.name + " StringBuilder");
                    expect(!owner.startsWith("java/util/concurrent/") && !owner.startsWith("java/nio/"),
                            node.name + "." + method.name + " post-CDC API " + owner);
                }
            }
        }
    }

    static byte[] bytes(ClassNode node) {
        expect(node.version == FACTORY_VERSION, "output class version");
        ClassWriter writer = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        node.accept(writer);
        return writer.toByteArray();
    }

    static void write(Path output, ClassNode node) throws IOException {
        Path path = output.resolve(node.name + ".class");
        Files.createDirectories(path.getParent());
        Files.write(path, bytes(node));
        System.out.println("wrote " + node.name);
    }
}

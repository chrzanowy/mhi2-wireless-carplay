#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the HMI package "wl" (virtual wireless CarPlay device in the factory Smartphone Integration DSI; phase 2: stand-in
# DSICarplay of route B, audio grants, hotspot, all registered at run time, no further patched class) from the exact
# MU1161 smartphoneintegration HsmTarget. Pattern and tools from the sister project's ui/build.sh (see DESIGN.md).
#   ASM_DIR=/path/to/asm-9.7 PMCP_EXT_SRC=<CP's ui/src/com/pmcp/ui/ext> hmi/build.sh <converted MU1161 lsd.jar> <fresh work dir>
# PMCP_EXT_SRC: CP's pmcp-ui extension point sources, API 1 or API 2 (read only; the six interfaces and Page2 if there,
# not Pages.java). They are compiled
# into a build-only class path for SettingsEntry, RefCheck, Verify and the host tests and are never put into the wl JAR: on the
# unit these types come from the pmcp-ui JAR.
# Requires JDK 11+ (javac --release 8; host tests) and Python 3. JAVA_HOME may select the JDK. Writes only into the work
# dir; the JAR is not committed. Nothing here touches a unit.
set -euo pipefail

STOCK_JAR=${1:?converted lsd jar}; W=${2:?fresh work dir}
H=$(cd "$(dirname "$0")" && pwd)
: "${ASM_DIR:?set ASM_DIR to a directory with ASM 9.7 jars}"
: "${PMCP_EXT_SRC:?set PMCP_EXT_SRC to the CP ui/src/com/pmcp/ui/ext}"
JAVA=java; JAVAC=javac
if [ -n "${JAVA_HOME:-}" ]; then
    JAVA="$JAVA_HOME/bin/java"; JAVAC="$JAVA_HOME/bin/javac"
fi

fail() { echo "FAIL: $*" >&2; exit 1; }
sha() { python3 -I -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$1"; }

# MU1161 (MHI2_ER_VWG13_P4512, MU 1161): the converted lsd.jxe images pinned by the sister project's
# scripts/profile.py (lsd_jar_sha256 of profile MU1161, commit 91d7f2c). The patcher also pins the one class it reads.
FW_TRAIN=MHI2_ER_VWG13_P4512_1; FW_MU=1161
LSD_JAR_SHAS="a0cc737ce40cf0ef95127fd9bf6d3c21a8ca2edeffe815a5d1adbbd2ae0f2599
573b603a0b79b6c150d6c4363d5db2f9a1b644b21f81ab4a2329d5cdda0f1576"
grep -qx "$(sha "$STOCK_JAR")" <<< "$LSD_JAR_SHAS" || fail "converted jar is not a pinned MU1161 image"
[ "$(sha "$ASM_DIR/asm-9.7.jar")" = adf46d5e34940bdf148ecdd26a9ee8eea94496a72034ff7141066b3eea5c4e9d ] || fail "asm-9.7.jar hash"
[ "$(sha "$ASM_DIR/asm-tree-9.7.jar")" = 62f4b3bc436045c1acb5c3ba2d8ec556ec3369093d7f5d06c747eb04b56d52b1 ] || fail "asm-tree-9.7.jar hash"
[ "$(sha "$ASM_DIR/asm-analysis-9.7.jar")" = 7bc6bcbc21379948a0c8c467fb0f864206e5b818f6bc0b546872f5c9f941556f ] || fail "asm-analysis-9.7.jar hash"
# build tools copied unchanged from the sister project (commit 91d7f2c): a local edit must be deliberate
[ "$(sha "$H/buildtools/Guard.java")" = 588cf69950116c8f98985cae96a3305f009bc590484dec597e6c4689efbdb235 ] || fail "Guard.java hash"
[ "$(sha "$H/buildtools/RefCheck.java")" = 4b5cacaa936b7c186677a2c70dc765c93c6f83bda8c7a62106c8cc490fcf2662 ] || fail "RefCheck.java hash"
[ "$(sha "$H/buildtools/Verify.java")" = 613b623ec6f7df85ea1597d272051f500f7f0a4f453ada21d8c50364b848d17e ] || fail "Verify.java hash"
[ ! -e "$W" ] || fail "use a fresh output directory"
mkdir -p "$W"/{stock,helpers,tools,patched,tests,ext,verify}
W=$(cd "$W" && pwd)
STOCK_JAR=$(cd "$(dirname "$STOCK_JAR")" && pwd)/$(basename "$STOCK_JAR")
ASM_DIR=$(cd "$ASM_DIR" && pwd)
SIT=de/vw/mib/asl/internal/smartphoneintegration/target/HsmTarget.class
JAR="$W/pmcp-wl.jar"

CP="$ASM_DIR/asm-9.7.jar:$ASM_DIR/asm-tree-9.7.jar:$ASM_DIR/asm-analysis-9.7.jar"
TOOLS_CP="$W/tools:$CP"

python3 -I - "$STOCK_JAR" "$W/stock" "$SIT" <<'PY'
from pathlib import Path
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    target = Path(sys.argv[2]) / sys.argv[3]
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(z.read(sys.argv[3]))
PY

echo "== 1. helpers (Java 8 language against the unit's own classes) and the patch"
EXT_SRC=$(cd "$PMCP_EXT_SRC" && pwd)
for f in MenuExtension MenuHost Entry Page Row ChoiceListener; do [ -f "$EXT_SRC/$f.java" ] || fail "no $f.java in PMCP_EXT_SRC"; done
grep -q 'int API = 1;' "$EXT_SRC/MenuHost.java" || fail "PMCP_EXT_SRC is not API 1"
# Page2 (API 2, scrolling pages) when PMCP_EXT_SRC has it: build-only as well; wl names it only as a string
# (SettingsEntry.hostApi), so the JAR is the same with API 1 or API 2 sources; the tests then check the API 2 choice
EXT_FILES=("$EXT_SRC"/{MenuExtension,MenuHost,Entry,Page,Row,ChoiceListener}.java)
[ ! -f "$EXT_SRC/Page2.java" ] || EXT_FILES+=("$EXT_SRC/Page2.java")
"$JAVAC" --release 8 -g:none -Xlint:-options -nowarn -d "$W/ext" "${EXT_FILES[@]}"
"$JAVAC" --release 8 -g:none -Xlint:-options -nowarn -cp "$STOCK_JAR:$W/ext" -d "$W/helpers" "$H"/src/com/wlcp/hmi/*.java
"$JAVAC" -g:none -nowarn -cp "$CP" -d "$W/tools" "$H"/buildtools/*.java "$H"/patcher/*.java
"$JAVA" -cp "$TOOLS_CP" PatchSiHook "$W/stock" "$W/helpers" "$W/patched"
"$JAVA" -cp "$TOOLS_CP" TestSiHookPatch "$W/stock" "$W/patched"

echo "== 2. the JAR (fixed timestamps: the same bytes every time)"
# version stamp YYYYMMDDHHMM (Polish local time; user decision 2026-11-28: by date, not by hash): WL_STAMP, else the
# time of the last commit (two builds of one commit stay byte-identical); "-dirty" when the tree has uncommitted changes
if [ -n "${WL_STAMP:-}" ]; then
    [[ "$WL_STAMP" =~ ^20[0-9]{10}$ ]] || fail "WL_STAMP must be YYYYMMDDHHMM"
    STAMP=$WL_STAMP
else
    STAMP=$(TZ=Europe/Warsaw git -C "$H" log -1 --format=%cd --date=format-local:%Y%m%d%H%M) || fail "no commit time: set WL_STAMP"
    [ -z "$(git -C "$H" status --porcelain -- .)" ] || STAMP="$STAMP-dirty"
fi
python3 -I - "$W/patched" "$JAR" "$STAMP" <<'PY'
from pathlib import Path
import hashlib, struct, sys, zipfile
root, target = Path(sys.argv[1]), Path(sys.argv[2])
classes = sorted(root.rglob('*.class'))
if not classes:
    raise ValueError('No generated classes')
with zipfile.ZipFile(target, 'x') as z:
    entries = [('META-INF/MANIFEST.MF', b'Manifest-Version: 1.0\nCreated-By: MU1161 wlcp HMI package wl\n\n')]
    for path in classes:
        if not path.relative_to(root).as_posix().startswith(('com/wlcp/hmi/', 'de/')):
            raise ValueError('Unexpected class in the JAR ' + str(path))
        data = path.read_bytes()
        if data[:4] != b'\xca\xfe\xba\xbe' or struct.unpack('>H', data[6:8])[0] != 46:
            raise ValueError('Generated class is not J9 version 46 ' + str(path))
        entries.append((path.relative_to(root).as_posix(), data))
    for name, data in entries:
        item = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
        item.compress_type = zipfile.ZIP_DEFLATED
        item.create_system = 3
        item.external_attr = 0o100644 << 16
        z.writestr(item, data)
digest = hashlib.sha256(target.read_bytes()).hexdigest()
print('WL_JAR', target.stat().st_size, digest, 'pmcp-wl-' + sys.argv[3] + '.jar')
for name, _ in entries[1:]:
    print('  ', name)
PY

echo "== 3. every reference against the unit's class library, bytecode verification"
# the extension interfaces as version 46 classes in a build-only jar: RefCheck resolves SettingsEntry against them
python3 -I - "$W/ext" "$W/ext-api1.jar" <<'PY'
from pathlib import Path
import struct, sys, zipfile
root = Path(sys.argv[1])
with zipfile.ZipFile(sys.argv[2], 'x') as z:
    for path in sorted(root.rglob('*.class')):
        data = bytearray(path.read_bytes())
        data[6:8] = struct.pack('>H', 46)
        z.writestr(path.relative_to(root).as_posix(), bytes(data))
PY
"$JAVA" -cp "$TOOLS_CP" RefCheck "$STOCK_JAR" "$JAR" "$W/ext-api1.jar"
cp -R "$W/patched/." "$W/verify/" && cp -R "$W/ext/." "$W/verify/"
classes=()
while IFS= read -r path; do classes+=("$path"); done < <(find "$W/patched" -name '*.class' | LC_ALL=C sort)
"$JAVA" -cp "$TOOLS_CP" Verify "$W/verify" "$STOCK_JAR" "${classes[@]}"

echo "== 4. host tests (factory Device, DSIProxyInterceptor and DSICarplay types from the stock jar, fake DSI proxy, fake"
echo "   OSGi/listener/WLAN side, a UDP socket as airplayd)"
"$JAVAC" -g -nowarn -cp "$JAR:$STOCK_JAR:$W/ext" -d "$W/tests" "$H"/test/com/wlcp/hmi/*.java "$H"/test/com/pmcp/ui/ext/Pages.java
"$JAVA" -Xverify:all -cp "$W/tests:$JAR:$STOCK_JAR" com.wlcp.hmi.TestWl
"$JAVA" -Xverify:all -cp "$W/tests:$JAR:$STOCK_JAR" com.wlcp.hmi.TestCp
"$JAVA" -Xverify:all -cp "$W/tests:$JAR:$STOCK_JAR" com.wlcp.hmi.TestBt
"$JAVA" -Xverify:all -cp "$W/tests:$JAR:$STOCK_JAR" com.wlcp.hmi.TestBtRe
"$JAVA" -Xverify:all -cp "$W/tests:$JAR:$STOCK_JAR:$W/ext" com.wlcp.hmi.TestApp "$H/../test/fixtures/settings" "$JAR" "$W/ext"

echo "== 5. the guard executed: hooked methods complete without WlHook, with a throwing one, and call order"
"$JAVA" -Xverify:all -cp "$TOOLS_CP" TestNoHelper

python3 -I - "$STOCK_JAR" "$JAR" "$W/patched" "$W/BUILD-VALIDATION.json" "$FW_TRAIN" "$FW_MU" "$STAMP" <<'PY'
from pathlib import Path
import hashlib, json, sys
stock, jar, classes, target = map(Path, sys.argv[1:5])
train, mu, stamp = sys.argv[5:8]
digest = hashlib.sha256(jar.read_bytes()).hexdigest()
report = {
    'firmware': train + ' MU' + mu,
    'source_stock_jar_sha256': hashlib.sha256(stock.read_bytes()).hexdigest(),
    'stock_class': 'de/vw/mib/asl/internal/smartphoneintegration/target/HsmTarget 79d339826da467420f7250922007684a39b86e6d36f501ad16ed48175696a960',
    'jar_sha256': digest,
    'jar_name': 'pmcp-wl-' + stamp + '.jar',
    'version': stamp,
    'jar_size': jar.stat().st_size,
    'classes': sorted(p.relative_to(classes).as_posix() for p in classes.rglob('*.class')),
    'replaced_factory_classes': ['de/vw/mib/asl/internal/smartphoneintegration/target/HsmTarget'],
    'hooks': 2,
    'build_only_classpath': 'com.pmcp.ui.ext API 1 (CP pmcp-ui; not in the JAR)',
    'phase2_osgi_service': 'org.dsi.ifc.carplay.DSICarplay (stand-in, route b only, registered at run time)',
    'j9_api_check': 'pass',
    'bytecode_verification': 'pass',
    'patch_diff_test': 'pass',
    'host_tests': 'pass',
    'missing_helper_test': 'pass',
    'qnx_execution_tested': False,
    'in_car_tested': False,
}
target.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
PY
echo "WL_BUILD_OK $JAR"

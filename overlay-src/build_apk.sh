#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${OUT_DIR:-$(cd "$SCRIPT_DIR/.." && pwd)}"
NDK_DIR="${NDK_DIR:-/opt/android-ndk}"
SDK_DIR="${SDK_DIR:-/opt/android-sdk}"
IMGUI_DIR="${IMGUI_DIR:-/opt/imgui}"
BUILD_TOOLS_VER="${BUILD_TOOLS_VER:-34.0.0}"
COMPILE_SDK="${COMPILE_SDK:-34}"

NDK_CXX="${NDK_CXX:-$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android${COMPILE_SDK}-clang++}"
LLVM_STRIP="${LLVM_STRIP:-$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip}"
BT="$SDK_DIR/build-tools/$BUILD_TOOLS_VER"
AJAR="$SDK_DIR/platforms/android-${COMPILE_SDK}/android.jar"
KEYSTORE="${KEYSTORE:-$SCRIPT_DIR/debug.keystore}"

cd "$SCRIPT_DIR"
rm -rf build
mkdir -p build/obj build/lib/arm64-v8a build/gen build/classes build/dex

echo "=== 1. Compile native libuid_speed_imgui.so (arm64-v8a) ==="
COMMON_CXXFLAGS="-std=c++17 -O2 -fPIC -DIMGUI_IMPL_OPENGL_ES3 -I$IMGUI_DIR -I$IMGUI_DIR/backends"
"$NDK_CXX" $COMMON_CXXFLAGS -c "$IMGUI_DIR/imgui.cpp" -o build/obj/imgui.o
"$NDK_CXX" $COMMON_CXXFLAGS -c "$IMGUI_DIR/imgui_draw.cpp" -o build/obj/imgui_draw.o
"$NDK_CXX" $COMMON_CXXFLAGS -c "$IMGUI_DIR/imgui_tables.cpp" -o build/obj/imgui_tables.o
"$NDK_CXX" $COMMON_CXXFLAGS -c "$IMGUI_DIR/imgui_widgets.cpp" -o build/obj/imgui_widgets.o
"$NDK_CXX" $COMMON_CXXFLAGS -c "$IMGUI_DIR/backends/imgui_impl_opengl3.cpp" -o build/obj/imgui_impl_opengl3.o
"$NDK_CXX" $COMMON_CXXFLAGS -c jni/imgui_overlay.cpp -o build/obj/imgui_overlay.o

"$NDK_CXX" -shared -Wl,-soname,libuid_speed_imgui.so \
  build/obj/*.o \
  -landroid -lEGL -lGLESv3 -llog -static-libstdc++ \
  -o build/lib/arm64-v8a/libuid_speed_imgui.so
"$LLVM_STRIP" --strip-unneeded build/lib/arm64-v8a/libuid_speed_imgui.so
ls -lh build/lib/arm64-v8a/libuid_speed_imgui.so

echo "=== 2. Compile resources & Java -> classes.dex ==="
"$BT/aapt2" compile --dir res -o build/res.zip
"$BT/aapt2" link -I "$AJAR" \
  --manifest AndroidManifest.xml \
  --java build/gen \
  -o build/base.apk \
  build/res.zip

javac --release 8 -classpath "$AJAR" -d build/classes \
  build/gen/com/lkm/uidspeed/R.java \
  src/com/lkm/uidspeed/*.java

"$BT/d8" --min-api 29 --lib "$AJAR" --output build/dex \
  $(find build/classes -name '*.class')

echo "=== 3. Package, zipalign & sign UidSpeedOverlay.apk ==="
python3 - <<'PY'
import zipfile

with zipfile.ZipFile("build/base.apk", "a", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.write("build/dex/classes.dex", "classes.dex")
    zf.write("build/lib/arm64-v8a/libuid_speed_imgui.so", "lib/arm64-v8a/libuid_speed_imgui.so")
PY

"$BT/zipalign" -f -p 4 build/base.apk build/aligned.apk

if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -v -keystore "$KEYSTORE" \
    -alias uidspeed -keyalg RSA -keysize 2048 -validity 10000 \
    -storepass android -keypass android -dname "CN=UidSpeed,O=LKM,C=US" >/dev/null 2>&1
fi

"$BT/apksigner" sign \
  --ks "$KEYSTORE" \
  --ks-key-alias uidspeed \
  --ks-pass pass:android \
  --key-pass pass:android \
  --out build/UidSpeedOverlay.apk \
  build/aligned.apk

"$BT/apksigner" verify build/UidSpeedOverlay.apk
ls -lh build/UidSpeedOverlay.apk
cp build/UidSpeedOverlay.apk "$OUT_DIR/UidSpeedOverlay.apk"
echo "Output: $OUT_DIR/UidSpeedOverlay.apk"
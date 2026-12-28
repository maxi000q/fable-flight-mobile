#!/usr/bin/env bash
# build.sh — FableFlight mobile, built from the Android SDK tools directly:
# aapt2 + javac + d8 + clang (NDK) + zipalign + apksigner.
# No Gradle involved: this builds the same APK a Gradle build would.
#
# The toolchain can live anywhere: pass SDK, NDK and JDK through the
# environment, e.g.
#   SDK=/opt/android-sdk NDK=/opt/android-sdk/ndk/27.2.12479018 \
#   JDK=/opt/jdk17 ./build.sh
# With nothing set, the historical defaults are used.
set -euo pipefail
cd "$(dirname "$0")"

SDK=${SDK:-/home/z/my-project/android-sdk}
NDK=${NDK:-$SDK/ndk/27.2.12479018}
JDK=${JDK:-/home/z/my-project/jdk}
BT=$SDK/build-tools/35.0.1
PLATFORM=$SDK/platforms/android-34/android.jar
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin

export PATH="$JDK/bin:$PATH"   # javac for the Java step, java for d8/apksigner

BUILD=build
rm -rf $BUILD && mkdir -p $BUILD/classes $BUILD/obj $BUILD/apk $BUILD/gen $BUILD/lib

echo "== 1/7 C++ (arm64-v8a + armeabi-v7a + x86_64 + x86) =="
# Four ABIs: every phone is arm64 (or, when weak, armv7), and every Android
# emulator is x86_64 or x86 — shipping all four is what stops
# UnsatisfiedLinkError ("engine unavailable on this device") from ever having
# a cause left on any device or emulator.
#
# -Wl,-z,max-page-size=16384: the load segments are aligned for 16 KB pages.
# Android 15+ on 16 KB-page devices refuses to load a library linked for
# 4 KB pages, and older NDKs aligned to 4 KB by default — the exact black
# screen this build once shipped. 16 KB alignment loads on 4 KB devices too.
declare -Ar ABIS=(
  [aarch64-linux-android]=arm64-v8a
  [armv7a-linux-androideabi]=armeabi-v7a
  [x86_64-linux-android]=x86_64
  [i686-linux-android]=x86
)
for TARGET in aarch64-linux-android armv7a-linux-androideabi x86_64-linux-android i686-linux-android; do
  API=27
  ABI=${ABIS[$TARGET]}
  mkdir -p $BUILD/lib/$ABI
  # -static-libstdc++: link the C++ runtime into the engine itself. The NDK's
  # default links libc++_shared.so, which then has to be shipped in the APK
  # as a second .so — leaving it out is an UnsatisfiedLinkError at load time
  # ("library libc++_shared.so not found") on every device. One library, no
  # external dependencies, no version mismatches.
  $CC/clang++ --target=$TARGET$API -std=c++17 -O2 -fPIC \
    -static-libstdc++ \
    -Wl,-z,max-page-size=16384 \
    -Ijni jni/fable_render.cpp -shared \
    -o $BUILD/lib/$ABI/libfableflight.so \
    -llog -landroid -lGLESv3 -lEGL
done

echo "== 2/7 Java =="
SRC=app/src/main/java
find $SRC -name '*.java' > $BUILD/sources.txt
javac --release 17 -g:none -cp $PLATFORM -d $BUILD/classes @$BUILD/sources.txt

echo "== 3/7 dex =="
$BT/d8 --lib $PLATFORM --min-api 27 \
  $(find $BUILD/classes -name '*.class') --output $BUILD/apk

echo "== 4/7 resources =="
$BT/aapt2 compile --dir app/src/main/res -o $BUILD/res.zip
$BT/aapt2 link -o $BUILD/app.apk \
  -I $PLATFORM \
  --manifest AndroidManifest.xml \
  -A app/src/main/assets \
  --java $BUILD/gen \
  $BUILD/res.zip

echo "== 5/7 pack =="
# base: the aapt2 APK (manifest + resources + assets), then add dex + the
# four native libraries. The manifest sets android:extractNativeLibs="true",
# so the installer unpacks the compressed libraries at install time and
# System.loadLibrary works on every Android version and page size.
cp $BUILD/app.apk $BUILD/unaligned.apk
cp $BUILD/apk/classes.dex $BUILD/classes.dex
cd $BUILD
zip -q unaligned.apk classes.dex
for ABI in arm64-v8a armeabi-v7a x86_64 x86; do
  zip -q unaligned.apk lib/$ABI/libfableflight.so
done
cd ..

echo "== 6/7 align =="
$BT/zipalign -f -p 4 $BUILD/unaligned.apk $BUILD/aligned.apk

echo "== 7/7 sign =="
# release.keystore ships in the repository, so every build of the game — this
# machine or any other — signs with the same key and installs over an
# existing copy without an uninstall.
KS=release.keystore
if [ ! -f $KS ]; then
  keytool -genkeypair -keystore $KS -storepass fableflight -keypass fableflight \
    -alias fable -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Fable Flight, OU=Mobile, O=FableFlight, C=US"
fi
$BT/apksigner sign --ks $KS --ks-pass pass:fableflight --key-pass pass:fableflight \
  --out FableFlight.apk $BUILD/aligned.apk

echo "OK: $(du -h FableFlight.apk | cut -f1) FableFlight.apk"

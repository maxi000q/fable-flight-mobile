#!/usr/bin/env bash
# build.sh — FableFlight mobile, built from the Android SDK tools directly:
# aapt2 + javac + d8 + clang (NDK) + zipalign + apksigner.
# No Gradle involved: this builds the same APK a Gradle build would.
set -euo pipefail
cd "$(dirname "$0")"

SDK=${SDK:-/home/z/my-project/android-sdk}
BT=$SDK/build-tools/35.0.1
PLATFORM=$SDK/platforms/android-34/android.jar
NDK=$SDK/ndk/27.2.12479018
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin

BUILD=build
rm -rf $BUILD && mkdir -p $BUILD/classes $BUILD/obj $BUILD/apk

echo "== 1/7 C++ (aarch64) =="
$CC/clang++ --target=aarch64-linux-android27 -std=c++17 -O2 -fPIC \
  -Ijni -I$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include \
  -I$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/aarch64-linux-android \
  jni/fable_render.cpp -shared -o $BUILD/libfableflight.so \
  -llog -landroid -lGLESv3 -lEGL

echo "== 2/7 Java =="
SRC=app/src/main/java
find $SRC -name '*.java' > $BUILD/sources.txt
/home/z/my-project/jdk/bin/javac --release 17 -g:none -cp $PLATFORM -d $BUILD/classes @$BUILD/sources.txt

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
# base: the aapt2 APK (manifest + resources + assets), then add dex + native lib
cp $BUILD/app.apk $BUILD/unaligned.apk
cp $BUILD/apk/classes.dex $BUILD/classes.dex
mkdir -p $BUILD/lib/arm64-v8a
cp $BUILD/libfableflight.so $BUILD/lib/arm64-v8a/
cd $BUILD
zip -q unaligned.apk classes.dex
zip -q unaligned.apk lib/arm64-v8a/libfableflight.so
cd ..

echo "== 6/7 align =="
$BT/zipalign -f -p 4 $BUILD/unaligned.apk $BUILD/aligned.apk

echo "== 7/7 sign =="
KS=debug.keystore
if [ ! -f $KS ]; then
  keytool -genkeypair -keystore $KS -storepass fableflight -keypass fableflight \
    -alias fable -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Fable Flight, OU=Mobile, O=FableFlight, C=US"
fi
$BT/apksigner sign --ks $KS --ks-pass pass:fableflight --key-pass pass:fableflight \
  --out FableFlight.apk $BUILD/aligned.apk

echo "OK: $(du -h FableFlight.apk | cut -f1) FableFlight.apk"

#!/bin/bash
# Build the Fire TV / Android TV APK: build/<id>_<version>.apk
# Needs tools/fetch-deps.sh and tools/build-android-deps.sh first, a JDK, and the Android SDK
# (ANDROID_HOME, default ~/android-sdk) with build-tools, platforms;android-35 and the NDK.
# Signing: $APK_KEYSTORE (+ $APK_KEYSTORE_PASS, $APK_KEY_ALIAS) for releases, else a local debug key
# (~/.android/xbstreamtv-debug.keystore, created on first use). Android only installs an update over an
# APK signed with the same key, so releases must always use the one release key.
# Usage: tools/build-apk.sh [version]   (default: android/VERSION)
set -euo pipefail
cd "$(dirname "$0")/.."
root=$(pwd)
sdk=${ANDROID_HOME:-$HOME/android-sdk}
ndk=${ANDROID_NDK:-$sdk/ndk/27.3.13750724}
bt=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
jar=$sdk/platforms/android-35/android.jar
abi=armeabi-v7a
min_sdk=21
target_sdk=30
version=${1:-$(cat android/VERSION)}
# versionCode from x.y.z: x*10000 + y*100 + z
IFS=. read -r v1 v2 v3 <<<"$version"
code=$(( ${v1:-0} * 10000 + ${v2:-0} * 100 + ${v3:-0} ))
id=uk.co.tdgalea.xbstreamtv
out=build/android
prefix=third_party/install-android

echo "== native ($abi)"
cmake -S tv -B $out/native -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=$abi \
    -DANDROID_PLATFORM=android-$min_sdk -DCMAKE_FIND_ROOT_PATH="$root/$prefix" >/dev/null
cmake --build $out/native --target main

stage=$out/stage
rm -rf $stage && mkdir -p $stage/lib/$abi $stage/assets $stage/classes $stage/gen
strip=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
$strip -o $stage/lib/$abi/libmain.so $out/native/libmain.so
$strip -o $stage/lib/$abi/libSDL2.so $prefix/lib/libSDL2.so
cp webos/app/logo.png third_party/cacert.pem $stage/assets/
mkdir -p $stage/assets/licenses && cp LICENSE THIRD_PARTY_NOTICES.md licenses/* $stage/assets/licenses/

echo "== resources"
"$bt/aapt2" compile --dir android/res -o $stage/res.zip
"$bt/aapt2" link -o $stage/base.apk -I "$jar" --manifest android/AndroidManifest.xml -A $stage/assets \
    --min-sdk-version $min_sdk --target-sdk-version $target_sdk --version-code $code --version-name "$version" \
    $stage/res.zip

echo "== java"
javac -nowarn -Xlint:none -source 8 -target 8 -bootclasspath "$jar:$bt/core-lambda-stubs.jar" -d $stage/classes \
    third_party/SDL2/android-project/app/src/main/java/org/libsdl/app/*.java \
    $(find android/java -name '*.java') 2>&1 | grep -v '^warning: \[options\]' || true
[[ -f $stage/classes/uk/co/tdgalea/xbstreamtv/MainActivity.class ]] || { echo "javac failed"; exit 1; }
"$bt/d8" --release --min-api $min_sdk --lib "$jar" --output $stage $(find $stage/classes -name '*.class')

echo "== package"
cp $stage/base.apk $stage/unsigned.apk
(cd $stage && zip -q -r unsigned.apk classes.dex lib)
"$bt/zipalign" -f -p 4 $stage/unsigned.apk $stage/aligned.apk

keystore=${APK_KEYSTORE:-$HOME/.android/xbstreamtv-debug.keystore}
pass=${APK_KEYSTORE_PASS:-android}
alias=${APK_KEY_ALIAS:-xbstreamtv}
if [[ ! -f $keystore ]]; then
    mkdir -p "$(dirname "$keystore")"
    keytool -genkeypair -keystore "$keystore" -storepass "$pass" -keypass "$pass" -alias "$alias" \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=xbStreamTV debug" >/dev/null 2>&1
    echo "Created signing key $keystore"
fi
apk=build/${id}_${version}.apk
"$bt/apksigner" sign --ks "$keystore" --ks-pass "pass:$pass" --ks-key-alias "$alias" --out "$apk" $stage/aligned.apk
echo "Built $apk ($(du -h "$apk" | cut -f1))"

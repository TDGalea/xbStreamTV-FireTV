#!/bin/bash
# Fetch and build the Android (Fire TV) dependencies into third_party/install-android:
# OpenSSL, curl, libdatachannel, libopus (static) and SDL2 (shared, with its Java glue in third_party/SDL2).
# Run tools/fetch-deps.sh first (libdatachannel, opus, stb, qrcodegen sources).
# Needs: ANDROID_NDK (default ~/android-sdk/ndk/27.3.13750724), cmake, ninja, perl, make.
set -euo pipefail
cd "$(dirname "$0")/../third_party"
tp=$(pwd)
ndk=${ANDROID_NDK:-$HOME/android-sdk/ndk/27.3.13750724}
abi=armeabi-v7a
api=21  # Fire OS 5 is Android 5.1 (API 22)
prefix=$tp/install-android
jobs=$(nproc)

[[ -d SDL2 ]] || git clone -q --depth 1 --branch release-2.32.10 https://github.com/libsdl-org/SDL.git SDL2
if [[ ! -d openssl-android ]]; then
    curl -sSLf https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz | tar xz
    mv openssl-3.5.10 openssl-android
fi
if [[ ! -d curl-android ]]; then
    curl -sSLf https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz | tar xJ
    mv curl-8.24.0 curl-android
fi
# Root certificates for curl (Fire OS 5's own store is from 2016).
[[ -f cacert.pem ]] || curl -sSLf -o cacert.pem https://curl.se/ca/cacert.pem

cmake_android=(-G Ninja -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=$abi
    -DANDROID_PLATFORM=android-$api -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix"
    -DCMAKE_FIND_ROOT_PATH="$prefix" -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

if [[ ! -f $prefix/lib/libssl.a ]]; then
    echo "== OpenSSL"
    (
        cd openssl-android
        export ANDROID_NDK_ROOT=$ndk PATH=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH
        ./Configure android-arm -D__ANDROID_API__=$api no-shared no-tests no-docs no-apps no-module \
            --prefix="$prefix" --libdir=lib >/dev/null
        make -j"$jobs" build_libs >/dev/null
        make install_dev >/dev/null
    )
fi

if [[ ! -f $prefix/lib/libcurl.a ]]; then
    echo "== curl"
    cmake -S curl-android -B curl-android/build "${cmake_android[@]}" -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON \
        -DCURL_USE_OPENSSL=ON -DOPENSSL_ROOT_DIR="$prefix" -DOPENSSL_USE_STATIC_LIBS=ON -DHTTP_ONLY=ON \
        -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF \
        -DENABLE_CURL_MANUAL=OFF -DCURL_USE_LIBPSL=OFF -DUSE_LIBIDN2=OFF -DCURL_USE_LIBSSH2=OFF \
        -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF >/dev/null
    cmake --build curl-android/build >/dev/null
    cmake --install curl-android/build >/dev/null
fi

if [[ ! -f $prefix/lib/libdatachannel.a ]]; then
    echo "== libdatachannel"
    cmake -S libdatachannel -B libdatachannel/build-android "${cmake_android[@]}" -DBUILD_SHARED_LIBS=OFF \
        -DNO_WEBSOCKET=ON -DNO_EXAMPLES=ON -DNO_TESTS=ON -DOPENSSL_ROOT_DIR="$prefix" -DOPENSSL_USE_STATIC_LIBS=ON >/dev/null
    cmake --build libdatachannel/build-android >/dev/null
    cmake --install libdatachannel/build-android >/dev/null
fi

if [[ ! -f $prefix/lib/libopus.a ]]; then
    echo "== libopus"
    cmake -S opus -B opus/build-android "${cmake_android[@]}" -DBUILD_SHARED_LIBS=OFF -DOPUS_BUILD_TESTING=OFF \
        -DOPUS_BUILD_PROGRAMS=OFF >/dev/null
    cmake --build opus/build-android >/dev/null
    cmake --install opus/build-android >/dev/null
fi

if [[ ! -f $prefix/lib/libSDL2.so ]]; then
    echo "== SDL2"
    cmake -S SDL2 -B SDL2/build-android "${cmake_android[@]}" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF >/dev/null
    cmake --build SDL2/build-android >/dev/null
    cmake --install SDL2/build-android >/dev/null
fi

echo "Android dependencies ready in $prefix"

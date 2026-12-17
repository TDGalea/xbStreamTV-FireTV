cmake_minimum_required(VERSION 3.16)
project(xbstreamtv C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(TP ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)

# Android NDK builds target Fire TV, other cross builds the TV; native builds are the desktop
# protocol-test client.
if (ANDROID)
    set(XS_TARGET_ANDROID ON)
    set(LDC_PREFIX ${TP}/install-android)
    set(OPENSSL_USE_STATIC_LIBS ON)
    set(OPENSSL_ROOT_DIR ${LDC_PREFIX})
elseif (CMAKE_CROSSCOMPILING)
    set(XS_TARGET_WEBOS ON)
    set(LDC_PREFIX ${TP}/install-webos)
else ()
    set(XS_TARGET_WEBOS OFF)
    set(LDC_PREFIX ${TP}/install-host)
endif ()

# libdatachannel (static, built by tools/build-deps.sh into third_party/install-*)
list(APPEND CMAKE_PREFIX_PATH ${LDC_PREFIX})
# The static package needs its dependencies found first.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
# Explicit path: cross toolchains restrict package searches to the sysroot.
set(LibDataChannel_DIR ${LDC_PREFIX}/lib/cmake/LibDataChannel)
find_package(LibDataChannel REQUIRED)
if (XS_TARGET_ANDROID)
    set(CURL_DIR ${LDC_PREFIX}/lib/cmake/CURL)
    find_package(CURL REQUIRED CONFIG)
else ()
    find_package(CURL REQUIRED)
endif ()

# Opus decoder: static build in install-webos for the TV, system libopus-dev on the desktop.
find_package(PkgConfig REQUIRED)
if (XS_TARGET_WEBOS OR XS_TARGET_ANDROID)
    set(Opus_DIR ${LDC_PREFIX}/lib/cmake/Opus)
    find_package(Opus REQUIRED)
    set(XS_OPUS Opus::opus)
else ()
    pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
    set(XS_OPUS PkgConfig::OPUS)
endif ()

# Shared streaming core: sign-in, xHome REST, WebRTC session and console handshake.
add_library(xs_core STATIC src/http.cpp src/auth.cpp src/stream.cpp src/rtp_recovery.cpp src/audio_decoder.cpp)
target_include_directories(xs_core PUBLIC src ${TP}/libdatachannel/deps/json/include)
target_link_libraries(xs_core PUBLIC LibDataChannel::LibDataChannel CURL::libcurl ${XS_OPUS})
target_compile_options(xs_core PRIVATE -Wall -Wextra)

# On-screen UI: text via stb_truetype, QR codes via Nayuki's qrcodegen, drawn with SDL2.
function(xs_add_ui sdl_target)
    add_library(xs_ui STATIC src/ui.cpp src/screens.cpp ${TP}/qrcodegen/c/qrcodegen.c)
    target_include_directories(xs_ui PUBLIC src)
    target_include_directories(xs_ui SYSTEM PRIVATE ${TP}/stb ${TP}/qrcodegen/c)
    target_link_libraries(xs_ui PUBLIC ${sdl_target})
    set_source_files_properties(src/ui.cpp src/screens.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
    # The app's screens and flow, shared by the TV and Android front ends.
    add_library(xs_app STATIC src/app.cpp)
    target_link_libraries(xs_app PUBLIC xs_core xs_ui)
    target_compile_options(xs_app PRIVATE -Wall -Wextra)
endfunction()

if (NOT XS_TARGET_WEBOS AND NOT XS_TARGET_ANDROID)
    add_executable(xbstreamtv src/main_host.cpp)
    target_link_libraries(xbstreamtv PRIVATE xs_core)

    # Renders the screens to BMP files with SDL's software renderer.
    find_package(SDL2 REQUIRED)
    xs_add_ui(SDL2::SDL2)
    add_executable(ui_preview src/ui_preview.cpp)
    target_link_libraries(ui_preview PRIVATE xs_ui)
    return()
endif ()

# ---- Android (Fire TV): libmain.so, loaded by SDL's Java activity (tools/build-apk.sh packages it) ----
if (XS_TARGET_ANDROID)
    set(SDL2_DIR ${LDC_PREFIX}/lib/cmake/SDL2)
    find_package(SDL2 REQUIRED CONFIG)
    xs_add_ui(SDL2::SDL2)
    add_library(main SHARED src/main_android.cpp src/h264_sps.cpp)
    target_link_libraries(main PRIVATE xs_app SDL2::SDL2 mediandk android log)
    target_compile_options(main PRIVATE -Wall -Wextra)
    target_link_options(main PRIVATE -Wl,--gc-sections)
    return()
endif ()

# ---- webOS (TV) targets ---------------------------------------------------------------------

# SS4S (hardware A/V output via webOS NDL, as used by Moonlight).
set(SS4S_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SS4S_ENABLE_SAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/ss4s ss4s EXCLUDE_FROM_ALL)

# SDL2 with the webOS Wayland driver (webosbrew/SDL-webOS release, fetched into third_party/).
# The SDK's own SDL2 only has the dummy video driver, and the TV's system SDL2 is 2.0.4.
set(SDL2_WEBOS_DIR ${TP}/sdl2-webos)
add_library(SDL2 SHARED IMPORTED)
set_target_properties(SDL2 PROPERTIES
        IMPORTED_LOCATION ${SDL2_WEBOS_DIR}/lib/libSDL2-2.0.so.0
        INTERFACE_INCLUDE_DIRECTORIES ${SDL2_WEBOS_DIR}/include)
xs_add_ui(SDL2)

# The app runs bin/<program> directly, so find bundled libs (SDL2, curl, SS4S modules) in ../lib.
# DT_RPATH (not RUNPATH) so it also applies to dlopen()ed SS4S modules' dependencies.
set(CMAKE_SKIP_BUILD_RPATH OFF)
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
set(CMAKE_INSTALL_RPATH "\$ORIGIN/../lib")
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH OFF)

# Milestone test: SDL window + NDL hardware decode of an Annex B H.264 file.
add_executable(decode_test src/decode_test.c)
target_link_libraries(decode_test PRIVATE ss4s SDL2)
target_link_options(decode_test PRIVATE -Wl,--disable-new-dtags)

# The TV streaming app.
add_executable(xbstreamtv src/main_webos.cpp)
target_link_libraries(xbstreamtv PRIVATE xs_app ss4s SDL2 ${CMAKE_DL_LIBS})
# The output modules are loaded at runtime (by webOS version); build the ones we ship.
# Every output module the app ships (tools/stage-app.sh); the app picks one per webOS version.
set(XS_SS4S_MODULES ndl-webos5 ndl-webos4 ndl-esplayer lgnc smp-webos smp-webos4 smp-webos3 pulse alsa sdl)
foreach (m ${XS_SS4S_MODULES})
    add_dependencies(xbstreamtv ss4s-module-${m})
endforeach ()
# Static C++ runtime: the TV's libstdc++ is from GCC 6, we build with GCC 16.
target_link_options(xbstreamtv PRIVATE -Wl,--disable-new-dtags -static-libstdc++ -static-libgcc)

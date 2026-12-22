cmake_minimum_required(VERSION 3.22.1)
project(freemirror C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 14)

set(TP ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
set(UX ${TP}/uxplay/lib)

# ---------------------------------------------------------------- OpenSSL
if(ANDROID AND NOT FM_OPENSSL_DIR)
    set(FM_OPENSSL_DIR ${TP}/openssl-android/${ANDROID_ABI})
endif()

if(FM_OPENSSL_DIR AND EXISTS ${FM_OPENSSL_DIR}/lib/libcrypto.a)
    # Preferred: static libcrypto built by scripts/build-openssl-android.sh
    message(STATUS "FreeMirror: static OpenSSL from ${FM_OPENSSL_DIR}")
    add_library(fm_crypto STATIC IMPORTED)
    set_target_properties(fm_crypto PROPERTIES
        IMPORTED_LOCATION ${FM_OPENSSL_DIR}/lib/libcrypto.a
        INTERFACE_INCLUDE_DIRECTORIES ${FM_OPENSSL_DIR}/include)
    set(CRYPTO_LIB fm_crypto)
elseif(ANDROID)
    # Fallback: Google's prefab package com.android.ndk.thirdparty:openssl (shared libcrypto.so)
    message(STATUS "FreeMirror: prefab OpenSSL")
    find_package(openssl REQUIRED CONFIG)
    set(CRYPTO_LIB openssl::crypto)
else()
    # Host build (used only for testing the protocol engine on Linux)
    find_package(OpenSSL 1.1.1 REQUIRED)
    set(CRYPTO_LIB OpenSSL::Crypto)
endif()

set(COMMON_C_FLAGS -O2 -fvisibility=hidden -Wno-unused-parameter -Wno-unused-variable
    -Wno-unused-function -Wno-sign-compare -Wno-deprecated-declarations)

# ---------------------------------------------------------------- libplist (LGPL-2.1)
file(GLOB PLIST_SRC ${TP}/libplist/src/*.c)
list(APPEND PLIST_SRC ${TP}/libplist/libcnary/node.c ${TP}/libplist/libcnary/node_list.c)  # cnary.c is a test program
add_library(plist STATIC ${PLIST_SRC})
target_include_directories(plist
    PUBLIC ${TP}/libplist/include
    PRIVATE ${TP}/libplist/src ${TP}/libplist/libcnary/include)
target_compile_definitions(plist PRIVATE
    HAVE_STRNDUP HAVE_MEMMEM HAVE_STRPTIME HAVE_LOCALTIME_R HAVE_GMTIME_R
    HAVE_TM_TM_GMTOFF HAVE_TM_TM_ZONE PACKAGE_VERSION="2.7.0" LIBPLIST_STATIC)
target_compile_options(plist PRIVATE ${COMMON_C_FLAGS})

# ---------------------------------------------------------------- Apple ALAC decoder (Apache-2.0)
add_library(alac STATIC
    ${TP}/alac/ALACDecoder.cpp ${TP}/alac/ALACBitUtilities.c ${TP}/alac/EndianPortable.c
    ${TP}/alac/ag_dec.c ${TP}/alac/dp_dec.c ${TP}/alac/matrix_dec.c)
target_include_directories(alac PUBLIC ${TP}/alac)
target_compile_options(alac PRIVATE -O2 -w)

# ---------------------------------------------------------------- UxPlay AirPlay protocol library (GPL-3.0 / LGPL-2.1)
file(GLOB UX_SRC
    ${UX}/*.c
    ${UX}/playfair/*.c
    ${UX}/fairplay_v2/*.c
    ${UX}/llhttp/*.c
    ${UX}/dns_sd/dns_sd.c)
add_library(airplay STATIC ${UX_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/android_dns_sd/dns_sd_android.c)
target_include_directories(airplay PUBLIC
    ${UX} ${UX}/playfair ${UX}/fairplay_v2 ${UX}/llhttp
    ${CMAKE_CURRENT_SOURCE_DIR}/android_dns_sd)
target_compile_definitions(airplay PRIVATE
    NOHOLD PLIST_210 PLIST_230 OPENSSL_API_COMPAT=0x10101000L
    _GNU_SOURCE _REENTRANT _LARGEFILE64_SOURCE)
target_compile_options(airplay PRIVATE ${COMMON_C_FLAGS})
target_link_libraries(airplay PUBLIC plist ${CRYPTO_LIB})
if(ANDROID)
    target_link_libraries(airplay PUBLIC dl)
else()
    target_link_libraries(airplay PUBLIC pthread m dl)
endif()

# ---------------------------------------------------------------- App JNI library
if(ANDROID)
    add_library(freemirror SHARED
        jni_bridge.c
        video_decoder.c
        audio_decoder.c
        fm_sync.c
        alac_wrapper.cpp)
    target_include_directories(freemirror PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(freemirror PRIVATE -O2 -Wall -Wno-unused-parameter)
    target_link_libraries(freemirror
        airplay alac
        mediandk android log m)
    # 16 KB page-size compatibility (required for new Play Store apps on Android 15+)
    target_link_options(freemirror PRIVATE "-Wl,-z,max-page-size=16384")
endif()

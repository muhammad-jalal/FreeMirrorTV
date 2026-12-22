#!/usr/bin/env bash
# Builds a static OpenSSL libcrypto for every Android ABI the app ships.
# Output: app/src/main/cpp/third_party/openssl-android/<abi>/{include,lib/libcrypto.a}
# When that folder exists, the app links OpenSSL statically (recommended: no
# extra .so files, nothing to load at runtime). Otherwise the build falls back
# to Google's prefab OpenSSL package.
#
# Usage: ANDROID_NDK_ROOT=/path/to/ndk scripts/build-openssl-android.sh
set -euo pipefail

OPENSSL_TAG="${OPENSSL_TAG:-openssl-3.5.10}"
API="${ANDROID_API:-24}"
ABIS="${ABIS:-arm64-v8a armeabi-v7a x86_64}"
NDK="${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
    echo "error: set ANDROID_NDK_ROOT to your NDK folder (e.g. \$ANDROID_SDK_ROOT/ndk/27.0.12077973)" >&2
    exit 1
fi

case "$(uname -s)" in
    Linux)  HOST_TAG=linux-x86_64 ;;
    Darwin) HOST_TAG=darwin-x86_64 ;;
    *) echo "error: run this script on Linux or macOS" >&2; exit 1 ;;
esac

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/app/src/main/cpp/third_party/openssl-android"
WORK="${TMPDIR:-/tmp}/freemirror-openssl"
JOBS="$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 4)"

export ANDROID_NDK_ROOT="$NDK"
export PATH="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin:$PATH"

mkdir -p "$WORK"
if [ ! -d "$WORK/src-$OPENSSL_TAG" ]; then
    git clone --quiet --depth 1 --branch "$OPENSSL_TAG" https://github.com/openssl/openssl "$WORK/src-$OPENSSL_TAG"
fi
SRC="$WORK/src-$OPENSSL_TAG"

# Build into a staging folder and publish it only when every ABI succeeded,
# so a failed run never leaves a half-populated output (the app build would then mix modes).
STAGE="$OUT.staging"
rm -rf "$STAGE"
mkdir -p "$STAGE"
[ -d "$OUT" ] && cp -R "$OUT"/. "$STAGE"/

for abi in $ABIS; do
    case "$abi" in
        arm64-v8a)   target=android-arm64 ;;
        armeabi-v7a) target=android-arm ;;
        x86_64)      target=android-x86_64 ;;
        x86)         target=android-x86 ;;
        *) echo "unknown ABI $abi" >&2; exit 1 ;;
    esac
    if [ -f "$STAGE/$abi/lib/libcrypto.a" ]; then
        echo "== $abi: already built"
        continue
    fi
    echo "== Building $OPENSSL_TAG for $abi ($target, API $API)"
    BUILD="$WORK/build-$OPENSSL_TAG-$abi"
    rm -rf "$BUILD"
    mkdir -p "$BUILD"
    (
        cd "$BUILD"
        "$SRC/Configure" "$target" -D__ANDROID_API__="$API" \
            no-shared no-tests no-apps no-docs no-dso no-engine no-ui-console no-quic -fPIC -O2
        make -j"$JOBS" build_libs
    )
    mkdir -p "$STAGE/$abi/lib" "$STAGE/$abi/include/openssl"
    cp "$BUILD/libcrypto.a" "$STAGE/$abi/lib/"
    cp "$SRC"/include/openssl/*.h "$STAGE/$abi/include/openssl/"
    cp "$BUILD"/include/openssl/*.h "$STAGE/$abi/include/openssl/"   # generated headers
done

rm -rf "$OUT"
mv "$STAGE" "$OUT"
echo "OpenSSL static libraries are in $OUT"

#!/usr/bin/env bash
# Builds the app folder of the Linux and Steam Frame packages: bundle.sh VERSION REPO_DIR BUILD_ROOT MAX_GLIBC
# The folder is BUILD_ROOT/bundle. ETVR_JOBS limits the build jobs. With ETVR_BUILD_TESTS=ON, cmake --build BUILD_ROOT/app
# builds the tests too, for the libraries and flags of the release. ETVR_OPENCV_DIR=/usr takes an installed OpenCV instead of
# building one, for a quick test of the rest: its many libraries go into the bundle
set -euo pipefail

VERSION="${1:?version required}"
REPO="$(cd "${2:?repo root required}" && pwd)"
mkdir -p "${3:?build root required}"
BUILD_ROOT="$(cd "$3" && pwd)"
MAX_GLIBC="${4:?highest glibc required}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

export ETVR_JOBS="${ETVR_JOBS:-$(nproc)}"
BUNDLE="$BUILD_ROOT/bundle"
DEPS="$BUILD_ROOT/deps"
APP_BUILD="$BUILD_ROOT/app"

fail() {
    echo "ERROR: $*" >&2
    exit 1
}
newest() { sort -V | tail -1; }

ARCH="$(uname -m)"
case "$ARCH" in
    x86_64) OVERLAY=linux DRIVER_ARCH=linux64 ;;
    aarch64) OVERLAY=linux-arm64 DRIVER_ARCH=linuxarm64 ;;
    *) fail "no Linux release for $ARCH" ;;
esac

# The app takes its version from version.txt itself
[ "$(sed -n '1s/[[:space:]]*$//p' "$REPO/version.txt")" = "$VERSION" ] || fail "version.txt does not say $VERSION"

# Ubuntu 22.04's CMake is too old
FOUND="$(cmake --version 2>/dev/null | sed -n '1s/.* //p' || true)"
if [ "$(printf '3.24\n%s\n' "$FOUND" | newest)" = 3.24 ]; then
    CMAKE_VERSION=3.31.10
    case "$ARCH" in
        x86_64) CMAKE_SHA256=3cb3dd247b6a1de2d0f4b20c6fd4326c9024e894cebc9dc8699758887e566ca7 ;;
        aarch64) CMAKE_SHA256=a343c6294f770742904e6a6792e0956b5ff8212abfb63cac99237de2e210fa0f ;;
    esac
    CMAKE_DIR="$BUILD_ROOT/cmake-$CMAKE_VERSION"
    if [ ! -d "$CMAKE_DIR" ]; then
        echo "[bundle] fetching CMake $CMAKE_VERSION..."
        curl -fsSL --retry 3 -o "$CMAKE_DIR.tar.gz" \
            "https://github.com/Kitware/CMake/releases/download/v$CMAKE_VERSION/cmake-$CMAKE_VERSION-linux-$ARCH.tar.gz"
        echo "$CMAKE_SHA256  $CMAKE_DIR.tar.gz" | sha256sum -c --quiet -
        rm -rf "$CMAKE_DIR.part"
        mkdir "$CMAKE_DIR.part"
        tar -xf "$CMAKE_DIR.tar.gz" -C "$CMAKE_DIR.part" --strip-components=1 --no-same-owner
        mv "$CMAKE_DIR.part" "$CMAKE_DIR"
        rm "$CMAKE_DIR.tar.gz"
    fi
    export PATH="$CMAKE_DIR/bin:$PATH"
fi

echo "[bundle] libraries..."
if [ -n "${ETVR_OPENCV_DIR:-}" ]; then
    bash "$HERE/deps.sh" "$DEPS" sodium curl
else
    bash "$HERE/deps.sh" "$DEPS"
fi

echo "[bundle] building the app..."
FLAGS="-ffile-prefix-map=$REPO=. -ffile-prefix-map=$BUILD_ROOT=. -ffunction-sections -fdata-sections"
PKG_CONFIG_PATH="$DEPS/lib/pkgconfig" cmake -S "$REPO/app" -B "$APP_BUILD" -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release \
    -DETVR_BUILD_TESTS="${ETVR_BUILD_TESTS:-OFF}" -DETVR_RELEASE_BUILD=ON -DETVR_FETCH_ONNXRUNTIME=ON \
    -DCMAKE_PREFIX_PATH="$DEPS;${ETVR_OPENCV_DIR:-}" -DOPENSSL_USE_STATIC_LIBS=ON -DZLIB_USE_STATIC_LIBS=ON \
    -DCMAKE_C_FLAGS="$FLAGS" -DCMAKE_CXX_FLAGS="$FLAGS" -DCMAKE_INSTALL_RPATH='$ORIGIN/lib' \
    -DCMAKE_EXE_LINKER_FLAGS="-L$DEPS/lib -Wl,-rpath-link,$DEPS/lib -Wl,--exclude-libs,ALL -Wl,--gc-sections" \
    > "$BUILD_ROOT/configure.log" 2>&1 || { tail -30 "$BUILD_ROOT/configure.log"; exit 1; }
cmake --build "$APP_BUILD" --target EyeTrackVR -j "$ETVR_JOBS"
rm -rf "${BUNDLE:?}"
cmake --install "$APP_BUILD" --component EyeTrackVR --prefix "$BUNDLE" --strip >/dev/null
mv "$BUNDLE/EyeTrackVR" "$BUNDLE/eyetrackvr"
cp -r "$DEPS/licenses" "$BUNDLE/"

echo "[bundle] collecting shared libraries..."
# From the user's system: glibc, and what its graphics drivers load into this process too (an older copy breaks them)
SYSTEM='^(ld-linux.*|lib(c|m|dl|rt|pthread|stdc\+\+|gcc_s|X11|xcb|Xau|Xdmcp|bsd|md))\.so'
mkdir -p "$BUNDLE/lib"
[ "$(uname -m)" != x86_64 ] || test -f "$BUNDLE/lib/libonnxruntime_providers_webgpu.so" || fail "GPU plugin missing"
LD_LIBRARY_PATH="$DEPS/lib:$APP_BUILD/_deps/onnxruntime-src/lib" ldd "$BUNDLE/eyetrackvr" > "$BUILD_ROOT/ldd.txt"
! grep 'not found' "$BUILD_ROOT/ldd.txt" || fail "unresolved libraries"
awk '$2 == "=>" {print $1, $3}' "$BUILD_ROOT/ldd.txt" | while read -r name file; do
    [[ "$name" =~ $SYSTEM ]] || install -m 0755 "$file" "$BUNDLE/lib/$name"
done
find "$BUNDLE/lib" -type f -exec strip --strip-unneeded {} \; -exec patchelf --set-rpath '$ORIGIN' {} \;
! env -u LD_LIBRARY_PATH ldd "$BUNDLE/eyetrackvr" | grep 'not found' || fail "libraries missing from the bundle"
COUNT="$(find "$BUNDLE/lib" -type f | wc -l)"
[ -n "${ETVR_OPENCV_DIR:-}" ] || [ "$COUNT" -le 7 ] || fail "more shared libraries than expected: $(ls "$BUNDLE/lib")"

echo "[bundle] adding the overlay..."
# The script downloads the pinned overlay into the overlay/ folder beside its own, unless there is a local build
OVERLAY_ROOT="$BUILD_ROOT/overlay-fetch"
mkdir -p "$OVERLAY_ROOT/packaging" "$OVERLAY_ROOT/overlay"
cp "$REPO/packaging/fetch_overlay.py" "$OVERLAY_ROOT/packaging/"
if [ -d "$REPO/overlay/$OVERLAY" ]; then
    rm -rf "${OVERLAY_ROOT:?}/overlay/$OVERLAY"
    cp -r "$REPO/overlay/$OVERLAY" "$OVERLAY_ROOT/overlay/"
fi
python3 -I "$OVERLAY_ROOT/packaging/fetch_overlay.py" "$OVERLAY"
mkdir -p "$BUNDLE/tools/linux"
(cd "$OVERLAY_ROOT/overlay/$OVERLAY" && cp -rL EyeTrackVR-Overlay ./*.so* assets licenses "$BUNDLE/tools/linux/")
test -x "$BUNDLE/tools/linux/EyeTrackVR-Overlay" || fail "overlay missing"
test -f "$BUNDLE/tools/linux/libopenvr_api.so" || fail "OpenVR library missing"

echo "[bundle] building the SteamVR driver and the OpenXR layer..."
for part in steamvr_driver openxr_layer; do
    rm -rf "${BUILD_ROOT:?}/$part"
    cmake -S "$REPO/native/$part" -B "$BUILD_ROOT/$part" -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$BUILD_ROOT/$part" -j "$ETVR_JOBS"
done
mkdir "$BUNDLE/steamvr_driver"
cp -r "$BUILD_ROOT/steamvr_driver/eyetrackvr" "$BUNDLE/steamvr_driver/"
cp -r "$BUILD_ROOT/openxr_layer/eyetrackvr_openxr_layer" "$BUNDLE/openxr_layer"
test -f "$BUNDLE/steamvr_driver/eyetrackvr/bin/$DRIVER_ARCH/driver_eyetrackvr.so" || fail "SteamVR driver missing"
test -f "$BUNDLE/openxr_layer/libXR_APILAYER_EYETRACKVR_eye_gaze.so" || fail "OpenXR layer missing"

echo "$VERSION" > "$BUNDLE/VERSION"

echo "[bundle] checking..."
check_glibc() {  # MAX PATH...
    local max="$1" needed
    shift
    # objdump fails for what is no program or library
    needed="$({ find "$@" -type f -exec objdump -T {} + 2>/dev/null || true; } | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sed 's/GLIBC_//' | newest)"
    [ "$(printf '%s\n%s\n' "$needed" "$max" | newest)" = "$max" ] || fail "$* needs glibc $needed, over $max"
}
check_glibc "$MAX_GLIBC" "$BUNDLE"/{eyetrackvr,lib,steamvr_driver,openxr_layer}
# The overlay's release needs a newer system than the app: without it there is only no calibration in the headset
check_glibc 2.39 "$BUNDLE/tools/linux"

# As on a user's machine without a display, with a home of its own. Exit codes from 125 up mean that it could not be loaded
# or crashed; 124 that it still ran when the time was up. ONNX Runtime 1.32 would report the runs to Microsoft
SMOKE_HOME="$(mktemp -d)"
trap 'rm -rf "$SMOKE_HOME"' EXIT
for args in --unregister-integrations ""; do
    RC=0
    (cd "$SMOKE_HOME" && env -i PATH="$PATH" HOME="$SMOKE_HOME" ORT_DISABLE_TELEMETRY=1 timeout 20 "$BUNDLE/eyetrackvr" $args) \
        > "$BUILD_ROOT/smoke.log" 2>&1 || RC=$?
    [ "$RC" -le 124 ] || { tail -20 "$BUILD_ROOT/smoke.log"; fail "eyetrackvr $args: exit code $RC"; }
done
rm -rf "$BUNDLE/logs"
echo "[bundle] done, $(du -sh "$BUNDLE" | cut -f1)"

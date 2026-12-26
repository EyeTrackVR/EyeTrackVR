#!/usr/bin/env bash
# Builds build/app/macos/EyeTrackVR.app for Apple silicon: build.sh [CMake arguments...]
# Needs Xcode's command line tools and: brew install cmake ninja pkgconf
# ETVR_JOBS limits the build jobs. The signature is ad hoc: macOS asks for the camera again after every new build, and a
# downloaded copy has to be allowed in System Settings, Privacy & Security
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_SOURCE="$(cd "$HERE/../.." && pwd)"
REPO="$(cd "$APP_SOURCE/.." && pwd)"
ROOT="$REPO/build/app"
OUT="$ROOT/macos/EyeTrackVR.app"
DEPS="$ROOT/macos-deps"
BUILD="$ROOT/macos-bundle"
STAGE="$ROOT/macos-stage"

fail() {
    echo "ERROR: $*" >&2
    exit 1
}
[ "$(uname -sm)" = "Darwin arm64" ] || fail "needs a Mac with Apple silicon"

export MACOSX_DEPLOYMENT_TARGET=14.0  # what ONNX Runtime needs
export ETVR_JOBS="${ETVR_JOBS:-$(sysctl -n hw.ncpu)}"

echo "[macos-build] libraries..."
bash "$HERE/deps.sh" "$DEPS"

echo "[macos-build] building the app..."
MAP="-ffile-prefix-map=$REPO=."
PKG_CONFIG_LIBDIR="$DEPS/lib/pkgconfig" cmake -S "$APP_SOURCE" -B "$BUILD" -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release \
    -DETVR_BUILD_TESTS=OFF -DETVR_RELEASE_BUILD=ON -DETVR_FETCH_ONNXRUNTIME=ON -DCMAKE_PREFIX_PATH="$DEPS" \
    -DCMAKE_IGNORE_PREFIX_PATH="/opt/homebrew;/usr/local" -DPKG_CONFIG_EXECUTABLE="$(command -v pkg-config)" \
    -DCMAKE_C_FLAGS="$MAP" -DCMAKE_CXX_FLAGS="$MAP" -DCMAKE_OBJCXX_FLAGS="$MAP" "$@" \
    > "$ROOT/macos-configure.log" 2>&1 || { tail -30 "$ROOT/macos-configure.log"; exit 1; }
cmake --build "$BUILD" --target EyeTrackVR etvr_macos_icon -j "$ETVR_JOBS"

echo "[macos-build] assembling the app..."
rm -rf "${STAGE:?}"
APP="$STAGE/EyeTrackVR.app"
CONTENTS="$APP/Contents"
mkdir -p "$CONTENTS/MacOS" "$CONTENTS/Frameworks"
cmake --install "$BUILD" --component EyeTrackVR --prefix "$CONTENTS/Resources" --strip >/dev/null
mv "$CONTENTS/Resources/EyeTrackVR" "$CONTENTS/MacOS/"
mkdir "$STAGE/lib"
mv "$CONTENTS/Resources"/*.dylib "$STAGE/lib/"
cp -R "$DEPS/licenses/" "$CONTENTS/Resources/licenses/"

VERSION="$(sed -nE '1s/^([0-9]+(\.[0-9]+)*).*/\1/p' "$REPO/version.txt")"
[ -n "$VERSION" ] || fail "no version in version.txt"
sed -e "s/@VERSION@/$VERSION/" -e "s/@MIN_MACOS@/$MACOSX_DEPLOYMENT_TARGET/" "$HERE/Info.plist.in" > "$CONTENTS/Info.plist"
plutil -lint -s "$CONTENTS/Info.plist"

mkdir "$STAGE/EyeTrackVR.iconset"
"$BUILD/etvr_macos_icon" "$REPO/eyetrackapp/assets/images/logo.png" "$STAGE/EyeTrackVR.iconset"
iconutil -c icns -o "$CONTENTS/Resources/EyeTrackVR.icns" "$STAGE/EyeTrackVR.iconset"

# Copies the libraries a program names by @rpath, and those they name themselves
bundled() { otool -L "$1" | sed -nE 's|^[[:space:]]+@rpath/([^ ]+) .*|\1|p'; }
rpaths() { otool -l "$1" | sed -nE 's|^ +path (.*) \(offset [0-9]+\)$|\1|p'; }
collect() {
    local name
    for name in $(bundled "$1"); do
        [ ! -f "$CONTENTS/Frameworks/$name" ] || continue
        cp -L "$DEPS/lib/$name" "$CONTENTS/Frameworks/$name" 2>/dev/null || cp -L "$STAGE/lib/$name" "$CONTENTS/Frameworks/$name"
        chmod 755 "$CONTENTS/Frameworks/$name"
        collect "$CONTENTS/Frameworks/$name"
    done
}
collect "$CONTENTS/MacOS/EyeTrackVR"
for library in "$CONTENTS"/Frameworks/*.dylib; do
    strip -x "$library" 2>/dev/null
done

xattr -cr "$APP"
codesign --force --timestamp=none --sign - "$CONTENTS"/Frameworks/*.dylib
codesign --force --timestamp=none --sign - "$APP"

echo "[macos-build] checking..."
codesign --verify --deep --strict "$APP" || fail "bad signature"
for file in "$CONTENTS/MacOS/EyeTrackVR" "$CONTENTS"/Frameworks/*.dylib; do
    OTHER="$(otool -L "$file" | sed -nE '2,$s|^[[:space:]]+([^ ]+) .*|\1|p' | grep -vE '^(@rpath|/usr/lib|/System/Library)/' || true)"
    [ -z "$OTHER" ] || fail "$file needs $OTHER"
    OTHER="$(rpaths "$file" | grep -vE '^@(executable|loader)_path' || true)"
    [ -z "$OTHER" ] || fail "$file looks for libraries in $OTHER"
    MIN="$(vtool -show-build "$file" | sed -nE 's/^ *minos //p')"
    [ "$(printf '%s\n%s\n' "$MIN" "$MACOSX_DEPLOYMENT_TARGET" | sort -V | tail -1)" = "$MACOSX_DEPLOYMENT_TARGET" ] ||
        fail "$file needs macOS $MIN"
done
# The models are the repository's own files, and most of the app
! LC_ALL=C grep -rlF --binary-files=text --exclude='*.onnx' -e "$REPO" -e "$HOME/" "$APP" || fail "paths of this machine in the app"
# A helper call without its arguments: loads everything, does nothing and ends with 1. dyld's errors end with a signal
RC=0
(cd / && env -i HOME="$STAGE" "$CONTENTS/MacOS/EyeTrackVR" --contribution-verification) || RC=$?
[ "$RC" = 1 ] || fail "the app does not load: exit code $RC"

# Swapped in at the end, so that a failed build leaves the last good app
mkdir -p "$ROOT/macos"
[ ! -e "$OUT" ] || mv "$OUT" "$STAGE/old.app"
mv "$APP" "$OUT"
rm -rf "${STAGE:?}"
echo "[macos-build] wrote $OUT ($(du -sh "$OUT" | cut -f1))"

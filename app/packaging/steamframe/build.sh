#!/usr/bin/env bash
# Builds the Steam Frame release of the C++ app for FrameDrop: build.sh VERSION SAFE_VERSION REPO_DIR OUT_DIR
# On arm64 Ubuntu 22.04, or 24.04 at most: the Frame has glibc 2.39
set -euo pipefail

VERSION="${1:?version required}"
SAFE_VERSION="${2:?file-safe version required}"
REPO="$(cd "${3:?repo root required}" && pwd)"
mkdir -p "${4:?output dir required}"
OUT_DIR="$(cd "$4" && pwd)"
LINUX="$REPO/app/packaging/linux"
BUILD_ROOT="${ETVR_BUILD_ROOT:-$HOME/etvr-app-build}"
RELEASE_BASE_URL="${ETVR_RELEASE_BASE_URL:-https://github.com/EyeTrackVR/EyeTrackVR/releases/download/EyeTrackApp-$SAFE_VERSION}"
ZIP_NAME="EyeTrackVR-$SAFE_VERSION-steamframe-arm64.zip"
MANIFEST_NAME="EyeTrackVR-$SAFE_VERSION-steamframe.framedrop.json"

if [ "$(uname -m)" != aarch64 ]; then
    echo "ERROR: Steam Frame builds must run on aarch64 (got $(uname -m))" >&2
    exit 1
fi

bash "$LINUX/packages.sh" "$LINUX/apt-packages.txt" "$REPO/app/packaging/steamframe/apt-packages.txt"
bash "$LINUX/bundle.sh" "$VERSION" "$REPO" "$BUILD_ROOT" 2.39

echo "[frame-build] assembling the folder..."
STAGE_ROOT="$BUILD_ROOT/frame-stage"
STAGE="$STAGE_ROOT/EyeTrackVR"
rm -rf "${STAGE_ROOT:?}"
mkdir "$STAGE_ROOT"
# No links: FrameDrop unpacks the zip on Windows
cp -rL "$BUILD_ROOT/bundle" "$STAGE"
tr -d '\r' < "$REPO/packaging/steamframe/README-STEAMFRAME.txt" > "$STAGE/README-STEAMFRAME.txt"

echo "[frame-build] adding espeak-ng for the voice prompts..."
# The Frame has no text-to-speech engine. espeak-ng is a program of its own (GPL-3.0), shipped with its libraries and notices;
# glibc, libstdc++ and libgcc come from the system
TTS="$STAGE/tools/tts"
mkdir -p "$TTS/lib" "$TTS/licenses"
install -m 0755 /usr/bin/espeak-ng "$TTS/espeak-ng"
cp -rL /usr/lib/aarch64-linux-gnu/espeak-ng-data "$TTS/"
ldd /usr/bin/espeak-ng | awk '/=> \// {print $3}' \
    | grep -vE '/(libc|libm|libdl|libpthread|librt|libstdc\+\+|libgcc_s|ld-linux-aarch64)\.so' \
    | while read -r lib; do install -m 0644 "$lib" "$TTS/lib/$(basename "$lib")"; done
for pkg in espeak-ng espeak-ng-data libespeak-ng1 libpcaudio0 libsonic0 libpulse0; do
    notice="/usr/share/doc/$pkg/copyright"
    [ ! -f "$notice" ] || install -m 0644 "$notice" "$TTS/licenses/$pkg-copyright.txt"
done
# The notices only name these
for name in GPL-2 GPL-3 LGPL-2 LGPL-2.1 LGPL-3 Apache-2.0; do
    install -m 0644 "/usr/share/common-licenses/$name" "$TTS/licenses/$name.txt"
done
LD_LIBRARY_PATH="$TTS/lib" ESPEAK_DATA_PATH="$TTS" "$TTS/espeak-ng" -q "voice check" \
    || { echo "ERROR: the bundled espeak-ng does not run" >&2; exit 1; }

echo "[frame-build] adding GTK for the contribution check..."
# The app downloads a browser for the check on first use (app/src/platform/webview_engine.hpp). Steam Linux Runtime 4 has all
# that it needs but these three libraries
WEBVIEW="$STAGE/tools/webview"
mkdir -p "$WEBVIEW/lib" "$WEBVIEW/licenses"
for name in libgtk-3.so.0 libgdk-3.so.0 libepoxy.so.0; do
    lib="/usr/lib/aarch64-linux-gnu/$name"
    install -m 0644 "$lib" "$WEBVIEW/lib/$name"
    pkg="$(dpkg-query -S "$lib" | cut -d: -f1)"
    install -m 0644 "/usr/share/doc/$pkg/copyright" "$WEBVIEW/licenses/$pkg-copyright.txt"
done
for name in LGPL-2 LGPL-2.1 Apache-2.0; do
    install -m 0644 "/usr/share/common-licenses/$name" "$WEBVIEW/licenses/$name.txt"
done

# Windows can't hold two paths that differ only by case
CASE_DUPES="$(cd "$STAGE_ROOT" && find . | sort -f | uniq -di)"
if [ -n "$CASE_DUPES" ]; then
    echo "ERROR: paths collide on case-insensitive filesystems:" >&2
    echo "$CASE_DUPES" >&2
    exit 1
fi
chmod -R u=rwX,go=rX "$STAGE"

ZIP_PATH="$OUT_DIR/$ZIP_NAME"
rm -f "$ZIP_PATH"
python3 -I "$REPO/packaging/steamframe/make_zip.py" "$STAGE" "$ZIP_PATH"
rm -rf "${STAGE_ROOT:?}"
echo "[frame-build] wrote $ZIP_PATH ($(du -h "$ZIP_PATH" | cut -f1))"

python3 -I "$REPO/packaging/steamframe/write_framedrop_manifest.py" \
    --zip "$ZIP_PATH" \
    --url "$RELEASE_BASE_URL/$ZIP_NAME" \
    --out "$OUT_DIR/$MANIFEST_NAME" \
    --manifest-url "$RELEASE_BASE_URL/$MANIFEST_NAME"

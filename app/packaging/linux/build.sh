#!/usr/bin/env bash
# Builds the Linux release of the C++ app on Ubuntu 22.04 (x86_64 or arm64): build.sh VERSION SAFE_VERSION REPO_DIR OUT_DIR
set -euo pipefail

VERSION="${1:?version required}"
SAFE_VERSION="${2:?file-safe version required}"
REPO="$(cd "${3:?repo root required}" && pwd)"
mkdir -p "${4:?output dir required}"
OUT_DIR="$(cd "$4" && pwd)"
HERE="$REPO/app/packaging/linux"
BUILD_ROOT="${ETVR_BUILD_ROOT:-$HOME/etvr-app-build}"
ARCH="$(uname -m)"
[ "$ARCH" != aarch64 ] || ARCH=arm64

bash "$HERE/packages.sh" "$HERE/apt-packages.txt"
bash "$HERE/bundle.sh" "$VERSION" "$REPO" "$BUILD_ROOT" 2.35

echo "[linux-build] assembling the tarball..."
NAME="EyeTrackVR-$SAFE_VERSION"
STAGE="$BUILD_ROOT/stage"
rm -rf "${STAGE:?}"
mkdir "$STAGE"
cp -r "$BUILD_ROOT/bundle" "$STAGE/$NAME"
install -m 0755 "$HERE/install.sh" "$STAGE/$NAME/install.sh"
# The Python app's menu entry; only the icon is somewhere else
tr -d '\r' < "$REPO/packaging/linux/EyeTrackVR.desktop" | sed 's|/_internal/|/|' > "$STAGE/$NAME/EyeTrackVR.desktop"
ICON="$(sed -n 's|^Icon=INSTALL_DIR/||p' "$STAGE/$NAME/EyeTrackVR.desktop")"
test -f "$STAGE/$NAME/$ICON" || { echo "ERROR: no icon $ICON" >&2; exit 1; }
chmod -R u=rwX,go=rX "$STAGE/$NAME"

TARBALL="$OUT_DIR/$NAME-linux-$ARCH.tar.gz"
tar -C "$STAGE" --owner=0 --group=0 --numeric-owner --sort=name -czf "$TARBALL" "$NAME"
rm -rf "${STAGE:?}"
echo "[linux-build] wrote $TARBALL ($(du -h "$TARBALL" | cut -f1))"

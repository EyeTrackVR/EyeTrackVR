#!/usr/bin/env bash
# Invoked by packaging/build_release.bat inside WSL
set -euo pipefail

VERSION="${1:?version required}"
SAFE_VERSION="${2:?file-safe version required}"
REPO="${3:?repo root (WSL path) required}"

tr -d '\r' < "$REPO/packaging/linux/wsl_provision.sh" > /tmp/etvr_provision.sh
tr -d '\r' < "$REPO/packaging/linux/build.sh" > /tmp/etvr_build_linux.sh

bash /tmp/etvr_provision.sh
bash /tmp/etvr_build_linux.sh "$VERSION" "$SAFE_VERSION" "$REPO" "$REPO/release/$SAFE_VERSION"

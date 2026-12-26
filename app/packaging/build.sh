#!/usr/bin/env bash
# For developers on macOS and Linux: builds the app from this checkout and starts it
#   build.sh [--debug] [--no-run] [app arguments...]
# macOS: brew install cmake ninja opencv@4 libsodium pkgconf. Linux: CMake 3.24, linux/apt-packages.txt, libopencv-dev and
# libcurl4-openssl-dev
set -euo pipefail

APP="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CONFIG=release
RUN=1
while [ $# -gt 0 ]; do
    case "$1" in
        --debug) CONFIG=debug ;;
        --no-run) RUN= ;;
        -h | --help) sed -n '2,5s/^# *//p' "$0"; exit 0 ;;
        *) break ;;
    esac
    shift
done

case "$(uname -s)" in
    Darwin) PRESET="macos-$CONFIG" ;;
    Linux) PRESET="linux-$CONFIG" ;;
    *) echo "On Windows, use packaging/windows/build.bat" >&2; exit 1 ;;
esac

cd "$APP"
cmake --preset "$PRESET" -DETVR_BUILD_TESTS="${ETVR_BUILD_TESTS:-OFF}"
cmake --build --preset "$PRESET" --target EyeTrackVR ${ETVR_JOBS:+-j "$ETVR_JOBS"}
[ -z "$RUN" ] || exec "$APP/../build/app/$PRESET/EyeTrackVR" "$@"

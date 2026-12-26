#!/usr/bin/env bash
# EyeTrackVR user-local installer, also over an older version
# ./install.sh installs to ~/.local/opt/EyeTrackVR, ./install.sh --remove uninstalls
set -euo pipefail

APP_DIR="$HOME/.local/opt/EyeTrackVR"
BIN_LINK="$HOME/.local/bin/eyetrackvr"
DESKTOP_FILE="$HOME/.local/share/applications/EyeTrackVR.desktop"
CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Settings are in ~/.config/EyeTrackVR, but the app prefers those in its working directory, which can be its own folder
copy_user_files() {
    local file
    for file in "$APP_DIR"/eyetrack_settings.{json,backup} "$APP_DIR"/RANSAC_BLINK_*.cfg "$APP_DIR"/{IBO,EBPD}_*.png; do
        [ ! -f "$file" ] || cp -p "$file" "$1/"
    done
}

if [ "${1:-}" = "--remove" ]; then
    # Remove the SteamVR driver registration and OpenXR layer before their files go
    [ ! -x "$APP_DIR/eyetrackvr" ] || "$APP_DIR/eyetrackvr" --unregister-integrations || true
    if [ -f "$APP_DIR/eyetrack_settings.json" ] && [ ! -e "$CONFIG_HOME/EyeTrackVR/eyetrack_settings.json" ]; then
        mkdir -p "$CONFIG_HOME/EyeTrackVR"
        copy_user_files "$CONFIG_HOME/EyeTrackVR"
    fi
    rm -rf "$APP_DIR"
    rm -f "$BIN_LINK" "$DESKTOP_FILE" "$CONFIG_HOME/autostart/eyetrackvr-background.desktop"
    rm -rf "${XDG_DATA_HOME:-$HOME/.local/share}/EyeTrackVR/"{webview,openvino}  # downloads: the browser for the contribution check, Intel's library
    echo "EyeTrackVR removed. (Settings in $CONFIG_HOME/EyeTrackVR were kept.)"
    exit 0
fi

if [ ! -x "$HERE/eyetrackvr" ] || [ "$HERE" -ef "$APP_DIR" ]; then
    echo "ERROR: run this script from inside the extracted EyeTrackVR folder." >&2
    exit 1
fi

echo "Installing to $APP_DIR ..."
# The old version stays until the new one is complete
rm -rf "$APP_DIR.new"
mkdir -p "$APP_DIR.new" "$(dirname "$BIN_LINK")" "$(dirname "$DESKTOP_FILE")"
cp -a "$HERE/." "$APP_DIR.new/"
copy_user_files "$APP_DIR.new"
rm -rf "$APP_DIR"
mv "$APP_DIR.new" "$APP_DIR"

ln -sf "$APP_DIR/eyetrackvr" "$BIN_LINK"

sed "s|INSTALL_DIR|$APP_DIR|g" "$HERE/EyeTrackVR.desktop" > "$DESKTOP_FILE"
chmod +x "$DESKTOP_FILE" || true
if command -v update-desktop-database >/dev/null 2>&1; then update-desktop-database "$(dirname "$DESKTOP_FILE")" || true; fi

echo "Done. Launch 'EyeTrackVR' from your app menu, or run: $BIN_LINK"
echo "(Make sure ~/.local/bin is on your PATH to use the terminal command.)"

# The overlay needs a newer system than the app (glibc 2.38, GCC 13's libstdc++)
if ! "$APP_DIR/tools/linux/EyeTrackVR-Overlay" --version >/dev/null 2>&1; then
    echo
    echo "NOTE: calibration in the headset does not work on this system. It needs Ubuntu 24.04, Debian 13, Fedora 39 or newer."
    echo "NEXT then runs uncalibrated; for LEAP, turn off 'Use SteamVR overlay for calibration' in the settings."
fi

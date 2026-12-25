#!/usr/bin/env bash
# Installs what is missing of the Ubuntu packages listed in the files given (as root), or says which are
set -euo pipefail

mapfile -t WANTED < <(cat "$@" | tr -d '\r' | grep -vE '^\s*(#|$)')
MISSING=()
for package in "${WANTED[@]}"; do
    [ "$(dpkg-query -W -f '${db:Status-Status}' "$package" 2>/dev/null)" = installed ] || MISSING+=("$package")
done
[ ${#MISSING[@]} -gt 0 ] || exit 0

if [ "$(id -u)" != 0 ]; then
    echo "ERROR: install these packages first: sudo apt-get install ${MISSING[*]}" >&2
    exit 1
fi
echo "[packages] installing ${MISSING[*]}"
apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "${MISSING[@]}" >/dev/null

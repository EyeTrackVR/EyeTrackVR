#!/usr/bin/env bash
# Set up a Debian/Ubuntu machine to run EyeTrackVR from source (Python 3.14)
# Run with sudo, then: git lfs pull; poetry install; cd eyetrackapp; poetry run python eyetrackapp.py
set -euo pipefail

if ! command -v apt-get >/dev/null 2>&1; then
    echo "Non-apt distro: install the equivalents of the package list in this script." >&2
    exit 1
fi

apt-get update
# Toolchain: pye3d has no Linux wheel for Python 3.14 and compiles its C++ extension during install
apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build libeigen3-dev
# Runtime libraries: OpenCV and desktop niceties; git-lfs fetches the ONNX models
apt-get install -y --no-install-recommends \
    libgl1 libglib2.0-0 libsm6 libice6 libxext6 libnotify-bin git-lfs

if ! command -v poetry >/dev/null 2>&1; then
    echo "poetry could not be found, installing it now"
    apt-get install -y --no-install-recommends python3-pip
    pip3 install poetry
fi

echo "OK. Next: git lfs install && git lfs pull && poetry install && cd eyetrackapp && poetry run python eyetrackapp.py"

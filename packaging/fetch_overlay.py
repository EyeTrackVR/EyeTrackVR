"""Download the calibration overlay runtimes into overlay/<platform>/.

    python packaging/fetch_overlay.py windows linux linux-arm64

The PyInstaller specs fetch their own platform. To update the overlay, point
RELEASE at a newer EyeTrackVR-Calibration-Overlay release and copy each asset's
SHA-256 from its release page.

To run a local overlay build instead, install it into that folder, for example
from an overlay checkout next to this one:

    cmake --install build --config Release --prefix ../EyeTrackVR/overlay/linux

A folder without the download marker is left alone. Delete it to go back to
the pinned release.
"""

import hashlib
import io
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

RELEASE = "https://github.com/EyeTrackVR/EyeTrackVR-Calibration-Overlay/releases/download/v0.5.2"
ASSETS = {  # overlay/ folder: release asset, SHA-256
    "windows": (
        "EyeTrackVR-Overlay-win64.tar.xz",
        "61213c41e8a4eea609904c3a0cc967ff8415099a8fe1b17d3a810c3bd3a86a31",
    ),
    "linux": (
        "EyeTrackVR-Overlay-linux64.tar.xz",
        "c41db1539931ba2b03e606e50163bd8d0fe5c4b6c7c03a9d3b5f268f868817fe",
    ),
    "linux-arm64": (
        "EyeTrackVR-Overlay-linuxarm64.tar.xz",
        "27cb608da099319f8b1e8f9e7a820ec53b9c7d7449c59aff80d2f3170d12814b",
    ),
}
DIST = Path(__file__).resolve().parents[1] / "overlay"


def fetch(platform: str) -> Path:
    asset, sha256 = ASSETS[platform]
    folder = DIST / platform
    marker = folder / ".release"
    if folder.is_dir() and not marker.is_file():
        print(f"Using the local overlay build in {folder}")
        return folder
    if marker.is_file() and marker.read_text() == sha256:
        return folder
    with urllib.request.urlopen(f"{RELEASE}/{asset}") as response:
        data = response.read()
    if hashlib.sha256(data).hexdigest() != sha256:
        raise ValueError(f"{asset} does not match the SHA-256 pinned in {__file__}")
    staged = folder.with_name(f"{platform}.download")
    shutil.rmtree(staged, ignore_errors=True)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        archive.extractall(staged, filter="data")
    (staged / ".release").write_text(sha256)
    if folder.exists():
        shutil.rmtree(folder)
    staged.rename(folder)
    return folder


if __name__ == "__main__":
    for platform in sys.argv[1:]:
        fetch(platform)

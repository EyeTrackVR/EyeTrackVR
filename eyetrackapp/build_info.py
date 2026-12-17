# What kind of build is running

import sys
from pathlib import Path

MARKER = "release_build"


def is_release_build() -> bool:
    base = getattr(sys, "_MEIPASS", None)
    return bool(base) and (Path(base) / MARKER).is_file()

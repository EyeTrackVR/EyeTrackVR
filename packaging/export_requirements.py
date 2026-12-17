# Regenerate packaging/linux/requirements.txt from poetry.lock

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TARGET = REPO_ROOT / "packaging" / "linux" / "requirements.txt"

HEADER = """\
# GENERATED from poetry.lock by packaging/export_requirements.py - do not edit.
# Regenerate after changing dependencies:  python packaging/export_requirements.py
# Installed with --require-hashes by packaging/linux/build.sh and
# packaging/steamframe/build.sh, so the Linux releases ship the tested versions.
"""


def export() -> str:
    try:
        result = subprocess.run(
            ["poetry", "export", "--format", "requirements.txt", "--with", "dev"],
            cwd=REPO_ROOT,
            check=True,
            capture_output=True,
            text=True,
        )
    except FileNotFoundError:
        sys.exit("ERROR: poetry not found on PATH")
    except subprocess.CalledProcessError as e:
        sys.exit(f"ERROR: poetry export failed (is poetry-plugin-export installed?)\n{e.stderr}")
    body = result.stdout.replace("\r\n", "\n")
    if "--hash=sha256:" not in body:
        sys.exit("ERROR: poetry export produced no hashes")
    return HEADER + body


def main() -> int:
    fresh = export()
    if "--check" in sys.argv[1:]:
        current = TARGET.read_text(encoding="utf-8").replace("\r\n", "\n") if TARGET.exists() else ""
        if current != fresh:
            print(
                f"ERROR: {TARGET.relative_to(REPO_ROOT)} is out of date with poetry.lock; "
                "run: python packaging/export_requirements.py",
                file=sys.stderr,
            )
            return 1
        print(f"{TARGET.relative_to(REPO_ROOT)} matches poetry.lock")
        return 0
    with TARGET.open("w", encoding="utf-8", newline="\n") as f:
        f.write(fresh)
    print(f"wrote {TARGET.relative_to(REPO_ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

# Archives as Python's zipfile writes them, for tests/platform/test_zip.cpp. Run on Linux or macOS
from pathlib import Path
import zipfile

OUT = Path(__file__).resolve().parents[1] / "fixtures" / "platform"
OUT.mkdir(parents=True, exist_ok=True)


def info(name, mode=0o600, method=zipfile.ZIP_DEFLATED):
    entry = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
    entry.create_system = 3
    entry.compress_type = method
    entry.external_attr = mode << 16
    return entry


# Members without data: their compressed form has no choices, so the C++ writer must give the same bytes
with zipfile.ZipFile(OUT / "empty_members.zip", "w") as archive:
    archive.writestr(info("submission.json"), b"")
    archive.writestr(info("auf/größe.txt"), b"")

with zipfile.ZipFile(OUT / "mixed.zip", "w") as archive:
    archive.writestr(info("folder/", 0o40755, zipfile.ZIP_STORED), b"")
    archive.writestr(info("folder/plain.txt", method=zipfile.ZIP_STORED), b"stored text")
    archive.writestr(info("link", 0o120777), b"/etc/passwd")
    archive.writestr(info("x" * 600 + ".txt"), b"long name")
    with archive.open(info("LEFT.avi"), "w", force_zip64=True) as member:
        for i in range(30000):
            member.write(b"%d " % i)

# Write the Steam Frame release zip, compressing on every CPU

from __future__ import annotations

import os
import stat
import struct
import sys
import time
import zlib
from collections import deque
from concurrent.futures import Future, ThreadPoolExecutor
from pathlib import Path
from typing import BinaryIO, Iterator

LEVEL = 6  # zip's default
CHUNK = 4 << 20
WINDOW = 32 << 10  # deflate's history: each chunk is primed with the end of the one before
LIMIT = 0xFFFFFFFF  # sizes and offsets from here on need zip64, which this does not write
UNIX = 3 << 8
STORED, DEFLATED = 0, 8


def _deflate(data: bytes, history: bytes, last: bool) -> bytes:
    # zlib drops the GIL while it works, so plain threads use every core
    args = (LEVEL, zlib.DEFLATED, -15, 8, zlib.Z_DEFAULT_STRATEGY)
    stream = zlib.compressobj(*args, history) if history else zlib.compressobj(*args)
    return stream.compress(data) + stream.flush(zlib.Z_FINISH if last else zlib.Z_SYNC_FLUSH)


def _entries(folder: Path) -> Iterator[Path]:
    yield folder
    for path in sorted(folder.rglob("*")):
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise SystemExit(f"ERROR: {path} is not a regular file or a folder")
        yield path


class _Entry:
    # One file or folder, with its compression already queued on the pool

    def __init__(self, path: Path, base: Path, pool: ThreadPoolExecutor) -> None:
        info = path.stat()
        is_dir = stat.S_ISDIR(info.st_mode)
        self.name = (path.relative_to(base).as_posix() + "/" * is_dir).encode("utf-8")
        self.flags = 0 if self.name.isascii() else 0x800
        self.attributes = (info.st_mode & 0xFFFF) << 16 | (0x10 if is_dir else 0)
        t = time.localtime(info.st_mtime)
        if not 1980 <= t.tm_year <= 2107:
            raise SystemExit(f"ERROR: {path} has a modification time a zip cannot hold")
        self.date = (t.tm_year - 1980) << 9 | t.tm_mon << 5 | t.tm_mday
        self.time = t.tm_hour << 11 | t.tm_min << 5 | min(t.tm_sec, 59) // 2
        self.data = b"" if is_dir else path.read_bytes()
        self.crc: Future[int] = pool.submit(zlib.crc32, self.data)
        self.chunks: list[Future[bytes]] = [
            pool.submit(
                _deflate,
                self.data[start : start + CHUNK],
                self.data[max(0, start - WINDOW) : start],
                start + CHUNK >= len(self.data),
            )
            for start in range(0, len(self.data), CHUNK)
        ]

    def write(self, out: BinaryIO) -> bytes:
        # Write the local header and data; return the central directory record
        size = len(self.data)
        method, body = DEFLATED, [chunk.result() for chunk in self.chunks]
        if sum(map(len, body)) >= size:
            method, body = STORED, [self.data]
        packed = sum(map(len, body))
        offset = out.tell()
        if max(size, packed, offset) >= LIMIT:
            raise SystemExit("ERROR: the release zip would need zip64")
        version = 20 if method == DEFLATED or self.name.endswith(b"/") else 10
        common = struct.pack(
            "<5H3L2H", version, self.flags, method, self.time, self.date,
            self.crc.result(), packed, size, len(self.name), 0,
        )  # fmt: skip
        out.write(b"PK\x03\x04" + common + self.name)
        for part in body:
            out.write(part)
        return (
            b"PK\x01\x02" + struct.pack("<H", UNIX | 30) + common
            + struct.pack("<3H2L", 0, 0, 0, self.attributes, offset) + self.name
        )  # fmt: skip


def make_zip(folder: Path, zip_path: Path) -> None:
    workers = os.cpu_count() or 1
    central: list[bytes] = []
    queue: deque[_Entry] = deque()
    queued = 0
    with ThreadPoolExecutor(workers) as pool, zip_path.open("wb") as out:
        for path in _entries(folder):
            queue.append(_Entry(path, folder.parent, pool))
            queued += len(queue[-1].data)
            # Enough queued to keep every core busy without holding the whole bundle in memory
            while queue and queued > 2 * workers * CHUNK:
                queued -= len(queue[0].data)
                central.append(queue.popleft().write(out))
        while queue:
            central.append(queue.popleft().write(out))
        start = out.tell()
        for record in central:
            out.write(record)
        size = out.tell() - start
        if len(central) >= 0xFFFF or start + size >= LIMIT:
            raise SystemExit("ERROR: the release zip would need zip64")
        out.write(b"PK\x05\x06" + struct.pack("<4H2LH", 0, 0, len(central), len(central), size, start, 0))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("Usage: python make_zip.py <folder> <zip-path>")
    make_zip(Path(sys.argv[1]).resolve(), Path(sys.argv[2]))

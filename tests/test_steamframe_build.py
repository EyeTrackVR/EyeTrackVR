# The speed-ups of the Steam Frame build (packaging/steamframe/) must not change its output

import importlib.util
import os
import random
import subprocess
import threading
import time
import zipfile
from collections import deque
from contextlib import contextmanager
from pathlib import Path

import pytest
from PyInstaller.lib.modulegraph import util as modulegraph_util

PACKAGING = Path(__file__).resolve().parents[1] / "packaging"


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


make_zip = load(PACKAGING / "steamframe" / "make_zip.py")
run_pyinstaller = load(PACKAGING / "steamframe" / "run_pyinstaller.py")
run_release_parallel = load(PACKAGING / "run_release_parallel.py")


def test_zip_holds_the_folder(tmp_path, monkeypatch):
    monkeypatch.setattr(make_zip, "CHUNK", 100_000)  # several chunks, and more than the queue holds
    monkeypatch.setattr(make_zip.os, "cpu_count", lambda: 2)
    app = tmp_path / "App"
    files = {
        "app": b"\x7fELF" + b"code " * 200_000,
        "lib/noise.so": random.Random(1).randbytes(350_001),
        "lib/exact.bin": b"ab" * 100_000,
        "lib/empty.txt": b"",
        "lang/日本語.toml": "言語".encode() * 10,
    }
    for name, data in files.items():
        path = app / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        os.utime(path, (1_700_000_000, 1_700_000_000))
    (app / "nothing").mkdir()

    target = tmp_path / "out.zip"
    make_zip.make_zip(app, target)

    with zipfile.ZipFile(target) as archive:
        assert archive.testzip() is None
        assert {i.filename for i in archive.infolist() if i.is_dir()} == {
            "App/",
            "App/lib/",
            "App/lang/",
            "App/nothing/",
        }
        assert {i.filename: archive.read(i) for i in archive.infolist() if not i.is_dir()} == {
            f"App/{name}": data for name, data in files.items()
        }
        for info in archive.infolist():
            assert info.create_system == 3  # Unix: external_attr holds the mode
            assert info.external_attr >> 16 == (tmp_path / info.filename).stat().st_mode
            assert info.extra == b""
            if not info.is_dir():
                assert info.date_time == time.localtime(1_700_000_000)[:6]
        assert archive.getinfo("App/app").compress_size < len(files["app"]) / 50
        assert archive.getinfo("App/lib/noise.so").compress_type == zipfile.ZIP_STORED

    again = tmp_path / "again.zip"
    make_zip.make_zip(app, again)
    assert again.read_bytes() == target.read_bytes()


def scanned(instructions):
    # What ModuleGraph._scan_bytecode takes from the instructions
    previous, found = deque(maxlen=2), []
    for i in instructions:
        if i is None:
            continue
        if i.opname == "IMPORT_NAME":
            found.append((i.argval, [(p.opname, p.argval) for p in previous]))
        elif i.opname in run_pyinstaller.SCANNED:
            found.append((i.opname, i.argval))
        previous.append(i)
    return found


SOURCE = """
import os, a.b as c
from . import sibling
class K:
    from x import (y, z)
    attribute = 1
    def method(self):
        global counter
        counter = [lambda: __import__("no") for _ in self.items if _.name]
        def inner():
            from ...up import name as n
        del counter
del os
"""


def test_fast_scan_finds_what_pyinstallers_does():
    stdlib = [Path(m.__file__).read_text(encoding="utf-8") for m in (subprocess, threading, zipfile)]
    for source in (SOURCE, *stdlib):
        code = compile(source, "module.py", "exec", dont_inherit=True)
        expected = scanned(modulegraph_util.iterate_instructions(code))
        assert expected and scanned(run_pyinstaller.iterate_instructions(code)) == expected


def test_library_analysis_uses_early_results_once(monkeypatch, tmp_path):
    ran = []

    def fake_run(command, **options):
        ran.append(command)
        return subprocess.CompletedProcess(command, 0, "direct", "")

    monkeypatch.setattr(run_pyinstaller.subprocess, "run", fake_run)
    monkeypatch.setattr(run_pyinstaller.subprocess, "Popen", lambda *args, **options: None)
    monkeypatch.setenv("LD_LIBRARY_PATH", "/one")
    runs = run_pyinstaller.EarlyRuns(tmp_path)
    runs.start([["ldd", "done.so"], ["ldd", "failed.so"], ["ldd", "unfinished.so"]])
    for n, status in enumerate(["0\n", "1\n", ""]):
        (tmp_path / f"{n}.out").write_text("early")
        (tmp_path / f"{n}.err").write_text("")
        (tmp_path / f"{n}.status").write_text(status)

    def ldd(name):
        return runs.run(["ldd", name], encoding="utf-8").stdout

    assert ldd("done.so") == ldd("done.so") == "early" and ran == []
    # Everything else runs as PyInstaller would run it, once
    for name in ("failed.so", "unfinished.so", "other.so"):
        assert ldd(name) == ldd(name) == "direct"
    assert ran == [["ldd", "failed.so"], ["ldd", "unfinished.so"], ["ldd", "other.so"]]
    monkeypatch.setenv("LD_LIBRARY_PATH", "/two")  # ldd can answer differently now
    assert ldd("done.so") == "direct"


@pytest.mark.parametrize(
    "emulation_works, linux_rc, frame_builds",
    [(False, 0, 2), (False, 1, 1), (True, 0, 1)],
)
def test_frame_build_is_retried_only_when_emulation_was_lost(
    monkeypatch, tmp_path, emulation_works, linux_rc, frame_builds
):
    ran, wsl = [], []

    def stage(bat, name, log_dir, extra_env):
        ran.append(name)
        assert (extra_env.get("ETVR_KEEP_WSL") == "1") == (name == "linux")
        return name, linux_rc if name == "linux" else int(ran.count(name) == 1), 0.0, tmp_path

    @contextmanager
    def kept_running():
        wsl.append("kept")
        yield
        wsl.append("stopped")

    monkeypatch.setattr(run_release_parallel, "_run_stage", stage)
    monkeypatch.setattr(run_release_parallel, "_wsl_kept_running", kept_running)
    monkeypatch.setattr(run_release_parallel, "_arm64_emulation_works", lambda: emulation_works)
    monkeypatch.setattr(run_release_parallel, "_log", lambda message: None)
    linux, frame = run_release_parallel._linux_frame_lane("", tmp_path, {})
    assert (ran.count("linux"), ran.count("steamframe")) == (1, frame_builds)
    assert (linux[1], frame[1]) == (linux_rc, int(frame_builds == 1))
    assert wsl == ["kept", "stopped"]

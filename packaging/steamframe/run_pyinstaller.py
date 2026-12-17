# Run PyInstaller for the Steam Frame build without its two slowest habits

from __future__ import annotations

import dis
import inspect
import os
import re
import shlex
import signal
import subprocess
import sys
import sysconfig
import tempfile
from pathlib import Path
from types import CodeType
from typing import Any, Iterator, NamedTuple

CHECKED_VERSIONS = ("6.22.3", (3, 14))  # PyInstaller, Python

# What ModuleGraph._scan_bytecode looks for
SCANNED = {"IMPORT_NAME", "STORE_NAME", "STORE_GLOBAL", "DELETE_NAME", "DELETE_GLOBAL"}
_SCANNED_OPCODES = re.compile(b"[" + re.escape(bytes(dis.opmap[name] for name in SCANNED)) + b"]")
_CACHE, _EXTENDED_ARG = dis.opmap["CACHE"], dis.opmap["EXTENDED_ARG"]


class Instruction(NamedTuple):
    opname: str
    argval: Any


def _decode(code: CodeType, raw: bytes, index: int) -> tuple[Instruction, int]:
    # The instruction at `index`, and the index where it starts counting its EXTENDED_ARGs
    opname, arg, shift = dis.opname[raw[2 * index]], raw[2 * index + 1], 8
    while index and raw[2 * index - 2] == _EXTENDED_ARG:
        index -= 1
        arg |= raw[2 * index + 1] << shift
        shift += 8
    if opname in SCANNED:
        return Instruction(opname, code.co_names[arg]), index
    if opname == "LOAD_CONST":
        return Instruction(opname, code.co_consts[arg]), index
    if opname == "LOAD_SMALL_INT":
        return Instruction(opname, arg), index
    raise ValueError(f"unexpected {opname} before an import")


def iterate_instructions(code: CodeType) -> Iterator[Instruction | None]:
    # PyInstaller.lib.modulegraph.util.iterate_instructions, minus what _scan_bytecode ignores
    raw = code.co_code
    # Opcodes are the even bytes
    for match in _SCANNED_OPCODES.finditer(raw[::2]):
        instruction, start = _decode(code, raw, match.start())
        if instruction.opname == "IMPORT_NAME":
            names, start = _decode(code, raw, _before(raw, start))
            level, _ = _decode(code, raw, _before(raw, start))
            yield level
            yield names
        yield instruction
    yield None
    for constant in code.co_consts:
        if inspect.iscode(constant):
            yield from iterate_instructions(constant)


def _before(raw: bytes, index: int) -> int:
    index -= 1
    while raw[2 * index] == _CACHE:
        index -= 1
    return index


class EarlyRuns:
    # The `subprocess` module for PyInstaller.depend.bindepend, running each ldd and objdump once

    PIPE = subprocess.PIPE
    DEVNULL = subprocess.DEVNULL

    def __init__(self, folder: Path) -> None:
        self._folder = folder  # <n>.out, <n>.err and <n>.status of each early run
        self._early: dict[tuple, int] = {}
        self._done: dict[tuple, subprocess.CompletedProcess] = {}
        self._xargs: subprocess.Popen | None = None

    @staticmethod
    def _key(command: list[str]) -> tuple:
        return (*command, os.environ.get("LD_LIBRARY_PATH"))  # which ldd's answer depends on

    def start(self, commands: list[list[str]]) -> None:
        self._early = {self._key(command): n for n, command in enumerate(commands)}
        todo = self._folder / "commands"
        todo.write_text("".join(f"{n}\0{shlex.join(command)}\0" for n, command in enumerate(commands)), "utf-8")
        script = 'eval "$2" </dev/null >"$1.out" 2>"$1.err"; echo $? >"$1.status"'
        with todo.open("rb") as stdin:
            self._xargs = subprocess.Popen(
                ["xargs", "-0", "-n", "2", "-P", str(os.cpu_count() or 1), "sh", "-c", script, "sh"],
                cwd=self._folder,
                stdin=stdin,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )

    def _early_result(self, command: list[str], encoding: str) -> subprocess.CompletedProcess | None:
        # The result of an early run that has finished and succeeded
        run = self._folder / str(self._early.get(self._key(command)))
        try:
            if run.with_suffix(".status").read_text() != "0\n":
                return None
        except FileNotFoundError:
            return None
        out, err = (run.with_suffix(suffix).read_text(encoding) for suffix in (".out", ".err"))
        return subprocess.CompletedProcess(command, 0, out, err)

    def run(self, command: list[str], **options: Any) -> subprocess.CompletedProcess:
        if command[0] not in ("ldd", "objdump"):
            return subprocess.run(command, **options)
        key = self._key(command)
        if key not in self._done:
            early = self._early_result(command, options["encoding"])
            self._done[key] = early or subprocess.run(command, **options)
        return self._done[key]

    def close(self) -> None:
        if self._xargs and self._xargs.poll() is None:
            os.killpg(self._xargs.pid, signal.SIGKILL)
            self._xargs.wait()


def library_commands() -> list[list[str]]:
    # The commands bindepend runs for a library, for every library the build can use
    system = f"/usr/lib/{sysconfig.get_config_var('MULTIARCH')}"
    commands = []
    for folder in (sysconfig.get_path("platlib"), sysconfig.get_path("stdlib"), system):
        for path in sorted(Path(folder).rglob("*.so*")):
            if path.is_file():
                commands += [["ldd", os.path.realpath(path)], ["objdump", "-a", str(path)]]
    return commands


def main() -> None:
    sys.path.pop(0)  # this script's folder, as the `pyinstaller` command does with its own
    import PyInstaller
    from PyInstaller.__main__ import run

    versions = (PyInstaller.__version__, sys.version_info[:2])
    if os.environ.get("ETVR_PLAIN_PYINSTALLER") == "1" or versions != CHECKED_VERSIONS:
        print(f"[run_pyinstaller] running PyInstaller unchanged (slower), versions {versions}", flush=True)
        run()
        return

    from PyInstaller.depend import bindepend
    from PyInstaller.lib.modulegraph import util

    util.iterate_instructions = iterate_instructions
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        bindepend.subprocess = runs = EarlyRuns(Path(folder))
        try:
            runs.start(library_commands())
            run()
        finally:
            runs.close()


if __name__ == "__main__":
    main()

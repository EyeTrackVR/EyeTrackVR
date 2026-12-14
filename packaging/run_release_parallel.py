"""Parallel stage runner for packaging/build_release.bat.

Runs independent release targets concurrently while respecting ordering constraints:
  - Windows lane: (win-pyinstaller || win-driver || win-openxr) -> win-installer
  - Linux / Frame lane: linux -> steamframe (sequential: terminating WSL drops binfmt)
  - Quest lane: quest

Each stage writes its full output to <log-dir>/<stage>.log so console output stays
readable, and any failure prints the tail of the failing stage's log.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

_PRINT_LOCK = threading.Lock()


def _log(msg: str) -> None:
    with _PRINT_LOCK:
        print(msg, flush=True)


def _run_stage(bat: str, stage: str, log_dir: Path, extra_env: dict[str, str]) -> tuple[str, int, float, Path]:
    log_path = log_dir / f"{stage}.log"
    _log(f"  [start] {stage}")
    started = time.monotonic()
    env = os.environ.copy()
    env.update(extra_env)
    with log_path.open("wb") as log_file:
        proc = subprocess.run(
            ["cmd", "/c", bat, "--stage", stage],
            stdout=log_file,
            stderr=subprocess.STDOUT,
            env=env,
        )
    elapsed = time.monotonic() - started
    if proc.returncode == 0:
        _log(f"  [ok]    {stage} ({elapsed:.1f}s)")
        if stage == "steamframe":
            try:
                for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines():
                    if "FRAMEDROP_LINK" in line:
                        _log(f"          {line.strip()}")
            except OSError:
                pass
    else:
        _log(f"  [FAIL]  {stage} (exit {proc.returncode}, {elapsed:.1f}s) -> {log_path}")
    return stage, proc.returncode, elapsed, log_path


def _windows_lane(bat: str, log_dir: Path, extra_env: dict[str, str]) -> list[tuple[str, int, float, Path]]:
    results: list[tuple[str, int, float, Path]] = []
    with ThreadPoolExecutor(max_workers=3) as pool:
        futs = [
            pool.submit(_run_stage, bat, stage, log_dir, extra_env)
            for stage in ("win-pyinstaller", "win-driver", "win-openxr")
        ]
        for fut in futs:
            results.append(fut.result())
    if all(rc == 0 for _, rc, _, _ in results):
        results.append(_run_stage(bat, "win-installer", log_dir, extra_env))
    return results


def _linux_frame_lane(bat: str, log_dir: Path, extra_env: dict[str, str]) -> list[tuple[str, int, float, Path]]:
    results = [_run_stage(bat, "linux", log_dir, extra_env)]
    if results[0][1] == 0:
        results.append(_run_stage(bat, "steamframe", log_dir, extra_env))
    return results


def _quest_lane(bat: str, log_dir: Path, extra_env: dict[str, str]) -> list[tuple[str, int, float, Path]]:
    return [_run_stage(bat, "quest", log_dir, extra_env)]


def main() -> int:
    parser = argparse.ArgumentParser(description="Run EyeTrackVR release build stages in parallel.")
    parser.add_argument("--bat", required=True, help="Path to packaging/build_release.bat")
    parser.add_argument("--version", required=True)
    parser.add_argument("--safe-version", required=True)
    parser.add_argument("--release-dir", required=True)
    parser.add_argument("--log-dir", required=True)
    args = parser.parse_args()

    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    extra_env = {
        "VERSION": args.version,
        "SAFEVERSION": args.safe_version,
        "RELEASE_DIR": args.release_dir,
        "ETVR_RELEASE_BUILD": "1",
    }

    started = time.monotonic()
    all_results: list[tuple[str, int, float, Path]] = []
    with ThreadPoolExecutor(max_workers=3) as pool:
        futs = [
            pool.submit(_windows_lane, args.bat, log_dir, extra_env),
            pool.submit(_linux_frame_lane, args.bat, log_dir, extra_env),
            pool.submit(_quest_lane, args.bat, log_dir, extra_env),
        ]
        for fut in futs:
            all_results.extend(fut.result())

    failed = [(stage, rc, log_path) for stage, rc, _, log_path in all_results if rc != 0]
    elapsed = time.monotonic() - started
    if not failed:
        _log(f"All build stages finished in {elapsed:.1f}s (logs in {log_dir}).")
        return 0

    _log("")
    for stage, rc, log_path in failed:
        _log(f"========== FAILED: {stage} (exit {rc}) - last 40 lines of {log_path} ==========")
        try:
            lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
            for line in lines[-40:]:
                _log(line)
        except OSError as exc:
            _log(f"(could not read log: {exc})")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

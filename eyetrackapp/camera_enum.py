# UVC camera enumeration with stable per-device addresses

from __future__ import annotations

import json
import logging
import os
import socket
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from typing import Iterable

import cv2

logger = logging.getLogger(__name__)

_MAX_PROBE_INDEX = 10
_UVC_PREFIX = "uvc:"


def is_uvc_named_source(s: str) -> bool:
    return isinstance(s, str) and s.startswith(_UVC_PREFIX)


def parse_uvc_named_source(s: str) -> tuple[str, str]:
    # Split uvc:<name>@<address> into (name, address)
    body = s[len(_UVC_PREFIX) :]
    at = body.rfind("@")
    if at < 0:
        return body, ""
    return body[:at], body[at + 1 :]


def format_uvc_named_source(name: str, address: str) -> str:
    return f"{_UVC_PREFIX}{name}@{address}"


def _probe_cv2_indices(max_index: int = _MAX_PROBE_INDEX) -> list[int]:
    indices = []
    # Use DSHOW on Windows so the obsensor backend never probes every index
    backend = cv2.CAP_DSHOW if sys.platform.startswith("win") else cv2.CAP_ANY
    for i in range(max_index):
        cap = cv2.VideoCapture(i, backend)
        try:
            if cap.isOpened():
                indices.append(i)
        finally:
            cap.release()
    return indices


def _windows_pnp_name_to_deviceid() -> dict[str, list[str]]:
    # Map PnP friendly name → list of DeviceIDs (stable per USB descriptor)
    ps = (
        "Get-CimInstance Win32_PnPEntity | "
        "Where-Object { $_.PNPClass -eq 'Camera' -or $_.PNPClass -eq 'Image' -or $_.Service -eq 'usbvideo' } | "
        "Select-Object Name, DeviceID | ConvertTo-Json -Compress"
    )
    try:
        out = subprocess.run(
            ["powershell", "-NoProfile", "-Command", ps],
            capture_output=True,
            text=True,
            timeout=8,
            check=False,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        if out.returncode != 0 or not out.stdout.strip():
            return {}
        data = json.loads(out.stdout)
        if isinstance(data, dict):
            data = [data]
    except (subprocess.TimeoutExpired, json.JSONDecodeError, OSError) as e:
        logger.debug("Windows PnP enumeration failed: %s", e)
        return {}

    mapping: dict[str, list[str]] = {}
    for d in data:
        name = d.get("Name") or "Camera"
        device_id = d.get("DeviceID") or ""
        if device_id:
            mapping.setdefault(name, []).append(device_id)
    return mapping


def _windows_wmi_only_metadata(pnp_map: dict[str, list[str]]) -> list[tuple[str, str]]:
    # Camera metadata from WMI alone, used when pygrabber is unavailable
    result: list[tuple[str, str]] = []
    for name, device_ids in pnp_map.items():
        for device_id in device_ids:
            result.append((name, device_id))
    return result


def _windows_camera_metadata() -> list[tuple[str, str]]:
    # Returns [(name, address), ...] in cv2/DSHOW index order
    pnp_map = _windows_pnp_name_to_deviceid()

    try:
        from pygrabber.dshow_graph import FilterGraph  # type: ignore
    except ImportError:
        logger.warning(
            "pygrabber not installed; Windows camera names may be mis-ordered. Reinstall dependencies to fix."
        )
        return _windows_wmi_only_metadata(pnp_map)

    # pygrabber drives DirectShow through COM, which requires the calling thread to have initialized COM
    _com_up = False
    try:
        import comtypes  # pygrabber's own COM layer, always present with pygrabber

        try:
            comtypes.CoInitialize()
            _com_up = True
        except OSError:
            # Already initialized in an incompatible apartment; use it as-is
            pass
    except ImportError:
        pass

    try:
        names = list(FilterGraph().get_input_devices())
    except Exception as e:
        logger.debug("pygrabber enumeration failed: %s", e)
        return _windows_wmi_only_metadata(pnp_map)
    finally:
        if _com_up:
            try:
                comtypes.CoUninitialize()
            except Exception:
                logger.debug("CoUninitialize failed", exc_info=True)

    consumed: dict[str, int] = {}
    result: list[tuple[str, str]] = []
    for pos, name in enumerate(names):
        device_ids = pnp_map.get(name, [])
        idx = consumed.get(name, 0)
        # When multiple cameras share a name (e.g. two identical webcams), pop DeviceIDs in PnP order
        if idx < len(device_ids):
            address = device_ids[idx]
            consumed[name] = idx + 1
        else:
            address = f"index:{pos}"
        result.append((name, address))
    return result


_V4L2_SYSFS_DIR = "/sys/class/video4linux"


def _linux_is_capture_node(dev_name: str) -> bool:
    # False for the extra metadata-only node a UVC camera registers alongside its capture node
    try:
        with open(os.path.join(_V4L2_SYSFS_DIR, dev_name, "index")) as f:
            return int(f.read().strip() or 0) == 0
    except (OSError, ValueError):
        return True


def _linux_camera_metadata() -> list[tuple[int, str, str]]:
    # /sys/class/video4linux exposes the device name; /dev/v4l/by-id has stable symlinks keyed on USB descriptor
    video_devs = []
    try:
        for entry in sorted(os.listdir("/dev")):
            if entry.startswith("video") and entry[5:].isdigit() and _linux_is_capture_node(entry):
                video_devs.append((int(entry[5:]), f"/dev/{entry}"))
    except OSError:
        return []
    video_devs.sort()

    by_id_map: dict[str, str] = {}
    by_id_dir = "/dev/v4l/by-id"
    if os.path.isdir(by_id_dir):
        for link in os.listdir(by_id_dir):
            link_path = os.path.join(by_id_dir, link)
            try:
                target = os.path.realpath(link_path)
                by_id_map[target] = link_path
            except OSError:
                pass

    result: list[tuple[int, str, str]] = []
    for index, dev_path in video_devs:
        name = "Camera"
        try:
            with open(os.path.join(_V4L2_SYSFS_DIR, os.path.basename(dev_path), "name")) as f:
                name = f.read().strip() or name
        except OSError:
            pass
        address = by_id_map.get(dev_path, dev_path)
        result.append((index, name, address))
    return result


def _macos_camera_metadata() -> list[tuple[str, str]]:
    try:
        out = subprocess.run(
            ["system_profiler", "-json", "SPCameraDataType"],
            capture_output=True,
            text=True,
            timeout=8,
            check=False,
        )
        if out.returncode != 0 or not out.stdout.strip():
            return []
        data = json.loads(out.stdout)
        cams = data.get("SPCameraDataType", [])
        result = []
        for c in cams:
            name = c.get("_name") or "Camera"
            # spcamera_unique-id is the AVFoundation unique identifier
            addr = c.get("spcamera_unique-id") or c.get("spcamera_model-id") or name
            result.append((name, addr))
        return result
    except (subprocess.TimeoutExpired, json.JSONDecodeError, OSError) as e:
        logger.debug("macOS camera enumeration failed: %s", e)
        return []


def _platform_metadata() -> list[tuple[int, str, str]]:
    # [(cv2_index, name, address), ...]
    if sys.platform.startswith("win"):
        metadata = _windows_camera_metadata()
    elif sys.platform == "darwin":
        metadata = _macos_camera_metadata()
    elif sys.platform.startswith("linux"):
        return _linux_camera_metadata()
    else:
        return []
    return [(pos, name, address) for pos, (name, address) in enumerate(metadata)]


_uvc_list_cache: "list[dict] | None" = None
_uvc_list_cache_time: float = 0.0
_uvc_list_cache_lock = threading.Lock()
_uvc_list_cache_last_invalidated: float = -999.0

# Per-camera-object claim registry
_claimed_lock = threading.Lock()
_claimed: "dict[int, str]" = {}


def claim_uvc_address(owner_id: int, address: str) -> None:
    # Record that a camera object has resolved and intends to open address
    with _claimed_lock:
        _claimed[owner_id] = address


def release_uvc_claim(owner_id: int) -> None:
    # Release a previously claimed device address
    with _claimed_lock:
        _claimed.pop(owner_id, None)


# How long (seconds) to reuse a camera list before re-enumerating
_UVC_LIST_CACHE_TTL = 10.0
# Prevents two threads from running _list_uvc_cameras_uncached() simultaneously
_uvc_enumerate_lock = threading.Lock()


def _list_uvc_cameras_uncached() -> "list[dict]":
    metadata = _platform_metadata()
    if metadata:
        return [
            {
                "index": idx,
                "name": name or f"Camera {idx}",
                "address": address or f"index:{idx}",
            }
            for idx, name, address in metadata
        ]
    indices = _probe_cv2_indices()
    return [{"index": idx, "name": f"Camera {idx}", "address": f"index:{idx}"} for idx in indices]


def list_uvc_cameras() -> "list[dict]":
    # Returns
    global _uvc_list_cache, _uvc_list_cache_time
    now = time.monotonic()
    with _uvc_list_cache_lock:
        if _uvc_list_cache is not None and (now - _uvc_list_cache_time) < _UVC_LIST_CACHE_TTL:
            return list(_uvc_list_cache)
    # Serialize enumerations: only one thread runs _list_uvc_cameras_uncached() at a time
    with _uvc_enumerate_lock:
        now = time.monotonic()
        with _uvc_list_cache_lock:
            if _uvc_list_cache is not None and (now - _uvc_list_cache_time) < _UVC_LIST_CACHE_TTL:
                return list(_uvc_list_cache)
        result = _list_uvc_cameras_uncached()
        with _uvc_list_cache_lock:
            _uvc_list_cache = result
            _uvc_list_cache_time = time.monotonic()
        return result


def uvc_source_present(source) -> bool:
    # True when the opened UVC source (cv2 index or /dev path) is connected now
    if isinstance(source, str):
        return os.path.exists(source)
    with _uvc_enumerate_lock:
        return any(idx == source for idx, _name, _address in _platform_metadata())


def invalidate_uvc_camera_cache(force: bool = False) -> None:
    # Force the next list_uvc_cameras() call to re-enumerate devices
    global _uvc_list_cache, _uvc_list_cache_last_invalidated
    now = time.monotonic()
    with _uvc_list_cache_lock:
        if not force and now - _uvc_list_cache_last_invalidated < _UVC_LIST_CACHE_TTL:
            return
        _uvc_list_cache = None
        _uvc_list_cache_last_invalidated = now


# ETVR firmware advertises itself on the LAN via mDNS as ETVR-Left.local / ETVR-Right.local
_ETVR_MDNS_HOSTS = ("ETVR-Left.local", "ETVR-Right.local")
_ETVR_MDNS_LOOKUP_TIMEOUT_S = 5.0


def _resolve_mdns_host(host: str) -> bool:
    # Returns True if host currently resolves (i.e. the device is advertising on the LAN)
    try:
        socket.gethostbyname(host)
        return True
    except (socket.gaierror, OSError):
        return False


def discover_etvr_mdns_sources(
    hosts: Iterable[str] = _ETVR_MDNS_HOSTS,
    timeout_s: float = _ETVR_MDNS_LOOKUP_TIMEOUT_S,
) -> list[str]:
    # Return HTTP capture-source URLs for ETVR trackers currently reachable on the LAN via mDNS
    hosts = list(hosts)
    found: dict[str, bool] = {}

    def _worker(h: str) -> None:
        found[h] = _resolve_mdns_host(h)

    threads = [threading.Thread(target=_worker, args=(h,), daemon=True) for h in hosts]
    for t in threads:
        t.start()
    deadline = time.monotonic() + timeout_s
    for t in threads:
        t.join(max(0.0, deadline - time.monotonic()))
    # Build URLs in the original host order so left/right stay deterministic
    return [f"http://{h}/" for h in hosts if found.get(h)]


# ETVR firmware streams MJPEG over USB-serial at 3 Mbaud on Windows/Linux and 115200 on macOS
_SERIAL_BAUD_DEFAULT = 3_000_000
_SERIAL_BAUD_DARWIN = 115_200
# Total wall-clock budget per port
_SERIAL_PROBE_TIMEOUT_S = 4.0
# Cap concurrent probes so we don't open dozens of ports at once on machines with many virtual COM ports
_SERIAL_PROBE_WORKERS = 4
# Marker that identifies a JPEG payload: same SOI that camera.py looks for in the live stream
_JPEG_SOI = b"\xff\xd8\xff"


def _looks_like_usable_serial(port_info) -> bool:
    # Filter out ports we should not probe
    name = (port_info.device or "").lower()
    if "bluetooth" in name or "debug-console" in name:
        return False
    # Trust USB-VID ports unconditionally; serial-over-USB is what ETVR uses
    if getattr(port_info, "vid", None):
        return True
    # No VID + non-Bluetooth → still try it
    return True


def _probe_serial_for_jpeg(device: str, baud: int, timeout_s: float) -> bool:
    # Open device at baud and look for a JPEG SOI within timeout_s
    try:
        import serial  # local import keeps camera_enum importable without pyserial in unrelated tools
    except ImportError:
        return False

    conn = None
    try:
        # exclusive=True: Windows ports are exclusive anyway
        conn = serial.Serial(
            port=device,
            baudrate=baud,
            xonxoff=False,
            dsrdtr=False,
            rtscts=False,
            timeout=0.15,
            exclusive=True,
        )
        # Discard any bytes already in the OS buffer so the SOI search starts clean
        conn.reset_input_buffer()
    except (serial.SerialException, OSError, ValueError):
        return False

    try:
        buf = b""
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                chunk = conn.read(1024)
            except (serial.SerialException, OSError):
                return False
            if chunk:
                buf += chunk
                if _JPEG_SOI in buf:
                    return True
                # Cap the scanning buffer so a port spewing noise can't balloon memory
                if len(buf) > 8192:
                    buf = buf[-2048:]
        return False
    finally:
        try:
            if conn is not None:
                conn.close()
        except (Exception,):  # noqa: BLE001 - close failure during scan is irrelevant
            pass


def serial_port_key(device) -> str:
    # Comparable identity for a serial port path
    device = str(device or "").strip()
    if not device:
        return ""
    if sys.platform.startswith("win"):
        return device.upper()
    try:
        return os.path.realpath(device)
    except (OSError, ValueError):
        return device


def discover_etvr_serial_cameras(
    timeout_s: float = _SERIAL_PROBE_TIMEOUT_S,
    skip_devices: "Iterable[object]" = (),
) -> list[tuple[str, str]]:
    # Return [, ...] for COM/tty ports currently streaming ETVR-style MJPEG
    try:
        from serial.tools import list_ports
    except ImportError:
        return []

    baud = _SERIAL_BAUD_DARWIN if sys.platform == "darwin" else _SERIAL_BAUD_DEFAULT
    skip = {serial_port_key(d) for d in skip_devices if isinstance(d, str) and d.strip()}
    candidates = [
        p for p in list_ports.comports() if _looks_like_usable_serial(p) and serial_port_key(p.device) not in skip
    ]
    if not candidates:
        return []

    results: list[tuple[str, str]] = []
    with ThreadPoolExecutor(max_workers=min(_SERIAL_PROBE_WORKERS, len(candidates))) as pool:
        futures = {pool.submit(_probe_serial_for_jpeg, p.device, baud, timeout_s): p for p in candidates}
        for fut in as_completed(futures):
            port = futures[fut]
            try:
                ok = fut.result()
            except Exception as e:  # noqa: BLE001 - defensive; a hung probe shouldn't sink the scan
                logger.debug("Serial probe %s raised: %s", port.device, e)
                ok = False
            if ok:
                # Friendly label: prefer the OS-supplied description
                desc = (port.description or "").strip()
                if desc and desc.lower() != port.device.lower() and desc != "n/a":
                    label = f"{desc} ({port.device})"
                else:
                    label = port.device
                results.append((label, port.device))

    # Stable ordering so the dropdown doesn't reshuffle between scans
    results.sort(key=lambda lv: lv[1])
    return results


def resolve_uvc_address_to_index(
    name: str,
    address: str,
    cameras: "Iterable[dict] | None" = None,
    owner_id: "int | None" = None,
) -> "tuple[int, str] | None":
    # Find the current cv2 index for a previously-saved (name, address) pair
    cams = list(cameras) if cameras is not None else list_uvc_cameras()
    if address:
        # index:N fallback addresses encode the index directly; trust them only if that index is still present
        if address.startswith("index:"):
            try:
                target = int(address.split(":", 1)[1])
            except ValueError:
                target = None
            if target is not None and any(c["index"] == target for c in cams):
                return target, address
        for c in cams:
            if c["address"] == address:
                return c["index"], c["address"]
    if name:
        matches = [c for c in cams if c["name"] == name]
        if matches:
            # Exclude devices already claimed by sibling camera objects
            others: set = set()
            if owner_id is not None:
                with _claimed_lock:
                    others = {addr for oid, addr in _claimed.items() if oid != owner_id}
            unclaimed = [c for c in matches if c["address"] not in others]
            if len(unclaimed) == 1:
                if unclaimed[0]["address"] != address:
                    logger.info(
                        "UVC '%s': stored address '%s' not present; auto-routing to unclaimed camera '%s'.",
                        name,
                        address,
                        unclaimed[0]["address"],
                    )
                return unclaimed[0]["index"], unclaimed[0]["address"]
            if len(unclaimed) == 0:
                logger.debug(
                    "UVC name fallback skipped for '%s': the only present match is "
                    "claimed by another camera; not stealing it.",
                    name,
                )
            else:
                # Multiple unclaimed cameras share this name; a name-only match would pick the wrong device
                logger.debug(
                    "UVC name fallback skipped for '%s': %d unclaimed cameras share "
                    "that name; re-select from the dropdown to re-assign by address.",
                    name,
                    len(unclaimed),
                )
    logger.debug(
        "UVC resolve failed for '%s'@'%s'; enumerated: %s",
        name,
        address,
        [(c["name"], c["address"]) for c in cams],
    )
    return None

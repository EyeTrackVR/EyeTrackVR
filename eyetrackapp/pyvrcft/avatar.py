"""Avatar parameter resolution.

Two paths, same as VRCFT:
  A) VRChat's OSCQuery HTTP endpoint  (GET /avatar) is live and preferred.
  B) VRChat's avatar config JSON on disk is the fallback and uses the avatar id
     from the /avatar/change OSC message.

Both produce a list of AvatarParameter(name, address, py_type).
"""

from __future__ import annotations

import json
import os
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path


@dataclass(frozen=True)
class AvatarParameter:
    name: str  # last path segment, e.g. "JawOpen4"
    address: str  # full OSC address, e.g. "/avatar/parameters/FT/v2/JawOpen4"
    type: type  # float | int | bool | str


@dataclass
class AvatarInfo:
    id: str = ""
    name: str = ""
    parameters: list = field(default_factory=list)
    # VRChat's /avatar/avatarfullfacetracking: the avatar accepts native
    # /tracking/face/v1 input. None = not reported (disk config, older VRChat).
    full_face_tracking: bool | None = None


_JSON_TYPE_MAP = {"Float": float, "Int": int, "Bool": bool, "String": str}
_UNSAFE_ID_CHARS = frozenset("/\\*?[]\0")
_OSC_TAG_MAP = {"f": float, "d": float, "i": int, "h": int, "T": bool, "F": bool, "s": str}


def vrchat_osc_directories():
    """Candidate VRChat OSC config directories for this platform."""
    dirs = []
    home = Path.home()
    if os.name == "nt":
        dirs.append(home / "AppData" / "LocalLow" / "VRChat" / "VRChat" / "OSC")
    else:
        # Steam/Proton (appid 438100) prefix, default library location
        dirs.append(
            home
            / ".steam/steam/steamapps/compatdata/438100/pfx/drive_c/users/steamuser"
            / "AppData/LocalLow/VRChat/VRChat/OSC"
        )
        dirs.append(
            home
            / ".local/share/Steam/steamapps/compatdata/438100/pfx/drive_c/users/steamuser"
            / "AppData/LocalLow/VRChat/VRChat/OSC"
        )
    return [d for d in dirs if d.is_dir()]


def load_avatar_config(avatar_id: str) -> AvatarInfo | None:
    """Find and parse <osc dir>/<user>/Avatars/<avatar_id>.json.

    Only parameters with an "input" block are addressable (same filter VRCFT
    applies). VRChat writes these files as UTF-8 with a BOM.
    """
    if not _is_safe_avatar_id(avatar_id):
        return None
    for osc_dir in vrchat_osc_directories():
        for config_path in osc_dir.glob(f"usr_*/Avatars/{avatar_id}.json"):
            try:
                with open(config_path, encoding="utf-8-sig") as f:
                    config = json.load(f)
            except (OSError, json.JSONDecodeError):
                continue
            if not isinstance(config, dict) or config.get("id") != avatar_id:
                continue
            params = []
            entries = config.get("parameters")
            for p in entries if isinstance(entries, list) else ():
                inp = p.get("input") if isinstance(p, dict) else None
                if not isinstance(inp, dict):
                    continue
                py_type = _JSON_TYPE_MAP.get(inp.get("type"))
                if py_type is None:
                    continue
                address = inp.get("address", "")
                if not _utf8_address(address):
                    continue
                params.append(AvatarParameter(name=address.rsplit("/", 1)[-1], address=address, type=py_type))
            return AvatarInfo(id=avatar_id, name=config.get("name", ""), parameters=params)
    return None


def _utf8_address(address) -> bool:
    if not isinstance(address, str):
        return False
    try:
        address.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return True


def _is_safe_avatar_id(avatar_id) -> bool:
    return (
        isinstance(avatar_id, str)
        and bool(avatar_id)
        and ".." not in avatar_id
        and not _UNSAFE_ID_CHARS.intersection(avatar_id)
    )


def _child(node, key: str) -> dict:
    value = node.get(key) if isinstance(node, dict) else None
    return value if isinstance(value, dict) else {}


def load_avatar_name(avatar_id: str) -> str:
    """Best-effort human-readable avatar name from the disk config
    (OSCQuery's tree does not expose it. VRCFT performs the same lookup)."""
    info = load_avatar_config(avatar_id)
    return info.name if info else ""


# VRChat's OSCQuery server listens on this machine's loopback. urllib.request.urlopen
# would hand the request to a proxy from the environment or the system settings
# (HTTP_PROXY, Windows' proxy server: its "local addresses" exception does not
# cover 127.0.0.1), and a proxy on another machine cannot reach it: the avatar
# then never resolves and only native eye tracking is sent. Always connect directly.
_direct_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _get_avatar_tree(host: str, port: int, timeout: float):
    """The parsed JSON of GET /avatar. Raises OSError / ValueError."""
    with _direct_opener.open(f"http://{host}:{port}/avatar", timeout=timeout) as resp:
        return json.load(resp)


def fetch_avatar_oscquery(host: str, port: int, timeout: float = 3.0) -> AvatarInfo | None:
    """GET /avatar from VRChat's OSCQuery server and flatten the tree."""
    try:
        tree = _get_avatar_tree(host, port, timeout)
    except (OSError, ValueError):
        return None

    info = AvatarInfo()
    contents = _child(tree, "CONTENTS")
    values = _child(contents, "change").get("VALUE")
    if isinstance(values, list) and values and isinstance(values[0], str):
        info.id = values[0]
        info.name = load_avatar_name(info.id)

    full_face = _child(contents, "avatarfullfacetracking").get("VALUE")
    if isinstance(full_face, list) and full_face and isinstance(full_face[0], bool):
        info.full_face_tracking = full_face[0]

    params_node = _child(contents, "parameters")
    if params_node:
        _walk_oscquery_node(params_node, info.parameters)
    return info


def fetch_avatar_id_oscquery(host: str, port: int, timeout: float = 1.0) -> str | None:
    """Just the current avatar id from GET /avatar (the same tree
    fetch_avatar_oscquery reads, without walking the parameters or reading
    the disk config for a name).

    Returns the id, "" when VRChat reports none, or None when the server did
    not answer."""
    try:
        tree = _get_avatar_tree(host, port, timeout)
    except (OSError, ValueError):
        return None
    values = _child(_child(tree, "CONTENTS"), "change").get("VALUE")
    if isinstance(values, list) and values and isinstance(values[0], str):
        return values[0]
    return ""


def _walk_oscquery_node(node: dict, out: list) -> None:
    if not isinstance(node, dict):
        return
    contents = node.get("CONTENTS")
    if isinstance(contents, dict) and contents:
        for child in contents.values():
            _walk_oscquery_node(child, out)
        return
    address = node.get("FULL_PATH")
    tag = node.get("TYPE")
    py_type = _OSC_TAG_MAP.get(tag[:1]) if isinstance(tag, str) else None
    if _utf8_address(address) and address and py_type:
        out.append(AvatarParameter(name=address.rsplit("/", 1)[-1], address=address, type=py_type))

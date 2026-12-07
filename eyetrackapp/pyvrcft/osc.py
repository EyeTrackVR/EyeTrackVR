"""Minimal OSC 1.0 codec (messages + bundles), stdlib only.

Supports the types VRChat/VRCFT actually use on the wire:
float ('f'), int ('i'), string ('s'), bool ('T'/'F'), blob ('b').
"""

from __future__ import annotations

import struct

BUNDLE_HEADER = b"#bundle\x00"
IMMEDIATELY = struct.pack(">Q", 1)  # OSC time tag "immediately"


def _pad4(data: bytes) -> bytes:
    return data + b"\x00" * (-len(data) % 4)


def _osc_string(s: str) -> bytes:
    return _pad4(s.encode("utf-8") + b"\x00")


def encode_message(address: str, args, encoded_address: bytes | None = None) -> bytes:
    """Encode one OSC message. `args` is a list/tuple of values."""
    tags = [","]
    payload = []
    for arg in args:
        if isinstance(arg, bool):  # must precede int check
            tags.append("T" if arg else "F")
        elif isinstance(arg, float):
            tags.append("f")
            payload.append(struct.pack(">f", arg))
        elif isinstance(arg, int):
            tags.append("i")
            payload.append(struct.pack(">i", arg))
        elif isinstance(arg, str):
            tags.append("s")
            payload.append(_osc_string(arg))
        elif isinstance(arg, (bytes, bytearray)):
            # VRChat's /tracking/face/v1 payload: int32 size, data, pad to 4.
            tags.append("b")
            payload.append(struct.pack(">i", len(arg)) + _pad4(bytes(arg)))
        else:
            raise TypeError(f"unsupported OSC arg type: {type(arg)!r}")
    head = encoded_address if encoded_address is not None else _osc_string(address)
    return b"".join((head, _osc_string("".join(tags)), *payload))


def encode_bundle(encoded_messages) -> bytes:
    """Wrap already-encoded messages in a #bundle with the 'immediately' tag."""
    parts = [BUNDLE_HEADER, IMMEDIATELY]
    for msg in encoded_messages:
        parts.append(struct.pack(">i", len(msg)))
        parts.append(msg)
    return b"".join(parts)


def pack_bundles(encoded_messages, max_size: int = 4096):
    """Pack messages into as few bundles as possible, each <= max_size bytes.

    Mirrors VRCFT's fti_osc.create_osc_bundle loop (4096-byte send buffer).
    """
    bundles = []
    current: list[bytes] = []
    size = len(BUNDLE_HEADER) + len(IMMEDIATELY)
    for msg in encoded_messages:
        need = 4 + len(msg)
        if current and size + need > max_size:
            bundles.append(encode_bundle(current))
            current = []
            size = len(BUNDLE_HEADER) + len(IMMEDIATELY)
        current.append(msg)
        size += need
    if current:
        bundles.append(encode_bundle(current))
    return bundles


def _read_string(data: bytes, offset: int):
    end = data.index(b"\x00", offset)
    s = data[offset:end].decode("utf-8", errors="replace")
    end += 1
    end += -(end) % 4
    return s, end


def parse(data: bytes):
    """Parse an OSC packet into a list of (address, [args]) tuples.

    Handles messages and (nested) bundles; unknown arg types abort that
    message's remaining args but keep what was parsed. Never raises on
    malformed input and always terminates.
    """
    out = []
    try:
        _parse_into(data, out)
    except (struct.error, ValueError, IndexError, RecursionError):
        pass  # malformed packet: keep whatever parsed cleanly
    return out


def _parse_into(data: bytes, out: list) -> None:
    if data.startswith(BUNDLE_HEADER):
        offset = len(BUNDLE_HEADER) + 8  # skip time tag
        while offset + 4 <= len(data):
            (size,) = struct.unpack_from(">i", data, offset)
            offset += 4
            # A non-positive size would never advance (negative even rewinds),
            # spinning the receive thread forever; an oversized one is truncated.
            # Either way the rest of the bundle is garbage, so stop here.
            if size <= 0 or offset + size > len(data):
                return
            _parse_into(data[offset : offset + size], out)
            offset += size
        return

    try:
        address, offset = _read_string(data, 0)
        if not address.startswith("/"):
            return
        tags, offset = _read_string(data, offset)
    except (ValueError, IndexError):
        return

    args = []
    for tag in tags.lstrip(","):
        try:
            if tag == "f":
                (v,) = struct.unpack_from(">f", data, offset)
                offset += 4
            elif tag == "i":
                (v,) = struct.unpack_from(">i", data, offset)
                offset += 4
            elif tag == "s":
                v, offset = _read_string(data, offset)
            elif tag == "b":
                (size,) = struct.unpack_from(">i", data, offset)
                offset += 4
                if size < 0 or offset + size > len(data):
                    break
                v = data[offset : offset + size]
                offset += size + (-size % 4)
            elif tag == "T":
                v = True
            elif tag == "F":
                v = False
            elif tag == "d":
                (v,) = struct.unpack_from(">d", data, offset)
                offset += 8
            else:
                break  # unknown tag; can't know its size
        except (struct.error, ValueError, IndexError):
            break
        args.append(v)
    out.append((address, args))

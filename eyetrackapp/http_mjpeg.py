"""Plain MJPEG-over-HTTP reader, used when FFmpeg cannot read a camera address.

FFmpeg's multipart demuxer needs well-formed part headers. Browsers show streams
without them, so a working address could still fail here. This reader only looks
for JPEG pictures in the reply. It also says why an address does not work, which
cv2.VideoCapture never does.
"""

import http.client
import socket
import time
import urllib.error
import urllib.parse
import urllib.request

import cv2
import numpy as np

_CONNECT_TIMEOUT_S = 3.0
# Whole wait for the first picture, and the longest silence between two of them.
_FRAME_TIMEOUT_S = 5.0
_MAX_BUFFER_BYTES = 4 * 1024 * 1024
_SOI = b"\xff\xd8\xff"
_EOI = b"\xff\xd9"

# Camera addresses are on this PC or the local network: never through a system proxy.
_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


class MjpegHttpCapture:
    """The part of cv2.VideoCapture's interface that Camera uses."""

    def __init__(self, response):
        self._response = response
        self._buffer = bytearray()
        self._image = None

    def isOpened(self) -> bool:
        return self._response is not None

    def release(self) -> None:
        response, self._response = self._response, None
        if response is not None:
            response.close()

    def get(self, _prop) -> float:
        return 0.0

    def set(self, _prop, _value) -> bool:
        return False

    def wait_first_picture(self) -> bool:
        """Read until one picture decodes; read() then returns it."""
        self._image = self._next_image()
        return self._image is not None

    def read(self):
        image, self._image = self._image, None
        if image is None:
            image = self._next_image()
        return image is not None, image

    def _next_image(self):
        deadline = time.monotonic() + _FRAME_TIMEOUT_S
        while self._response is not None and time.monotonic() < deadline:
            jpeg = self._take_newest_jpeg()
            if jpeg is not None:
                image = cv2.imdecode(np.frombuffer(jpeg, dtype=np.uint8), cv2.IMREAD_COLOR)
                if image is not None:
                    return image
                continue
            try:
                data = self._response.read1(65536)
            except (OSError, http.client.HTTPException, ValueError):
                return None
            if not data:
                return None
            self._buffer += data
            if len(self._buffer) > _MAX_BUFFER_BYTES:
                self._buffer.clear()
        return None

    def _take_newest_jpeg(self) -> bytes | None:
        """The last complete picture received; older ones are dropped, not queued."""
        end = self._buffer.rfind(_EOI)
        start = self._buffer.rfind(_SOI, 0, end) if end > 0 else -1
        if start < 0:
            return None
        jpeg = bytes(self._buffer[start : end + 2])
        del self._buffer[: end + 2]
        return jpeg


def _connect_problem(exc, url: str) -> str:
    if isinstance(exc, ConnectionRefusedError):
        parts = urllib.parse.urlsplit(url)
        port = parts.port or (443 if parts.scheme == "https" else 80)
        return f"nothing is listening on port {port} (connection refused)"
    if isinstance(exc, TimeoutError):
        return "no answer (timed out)"
    if isinstance(exc, socket.gaierror):
        return "the host name was not found"
    return str(exc) or type(exc).__name__


def open_mjpeg(url: str) -> "tuple[MjpegHttpCapture | None, str]":
    """Open ``url`` and wait for its first picture. Returns (capture, "") when it
    delivers pictures, else (None, why not)."""
    url = url.strip()
    try:
        response = _opener.open(url, timeout=_CONNECT_TIMEOUT_S)
    except urllib.error.HTTPError as exc:
        exc.close()
        return None, f"the server answered HTTP {exc.code}"
    except urllib.error.URLError as exc:
        return None, _connect_problem(exc.reason, url)
    except (OSError, http.client.HTTPException, ValueError) as exc:
        return None, _connect_problem(exc, url)
    capture = MjpegHttpCapture(response)
    if capture.wait_first_picture():
        return capture, ""
    content_type = response.headers.get("Content-Type") or "no content type"
    capture.release()
    return None, f"the server answered, but sent no pictures ({content_type})"

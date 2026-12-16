"""HTTP cameras against a real local server: which streams open through FFmpeg as
before, which need the plain reader (http_mjpeg), and the reason logged when
nothing works. Includes a PSVR2-sized picture with both eyes on one connection."""

import logging
import queue
import socket
import threading
import time
import types

import cv2
import numpy as np
import pytest

import camera
import http_mjpeg
from camera import Camera, CameraState
from config import http_source_url
from utils.img_utils import eye_frame


def _eyes_jpeg():
    """Both eyes side by side, 400x200 like the PSVR2: left dark, right bright."""
    frame = np.full((200, 400, 3), 40, np.uint8)
    frame[:, 200:] = 210
    return cv2.imencode(".jpg", frame)[1].tobytes()


JPEG = _eyes_jpeg()
MULTIPART = "multipart/x-mixed-replace; boundary=frame"


class _Server:
    def __init__(self, content_type=MULTIPART, part_headers=True, status="200 OK", body=None):
        self.content_type, self.part_headers = content_type, part_headers
        self.status, self.body = status, body
        self.connections, self.agents = 0, []
        self._stop = threading.Event()
        self._socket = socket.create_server(("127.0.0.1", 0))
        self.url = f"http://127.0.0.1:{self._socket.getsockname()[1]}/"
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                client, _ = self._socket.accept()
            except OSError:
                return
            self.connections += 1
            threading.Thread(target=self._serve, args=(client,), daemon=True).start()

    def _serve(self, client):
        with client:
            try:
                self.agents.append("Lavf" if b"Lavf" in client.recv(4096) else "plain")
                client.sendall(f"HTTP/1.1 {self.status}\r\nContent-Type: {self.content_type}\r\n\r\n".encode())
                if self.body is not None:
                    client.sendall(self.body)
                    return
                headers = f"Content-Type: image/jpeg\r\nContent-Length: {len(JPEG)}\r\n" if self.part_headers else ""
                while not self._stop.is_set():
                    client.sendall(f"--frame\r\n{headers}\r\n".encode() + JPEG + b"\r\n")
                    time.sleep(0.01)
            except OSError:
                pass

    def close(self):
        self._stop.set()
        self._socket.close()


@pytest.fixture
def serve():
    servers = []

    def start(**kwargs):
        servers.append(_Server(**kwargs))
        return servers[-1]

    yield start
    for server in servers:
        server.close()


def _closed_port_url():
    with socket.create_server(("127.0.0.1", 0)) as sock:
        return f"http://127.0.0.1:{sock.getsockname()[1]}/"


def _run_camera(url, frames=3, extra=None, timeout=20.0):
    """Run a real capture thread until it delivered ``frames`` frames."""
    out = queue.Queue(maxsize=20)
    cam = Camera(
        types.SimpleNamespace(capture_source=url),
        types.SimpleNamespace(),
        0,
        threading.Event(),
        threading.Event(),
        queue.Queue(),
        out,
    )
    if extra is not None:
        cam.set_extra_output_queues([extra])
    thread = threading.Thread(target=cam.run, daemon=True)
    thread.start()
    got = []
    try:
        deadline = time.monotonic() + timeout
        while len(got) < frames and time.monotonic() < deadline:
            try:
                got.append(out.get(timeout=0.1)[0])
            except queue.Empty:
                pass
        status = cam.camera_status
    finally:
        cam.cancellation_event.set()
        thread.join(15)
    assert not thread.is_alive()
    return got, status


def test_a_normal_stream_still_uses_ffmpeg_on_one_connection(serve):
    server = serve()

    frames, status = _run_camera(server.url)

    assert len(frames) == 3 and status == CameraState.CONNECTED
    assert server.agents == ["Lavf"]


def test_a_stream_without_part_headers_opens_with_the_plain_reader(serve, caplog):
    caplog.set_level(logging.INFO)
    server = serve(part_headers=False)

    frames, status = _run_camera(server.url)

    assert len(frames) == 3 and status == CameraState.CONNECTED
    assert server.agents == ["Lavf", "Lavf", "plain"]
    assert "using the plain MJPEG reader" in caplog.text


def test_one_stream_feeds_both_eyes_over_one_connection(serve):
    server = serve()
    right_queue = queue.Queue(maxsize=20)

    frames, _status = _run_camera(server.url, extra=right_queue)

    assert server.connections == 1
    right = eye_frame(right_queue.get_nowait()[0], "bigscreen", False, 0)
    left = eye_frame(frames[0], "bigscreen", True, 0)
    assert left.shape == right.shape == (200, 200, 3)
    assert left.mean() < 60 and right.mean() > 190
    # ETVR mode gives each eye the whole picture; the crop boxes pick the eyes.
    assert eye_frame(frames[0], "etvr", True, 0).shape == (200, 400, 3)


def test_the_plain_reader_returns_the_newest_picture():
    newest = cv2.imencode(".jpg", np.full((8, 8, 3), 200, np.uint8))[1].tobytes()
    capture = http_mjpeg.MjpegHttpCapture(types.SimpleNamespace(close=lambda: None))
    capture._buffer += JPEG + b"--frame\r\n" + newest + b"--frame\r\n" + JPEG[:50]

    ok, image = capture.read()

    assert ok and image.shape == (8, 8, 3)
    assert capture._buffer == b"--frame\r\n" + JPEG[:50]


@pytest.mark.parametrize(
    "kwargs, reason",
    [
        ({"status": "404 Not Found", "body": b""}, "the server answered HTTP 404"),
        ({"content_type": "text/html", "body": b"<html></html>"}, "sent no pictures (text/html)"),
    ],
)
def test_a_server_without_a_stream_gives_the_reason(serve, kwargs, reason):
    capture, problem = http_mjpeg.open_mjpeg(serve(**kwargs).url)

    assert capture is None
    assert reason in problem


def test_an_address_nothing_listens_on_says_so():
    url = _closed_port_url()

    capture, problem = http_mjpeg.open_mjpeg(url)

    assert capture is None
    assert problem == f"nothing is listening on port {url.rsplit(':', 1)[1][:-1]} (connection refused)"


def test_the_reason_is_logged_without_a_check_on_every_retry(monkeypatch, caplog):
    checks = []
    monkeypatch.setattr(camera, "open_mjpeg", lambda url: (checks.append(url), (None, "no answer (timed out)"))[1])
    cam = Camera.__new__(Camera)
    cam.serial_connection = cam.cv2_camera = cam._claimed_uvc_address = None
    cam.cancellation_event = threading.Event()
    cam._http_failures = 0

    assert not any(cam._try_http_fallback("http://etvr.local/") for _ in range(14))

    assert len(checks) == 3  # failures 2, 8 and 14
    assert "Could not open http://etvr.local/: no answer (timed out)" in caplog.text


@pytest.mark.parametrize(
    "typed, url",
    [
        ("192.168.1.5", "http://192.168.1.5/"),
        ("etvr-left.local", "http://etvr-left.local/"),
        ("192.168.1.5:8080", "http://192.168.1.5:8080/"),
        ("192.168.1.5/", "http://192.168.1.5/"),
        ("192.168.1.5:8080/stream", "http://192.168.1.5:8080/stream"),
    ],
)
def test_typed_addresses_become_the_url_a_browser_would_open(typed, url):
    assert http_source_url(typed) == url

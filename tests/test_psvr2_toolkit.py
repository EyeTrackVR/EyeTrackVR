# The PSVR2 Toolkit camera source

import logging
import mmap
import queue
import struct
import sys
import threading
import time
import types
import uuid

import numpy as np
import pytest

import camera
import psvr2_toolkit as pt
from camera import Camera, CameraState
from config import EyeTrackConfig
from contributions.bundles import redact
from tests.osc_helpers import collect_stray_garbage
from utils.img_utils import eye_frame


def picture(left=40, right=200):
    # Both eyes: each half a flat grey, with a bright line along the top
    image = np.empty((pt.HEIGHT, pt.WIDTH), np.uint8)
    image[:, : pt.WIDTH // 2], image[:, pt.WIDTH // 2 :] = left, right
    image[:5] = 255
    return image


class FakeToolkit:
    # The driver's side: the memory it makes and how it writes to it

    def __init__(self, size=pt.IMAGES_END + 0x2000):
        self.buffer = bytearray(size)
        self.error = None
        self.opened = self.closed = 0

    # What Psvr2Reader uses in place of SharedMemory
    def open(self):
        if self.error:
            raise self.error
        self.opened += 1
        return types.SimpleNamespace(size=len(self.buffer), read=self.read, close=self._close)

    def read(self, offset, count):
        assert 0 <= offset and offset + count <= len(self.buffer)
        return bytes(self.buffer[offset : offset + count])

    def _close(self):
        self.closed += 1

    def add(self, offset, n=1):
        value = (struct.unpack_from("<I", self.buffer, offset)[0] + n) % 2**32
        struct.pack_into("<I", self.buffer, offset, value)

    def gaze(self):
        self.add(pt.GAZE_COUNTER)

    def write(self, image=None, magic=b"VI", kind=pt.EYE_PICTURE_TYPE, total=pt.PICTURE_BYTES):
        count = struct.unpack_from("<I", self.buffer, pt.IMAGE_COUNTER)[0]
        at = pt.IMAGES + count % pt.SLOTS * pt.SLOT_BYTES
        self.buffer[at : at + pt.HEADER.size] = pt.HEADER.pack(magic, 1, total, 0, 0, kind)
        pixels = (picture() if image is None else image).tobytes()
        self.buffer[at + pt.HEADER_BYTES : at + pt.HEADER_BYTES + len(pixels)] = pixels
        self.add(pt.IMAGE_COUNTER)


@pytest.fixture(autouse=True)
def quick(monkeypatch):
    monkeypatch.setattr(pt, "_RETRY_S", 0.01)
    monkeypatch.setattr(pt, "_QUIET_S", 0.05)
    monkeypatch.setattr(pt, "supported", lambda: True)  # the same tests on every system


@pytest.fixture
def toolkit():
    return FakeToolkit()


def reader_for(toolkit, installed=True):
    return pt.Psvr2Reader(toolkit.open, lambda: installed, lambda: True)


NEVER = threading.Event()


def attached(toolkit):
    reader = reader_for(toolkit)
    assert reader.read(0.0, NEVER) is None
    return reader


# -- Reading pictures --


def test_a_picture_is_split_into_the_left_and_right_eye(toolkit):
    reader = attached(toolkit)
    before = time.perf_counter()
    toolkit.write()
    image, taken_at = reader.read(0.5, NEVER)
    assert before <= taken_at <= time.perf_counter()
    assert np.array_equal(image, picture())  # as the headset sent it: no turn, flip or brightness change
    left, right = (eye_frame(image, "bigscreen", side, 0) for side in (True, False))
    assert left.shape == right.shape == (200, 200)
    assert left[100, 100] == 40 and right[100, 100] == 200
    assert reader.problem == ""


def test_the_newest_picture_wins_and_comes_once(toolkit):
    reader = attached(toolkit)
    for shade in range(1, 13):  # more than the ring holds
        toolkit.write(picture(left=shade))
    assert reader.read(0.5, NEVER)[0][100, 0] == 12
    assert reader.read(0.0, NEVER) is None


def test_a_picture_left_by_a_stopped_driver_is_not_used(toolkit):
    toolkit.write()
    assert reader_for(toolkit).read(0.02, NEVER) is None


@pytest.mark.parametrize("count", [0, 1, 2**31 - 1, 2**31, 2**32 - 1])
def test_any_counter_value_stays_inside_the_memory(toolkit, count):
    struct.pack_into("<I", toolkit.buffer, pt.IMAGE_COUNTER, count)
    reader = attached(toolkit)
    toolkit.write()  # FakeToolkit.read checks the bounds
    toolkit.write()
    assert reader.read(0.5, NEVER) is not None


@pytest.mark.parametrize("writes, used", [(6, True), (7, False), (8, False)])
def test_a_picture_overwritten_while_it_was_read_is_dropped(toolkit, writes, used):
    reader = attached(toolkit)
    toolkit.write()
    plain_read = toolkit.read

    def slow_read(offset, count):
        data = plain_read(offset, count)
        if count == pt.PICTURE_BYTES:
            toolkit.add(pt.IMAGE_COUNTER, writes)
        return data

    reader._memory.read = slow_read
    assert (reader._newest() is not None) is used


def test_an_odd_size_in_the_header_is_logged_once_and_never_used(toolkit, caplog):
    reader = attached(toolkit)
    for _ in range(3):
        toolkit.write(total=0xFFFFFFFF)
        assert reader.read(0.5, NEVER)[0].shape == (200, 400)
    assert caplog.text.count("4294967295 bytes") == 1


# -- When it can't work --


def problem_after(reader, seconds=0.2, tick=None):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if tick:
            tick()
        assert reader.read(0.01, NEVER) is None
    return reader.problem


@pytest.mark.parametrize(
    "error, installed, problem",
    [
        (FileNotFoundError(), False, pt.NO_TOOLKIT),
        (FileNotFoundError(), True, pt.NOT_RUNNING),
        (PermissionError(), True, pt.BLOCKED),
        (OSError("odd"), True, pt.NOT_RUNNING),
    ],
)
def test_no_memory_is_explained_once_and_retried(toolkit, caplog, error, installed, problem):
    toolkit.error = error
    reader = reader_for(toolkit, installed)
    assert problem_after(reader) == problem
    assert len(caplog.records) == 1

    toolkit.error = None  # the Toolkit comes up
    reader.read(0.02, NEVER)
    toolkit.write()
    assert reader.read(0.5, NEVER) is not None
    assert reader.problem == ""


def test_memory_of_another_size_is_refused_before_it_is_read():
    toolkit = FakeToolkit(size=pt.IMAGES_END - 1)
    toolkit.read = lambda *_: pytest.fail("read")
    reader = reader_for(toolkit)
    assert problem_after(reader) == pt.INCOMPATIBLE
    assert toolkit.opened == toolkit.closed > 1


@pytest.mark.parametrize("header", [{"magic": b"XX"}, {"kind": 11}])
def test_an_unknown_picture_header_is_an_incompatible_version(toolkit, header):
    reader = attached(toolkit)
    assert problem_after(reader, tick=lambda: toolkit.write(**header)) == pt.INCOMPATIBLE


def test_gaze_without_pictures_points_at_the_jailbreak(toolkit, caplog):
    reader = attached(toolkit)
    assert problem_after(reader, tick=toolkit.gaze) == pt.NO_PICTURES
    assert "not jailbroken" in caplog.text


def test_silence_lets_go_of_the_memory_and_reconnects(toolkit, caplog):
    caplog.set_level(logging.INFO)
    reader = attached(toolkit)
    toolkit.write()
    assert reader.read(0.5, NEVER) is not None
    assert problem_after(reader) == pt.NO_PICTURES
    assert toolkit.closed >= 1 and toolkit.opened - toolkit.closed <= 1
    assert "off or not worn" in caplog.text

    toolkit.buffer[:] = bytes(len(toolkit.buffer))  # SteamVR restarted: counting from 0 again
    deadline = time.monotonic() + 2
    item = None
    while item is None and time.monotonic() < deadline:
        toolkit.write(picture(left=77))
        item = reader.read(0.01, NEVER)
    assert item[0][100, 0] == 77 and reader.problem == ""
    assert caplog.text.count("eye pictures arriving") == 2
    reader.close()
    assert toolkit.opened == toolkit.closed


def test_other_systems_are_told_windows_only(toolkit):
    toolkit.open = lambda: pytest.fail("opened")
    reader = pt.Psvr2Reader(toolkit.open, lambda: False, lambda: False)
    assert problem_after(reader) == pt.NOT_SUPPORTED


def test_a_stop_ends_the_wait_at_once(toolkit):
    toolkit.error = FileNotFoundError()
    reader = reader_for(toolkit)
    stop = threading.Event()
    threading.Timer(0.05, stop.set).start()
    started = time.monotonic()
    assert reader.read(30, stop) is None
    assert time.monotonic() - started < 5


def test_the_toolkits_folder_file(monkeypatch, tmp_path):
    monkeypatch.setenv("TMP", str(tmp_path))
    monkeypatch.setenv("TEMP", str(tmp_path))
    assert not pt.toolkit_installed()
    note = tmp_path / "psvr2tk_capi_path.txt"
    looked_at = []
    monkeypatch.setattr(pt.os.path, "isdir", lambda path: looked_at.append(path) or path == "C:\\Toolkit\\bin")
    for text, found in ((b"C:\\Toolkit\\bin", True), (b"C:\\gone", False), (b"", False), (b"C:\\a\0b", False)):
        note.write_bytes(text)
        assert pt.toolkit_installed() is found
    looked_at.clear()
    note.write_bytes(b"\\\\server\\share")  # looking there would sign in to that server
    assert not pt.toolkit_installed() and looked_at == []


# -- Windows' shared memory itself --

windows = pytest.mark.skipif(sys.platform != "win32", reason="named shared memory")


@windows
def test_real_shared_memory_from_driver_to_picture():
    name = f"etvr-test-{uuid.uuid4().hex}"
    with pytest.raises(FileNotFoundError):
        pt.SharedMemory(name)
    size = pt.IMAGES_END + 0x2000
    toolkit = FakeToolkit(size=1)
    toolkit.buffer = mmap.mmap(-1, size, tagname=name)
    reader = pt.Psvr2Reader(lambda: pt.SharedMemory(name), lambda: True, lambda: True)
    try:
        assert reader.read(0.0, NEVER) is None
        assert size <= reader._memory.size < size + mmap.ALLOCATIONGRANULARITY
        for offset, count in ((-1, 4), (reader._memory.size - 3, 4), (0, -1)):
            with pytest.raises(ValueError):
                reader._memory.read(offset, count)
        for shade in range(1, 11):
            toolkit.write(picture(left=shade))
            assert reader.read(0.5, NEVER)[0][100, 0] == shade
    finally:
        reader.close()
        toolkit.buffer.close()
    # Nothing is held: the name is gone with its owner
    with pytest.raises(FileNotFoundError):
        pt.SharedMemory(name)


@windows
def test_a_small_real_memory_is_refused():
    name = f"etvr-test-{uuid.uuid4().hex}"
    with mmap.mmap(-1, 4096, tagname=name):
        reader = pt.Psvr2Reader(lambda: pt.SharedMemory(name), lambda: True, lambda: True)
        assert reader.read(0.02, NEVER) is None
        assert reader.problem == pt.INCOMPATIBLE and reader._memory is None


# -- The capture thread --


@pytest.fixture
def capture(monkeypatch, toolkit):
    # A running capture thread on psvr2:// that also feeds the other eye's queue
    collect_stray_garbage()
    monkeypatch.setattr(camera, "Psvr2Reader", lambda: reader_for(toolkit))
    cam = Camera(
        types.SimpleNamespace(capture_source=pt.SOURCE),
        types.SimpleNamespace(),
        0,
        threading.Event(),
        threading.Event(),
        queue.Queue(),
        queue.Queue(maxsize=20),
    )
    other_eye = queue.Queue(maxsize=20)
    cam.set_extra_output_queues([other_eye])
    thread = threading.Thread(target=cam.run, daemon=True)
    thread.start()
    yield types.SimpleNamespace(cam=cam, other_eye=other_eye, thread=thread)
    cam.cancellation_event.set()
    thread.join(5)
    assert not thread.is_alive()
    assert cam._psvr2 is None and toolkit.opened == toolkit.closed


def wait_for(check, tick=lambda: None):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        tick()
        if check():
            return True
        time.sleep(0.005)
    return False


def test_one_capture_feeds_both_eyes(capture, toolkit):
    cam = capture.cam
    assert wait_for(lambda: not cam.camera_output_outgoing.empty(), toolkit.write)
    assert cam.camera_status == CameraState.CONNECTED and cam.psvr2_problem == ""
    frames = [q.get(timeout=2) for q in (cam.camera_output_outgoing, capture.other_eye)]
    assert frames[0][1:] == frames[1][1:]  # the same picture, with the same time
    for left, (image, *_), shade in ((True, frames[0], 40), (False, frames[1], 200)):
        eye = eye_frame(image, "bigscreen", left, 0)
        assert eye.shape == (200, 200, 3) and eye[100, 100].tolist() == [shade] * 3


def test_the_capture_thread_recovers_when_steamvr_restarts(capture, toolkit):
    cam = capture.cam
    assert wait_for(lambda: cam.camera_status == CameraState.CONNECTED, toolkit.write)
    toolkit.error = FileNotFoundError()
    assert wait_for(lambda: cam.psvr2_problem == pt.NOT_RUNNING)
    assert wait_for(lambda: cam.camera_status == CameraState.DISCONNECTED)
    assert toolkit.opened == toolkit.closed
    toolkit.error = None
    assert wait_for(lambda: cam.camera_status == CameraState.CONNECTED, toolkit.write)


@pytest.mark.parametrize("source", [None, "", "frame://nowhere"])
def test_another_source_lets_go_of_the_toolkit(capture, toolkit, source):
    cam = capture.cam
    assert wait_for(lambda: cam.camera_status == CameraState.CONNECTED, toolkit.write)
    cam.config.capture_source = source
    assert wait_for(lambda: cam._psvr2 is None)
    assert toolkit.opened == toolkit.closed and cam.psvr2_problem == ""
    cam.config.capture_source = pt.SOURCE
    assert wait_for(lambda: cam.camera_status == CameraState.CONNECTED, toolkit.write)


# -- The source in settings, lists and reports --


def saved(source, mode="bigscreen", variant="PSVR", wizard_done=True):
    config = EyeTrackConfig()
    config.settings.gui_setup_mode = mode
    config.settings.gui_model_variant = variant
    config.settings.gui_setup_wizard_done = wizard_done
    config.left_eye.capture_source = config.right_eye.capture_source = source
    return config


REPLACED = [
    None,
    "",
    "http://127.0.0.1/",
    "http://127.0.0.1",
    "127.0.0.1",
    "http://localhost/",
    "http://ETVR-Left.local/",
    "etvr-right.local",
]
KEPT = [
    0,
    2,
    "0",
    "COM5",
    "uvc:Pimax Eye@usb",
    "http://127.0.0.1:8080/",
    "http://127.0.0.1/stream",
    "http://localhost:81",
    "http://192.168.1.20/",
    "http://127.0.0.11/",
    "http://my-etvr.local/",
    "http://ETVR-Left.local:81/stream",
    "C:/eyes.mp4",
    pt.SOURCE,
]


@pytest.mark.parametrize("source", REPLACED)
def test_a_psvr2_setup_without_a_usable_source_is_fixed(monkeypatch, source):
    saves = []
    monkeypatch.setattr(EyeTrackConfig, "save", lambda self: saves.append(self.left_eye.capture_source))
    config = saved(source)
    assert pt.fix_saved_source(config)
    assert config.left_eye.capture_source == config.right_eye.capture_source == pt.SOURCE
    assert saves == [pt.SOURCE]


@pytest.mark.parametrize("source", KEPT)
def test_a_chosen_source_is_kept(monkeypatch, source):
    monkeypatch.setattr(EyeTrackConfig, "save", lambda self: pytest.fail("saved"))
    config = saved(source)
    assert not pt.fix_saved_source(config)
    assert config.left_eye.capture_source == source


@pytest.mark.parametrize(
    "config",
    [
        saved("http://127.0.0.1/", variant="BSB"),
        saved("http://127.0.0.1/", mode="etvr"),
        saved(None, wizard_done=False),  # the setup wizard fills it in
    ],
    ids=["bigscreen", "etvr", "first run"],
)
def test_other_setups_are_left_alone(config):
    before = config.left_eye.capture_source
    assert not pt.fix_saved_source(config)
    assert config.left_eye.capture_source == before


def test_the_list_entry_is_for_psvr2_mode_on_windows(monkeypatch):
    assert pt.dropdown_sources() == {pt.LABEL: pt.SOURCE}
    assert pt.dropdown_labels(saved(None).settings) == [pt.LABEL]
    assert pt.dropdown_labels(saved(None, variant="BSB").settings) == []
    assert pt.dropdown_labels(saved(None, mode="etvr").settings) == []
    monkeypatch.setattr(pt, "supported", lambda: False)
    assert pt.dropdown_sources() == {} and pt.dropdown_labels(saved(None).settings) == []
    assert not pt.fix_saved_source(saved("http://127.0.0.1/"))


def test_the_source_survives_saving_loading_and_typing():
    config = EyeTrackConfig()
    config.left_eye.update({"capture_source": pt.SOURCE})
    assert config.left_eye.capture_source == pt.SOURCE
    assert EyeTrackConfig(**config.model_dump()).left_eye.capture_source == pt.SOURCE
    assert pt.is_psvr2_source(" PSVR2:// ")
    assert not any(pt.is_psvr2_source(s) for s in KEPT[:-1] + REPLACED)
    assert not camera.is_serial_capture_source(pt.SOURCE) and not camera.is_http_capture_source(pt.SOURCE)


def test_bug_reports_show_the_source_but_no_user_folder():
    line = f"using {pt.SOURCE} from C:\\Users\\Some One\\AppData\\psvr2tk_capi_path.txt"
    assert redact(line) == f"using {pt.SOURCE} from <HOME>\\AppData\\psvr2tk_capi_path.txt"


@pytest.mark.parametrize(
    ("picked", "shared", "expected"),
    [
        (("A", "B"), None, ("A", "B", pt.TWO_CAMERAS)),
        (("A", "A"), None, ("A", "A", "bigscreen")),
        (("A", None), None, ("A", "A", "bigscreen")),
        ((None, "B"), None, ("B", "B", "bigscreen")),
        ((None, None), None, (None, None, "bigscreen")),
        ((0, 1), None, (0, 1, pt.TWO_CAMERAS)),  # UVC index 0 is a real source
        # From one shared camera: a new left source moves both eyes, a new right one makes two cameras
        (("B", "A"), "A", ("B", "B", "bigscreen")),
        (("A", "B"), "A", ("A", "B", pt.TWO_CAMERAS)),
        ((None, "A"), "A", (None, None, "bigscreen")),
        ((1, 0), 0, (1, 1, "bigscreen")),
        # The Toolkit's picture holds both eyes
        ((pt.SOURCE, "B"), None, (pt.SOURCE, pt.SOURCE, "bigscreen")),
        (("A", pt.SOURCE), None, (pt.SOURCE, pt.SOURCE, "bigscreen")),
        (("A", pt.SOURCE), pt.SOURCE, ("A", "A", "bigscreen")),
    ],
)
def test_one_camera_or_two(picked, shared, expected):
    assert pt.camera_layout(*picked, shared) == expected


def test_two_cameras_are_kept_and_not_split():
    config = saved("http://ETVR-Left.local/", mode=pt.TWO_CAMERAS)
    config.right_eye.capture_source = "http://ETVR-Right.local/"
    assert pt.is_psvr2_mode(config.settings)
    assert not pt.wants_autofill(config) and not pt.fix_saved_source(config)
    picture = np.zeros((200, 200, 3), np.uint8)
    assert eye_frame(picture, pt.TWO_CAMERAS, True, 0).shape == picture.shape

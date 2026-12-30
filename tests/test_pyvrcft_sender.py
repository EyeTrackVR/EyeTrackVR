# PyVRCFTSender: EyeTrackVR eye/brow samples -> the embedded pyVRCFT client's tracking frame

from types import SimpleNamespace
from unittest import mock

import pytest

from eye import EyeId
from osc.osc_message import OSCMessage, OSCMessageType
from osc.pyvrcft_sender import PyVRCFTSender, dilation_to_mm, lid_to_unified, receive_port
from pyvrcft import FACE_V1_KEYS, UnifiedTrackingData, VRCFTClient, compute_outputs
from pyvrcft.avatar import AvatarInfo, AvatarParameter
from pyvrcft.expressions import is_eye_param
from tests import EyeInfoMock
from tests.osc_helpers import wire

CLOSED_AMOUNT = "/tracking/eye/EyesClosedAmount"
FACE = "/tracking/face/v1"
V2 = "/avatar/parameters/v2/"
BOTH = SimpleNamespace(eye_display_id=EyeId.BOTH)
NOT_INVERTED = SimpleNamespace(osc_invert_eye_close=False)


def _eye(eye_id, blink, **kw):
    fields = dict(x=0.0, y=0.0, blink=blink, pupil_dilation=0.5, avg_velocity=0.0)
    fields.update(kw)
    return OSCMessage(OSCMessageType.EYE_INFO, data=(eye_id, EyeInfoMock(**fields)))


@pytest.fixture
def sender():
    # A sender whose client is built but not started; force_relevant so every value is visible at its default address
    sender = PyVRCFTSender()
    sender.client = VRCFTClient(use_oscquery=False, force_relevant=True)
    return sender


# ------------------------------------------------------------------ eyelids


@pytest.mark.parametrize(
    "lid, openness, wide",
    [
        (0.0, 0.0, 0.0),
        (0.375, 0.5, 0.0),
        (0.75, 1.0, 0.0),
        (0.85, 1.0, 0.5),
        (0.95, 1.0, 1.0),
        (1.2, 1.0, 1.0),
        (-0.1, 0.0, 0.0),
    ],
)
def test_lid_to_unified(lid, openness, wide):
    assert lid_to_unified(lid) == pytest.approx((openness, wide))


@pytest.mark.parametrize("lid", [0.0, 0.3, 0.75, 0.9])
def test_v2_eyelid_round_trips_below_full_wide(lid):
    # VRCFT's v2/EyeLid = openness*0.75 + wide*0.25 should give back the lid value EyeTrackVR's own v2 mode sends
    openness, wide = lid_to_unified(lid)
    data = UnifiedTrackingData()
    data.eye.left.openness = data.eye.right.openness = openness
    data.shapes["EyeWideLeft"] = data.shapes["EyeWideRight"] = wide
    out, _native = compute_outputs(data)
    expected = lid if lid <= 0.75 else 0.75 + (lid - 0.75) * 0.25 / 0.20
    assert out["v2/EyeLidLeft"] == pytest.approx(expected)
    assert out["v2/EyeOpenLeft"] == pytest.approx(openness)


def test_normal_open_is_fully_open_and_wide_drives_eyewide(sender):
    sender.output_osc_info(_eye(EyeId.LEFT, 0.75), BOTH, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.95), BOTH, NOT_INVERTED)
    sent = wire(sender.client)
    assert sent[V2 + "EyeOpenLeft"] == [pytest.approx(1.0)] and sent[V2 + "EyeWideLeft"] == [0.0]
    assert sent[V2 + "EyeOpenRight"] == [pytest.approx(1.0)] and sent[V2 + "EyeWideRight"] == [pytest.approx(1.0)]
    assert sent[V2 + "EyeLidLeft"] == [pytest.approx(0.75)]  # what the classic v2 mode would send


def test_widen_reaches_every_eye_widen_param_the_avatar_declares():
    # Tracker lid -> wire on a resolved avatar
    expected = {
        "FT/v2/EyeWideLeft": 1.0,
        "FT/v2/EyeWideRight": 0.5,
        "EyeWiden": 0.75,
        "EyesWiden": 1.0,
        "EyeLidExpanded": 0.95,
        "CombinedEyeLidExpanded": 0.95,
        "EyeLidExpandedSqueeze": 0.95,
    }
    sender = PyVRCFTSender()
    sender.client = VRCFTClient(use_oscquery=False)
    sender.client.avatar = AvatarInfo(
        parameters=[AvatarParameter(n.rsplit("/", 1)[-1], "/avatar/parameters/" + n, float) for n in expected]
    )
    sender.output_osc_info(_eye(EyeId.LEFT, 0.95), BOTH, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.85), BOTH, NOT_INVERTED)
    sent = wire(sender.client)
    assert {n: sent["/avatar/parameters/" + n][0] for n in expected} == pytest.approx(expected)


# Tracker -> what one eye's legacy bit params show
RELAXED = (0.75, 0.0)
LEGACY_LID_POSES = [
    (RELAXED, (7, 7, False, False)),
    ((0.85, 0.0), (4, 4, True, False)),  # half widened
    ((0.95, 0.0), (7, 7, True, False)),
    ((0.0, 0.0), (0, 0, False, False)),
    ((0.0, 1.0), (0, 7, False, True)),  # squeezed shut
    ((0.75, 1.0), (7, 7, False, False)),  # squinting with the lid open
    ((0.375, 1.0), (4, 4, False, False)),
]


@pytest.mark.parametrize("native", [False, True], ids=["native-off", "native-on"])
@pytest.mark.parametrize("prefix", ["", "FT/"])
def test_legacy_binary_lids_and_toggles(prefix, native):
    # The bits carry the widen, squeeze or openness at full resolution and the toggles say which (VRCFT 5.x)
    lids = [f"{eye}LidExpanded{sq}" for eye in ("LeftEye", "RightEye", "CombinedEye") for sq in ("", "Squeeze")]
    names = [f"{lid}{bit}" for lid in lids for bit in (1, 2, 4)]
    names += [f"{eye}{kind}Toggle" for eye in ("LeftEye", "RightEye", "Eyes") for kind in ("Widen", "Squeeze")]
    root = "/avatar/parameters/" + prefix
    sender = PyVRCFTSender()
    sender.client = VRCFTClient(use_oscquery=False)
    sender.client.avatar = AvatarInfo(parameters=[AvatarParameter(n, root + n, bool) for n in names])
    sender.client._dispatch("/avatar/avatarfullfacetracking", [native])
    state = {}

    def pose(left, right):
        for eye_id, (lid, squeeze) in ((EyeId.LEFT, left), (EyeId.RIGHT, right)):
            sender.output_osc_info(_eye(eye_id, lid, squeeze=squeeze), BOTH, NOT_INVERTED)
        state.update(wire(sender.client))

    def shown(lid, eyes):
        expanded, squeeze = (
            sum(b * state[f"{root}{lid}LidExpanded{s}{b}"][0] for b in (1, 2, 4)) for s in ("", "Squeeze")
        )
        return expanded, squeeze, state[f"{root}{eyes}WidenToggle"][0], state[f"{root}{eyes}SqueezeToggle"][0]

    for values, expected in LEGACY_LID_POSES:
        pose(values, RELAXED)
        assert shown("LeftEye", "LeftEye") == expected, values
        assert shown("RightEye", "RightEye") == (7, 7, False, False)
        pose(RELAXED, values)
        assert shown("RightEye", "RightEye") == expected, values
        pose(values, values)
        assert shown("CombinedEye", "Eyes") == expected, values
    pose((0.95, 0.0), (0.0, 0.0))  # one wide, one closed: VRCFT's both-eye toggle stays off
    assert shown("CombinedEye", "Eyes") == (4, 4, False, False)
    assert (FACE in state) == native


def test_single_eye_drives_both_eyes(sender):
    single = SimpleNamespace(eye_display_id=EyeId.RIGHT)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.0, x=0.5, squeeze=0.3), single, NOT_INVERTED)
    sent = wire(sender.client)
    for side in ("Left", "Right"):
        assert sent[V2 + f"EyeOpen{side}"] == [0.0] and sent[V2 + f"EyeWide{side}"] == [0.0]
        assert sent[V2 + f"Eye{side}X"] == [0.5]
        assert sent[V2 + f"EyeSquint{side}"] == [pytest.approx(0.3)]


def test_two_eye_mode_mirrors_the_only_reporting_eye_until_the_other_shows_up(sender):
    both = SimpleNamespace(eye_display_id=EyeId.BOTH)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.75, x=0.5), both, NOT_INVERTED)
    sender.output_eyebrow_info(EyeId.RIGHT, 1.0, both)
    left, right = sender.data.eye.left, sender.data.eye.right
    assert left.gaze_x == right.gaze_x == 0.5
    assert sender.data.shapes["BrowInnerUpLeft"] == sender.data.shapes["BrowInnerUpRight"] == 1.0

    sender.output_osc_info(_eye(EyeId.LEFT, 0.75, x=-0.2), both, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.75, x=0.9), both, NOT_INVERTED)
    assert (left.gaze_x, right.gaze_x) == (-0.2, 0.9)


@pytest.mark.parametrize("invert", [False, True])
@pytest.mark.parametrize(
    "blink, closed_amount",
    [(0.0, 1.0), (0.75, 0.0)],  # raw lid: 0 closed, 0.75 normally open
)
def test_native_eyes_closed_amount_ignores_the_invert_setting(sender, invert, blink, closed_amount):
    # /tracking/eye/EyesClosedAmount and /tracking/face/v1 EyeClosed* mean 1 = closed in VRChat
    sender.client._dispatch("/avatar/avatarfullfacetracking", [True])
    config = SimpleNamespace(osc_invert_eye_close=invert)
    sender.output_osc_info(_eye(EyeId.LEFT, blink), BOTH, config)
    sender.output_osc_info(_eye(EyeId.RIGHT, blink), BOTH, config)

    sent = wire(sender.client)
    assert sent[CLOSED_AMOUNT] == [pytest.approx(closed_amount)]
    face = sent[FACE][0]
    for key in ("EyeClosedLeft", "EyeClosedRight"):
        assert face[FACE_V1_KEYS.index(key)] == round(closed_amount * 255)
    avatar_lid = 1.0 - blink if invert else blink
    expected_open = min(avatar_lid / 0.75, 1.0)
    assert sent[V2 + "EyeOpenLeft"] == [pytest.approx(expected_open)]
    assert sent[V2 + "EyeOpenRight"] == [pytest.approx(expected_open)]


def test_non_finite_eye_values_hold_the_last_good_ones(sender):
    inverted = SimpleNamespace(osc_invert_eye_close=True)
    sender.output_osc_info(_eye(EyeId.LEFT, 0.1, x=0.2, y=0.1, squeeze=0.3), BOTH, inverted)
    eye, shapes = sender.data.eye.left, sender.data.shapes
    before = (eye.gaze, eye.openness, eye.native_openness, eye.pupil_diameter_mm, shapes["EyeWideLeft"])
    nan = float("nan")
    bad = _eye(EyeId.LEFT, nan, x=nan, y=float("inf"), pupil_dilation=nan, squeeze=nan)
    sender.output_osc_info(bad, BOTH, inverted)
    assert (eye.gaze, eye.openness, eye.native_openness, eye.pupil_diameter_mm, shapes["EyeWideLeft"]) == before
    assert shapes["EyeSquintLeft"] == 0.3


def test_eye_samples_are_ignored_until_started():
    sender = PyVRCFTSender()
    sender.output_osc_info(_eye(EyeId.LEFT, 0.0), BOTH, NOT_INVERTED)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, BOTH)
    assert sender.data.eye.left.openness == 1.0 and sender.data.shapes["BrowInnerUpLeft"] == 0.0


# --------------------------------------------------------------------- brows


@pytest.mark.parametrize(
    "brow, expr, up, down",
    [(0.0, -1.0, 0.0, 1.0), (0.5, 0.0, 0.0, 0.0), (1.0, 1.0, 1.0, 0.0), (0.25, -0.5, 0.0, 0.5)],
)
def test_brow_reaches_both_ends(sender, brow, expr, up, down):
    sender.output_eyebrow_info(EyeId.LEFT, brow, BOTH)
    sender.output_eyebrow_info(EyeId.RIGHT, brow, BOTH)
    sent = wire(sender.client)
    assert sent[V2 + "BrowExpression"] == [pytest.approx(expr)]
    assert sent[V2 + "BrowUp"] == [pytest.approx(up)]
    assert sent[V2 + "BrowDown"] == [pytest.approx(down)]


def test_single_eye_brow_drives_both_sides_and_nan_holds(sender):
    single = SimpleNamespace(eye_display_id=EyeId.LEFT)
    sender.output_eyebrow_info(EyeId.LEFT, 0.25, single)  # half lowered
    before = dict(sender.data.shapes)
    assert before["BrowLowererLeft"] == before["BrowLowererRight"] == 0.5
    sender.output_eyebrow_info(EyeId.LEFT, float("nan"), single)
    assert sender.data.shapes == before  # not a full raise


# ------------------------------------------------------------------- start


@pytest.mark.parametrize(
    "overrides, recv_port",
    [
        ({}, 0),  # 9001 is VRCFaceTracking's default too
        ({"gui_osc_oscquery": False}, 9001),
        ({"gui_osc_oscquery": False, "gui_ROSC": True}, 0),  # EyeTrackVR's own receiver owns the port
        ({"gui_osc_oscquery": False, "gui_osc_receiver_port": "abc"}, 0),
        ({"gui_osc_oscquery": False, "gui_osc_receiver_port": 70000}, 0),
    ],
)
def test_start_builds_the_client_from_settings(eyetrack_settings_config, overrides, recv_port):
    settings = eyetrack_settings_config
    settings.gui_pyvrcft_native_face = False
    for key, value in overrides.items():
        setattr(settings, key, value)
    sender = PyVRCFTSender()
    with mock.patch.object(VRCFTClient, "start"):
        sender.start(settings, send_host="10.0.0.5")
    client = sender.client
    assert (client.send_host, client.send_port, client.recv_port) == ("10.0.0.5", settings.gui_osc_port, recv_port)
    assert receive_port(settings) == recv_port
    assert client.native_face is False
    assert (client.send_eyes, client.send_face) == (False, False)  # until there is data
    assert (sender.data.gaze_yaw_max_deg, sender.data.gaze_pitch_up_deg) == (
        settings.gui_gaze_yaw_max_deg,
        settings.gui_gaze_pitch_up_deg,
    )
    with mock.patch.object(VRCFTClient, "stop"):
        sender.stop()
    assert sender.client is None


# ---------------------------------------------------- next to a face tracker


def test_only_params_the_eyes_drive_are_sent(sender):
    # An avatar load sends every matched param once: a mouth param among them would reset VRCFaceTracking's mouth
    client = sender.client
    client.send_eyes, client.send_face, client.force_relevant = False, False, False
    names = list(compute_outputs(UnifiedTrackingData())[0])
    params = [AvatarParameter(name=n, address=f"/avatar/parameters/{n}", type=float) for n in names]
    client.avatar = AvatarInfo(id="avtr_face", name="t", parameters=params)
    sender.output_osc_info(_eye(EyeId.LEFT, 0.5, x=0.3, y=-0.2, squeeze=0.4), BOTH, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.9, x=0.1, y=0.2, squeeze=0.2), BOTH, NOT_INVERTED)
    sender.output_eyebrow_info(EyeId.LEFT, 0.9, BOTH)
    sender.output_eyebrow_info(EyeId.RIGHT, 0.1, BOTH)
    sent = {address.removeprefix("/avatar/parameters/") for address in wire(client)}
    face = (
        "v2/Jaw",
        "v2/Mouth",
        "v2/Lip",
        "v2/Tongue",
        "v2/Smile",
        "v2/Nose",
        "v2/Head",
        "v2/CheekPuff",
        "v2/CheekSuck",
    )
    assert not [name for name in sent if name.startswith(face)]
    # Nothing the eyes and brows move was left out
    still = compute_outputs(UnifiedTrackingData())[0]
    moved = {name for name, value in compute_outputs(sender.data)[0].items() if value != still[name]}
    assert moved <= sent and all(map(is_eye_param, moved))


# ------------------------------------------------------------------ pupils


def test_pupil_dilation_becomes_a_diameter_in_mm(sender):
    assert dilation_to_mm(0.0) == pytest.approx(11.7 * 0.15)
    assert dilation_to_mm(1.0) == pytest.approx(11.7 * 0.70)
    assert dilation_to_mm(2.0) == dilation_to_mm(1.0)
    sender.output_osc_info(_eye(EyeId.LEFT, 0.75, pupil_dilation=0.0), BOTH, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.75, pupil_dilation=1.0), BOTH, NOT_INVERTED)
    out = compute_outputs(sender.data)[0]
    assert out["v2/PupilDiameterLeft"] == pytest.approx(dilation_to_mm(0.0) * 0.1)
    assert out["v2/PupilDiameterRight"] == pytest.approx(dilation_to_mm(1.0) * 0.1)
    # VRCFT's running min/max: the narrowest pupil seen so far reads 0, the widest 1
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.75, pupil_dilation=0.0), BOTH, NOT_INVERTED)
    assert compute_outputs(sender.data)[0]["v2/PupilDilation"] == pytest.approx(0.0)
    for eye in (EyeId.LEFT, EyeId.RIGHT):
        sender.output_osc_info(_eye(eye, 0.75, pupil_dilation=1.0), BOTH, NOT_INVERTED)
    assert compute_outputs(sender.data)[0]["v2/PupilDilation"] == pytest.approx(1.0)


def test_independent_squint_drives_eye_squint_and_v1_squeeze_without_cheek_squint(sender):
    # Open squint: eye_squint=0.72 while cheek squeeze=0.0 -> drives EyeSquint* & V1 *EyeSqueeze, keeps CheekSquint* at 0
    sender.output_osc_info(_eye(EyeId.LEFT, 0.48, squeeze=0.0, squint=0.72), BOTH, NOT_INVERTED)
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.50, squeeze=0.0, squint=0.68), BOTH, NOT_INVERTED)
    sent = wire(sender.client)
    assert sent[V2 + "EyeSquintLeft"] == [pytest.approx(0.72)]
    assert sent[V2 + "EyeSquintRight"] == [pytest.approx(0.68)]
    assert sent[V2 + "EyeSquint"] == [pytest.approx(0.72)]
    assert sent["/avatar/parameters/LeftEyeSqueeze"] == [pytest.approx(0.72)]
    assert sent["/avatar/parameters/RightEyeSqueeze"] == [pytest.approx(0.68)]
    assert sent["/avatar/parameters/EyesSqueeze"] == [pytest.approx(0.70)]
    assert sender.data.shapes["CheekSquintLeft"] == 0.0
    assert sender.data.shapes["CheekSquintRight"] == 0.0
    # Tight squeeze: squeeze=0.90 > squint=0.40 -> EyeSquint uses max(squint, squeeze), CheekSquint uses squeeze
    sender.output_osc_info(_eye(EyeId.LEFT, 0.0, squeeze=0.90, squint=0.40), BOTH, NOT_INVERTED)
    assert sender.data.shapes["EyeSquintLeft"] == pytest.approx(0.90)
    assert sender.data.shapes["CheekSquintLeft"] == pytest.approx(0.90)
    # Legacy model (squint=nan): falls back to squeeze identically
    sender.output_osc_info(_eye(EyeId.RIGHT, 0.0, squeeze=0.55, squint=float("nan")), BOTH, NOT_INVERTED)
    assert sender.data.shapes["EyeSquintRight"] == pytest.approx(0.55)
    assert sender.data.shapes["CheekSquintRight"] == pytest.approx(0.55)

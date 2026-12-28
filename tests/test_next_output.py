"""What an avatar receives for each NEXT preset, including live changes."""

import pytest

from eye import EyeId
from next_output import ALL_CHANNELS, output_channels
from osc.pyvrcft_sender import PyVRCFTSender
from osc.vrchat_osc_sender import VRChatOSCSender
from pyvrcft import FACE_V1_KEYS, VRCFTClient
from pyvrcft.avatar import AvatarInfo, AvatarParameter
from tests import SimpleUDPClientMock
from tests.osc_helpers import eye_msg, set_output_mode, wire

V1 = "/avatar/parameters/"
V2 = V1 + "v2/"
VEC = "/tracking/eye/LeftRightVec"
PITCH_YAW = "/tracking/eye/LeftRightPitchYaw"
CLOSED = "/tracking/eye/EyesClosedAmount"
FACE = "/tracking/face/v1"
SAMPLE = eye_msg(EyeId.LEFT, x=0.25, y=-0.5, blink=0.0, squeeze=0.5, pupil_dilation=0.75)
PRESETS = [
    ("all", {"gaze", "eyelid", "eyebrow", "squeeze"}),
    ("eyelid_gaze", {"gaze", "eyelid"}),
    ("gaze", {"gaze"}),
    ("eyelid_eyebrow", {"eyelid", "eyebrow"}),
    ("eyelid", {"eyelid"}),
    ("eyebrow", {"eyebrow"}),
]


def test_unrecognized_or_inactive_next_preset_is_unrestricted(main_config):
    s = main_config.settings
    s.gui_NEXT_output_preset = "unknown"
    assert output_channels(s) == ALL_CHANNELS
    s.gui_NEXT = False
    s.gui_NEXT_output_preset = "eyelid"
    assert output_channels(s) == ALL_CHANNELS


@pytest.mark.parametrize("key,enabled", PRESETS)
@pytest.mark.parametrize("mode", ["native", "v1", "v2"])
def test_classic_presets(main_config, key, enabled, mode):
    s = main_config.settings
    s.gui_NEXT = True
    s.gui_NEXT_output_preset = key
    set_output_mode(s, mode)
    s.osc_left_eye_close_address = "/custom/lid"
    s.osc_left_eye_x_address = "/custom/look"
    main_config.eye_display_id = EyeId.LEFT
    sender = VRChatOSCSender()
    client = SimpleUDPClientMock("127.0.0.1", 9000)
    sender.output_osc_info(SAMPLE, client, main_config, s)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, client, main_config)
    groups = {
        "native": {"gaze": {VEC}, "eyelid": {CLOSED}},
        "v1": {
            "gaze": {"/custom/look", V1 + "RightEyeX", V1 + "EyesY", V1 + "EyesDilation"},
            "eyelid": {"/custom/lid", V1 + "RightEyeLidExpandedSqueeze"},
        },
        "v2": {
            "gaze": {V2 + k for k in ("EyeX", "EyeY", "PupilDilation")},
            "eyelid": {V2 + "EyeLid"},
            "squeeze": {
                V2 + k for k in ("CheekSquintLeft", "CheekSquintRight", "EyeSquintLeft", "EyeSquintRight", "EyeSquint")
            },
        },
    }[mode]
    groups["eyebrow"] = {V2 + "BrowExpression"}
    expected = set().union(*(addresses for name, addresses in groups.items() if name in enabled))
    assert set(dict(client.messages)) == expected


@pytest.mark.parametrize("to_module", [False, True])
def test_disabled_channels_release_both_eyes_once_and_can_resume(main_config, to_module):
    s = main_config.settings
    s.gui_NEXT = True
    s.gui_use_module = to_module
    set_output_mode(s, "v2")
    main_config.eye_display_id = EyeId.BOTH
    sender = VRChatOSCSender()
    client = SimpleUDPClientMock("127.0.0.1", 9000)
    sender.output_osc_info(SAMPLE, client, main_config, s)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, client, main_config)
    client.messages.clear()
    s.gui_NEXT_output_preset = "gaze"
    sender.output_osc_info(SAMPLE, client, main_config, s)
    sent = dict(client.messages)
    for side in ("Left", "Right"):
        assert sent[V2 + "BrowExpression" + side] == (0.5 if to_module else 0.0)
        assert sent[V2 + "EyeLid" + side] == 0.75
        assert sent[V2 + "EyeSquint" + side] == 0.0
    client.messages.clear()
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, client, main_config)
    sender.output_osc_info(SAMPLE, client, main_config, s)
    assert client.messages == []
    s.gui_NEXT_output_preset = "eyebrow"
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, client, main_config)
    resumed = dict(client.messages)
    assert resumed[V2 + "BrowExpressionRight"] == 1.0
    assert resumed[V2 + "EyeX"] == 0.0 and resumed[V2 + "PupilDilation"] == 0.5


def _py_sender(config, *, force=False):
    config.settings.gui_NEXT = True
    config.eye_display_id = EyeId.LEFT
    sender = PyVRCFTSender()
    sender.client = VRCFTClient(use_oscquery=False, send_eyes=False, send_face=False, force_relevant=force)
    return sender


@pytest.mark.parametrize("key,enabled", PRESETS)
def test_pyvrcft_masks_legacy_unified_and_native_without_changing_babble(main_config, key, enabled):
    sender = _py_sender(main_config, force=True)
    main_config.settings.gui_NEXT_output_preset = key
    sender.client.notify_full_face_tracking(True)
    sender.output_face({"JawOpen": 1.0}, True)
    sender.output_osc_info(SAMPLE, main_config, main_config.settings)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, main_config)
    sent = wire(sender.client)
    face = dict(zip(FACE_V1_KEYS, sent[FACE][0]))
    assert sent[V2 + "JawOpen"] == [1.0] and face["JawOpen"] == 255
    groups = {
        "gaze": ([V1 + "LeftEyeX", V1 + "EyesDilation", V2 + "PupilDiameter", V2 + "EyeX", PITCH_YAW], "EyeLookInLeft"),
        "eyelid": ([V1 + "EyesWidenToggle", V1 + "LeftEyeLidExpandedSqueeze", V2 + "EyeLid", CLOSED], "EyeClosedLeft"),
        "eyebrow": ([V2 + "BrowExpression", V2 + "BrowUpLeft"], "BrowInnerUpLeft"),
        "squeeze": (
            [V1 + "EyesSqueezeToggle", V1 + "LeftEyeSqueeze", V2 + "CheekSquint", V2 + "EyeSquint"],
            "EyeSquintLeft",
        ),
    }
    for channel, (addresses, field) in groups.items():
        for address in addresses:
            assert (address in sent) == (channel in enabled), address
        assert bool(face[field]) == (channel in enabled)
    if "eyelid" in enabled:
        assert sent[V1 + "LeftEyeLidExpandedSqueeze"] == [-0.5 if "squeeze" in enabled else 0.0]


def test_pyvrcft_releases_legacy_lid_bits_then_stops_even_after_an_avatar_change(main_config, monkeypatch):
    sender = _py_sender(main_config)
    names = {"LeftEyeLidExpandedSqueeze1": bool, "LeftEyeSqueezeToggle": bool, "v2/BrowExpression": float}
    avatar = AvatarInfo(
        "avtr_test", parameters=[AvatarParameter(k.split("/")[-1], V1 + k, t) for k, t in names.items()]
    )
    monkeypatch.setattr("pyvrcft.client.load_avatar_config", lambda _: avatar)
    sender.client._dispatch("/avatar/change", [avatar.id])
    sender.output_osc_info(eye_msg(EyeId.LEFT, blink=0.0, squeeze=1.0), main_config, main_config.settings)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, main_config)
    sent = wire(sender.client)
    assert sent[V1 + "LeftEyeSqueezeToggle"] == [True]
    assert sent[V2 + "BrowExpression"] == [1.0]
    main_config.settings.gui_NEXT_output_preset = "gaze"
    sender.sync_output(main_config.settings)
    sent = wire(sender.client)
    assert sent[V1 + "LeftEyeSqueezeToggle"] == [False]
    assert sent[V2 + "BrowExpression"] == [0.0]
    sender.client._dispatch("/avatar/change", [avatar.id])
    assert set(wire(sender.client)) == {PITCH_YAW}


def test_switch_during_preset_change_does_not_clear_another_senders_channels(main_config, monkeypatch):
    sender = _py_sender(main_config)
    sender.output_osc_info(SAMPLE, main_config, main_config.settings)
    sender.output_eyebrow_info(EyeId.LEFT, 1.0, main_config)
    assert wire(sender.client)
    main_config.settings.gui_NEXT_output_preset = "gaze"
    sender.sync_output(main_config.settings)
    avatar = AvatarInfo("avtr_other", parameters=[AvatarParameter("BrowExpression", V2 + "BrowExpression", float)])
    monkeypatch.setattr("pyvrcft.client.load_avatar_config", lambda _: avatar)
    sender.client._dispatch("/avatar/change", [avatar.id])
    sender.client.send_direct(CLOSED, 0.25)
    sent = wire(sender.client)
    assert set(sent) == {PITCH_YAW, CLOSED}
    assert sent[CLOSED] == [0.25]


def test_pyvrcft_disconnected_v1_preset_and_neutral_release(main_config):
    sender = _py_sender(main_config)
    main_config.settings.gui_NEXT_output_preset = "gaze"
    sender.output_osc_info(SAMPLE, main_config, main_config.settings)
    sent = wire(sender.client)
    assert sent[V1 + "LeftEyeX"] == [0.25]
    assert not any("Lid" in k or "Squeeze" in k or "Widen" in k for k in sent)
    main_config.settings.gui_NEXT_output_preset = "eyelid"
    sender.output_osc_info(SAMPLE, main_config, main_config.settings)
    sent = wire(sender.client)
    assert sent[V1 + "LeftEyeX"] == [0.0]
    assert sent[V1 + "LeftEyeLidExpandedSqueeze"] == [0.0]
    sender.output_osc_info(eye_msg(EyeId.LEFT, blink=0.75, x=-0.5), main_config, main_config.settings)
    sent = wire(sender.client)
    assert sent[V1 + "LeftEyeLidExpandedSqueeze"] == [pytest.approx(0.8)]
    assert V1 + "LeftEyeX" not in sent

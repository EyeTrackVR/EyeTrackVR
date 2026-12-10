"""The wire contract with the Quest app (native/quest_app, Link.kt / Osc.kt)."""

import json
import types

import numpy as np
from pythonosc.osc_message_builder import OscMessageBuilder

import quest_link
from eye import EyeId

QUEST = "192.168.1.50"
RAW = [0.5, 0.7, 0.1, 0.4, 0.6, 0.0, 0.2, -0.3, 0.25, -0.35, 0.15, -0.25]


def pass_datagram(seq=1, valid=3, age_ms=10, raw=RAW, pupil=(0.4, 0.5), model="NEXT_ETVR_112926.onnx"):
    builder = OscMessageBuilder(quest_link.PASS_ADDRESS)
    for value in (seq, valid, age_ms):
        builder.add_arg(value, "i")
    builder.add_arg(model, "s")
    for value in (*raw, *pupil):
        builder.add_arg(float(value), "f")
    return builder.build().dgram


def make_link(left, right):
    eye = lambda source: types.SimpleNamespace(capture_source=source)  # noqa: E731
    config = types.SimpleNamespace(left_eye=eye(left), right_eye=eye(right))
    return quest_link.QuestLink(config, name="pc")


def reply(mode, eyes=("left", "right")):
    return json.dumps({"etvr": "quest", "name": "Quest 3", "mode": mode, "stream": 28351, "eyes": list(eyes)}).encode()


def test_a_pass_arrives_as_the_models_own_output():
    link = make_link("quest://left", "quest://right")
    link.handle(pass_datagram(seq=7, valid=1), QUEST, link.wanted_sides())

    got = link.wait_pass(None, 0)
    assert got.seq == 7 and got.model == "NEXT_ETVR_112926.onnx"
    assert np.allclose(got.raw, RAW) and np.allclose(got.pupil, (0.4, 0.5))
    assert got.valid == {EyeId.LEFT: True, EyeId.RIGHT: False}
    assert link.tracking()
    assert link.wait_pass(7, 0) is None  # nothing newer yet


def test_a_model_without_a_pupil_head_sends_nan():
    link = make_link("quest://left", "quest://right")
    link.handle(pass_datagram(pupil=(float("nan"), float("nan"))), QUEST, link.wanted_sides())
    assert link.latest_pass().pupil is None


def test_a_late_datagram_does_not_replace_a_newer_pass():
    link = make_link("quest://left", "quest://right")
    for seq in (5, 4):
        link.handle(pass_datagram(seq=seq), QUEST, link.wanted_sides())
    assert link.latest_pass().seq == 5
    link.handle(pass_datagram(seq=0), QUEST, link.wanted_sides())  # still reordering, not a restart
    assert link.latest_pass().seq == 5


def test_passes_are_ignored_until_a_quest_source_is_selected():
    link = make_link("COM3", "COM4")
    link.handle(pass_datagram(), QUEST, link.wanted_sides())
    assert link.latest_pass() is None and not link.tracking()


def test_a_probe_reply_offers_the_sources_for_its_mode():
    link = make_link("", "")
    link.handle(reply("stream"), QUEST, {})
    assert [s for d in link.devices() for s in d.sources()] == ["questcam://left", "questcam://right"]
    assert not any(quest_link.is_quest_source(s) for d in link.devices() for s in d.sources())
    link.handle(reply("pc", eyes=("right",)), QUEST, {})
    assert [s for d in link.devices() for s in d.sources()] == ["quest://right"]
    link.handle(reply("standalone"), QUEST, {})
    assert [s for d in link.devices() for s in d.sources()] == []


def test_junk_datagrams_are_ignored():
    link = make_link("quest://left", "quest://right")
    bad_raw = [float("nan")] + RAW[1:]
    for data in (b"", b"{not json", b'{"etvr":"probe"}', b"/etvr/quest/next\x00", pass_datagram(raw=bad_raw)):
        link.handle(data, QUEST, link.wanted_sides())
    assert link.devices() == [] and link.latest_pass() is None and not link.tracking()


def quest(mode, eyes=("left", "right"), pc=""):
    return quest_link.QuestDevice("Quest 3", "10.0.0.9", mode, 28351, tuple(eyes), pc)


def test_a_quest_that_chose_this_pc_offers_its_tracking():
    offer = quest_link.switch_offer(quest("pc", pc="pc"), "pc", "questcam://left", "questcam://right")
    assert (offer.left, offer.right) == ("quest://left", "quest://right")
    # Chosen for another PC, or for none yet: nothing to offer here.
    assert quest_link.switch_offer(quest("pc", pc="other"), "pc", "questcam://left", "questcam://right") is None
    assert quest_link.switch_offer(quest("pc"), "pc", None, None) is None
    # Already on it.
    assert quest_link.switch_offer(quest("pc", pc="pc"), "pc", "quest://left", "quest://right") is None


def test_a_quest_back_to_streaming_offers_its_cameras_only_to_the_pc_it_tracked_for():
    offer = quest_link.switch_offer(quest("stream"), "pc", "quest://left", "quest://right")
    assert (offer.left, offer.right) == ("questcam://left", "questcam://right")
    assert quest_link.switch_offer(quest("stream"), "pc", 0, "COM3") is None
    assert quest_link.switch_offer(quest("stream"), "pc", "questcam://left", "questcam://right") is None


def test_a_one_camera_quest_leaves_the_other_eye_to_this_pc():
    offer = quest_link.switch_offer(quest("pc", eyes=("right",), pc="pc"), "pc", "questcam://left", 2)
    assert (offer.left, offer.right) == (None, "quest://right")
    offer = quest_link.switch_offer(quest("pc", eyes=("left",), pc="pc"), "pc", None, 2)
    assert (offer.left, offer.right) == ("quest://left", 2)
    # No camera pictures on the Quest at all: nothing to change to.
    assert quest_link.switch_offer(quest("pc", eyes=(), pc="pc"), "pc", "questcam://left", None) is None


def test_the_link_reads_the_chosen_pc_from_the_reply():
    link = make_link("questcam://left", "questcam://right")
    data = json.dumps({"etvr": "quest", "name": "Quest 3", "mode": "pc", "stream": 28351, "eyes": ["left"], "pc": "pc"})
    link.handle(data.encode(), "10.0.0.9", {})
    offer = link.switch_offer()
    assert (offer.device.pc, offer.left, offer.right) == ("pc", "quest://left", None)

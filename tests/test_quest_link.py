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

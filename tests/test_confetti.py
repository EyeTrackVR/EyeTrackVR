"""The confetti at the end of the setup wizard."""

import tkinter as tk
from types import SimpleNamespace

import pytest

import confetti
from tests.tk_support import tk_module_root, tk_root  # noqa: F401


@pytest.fixture
def party(tk_root, monkeypatch):  # noqa: F811
    page = tk.Frame(tk_root, width=700, height=500)
    monkeypatch.setattr(confetti, "animations_enabled", lambda: True)
    clock = SimpleNamespace(now=100.0)
    monkeypatch.setattr(confetti.time, "monotonic", lambda: clock.now)
    frames = []
    made = confetti.Confetti(page, lambda ms, fn: frames.append(fn))
    monkeypatch.setattr(made.canvas, "winfo_viewable", lambda: True)
    monkeypatch.setattr(made.canvas, "winfo_width", lambda: 700)
    monkeypatch.setattr(made.canvas, "winfo_height", lambda: 500)
    return SimpleNamespace(clock=clock, frames=frames, confetti=made)


def test_it_flies_and_cleans_up_after_itself(party):
    party.confetti.burst()
    assert len(party.confetti.canvas.find_all()) == confetti.PIECES
    highest = 500.0
    for _ in range(1000):
        if not party.frames:
            break
        party.clock.now += 0.016
        party.frames.pop(0)()
        highest = min([highest, *(piece.y for piece in party.confetti._pieces)])
    assert not party.frames and not party.confetti.canvas.find_all()
    assert party.clock.now - 100 <= confetti.LIFE_S + 0.1
    assert highest < 250  # it reached the upper half


def test_stopping_drops_the_frame_already_scheduled(party):
    party.confetti.burst()
    party.confetti.stop()
    party.frames.pop(0)()
    assert not party.frames and not party.confetti.canvas.find_all()


def test_nothing_flies_when_hidden_or_without_animations(party, monkeypatch):
    monkeypatch.setattr(confetti, "animations_enabled", lambda: False)
    party.confetti.burst()
    monkeypatch.setattr(confetti, "animations_enabled", lambda: True)
    monkeypatch.setattr(party.confetti.canvas, "winfo_viewable", lambda: False)
    party.confetti.burst()
    assert not party.frames and not party.confetti.canvas.find_all()

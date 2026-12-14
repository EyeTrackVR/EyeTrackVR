import sys

from utils import relaunch


def test_relaunch_args_carry_extra_args(monkeypatch):
    monkeypatch.setattr(sys, "frozen", True, raising=False)
    args = relaunch.relaunch_args((relaunch.CLEARED_ARG,))
    assert args[1:] == [relaunch.RELAUNCH_ARG, relaunch.CLEARED_ARG]
    assert relaunch.relaunch_args()[1:] == [relaunch.RELAUNCH_ARG]

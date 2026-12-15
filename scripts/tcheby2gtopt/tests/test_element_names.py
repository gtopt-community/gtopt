# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--commitment-period`` under the shared per-element convention."""

from __future__ import annotations

import argparse
import logging
from types import SimpleNamespace

import pytest

from gtopt_shared.element_options import UnknownElementError
from tcheby2gtopt.main import _parser, commitment_periods

UNITS = [SimpleNamespace(name=n) for n in ("CC_1", "CC_2", "COAL_1")]


def _cv(*argv: str) -> argparse.Namespace:
    parser = _parser()
    sub = next(
        a
        for a in parser._actions
        if isinstance(a, argparse._SubParsersAction)  # noqa: SLF001
    )
    return sub.choices["convert"].parse_args(list(argv))


def test_cli_repeatable_comma():
    args = _cv(
        "sys.db",
        "--name",
        "n",
        "--out-dir",
        "o",
        "--commitment-period",
        "CC_*=4,COAL_1=2",
        "--commitment-period",
        "COAL_1=3",
    )
    assert args.commitment_period == {"CC_*": 4.0, "COAL_1": 3.0}
    assert commitment_periods(args, UNITS) == {"CC_1": 4.0, "CC_2": 4.0, "COAL_1": 3.0}


def test_legacy_list_and_none():
    args = argparse.Namespace(commitment_period=["CC_1=2"], strict_names=False)
    assert commitment_periods(args, UNITS) == {"CC_1": 2.0}
    args = argparse.Namespace(commitment_period=None)
    assert not commitment_periods(args, UNITS)


def test_unknown_warns_and_strict_errors(caplog):
    args = argparse.Namespace(commitment_period={"CC_3": 2.0}, strict_names=False)
    with caplog.at_level(logging.WARNING):
        assert not commitment_periods(args, UNITS)
    assert "closest:" in caplog.text
    args.strict_names = True
    with pytest.raises(UnknownElementError, match="--commitment-period"):
        commitment_periods(args, UNITS)

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_shared.loss_overflow``: the overflow-tier price of converted lines."""

from __future__ import annotations

import argparse
from typing import Any

import pytest

from gtopt_shared.loss_overflow import (
    LOSS_OVERFLOW_EPS,
    has_overflow_tier,
    parse_loss_overflow_cost,
    price_loss_overflow,
)


def test_eps_matches_gtopt_loss_thermal_cost() -> None:
    # gtopt's default model_options.loss_thermal_cost
    assert LOSS_OVERFLOW_EPS == 0.1


def test_parse_loss_overflow_cost() -> None:
    assert parse_loss_overflow_cost("gtopt") is None
    assert parse_loss_overflow_cost(" GTOPT ") is None
    assert parse_loss_overflow_cost("0") == 0.0
    assert parse_loss_overflow_cost("2.5") == 2.5
    for bad in ("-1", "nan", "voll", ""):
        with pytest.raises(argparse.ArgumentTypeError, match="cost >= 0"):
            parse_loss_overflow_cost(bad)


@pytest.mark.parametrize(
    ("line", "expect"),
    [
        ({"loss_envelope": 100.0}, True),  # unlimited
        ({"loss_envelope": 100.0, "tmax_ab": None, "tmax_ba": 50.0}, True),
        ({"loss_envelope": 100.0, "tmax_ab": 150.0, "tmax_ba": 50.0}, True),
        ({"loss_envelope": 100.0, "tmax_ab": "tmax_ab", "tmax_ba": 50.0}, True),
        ({"loss_envelope": 100.0, "tmax_ab": 100.0, "tmax_ba": 80.0}, False),
        ({"loss_envelope": 0.0}, False),
        ({"loss_envelope": "loss_envelope"}, False),  # a schedule: unknown
        ({"loss_envelope": True}, False),
        ({}, False),
    ],
)
def test_has_overflow_tier(line: dict[str, Any], expect: bool) -> None:
    assert has_overflow_tier(line) is expect


def test_price_loss_overflow() -> None:
    def lines() -> list[dict[str, Any]]:
        return [
            {"name": "eq", "use_line_losses": True, "loss_envelope": 400.0},
            {
                "name": "own",
                "use_line_losses": True,
                "loss_envelope": 400.0,
                "loss_overflow_cost": 7.0,
            },
            {"name": "lossless", "loss_envelope": 400.0},
            {
                "name": "capped",
                "use_line_losses": True,
                "loss_envelope": 400.0,
                "tmax_ab": 400.0,
                "tmax_ba": 400.0,
            },
        ]

    priced = lines()
    assert price_loss_overflow(priced, LOSS_OVERFLOW_EPS) == 1
    by_name = {ln["name"]: ln for ln in priced}
    assert by_name["eq"]["loss_overflow_cost"] == LOSS_OVERFLOW_EPS
    assert by_name["own"]["loss_overflow_cost"] == 7.0  # its own price stays
    assert "loss_overflow_cost" not in by_name["lossless"]
    assert "loss_overflow_cost" not in by_name["capped"]
    # an explicit price
    priced = lines()
    assert price_loss_overflow(priced, 3.0) == 1
    assert priced[0]["loss_overflow_cost"] == 3.0
    # None ('gtopt'): gtopt's default, nothing written
    untouched = lines()
    assert price_loss_overflow(untouched, None) == 0
    assert untouched == lines()
    with pytest.raises(ValueError, match=">= 0"):
        price_loss_overflow(lines(), -1.0)

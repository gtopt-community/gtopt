# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared ``--spill-om-cost`` flag and ``apply_spill_om_cost`` helper."""

from __future__ import annotations

import argparse

import pytest

from gtopt_shared.cli_flags import (
    DEFAULT_CONVERTER_SPILL_OM_COST,
    add_spill_om_cost_argument,
    apply_spill_om_cost,
)


def _parser(**kw: float | None) -> argparse.ArgumentParser:
    p = argparse.ArgumentParser()
    add_spill_om_cost_argument(p, **kw)  # type: ignore[arg-type]
    return p


def test_default_constant_is_one_tenth() -> None:
    assert DEFAULT_CONVERTER_SPILL_OM_COST == pytest.approx(0.1)


def test_flag_default_and_override() -> None:
    assert _parser().parse_args([]).spill_om_cost == pytest.approx(0.1)
    args = _parser().parse_args(["--spill-om-cost", "0.5"])
    assert args.spill_om_cost == pytest.approx(0.5)
    assert _parser().parse_args(["--spill-om-cost", "0"]).spill_om_cost == 0.0


def test_flag_default_none_marks_not_given() -> None:
    p = _parser(default=None)
    assert p.parse_args([]).spill_om_cost is None
    assert "default: 0.1" in p.format_help()


@pytest.mark.parametrize("bad", ["-1", "nan", "inf", "abc"])
def test_flag_rejects_negative_and_non_finite(bad: str) -> None:
    with pytest.raises(SystemExit):
        _parser().parse_args(["--spill-om-cost", bad])


def test_apply_writes_default_when_unset() -> None:
    mo: dict[str, object] = {}
    assert apply_spill_om_cost(mo) is mo
    assert mo == {"spill_om_cost": pytest.approx(0.1)}


def test_apply_writes_explicit_value_and_zero() -> None:
    assert apply_spill_om_cost({}, 0.5)["spill_om_cost"] == pytest.approx(0.5)
    assert apply_spill_om_cost({}, 0.0)["spill_om_cost"] == 0.0


def test_apply_keeps_existing_value() -> None:
    """A template / source-conf value wins over the flag value."""
    mo = {"spill_om_cost": 2.0}
    apply_spill_om_cost(mo, 0.5)
    assert mo["spill_om_cost"] == 2.0


@pytest.mark.parametrize("bad", [-0.1, float("nan"), float("inf")])
def test_apply_rejects_bad_values(bad: float) -> None:
    with pytest.raises(ValueError, match="spill_om_cost"):
        apply_spill_om_cost({}, bad)

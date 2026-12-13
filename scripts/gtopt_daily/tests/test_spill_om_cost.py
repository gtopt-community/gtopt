# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-daily ``model_options.spill_om_cost``: flag > base value > 0.1."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path

import pytest

from gtopt_daily.base import load_base
from gtopt_daily.builder import BuildOptions, build_case, make_options
from gtopt_daily.main import build_parser
from gtopt_daily.tests.synth import write_base


@pytest.fixture(name="base_dir")
def _base_dir(tmp_path: Path) -> Path:
    d = tmp_path / "base"
    write_base(d)
    return d


@pytest.mark.parametrize(
    ("base_value", "flag", "expected"),
    [
        (None, None, 0.1),
        (0.7, None, 0.7),
        (0.7, 0.0, 0.0),
        (None, 0.3, 0.3),
    ],
)
@pytest.mark.parametrize("method", ["cascade", "sddp"])
def test_make_options_precedence(
    base_dir: Path,
    method: str,
    base_value: float | None,
    flag: float | None,
    expected: float,
) -> None:
    base = load_base(base_dir)
    mo = base.data.setdefault("options", {}).setdefault("model_options", {})
    mo.pop("spill_om_cost", None)
    if base_value is not None:
        mo["spill_om_cost"] = base_value
    opts = BuildOptions(method=method, spill_om_cost=flag)
    out = make_options(base, opts, "t")
    assert out["model_options"]["spill_om_cost"] == pytest.approx(expected)


def test_build_case_writes_default(base_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    build_case(base_dir, out, date(2026, 1, 5), None, BuildOptions())
    case = json.loads((out / "daily_20260105.json").read_text())
    assert case["options"]["model_options"]["spill_om_cost"] == pytest.approx(0.1)


def test_cli_flag() -> None:
    p = build_parser()
    base = ["build", "--plp-case", "plp", "-o", "out", "--date", "2026-01-05"]
    assert p.parse_args(base).spill_om_cost is None
    assert p.parse_args([*base, "--spill-om-cost", "0"]).spill_om_cost == 0.0

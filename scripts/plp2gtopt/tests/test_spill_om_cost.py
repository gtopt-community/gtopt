# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case

_PLP_MIN_1BUS = Path(__file__).parent.parent.parent / "cases" / "plp_min_1bus"


def _model_options(tmp_path: Path, *flags: str) -> dict:
    out = tmp_path / "out"
    args = make_parser().parse_args(
        [str(_PLP_MIN_1BUS), "-o", str(out), "-f", str(out / "c.json"), "-y", "1"]
        + list(flags)
    )
    opts = build_options(args)
    convert_plp_case(opts)
    return json.loads((out / "c.json").read_text())["options"]["model_options"]


def test_parser_default_and_build_options() -> None:
    args = make_parser().parse_args(["plp_case"])
    assert args.spill_om_cost == pytest.approx(0.1)
    assert build_options(args)["model_options"]["spill_om_cost"] == pytest.approx(0.1)


def test_legacy_profile_and_plp_spill_costs_keep_spill_om_cost() -> None:
    """CVert drain prices stay; the O&M tie-break is written on top."""
    args = make_parser().parse_args(
        ["plp_case", "--legacy-profile", "cen", "--plp-spill-costs"]
    )
    opts = build_options(args)
    assert opts["plp_spill_costs"] is True
    assert opts["model_options"]["spill_om_cost"] == pytest.approx(0.1)


@pytest.mark.integration
def test_generated_json_default(tmp_path: Path) -> None:
    assert _model_options(tmp_path)["spill_om_cost"] == pytest.approx(0.1)


@pytest.mark.integration
@pytest.mark.parametrize("value", ["0.5", "0"])
def test_generated_json_flag_override(tmp_path: Path, value: str) -> None:
    mo = _model_options(tmp_path, "--spill-om-cost", value)
    assert mo["spill_om_cost"] == pytest.approx(float(value))


@pytest.mark.integration
def test_writer_default_without_cli(tmp_path: Path) -> None:
    """Library callers that skip the CLI still get the converter default."""
    out = tmp_path / "o"
    out.mkdir()
    opts = {
        "input_dir": _PLP_MIN_1BUS,
        "output_dir": out,
        "output_file": out / "c.json",
        "hydrologies": "1",
    }
    convert_plp_case(opts)
    mo = json.loads((out / "c.json").read_text())["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(0.1)

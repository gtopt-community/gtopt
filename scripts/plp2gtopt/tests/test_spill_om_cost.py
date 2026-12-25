# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from plp2gtopt._parsers import PLP_LEGACY_PROFILES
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


def test_spill_profile_written_only_when_given() -> None:
    """``--spill-profile`` sets model_options.reservoir_spill_profile."""
    parser = make_parser()
    key = "reservoir_spill_profile"
    assert key not in build_options(parser.parse_args(["x"]))["model_options"]
    args = parser.parse_args(["x", "--spill-profile", "free"])
    assert build_options(args)["model_options"][key] == "free"


def test_typical_day_volume(tmp_path: Path) -> None:
    """``--typical-day-volume``: 24 h period on the stages longer than
    one day, periodic storage and the bounds rule; off under the cen profile."""
    parser = make_parser()
    keys = ("periodic_storage", "reservoir_periodic_bounds")
    default = build_options(parser.parse_args(["x"]))["model_options"]
    assert [default[k] for k in keys] == [True, "last"]
    cen = {t.dest: t.value for t in PLP_LEGACY_PROFILES["cen"]}
    assert cen["typical_day_volume"] == "off"
    for given, period in (("last", 24.0), ("off", None)):
        out = tmp_path / given
        out.mkdir()
        args = parser.parse_args(["x", "--typical-day-volume", given])
        opts = build_options(args) | {
            "input_dir": _PLP_MIN_1BUS,
            "output_dir": out,
            "output_file": out / "c.json",
            "hydrologies": "1",
        }
        convert_plp_case(opts)
        case = json.loads((out / "c.json").read_text())
        model = case["options"]["model_options"]
        assert model.get(keys[0]) == (True if period else None)
        assert model.get(keys[1]) == (given if period else None)
        blocks = case["simulation"]["block_array"]
        for stage in case["simulation"]["stage_array"]:
            first = stage["first_block"]
            hours = [b["duration"] for b in blocks[first:][: stage["count_block"]]]
            monthly = len(hours) > 1 and sum(hours) > 24.0
            assert stage.get("period_hours") == (period if monthly else None)


def test_storage_cap_margin_written_only_when_given() -> None:
    """``--storage-cap-margin`` sets the option; 0 is written, unset is not."""
    parser = make_parser()
    key = "storage_cap_margin"
    assert key not in build_options(parser.parse_args(["x"]))["model_options"]
    args = parser.parse_args(["x", "--storage-cap-margin", "0"])
    assert build_options(args)["model_options"][key] == 0.0


@pytest.mark.parametrize(
    ("case", "given", "expected"),
    [
        ("plp_min_irrigation", None, 0.01),
        ("plp_min_irrigation", 0.0, 0.0),
        ("plp_min_1bus", None, None),
    ],
)
@pytest.mark.parametrize("method", ["sddp", "cascade"])
def test_storage_cap_margin_default_of_agreement_cases(
    tmp_path: Path, case: str, given: float | None, expected: float | None, method: str
) -> None:
    """Cases with a Laja / Maule agreement get 0.01 hm3 unless one is given."""
    argv = [str(_PLP_MIN_1BUS.parent / case), "-o", str(tmp_path / "out")]
    argv += ["-f", str(tmp_path / "out" / "c.json"), "-y", "1", "--method", method]
    argv += ["--expand-water-rights"]
    if given is not None:
        argv += ["--storage-cap-margin", str(given)]
    (tmp_path / "out").mkdir()
    convert_plp_case(build_options(make_parser().parse_args(argv)))
    options = json.loads((tmp_path / "out" / "c.json").read_text())["options"]
    assert options["model_options"].get("storage_cap_margin") == expected
    if "cascade_options" in options:
        base = options["cascade_options"].get("model_options") or {}
        assert base.get("storage_cap_margin", expected) == expected


@pytest.mark.parametrize(
    ("case", "expected"), [("plp_min_irrigation", 10.0), ("plp_min_1bus", None)]
)
@pytest.mark.parametrize("method", ["sddp", "cascade"])
def test_fcut_inward_margin_of_agreement_cases(
    tmp_path: Path, case: str, expected: float | None, method: str
) -> None:
    """Only cases with a Laja / Maule agreement get the cut margin."""
    argv = [str(_PLP_MIN_1BUS.parent / case), "-o", str(tmp_path / "out")]
    argv += ["-f", str(tmp_path / "out" / "c.json"), "-y", "1", "--method", method]
    argv += ["--expand-water-rights"]
    (tmp_path / "out").mkdir()
    convert_plp_case(build_options(make_parser().parse_args(argv)))
    options = json.loads((tmp_path / "out" / "c.json").read_text())["options"]
    base = options["cascade_options"] if method == "cascade" else options
    assert base["sddp_options"].get("fcut_inward_margin") == expected

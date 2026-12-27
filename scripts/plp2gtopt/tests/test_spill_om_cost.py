# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
import shutil
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.cyclic_reservoirs import (
    day_volume_is_small,
    parse_reservoir_bounds,
    refresh_auto_bounds,
    resolve_auto_bounds,
    stage_bounds,
    reservoir_key,
)
from plp2gtopt._parsers import PLP_LEGACY_PROFILES
from plp2gtopt.junction_writer import JunctionWriter
from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case

_PLP_MIN_1BUS = Path(__file__).parent.parent.parent / "cases" / "plp_min_1bus"
_PLP_MIN_RESERVOIR = Path(__file__).parent.parent.parent / "cases" / "plp_min_reservoir"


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
    assert [default.get(k) for k in keys] == [True, None]
    cen = {t.dest: t.value for t in PLP_LEGACY_PROFILES["cen"]}
    assert cen["typical_day_volume"] == "off"
    for given, period in (("auto", 24.0), ("last", 24.0), ("off", None)):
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
        assert model.get(keys[1]) == ("last" if given == "last" else None)
        for rsv in case["system"].get("reservoir_array", []):
            assert rsv.get("periodic_bounds") != "auto"
        blocks = case["simulation"]["block_array"]
        for stage in case["simulation"]["stage_array"]:
            first = stage["first_block"]
            hours = [b["duration"] for b in blocks[first:][: stage["count_block"]]]
            monthly = len(hours) > 1 and sum(hours) > 24.0
            assert stage.get("period_hours") == (period if monthly else None)


def test_reservoir_periodic_bounds() -> None:
    """``none`` where a day at full output moves < 1 % of the useful volume;
    ``--typical-day-reservoir`` wins."""
    toro = {"pmax": 437.3, "efficiency": 4.8, "emin": 0.0, "emax": 5585.9}
    rapel = {"pmax": 362.0, "efficiency": 0.64, "emin": 130.2, "emax": 563.2}
    assert day_volume_is_small(toro)
    assert not day_volume_is_small(rapel)
    assert not day_volume_is_small({"emax": 100.0})
    parser = make_parser()
    args = parser.parse_args(["x", "--typical-day-reservoir", "rapel=First_Last"])
    given = build_options(args)["typical_day_reservoir"]
    assert given == {reservoir_key("RAPEL"): "first_last"}
    for bad in ("RAPEL", "RAPEL=both", "=last"):
        with pytest.raises(ValueError, match="typical-day-reservoir"):
            parse_reservoir_bounds([bad])

    def bounds(central: dict[str, Any], name: str, **reservoir: Any) -> Any:
        writer = JunctionWriter.__new__(JunctionWriter)
        writer.options = {"typical_day_volume": "auto", "typical_day_reservoir": given}
        writer._apply_periodic_bounds(reservoir, central | {"name": name})
        return reservoir.get("periodic_bounds")

    assert bounds(toro, "ELTORO") == "none"
    assert bounds(toro, "ELTORO", daily_cycle=True) is None
    assert bounds(rapel, "COLBUN") == "auto"
    assert bounds(rapel, "RAPEL") == "first_last"


def test_auto_bounds_one_name_per_stage() -> None:
    """``auto`` is written as one name per stage; a tool that changes the
    stages applies the rule again and keeps the single names."""

    def simulation(*days: float) -> dict[str, Any]:
        return {
            "block_array": [{"duration": 24.0 * d} for d in days],
            "stage_array": [
                {"first_block": k, "count_block": 1, "period_hours": 24.0}
                for k in range(len(days))
            ],
        }

    sim = simulation(7, 10, 31)
    sim["stage_array"].append({"first_block": 0, "count_block": 3})
    sim["stage_array"].append({"active": 0})
    names = ["first_last", "first_last", "last", ""]
    assert stage_bounds(sim) == names
    system: dict[str, Any] = {
        "reservoir_array": [
            {"name": "COLBUN", "periodic_bounds": "auto"},
            {"name": "ELTORO", "periodic_bounds": "none"},
            {"name": "PANGUE", "daily_cycle": True},
            {"name": "RALCO"},
        ]
    }
    assert resolve_auto_bounds(system, sim) == ["COLBUN"]
    colbun, toro, pangue, ralco = system["reservoir_array"]
    assert colbun["periodic_bounds"] == names
    assert toro["periodic_bounds"] == "none"
    assert "periodic_bounds" not in ralco

    model: dict[str, Any] = {"periodic_storage": True}
    planning = {
        "options": {"model_options": model},
        "simulation": simulation(28),
        "system": system,
    }
    assert refresh_auto_bounds(planning) == ["COLBUN", "RALCO"]
    assert colbun["periodic_bounds"] == ralco["periodic_bounds"] == ["last"]
    assert toro["periodic_bounds"] == "none"
    assert "periodic_bounds" not in pangue
    # a model option is a choice: the reservoirs with no value follow it
    del ralco["periodic_bounds"]
    model["reservoir_periodic_bounds"] = "first_last"
    assert refresh_auto_bounds(planning) == ["COLBUN"]
    # no periodic stage, or no periodic storage: nothing to write
    planning["simulation"]["stage_array"][0]["periodic"] = False
    refresh_auto_bounds(planning)
    assert "periodic_bounds" not in colbun
    assert refresh_auto_bounds({"system": system}) == []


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


@pytest.mark.parametrize("typical", ["auto", "off"])
def test_cyclic_reservoir_only_with_typical_days(
    tmp_path: Path, typical: str, caplog: pytest.LogCaptureFixture
) -> None:
    """Cyclic at the PLP initial volume on typical-day stages; on plain load
    blocks a reservoir as in PLP, also for an explicit list, with one large
    warning."""
    src = tmp_path / "src"
    shutil.copytree(_PLP_MIN_RESERVOIR, src)
    for name, old, new in (
        ("plpblo.dat", "001      001    001    001", "001      360    001    001"),
        ("plpeta.dat", "F        2 ", "F      720 "),
    ):
        text = (src / name).read_text(encoding="utf-8")
        assert old in text
        (src / name).write_text(text.replace(old, new), encoding="utf-8")
    argv = ["x", "--typical-day-volume", typical]
    argv += ["--daily-cycle-reservoirs", "Reservoir1"]
    out = tmp_path / "o"
    out.mkdir()
    opts = build_options(make_parser().parse_args(argv)) | {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "c.json",
        "hydrologies": "1",
    }
    with caplog.at_level("WARNING"):
        convert_plp_case(opts)
    case = json.loads((out / "c.json").read_text())
    (rsv,) = case["system"]["reservoir_array"]
    assert rsv["eini"] == pytest.approx(500.0)
    if typical == "auto":
        assert rsv["daily_cycle"] is True and rsv["use_state_variable"] is False
        assert not {"efin", "efin_cost"} & set(rsv)
        assert "NOT CYCLIC" not in caplog.text
    else:
        assert not {"daily_cycle", "use_state_variable", "spill_mode"} & set(rsv)
        assert rsv["efin"] == pytest.approx(400.0)
        assert caplog.text.count("Reservoir1: NOT CYCLIC") == 1

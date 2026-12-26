"""Cyclic reservoirs and the agreements left out of the uninodal levels."""

from __future__ import annotations

import json
import logging
import os
import re
import subprocess
from datetime import date
from pathlib import Path
from typing import Any

import pytest

from gtopt_daily.irrigation import add_daily_electric_limit
from gtopt_daily.builder import BuildOptions, build_case, set_cyclic_reservoirs
from gtopt_daily.coarsen import coarsen_case
from gtopt_daily.irrigation import DAILY_ELECTRIC_ROW
from gtopt_daily.main import DAILY_LEGACY_PROFILES, build_parser
from gtopt_shared.case_files import load_case_planning

from .synth import write_base

DAY = date(2026, 1, 5)

_PAIR = ["laja_water_rights.json", "laja.pampl"]


def _reservoirs() -> dict[str, Any]:
    return {
        "reservoir_array": [
            {"name": "PANGUE", "eini": 5.0, "efin": 5.0},
            {"name": "POND", "eini": 1.0, "daily_cycle": True},
            {"name": "RALCO", "eini": 9.0},
        ]
    }


def test_pangue_is_circular_over_the_week(caplog: pytest.LogCaptureFixture) -> None:
    system = _reservoirs()
    with caplog.at_level(logging.WARNING):
        assert set_cyclic_reservoirs(system, 7, "week", "PANGUE") == ["PANGUE", "POND"]
    assert "PANGUE has a volume state" in caplog.text
    pangue, pond, ralco = system["reservoir_array"]
    close = ["none"] * 6 + ["equal"]
    assert pangue == {
        "name": "PANGUE",
        "daily_cycle": True,
        "use_state_variable": False,
        "cycle_close": close,
    }
    assert pond["cycle_close"] == close and "eini" not in pond
    assert ralco == {"name": "RALCO", "eini": 9.0}


def test_equal_keeps_the_close_per_stage_and_none_the_base() -> None:
    system = _reservoirs()
    assert set_cyclic_reservoirs(system, 7, "equal", "none") == ["POND"]
    assert system == _reservoirs()


def _base(d: Path, *, own_files: bool = True) -> Path:
    path = write_base(d)
    case = json.loads(path.read_text())
    case["options"]["model_options"]["use_single_bus"] = False
    right = {"uid": 1, "name": "laja_vol", "reservoir": 1, "eini": 3.0, "emax": 9.0}
    if own_files:
        (d / "laja.pampl").write_text(
            'constraint laja_rule: volume_right("laja_vol").extraction <= 100;\n'
        )
        (d / _PAIR[0]).write_text(
            json.dumps(
                {
                    "system": {
                        "volume_right_array": [right],
                        "user_constraint_files": ["laja.pampl"],
                    }
                }
            )
        )
        case["system"]["system_files"] = [_PAIR[0]]
    else:
        case["system"]["volume_right_array"] = [right]
    path.write_text(json.dumps(case))
    return d


def _excluded(case: dict[str, Any]) -> dict[str, Any]:
    levels = case["options"]["cascade_options"]["level_array"]
    return {lv["name"]: lv["exclude_files"] for lv in levels if "exclude_files" in lv}


def test_uninodal_levels_leave_the_agreements_out(tmp_path: Path) -> None:
    base, out = _base(tmp_path / "b"), tmp_path / "o"
    rep = build_case(base, out, DAY, None, BuildOptions(name="t"))
    assert rep["levels_without_agreements"] == ["warmup", "uninodal"]
    main = json.loads((out / "t.json").read_text())
    assert _excluded(main) == {"warmup": _PAIR, "uninodal": _PAIR}
    assert main["system"]["system_files"] == _PAIR[:1]
    assert not main["system"]["volume_right_array"]
    # the case as gtopt reads it is complete
    system = load_case_planning(out / "t.json")["system"]
    assert [v["name"] for v in system["volume_right_array"]] == ["laja_vol"]
    assert "laja.pampl" in system["user_constraint_files"]


def test_coarsen_keeps_the_agreement_files(tmp_path: Path) -> None:
    """The block version of the case leaves the same files out."""
    base, out, blocks = _base(tmp_path / "b"), tmp_path / "o", tmp_path / "c"
    build_case(base, out, DAY, None, BuildOptions(name="t"))
    coarsen_case(out / "t.json", blocks, "0,6,8,13,18,23", name="t")
    main = json.loads((blocks / "t.json").read_text())
    assert _excluded(main) == {"warmup": _PAIR, "uninodal": _PAIR}
    assert main["system"]["system_files"] == _PAIR[:1]
    system = load_case_planning(blocks / "t.json")["system"]
    assert [v["name"] for v in system["volume_right_array"]] == ["laja_vol"]


def test_agreements_kept_in_every_level_by_option(tmp_path: Path) -> None:
    base, out = _base(tmp_path / "b"), tmp_path / "o"
    opts = BuildOptions(name="t", cascade_exclude_agreements=False)
    assert build_case(base, out, DAY, None, opts)["levels_without_agreements"] == []
    main = json.loads((out / "t.json").read_text())
    assert not _excluded(main) and main["system"]["system_files"] == _PAIR[:1]


def test_agreements_inside_the_main_json_warn(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    base = _base(tmp_path / "b", own_files=False)
    with caplog.at_level(logging.WARNING):
        rep = build_case(base, tmp_path / "o", DAY, None, BuildOptions(name="t"))
    assert rep["levels_without_agreements"] == []
    assert "convert the base again" in caplog.text


def _maule_base(d: Path, limit: str = "") -> Path:
    """The base with a Maule file pair: two electric rights, one of irrigation."""
    base = _base(d)
    names = ("elec_a", "elec_b", "riego")
    rights = [
        {
            "uid": k + 1,
            "name": name,
            "direction": -1,
            "target": 0.0,
            "fmax": 500.0,
            "use_average": True,
        }
        for k, name in enumerate(names)
    ]
    (d / "maule_water_rights.json").write_text(
        json.dumps(
            {
                "system": {
                    "flow_right_array": rights,
                    "user_constraint_files": ["maule.pampl"],
                }
            }
        )
    )
    (d / "maule.pampl").write_text(
        limit
        + """
constraint maule_ledger_elec_mensual "Monthly counter":
  volume_right('laja_vol').extraction = flow_right('elec_a').flow
    + flow_right('elec_b').flow;
"""
    )
    path = next(
        p for p in d.glob("*.json") if "simulation" in json.loads(p.read_text())
    )
    case = json.loads(path.read_text())
    case["system"]["system_files"].append("maule_water_rights.json")
    path.write_text(json.dumps(case))
    return base


def _daily_rows(system: dict[str, Any]) -> list[dict[str, Any]]:
    rows = system.get("user_constraint_array", [])
    return [r for r in rows if r["name"] == DAILY_ELECTRIC_ROW]


def test_maule_electric_extraction_has_a_daily_limit(tmp_path: Path) -> None:
    """One row per day in the PCP week, in the file of the agreement."""
    base, out = _maule_base(tmp_path / "b"), tmp_path / "o"
    rep = build_case(base, out, DAY, None, BuildOptions(name="t"))
    assert rep["maule_daily_electric"] == pytest.approx(30.0)
    main = json.loads((out / "t.json").read_text())
    assert not _daily_rows(main["system"])  # the uninodal levels do not read it
    (row,) = _daily_rows(load_case_planning(out / "t.json")["system"])
    assert row["expression"] == (
        "flow_right('elec_a').flow + flow_right('elec_b').flow <= 720"
    )
    assert row["daily_sum"] is True and row["constraint_type"] == "energy"
    stages = main["simulation"]["stage_array"]
    assert row["active_stages"] == [int(s.get("chronological", False)) for s in stages]
    assert 0 < sum(row["active_stages"]) < len(stages)

    # The block version keeps the limit of the same days.
    blocks = tmp_path / "c"
    coarsen_case(out / "t.json", blocks, "0,6,8,13,18,23", name="t")
    assert _daily_rows(load_case_planning(blocks / "t.json")["system"])


def test_maule_daily_limit_of_an_older_case(tmp_path: Path) -> None:
    """Agreements inside the main JSON: the row is added all the same."""
    text = (
        "constraint maule_ledger_elec_mensual:\n"
        "  volume_right('m').extraction = flow_right('e').flow;\n"
    )
    (tmp_path / "maule.pampl").write_text(text, encoding="utf-8")
    system: dict = {"user_constraint_files": ["maule.pampl", "gone.pampl"]}
    files, value = add_daily_electric_limit(system, (), tmp_path, [True, False])
    assert not files and value == pytest.approx(30.0)
    (row,) = system["user_constraint_array"]
    assert row["expression"] == "flow_right('e').flow <= 720"
    assert row["active_stages"] == [1, 0]


def test_maule_daily_limit_of_the_case(tmp_path: Path) -> None:
    """A case with its own maximum keeps it."""
    base = _maule_base(tmp_path / "b", "param gasto_elec_dia_max = 25.0;")
    rep = build_case(base, tmp_path / "o", DAY, None, BuildOptions(name="t"))
    assert rep["maule_daily_electric"] == pytest.approx(25.0)


def test_maule_daily_limit_off(tmp_path: Path) -> None:
    base, out = _maule_base(tmp_path / "b"), tmp_path / "o"
    opts = BuildOptions(name="t", maule_daily_electric=False)
    assert "maule_daily_electric" not in build_case(base, out, DAY, None, opts)
    assert not _daily_rows(load_case_planning(out / "t.json")["system"])


def test_no_daily_limit_without_the_maule_or_without_days(tmp_path: Path) -> None:
    base = _base(tmp_path / "b")
    rep = build_case(base, tmp_path / "o", DAY, None, BuildOptions(name="t"))
    assert rep["maule_daily_electric"] is None
    assert add_daily_electric_limit({}, (), tmp_path, [False, False]) == ((), None)


def test_cli() -> None:
    args = build_parser().parse_args(
        ["build", "--date", "2026-01-05", "--plp-case", "b", "-o", "o"]
    )
    assert args.daily_cycle_reservoirs == "PANGUE,PEHUENCHE"
    assert args.cascade_exclude_agreements is True
    cen = {t.dest: t.value for t in DAILY_LEGACY_PROFILES["cen"]}
    assert cen["daily_cycle_reservoirs"] == "none"


@pytest.mark.integration
def test_gtopt_solves_the_uninodal_levels_without_agreements(tmp_path: Path) -> None:
    """The compiled gtopt drops the files on those two levels only."""
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    out = tmp_path / "o"
    opts = BuildOptions(name="t", lp_iterations=1)
    build_case(_base(tmp_path / "b"), out, DAY, None, opts)
    proc = subprocess.run(
        [exe, "t.json", "--solver", "highs"],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    logs = "".join(p.read_text() for p in (out / "results" / "logs").glob("gtopt*.log"))
    levels = re.findall(r"Cascade \[(\w+)\]: exclude_files", logs)
    assert levels == ["warmup", "uninodal"]

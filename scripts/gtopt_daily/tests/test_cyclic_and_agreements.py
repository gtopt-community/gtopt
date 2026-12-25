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

from gtopt_daily.builder import BuildOptions, build_case, set_cyclic_reservoirs
from gtopt_daily.coarsen import coarsen_case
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

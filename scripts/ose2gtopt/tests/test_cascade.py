# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--method cascade`` (``ose2gtopt.cascade``)."""

from __future__ import annotations

import json
import os
import resource
import subprocess
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from ose2gtopt.builder import Schedules
from ose2gtopt.cascade import (
    LEVEL_NAMES,
    CascadeSpec,
    cascade_options,
    changed_tables,
    copy_build,
    level_names,
    parse_level_iterations,
)
from ose2gtopt.main import main
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line, _write_plp

BASE = {
    "model_options": {"use_kirchhoff": True, "use_line_losses": True},
    "sddp_options": {"max_iterations": 30},
}


def _levels(opts: dict[str, Any]) -> list[dict[str, Any]]:
    levels: list[dict[str, Any]] = opts["level_array"]
    return levels


def test_level_structure() -> None:
    spec = CascadeSpec(iterations=parse_level_iterations(None, 30), scenarios=34)
    opts = cascade_options(spec, BASE, {"L1": "c.L1.json", "L2": "c.L2.json"})
    levels = _levels(opts)
    assert [lv["name"] for lv in levels] == level_names(spec.levels)
    assert [lv["uid"] for lv in levels] == [1, 2, 3, 4]
    assert len(levels) == 4
    l0, l1, l2, l3 = levels[0], levels[1], levels[2], levels[3]
    assert l0["model_options"] == {"use_single_bus": True, "lossless": True}
    assert l1["model_options"] == {
        "use_single_bus": False,
        "use_kirchhoff": False,
        "use_line_losses": False,
        "lossless": True,
    }
    assert (
        l2["model_options"]["use_kirchhoff"] and l3["model_options"]["use_line_losses"]
    )
    assert l3["model_options"]["use_single_bus"] is False
    # system files only on the reduced levels
    assert l1["system_file"] == "c.L1.json" and l2["system_file"] == "c.L2.json"
    assert "system_file" not in l0 and "system_file" not in l3
    # caps: L0 / L3 the final cap, L1 / L2 half; the budget is their sum
    assert [lv["sddp_options"]["max_iterations"] for lv in levels] == [30, 15, 15, 30]
    assert opts["sddp_options"]["max_iterations"] == 90
    # apertures: 1 head, 34 // 4 and 34 // 2 strata, all on L3
    assert l0["sddp_options"]["num_apertures"] == 1
    assert l0["sddp_options"]["aperture_selection_mode"] == "head"
    assert l1["sddp_options"]["num_apertures"] == 8
    assert l2["sddp_options"]["num_apertures"] == 17
    assert "num_apertures" not in l3["sddp_options"]
    # cut inheritance: relaxations kept for good, L2 forgotten after N
    assert "transition" not in l0
    assert l1["transition"] == {"inherit_optimality_cuts": -1}
    assert l2["transition"] == {"inherit_optimality_cuts": -1}
    assert l3["transition"] == {"inherit_optimality_cuts": 5}


@pytest.mark.parametrize("case_lossless", [None, False, True])
def test_every_level_states_lossless(case_lossless: bool | None) -> None:
    """Levels inherit model_options cumulatively: each one states lossless.

    L0 / L1 are lossless relaxations; L2 / L3 follow the case (false by
    default), so the relaxations' lossless never reaches the final level.
    """
    model: dict[str, Any] = dict(BASE["model_options"])
    if case_lossless is not None:
        model["lossless"] = case_lossless
    spec = CascadeSpec(iterations=parse_level_iterations(None, 30), scenarios=4)
    levels = _levels(
        cascade_options(
            spec, {"model_options": model}, {"L1": "c.L1.json", "L2": "c.L2.json"}
        )
    )
    final = bool(case_lossless)
    assert [lv["model_options"]["lossless"] for lv in levels] == [
        True,
        True,
        final,
        final,
    ]


def test_level_subsets() -> None:
    caps = parse_level_iterations("L0=4, l2=3", 10)
    assert caps == {"L0": 4, "L1": 5, "L2": 3, "L3": 10}
    # a one-iteration probe: L0's minimum never exceeds its cap
    one = CascadeSpec(iterations=parse_level_iterations("L0=1", 10))
    first = _levels(cascade_options(one, BASE, {}))[0]["sddp_options"]
    assert first["min_iterations"] == first["max_iterations"] == 1
    spec = CascadeSpec(levels=("L2", "L0", "L1"), iterations=caps, forget=2)
    assert spec.levels == ("L0", "L1", "L2") and spec.reduced() == ["L1", "L2"]
    levels = _levels(cascade_options(spec, BASE, {}))
    assert [lv["name"] for lv in levels] == [
        "uninodal",
        "reduced_transport",
        "reduced_flowgates",
    ]
    # without L2 the full level follows a relaxation: cuts kept for good
    spec = CascadeSpec(levels=("L0", "L1", "L3"), iterations=caps)
    assert _levels(cascade_options(spec, BASE, {}))[-1]["transition"] == {
        "inherit_optimality_cuts": -1
    }
    spec = CascadeSpec(levels=("L2", "L3"), iterations=caps, forget=2)
    assert _levels(cascade_options(spec, BASE, {}))[-1]["transition"] == {
        "inherit_optimality_cuts": 2
    }
    for bad in ({"levels": ("L4",)}, {"levels": ()}, {"levels": ("L0", "L0")}):
        with pytest.raises(ValueError, match="cascade levels"):
            CascadeSpec(iterations=caps, **bad)
    with pytest.raises(ValueError, match="forgetting"):
        CascadeSpec(iterations=caps, forget=0)
    keep = CascadeSpec(levels=("L2", "L3"), iterations=caps, forget=-1)
    assert _levels(cascade_options(keep, BASE, {}))[-1]["transition"] == {
        "inherit_optimality_cuts": -1
    }
    with pytest.raises(ValueError, match="caps"):
        CascadeSpec(iterations={"L0": 0})
    with pytest.raises(ValueError, match="expected"):
        parse_level_iterations("L5=3", 10)
    with pytest.raises(ValueError, match="expected"):
        parse_level_iterations("L1", 10)


def test_copy_build_and_changed_tables() -> None:
    build = _build(
        [_bus(1, "A 220"), _bus(2, "B 220")],
        [_line(1, "A 220", "B 220", 10.0, tmax_ab="tmax_ab")],
    )
    build.schedules.add("Line", "tmax_ab", 1, 100.0, stage=1, block=1)
    build.schedules.add("Demand", "lmax", 1, 5.0, stage=1, block=1)
    copy = copy_build(build)
    assert changed_tables(build.schedules, copy.schedules) == []
    copy.schedules.cols[("Line", "tmax_ab")]["value"][0] = 50.0
    copy.schedules.add("UserConstraint", "rhs", 1, 7.0, stage=1, block=1)
    copy.planning["system"]["bus_array"].pop()
    # the copy is independent
    assert build.schedules.cols[("Line", "tmax_ab")]["value"] == [100.0]
    assert len(build.planning["system"]["bus_array"]) == 2
    assert changed_tables(build.schedules, copy.schedules) == [
        ("Line", "tmax_ab"),
        ("UserConstraint", "rhs"),
    ]
    other = Schedules()
    other.cols[("Demand", "lmax")]["uid"].append(1)
    assert changed_tables(build.schedules, other) == [("Demand", "lmax")]


def _cascade_case(tmp_path: Path, flat_dir: Path, *extra: str) -> Path:
    plp = _write_plp(
        tmp_path / "plp",
        ["Norte220", "Sur154"],
        ["'Norte220->Sur154'  150.0  140.0  1  2  220.0  1.0  10.0  T  3  T"],
    )
    out = tmp_path / "casc"
    argv = [
        "convert",
        str(flat_dir),
        "-o",
        str(out),
        "--last-stage",
        "2007-03",
        "--simulations",
        "2",
        "--max-iterations",
        "4",
        "--method",
        "cascade",
        "--reduce-network",
        "plp",
        "--plp",
        str(plp),
        *extra,
    ]
    assert main(argv) == 0
    return out


def test_convert_cascade(tmp_path: Path, flat_dir: Path) -> None:
    out = _cascade_case(tmp_path, flat_dir)
    plan = json.loads((out / "casc.json").read_text())
    opts = plan["options"]
    assert opts["method"] == "cascade"
    levels = opts["cascade_options"]["level_array"]
    assert [lv.get("system_file") for lv in levels] == [
        None,
        "casc.L1.json",
        "casc.L2.json",
        None,
    ]
    # the main case is the full network
    full_buses = {b["name"] for b in plan["system"]["bus_array"]}
    assert len(full_buses) > 2
    for tag in ("L1", "L2"):
        level = json.loads((out / f"casc.{tag}.json").read_text())
        assert set(level) == {"system"}
        names = sorted(b["name"] for b in level["system"]["bus_array"])
        assert names == ["Norte 220", "Sur 154"]
        report = json.loads((out / tag / "reduce_plp_report.json").read_text())
        # every schedule a level changed is its own file, and the level's
        # elements point at it
        for entry in report["equivalents"]["level_schedules"]:
            cls, stem = entry.split("/")
            assert stem.startswith(f"{tag}_")
            table = pq.read_table(out / cls / f"{stem}.parquet")
            assert table.num_rows > 0
        # every stem the level uses names a table that exists (its own, or
        # the full case's when the level did not change it)
        for arr, items in level["system"].items():
            if not isinstance(items, list):
                continue
            cls = "".join(w.title() for w in arr.removesuffix("_array").split("_"))
            for item in items:
                for key, val in item.items():
                    if isinstance(val, str) and (out / cls / f"{val}.parquet").exists():
                        continue
                    if isinstance(val, str) and key in ("tmax_ab", "lmax", "rhs"):
                        raise AssertionError(f"{tag} {arr} {key}={val}: no table")
        # state elements keep their uids
        assert [r["uid"] for r in level["system"]["reservoir_array"]] == [
            r["uid"] for r in plan["system"]["reservoir_array"]
        ]
    # L1 is a corridor relaxation: no flowgates, no Kron report
    l1 = json.loads((out / "L1" / "reduce_plp_report.json").read_text())
    assert "kron" not in l1["equivalents"]
    l2 = json.loads((out / "L2" / "reduce_plp_report.json").read_text())
    assert "kron" in l2["equivalents"]


def test_convert_cascade_options(tmp_path: Path, flat_dir: Path) -> None:
    out = _cascade_case(
        tmp_path,
        flat_dir,
        "--cascade-levels",
        "L0,L3",
        "--cascade-iterations",
        "L0=2",
    )
    plan = json.loads((out / "casc.json").read_text())
    levels = plan["options"]["cascade_options"]["level_array"]
    assert [lv["name"] for lv in levels] == ["uninodal", "full_network"]
    assert not (out / "casc.L1.json").exists()
    assert levels[0]["sddp_options"]["max_iterations"] == 2
    base = [
        "convert",
        str(flat_dir),
        "-o",
        str(tmp_path / "x"),
        "--last-stage",
        "2007-02",
        "--method",
        "cascade",
    ]
    # L1 / L2 need the PLP reduction
    assert main(base) == 2
    plp = _write_plp(tmp_path / "plp2", ["Norte220"], [])
    gates = ["--reduce-network", "plp", "--plp", str(plp), "--flowgates", "iterate"]
    assert main([*base, *gates]) == 2


def _gtopt_bin() -> str | None:
    found = os.environ.get("GTOPT_BIN")
    return found if found and Path(found).is_file() else None


@pytest.mark.integration
@pytest.mark.parametrize("levels", ["L0,L1,L2", "L0,L1,L3"])
def test_cascade_solves_with_highs(tmp_path: Path, flat_dir: Path, levels: str) -> None:
    # level subsets without cut forgetting (inherit -1 on every transition)
    binary = _gtopt_bin()
    if binary is None:
        pytest.skip("GTOPT_BIN not set")
    out = _cascade_case(tmp_path, flat_dir, "--cascade-levels", levels)
    _soft, hard = resource.getrlimit(resource.RLIMIT_CORE)
    resource.setrlimit(resource.RLIMIT_CORE, (hard, hard))
    done = subprocess.run(  # noqa: S603 - argument list, no shell
        [binary, "casc.json", "--solver", "highs"],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stdout[-3000:] + done.stderr[-3000:]
    log = (out / "results" / "logs" / "gtopt_1.log").read_text(encoding="utf-8")
    for level in levels.split(","):
        assert f"Cascade [{LEVEL_NAMES[level]}]" in log
    for level in ("L1", "L2"):
        if level in levels:
            assert f"swapped system from 'casc.{level}.json'" in log
    assert "transferred" in log
    assert (out / "results" / "Bus").is_dir()

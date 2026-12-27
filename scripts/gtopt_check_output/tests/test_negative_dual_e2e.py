# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: the classic 3-bus loop negative LMP, solved by gtopt.

Three buses on a loop with equal reactances (the textbook DC-OPF example
of Kirschen & Strbac, *Fundamentals of Power System Economics*, ch. 6):
a cheap unit at b1 (10 $/MWh), an expensive one at b3 (100 $/MWh) with
the 300 MW load, and the b2-b3 line limited to 50 MW.  One third of the
b1 injection flows over b1-b2-b3, so b1 is capped at 150 MW; the shadow
price of the b2-b3 limit is 270 $/MWh and the empty bus b2 prices at
``100 - (2/3)·270 = -80`` $/MWh: KVL angular coupling, class A.

A must-run unit at b2 (pmin 20 MW) turns that cell into class B (the
binding element is the unit), still flagged as KVL-coupled.

Runs the compiled gtopt (``GTOPT_BIN``, else the in-tree build); skipped
without one.
"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_output._checks import run_all_checks


def _gtopt_binary() -> Path | None:
    env = os.environ.get("GTOPT_BIN")
    if env and Path(env).is_file() and os.access(env, os.X_OK):
        return Path(env)
    candidate = Path(__file__).resolve().parents[3] / "build" / "standalone" / "gtopt"
    if candidate.is_file() and os.access(candidate, os.X_OK):
        return candidate
    return None


def _case(must_run: bool) -> dict[str, Any]:
    gens: list[dict[str, Any]] = [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0, "pmax": 1000.0},
        {"uid": 3, "name": "g3", "bus": "b3", "gcost": 100.0, "pmax": 1000.0},
    ]
    if must_run:
        gens.append(
            {
                "uid": 2,
                "name": "g2",
                "bus": "b2",
                "gcost": 5.0,
                "pmin": 20.0,
                "pmax": 20.0,
            }
        )

    def line(uid: int, a: str, b: str, tmax: float) -> dict[str, Any]:
        return {
            "uid": uid,
            "name": f"l{a[1:]}_{b[1:]}",
            "bus_a": a,
            "bus_b": b,
            "reactance": 0.1,
            "tmax_ab": tmax,
            "tmax_ba": tmax,
        }

    return {
        "options": {
            "output_format": "parquet",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "demand_fail_cost": 1000.0,
                "scale_objective": 1.0,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "loop3",
            "bus_array": [
                {"uid": 1, "name": "b1"},
                {"uid": 2, "name": "b2"},
                {"uid": 3, "name": "b3"},
            ],
            "generator_array": gens,
            "demand_array": [{"uid": 1, "name": "d3", "bus": "b3", "lmax": 300.0}],
            "line_array": [
                line(1, "b1", "b2", 1000.0),
                line(2, "b2", "b3", 50.0),
                line(3, "b1", "b3", 1000.0),
            ],
        },
    }


def _checks(tmp_path: Path, planning: dict[str, Any]) -> Any:
    """Report of the checks on *planning*, solved by gtopt."""
    binary = _gtopt_binary()
    assert binary is not None
    (tmp_path / "c.json").write_text(json.dumps(planning), encoding="utf-8")
    proc = subprocess.run(
        [str(binary), "c.json", "-d", "output"],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    return run_all_checks(tmp_path / "output", planning)


@pytest.mark.integration
@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
@pytest.mark.parametrize("must_run", [False, True])
def test_three_bus_loop_attribution(tmp_path: Path, must_run: bool) -> None:
    report = _checks(tmp_path, _case(must_run))
    neg = report.indicators["negative_duals"]
    assert neg["status"] == "WARN"
    assert neg["neg_cells"] == 1
    assert neg["magnitude"]["min"] == pytest.approx(-80.0, abs=1e-3)
    assert neg["magnitude"]["min_at"]["name"] == "b2"
    attr = neg["attribution"]
    if must_run:
        assert attr["classes"]["B"]["cells"] == 1
        assert attr["classes"]["B"]["kvl_also"] == 1
        assert attr["b_causes"][0]["element"] == "generator g2"
    else:
        assert attr["classes"]["A"]["cells"] == 1
        assert [x["name"] for x in attr["a_lines"]] == ["l2_3"]


_CORRIDOR = {"uid": 7, "name": "corridor"}


@pytest.mark.integration
@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
@pytest.mark.parametrize(
    ("array", "row", "kind", "price"),
    [
        (
            "user_constraint_array",
            {"expression": "line('l2_3').flow <= 50"},
            "user constraint",
            -80.0,
        ),
        ("flowgate_array", {"lines": ["l2_3"], "max_flow": 50}, "flowgate", -80.0),
        (
            "flowgate_array",
            {"lines": [2], "coefficients": [-2.0], "min_flow": -100},
            "flowgate",
            -80.0,
        ),
        # A price below the dual of the hard limit (270): the flow passes it.
        (
            "flowgate_array",
            {"lines": ["l2_3"], "max_flow": 50, "penalty": 200},
            "flowgate",
            10.0 - 200.0 / 3.0,
        ),
    ],
)
def test_the_same_limit_as_user_constraint_or_flowgate(
    tmp_path: Path, array: str, row: dict, kind: str, price: float
) -> None:
    planning = _case(False)
    planning["system"]["line_array"][1].update(tmax_ab=1000.0, tmax_ba=1000.0)
    planning["system"][array] = [{**_CORRIDOR, **row}]
    report = _checks(tmp_path, planning)
    split = report.indicators["negative_duals"]["price_split"]
    (cause,) = split["causes"]
    assert (cause["kind"], cause["element"]) == (kind, "corridor")
    assert cause["min"] == pytest.approx(price, abs=1e-3)
    assert split["residual"]["max"] == pytest.approx(0.0, abs=1e-6)
    loaded = [f.message for f in report.findings if "flowgate(s) with" in f.message]
    assert loaded == (
        ["1 flowgate(s) with utilization > 90%"] if kind == "flowgate" else []
    )


@pytest.mark.integration
@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
def test_unit_held_by_the_output_range_of_its_reserve(tmp_path: Path) -> None:
    """g2 (10 USD/MWh) must run at 40 MW to give 10 MW of reserve, so a
    unit that pays 5 USD/MWh to run is cut back and sets the price."""
    planning = _case(False)
    system = planning["system"]
    system["generator_array"] = [
        {"uid": 1, "name": "g1", "bus": "b3", "gcost": -5.0, "pmax": 1000.0},
        {"uid": 2, "name": "g2", "bus": "b3", "gcost": 10.0, "pmax": 100.0},
    ]
    system["reserve_zone_array"] = [{"uid": 1, "name": "up", "urreq": 10.0}]
    system["reserve_provision_array"] = [
        {
            "uid": 4,
            "name": "r2",
            "generator": "g2",
            "reserve_zones": ["up"],
            "urmax": 10.0,
            "output_min": 40.0,
        }
    ]
    report = _checks(tmp_path, planning)
    causes = report.indicators["negative_duals"]["attribution"]["b_causes"]
    found = {(c["kind"], c["element"]) for c in causes}
    assert (
        "reserve-driven must-run",
        "generator g2 (output_min of its reserve)",
    ) in found

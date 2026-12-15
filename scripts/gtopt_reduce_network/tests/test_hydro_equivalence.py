# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exactness of hydro-reduce: the original and the reduced case solve to
the same objective, and the recovered per-plant dispatch equals the
original one.

Skipped unless ``GTOPT_BIN`` names a gtopt binary (HiGHS, one thread).

The case: two buses joined by a 40 MW line, a reservoir ``R`` feeding the
run-of-river chain ``T0 -> J1 -(W1)-> J2 -> T1 -> J3 -> T2 -> J4``, the
downstream plants on the far bus, thermal units of different cost on each
bus and a demand that changes per block, so the dispatch is unique.
"""

from __future__ import annotations

import csv
import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.output_reader import open_results

from gtopt_reduce_network._hydro_recover import recover_hydro
from gtopt_reduce_network._hydro_reduce import HydroReduceConfig, reduce_hydro
from gtopt_reduce_network.tests.hydro_cases import chain_system

pytestmark = pytest.mark.integration

_LOADS_B1 = [30.0, 80.0, 50.0, 110.0]
_LOADS_B2 = [40.0, 90.0, 20.0, 120.0]


def equivalence_case(*, two_buses: bool = True) -> dict[str, Any]:
    """The full (unreduced) case."""
    system = chain_system(two_buses=two_buses)
    system["junction_array"][-1].pop("drain_cost")  # a free terminal drain
    rsv = system["reservoir_array"][0]
    rsv.update({"eini": 0.4, "efin": 0.2, "emax": 0.6, "capacity": 0.6})
    buses = [{"uid": 1, "name": "b1"}] + (
        [{"uid": 2, "name": "b2"}] if two_buses else []
    )
    system["bus_array"] = buses
    if two_buses:
        system["line_array"] = [
            {
                "uid": 1,
                "name": "l12",
                "bus_a": "b1",
                "bus_b": "b2",
                "reactance": 0.05,
                "tmax_ab": 40.0,
                "tmax_ba": 40.0,
            }
        ]
    far = "b2" if two_buses else "b1"
    system["generator_array"] += [
        {"uid": 11, "name": "th1", "bus": "b1", "gcost": 30.0, "pmax": 70.0},
        {"uid": 12, "name": "th2", "bus": far, "gcost": 55.0, "pmax": 200.0},
        {"uid": 13, "name": "th3", "bus": "b1", "gcost": 90.0, "pmax": 200.0},
    ]
    system["demand_array"] = [
        {"uid": 1, "name": "d1", "bus": "b1", "lmax": [_LOADS_B1]},
        {"uid": 2, "name": "d2", "bus": far, "lmax": [_LOADS_B2]},
    ]
    n = len(_LOADS_B1)
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "parquet",
            "model_options": {
                "use_single_bus": not two_buses,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
                "spill_om_cost": 0.1,
            },
        },
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(n)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": n}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {"name": "hydro_chain", **system},
    }


def solve(gtopt_bin: str, case: dict[str, Any], work: Path, name: str) -> Path:
    """Write @p case, solve it with HiGHS (one thread); return the output dir."""
    work.mkdir(parents=True, exist_ok=True)
    path = work / f"{name}.json"
    path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    out = work / f"out_{name}"
    subprocess.run(  # noqa: S603 - argument list, no shell
        [
            gtopt_bin,
            str(path),
            "--solver",
            "highs",
            "--set",
            f"output_directory={out}",
            "--set",
            "output_precision=full",
            "--set",
            "solver_options.threads=1",
        ],
        check=True,
        timeout=300,
    )
    return out


def objective(out: Path) -> float:
    with (out / "solution.csv").open(encoding="utf-8", newline="") as f:
        return sum(float(r["obj_value"]) for r in csv.DictReader(f))


def stream(out: Path, stem: str) -> dict[tuple[int, int], float]:
    """``(uid, block) -> value``; the long format drops exact zeros."""
    df = open_results(out).read_pandas(stem)
    if df is None:
        return {}
    return {
        (int(u), int(b)): float(v)
        for u, b, v in zip(df["uid"], df["block"], df["value"], strict=True)
    }


def compare(
    gtopt_bin: str, work: Path, *, two_buses: bool, mode: str
) -> dict[str, Any]:
    """Solve full and reduced, recover; return the comparison numbers."""
    full = equivalence_case(two_buses=two_buses)
    res = reduce_hydro(
        full, HydroReduceConfig(pass_through=True, ror_series=True, ror_mode=mode)
    )
    out_full = solve(gtopt_bin, full, work, "full")
    out_red = solve(gtopt_bin, res.planning, work, "reduced")
    rec = recover_hydro(res.mapping(), out_red)
    gen_full = stream(out_full, "Generator/generation_sol")
    gen_red = stream(out_red, "Generator/generation_sol")
    flow_full = stream(out_full, "Turbine/flow_sol")
    recovered = {
        (row.attribute, int(row.uid), int(row.block)): float(row.value)
        for row in rec.values.itertuples()
    }
    gen_err = 0.0
    for uid in (1, 2, 3):
        for block in range(1, len(_LOADS_B1) + 1):
            want = gen_full.get((uid, block), 0.0)
            got = recovered.get(
                ("generation", uid, block), gen_red.get((uid, block), 0.0)
            )
            gen_err = max(gen_err, abs(want - got))
    flow_err = 0.0
    for uid in (2, 3):
        for block in range(1, len(_LOADS_B1) + 1):
            want = flow_full.get((uid, block), 0.0)
            got = recovered.get(("flow", uid, block), 0.0)
            flow_err = max(flow_err, abs(want - got))
    return {
        "mode": mode,
        "two_buses": two_buses,
        "actions": res.summary()["exact_actions"],
        "obj_full": objective(out_full),
        "obj_reduced": objective(out_red),
        "max_gen_error_mw": gen_err,
        "max_flow_error_m3s": flow_err,
        "coupling_residual_mw": rec.certificate["coupling_max_residual_mw"],
        "hydro_mwh_full": sum(v for (u, _), v in gen_full.items() if u <= 3),
    }


@pytest.fixture(name="gtopt_bin", scope="module")
def fixture_gtopt_bin() -> str:
    path = os.environ.get("GTOPT_BIN")
    if not path or not Path(path).exists():
        pytest.skip("GTOPT_BIN not set: hydro equivalence solves skipped")
    return path


@pytest.mark.parametrize(
    ("two_buses", "mode"), [(True, "coupled"), (False, "coupled"), (False, "merged")]
)
def test_hydro_reduce_exact(
    tmp_path: Path, gtopt_bin: str, two_buses: bool, mode: str
) -> None:
    got = compare(gtopt_bin, tmp_path, two_buses=two_buses, mode=mode)
    assert got["actions"] == {"pass_through": 2, "ror_series": 2}
    assert got["obj_reduced"] == pytest.approx(got["obj_full"], rel=1e-9, abs=1e-6)
    assert got["hydro_mwh_full"] > 0.0
    assert got["max_gen_error_mw"] < 1e-6
    assert got["max_flow_error_m3s"] < 1e-6
    assert got["coupling_residual_mw"] < 1e-6


def main(argv: list[str]) -> int:
    """``python -m gtopt_reduce_network.tests.test_hydro_equivalence BIN DIR``:
    run the three comparisons and print them as JSON (for hosts without
    pytest)."""
    gtopt_bin, work = argv[0], Path(argv[1])
    results = [
        compare(gtopt_bin, work / f"{mode}_{nb}", two_buses=nb == 2, mode=mode)
        for nb, mode in ((2, "coupled"), (1, "coupled"), (1, "merged"))
    ]
    print(json.dumps(results, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

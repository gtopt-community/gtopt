# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Ralco outflow limits on real data: the PCP daily budget and a lake day.

Gated on ``$GTOPT_CASES_DIR`` (CEN PCP input data and the PLP 2-year case;
no CEN data in this repo):

* ``RALCOramp_max_e1`` / ``e2`` (``Hydro_MaxRampDay.csv``) are not ramps.
  They are ``Σ_day (U1 + U2) ≤ RHS Day`` [GWh], and the budget is the
  daily inflow plus an allowed net DRAWDOWN of the lake, turned into
  energy: subtracting the inflow leaves a flow that only drifts with the
  (falling) lake level, whatever the inflow does.  That is the
  same kind of limit as PLP's ``plpralco.dat``
  (``ReservoirDischargeLimit``, ``applies_to = net_drawdown``).
* One day of the lake (PCP inflow, volume and efficiency, plpralco curve,
  synthetic peaky load) solved by gtopt with and without
  ``Turbine.flow_ramp``.

Run::

    cd scripts && GTOPT_BIN=<build>/standalone/gtopt python -m pytest \
        -m integration plexos2gtopt/tests/test_ralco_flow_ramp_pcp_integration.py
"""

from __future__ import annotations

import csv
import itertools
import json
import lzma
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.flow_ramp_spec import apply_flow_ramps
from gtopt_shared.testing.built_gtopt import resolve_built_gtopt
from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)
from plexos2gtopt.plexos_loader import PlexosBundle, locate_bundle
from plexos2gtopt.plexos_xml import load_xml
from plp2gtopt.ralco_parser import RalcoParser

_CASE_REL = "chile/daily_scheduling/pcp_2026-04-12"
_PLP_REL = "chile/medium_long_term/plp_2y/source/plpralco.dat.xz"
_CASE = external_case_path(_CASE_REL)
_PLP = external_case_path(_PLP_REL)

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(_CASE is None, reason=missing_case_reason(_CASE_REL)),
]

#: PCP reservoir volumes are in (m³/s)·day.
_CMD_TO_HM3 = 0.0864
_UNITS = ("RALCO_U1", "RALCO_U2")
_THERMAL_COST = 100.0


@pytest.fixture(name="bundle", scope="module")
def _bundle() -> PlexosBundle:
    assert _CASE is not None
    return locate_bundle(Path(next((_CASE / "source").glob("DATOS*.zip*"))))


def _named(bundle: PlexosBundle, table: str, name: str) -> list[float]:
    """VALUE column of a ``NAME,YEAR,MONTH,DAY,PERIOD,VALUE`` table."""
    with Path(bundle.csv(table)).open(encoding="utf-8", newline="") as fh:
        return [float(r[5]) for r in csv.reader(fh) if r and r[0].strip() == name]


def _daily_inflows(bundle: PlexosBundle) -> list[list[float]]:
    """RALCO inflow [m³/s], one list per calendar day of the bundle."""
    days: dict[tuple[str, ...], list[float]] = {}
    path = Path(bundle.csv("Hydro_WaterFlows.csv"))
    with path.open(encoding="utf-8", newline="") as fh:
        rows = csv.reader(fh)
        col = next(rows).index("RALCO")
        for row in rows:
            if row and row[0]:
                days.setdefault(tuple(row[:3]), []).append(float(row[col]))
    return list(days.values())


def test_ralco_ramp_rows_bound_generation_not_its_change(
    bundle: PlexosBundle,
) -> None:
    """LHS: +1 on both units' generation, no ramp coefficient at all."""
    db = load_xml(bundle.xml_path)
    names = {o.object_id: o.name for o in db.objects}
    target = next(o for o in db.objects if o.name == "RALCOramp_max_e1")
    parents = {
        names[m.parent_object_id]
        for m in db.memberships
        if m.child_object_id == target.object_id
    }
    assert parents >= set(_UNITS)
    coll = db.collection_for("Generator", "Constraint")
    assert coll is not None
    gen = db.property_by_name(coll.collection_id, "Generation Coefficient")
    assert gen is not None
    ramps = [
        pid
        for prop in ("Ramp Up Coefficient", "Ramp Down Coefficient")
        if (pid := db.property_by_name(coll.collection_id, prop)) is not None
    ]
    seen = set()
    for m in db.memberships:
        if m.child_object_id != target.object_id:
            continue
        if names[m.parent_object_id] in _UNITS:
            seen.add(names[m.parent_object_id])
            assert [r.value for r in db.data_for(m.membership_id, gen)] == [1.0]
            assert not any(db.data_for(m.membership_id, pid) for pid in ramps)
    assert seen == set(_UNITS)


def test_ralco_budget_is_inflow_plus_net_drawdown(bundle: PlexosBundle) -> None:
    """Budget / (24 h x efficiency) - inflow = a slowly falling drawdown."""
    eff = _named(bundle, "Hydro_EfficiencyIncr.csv", "RALCO_U1")[0]
    budget = _named(bundle, "Hydro_MaxRampDay.csv", "RALCOramp_max_e1")
    inflow = [sum(day) / len(day) for day in _daily_inflows(bundle)]
    n = min(len(budget), len(inflow))
    assert n >= 5
    draw = [budget[d] * 1000.0 / 24.0 / eff - inflow[d] for d in range(n)]
    assert all(d > 0.0 for d in draw)
    steps = [b - a for a, b in itertools.pairwise(draw)]
    # Falls every day with the lake, by about 1 %, at a constant pace ...
    assert all(-0.02 * draw[0] < s < 0.0 for s in steps)
    assert max(steps) - min(steps) < 0.05 * abs(steps[0])
    # ... while the inflow itself moves up and down by much more.
    assert max(inflow) - min(inflow) > 5.0 * max(abs(s) for s in steps)


def _lake_day(bundle: PlexosBundle, tmp_path: Path) -> dict[str, Any]:
    """One chronological day of RALCO with the plpralco net-drawdown cap."""
    assert _PLP is not None
    dat = tmp_path / "plpralco.dat"
    dat.write_bytes(lzma.decompress(Path(_PLP).read_bytes()))
    parser = RalcoParser(dat)
    parser.parse()
    limit = parser.reservoir_discharge_limits[0]
    assert limit["reservoir"] == "RALCO"
    inflow = _daily_inflows(bundle)[0]
    assert len(inflow) == 24
    vini = _named(bundle, "Hydro_InitialVolume.csv", "RALCO")[0] * _CMD_TO_HM3
    eff = _named(bundle, "Hydro_EfficiencyIncr.csv", "RALCO_U1")[0]
    # Hydropeaking load: 50 MW base, 600 MW in the evening peak.
    load = [600.0 if 18 <= h < 23 else 50.0 for h in range(24)]
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1.0} for h in range(24)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 24, "chronological": True}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ralco_day",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [
                {"uid": 1, "name": "d1", "bus": 1, "capacity": 1000, "lmax": [load]}
            ],
            "generator_array": [
                {"uid": 1, "name": "RALCO", "bus": 1, "gcost": 0, "capacity": 690},
                {
                    "uid": 2,
                    "name": "thermal",
                    "bus": 1,
                    "gcost": _THERMAL_COST,
                    "capacity": 1000,
                },
            ],
            "junction_array": [{"uid": 1, "name": "RALCO"}],
            "flow_array": [
                {
                    "uid": 1,
                    "name": "RALCO",
                    "direction": 1,
                    "junction": 1,
                    "discharge": [[inflow]],
                }
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "RALCO",
                    "junction": 1,
                    "capacity": 2000,
                    "emin": 0,
                    "emax": 2000,
                    "eini": vini,
                }
            ],
            "reservoir_discharge_limit_array": [
                {
                    "uid": 1,
                    "name": "RALCO_dlim",
                    "reservoir": "RALCO",
                    "applies_to": "net_drawdown",
                    "segments": limit["segments"],
                }
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "RALCO",
                    "junction_a": 1,
                    "generator": 1,
                    "production_factor": eff,
                }
            ],
        },
    }


def _solve(case: dict[str, Any], out: Path) -> tuple[list[float], float]:
    """Solve and return (hourly turbined flow [m³/s], thermal energy [MWh])."""
    gtopt = resolve_built_gtopt()
    if gtopt is None:
        pytest.skip("no compiled gtopt (set GTOPT_BIN)")
    out.mkdir()
    path = out / "ralco_day.json"
    with path.open("w", encoding="utf-8") as fh:
        json.dump(case, fh)
    results = out / "output"
    run = subprocess.run(
        [
            str(gtopt),
            str(path),
            "--solver",
            "highs",
            "--set",
            f"output_directory={results}",
        ],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]

    def hourly(stem: str, uid: int) -> list[float]:
        values = [0.0] * 24
        files = sorted(results.glob(f"{stem}*.csv"))
        assert files, stem
        for file in files:
            with file.open(encoding="utf-8", newline="") as fh:
                for row in csv.DictReader(fh):
                    if int(row["uid"]) == uid:
                        values[int(row["block"]) - 1] += float(row["value"])
        return values

    return hourly("Turbine/flow_sol", 1), sum(hourly("Generator/generation_sol", 2))


@pytest.mark.skipif(_PLP is None, reason=missing_case_reason(_PLP_REL))
def test_ralco_day_with_and_without_flow_ramp(
    bundle: PlexosBundle, tmp_path: Path
) -> None:
    """The ramp and the band bind on top of the volume-dependent cap."""
    case = _lake_day(bundle, tmp_path)
    free, thermal_free = _solve(case, tmp_path / "free")
    changes = [abs(b - a) for a, b in itertools.pairwise(free)]
    ramp, band = 40.0, 150.0
    assert max(changes) > ramp  # unconstrained hydropeaking

    # Energy closure: turbined volume <= inflow + plpralco drawdown.
    inflow = case["system"]["flow_array"][0]["discharge"][0][0]
    reservoir = case["system"]["reservoir_array"][0]
    segs = case["system"]["reservoir_discharge_limit_array"][0]["segments"]
    seg = [s for s in segs if s["volume"] <= reservoir["eini"]][-1]
    cap = seg["intercept"] + seg["slope"] * reservoir["eini"]
    assert sum(free) / 24.0 <= sum(inflow) / 24.0 + cap + 1e-6

    spec = f"RALCO:ramp_up={ramp},ramp_down={ramp},daily_band={band}"
    assert not apply_flow_ramps(case["system"], [spec])
    flow, thermal = _solve(case, tmp_path / "ramp")
    changes = [abs(b - a) for a, b in itertools.pairwise(flow)]
    # 1e-3 m3/s: the row tolerance of the solvers, in flow units.
    assert max(changes) <= ramp + 1e-3
    assert max(flow) - min(flow) <= band + 1e-3
    assert max(changes) == pytest.approx(ramp, abs=1e-3)
    assert thermal > thermal_free + 1.0

    case["options"]["model_options"]["use_flow_ramp"] = False
    off, thermal_off = _solve(case, tmp_path / "off")
    assert thermal_off == pytest.approx(thermal_free, rel=1e-9)
    assert len(off) == 24

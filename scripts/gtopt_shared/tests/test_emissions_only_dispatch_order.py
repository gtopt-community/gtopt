# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--only-emissions`` keeps the hydro dispatch order (acceptance check).

The same hydro-thermal case is solved twice: as given (cost mode) and
after the ``--only-emissions`` overlay
(:func:`gtopt_shared.emissions.apply_emission_defaults_from_file` with
``only_emissions=True``), which stamps ``objective_mode = "emissions"``
and replaces each reservoir's $/hm³ ``efin_cost`` by its carbon value
``EPF · 0.5 · 0.95 · 277.78`` tCO2-eq/hm³.

Two reservoirs, ``r_hi`` (EPF 2 MW per m³/s) and ``r_lo`` (EPF 1), hold
1 hm³ each with a soft end-of-horizon target ``efin = eini`` priced at
``efin_cost`` -- the terminal water value.  One 1 h block, 10 MW
turbines, a thermal unit as the alternative.  In cost mode the water
values are 30 and 50 $/MWh of turbined energy.

* Thermal dirtier and dearer than the water (0.6 tCO2/MWh, 61 $/MWh
  with the carbon charge): both reservoirs run before the thermal unit
  in both modes.
* Thermal cleaner and cheaper (0.3 tCO2/MWh, 25.5 $/MWh): both
  reservoirs hold their water in both modes.
* Between the two reservoirs: cost mode dispatches the high-EPF (cheaper
  per MWh) water first.  The emissions overlay values every reservoir at
  the same 0.475 tCO2/MWh of turbined energy (the gas it displaces), so
  the two waters tie there; the test pins that equality rather than an
  arbitrary tie-break.
"""

from __future__ import annotations

import copy
import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.emissions import apply_emission_defaults_from_file
from gtopt_shared.results_reader import find_stream

#: Default reservoir flow conversion [hm³ per (m³/s)·h].
_FCR = 0.0036


def _reservoir(uid: int, name: str, junction: str, usd_per_mwh: float, epf: float):
    # efin_cost [$/hm³] so that one turbined MWh (_FCR / epf hm³) costs
    # usd_per_mwh of terminal value.
    return {
        "uid": uid,
        "name": name,
        "junction": junction,
        "capacity": 2.0,
        "emin": 0.0,
        "emax": 2.0,
        "eini": 1.0,
        "efin": 1.0,
        "efin_cost": usd_per_mwh * epf / _FCR,
    }


def _planning(demand_mw: float, thermal_gcost: float, thermal_rate: float):
    junctions = [
        {"uid": 1, "name": "j_hi"},
        {"uid": 2, "name": "j_lo"},
        {"uid": 3, "name": "sea", "drain": True},
    ]
    waterways = [
        {"uid": 1, "name": "w_hi", "junction_a": "j_hi", "junction_b": "sea",
         "fmin": 0, "fmax": 100},
        {"uid": 2, "name": "w_lo", "junction_a": "j_lo", "junction_b": "sea",
         "fmin": 0, "fmax": 100},
    ]  # fmt: skip
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "emissions_only_dispatch_order",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "junction_array": junctions,
            "waterway_array": waterways,
            "reservoir_array": [
                _reservoir(1, "r_hi", "j_hi", 30.0, 2.0),
                _reservoir(2, "r_lo", "j_lo", 50.0, 1.0),
            ],
            "generator_array": [
                {"uid": 1, "name": "g_hi", "bus": "b1", "capacity": 10},
                {"uid": 2, "name": "g_lo", "bus": "b1", "capacity": 10},
                {
                    "uid": 3,
                    "name": "g_th",
                    "bus": "b1",
                    "capacity": 100,
                    "gcost": thermal_gcost,
                },
            ],  # fmt: skip
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "t_hi",
                    "waterway": "w_hi",
                    "generator": "g_hi",
                    "production_factor": 2.0,
                },
                {
                    "uid": 2,
                    "name": "t_lo",
                    "waterway": "w_lo",
                    "generator": "g_lo",
                    "production_factor": 1.0,
                },
            ],  # fmt: skip
            "demand_array": [
                {"uid": 1, "name": "d", "bus": "b1", "capacity": demand_mw}
            ],
            "emission_array": [{"uid": 1, "name": "co2"}],
            "emission_zone_array": [
                {"uid": 1, "name": "z", "emission": "co2", "price": 35.0}
            ],
            "emission_source_array": [
                {
                    "uid": 1,
                    "name": "th_co2",
                    "generator": "g_th",
                    "zone": "z",
                    "emission": "co2",
                    "rate": thermal_rate,
                },
            ],  # fmt: skip
        },
    }


def _only_emissions(planning: dict[str, Any]) -> dict[str, Any]:
    em = copy.deepcopy(planning)
    apply_emission_defaults_from_file(em, None, only_emissions=True)
    return em


def _dispatch(tmp_path: Path, tag: str, planning: dict[str, Any]) -> dict[int, float]:
    """Solve @p planning; return MWh per generator uid."""
    exe = shutil.which("gtopt")
    if exe is None:
        pytest.skip("gtopt binary not available")
    case = tmp_path / f"{tag}.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / f"out_{tag}"
    subprocess.run(  # noqa: S603 - argv list, no shell
        [exe, case.name, "-d", str(out)], cwd=tmp_path, check=True
    )
    paths = find_stream(out / "Generator", "generation_sol")
    assert paths, f"no Generator/generation_sol in {out}"
    df = pd.concat([pd.read_csv(p) for p in paths], ignore_index=True)
    if "value" in df.columns:
        return {int(u): float(v) for u, v in df.groupby("uid")["value"].sum().items()}
    return {
        int(c.split(":")[1]): float(df[c].sum())
        for c in df.columns
        if str(c).startswith("uid:")
    }


def test_overlay_turns_terminal_values_into_carbon_values() -> None:
    em = _only_emissions(_planning(25.0, 40.0, 0.6))
    assert em["options"]["model_options"]["objective_mode"] == "emissions"
    per_mwh = {
        r["name"]: r["efin_cost"] * _FCR / epf
        for r, epf in zip(em["system"]["reservoir_array"], (2.0, 1.0))
    }
    # Every reservoir's water is worth the gas it displaces per MWh.
    assert per_mwh["r_hi"] == pytest.approx(0.5 * 0.95, rel=1e-3)
    assert per_mwh["r_lo"] == pytest.approx(0.5 * 0.95, rel=1e-3)


@pytest.mark.parametrize(
    ("thermal_gcost", "thermal_rate", "expected"),
    [
        # Water before thermal: 20 MWh hydro, 5 MWh thermal.
        (40.0, 0.6, {1: 10.0, 2: 10.0, 3: 5.0}),
        # Thermal before water: all 25 MWh thermal, the water is kept.
        (15.0, 0.3, {1: 0.0, 2: 0.0, 3: 25.0}),
    ],
    ids=["water_first", "thermal_first"],
)
def test_hydro_thermal_order_same_in_both_modes(
    tmp_path: Path,
    thermal_gcost: float,
    thermal_rate: float,
    expected: dict[int, float],
) -> None:
    planning = _planning(25.0, thermal_gcost, thermal_rate)
    cost = _dispatch(tmp_path, "cost", planning)
    emis = _dispatch(tmp_path, "emissions", _only_emissions(planning))
    for uid, mwh in expected.items():
        assert cost.get(uid, 0.0) == pytest.approx(mwh, abs=1e-6), ("cost", uid)
        assert emis.get(uid, 0.0) == pytest.approx(mwh, abs=1e-6), ("emis", uid)


def test_cost_mode_dispatches_high_epf_water_first(tmp_path: Path) -> None:
    """15 MW load, 20 MW of turbines: the cheaper-per-MWh high-EPF water
    runs at its limit and the low-EPF reservoir covers the rest."""
    cost = _dispatch(tmp_path, "cost", _planning(15.0, 40.0, 0.6))
    assert cost.get(1, 0.0) == pytest.approx(10.0, abs=1e-6)
    assert cost.get(2, 0.0) == pytest.approx(5.0, abs=1e-6)
    assert cost.get(3, 0.0) == pytest.approx(0.0, abs=1e-6)

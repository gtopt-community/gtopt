# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solve with the synthetic emissions ray as terminal value.

A reservoir (EPF 1 MW per m³/s, so one hm³ released later displaces
277.78 MWh of 0.5 · 0.95 tCO2/MWh gas = 131.9 tCO2) feeds a 10 MW load
with a 0.3 tCO2/MWh thermal unit as the alternative.  Under the
emissions objective, keeping the water saves more than turbining it now
(0.475 > 0.3 tCO2/MWh), so with the ``volume`` ray the reservoir is held
and its water value is the ray value per hm³.  The ``legacy`` ray has the
opposite sign and drains it.
"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from gtopt_shared.hydro_epf import epf_per_reservoir
from gtopt_shared.results_reader import find_stream
from plp2gtopt._emissions_ray import (
    HM3_IN_CUMEC_HOURS,
    reference_volumes,
    stamp_boundary_cuts_file_ref,
    write_emissions_ray_csv,
)


def _planning() -> dict:
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1,
                "demand_fail_cost": 4.286,
                "objective_mode": "emissions",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "emissions_ray_solve",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "junction_array": [
                {"uid": 1, "name": "j_top"},
                {"uid": 2, "name": "j_bot", "drain": True},
            ],
            "waterway_array": [
                {
                    "uid": 1,
                    "name": "ww_turb",
                    "junction_a": "j_top",
                    "junction_b": "j_bot",
                    "fmin": 0,
                    "fmax": 100,
                }
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "rsv",
                    "junction": "j_top",
                    "capacity": 1.0,
                    "emin": 0.0,
                    "emax": 1.0,
                    "eini": 0.5,
                }
            ],
            "generator_array": [
                {"uid": 1, "name": "g_hydro", "bus": "b1", "capacity": 100},
                {"uid": 2, "name": "g_thermal", "bus": "b1", "capacity": 100},
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "t",
                    "waterway": "ww_turb",
                    "generator": "g_hydro",
                    "production_factor": 1.0,
                }
            ],
            "demand_array": [{"uid": 1, "name": "d", "bus": "b1", "capacity": 10}],
            "emission_array": [{"uid": 1, "name": "co2"}],
            "emission_zone_array": [
                {"uid": 1, "name": "z", "emission": "co2", "price": 35}
            ],
            "emission_source_array": [
                {
                    "uid": 1,
                    "name": "thermal_co2",
                    "generator": "g_thermal",
                    "zone": "z",
                    "emission": "co2",
                    "rate": 0.3,
                }
            ],
        },
    }


def _values(out: Path, cls: str, field: str, uid: int) -> pd.Series:
    """Values of element @p uid in a CSV stream (long or wide layout)."""
    paths = find_stream(out / cls, field)
    assert paths, f"{cls}/{field} missing in {out}"
    df = pd.concat([pd.read_csv(p) for p in paths], ignore_index=True)
    if "value" in df.columns:
        return df.loc[df["uid"] == uid, "value"]
    return df[f"uid:{uid}"]


@pytest.mark.parametrize("mode", ["volume", "legacy"])
def test_ray_values_stored_water(tmp_path: Path, mode: str) -> None:
    exe = shutil.which("gtopt")
    if exe is None:
        pytest.skip("gtopt binary not available")
    planning = _planning()
    system = planning["system"]
    epfs = epf_per_reservoir(system)
    assert epfs == {"rsv": pytest.approx(1.0)}
    write_emissions_ray_csv(
        # FutureCost.cuts_file resolves under the input directory.
        tmp_path / "input" / "boundary_cuts.csv",
        epfs,
        reference_volume=reference_volumes(system),
        mode=mode,
    )
    stamp_boundary_cuts_file_ref(planning)
    case = tmp_path / "case.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / "out"
    subprocess.run(  # noqa: S603 - argv list, no shell
        [exe, case.name, "-d", str(out), "--write-out", "all"],
        cwd=tmp_path,
        check=True,
    )
    thermal_mwh = _values(out, "Generator", "generation_sol", 2).sum()
    obj = float(pd.read_csv(out / "solution.csv")["obj_value"].iloc[0])
    # Without the cut the free hydro would serve the load at zero cost.
    assert obj > 1.0, "boundary cut not applied"
    if mode == "volume":
        # The water is kept: the thermal unit serves the 20 MWh load and
        # the stored hm³ is worth the ray value.
        assert thermal_mwh == pytest.approx(20.0, rel=1e-6)
        # 20 MWh at 0.3 tCO2/MWh plus α = value · (V_ref − V_end), with
        # V_end = eini = 0.5 hm³.
        value = 0.5 * 0.95 * HM3_IN_CUMEC_HOURS
        assert obj == pytest.approx(20.0 * 0.3 + value * 0.5, rel=1e-6)
        dual = _values(out, "Reservoir", "water_value_dual", 1)
        assert dual.abs().max() == pytest.approx(value, rel=1e-6)
    else:
        # Legacy sign: storing raises the future cost, the reservoir is
        # turbined (0.5 hm³ = 138.9 MWh available, 20 MWh load).
        assert thermal_mwh == pytest.approx(0.0, abs=1e-6)

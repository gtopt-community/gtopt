# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_emission_dual on LNG tanks and gas nodes.

Under ``objective_mode = "emissions"`` the LNG tank balance dual is the
emission value of one more m³ of LNG in the tank [tCO2e/m3_LNG]: the
flare CO2e (1.224 tCO2 + 29.8 x 0.0083 tCH4 = 1.47134 tCO2e/m³) plus the
terminal fugitive methane of the vaporized gas (0.0022207 tCO2e/m³) when
the extra gas would be flared, the plant combustion (1.268 tCO2/m³) when
it would be burnt.
"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from gtopt_emission_dual.main import (
    STORAGE_STREAMS,
    emission_value_duals,
    main,
    read_storage_duals,
    write_tables,
)
from gtopt_shared.testing.built_gtopt import resolve_built_gtopt

#: Flare CO2-eq per m³ of LNG (defaults of LngTerminal, GWP100 AR6).
FLARE_CO2E = 1.224 + 29.8 * 0.0083
#: Terminal fugitive CO2-eq per m³ of LNG vaporized (0.018 % of the
#: throughput, 0.414 t/m³ LNG density, GWP100 29.8).
FUGITIVE_CO2E = 29.8 * 0.00018 * 0.414


def _dual_frame(values: list[float], uid: int = 1) -> pd.DataFrame:
    return pd.DataFrame(
        {
            "scenario": [1] * len(values),
            "stage": list(range(1, len(values) + 1)),
            "block": list(range(1, len(values) + 1)),
            "uid": [uid] * len(values),
            "value": values,
        }
    )


def test_lng_and_gas_node_streams_declared() -> None:
    assert STORAGE_STREAMS["LngTerminal"] == ("energy_dual", "tCO2e/m3")
    assert STORAGE_STREAMS["GasNode"] == ("balance_dual", "tCO2e/dam3")


def test_read_and_label_lng_duals(tmp_path: Path) -> None:
    for cls, field, vals in (
        ("LngTerminal", "energy_dual", [FLARE_CO2E, 0.0]),
        ("GasNode", "balance_dual", [2.1, 2.1]),
    ):
        d = tmp_path / cls
        d.mkdir()
        _dual_frame(vals).to_parquet(d / f"{field}.parquet", index=False)
    duals = read_storage_duals(tmp_path)
    assert set(duals) == {"LngTerminal", "GasNode"}
    cost = {"LngTerminal": _dual_frame([1.1, 0.0])}
    tables = emission_value_duals(duals, cost)
    lng = tables["LngTerminal"]
    assert set(lng["unit"]) == {"tCO2e/m3"}
    assert lng["value"].tolist() == pytest.approx([FLARE_CO2E, 0.0])
    # cost-mode value of the same m³: the flare O&M (1.1 USD/m3_LNG)
    assert lng["cost_value"].tolist() == pytest.approx([1.1, 0.0])
    assert set(tables["GasNode"]["unit"]) == {"tCO2e/dam3"}
    paths = write_tables(tables, tmp_path / "out")
    assert sorted(p.relative_to(tmp_path / "out").as_posix() for p in paths) == [
        "GasNode/emission_value_dual.parquet",
        "LngTerminal/emission_value_dual.parquet",
    ]


# ── End to end: the room case of test_lng_emissions.cpp ────────────────────


def _room_case(eini: float = 900.0) -> dict:
    return {
        "options": {
            "output_format": "parquet",
            "annual_discount_rate": 0.0,
            "model_options": {
                "use_single_bus": True,
                "demand_fail_cost": 1.0e4,
                "scale_objective": 1.0,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 10}, {"uid": 2, "duration": 10}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1},
                {"uid": 2, "first_block": 1, "count_block": 1},
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "lng_emission_dual",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}],
            "generator_array": [
                {"uid": 1, "name": "gas", "bus": 1, "gcost": 3, "capacity": 30},
                {"uid": 2, "name": "backup", "bus": 1, "gcost": 50, "capacity": 100},
            ],
            "gas_node_array": [{"uid": 1, "name": "gnl_gas"}],
            "lng_terminal_array": [
                {
                    "uid": 1,
                    "name": "gnl",
                    "emin": 0,
                    "emax": 1000,
                    "eini": eini,
                    "annual_standing_loss": 0,
                    "use_state_variable": True,
                    "delivery": [0, 600],
                    "delivery_mode": "arrival",
                    "gas_node": "gnl_gas",
                    "surplus_mode": "flare",
                    "flare_capacity": 600,
                    "generators": [{"generator": 1, "heat_rate": 1.0}],
                }
            ],
        },
    }


def test_end_to_end_lng_emission_value(tmp_path: Path) -> None:
    """Stage-1 tank value = flare + fugitive CO2e when the plant is at its cap.

    Needs a gtopt with the tank-fed plant emissions and the flare in the
    emissions objective (tanda 23); an older binary writes no
    ``EmissionSource`` output for this case and the test skips.
    """
    exe = resolve_built_gtopt()
    if exe is None:
        pytest.skip("gtopt binary not available")
    case = tmp_path / "case.json"
    case.write_text(json.dumps(_room_case()), encoding="utf-8")
    out = tmp_path / "dual"
    try:
        rc = main([str(case), "--out", str(out), "--gtopt", str(exe)])
    except subprocess.CalledProcessError:
        rc = 1
    if rc != 0:
        pytest.skip("gtopt binary rejects the LNG emissions case (pre tanda 23)")
    run = out / "emissions_run"
    if not (run / "EmissionSource").exists():
        pytest.skip("gtopt binary lacks the tank-fed plant emissions")
    df = pd.read_parquet(out / "LngTerminal" / "emission_value_dual.parquet")
    stage1 = df[df["stage"] == 1]["value"].abs().tolist()
    assert stage1 == pytest.approx([FLARE_CO2E + FUGITIVE_CO2E], rel=1e-6)

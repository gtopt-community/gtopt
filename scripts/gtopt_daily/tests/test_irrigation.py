# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irrigation agreements of the PLP base carried into the daily case."""

from __future__ import annotations

import json
import os
import subprocess
import zipfile
from datetime import datetime
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest

from gtopt_daily.irrigation import (
    add_daily_drawdown_limits,
    ledger_states,
    mark_month_ends,
    open_reserve_zone,
    remap_stage_sets,
    remap_table_stages,
    stage_map,
    stage_month_ends,
)
from gtopt_shared.output_reader import read_stream_pandas

LAJA = """Hidro,Bloque,Etapa,Mes,vdrf    , vdef    , vdmf    , vgaf
Sim  1,1,1,2, 234.000, 162.940, 0.000, 0.000
Sim  1,2,2,2, 230.000, 150.000, 0.000, 1.000
Sim  2,2,2,2, 230.000, 150.000, 0.000, 1.000
Sim  1,3,3,3, 200.000, 100.000, 0.000, 0.000
Sim  2,3,3,3, 199.000, 100.000, 0.000, 0.000
"""
MAULE = """Hidro,Bloque,Etapa,vmgemf,vmgeaf,vmgrtf,vmdcef,vmdeif
Sim  1,1,1, 0.0, 0.1642320, 0.1400000, 0.0, 0.0
Sim  1,2,2, 0.0, 0.1642320, 0.1800000, 0.01, 0.002
"""
RIGHTS = [
    {"name": "laja_vol_der_electrico", "eini": 166.0, "emax": 1200.0},
    {"name": "maule_vol_gasto_elec_anual", "eini": 85.768, "emax": 250.0},
    {"name": "maule_vol_gasto_riego_temp", "eini": 666.594, "emax": [[800.0]]},
    {"name": "maule_vol_compensacion_elec", "eini": 0.0, "emax": 350.0},
    {"name": "other", "eini": 5.0},
]


@pytest.fixture(name="results", params=["dir", "zip"])
def _results(tmp_path: Path, request: pytest.FixtureRequest) -> Path:
    if request.param == "dir":
        (tmp_path / "plplajam.csv").write_text(LAJA, encoding="latin-1")
        (tmp_path / "plpmaule.csv").write_text(MAULE, encoding="latin-1")
        return tmp_path
    path = tmp_path / "OPLP.zip"
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("plplajam.csv", LAJA)
        zf.writestr("plpmaule.csv", MAULE)
    return path


def test_ledgers_between_two_stage_ends(results: Path) -> None:
    got = ledger_states(results, RIGHTS, 2, 0.25)
    assert got == pytest.approx(
        {
            "laja_vol_der_electrico": 162.94 - 0.25 * 12.94,
            "maule_vol_gasto_elec_anual": 85.768,
            "maule_vol_gasto_riego_temp": 660.0 - 0.25 * 40.0,
            "maule_vol_compensacion_elec": 2.5,
        }
    )


def test_ledgers_inside_the_first_stage_start_from_eini(results: Path) -> None:
    got = ledger_states(results, RIGHTS[:1], 1, 0.5)
    assert got == pytest.approx({"laja_vol_der_electrico": (166.0 + 162.94) / 2})


def test_ledgers_need_known_stages(results: Path) -> None:
    with pytest.raises(ValueError, match="differs between simulations"):
        ledger_states(results, RIGHTS, 3, 0.5)
    with pytest.raises(ValueError, match="no PLP stage 9"):
        ledger_states(results, RIGHTS, 9, 0.5)


def test_stage_sets_follow_the_hours() -> None:
    # base stages of 4 h; new stages: base 1, half of 2, 2 + 3, nothing of 4
    of_hour = np.repeat([0, 1, 2, 3], 4)
    stages = [
        SimpleNamespace(blocks=(tuple(range(0, 4)),)),
        SimpleNamespace(blocks=((4, 5), (8, 9))),
        SimpleNamespace(blocks=((6, 7), (10, 11))),
    ]
    shared = stage_map(of_hour, stages)
    text = "constraint a: x <= 1, for(stage in {2, 3});\nb, for(stage in {4});\n"
    got, n = remap_stage_sets(text, shared, [1, 2, 3, 4])
    assert n == 2
    assert "for(stage in {2, 3})" in got and "for(stage in {0})" in got
    assert remap_stage_sets("for(stage in {2})", shared, [1, 2, 3, 4])[0] == (
        "for(stage in {2, 3})"
    )
    assert remap_stage_sets("sum{b in stage} x", shared, [1]) == (
        "sum{b in stage} x",
        0,
    )
    note = "# `set S within stage := ...` holds the overrides"
    assert remap_stage_sets(note, shared, [1]) == (note, 0)
    with pytest.raises(ValueError, match="indexed by PLP stage"):
        remap_stage_sets("set S within stage := 1 2;", shared, [1])


def test_table_lists_follow_the_hours() -> None:
    tables = [{"name": "a", "per_stage": {"w": [1.0, 2.0]}}, {"name": "b"}]
    # Four new stages over two base stages; the third is split 10 h / 14 h.
    shared = np.array([[24.0, 0.0], [24.0, 0.0], [10.0, 14.0], [0.0, 24.0]])
    assert remap_table_stages(tables, shared) == 1
    assert tables == [
        {"name": "a", "per_stage": {"w": [1.0, 1.0, 2.0, 2.0]}},
        {"name": "b"},
    ]


LAJA_RENEWED = """Hidro,Bloque,Etapa,TipoEtaGM,vdrf,vdef,vdmf,vgaf,qdr,qde,qdm
Sim  1,1,1,0, 20.0, 10.0, 0.0, 7.0, 0.0, 0.0, 0.0
Sim  1,2,2,3, 500.0, 90.0, 0.0, 7.0, 10.0, 0.0, 0.0
Sim  1,3,3,4, 480.0, 90.0, 0.0, 2.0, 0.0, 0.0, 0.0
"""
MAULE_RENEWED = """Hidro,Bloque,Etapa,TipoEtaDE,TipoEtaDR,\
vmgemf,vmgeaf,vmgrtf,vmdoef,vmgoef,vmdorf,vmgorf
Sim  1,1,1,1,1, 0.060, 0.250, 0.300, 0.0, 0.0, 0.0, 0.0
Sim  1,2,2,2,2, 0.010, 0.010, 0.020, 0.090, 0.010, 0.360, 0.0
Sim  1,3,3,0,1, 0.020, 0.020, 0.040, 0.094, 0.020, 0.370, 0.050
"""


def _renewed(tmp_path: Path, stage: int, fraction: float) -> dict[str, float]:
    (tmp_path / "plplajam.csv").write_text(LAJA_RENEWED, encoding="latin-1")
    (tmp_path / "plpmaule.csv").write_text(MAULE_RENEWED, encoding="latin-1")
    caps = {"elec_mensual": 60.0, "elec_anual": 250.0, "riego_temp": 800.0}
    rights = [
        *({"name": f"maule_vol_gasto_{k}", "emax": v} for k, v in caps.items()),
        *({"name": f"maule_vol_reserva_ord_{k}"} for k in ("elec", "riego")),
        *({"name": f"laja_vol_der_{k}"} for k in ("riego", "electrico")),
        {"name": "laja_vol_gasto_anticipado"},
    ]
    return ledger_states(tmp_path, rights, stage, fraction, hours=100.0)


def test_a_case_that_starts_with_the_period_opens_renewed_accounts(
    tmp_path: Path,
) -> None:
    """The month, the year and the season open in PLP stage 2."""
    assert _renewed(tmp_path, 2, 0.0) == pytest.approx(
        {
            "maule_vol_gasto_elec_mensual": 60.0,
            "maule_vol_gasto_elec_anual": 250.0,
            "maule_vol_gasto_riego_temp": 800.0,
            "maule_vol_reserva_ord_elec": 80.0,
            "maule_vol_reserva_ord_riego": 360.0,
            "laja_vol_der_riego": 503.6,  # 500 + 10 m3/s x 100 h
            "laja_vol_der_electrico": 90.0,
            "laja_vol_gasto_anticipado": 7.0,
        }
    )


def test_inside_the_period_the_accounts_go_on(tmp_path: Path) -> None:
    got = _renewed(tmp_path, 3, 0.5)
    assert got["maule_vol_gasto_elec_mensual"] == pytest.approx(45.0)
    assert got["maule_vol_reserva_ord_elec"] == pytest.approx(77.0)
    assert got["maule_vol_reserva_ord_riego"] == pytest.approx(340.0)
    assert got["laja_vol_gasto_anticipado"] == pytest.approx(1.0)  # opens at 0


def test_reserve_rights_only_in_the_ordinary_zone(tmp_path: Path) -> None:
    got = _renewed(tmp_path, 1, 1.0)
    assert not any("reserva_ord" in name for name in got)
    tables = [
        {"name": "other"},
        {
            "name": "maule_regimen",
            "inputs": [
                {"name": "v", "volume": "LMAULE"},
                {"name": "normal_prev", "prev": "normal", "initial": 1.0},
                {"name": "elec_dada_prev", "prev": "elec_dada", "initial": 0.0},
            ],
        },
    ]
    assert not open_reserve_zone(tables, got)
    assert tables[1]["inputs"][1]["initial"] == 1.0
    assert open_reserve_zone(tables, _renewed(tmp_path, 3, 0.5))
    assert [i.get("initial") for i in tables[1]["inputs"]] == [None, 0.0, 1.0]
    assert not open_reserve_zone([], _renewed(tmp_path, 3, 0.5))


def test_month_ends_of_the_new_stages() -> None:
    """A week inside a month asks for nothing; one that crosses it does."""

    def stage(start: tuple[int, int], end: tuple[int, int]) -> SimpleNamespace:
        return SimpleNamespace(start=datetime(2026, *start), end=datetime(2026, *end))

    stages = [
        stage((5, 11), (5, 18)),
        stage((5, 18), (6, 1)),
        stage((6, 29), (7, 6)),
        stage((7, 6), (7, 13)),
    ]
    closes = stage_month_ends(stages)
    assert closes == [False, True, True, True]
    assert not stage_month_ends([])
    tables = [
        {"name": "a", "per_stage": {"cierra_mes": [1.0], "w": [2.0]}},
        {"name": "b"},
    ]
    mark_month_ends(tables, closes)
    assert tables[0]["per_stage"] == {"cierra_mes": [0.0, 1.0, 1.0, 1.0], "w": [2.0]}


def _lake(volume: float) -> dict[str, list[dict[str, object]]]:
    """Ralco with the two segments of plpralco.dat (hm3, m3/s)."""
    segments = [
        {"volume": 0.0, "slope": 0.069868, "intercept": 15.787},
        {"volume": 757.0, "slope": 0.13985, "intercept": 57.454},
    ]
    limit = {"name": "l", "reservoir": "RALCO", "applies_to": "net_drawdown"}
    return {
        "reservoir_array": [{"name": "RALCO", "eini": volume}, {"name": "B"}],
        "reservoir_discharge_limit_array": [
            {**limit, "segments": segments},
            {**limit, "reservoir": "B", "segments": segments},
            {"name": "turbine", "reservoir": "RALCO", "segments": segments},
        ],
    }


def test_ralco_falls_at_most_its_daily_maximum() -> None:
    low = _lake(661.27)
    entry = add_daily_drawdown_limits(low, [True, False])[0]
    assert entry["m3s"] == pytest.approx(61.99, abs=0.01) and "week_m3s" not in entry
    (row,) = low["user_constraint_array"]
    assert row["daily_sum"] is True and row["active_stages"] == [1, 0]
    assert str(row["expression"]).startswith(
        "reservoir('RALCO').extraction + reservoir('RALCO').drain <= 1487.7"
    )


def test_ralco_above_710_m_has_a_weekly_mean_too() -> None:
    high = _lake(900.0)
    entry = add_daily_drawdown_limits(high, [True])[0]
    assert entry["week_m3s"] == pytest.approx(entry["m3s"] * 2.0 / 3.0)
    day, week = high["user_constraint_array"]
    assert (day["name"], week["name"]) == (
        "RALCO_descenso_diario",
        "RALCO_descenso_semanal",
    )
    assert week["scope"] == "stage" and week["uid"] == day["uid"] + 1


def test_no_daily_drawdown_without_days() -> None:
    lake = _lake(661.27)
    assert not add_daily_drawdown_limits(lake, [False])
    assert "user_constraint_array" not in lake


@pytest.mark.integration
@pytest.mark.parametrize("volume", [661.27, 900.0])
def test_gtopt_keeps_the_drawdown_of_each_day(tmp_path: Path, volume: float) -> None:
    """Two days, dear energy on the first: the lake cannot fall for both."""
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    system: dict[str, object] = {
        "name": "t",
        "bus_array": [{"uid": 1, "name": "b"}],
        "generator_array": [
            {"uid": 1, "name": "hydro", "bus": 1, "gcost": 0.0, "pmax": 900.0},
            {
                "uid": 2,
                "name": "gas",
                "bus": 1,
                "gcost": [[200.0] * 24 + [50.0] * 24],
                "pmax": 900.0,
            },
        ],
        "demand_array": [{"uid": 1, "name": "d", "bus": 1, "lmax": 800.0}],
        "junction_array": [
            {"uid": 1, "name": "up"},
            {"uid": 2, "name": "sea", "drain": True},
        ],
        "waterway_array": [
            {
                "uid": 1,
                "name": "w",
                "junction_a": "up",
                "junction_b": "sea",
                "fmax": 900.0,
            }
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "t",
                "waterway": "w",
                "generator": "hydro",
                "production_factor": 1.0,
            }
        ],
        "flow_array": [{"uid": 1, "name": "q", "junction": "up", "discharge": 20.0}],
    }
    lake = _lake(volume)
    lake["reservoir_array"] = [
        {
            "uid": 1,
            "name": "RALCO",
            "junction": "up",
            "eini": volume,
            "emin": 0.0,
            "emax": 1200.0,
            "spillway_capacity": 5000.0,
        }
    ]
    system |= lake
    entry = add_daily_drawdown_limits(system, [True])[0]
    del system["reservoir_discharge_limit_array"]
    case = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000.0},
        },
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(48)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 48, "chronological": True}
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": system,
    }
    (tmp_path / "t.json").write_text(json.dumps(case))
    res = subprocess.run(
        [exe, "t.json"], cwd=tmp_path, capture_output=True, text=True, check=False
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]
    sol = read_stream_pandas(tmp_path / "out", "Generator/generation_sol")
    assert sol is not None
    flow = sol[sol["uid"] == 1].set_index("block")["value"]
    first = flow[flow.index <= 24].sum() / 24.0 - 20.0
    second = flow[flow.index > 24].sum() / 24.0 - 20.0
    assert first == pytest.approx(entry["m3s"], rel=1e-6)
    mean = entry.get("week_m3s", entry["m3s"])
    assert (first + second) / 2.0 == pytest.approx(mean, rel=1e-6)

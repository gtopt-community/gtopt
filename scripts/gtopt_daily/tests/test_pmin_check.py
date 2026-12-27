# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""pmin vs pmax reconciliation (the ANGAMOS_2 infeasibility of 2026-11-03)."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily.pmin_check import (
    _charge_sources,
    carry_on_first_hour,
    reconcile_battery_close,
    reconcile_initial_states,
    reconcile_pmin,
)

N = 48  # two phase-0 days; stage 3 is outside phase 0
KEYS = [(st, (st - 1) * 24 + h + 1) for st in range(1, 4) for h in range(24)]


def _write(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(rows, columns=["stage", "block", "uid", "value"])
    df = df.astype({"stage": "int32", "block": "int32", "uid": "int32"})
    pq.write_table(pa.Table.from_pandas(df, preserve_index=False), path)


def _hours(uid: int, val: float, stages: range = range(1, 3)) -> list:
    return [(st, (st - 1) * 24 + h + 1, uid, val) for st in stages for h in range(24)]


@pytest.fixture(name="case")
def fixture_case(tmp_path: Path) -> tuple[dict, Path]:
    system = {
        "generator_array": [
            {
                "uid": 1,
                "name": "ANGAMOS_2",
                "pmax": "pmax",
                "pmin": "pmin",
                "type": "coal",
            },
            {
                "uid": 2,
                "name": "RUN_OF_RIVER",
                "pmax": "pmax",
                "pmin": "pmin",
                "type": "hydro_ror",
            },
            {
                "uid": 3,
                "name": "ENERGIA_PACIFICO",
                "pmax": 12.8,
                "pmin": 8.0,
                "type": "biomass",
            },
            {
                "uid": 4,
                "name": "LATE",
                "pmax": "pmax",
                "pmin": "pmin",
                "type": "hydro_reservoir",
            },
            {
                "uid": 5,
                "name": "SCALAR",
                "pmax": "pmax",
                "pmin": 30.0,
                "type": "hydro_ror",
            },
        ],
        "commitment_array": [
            {"uid": 7, "name": "uc_ANGAMOS_2", "generator": 1, "pmin": 60.0},
            {"uid": 8, "name": "uc_ENERGIA_PACIFICO", "generator": 3, "pmin": "pmin"},
        ],
    }
    pmax = _hours(1, 0.0) + _hours(1, 300.0, range(3, 4))  # out in phase 0
    pmax += _hours(2, 5.0) + _hours(4, 50.0) + _hours(4, 10.0, range(3, 4))
    pmax += _hours(5, 20.0)
    _write(tmp_path / "Generator" / "pmax.parquet", pmax)
    pmin = _hours(1, 28.36) + _hours(1, 28.36, range(3, 4))
    pmin += _hours(2, 9.0) + _hours(4, 20.0, range(1, 4))
    _write(tmp_path / "Generator" / "pmin.parquet", pmin)
    _write(tmp_path / "Commitment" / "pmin.parquet", _hours(8, 14.3))
    return system, tmp_path


def test_committed_thermal_generator_pmin_cleaned(case: tuple) -> None:
    """ANGAMOS_2 / ENERGIA_PACIFICO: PLP Generator.pmin removed, PCP governs."""
    system, d = case
    rep = reconcile_pmin(system, d, N, KEYS)
    gp = pd.read_parquet(d / "Generator" / "pmin.parquet")
    assert 1 not in set(gp.uid) and 3 not in set(gp.uid)
    assert "pmin" not in system["generator_array"][0]
    assert "pmin" not in system["generator_array"][2]
    cleaned = {r["name"]: r for r in rep["generator_pmin_cleaned_thermal"]}
    assert set(cleaned) == {"ANGAMOS_2", "ENERGIA_PACIFICO"}
    assert cleaned["ENERGIA_PACIFICO"]["minimum_from"] == "PCP Commitment.pmin"
    assert not rep["generator_pmin_moved_to_commitment"]
    units = {r["name"] for r in rep["generator_pmin_units"]}
    assert {"ANGAMOS_2", "ENERGIA_PACIFICO", "SCALAR", "LATE"} <= units
    cp = pd.read_parquet(d / "Commitment" / "pmin.parquet")
    ang = cp[cp.uid == 7]
    assert np.allclose(ang[ang.stage <= 2].value, 0.0)  # PCP 60, pmax 0
    assert np.allclose(ang[ang.stage == 3].value, 60.0)  # PCP 60 <= pmax 300
    assert np.allclose(cp[cp.uid == 8].value, 12.8)  # PCP 14.3 > pmax 12.8


def test_hydro_generator_pmin_kept_and_clamped(case: tuple) -> None:
    system, d = case
    rep = reconcile_pmin(system, d, N, KEYS)
    gp = pd.read_parquet(d / "Generator" / "pmin.parquet")
    assert np.allclose(gp[gp.uid == 2].value, 5.0)  # 9 > pmax 5
    late = gp[gp.uid == 4]
    assert np.allclose(late[late.stage == 3].value, 10.0)  # all stages clamped
    assert np.allclose(late[late.stage <= 2].value, 20.0)
    sc = gp[gp.uid == 5]  # scalar 30 -> schedule, clamped to 20 in phase 0
    assert np.allclose(sc[sc.stage <= 2].value, 20.0)
    assert np.allclose(sc[sc.stage == 3].value, 30.0)
    assert rep["generator_pmin_clamped_rows"] == 48 + 24 + 48
    assert {r["field"] for r in rep["generator_pmin_clamped"]} == {"Generator.pmin"}
    assert rep["pmin_conflict_rows"] == 0
    assert not rep["scalar_pmin_conflicts"]


def test_commitment_pmin_clamped_on_every_block(case: tuple) -> None:
    system, d = case
    rep = reconcile_pmin(system, d, N, KEYS)
    assert system["commitment_array"][0]["pmin"] == "pmin"
    assert {r["name"] for r in rep["commitment_pmin_clamped"]} == {
        "uc_ANGAMOS_2",
        "uc_ENERGIA_PACIFICO",
    }
    assert {r["field"] for r in rep["commitment_pmin_clamped"]} == {"Commitment.pmin"}
    assert rep["commitment_pmin_clamped_rows"] == 96
    assert pq.read_schema(d / "Generator" / "pmin.parquet").field("uid").type == (
        pa.int32()
    )


def test_must_run_inversion_outside_phase0(tmp_path: Path) -> None:
    """uc_ENAP 26.29 > capacity 25; uc_NA 4 > pmax 0 in stage 3 (must-run)."""
    system = {
        "generator_array": [
            {"uid": 1, "name": "ENAP", "pmax": 30.0, "capacity": 25.0, "type": "gas"},
            {"uid": 2, "name": "NA", "pmax": "pmax", "type": "biomass"},
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_ENAP",
                "generator": 1,
                "pmin": 26.29,
                "must_run": True,
            },
            {"uid": 2, "name": "uc_NA", "generator": 2, "pmin": 4.0, "must_run": True},
        ],
    }
    _write(
        tmp_path / "Generator" / "pmax.parquet",
        _hours(2, 9.0) + _hours(2, 0.0, range(3, 4)),
    )
    rep = reconcile_pmin(system, tmp_path, N, KEYS)
    cp = pd.read_parquet(tmp_path / "Commitment" / "pmin.parquet")
    assert np.allclose(cp[cp.uid == 1].value, 25.0) and len(cp[cp.uid == 1]) == 72
    na = cp[cp.uid == 2].sort_values("block").value.to_numpy()
    assert np.allclose(na[:48], 4.0) and np.allclose(na[48:], 0.0)
    fs = pd.read_parquet(tmp_path / "Commitment" / "fixed_status.parquet")
    o = fs[fs.uid == 2].sort_values("block").value.to_numpy()
    assert np.allclose(o[:48], 1.0) and np.allclose(o[48:], 0.0)
    rel = rep["commitment_forced_on_released"][0]
    assert (rel["name"], rel["blocks"], rel["first_block"]) == ("uc_NA", 24, 49)


def test_no_files_is_a_noop(tmp_path: Path) -> None:
    rep = reconcile_pmin({"generator_array": [{"uid": 1, "name": "g"}]}, tmp_path, 24)
    assert rep["pmin_conflict_rows"] == 0
    assert not rep["generator_pmin_clamped"]


def test_enap_scalar_pmin_must_run_and_initial_power(tmp_path: Path) -> None:
    """ENAP_ACONCAGUA: capacity 25, scalar pmin 26.29, must_run, P0 26.3."""
    system = {
        "generator_array": [
            {"uid": 1, "name": "ENAP", "pmax": "pmax", "capacity": 25.0},
            {"uid": 2, "name": "OUT", "pmax": "pmax"},
            {"uid": 3, "name": "RAMP", "pmax": 100.0},
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_ENAP",
                "generator": 1,
                "pmin": 26.29,
                "must_run": True,
                "initial_power": 26.3,
                "initial_status": 1.0,
            },
            {"uid": 2, "name": "uc_OUT", "generator": 2, "must_run": True},
            {
                "uid": 3,
                "name": "uc_RAMP",
                "generator": 3,
                "pmin": 80.0,
                "fixed_status": "fixed_status",
                "initial_status": 1.0,
                "initial_power": 10.0,
                "ramp_up": 30.0,
            },
        ],
    }
    _write(
        tmp_path / "Generator" / "pmax.parquet",
        _hours(1, 30.0)
        + [(st, b, 2, 0.0 if b <= 5 else 40.0) for st, b, _, _ in _hours(2, 0)],
    )
    _write(tmp_path / "Commitment" / "fixed_status.parquet", _hours(3, 1.0))
    rep = reconcile_pmin(system, tmp_path, N)
    enap, out, rmp = system["commitment_array"]
    cp = pd.read_parquet(tmp_path / "Commitment" / "pmin.parquet")
    assert np.allclose(cp[cp.uid == 1].value, 25.0)  # capacity binds
    assert enap["pmin"] == "pmin"
    assert enap["initial_power"] == pytest.approx(25.0)
    fs = pd.read_parquet(tmp_path / "Commitment" / "fixed_status.parquet")
    o = fs[fs.uid == 2].sort_values("block").value.to_numpy()
    assert (o[:5] == 0.0).all() and (o[5:] == 1.0).all()
    assert out["fixed_status"] == "fixed_status"
    assert rep["commitment_forced_on_released"][0] == {
        "field": "Commitment.fixed_status",
        "name": "uc_OUT",
        "blocks": 5,
        "first_block": 1,
        "must_run": True,
    }
    assert rmp["initial_power"] == pytest.approx(50.0)  # 80 - ramp_up 30
    assert rep["commitment_initial_ramp_adjusted"][0]["name"] == "uc_RAMP"
    names = {r["name"] for r in rep["commitment_initial_power_clamped"]}
    assert names == {"uc_ENAP", "uc_RAMP"}


def test_committed_thermal_without_pcp_pmin_carries_plp_value(
    tmp_path: Path,
) -> None:
    """No PCP Commitment.pmin: the PLP minimum goes to Commitment.pmin."""
    system = {
        "generator_array": [
            {"uid": 1, "name": "EP", "pmax": 12.8, "pmin": 8.0, "type": "biomass"},
            {"uid": 2, "name": "FREE", "pmax": 50.0, "pmin": 5.0, "type": "hydro_ror"},
            {"uid": 3, "name": "ZERO", "pmax": 50.0, "pmin": "pmin", "type": "gas"},
        ],
        "commitment_array": [
            {"uid": 9, "name": "uc_EP", "generator": 1},
            {"uid": 10, "name": "uc_ZERO", "generator": 3},
        ],
    }
    _write(tmp_path / "Generator" / "pmin.parquet", _hours(3, 0.0, range(1, 4)))
    _write(tmp_path / "Commitment" / "pmin.parquet", _hours(99, 1.0))
    rep = reconcile_pmin(system, tmp_path, N, KEYS)
    cp = pd.read_parquet(tmp_path / "Commitment" / "pmin.parquet")
    assert np.allclose(cp[cp.uid == 9].value, 8.0)
    assert len(cp[cp.uid == 9]) == 72
    assert set(cp.uid) == {9, 99}
    assert "pmin" not in system["generator_array"][0]
    assert "pmin" not in system["generator_array"][2]
    assert system["generator_array"][1]["pmin"] == "pmin"  # hydro -> schedule
    moved = rep["generator_pmin_moved_to_commitment"]
    assert [r["name"] for r in moved] == ["EP"]
    assert (moved[0]["read"], moved[0]["write"]) == (
        "Generator.pmin",
        "Commitment.pmin",
    )
    gp = pd.read_parquet(tmp_path / "Generator" / "pmin.parquet")
    assert set(gp.uid) == {2}


def test_initial_states_clamped_to_first_stage_bounds(tmp_path: Path) -> None:
    """PILMAIQUEN: eini 331.06 > emax 289.68 (not drainable in one hour)."""
    system = {
        "reservoir_array": [
            {
                "uid": 83,
                "name": "PILMAIQUEN",
                "eini": 331.0632,
                "emin": 0.0,
                "emax": 289.6803,
            },
            {"uid": 1, "name": "LOW", "eini": 1.0, "emin": "emin", "emax": 50.0},
            {"uid": 2, "name": "OK", "eini": 5.0, "emax": "emax"},
            {"uid": 3, "name": "NOINI", "emax": 1.0},
        ],
        "battery_array": [{"uid": 1, "name": "B", "eini": 2.0, "emax": 1.5}],
    }
    _write(tmp_path / "Reservoir" / "emin.parquet", [(1, 1, 1, 10.0), (1, 2, 1, 12.0)])
    _write(tmp_path / "Reservoir" / "emax.parquet", [(2, 9, 2, 1.0)])
    rows = reconcile_initial_states(system, tmp_path)
    got = {r["name"]: r["new"] for r in rows}
    assert got == {"PILMAIQUEN": pytest.approx(289.6803), "LOW": 12.0, "B": 1.5}
    assert system["reservoir_array"][0]["eini"] == pytest.approx(289.6803)
    assert system["reservoir_array"][2]["eini"] == 5.0  # no stage-1 row


def test_thermal_vs_hydro_generator_pmin(tmp_path: Path) -> None:
    """Thermal: no Generator.pmin; hydro: kept (downstream flow), clamped."""
    system = {
        "generator_array": [
            {"uid": 1, "name": "COAL", "pmax": 100.0, "pmin": 40.0, "type": "coal"},
            {"uid": 2, "name": "GAS_S", "pmax": 100.0, "pmin": "pmin", "type": "gas"},
            {
                "uid": 3,
                "name": "HYD",
                "pmax": "pmax",
                "pmin": "pmin",
                "type": "hydro_ror",
            },
            {
                "uid": 4,
                "name": "HYD_UC",
                "pmax": 80.0,
                "pmin": "pmin",
                "type": "hydro_reservoir",
            },
            {"uid": 5, "name": "NOTYPE", "pmax": 10.0, "pmin": 2.0},
            {"uid": 6, "name": "ZERO_T", "pmax": 10.0, "pmin": 0.0, "type": "gas"},
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_HYD_UC",
                "generator": 4,
                "fixed_status": "fixed_status",
            }
        ],
    }
    _write(
        tmp_path / "Generator" / "pmin.parquet",
        _hours(2, 30.0, range(1, 4)) + _hours(3, 6.0, range(1, 4)) + _hours(4, 5.0),
    )
    # HYD: maintenance (pmax 0) in the first 3 hours
    _write(
        tmp_path / "Generator" / "pmax.parquet",
        [(st, b, 3, 0.0 if b <= 3 else 20.0) for st, b, _, _ in _hours(3, 0)],
    )
    # HYD_UC: fixed off by the PCP in hours 1-2
    _write(
        tmp_path / "Commitment" / "fixed_status.parquet",
        [(st, b, 1, 0.0 if b <= 2 else 1.0) for st, b, _, _ in _hours(1, 0)],
    )
    rep = reconcile_pmin(system, tmp_path, N, KEYS)
    gens = {g["name"]: g for g in system["generator_array"]}
    assert "pmin" not in gens["COAL"] and "pmin" not in gens["GAS_S"]
    assert gens["HYD"]["pmin"] == "pmin" and gens["HYD_UC"]["pmin"] == "pmin"
    assert gens["NOTYPE"]["pmin"] == "pmin"  # kept (scalar -> schedule)
    dropped = {r["name"]: r for r in rep["generator_pmin_dropped_thermal"]}
    assert set(dropped) == {"COAL", "GAS_S"}
    assert dropped["COAL"] == {
        "field": "Generator.pmin",
        "name": "COAL",
        "pmin": 40.0,
        "type": "coal",
    }
    assert [r["name"] for r in rep["generator_pmin_unclassified"]] == ["NOTYPE"]
    assert not rep["generator_pmin_moved_to_commitment"]  # hydro not moved
    gp = pd.read_parquet(tmp_path / "Generator" / "pmin.parquet")
    assert set(gp.uid) == {3, 4, 5}
    hyd = gp[gp.uid == 3].sort_values("block").value.to_numpy()
    assert np.allclose(hyd[:3], 0.0) and np.allclose(hyd[3:], 6.0)  # clamped
    huc = gp[gp.uid == 4].sort_values("block").value.to_numpy()
    assert np.allclose(huc[:2], 0.0) and np.allclose(huc[2:], 5.0)
    assert rep["generator_pmin_fixed_off_rows"] == 2
    assert rep["generator_pmin_fixed_off"][0]["name"] == "HYD_UC"
    assert not (tmp_path / "Commitment" / "pmin.parquet").exists()


def test_battery_without_charge_has_no_standing_loss(tmp_path: Path) -> None:
    """BAT_CHACA: eini 654.8, pmax_charge 0 in stages 1-2 -> close infeasible."""
    system = {
        "battery_array": [
            {"uid": 1, "name": "CHACA", "eini": 654.8, "pmax_charge": "pmax_charge"},
            {"uid": 2, "name": "EMPTY", "eini": 0.0, "pmax_charge": "pmax_charge"},
            {"uid": 3, "name": "OK", "eini": 5.0, "pmax_charge": 10.0},
            {
                "uid": 4,
                "name": "DEAD",
                "eini": 5.0,
                "pmax_charge": 0.0,
                "annual_standing_loss": 0.2,
            },
            {
                "uid": 5,
                "name": "NOLOSS",
                "eini": 5.0,
                "pmax_charge": 0.0,
                "annual_standing_loss": 0.0,
            },
            {"uid": 6, "name": "NOFIELD", "eini": 5.0},
        ]
    }
    _write(
        tmp_path / "Battery" / "pmax_charge.parquet",
        _hours(1, 0.0) + _hours(1, 7.0, range(3, 4)) + _hours(2, 0.0),
    )
    rows = reconcile_battery_close(system, tmp_path, 3, 0.48)
    assert [(r["name"], r["stages_without_charge"]) for r in rows] == [
        ("CHACA", 2),
        ("DEAD", 3),
    ]
    assert rows[0]["field"] == "Battery.annual_standing_loss"
    df = pd.read_parquet(tmp_path / "Battery" / "annual_standing_loss.parquet")
    ch = df[df.uid == 1].sort_values("stage").value.to_numpy()
    assert np.allclose(ch, [0.0, 0.0, 0.48])
    assert np.allclose(df[df.uid == 4].value, 0.0)
    assert system["battery_array"][0]["annual_standing_loss"] == "annual_standing_loss"
    assert "annual_standing_loss" not in system["battery_array"][2]
    assert not reconcile_battery_close({"battery_array": []}, tmp_path, 3)
    # report only (the default of the builder): nothing written
    (tmp_path / "Battery" / "annual_standing_loss.parquet").unlink()
    system["battery_array"][0].pop("annual_standing_loss")
    system["battery_array"][3]["annual_standing_loss"] = 0.2
    rows = reconcile_battery_close(system, tmp_path, 3, 0.48, apply=False)
    assert [r["name"] for r in rows] == ["CHACA", "DEAD"]
    assert rows[0]["field"] == "Battery.eini"
    assert not (tmp_path / "Battery" / "annual_standing_loss.parquet").exists()
    assert "annual_standing_loss" not in system["battery_array"][0]


def test_battery_close_with_charge_source(tmp_path: Path) -> None:
    """BAT_CRISTALES_FV (PV out) and BAT_DESIERTO_DE_ATACAMA_FV (eini = emax)."""
    system = {
        "generator_array": [
            {"uid": 1, "name": "PV_OUT", "pmax": "pmax"},
            {"uid": 2, "name": "PV", "pmax": "pmax"},
        ],
        "battery_array": [
            {
                "uid": 1,
                "name": "B_OUT",
                "eini": 10.0,
                "emax": 100.0,
                "pmax_charge": 50.0,
            },
            {
                "uid": 2,
                "name": "B_FULL",
                "eini": 100.0,
                "emax": 100.0,
                "pmax_charge": 50.0,
            },
            {
                "uid": 3,
                "name": "B_HALF",
                "eini": 50.0,
                "emax": 100.0,
                "pmax_charge": 50.0,
            },
            {
                "uid": 4,
                "name": "B_FREE",
                "eini": 100.0,
                "emax": 100.0,
                "pmax_charge": 50.0,
            },
        ],
        "user_constraint_array": [
            {
                "name": f"{b}_charge_source",
                "expression": f"demand('{b}_dem').load - generator('{g}').generation <= 0",
            }
            for b, g in (("B_OUT", "PV_OUT"), ("B_FULL", "PV"), ("B_HALF", "PV"))
        ]
        + [{"name": "other", "expression": "x <= 1"}],
    }
    day = [0.0] * 7 + [80.0] * 11 + [0.0] * 6
    pv = [(1, h + 1, 2, v) for h, v in enumerate(day)] + _hours(2, 80.0, range(2, 3))
    _write(tmp_path / "Generator" / "pmax.parquet", _hours(1, 0.0) + pv)
    rows = reconcile_battery_close(system, tmp_path, 2, 0.48)
    got = {
        r["name"]: (r["reason"], r["first_stage"], r["stages_without_charge"])
        for r in rows
    }
    assert got == {"B_OUT": ("no_charge", 1, 2), "B_FULL": ("eini_full", 1, 1)}
    df = pd.read_parquet(tmp_path / "Battery" / "annual_standing_loss.parquet")
    full = df[df.uid == 2].sort_values("stage").value.to_numpy()
    assert np.allclose(full, [0.0, 0.48])


def test_commitment_by_generator_name_is_reconciled(tmp_path: Path) -> None:
    """--base pcp keeps PCP name refs: uc_ERSA_BIOBIO (2026-05-25).

    Must-run, scalar Commitment.pmin 20.5 = PCP pmax, but the later (PLP)
    phases give the plant 19 MW: the minimum is clamped there, by name.
    """
    system = {
        "generator_array": [
            {"uid": 9, "name": "ERSA_BIOBIO", "pmax": "pmax", "type": "biomass"},
        ],
        "commitment_array": [
            {
                "uid": 3,
                "name": "uc_ERSA_BIOBIO",
                "generator": "ERSA_BIOBIO",
                "pmin": 20.5,
                "must_run": True,
            },
        ],
    }
    pmax = _hours(9, 20.5) + _hours(9, 19.0, range(3, 4))
    _write(tmp_path / "Generator" / "pmax.parquet", pmax)
    rep = reconcile_pmin(system, tmp_path, N, KEYS)
    assert rep["commitment_pmin_clamped_rows"] == 24
    assert rep["commitment_pmin_clamped"][0]["name"] == "uc_ERSA_BIOBIO"
    cp = pd.read_parquet(tmp_path / "Commitment" / "pmin.parquet")
    assert np.allclose(cp[cp.stage <= 2].value, 20.5)
    assert np.allclose(cp[cp.stage == 3].value, 19.0)
    assert system["commitment_array"][0]["pmin"] == "pmin"


def test_charge_sources_native_and_plp() -> None:
    """``Battery.charge_source`` (name / uid) and PLP ``*_charge_source`` rows."""

    system = {
        "generator_array": [{"uid": 7, "name": "PV7"}],
        "battery_array": [
            {"name": "B1", "charge_source": "PV1"},
            {"name": "B2", "charge_source": 7},
            {"name": "B3", "charge_source": 99},
            {"name": "B4"},
        ],
        "user_constraint_array": [
            {
                "name": "B5_charge_source",
                "expression": "battery('B5').charge - generator('PV5').generation <= 0",
            },
            {"name": "OTHER", "expression": "generator('X').generation <= 1"},
        ],
    }
    assert _charge_sources(system) == {"B5": "PV5", "B1": "PV1", "B2": "PV7"}


def test_free_status_sentinel_is_not_a_pin(tmp_path: Path) -> None:
    """``fixed_status = -1`` pins nothing (gtopt: only [0, 1] pins u).

    A must-run unit whose schedule is -1 (free) is still forced on by
    ``must_run``, so its P = 0 hours are released; a -1 is never read as
    "fixed off" (the Generator.pmin of a hydro unit stays).
    """
    system = {
        "generator_array": [
            {"uid": 1, "name": "OUT", "pmax": "pmax"},
            {"uid": 2, "name": "HYD", "pmax": 80.0, "pmin": 5.0, "type": "hydro_ror"},
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_OUT",
                "generator": 1,
                "must_run": True,
                "fixed_status": "fixed_status",
            },
            {
                "uid": 2,
                "name": "uc_HYD",
                "generator": 2,
                "fixed_status": "fixed_status",
            },
        ],
    }
    _write(
        tmp_path / "Generator" / "pmax.parquet",
        [(st, b, 1, 0.0 if b <= 3 else 40.0) for st, b, _, _ in _hours(1, 0)],
    )
    _write(
        tmp_path / "Commitment" / "fixed_status.parquet",
        _hours(1, -1.0) + _hours(2, -1.0),
    )
    rep = reconcile_pmin(system, tmp_path, N, KEYS)
    released = rep["commitment_forced_on_released"]
    assert len(released) == 1
    rel = released[0]
    assert (rel["name"], rel["blocks"], rel["first_block"]) == ("uc_OUT", 3, 1)
    fs = pd.read_parquet(tmp_path / "Commitment" / "fixed_status.parquet")
    o = fs[fs.uid == 1].sort_values("block").value.to_numpy()
    assert (o[:3] == 0.0).all() and (o[3:N] == -1.0).all()  # released, rest free
    assert rep["generator_pmin_fixed_off_rows"] == 0


def test_carry_on_first_hour_rule() -> None:
    """Min up carry-over: on, hours set and below min_up_time."""
    on = {"initial_status": 1.0, "initial_hours": 2.0, "min_up_time": 6.0}
    assert carry_on_first_hour(on)
    assert not carry_on_first_hour({**on, "initial_hours": 6.0})  # served
    assert not carry_on_first_hour({**on, "initial_status": 0.0})  # off
    unset = {k: v for k, v in on.items() if k != "initial_hours"}
    assert not carry_on_first_hour(unset)  # no carry-over without hours
    assert not carry_on_first_hour({**on, "min_up_time": None})
    assert carry_on_first_hour({**on, "initial_hours": -2.0})  # magnitude
    # by start type: the longest time, or the one of the given type
    typed = {**on, "initial_hours": 8.0, "cold_min_up_time": 10.0}
    assert carry_on_first_hour(typed)
    assert not carry_on_first_hour({**typed, "initial_start_type": "hot"})


def test_min_up_carry_over_raises_initial_power(tmp_path: Path) -> None:
    """A unit kept on by its min up carry-over gets the ramp fix too."""
    system = {
        "generator_array": [{"uid": 1, "name": "CARRY", "pmax": 100.0}],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_CARRY",
                "generator": 1,
                "pmin": 80.0,
                "initial_status": 1.0,
                "initial_hours": 2.0,
                "min_up_time": 8.0,
                "initial_power": 10.0,
                "ramp_up": 30.0,
            },
            {
                "uid": 2,
                "name": "uc_FREE",
                "generator": 1,
                "pmin": 80.0,
                "initial_status": 1.0,
                "initial_hours": 12.0,
                "min_up_time": 8.0,
                "initial_power": 10.0,
                "ramp_up": 30.0,
            },
        ],
    }
    rep = reconcile_pmin(system, tmp_path, N)
    carry, free = system["commitment_array"]
    assert carry["initial_power"] == pytest.approx(50.0)  # 80 - ramp_up 30
    assert free["initial_power"] == pytest.approx(10.0)  # may shut down
    assert [r["name"] for r in rep["commitment_initial_ramp_adjusted"]] == ["uc_CARRY"]

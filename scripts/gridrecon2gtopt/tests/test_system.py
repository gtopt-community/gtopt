# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""System-level features: backbone taps, feeder splits, sales groups,
representative blocks, plants, network variants, Parquet schedules and
the energy summary (synthetic data only)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow.parquet as pq
import pytest

from gtopt_shared.committed_csv import read_csv_frame
from gridrecon2gtopt.__main__ import main
from gridrecon2gtopt.blocks import representative_blocks
from gridrecon2gtopt.build import (
    StudyConfig,
    build,
    calibrate,
    expand_backbone,
    plant_units,
    split_feeders,
    write,
)
from gridrecon2gtopt.case import BackboneLine, CaseOptions, Regulator, build_case
from gridrecon2gtopt.electrical import CATALOGUE, size_tree
from gridrecon2gtopt.geo import LocalProjection
from gridrecon2gtopt.sources import (
    read_billing,
    read_daily_generation,
    read_hourly_profiles,
    read_transformers,
)
from gridrecon2gtopt.topology import Terminal, TreeParams, build_feeder_tree

# id, feeder, lon, lat, kVA, customers: feeder 1 is a 6 km line heading east
# (for the regulator), feeder 3 runs along the A-B subtransmission line
TX = [
    (1, 1, -72.060, -45.570, 75, 40),
    (2, 1, -72.040, -45.570, 45, 20),
    (3, 1, -72.010, -45.570, 300, 1),
    (4, 3, -72.200, -45.600, 15, 5),
    (5, 3, -72.300, -45.600, 10, 3),
    (6, 3, -72.395, -45.600, 25, 4),
]
SUBS = {"A": [-72.07, -45.57], "B": [-72.40, -45.60]}


def _write(root: Path, **over: Any) -> Path:
    feats = [
        {
            "type": "Feature",
            "geometry": {"type": "Point", "coordinates": [lon, lat]},
            "properties": {
                "Trafo_dx_id": float(i),
                "Poste_id": float(i),
                "Trafo_capacidad": kva,
                "Alimentador_id": float(fd),
                "Poste_Latitud": lat,
                "Poste_Longitud": lon,
                "EG_capacidad_instalada": 0.0,
                "Tipo_Demanda": "Disponible",
                "Descripcion": "EDELAYSEN",
            },
        }
        for i, fd, lon, lat, kva, _ in TX
    ]
    (root / "tx.geojson").write_text(json.dumps({"features": feats}), encoding="utf-8")
    agg = [
        {"Trafo_dx_id": float(i), "n_empalmes": c, "sum_cap_empalme": 2 * c}
        for i, *_, c in TX
    ]
    (root / "agg.json").write_text(json.dumps(agg), encoding="utf-8")
    bill = pd.DataFrame(
        {
            "anio": [2024, 2024, 2024, 2024, 2023],
            "mes": [11, 12, 12, 12, 12],
            "comuna": ["Uno", "Uno", "Uno", "Dos", "Uno"],
            "tarifa": ["BT1", "BT1", "AT4.3", "BT1", "BT1"],
            "energia_kwh": [4000.0, 6000.0, 2000.0, 3000.0, 99.0],
            "clientes_facturados": [50, 60, 1, 7, 1],
        }
    )
    bill.to_csv(root / "bill.csv", sep=";", decimal=",", index=False)
    blocks = pd.DataFrame(
        {
            "block": ["b01", "b02", "max_demand"],
            "hours": [10.0, 13.0, 1.0],
            "demand": [0.8, 0.4, 1.0],
            "solar": [0.5, 0.0, 0.9],
        }
    )
    blocks.to_csv(root / "blocks.csv", index=False)
    plants = [
        {
            "name": "pv_solar",
            "near": [-72.011, -45.570],
            "pmax": 0.2,
            "profile": "solar",
        },
    ]
    (root / "plants.json").write_text(json.dumps(plants), encoding="utf-8")
    cfg: dict[str, Any] = {
        "name": "sys",
        "transformers": "tx.geojson",
        "empalme_aggregates": "agg.json",
        "streets": None,
        "sales_source": "billing",
        "sales_year": 2024,
        "sales_csv": "bill.csv",
        "company_id": 24,
        "sales_comunas": [],
        "sales_groups": [
            {"comunas": ["Uno"], "feeders": ["1"]},
            {"comunas": ["Dos"], "feeders": ["3"]},
        ],
        "feeders": ["1", "3"],
        "substations": SUBS,
        "feeder_head": {"1": "A"},
        "feeder_split": {"3": ["A_B_t*", "B"]},
        "regulators": {"1": {"at_km": 2.0, "tap_min": 0.92}},
        "backbone": [
            {
                "name": "AB",
                "a": "A",
                "b": "B",
                "r_ohm": 33.0,
                "x_ohm": 22.0,
                "kv": 33.0,
                "mva": 5.0,
                "taps_km": 8.0,
                "path": [[-72.2, -45.6]],
            },
        ],
        "slack": "A",
        "plants": [
            {"name": "a_diesel", "bus": "A", "pmax": 5.0, "gcost": 250.0},
            {"name": "b_hydro", "near_substation": [-72.39, -45.6], "pmax": 1.0},
        ],
        "plants_json": "plants.json",
        "blocks_csv": "blocks.csv",
        "origin": [-72.2, -45.58],
        "variant": "mixed",
        "head_tap": [0.95, 1.05],
        "ac_check": "report",
        **over,
    }
    path = root / "cfg.json"
    path.write_text(json.dumps(cfg), encoding="utf-8")
    return path


def _cfg(tmp_path: Path, **over: Any) -> StudyConfig:
    return StudyConfig.load(_write(tmp_path, **over), tmp_path)


def test_expand_backbone_taps_and_referral(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path)
    cfg.backbone.append(["A", "B", None, "Al120"])
    cfg.backbone.append(
        {
            "a": "A",
            "b": "B",
            "r_ohm": 1.0,
            "x_ohm": 1.0,
            "transformer": True,
            "tap_min": 0.9,
            "tap_max": 1.1,
        }
    )
    bb = expand_backbone(cfg)
    taps = [s for s in cfg.substations if s.startswith("A_B_t")]
    assert len(taps) == len([b for b in bb if b.name.startswith("AB_")]) - 1
    assert len(taps) >= 2
    k = (23.0 / 33.0) ** 2
    sect = [b for b in bb if b.name.startswith("AB_")]
    assert sum(b.r_ohm for b in sect) == pytest.approx(33.0 * k)
    assert sect[0].a == "A" and sect[-1].b == "B"
    straight = bb[-2]
    assert straight.r_ohm > 0 and straight.name == ""
    assert bb[-1].transformer and bb[-1].tap_min == 0.9


def test_split_feeders_and_errors(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path)
    expand_backbone(cfg)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    out = split_feeders(tx, cfg, LocalProjection(*cfg.origin))
    subs = set(out.loc[out["feeder"] == "3", "sub_feeder"])
    assert "3_B" in subs and len(subs) >= 2
    assert set(out.loc[out["feeder"] == "1", "sub_feeder"]) == {"1"}
    assert cfg.feeder_head["3_B"] == "B"
    cfg.feeder_split = {"3": ["nothing*"]}
    with pytest.raises(ValueError, match="no substation"):
        split_feeders(tx, cfg, LocalProjection(*cfg.origin))


def test_billing_and_group_calibration(tmp_path: Path) -> None:
    _write(tmp_path)
    b = read_billing(tmp_path / "bill.csv", 2024, ["Uno"])
    bt = b[b["level"] == "BT"].iloc[0]
    assert bt["mwh"] == pytest.approx(10.0)
    assert bt["customers"] == 60
    cfg = _cfg(tmp_path)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    peak, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_bt_mwh"] == pytest.approx(10.0)
    assert info["groups"][0]["sales_at_mwh"] == pytest.approx(2.0)
    assert info["groups"][1]["sales_bt_mwh"] == pytest.approx(3.0)
    assert sum(peak.values()) == pytest.approx(1.5)
    assert info["energy_mwh"] == pytest.approx(15.0)


@pytest.mark.parametrize("variant", ["mixed", "ldf", "dc_equiv"])
def test_build_variants(tmp_path: Path, variant: str) -> None:
    cfg = _cfg(tmp_path, variant=variant)
    res = build(cfg)
    s = res.planning["system"]
    mo = res.planning["options"]["model_options"]
    names = {b["name"]: b for b in s["bus_array"]}
    hours = [b["duration"] for b in res.planning["simulation"]["block_array"]]
    assert hours == [10.0, 13.0, 1.0]
    assert mo["scale_objective"] == 1000.0
    prof = s["generator_profile_array"][0]
    assert prof["generator"] == "pv_solar" and prof["profile"] == [[[0.5, 0.0, 0.9]]]
    gens = {g["name"]: g for g in s["generator_array"]}
    assert gens["b_hydro"]["bus"] == "B"
    if variant == "dc_equiv":
        assert "network_model" not in mo and mo["ac_check"] == "report"
        assert {d["name"] for d in s["demand_array"]} >= {"eq_A", "eq_B"}
        assert gens["pv_solar"]["bus"] == "A"  # embedded plant on its head
        assert not any(n.endswith("_mv") for n in names)
    else:
        assert mo["network_model"] == "lindistflow"
        assert gens["pv_solar"]["bus"] == "tx3"
        hd = next(ln for ln in s["line_array"] if ln["name"] == "hd_A")
        assert hd["type"] == "transformer" and hd["tap_ratio_min"] == 0.95
        reg = next(ln for ln in s["line_array"] if ln["name"] == "reg_1")
        assert reg["tap_ratio_min"] == 0.92 and "reg1" in names
        assert res.calibration["regulators"][0]["feeder"] == "1"
        if variant == "mixed":
            assert names["A"]["network_model"] == "dc"
            assert "network_model" not in names["A_mv"]
            assert mo["ldf_boundary_q"] == "pf_band"
            assert mo["ldf_voltage_max"] == 23.0
            assert names["A"]["reference_voltage"] == 1.0  # AC check per area
        else:
            assert "network_model" not in names["A"]
            assert names["A"]["reference_voltage"] > 0
        # every bus of the reconstructed feeders is placed (map view)
        assert all("lat" in b and "lon" in b for b in s["bus_array"])
        assert "lat" in names["reg1"]
    assert gens["pv_solar"]["lat"] < 0.0 and gens["pv_solar"]["lon"] < 0.0
    assert all(-90 <= b["lat"] <= 90 for b in s["bus_array"] if "lat" in b)


@pytest.mark.parametrize("variant", ["mixed", "ldf", "dc_equiv"])
def test_system_ac_check_and_vset(tmp_path: Path, variant: str) -> None:
    """``system_ac_check`` adds the whole-system AC check to the mixed
    variant only; a plant ``vset`` reaches its generator in every one."""
    plants = [
        {"name": "a_diesel", "bus": "A", "pmax": 5.0, "gcost": 250.0, "vset": 1.03},
        {"name": "b_hydro", "near_substation": [-72.39, -45.6], "pmax": 1.0},
    ]
    cfg = _cfg(tmp_path, variant=variant, system_ac_check=True, plants=plants)
    plan = build(cfg).planning
    mo = plan["options"]["model_options"]
    gens = {g["name"]: g for g in plan["system"]["generator_array"]}
    assert gens["a_diesel"]["vset"] == 1.03
    assert "vset" not in gens["b_hydro"]
    if variant == "mixed":
        assert mo["ac_check"] == "report"
        assert mo["ac_check_lindistflow"] == "system"
        assert mo["ac_check_pv_dispatched"] is True
    else:
        assert "ac_check_lindistflow" not in mo
    if variant == "dc_equiv":
        assert mo["ac_check_pv_dispatched"] is True
        assert mo["ac_check_q_limits_retry"] is True
    else:
        assert "ac_check_q_limits_retry" not in mo
    off = build(_cfg(tmp_path, variant=variant)).planning
    off_mo = off["options"]["model_options"]
    assert "ac_check_lindistflow" not in off_mo
    assert "ac_check_q_limits_retry" not in off_mo


def test_build_no_geo(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path, variant="ldf")
    cfg.geo = False
    s = build(cfg).planning["system"]
    assert not any("lat" in b for b in s["bus_array"])
    assert not any("lat" in g for g in s["generator_array"])


def test_regulator_beyond_feeder_is_skipped(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path, regulators={"1": {"at_km": 500.0}})
    res = build(cfg)
    assert res.calibration["regulators"] == []


def test_plant_profile_errors(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path, blocks_csv=None)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    with pytest.raises(ValueError, match="needs blocks_csv"):
        plant_units(cfg, tx, LocalProjection(*cfg.origin), None)
    cfg.plants_json = None
    cfg.plants = [{"name": "w", "bus": "A", "pmax": 1.0, "profile": {"peak": 0.3}}]
    gens, prof = plant_units(cfg, tx, LocalProjection(*cfg.origin), None)
    assert gens[0]["qmax"] == 0.5
    assert prof[0]["profile"] == [[[0.3, 1.0, 1.0]]]


def test_write_parquet_and_cli(tmp_path: Path) -> None:
    cfg_path = _write(tmp_path)
    out = tmp_path / "case"
    rc = main(
        [
            "build",
            "--config",
            str(cfg_path),
            "--data-root",
            str(tmp_path),
            "-o",
            str(out),
            "--variant",
            "dc_equiv",
            "--parquet",
            "--name",
            "sysdc",
        ]
    )
    assert rc == 0
    plan = json.loads((out / "sysdc.json").read_text(encoding="utf-8"))
    assert plan["options"]["input_directory"] == "sysdc"
    assert plan["options"]["input_format"] == "parquet"
    assert all(d["lmax"] == "lmax" for d in plan["system"]["demand_array"])
    t = pq.read_table(out / "sysdc/Demand/lmax.parquet")
    assert t.schema.field("uid").type == "int32"
    assert t.schema.field("block").type == "int16"
    assert t.num_rows == 3 * len(plan["system"]["demand_array"])
    p = pq.read_table(out / "sysdc/GeneratorProfile/profile.parquet").to_pandas()
    assert p["value"].tolist() == [0.5, 0.0, 0.9]
    tx = read_csv_frame(out / "transformers.csv")
    assert "sub_feeder" in tx.columns and "customers" in tx.columns


def test_write_parquet_without_profiles(tmp_path: Path) -> None:
    cfg = _cfg(tmp_path, variant="dc_equiv", plants_json=None)
    res = build(cfg)
    write(res, tmp_path / "o", parquet=True)
    assert (tmp_path / "o/sys/Demand/lmax.parquet").exists()
    assert not (tmp_path / "o/sys/GeneratorProfile").exists()


def test_build_case_variant_checks() -> None:
    terms = [Terminal("1", 1000.0, 0.0, 100.0, 10.0)]
    tree = build_feeder_tree("F", (0.0, 0.0), terms, None, TreeParams(knn=2))
    segs = {"F": size_tree(tree, 23.0, 0.6)}
    with pytest.raises(ValueError, match="variant"):
        build_case([tree], segs, {"1": 0.1}, {"F": "S"}, CaseOptions(variant="x"))
    hx = BackboneLine("S", "S_mv", 0.1, 0.5, 10.0, tap_min=0.9, tap_max=1.1)
    plan = build_case(
        [tree],
        segs,
        {"1": 0.1},
        {"F": "S"},
        CaseOptions(variant="mixed", ac_check="slp"),
        head_tx={"S": hx},
        regulators=[Regulator("F", "nope")],
        backbone=[
            BackboneLine.from_conductor("S", "T", 1.0, CATALOGUE[0], 23.0),
            BackboneLine.from_conductor("S", "T", 1.0, CATALOGUE[0], 23.0),
        ],
    )
    lines = plan["system"]["line_array"]
    assert [ln["name"] for ln in lines][:2] == ["bb_S_T", "bb_S_T_2"]
    hd = next(ln for ln in lines if ln["name"] == "hd_S")
    assert hd["resistance"] == pytest.approx(0.1) and hd["tap_ratio_max"] == 1.1
    mo = plan["options"]["model_options"]
    assert mo["ldf_slp_iterations"] == 12
    gens = plan["system"]["generator_array"]
    assert gens[0]["name"] == "import_S"  # no plants: an import unit per source
    with pytest.raises(ValueError, match="unknown bus"):
        build_case(
            [tree],
            segs,
            {"1": 0.1},
            {"F": "S"},
            CaseOptions(),
            generators=[{"name": "g", "bus": "zz", "pmax": 1.0}],
        )
    off = build_case(
        [tree],
        segs,
        {"1": 0.1},
        {"F": "S"},
        CaseOptions(variant="dc_equiv", ac_check="off"),
    )
    assert "ac_check" not in off["options"]["model_options"]


def test_representative_blocks_keep_energy() -> None:
    rng = np.random.default_rng(3)
    n = 24 * 20
    demand = 0.6 + 0.3 * np.sin(np.arange(n) * 2 * np.pi / 24) + 0.05 * rng.random(n)
    hourly = pd.DataFrame(
        {"demand": demand / demand.max(), "wind": rng.random(n), "flat": np.ones(n)}
    )
    bt = representative_blocks(hourly, k=6, extremes=("demand", "wind"))
    assert bt["hours"].sum() == pytest.approx(n)
    for c in ("demand", "wind", "flat"):
        assert (bt["hours"] * bt[c]).sum() == pytest.approx(hourly[c].sum())
    assert {"max_demand", "max_wind", "min_demand"} <= set(bt["block"])
    assert bt.loc[bt["block"] == "max_demand", "demand"].iloc[0] == pytest.approx(1.0)
    first = bt[bt["block"].str.startswith("b")]["demand"].tolist()
    assert first == sorted(first, reverse=True)
    # the same hour as two extremes is kept once
    one = representative_blocks(hourly[["demand"]], k=3, extremes=("demand", "demand"))
    assert (one["block"] == "max_demand").sum() == 1


def test_daily_generation_and_profiles(tmp_path: Path) -> None:
    rows: list[list[Any]] = [[None] * 4 for _ in range(7)]
    rows += [
        [None, "SYS", "SYS", "OTHER"],
        [None, "Eólica", "Hidráulica", "Eólica"],
        [None, "Sub", "Sub", "Sub"],
        ["2024-01-01", 10.0, 20.0, 99.0],
        ["2024-01-02", 11.0, "x", 99.0],
        ["Total", 21.0, 20.0, 198.0],
    ]
    xlsx = tmp_path / "gen.xlsx"
    pd.DataFrame(rows).to_excel(xlsx, sheet_name="2024", header=False, index=False)
    d = read_daily_generation(xlsx, 2024, system="SYS", subsystem="Sub")
    assert list(d.columns) == ["Eólica", "Hidráulica"]
    assert d["Eólica"].tolist() == [10.0, 11.0]
    assert d["Hidráulica"].tolist() == [20.0, 0.0]
    csv = tmp_path / "p.csv"
    pd.DataFrame(
        {"time": [1, 2], "scenario": [1, 1], "a": [1.0, "x"], "b": [2.0, 3.0]}
    ).to_csv(csv, index=False)
    p = read_hourly_profiles(csv)
    assert list(p.columns) == ["a", "b"] and p["a"].tolist() == [1.0, 0.0]


def _results(root: Path) -> None:
    rows = {
        "Demand/load_sol_s0_p0.csv": [(1, 1, 2.0), (2, 1, 1.0)],
        "Demand/fail_sol_s0_p0.csv": [(1, 1, 0.1)],
        "Generator/generation_sol_s0_p0.csv": [(1, 1, 2.2), (2, 1, 1.1)],
        "Line/loss_sol_s0_p0.csv": [(1, 1, 0.1), (2, 1, 0.05)],
        "Line/lossac_sol_s0_p0.csv": [(1, 1, 0.2)],
        "Bus/vac_sol_s0_p0.csv": [(1, 1, 0.97), (2, 1, 1.01)],
        "Bus/balance_dual_s0_p0.csv": [(1, 1, 100.0), (2, 1, 50.0)],
    }
    for rel, vals in rows.items():
        (root / rel).parent.mkdir(parents=True, exist_ok=True)
        pd.DataFrame(
            [
                {"scenario": 1, "stage": 1, "block": b, "uid": u, "value": v}
                for b, u, v in vals
            ]
        ).to_csv(root / rel, index=False)


def test_energy_summary_cli(tmp_path: Path) -> None:
    plan = {
        "simulation": {
            "block_array": [
                {"uid": 1, "name": "p", "duration": 10.0},
                {"uid": 2, "name": "v", "duration": 30.0},
            ]
        },
        "system": {
            "bus_array": [{"uid": 1, "name": "A"}],
            "generator_array": [{"uid": 1, "name": "a_diesel"}],
        },
    }
    case = tmp_path / "c"
    case.mkdir()
    (case / "c.json").write_text(json.dumps(plan), encoding="utf-8")
    (case / "calibration.json").write_text("{}", encoding="utf-8")
    _results(case / "out")
    out = tmp_path / "e.json"
    rc = main(
        [
            "validate",
            "--case-dir",
            str(case),
            "--results",
            str(case / "out"),
            "--energy",
            "--substations",
            "A",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    e = json.loads(out.read_text(encoding="utf-8"))
    assert e["served_mwh"] == pytest.approx(50.0)
    assert e["curtailed_mwh"] == pytest.approx(1.0)
    assert e["generation_mwh_by_technology"] == {"diesel": pytest.approx(55.0)}
    assert e["loss_lp_mwh"] == pytest.approx(2.5)
    assert e["loss_ac_mwh"] == pytest.approx(2.0)
    assert e["peak_block"] == 1 and e["peak_generation_mw"] == pytest.approx(2.2)
    assert e["v_ac_min"] == pytest.approx(0.97)
    assert e["mean_price_by_substation"]["A"] == pytest.approx(62.5)
    assert e["peak_price_by_substation"]["A"] == pytest.approx(100.0)

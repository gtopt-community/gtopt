# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic end-to-end test of ``build`` and the CLI (no real data)."""

from __future__ import annotations

import json
from typing import Any
from pathlib import Path

import pandas as pd
import pytest

from gtopt_shared.committed_csv import (
    MIN_ZST_BYTES,
    read_csv_frame,
    resolve_csv_path,
)
from gridrecon2gtopt.__main__ import main
from gridrecon2gtopt.build import (
    StudyConfig,
    apply_head_targets,
    build,
    calibrate,
    head_block_factors,
    tree_params,
    write,
)
from gridrecon2gtopt.sources import inventory_summary, read_sales, read_transformers

TX = [  # id, feeder, lon, lat, kVA, customers
    (1, 1, -72.0690, -45.5700, 75, 40),
    (2, 1, -72.0670, -45.5700, 45, 20),
    (3, 1, -72.0650, -45.5690, 300, 1),
    (4, 2, -72.0900, -45.5900, 15, 5),
    (5, 2, -72.1000, -45.6000, 10, 3),
]


def _write_inputs(root: Path) -> Path:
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
    streets = {
        "features": [
            {
                "geometry": {
                    "type": "LineString",
                    "coordinates": [
                        [-72.071, -45.5701],
                        [-72.068, -45.5701],
                        [-72.064, -45.5701],
                    ],
                },
                "properties": {"highway": "residential"},
            }
        ]
    }
    (root / "streets.geojson").write_text(json.dumps(streets), encoding="utf-8")
    header = (
        "Tipo Ingreso;Tarifa;Id_Empresa;Nombre_Empresa;Año;Mes;Id_sector;Id_comuna;"
        "Nombre_comuna;Id_SE primaria;Nombre_SE_primaria;Tipo de suministro;"
        "Cantidad_clientes;E1;E2;P1;P2;P3"
    )
    coy = "24,0;Ed;2020,0;12,0;S;11101,0;Coihaique;X;Tehuel 023;1,0"
    rows = [
        f"VENTAS_REGULADOS;BT1a;{coy};60;10000,0;0;0;0;0",
        f"VENTAS_REGULADOS;AT4.3;{coy};1;4000,0;0;0;0;0",
        "VENTAS_REGULADOS;BT1a;6,0;Other;2020,0;12,0;S;5101,0;Valpo;Y;Z;1,0;9;9,0;0;0;0;0",
    ]
    (root / "eyp.csv").write_bytes(
        ("\n".join([header, *rows]) + "\n").encode("latin-1")
    )
    cfg = {
        "name": "synth",
        "transformers": "tx.geojson",
        "empalme_aggregates": "agg.json",
        "streets": "streets.geojson",
        "sales_csv": "eyp.csv",
        "company_id": 24,
        "sales_comunas": ["Coihaique"],
        "feeders": ["1", "2"],
        "substations": {
            "SE": [-72.0700, -45.5710],
            "UP": [-72.0800, -45.5800],
            "J": [-72.08, -45.58],
        },
        "head_candidates": ["SE", "UP"],
        "feeder_head": {"1": "SE"},
        "backbone": [
            ["SE", "UP", None, "Al120"],
            {"a": "UP", "b": "J", "r_ohm": 1.0, "x_ohm": 2.0, "kv": 46.0, "mva": 10.0},
        ],
        "slack": "UP",
        "trunk": [100, "Cu34", 5.0],
        "plants": [
            {
                "name": "pv",
                "near": [-72.065, -45.569],
                "pmax": 0.1,
                "profile": {"peak": 0.0},
            },
            {"name": "hydro", "bus": "UP", "pmax": 1.0},
        ],
        "blocks": {"peak": 1.0, "valley": 0.4},
        "origin": [-72.07, -45.57],
    }
    path = root / "cfg.json"
    path.write_text(json.dumps(cfg), encoding="utf-8")
    return path


def test_build_end_to_end(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    cfg = StudyConfig.load(cfg_path, tmp_path)
    res = build(cfg)
    f = res.feeders.set_index("feeder")
    assert f.loc["1", "head"] == "SE"  # explicit
    assert f.loc["2", "head"] == "UP"  # nearest candidate
    grp = res.calibration["groups"][0]
    assert grp["sales_bt_mwh"] == pytest.approx(10.0)
    assert grp["sales_at_mwh"] == pytest.approx(4.0)
    peak_total = res.calibration["peak_mw"]
    assert res.transformers["peak_mw"].sum() == pytest.approx(peak_total)
    s = res.planning["system"]
    # with generators no import unit is added
    assert {g["name"] for g in s["generator_array"]} == {"pv", "hydro"}
    assert s["generator_profile_array"][0]["profile"] == [[[0.0, 1.0]]]
    assert any(seg == "Cu34" for seg in res.segments["conductor"])
    bb = next(ln for ln in s["line_array"] if ln["name"] == "bb_UP_J")
    assert bb["resistance"] == pytest.approx(0.25)  # referred from 46 to 23 kV
    write(res, tmp_path / "case")
    assert (tmp_path / "case/synth.json").exists()
    assert set(read_csv_frame(tmp_path / "case/transformers.csv").columns) >= {
        "tx_id",
        "kva",
        "peak_mw",
    }


@pytest.mark.parametrize("mode", ["auto", "always"])
def test_build_compress_csv_same_case_and_tables(tmp_path: Path, mode: str) -> None:
    """--compress-csv: the case JSON is unchanged and every derived table
    reads back equal to the plain one (auto keeps < 4 KiB tables plain)."""
    cfg = StudyConfig.load(_write_inputs(tmp_path), tmp_path)
    res = build(cfg)
    write(res, tmp_path / "never", compress_csv="never")
    write(res, tmp_path / mode, compress_csv=mode)
    assert (tmp_path / mode / "synth.json").read_bytes() == (
        tmp_path / "never" / "synth.json"
    ).read_bytes()
    for table in ("transformers", "feeders", "segments"):
        plain = tmp_path / "never" / f"{table}.csv"
        assert plain.exists()
        packed = resolve_csv_path(tmp_path / mode / f"{table}.csv")
        raw = plain.stat().st_size
        expect_zst = mode == "always" or raw >= MIN_ZST_BYTES
        assert packed.name.endswith(".csv.zst") == expect_zst, table
        pd.testing.assert_frame_equal(read_csv_frame(packed), pd.read_csv(plain))


def test_cli_build_inventory_lv(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    cfg_path = _write_inputs(tmp_path)
    assert (
        main(
            [
                "build",
                "--config",
                str(cfg_path),
                "--data-root",
                str(tmp_path),
                "-o",
                str(tmp_path / "c"),
            ]
        )
        == 0
    )
    assert "synth" not in capsys.readouterr().err
    inv = pd.DataFrame(
        {
            "empresa_id": [24, 24, 24, 24, 6],
            "comuna_id": [11101] * 5,
            "cudn": ["CDAACU3A013013", "SA3AA0010075", "PX", "CDAXX", "CDAACU3A013013"],
            "tipo_tension_id": [1, 1, 2, 1, 1],
            "estado": ["A", "A", "A", "A", "A"],
            "Cantidad": [12.5, 3.0, 40.0, 1.0, 99.0],
        }
    )
    inv.to_parquet(tmp_path / "inv.parquet")
    summ = inventory_summary(tmp_path / "inv.parquet", 24)
    cond = summ[summ["kind"] == "conductor"]
    assert cond["km"].sum() == pytest.approx(12.5)
    assert int(cond["section_mm2"].iloc[0]) == 13
    tx = summ[summ["kind"] == "tx"]
    assert float(tx["kva"].iloc[0]) == 75.0
    assert (
        main(
            [
                "inventory",
                str(tmp_path / "inv.parquet"),
                "-o",
                str(tmp_path / "inv.csv"),
            ]
        )
        == 0
    )
    emp = {
        "features": [
            {
                "properties": {
                    "Trafo_dx_id": 1.0,
                    "Capacidad_empalme": 2,
                    "Poste_Latitud": -45.57,
                    "Poste_Longitud": -72.069,
                    "Descripcion": "EDELAYSEN",
                }
            }
        ]
    }
    (tmp_path / "emp.geojson").write_text(json.dumps(emp), encoding="utf-8")
    assert (
        main(
            [
                "lv",
                "--transformers",
                str(tmp_path / "tx.geojson"),
                "--empalmes",
                str(tmp_path / "emp.geojson"),
                "-o",
                str(tmp_path / "lv.csv"),
            ]
        )
        == 0
    )
    assert pd.read_csv(tmp_path / "lv.csv")["customers"].tolist() == [1.0]
    sales = read_sales(tmp_path / "eyp.csv", 24)
    assert sorted(sales["level"]) == ["AT", "BT"]


def test_cli_validate(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    case = tmp_path / "c"
    assert (
        main(
            [
                "build",
                "--config",
                str(cfg_path),
                "--data-root",
                str(tmp_path),
                "-o",
                str(case),
            ]
        )
        == 0
    )
    res = case / "out"
    for sub in ("Demand", "Generator", "Line", "Bus"):
        (res / sub).mkdir(parents=True)
    row = {"scenario": 1, "stage": 1, "block": 1, "uid": 1, "value": 0.5}
    for rel in (
        "Demand/load_sol_s0_p0.csv",
        "Generator/generation_sol_s0_p0.csv",
        "Line/lossac_sol_s0_p0.csv",
        "Bus/vac_sol_s0_p0.csv",
    ):
        pd.DataFrame([row]).to_csv(res / rel, index=False)
    out = tmp_path / "v.json"
    assert (
        main(
            [
                "-v",
                "validate",
                "--case-dir",
                str(case),
                "--results",
                str(res),
                "-o",
                str(out),
            ]
        )
        == 0
    )
    rep = json.loads(out.read_text(encoding="utf-8"))
    assert rep["blocks"]["peak"]["buses_low"] == 1  # 0.5 pu < vmin


def test_sales_groups_by_primary_substation(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    eyp = tmp_path / "eyp.csv"
    other = (
        "VENTAS_REGULADOS;BT1a;24,0;Ed;2020,0;12,0;S;11101,0;Coihaique;W;"
        "Otra 013;1,0;30;5000,0;0;0;0;0\n"
    )
    eyp.write_bytes(eyp.read_bytes() + other.encode("latin-1"))
    cfg = StudyConfig.load(cfg_path, tmp_path)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    cfg.sales_groups = [{"feeders": ["1", "2"], "se": ["tehuel 023"]}]
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_bt_mwh"] == pytest.approx(10.0)
    assert info["groups"][0]["sales_at_mwh"] == pytest.approx(4.0)
    assert info["groups"][0]["se"] == ["tehuel 023"]
    cfg.sales_groups = [{"feeders": ["1"], "se": ["OTRA 013"], "comunas": ["X"]}]
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_bt_mwh"] == pytest.approx(0.0)
    cfg.sales_groups = [{"feeders": ["1"], "se": ["OTRA 013"], "comunas": []}]
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_bt_mwh"] == pytest.approx(5.0)
    # comuna-only groups keep the previous behaviour (all SEs of the comuna)
    cfg.sales_groups = [{"feeders": ["1", "2"], "comunas": ["Coihaique"]}]
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_bt_mwh"] == pytest.approx(15.0)


def test_distributor_filter(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    n_all = len(read_transformers(tmp_path / "tx.geojson", company="*"))
    assert n_all > 0
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.distributor = "*"
    res = build(cfg)
    assert len(res.transformers) == n_all
    assert read_transformers(tmp_path / "tx.geojson", company="NONE").empty


def test_tree_knobs_from_config(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    p = tree_params({"knn": 2.0, "street_penalty": 10})
    assert p.knn == 2 and isinstance(p.knn, int)
    assert p.street_penalty == pytest.approx(10.0)
    with pytest.raises(ValueError, match="unknown tree"):
        tree_params({"bogus": 1.0})
    knobs = {"knn": 1, "street_penalty": 10.0, "snap_max_m": 60.0}
    cfg = StudyConfig.load(cfg_path, tmp_path)
    explicit = build(cfg, tree_params(knobs)).feeders["mv_km"].to_numpy()
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.tree = knobs
    assert build(cfg).feeders["mv_km"].to_numpy() == pytest.approx(explicit)


def test_free_client_sales(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    eyp = tmp_path / "eyp.csv"
    rows = (
        "PEAJES_DX;Peajes;24,0;Ed;2020,0;12,0;S;11101,0;Coihaique;X;"
        "Tehuel 023;1,0;1;3000,0;0;0;0;0\n"
        "VENTAS_NO_REGULADOS;No reg;24,0;Ed;2020,0;12,0;S;11101,0;Coihaique;X;"
        "Tehuel 023;1,0;0;1000,0;0;0;0;0\n"
    )
    eyp.write_bytes(eyp.read_bytes() + rows.encode("latin-1"))
    cfg = StudyConfig.load(cfg_path, tmp_path)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_at_mwh"] == pytest.approx(4.0)
    assert info["groups"][0]["sales_free_mwh"] == pytest.approx(0.0)
    cfg.include_free_clients = True
    _, info = calibrate(cfg, tx, 10.0)
    assert info["groups"][0]["sales_free_mwh"] == pytest.approx(4.0)
    assert info["groups"][0]["sales_at_mwh"] == pytest.approx(8.0)


def test_head_mva_from_config(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)

    def head_ratings(cfg: StudyConfig) -> list[float]:
        lines = build(cfg).planning["system"]["line_array"]
        return [ln["tmax_ab"] for ln in lines if ln["name"].startswith("hd_")]

    cfg = StudyConfig.load(cfg_path, tmp_path)
    default = head_ratings(cfg)
    assert default
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_mva = 125.0
    rated = head_ratings(cfg)
    assert rated == pytest.approx([125.0] * len(default))
    assert rated != pytest.approx(default)


def test_point_loads(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    cfg = StudyConfig.load(cfg_path, tmp_path)
    base = build(cfg).planning["system"]["demand_array"]
    sub = next(iter(cfg.substations))
    lon, lat = cfg.substations[sub]
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.point_loads = [
        {"name": "depot", "bus": sub, "peak_mw": 2.0, "profile": {"peak": 0.5}},
        {"name": "client", "near_substation": [lon, lat], "peak_mw": 1.0},
        {"name": "shop", "near": [lon, lat], "peak_mw": 0.1, "power_factor": 0.9},
    ]
    res = build(cfg)
    dem = res.planning["system"]["demand_array"]
    assert len(dem) == len(base) + 3
    by = {d["name"]: d for d in dem}
    blocks = list(cfg.blocks)
    assert by["depot"]["bus"] == sub
    assert by["depot"]["lmax"][0][blocks.index("peak")] == pytest.approx(1.0)
    assert by["client"]["bus"] == sub
    assert by["client"]["lmax"][0] == pytest.approx([1.0] * len(blocks))
    assert by["shop"]["bus"].startswith("tx")
    assert by["shop"]["power_factor"] == pytest.approx(0.9)
    assert sorted(d["uid"] for d in dem) == list(range(1, len(dem) + 1))
    assert res.calibration["point_loads_peak_mw"] == pytest.approx(3.1)


def test_point_loads_errors(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    for bad, msg in (
        ({"name": "x", "bus": "nowhere", "peak_mw": 1.0}, "unknown bus"),
        ({"name": "x", "peak_mw": 1.0}, "needs bus"),
        ({"name": "x", "bus": "nowhere", "peak_mw": -1.0}, "negative"),
        (
            {"name": "x", "bus": "nowhere", "peak_mw": 1.0, "profile": "col"},
            "blocks_csv",
        ),
    ):
        cfg = StudyConfig.load(cfg_path, tmp_path)
        cfg.point_loads = [bad]
        with pytest.raises(ValueError, match=msg):
            build(cfg)


def test_rating_caps(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    base = build(StudyConfig.load(cfg_path, tmp_path))
    total = float(base.feeders["peak_mw"].sum())
    assert "cap" not in base.calibration
    # a feeder cap far below the load: everything above it is a gap
    cfg = StudyConfig.load(cfg_path, tmp_path)
    nf = base.feeders["feeder"].nunique()
    cfg.feeder_cap_mw = total / nf / 4.0
    cfg.tx_cap_factor = 10.0
    res = build(cfg)
    cap = res.calibration["cap"]
    assert all(res.feeders["peak_mw"] <= cfg.feeder_cap_mw + 1e-6)
    gap = cap["gap_total_mw"]  # rounded to 1e-6 MW
    assert float(res.feeders["peak_mw"].sum()) + gap == pytest.approx(total, abs=1e-6)
    gaps = [
        d
        for d in res.planning["system"]["demand_array"]
        if d["name"].startswith("gap_")
    ]
    assert len(gaps) == len(cap["gap_mw"]) >= 1
    peak_i = list(cfg.blocks).index("peak")
    assert sum(d["lmax"][0][peak_i] for d in gaps) == pytest.approx(
        cap["gap_total_mw"] * cfg.blocks["peak"], abs=1e-5
    )
    known = {b["name"] for b in res.planning["system"]["bus_array"]}
    assert all(d["bus"] in known for d in gaps)
    # drop: same caps, no gap demand
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.feeder_cap_mw = total / nf / 4.0
    cfg.cap_leftover = "drop"
    dem = build(cfg).planning["system"]["demand_array"]
    assert not [d for d in dem if d["name"].startswith("gap_")]
    cfg.cap_leftover = "x"
    with pytest.raises(ValueError, match="cap_leftover"):
        build(cfg)


def _head_totals(res: Any) -> dict[str, float]:
    return res.feeders.groupby("head")["peak_mw"].sum().to_dict()


def test_sales_growth(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    eyp = tmp_path / "eyp.csv"
    row = (
        "PEAJES_DX;Peajes;24,0;Ed;2020,0;12,0;S;11101,0;Coihaique;X;"
        "Tehuel 023;1,0;1;3000,0;0;0;0;0\n"
    )
    eyp.write_bytes(eyp.read_bytes() + row.encode("latin-1"))
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.include_free_clients = True
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    _, base = calibrate(cfg, tx, 10.0)
    cfg.sales_growth = {"regulated": 1.5, "free": 2.0}
    _, grown = calibrate(cfg, tx, 10.0)
    g0, g1 = base["groups"][0], grown["groups"][0]
    assert g1["sales_bt_mwh"] == pytest.approx(1.5 * g0["sales_bt_mwh"])
    assert g1["sales_free_mwh"] == pytest.approx(2.0 * g0["sales_free_mwh"])
    reg0 = g0["sales_at_mwh"] - g0["sales_free_mwh"]
    reg1 = g1["sales_at_mwh"] - g1["sales_free_mwh"]
    assert reg1 == pytest.approx(1.5 * reg0)
    assert grown["sales_growth"] == {"regulated": 1.5, "free": 2.0}
    assert "sales_growth" not in base
    cfg.sales_growth = {"bogus": 1.0}
    with pytest.raises(ValueError, match="sales_growth"):
        calibrate(cfg, tx, 10.0)


def test_head_targets_scale_and_cap(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    base = build(StudyConfig.load(cfg_path, tmp_path))
    assert "head_targets" not in base.calibration
    tot = _head_totals(base)
    assert len(tot) == 2  # one head per feeder
    (h1, p1), (h2, p2) = sorted(tot.items())
    pd.DataFrame(
        [
            {"head": h1, "peak_mw": 2.5 * p1, "cap_mw": None},
            {"head": h2, "peak_mw": None, "cap_mw": 0.5 * p2},
            {"head": "NOWHERE", "peak_mw": 7.0, "cap_mw": None},
        ]
    ).to_csv(tmp_path / "targets.csv", index=False)
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_targets = "targets.csv"
    res = build(cfg)
    after = _head_totals(res)
    assert after[h1] == pytest.approx(2.5 * p1)
    assert after[h2] == pytest.approx(0.5 * p2)
    info = res.calibration["head_targets"]
    assert info["heads"][h1]["before_mw"] == pytest.approx(p1, abs=1e-6)
    assert info["no_feeders_mw"] == {"NOWHERE": 7.0}
    assert info["after_mw"] == pytest.approx(2.5 * p1 + 0.5 * p2, abs=1e-5)
    # the demands follow the scaled peaks
    peak_i = list(cfg.blocks).index("peak")
    dem = res.planning["system"]["demand_array"]
    assert sum(d["lmax"][0][peak_i] for d in dem) == pytest.approx(
        (2.5 * p1 + 0.5 * p2) * cfg.blocks["peak"], abs=1e-4
    )
    # a cap above the load leaves the head unchanged
    pd.DataFrame([{"head": h2, "cap_mw": 10.0 * p2}]).to_csv(
        tmp_path / "cap.csv", index=False
    )
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_targets = "cap.csv"
    assert _head_totals(build(cfg))[h2] == pytest.approx(p2)


def test_head_targets_with_rating_caps_keep_head_total(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    tot = _head_totals(build(StudyConfig.load(cfg_path, tmp_path)))
    h1, p1 = sorted(tot.items())[0]
    pd.DataFrame([{"head": h1, "peak_mw": 3.0 * p1}]).to_csv(
        tmp_path / "targets.csv", index=False
    )
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_targets = "targets.csv"
    cfg.feeder_cap_mw = p1  # the target cannot fit the head's feeder
    res = build(cfg)
    gap = res.calibration["cap"]["gap_mw"].get(h1, 0.0)
    assert _head_totals(res)[h1] + gap == pytest.approx(3.0 * p1, abs=1e-5)


def test_head_targets_errors(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    for rows, msg in (
        ([{"head": "SE"}], "peak_mw and / or cap_mw"),
        ([{"peak_mw": 1.0}], "missing columns"),
        ([{"head": "SE", "peak_mw": -1.0}], "negative"),
        ([{"head": "SE", "peak_mw": 1.0}, {"head": "SE", "peak_mw": 2.0}], "dupl"),
    ):
        pd.DataFrame(rows).to_csv(tmp_path / "t.csv", index=False)
        cfg = StudyConfig.load(cfg_path, tmp_path)
        cfg.head_targets = "t.csv"
        with pytest.raises(ValueError, match=msg):
            build(cfg)


def test_head_blocks(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    base = build(StudyConfig.load(cfg_path, tmp_path))
    h1 = sorted(_head_totals(base))[0]
    pd.DataFrame(
        [
            {"head": h1, "block": "peak", "factor": 0.9},
            {"head": h1, "block": "valley", "factor": 0.7},
            {"head": "OTHER", "block": "peak", "factor": 1.0},
            {"head": "OTHER", "block": "valley", "factor": 0.5},
        ]
    ).to_csv(tmp_path / "hb.csv", index=False)
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_blocks = "hb.csv"
    res = build(cfg)
    info = res.calibration["head_blocks"]
    assert info["unused_heads"] == ["OTHER"]
    tx_head = dict(zip(res.transformers["tx_id"], res.transformers["sub_feeder"]))
    heads = dict(zip(res.feeders["feeder"].astype(str), res.feeders["head"]))
    peak = dict(zip(res.transformers["tx_id"], res.transformers["peak_mw"]))
    by = {d["name"]: d for d in res.planning["system"]["demand_array"]}
    old = {d["name"]: d for d in base.planning["system"]["demand_array"]}
    n = 0
    for t, f in tx_head.items():
        name = f"d{t}"
        if name not in by:
            continue
        if heads[str(f)] == h1:
            assert by[name]["lmax"][0] == pytest.approx(
                [0.9 * peak[t], 0.7 * peak[t]], abs=1e-6
            )
            n += 1
        else:
            assert by[name]["lmax"] == old[name]["lmax"]
    assert n == info["demands"] >= 1
    # every block of the case is needed
    pd.DataFrame([{"head": h1, "block": "peak", "factor": 1.0}]).to_csv(
        tmp_path / "bad.csv", index=False
    )
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_blocks = "bad.csv"
    with pytest.raises(ValueError, match="exactly the blocks"):
        build(cfg)
    pd.DataFrame(
        [
            {"head": h1, "block": "peak", "factor": -1.0},
            {"head": h1, "block": "valley", "factor": 1.0},
        ]
    ).to_csv(tmp_path / "neg.csv", index=False)
    cfg.head_blocks = "neg.csv"
    with pytest.raises(ValueError, match="negative"):
        build(cfg)


def test_head_blocks_dc_equiv_and_unset(tmp_path: Path) -> None:
    cfg_path = _write_inputs(tmp_path)
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.variant = "dc_equiv"
    base = build(cfg)
    eq = [
        d
        for d in base.planning["system"]["demand_array"]
        if d["name"].startswith("eq_")
    ]
    assert eq
    head = eq[0]["name"][3:]
    pd.DataFrame(
        [
            {"head": head, "block": "peak", "factor": 0.5},
            {"head": head, "block": "valley", "factor": 0.25},
        ]
    ).to_csv(tmp_path / "hb.csv", index=False)
    cfg.head_blocks = "hb.csv"
    res = build(cfg)
    d = next(
        x for x in res.planning["system"]["demand_array"] if x["name"] == eq[0]["name"]
    )
    p = eq[0]["lmax"][0][0] / cfg.blocks["peak"]
    assert d["lmax"][0] == pytest.approx([0.5 * p, 0.25 * p], abs=1e-5)
    # a row with neither value leaves the head unchanged; unset paths raise
    pd.DataFrame([{"head": head, "peak_mw": None, "cap_mw": None}]).to_csv(
        tmp_path / "t.csv", index=False
    )
    cfg = StudyConfig.load(cfg_path, tmp_path)
    cfg.head_targets = "t.csv"
    res = build(cfg)
    assert res.calibration["head_targets"]["heads"][head]["after_mw"] == pytest.approx(
        res.calibration["head_targets"]["heads"][head]["before_mw"]
    )
    cfg = StudyConfig.load(cfg_path, tmp_path)
    tx = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    with pytest.raises(ValueError, match="head_targets is not set"):
        apply_head_targets(cfg, tx, {}, {})
    with pytest.raises(ValueError, match="head_blocks is not set"):
        head_block_factors(cfg, ["peak"])

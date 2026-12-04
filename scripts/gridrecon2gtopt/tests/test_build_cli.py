# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic end-to-end test of ``build`` and the CLI (no real data)."""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pytest

from gridrecon2gtopt.__main__ import main
from gridrecon2gtopt.build import StudyConfig, build, write
from gridrecon2gtopt.sources import inventory_summary, read_sales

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
    assert set(pd.read_csv(tmp_path / "case/transformers.csv").columns) >= {
        "tx_id",
        "kva",
        "peak_mw",
    }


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

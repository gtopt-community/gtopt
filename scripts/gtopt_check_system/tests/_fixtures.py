# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small synthetic inputs: an infotec2gtopt build, gtopt cases, a CNE
workbook, substation sheets and run outputs (no network access)."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

# Reference (Infotécnica) network, 220 kV unless noted:
#   ALFA 66 =T= ALFA 220 -- BETA 220 -- GAMMA 220 -- DELTA 220   EPS 220 (island)
REF_BUSES = [
    (1, "ALFA 220", "ALFA", 220.0),
    (2, "BETA 220", "BETA", 220.0),
    (3, "GAMMA 220", "GAMMA", 220.0),
    (4, "ALFA 66", "ALFA", 66.0),
    (5, "DELTA 220", "DELTA", 220.0),
    (6, "EPS 220", "EPS", 220.0),
]
# uid, name, a, b, R ohm, X ohm, tmax, kind, length, sn_mva
REF_LINES = [
    (1, "ALFA - BETA 220KV C1", 1, 2, 4.84, 48.4, 300.0, "line", 100.0, None),
    (2, "BETA - GAMMA 220KV C1", 2, 3, 9.68, 96.8, 200.0, "line", 200.0, None),
    (3, "ALFA 220/66 T1", 1, 4, 0.484, 48.4, 100.0, "transformer", None, 100.0),
    (4, "GAMMA - DELTA 220KV C1", 3, 5, 4.84, 48.4, 150.0, "line", 100.0, None),
    (5, "FUERA DE SERVICIO", 3, 5, 4.84, 48.4, 150.0, "line", 100.0, None),
]
# uid, name, central, bus, kind, pmax, pmin_technical, source_id
REF_UNITS = [
    (1, "HE ALFA U1", "HE ALFA", 4, "hydro", 50.0, 10.0, 11),
    (2, "HE ALFA U2", "HE ALFA", 4, "hydro", 50.0, 10.0, 12),
    (3, "PFV SOL", "PFV SOL", 3, "solar", 100.0, 0.0, 13),
    (4, "TER GAMMA U1", "TER GAMMA", 3, "thermal", 200.0, 80.0, 14),
    (5, "CA S/E BETA F1", "", 2, "statcom", 10.0, 0.0, 15),
    (6, "PE VIENTO", "PE VIENTO", 5, "wind", 30.0, 0.0, 16),
    (7, "HP RIO", "HP RIO", 5, "hydro", 20.0, 0.0, 17),
    (8, "PMGD PFV LEJOS", "PMGD PFV LEJOS", 6, "solar", 3.0, 0.0, 18),
    (9, "TER MOTORES (U1-U10)", "TER MOTORES", 5, "thermal", 2.0, 0.0, 19),
]


def write_reference(d: Path) -> Path:
    """An ``infotec2gtopt build`` directory."""
    d.mkdir(parents=True, exist_ok=True)
    bus_array = [
        {"uid": u, "name": n, "voltage": kv, "description": f"infotecnica:{s}"}
        for u, n, s, kv in REF_BUSES
    ]
    line_array = []
    branches: dict[str, Any] = {}
    for uid, name, a, b, r, x, tmax, kind, length, sn in REF_LINES:
        line_array.append(
            {
                "uid": uid,
                "name": name,
                "type": kind,
                "bus_a": a,
                "bus_b": b,
                "voltage": 220.0,
                "resistance": r,
                "reactance": x,
                "tmax_ab": tmax,
                "tmax_ba": tmax,
            }  # fmt: skip
        )
        branches[str(uid)] = {"kind": kind, "length_km": length, "sn_mva": sn,
                              "in_service": uid != 5}  # fmt: skip
    gen_array = []
    units: dict[str, Any] = {}
    for uid, name, central, bus, kind, pmax, pmin, src in REF_UNITS:
        gen_array.append(
            {
                "uid": uid,
                "name": name,
                "type": kind,
                "bus": bus,
                "pmin": 0.0,
                "pmax": pmax,
                "capacity": pmax,
            }  # fmt: skip
        )
        units[str(uid)] = {"kind": "statcom" if kind == "statcom" else "generator",
                           "central": central, "pmin_technical": pmin,
                           "source_id": src}  # fmt: skip
    net = {"system": {"name": "ref", "bus_array": bus_array,
                      "line_array": line_array, "generator_array": gen_array}}  # fmt: skip
    (d / "network.json").write_text(json.dumps(net), encoding="utf-8")
    extras = {
        "buses": {
            str(u): {"kind": "substation", "site": s} for u, _, s, _ in REF_BUSES
        },
        "branches": branches,
        "units": units,
    }
    (d / "ac_extras.json").write_text(json.dumps(extras), encoding="utf-8")
    with (d / "mapping.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["kind", "uid", "name", "site", "kv", "central", "pmax", "key",
                    "match_name", "share"])  # fmt: skip
        for u, n, s, kv in REF_BUSES:
            w.writerow(["bus", u, n, s, kv, "", "", n.lower().replace(" ", ""), "", ""])
        for uid, name, central, bus, kind, pmax, _, _ in REF_UNITS:
            w.writerow(["unit", uid, name, "", "", central, pmax, "", "", ""])
    return d


def _line(
    uid: int, a: str, b: str, r: float, x: float, tmax: float, **kw: Any
) -> dict[str, Any]:
    return {"uid": uid, "name": f"{a}->{b}", "bus_a": a, "bus_b": b, "voltage": 220.0,
            "resistance": r, "reactance": x, "tmax_ab": tmax, "tmax_ba": tmax, **kw}  # fmt: skip


def case_planning(peer: bool = False) -> dict[str, Any]:
    """The audited case (``peer``: an independent second case that agrees
    with Infotécnica on the case's errors)."""
    x_bg = 96.8 if peer else 290.4  # factor-3 error in the case
    buses = [
        {"uid": 1, "name": "Alfa220", "voltage": 220.0},
        {"uid": 2, "name": "Beta220", "voltage": 220.0},
        {"uid": 3, "name": "Gamma220", "voltage": 220.0},
        {"uid": 4, "name": "Alfa066", "voltage": 66.0},
        {"uid": 5, "name": "Delta220", "voltage": 220.0},
        {"uid": 6, "name": "Omega220", "voltage": 220.0},
        {"uid": 7, "name": "Alfa220_BP2", "voltage": 220.0},
        {"uid": 8, "name": "Eps220", "voltage": 220.0},
    ]
    lines = [
        _line(1, "Alfa220", "Beta220", 4.84, 48.4, 300.0, use_line_losses=True),
        _line(2, "Beta220", "Gamma220", 9.68, x_bg, 200.0, use_line_losses=True),
        _line(3, "Alfa220", "Alfa066", 0.0, 48.4, 100.0),
        _line(
            4,
            "Gamma220",
            "Delta220",
            4.84,
            48.4,
            500.0 if not peer else 150.0,
            use_line_losses=True,
        ),  # fmt: skip
        _line(5, "Gamma220", "Omega220", 1.0, 10.0, 100.0),
        _line(6, "Alfa220", "Gamma220", 1.0, 10.0, 100.0),
        _line(7, "Alfa220_BP2", "Alfa220", 0.0, 0.01, 1000.0),
        _line(8, "Delta220", "Eps220", 1.0, 10.0, 100.0),
        _line(9, "Delta220", "Gamma220", 4.84, 48.4, 0.0, active=0),
    ]
    gens = [
        {"uid": 1, "name": "ALFA_U1", "bus": "Alfa066", "type": "hydro", "pmax": 50.0,
         "capacity": 50.0, "pmin": 0.0},
        {"uid": 2, "name": "ALFA_U2", "bus": "Alfa066", "type": "hydro", "pmax": 50.0,
         "capacity": 50.0},
        {"uid": 3, "name": "SOL_FV", "bus": "Alfa220" if not peer else "Gamma220",
         "type": "solar", "pmax": 100.0, "capacity": 100.0},
        {"uid": 4, "name": "TER_GAMMA", "bus": "Gamma220", "type": "thermal",
         "pmax": 200.0 if peer else 300.0, "capacity": 200.0 if peer else 300.0,
         "pmin": 90.0},
        {"uid": 5, "name": "MISTERIO", "bus": "Beta220", "type": "thermal", "pmax": 5.0},
        {"uid": 6, "name": "RIO", "bus": "Delta220", "type": "hydro", "pmax": 20.0,
         "capacity": 20.0},
        {"uid": 7, "name": "NUEVO_FV", "bus": "Delta220", "type": "solar",
         "pmax": [[0.0], [40.0]]},
        {"uid": 9, "name": "MOTORES", "bus": "Delta220", "type": "thermal",
         "pmax": 20.0, "capacity": 20.0},
        {"uid": 8, "name": "TER_GAMMA_LOAD", "bus": "Gamma220", "type": "thermal",
         "pmax": 1.0},
    ]  # fmt: skip
    bats = [
        {"uid": 1, "name": "BAT_BETA", "bus": "Beta220", "pmax_discharge": 10.0,
         "pmax_charge": 10.0, "emax": 40.0, "output_efficiency": 0.95},
        {"uid": 2, "name": "BAT_NUEVO_FV", "bus": "Delta220", "pmax_discharge": 20.0,
         "emax": 80.0},
    ]  # fmt: skip
    turbines = [
        {"uid": 1, "name": "ALFA_T", "generator": 1, "production_factor": 2.0},
        {"uid": 2, "name": "RIO_T", "generator": "RIO",
         "production_factor": 9.0 if not peer else 2.1},
    ]  # fmt: skip
    return {
        "options": {},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 2.0}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1},
                {"uid": 2, "first_block": 1, "count_block": 1},
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "case",
            "version": "plexos2gtopt test" if peer else "plp2gtopt test",
            "bus_array": buses,
            "line_array": lines,
            "generator_array": gens,
            "battery_array": bats,
            "turbine_array": turbines,
            "commitment_array": [{"uid": 1, "generator": "TER_GAMMA", "pmin": 90.0}],
        },
    }


def write_case(d: Path, name: str = "case", peer: bool = False) -> Path:
    d.mkdir(parents=True, exist_ok=True)
    p = d / f"{name}.json"
    p.write_text(json.dumps(case_planning(peer)), encoding="utf-8")
    return p


def write_cne(path: Path) -> Path:
    """A CNE construction workbook with one PMGD, one plant, one BESS."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    wb.remove(wb.active)
    head = ["Proyecto", "Tipo de Tecnología", "Potencia Neta MW",
            "Capacidad Instalada MW", "Capacidad de almacenamiento MWh",
            "Central asociada", "Sistema de conexión", "Ubicación",
            "Punto de conexión", "Fecha estimada"]  # fmt: skip
    rows = {
        "PMGD": [["PMGD Chico Solar", "Solar", "2,5", 3, None, None, "Dx", "Región X",
                  "Alimentador A1, S/E Delta", "2027"]],
        "P.Generación": [["Parque Nuevo", "Solar", 40, 40.0, None, None, "Tx",
                          "Región X", "S/E Gamma 220 kV", "2027"],
                         [None] * 10],
        "BESS": [["BESS Nuevo", "BESS", 20, 20, 80, "Parque Nuevo", "Tx", "Región X",
                  "S/E Gamma 220 kV", "2027"]],
    }  # fmt: skip
    for sheet, body in rows.items():
        ws = wb.create_sheet(sheet)
        ws.append(["Tabla", None])
        ws.append(head)
        for r in body:
            ws.append(r)
    wb.save(path)
    return path


def _sheet(vals: dict[str, Any]) -> dict[str, Any]:
    return {
        str(i): {"nombre_concepto": k, "valor_numerico": v if not isinstance(v, str) else None,
                 "valor_texto": v if isinstance(v, str) else None}
        for i, (k, v) in enumerate(vals.items())
    }  # fmt: skip


def write_substations(d: Path) -> Path:
    """Infotécnica substation list + sheets (UTM zone 19 south)."""
    (d / "subestaciones").mkdir(parents=True, exist_ok=True)
    # ~70 km apart along the north axis
    coords = {"ALFA": 6300000, "BETA": 6230000, "GAMMA": 6160000, "DELTA": 6090000}
    lst = []
    for i, (name, north) in enumerate(coords.items(), start=1):
        lst.append({"id": i, "nombre": f"S/E {name}"})
        (d / "subestaciones" / f"{i}.json").write_text(
            json.dumps(_sheet({"Coordenada Este": "350.000,5" if i == 1 else 350000,
                               "Coordenada Norte": north, "Zona o Huso": "19 H",
                               "Región": "Región X"})),
            encoding="utf-8",
        )  # fmt: skip
    lst.append({"id": 9, "nombre": "S/E SIN FICHA"})
    lst.append({"id": 10, "nombre": "S/E MAL"})
    (d / "subestaciones" / "10.json").write_text(
        json.dumps(_sheet({"Coordenada Este": 1, "Coordenada Norte": 2})),
        encoding="utf-8",
    )
    (d / "subestaciones.json").write_text(json.dumps(lst), encoding="utf-8")
    return d


def write_centrals(path: Path) -> Path:
    data = {"results": [
        {"id": 3, "nombre": "PFV SOL", "latitud": -34.70, "longitud": -70.64,
         "region_nombre": "Región X"},
        {"id": 7, "nombre": "HP RIO", "latitud": -20.0, "longitud": -69.0},
    ]}  # fmt: skip
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def write_turbines(d: Path) -> Path:
    d.mkdir(parents=True, exist_ok=True)
    for src, p, q in ((11, 50.0, 25.0), (12, 50.0, 25.0), (17, 20.0, 10.0)):
        (d / f"u{src}.json").write_text(
            json.dumps(_sheet({"Potencia nominal de la turbina": p,
                               "Caudal máximo de turbinación": q})),
            encoding="utf-8",
        )  # fmt: skip
    (d / "u99.json").write_text("{}", encoding="utf-8")
    (d / "notes.json").write_text("{}", encoding="utf-8")
    return d


def write_verified(path: Path) -> Path:
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=["bess", "real_connection", "kv", "region",
                                           "sources"])  # fmt: skip
        w.writeheader()
        w.writerow({"bess": "BAT_NUEVO_FV", "real_connection": "S/E Delta 220 kV",
                    "kv": "220 kV", "region": "Región X", "sources": "test"})  # fmt: skip
    return path


def write_results(d: Path, planning: dict[str, Any]) -> Path:
    """A run output dir: Line/flow_cost + flow_sol, Generator/generation_sol."""
    import pyarrow as pa  # pylint: disable=import-outside-toplevel
    import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

    (d / "Line").mkdir(parents=True, exist_ok=True)
    (d / "Generator").mkdir(parents=True, exist_ok=True)
    (d / "planning.json").write_text(json.dumps(planning), encoding="utf-8")
    pq.write_table(pa.table({"uid": [2, 2, 1, 1], "block": [1, 2, 1, 2],
                             "value": [5.0, 0.0, 0.0, 0.0]}),
                   d / "Line" / "flow_cost.parquet")  # fmt: skip
    pq.write_table(pa.table({"uid": [2, 2, 1, 1], "block": [1, 2, 1, 2],
                             "value": [1.0, 1.0, 1.0, 1.0]}),
                   d / "Line" / "flow_sol.parquet")  # fmt: skip
    pq.write_table(pa.table({"uid": [1, 1, 4, 4], "block": [1, 2, 1, 2],
                             "value": [10.0, 10.0, 20.0, 20.0]}),
                   d / "Generator" / "generation_sol.parquet")  # fmt: skip
    return d


class FakeRaw:
    """Stand-in for :func:`infotec2gtopt._fetch.fetch`'s result."""

    def __init__(self) -> None:
        self.lists = {
            "unidades": [{"id": 14}, {"id": 999}, {}],
            "condensadores_series": [
                {"id": 1, "subestacion_nombre": "S/E BETA", "nombre": "CS BETA 220KV"},
                {"id": 2, "subestacion_nombre": "S/E DELTA", "nombre": "CS DELTA"},
            ],
            "compensadores_activos": [
                {"id": 5, "subestacion_nombre": "S/E BETA", "nombre": "CA S/E BETA F1"},
            ],
        }
        self.sheets = {
            ("unidades-generadoras", 14): _sheet(
                {"Capacidad máxima potencia neta efectiva": 190.0}
            ),
            ("condensadores-series", 1): _sheet({"8.3.4 Reactancia por fase": 20.0}),
            ("condensadores-series", 2): {},
            ("compensadores-activos", 5): _sheet({
                "Capacidad nominal potencia del banco": 10000.0,
                "Capacidad de almacenamiento energía": 40000.0,
                "Eficiencia de carga": 95.0,
                "Eficiencia de descarga": 0.0,
            }),
        }  # fmt: skip

    def items(self, name: str) -> list[dict[str, Any]]:
        return self.lists.get(name, [])

    def ficha(self, kind: str, ident: Any) -> Any:
        return self.sheets.get((kind, ident), {})

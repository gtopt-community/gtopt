# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic Infotécnica-shaped records (invented; no CEN data).

Five substations (NORTE, CENTRO, SUR, ESTE tap, PLANTA) with:

* line NORTE-CENTRO 220 kV in two series sections (50 + 30 km);
* line CENTRO-SUR 220 kV (100 km, one value ``Rechazado``);
* line NORTE-TAP ESTE-SUR 220 kV (two tramos through a line tap);
* line NORTE-PLANTA 220 kV given by substation-name ends only;
* transformer CENTRO 220/66 kV 100 MVA (OLTC 220±8x1,25 %, YNd1);
* step-up PLANTA 230/13.8 kV 150 MVA and unit G1 (13.8 kV, 150 MVA);
* three-winding SUR 220/66/13.2 kV with a 13.2 kV tertiary;
* unit G2 at CENTRO 66 kV, a PV unit at SUR 66 kV;
* reactor SUR 220 kV 20 MVAr, capacitor bank CENTRO 66 kV 10 MVAr,
  SVC CENTRO 66 kV -20/+30 MVAr.
"""

from __future__ import annotations

# pylint: disable=line-too-long

from typing import Any

from infotec2gtopt._fetch import RawData


def row(cid: int | None, name: str, text: Any, status: str = "Validado") -> dict:
    """One ficha row."""
    return {
        "id_concepto": cid,
        "nombre_concepto": name,
        "valor_texto": text,
        "valor_numerico": None,
        "estado_certificacion_nombre": status,
        "unidad_nemo": "",
    }


def ficha(*rows: dict) -> dict[str, dict]:
    """Sheet dict keyed like the API (row ids as strings)."""
    out: dict[str, dict] = {"row_header_11": {"nombre_concepto": None}}
    for i, r in enumerate(rows):
        out[str(1000 + i)] = r
    return out


def line_sheet(
    kv: str,
    km: str,
    r: str,
    x: str,
    b: str,
    ka: str = "1,0",
    status_r: str = "Validado",
    date: str = "2001",
) -> dict:
    """Line section general sheet."""
    return ficha(
        row(1178, "1.1 Tensión nominal", kv),
        row(123, "1.2 Longitud conductor", km),
        row(494, "1.3 Resistencia de secuencia positiva a 20°C (50 Hz)", r, status_r),
        row(262, "1.4 Reactancia de Secuencia positiva  X (50Hz)", x),
        row(263, "1.5 Susceptancia de secuencia positiva B (50Hz)", b),
        row(1081, "1.9 Límite térmico permanente en verano con sol 25°C", ka),
        row(3080, "1.9 Límite térmico permanente en invierno con sol 15°C", "1,2"),
        row(271, "1.11 Potencia nominal del reactor de línea en terminal inicial", "NO APLICA"),
        row(1187, "1.22 Fecha de entrada en operación", date, "Sin Revisar"),
    )  # fmt: skip


def section(sid: int, tramo: int, name: str, e1: str, e2: str, numero: int = 1) -> dict:
    """``secciones-tramos/extended`` record."""
    return {
        "id": sid,
        "nombre": name,
        "tramo_id": tramo,
        "tramo_nombre": name,
        "tramo_extremo1": e1,
        "tramo_extremo2": e2,
        "numero": numero,
        "tension_nominal": 220.0,
        "longitud_conductor": None,
        "capacidad_mva": 300.0,
        "fecha_inicio_operacion": "2001",
        "estado": "EN_OPERACION",
    }


def tr2_sheet(
    kv_hv: str,
    kv_lv: str,
    mva: str,
    z: str,
    pcu: str,
    rng: str,
    vector: str,
    state: str = "S",
) -> dict:
    """2-winding transformer general sheet."""
    return ficha(
        row(26, "2.1 Capacidad nominal AT", mva),
        row(46, "2.7 Tensión nominal AT (f-f) del equipo", kv_hv),
        row(24, "2.7 Tensión nominal BT (f-f) del equipo", kv_lv),
        row(34, "2.8 Impedancia de secuencia positiva de la prueba de cortocircuito para la posición tap central Z", z),
        row(33, "2.9 Potencia utilizada para calcular impedancias de secuencia positiva tap central", mva),
        row(None, "2.16 Pérdidas en el cobre de la prueba de cortocircuito Tap central", pcu),
        row(None, "2.18 Ubicación cambiador de tap", "AT"),
        row(None, "2.18 Tipo de cambiador de tap [V: en vacio, C: con carga]", "C"),
        row(None, "2.18 Cantidad de pasos cambiador de tap", "17"),
        row(None, "2.18 Rango de regulación de tap respecto a la posición central", rng),
        row(None, "2.23 Grupo de conexión", vector),
        row(487, "2.33 Estado del equipo de transformación (S: en servicio, RC: en reserva conectada, RF:reserva en frío, RS: retirado de servicio)", state),
        row(None, "2.29 Fecha de entrada en operación", "15-03-2005"),
    )  # fmt: skip


def tr3_sheet() -> dict:
    """3-winding transformer 220/66/13.2 kV, 120/120/40 MVA."""
    return ficha(
        row(1206, "3.1 Capacidad nominal AT", "120"),
        row(66, "3.1 Capacidad nominal MT", "120"),
        row(1207, "3.1 capacidad nominal BT", "40"),
        row(1223, "3.7 Tensión nominal AT (f-f) del equipo", "220"),
        row(101, "3.7 Tensión nominal MT (f-f) del equipo", "66"),
        row(1224, "3.7 Tensión nominal BT (f-f) del equipo", "13,2"),
        row(52, "3.8 Impedancia secuencia positiva AT-MT tap central Z", "12"),
        row(51, "3.9 Potencia ... AT-MT tap central", "120"),
        row(75, "3.8 Impedancia secuencia positiva  MT-BT Tap central Z", "6"),
        row(74, "3.9 Impedancia secuencia positiva  MT-BT Tap Central Pbase", "40"),
        row(245, "3.8 Impedancia secuencia positiva  BT-AT tap central Z", "9"),
        row(246, "3.9 Impedancia secuencia positiva  BT-AT tap central Pbase", "40"),
        row(242, "3.18 Tipo de cambiador AT [V: en vacio, C: con carga]", "C"),
        row(1795, "3.18 Cantidad de pasos cambiador de tap AT", "21"),
        row(102, "3.21 Relación Voltajes/Tap AT", "1"),
        row(1230, "3.23 Grupo de conexión", "YNyn0d1"),
        row(1237, "3.33 Estado del equipo de transformación", "S"),
        row(1236, "3.29 Fecha de entrada en operación", "15-11-2009"),
    )  # fmt: skip


def unit_sheets(smax: str, pmax: str, kv: str, pf: str) -> tuple[dict, dict]:
    """(general, generadores) sheets of a unit."""
    general = ficha(
        row(1581, "11.1.3 Potencia aparente máxima", smax, "En Uso"),
        row(311, "11.1.4 Potencia máxima bruta", pmax),
        row(314, "11.1.7 Potencia mínima técnica", "20"),
        row(1417, "11.1.8 Tensión nominal", kv, "Sin Revisar"),
        row(317, "11.1.9 Factor de potencia nominal", pf),
        row(1418, "11.1.11 Fecha de entrada en operación", "1985"),
    )
    gens = ficha(
        row(618, "15.7 Tensión mínima admisible", "12,42"),
        row(617, "15.7 Tensión máxima admisible", "14,49"),
    )
    return general, gens


def raw_fixture() -> RawData:
    """The synthetic network as fetched records."""
    raw = RawData()
    raw.lists["subestaciones"] = [
        {"id": 1, "nombre": "S/E NORTE"},
        {"id": 2, "nombre": "S/E CENTRO"},
        {"id": 3, "nombre": "S/E SUR"},
        {"id": 4, "nombre": "S/E PLANTA"},
    ]
    raw.lists["barras"] = [
        {"id": 1, "id_subestacion": 1, "nombre": "BA S/E NORTE 220KV BP1"},
        {"id": 2, "id_subestacion": 1, "nombre": "BA S/E NORTE 220KV BP2"},
        {"id": 3, "id_subestacion": 2, "nombre": "BA S/E CENTRO 220KV BP1"},
        {"id": 4, "id_subestacion": 2, "nombre": "BA S/E CENTRO 66KV BP1"},
        {"id": 5, "id_subestacion": 3, "nombre": "BA S/E SUR 220KV BP1"},
        {"id": 6, "id_subestacion": 3, "nombre": "BA S/E SUR SIN TENSION"},
    ]
    raw.lists["panos"] = [
        {"id": 11, "id_subestacion": 1, "nombre": "PA S/E NORTE J1", "nemotecnico": "PA001N"},
        {"id": 12, "id_subestacion": 2, "nombre": "PA S/E CENTRO J1", "nemotecnico": "PA001C"},
        {"id": 13, "id_subestacion": 2, "nombre": "PA S/E CENTRO J2", "nemotecnico": "PA002C"},
        {"id": 14, "id_subestacion": 3, "nombre": "PA S/E SUR J1", "nemotecnico": "PA001S"},
        {"id": 15, "id_subestacion": 2, "nombre": "PA S/E CENTRO B1", "nemotecnico": "PA003C"},
        {"id": 16, "id_subestacion": 4, "nombre": "PA S/E PLANTA U1", "nemotecnico": "PA001P"},
        {"id": 17, "id_subestacion": 3, "nombre": "PA S/E SUR B1", "nemotecnico": "PA002S"},
    ]  # fmt: skip
    raw.lists["conexiones"] = [
        {"id": 101, "id_pano": 15},  # CENTRO 66 kV bay
        {"id": 102, "id_pano": 16},  # PLANTA unit bay
        {"id": 103, "id_pano": 14},  # SUR 220 kV bay
        {"id": 104, "id_pano": 17},  # SUR 66 kV bay
        {"id": 105, "id_tap": 1},
        {"id": 106, "id_barra": 4},
        {"id": 107, "id_punto": 9},
        {"id": 108},
    ]
    raw.lists["taps"] = [{"id": 1, "nombre": "TAP ESTE", "nemotecnico": "TA01E"}]
    raw.lists["secciones_tramos"] = [
        section(1, 10, "NORTE - CENTRO 220KV C1", "Paño : PA S/E NORTE J1/PA001N", "Paño : S/E CENTRO J1/PA001C", 1),
        section(2, 10, "NORTE - CENTRO 220KV C1", "Paño : PA S/E NORTE J1/PA001N", "Paño : S/E CENTRO J1/PA001C", 2),
        section(3, 11, "CENTRO - SUR 220KV C1", "Paño : S/E CENTRO J2/XXXX", "Paño : PA S/E SUR J1/PA001S"),
        section(4, 12, "NORTE - TAP ESTE 220KV", "Paño : PA S/E NORTE J1/PA001N", "Tap : TAP ESTE/TA01E"),
        section(5, 13, "TAP ESTE - SUR 220KV", "Tap: TAP ESTE", "Paño : PA S/E SUR J1/PA001S"),
        section(6, 14, "NORTE - PLANTA 220KV", "Paño : S/E NORTE J9/NOPE", "Paño : S/E PLANTA J1/NOPE"),
        section(7, 15, "ROTA 220KV", "[CX_EO", "Paño : S/E SUR J1"),
    ]  # fmt: skip
    raw.lists["transformadores_2d"] = [
        {"id": 1, "nombre": "CENTRO 220/66KV 100MVA 1", "id_subestacion": 2},
        {"id": 2, "nombre": "PLANTA 230/13.8KV 150MVA", "id_subestacion": 4},
    ]
    raw.lists["transformadores_3d"] = [
        {"id": 1, "nombre": "SUR 220/66/13.2KV 120MVA", "id_subestacion": 3}
    ]
    raw.lists["unidades"] = [
        {"id": 1, "nombre": "PLANTA U1", "central_nombre": "PLANTA",
         "tipo_tecnologia_nombre": "Termoeléctrica", "id_conexion1": 102},
        {"id": 2, "nombre": "CENTRO U1", "central_nombre": "CENTRO HIDRO",
         "tipo_tecnologia_nombre": "Hidroeléctrica de Pasada", "id_conexion1": 101},
        {"id": 3, "nombre": "PFV SUR", "central_nombre": "PFV SUR",
         "tipo_tecnologia_nombre": "Solar Fotovoltaica", "id_conexion1": 104},
    ]  # fmt: skip
    raw.lists["reactores"] = [
        {"id": 1, "nombre": "RE S/E SUR 220KV 20MVAR", "id_conexion": 103}
    ]
    raw.lists["bancos_condensadores"] = [
        {"id": 1, "nombre": "BC S/E CENTRO 66KV 10 MVAR", "id_conexion": 101}
    ]
    raw.lists["cer"] = [{"id": 1, "nombre": "CER S/E CENTRO 66KV", "id_conexion": 101}]
    raw.lists["condensadores_series"] = [{"id": 1, "nombre": "CS S/E SUR"}]

    def put(element: str, ident: int, sheet: dict, slug: str = "general") -> None:
        raw.fichas[(element, ident, slug)] = sheet

    put("secciones-tramos", 1, line_sheet("220", "50", "0,05", "0,40", "4,0"))
    put("secciones-tramos", 2, line_sheet("220", "30", "0,05", "0,40", "4,0", "0,9"))
    put(
        "secciones-tramos",
        3,
        line_sheet("220", "100", "0,9", "0,41", "3,9", status_r="Rechazado"),
    )
    put("secciones-tramos", 4, line_sheet("220", "40", "0,06", "0,4", "4"))
    put("secciones-tramos", 5, line_sheet("220", "60", "0,06", "0,4", "4", "1100 A"))
    put("secciones-tramos", 6, line_sheet("220", "20", "0,06", "40", "4"))
    put("secciones-tramos", 7, line_sheet("220", "20", "0,06", "0,4", "4"))
    put(
        "transformadores-2d",
        1,
        tr2_sheet("220", "66", "100", "10", "300", "220±8x1,25%", "YNd1"),
    )
    put(
        "transformadores-2d",
        2,
        tr2_sheet("230", "13.8", "150", "12", "NO APLICA", "", "YNd11"),
    )
    put("transformadores-3d", 1, tr3_sheet())
    g, s = unit_sheets("150", "135", "13,8", "0,9")
    put("unidades-generadoras", 1, g)
    put("unidades-generadoras", 1, s, "generadores")
    g, s = unit_sheets("60", "50", "66", "0,85")
    put("unidades-generadoras", 2, g)
    put("unidades-generadoras", 2, s, "generadores")
    put(
        "unidades-generadoras",
        3,
        ficha(
            row(311, "11.1.4 Potencia máxima bruta", "40"),
            row(1417, "11.1.8 Tensión nominal", "66"),
        ),
    )
    put(
        "reactores",
        1,
        ficha(
            row(1300, "8.5.3 Tensión nominal", "220"),
            row(187, "8.5.6 Capacidad total del reactor", "20"),
        ),
    )
    put("compensadores-estaticos-reactivos", 1, ficha(
        row(1387, "8.2.3 Tensión nominal", "66"),
        row(197, "8.2.4 Capacidad máxima de absorción de reactivos", "20"),
        row(198, "8.2.5 Capacidad máxima de Inyección de reactivos", "30"),
    ))  # fmt: skip
    return raw


def write_cache(raw: RawData, cache_dir: Any) -> None:
    """Store ``raw`` as API responses in a PoliteCache directory."""
    import json  # noqa: PLC0415
    from pathlib import Path  # noqa: PLC0415

    from gtopt_shared.infotecnica import cache_key  # noqa: PLC0415
    from infotec2gtopt._fetch import LISTS  # noqa: PLC0415

    root = Path(cache_dir)
    for name, path in LISTS.items():
        p = root / cache_key(path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(raw.lists.get(name, [])), encoding="utf-8")
    for (element, ident, slug), sheet in raw.fichas.items():
        p = root / cache_key(f"/{element}/{ident}/fichas-tecnicas/{slug}/")
        p.write_text(json.dumps(sheet), encoding="utf-8")


def write_case(net_json: dict, case_dir: Any, n_blocks: int = 4) -> Any:
    """A solved-looking gtopt case on the synthetic network: two stages of
    two blocks, two scenarios, demands at CENTRO 66 and SUR 66, an extra
    unmatched generator, and hand-written results (long CSV)."""
    import copy  # noqa: PLC0415
    import json  # noqa: PLC0415
    from pathlib import Path  # noqa: PLC0415

    d = Path(case_dir)
    case = copy.deepcopy(net_json)
    half = n_blocks // 2
    case["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": 24} for i in range(n_blocks)
    ]
    case["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": half},
        {"uid": 2, "first_block": half, "count_block": n_blocks - half},
    ]
    case["simulation"]["scenario_array"] = [
        {"uid": 1, "probability_factor": 0.5},
        {"uid": 2, "probability_factor": 0.5},
    ]
    gens = case["system"]["generator_array"]
    gens.append({"uid": 99, "name": "CANDIDATO", "bus": 4, "pmax": 10, "expcap": 10})
    case["system"]["demand_array"] = [
        {"uid": 1, "name": "d_centro", "bus": "CENTRO 66"},
        {"uid": 2, "name": "d_sur", "bus": 8},
        {"uid": 3, "name": "d_nowhere", "bus": "NOWHERE"},
    ]
    case["system"]["bus_array"].append({"uid": 99, "name": "NOWHERE"})
    d.mkdir(parents=True, exist_ok=True)
    (d / "case.json").write_text(json.dumps(case), encoding="utf-8")
    out = d / "output"
    rows: dict[str, list[str]] = {
        "Generator/generation_sol": [],
        "Demand/load_sol": [],
        "Line/loss_sol": [],
    }
    for s in (1, 2):
        for b in range(1, n_blocks + 1):
            st = 1 if b <= half else 2
            load_c, load_s = 60.0 + 10 * b, 30.0 + 5 * s
            g2 = 40.0
            g1 = load_c + load_s + 2.0 - g2 - 3.0
            for uid, v in ((1, g1), (2, g2), (99, 3.0)):
                rows["Generator/generation_sol"].append(f"{s},{st},{b},{uid},{v}")
            rows["Demand/load_sol"].append(f"{s},{st},{b},1,{load_c}")
            rows["Demand/load_sol"].append(f"{s},{st},{b},2,{load_s}")
            rows["Demand/load_sol"].append(f"{s},{st},{b},3,1.0")
            rows["Line/loss_sol"].append(f"{s},{st},{b},1,2.0")
    for key, lines in rows.items():
        p = out / f"{key}.csv"
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text("scenario,stage,block,uid,value\n" + "\n".join(lines) + "\n")
    cap = out / "Generator" / "capainst_sol.csv"
    cap.write_text("scenario,stage,uid,value\n0,2,99,10\n")
    return d / "case.json"

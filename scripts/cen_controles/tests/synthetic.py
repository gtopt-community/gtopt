# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic Infotécnica answers (no network) for the tests."""

from __future__ import annotations

import json
from typing import Any

API = "https://api.test/v1"


def sheet(*rows: tuple[str, Any]) -> dict[str, Any]:
    """A technical sheet of ``(label, value)`` rows plus one header row."""
    out: dict[str, Any] = {
        "row_header_1": {"nombre_concepto": None, "rotulo_fila": "HEADER"}
    }
    for k, (label, value) in enumerate(rows):
        out[str(k)] = {
            "nombre_concepto": label,
            "valor_texto": value if isinstance(value, str) else None,
            "valor_numerico": value if not isinstance(value, str) else None,
            "estado_certificacion_nombre": "Validado",
        }
    return out


def _doc(
    ident: int, name: str, ext: str = ".pdf", date: str = "2020"
) -> dict[str, Any]:
    return {
        "id": ident,
        "nombre": name,
        "extension": ext,
        "filesize": 10,
        "fecha_modificacion": date,
    }


UNITS = [
    {"id": 1, "nombre": "HE BIG U1", "central_nombre": "HE BIG", "id_tipo_tecnologia": 5,
     "tipo_tecnologia_nombre": "Hidroeléctrica de Embalse"},
    {"id": 2, "nombre": "TER GAS U1", "central_nombre": "TER GAS", "id_tipo_tecnologia": 11,
     "tipo_tecnologia_nombre": "Termoeléctrica TG"},
    {"id": 3, "nombre": "PFV SOL", "central_nombre": "PFV SOL", "id_tipo_tecnologia": 3,
     "tipo_tecnologia_nombre": "Fotovoltaica"},
    {"id": 4, "nombre": "TER SMALL U1", "central_nombre": "TER SMALL", "id_tipo_tecnologia": 9,
     "tipo_tecnologia_nombre": "Motor de Combustión Interna"},
]  # fmt: skip

GENERAL = {
    1: sheet(
        ("11.1.4 Potencia máxima bruta", "300,5"),
        ("Informe de homologación de modelos matemáticos", "EE-1 Homologacion"),
    ),
    2: sheet(("11.1.4 Potencia máxima bruta", "150 (GNL)")),
    3: sheet(("11.1.6 Capacidad máxima, potencia neta efectiva", "90")),
    4: sheet(("11.1.4 Potencia máxima bruta", "N/A")),
}  # fmt: skip

GENERADORES = {
    1: sheet(
        ("15.1 Diagrama de bloques con sus parámetros de control.", "DCT_ID1_HE BIG U1"),
        ("15.2 Ganancia estática", "200"),
        ("15.6 Diagrama de bloques del PSS.", "DPSS_ID1_HE BIG U1"),
        ("15.10 Para el caso de parques Eólicos", "no aplica"),
    ),
    2: sheet(("15.1 Diagrama de bloques", "AVR diag"), ("15.6 Diagrama PSS", "N/A")),
}  # fmt: skip

TURBINES = {
    (1, "turbinas-hidraulicas"): sheet(
        ("14.1.1 Marca del controlador de velocidad", "505"),
        ("14.1.1 Fabricante del controlador de velocidad", "Woodward"),
        ("14.1.3 Estatismo permanente (valor actual)", "4 %"),
        ("12.1.1 Cte. de tiempo de arranque de la columna de agua Tw", "1,33"),
        ("14.2.2 Constante proporcional (Kp)", "0,43"),
        ("14.2.1 Estatismo transitorio (calibración actual)", "No disponible"),
        (
            "14.1.5 Diagramas funcionales del lazo de regulación de velocidad",
            "GOV_BIG.pdf",
        ),
    ),
}

DOCS: dict[int, list[dict[str, Any]]] = {
    1: [
        _doc(11, "DCT_ID1_HE BIG U1"),
        _doc(12, "DPSS_ID1_HE BIG U1"),
        _doc(13, "GOV_BIG", ".zip"),
        _doc(14, "Unilineal"),
        _doc(15, "DCT_ID1_HE BIG U1", date="2019"),
        _doc(16, "Plano AVR", ".dwg"),
    ],
    2: [_doc(21, "Informe de homologacion AVR", date="2021")],
    4: [],
}  # fmt: skip

AVR_TEXT = (
    "3 HOMOLOGACION DEL AVR\nEl sistema es de tipo estatico, tiristores.\n"
    "Dicho modelo, “ALSEX”, se observa.\n\f"
    "vco_BIG: Regulador de Voltage Automatico\n"
    "Tabla de parametros\n"
    "  KA      Ganancia del regulador        282     pu\n"
    "  TA      Constante de tiempo           0.02    s\n"
    "  TB      Lead                          1       s\n"
    "  TC      Lag                           2,5     s\n"
)
PSS_TEXT = "pss_BIG: Estabilizador\nPotencia acelerante, dos entradas\n"
GAS_TEXT = "Modelo gov_GAST del regulador. avr_ESST4B: Regulador. Mark VI\n"


def api_answers() -> dict[str, bytes]:
    """URL -> body of the whole synthetic API."""
    out: dict[str, Any] = {f"{API}/unidades-generadoras/": UNITS}
    for uid, s in GENERAL.items():
        out[f"{API}/unidades-generadoras/{uid}/fichas-tecnicas/general/"] = s
    for uid, s in GENERADORES.items():
        out[f"{API}/unidades-generadoras/{uid}/fichas-tecnicas/generadores/"] = s
    for (uid, slug), s in TURBINES.items():
        out[f"{API}/unidades-generadoras/{uid}/fichas-tecnicas/{slug}/"] = s
    for uid, d in DOCS.items():
        out[f"{API}/unidades-generadoras/{uid}/documentos/"] = d
    return {k: json.dumps(v).encode() for k, v in out.items()}

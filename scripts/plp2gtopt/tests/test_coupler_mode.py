# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--coupler-mode``: PLP bus couplers written as explicit gtopt ties."""

from __future__ import annotations

import json
import shutil
from pathlib import Path
from typing import Any

from plp2gtopt._parsers import PLP_LEGACY_PROFILES
from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case

_CASES = Path(__file__).resolve().parents[2] / "cases"

_HEADER = """# Archivo de configuracion de lineas (plpcnfli.dat)
# Num.Lineas   Modela Perdidas  Perd.en.ERM   Ang. de Ref.
         {n}          F             'M'         1000.d0
# Caracteristicas de las Lineas
# Nombre  F.Max.A-B  F.Max.B-A  Barra A  Barra B  Tension  R(Ohm)  X(ohm)  Mod.Perd.  Num.Tramos  Operativa
"""

_LINES = [
    ("l1_2", 1, 2, 2.0, 20.0),
    ("l1_3", 1, 3, 2.0, 22.0),
    ("l2_3", 2, 3, 3.0, 30.0),
    ("l2_4", 2, 4, 2.0, 24.0),
    ("l3_4", 3, 4, 3.0, 28.0),
    # PLP corridor coupler: X = 0.1 Ohm placeholder, R = 0
    ("l1_4aux", 1, 4, 0.0, 0.1),
]


def _cnfli() -> str:
    rows = [
        f"'{n}'  300.0  300.0  {a}  {b}  220.0  {r:.3f}  {x:.3f}  F  1  T"
        for n, a, b, r, x in _LINES
    ]
    return _HEADER.format(n=len(rows)) + "\n".join(rows) + "\n"


def _convert(tmp_path: Path, **extra: Any) -> dict[str, dict[str, Any]]:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpcnfli.dat").write_text(_cnfli(), encoding="latin-1")
    out = tmp_path / "out"
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    convert_plp_case(opts)
    system = json.loads((out / "case.json").read_text(encoding="utf-8"))["system"]
    return {ln["name"]: ln for ln in system["line_array"]}


def test_default_declares_the_coupler_as_tie(tmp_path: Path) -> None:
    lines = _convert(tmp_path)
    aux = lines["l1_4aux"]
    assert aux["reactance"] == 0.0
    assert aux["use_line_losses"] is False
    assert "resistance" not in aux
    assert aux["tmax_ab"] == 300.0 and aux["bus_a"] == 1 and aux["bus_b"] == 4
    assert lines["l2_3"]["reactance"] == 30.0


def test_raw_keeps_plp_reactance(tmp_path: Path) -> None:
    lines = _convert(tmp_path, coupler_mode="raw")
    assert lines["l1_4aux"]["reactance"] == 0.1


def test_cli_default_and_legacy_profile() -> None:
    args = make_parser().parse_args(["-i", "x"])
    assert build_options(args)["coupler_mode"] == "tie"
    toggles = {t.dest: t.value for t in PLP_LEGACY_PROFILES["cen"]}
    assert toggles["coupler_mode"] == "raw"

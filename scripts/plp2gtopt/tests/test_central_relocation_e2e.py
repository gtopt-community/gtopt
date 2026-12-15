# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: ``--relocate-centrals`` on a synthetic 3-bar PLP case.

``Bus1 --(40 MW)-- Bus2 --(500 MW)-- Bus3``; the 100 MW load and a 60
USD/MWh peaker are at Bus3.  PLP puts the 10 USD/MWh plant CHEAP on Bus1
(its "wrong" bar): the 40 MW line congests, CHEAP gives 40 MW and the
Bus3 LMP is 60 USD/MWh.  The relocation table moves CHEAP to Bus3: it
serves the whole load, no congestion, Bus3 LMP 10 USD/MWh.

The faithful conversion (every step off, the ``--legacy-profile cen``
values) is byte-identical to a conversion with a table whose row is
stale, and writes no report.
"""

from __future__ import annotations

import csv
import filecmp
import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from ..central_relocation import REPORT_NAME
from ..plp2gtopt import convert_plp_case

_TEMPLATE = Path(__file__).parent.parent.parent / "cases" / "plp_min_2bus"

_BAR = """# Archivo con definicion de Barras (plpbar.dat)
# Numero de Barras
     3
# Numero       Nombre
       1       'Bus1'
       2       'Bus2'
       3       'Bus3'
"""

# PLP fixed-width layout (as cases/plp_min_2bus/plpcnfce.dat).
# pylint: disable-next=line-too-long
_CENTRAL = """                                                  IPot MinTec  Inter   FCAD    Cen_MTTdHrz
    {num} '{name}'                                       1    F       F       F       F
          PotMin PotMax VertMin VertMax
             0.0 {pmax:6.1f}   000.0   000.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0
          CosVar  Rendi  Barra SerHid SerVer    t<0  Afluen
          {cost:6.1f}  1.000      {bar}      0      0    0.0  0000.0
"""

_CNFCE_HEAD = """# Archivo de configuracion de las centrales (plpcnfce.dat)
# Num.Centrales  Num.Embalses Num.Serie Num.Fallas Num.Pas.Pur. Num.BAT
     3            0           0         1          0            0
# Interm Min.Tec. Cos.Arr.Det. FFaseSinMT EtapaCambioFase
  F      F        F            F          00
# Centrales de Embalse
# Centrales Pasada Serie
# Centrales Pasada Pura
# Centrales Termicas y de Falla
"""

_LINES = """# Archivo de configuracion de lineas (plpcnfli.dat)
# Num.Lineas   Modela Perdidas  Perd.en.ERM   Ang. de Ref.
         2          F             'M'         1000.d0
# Nombre   F.Max.A-B  F.Max.B-A  Barra A  Barra B  Tension  R(Ohm)  X(ohm)  Mod.Perd.  Num.Tramos  Operativa
'Bus1->Bus2'    40.0       40.0        1       2     220.0   0.000  10.000      F           1            T
'Bus2->Bus3'   500.0      500.0        2       3     220.0   0.000  10.000      F           1            T
"""

_DEM = """# Archivo de demandas por barra (plpdem.dat)
# Numero de barras
1
# Nombre de la Barra
'Bus3'
# Numero de Demandas
2
# Mes  Bloque   Demanda
   01    001    100.0
   02    002    100.0
"""


def _case(root: Path) -> Path:
    case = root / "plp_3bar"
    shutil.copytree(_TEMPLATE, case)
    (case / "plpbar.dat").write_text(_BAR, encoding="ascii")
    (case / "plpcnfli.dat").write_text(_LINES, encoding="ascii")
    (case / "plpdem.dat").write_text(_DEM, encoding="ascii")
    centrals = [
        _CENTRAL.format(num=1, name="CHEAP", pmax=100.0, cost=10.0, bar=1),
        _CENTRAL.format(num=2, name="PEAK", pmax=200.0, cost=60.0, bar=3),
    ]
    falla = _CENTRAL.format(num=3, name="Falla1", pmax=9999.0, cost=999.0, bar=3)
    (case / "plpcnfce.dat").write_text(
        _CNFCE_HEAD + "".join(centrals) + "# Fallas\n" + falla, encoding="ascii"
    )
    return case


def _table(root: Path, from_bar: str) -> Path:
    path = root / f"reloc_{from_bar}.csv"
    with open(path, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(
            ["central", "from_bar", "to_bar", "reason", "source", "confidence"]
        )
        writer.writerow(["CHEAP", from_bar, "Bus3", "wrong_area", "test", "high"])
    return path


def _convert(case: Path, out: Path, **opts: Any) -> dict[str, Any]:
    convert_plp_case(
        {
            "input_dir": case,
            "output_dir": out,
            "output_file": out / "case.json",
            "hydrologies": "1",
            "method": "monolithic",
            "run_check": False,
            "case_credential": False,
            **opts,
        }
    )
    planning: dict[str, Any] = json.loads(
        (out / "case.json").read_text(encoding="utf-8")
    )
    return planning


_FAITHFUL = {
    "relocate_centrals": "none",
    "fix_battery_bus": "cenbat",
    "fix_battery_charge": "off",
}


def _bus_of(planning: dict[str, Any], name: str) -> Any:
    (gen,) = [g for g in planning["system"]["generator_array"] if g["name"] == name]
    return gen["bus"]


def _uid(planning: dict[str, Any], array: str, name: str) -> int:
    (uid,) = [e["uid"] for e in planning["system"][array] if e["name"] == name]
    return int(uid)


def _case_files(out: Path) -> list[str]:
    return sorted(
        str(p.relative_to(out))
        for p in out.rglob("*")
        if p.is_file() and "logs" not in p.parts and p.name != "plp2gtopt_state.json"
    )


def test_conversion_moves_the_plant(tmp_path: Path) -> None:
    case = _case(tmp_path)
    faithful = _convert(case, tmp_path / "faithful", **_FAITHFUL)
    moved = _convert(
        case,
        tmp_path / "moved",
        **{**_FAITHFUL, "relocate_centrals": str(_table(tmp_path, "Bus1"))},
    )
    assert _bus_of(faithful, "CHEAP") == 1
    assert _bus_of(moved, "CHEAP") == 3
    report = json.loads((tmp_path / "moved" / REPORT_NAME).read_text("utf-8"))
    assert report["summary"] == {"wrong_area": {"count": 1, "mw": 100.0}}


def test_faithful_conversion_byte_identical(tmp_path: Path) -> None:
    """Every step off == a stale table: same files, same bytes, no report."""
    case = _case(tmp_path)
    off = tmp_path / "off"
    stale = tmp_path / "stale"
    _convert(case, off, **_FAITHFUL)
    _convert(
        case,
        stale,
        **{**_FAITHFUL, "relocate_centrals": str(_table(tmp_path, "Bus2"))},
    )
    assert not (off / REPORT_NAME).exists()
    files = _case_files(off)
    assert files == [f for f in _case_files(stale) if f != REPORT_NAME]
    _, mismatch, errors = filecmp.cmpfiles(off, stale, files, shallow=False)
    assert not mismatch and not errors
    report = json.loads((stale / REPORT_NAME).read_text("utf-8"))
    assert report["stale"] == [{"row": "CHEAP: Bus2 -> Bus3", "plp_bar": "Bus1"}]


def _solve(out: Path, gtopt_bin: str) -> None:
    res = subprocess.run(
        [
            "bash",
            "-c",
            f'ulimit -c unlimited; exec "{gtopt_bin}" case.json --solver highs'
            " --set output_format=csv --set output_compression=uncompressed",
        ],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr


def _values(out: Path, cls: str, stem: str, uid: int) -> list[float]:
    frames = [
        pd.read_csv(f) for f in sorted((out / "results" / cls).glob(f"{stem}*.csv"))
    ]
    if not frames:
        return []
    df = pd.concat(frames)
    if "uid" in df.columns:
        df = df[df["uid"] == uid]
        return [float(v) for v in df.sort_values("block")["value"]]
    col = f"uid:{uid}"
    return [float(v) for v in df[col]] if col in df.columns else []


@pytest.mark.integration
def test_e2e_lmp_and_congestion_change(tmp_path: Path, gtopt_bin: str) -> None:
    case = _case(tmp_path)
    runs: dict[str, dict[str, Any]] = {}
    for tag, table in (("faithful", "none"), ("moved", str(_table(tmp_path, "Bus1")))):
        out = tmp_path / tag
        planning = _convert(case, out, **{**_FAITHFUL, "relocate_centrals": table})
        _solve(out, gtopt_bin)
        runs[tag] = {
            "cheap": _values(
                out,
                "Generator",
                "generation_sol",
                _uid(planning, "generator_array", "CHEAP"),
            ),
            "lmp3": _values(
                out, "Bus", "balance_dual", _uid(planning, "bus_array", "Bus3")
            ),
            "flow12": _values(
                out, "Line", "flow_sol", _uid(planning, "line_array", "Bus1->Bus2")
            ),
        }
    faithful, moved = runs["faithful"], runs["moved"]
    # PLP bar: the 40 MW line congests, the peaker sets the Bus3 price.
    assert faithful["cheap"] == pytest.approx([40.0, 40.0], abs=1e-6)
    assert [abs(f) for f in faithful["flow12"]] == pytest.approx([40.0, 40.0])
    assert faithful["lmp3"] == pytest.approx([60.0, 60.0], rel=1e-6)
    # Physical bar: CHEAP serves the load, no congestion, cheap price.
    assert moved["cheap"] == pytest.approx([100.0, 100.0], abs=1e-6)
    assert all(abs(f) < 1e-6 for f in moved["flow12"])
    assert moved["lmp3"] == pytest.approx([10.0, 10.0], rel=1e-6)

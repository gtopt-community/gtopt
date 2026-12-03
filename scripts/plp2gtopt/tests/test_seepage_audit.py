# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for plp2gtopt.seepage_audit."""

from __future__ import annotations

import json
import lzma
import math
from pathlib import Path

import pandas as pd
import pytest

from plp2gtopt.seepage_audit import (
    Finding,
    Segment,
    audit_planning,
    audit_plp_dir,
    check_band,
    check_line,
    check_structure,
    history_exposure,
    implied_band,
    main,
    merge_findings,
    read_filemb,
    read_plp_volumes,
    select_segment,
)

# CEN 2026-10 plpfilemb.dat (CIPRESES continuous, COLBUN with jumps and
# negative constants).
FILEMB = """\
# Archivo de Filtraciones de Embalses
# Numero Embalses con filtraciones
2
# Nombre de embalse
'CIPRESES'
# Filtraciones medias
14.20
# Numero de Tramos
3
#Tramo    Vol[10e6 m3]\tPendiente\tConstante
     1     0.0          0.16131527     2.189179627
     2\t   70.0\t\t0.019689188\t12.10300518
     3     98.0\t\t0.077987072\t6.389812555
# Nombre de la Central aguas abajo
'FILT_CIPRESES'
# Nombre de embalse
'COLBUN'
# Filtraciones medias
6.10
# Numero de Tramos
4
#Tramo    Vol[10e6 m3]  Pendiente  \tConstante
     1\t\t0.0\t\t    0.000000000 0.000000000
     2      660.6\t    0.004061368 -1.868229129
     3     \t750.0 \t    0.011517246 -7.605085852
     4      979.5       0.011894884\t-7.924137075
# Nombre de la Central aguas abajo
'SAN_CLEMENTE'
"""

CNFCE = """\
# Archivo de configuracion de las centrales (plpcnfce.dat)
# Num.Centrales  Num.Embalses Num.Serie Num.Fallas Num.Pas.Pur.
     2705            10           75       948        129
# Caracteristicas Centrales
# Centrales de Embalse
                                                  IPot MinTec  Inter
    6 'CIPRESES'                                        1    F       F
          PotMin PotMax VertMin VertMax
           000.0  105.0   000.0   000.0
          CosVar  Rendi  Barra Genera Vertim    t<0  Afluen    Inicial      Final     Minimo     Maximo  Escala EmbCFUE
             0.0  2.869    115      9      9    0.0  0025.7  0.9952596  1.6053943  0.0471636  1.7466033  1.0E+8       T
   28 'COLBUN'                                          1    F       F
          CosVar  Rendi  Barra Genera Vertim    t<0  Afluen    Inicial      Final     Minimo     Maximo  Escala EmbCFUE
             0.0  1.000      1      2      0    0.0  0000.0  1.0000000  1.0000000  0.3816243  1.5532459  1.0E+9       F
   30 'BROKEN'                                          1    F       F
             0.0  1.000      1      2      0    0.0  0000.0  x.0000000  1.0000000  0.3816243  1.5532459  1.0E+9       F
"""

COLBUN = [
    Segment(0.0, 0.0, 0.0),
    Segment(660.6, 0.004061368, -1.868229129),
    Segment(750.0, 0.011517246, -7.605085852),
    Segment(979.5, 0.011894884, -7.924137075),
]


def _issues(findings: list[Finding]) -> list[tuple[str, int | None]]:
    return [(f.issue, f.segment) for f in findings]


def test_implied_band() -> None:
    assert implied_band(0.01, -2.0) == (pytest.approx(200.0), math.inf)
    assert implied_band(0.01, 1.0, 0.0, 6.0) == (
        pytest.approx(-100.0),
        pytest.approx(500.0),
    )
    lo, hi = implied_band(-0.01, 5.0)
    assert lo == -math.inf and hi == pytest.approx(500.0)
    assert implied_band(0.0, 3.0) == (-math.inf, math.inf)
    assert implied_band(0.0, -3.0) == (math.inf, -math.inf)


def test_check_line_cases() -> None:
    assert not check_line("R", 0.01, 1.0, emax=1000.0)
    hv = check_line("R", 0.01, -2.0, emax=1000.0)
    assert _issues(hv) == [("hidden_vmin", None)]
    assert "efin ≥ 200 hm³" in hv[0].describe()
    assert not hv[0].is_error
    cap = check_line("R", 0.01, 1.0, qmax=6.0, emax=1000.0)
    assert _issues(cap) == [("hidden_vmax", None)]
    assert "ceiling" in cap[0].describe()
    bad = check_line("R", 0.01, -20.0, emax=1000.0)
    assert _issues(bad) == [("infeasible", None)]
    assert bad[0].is_error and "no feasible volume" in bad[0].describe()
    neg = check_line("R", -0.01, 20.0, emax=1000.0)
    assert ("negative_slope", None) in _issues(neg)
    assert "negative slope" in neg[0].describe()
    assert not check_line("R", -0.01, 20.0, emax=1000.0, check_slope=False)


def test_check_structure_colbun() -> None:
    fs = check_structure("COLBUN", COLBUN)
    assert _issues(fs) == [
        ("discontinuous", 1),
        ("discontinuous", 2),
        ("discontinuous", 3),
    ]
    assert fs[0].value == pytest.approx(0.814711, rel=1e-5)
    assert "jump of" in fs[0].describe()
    assert len(check_structure("COLBUN", COLBUN, tol=0.2)) == 1


def test_check_structure_monotone_and_slope() -> None:
    segs = [
        Segment(0.0, -0.01, 10.0),
        Segment(500.0, 0.02, -5.0),
        Segment(400.0, 0.03, -10.0),
    ]
    fs = check_structure("R", segs)
    assert ("negative_slope", 0) in _issues(fs)
    assert ("non_monotone", 2) in _issues(fs)
    nm = next(f for f in fs if f.issue == "non_monotone")
    assert "not above" in nm.describe()


def test_check_band() -> None:
    fs = check_band("COLBUN", COLBUN, emin=381.6243, emax=1553.2459)
    assert _issues(fs) == [
        ("hidden_vmin", 1),
        ("hidden_vmin", 2),
        ("hidden_vmin", 3),
    ]
    assert fs[0].value == pytest.approx(460.0, rel=1e-4)
    assert not check_band("R", [])
    up = check_band("R", [Segment(100.0, 0.01, 0.0)], emax=1000.0)
    assert ("uncovered", 0) in _issues(up)
    assert "first break-point" in up[0].describe()
    # A segment never selected inside [emin, emax] is skipped.
    assert not check_band(
        "R", [Segment(0.0, 0.01, 0.0), Segment(2000.0, 0.02, -50.0)], emax=1000.0
    )


def test_select_segment_and_merge() -> None:
    assert select_segment(COLBUN, 100.0) == 0
    assert select_segment(COLBUN, 800.0) == 2
    assert select_segment(COLBUN, 5000.0) == 3
    f = Finding("R", "hidden_vmin", None, 200.0, 0.0, 0.01, -2.0)
    merged = merge_findings([f, f, Finding("R", "hidden_vmax", None, 5, 9)])
    assert merged[0].stages == 2
    assert "[2 stages]" in merged[0].describe()
    assert len(merged) == 2


def _write_plp_dir(path: Path, compress: bool = False) -> Path:
    path.mkdir(parents=True, exist_ok=True)
    if compress:
        with lzma.open(path / "plpfilemb.dat.xz", "wt", encoding="ascii") as fh:
            fh.write(FILEMB)
    else:
        (path / "plpfilemb.dat").write_text(FILEMB, encoding="ascii")
    (path / "plpcnfce_embalses.dat").write_text(CNFCE, encoding="ascii")
    return path


def test_read_plp_volumes(tmp_path: Path) -> None:
    d = _write_plp_dir(tmp_path / "base")
    vols = read_plp_volumes(d / "plpcnfce_embalses.dat")
    assert set(vols) == {"CIPRESES", "COLBUN"}
    assert vols["CIPRESES"]["vmin"] == pytest.approx(4.71636)
    assert vols["COLBUN"]["vmax"] == pytest.approx(1553.2459)
    assert vols["COLBUN"]["vini"] == pytest.approx(1000.0)
    curves = read_filemb(d / "plpfilemb.dat")
    assert set(curves) == {"CIPRESES", "COLBUN"}
    assert curves["COLBUN"][1] == COLBUN[1]


def test_audit_plp_dir(tmp_path: Path) -> None:
    d = _write_plp_dir(tmp_path / "base", compress=True)
    fs = audit_plp_dir(d)
    assert {f.reservoir for f in fs} == {"COLBUN"}
    assert ("hidden_vmin", 3) in _issues(fs)
    assert not audit_plp_dir(tmp_path / "missing")
    # No plpcnfce: emin = 0, still finds the COLBUN floors.
    nocnfce = tmp_path / "nocnfce"
    nocnfce.mkdir()
    (nocnfce / "plpfilemb.dat").write_text(FILEMB, encoding="ascii")
    assert ("hidden_vmin", 1) in _issues(audit_plp_dir(nocnfce))


def test_history_exposure(tmp_path: Path) -> None:
    hist = tmp_path / "hist"
    _write_plp_dir(hist / "2024-06")
    (hist / "2024-07").mkdir(parents=True)  # no cnfce: skipped
    curves = read_filemb(hist / "2024-06" / "plpfilemb.dat")
    curves["GHOST"] = COLBUN  # not in cnfce: skipped
    curves["EMPTY"] = []
    rows = history_exposure(curves, [hist / "2024-06", hist / "2024-07"])
    by = {r["reservoir"]: r for r in rows}
    assert by["COLBUN"]["segment"] == 3
    assert by["COLBUN"]["floor"] == pytest.approx(666.18, rel=1e-4)
    assert by["CIPRESES"]["floor"] is None
    assert "GHOST" not in by


def _planning(tmp_path: Path, seepage: dict, emax: object = 1000.0) -> Path:
    plan = {
        "options": {"input_directory": "."},
        "system": {
            "reservoir_array": [
                {"uid": 1, "name": "rsv", "emin": 0.0, "emax": emax},
            ],
            "waterway_array": [{"uid": 2, "name": "ww_filt", "fmin": 0.0}],
            "reservoir_seepage_array": [
                {"uid": 7, "name": "filt", "reservoir": "rsv", "waterway": 2} | seepage,
                {"uid": 8, "name": "orphan", "reservoir": 99, "waterway": 2},
            ],
        },
    }
    path = tmp_path / "case.json"
    path.write_text(json.dumps(plan), encoding="utf-8")
    return path


def test_audit_planning_segments_and_files(tmp_path: Path) -> None:
    (tmp_path / "Reservoir").mkdir()
    pd.DataFrame(
        {"stage": [1, 2], "uid": [1, 1], "value": [1500.0, 1553.0]}
    ).to_parquet(tmp_path / "Reservoir" / "emax.parquet")
    seg = {
        "segments": [
            {"volume": s.volume, "slope": s.slope, "constant": s.constant}
            for s in COLBUN
        ]
    }
    fs = audit_planning(_planning(tmp_path, seg, emax="emax"))
    assert ("discontinuous", 1) in _issues(fs)
    assert ("hidden_vmin", 3) in _issues(fs)


def test_audit_planning_schedules(tmp_path: Path) -> None:
    fs = audit_planning(
        _planning(tmp_path, {"slope": [0.01, 0.01], "constant": [-2.0, -3.0]})
    )
    assert _issues(fs) == [("hidden_vmin", None)]
    assert fs[0].stages == 2
    # Wide file schedule for the constant; missing file falls back to 0.
    (tmp_path / "ReservoirSeepage").mkdir()
    pd.DataFrame({"stage": [1], "uid:7": [-1.0]}).to_parquet(
        tmp_path / "ReservoirSeepage" / "constant.parquet"
    )
    fs2 = audit_planning(_planning(tmp_path, {"slope": 0.01, "constant": "constant"}))
    assert fs2[0].value == pytest.approx(100.0)
    fs3 = audit_planning(_planning(tmp_path, {"slope": 0.01, "constant": "nofile"}))
    assert not fs3
    pd.DataFrame({"stage": [1], "other": [1.0]}).to_parquet(
        tmp_path / "ReservoirSeepage" / "odd.parquet"
    )
    assert not audit_planning(_planning(tmp_path, {"slope": 0.01, "constant": "odd"}))
    assert not audit_planning(_planning(tmp_path, {}))


def test_main_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    d = _write_plp_dir(tmp_path / "2024-06")
    ok = _planning(tmp_path, {"slope": 0.01, "constant": 1.0})
    assert main([str(d), str(ok)]) == 0
    out = capsys.readouterr().out
    assert "COLBUN" in out and "(no findings)" in out
    bad = _planning(tmp_path, {"slope": 0.01, "constant": -20.0})
    assert main([str(bad)]) == 1
    assert "ERROR" in capsys.readouterr().out
    assert main(["--filemb", str(d / "plpfilemb.dat"), "--history", str(tmp_path)]) == 0
    hist = capsys.readouterr().out
    assert "2024-06" in hist and "666.2" in hist
    with pytest.raises(SystemExit):
        main(["--history", str(tmp_path)])


def test_module_entry_point(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    import runpy  # pylint: disable=import-outside-toplevel
    import sys  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(sys, "argv", ["seepage_audit", str(tmp_path)])
    monkeypatch.delitem(sys.modules, "plp2gtopt.seepage_audit", raising=False)
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("plp2gtopt.seepage_audit", run_name="__main__")
    assert exc.value.code == 0

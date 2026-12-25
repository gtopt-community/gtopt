# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irrigation agreements of the PLP base carried into the daily case."""

from __future__ import annotations

import zipfile
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest

from gtopt_daily.irrigation import (
    ledger_states,
    remap_stage_sets,
    remap_table_stages,
    stage_map,
)

LAJA = """Hidro,Bloque,Etapa,Mes,vdrf    , vdef    , vdmf    , vgaf
Sim  1,1,1,2, 234.000, 162.940, 0.000, 0.000
Sim  1,2,2,2, 230.000, 150.000, 0.000, 1.000
Sim  2,2,2,2, 230.000, 150.000, 0.000, 1.000
Sim  1,3,3,3, 200.000, 100.000, 0.000, 0.000
Sim  2,3,3,3, 199.000, 100.000, 0.000, 0.000
"""
MAULE = """Hidro,Bloque,Etapa,vmgemf,vmgeaf,vmgrtf,vmdcef,vmdeif
Sim  1,1,1, 0.0, 0.1642320, 0.1400000, 0.0, 0.0
Sim  1,2,2, 0.0, 0.1642320, 0.1800000, 0.01, 0.002
"""
RIGHTS = [
    {"name": "laja_vol_der_electrico", "eini": 166.0, "emax": 1200.0},
    {"name": "maule_vol_gasto_elec_anual", "eini": 85.768, "emax": 250.0},
    {"name": "maule_vol_gasto_riego_temp", "eini": 666.594, "emax": [[800.0]]},
    {"name": "maule_vol_compensacion_elec", "eini": 0.0, "emax": 350.0},
    {"name": "other", "eini": 5.0},
]


@pytest.fixture(name="results", params=["dir", "zip"])
def _results(tmp_path: Path, request: pytest.FixtureRequest) -> Path:
    if request.param == "dir":
        (tmp_path / "plplajam.csv").write_text(LAJA, encoding="latin-1")
        (tmp_path / "plpmaule.csv").write_text(MAULE, encoding="latin-1")
        return tmp_path
    path = tmp_path / "OPLP.zip"
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("plplajam.csv", LAJA)
        zf.writestr("plpmaule.csv", MAULE)
    return path


def test_ledgers_between_two_stage_ends(results: Path) -> None:
    got = ledger_states(results, RIGHTS, 2, 0.25)
    assert got == pytest.approx(
        {
            "laja_vol_der_electrico": 162.94 - 0.25 * 12.94,
            "maule_vol_gasto_elec_anual": 85.768,
            "maule_vol_gasto_riego_temp": 660.0 - 0.25 * 40.0,
            "maule_vol_compensacion_elec": 2.5,
        }
    )


def test_ledgers_inside_the_first_stage_start_from_eini(results: Path) -> None:
    got = ledger_states(results, RIGHTS[:1], 1, 0.5)
    assert got == pytest.approx({"laja_vol_der_electrico": (166.0 + 162.94) / 2})


def test_ledgers_need_known_stages(results: Path) -> None:
    with pytest.raises(ValueError, match="differs between simulations"):
        ledger_states(results, RIGHTS, 3, 0.5)
    with pytest.raises(ValueError, match="no PLP stage 9"):
        ledger_states(results, RIGHTS, 9, 0.5)


def test_stage_sets_follow_the_hours() -> None:
    # base stages of 4 h; new stages: base 1, half of 2, 2 + 3, nothing of 4
    of_hour = np.repeat([0, 1, 2, 3], 4)
    stages = [
        SimpleNamespace(blocks=(tuple(range(0, 4)),)),
        SimpleNamespace(blocks=((4, 5), (8, 9))),
        SimpleNamespace(blocks=((6, 7), (10, 11))),
    ]
    shared = stage_map(of_hour, stages)
    text = "constraint a: x <= 1, for(stage in {2, 3});\nb, for(stage in {4});\n"
    got, n = remap_stage_sets(text, shared, [1, 2, 3, 4])
    assert n == 2
    assert "for(stage in {2, 3})" in got and "for(stage in {0})" in got
    assert remap_stage_sets("for(stage in {2})", shared, [1, 2, 3, 4])[0] == (
        "for(stage in {2, 3})"
    )
    assert remap_stage_sets("sum{b in stage} x", shared, [1]) == (
        "sum{b in stage} x",
        0,
    )
    note = "# `set S within stage := ...` holds the overrides"
    assert remap_stage_sets(note, shared, [1]) == (note, 0)
    with pytest.raises(ValueError, match="indexed by PLP stage"):
        remap_stage_sets("set S within stage := 1 2;", shared, [1])


def test_table_lists_follow_the_hours() -> None:
    tables = [{"name": "a", "per_stage": {"w": [1.0, 2.0]}}, {"name": "b"}]
    # Four new stages over two base stages; the third is split 10 h / 14 h.
    shared = np.array([[24.0, 0.0], [24.0, 0.0], [10.0, 14.0], [0.0, 24.0]])
    assert remap_table_stages(tables, shared) == 1
    assert tables == [
        {"name": "a", "per_stage": {"w": [1.0, 1.0, 2.0, 2.0]}},
        {"name": "b"},
    ]

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: gtopt on ``cases/pncp_sic2006_2m``, then ``cmg`` and ``pbe``.

The case is the CNE OSE2000 database of the PNCP October 2006 (SIC)
converted by ``ose2gtopt`` (Oct-Nov 2006, hydrology 1, monolithic, see
the case README).  HiGHS goldens; the values are the expected nodal
marginal costs [USD/MWh] and the two-month basic energy prices of six
bars from north to south.
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

from gtopt_node_price.expected_cmg import expected_nodal_cmg, load_case
from gtopt_node_price.prices import PriceBus, basic_energy_price

CASE = Path(__file__).resolve().parents[3] / "cases" / "pncp_sic2006_2m"
BARS = (
    "Diego de Almagro 220",
    "Quillota 220",
    "Polpaico 220",
    "Alto Jahuel 220",
    "Charrua 220",
    "Puerto Montt 220",
)
#: two-month PBE [USD/MWh], HiGHS 1.16
PBE = {
    "Diego de Almagro 220": 45.75111,
    "Quillota 220": 33.22780,
    "Polpaico 220": 34.00759,
    "Alto Jahuel 220": 0.82645,
}


@pytest.mark.integration
def test_sic2006_two_months(tmp_path: Path) -> None:
    gtopt = os.environ.get("GTOPT_BIN")
    if not gtopt or not Path(gtopt).exists():
        pytest.skip("GTOPT_BIN not set")
    if not CASE.is_dir():
        pytest.skip(f"{CASE} not found")
    out = tmp_path / "output"
    proc = subprocess.run(
        [
            "bash",
            "-c",
            'ulimit -c unlimited; exec "$0" "$@"',
            gtopt,
            str(CASE / "pncp_sic2006_2m.json"),
            "--solver",
            "highs",
            "-d",
            str(out),
            "--set",
            f"input_directory={CASE / 'pncp_sic2006_2m'}",
        ],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    planning, results = load_case(CASE / "pncp_sic2006_2m.json", out)
    table = expected_nodal_cmg(planning, results, level="stage", first_month=(2006, 10))
    rows = table.to_pylist()
    assert sum(r["fail_mwh"] for r in rows) == pytest.approx(0.0, abs=1e-6)
    assert sum(r["energy_mwh"] for r in rows) == pytest.approx(6378838.92, rel=1e-6)
    cmg = {(r["bus"], r["month"]): r["cmg_mean"] for r in rows}
    # the far north is priced by thermal units in both months
    assert cmg[("Diego de Almagro 220", 10)] == pytest.approx(45.7137, abs=1e-3)
    assert cmg[("Diego de Almagro 220", 11)] == pytest.approx(45.7907, abs=1e-3)
    pbe = {
        r["bus"]: r["pbe"]
        for r in basic_energy_price(
            table, [PriceBus.same(b) for b in BARS], start=(2006, 10), months=2
        ).to_pylist()
    }
    for name, value in PBE.items():
        assert pbe[name] == pytest.approx(value, rel=1e-4), name
    # north > centre > the hydro south, where water is spilled (almost zero)
    assert pbe["Diego de Almagro 220"] > pbe["Polpaico 220"] > pbe["Alto Jahuel 220"]
    assert pbe["Charrua 220"] < 1.0 and pbe["Puerto Montt 220"] < 1.0

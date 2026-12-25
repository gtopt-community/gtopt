# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Large integration: build the 2026-11-03 CEN day from real inputs.

Needs ``$GTOPT_CASES_DIR`` (a case checkout with the PCP DATOS of the day) and
``$GTOPT_DAILY_PLP_DIR`` (the extracted IPLP of the public monthly PLP
202610 bundle, fetched with ``gtopt-daily fetch``); skipped without them.
Builds the case (converters + builder) and checks the structure and the
mapping coverage; solving it is a separate CPLEX run (see
docs/scripts/gtopt_daily.md).
"""

from __future__ import annotations

import json
import os
from datetime import date
from pathlib import Path

import pytest

from gtopt_daily.builder import BuildOptions, build_case

DAY = date(2026, 11, 3)


def _inputs() -> tuple[Path, Path]:
    cases = os.environ.get("GTOPT_CASES_DIR")
    plp = os.environ.get("GTOPT_DAILY_PLP_DIR")
    if not cases or not plp:
        pytest.skip("needs GTOPT_CASES_DIR and GTOPT_DAILY_PLP_DIR")
    datos = (
        Path(cases)
        / "chile"
        / "daily_scheduling"
        / "pcp_2026-11-03"
        / "source"
        / "DATOS20261103.zip.xz"
    )
    plp_dir = Path(plp)
    if not datos.exists() or not (plp_dir / "plpblo.dat").exists():
        pytest.skip("CEN inputs of 2026-11-03 not found")
    return datos, plp_dir


@pytest.mark.integration
def test_cen_2026_11_03_builds(tmp_path: Path) -> None:
    datos, plp_dir = _inputs()
    from plexos2gtopt.main import main as plexos_main  # pylint: disable=import-outside-toplevel
    from plp2gtopt.main import main as plp_main  # pylint: disable=import-outside-toplevel

    plp_case = tmp_path / "plp"
    pcp_case = tmp_path / "pcp"
    plp_main(
        [
            "-i",
            str(plp_dir),
            "-o",
            str(plp_case),
            "-n",
            "plp",
            "-y",
            "1,17",
            "-a",
            "all",
            "-M",
            "sddp",
        ]
    )
    plexos_main(
        [
            "-i",
            str(datos),
            "-o",
            str(pcp_case),
            "--no-check",
            "--plexos-legacy",
            "--no-battery-efin-pin",
            "--line-losses-mode",
            "piecewise",
            "--horizon-mode",
            "hourly",
            "--horizon-days",
            "7",
        ]
    )
    rep = build_case(plp_case, tmp_path / "daily", DAY, pcp_case, BuildOptions())
    kinds = [r["kind"] for r in rep["layout"]]
    assert kinds[:4] == ["uc_week", "week", "week", "bridge"]
    assert rep["layout"][0]["blocks"] == 168
    maps = rep["overlay"]["name_maps"]
    assert maps["generator"]["coverage"] > 0.9
    assert maps["reservoir"]["matched"] >= 9
    assert rep["overlay"]["counts"]["commitments"] > 900
    load = next(
        c for c in rep["overlay"]["conflicts"] if c["item"] == "phase-0 system load"
    )
    assert 0.9 < load["ratio"] < 1.1
    case = json.loads((tmp_path / "daily" / "daily_20261103.json").read_text())
    assert case["system"]["future_cost_array"]

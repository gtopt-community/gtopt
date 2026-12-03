# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``bess-screen`` on solved cases.

* ``bat_4b_24`` / ``ieee_9b`` (public, solved with the compiled gtopt):
  24 hourly blocks; checks that the screen runs end to end, that every
  bus gets a non-negative arbitrage value bounded by the daily spread,
  and that the hand-off CSV is well formed.
* real data (skipped unless the environment points at them):
  ``GTOPT_BESS_GTOPT_OUTPUT`` = a solved gtopt output directory (e.g. the
  CEN PLP 2-year case), ``GTOPT_BESS_BLOCK_HOUR_MAP`` its hour → block
  table, ``GTOPT_BESS_CEN_CMG`` = a directory written by
  ``bess-screen fetch-cen``.
"""

from __future__ import annotations

import os
from pathlib import Path

import pandas as pd
import pytest

from gtopt_marginal_units.main import cli

pytestmark = pytest.mark.integration


@pytest.mark.parametrize("case", ["bat_4b_24", "ieee_9b"])
def test_bess_screen_on_public_case(solved_case, tmp_path, case):
    out_dir = solved_case(case)
    res = tmp_path / "screen"
    rc = cli(
        [
            "bess-screen",
            "--gtopt-output",
            f"{case}={out_dir}",
            "--top",
            "3",
            "-o",
            str(res),
        ]
    )
    assert rc == 0
    metrics = pd.read_csv(res / f"metrics_{case}.csv")
    assert len(metrics) >= 4
    arb = metrics["arb_4h_usd_mw_yr"] / 365.0
    assert (arb >= -1e-6).all()
    assert (arb <= 4 * metrics["spread_k4"] + 1e-6).all()
    assert (metrics["arb_2h_usd_mw_yr"] <= metrics["arb_4h_usd_mw_yr"] + 1e-6).all()
    cand = pd.read_csv(res / "candidates.csv")
    assert len(cand) == min(3, len(metrics))
    assert cand["bus_uid"].notna().all()
    assert (res / "bess_screen.xlsx").is_file()


def _env_path(name: str) -> Path | None:
    value = os.environ.get(name, "").strip()
    return Path(value) if value and Path(value).exists() else None


@pytest.mark.skipif(
    _env_path("GTOPT_BESS_GTOPT_OUTPUT") is None
    or _env_path("GTOPT_BESS_CEN_CMG") is None,
    reason="set GTOPT_BESS_GTOPT_OUTPUT and GTOPT_BESS_CEN_CMG to run on real data",
)
def test_bess_screen_on_real_data(tmp_path):
    out_dir = _env_path("GTOPT_BESS_GTOPT_OUTPUT")
    cmg = _env_path("GTOPT_BESS_CEN_CMG")
    args = [
        "bess-screen",
        "--gtopt-output",
        f"model={out_dir}",
        "--cen-cmg",
        f"hist={cmg}",
        "-j",
        "4",
        "--no-excel",
        "-o",
        str(tmp_path / "real"),
    ]
    bhm = _env_path("GTOPT_BESS_BLOCK_HOUR_MAP")
    if bhm is not None:
        args += ["--block-hour-map", str(bhm)]
    assert cli(args) == 0
    ranking = pd.read_csv(tmp_path / "real" / "ranking.csv")
    assert ranking["hist:match"].isin(["exact", "key_only", "fuzzy"]).mean() > 0.5
    agree = pd.read_csv(tmp_path / "real" / "agreement.csv")
    assert agree["matched_buses"].iloc[0] > 10

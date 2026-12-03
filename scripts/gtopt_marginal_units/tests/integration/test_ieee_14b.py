# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration test on the IEEE 14b benchmark (solved by
the ``solved_case`` fixture) — a
deliberately-congested case (line saturations confirmed by the
master plan §3.2 grep on flowp_cost)."""

from __future__ import annotations

import pytest

from gtopt_marginal_units.constants import EXIT_OK, EXIT_UNATTRIBUTED
from gtopt_marginal_units.consumer import MarginalUnitDataset
from gtopt_marginal_units.main import cli


pytestmark = pytest.mark.integration

_CASE = "ieee_14b"


def test_ieee_14b_runs_to_completion(tmp_path, solved_case):
    output_dir = solved_case(_CASE)
    out = tmp_path / "ieee_14b_marginals.parquet"
    code = cli(
        [
            "--input-kind",
            "gtopt-dir",
            "--mode",
            "simulated",
            "--planning",
            str(output_dir / "planning.json"),
            "--output",
            str(output_dir),
            "--out",
            str(out),
            # IEEE 14b is a deliberately-stressed congestion benchmark;
            # bus_LMP / SRMC ratios reach ~25 on the saturated zones.
            # Raise the loss-factor-error guard so the pipeline runs to
            # completion (production CEN cases keep the default 5.0).
            "--loss-factor-error",
            "100.0",
        ]
    )
    assert code in (EXIT_OK, EXIT_UNATTRIBUTED)

    ds = MarginalUnitDataset.open(out)
    per_bus = ds.per_bus()
    per_zone = ds.per_zone()
    assert not per_bus.empty
    assert not per_zone.empty

    # IEEE 14-bus has 14 buses.
    assert per_bus["bus_uid"].nunique() == 14

    # The benchmark exhibits congestion (flowp_cost values in the
    # 50-150 range, see master §3.2 grep). With v1 zones=1 fallback
    # we still get at least one zone; the test is a smoke check that
    # the pipeline doesn't crash on a real congested case.
    assert per_zone["zone_id"].nunique() >= 1

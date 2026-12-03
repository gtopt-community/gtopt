# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration test on the IEEE 9b_ori benchmark.

The ``solved_case`` fixture (``conftest.py``) solves ``cases/ieee_9b_ori``
with the compiled gtopt; we run the end-to-end pipeline on its output
and assert the master plan §7.2 acceptance properties.  Skips only when
no compiled gtopt exists.
"""

from __future__ import annotations

import pytest

from gtopt_marginal_units.constants import EXIT_OK, EXIT_UNATTRIBUTED
from gtopt_marginal_units.consumer import MarginalUnitDataset
from gtopt_marginal_units.main import cli


pytestmark = pytest.mark.integration

_CASE = "ieee_9b_ori"


def test_ieee_9b_ori_end_to_end(tmp_path, solved_case):
    output_dir = solved_case(_CASE)
    out = tmp_path / "ieee_9b_ori_marginals.parquet"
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
        ]
    )
    assert code in (EXIT_OK, EXIT_UNATTRIBUTED)

    ds = MarginalUnitDataset.open(out)
    per_bus = ds.per_bus()
    per_zone = ds.per_zone()

    # IEEE 9-bus has 9 buses.
    assert per_bus["bus_uid"].nunique() == 9

    # Uncongested → most cells should have zone_lmp around the merit
    # threshold (gcost of the most-expensive interior unit). The
    # benchmark's Bus/balance_dual reports λ_b = 30 at most buses,
    # 20 at bus 1 (the cheapest gen's bus); since we copy LP duals
    # over the reconstruction, per_zone.zone_lmp must reflect those.
    assert per_zone["zone_lmp"].max() >= 20.0
    assert per_zone["zone_lmp"].max() <= 1000.0  # below demand_fail_cost


def test_ieee_9b_ori_consumer_api_methods(tmp_path, solved_case):
    output_dir = solved_case(_CASE)
    out = tmp_path / "ieee_9b_ori.parquet"
    cli(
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
        ]
    )
    ds = MarginalUnitDataset.open(out)
    bus_lmp = ds.bus_lmp()
    assert not bus_lmp.empty

    # bus_lmp_and_emission combined view.
    combined = ds.bus_lmp_and_emission()
    assert not combined.empty

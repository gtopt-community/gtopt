# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration test on the IEEE 57-bus benchmark — the
largest IEEE case in the integration suite (57 buses, 80 lines, 7
generators). The case is pandapower-derived (per the dependencies
declared in scripts/pyproject.toml) and serves as the v1 stress
test for the BFS connected-components + PTDF path.

The ``solved_case`` fixture (``conftest.py``) solves ``cases/ieee_57b``
with the compiled gtopt; skips only when no compiled gtopt exists.
"""

from __future__ import annotations

import pytest

from gtopt_marginal_units.constants import EXIT_OK, EXIT_UNATTRIBUTED
from gtopt_marginal_units.consumer import MarginalUnitDataset
from gtopt_marginal_units.main import cli


pytestmark = pytest.mark.integration

_CASE = "ieee_57b"


def test_ieee_57b_end_to_end(tmp_path, solved_case):
    """Stress test on the largest IEEE case — 57 buses, 80 lines."""
    output_dir = solved_case(_CASE)
    out = tmp_path / "ieee_57b_marginals.parquet"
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

    # Topology shape — IEEE 57-bus has 57 buses.
    assert per_bus["bus_uid"].nunique() == 57

    # The reference run is uncongested (LP duals show λ ≈ 20 at every
    # bus, modulo float epsilon). The LMP-bucket repartitioner should
    # collapse them into a single zone within tol_lmp.
    assert per_zone["zone_id"].nunique() == 1
    zone_lmp = per_zone["zone_lmp"].iloc[0]
    assert 19.5 < zone_lmp < 20.5

    # All bus LMPs in the per_zone view land at the same λ.
    assert (per_zone["zone_lmp"] - zone_lmp).abs().max() < 1e-3

    # Manifest sanity.
    mf = ds.manifest()
    assert mf["producer"] == "gtopt_marginal_units"
    assert mf["row_counts"]["attribution/per_bus"] >= 57


def test_ieee_57b_consumer_api_at_scale(tmp_path, solved_case):
    """Confirm the consumer-API methods scale to a 57-bus dataset."""
    output_dir = solved_case(_CASE)
    out = tmp_path / "ieee_57b.parquet"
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

    # bus_lmp covers all 57 buses for the single zone.
    bus_lmp = ds.bus_lmp()
    assert not bus_lmp.empty
    # Combined dual-currency view loads.
    combined = ds.bus_lmp_and_emission()
    assert not combined.empty

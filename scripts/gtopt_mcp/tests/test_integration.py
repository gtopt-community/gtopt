# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tier 3: real gtopt runs through the tools (derive -> validate -> run ->
summarize -> unit economics).  Skipped without a gtopt binary
(``GTOPT_BIN`` / PATH / build dirs)."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.gtopt_binary import find_gtopt_binary

from .conftest import CASES


@pytest.fixture(name="gtopt_bin")
def fixture_gtopt_bin() -> str:
    binary = find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    return binary


@pytest.mark.integration
def test_run_case_real_gtopt(make_tools, ws: Path, gtopt_bin: str) -> None:
    tools = make_tools(allow_run=True, gtopt_bin=gtopt_bin)
    derived = tools.derive_case(
        str(CASES / "exp_gen_4b"),
        "exp",
        [
            {
                "op": "set",
                "path": "/system/demand_array/name=d3/lmax",
                "value": [[160.0]],
            }
        ],
    )
    assert derived["validation"]["engine"]["ran"]
    assert derived["validation"]["engine"]["ok"], derived["validation"]
    job = tools.run_case("exp", output_dir="exp/out", solver=None)
    handle = tools.jobs.get(job["job_id"])
    handle.done.wait()  # no timeout on solves
    status = tools.job_status(job["job_id"])
    assert status["state"] == "finished", tools.job_log(job["job_id"], 50)
    assert status["solution"]["status"] == 0
    summary = tools.summarize_results("exp/out")
    assert summary["kpi"]["total_load"] == pytest.approx(260.0)
    assert summary["investments"] and summary["investments"][0]["name"] == "g1"
    econ = tools.unit_economics("exp/out", "g1")
    assert econ["energy_mwh"] == pytest.approx(260.0)
    assert econ["capture_price"] is not None
    # an expansion LP pays for its projects at the marginal prices
    unit = econ["unit"]
    assert abs(unit["profit"]) <= 1e-3 * max(1.0, unit["total_capex"])

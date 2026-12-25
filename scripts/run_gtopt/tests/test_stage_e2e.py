# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small HiGHS end-to-end of ``run_gtopt --stage all|sddp|mip``.

The synthetic gtopt-daily case (a UC week MIP phase + stochastic LP
phases, the plp LP cascade levels + an inert ``L1_week1_mip`` level) runs
as written (``all``), then split (``sddp`` -> ``mip`` -> ``mip`` again).
gtopt-daily keeps the week MIP level inactive (the week runs only as a
standalone monolithic MIP, never as an SDDP level), so ``all`` solves the
LP levels only and must match the ``sddp`` stage; the repeated ``mip``
stage must load byte-identical cuts and give the same week MIP
(dispatch, commitments, end volume, prices, objective).

Needs the compiled solver (``GTOPT_BIN``, pinned by ``scripts/conftest.py``)
and the HiGHS plugin; skipped otherwise.
"""

from __future__ import annotations

import csv
import json
import os
import shutil
import subprocess
import sys
from datetime import date
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 1, 5)
SCRIPTS = Path(__file__).resolve().parents[2]
REL = 1e-6


def _gtopt() -> str | None:
    # the compiled gtopt only (scripts/conftest.py pins GTOPT_BIN)
    exe = os.environ.get("GTOPT_BIN")
    return exe if exe and Path(exe).exists() else None


def _run(case_json: Path, *args: str) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(
        p for p in (str(SCRIPTS), env.get("PYTHONPATH", "")) if p
    )
    return subprocess.run(
        [
            sys.executable,
            "-m",
            "run_gtopt",
            str(case_json),
            "--plain",
            "--threads",
            "1",
            *args,
            "--",
            "--solver",
            "highs",
        ],
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


def _phase1(results: Path, rel: str) -> dict[tuple[int, int, int, int], float]:
    df = pq.read_table(results / rel).to_pandas()
    df = df[df["phase"].astype(int) == 1]
    return {
        (int(r.scene), int(r.stage), int(r.block), int(r.uid)): float(r.value)
        for r in df.itertuples()
    }


def _objective(results: Path) -> dict[int, float]:
    with (results / "solution.csv").open(encoding="utf-8", newline="") as fh:
        return {
            int(r["scene"]): float(r["obj_value"])
            for r in csv.DictReader(fh)
            if int(r["phase"]) == 1
        }


def _close(a: dict[Any, float], b: dict[Any, float]) -> None:
    assert a.keys() == b.keys()
    for k, va in a.items():
        assert b[k] == pytest.approx(va, rel=REL, abs=1e-6), k


@pytest.mark.integration
def test_stage_all_vs_sddp_then_mip(tmp_path: Path) -> None:
    if _gtopt() is None:
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    case = tmp_path / "case"
    build_case(
        tmp_path / "base",
        case,
        DAY,
        tmp_path / "pcp",
        BuildOptions(emission_price=35.0),
    )
    plan = case / "daily_20260105.json"

    coupled = _run(plan, "--stage", "all")
    if "No solver plugins" in coupled.stdout + coupled.stderr:
        pytest.skip("HiGHS plugin not available")
    assert coupled.returncode == 0, coupled.stdout[-3000:] + coupled.stderr[-3000:]
    for stage in ("sddp", "mip"):
        proc = _run(plan, "--stage", stage)
        assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    first = json.loads(
        (case / "results_mip" / "stage_manifest.json").read_text(encoding="utf-8")
    )
    first_dir = case / "results_mip_first"
    shutil.copytree(case / "results_mip", first_dir)
    again = _run(plan, "--stage", "mip")
    assert again.returncode == 0, again.stdout[-3000:] + again.stderr[-3000:]
    second = json.loads(
        (case / "results_mip" / "stage_manifest.json").read_text(encoding="utf-8")
    )
    sddp = json.loads(
        (case / "results_sddp" / "stage_manifest.json").read_text(encoding="utf-8")
    )

    # cut hash: recorded by the sddp stage, unchanged by both mip runs
    recorded = {c["path"]: c["sha256"] for c in sddp["cuts"]}
    assert first["cut_sha256"] == recorded["cuts/sddp_cuts.csv"]
    assert second["cut_sha256"] == first["cut_sha256"]
    assert second["boundary_sha256"] == first["boundary_sha256"]
    assert sddp["sddp"]["levels"] == [
        "warmup",
        "uninodal",
        "transport",
        "full_network_lossless",
        "full_network",
    ]
    assert sddp["sddp"]["levels_dropped"] == ["L1_week1_mip"]
    assert first["mip"]["phase0_integer"] is True

    all_dir, sddp_dir = case / "results", case / "results_sddp"
    mip_dir = case / "results_mip"
    # the case as written: the LP levels only, the sddp stage's solution
    for rel in (
        "Generator/generation_sol.parquet",
        "Reservoir/efin_sol.parquet",
        "Bus/balance_dual.parquet",
        "Reservoir/water_value_dual.parquet",
    ):
        _close(_phase1(all_dir, rel), _phase1(sddp_dir, rel))
    assert _objective(all_dir) == pytest.approx(_objective(sddp_dir), rel=REL)
    assert not (all_dir / "Commitment").exists()  # no UC under SDDP

    # the week MIP: the repeated mip stage gives the same decisions
    for rel in (
        "Generator/generation_sol.parquet",
        "Commitment/status_sol.parquet",
        "Reservoir/efin_sol.parquet",
        "Bus/balance_dual.parquet",
        "Reservoir/water_value_dual.parquet",
    ):
        _close(_phase1(first_dir, rel), _phase1(mip_dir, rel))
    assert _objective(mip_dir) == pytest.approx(_objective(first_dir), rel=REL)
    assert (case / "results_sddp" / "stage_report.md").is_file()
    assert "objective scene 1" in (mip_dir / "stage_report.md").read_text(
        encoding="utf-8"
    )

    # a changed cut file is refused, --force accepts it
    with open(
        case / "results_sddp" / "cuts" / "sddp_cuts.csv", "a", encoding="utf-8"
    ) as fh:
        fh.write("\n")
    refused = _run(plan, "--stage", "mip")
    assert refused.returncode == 2
    assert "sha256 mismatch" in refused.stderr

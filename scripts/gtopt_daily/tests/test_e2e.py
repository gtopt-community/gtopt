# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small end-to-end: synthetic base + PCP week -> case -> compiled gtopt.

Needs the compiled solver (``GTOPT_BIN``, pinned by ``scripts/conftest.py``)
and the HiGHS plugin; skipped otherwise.
"""

from __future__ import annotations

import csv
import os
import shutil
import subprocess
from datetime import date
from pathlib import Path

import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 1, 5)


def _gtopt() -> str | None:
    exe = os.environ.get("GTOPT_BIN") or shutil.which("gtopt")
    return exe if exe and Path(exe).exists() else None


@pytest.mark.integration
@pytest.mark.parametrize(
    ("base", "stages", "uc_grid"),
    [
        ("plp", "day", None),
        ("pcp", "day", None),
        # phase 0 as ONE stage, the UC grid on Block.commitment_cell
        ("plp", "week", "1h:3d,sscc_cne:rest"),
        ("pcp", "week", "1h:3d,sscc_cne:rest"),
    ],
)
def test_daily_case_solves_lp_then_week_mip(
    tmp_path: Path, base: str, stages: str, uc_grid: str | None
) -> None:
    exe = _gtopt()
    if exe is None:
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    case = tmp_path / "case"
    build_case(
        tmp_path / "base",
        case,
        DAY,
        tmp_path / "pcp",
        BuildOptions(
            lp_iterations=8,
            mip_iterations=2,
            emission_price=35.0,
            base=base,
            layout=LayoutOptions(phase0_stages=stages),
            uc_grid=uc_grid,
        ),
    )
    out = tmp_path / "out"
    proc = subprocess.run(
        [exe, str(case / "daily_20260105.json"), "-d", str(out), "--solver", "highs"],
        capture_output=True,
        text=True,
        check=False,
    )
    if "No solver plugins" in proc.stderr + proc.stdout or "highs" in (
        proc.stderr.lower() if proc.returncode and "not found" in proc.stderr else ""
    ):
        pytest.skip("HiGHS plugin not available")
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    with (out / "solution.csv").open(encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert rows, "no solution rows"
    assert all(
        r["status"] in ("0", "optimal") or r.get("status_name") == "optimal"
        for r in rows
    )
    phase0 = [float(r["obj_value"]) for r in rows if r["phase"] in ("0", "1")]
    assert phase0 and all(v > 0 for v in phase0)
    # the cascade writes each level's cuts under cuts/<level name>/
    cuts = list((out / "cuts").rglob("*.parquet")) if (out / "cuts").exists() else []
    assert cuts, "the cascade wrote no cut file"
    if base == "plp":
        em = list(out.rglob("EmissionSource/emissions_sol*"))
        assert em, "no EmissionSource output with a carbon price"


@pytest.mark.integration
def test_daily_sddp_then_uc_week_step(tmp_path: Path) -> None:
    """``gtopt-daily uc``: SDDP cascade cuts -> one-hydrology UC week MIP."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_daily.uc_week import (
        UcSolverOptions,
        UcWeekOptions,
        prepare_uc_week,
        run_uc_week,
    )

    exe = _gtopt()
    if exe is None:
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    case = tmp_path / "case"
    build_case(
        tmp_path / "base",
        case,
        DAY,
        tmp_path / "pcp",
        BuildOptions(
            lp_iterations=8,
            mip_iterations=2,
            layout=LayoutOptions(phase0_stages="week"),
            uc_grid="1h:3d,sscc_cne:rest",
        ),
    )
    sddp = tmp_path / "sddp"
    proc = subprocess.run(
        [
            exe,
            str(case / "daily_20260105.json"),
            "-d",
            str(sddp),
            "--solver",
            "highs",
            "--set",
            "integrity_options.cut_text_output=true",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if "No solver plugins" in proc.stderr + proc.stdout:
        pytest.skip("HiGHS plugin not available")
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    run = prepare_uc_week(
        case / "daily_20260105.json",
        sddp,
        UcWeekOptions(
            losses="both",  # default hydrology: the last of the case
            solver=UcSolverOptions(solver="highs", threads=2),
        ),
    )
    assert run.info["summary"]["stages"] == 1
    assert run.info["summary"]["blocks"] == 168
    assert run.info["cut_scale"]["value"] is None  # unit-probability cuts
    codes = run_uc_week(run, exe, threads=2)
    logs = {v: (run.uc_dir / f"log_{v}.txt").read_text(encoding="utf-8") for v in codes}
    assert codes == {"lossy": 0, "lossless": 0}, logs
    for variant in codes:
        sol = run.uc_dir / f"results_{variant}" / "solution.csv"
        with sol.open(encoding="utf-8") as fh:
            rows = list(csv.DictReader(fh))
        assert len(rows) == 1 and float(rows[0]["obj_value"]) > 0, rows


@pytest.mark.integration
def test_daily_uc_week_lossy_seeded_from_lossless(tmp_path: Path) -> None:
    """``gtopt-daily uc --uc-losses both --uc-seed-lossless``: lossless first,
    then the lossy MIP start seeded with its commitment statuses."""
    # pylint: disable=import-outside-toplevel
    import json

    from gtopt_daily.uc_week import (
        SEED_FILE,
        UcSolverOptions,
        UcWeekOptions,
        prepare_uc_week,
        run_uc_week,
    )

    exe = _gtopt()
    if exe is None:
        pytest.skip("compiled gtopt not available (GTOPT_BIN)")
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    case = tmp_path / "case"
    build_case(
        tmp_path / "base",
        case,
        DAY,
        tmp_path / "pcp",
        BuildOptions(
            lp_iterations=8,
            mip_iterations=2,
            layout=LayoutOptions(phase0_stages="week"),
            uc_grid="1h:3d,sscc_cne:rest",
        ),
    )
    case_json = case / "daily_20260105.json"
    # a configuration commitment next to the plain one: its status y is
    # seeded by commitment uid like the plain one
    data = json.loads(case_json.read_text(encoding="utf-8"))
    data["system"]["commitment_array"].append(
        {
            "uid": 2,
            "name": "cfg_PK",
            "members": [{"generator": "G_PK"}],
            "startup_cost": 500.0,
            "min_up_time": 2.0,
        }
    )
    case_json.write_text(json.dumps(data), encoding="utf-8")
    sddp = tmp_path / "sddp"
    proc = subprocess.run(
        [
            exe,
            str(case_json),
            "-d",
            str(sddp),
            "--solver",
            "highs",
            "--set",
            "integrity_options.cut_text_output=true",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if "No solver plugins" in proc.stderr + proc.stdout:
        pytest.skip("HiGHS plugin not available")
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    run = prepare_uc_week(
        case_json,
        sddp,
        UcWeekOptions(
            losses="both",
            seed_lossless=True,
            solver=UcSolverOptions(solver="highs", threads=2),
        ),
    )
    assert list(run.variants) == ["lossless", "lossy"]
    codes = run_uc_week(run, exe, threads=2)
    logs = {
        v: "\n".join(
            p.read_text(encoding="utf-8")
            for p in sorted((run.uc_dir / f"results_{v}" / "logs").glob("*.log"))
        )
        for v in codes
    }
    assert codes == {"lossless": 0, "lossy": 0}, logs
    for variant in codes:
        sol = run.uc_dir / f"results_{variant}" / "solution.csv"
        with sol.open(encoding="utf-8") as fh:
            rows = list(csv.DictReader(fh))
        assert len(rows) == 1 and rows[0]["status_name"] == "optimal", rows
    seed = run.info["seed"]
    assert seed["file"] == str(run.uc_dir / SEED_FILE)
    assert seed["units_seeded"] == 2 and seed["commitments_seeded"] == [1, 2]
    assert seed["commitments_not_seeded"] == {}
    # one row per commitment cell of each unit (the 168 h on the UC grid)
    assert 0 < seed["rows"] < 2 * 168
    assert (
        f"MIP-start seed: loaded {seed['rows']} statuses (0 by generator, "
        f"{seed['rows']} by commitment)"
    ) in logs["lossy"]
    # every row matched an integer commitment: no "ignored" summary
    assert "': ignored" not in logs["lossy"]
    assert "MIP-start seed" not in logs["lossless"]

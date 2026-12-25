# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_results_summary."""

from __future__ import annotations

import json
import sys

import pandas as pd
import pytest

from gtopt_results_summary import summarize_output_dict, summarize_results
from gtopt_results_summary.main import main as cli_main
from gtopt_shared.solution_csv import ScaleObjectiveMismatchError

# Current solution.csv layout: one row per (scene, phase); obj_value is in
# physical units and the factor is recorded in the trailing column.
_SOLUTION_HEADER = (
    "scene,phase,status,status_name,obj_value,kappa,max_kappa,gap,gap_change,"
    "solve_ticks,solve_time_s,solve_calls,infeasible_count,scale_objective"
)


def _solution_csv(obj: float, scale: float = 1000.0) -> str:
    return f"{_SOLUTION_HEADER}\n0,0,0,optimal,{obj},12,12,0,1,0.01,0.002,1,0,{scale}\n"


def _sample_results() -> dict:
    """Build a minimal gtopt-style results dict."""
    return {
        "solution": {
            "scene": "0",
            "phase": "0",
            "status": "0",
            "status_name": "optimal",
            "obj_value": "5000.0",
            "solve_ticks": "0.01",
            "scale_objective": "1000",
        },
        "outputs": {
            "Generator/generation_sol": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2"],
                "data": [
                    [1, 1, 1, 100.0, 50.0],
                    [1, 1, 2, 120.0, 30.0],
                ],
            },
            "Generator/srmc_sol": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2"],
                "data": [
                    [1, 1, 1, 20.0, 35.0],
                    [1, 1, 2, 20.0, 35.0],
                ],
            },
            "Demand/load_sol": {
                "columns": ["scenario", "stage", "block", "uid:3"],
                "data": [
                    [1, 1, 1, 150.0],
                    [1, 1, 2, 150.0],
                ],
            },
            "Demand/fail_sol": {
                "columns": ["scenario", "stage", "block", "uid:3"],
                "data": [
                    [1, 1, 1, 0.0],
                    [1, 1, 2, 1.5],
                ],
            },
            "Bus/balance_dual": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2"],
                "data": [
                    [1, 1, 1, 20.0, 22.0],
                    [1, 1, 2, 25.0, 30.0],
                ],
            },
            "Line/flowp_sol": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2", "uid:3"],
                "data": [
                    [1, 1, 1, 10.0, 5.0, 3.0],
                    [1, 1, 2, 12.0, 7.0, 0.0],
                ],
            },
        },
    }


def test_summarize_basic():
    s = summarize_output_dict(_sample_results())
    assert s["status"] == "0"
    # obj_value is already physical: it is NOT multiplied again.
    assert s["obj_value"] == pytest.approx(5000.0)
    assert s["obj_value_raw"] == pytest.approx(5.0)
    assert s["scale_objective"] == pytest.approx(1000.0)
    assert s["obj_convention"] == "column"
    assert s["total_generation"] == pytest.approx(300.0)
    # 220 MW at 20 and 80 MW at 35 USD/MWh, one hour each (no planning)
    assert s["total_cost_generation"] == pytest.approx(7200.0)
    assert s["energy_in_mwh"] is False
    assert s["total_load"] == pytest.approx(300.0)
    assert s["total_unserved"] == pytest.approx(1.5)
    assert s["peak_unserved"] == pytest.approx(1.5)
    assert s["n_generators"] == 2
    assert s["n_buses"] == 2
    assert s["n_lines"] == 3
    assert s["n_blocks"] == 2
    assert s["lmp_min"] == pytest.approx(20.0)
    assert s["lmp_max"] == pytest.approx(30.0)
    assert s["lmp_mean"] == pytest.approx(24.25)


def test_scale_objective_override_must_match_column():
    # A matching override is accepted (pure validation) ...
    s = summarize_output_dict(_sample_results(), scale_objective=1000.0)
    assert s["obj_value"] == pytest.approx(5000.0)
    # ... a disagreeing one is an error, not a silent rescale.
    with pytest.raises(ScaleObjectiveMismatchError, match="scale_objective"):
        summarize_output_dict(_sample_results(), scale_objective=1.0)


def test_physical_era_without_scale_column():
    # 2026-07..2026-11 writer: telemetry columns, no scale_objective column.
    r = {
        "solution": {"obj_value": "7000", "status": "0", "solve_ticks": "1"},
        "outputs": {},
    }
    s = summarize_output_dict(r, scale_objective=1000.0)
    assert s["obj_value"] == pytest.approx(7000.0)
    assert s["obj_value_raw"] == pytest.approx(7.0)
    assert s["obj_convention"] == "physical"


def test_legacy_key_value_layout_is_lp_raw(tmp_path):
    # Legacy two-column key,value solution.csv: obj_value was LP-raw.
    outdir = tmp_path / "legacy"
    outdir.mkdir()
    (outdir / "solution.csv").write_text("obj_value,3.0\nstatus,0\n")
    s = summarize_results(outdir, scale_objective=1000.0)
    assert s["status"] == "0"
    assert s["obj_value"] == pytest.approx(3000.0)
    assert s["obj_value_raw"] == pytest.approx(3.0)
    assert s["obj_convention"] == "legacy-raw"
    # Without an explicit factor the monolithic default (1000) applies.
    assert summarize_results(outdir)["obj_value"] == pytest.approx(3000.0)


def test_summarize_with_tech_map():
    tech = {"1": "hydro", "2": "thermal"}
    s = summarize_output_dict(_sample_results(), tech_map=tech)
    assert s["generation_by_tech"]["hydro"] == pytest.approx(220.0)
    assert s["generation_by_tech"]["thermal"] == pytest.approx(80.0)


def test_summarize_empty():
    s = summarize_output_dict({"solution": {}, "outputs": {}})
    assert s["total_generation"] == 0.0
    assert s["obj_value"] is None
    assert s["lmp_min"] is None
    assert s["n_generators"] == 0


def test_summarize_results_dir_missing():
    with pytest.raises(FileNotFoundError):
        summarize_results("/nonexistent/path/xyz")


def test_summarize_results_wrong_type(tmp_path):
    fake = tmp_path / "data.txt"
    fake.write_text("hello")
    with pytest.raises(ValueError):
        summarize_results(fake)


def test_summarize_results_dir(tmp_path):
    outdir = tmp_path / "output"
    outdir.mkdir()
    # Write a trivial solution.csv and a single parquet/csv file
    (outdir / "solution.csv").write_text(_solution_csv(3000.0))
    gen_dir = outdir / "Generator"
    gen_dir.mkdir()
    (gen_dir / "generation_sol.csv").write_text(
        "scenario,stage,block,uid:1\n1,1,1,100.0\n1,1,2,200.0\n"
    )
    s = summarize_results(outdir)
    assert s["total_generation"] == pytest.approx(300.0)
    assert s["status"] == "0"
    assert s["obj_value"] == pytest.approx(3000.0)
    assert s["obj_value_raw"] == pytest.approx(3.0)


def test_summarize_results_dir_current_layouts(tmp_path):
    """Regression: per-(scene, phase) CSV shards and hive Parquet datasets.

    gtopt writes ``<stem>_s<N>_p<M>.csv`` (CSV) or
    ``<stem>.parquet/scene=N/phase=M/part.parquet`` (Parquet).  Both used
    to be keyed by their raw file name, so every KPI silently read 0.
    """
    long_rows = "scenario,stage,block,uid,value\n"
    csv_dir = tmp_path / "csv_out"
    (csv_dir / "Generator").mkdir(parents=True)
    (csv_dir / "solution.csv").write_text(_solution_csv(3000.0))
    (csv_dir / "Generator" / "generation_sol_s0_p0.csv").write_text(
        long_rows + "1,1,1,1,100.0\n"
    )
    (csv_dir / "Generator" / "generation_sol_s0_p1.csv").write_text(
        long_rows + "1,2,2,1,200.0\n"
    )
    s = summarize_results(csv_dir)
    assert s["total_generation"] == pytest.approx(300.0)
    assert s["n_generators"] == 1

    pq_dir = tmp_path / "pq_out"
    (pq_dir / "solution.csv").parent.mkdir(parents=True)
    (pq_dir / "solution.csv").write_text(_solution_csv(3000.0))
    for phase, value in ((0, 100.0), (1, 200.0)):
        part = pq_dir / "Generator" / "generation_sol.parquet" / "scene=0"
        part = part / f"phase={phase}"
        part.mkdir(parents=True)
        pd.DataFrame(
            {
                "scenario": [1],
                "stage": [phase + 1],
                "block": [1],
                "uid": [1],
                "value": [value],
            }
        ).to_parquet(part / "part.parquet")
    s = summarize_results(pq_dir)
    assert s["total_generation"] == pytest.approx(300.0)
    assert s["n_generators"] == 1


def test_cli_pretty(tmp_path, capsys):
    outdir = tmp_path / "out"
    outdir.mkdir()
    (outdir / "solution.csv").write_text(_solution_csv(1000.0))
    code = cli_main([str(outdir), "--pretty"])
    assert code == 0
    captured = capsys.readouterr()
    summary = json.loads(captured.out)
    assert summary["obj_value"] == pytest.approx(1000.0)
    assert summary["obj_value_raw"] == pytest.approx(1.0)


def test_cli_scale_objective_mismatch_exits_2(tmp_path, capsys):
    outdir = tmp_path / "out"
    outdir.mkdir()
    (outdir / "solution.csv").write_text(_solution_csv(1000.0, scale=1.0))
    code = cli_main([str(outdir), "--scale-objective", "1000"])
    assert code == 2
    assert "scale_objective" in capsys.readouterr().err


def test_cli_with_tech_map(tmp_path, capsys):
    outdir = tmp_path / "out"
    outdir.mkdir()
    (outdir / "solution.csv").write_text(_solution_csv(1.0))
    gen_dir = outdir / "Generator"
    gen_dir.mkdir()
    (gen_dir / "generation_sol.csv").write_text(
        "scenario,stage,block,uid:1,uid:2\n1,1,1,10.0,20.0\n"
    )
    tech_file = tmp_path / "tech.json"
    tech_file.write_text(json.dumps({"1": "hydro", "2": "thermal"}))
    code = cli_main([str(outdir), "--tech-map", str(tech_file)])
    assert code == 0
    captured = capsys.readouterr()
    summary = json.loads(captured.out)
    assert summary["generation_by_tech"]["hydro"] == pytest.approx(10.0)
    assert summary["generation_by_tech"]["thermal"] == pytest.approx(20.0)


# ---------------------------------------------------------------------------
# Additional coverage: ZIP file input
# ---------------------------------------------------------------------------


def test_summarize_results_zip(tmp_path):
    """summarize_results should accept a .zip file path."""
    import zipfile as zf

    zip_path = tmp_path / "output.zip"
    with zf.ZipFile(zip_path, "w") as z:
        z.writestr("solution.csv", _solution_csv(2.0, scale=1.0))
        z.writestr(
            "Generator/generation_sol.csv",
            "scenario,stage,block,uid:1\n1,1,1,80.0\n1,1,2,40.0\n",
        )
    s = summarize_results(zip_path, scale_objective=1.0)
    assert s["total_generation"] == pytest.approx(120.0)
    assert s["obj_value"] == pytest.approx(2.0)


def test_summarize_results_zip_with_parquet(tmp_path):
    """ZIP file can also contain Parquet tables (skip if pyarrow missing)."""
    import io
    import zipfile as zf

    pytest.importorskip("pyarrow")
    import pyarrow as pa
    import pyarrow.parquet as pq

    # Write a parquet table of generation_sol into a ZIP
    tbl = pa.table(
        {
            "scenario": pa.array([1], type=pa.int32()),
            "stage": pa.array([1], type=pa.int32()),
            "block": pa.array([1], type=pa.int32()),
            "uid:5": pa.array([999.0], type=pa.float64()),
        }
    )
    buf = io.BytesIO()
    pq.write_table(tbl, buf)
    buf.seek(0)

    zip_path = tmp_path / "output.zip"
    with zf.ZipFile(zip_path, "w") as z:
        z.writestr("solution.csv", _solution_csv(1.0))
        z.writestr("Generator/generation_sol.parquet", buf.read())

    s = summarize_results(zip_path)
    assert s["total_generation"] == pytest.approx(999.0)


# ---------------------------------------------------------------------------
# Additional coverage: scale_objective edge cases
# ---------------------------------------------------------------------------


def test_scale_objective_zero_returns_none():
    """scale_objective=0 should not produce a division-by-zero."""
    r = {
        "solution": {"obj_value": "5.0", "status": "0"},
        "outputs": {},
    }
    s = summarize_output_dict(r, scale_objective=0)
    # obj_value_raw is always set regardless of scale_objective
    assert s["obj_value_raw"] == pytest.approx(5.0)


def test_scale_objective_negative():
    r = {"solution": {"obj_value": "-3.0", "status": "0"}, "outputs": {}}
    s = summarize_output_dict(r, scale_objective=-1.0)
    assert s["obj_value_raw"] == pytest.approx(-3.0)


# ---------------------------------------------------------------------------
# LMP statistics (balance_dual)
# ---------------------------------------------------------------------------


def test_lmp_stats_single_bus():
    r = {
        "solution": {},
        "outputs": {
            "Bus/balance_dual": {
                "columns": ["scenario", "stage", "block", "uid:1"],
                "data": [[1, 1, 1, 15.0], [1, 1, 2, 25.0]],
            }
        },
    }
    s = summarize_output_dict(r)
    assert s["lmp_min"] == pytest.approx(15.0)
    assert s["lmp_max"] == pytest.approx(25.0)
    assert s["lmp_mean"] == pytest.approx(20.0)


def test_lmp_stats_multi_bus():
    """With multiple buses, lmp_mean should average across all uid columns."""
    r = {
        "solution": {},
        "outputs": {
            "Bus/balance_dual": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2"],
                "data": [[1, 1, 1, 10.0, 30.0]],
            }
        },
    }
    s = summarize_output_dict(r)
    assert s["lmp_min"] == pytest.approx(10.0)
    assert s["lmp_max"] == pytest.approx(30.0)
    assert s["lmp_mean"] == pytest.approx(20.0)


# ---------------------------------------------------------------------------
# Unserved energy stats
# ---------------------------------------------------------------------------


def test_unserved_energy_zero():
    r = {
        "solution": {},
        "outputs": {
            "Demand/fail_sol": {
                "columns": ["scenario", "stage", "block", "uid:1"],
                "data": [[1, 1, 1, 0.0], [1, 1, 2, 0.0]],
            }
        },
    }
    s = summarize_output_dict(r)
    assert s["total_unserved"] == pytest.approx(0.0)
    assert s["peak_unserved"] == pytest.approx(0.0)


def test_unserved_energy_nonzero():
    r = {
        "solution": {},
        "outputs": {
            "Demand/fail_sol": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2"],
                "data": [[1, 1, 1, 5.0, 3.0], [1, 1, 2, 0.0, 0.0]],
            }
        },
    }
    s = summarize_output_dict(r)
    # total = sum of all cells across both uid columns
    assert s["total_unserved"] == pytest.approx(8.0)
    # peak = max single cell per uid column: uid:1 max=5.0, uid:2 max=3.0 → peak=5.0
    assert s["peak_unserved"] == pytest.approx(5.0)


# ---------------------------------------------------------------------------
# CLI: output via stdout (no -o flag in this CLI)
# ---------------------------------------------------------------------------


def test_cli_output_stdout(tmp_path, capsys):
    """CLI writes JSON summary to stdout; --pretty makes it human-readable."""
    outdir = tmp_path / "out"
    outdir.mkdir()
    (outdir / "solution.csv").write_text(_solution_csv(2500.0))
    code = cli_main([str(outdir), "--pretty"])
    assert code == 0
    captured = capsys.readouterr()
    d = json.loads(captured.out)
    assert d["obj_value"] == pytest.approx(2500.0)
    assert d["obj_value_raw"] == pytest.approx(2.5)


def test_cli_raises_on_missing_path():
    """CLI propagates FileNotFoundError for a non-existent source."""
    with pytest.raises((FileNotFoundError, SystemExit)):
        cli_main(["/totally/nonexistent/path/xyz"])


# ---------------------------------------------------------------------------
# n_generators / n_buses / n_lines detection
# ---------------------------------------------------------------------------


def test_counts_from_generation_sol():
    r = {
        "solution": {},
        "outputs": {
            "Generator/generation_sol": {
                "columns": ["scenario", "stage", "block", "uid:1", "uid:2", "uid:3"],
                "data": [[1, 1, 1, 10.0, 20.0, 30.0]],
            },
            "Bus/balance_dual": {
                "columns": ["scenario", "stage", "block", "uid:10", "uid:11"],
                "data": [[1, 1, 1, 5.0, 7.0]],
            },
            "Line/flowp_sol": {
                "columns": ["scenario", "stage", "block", "uid:100"],
                "data": [[1, 1, 1, 0.5]],
            },
        },
    }
    s = summarize_output_dict(r)
    assert s["n_generators"] == 3
    assert s["n_buses"] == 2
    assert s["n_lines"] == 1


@pytest.mark.parametrize("as_zip", [False, True])
def test_unreadable_lone_shard_is_skipped_not_fatal(tmp_path, monkeypatch, as_zip):
    """Regression: an empty/corrupt output file that is the ONLY shard of
    its table used to leave an empty frame list behind and crash the whole
    summary with IndexError; it must just be skipped."""
    out = tmp_path / "output"
    (out / "Demand").mkdir(parents=True)
    (out / "solution.csv").write_text(_solution_csv(5000.0), encoding="utf-8")
    (out / "Demand" / "fail_sol_s0_p0.csv").write_bytes(b"")
    source = out
    if as_zip:
        # Force the inline ZIP parser (guiservice.app not importable).
        monkeypatch.setitem(sys.modules, "guiservice.app", None)
        import zipfile as zfmod

        source = tmp_path / "out.zip"
        with zfmod.ZipFile(source, "w") as zf:
            zf.writestr("solution.csv", _solution_csv(5000.0))
            zf.writestr("Demand/fail_sol_s0_p0.csv", "")
    s = summarize_results(source)
    assert s["total_unserved"] == 0.0
    assert s["obj_value"] == pytest.approx(5000.0)

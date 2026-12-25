# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""E2E smoke cases for the VAD study console scripts (``opendss2gtopt-*``).

Every input is small and synthetic: the hand-made ``tiny_feeder.dss``, the
built-in synthetic feeders (``synthN@seed``), invented stand-ins of the
public CNE / SEC files (``opendss2gtopt.tests.atd_fixture``) and of the
Moradi-Sepahvand archive (``opendss2gtopt.tests.bench_fixture``).  Nothing
is downloaded.
"""

from __future__ import annotations

import json
import math
import os
import sys
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader

from _cli_e2e import (  # pylint: disable=wrong-import-order
    SCRIPTS_DIR,
    CliRun,
    assert_planning_json,
    assert_solved,
    e2e,
    load_json,
)

_TINY_DSS = SCRIPTS_DIR / "opendss2gtopt" / "tests" / "data" / "tiny_feeder.dss"

#: Relative agreement of decomposed and monolithic totals.
_REL_TOL = 1e-3


def _close(a: float, b: float, rel: float = _REL_TOL) -> bool:
    return abs(a - b) <= rel * max(1.0, abs(a), abs(b))


def _tiny_vad_case(ctx: CliRun) -> Path:
    """``opendss2gtopt --study vad`` peak-day case of the tiny feeder."""
    out_dir = ctx.tmp_path / "vad"
    ctx.run(["-i", _TINY_DSS, "-o", out_dir, "--study", "vad"], script="opendss2gtopt")
    data = assert_planning_json(out_dir / "tiny.json")
    assert len(data["simulation"]["block_array"]) == 24
    assert any(g.get("type") == "import" for g in data["system"]["generator_array"]), (
        "the VAD case has no import (boundary) generator"
    )
    return out_dir / "tiny.json"


# ---------------------------------------------------------------------------
# opendss2gtopt-vad-days: representative days (duration-curve MILP)
# ---------------------------------------------------------------------------


def _write_year(path: Path, days: int = 56) -> None:
    """Hourly residential / commercial / PV series; peak on day 17, 20:00."""
    rows = ["hour,residential,commercial,pv"]
    peak = (17, 20)
    for d in range(days):
        season = 1.0 + 0.3 * math.cos(2.0 * math.pi * d / days)
        weekend = d % 7 in (5, 6)
        for h in range(24):
            res = season * (0.5 + 0.5 * math.exp(-((h - 20) ** 2) / 8.0))
            if (d, h) == peak:
                res = 3.0
            com = (0.4 if weekend else 1.0) * (
                0.3 + 0.7 * math.exp(-((h - 13) ** 2) / 12.0)
            )
            pv = max(0.0, math.sin(math.pi * (h - 6) / 12.0)) * (2.0 - season)
            rows.append(f"{24 * d + h},{res:.6f},{com:.6f},{pv:.6f}")
    path.write_text("\n".join(rows) + "\n", encoding="utf-8")


@e2e("opendss2gtopt-vad-days")
def case_select_representative_days(ctx: CliRun) -> None:
    """Hourly class series -> 4 weighted days, the peak day forced in."""
    _write_year(ctx.tmp_path / "series.csv")
    out = ctx.tmp_path / "days.json"
    res = ctx.run([ctx.tmp_path / "series.csv", "-n", "4", "--bins", "8", "-o", out])
    data = load_json(out)
    sel = data["days"]
    assert len(sel) == 4
    # The weights are rescaled to a 365-day year, whatever the series length.
    assert math.isclose(sum(d["weight"] for d in sel), 365.0, rel_tol=1e-6)
    assert all(d["weight"] > 0.0 for d in sel)
    # The forced peak day carries the annual peak (loads normalised to it).
    peak = [d for d in sel if d["name"] == "peak"]
    assert len(peak) == 1 and math.isclose(peak[0]["load"], 1.0)
    assert all(d["load"] <= 1.0 + 1e-9 for d in sel)
    for d in sel:
        assert set(d["profiles"]) == {"residential", "commercial", "pv"}
        assert all(len(v) == 24 for v in d["profiles"].values())
    assert data["error"] >= 0.0
    assert "duration-curve error" in res.stdout


# ---------------------------------------------------------------------------
# opendss2gtopt-vad-cascade: multi-year VAD (phase = year), SDDP cascade
# ---------------------------------------------------------------------------


@e2e("opendss2gtopt-vad-cascade", needs_gtopt=True)
def case_two_year_cascade_tiny_feeder(ctx: CliRun) -> None:
    """Peak-day VAD case -> 2-year LP -> MIP cascade -> converged gtopt run."""
    case = ctx.tmp_path / "cascade" / "case.json"
    ctx.run(
        [
            _tiny_vad_case(ctx),
            "-o",
            case,
            "--years",
            "2",
            "--blocks-per-day",
            "12",
            "--method",
            "cascade",
            "--cascade",
            "lp-mip",
        ]
    )
    data = assert_planning_json(case)
    assert data["options"]["method"] == "cascade"
    assert len(data["simulation"]["phase_array"]) == 2
    levels = data["options"]["cascade_options"]["level_array"]
    assert [lvl["name"] for lvl in levels] == ["ldf_lp", "mip"]
    out = ctx.run_gtopt(case)
    assert_solved(out)
    status = load_json(out / "solver_status.json")
    assert status["converged"] is True
    assert status["lower_bound"] > 0.0
    assert _close(status["lower_bound"], status["upper_bound"])
    # Installed capacity is a state across the two phases: never decreases.
    caps: dict[str, list[float]] = {}
    for phase in (1, 2):
        # Either output_partition (per-phase shards or one per-scene file).
        df = output_reader.read_stream_pandas(out, "Line/capainst_sol", phase=phase)
        assert df is not None and len(df), f"no Line capainst output for phase {phase}"
        if "uid" in df.columns:  # long layout
            for uid, val in zip(df["uid"], df["value"], strict=True):
                caps.setdefault(f"uid:{uid}", []).append(float(val))
        else:  # legacy wide layout
            for key in (c for c in df.columns if str(c).startswith("uid:")):
                caps.setdefault(key, []).extend(float(v) for v in df[key])
    for key, vals in caps.items():
        assert all(b >= a - 1e-6 for a, b in zip(vals, vals[1:])), (key, vals)


# ---------------------------------------------------------------------------
# opendss2gtopt-vad-decomp: monolithic vs two-pass vs Benders
# ---------------------------------------------------------------------------


@e2e("opendss2gtopt-vad-decomp", needs_gtopt=True)
def case_decomposed_vad_matches_monolithic(ctx: CliRun) -> None:
    """Synthetic 14-bus feeder + substation: decompositions hit the optimum."""
    results = ctx.tmp_path / "results.json"
    ctx.run(
        [
            "synth14@3",
            "-w",
            ctx.tmp_path / "work",
            "--gtopt",
            str(ctx.gtopt_bin),
            "--methods",
            "monolithic,two-pass,benders",
            "--json",
            results,
        ]
    )
    rows = json.loads(results.read_text(encoding="utf-8"))
    by_method = {r["method"]: r for r in rows}
    assert set(by_method) == {"monolithic", "two-pass", "benders"}
    mono = by_method["monolithic"]["total"]
    assert mono > 0.0
    for method in ("two-pass", "benders"):
        assert _close(by_method[method]["total"], mono), (method, rows)
    assert by_method["monolithic"]["built"], "the grown feeder builds nothing"
    # The monolithic reference is a real gtopt solve in the work directory.
    assert_solved(ctx.tmp_path / "work" / "mono_lp" / "out")


# ---------------------------------------------------------------------------
# opendss2gtopt-vad-stochastic: VSS / EVPI on transmission LMP scenarios
# ---------------------------------------------------------------------------


def _transmission_planning() -> dict[str, Any]:
    """1-bus system, 24 h, 2 equiprobable scenarios.

    The cheap unit is half unavailable in the evening of scenario 2, so
    the peaker sets the LMP there: the two scenarios price the VAD
    boundary differently.
    """
    load = [60.0 + 40.0 * math.exp(-((h - 19) ** 2) / 6.0) for h in range(24)]
    full = [1.0] * 24
    short = [0.5 if 17 <= h <= 22 else 1.0 for h in range(24)]
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "demand_fail_cost": 1000,
                "scale_objective": 1,
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in range(24)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 24, "active": 1}
            ],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.5},
                {"uid": 2, "probability_factor": 0.5},
            ],
        },
        "system": {
            "name": "tx1",
            "bus_array": [{"uid": 1, "name": "tb"}],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "base",
                    "bus": "tb",
                    "pmin": 0,
                    "pmax": 100,
                    "gcost": 30,
                    "capacity": 100,
                },
                {
                    "uid": 2,
                    "name": "peaker",
                    "bus": "tb",
                    "pmin": 0,
                    "pmax": 100,
                    "gcost": 120,
                    "capacity": 100,
                },
            ],
            "generator_profile_array": [
                {
                    "uid": 1,
                    "name": "base_av",
                    "generator": "base",
                    "profile": [[full], [short]],
                },
            ],  # fmt: skip
            "demand_array": [
                {"uid": 1, "name": "d1", "bus": "tb", "lmax": [load]},
            ],
        },
    }


@e2e("opendss2gtopt-vad-stochastic", needs_gtopt=True)
def case_stochastic_vad_on_two_lmp_scenarios(ctx: CliRun) -> None:
    """gtopt transmission run (2 scenarios) -> RP / EEV / WS of the VAD."""
    tx_dir = ctx.tmp_path / "tx"
    tx_dir.mkdir()
    tx_case = tx_dir / "tx.json"
    tx_case.write_text(json.dumps(_transmission_planning()), encoding="utf-8")
    tx_out = ctx.run_gtopt(tx_case, output_dir=tx_dir / "out")
    assert_solved(tx_out)
    out = ctx.tmp_path / "stochastic"
    res = ctx.run(
        [
            _tiny_vad_case(ctx),
            tx_out,
            "--bus",
            "tb",
            "-o",
            out,
            "--gtopt",
            str(ctx.gtopt_bin),
            "--lp",
        ]
    )
    assert "VSS" in res.stdout
    sto = assert_planning_json(out / "price_k2_stochastic.json")
    assert len(sto["simulation"]["scenario_array"]) == 2
    assert_planning_json(out / "price_k2_mean.json")
    (r,) = json.loads((out / "results.json").read_text(encoding="utf-8"))
    rp, eev, ws = r["rp"]["total"], r["eev"]["total"], r["ws"]
    tol = _REL_TOL * max(1.0, abs(rp))
    # Minimisation: WS <= RP <= EEV, so VSS = EEV - RP and EVPI = RP - WS
    # are both non-negative.
    assert ws <= rp + tol and rp <= eev + tol, r
    assert r["vss"] >= -tol and r["evpi"] >= -tol, r
    assert math.isclose(r["vss"], eev - rp, rel_tol=1e-6, abs_tol=tol)


# ---------------------------------------------------------------------------
# opendss2gtopt-bench-itdep: Munoz-Delgado 2021 integrated T&D benchmark
# ---------------------------------------------------------------------------


@e2e("opendss2gtopt-bench-itdep", needs_gtopt=True)
def case_bench_itdep_synthetic_solve_and_summarize(ctx: CliRun) -> None:
    """Synthetic workbook -> mixed DC/LinDistFlow case -> gtopt -> Table II."""
    # pylint: disable-next=import-outside-toplevel,import-error
    from opendss2gtopt.tests.itdep_fixture import write_workbook

    book = write_workbook(ctx.tmp_path / "data" / "itdep.xlsx")
    out = ctx.tmp_path / "out"
    ctx.run(["-o", out, "--data-file", book, "--dg", "--name", "syn"])
    case = out / "syn.json"
    pl = assert_planning_json(case)
    assert pl["options"]["model_options"]["network_model"] == "lindistflow"
    assert any("replaces" in ln for ln in pl["system"]["line_array"])
    sol = ctx.run_gtopt(case)
    assert_solved(sol)
    res = ctx.run(["-o", out, "--name", "syn", "--summarize", sol])
    assert "vs paper 95.534" in res.stdout
    assert "generation_investment" in res.stdout


# ---------------------------------------------------------------------------
# opendss2gtopt-bench-dep: Jooshaki 2022 multistage DEP validation builder
# ---------------------------------------------------------------------------


@e2e("opendss2gtopt-bench-dep", needs_gtopt=True)
def case_bench_dep_synthetic_solve_and_summarize(ctx: CliRun) -> None:
    """Synthetic DEP workbook -> LinDistFlow expansion -> gtopt -> summary."""
    # pylint: disable-next=import-outside-toplevel,import-error
    from opendss2gtopt.tests.dep_fixture import write_workbook

    book = write_workbook(ctx.tmp_path / "dep.xlsx")
    out = ctx.tmp_path / "out"
    ctx.run([book, "-o", out, "--name", "syn", "--system", "24"])
    case = out / "syn.json"
    pl = assert_planning_json(case)
    assert pl["options"]["model_options"]["network_model"] == "lindistflow"
    sol = ctx.run_gtopt(case)
    assert_solved(sol)
    res = ctx.run([book, "-o", out, "--name", "syn", "--system", "24",
                   "--summarize", sol])  # fmt: skip
    assert "inv + op" in res.stdout and "plan:" in res.stdout


# ---------------------------------------------------------------------------
# opendss2gtopt-bench-tsodso: Moradi-Sepahvand T&D replication builder
# ---------------------------------------------------------------------------


def _bench_archive(ctx: CliRun) -> Path:
    # pylint: disable-next=import-outside-toplevel,import-error
    from opendss2gtopt.tests.bench_fixture import write_archive

    return write_archive(ctx.tmp_path / "data")


@e2e("opendss2gtopt-bench-tsodso", needs_gtopt=True)
def case_bench_reduced_solve_and_summarize(ctx: CliRun) -> None:
    """Synthetic archive -> 3-stage TEP case -> gtopt -> paper-style totals."""
    data = _bench_archive(ctx)
    out = ctx.tmp_path / "out"
    ctx.run(["-o", out, "--data", data])
    case = out / "tsodso_reduced.json"
    pl = assert_planning_json(case)
    assert len(pl["simulation"]["stage_array"]) == 3
    assert any("expcap" in ln for ln in pl["system"]["line_array"])
    sol = ctx.run_gtopt(case)
    assert_solved(sol)
    res = ctx.run(["-o", out, "--data", data, "--summarize", sol])
    summary = json.loads(res.stdout)
    assert summary["objective_musd"] > 0.0
    assert set(summary["plan"]) == {"stage1", "stage2", "stage3"}


@e2e("opendss2gtopt-bench-tsodso", needs_gtopt=True)
def case_bench_coordinated_feeders_solve(ctx: CliRun) -> None:
    """Coordinated T&D split: upstream + 4 priced feeders, each feeder solved.

    The synthetic archive leaves the feeder buses of the 24-bus stand-in
    without existing circuits, so only the priced feeder cases (not the
    upstream) are solved here.
    """
    out = ctx.tmp_path / "co"
    res = ctx.run(["-o", out, "--data", _bench_archive(ctx), "--coordinated"])
    assert "upstream.json" in res.stdout
    assert_planning_json(out / "upstream.json")
    feeders = sorted(out.glob("feeder_*.json"))
    assert [p.name for p in feeders] == [f"feeder_DS{i}.json" for i in range(1, 5)]
    for fd in feeders:
        pl = assert_planning_json(fd)
        assert pl["options"]["model_options"]["network_model"] == "lindistflow"
        assert_solved(ctx.run_gtopt(fd, output_dir=ctx.tmp_path / f"out_{fd.stem}"))


# ---------------------------------------------------------------------------
# opendss2gtopt-atd: synthetic área-típica feeders vs RE CNE 908
# ---------------------------------------------------------------------------


def _atd_data(ctx: CliRun) -> Path:
    """Invented CNE / SEC files + a ``pdftotext`` stand-in on PATH."""
    # pylint: disable-next=import-outside-toplevel,import-error
    from opendss2gtopt.tests import atd_fixture

    paths = atd_fixture.make_data_dir(ctx.tmp_path / "data")
    bindir = ctx.tmp_path / "bin"
    bindir.mkdir()
    shim = bindir / "pdftotext"
    shim.write_text(
        f"#!{sys.executable}\n"
        "import sys\n"
        f"sys.path.insert(0, {str(SCRIPTS_DIR)!r})\n"
        "from opendss2gtopt.tests.atd_fixture import fake_pdf_text\n"
        "sys.stdout.write(fake_pdf_text(sys.argv[2]))\n",
        encoding="utf-8",
    )
    shim.chmod(0o755)
    ctx.env["PATH"] = os.pathsep.join([str(bindir), os.environ.get("PATH", "")])
    return paths["inventory"].parent


@e2e("opendss2gtopt-atd", needs_gtopt=True)
def case_atd_params_and_build(ctx: CliRun) -> None:
    """CNE / SEC files -> ATD parameters -> one synthetic feeder case."""
    data = _atd_data(ctx)
    work = ctx.tmp_path / "w"
    common: list[str | Path] = [
        "--data-dir",
        data,
        "--work-dir",
        work,
        "--atd",
        "1",
        "12",
    ]
    res = ctx.run(["params", *common])
    assert "| 12 |" in res.stdout and "| 1 |" in res.stdout
    params = json.loads((work / "params.json").read_text(encoding="utf-8"))
    assert sorted(int(p["atd"]) for p in params) == [1, 12]
    assert all(p["customers_bt"] > 0 for p in params)
    ctx.run(["build", *common, "--k", "1"])
    case = assert_planning_json(work / "atd12" / "atd12_f1" / "case.json")
    assert case["options"]["model_options"]["network_model"] == "lindistflow"
    assert (work / "atd12" / "atd12_f1" / "feeder.dss").is_file()


@e2e("opendss2gtopt-atd", needs_gtopt=True)
def case_atd_run_one_feeder(ctx: CliRun) -> None:
    """One ATD 12 feeder: LP shortlist -> MIP with gtopt -> comparison."""
    data = _atd_data(ctx)
    work = ctx.tmp_path / "w"
    res = ctx.run(
        [
            "run",
            "--data-dir",
            data,
            "--work-dir",
            work,
            "--atd",
            "12",
            "--k",
            "1",
            "--feeder",
            "1",
            "--no-ac",
            "--no-typical-day",
            "--gtopt",
            str(ctx.gtopt_bin),
            "--solver",
            os.environ.get("GTOPT_SOLVER", "highs"),
            "--threads",
            "1",
        ]
    )
    assert "| 12 |" in res.stdout
    comparison = load_json(work / "comparison.json")
    assert comparison, "empty comparison"

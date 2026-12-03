# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The whole new-unit study: base -> add unit -> SDDP (cold [+ hot]) -> stats.

Layout of a study directory ``W``::

    W/base/out/            base run (unless --base-results is given)
    W/<unit>/case/         derived case (gtopt_shared.derive_case)
    W/<unit>/cold/         SDDP from scratch on the derived case (reference)
    W/<unit>/hot/          SDDP hot-started from the base cuts (on request)
    W/<unit>/report/       unit_study.xlsx, unit_study.md, charts

The cold run is the reference and feeds the statistics.  Base cuts are
not valid lower bounds once a unit is added (the new system's future
cost is lower), so the hot run (``--hot``) is only a comparison: it
loads ``<base>/cuts/sddp_cuts.parquet`` through ``--recover --set
sddp_options.recovery_mode=cuts --set sddp_options.cuts_input_file=...``
(what ``--hot-start`` implies) with the chosen ``cut_recovery_mode``.
"""

from __future__ import annotations

import logging
import os
import shlex
import subprocess
import time
from dataclasses import dataclass, field
from pathlib import Path

import pandas as pd

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.derive_case import UnitSpec, derive_case

from .convergence import RunSummary, read_run
from .economics import Economics, economics_table
from .impact import system_impact
from .report import StudyResult, write_report
from .stats import UnitStats, compute_unit_stats

logger = logging.getLogger(__name__)

CUTS_FILE = Path("cuts") / "sddp_cuts.parquet"


class WorkflowError(RuntimeError):
    """A gtopt run failed or produced no output."""


@dataclass
class RunConfig:
    """How to run gtopt."""

    gtopt: str = "gtopt"
    solver: str | None = None
    extra: list[str] = field(default_factory=list)  #: e.g. ["--set", "k=v"]
    dry_run: bool = False


def gtopt_command(
    cfg: RunConfig,
    case_json: Path,
    out_dir: Path,
    hot_cuts: Path | None = None,
    hot_mode: str = "keep",
) -> list[str]:
    """The gtopt command line of one run."""
    cmd = [cfg.gtopt, str(case_json), "-d", str(out_dir)]
    if cfg.solver:
        cmd += ["--solver", cfg.solver]
    if hot_cuts is not None:
        # `--recover` + recovery_mode=cuts (cut-only recovery) is what
        # `--hot-start` implies; spelled out so binaries that predate the
        # `--hot-start` flag load the cuts too.
        cmd += [
            "--recover",
            "--set",
            "sddp_options.recovery_mode=cuts",
            "--set",
            f"sddp_options.cuts_input_file={hot_cuts}",
            "--set",
            f"sddp_options.cut_recovery_mode={hot_mode}",
        ]
    return cmd + list(cfg.extra)


def run_gtopt(cmd: list[str], out_dir: Path, dry_run: bool = False) -> float:
    """Run one gtopt command (log in ``<out_dir>.log``); wall seconds."""
    out_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir.with_suffix(".log")
    logger.info("running: %s", shlex.join(cmd))
    if dry_run:
        return 0.0
    t0 = time.monotonic()
    with log_path.open("w", encoding="utf-8") as log:
        proc = subprocess.run(  # noqa: S603 - argv list, no shell
            cmd,
            stdout=log,
            stderr=subprocess.STDOUT,
            check=False,
            cwd=out_dir,
            env=os.environ.copy(),
        )
    wall = time.monotonic() - t0
    if proc.returncode != 0:
        raise WorkflowError(
            f"gtopt exited {proc.returncode} (log: {log_path}): {shlex.join(cmd)}"
        )
    return wall


@dataclass
class StudyPaths:
    """Directories of one unit study."""

    root: Path
    unit: str

    @property
    def case(self) -> Path:
        """Derived case directory."""
        return self.root / self.unit / "case"

    @property
    def cold(self) -> Path:
        """Cold-start output directory."""
        return self.root / self.unit / "cold"

    @property
    def hot(self) -> Path:
        """Hot-start output directory."""
        return self.root / self.unit / "hot"

    @property
    def report(self) -> Path:
        """Report directory."""
        return self.root / self.unit / "report"


def run_base(base_json: Path, workdir: Path, cfg: RunConfig) -> tuple[Path, float]:
    """Solve the base case into ``<workdir>/base/out``."""
    out = (workdir / "base" / "out").resolve()
    wall = run_gtopt(gtopt_command(cfg, base_json.resolve(), out), out, cfg.dry_run)
    return out, wall


@dataclass
class StudyOptions:  # pylint: disable=too-many-instance-attributes
    """Options of :func:`run_study`."""

    hot_mode: str = "keep"
    run_cold: bool = True
    run_hot: bool = False
    stats_from: str = "cold"
    tol: float = 1e-3
    economics: Economics = field(default_factory=Economics)


def run_study(  # pylint: disable=too-many-arguments,too-many-positional-arguments,too-many-locals
    base_json: Path,
    base_out: Path,
    spec: UnitSpec,
    workdir: Path,
    cfg: RunConfig,
    opts: StudyOptions,
    base_wall: float | None = None,
) -> dict[str, Path]:
    """Derive, solve (cold / hot) and report one unit against a solved base."""
    if not (opts.run_hot if opts.stats_from == "hot" else opts.run_cold):
        raise WorkflowError(
            f"statistics from the {opts.stats_from} run, but that run is off"
        )
    spec.name = spec.name or spec.default_name()
    name = spec.name
    paths = StudyPaths(workdir.resolve(), name)
    info = derive_case(base_json, spec, paths.case)
    runs: list[RunSummary] = []
    base_run = read_run(base_out, "base", opts.tol)
    base_run.wall_s = base_wall
    runs.append(base_run)
    walls: dict[str, float] = {}
    if opts.run_cold:
        cmd = gtopt_command(cfg, info.json_path, paths.cold)
        walls["cold"] = run_gtopt(cmd, paths.cold, cfg.dry_run)
    if opts.run_hot:
        logger.warning(
            "%s: hot start from the base cuts adds capacity to the system the "
            "cuts were built for; they overestimate its future cost (LB > UB, "
            "prices biased up).  The hot run is a comparison only; the cold "
            "run is the reference (docs/methods/sddp.md, hot-start cut "
            "validity).",
            name,
        )
        cuts = (base_out / CUTS_FILE).resolve()
        if not cuts.is_file() and not cfg.dry_run:
            raise WorkflowError(f"base cuts not found: {cuts}")
        cmd = gtopt_command(cfg, info.json_path, paths.hot, cuts, opts.hot_mode)
        walls["hot"] = run_gtopt(cmd, paths.hot, cfg.dry_run)
    for label in ("cold", "hot"):
        if label in walls:
            run = read_run(getattr(paths, label), label, opts.tol)
            run.wall_s = walls[label]
            runs.append(run)
    if cfg.dry_run:
        return {"case": info.json_path}
    stats_dir = paths.hot if opts.stats_from == "hot" else paths.cold
    others = {
        label: getattr(paths, label)
        for label in walls
        if getattr(paths, label) != stats_dir
    }
    return report_study(
        info.json_path, base_out, stats_dir, name, runs, opts, paths.report, others
    )


#: Whole-horizon mean metrics compared across runs of the same case.
COMPARE_COLS = (
    "generation_gwh",
    "capacity_factor",
    "bus_avg_lmp",
    "capture_price",
    "revenue",
    "revenue_disc",
    "margin",
)


def policy_comparison(stats: dict[str, UnitStats]) -> pd.DataFrame:
    """Mean whole-horizon metrics of the unit under each run's policy.

    The deltas are relative to the LAST run of ``stats``.
    """
    rows = []
    for label, st in stats.items():
        mean = st.total[st.total["statistic"] == "mean"].iloc[0]
        rows.append({"run": label, **{c: mean.get(c) for c in COMPARE_COLS}})
    out = pd.DataFrame(rows)
    ref = out.iloc[-1]
    for c in ("revenue", "capture_price", "generation_gwh"):
        base = ref[c]
        out[f"{c}_vs_{ref['run']}_pct"] = (
            100.0 * (out[c] - base) / base if base else float("nan")
        )
    return out


def report_study(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    case_json: Path,
    base_out: Path | None,
    run_out: Path,
    unit_name: str,
    runs: list[RunSummary],
    opts: StudyOptions,
    report_dir: Path,
    extra_runs: dict[str, Path] | None = None,
) -> dict[str, Path]:
    """Statistics + economics + system impact of a solved unit run.

    ``extra_runs`` (label -> output dir) are other runs of the same case
    (e.g. the cold start next to the hot start): their unit statistics are
    compared with ``run_out``'s in the ``policy_comparison`` table.
    """
    case = GtoptCase.load(case_json)
    stats = compute_unit_stats(case, run_out, unit_name)
    econ = opts.economics
    spec_path = case_json.parent / "unit_spec.json"
    spec: dict[str, object] = {}
    if spec_path.is_file():
        from gtopt_shared.derive_case import (  # pylint: disable=import-outside-toplevel
            read_spec,
        )

        raw = read_spec(case_json.parent)
        unit = raw.get("unit", {}) or {}
        econ = Economics(
            capex=float(unit.get("capex", econ.capex) or 0.0),
            energy_capex=float(unit.get("energy_capex", econ.energy_capex) or 0.0),
            fixed_om=float(unit.get("fixed_om", econ.fixed_om) or 0.0),
            life=float(unit.get("life", econ.life) or econ.life),
            wacc=float(unit.get("wacc", econ.wacc) or econ.wacc),
        )
        spec = {k: v for k, v in raw.items() if k != "unit"} | dict(unit)
    impact = None
    notes = [
        "Statistics from the run in " + run_out.name,
        "Economics: horizon years use their own margin; later years of the "
        "economic life repeat the mean annualised margin.",
    ]
    by_label = {r.label: r for r in runs}
    if base_out is not None and (base_out / "planning.json").is_file():
        new_runs = [r for r in runs if r.label != "base"] or [
            read_run(run_out, run_out.name)
        ]
        impact = system_impact(
            case,
            base_out,
            run_out,
            stats.unit.bus_uid,
            by_label.get("base") or read_run(base_out, "base"),
            new_runs,
        )
    for r in runs:
        if r.negative_gap:
            notes.append(
                f"{r.label}: LB > UB at some iteration (negative gap, min "
                f"{r.min_gap:.3g}): loaded cuts overestimate this system's "
                "future cost (see docs/methods/sddp.md, hot-start cut validity)."
            )
    compare = None
    if extra_runs:
        others = {
            label: compute_unit_stats(case, path, unit_name)
            for label, path in (extra_runs or {}).items()
        }
        compare = policy_comparison({run_out.name: stats, **others})
    result = StudyResult(
        compare=compare,
        stats=stats,
        economics=economics_table(stats, econ),
        runs=runs,
        impact=impact,
        spec=spec,
        notes=notes,
    )
    return write_report(result, report_dir)

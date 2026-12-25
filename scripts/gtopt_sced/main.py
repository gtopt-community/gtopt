# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI: ``gtopt_sced sced ...`` (rolling SCED) and ``gtopt_sced agc ...``."""

from __future__ import annotations

import argparse
import csv
import logging
import subprocess
from collections import defaultdict
from collections.abc import Sequence
from pathlib import Path

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.check_options import parse_args_checked

from gtopt_sced import agc as agc_mod
from gtopt_sced import sced as sced_mod
from gtopt_sced.snapshot import SnapshotStream
from gtopt_sced.timegrid import VALID_MINUTES

logger = logging.getLogger(__name__)


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(
        prog="gtopt_sced",
        description="Sub-hourly re-dispatch (1..60 min) around a solved gtopt case.",
    )
    p.add_argument("-v", "--verbose", action="store_true", help="verbose logs")
    sub = p.add_subparsers(dest="command", required=True)

    s = sub.add_parser("sced", help="rolling look-ahead SCED")
    s.add_argument("case", type=Path, help="upstream planning JSON")
    s.add_argument(
        "--upstream-out",
        type=Path,
        required=True,
        help="output directory of the solved upstream case",
    )
    s.add_argument(
        "--solve-upstream",
        action="store_true",
        help="solve the upstream case into --upstream-out first",
    )
    s.add_argument(
        "--interval-minutes",
        type=int,
        default=5,
        choices=VALID_MINUTES,
        help="interval length [min], a divisor of 60 (default 5)",
    )
    s.add_argument("--horizon", type=int, default=12, help="intervals per window")
    s.add_argument("--binding", type=int, default=1, help="binding intervals")
    s.add_argument(
        "--far-minutes",
        type=int,
        choices=VALID_MINUTES,
        help="coarse look-ahead interval [min] after the near horizon",
    )
    s.add_argument(
        "--far-count", type=int, default=0, help="coarse look-ahead intervals"
    )
    s.add_argument(
        "--start-minute",
        type=float,
        default=0.0,
        help="start of the first window [min] (default: %(default)s)",
    )
    s.add_argument("--steps", type=int, default=1, help="windows to roll")
    s.add_argument(
        "--resample",
        choices=("step", "linear"),
        default="step",
        help="forecast resampling to the interval grid (default: %(default)s)",
    )
    s.add_argument(
        "--storage-coupling",
        choices=sced_mod.COUPLINGS,
        default="value",
        help="window-end storage coupling (default: %(default)s)",
    )
    s.add_argument(
        "--forecast-correction",
        choices=sced_mod.CORRECTIONS,
        default="none",
        help="bias the look-ahead by the measured error (default: %(default)s)",
    )
    s.add_argument(
        "--scenario-index",
        type=int,
        default=0,
        help="upstream scenario to follow (default: %(default)s)",
    )
    s.add_argument("--ramps", type=Path, help="CSV name,ramp_up,ramp_down")
    s.add_argument(
        "--ramp-unit",
        choices=("mw_per_min", "mw_per_h"),
        default="mw_per_min",
        help="unit of --ramps (default: %(default)s)",
    )
    s.add_argument("--snapshots", type=Path, help="recorded measurement stream (CSV)")
    s.add_argument(
        "--warm-basis",
        action="store_true",
        help="warm-start each window from the previous basis (dual simplex)",
    )
    s.add_argument(
        "--recommit",
        choices=sced_mod.RECOMMIT,
        default="off",
        help="commitment of the window: off = fixed to the upstream schedule "
        "(LP SCED); fast = units with min up/down <= --fast-start-hours are "
        "re-committed (MIP); all = every unit (default off)",
    )
    s.add_argument(
        "--fast-start-hours",
        type=float,
        default=1.0,
        help="min up/down limit of a fast-start unit (default 1)",
    )
    s.add_argument(
        "--recommit-on-shortfall",
        nargs="?",
        const=1.0e-3,
        type=float,
        default=None,
        metavar="MW",
        help="tiered scheme: LP SCED, re-solved as a fast-start MIP only when "
        "a window leaves more than MW unserved in its binding intervals or "
        "fails (default MW 1e-3)",
    )
    s.add_argument("--work-dir", type=Path, help="step cases (default <out>/steps)")
    s.add_argument("--out", type=Path, required=True, help="result directory")
    s.add_argument("--gtopt", help="gtopt binary (default: discovered)")
    s.add_argument("--solver", help="LP solver plugin passed to gtopt")
    s.add_argument(
        "--set",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="extra gtopt --set for every window",
    )

    a = sub.add_parser("agc", help="1-min optimal AGC on SCED base points")
    a.add_argument("--sced-out", type=Path, required=True, help="sced result dir")
    a.add_argument("--units", type=Path, required=True, help="regulating units CSV")
    a.add_argument("--snapshots", type=Path, required=True, help="stream with ace rows")
    a.add_argument(
        "--mode",
        choices=agc_mod.MODES,
        default="economic",
        help="allocation by price order or by participation factor pf (default: %(default)s)",
    )
    a.add_argument(
        "--profile",
        choices=("ramp", "step"),
        default="ramp",
        help="base-point profile between SCED intervals (default: %(default)s)",
    )
    a.add_argument("--minutes", type=float, default=1.0, help="AGC step [min]")
    a.add_argument("--out", type=Path, required=True, help="setpoints CSV")
    return p


def _sced(args: argparse.Namespace) -> int:
    exe = args.gtopt or find_gtopt_binary()
    if not exe:
        logger.error("gtopt binary not found (set GTOPT_BIN or --gtopt)")
        return 1
    extra: list[str] = []
    if args.solver:
        extra += ["--solver", args.solver]
    for kv in args.set:
        extra += ["--set", kv]
    if args.solve_upstream:
        args.upstream_out.mkdir(parents=True, exist_ok=True)
        cmd = [
            exe,
            str(args.case),
            "-d",
            str(args.upstream_out),
            "--set",
            "output_format=csv",
            "--set",
            "output_compression=uncompressed",
            *extra,
        ]
        subprocess.run(cmd, check=True, capture_output=True)  # noqa: S603
    case = GtoptCase.load(args.case)
    up = sced_mod.Upstream(case, args.upstream_out, args.scenario_index)
    ramps = sced_mod.read_ramps(args.ramps, args.ramp_unit) if args.ramps else {}
    cfg = sced_mod.ScedConfig(
        interval_minutes=args.interval_minutes,
        horizon=args.horizon,
        binding=args.binding,
        far_minutes=args.far_minutes,
        far_count=args.far_count,
        start_minute=args.start_minute,
        steps=args.steps,
        resample_mode=args.resample,
        storage_coupling=args.storage_coupling,
        forecast_correction=args.forecast_correction,
        scenario_index=args.scenario_index,
        ramps=ramps,
        extra_args=extra,
        warm_basis=args.warm_basis,
        recommit=args.recommit,
        fast_start_hours=args.fast_start_hours,
        recommit_on_shortfall=args.recommit_on_shortfall is not None,
        shortfall_mw=(
            args.recommit_on_shortfall
            if args.recommit_on_shortfall is not None
            else 1.0e-3
        ),
    )
    adapter = SnapshotStream(args.snapshots) if args.snapshots else None
    work = args.work_dir or args.out / "steps"
    tables = sced_mod.run(up, cfg, work, exe, adapter)
    sced_mod.write_tables(tables, args.out)
    n_fb = sum(r["fallback"] for r in tables["intervals"])
    print(
        f"{len(tables['intervals'])} binding intervals of "
        f"{args.interval_minutes} min, {n_fb} fallback -> {args.out}"
    )
    return 0 if n_fb == 0 else 3


def _read_csv(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


def _agc(args: argparse.Namespace) -> int:
    units = agc_mod.read_units(args.units)
    base: dict[str, tuple[list[float], list[float]]] = defaultdict(lambda: ([], []))
    for row in _read_csv(args.sced_out / "dispatch.csv"):
        starts, vals = base[row["generator"]]
        starts.append(float(row["minute"]))
        vals.append(float(row["mw"]))
    by_min: dict[float, list[float]] = defaultdict(list)
    for row in _read_csv(args.sced_out / "lmp.csv"):
        by_min[float(row["minute"])].append(float(row["lmp"]))
    mins = sorted(by_min)
    sys_price = [sum(by_min[m]) / len(by_min[m]) for m in mins]
    prices = {u.name: (mins, sys_price) for u in units}
    missing = [u.name for u in units if u.name not in base]
    if missing:
        logger.error("units not in the SCED dispatch: %s", ", ".join(missing))
        return 1
    replay = SnapshotStream(args.snapshots)
    needs = [(s.minute, -s.total_ace()) for s in replay.snapshots() if s.ace]
    if not needs:
        logger.error("%s: no ace rows", args.snapshots)
        return 1
    t0 = needs[0][0]
    for u in units:
        starts, vals = base[u.name]
        u.current = agc_mod.base_point(t0, starts, vals, args.profile)
    rows = agc_mod.run_series(
        units,
        dict(base),
        prices,
        needs,
        minutes=args.minutes,
        mode=args.mode,
        profile=args.profile,
    )
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    print(f"{len(needs)} AGC steps ({args.mode}) -> {args.out}")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(name)s: %(message)s",
    )
    try:
        return _sced(args) if args.command == "sced" else _agc(args)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        logger.error("%s", exc)
        return 1

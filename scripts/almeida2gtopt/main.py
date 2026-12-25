# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``almeida2gtopt SYSTEM.txt [-i inflows.txt] -o case.json``.

Example (dataset unpacked in ``DIR``)::

    almeida2gtopt DIR/SSE2.txt -o bra_hydro_sse2/bra_hydro_sse2.json

The inflow file defaults to ``inflows_<SYSTEM>.txt`` next to the system
file (``SSE2`` reads ``inflows_SS2.txt``, the published name).
"""

from __future__ import annotations

import argparse
import json
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_shared.arg_types import finite_float, int_at_least
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_legacy_profile_argument,
    add_spill_om_cost_argument,
    apply_legacy_profile,
)
from gtopt_shared.json_planning import write_planning

from . import DATASET_DOI, __version__
from .convert import (
    FINAL_VOLUMES,
    FIRST_STAGE_INFLOWS,
    HEAD_MODELS,
    INFLOW_KINDS,
    METHODS,
    NEGATIVE_INFLOWS,
    PHASE_MODES,
    PRODUCTION_FACTOR_MODES,
    TAILRACE_FLOWS,
    ConvertOptions,
    convert,
)
from .reader import QMAX_UNITS, AlmeidaFormatError, read_inflows, read_system

logger = logging.getLogger("almeida2gtopt")

#: Published inflow-file names that differ from the system-file name.
INFLOW_ALIASES = {"SSE2": "SS2"}

#: ``--legacy-profile almeida``: the structure of Cicconet & Almeida (2019).
LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "almeida": (
        LegacyToggle(
            dest="phases",
            value="two-stage",
            note="two-stage stochastic problem of the paper (month 1 here-and-now, "
            "months 2-12 one recourse phase per historical year)",
            flags=("--phases",),
        ),
    ),
}


def default_inflow_file(system_file: Path) -> Path:
    """``inflows_<SYSTEM>.txt`` next to *system_file* (published aliases)."""
    stem = system_file.stem
    for candidate in (INFLOW_ALIASES.get(stem, stem), stem):
        path = system_file.with_name(f"inflows_{candidate}.txt")
        if path.exists():
            return path
    return system_file.with_name(f"inflows_{INFLOW_ALIASES.get(stem, stem)}.txt")


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    ap = argparse.ArgumentParser(
        prog="almeida2gtopt",
        description=(
            "Brazilian hydro test systems of IEEE DataPort "
            f"{DATASET_DOI} (K. Almeida, UFSC, CC BY 4.0) -> monthly "
            "stochastic hydrothermal gtopt case (12 stages, one scene per "
            "historical year, SDDP apertures)"
        ),
    )
    ap.add_argument("system_file", type=Path, help="system file (SSE2.txt, ...)")
    ap.add_argument(
        "-i", "--inflows", type=Path, default=None,
        help="inflow file (default: inflows_<SYSTEM>.txt next to the system file)",
    )  # fmt: skip
    ap.add_argument("-o", "--output", type=Path, required=True, help="planning JSON")
    ap.add_argument("--name", default=None, help="system name (default: file stem)")
    ap.add_argument(
        "--summary", type=Path, default=None,
        help="also write a JSON summary (mapping, head, notes) to this path",
    )  # fmt: skip
    ap.add_argument(
        "--phases", choices=PHASE_MODES[:2], default="monthly",
        help="SDDP phases: one per month (default; stagewise-independent "
        "apertures) or two-stage (month 1, then months 2-12 as one phase); "
        "--method monolithic always writes one phase (single)",
    )  # fmt: skip
    ap.add_argument(
        "--head-model", choices=HEAD_MODELS, default="volume",
        help="volume (default): production factor follows the forebay "
        "level through a ReservoirProductionFactor; fixed: constant at v0",
    )  # fmt: skip
    ap.add_argument(
        "--tailrace-flow", choices=TAILRACE_FLOWS, default="mean",
        help="outflow at which the afterbay level cq0 + cq1 (q + u) is "
        "evaluated: mean natural flow at the plant (default), zero or q_max",
    )  # fmt: skip
    ap.add_argument(
        "--inflow-kind", choices=INFLOW_KINDS, default="natural",
        help="natural (default, ONS natural flows: incremental = natural - "
        "natural of the plants directly upstream; negatives: see --negative-inflow) or "
        "incremental (columns used as they are)",
    )  # fmt: skip
    ap.add_argument(
        "--negative-inflow", choices=NEGATIVE_INFLOWS, default="conserve",
        help="negative incremental inflows: conserve (default: set to 0 and "
        "rescale the positive months of the hydrological year to keep its "
        "volume), clip (set to 0, adds water) or keep (forced withdrawal)",
    )  # fmt: skip
    ap.add_argument(
        "--first-stage-inflow", choices=FIRST_STAGE_INFLOWS, default="mean",
        help="month-1 inflow: mean over the years (default; deterministic "
        "first stage) or each scenario's own value",
    )  # fmt: skip
    ap.add_argument(
        "--final-volume", choices=FINAL_VOLUMES, default="free",
        help="end-of-year volume: free (default, >= vol_min) or initial (>= v0)",
    )  # fmt: skip
    ap.add_argument(
        "--start-month", type=int_at_least(1), default=5,
        help="calendar month of stage 1 (default 5 = May, the start of the "
        "published series and of the Brazilian dry season)",
    )  # fmt: skip
    ap.add_argument(
        "--thermal-segments", type=int_at_least(1), default=8,
        help="secant segments of the quadratic thermal cost (default 8)",
    )  # fmt: skip
    ap.add_argument(
        "--max-scenarios", type=int_at_least(1), default=None,
        help="keep only the first N historical years",
    )  # fmt: skip
    ap.add_argument(
        "--method", choices=METHODS, default="sddp",
        help="solution method written to the case; monolithic always writes "
        "one phase (default: %(default)s)",
    )  # fmt: skip
    ap.add_argument(
        "--production-factor-mode", choices=PRODUCTION_FACTOR_MODES, default=None,
        help="model_options.production_factor_mode (default: gtopt's)",
    )  # fmt: skip
    ap.add_argument(
        "--qmax-unit", choices=QMAX_UNITS, default="auto",
        help="unit of the q_max column (default auto: m3/s or hm3/h, "
        "whichever matches the generation capacity)",
    )  # fmt: skip
    ap.add_argument(
        "--scale-objective", type=finite_float(0.0, exclusive_minimum=True),
        default=1000.0,
        help="objective scaling (default: %(default)s)",
    )  # fmt: skip
    ap.add_argument(
        "--demand-fail-cost", type=finite_float(minimum=0.0), default=1000.0,
        help="unserved-load penalty [$/MWh] (default: %(default)s)",
    )  # fmt: skip
    ap.add_argument(
        "--sddp-max-iterations", type=int_at_least(1), default=100,
        help="sddp_options.max_iterations (default: %(default)s)",
    )  # fmt: skip
    ap.add_argument(
        "--sddp-convergence-tol", type=finite_float(0.0, exclusive_minimum=True),
        default=1e-4,
        help="sddp_options.convergence_tol (default: %(default)s)",
    )  # fmt: skip
    ap.add_argument(
        "--output-format", choices=("csv", "parquet"), default="csv",
        help="gtopt solution output format (default: %(default)s)",
    )  # fmt: skip
    add_spill_om_cost_argument(ap, default=0.001)
    add_legacy_profile_argument(
        ap, profiles=LEGACY_PROFILES, alias=None, alias_dest=None
    )
    ap.add_argument(
        "-v", "--verbose", action="store_true",
        help="log INFO messages (default: warnings only)",
    )  # fmt: skip
    ap.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    return ap


def _convert_options(args: argparse.Namespace) -> ConvertOptions:
    """The conversion options of the parsed (and resolved) *args*."""
    return ConvertOptions(
        phases=args.phases,
        head_model=args.head_model,
        tailrace_flow=args.tailrace_flow,
        inflow_kind=args.inflow_kind,
        negative_inflow=args.negative_inflow,
        first_stage_inflow=args.first_stage_inflow,
        final_volume=args.final_volume,
        start_month=args.start_month,
        thermal_segments=args.thermal_segments,
        max_scenarios=args.max_scenarios,
        method=args.method,
        production_factor_mode=args.production_factor_mode,
        scale_objective=args.scale_objective,
        demand_fail_cost=args.demand_fail_cost,
        sddp_max_iterations=args.sddp_max_iterations,
        sddp_convergence_tol=args.sddp_convergence_tol,
        output_format=args.output_format,
        spill_om_cost=args.spill_om_cost,
        name=args.name,
    )


def _validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the checks :func:`convert` runs, no file read."""
    try:
        _convert_options(args).validate()
    except ValueError as exc:
        return f"--{str(exc).split()[0].replace('_', '-')}: {exc}"
    return None


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    parser = build_parser()
    cli_argv = list(sys.argv[1:] if argv is None else argv)
    toggles: list[str] = []

    def resolve(a: argparse.Namespace) -> None:
        toggles[:] = apply_legacy_profile(
            a, LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=cli_argv
        )

    # the --legacy-profile toggles resolve before --check-options prints
    args = parse_args_checked(parser, argv, resolve=resolve, validate=_validate)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s: %(message)s",
    )
    inflow_file = args.inflows or default_inflow_file(args.system_file)
    try:
        system = read_system(args.system_file, qmax_unit=args.qmax_unit, name=args.name)
        history = read_inflows(inflow_file)
        result = convert(system, history, _convert_options(args))
    except (OSError, AlmeidaFormatError, ValueError) as exc:
        logger.error("%s", exc)
        return 2
    write_planning(result.planning, args.output, credential=False)
    if args.summary is not None:
        summary = dict(result.summary)
        summary["legacy_profile"] = args.legacy_profile
        summary["legacy_toggles"] = toggles
        summary["inflow_file"] = inflow_file.name
        args.summary.parent.mkdir(parents=True, exist_ok=True)
        with args.summary.open("w", encoding="utf-8") as fh:
            json.dump(summary, fh, indent=2)
            fh.write("\n")
    print(
        f"{result.planning['system']['name']}: {len(system.plants)} plants, "
        f"{result.summary['scenarios']} scenarios -> {args.output}"
    )
    return 0

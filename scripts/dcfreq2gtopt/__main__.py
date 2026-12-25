# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the islanded AI data-center microgrid frequency-reserve converter.

Usage::

    dcfreq2gtopt DataPort_Deliverable_Frequency_Reserve_AI_DC_Microgrids.zip \
        --site Abilene --week-start 2025-08-04 --day-idx 2 -o out/
    dcfreq2gtopt extracted_dir/ --site Calgary --profile nominal -o out/
"""

from __future__ import annotations

import argparse
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_shared import case_credential
from gtopt_shared.arg_types import finite_float, int_at_least
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import add_scale_objective_argument

from dcfreq2gtopt._case import CaseOptions, build_case, write_case
from dcfreq2gtopt._reader import DatasetError, read_dataset
from dcfreq2gtopt._freq import F0_HZ, PROFILES

logger = logging.getLogger("dcfreq2gtopt")


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``dcfreq2gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="dcfreq2gtopt",
        description=(
            "Convert the islanded AI data-center microgrid dataset (IEEE "
            "DataPort 10.21227/sfpe-q376; Taha & Mohamed 2026) into a gtopt "
            "frequency-constrained UC + N-1 energy + FFR + inertia case."
        ),
    )
    p.add_argument(
        "input", type=Path, help="DataPort .zip archive or extracted directory"
    )
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument(
        "--name",
        default="dc_freq_reserve_campus",
        help="case name (default: %(default)s)",
    )
    p.add_argument(
        "--site",
        default="Abilene",
        help="ERA5 site: Abilene (Texas, US) or Calgary (Alberta, CA)",
    )
    p.add_argument(
        "--week-start",
        default=None,
        help="UTC week start YYYY-MM-DD (default: first available week of the site)",
    )
    p.add_argument(
        "--day-idx",
        type=int_at_least(0),
        default=0,
        help="0-based day within the week (default: %(default)s)",
    )
    p.add_argument(
        "--hours",
        type=int_at_least(1),
        default=24,
        help="scheduling hours from that day (default: %(default)s)",
    )
    p.add_argument(
        "--profile",
        choices=tuple(sorted(PROFILES)),
        default="conservative",
        help="electromechanical profile (default: %(default)s)",
    )
    p.add_argument(
        "--gpu-session",
        type=int_at_least(0),
        default=1,
        help=(
            "measured 8-GPU telemetry session 1..32, or 0 for the "
            "all-session mean (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--no-frequency-reserve",
        action="store_true",
        help=(
            "omit the swing-equation fast-frequency-response ReserveZone "
            "(keep N-1 energy only)"
        ),
    )
    p.add_argument(
        "--f-min-hz",
        type=finite_float(0.0, exclusive_minimum=True),
        default=59.35,
        help="post-trip frequency nadir floor [Hz] (default: %(default)s)",
    )
    p.add_argument(
        "--relay-margin-mw",
        type=finite_float(minimum=0.0),
        default=1.5,
        help=(
            "FFR margin [MW] above the algebraic swing screen for "
            "filtered-relay pickup (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--losses",
        choices=("tangent", "piecewise", "none"),
        default="tangent",
        help="13.8-kV feeder loss model (default: %(default)s)",
    )
    p.add_argument(
        "--contingency-mode",
        choices=("off", "report", "preventive"),
        default="off",
        help="gtopt LODF branch-outage screening (default: %(default)s)",
    )
    p.add_argument(
        "--demand-fail-cost",
        type=finite_float(minimum=0.0),
        default=5000.0,
        help="critical-load VOLL and reserve-shortage penalty [$/MWh] (default: %(default)s)",
    )
    add_scale_objective_argument(p)
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


#: Hours of one ERA5 week of the dataset.
WEEK_HOURS = 168
#: Measured 8-GPU telemetry sessions of the dataset (1..32; 0 = mean).
GPU_SESSIONS = 32


def validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the option checks of :func:`build_case` that
    need no dataset (types already rejected NaN / inf and negatives)."""
    if args.hours > WEEK_HOURS:
        return f"--hours must be in 1..{WEEK_HOURS}, got {args.hours}"
    if args.day_idx * 24 + args.hours > WEEK_HOURS:
        return (
            f"--day-idx {args.day_idx} + --hours {args.hours} run past the "
            f"{WEEK_HOURS}-hour week"
        )
    if args.gpu_session > GPU_SESSIONS:
        return f"--gpu-session must be in 0..{GPU_SESSIONS}, got {args.gpu_session}"
    if not args.f_min_hz < F0_HZ:
        return f"--f-min-hz must lie in (0, {F0_HZ}), got {args.f_min_hz}"
    return None


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv, validate=validate)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    case_credential.configure(args)
    try:
        data = read_dataset(args.input)
        opts = CaseOptions(
            name=args.name,
            site=args.site,
            week_start=args.week_start,
            day_idx=args.day_idx,
            hours=args.hours,
            profile=args.profile,
            gpu_session=None if args.gpu_session == 0 else args.gpu_session,
            frequency_reserve=not args.no_frequency_reserve,
            f_min_hz=args.f_min_hz,
            relay_margin_mw=args.relay_margin_mw,
            losses=args.losses,
            contingency_mode=args.contingency_mode,
            demand_fail_cost=args.demand_fail_cost,
            scale_objective=args.scale_objective,
        )
        case = build_case(data, opts)
    except (DatasetError, ValueError, OSError) as exc:
        logger.error("%s", exc)
        return 2
    print(write_case(case, args.output_dir, credential=args.case_credential))
    return 0


if __name__ == "__main__":
    sys.exit(main())

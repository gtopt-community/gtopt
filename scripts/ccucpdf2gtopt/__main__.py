# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the CCUC PDF system-data tables → gtopt converter.

Usage::

    ccucpdf2gtopt 118_based_case_data.pdf -o cases/ccuc_losses_ieee118/
    ccucpdf2gtopt RTS_based_case_data.pdf -o cases/ccuc_losses_rts/
    ccucpdf2gtopt RTS_based_case_data.pdf --losses tangent --loss-segments 8 -o out/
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
from gtopt_shared.cli_flags import (
    add_demand_fail_cost_argument,
    add_scale_objective_argument,
)

from ccucpdf2gtopt._case import CaseOptions, build_case, write_case
from ccucpdf2gtopt._reader import DatasetError, read_pdf

logger = logging.getLogger("ccucpdf2gtopt")


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``ccucpdf2gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="ccucpdf2gtopt",
        description=(
            "Convert the CCUC system-data PDF tables (IEEE DataPort "
            "10.21227/1pp0-9032: IEEE 118-bus or RTS 24-bus) into a gtopt "
            "24-hour unit-commitment + N-1 reserve + PWL line-loss case."
        ),
    )
    p.add_argument(
        "input", type=Path, help="118_based_case_data.pdf or RTS_based_case_data.pdf"
    )
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument(
        "--name",
        default=None,
        help="case name (default: ccuc_losses_ieee118 or ccuc_losses_rts)",
    )
    p.add_argument(
        "--hours",
        type=int_at_least(1),
        default=24,
        metavar="T",
        help="scheduling hours from the 24-hour profiles (default: %(default)s)",
    )
    p.add_argument(
        "--losses",
        choices=("piecewise", "tangent", "none"),
        default="piecewise",
        help=(
            "line-loss model: 'piecewise' (LP secants, exact filling only "
            "with positive prices) or 'tangent' (tangent_signed_flow LP) "
            "or 'none' (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--loss-segments",
        type=int_at_least(1),
        default=4,
        metavar="K",
        help="number of PWL loss segments (default: %(default)s)",
    )
    p.add_argument(
        "--no-reserve",
        action="store_true",
        help="omit the N-1 generator ReserveZone and ReserveProvisions",
    )
    p.add_argument(
        "--reserve-pct",
        type=finite_float(minimum=0.0),
        default=0.0,
        metavar="PCT",
        help="additional up/down reserve floor as %% of hourly load (default: %(default)s)",
    )
    p.add_argument(
        "--contingency-mode",
        choices=("off", "report", "preventive"),
        default="off",
        help="gtopt LODF N-1 line-outage screening (default: %(default)s)",
    )
    p.add_argument(
        "--relax-uc",
        action="store_true",
        help="relax unit-commitment binaries to [0,1] (LP relaxation)",
    )
    add_demand_fail_cost_argument(p, default=1000.0)
    add_scale_objective_argument(p)
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


#: Hours of the CCUC 24-hour load and wind profiles.
PROFILE_HOURS = 24


def validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the option checks of :func:`build_case` that
    need no PDF (types already rejected NaN / inf and values below 1 / 0)."""
    if args.hours > PROFILE_HOURS:
        return f"--hours must be in 1..{PROFILE_HOURS}, got {args.hours}"
    return None


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv, validate=validate)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    case_credential.configure(args)
    try:
        data = read_pdf(args.input)
        opts = CaseOptions(
            name=args.name or f"ccuc_losses_{data.system}",
            hours=args.hours,
            losses=args.losses,
            loss_segments=args.loss_segments,
            reserve=not args.no_reserve,
            reserve_pct=args.reserve_pct,
            contingency_mode=args.contingency_mode,
            relax_uc=args.relax_uc,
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

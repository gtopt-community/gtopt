# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the 300-bus energy + reserve pricing dataset → gtopt converter.

Usage::

    sc3002gtopt 300_case_results.xlsx --reference -o out/
    sc3002gtopt 300_case_results.xlsx --matpower case300.m --no-reserve -o out/
"""

from __future__ import annotations

import argparse
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_shared import case_credential
from gtopt_shared.arg_types import finite_float
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import add_scale_objective_argument

from sc3002gtopt._case import CaseOptions, build_case, write_case, write_reference
from sc3002gtopt._reader import DatasetError, read_workbook
from sc3002gtopt._source import DataUnavailableError, fetch_case300

logger = logging.getLogger("sc3002gtopt")


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``sc3002gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="sc3002gtopt",
        description=(
            "Convert the 300-bus security-constrained energy + reserve "
            "pricing dataset (IEEE DataPort 10.21227/fcqy-6y53; Ribeiro et "
            "al. 2025) + MATPOWER case300 reactances into a gtopt case."
        ),
    )
    p.add_argument("input", type=Path, help="300_case_results.xlsx workbook")
    p.add_argument(
        "--matpower",
        type=Path,
        default=None,
        help="MATPOWER case300.m (default: cached / pinned MATPOWER 8.1 download)",
    )
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument("--name", default=None, help="case name (default: fcqy300_reserve)")
    p.add_argument(
        "--no-reserve",
        action="store_true",
        help="omit the N-1 generator ReserveZone and ReserveProvisions (plain DC-OPF)",
    )
    p.add_argument(
        "--contingency-mode",
        choices=("off", "report", "preventive", "corrective"),
        default="off",
        help=(
            "gtopt contingency screening / corrective redispatch (default: "
            "%(default)s; corrective uses DC angle copies and supports the "
            "series-compensated branch 1201→120 with X < 0)"
        ),
    )
    p.add_argument(
        "--contingency-auto",
        choices=("none", "lines", "generators", "all"),
        default="none",
        help="automatic N-1 list in addition to contingency_array (default: %(default)s)",
    )
    p.add_argument(
        "--contingency-minutes",
        type=finite_float(minimum=0.0),
        default=0.0,
        help=(
            "corrective redispatch window [min] (default: %(default)s = reserve-only; "
            "15 = NTSyCS Art. 5-30 immediate STE + ramp-capped recourse, requires X > 0)"
        ),
    )
    p.add_argument(
        "--reference",
        action="store_true",
        help="also write <name>_reference.csv with the workbook's published results",
    )
    add_scale_objective_argument(p)
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    case_credential.configure(args)
    try:
        data = read_workbook(args.input)
        mpc = Path(args.matpower) if args.matpower else fetch_case300()
        if not mpc.is_file():
            raise DatasetError(f"MATPOWER file not found: {mpc}")
        opts = CaseOptions(
            name=args.name or "fcqy300_reserve",
            reserve=not args.no_reserve,
            contingency_mode=args.contingency_mode,
            contingency_auto=args.contingency_auto,
            contingency_minutes=args.contingency_minutes,
            scale_objective=args.scale_objective,
        )
        case = build_case(data, mpc, opts)
    except (DatasetError, DataUnavailableError, ValueError, OSError) as exc:
        logger.error("%s", exc)
        return 2
    print(write_case(case, args.output_dir, credential=args.case_credential))
    if args.reference:
        print(write_reference(data, args.output_dir, name=opts.name))
    return 0


if __name__ == "__main__":
    sys.exit(main())

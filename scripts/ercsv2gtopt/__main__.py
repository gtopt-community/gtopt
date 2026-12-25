# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the energy-and-reserve CSV → gtopt converter.

Usage::

    ercsv2gtopt "Dataset - 3bus system" --name er_3b_reserve -o out/
    ercsv2gtopt "Dataset - 300 bus system" --reserve-up 5% --reserve-down 5% -o out/
    ercsv2gtopt DIR --reference           # also solve the independent LP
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

from ercsv2gtopt._case import (
    DEFAULT_RESERVE,
    CaseOptions,
    build_case,
    parse_requirement,
    write_case,
)
from ercsv2gtopt._reader import DatasetError, read_dataset
from ercsv2gtopt._reference import write_reference

logger = logging.getLogger("ercsv2gtopt")


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``ercsv2gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="ercsv2gtopt",
        description=(
            "Convert a semicolon-CSV energy-and-reserve dispatch dataset "
            "(bus / gen / branch / demand / simulation tables; IEEE DataPort "
            "10.21227/79ag-as92) into a gtopt day-ahead joint energy and "
            "reserve dispatch case."
        ),
    )
    p.add_argument("input", type=Path, help="directory of one system's CSV tables")
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument("--name", default=None, help="case name (default: er_<n buses>b)")
    p.add_argument(
        "--hours",
        type=int_at_least(1),
        default=None,
        metavar="T",
        help="hourly blocks (default: the simulation table's T, else 24)",
    )
    p.add_argument(
        "--reserve-up",
        default=DEFAULT_RESERVE,
        metavar="MW|N%",
        help=(
            "up-reserve requirement: MW, or N%% of the hourly demand; the "
            "dataset has none (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--reserve-down",
        default=DEFAULT_RESERVE,
        metavar="MW|N%",
        help="down-reserve requirement, as --reserve-up (default: %(default)s)",
    )
    p.add_argument(
        "--reserve-shortage-cost",
        type=finite_float(minimum=0.0),
        default=None,
        metavar="COST",
        help="reserve shortage penalty [$/MW·h] (default: --demand-fail-cost)",
    )
    add_demand_fail_cost_argument(p)
    add_scale_objective_argument(p)
    p.add_argument(
        "--reference",
        action="store_true",
        help=(
            "also solve the independent DC-OPF + reserve LP (SciPy HiGHS) "
            "and write <name>_reference.csv"
        ),
    )
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


def validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the reserve requirements parse (MW or N%,
    finite, >= 0) without reading the dataset."""
    for flag, spec in (
        ("--reserve-up", args.reserve_up),
        ("--reserve-down", args.reserve_down),
    ):
        try:
            parse_requirement(spec, 1.0)
        except ValueError as exc:
            return f"{flag}: {exc}"
    return None


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv, validate=validate)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    case_credential.configure(args)
    try:
        data = read_dataset(args.input)
        opts = CaseOptions(
            name=args.name or f"er_{len(data.buses)}b",
            hours=args.hours,
            reserve_up=args.reserve_up,
            reserve_down=args.reserve_down,
            reserve_shortage_cost=args.reserve_shortage_cost,
            demand_fail_cost=args.demand_fail_cost,
            scale_objective=args.scale_objective,
        )
        case = build_case(data, opts)
    except (DatasetError, ValueError, OSError) as exc:
        logger.error("%s", exc)
        return 2
    print(write_case(case, args.output_dir, credential=args.case_credential))
    if args.reference:
        print(write_reference(case, args.output_dir))
    return 0


if __name__ == "__main__":
    sys.exit(main())

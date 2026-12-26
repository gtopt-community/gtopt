# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the Power-Based GEP (PB-CEP) → gtopt converter.

Usage::

    pbcep2gtopt PB-CEP_IEEE_118-bus.xlsx -o out/
    pbcep2gtopt PB-CEP_NL-2040-GCA.xlsx --subperiods 4 -o out/
    pbcep2gtopt PB-CEP_IEEE_118-bus.xlsx --formulation energy --no-investment -o out/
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

from pbcep2gtopt._case import CaseOptions, build_case, write_case
from pbcep2gtopt._reader import DatasetError, read_workbook

logger = logging.getLogger("pbcep2gtopt")


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``pbcep2gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="pbcep2gtopt",
        description=(
            "Convert a Power-Based Generation Expansion Planning workbook "
            "(IEEE DataPort 10.21227/rekw-2362: modified IEEE 118-bus or "
            "stylised Netherlands 2040) into a gtopt multi-scenario "
            "generation/storage expansion + unit-commitment + reserve case."
        ),
    )
    p.add_argument("input", type=Path, help="PB-CEP .xlsx workbook")
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument("--name", default=None, help="case name (default: pbcep_<stem>)")
    p.add_argument(
        "--subperiods",
        type=int_at_least(1),
        default=1,
        metavar="N",
        help=(
            "blocks per hour aggregated from the 5-min subperiods (1, 2, 3, "
            "4, 6 or 12; default: %(default)s = hourly)"
        ),
    )
    p.add_argument(
        "--formulation",
        choices=("power", "energy"),
        default="power",
        help=(
            "UC formulation: power (gtopt uc_formulation=power_based; applies "
            "to fixed-capacity units, expandable units use energy_block) or "
            "energy (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--no-investment",
        action="store_true",
        help="fix all candidate capacities to zero expansion (operational UC only)",
    )
    p.add_argument(
        "--relax-uc",
        action="store_true",
        help="relax unit-commitment status/startup/shutdown binaries to [0,1]",
    )
    p.add_argument(
        "--relax-investment",
        action="store_true",
        help="relax integer expansion module counts to continuous [0, MaxUnits]",
    )
    p.add_argument(
        "--reserve-shortage-cost",
        type=finite_float(minimum=0.0),
        default=None,
        metavar="COST",
        help="reserve shortage penalty [$/MW·h] (default: pENSCost / --demand-fail-cost)",
    )
    p.add_argument(
        "--reserve-minutes",
        type=finite_float(minimum=0.0),
        default=5.0,
        metavar="MIN",
        help=(
            "limit the reserve of each unit to its ramp in MIN minutes, as in "
            "the paper; 0 = no ramp limit (default: %(default)s)"
        ),
    )
    p.add_argument(
        "--reserve-ramp-coupling",
        action="store_true",
        help=(
            "the hourly ramp and the reserve of a unit share its ramp in "
            "--reserve-minutes (default: off, each has its own limit)"
        ),
    )
    p.add_argument(
        "--noload-co2",
        action="store_true",
        help=(
            "also price the CO2 of the no-load heat (default: off, the paper "
            "charges CO2 on the energy only)"
        ),
    )
    add_demand_fail_cost_argument(p, default=None)
    add_scale_objective_argument(p)
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


#: 5-min sub-periods per hour of the PB-CEP workbooks (``pSubPer``).
SUBPERIODS_PER_HOUR = 12


def validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the option checks of :func:`build_case` that
    need no workbook (types already rejected NaN / inf and negatives)."""
    if SUBPERIODS_PER_HOUR % args.subperiods:
        return (
            f"--subperiods must divide {SUBPERIODS_PER_HOUR} "
            f"(1, 2, 3, 4, 6 or 12), got {args.subperiods}"
        )
    if args.reserve_ramp_coupling and args.reserve_minutes <= 0:
        return "--reserve-ramp-coupling needs --reserve-minutes > 0"
    return None


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv, validate=validate)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    case_credential.configure(args)
    try:
        data = read_workbook(args.input)
        stem = data.name.lower().replace("pb-cep_", "").replace(".", "_")
        opts = CaseOptions(
            name=args.name or f"pbcep_{stem}",
            subperiods=args.subperiods,
            formulation=args.formulation,
            investment=not args.no_investment,
            relax_uc=args.relax_uc,
            relax_investment=args.relax_investment,
            demand_fail_cost=args.demand_fail_cost,
            scale_objective=args.scale_objective,
            reserve_shortage_cost=args.reserve_shortage_cost,
            noload_co2=args.noload_co2,
            reserve_minutes=args.reserve_minutes,
            reserve_ramp_coupling=args.reserve_ramp_coupling,
        )
        case = build_case(data, opts)
    except (DatasetError, ValueError, OSError) as exc:
        logger.error("%s", exc)
        return 2
    print(write_case(case, args.output_dir, credential=args.case_credential))
    return 0


if __name__ == "__main__":
    sys.exit(main())

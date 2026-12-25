# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of ``osemosys2gtopt``.

    osemosys2gtopt convert utopia.txt -o cases/osemosys_utopia
    osemosys2gtopt compare cases/osemosys_utopia/output \\
        --data utopia.txt --reference results/
"""

from __future__ import annotations

import argparse
import json
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from osemosys2gtopt._convert import (
    DEFAULT_EXPMOD,
    DEFAULT_UNMET_COST_FACTOR,
    ConvertOptions,
    convert,
)
from osemosys2gtopt._reader import read_data
from osemosys2gtopt._results import compare_tables, format_report, gtopt_tables
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger("osemosys2gtopt")


def _cmd_convert(args: argparse.Namespace) -> int:
    data = read_data(args.data)
    out_dir = Path(args.output)
    name = args.name or out_dir.resolve().name
    opts = ConvertOptions(
        name=name,
        region=args.region,
        electric_fuels=tuple(args.electric_fuel or ("ELC",)),
        reserve_margin=not args.no_reserve_margin,
        free_disposal=not args.no_free_disposal,
        expmod=args.expmod,
        unmet_cost_factor=None if args.no_unmet_cost_cap else args.unmet_cost_factor,
        allow_unsupported=args.allow_unsupported,
        output_format=args.output_format,
    )
    planning = convert(data, opts)
    out_dir.mkdir(parents=True, exist_ok=True)
    path = out_dir / f"{name}.json"
    path.write_text(json.dumps(planning, indent=1) + "\n", encoding="utf-8")
    logger.info("wrote %s", path)
    print(path)
    return 0


def _cmd_compare(args: argparse.Namespace) -> int:
    data = read_data(args.data)
    tables = gtopt_tables(Path(args.output_dir), data, region=args.region)
    rows = compare_tables(tables, Path(args.reference) if args.reference else None)
    print(format_report(rows))
    bad = [r for r in rows if not r.ok(args.rtol, args.atol)]
    return 1 if bad else 0


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(prog="osemosys2gtopt", description=__doc__)
    p.add_argument("-v", "--verbose", action="store_true", help="verbose logs")
    sub = p.add_subparsers(dest="command", required=True)

    c = sub.add_parser("convert", help="OSeMOSYS data file -> gtopt case")
    c.add_argument("data", help="GNU MathProg data file (e.g. utopia.txt)")
    c.add_argument("-o", "--output", required=True, help="case directory")
    c.add_argument("--name", help="case name (default: the directory name)")
    c.add_argument("--region", help="region to convert (default: the only one)")
    c.add_argument(
        "--electric-fuel",
        action="append",
        help="fuel mapped to a Bus (repeatable; default ELC)",
    )
    c.add_argument(
        "--no-reserve-margin",
        action="store_true",
        help="do not emit the ReserveMargin user constraints",
    )
    c.add_argument(
        "--no-free-disposal",
        action="store_true",
        help="no <fuel>_dump sinks: gtopt balances become equalities "
        "(OSeMOSYS: production >= demand + use)",
    )
    c.add_argument(
        "--expmod",
        type=float,
        default=DEFAULT_EXPMOD,
        help="expansion bound per year when OSeMOSYS gives none [capacity unit]",
    )
    c.add_argument(
        "--unmet-cost-factor",
        type=float,
        default=DEFAULT_UNMET_COST_FACTOR,
        help="cap the VariableCost of penalty technologies (>= 1e4, e.g. "
        "UTOPIA's 99999 unmet-demand backstops) at this many times the "
        "largest real marginal cost (default %(default)s)",
    )
    c.add_argument(
        "--no-unmet-cost-cap",
        action="store_true",
        help="keep the penalty VariableCost of the data (the old behaviour)",
    )
    c.add_argument(
        "--allow-unsupported",
        action="store_true",
        help="warn instead of failing on inputs gtopt does not map yet",
    )
    c.add_argument(
        "--output-format",
        default="csv",
        choices=("csv", "parquet"),
        help="gtopt solution output format (default: %(default)s)",
    )
    c.set_defaults(func=_cmd_convert)

    k = sub.add_parser("compare", help="gtopt output vs OSeMOSYS tables")
    k.add_argument("output_dir", help="gtopt output directory")
    k.add_argument("--data", required=True, help="the OSeMOSYS data file")
    k.add_argument("--region", help="region (default: the only one)")
    k.add_argument(
        "--reference",
        help="OSeMOSYS results directory (CSV); default: the upstream "
        "UTOPIA test tables",
    )
    k.add_argument(
        "--rtol",
        type=float,
        default=1e-3,
        help="relative tolerance (default: %(default)s)",
    )
    k.add_argument(
        "--atol",
        type=float,
        default=1e-4,
        help="absolute tolerance (default: %(default)s)",
    )
    k.set_defaults(func=_cmd_compare)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(name)s: %(message)s",
    )
    try:
        return int(args.func(args))
    except (NotImplementedError, ValueError, FileNotFoundError) as exc:
        logger.error("%s", exc)
        return 2


if __name__ == "__main__":
    sys.exit(main())

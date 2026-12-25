# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of ``gtopt_lp_parity``."""

from __future__ import annotations

import argparse
import sys
from collections.abc import Sequence
from gtopt_shared.check_options import parse_args_checked

from ._classes import DIALECTS, GTOPT, PLP
from ._output import render, write_csv, write_json, write_markdown
from ._parity import compare

EXIT_OK = 0
EXIT_STRICT = 1
EXIT_ERROR = 2


def build_parser() -> argparse.ArgumentParser:
    """Return the argument parser."""
    parser = argparse.ArgumentParser(
        prog="gtopt_lp_parity",
        description=(
            "Class-by-class parity report of a PLP phase LP and the gtopt"
            " phase LP of the same (stage, scenario): counts, bounds and"
            " coefficient ranges per model class, what does not map, and"
            " any integer / binary / SOS / semi-continuous content."
        ),
    )
    parser.add_argument("plp_lp", help="PLP LP file (CPLEX LP format, .gz/.zst ok)")
    parser.add_argument("gtopt_lp", help="gtopt LP file of the same stage")
    parser.add_argument("--json", metavar="FILE", help="write the full report")
    parser.add_argument("--csv", metavar="FILE", help="write one row per class")
    parser.add_argument("--markdown", metavar="FILE", help="write a Markdown report")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="exit 1 on any issue: integer/binary/SOS/semi-continuous content,"
        " commitment elements, or too many unclassified names",
    )
    parser.add_argument(
        "--min-classified",
        type=float,
        default=99.0,
        metavar="PCT",
        help="minimum share of classified columns and of rows, in percent"
        " (default: %(default)s)",
    )
    parser.add_argument(
        "--limit",
        type=int,
        default=20,
        metavar="N",
        help="unclassified signatures listed per side (default: %(default)s)",
    )
    parser.add_argument(
        "--left-dialect",
        choices=DIALECTS,
        default=PLP,
        help="naming tables of the first file (default: %(default)s)",
    )
    parser.add_argument(
        "--right-dialect",
        choices=DIALECTS,
        default=GTOPT,
        help="naming tables of the second file (default: %(default)s)",
    )
    parser.add_argument(
        "-q", "--quiet", action="store_true", help="do not print the tables"
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    """Run the tool; return the process exit code."""
    args = parse_args_checked(build_parser(), argv)
    try:
        report = compare(
            args.plp_lp,
            args.gtopt_lp,
            left_dialect=args.left_dialect,
            right_dialect=args.right_dialect,
            min_classified=args.min_classified,
        )
        if not args.quiet:
            sys.stdout.write(render(report, limit=args.limit))
        if args.json:
            write_json(report, args.json)
        if args.csv:
            write_csv(report, args.csv)
        if args.markdown:
            write_markdown(report, args.markdown)
    except (OSError, ImportError, ValueError) as exc:
        # unreadable / malformed / oversized input (LpFormatError and the
        # decompression limit are ValueErrors), a missing optional codec
        # module (zstandard for .zst), or an output that cannot be written
        print(f"gtopt_lp_parity: error: {exc}", file=sys.stderr)
        return EXIT_ERROR
    for issue in report.issues:
        print(f"gtopt_lp_parity: issue: {issue}", file=sys.stderr)
    return EXIT_STRICT if args.strict and not report.ok else EXIT_OK

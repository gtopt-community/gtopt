# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI entry point for gtopt_timeseries_export."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from gtopt_shared.solution_csv import ScaleObjectiveMismatchError
from gtopt_shared.check_options import parse_args_checked

from .exporter import export_to_excel


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="gtopt_timeseries_export",
        description=(
            "Export a GTOpt output directory or results ZIP to a single "
            "Excel (.xlsx) workbook with an Overview sheet and one sheet "
            "per output table."
        ),
    )
    parser.add_argument(
        "source",
        help="Path to the output directory or a results .zip file.",
    )
    parser.add_argument(
        "-o",
        "--output",
        default=None,
        help="Destination .xlsx path (default: <source>.xlsx).",
    )
    parser.add_argument(
        "--scale-objective",
        type=float,
        default=None,
        help=(
            "Legacy outputs only: objective scale factor for solution.csv "
            "files written before the scale_objective column existed. For "
            "current outputs obj_value is already physical and this value "
            "is only checked against the column (a mismatch is an error)."
        ),
    )
    parser.add_argument(
        "--tech-map",
        default=None,
        help="Optional JSON file mapping generator UIDs to technology labels.",
    )
    args = parse_args_checked(parser, argv)

    tech_map = None
    if args.tech_map:
        with open(args.tech_map, "r", encoding="utf-8") as fh:
            tech_map = json.load(fh)

    src = Path(args.source)
    dest = (
        Path(args.output)
        if args.output
        else src.with_suffix(".xlsx")
        if src.suffix
        else src.parent / f"{src.name}.xlsx"
    )

    try:
        result = export_to_excel(
            src, dest, scale_objective=args.scale_objective, tech_map=tech_map
        )
    except ScaleObjectiveMismatchError as exc:
        sys.stderr.write(f"gtopt_timeseries_export: error: {exc}\n")
        return 2
    sys.stdout.write(f"Wrote: {result}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

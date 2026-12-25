# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``gilda2gtopt`` (``python -m gilda2gtopt``).

Convert a gilda-opts home-energy (HEMS) case JSON to a gtopt planning
JSON::

    gilda2gtopt demand_grid_local_source.json -o out/ --drop-unsupported-costs
    gtopt out/demand_grid_local_source.json --solver highs

See docs/scripts/gilda2gtopt.md.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from gtopt_shared.check_options import parse_args_checked

from ._convert import GildaUnsupported, convert_case


def make_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    parser = argparse.ArgumentParser(
        prog="gilda2gtopt",
        description="Convert a gilda-opts HEMS case JSON to a gtopt planning JSON.",
    )
    parser.add_argument("case", type=Path, help="gilda case JSON file")
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="output directory; the planning is <output>/<case stem>.json "
        "(default: the case's directory)",
    )
    parser.add_argument(
        "--drop-unsupported-costs",
        action="store_true",
        help="drop the cost terms gtopt cannot express yet (grid "
        "power_tariff, bess efin_price) with a warning instead of failing; "
        "the objective then excludes them",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    """Entry point: 0 on success, 2 for an unsupported or unreadable case."""
    args = parse_args_checked(make_parser(), argv)
    try:
        gilda = json.loads(args.case.read_text(encoding="utf-8"))
        planning, warnings = convert_case(
            gilda, drop_unsupported_costs=args.drop_unsupported_costs
        )
    except (OSError, json.JSONDecodeError, GildaUnsupported) as exc:
        print(f"gilda2gtopt: {exc}", file=sys.stderr)
        return 2

    out_dir = args.output or args.case.parent
    out_dir.mkdir(parents=True, exist_ok=True)
    out_path = out_dir / f"{args.case.stem}.json"
    out_path.write_text(json.dumps(planning, indent=2) + "\n", encoding="utf-8")
    for warning in warnings:
        print(f"gilda2gtopt: warning: {warning}", file=sys.stderr)
    print(out_path)
    return 0

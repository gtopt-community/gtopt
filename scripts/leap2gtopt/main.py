# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of leap2gtopt.

Usage::

    leap2gtopt convert INPUT... -o CASE_DIR [--scenario NAME] [--years 2024-2044]
        [--slices leap|annual|FILE] [--electricity-level 1] [--fuel-map JSON]
        [--activity-links JSON] [--sheets NAME ...] [--base-year Y]
    leap2gtopt balance CASE_DIR [--output-dir DIR] [--reference CSV] [--out CSV]
    leap2gtopt inspect AREA.leap | INPUT...
    leap2gtopt fetch-freedonia [--out DIR] [--pdf FILE] [--run]

``INPUT`` is a LEAP export workbook/CSV or a directory of them (searched
recursively).  ``convert`` writes ``<name>.json`` + ``input/`` Parquet,
``d0.parquet`` (final energy per year x sector x fuel), ``final_energy.parquet``
(per branch x region), ``leap_check.csv`` (D0 vs LEAP's own results, when
the inputs carry results exports) and ``leap2gtopt_manifest.json``.
"""

from __future__ import annotations

import argparse
import json
import logging
import re
from collections.abc import Sequence
from pathlib import Path

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_shared.case_csv import add_compress_csv_argument
from gtopt_shared.case_csv import configure as configure_compress_csv
from gtopt_shared.case_csv import store_csv
from gtopt_shared.check_options import parse_args_checked
from leap2gtopt import __version__
from leap2gtopt.area import LeapAreaError, inspect_area, require_readable
from leap2gtopt.balance import compare, read_balance
from leap2gtopt.demand import DemandIssues, DemandOptions, compute_final_energy
from leap2gtopt.freedonia import add_arguments as add_fetch_arguments
from leap2gtopt.freedonia import fetch_main
from leap2gtopt.fuels import load_catalog
from leap2gtopt.leap_check import check_against_results
from leap2gtopt.model import LeapData, TimeSlice
from leap2gtopt.readers import read_inputs, read_table_file
from leap2gtopt.supply import read_supply
from leap2gtopt.writer import WriterOptions, national_d0, write_case

__all__ = ["main", "make_parser", "parse_years"]

logger = logging.getLogger("leap2gtopt")


def parse_years(text: str | None, available: Sequence[int]) -> list[int]:
    """``2024-2044``, ``2024,2030,2040`` or ``None`` (all available)."""
    if not text:
        return list(available)
    out: list[int] = []
    for part in re.findall(r"[^,\s]+", text):
        if "-" in part:
            lo, hi = (int(x) for x in part.split("-", 1))
            if hi < lo:
                raise ValueError(f"--years: empty range {part!r}")
            out.extend(range(lo, hi + 1))
        else:
            out.append(int(part))
    return sorted(set(out))


def resolve_slices(spec: str, data: LeapData) -> list[TimeSlice]:
    """``leap`` (the area's slices, else annual), ``annual`` or a table file."""
    if spec == "annual":
        return [TimeSlice("year", 8760.0)]
    if spec == "leap":
        if data.slices:
            return list(data.slices)
        logger.warning("no time slices in the inputs: one annual block per year")
        return [TimeSlice("year", 8760.0)]
    slices = read_table_file(Path(spec)).slices
    if not slices:
        raise ValueError(f"--slices {spec}: no 'Slice' + 'Hours' table found")
    return slices


def make_parser() -> argparse.ArgumentParser:
    """The argparse parser (exposed for tests)."""
    ap = argparse.ArgumentParser(
        prog="leap2gtopt",
        description="Convert LEAP energy-model exports to a gtopt multi-carrier case.",
    )
    ap.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    add_log_level_argument(ap)
    sub = ap.add_subparsers(dest="command", required=True)

    conv = sub.add_parser("convert", help="LEAP exports -> gtopt case")
    conv.add_argument(
        "inputs", nargs="+", type=Path, help="workbooks, CSVs or directories"
    )
    conv.add_argument(
        "-o", "--output-dir", type=Path, required=True, help="output case directory"
    )
    add_compress_csv_argument(conv)
    conv.add_argument(
        "--scenario", default=None, help="LEAP scenario (default: base year only)"
    )
    conv.add_argument(
        "--list-scenarios", action="store_true", help="print the scenarios and exit"
    )
    conv.add_argument(
        "--scenario-parent",
        action="append",
        default=[],
        metavar="CHILD=PARENT",
        help="scenario inheritance when the inputs carry no Scenarios table",
    )
    conv.add_argument("--years", default=None, help="e.g. 2024-2044 or 2025,2030,2040")
    conv.add_argument("--base-year", type=int, default=None, help="LEAP base year")
    conv.add_argument(
        "--slices", default="leap", help="leap | annual | slice table file"
    )
    conv.add_argument(
        "--load-shape", type=Path, default=None, help="JSON {slice: share}"
    )
    conv.add_argument(
        "--electricity-level",
        type=int,
        choices=[1],
        default=1,
        help="electricity model level; only 1 exists and it is not read yet (default: %(default)s)",
    )
    conv.add_argument(
        "--sheets", nargs="*", default=None, help="only these sheet names"
    )
    conv.add_argument(
        "--fuel-map", type=Path, default=None, help="JSON {LEAP fuel: key}"
    )
    conv.add_argument(
        "--activity-links",
        type=Path,
        default=None,
        help="JSON {demand branch: key-assumption branch}",
    )
    conv.add_argument(
        "--no-auto-links",
        action="store_true",
        help="do not take a branch's activity from the Key Assumption named after it",
    )
    conv.add_argument(
        "--default-energy-unit",
        default=None,
        help="energy unit of branches whose export has no units (default: "
        "such branches are skipped)",
    )
    conv.add_argument(
        "--name", default=None, help="case name (default: output dir name)"
    )
    conv.add_argument(
        "--discount-rate",
        type=float,
        default=0.0,
        help="options.annual_discount_rate (default: %(default)s)",
    )
    conv.add_argument(
        "--demand-fail-cost",
        type=float,
        default=1000.0,
        help="unserved-demand penalty [$/MWh] (default: %(default)s)",
    )
    conv.add_argument("--backstop-cost", type=float, default=200.0, help="$/MWh")
    conv.add_argument(
        "--gas-gj-per-km3",
        type=float,
        default=37.3,
        help="natural-gas heating value [GJ/km3] of the GasDemands (default: %(default)s)",
    )
    conv.add_argument(
        "--no-expansion",
        action="store_true",
        help="no capacity expansion of the generation processes",
    )

    bal = sub.add_parser("balance", help="gtopt output -> national balance")
    bal.add_argument("case_dir", type=Path)
    bal.add_argument("--output-dir", type=Path, default=None, help="gtopt output dir")
    bal.add_argument(
        "--reference", type=Path, default=None, help="CSV year,carrier,value_tj"
    )
    bal.add_argument("--out", type=Path, default=None, help="balance CSV")

    fetch = sub.add_parser(
        "fetch-freedonia",
        help="download SEI's LEAP training PDF, build the Freedonia e2e cases",
    )
    add_fetch_arguments(fetch)

    ins = sub.add_parser("inspect", help="describe a .leap area or export files")
    ins.add_argument("inputs", nargs="+", type=Path)
    ins.add_argument("--sheets", nargs="*", default=None)
    return ap


def _convert(args: argparse.Namespace) -> int:
    # pylint: disable=too-many-locals
    leap_files = [p for p in args.inputs if p.suffix.lower() == ".leap"]
    for path in leap_files:
        require_readable(path)
    data = read_inputs(args.inputs, args.sheets)
    if not data.records:
        logger.error("no LEAP data records found in %s", [str(p) for p in args.inputs])
        return 2
    for item in args.scenario_parent:
        child, _, parent = item.partition("=")
        if not parent:
            raise ValueError(f"--scenario-parent {item!r}: use CHILD=PARENT")
        data.scenario_parents[child.strip()] = parent.strip()
    if args.list_scenarios:
        for name in data.scenarios():
            print(
                f"{name}\t(parent: {data.scenario_parents.get(name) or 'Current Accounts'})"
            )
        return 0
    if args.scenario is not None and args.scenario not in data.scenarios():
        logger.error(
            "unknown scenario %r; available: %s", args.scenario, data.scenarios()
        )
        return 2
    years = parse_years(args.years, data.years())
    catalog = load_catalog(args.fuel_map)
    links = (
        json.loads(args.activity_links.read_text("utf-8"))
        if args.activity_links
        else {}
    )
    opts = DemandOptions(
        activity_links=links,
        default_energy_unit=args.default_energy_unit,
        auto_links=not args.no_auto_links,
        base_year=args.base_year,
    )
    issues = DemandIssues()
    final = compute_final_energy(data, catalog, args.scenario, years, opts, issues)
    supply = read_supply(data, catalog, args.scenario, years, args.base_year)
    shape = json.loads(args.load_shape.read_text("utf-8")) if args.load_shape else None
    wopts = WriterOptions(
        years=years,
        slices=resolve_slices(args.slices, data),
        load_shape=shape,
        name=args.name or args.output_dir.name,
        demand_fail_cost=args.demand_fail_cost,
        gas_gj_per_km3=args.gas_gj_per_km3,
        discount_rate=args.discount_rate,
        expansion=not args.no_expansion,
        backstop_cost=args.backstop_cost,
        notes=[f"scenario: {args.scenario or 'Current Accounts'}"],
    )
    d0 = national_d0(final, years)
    extra = {"final_energy.parquet": final}
    write_case(args.output_dir, d0, supply, wopts, extra)
    if data.results:
        check = check_against_results(final, data.results, catalog)
        check.to_csv(args.output_dir / "leap_check.csv", index=False)
        store_csv(args.output_dir / "leap_check.csv")  # --compress-csv
        if not check.empty:
            worst = check["rel_diff"].abs().max()
            logger.info(
                "D0 vs LEAP results: %d values, worst |rel diff| %.3g",
                len(check),
                worst,
            )
    (args.output_dir / "leap2gtopt_issues.json").write_text(
        json.dumps(
            {"demand": issues.by_kind(), "supply": supply.issues.by_kind()},
            indent=1,
            ensure_ascii=False,
        )
        + "\n",
        encoding="utf-8",
    )
    for kind, items in {**issues.by_kind(), **supply.issues.by_kind()}.items():
        logger.warning("%s: %d item(s), e.g. %s", kind, len(items), items[0][0])
    return 0


def _balance(args: argparse.Namespace) -> int:
    bal = read_balance(args.case_dir, args.output_dir)
    out = args.out or args.case_dir / "balance.csv"
    bal.to_csv(out, index=False)
    logger.info("wrote %s (%d rows)", out, len(bal))
    if args.reference is not None:
        import pandas as pd  # pylint: disable=import-outside-toplevel

        cmp = compare(bal, pd.read_csv(args.reference))
        cmp_path = out.with_name(out.stem + "_vs_reference.csv")
        cmp.to_csv(cmp_path, index=False)
        logger.info("wrote %s", cmp_path)
    return 0


def _inspect(args: argparse.Namespace) -> int:
    rest = []
    for path in args.inputs:
        if path.suffix.lower() == ".leap":
            print(inspect_area(path).summary())
        else:
            rest.append(path)
    if rest:
        data = read_inputs(rest, args.sheets)
        roots: dict[str, int] = {}
        for rec in data.records:
            roots[rec.root] = roots.get(rec.root, 0) + 1
        print(f"records: {len(data.records)} {roots}")
        print(f"scenarios: {data.scenarios()}")
        years = data.years()
        print(f"years: {years[0]}-{years[-1]}" if years else "years: none")
        print(f"time slices: {[s.name for s in data.slices]}")
        print(f"results values: {len(data.results)}")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv)
    configure_compress_csv(args)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    try:
        if args.command == "convert":
            return _convert(args)
        if args.command == "balance":
            return _balance(args)
        if args.command == "fetch-freedonia":
            return fetch_main(args)
        return _inspect(args)
    except (LeapAreaError, ValueError) as err:
        logger.error("%s", err)
        return 2

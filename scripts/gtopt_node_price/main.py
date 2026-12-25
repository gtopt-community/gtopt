# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``gtopt_node_price {cmg,pbe,peak,band}``.

Examples::

    gtopt_node_price cmg case/planning.json --first-month 2026-07 \\
        -o expected_cmg.parquet
    gtopt_node_price pbe expected_cmg.parquet --start 2026-10 --months 48 \\
        --map price_buses.csv -o pbe.csv
    gtopt_node_price peak --ctg 706.59 --cse 83.13 --clt 15.27 --cf 1.0488 \\
        --cfijo 1.279 --mrt 0.10 --fp 0.0044
    gtopt_node_price band --energy-price 7.458 --power-price 9231.51 \\
        --load-factor 0.7802 --market-price 92.888
"""

from __future__ import annotations

import argparse
import logging
import re
from collections.abc import Sequence
from pathlib import Path

import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.parquet as pq

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_node_price import __version__
from gtopt_node_price.expected_cmg import expected_nodal_cmg, load_case
from gtopt_node_price.prices import (
    band_coefficient,
    basic_energy_price,
    crf_monthly,
    market_band,
    mean_basic_price,
    peak_power_price,
    price_buses,
)
from gtopt_shared.check_options import parse_args_checked

__all__ = ["main", "make_parser"]

logger = logging.getLogger(__name__)


def year_month(text: str) -> tuple[int, int]:
    """``YYYY-MM`` -> (year, month)."""
    match = re.fullmatch(r"(\d{4})-(\d{1,2})", text.strip())
    if match is None or not 1 <= int(match[2]) <= 12:
        raise argparse.ArgumentTypeError(f"expected YYYY-MM, got {text!r}")
    return int(match[1]), int(match[2])


def make_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    parser = argparse.ArgumentParser(
        prog="gtopt_node_price",
        description="Node-price post-processing of solved gtopt cases.",
    )
    parser.add_argument(
        "--version", action="version", version=f"%(prog)s {__version__}"
    )
    add_log_level_argument(parser)
    sub = parser.add_subparsers(dest="command", required=True)
    cmg = sub.add_parser(
        "cmg", help="expected nodal marginal cost per bus, stage and block"
    )
    cmg.add_argument("planning", type=Path, help="planning JSON of the solved case")
    cmg.add_argument(
        "--results", type=Path, help="output directory (default: from the planning)"
    )
    cmg.add_argument(
        "--level",
        choices=("block", "stage"),
        default="block",
        help="per block, or per stage with the duals averaged over the blocks "
        "by hours (default: %(default)s)",
    )
    cmg.add_argument(
        "--first-month", type=year_month, help="YYYY-MM of the first (monthly) stage"
    )
    cmg.add_argument(
        "-o", "--output", type=Path, required=True, help=".parquet or .csv"
    )

    pbe = sub.add_parser("pbe", help="basic energy price per bus from a `cmg` table")
    pbe.add_argument("table", type=Path, help="`cmg` output with year/month")
    pbe.add_argument(
        "--start", type=year_month, required=True, help="first month YYYY-MM"
    )
    pbe.add_argument(
        "--months",
        type=int,
        default=48,
        help="months averaged from --start (default: %(default)s)",
    )
    pbe.add_argument(
        "--annual-rate",
        type=float,
        default=0.10,
        help="annual discount rate (default: %(default)s)",
    )
    pbe.add_argument("--factor", type=float, default=1.0, help="uniform factor")
    pbe.add_argument(
        "--map", type=Path, help="CSV price_bus,cmg_bus,energy_bus (default: each bus)"
    )
    pbe.add_argument("--group", help="extra key column, e.g. an intra-day interval")
    pbe.add_argument(
        "-o", "--output", type=Path, help=".parquet or .csv (default: print)"
    )

    peak = sub.add_parser("peak", help="peak power price [currency/kW/month]")
    for name in ("ctg", "cse", "clt"):
        peak.add_argument(f"--{name}", type=float, default=0.0, help="[currency/kW]")
    peak.add_argument(
        "--years", type=float, nargs=3, default=(25.0, 41.0, 48.0),
        metavar=("TG", "SE", "LT"), help="lives of unit, substation and line",
    )  # fmt: skip
    peak.add_argument(
        "--annual-rate",
        type=float,
        default=0.10,
        help="annual rate of the capital recovery factors (default: %(default)s)",
    )
    peak.add_argument(
        "--cf",
        type=float,
        default=1.0,
        help="factor on the annualised investment costs (default: %(default)s)",
    )
    peak.add_argument("--cfijo", type=float, default=0.0, help="[currency/kW/month]")
    peak.add_argument(
        "--mrt", type=float, required=True, help="theoretical reserve margin"
    )
    peak.add_argument("--fp", type=float, default=0.0, help="losses factor")

    band = sub.add_parser("band", help="mean basic price, market band, coefficient")
    band.add_argument(
        "--energy-price", type=float, required=True, help="[currency/kWh]"
    )
    band.add_argument(
        "--power-price", type=float, required=True, help="[currency/kW/month]"
    )
    band.add_argument(
        "--load-factor", type=float, required=True, help="load factor LF of PMB"
    )
    band.add_argument(
        "--market-price", type=float, required=True, help="[currency/kWh]"
    )
    band.add_argument("--theoretical-price", type=float, help="PMT [currency/kWh]")
    band.add_argument("--energy-part", type=float, help="energy part of PMT")
    return parser


def _cmg(args: argparse.Namespace) -> int:
    planning, results = load_case(args.planning, args.results)
    table = expected_nodal_cmg(
        planning, results, level=args.level, first_month=args.first_month
    )
    _write_table(table, args.output)
    return 0


def _read_table(path: Path) -> pa.Table:
    if path.suffix.lower() == ".csv":
        return pacsv.read_csv(path)
    return pq.read_table(path)


def _write_table(table: pa.Table, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.suffix.lower() == ".csv":
        pacsv.write_csv(table, path)
    else:
        pq.write_table(table, path, compression="zstd")
    logger.info("wrote %s (%d rows)", path, table.num_rows)


def _pbe(args: argparse.Namespace) -> int:
    table = _read_table(args.table)
    mapping = None
    if args.map is not None:
        rows = pacsv.read_csv(args.map).to_pylist()
        mapping = {r["price_bus"]: (r["cmg_bus"], r["energy_bus"]) for r in rows}
    result = basic_energy_price(
        table,
        price_buses(mapping, table.column("bus").to_pylist()),
        start=args.start,
        months=args.months,
        annual_rate=args.annual_rate,
        factor=args.factor,
        group=args.group,
    )
    if args.output is not None:
        _write_table(result, args.output)
    else:
        for row in result.to_pylist():
            pbe = "n/a" if row["pbe"] is None else f"{row['pbe']:.4f}"
            print(f"{row['bus']}\t{pbe}")
    return 0


def _peak(args: argparse.Namespace) -> int:
    frc = [crf_monthly(args.annual_rate, y) for y in args.years]
    price = peak_power_price(
        ctg=args.ctg, frc_tg=frc[0], cse=args.cse, frc_se=frc[1], clt=args.clt,
        frc_lt=frc[2], cf=args.cf, cfijo=args.cfijo, mrt=args.mrt, fp=args.fp,
    )  # fmt: skip
    print(f"FRC_TG {frc[0]:.6f}  FRC_SE {frc[1]:.6f}  FRC_LT {frc[2]:.6f}")
    print(f"peak power price {price:.4f} per kW/month")
    return 0


def _band(args: argparse.Namespace) -> int:
    pmb = mean_basic_price(args.energy_price, args.power_price, args.load_factor)
    delta = pmb / args.market_price - 1.0
    width = market_band(delta)
    print(
        f"mean basic price {pmb:.4f} per kWh; PMB/PMM - 1 = {delta:.4f}; band {width:.4f}"
    )
    if args.theoretical_price is not None and args.energy_part is not None:
        k = band_coefficient(
            args.theoretical_price, args.market_price, width, args.energy_part
        )
        print(f"energy coefficient {k:.4f}")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    commands = {"cmg": _cmg, "pbe": _pbe, "peak": _peak, "band": _band}
    try:
        return commands[args.command](args)
    except (OSError, ValueError) as err:
        logger.error("%s", err)
        return 2

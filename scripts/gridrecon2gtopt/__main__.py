# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI: ``python -m gridrecon2gtopt {build,blocks,inventory,lv,validate}``."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

import pandas as pd

from gridrecon2gtopt import build as bd
from gridrecon2gtopt import validate as va
from gridrecon2gtopt.blocks import period_blocks, representative_blocks
from gridrecon2gtopt.lv import empalme_aggregates
from gridrecon2gtopt.sources import inventory_summary, read_transformers
from gtopt_shared.case_csv import add_compress_csv_argument
from gtopt_shared.cli_flags import add_spill_om_cost_argument
from gtopt_shared.json_input import load_json
from gtopt_shared.check_options import parse_args_checked


def write_blocks(args: argparse.Namespace) -> None:
    """``blocks`` subcommand: hourly CSV -> blocks CSV (6 decimals)."""
    hourly = pd.read_csv(args.hourly, parse_dates=["time"]).set_index("time")
    if args.columns:
        hourly = hourly[args.columns]
    if args.method == "kmeans" and args.period == "year":
        if args.features:
            raise SystemExit("--features: only with --method chrono")
        bt = representative_blocks(
            hourly.reset_index(drop=True),
            args.k,
            extremes=args.extremes,
            seed=args.seed,
        )
    else:
        per = hourly.index.month if args.period == "month" else [1] * len(hourly)
        bt = period_blocks(
            hourly.reset_index(drop=True),
            per,
            args.k,
            method=args.method,
            extremes=args.extremes,
            features=args.features or None,
            seed=args.seed,
        )
        if args.period == "year":
            bt = bt.drop(columns="stage")
            bt["block"] = bt["block"].str.removeprefix("s01_")
    bt.round(6).to_csv(args.out, index=False)


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    ap = argparse.ArgumentParser(prog="gridrecon2gtopt", description=__doc__)
    ap.add_argument("-v", "--verbose", action="store_true")
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="reconstruct the feeders and write the gtopt case")
    b.add_argument("--config", type=Path, required=True)
    b.add_argument("--data-root", type=Path)
    b.add_argument("-o", "--out", type=Path, required=True)
    b.add_argument(
        "--variant",
        choices=["mixed", "ldf", "dc_equiv"],
        help="network variant (overrides the config)",
    )
    b.add_argument(
        "--parquet",
        action="store_true",
        help="write the per-block schedules as Parquet files",
    )
    b.add_argument("--name", help="case name (overrides the config)")
    b.add_argument(
        "--blocks-csv",
        help="blocks CSV (overrides the config's blocks_csv; relative to "
        "the config file), e.g. the per-month blocks of `blocks --period month`",
    )
    b.add_argument(
        "--no-geo",
        action="store_true",
        help="do not write the WGS84 lat/lon of buses and plants "
        "(map metadata; the LP is the same either way)",
    )
    b.add_argument(
        "--include-planned",
        action="store_true",
        help='also add the config\'s "planned" elements (batteries)',
    )
    # Explicit flag > config "spill_om_cost" > converter default 0.1.
    add_spill_om_cost_argument(b, default=None)
    add_compress_csv_argument(b)
    bk = sub.add_parser(
        "blocks", help="representative blocks of an hourly series (CSV)"
    )
    bk.add_argument(
        "--hourly",
        type=Path,
        required=True,
        help="CSV: a 'time' column (hour stamps) and one column per series",
    )
    bk.add_argument(
        "-k", type=int, default=20, help="blocks per period, extremes aside"
    )
    bk.add_argument(
        "--method",
        choices=["kmeans", "chrono"],
        default="kmeans",
        help="kmeans: unordered clusters (default); chrono: consecutive "
        "segments in time order (storage carries from block to block)",
    )
    bk.add_argument(
        "--period",
        choices=["year", "month"],
        default="year",
        help="year: one stage (default); month: one stage per month, "
        "each with its own blocks and extremes",
    )
    bk.add_argument(
        "--columns", nargs="*", help="series to keep (default: every column)"
    )
    bk.add_argument(
        "--features",
        nargs="*",
        help="series the chrono segmentation compares (default: all kept)",
    )
    bk.add_argument("--extremes", nargs="*", default=["demand"])
    bk.add_argument("--seed", type=int, default=1)
    bk.add_argument("-o", "--out", type=Path, required=True)
    i = sub.add_parser("inventory", help="SEC VNR inventory summary per comuna (CSV)")
    i.add_argument("parquet", type=Path)
    i.add_argument("--company-id", type=int, default=24)
    i.add_argument("-o", "--out", type=Path, required=True)
    lv = sub.add_parser(
        "lv", help="per-transformer aggregates of the Empalme rows (CSV)"
    )
    lv.add_argument("--transformers", type=Path, required=True)
    lv.add_argument("--empalmes", type=Path, required=True)
    lv.add_argument("-o", "--out", type=Path, required=True)
    v = sub.add_parser(
        "validate", help="compare a solved case with the published figures"
    )
    v.add_argument("--case-dir", type=Path, required=True)
    v.add_argument("--results", type=Path, required=True)
    v.add_argument("-o", "--out", type=Path)
    v.add_argument(
        "--energy",
        action="store_true",
        help="annual (duration-weighted) energy, losses and prices instead",
    )
    v.add_argument(
        "--substations",
        nargs="*",
        default=[],
        help="buses whose mean price is reported (with --energy)",
    )
    args = parse_args_checked(ap, argv)
    logging.basicConfig(level=logging.INFO if args.verbose else logging.WARNING)
    if args.cmd == "build":
        cfg = bd.StudyConfig.load(args.config, args.data_root)
        if args.variant:
            cfg.variant = args.variant
        if args.name:
            cfg.name = args.name
        if args.no_geo:
            cfg.geo = False
        if args.blocks_csv:
            cfg.blocks_csv = args.blocks_csv
        if args.include_planned:
            cfg.include_planned = True
        if args.spill_om_cost is not None:
            cfg.spill_om_cost = args.spill_om_cost
        res = bd.build(cfg)
        bd.write(res, args.out, parquet=args.parquet, compress_csv=args.compress_csv)
        print(res.feeders.round(2).to_string(index=False))
        print(json.dumps(res.calibration, indent=1))
    elif args.cmd == "blocks":
        write_blocks(args)
    elif args.cmd == "inventory":
        inventory_summary(args.parquet, args.company_id).to_csv(args.out, index=False)
    elif args.cmd == "lv":
        tx = read_transformers(args.transformers)
        empalme_aggregates(args.empalmes, tx).to_csv(args.out, index=False)
    else:
        if args.energy:
            planning = load_json(va.find_case_json(args.case_dir))
            rep = va.energy_summary(planning, args.results, args.substations)
        else:
            rep = va.validate(args.case_dir, args.results)
        text = json.dumps(rep, indent=1)
        if args.out:
            args.out.write_text(text, encoding="utf-8")
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())

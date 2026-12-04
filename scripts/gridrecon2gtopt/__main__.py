# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI: ``python -m gridrecon2gtopt {build,inventory,lv,validate}``."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gridrecon2gtopt import build as bd
from gridrecon2gtopt import validate as va
from gridrecon2gtopt.lv import empalme_aggregates
from gridrecon2gtopt.sources import inventory_summary, read_transformers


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
    args = ap.parse_args(argv)
    logging.basicConfig(level=logging.INFO if args.verbose else logging.WARNING)
    if args.cmd == "build":
        cfg = bd.StudyConfig.load(args.config, args.data_root)
        if args.variant:
            cfg.variant = args.variant
        if args.name:
            cfg.name = args.name
        res = bd.build(cfg)
        bd.write(res, args.out, parquet=args.parquet)
        print(res.feeders.round(2).to_string(index=False))
        print(json.dumps(res.calibration, indent=1))
    elif args.cmd == "inventory":
        inventory_summary(args.parquet, args.company_id).to_csv(args.out, index=False)
    elif args.cmd == "lv":
        tx = read_transformers(args.transformers)
        empalme_aggregates(args.empalmes, tx).to_csv(args.out, index=False)
    else:
        if args.energy:
            case_json = next(
                p
                for p in sorted(args.case_dir.glob("*.json"))
                if p.name != "calibration.json"
            )
            planning = json.loads(case_json.read_text(encoding="utf-8"))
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

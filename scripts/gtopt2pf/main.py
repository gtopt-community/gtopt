# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of ``gtopt2pf``.

Example::

    gtopt2pf cases/ieee_14b/ieee_14b.json -o ieee14.dgs --default-kv 138
    gtopt2pf case.json -o case.dgs --output-dir case/output --block 1,1,5
    gtopt2pf case.json -o case.dgs --dgs-version 5 --report case_pf.json
"""

from __future__ import annotations

import argparse
import json
import logging
import sys
from pathlib import Path

from gtopt_config import add_common_arguments, configure_logging
from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.check_options import parse_args_checked

from gtopt2pf.dgs import to_dgs
from gtopt2pf.dgs_writer import DEFAULT_VERSION, normalize_version
from gtopt2pf.network import (
    ExportOptions,
    build_network,
    network_summary,
    select_block,
)
from gtopt2pf.results import read_operating_point

logger = logging.getLogger(__name__)


def parse_block(spec: str) -> tuple[int | None, int | None, int]:
    """``"s,t,b"`` -> (scenario, stage, block) UIDs; ``"b"`` -> block only."""
    parts = [p.strip() for p in spec.split(",")]
    try:
        values = [int(p) for p in parts]
    except ValueError as exc:
        raise argparse.ArgumentTypeError(
            f"--block expects 'scenario,stage,block' or 'block' UIDs: {spec!r}"
        ) from exc
    if len(values) == 1:
        return None, None, values[0]
    if len(values) == 3:
        return values[0], values[1], values[2]
    raise argparse.ArgumentTypeError(
        f"--block expects 'scenario,stage,block' or 'block' UIDs: {spec!r}"
    )


def build_parser() -> argparse.ArgumentParser:
    """Argument parser of ``gtopt2pf``."""
    p = argparse.ArgumentParser(
        prog="gtopt2pf",
        description=(
            "Export the electrical network of a gtopt case (buses, lines, "
            "transformers, generators, loads, shunts) as a DIgSILENT "
            "PowerFactory DGS file, optionally with the dispatch of one "
            "solved block as the load-flow operating point."
        ),
    )
    p.add_argument("case", type=Path, help="gtopt planning JSON")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="DGS file to write (default: <case stem>.dgs next to the case)",
    )
    p.add_argument(
        "--output-dir",
        type=Path,
        default=None,
        metavar="DIR",
        help=(
            "gtopt output directory of the solved case: generator set-points, "
            "served load and DC-link flows of --block become the operating point"
        ),
    )
    p.add_argument(
        "--block",
        type=parse_block,
        default=None,
        metavar="S,T,B",
        help=(
            "scenario,stage,block UIDs (or a block UID) of the exported "
            "operating point; schedules (pmax, lmax, tmax, ...) are read at "
            "that block (default: the first one)"
        ),
    )
    p.add_argument(
        "--dgs-version",
        default=DEFAULT_VERSION,
        help="DGS format version: 7 (default), 6 or 5",
    )
    p.add_argument(
        "--default-kv",
        type=float,
        default=110.0,
        help=(
            "nominal voltage [kV] of buses without 'voltage' and without a kV "
            "in their name (default: 110); per-unit impedances are scaled to it"
        ),
    )
    p.add_argument(
        "--base-mva",
        type=float,
        default=100.0,
        help="system base [MVA] of per-unit impedances (default: 100)",
    )
    p.add_argument(
        "--frequency",
        type=float,
        default=50.0,
        help="nominal frequency [Hz] (default: 50)",
    )
    p.add_argument(
        "--dc-link-mode",
        choices=("genstat", "skip"),
        default="genstat",
        help=(
            "lines without reactance (DC links): 'genstat' = two static "
            "generators injecting -/+ the flow (default), 'skip' = not exported"
        ),
    )
    p.add_argument(
        "--skip-gen-type",
        action="append",
        default=None,
        metavar="TYPE",
        help=(
            "generator 'type' not exported (repeatable; default: falla, the "
            "unserved-energy units of PLP cases)"
        ),
    )
    p.add_argument(
        "--encoding",
        default="utf-8-sig",
        help="file encoding (default: utf-8-sig, as PowerFactory 2024; or cp1252)",
    )
    p.add_argument(
        "--report",
        type=Path,
        default=None,
        help="also write a JSON report (counts, skipped elements, notes)",
    )
    add_common_arguments(p)
    return p


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    configure_logging(args)
    try:
        version = normalize_version(args.dgs_version)
        case = GtoptCase.load(args.case)
        scenario, stage, block = args.block or (None, None, None)
        opts = ExportOptions(
            base_mva=args.base_mva,
            default_kv=args.default_kv,
            frequency_hz=args.frequency,
            scenario=scenario,
            stage=stage,
            block=block,
            dc_link_mode=args.dc_link_mode,
            skip_generator_types=tuple(args.skip_gen_type or ("falla",)),
        )
        point = None
        if args.output_dir is not None:
            at = select_block(case, opts)
            grid = case.grid
            point = read_operating_point(
                args.output_dir,
                grid.scenario_uids[at.scenario],
                grid.stages[at.stage].uid,
                grid.block_uids[at.block],
            )
        net = build_network(case, opts, point)
    except (OSError, ValueError) as exc:
        print(f"gtopt2pf: {exc}", file=sys.stderr)
        return 1
    out = args.output or args.case.with_suffix(".dgs")
    doc = to_dgs(net, version)
    doc.save(out, encoding=args.encoding)
    summary = network_summary(net)
    summary["dgs_version"] = version
    summary["classes"] = doc.counts()
    if args.report is not None:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        with args.report.open("w", encoding="utf-8") as fh:
            json.dump(summary, fh, indent=2)
            fh.write("\n")
    print(
        f"wrote {out}: DGS {version}, {summary['buses']} buses, "
        f"{summary['lines']} lines, {summary['transformers']} transformers, "
        f"{summary['generators_sync'] + summary['generators_static']} generators, "
        f"{summary['loads']} loads ({net.point}); "
        f"{len(net.skipped)} element(s) skipped"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

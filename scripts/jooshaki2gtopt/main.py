# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``jooshaki2gtopt`` (``python -m jooshaki2gtopt``).

Convert a Jooshaki et al. reliability workbook (IEEE DataPort tj2p-6t88,
qhq1-gp87, 79a7-3x76, bphe-9e34) into a gtopt planning that values
EENS, SAIDI and SAIFI (``model_options.reliability_mode =
"radial_flow"``)::

    jooshaki2gtopt "24-Node.xlsx" -o dep_rel_24n.json

Closed-form indices of a given configuration (no solver), e.g. the
switched-off sections of TSG 2020 Table V::

    jooshaki2gtopt "24-Node.xlsx" --fmea --open-branches l1,l3,l5

See docs/scripts/jooshaki2gtopt.md.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.element_options import ElementListAction

from .build import BuildOptions, build_planning
from .fmea import fmea, remove_switches
from .reader import LAYOUTS, WorkbookError, read_workbook


def _ohm_pair(text: str) -> tuple[float, float]:
    parts = text.split(",")  # a CLI pair "R,X", not CSV data
    if len(parts) != 2:
        raise argparse.ArgumentTypeError("expected R,X (ohm/km)")
    try:
        return float(parts[0]), float(parts[1])
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


def make_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    ap = argparse.ArgumentParser(
        prog="jooshaki2gtopt",
        description="Jooshaki reliability workbooks (IEEE DataPort) -> gtopt "
        "LinDistFlow planning with EENS / SAIDI / SAIFI",
    )
    ap.add_argument("workbook", type=Path, help="the .xlsx file")
    ap.add_argument("-o", "--output", type=Path, help="planning JSON (default stdout)")
    ap.add_argument(
        "--layout",
        choices=("auto", *LAYOUTS),
        default="auto",
        help="workbook layout (DataPort family); auto: from the sheet names "
        "(default: %(default)s)",
    )
    ap.add_argument("--name", help="system name (default: the file name)")
    ap.add_argument(
        "--open-branches",
        action=ElementListAction,
        default=[],
        help="sections left out (out of service), comma-separated names "
        "(l<k> for numbered branches), repeatable",
    )
    ap.add_argument(
        "--substations",
        action=ElementListAction,
        default=[],
        help="substation node names (default: from the workbook)",
    )
    ap.add_argument(
        "--switchable",
        choices=("all", "none"),
        default="all",
        help="all: every section switchable (reconfiguration, default); "
        "none: sections fixed in service",
    )
    ap.add_argument(
        "--ties",
        choices=("open", "switchable"),
        default="open",
        help="tie lines: left out (default) or switchable lines",
    )
    ap.add_argument(
        "--objective",
        choices=("auto", "weights", "scheme"),
        default="auto",
        help="weights: min w·(EENS+SAIDI+SAIFI); scheme: the workbook's "
        "five-zone reward-penalty scheme; auto: scheme when present",
    )
    ap.add_argument("--eens-weight", type=float, help="EENS cost [$/MWh]")
    ap.add_argument("--saidi-weight", type=float, help="[$/yr per h/(cust·yr)]")
    ap.add_argument("--saifi-weight", type=float, help="[$/yr per int./(cust·yr)]")
    ap.add_argument(
        "--repair-time-per-km",
        type=float,
        help="override every repair time [h per km of section]",
    )
    ap.add_argument(
        "--switching-time",
        type=float,
        default=0.0,
        help="switching time [h] of sections without one (default 0)",
    )
    ap.add_argument(
        "--no-switches",
        action="store_true",
        help="no sectionalizing switch: a fault interrupts its whole feeder "
        "until the repair (switching time = repair time), Case III of "
        "TSG 2021",
    )
    ap.add_argument("--kv", type=float, default=20.0, help="line voltage [kV]")
    ap.add_argument(
        "--ohm-per-km",
        type=_ohm_pair,
        default=(0.3, 0.35),
        help="R,X [ohm/km] (the workbooks have no impedances; default 0.3,0.35)",
    )
    ap.add_argument("--rating-mw", type=float, help="line rating [MW] (2 x load)")
    ap.add_argument(
        "--upstream-form",
        choices=("feeder_label", "first_branch"),
        default="feeder_label",
        help="model_options.reliability_upstream_form: feeder_label (feeder "
        "totals down the tree) or first_branch (TSG 2020 path form, small "
        "networks only); default: %(default)s",
    )
    ap.add_argument(
        "--fmea",
        action="store_true",
        help="print the closed-form indices of the configuration with "
        "--open-branches open (JSON) instead of the planning",
    )
    return ap


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    ns = parse_args_checked(make_parser(), argv)
    try:
        net = read_workbook(ns.workbook, ns.layout)
        if ns.name:
            net.name = ns.name
        if ns.no_switches:
            remove_switches(net, ns.repair_time_per_km)
        if ns.fmea:
            idx = fmea(
                net,
                set(ns.open_branches),
                repair_time_per_km=ns.repair_time_per_km,
                substations=list(ns.substations) or None,
            )
            out = {
                "eens_mwh_per_yr": idx.eens,
                "saidi_h_per_cust_yr": idx.saidi,
                "saifi_int_per_cust_yr": idx.saifi,
            }
        else:
            out = build_planning(
                net,
                BuildOptions(
                    switchable=ns.switchable,
                    ties=ns.ties,
                    open_branches=tuple(ns.open_branches),
                    objective=ns.objective,
                    eens_weight=ns.eens_weight,
                    saidi_weight=ns.saidi_weight,
                    saifi_weight=ns.saifi_weight,
                    repair_time_per_km=ns.repair_time_per_km,
                    switching_time=ns.switching_time,
                    substations=tuple(ns.substations),
                    kv=ns.kv,
                    ohm_per_km=ns.ohm_per_km,
                    rating_mw=ns.rating_mw,
                    upstream_form=ns.upstream_form,
                ),
            )
    except (WorkbookError, ValueError) as exc:
        print(f"jooshaki2gtopt: error: {exc}", file=sys.stderr)
        return 2
    text = json.dumps(out, indent=2) + "\n"
    if ns.output:
        ns.output.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0

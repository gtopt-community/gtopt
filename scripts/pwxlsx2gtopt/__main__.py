# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI of the PowerWorld record-dump xlsx → gtopt converter.

Usage::

    pwxlsx2gtopt "power system data.xlsx" -o out/                 # OPF case
    pwxlsx2gtopt data.xlsx --operating-point powerworld --reference -o out/
    pwxlsx2gtopt data.xlsx --legacy-profile tscopf --gams model.gms \\
        --dynamics -o out/                                          # TSCOPF point
"""

from __future__ import annotations

import argparse
import json
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_shared import case_credential
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_demand_fail_cost_argument,
    add_legacy_profile_argument,
    add_scale_objective_argument,
    apply_legacy_profile,
)

from pwxlsx2gtopt._case import OPERATING_POINTS, CaseOptions, build_case, write_case
from pwxlsx2gtopt._dynamics import build_dynamics, read_dispatch
from pwxlsx2gtopt._gams import read_gams
from pwxlsx2gtopt._reader import WorkbookError, read_workbook
from pwxlsx2gtopt._reference import (
    compare_gtopt,
    dc_power_flow,
    deviation,
    write_reference,
)

logger = logging.getLogger("pwxlsx2gtopt")

#: ``--legacy-profile`` toggles: the TSCOPF operating point of the GAMS
#: model of IEEE DataPort jmrt-dh93 (Aghahassani et al., IEEE Access 2022).
LEGACY_PROFILES: dict[str, list[LegacyToggle]] = {
    "tscopf": [
        LegacyToggle(
            "use_genfactor",
            True,
            "available capacity Max MW × genfactor",
            ("--use-genfactor",),
        ),
        LegacyToggle(
            "wind_fraction",
            0.25,
            "wind units fixed at 25 %% of Max MW",
            ("--wind-fraction",),
        ),
        LegacyToggle(
            "line_rating",
            2500.0,
            "every line rated 2500 MVA (|I| ≤ 25 p.u.)",
            ("--line-rating",),
        ),
        LegacyToggle(
            "power_factor", 0.95, "loads at power factor 0.95", ("--power-factor",)
        ),
        LegacyToggle("vmin", 0.9, "voltage band 0.90", ("--vmin",)),
        LegacyToggle("vmax", 1.05, "to 1.05 p.u.", ("--vmax",)),
    ],
}


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of the ``pwxlsx2gtopt`` console script."""
    p = argparse.ArgumentParser(
        prog="pwxlsx2gtopt",
        description=(
            "Convert a PowerWorld record-dump workbook (Bus / Line / Gen / "
            "Load / Area Records sheets, optional 'Power Flows' Pout report) "
            "into a gtopt case; optionally the gtopt-dynamics inputs of a "
            "transient check."
        ),
    )
    p.add_argument("input", type=Path, help="PowerWorld record-dump .xlsx")
    p.add_argument(
        "-o", "--output-dir", type=Path, default=Path("."), help="output directory"
    )
    p.add_argument("--name", default=None, help="case name (default: input stem)")
    p.add_argument(
        "--operating-point",
        choices=OPERATING_POINTS,
        default="opf",
        help=(
            "opf: economic dispatch of the records (default); powerworld: "
            "the solved Pout base case as fixed injections plus a slack "
            "unit (power-flow check)"
        ),
    )
    p.add_argument(
        "--slack-bus",
        type=int,
        default=None,
        metavar="BUS",
        help="reference (slack) bus number (default: largest unit / injection)",
    )
    p.add_argument(
        "--gams",
        type=Path,
        default=None,
        metavar="FILE",
        help=(
            "GAMS model file whose DATA blocks give the bus loads (Pl, Ql), "
            "shunts (from the Y matrix) and machine data (H, D, x'd); the "
            "equations are never read"
        ),
    )
    p.add_argument(
        "--use-genfactor",
        action="store_true",
        default=False,
        help="available capacity = Max MW × the genfactor column",
    )
    p.add_argument(
        "--wind-fraction",
        type=float,
        default=None,
        metavar="F",
        help="fix every wind unit at F × Max MW (default: dispatchable)",
    )
    p.add_argument(
        "--line-rating",
        type=float,
        default=None,
        metavar="MVA",
        help="rate every line at MVA (default: Lim A, 0 = unlimited)",
    )
    p.add_argument(
        "--power-factor",
        type=float,
        default=None,
        metavar="PF",
        help="reactive loads at power factor PF (default: the records' Mvar)",
    )
    p.add_argument("--vmin", type=float, default=None, help="bus |V| floor [p.u.]")
    p.add_argument("--vmax", type=float, default=None, help="bus |V| cap [p.u.]")
    p.add_argument(
        "--flat-vset",
        type=float,
        default=None,
        metavar="V",
        help="voltage set point of every unit (default: Set Volt; 1.0 at powerworld)",
    )
    p.add_argument(
        "--ac-check",
        choices=("report", "derate"),
        default=None,
        help="add model_options.ac_check (AC power flow of every block)",
    )
    add_scale_objective_argument(p)
    add_demand_fail_cost_argument(p)
    add_legacy_profile_argument(
        p, profiles=LEGACY_PROFILES, alias=None, alias_dest=None
    )
    p.add_argument(
        "--reference",
        action="store_true",
        help=(
            "also write the PowerWorld base-case tables (powerworld_buses.csv, "
            "powerworld_flows.csv) and log the independent DC power-flow check"
        ),
    )
    p.add_argument(
        "--compare",
        type=Path,
        default=None,
        metavar="DIR",
        help="compare a gtopt output DIR of the powerworld case with Pout and exit",
    )
    p.add_argument(
        "--dynamics",
        action="store_true",
        help="also write the gtopt-dynamics inputs (needs --gams)",
    )
    p.add_argument(
        "--dynamics-dir",
        type=Path,
        default=None,
        metavar="DIR",
        help="directory of the gtopt-dynamics files (default: --output-dir)",
    )
    p.add_argument(
        "--dispatch-from",
        type=Path,
        default=None,
        metavar="DIR",
        help="gtopt output DIR whose block-1 dispatch the dynamics start from",
    )
    p.add_argument(
        "--fault-time",
        type=float,
        default=0.1,
        metavar="S",
        help="fault time of the dynamics event list [s] (default: %(default)s)",
    )
    case_credential.add_case_credential_arguments(p)
    add_log_level_argument(p)
    return p


def _options(args: argparse.Namespace) -> CaseOptions:
    return CaseOptions(
        name=args.name or args.input.stem.replace(" ", "_"),
        operating_point=args.operating_point,
        slack_bus=args.slack_bus,
        use_genfactor=args.use_genfactor,
        wind_fraction=args.wind_fraction,
        line_rating_mva=args.line_rating,
        power_factor=args.power_factor,
        vmin_pu=args.vmin,
        vmax_pu=args.vmax,
        flat_vset=args.flat_vset,
        ac_check=args.ac_check,
        scale_objective=args.scale_objective,
        demand_fail_cost=args.demand_fail_cost,
        gams=read_gams(args.gams) if args.gams else None,
    )


def _validate(args: argparse.Namespace) -> str | None:
    """The option checks that need no input (``--check-options``)."""
    if args.dynamics and args.gams is None:
        return "--dynamics needs --gams (machine data)"
    return None


def _write_json(path: Path, data: object) -> Path:
    with path.open("w", encoding="utf-8") as fh:
        json.dump(data, fh, indent=2)
        fh.write("\n")
    return path


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    parser = make_parser()

    def resolve(a: argparse.Namespace) -> None:
        apply_legacy_profile(
            a,
            LEGACY_PROFILES,
            alias_dest=None,
            alias_flag=None,
            argv=list(argv) if argv is not None else None,
        )

    # the --legacy-profile toggles resolve before --check-options prints
    args = parse_args_checked(parser, argv, resolve=resolve, validate=_validate)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    if (msg := _validate(args)) is not None:
        parser.error(msg)
    case_credential.configure(args)
    try:
        book = read_workbook(args.input)
        opts = _options(args)
        case = build_case(book, opts)
    except (WorkbookError, ValueError, OSError) as exc:
        logger.error("%s", exc)
        return 2
    if args.compare is not None:
        try:
            dev = compare_gtopt(book, case, args.compare)
        except OSError as err:
            logger.error("%s", err)
            return 2
        print(
            f"max |Δθ| = {dev.angle_deg:.4f} deg (bus {dev.angle_bus}), "
            f"max |ΔP| = {dev.flow_mw:.4f} MW ({dev.flow_line})"
        )
        return 0
    out = args.output_dir
    path = write_case(case, out, credential=args.case_credential)
    print(path)
    if args.reference and book.pout:
        for p in write_reference(book, out):
            print(p)
        slack = next(
            b["uid"] for b in case["system"]["bus_array"] if "reference_theta" in b
        )
        dev = deviation(book, *dc_power_flow(book, slack, opts.s_base))
        logger.info(
            "independent DC power flow vs Pout: max |Δθ| %.4f deg (bus %d), "
            "max |ΔP| %.4f MW (%s)",
            dev.angle_deg,
            dev.angle_bus,
            dev.flow_mw,
            dev.flow_line,
        )
    if args.dynamics and opts.gams is not None:  # --gams checked above
        try:
            dispatch = (
                read_dispatch(args.dispatch_from, case) if args.dispatch_from else None
            )
        except OSError as exc:
            logger.error("%s", exc)
            return 2
        net, dyn, ref = build_dynamics(
            book, opts, opts.gams, dispatch, fault_time=args.fault_time
        )
        dyn_dir = args.dynamics_dir or out
        dyn_dir.mkdir(parents=True, exist_ok=True)
        for suffix, data in (
            ("net.json", net),
            ("dyn.json", dyn),
            ("tscopf_reference.json", ref),
        ):
            print(_write_json(dyn_dir / f"{opts.name}.{suffix}", data))
    return 0


if __name__ == "__main__":
    sys.exit(main())

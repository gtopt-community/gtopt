# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI entry-point for ``gtopt2opendss``."""

from __future__ import annotations


import argparse
import json
import logging
import sys
from pathlib import Path
from typing import Any

from gtopt_config import add_color_argument
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.gtopt_binary import find_gtopt_binary, not_found_hint
from gtopt_shared.check_options import parse_args_checked

from . import slp
from .convert import planning_to_dss, read_dispatch
from .tighten import tighten_vmax, tighten_vmin

__version__ = "0.1.0"

_DESCRIPTION = """\
Write a gtopt planning JSON (and optionally its solved dispatch) as an
OpenDSS script, so OpenDSS can run an AC power flow of the network and
dispatch gtopt optimised.

Lines become Line or Transformer objects (ohm, tap_ratio), demands
constant-PQ Loads, generators fixed Generators, bus
shunts (line charging, capacitor banks) Capacitors; the slack bus is the Vsource.  With --results the
solved load/generation/qgen/tap values of --block are used;
--solve runs the AC power flow through opendssdirect.py (optional
dependency) and, with --results from a LinDistFlow run, prints the
voltage and loss errors of gtopt against OpenDSS.
"""

_EPILOG = """\
Examples:
  gtopt2opendss ieee13/ieee13.json -o ieee13.dss
  gtopt2opendss slp ieee13/ieee13.json -w work   # AC sequential LP
  gtopt2opendss ieee13/ieee13.json --results ieee13/output --block 1 --solve
"""


def make_parser() -> argparse.ArgumentParser:
    """Build the argparse parser for ``gtopt2opendss``."""
    parser = argparse.ArgumentParser(
        prog="gtopt2opendss",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG,
    )
    parser.add_argument("planning", type=Path, help="gtopt planning JSON")
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="output .dss file (default: <planning stem>.dss)",
    )
    parser.add_argument(
        "-r",
        "--results",
        type=Path,
        default=None,
        help="gtopt output directory with the solved dispatch",
    )
    parser.add_argument(
        "-b",
        "--block",
        type=int,
        default=1,
        help="1-based flat block index to export (default: 1)",
    )
    parser.add_argument(
        "--frequency",
        type=float,
        default=60.0,
        help="base frequency [Hz] (default: 60)",
    )
    parser.add_argument(
        "--solve",
        action="store_true",
        help="solve the AC power flow with opendssdirect.py",
    )
    parser.add_argument(
        "--tighten",
        type=Path,
        default=None,
        metavar="OUT.json",
        help="with --solve and --results: write the planning with vmin_pu "
        "raised by the LinDistFlow-minus-AC voltage gap at every bus where AC "
        "is lower (iterative AC tightening; re-solve gtopt with OUT.json)",
    )
    parser.add_argument(
        "--tighten-extra",
        type=float,
        default=0.0,
        help="extra vmin margin [p.u.] added by --tighten (default: 0)",
    )
    parser.add_argument(
        "--tighten-vmax",
        action="store_true",
        help="with --tighten: also lower vmax_pu by the AC-minus-LinDistFlow "
        "gap where AC is higher (overvoltage: regulator boost, reverse flow)",
    )
    parser.add_argument(
        "-l",
        "--log-level",
        default="INFO",
        choices=("DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"),
        help="logging level (default: INFO)",
    )
    add_color_argument(parser)
    parser.add_argument(
        "-V", "--version", action="version", version=f"%(prog)s {__version__}"
    )
    return parser


def gtopt_vsq(planning: dict[str, Any], results: Path, block: int) -> dict[str, float]:
    """Bus squared voltages ``w`` of a LinDistFlow run (empty if absent)."""
    from gtopt_shared.case_reader import TimeGrid  # noqa: PLC0415
    from gtopt_shared.results_reader import GtoptResults  # noqa: PLC0415

    res = GtoptResults(results, TimeGrid.from_planning(planning))
    if not res.has("Bus", "vsq_sol"):
        return {}
    out = {}
    for bus in planning["system"].get("bus_array", []):
        out[str(bus["name"])] = float(
            res.block_of("Bus", "vsq_sol", bus["uid"])[0, block]
        )
    return out


def run(args: argparse.Namespace) -> int:
    """Execute the export for parsed *args*; return the exit code."""
    try:
        planning = load_case_planning(args.planning)
    except (OSError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    block = args.block - 1
    dispatch = read_dispatch(planning, args.results, block) if args.results else None
    script = planning_to_dss(
        planning, block=block, dispatch=dispatch, frequency=args.frequency
    )
    out = args.output or args.planning.with_suffix(".dss")
    out.write_text(script, encoding="utf-8")
    logging.getLogger(__name__).info("wrote %s", out)
    if not args.solve:
        return 0
    from . import ac  # noqa: PLC0415

    try:
        engine = ac.load_engine()
    except ImportError:
        print(
            "error: --solve needs opendssdirect.py (pip install opendssdirect.py)",
            file=sys.stderr,
        )
        return 1
    sol = ac.solve_file(out, engine)
    print(f"converged    : {sol.converged}")
    print(f"losses       : {sol.losses_kw:.4f} kW  {sol.losses_kvar:.4f} kvar")
    print(f"source       : {sol.source_kw:.4f} kW  {sol.source_kvar:.4f} kvar")
    print(
        f"vmin / vmax  : {min(sol.vpu.values()):.5f} / {max(sol.vpu.values()):.5f} pu"
    )
    if args.results:
        vsq = gtopt_vsq(planning, args.results, block)
        if vsq:
            vpu_ldf = ac.vpu_from_vsq(vsq)
            cmp = ac.compare_voltages(vpu_ldf, sol)
            print(
                f"gtopt vs AC  : max |dV| {cmp.max_abs_dv:.5f} pu at {cmp.worst_bus}, "
                f"mean {cmp.mean_abs_dv:.5f} pu over {cmp.n_buses} buses"
            )
            if args.tighten:
                changed = tighten_vmin(
                    planning, vpu_ldf, sol.vpu, extra=args.tighten_extra
                )
                if args.tighten_vmax:
                    lowered = tighten_vmax(
                        planning, vpu_ldf, sol.vpu, extra=args.tighten_extra
                    )
                    print(f"tightened    : vmax_pu lowered at {len(lowered)} buses")
                args.tighten.write_text(json.dumps(planning, indent=2))
                print(f"tightened    : vmin_pu raised at {len(changed)} buses")
    return 0 if sol.converged else 1


_SLP_DESCRIPTION = """\
AC sequential LP ("ac_slp"): iterate gtopt's LinDistFlow solution to AC
feasibility with OpenDSS as the AC oracle.  Each iteration solves gtopt,
runs the AC power flow of its dispatch per block, and feeds the terms
LinDistFlow drops back as per-line / per-block constants (full-DistFlow
voltage-drop offset, active and reactive series losses, capacitor
injection at the AC voltage) until the LP voltages match AC.  With
expansion candidates the first (MIP) plan is fixed and the loop runs on
the LP (--resolve-mip re-solves the MIP every iteration).
"""


def make_slp_parser() -> argparse.ArgumentParser:
    """Parser of ``gtopt2opendss slp``."""
    parser = argparse.ArgumentParser(
        prog="gtopt2opendss slp",
        description=_SLP_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Example:\n  gtopt2opendss slp vad.json -w work --solver cplex "
        "-o vad_ac.json --report slp.json\n",
    )
    parser.add_argument("planning", type=Path, help="gtopt planning JSON (LinDistFlow)")
    parser.add_argument(
        "-w", "--workdir", type=Path, required=True, help="directory of the runs"
    )
    parser.add_argument(
        "--gtopt", default=None, help="gtopt binary (default: $GTOPT_BIN or PATH)"
    )
    parser.add_argument("--solver", default=None, help="gtopt --solver")
    parser.add_argument("--mip-gap", type=float, default=None, help="gtopt --mip-gap")
    parser.add_argument(
        "--gtopt-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="extra gtopt argument (repeatable)",
    )
    parser.add_argument("--max-iter", type=int, default=8, help="max iterations (8)")
    parser.add_argument(
        "--tol-v", type=float, default=1e-4, help="max |V_ldf - V_ac| [p.u.] (1e-4)"
    )
    parser.add_argument(
        "--tol-obj", type=float, default=1e-4, help="relative objective change (1e-4)"
    )
    parser.add_argument(
        "--blocks",
        default="all",
        help='AC-checked blocks: "all" (default), "peak" or 1-based list "1,13,19"',
    )
    parser.add_argument(
        "--loss-mode",
        choices=slp.LOSS_MODES,
        default="ac",
        help="ac: AC losses replace the loss PWL (default); model: keep the PWL "
        "and book the AC - PWL difference",
    )
    parser.add_argument(
        "--no-q-loss", action="store_true", help="no reactive loss term"
    )
    parser.add_argument(
        "--no-drop-offset", action="store_true", help="no voltage-drop offset"
    )
    parser.add_argument(
        "--no-capacitor-vsq",
        action="store_true",
        help="keep capacitor injections at vmin^2",
    )
    parser.add_argument(
        "--damping", type=float, default=1.0, help="under-relaxation in (0, 1] (1)"
    )
    parser.add_argument(
        "--resolve-mip",
        action="store_true",
        help="re-solve the MIP each iteration (default: fix the first plan)",
    )
    parser.add_argument(
        "--operational",
        choices=slp.OPERATIONAL_MODES,
        default="relax",
        help="fixed plan: relax (default) or keep the discrete taps / "
        "capacitor steps / switches",
    )
    parser.add_argument(
        "-o", "--output", type=Path, default=None, help="final planning JSON"
    )
    parser.add_argument(
        "--report", type=Path, default=None, help="iteration report JSON"
    )
    parser.add_argument("--frequency", type=float, default=60.0, help="Hz (60)")
    parser.add_argument(
        "-l",
        "--log-level",
        default="INFO",
        choices=("DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"),
        help="logging level (default: INFO)",
    )
    return parser


def _parse_blocks(text: str) -> str | list[int]:
    if text in ("all", "peak"):
        return text
    return [int(t) - 1 for t in text.split(",") if t.strip()]


def run_slp_cli(args: argparse.Namespace, engine: Any = None) -> int:
    """Execute ``gtopt2opendss slp``; return the exit code."""

    try:
        planning = load_case_planning(args.planning)
    except (OSError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    gtopt = args.gtopt or find_gtopt_binary()
    if not gtopt:
        print(
            "error: no gtopt binary: pass --gtopt or " + not_found_hint(),
            file=sys.stderr,
        )
        return 1
    if engine is None:
        from . import ac  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

        try:
            engine = ac.load_engine()
        except ImportError:
            print(
                "error: slp needs opendssdirect.py (pip install opendssdirect.py)",
                file=sys.stderr,
            )
            return 1
    extra = list(args.gtopt_arg)
    if args.solver:
        extra += ["--solver", args.solver]
    if args.mip_gap is not None:
        extra += ["--mip-gap", str(args.mip_gap)]
    opts = slp.SlpOptions(
        max_iter=args.max_iter,
        tol_v=args.tol_v,
        tol_obj=args.tol_obj,
        blocks=_parse_blocks(args.blocks),
        loss_mode=args.loss_mode,
        q_loss=not args.no_q_loss,
        drop_offset=not args.no_drop_offset,
        capacitor_vsq=not args.no_capacitor_vsq,
        damping=args.damping,
        resolve_mip=args.resolve_mip,
        operational=args.operational,
        frequency=args.frequency,
    )

    def show(rec: slp.IterationRecord) -> None:
        print(
            f"it {rec.k}: obj {rec.obj:.6g}  max|dV| {rec.max_dv:.5f} pu at "
            f"{rec.worst_bus} (block {rec.worst_block + 1})  mean {rec.mean_dv:.5f}  "
            f"vmin_ac {rec.vmin_ac:.4f}  solve {rec.solve_s:.1f}s  ac {rec.ac_s:.1f}s",
            flush=True,
        )

    try:
        result = slp.run_slp(
            planning,
            slp.gtopt_solver(gtopt, args.workdir, extra),
            opts,
            engine=engine,
            on_iteration=show,
        )
    except (RuntimeError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    print(
        f"{'converged' if result.converged else 'NOT converged'} after "
        f"{len(result.iterations) - 1} corrected solve(s); plan "
        f"{'changed' if result.plan_changed else 'unchanged'} vs plain LinDistFlow"
    )
    if args.output:
        args.output.write_text(json.dumps(result.planning, indent=1), encoding="utf-8")
    if args.report:
        args.report.write_text(json.dumps(result.to_json(), indent=1), encoding="utf-8")
    return 0 if result.converged else 2


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and run (``gtopt2opendss slp ...`` runs the AC SLP)."""
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "slp":
        sargs = parse_args_checked(make_slp_parser(), argv[1:])
        logging.basicConfig(
            level=getattr(logging, sargs.log_level), format="%(levelname)s %(message)s"
        )
        sys.exit(run_slp_cli(sargs))
    args = parse_args_checked(make_parser(), argv)
    logging.basicConfig(
        level=getattr(logging, args.log_level), format="%(levelname)s %(message)s"
    )
    sys.exit(run(args))


if __name__ == "__main__":
    main()

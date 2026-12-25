# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``ose2gtopt {info,convert,reference}``.

Examples::

    ose2gtopt info  Base-ITD-12024/                  # cases and tables
    ose2gtopt convert Base-ITD-12024/ --case "PNCP Ope Manual" -o case/
    ose2gtopt convert "Archivos OSE2000/" --variant ope -o sic2006/
    ose2gtopt reference Sal/BarSisCMgEta.csv -o reference.parquet
"""

from __future__ import annotations

import argparse
import json
import logging
import re
import resource
import shutil
import subprocess
import sys
from dataclasses import asdict
from collections.abc import Callable, Sequence
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq

from gtopt_config import add_log_level_argument, configure_logging
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_demand_tier_segments_argument,
    add_spill_om_cost_argument,
)
from gtopt_shared.gtopt_binary import require_gtopt_binary
from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS, parse_loss_overflow_cost
from gtopt_shared.check_options import parse_args_checked
from ose2gtopt import __version__
from ose2gtopt.builder import N1_LIMITS, BuildOptions, build_case
from ose2gtopt.cascade import (
    CascadeSpec,
    cascade_options,
    copy_build,
    parse_level_iterations,
    write_level_system,
)
from ose2gtopt.catalog import Catalog, CatalogError, list_cases
from ose2gtopt.database import OseDatabase
from ose2gtopt.flowgate_iterate import FlowgateRound, iterate_flowgates
from ose2gtopt.reduction import LOSS_ENVELOPES, EquivalentOptions
from ose2gtopt.reduce_ose import read_keep_bars, reduce_like_ose, write_ose_reduction
from ose2gtopt.reduce_plp import (
    load_aliases,
    read_plp_network,
    reduce_to_plp,
    write_reduction,
)
from ose2gtopt.binding import binding_lines, write_binding_lines
from ose2gtopt.reference import read_reference
from ose2gtopt.writer import write_case

__all__ = ["main", "make_parser"]

logger = logging.getLogger(__name__)


def _year_month(text: str) -> tuple[int, int]:
    match = re.fullmatch(r"(\d{4})-(\d{1,2})", text.strip())
    if match is None or not 1 <= int(match[2]) <= 12:
        raise argparse.ArgumentTypeError(f"expected YYYY-MM, got {text!r}")
    return int(match[1]), int(match[2])


#: ``--legacy-profile`` toggle sets.  The default (no profile) is the clean
#: formulation; ``ose2000`` keeps the OSE2000 data as published.
LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "ose2000": (
        LegacyToggle(
            "raw_filtration",
            True,
            "Vol2Fil curves as published (jumps, positive at zero volume)",
            ("--raw-filtration",),
        ),
        LegacyToggle(
            "unlimited_line_loss_envelope",
            True,
            "unlimited lines (LinFMax = F) keep OSE2000's losses",
            ("--unlimited-line-loss-envelope", "--no-unlimited-line-loss-envelope"),
        ),
        LegacyToggle(
            "bess_profiles",
            True,
            "BESS as OSE2000's fixed dispatch profiles, not optimised batteries",
            ("--bess-profiles",),
        ),
    ),
}


def apply_profile(args: argparse.Namespace, argv: list[str] | None = None) -> None:
    """Apply the ``--legacy-profile`` toggles not typed explicitly."""
    profile = getattr(args, "legacy_profile", None)
    if profile is None:
        return
    typed = {a.split("=", 1)[0] for a in (sys.argv[1:] if argv is None else argv)}
    for toggle in LEGACY_PROFILES[profile]:
        if not typed & set(toggle.flags):
            setattr(args, toggle.dest, toggle.value)
    logger.info("--legacy-profile %s applied", profile)


def _agreement_list(value: str | None) -> tuple[str, ...]:
    """``--no-irrigation-agreements`` value -> agreement names."""
    if value is None:
        return ()
    names = tuple(v.strip() for v in value.split(",") if v.strip())
    return names or ("all",)


def make_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    parser = argparse.ArgumentParser(
        prog="ose2gtopt",
        description="Convert a CNE OSE2000 hydrothermal database to a gtopt case.",
    )
    parser.add_argument(
        "--version", action="version", version=f"%(prog)s {__version__}"
    )
    add_log_level_argument(parser)
    sub = parser.add_subparsers(dest="command", required=True)

    info = sub.add_parser("info", help="list the cases and the tables of a database")
    info.add_argument("base", type=Path, help="database directory")
    info.add_argument("--case", help="case name or number (case-map layout)")
    info.add_argument("--variant", default="ope", help="ope | opt (flat layout)")

    conv = sub.add_parser("convert", help="write a gtopt planning (JSON + Parquet)")
    conv.add_argument("base", type=Path, help="database directory")
    conv.add_argument("-o", "--output", type=Path, required=True, help="case directory")
    conv.add_argument("--name", help="case name (default: output directory name)")
    conv.add_argument("--case", help="case name or number (default: the last case)")
    conv.add_argument("--variant", default="ope", help="ope | opt (flat layout)")
    conv.add_argument(
        "--method",
        default="sddp",
        choices=("sddp", "monolithic", "cascade"),
        help="sddp (default), monolithic, or cascade: a multi-level SDDP "
        "L0 uninodal -> L1 reduced transport -> L2 reduced with the "
        "--reduce-network options -> L3 full network (L1/L2 need "
        "--reduce-network plp)",
    )
    conv.add_argument(
        "--cascade-levels",
        default="L0,L1,L2,L3",
        metavar="LIST",
        help="--method cascade: the levels to run, e.g. L0,L1,L2 "
        "(default: %(default)s)",
    )
    conv.add_argument(
        "--cascade-iterations",
        default=None,
        metavar="L=N,...",
        help="--method cascade: training-iteration cap per level, e.g. "
        "L0=20,L2=10 (default: L0 and L3 --max-iterations, L1 and L2 half)",
    )
    conv.add_argument(
        "--cascade-forget",
        type=int,
        default=5,
        metavar="N",
        help="--method cascade: a level after L2 (not a relaxation of the "
        "full network) drops L2's inherited cuts after N iterations; levels "
        "after L0 / L1 keep theirs.  -1 keeps L2's cuts too (not exact: the "
        "next level may show LB > UB) (default: %(default)s)",
    )
    conv.add_argument(
        "--last-stage", type=_year_month, help="cut the horizon at YYYY-MM"
    )
    conv.add_argument(
        "--simulations", type=int, help="number of simulations (scenarios)"
    )
    conv.add_argument("--max-iterations", type=int, default=30, help="SDDP iterations")
    conv.add_argument("--no-kirchhoff", action="store_true", help="transport model")
    conv.add_argument("--no-line-losses", action="store_true", help="lossless lines")
    conv.add_argument(
        "--irrigation-fail-cost",
        type=float,
        default=5000.0,
        help="cost of an unmet irrigation minimum flow [$/(m3/s h)]",
    )
    conv.add_argument(
        "--min-volume-cost",
        type=float,
        default=0.0,
        help="> 0: the minimum levels become a soft minimum volume at this "
        "cost [$/hm3] above a hard minimum of zero; 0 (default): hard",
    )
    conv.add_argument(
        "--no-filtration",
        action="store_true",
        help="leave out the Vol2Fil filtration curves (forced outflows that "
        "stay positive at an empty reservoir)",
    )
    conv.add_argument(
        "--raw-filtration",
        action="store_true",
        help="keep the Vol2Fil curves as OSE2000 gives them (default: clean: "
        "a downward jump extends the previous segment, a curve positive at an "
        "empty reservoir goes through the origin below the minimum volume)",
    )
    conv.add_argument(
        "--drop-planned",
        action="store_true",
        help="leave out planned elements (FOpe = F with an entry date).  "
        "Default: they enter on their date (commissioning schedules)",
    )
    conv.add_argument(
        "--bess-profiles",
        action="store_true",
        help="keep OSE2000's fixed BESS dispatch profiles (CenPasParAcu "
        "run-of-river twins).  Default: gtopt batteries from CenEmbParAcu + "
        "EmbDatAcu",
    )
    conv.add_argument(
        "--bess-round-trip-efficiency",
        type=float,
        default=1.0,
        metavar="P",
        help="round-trip efficiency of the converted batteries "
        "(OSE2000 gives none; default: %(default)s)",
    )
    conv.add_argument(
        "--n1-limits",
        choices=N1_LIMITS,
        default="ose",
        help="flow limit of the lines OSE2000 limits by N-1 (LinFN-1 = T): "
        "ose = LinPotN-1, as OSE2000 (default); normal = the normal rating "
        "LinPotMax (sensitivity to the N-1 limits)",
    )
    conv.add_argument(
        "--cap-unlimited-lines",
        action="store_true",
        help="give the lines without an enforced limit (LinFMax = F) their "
        "rating LinPotMax as a hard flow limit.  Default: unlimited, as "
        "OSE2000 models them (losses through loss_envelope = rating)",
    )
    conv.add_argument(
        "--no-irrigation-agreements",
        nargs="?",
        const="all",
        default=None,
        metavar="LIST",
        help="drop the irrigation agreements (comma list such as laja,maule; "
        "empty or 'all' = every one): their virtual units lose the delivery "
        "minimums, the water routing stays (default: agreements on)",
    )
    conv.add_argument(
        "--default-line-rating",
        type=float,
        default=None,
        metavar="MW",
        help="flow limit of a line with no enforced limit and no rating "
        "(default: such a line is unlimited and lossless, listed in a warning)",
    )
    conv.add_argument(
        "--unlimited-line-loss-envelope",
        action=argparse.BooleanOptionalAction,
        default=False,
        help="lines without an enforced limit (LinFMax = F) keep OSE2000's "
        "losses: loss_envelope = their rating (LinPotMax), the loss above it "
        f"at {LOSS_OVERFLOW_EPS} $/MWh, the flow unlimited.  Default: off, "
        "such a line is gtopt's unlimited line (no tmax, lossless, one flow "
        "variable; KVL still holds); on under --legacy-profile ose2000",
    )
    conv.add_argument(
        "--reduce-network",
        choices=("plp", "ose"),
        default=None,
        help="reduce the network: 'plp' keeps one bus per bar of the PLP case "
        "of --plp and folds the other bars onto the nearest kept bus "
        "(reactance), with corridor-equivalent lines; every PLP line keeps a "
        "corridor where the OSE2000 network has one (report: "
        "reduce_plp_report.json).  'ose' keeps the bars of OSE2000's own "
        "reduction configuration (SisEleRdc zone flags, BarFRdc, BarTip = TxT, "
        "plus --keep-bars) and merges the others along BarRdcAso (report: "
        "reduce_ose_report.json).  Default: the full network",
    )
    conv.add_argument(
        "--keep-bars",
        type=Path,
        default=None,
        metavar="CSV",
        help="bars that --reduce-network ose keeps as well (a 'bar' column, "
        "else the first column), e.g. the bars with published prices",
    )
    conv.add_argument(
        "--plp",
        type=Path,
        default=None,
        metavar="DIR",
        help="PLP input directory (plpbar.dat, plpcnfli.dat) for --reduce-network plp",
    )
    conv.add_argument(
        "--plp-bus-aliases",
        type=Path,
        default=None,
        metavar="CSV",
        help="extra PLP bar -> OSE2000 bar matches (columns plp_bus,ose_bus; "
        "empty ose_bus = no counterpart), over the bundled table",
    )
    conv.add_argument(
        "--plp-line-ratings",
        choices=("corridor", "plp"),
        default="corridor",
        help="limits of the equivalent lines of --reduce-network plp: "
        "'corridor' = sum of the OSE2000 members (default), 'plp' = sum of "
        "the PLP lines of the corridor where it has them",
    )
    conv.add_argument(
        "--reduce-equivalent",
        choices=("corridor", "kron"),
        default="kron",
        help="equivalent lines of --reduce-network: 'kron' (default) = Kron (Ward) "
        "reduction of the susceptance matrix: exact PTDF between kept buses, "
        "injections of merged buses moved by participation factor (demands "
        "split), fill-in branches between kept buses; 'corridor' = the "
        "lines between two groups in parallel",
    )
    conv.add_argument(
        "--coupler-limits",
        action="store_true",
        help="--reduce-network: a limited station coupler (X <= 1e-4 pu) "
        "inside a group, in series with one corridor (|PTDF share| >= "
        "--coupler-share), caps that corridor per block at its limit / share "
        "(default: lines inside a group are unmonitored)",
    )
    conv.add_argument(
        "--kron-fill-in-max-x",
        type=float,
        default=None,
        metavar="X",
        help="--reduce-equivalent kron: drop fill-in branches (no line "
        "behind them) with X above X p.u. (100 MVA), largest first, except "
        "bridges and PLP pairs.  An approximation: the report gives the "
        "dropped |B| share and the largest PTDF change (default: keep all)",
    )
    conv.add_argument(
        "--merge-station-couplers",
        action="store_true",
        help="--reduce-network: merge kept buses joined by a station coupler "
        "(X <= 1e-4 pu), which would stay as ~1e-5 pu reduced lines and widen "
        "the X/V^2 range; a limited coupler that can bind (proxy flow over "
        "--limited-lines-threshold, or named by --flowgates FILE) stays",
    )
    conv.add_argument(
        "--flowgates",
        default=None,
        metavar="auto|iterate|FILE",
        help="--reduce-network: each limited line inside a group that can "
        "bind ('auto': proxy flow over --limited-lines-threshold of its "
        "limit, with --limited-lines-margin; or a CSV of lines, e.g. "
        "binding-lines of a full solve) becomes a user constraint on the "
        "reduced line flows, sum PTDF-share * line(c).flow <= its limit per "
        "block, both directions (couplers applied by --coupler-limits "
        "excluded).  'iterate': solve the reduced case with gtopt, add a "
        "flowgate for each line whose reconstructed flow exceeds its limit, "
        "repeat until none does (--flowgate-max-rounds).  Default: none",
    )
    conv.add_argument(
        "--flowgate-seed",
        default=None,
        metavar="auto|FILE",
        help="--flowgates iterate: lines given flowgates before the first "
        "solve (default: none)",
    )
    conv.add_argument(
        "--flowgate-max-rounds",
        type=int,
        default=6,
        metavar="N",
        help="--flowgates iterate: at most N solves (default: %(default)s)",
    )
    conv.add_argument(
        "--flowgate-tolerance",
        type=float,
        default=0.01,
        metavar="F",
        help="--flowgates iterate: a line is violated when its flow exceeds "
        "its limit by more than F of the limit (and 0.1 MW) "
        "(default: %(default)s)",
    )
    conv.add_argument(
        "--gtopt",
        default=None,
        metavar="PATH",
        help="--flowgates iterate: the gtopt binary (default: $GTOPT_BIN, "
        "then this install's gtopt)",
    )
    conv.add_argument(
        "--flowgate-solver",
        default=None,
        metavar="NAME",
        help="--flowgates iterate: gtopt --solver NAME (default: gtopt's)",
    )
    conv.add_argument(
        "--flowgate-injections",
        action="store_true",
        help="--flowgates: add a term per injection the reduction moved from "
        "a merged bus (generator generation, demand load, battery "
        "charge/discharge, coefficient PTDF[l, bus] - PTDF[l, kept bus]), so "
        "the flowgate is exact for every injection in the lossless DC model",
    )
    conv.add_argument(
        "--flowgate-prune",
        type=float,
        default=1e-4,
        metavar="E",
        help="--flowgates: drop terms with |PTDF share| below E (default: %(default)s)",
    )
    conv.add_argument(
        "--coupler-share",
        type=float,
        default=0.95,
        metavar="S",
        help="--coupler-limits: least share of the coupler's flow carried by "
        "one corridor (default: %(default)s)",
    )
    conv.add_argument(
        "--kron-resistance",
        choices=("direct", "complex", "dcloss", "scaled"),
        default="direct",
        help="--reduce-equivalent kron: resistance of the Kron branches.  "
        "'direct' (default) keeps the parallel resistance of a corridor's "
        "member lines (the series resistance through merged buses is lost; "
        "fill-ins are lossless); 'scaled' keeps the members' R/X at the Kron "
        "reactance; 'complex' Kron-reduces 1/(R+jX) and uses Re(Z) for "
        "corridors and fill-ins; 'dcloss' keeps gtopt's DC loss form "
        "sum R f^2 exactly for injections at kept buses (G_red = T'GT, "
        "R = g X_kron^2)",
    )
    conv.add_argument(
        "--equivalent-loss-envelope",
        choices=LOSS_ENVELOPES,
        default="inherit",
        help="--reduce-network: loss-PWL envelope of the lossy equivalents "
        "(corridors of several lines, Kron fill-ins).  'inherit' (default): "
        "the members' / adjacent corridors' envelope; 'proxy': "
        "--equivalent-loss-margin times the largest |flow| of a proportional "
        "dispatch on the reduced network (never above the inherited one), so "
        "the segments cover the flows the equivalent carries",
    )
    conv.add_argument(
        "--equivalent-loss-margin",
        type=float,
        default=1.5,
        metavar="M",
        help="--equivalent-loss-envelope proxy: envelope = M * max |proxy "
        "flow| (default: %(default)s)",
    )
    conv.add_argument(
        "--equivalent-loss-overflow-cost",
        type=parse_loss_overflow_cost,
        default=LOSS_OVERFLOW_EPS,
        metavar="C",
        help="--reduce-network: loss_overflow_cost [$/MWh] of the lossy "
        "equivalents whose flow may pass their loss envelope (unlimited "
        "corridors, Kron fill-ins, --equivalent-loss-envelope proxy): the "
        "price of their loss above the envelope, which is physical loss, "
        "not a limit violation (default: %(default)s, the size of "
        "loss_thermal_cost).  'gtopt' leaves it to gtopt's default, the "
        "demand_fail_cost (the behaviour before 1.4.0)",
    )
    conv.add_argument(
        "--kron-threshold",
        type=float,
        default=0.01,
        metavar="R",
        help="--reduce-equivalent kron drops a fill-in weaker than R "
        "times the smaller self-susceptance of its two buses, except the pairs "
        "of PLP lines and the only path of an island (0 keeps every branch: exact; default 0.01)",
    )
    conv.add_argument(
        "--equivalent-limits",
        choices=("sum", "ptdf"),
        default="sum",
        help="limits of the --reduce-equivalent kron corridors: 'sum' of the "
        "members (default) or 'ptdf' = the corridor flow at which its first "
        "member reaches its limit",
    )
    conv.add_argument(
        "--corridor-capacity",
        choices=("share", "sum"),
        default="share",
        help="limits of the --reduce-network corridor equivalents (without "
        "--equivalent-limits ptdf): 'share' (default) = the corridor flow at "
        "which its first member binds when the flow splits by susceptance "
        "share, or 'sum' of the member limits (optimistic, the old rule)",
    )
    conv.add_argument(
        "--reduce-losses",
        choices=("none", "fold"),
        default="none",
        help="losses of the lines inside each --reduce-network group, which "
        "the equivalent drops: 'none' (default) or 'fold' = estimate them "
        "per stage and block (DC flow of the full network with proportional "
        "dispatch) and add them at the kept bus as a loss demand",
    )
    conv.add_argument(
        "--fold-loss-scale",
        type=float,
        default=1.0,
        metavar="K",
        help="multiply the --reduce-losses fold estimate by K (the "
        "proportional dispatch underestimates concentrated flows; "
        "calibrate K against a full-network solve; default 1)",
    )
    conv.add_argument(
        "--keep-limited-lines",
        default=None,
        metavar="auto|CSV",
        help="EXPERIMENTAL (validated on one small case only). "
        "--reduce-network: keep both ends of the limited lines inside "
        "a group that can bind (station couplers excluded), so that they "
        "stay monitored.  'auto' flags "
        "a line whose flow in a full-network DC flow of a proportional "
        "dispatch (times --limited-lines-margin) reaches "
        "--limited-lines-threshold of its limit in some block; a CSV lists "
        "line names or uids (e.g. from 'ose2gtopt binding-lines' on a "
        "full-network solve)",
    )
    conv.add_argument(
        "--limited-lines-threshold",
        type=float,
        default=0.8,
        metavar="F",
        help="share of the limit that flags a line for "
        "--keep-limited-lines auto (default 0.8)",
    )
    conv.add_argument(
        "--limited-lines-margin",
        type=float,
        default=1.0,
        metavar="M",
        help="multiply the proxy flows of --keep-limited-lines auto by M "
        "(the proportional dispatch underestimates concentrated flows; "
        "default 1)",
    )
    conv.add_argument(
        "--merge-aux-sections",
        action="store_true",
        help="--reduce-network: a kept auxiliary bar ('Ancoa Aux S 500') "
        "joins the group of its main bar ('Ancoa 500') when station jumpers "
        "join them (sections of one substation)",
    )
    conv.add_argument(
        "--legacy-profile",
        choices=tuple(LEGACY_PROFILES),
        default=None,
        help="replicate the OSE2000 model as published, quirks included "
        "(diagnostic reconciliation only).  Default: the clean gtopt "
        "formulation.  Explicit flags override a profile's toggles.  "
        + "  ".join(
            f"Profile '{n}' applies: "
            + "; ".join(f"{t.spelling()}: {t.note}" for t in ts)
            + "."
            for n, ts in LEGACY_PROFILES.items()
        ),
    )
    conv.add_argument(
        "--scale-objective",
        type=float,
        default=1000.0,
        help="model_options.scale_objective",
    )
    add_spill_om_cost_argument(conv)
    # ``--falla-segments first|all`` (default ``first``, as plp2gtopt and
    # sddp2gtopt): gtopt_shared/demand_tiers.py.
    add_demand_tier_segments_argument(conv, dialect="ose")

    bind = sub.add_parser(
        "binding-lines",
        help="the binding lines of a solved gtopt case -> CSV for --keep-limited-lines",
    )
    bind.add_argument("case", type=Path, help="solved gtopt case directory")
    bind.add_argument(
        "--results",
        type=Path,
        default=None,
        help="results directory (default: CASE/results)",
    )
    bind.add_argument(
        "--threshold",
        type=float,
        default=0.99,
        help="a line binds when |flow| >= THRESHOLD x its limit (default 0.99)",
    )
    bind.add_argument("-o", "--output", type=Path, required=True, help="CSV file")

    ref = sub.add_parser(
        "reference", help="published OSE2000 marginal costs -> Parquet"
    )
    ref.add_argument("files", nargs="+", type=Path, help="BarSisCMgEta*.csv files")
    ref.add_argument("-o", "--output", type=Path, required=True, help="Parquet file")
    return parser


def _info(args: argparse.Namespace) -> int:
    cases = list_cases(args.base)
    cat = Catalog.open(args.base, case=args.case, variant=args.variant)
    out = {
        "root": str(cat.root),
        "layout": cat.layout,
        "cases": cases,
        "case": cat.case,
        "tables": {
            k: [str(p.relative_to(cat.root)) for p in v] for k, v in cat.files.items()
        },
        "missing": cat.missing,
    }
    print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


def _gtopt_solve(
    args: argparse.Namespace, out: Path, name: str
) -> Callable[[int], tuple[int, Path]]:
    """Run gtopt on ``out/<name>.json`` (log ``flowgate_round<k>.log``)."""
    binary = require_gtopt_binary(args.gtopt)
    cmd = [binary, f"{name}.json"]
    if args.flowgate_solver:
        cmd += ["--solver", args.flowgate_solver]
    # core dumps on: a crash must leave a core to autopsy
    _soft, hard = resource.getrlimit(resource.RLIMIT_CORE)
    resource.setrlimit(resource.RLIMIT_CORE, (hard, hard))

    def solve(k: int) -> tuple[int, Path]:
        shutil.rmtree(out / "results", ignore_errors=True)
        with (out / f"flowgate_round{k}.log").open("w", encoding="utf-8") as fh:
            done = subprocess.run(  # noqa: S603 - argument list, no shell
                cmd, cwd=out, stdout=fh, stderr=subprocess.STDOUT, check=False
            )
        return done.returncode, out / "results"

    return solve


def _log_round(rnd: FlowgateRound) -> None:
    logger.warning(
        "--flowgates iterate: round %d, %d flowgate lines, rc=%d, %.1f s, "
        "%d of %d lines violated (largest %.1f MW), %d added",
        rnd.round,
        rnd.gated,
        rnd.rc,
        rnd.seconds,
        len(rnd.violations),
        rnd.checked,
        max((v.excess_max for v in rnd.violations), default=0.0),
        len(rnd.added),
    )


def _iterate_if_asked(
    build: Any, extra: dict[str, Any], args: argparse.Namespace, name: str
) -> None:
    """``--flowgates iterate``: run :func:`iterate_flowgates` into ``extra``."""
    ctx = extra.pop("flowgate_context", None)
    if ctx is None:
        return
    out = Path(args.output)
    report = iterate_flowgates(
        build,
        ctx,
        write=lambda: write_case(build, out, name),
        solve=_gtopt_solve(args, out, name),
        max_rounds=args.flowgate_max_rounds,
        tolerance=args.flowgate_tolerance,
        log=_log_round,
    )
    extra["flowgate_iteration"] = asdict(report)


def _convert_cascade(
    args: argparse.Namespace,
    build: Any,
    name: str,
    *,
    plp: Any,
    aliases: Any,
    options: EquivalentOptions,
) -> int:
    """``--method cascade``: the full case plus one system per reduced level."""
    spec = CascadeSpec(
        levels=tuple(lv.strip().upper() for lv in args.cascade_levels.split(",")),
        iterations=parse_level_iterations(args.cascade_iterations, args.max_iterations),
        forget=args.cascade_forget,
        scenarios=len(build.planning["simulation"]["scenario_array"]),
    )
    if spec.reduced() and (args.reduce_network != "plp" or plp is None):
        raise ValueError(
            "--method cascade: levels L1/L2 need --reduce-network plp --plp DIR"
        )
    if options.flowgates == "iterate":
        raise ValueError(
            "--method cascade: --flowgates iterate solves the case once per "
            "round; run it on a sub-case and pass its lines as --flowgates FILE"
        )
    out = Path(args.output)
    systems: dict[str, str] = {}
    for level in spec.reduced():
        reduced = copy_build(build)
        report = reduce_to_plp(
            reduced,
            plp,
            aliases=aliases,
            line_ratings="corridor" if level == "L1" else args.plp_line_ratings,
            # L1 is an exact relaxation: corridor equivalents with summed
            # limits, no flowgates, no folded losses
            options=EquivalentOptions(
                equivalent="corridor",
                corridor_capacity="sum",
                loss_overflow_cost=options.loss_overflow_cost,
            )
            if level == "L1"
            else options,
        )
        path, renamed = write_level_system(build, reduced, out, name, level)
        report.equivalents["level_schedules"] = renamed
        write_reduction(report, out / level)
        systems[level] = path.name
        build.summary[f"cascade_{level}_buses"] = report.buses
        build.summary[f"cascade_{level}_lines"] = report.lines
    build.planning["options"]["method"] = "cascade"
    build.planning["options"]["cascade_options"] = cascade_options(
        spec, build.planning["options"], systems
    )
    write_case(build, out, name)
    return 0


def _convert(args: argparse.Namespace) -> int:
    if args.simulations is not None and args.simulations < 1:
        raise ValueError(f"--simulations must be >= 1, got {args.simulations}")
    plp = aliases = None
    if args.reduce_network == "plp":
        if args.plp is None:
            raise ValueError("--reduce-network plp needs --plp DIR")
        plp = read_plp_network(args.plp)
        aliases = load_aliases([None, args.plp_bus_aliases])
    cat = Catalog.open(args.base, case=args.case, variant=args.variant)
    db = OseDatabase.load(cat, last=args.last_stage, n_sim=args.simulations)
    name = args.name or args.output.name
    opts = BuildOptions(
        name=name,
        method=args.method,
        use_kirchhoff=not args.no_kirchhoff,
        line_losses=not args.no_line_losses,
        irrigation_fail_cost=args.irrigation_fail_cost,
        min_volume_cost=args.min_volume_cost,
        filtration=not args.no_filtration,
        clean_filtration=not args.raw_filtration,
        cap_unlimited_lines=args.cap_unlimited_lines,
        n1_limits=args.n1_limits,
        default_line_rating=args.default_line_rating,
        drop_planned=args.drop_planned,
        bess_profiles=args.bess_profiles,
        bess_round_trip_efficiency=args.bess_round_trip_efficiency,
        no_irrigation_agreements=_agreement_list(args.no_irrigation_agreements),
        unlimited_line_loss_envelope=args.unlimited_line_loss_envelope,
        scale_objective=args.scale_objective,
        spill_om_cost=args.spill_om_cost,
        falla_segments=args.falla_segments,
        max_iterations=args.max_iterations,
    )
    keep_bars = read_keep_bars(args.keep_bars) if args.keep_bars else []
    kron_args: dict[str, Any] = {
        "options": EquivalentOptions(
            equivalent=args.reduce_equivalent,
            kron_threshold=args.kron_threshold,
            kron_resistance=args.kron_resistance,
            loss_envelope=args.equivalent_loss_envelope,
            loss_envelope_margin=args.equivalent_loss_margin,
            loss_overflow_cost=args.equivalent_loss_overflow_cost,
            coupler_limits=args.coupler_limits,
            coupler_share=args.coupler_share,
            flowgates=args.flowgates,
            flowgate_seed=args.flowgate_seed,
            merge_station_couplers=args.merge_station_couplers,
            kron_fill_in_max_x=args.kron_fill_in_max_x,
            flowgate_prune=args.flowgate_prune,
            flowgate_injections=args.flowgate_injections,
            limits=args.equivalent_limits,
            corridor_capacity=args.corridor_capacity,
            fold_losses=args.reduce_losses == "fold",
            loss_scale=args.fold_loss_scale,
            merge_aux_sections=args.merge_aux_sections,
            keep_limited=args.keep_limited_lines,
            limited_threshold=args.limited_lines_threshold,
            limited_margin=args.limited_lines_margin,
        )
    }
    build = build_case(db, opts)
    if args.method == "cascade":
        return _convert_cascade(
            args, build, name, plp=plp, aliases=aliases, **kron_args
        )
    if args.reduce_network == "ose":
        ose_report = reduce_like_ose(
            build,
            cat.rows("bars"),
            cat.rows("systems"),
            keep_bars=keep_bars,
            **kron_args,
        )
        _iterate_if_asked(build, ose_report.equivalents, args, name)
        write_case(build, args.output, name)
        write_ose_reduction(ose_report, args.output)
        return 0
    if plp is None:
        write_case(build, args.output, name)
        return 0
    report = reduce_to_plp(
        build, plp, aliases=aliases, line_ratings=args.plp_line_ratings, **kron_args
    )
    _iterate_if_asked(build, report.equivalents, args, name)
    write_case(build, args.output, name)
    write_reduction(report, args.output)
    return 0


def _binding(args: argparse.Namespace) -> int:
    rows = binding_lines(args.case, results=args.results, threshold=args.threshold)
    write_binding_lines(rows, args.output)
    logger.info("wrote %s (%d binding lines)", args.output, len(rows))
    return 0


def _reference(args: argparse.Namespace) -> int:
    table = read_reference(args.files)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(table, args.output, compression="zstd")
    logger.info("wrote %s (%d rows)", args.output, table.num_rows)
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point; returns the process exit code."""
    args = parse_args_checked(make_parser(), argv)
    configure_logging(args, fmt="%(levelname)s %(name)s: %(message)s")
    try:
        if args.command == "info":
            return _info(args)
        if args.command == "convert":
            apply_profile(args, list(argv) if argv is not None else None)
            return _convert(args)
        if args.command == "binding-lines":
            return _binding(args)
        return _reference(args)
    except (CatalogError, ValueError, RuntimeError) as err:
        logger.error("%s", err)
        return 2

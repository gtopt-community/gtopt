#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-net — bus/line reducer + solution projector for gtopt cases.

Subcommands:

* ``reduce``               collapse a gtopt JSON case to K buses
* ``project-results``      map reduced dispatch parquets back to nodal
* ``project-investment``   map per-cluster expansion deltas back to nodal
* ``cascade-run``          orchestrate reduce → run gtopt → project
* ``loop-shifts``          calibrate per-stage loop shifts of a solved
  reduced case against the full network
* ``leaf-eliminate``       exact leaf elimination of a radial LinDistFlow
  network (``leaf_elimination`` pass; kept rows as user constraints)
* ``recover-leaves``       leaf voltages / flows + loss certificate from a
  solved leaf-reduced run
* ``exact-reduce``         EXACT reduction of a DC / transport case
  (parallel merge, series merge, dead ends, never-binding antennas)
* ``exact-recover``        per-circuit line flows of a solved exact-reduced
  run
* ``hydro-check``          hydro-network hygiene checks (cycles, free exits,
  spill routes, dangling elements, direction, fictitious spill, chains)
* ``hydro-reduce``         exact hydro reductions (pass-through junctions,
  run-of-river series) + opt-in reported model changes
* ``hydro-recover``        removed flows / per-plant generation of a solved
  hydro-reduced run
"""

from __future__ import annotations

import argparse
import json
import logging
import sys
from pathlib import Path
from typing import Any

from gtopt_shared.hydro_graph import build_hydro_graph
from gtopt_shared.check_options import parse_args_checked

from gtopt_reduce_network._busmap import (
    save_aggregator,
    save_busmap,
    save_linemap,
    save_reducer_config,
    save_state_map,
)
from gtopt_reduce_network._cascade_run import cascade_run
from gtopt_reduce_network._exact_reduce import ExactConfig, exact_reduce
from gtopt_reduce_network._exact_reduce import load_mapping as load_exact_mapping
from gtopt_reduce_network._exact_reduce import save_mapping as save_exact_mapping
from gtopt_reduce_network._exact_recover import recover_exact_flows
from gtopt_reduce_network._hydro_check import CHECKS as HYDRO_CHECKS
from gtopt_reduce_network._hydro_check import run_checks as run_hydro_checks
from gtopt_reduce_network._hydro_recover import recover_hydro
from gtopt_reduce_network._hydro_recover import save_recovery as save_hydro_recovery
from gtopt_reduce_network._hydro_reduce import (
    ROR_MODES,
    HydroReduceConfig,
    reduce_hydro,
)
from gtopt_reduce_network._hydro_reduce import describe as describe_hydro
from gtopt_reduce_network._hydro_reduce import load_mapping as load_hydro_mapping
from gtopt_reduce_network._hydro_reduce import save_mapping as save_hydro_mapping
from gtopt_reduce_network._io import Case, load_case, save_case
from gtopt_reduce_network._leaf_elimination import (
    LOSS_POLICIES,
    LeafConfig,
    eliminate_leaves,
)
from gtopt_reduce_network._leaf_recover import (
    load_mapping,
    recover_leaves,
    save_mapping,
    save_recovery,
)
from gtopt_reduce_network._loop_shifts import (
    DEFAULT_TAG,
    apply_loop_shifts,
    calibrate_loop_shifts,
    shift_report,
)
from gtopt_reduce_network._ptdf_fit import FIT_WEIGHTS, parse_block_list
from gtopt_reduce_network._line_conversion import save_line_conversion
from gtopt_reduce_network._network_map import errors as map_errors
from gtopt_reduce_network._network_map import (
    network_map_document,
    save_network_map,
    verify_network_map,
)
from gtopt_reduce_network._project_dispatch import project_results
from gtopt_reduce_network._project_investment import (
    ProjectInvestmentConfig,
    project_investment,
    write_audit_csv,
    write_patch_json,
)
from gtopt_reduce_network._protected_lines import collect_protected_lines
from gtopt_reduce_network._reduce import (
    ReduceResult,
    ReduceConfig,
    bus_groups_from_csv,
    bus_groups_from_regex,
    reduce_case,
)
from gtopt_reduce_network._user_constraints import filter_line_user_constraints

_LOG_LEVELS = ["DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"]


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(
        prog="gtopt-net",
        description="Bus/line reducer and solution projector for GTOpt cases.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "-l",
        "--log-level",
        default="INFO",
        choices=_LOG_LEVELS,
        help="logging verbosity (default: INFO)",
    )

    sub = parser.add_subparsers(dest="cmd", required=True)
    _add_reduce_parser(sub.add_parser("reduce", help="reduce a GTOpt JSON case"))
    _add_project_results_parser(
        sub.add_parser(
            "project-results",
            help="project dispatch parquets from reduced → nodal",
        )
    )
    _add_project_investment_parser(
        sub.add_parser(
            "project-investment",
            help="project capacity expansion outcomes from reduced → nodal",
        )
    )
    _add_cascade_run_parser(
        sub.add_parser(
            "cascade-run",
            help="reduce → run gtopt on reduced → project results",
        )
    )
    _add_loop_shifts_parser(
        sub.add_parser(
            "loop-shifts",
            help="calibrate per-stage loop shifts of a solved reduced case",
        )
    )
    _add_leaf_eliminate_parser(
        sub.add_parser(
            "leaf-eliminate",
            help="exact leaf elimination of a radial LinDistFlow network",
        )
    )
    _add_recover_leaves_parser(
        sub.add_parser(
            "recover-leaves",
            help="leaf voltages / flows and the loss certificate of a "
            "solved leaf-reduced run",
        )
    )
    _add_exact_reduce_parser(
        sub.add_parser(
            "exact-reduce",
            help="exact reduction of a DC / transport case (dispatch and "
            "kept-bus prices unchanged)",
        )
    )
    _add_exact_recover_parser(
        sub.add_parser(
            "exact-recover",
            help="per-circuit line flows of a solved exact-reduced run",
        )
    )
    _add_hydro_check_parser(
        sub.add_parser(
            "hydro-check",
            help="hydro-network hygiene checks (cycles, free exits, spill, "
            "dangling, direction, fictitious spill, run-of-river chains)",
        )
    )
    _add_hydro_reduce_parser(
        sub.add_parser(
            "hydro-reduce",
            help="exact hydro-network reductions (pass-through junctions, "
            "run-of-river series) and opt-in reported model changes",
        )
    )
    _add_hydro_recover_parser(
        sub.add_parser(
            "hydro-recover",
            help="removed waterway / turbine flows and per-plant generation "
            "of a solved hydro-reduced run",
        )
    )

    # Everything after the first bare ``--`` is forwarded verbatim to gtopt
    # (cascade-run only).  Split it off BEFORE argparse sees it: an
    # ``argparse.REMAINDER`` positional would also swallow every option
    # that follows the input path (``cascade-run case.json -K 3 ...``).
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    passthrough: list[str] = []
    if "--" in raw_argv:
        sep = raw_argv.index("--")
        raw_argv, passthrough = raw_argv[:sep], raw_argv[sep + 1 :]
    args = parse_args_checked(parser, raw_argv)
    if args.cmd == "cascade-run":
        args.extra_gtopt_args = passthrough
    elif passthrough:
        parser.error(f"unrecognized arguments: -- {' '.join(passthrough)}")
    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )

    # argparse (``required=True`` subparsers) guarantees ``args.cmd`` is
    # one of these keys.
    handlers = {
        "reduce": _cmd_reduce,
        "project-results": _cmd_project_results,
        "project-investment": _cmd_project_investment,
        "cascade-run": _cmd_cascade_run,
        "loop-shifts": _cmd_loop_shifts,
        "leaf-eliminate": _cmd_leaf_eliminate,
        "recover-leaves": _cmd_recover_leaves,
        "exact-reduce": _cmd_exact_reduce,
        "exact-recover": _cmd_exact_recover,
        "hydro-check": _cmd_hydro_check,
        "hydro-reduce": _cmd_hydro_reduce,
        "hydro-recover": _cmd_hydro_recover,
    }
    try:
        handlers[args.cmd](args)
    except (FileNotFoundError, ValueError, KeyError) as exc:
        logging.error("%s", exc)
        sys.exit(1)
    sys.exit(0)


# ---------------------------------------------------------------------------
# reduce
# ---------------------------------------------------------------------------


def _add_reduce_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input GTOpt JSON case")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="output JSON path (default: <input>.reduced.K{K}.json)",
    )
    p.add_argument(
        "-K",
        "--target-buses",
        type=int,
        default=None,
        help="target bus count after reduction (or use --bus-ratio)",
    )
    p.add_argument(
        "--bus-ratio",
        type=float,
        default=None,
        metavar="R",
        help=(
            "target bus count as a fraction of the original bus count "
            "(0 < R <= 1); mutually exclusive with -K/--target-buses"
        ),
    )
    p.add_argument(
        "--bus-group-regex",
        type=str,
        default=None,
        metavar="REGEX",
        help=(
            "fixed zonal reduction: group buses by a regex on the bus name "
            "(capture group 1, else the whole match), e.g. '^(CL|PE)_' for "
            "a two-node Chile/Peru model; one reduced bus per group, "
            "inter-group lines aggregated, no clustering.  Replaces "
            "-K/--bus-ratio"
        ),
    )
    p.add_argument(
        "--bus-groups",
        type=Path,
        default=None,
        metavar="CSV",
        help=(
            "fixed zonal reduction from a 'bus,group' CSV (bus = uid or "
            "name); same semantics as --bus-group-regex"
        ),
    )
    p.add_argument(
        "--retain",
        choices=["pricing-nodes"],
        default=None,
        help=(
            "retained-bus reduction: 'pricing-nodes' keeps exactly the "
            "pricing nodes (Bus.pricing_node, unset = true; CEN barras de "
            "transferencia) -- the full DC network of the market -- and "
            "folds every other bus onto its electrically nearest pricing "
            "node; an element with a pricing_node moves to it.  Replaces "
            "-K/--bus-ratio"
        ),
    )
    p.add_argument(
        "--pricing-node-priority",
        choices=["auto", "on", "off"],
        default="auto",
        help=(
            "rank pricing nodes first among the retained buses of a -K / "
            "--bus-ratio reduction (by voltage level, then injection; the "
            "CMg reference Quillota 220 kV always kept).  auto (default): "
            "when some bus carries pricing_node / pricing_node_key; off: "
            "the injection-based anchors only"
        ),
    )
    p.add_argument(
        "--partition",
        choices=["hac", "louvain-mincut"],
        default="hac",
        help=(
            "partition backend: 'hac' (electrical-distance hierarchical "
            "clustering) or 'louvain-mincut' (NetworkX Louvain communities "
            "iteratively split at internal capacity min-cuts / merged by "
            "strongest coupling until exactly K clusters)"
        ),
    )
    p.add_argument(
        "--nx-weight",
        choices=["capacity", "susceptance"],
        default="capacity",
        help=(
            "edge weight for --partition=louvain-mincut: mean directional "
            "capacity (congestion-oriented, default) or 1/X"
        ),
    )
    p.add_argument(
        "--seed",
        type=int,
        default=0,
        help="random seed for the Louvain community pass (default: 0)",
    )
    p.add_argument(
        "--distance",
        choices=["reactance-shortest-path", "zbus", "ptdf"],
        default="reactance-shortest-path",
        help="distance metric for clustering (default: reactance-shortest-path)",
    )
    p.add_argument(
        "--reactance-rule",
        choices=["series-parallel", "ptdf-fit"],
        default="series-parallel",
        help=(
            "equivalent-reactance rule for aggregated lines: "
            "'series-parallel' (default) or 'ptdf-fit' (fit the AC corridor "
            "reactances to the full case's own corridor flows, from a gtopt "
            "solution given by --fit-flows; writes <out>.ptdf_fit.json)"
        ),
    )
    p.add_argument(
        "--corridor-capacity",
        choices=["share", "sum"],
        default="share",
        help=(
            "capacity of an AC inter-cluster equivalent: 'share' (default; "
            "the flow splits over the members by susceptance, the first "
            "member to reach its limit caps the corridor) or 'sum' (the "
            "members' capacities added; optimistic)"
        ),
    )
    p.add_argument(
        "--fit-flows",
        type=Path,
        default=None,
        metavar="DIR",
        help=(
            "ptdf-fit: gtopt output directory of the FULL case "
            "(Line/flow_sol.parquet): every (scenario, stage, block) is a "
            "fit sample"
        ),
    )
    p.add_argument(
        "--fit-blocks",
        type=parse_block_list,
        default=None,
        metavar="LIST",
        help="ptdf-fit: block uids of the samples, e.g. '1-12,20' (default: all)",
    )
    p.add_argument(
        "--fit-regularization",
        type=float,
        default=30.0,
        metavar="MW",
        help=(
            "ptdf-fit: pull toward the series-parallel reactance, in MW of "
            "flow error per decade of reactance change (default: 30)"
        ),
    )
    p.add_argument(
        "--fit-max-decades",
        type=float,
        default=1.0,
        metavar="D",
        help="ptdf-fit: bound |log10(x / x_series_parallel)| <= D (default: 1)",
    )
    p.add_argument(
        "--fit-weight",
        choices=list(FIT_WEIGHTS),
        default="duration",
        help="ptdf-fit: sample weights, block duration (default) or uniform",
    )
    p.add_argument(
        "--dc-reactance-threshold",
        type=float,
        default=1e-4,
        metavar="X",
        help=(
            "lines with per-unit reactance <= X are treated as DC (no KVL, "
            "transport capacity only): near-jumper lines whose huge 1/X "
            "susceptance would wreck KVL conditioning.  Default 1e-4 = "
            "PSS/E THRSHZ closed-switch standard.  The reduced case "
            "emits them without reactance (DC); note gtopt itself treats "
            "tiny/zero X as a zero-impedance tie "
            "(model_options.tiny_reactance_mode='tie')"
        ),
    )
    p.add_argument(
        "--dc-voltage-threshold",
        type=float,
        default=0.0,
        metavar="KV",
        help=(
            "lines whose voltage level min(kV(bus_a), kV(bus_b)) <= KV are "
            "treated as DC: the sub-transmission lines that should not carry "
            "the transmission KVL network.  kV is derived from the endpoint "
            "BUS NAMES (Salar110 -> 110), not line.voltage.  0 = disabled "
            "(default); <=66 recommended for the SEN"
        ),
    )
    p.add_argument(
        "--dc-power-threshold",
        type=float,
        default=0.0,
        metavar="MW",
        help=(
            "lines with capacity max(tmax_ab, tmax_ba) <= MW (schedule-"
            "flattened) are treated as DC: the small / low-capacity lines "
            "whose flow barely matters and only add KVL rows.  0 = disabled "
            "(default); ~30 MW recommended for the SEN (expert memo)"
        ),
    )
    p.add_argument(
        "--protect-constraint-lines",
        action="store_true",
        help=(
            "keep every line referenced by a full-model constraint (user "
            "constraints, uc_*.pampl, line commitment) INTACT — original "
            "uid/name/params, endpoints pinned as anchors — so its "
            "transmission-security / comparison constraint stays valid in "
            "the reduced case.  Essential when the reduced commitment is a "
            "MIP warm-start seed for the full model.  With --bus-ratio the "
            "ratio then applies to the REDUCIBLE (non-protected) buses only"
        ),
    )
    p.add_argument(
        "--protect-line",
        type=int,
        action="append",
        default=[],
        metavar="UID",
        help=(
            "keep this line INTACT (original uid/name/params, endpoints "
            "pinned) — e.g. an interconnector the study is about; may be "
            "passed multiple times.  Under --bus-ratio its endpoint buses "
            "count as protected"
        ),
    )
    p.add_argument(
        "--anchor-uid",
        type=int,
        action="append",
        default=[],
        metavar="UID",
        help="bus uid to pin as anchor (may be passed multiple times)",
    )
    p.add_argument(
        "--min-load-mw",
        type=float,
        default=None,
        help="also pin buses with peak load above this threshold (MW)",
    )
    p.add_argument(
        "--min-gen-capacity-mw",
        type=float,
        default=None,
        help="also pin buses with gen capacity above this threshold (MW)",
    )
    p.add_argument(
        "--no-reservoir-anchors",
        action="store_true",
        help="do not pin reservoir-host buses",
    )
    p.add_argument(
        "--skip-local-simplify",
        action="store_true",
        help="skip parallel-merge + degree-2 elimination passes",
    )
    p.add_argument(
        "--drop-lines-below-mw",
        type=float,
        default=None,
        help="drop equivalent lines with capacity below this threshold (MW)",
    )
    p.add_argument(
        "--transport-only",
        action="store_true",
        help=(
            "produce a transport-only (no-KVL) reduced case by setting "
            "options.use_kirchhoff=false; line capacities still bind, "
            "but flows are not constrained by reactance"
        ),
    )
    p.add_argument(
        "--loss-mode",
        choices=["keep", "linear", "off", "uplift", "gen-lossfactor"],
        default="keep",
        help=(
            "loss formulation in the reduced case: "
            "'keep' (no change), "
            "'linear' (loss_segments=1, one PWL segment per line; keeps two "
            "directional flow variables per line), "
            "'off' (use_line_losses=false, no loss vars/rows, one signed "
            "flow variable per line), "
            "'uplift' (losses off + per-demand lossfactor = pct/100: load "
            "coefficient becomes -(1+lf)), "
            "'gen-lossfactor' (losses off + per-generator lossfactor = "
            "pct/100: injection coefficient becomes (1-lf) — the classic "
            "uninodal penalty factor; keeps demand/VoLL/reserves truthful).  "
            "For an SDDP cascade level whose cuts are inherited by a finer "
            "level use 'off': 'uplift' / 'gen-lossfactor' can make the "
            "reduced level costlier than the full network, so it is no "
            "relaxation and the inherited cuts over-tighten (internal #1107)"
        ),
    )
    p.add_argument(
        "--loss-uplift-pct",
        type=float,
        default=3.0,
        help=(
            "percent loss factor for --loss-mode=uplift (demands) or "
            "gen-lossfactor (generators) (default: 3.0%%)"
        ),
    )
    p.add_argument(
        "--reduced-tag",
        type=str,
        default="",
        metavar="TAG",
        help=(
            "when set, aggregate per-line parquet schedules from "
            "<input_dir>/Line/<field>.parquet into sibling "
            "<input_dir>/Line/<field>_<TAG>.parquet files and rewrite each "
            "reduced line's JSON field to the new stem.  Aggregates "
            "active / tmax_ab / tmax_ba / voltage / reactance / resistance; "
            "other fields are warned + skipped."
        ),
    )
    p.add_argument(
        "--summary",
        action="store_true",
        help="print before/after bus and line counts",
    )
    p.add_argument(
        "--verify-map",
        choices=("warn", "strict", "off"),
        default="warn",
        help=(
            "verify the full <-> reduced map: every bus / "
            "line / component maps to exactly one reduced element or is "
            "dropped with a reason, and the aggregated capacities, demands "
            "and corridor reactances match.  warn (default) logs the "
            "findings, strict also exits 1 on an error, off skips it"
        ),
    )


def _verify_map(case: Case, result: ReduceResult, *, strict: bool) -> None:
    """Log the :func:`verify_network_map` findings; exit 1 on an error
    when *strict*."""
    log = logging.getLogger(__name__)
    issues = verify_network_map(
        case,
        result.case,
        result.busmap,
        result.linemap,
        result.aggregator,
        check_reactance=result.ptdf_fit_report is None,
        corridor_capacity=result.corridor_capacity,
    )
    for issue in issues:
        emit = log.error if issue.severity == "error" else log.warning
        emit("network map %s: %s", issue.rule, issue.message)
    n_err = len(map_errors(issues))
    log.info("network map: %d error(s), %d warning(s)", n_err, len(issues) - n_err)
    if strict and n_err:
        raise SystemExit(1)


def _cmd_reduce(args: argparse.Namespace) -> None:
    case = load_case(args.input)
    # Count protected buses first: under --protect-constraint-lines the
    # bus-ratio is applied to the REDUCIBLE (non-protected) part only.
    n_protected_buses = 0
    if args.protect_constraint_lines:
        _, protected_buses = collect_protected_lines(
            case, input_dir=args.input.resolve().parent
        )
        n_protected_buses = len(protected_buses)
    if args.protect_line:
        extra = {
            b
            for ln in case.array("line_array")
            if int(ln["uid"]) in set(args.protect_line)
            for b in (ln.get("bus_a"), ln.get("bus_b"))
        }
        n_protected_buses += len(extra)
    bus_groups: dict[int, str] = {}
    if args.bus_group_regex is not None and args.bus_groups is not None:
        raise ValueError("pass at most one of --bus-group-regex / --bus-groups")
    if args.bus_group_regex is not None:
        bus_groups = bus_groups_from_regex(case, args.bus_group_regex)
    elif args.bus_groups is not None:
        bus_groups = bus_groups_from_csv(case, args.bus_groups)
    retain = getattr(args, "retain", None) or ""
    if retain and bus_groups:
        raise ValueError("--retain and bus groups are mutually exclusive")
    if bus_groups:
        if args.target_buses is not None or args.bus_ratio is not None:
            raise ValueError("bus groups replace -K/--target-buses/--bus-ratio")
        target_buses = len(set(bus_groups.values()))
    elif retain:
        if args.target_buses is not None or args.bus_ratio is not None:
            raise ValueError("--retain replaces -K/--target-buses/--bus-ratio")
        # Ignored by the retained-bus reduction (the pricing nodes decide).
        target_buses = len(case.array("bus_array"))
    else:
        target_buses = _resolve_target_buses(args, case, n_protected_buses)
    config = ReduceConfig(
        bus_groups=bus_groups,
        target_buses=target_buses,
        distance=args.distance,
        reactance_rule=args.reactance_rule,
        corridor_capacity=args.corridor_capacity,
        fit_flows_dir=None if args.fit_flows is None else str(args.fit_flows),
        fit_blocks=tuple(args.fit_blocks or ()),
        fit_regularization_mw=args.fit_regularization,
        fit_max_decades=args.fit_max_decades,
        fit_weight=args.fit_weight,
        user_anchor_uids=tuple(args.anchor_uid),
        min_load_mw=args.min_load_mw,
        min_gen_capacity_mw=args.min_gen_capacity_mw,
        include_reservoir_hosts=not args.no_reservoir_anchors,
        skip_local_simplify=args.skip_local_simplify,
        drop_lines_below_mw=args.drop_lines_below_mw,
        dc_reactance_threshold=args.dc_reactance_threshold,
        dc_voltage_threshold=args.dc_voltage_threshold,
        dc_power_threshold=args.dc_power_threshold,
        protect_constraint_lines=args.protect_constraint_lines,
        protected_line_uids=tuple(args.protect_line),
        partition=args.partition,
        nx_weight=args.nx_weight,
        seed=args.seed,
        transport_only=args.transport_only,
        loss_mode=args.loss_mode,
        loss_uplift_pct=args.loss_uplift_pct,
        reduced_tag=args.reduced_tag,
        parquet_case_dir=str(args.input.resolve().parent),
        pricing_node_priority=getattr(args, "pricing_node_priority", "auto"),
        retain=retain,
    )
    result = reduce_case(case, config)

    suffix = (
        f".reduced.{retain.replace('-', '_')}.json"
        if retain
        else f".reduced.K{target_buses}.json"
    )
    out_path: Path = args.output or args.input.with_suffix(suffix)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    # Lines kept intact (protected) still resolve their constraints, so
    # those constraints are NOT dropped.
    surviving_lines = frozenset(
        str(ln.get("name")) for ln in result.case.array("line_array") if ln.get("name")
    )
    n_uc_dropped = filter_line_user_constraints(
        result.case,
        input_dir=args.input.resolve().parent,
        out_dir=out_path.resolve().parent,
        tag=out_path.stem,
        surviving_lines=surviving_lines,
    )
    if n_uc_dropped:
        logging.getLogger(__name__).warning(
            "dropped %d user constraint(s) referencing original lines "
            "(per-line Tx rows are not representable after aggregation)",
            n_uc_dropped,
        )
    if args.verify_map != "off":
        _verify_map(case, result, strict=args.verify_map == "strict")
    base = out_path.with_suffix("")
    save_case(result.case, out_path)
    save_busmap(result.busmap, base.with_name(base.name + ".busmap.csv"))
    save_linemap(result.linemap, base.with_name(base.name + ".linemap.csv"))
    save_line_conversion(
        result.line_conversion, base.with_name(base.name + ".line_conversion.csv")
    )
    # Cascade state map: a reduced level's cuts onto the full network
    # (`transition.inherit_cuts_state_map_file`).
    save_state_map(result.linemap, base.with_name(base.name + ".state_map.csv"))
    save_aggregator(result.aggregator, base.with_name(base.name + ".aggregator.csv"))
    # gtopt-stability's reduced -> full projection reads this one map
    try:
        netmap = network_map_document(
            case, result.case, result.busmap, result.linemap, name=base.name
        )
    except ValueError as exc:
        logging.getLogger(__name__).warning(
            "network_map.json not written: %s (see --verify-map)", exc
        )
    else:
        save_network_map(netmap, base.with_name(base.name + ".network_map.json"))
    save_reducer_config(
        config.as_dict(), base.with_name(base.name + ".reducer_config.json")
    )
    if result.ptdf_fit_report is not None:
        fit_path = base.with_name(base.name + ".ptdf_fit.json")
        fit_path.write_text(
            json.dumps(result.ptdf_fit_report, indent=2) + "\n", encoding="utf-8"
        )

    if args.summary:
        n_orig_buses = len(case.array("bus_array"))
        n_orig_lines = len(case.array("line_array"))
        n_red_buses = len(result.case.array("bus_array"))
        n_red_lines = len(result.case.array("line_array"))
        print(
            f"buses: {n_orig_buses} → {n_red_buses}    "
            f"lines: {n_orig_lines} → {n_red_lines}    "
            f"anchors: {len(result.anchor_uids)}",
            file=sys.stderr,
        )
        if result.skipped_parallel:
            print(
                f"parallel groups left unmerged (LinDistFlow, r/x differ): "
                f"{len(result.skipped_parallel)} {result.skipped_parallel}",
                file=sys.stderr,
            )
    print(str(out_path))


def _resolve_target_buses(
    args: argparse.Namespace, case: Any, n_protected_buses: int = 0
) -> int:
    """Resolve -K/--target-buses vs --bus-ratio (exactly one required).

    Under ``--protect-constraint-lines`` the ratio is applied to the
    REDUCIBLE part only: the protected buses are always kept, and the
    non-protected ones are reduced to ``ratio``.  So the target is
    ``n_protected + round(ratio · (n_total − n_protected))`` — "30% of the
    network" means 30% of what remains after discounting protected buses.
    """
    if (args.target_buses is None) == (args.bus_ratio is None):
        raise ValueError("pass exactly one of -K/--target-buses or --bus-ratio")
    if args.target_buses is not None:
        return int(args.target_buses)
    ratio = float(args.bus_ratio)
    if not 0.0 < ratio <= 1.0:
        raise ValueError(f"--bus-ratio must be in (0, 1], got {ratio}")
    n_total = len(case.array("bus_array"))
    n_reducible = max(0, n_total - n_protected_buses)
    return n_protected_buses + max(1, round(ratio * n_reducible))


# ---------------------------------------------------------------------------
# project-results
# ---------------------------------------------------------------------------


def _add_project_results_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("reduced_dir", type=Path, help="reduced run output directory")
    p.add_argument("-o", "--output-dir", type=Path, required=True)
    p.add_argument("--busmap", type=Path, required=True)
    p.add_argument(
        "--line-conversion",
        type=Path,
        required=True,
        help="<reduced>.line_conversion.csv written by reduce: the flow of "
        "every original line as a function of its reduced line",
    )
    p.add_argument("--aggregator", type=Path, required=True)


def _cmd_project_results(args: argparse.Namespace) -> None:
    project_results(
        args.reduced_dir,
        busmap=args.busmap,
        line_conversion=args.line_conversion,
        aggregator=args.aggregator,
        output_dir=args.output_dir,
    )
    print(str(args.output_dir))


# ---------------------------------------------------------------------------
# project-investment
# ---------------------------------------------------------------------------


def _add_project_investment_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "reduced_investment", type=Path, help="JSON of per-cluster expansion deltas"
    )
    p.add_argument("--original-case", type=Path, required=True)
    p.add_argument("--busmap", type=Path, required=True)
    p.add_argument("--linemap", type=Path, required=True)
    p.add_argument("--aggregator", type=Path, required=True)
    p.add_argument(
        "--share-mode",
        choices=["existing", "load", "resource", "nodal_lp", "manual"],
        default="existing",
    )
    p.add_argument("--share-csv", type=Path, default=None)
    p.add_argument(
        "--line-share-mode",
        choices=["capacity"],
        default="capacity",
    )
    p.add_argument("-o", "--output", type=Path, required=True)
    p.add_argument(
        "--audit-csv",
        type=Path,
        default=None,
        help="optional path for the per-bus audit CSV",
    )


def _cmd_project_investment(args: argparse.Namespace) -> None:
    with args.reduced_investment.open("r", encoding="utf-8") as f:
        reduced: dict[str, Any] = json.load(f)
    cfg = ProjectInvestmentConfig(
        share_mode=args.share_mode,
        share_csv=args.share_csv,
        line_share_mode=args.line_share_mode,
    )
    patch, audit = project_investment(
        reduced,
        original_case=args.original_case,
        busmap=args.busmap,
        aggregator=args.aggregator,
        linemap=args.linemap,
        config=cfg,
    )
    write_patch_json(patch, args.output)
    if args.audit_csv is not None:
        write_audit_csv(audit, args.audit_csv)
    print(str(args.output))


# ---------------------------------------------------------------------------
# cascade-run
# ---------------------------------------------------------------------------


def _add_cascade_run_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input GTOpt JSON case")
    p.add_argument("-K", "--target-buses", type=int, required=True)
    p.add_argument("-o", "--output-dir", type=Path, required=True)
    p.add_argument("--gtopt-bin", type=Path, default=None)
    p.add_argument(
        "--distance",
        choices=["reactance-shortest-path", "zbus", "ptdf"],
        default="reactance-shortest-path",
    )
    p.add_argument(
        "--also-run-full",
        action="store_true",
        help="also run gtopt on the original full case for comparison",
    )
    p.add_argument(
        "--loop-shift-iterations",
        type=int,
        default=0,
        metavar="N",
        help=(
            "after the reduced run, N times: calibrate loop shifts against "
            "the full network (see loop-shifts) and re-solve (default: 0, "
            "no shifts)"
        ),
    )
    p.add_argument(
        "--loop-shift-damping",
        type=float,
        default=1.0,
        metavar="A",
        help="fraction of each shift correction applied, in (0, 1] (default: 1)",
    )
    p.epilog = "Arguments after a bare '--' are forwarded verbatim to gtopt."


def _cmd_cascade_run(args: argparse.Namespace) -> None:
    extras = list(args.extra_gtopt_args)
    paths = cascade_run(
        args.input,
        target_buses=args.target_buses,
        output_dir=args.output_dir,
        gtopt_bin=args.gtopt_bin,
        distance=args.distance,
        extra_gtopt_args=extras,
        skip_full=not args.also_run_full,
        loop_shift_iterations=args.loop_shift_iterations,
        loop_shift_damping=args.loop_shift_damping,
    )
    for k, v in paths.items():
        print(f"{k}: {v}")


# ---------------------------------------------------------------------------
# loop-shifts
# ---------------------------------------------------------------------------


def _add_loop_shifts_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("full", type=Path, help="the FULL gtopt JSON case")
    p.add_argument(
        "reduced", type=Path, help="the reduced JSON case (gtopt-net reduce)"
    )
    p.add_argument(
        "--busmap",
        type=Path,
        required=True,
        help="the reduction's <reduced>.busmap.csv",
    )
    p.add_argument(
        "--solution",
        type=Path,
        required=True,
        metavar="DIR",
        help="gtopt output directory of the REDUCED case",
    )
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="shifted reduced case (default: overwrite the reduced case)",
    )
    p.add_argument(
        "--tag",
        default=DEFAULT_TAG,
        help=f"schedule stem suffix: phase_shift_deg_<tag> (default: {DEFAULT_TAG})",
    )
    p.add_argument(
        "--damping",
        type=float,
        default=1.0,
        metavar="A",
        help="fraction of the shift correction applied, in (0, 1] (default: 1)",
    )


def _cmd_loop_shifts(args: argparse.Namespace) -> None:
    from gtopt_reduce_network._busmap import load_busmap  # noqa: PLC0415

    full = load_case(args.full)
    reduced = load_case(args.reduced)
    busmap = {r.original_bus_uid: r.cluster_bus_uid for r in load_busmap(args.busmap)}
    out: Path = args.output or args.reduced
    case_dir = out.resolve().parent
    result = calibrate_loop_shifts(
        full,
        reduced,
        busmap,
        args.solution,
        tag=args.tag,
        damping=args.damping,
        case_dir=args.reduced.resolve().parent,
    )
    sched = apply_loop_shifts(reduced, result, case_dir, tag=args.tag)
    save_case(reduced, out)
    report = out.with_suffix("").with_name(out.stem + f".{args.tag}.json")
    report.write_text(
        json.dumps(shift_report(result, args.tag, args.damping), indent=2) + "\n",
        encoding="utf-8",
    )
    print(
        f"loop shifts: DC corridor error RMS {result.rms_before_mw:.3f} -> "
        f"{result.rms_after_mw:.3f} MW, max {result.max_before_mw:.3f} -> "
        f"{result.max_after_mw:.3f} MW; {sched}",
        file=sys.stderr,
    )
    print(str(out))


# ---------------------------------------------------------------------------
# leaf-eliminate / recover-leaves
# ---------------------------------------------------------------------------


def _add_leaf_eliminate_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input gtopt JSON case (LinDistFlow)")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="reduced case JSON (default: <input>.leaves.json)",
    )
    p.add_argument(
        "--leaf-loss-policy",
        required=True,
        choices=LOSS_POLICIES,
        help=(
            "losses of the eliminated branches: keep_lossy = eliminate only "
            "lossless branches (exact); booked_expected = book the loss at the "
            "expected net flow as a constant withdrawal at the junction (see "
            "recover-leaves for the certificate); drop = no losses on the "
            "eliminated branches (MODEL CHANGE)"
        ),
    )
    p.add_argument(
        "--protect-bus",
        action="append",
        default=[],
        metavar="NAME_OR_UID",
        help="never eliminate this bus (repeatable)",
    )
    p.add_argument(
        "--hv-kv",
        type=float,
        default=60.0,
        help="buses at or above this voltage [kV] are never eliminated (default 60)",
    )
    p.add_argument(
        "--max-row-terms",
        type=int,
        default=32,
        help=(
            "largest kept row (variables) a leaf may produce; a bigger row "
            "keeps the leaf (default 32)"
        ),
    )
    p.add_argument(
        "--max-rounds",
        type=int,
        default=None,
        help="stop the subtree collapse after this many rounds (default: none)",
    )
    p.add_argument(
        "--mapping",
        type=Path,
        default=None,
        help="leaf mapping JSON (default: <output>.leafmap.json)",
    )
    p.add_argument(
        "--dry-run",
        action="store_true",
        help="print the counts (and write the mapping) without writing the case",
    )


def _cmd_leaf_eliminate(args: argparse.Namespace) -> None:
    case = load_case(args.input)
    cfg = LeafConfig(
        loss_policy=args.leaf_loss_policy,
        protected_buses=frozenset(str(b) for b in args.protect_bus),
        hv_kv=args.hv_kv,
        max_row_terms=args.max_row_terms,
        max_rounds=args.max_rounds,
    )
    n_buses = len(case.array("bus_array"))
    n_lines = len(case.array("line_array"))
    result = eliminate_leaves(case, cfg, dry_run=args.dry_run)
    out_path: Path = args.output or args.input.with_suffix(".leaves.json")
    map_path: Path = args.mapping or out_path.with_suffix(".leafmap.json")
    save_mapping(result.mapping(cfg.loss_policy), map_path)
    summary = result.summary()
    summary["buses"] = f"{n_buses} -> {n_buses - summary['eliminated_buses']}"
    summary["lines"] = f"{n_lines} -> {n_lines - summary['eliminated_lines']}"
    print(json.dumps(summary, indent=1), file=sys.stderr)
    if not args.dry_run:
        save_case(result.case, out_path)
        print(str(out_path))
    print(str(map_path))


def _add_recover_leaves_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("reduced_dir", type=Path, help="output directory of the reduced run")
    p.add_argument("--mapping", type=Path, required=True, help="leaf mapping JSON")
    p.add_argument("-o", "--output-dir", type=Path, required=True)


def _cmd_recover_leaves(args: argparse.Namespace) -> None:
    rec = recover_leaves(load_mapping(args.mapping), args.reduced_dir)
    paths = save_recovery(rec, args.output_dir)
    print(json.dumps(rec.certificate, indent=1), file=sys.stderr)
    for path in paths.values():
        print(str(path))


# ---------------------------------------------------------------------------
# exact-reduce / exact-recover
# ---------------------------------------------------------------------------


def _add_exact_reduce_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input gtopt JSON case")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="reduced case JSON (default: <input>.exact.json)",
    )
    for rule, what in (
        ("parallel", "parallel-circuit merge"),
        ("series", "series merge of bare degree-2 buses"),
        ("dead-ends", "removal of bare dead-end buses"),
        ("antennas", "collapse of never-binding antennas"),
    ):
        p.add_argument(
            f"--no-{rule}",
            dest=rule.replace("-", "_"),
            action="store_false",
            help=f"skip the {what}",
        )
    p.add_argument(
        "--protect-line",
        type=int,
        action="append",
        default=[],
        metavar="UID",
        help="keep this line unchanged (repeatable)",
    )
    p.add_argument(
        "--protect-bus",
        action="append",
        default=[],
        metavar="NAME_OR_UID",
        help="never eliminate this bus (repeatable)",
    )


def _cmd_exact_reduce(args: argparse.Namespace) -> None:
    case = load_case(args.input)
    cfg = ExactConfig(
        parallel=args.parallel,
        series=args.series,
        dead_ends=args.dead_ends,
        antennas=args.antennas,
        protected_line_uids=tuple(args.protect_line),
        protected_buses=tuple(str(b) for b in args.protect_bus),
        input_dir=str(args.input.resolve().parent),
    )
    result = exact_reduce(case, cfg)
    out_path: Path = args.output or args.input.with_suffix(".exact.json")
    base = out_path.with_suffix("")
    save_case(result.case, out_path)
    save_busmap(result.busmap, base.with_name(base.name + ".busmap.csv"))
    save_linemap(result.linemap, base.with_name(base.name + ".linemap.csv"))
    save_aggregator(result.aggregator, base.with_name(base.name + ".aggregator.csv"))
    save_reducer_config(
        cfg.as_dict(), base.with_name(base.name + ".reducer_config.json")
    )
    save_exact_mapping(result.mapping, base.with_name(base.name + ".exactmap.json"))
    print(json.dumps(result.summary, indent=1), file=sys.stderr)
    print(str(out_path))


def _add_exact_recover_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("reduced_dir", type=Path, help="output directory of the reduced run")
    p.add_argument(
        "--mapping", type=Path, required=True, help="the .exactmap.json file"
    )
    p.add_argument("-o", "--output-dir", type=Path, required=True)


def _cmd_exact_recover(args: argparse.Namespace) -> None:
    path = recover_exact_flows(
        load_exact_mapping(args.mapping), args.reduced_dir, args.output_dir
    )
    print(str(path))


# ---------------------------------------------------------------------------
# hydro network hygiene
# ---------------------------------------------------------------------------


def _add_hydro_check_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input gtopt JSON case")
    p.add_argument(
        "--skip",
        action="append",
        default=[],
        choices=HYDRO_CHECKS,
        help="skip this check (repeatable; default: all checks run)",
    )
    p.add_argument(
        "--no-schedules",
        action="store_true",
        help="do not read file-backed schedules (fmin / fmax / fcost tables); "
        "their values count as unset",
    )
    p.add_argument(
        "--json", type=Path, default=None, help="write the full report as JSON"
    )
    p.add_argument(
        "--fail-on",
        choices=("never", "error", "warning"),
        default="never",
        help="exit 1 when a finding of this severity or worse exists (default: never)",
    )
    p.add_argument(
        "--show",
        choices=("warning", "info", "none"),
        default="warning",
        help="print the findings of this severity or worse (default: warning)",
    )


def _cmd_hydro_check(args: argparse.Namespace) -> None:
    case = load_case(args.input, inline_fragments=True)
    graph = build_hydro_graph(
        case.raw, args.input.parent, read_schedules=not args.no_schedules
    )
    report = run_hydro_checks(graph, skip=args.skip)
    preview = reduce_hydro(
        case.raw, HydroReduceConfig(pass_through=True, ror_series=True)
    )
    data = report.as_dict()
    data["reduction_preview"] = preview.summary()
    order = {"error": 0, "warning": 1, "info": 2, "none": -1}
    for f in report.findings:
        if order[f.severity] <= order[args.show]:
            print(f"[{f.severity}] {f.check}/{f.kind}: {f.message}", file=sys.stderr)
    summary = {
        "severity": data["severity"],
        "counts": {k: v for k, v in data["counts"].items() if v},
        "reduction_preview": data["reduction_preview"],
    }
    print(json.dumps(summary, indent=1))
    if args.json is not None:
        args.json.write_text(json.dumps(data, indent=1), encoding="utf-8")
    sev = data["severity"]
    if (args.fail_on == "error" and sev["error"]) or (
        args.fail_on == "warning" and (sev["error"] or sev["warning"])
    ):
        sys.exit(1)


def _add_hydro_reduce_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("input", type=Path, help="input gtopt JSON case")
    p.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="reduced case JSON (default: <input>.hydro.json)",
    )
    p.add_argument(
        "--mapping",
        type=Path,
        default=None,
        help="hydro mapping JSON (default: <output>.hydromap.json)",
    )
    p.add_argument(
        "--pass-through",
        action="store_true",
        help="EXACT: fold pass-through junctions (one inlet, one plain outlet, "
        "or a lone drain) into the adjacent waterway / turbine",
    )
    p.add_argument(
        "--ror-series",
        action="store_true",
        help="EXACT: collapse run-of-river series turbine -> junction -> "
        "turbine (see --ror-mode)",
    )
    p.add_argument(
        "--ror-mode",
        choices=ROR_MODES,
        default="coupled",
        help="coupled = keep the downstream generator, tied by a user "
        "constraint g2 = r g1 (exact on any network); merged = one turbine "
        "with the cumulative production factor and one generator (exact "
        "only on one bus; pairs on different buses are skipped) "
        "(default: coupled)",
    )
    p.add_argument(
        "--fix-direction",
        action="store_true",
        help="MODEL CHANGE (reported): clip a negative fmin of physically "
        "one-way waterways at 0",
    )
    p.add_argument(
        "--cut-arc",
        action="append",
        default=[],
        metavar="WATERWAY",
        help="MODEL CHANGE (reported): remove this waterway, e.g. to break a "
        "cycle (repeatable)",
    )
    p.add_argument(
        "--protect-junction",
        action="append",
        default=[],
        metavar="NAME_OR_UID",
        help="never remove this junction (repeatable)",
    )
    p.add_argument(
        "--dry-run",
        action="store_true",
        help="print the counts (and write the mapping) without writing the case",
    )


def _cmd_hydro_reduce(args: argparse.Namespace) -> None:
    if not (args.pass_through or args.ror_series or args.fix_direction or args.cut_arc):
        raise ValueError(
            "hydro-reduce: nothing to do; choose --pass-through, --ror-series, "
            "--fix-direction and/or --cut-arc"
        )
    case = load_case(args.input, inline_fragments=True)
    cfg = HydroReduceConfig(
        pass_through=args.pass_through,
        ror_series=args.ror_series,
        ror_mode=args.ror_mode,
        fix_direction=args.fix_direction,
        cut_arcs=tuple(args.cut_arc),
        protect=frozenset(str(j) for j in args.protect_junction),
    )
    result = reduce_hydro(case.raw, cfg)
    out_path: Path = args.output or args.input.with_suffix(".hydro.json")
    map_path: Path = args.mapping or out_path.with_suffix(".hydromap.json")
    save_hydro_mapping(result.mapping(), map_path)
    for line in describe_hydro(result.actions):
        logging.info("%s", line)
    for change in result.model_changes:
        logging.warning("MODEL CHANGE %s", json.dumps(change))
    print(json.dumps(result.summary(), indent=1), file=sys.stderr)
    if not args.dry_run:
        case.raw = result.planning
        save_case(case, out_path)
        print(str(out_path))
    print(str(map_path))


def _add_hydro_recover_parser(p: argparse.ArgumentParser) -> None:
    p.add_argument("reduced_dir", type=Path, help="output directory of the reduced run")
    p.add_argument("--mapping", type=Path, required=True, help="hydro mapping JSON")
    p.add_argument("-o", "--output-dir", type=Path, required=True)


def _cmd_hydro_recover(args: argparse.Namespace) -> None:
    rec = recover_hydro(load_hydro_mapping(args.mapping), args.reduced_dir)
    path = save_hydro_recovery(rec, args.output_dir)
    print(json.dumps(rec.certificate, indent=1), file=sys.stderr)
    print(str(path))


if __name__ == "__main__":
    main()

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Top-level ``reduce`` driver: orchestrates the load → simplify → cluster
→ aggregate → rewrite → save pipeline.

This module is intentionally CLI-agnostic: it takes a ``Case`` plus a
``ReduceConfig`` and returns a ``ReduceResult`` ready to be written to
disk. ``main.py`` wraps it with argparse and CSV/JSON dumps.
"""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np

from gtopt_reduce_network._aggregate import (
    CORRIDOR_CAPACITY_RULES,
    AggregatedLine,
    CorridorRule,
    aggregate_lines,
)
from gtopt_reduce_network._busmap import AggregatorRow, BusmapRow, LinemapRow
from gtopt_reduce_network._cluster import (
    build_busmap,
    has_pricing_metadata,
    nearest_anchor_busmap,
    pricing_node_uids,
    reference_pricing_node_uids,
    select_anchors,
)
from gtopt_reduce_network._components import (
    expand_busmap_with_eliminated,
    rewrite_component_buses,
)
from gtopt_reduce_network._distance import (
    ptdf_distance_matrix,
    reactance_shortest_path_matrix,
    zbus_distance_matrix,
)
from gtopt_reduce_network._io import Case, resolve_bus_ref
from gtopt_reduce_network._local_simplify import MergeNode, simplify_local
from gtopt_reduce_network._protected_lines import collect_protected_lines
from gtopt_reduce_network._partition_nx import build_busmap_nx
from gtopt_reduce_network._ptdf_fit import PtdfFitConfig, apply_ptdf_fit
from gtopt_reduce_network._line_conversion import (
    LineConversionRow,
    build_line_conversion,
)
from gtopt_reduce_network._line_schedules import aggregate_line_schedules
from gtopt_reduce_network._simplify import apply_loss_mode, apply_transport_only
from gtopt_reduce_network._topology import (
    PU_LINE_VOLTAGE,
    LineGraph,
    LineScheduleResolver,
    build_line_graph,
    default_line_voltage,
)

logger = logging.getLogger(__name__)

_TMAX_FIELDS = ("tmax_ab", "tmax_ba")


_LOSS_MODES = ("keep", "linear", "off", "uplift", "gen-lossfactor")
_COLLISION_MODES = ("replace", "add", "compound")
_PARTITIONS = ("hac", "louvain-mincut")
_NX_WEIGHTS = ("capacity", "susceptance")
#: schedules a DC equivalent line takes from its originals (no impedance)
_DC_SCHEDULE_FIELDS = frozenset({"active", "tmax_ab", "tmax_ba"})
_REACTANCE_RULES = ("series-parallel", "ptdf-fit")
_PRICING_PRIORITY = ("auto", "on", "off")
_RETAIN_MODES = ("", "pricing-nodes")


@dataclass(slots=True)
class ReduceConfig:
    target_buses: int
    distance: str = "reactance-shortest-path"  # | "zbus" | "ptdf"
    reactance_rule: str = "series-parallel"
    # Capacity of an AC inter-cluster equivalent (``_aggregate``):
    # "share" = the flow splits over the members by susceptance (clusters
    # as copper plates), limited by the first member to bind; "sum" = the
    # members' capacities added (optimistic, the pre-1.4 rule).
    corridor_capacity: str = "share"
    user_anchor_uids: tuple[int, ...] = ()
    min_load_mw: float | None = None
    min_gen_capacity_mw: float | None = None
    include_reservoir_hosts: bool = True
    skip_local_simplify: bool = False
    drop_lines_below_mw: float | None = None
    integer_uid_offset: int = 1_000_000  # synth bus uid = offset + cluster idx
    # --- DC-line classification thresholds --------------------------------
    # A line is treated as DC (no KVL, transport capacity only) when its
    # reactance X <= dc_reactance_threshold (near-jumper, pu; default 1e-4
    # = PSS/E THRSHZ closed-switch standard), its voltage level (from bus
    # names) <= dc_voltage_threshold [kV] (sub-transmission), or its
    # capacity max(tmax_ab, tmax_ba) <= dc_power_threshold [MW].  The
    # voltage and power rules are disabled at 0.
    dc_reactance_threshold: float = 1e-4
    dc_voltage_threshold: float = 0.0
    dc_power_threshold: float = 0.0  # off by default; ≤30 MW recommended
    # --- Constraint-referenced line protection ----------------------------
    # Keep every line referenced by a full-model constraint (user
    # constraints, pampl files, line commitment) INTACT (original
    # uid/name/params, endpoints pinned as anchors) so its constraint stays
    # valid in the reduced case — essential when the reduced commitment is
    # used as a MIP warm-start seed for the full model.
    protect_constraint_lines: bool = False
    # Line uids to keep intact (same treatment as constraint-referenced
    # lines), e.g. an interconnector the study is about.
    protected_line_uids: tuple[int, ...] = ()
    # --- Partition backend -------------------------------------------------
    partition: str = "hac"  # hac | louvain-mincut
    nx_weight: str = "capacity"  # capacity | susceptance (louvain-mincut only)
    seed: int = 0  # louvain community seed (louvain-mincut only)
    # --- Transport / loss simplifications ---------------------------------
    transport_only: bool = False  # set options.use_kirchhoff=false
    loss_mode: str = "keep"  # keep | linear | off | uplift
    loss_uplift_pct: float = 3.0  # only used when loss_mode="uplift"
    loss_uplift_collision: str = "replace"  # replace | add | compound
    # When non-empty, also aggregate per-line parquet schedules
    # (Line/<field>.parquet) into sibling Line/<field>_<reduced_tag>.parquet
    # files; the reduced JSON's per-line field references the new stem.
    reduced_tag: str = ""
    # Directory containing the original case's Line/ subtree.  Defaults
    # to the parent dir of the input JSON; the cascade-reduced flow
    # passes it explicitly.
    parquet_case_dir: str | None = None
    # --- Fixed bus grouping (zonal / country equivalents) -----------------
    # When non-empty, the partition is NOT computed: every bus uid is
    # mapped to the named group given here (e.g. {"CL", "PE"} for a
    # two-node interconnection model), local simplification is skipped,
    # and ``target_buses`` is ignored (= number of groups).  The group
    # representative bus is the smallest user anchor uid in the group,
    # else the smallest bus uid.  Lines between groups are aggregated
    # (capacities summed); lines inside a group vanish.
    bus_groups: dict[int, str] = field(default_factory=dict)
    # --- PTDF-fitted corridor reactances (reactance_rule="ptdf-fit") -------
    # fit the AC corridor reactances to the full case's
    # own corridor flows (``Line/flow_sol`` of a gtopt output directory),
    # see ``_ptdf_fit``.  Only read with reactance_rule="ptdf-fit".
    fit_flows_dir: str | None = None
    fit_blocks: tuple[int, ...] = ()  # block uids of the samples (all: ())
    fit_regularization_mw: float = 30.0  # MW per decade toward series-parallel
    fit_max_decades: float = 1.0
    fit_weight: str = "duration"  # duration | uniform
    # --- Pricing nodes (Bus.pricing_node, unset = true) ---------------------
    # "auto": rank pricing nodes first among the retained buses (anchors)
    # when some bus carries pricing-node metadata (a converted CEN case);
    # "on" always, "off" never (the injection-based anchors of before).
    pricing_node_priority: str = "auto"
    # "pricing-nodes": retain exactly the pricing nodes (the full DC
    # network of the market) and fold every other bus onto its nearest
    # one; ``target_buses`` is ignored.
    retain: str = ""

    def __post_init__(self) -> None:
        if self.reactance_rule not in _REACTANCE_RULES:
            raise ValueError(
                f"reactance_rule must be one of {_REACTANCE_RULES}, "
                f"got {self.reactance_rule!r}"
            )
        if self.corridor_capacity not in CORRIDOR_CAPACITY_RULES:
            raise ValueError(
                f"corridor_capacity must be one of {CORRIDOR_CAPACITY_RULES}, "
                f"got {self.corridor_capacity!r}"
            )
        if self.reactance_rule == "ptdf-fit" and not self.fit_flows_dir:
            raise ValueError(
                "reactance_rule='ptdf-fit' needs fit_flows_dir (a gtopt "
                "output directory of the full case)"
            )
        if self.loss_mode not in _LOSS_MODES:
            raise ValueError(
                f"loss_mode must be one of {_LOSS_MODES}, got {self.loss_mode!r}"
            )
        if self.loss_uplift_collision not in _COLLISION_MODES:
            raise ValueError(
                f"loss_uplift_collision must be one of {_COLLISION_MODES}, "
                f"got {self.loss_uplift_collision!r}"
            )
        if self.partition not in _PARTITIONS:
            raise ValueError(
                f"partition must be one of {_PARTITIONS}, got {self.partition!r}"
            )
        if self.nx_weight not in _NX_WEIGHTS:
            raise ValueError(
                f"nx_weight must be one of {_NX_WEIGHTS}, got {self.nx_weight!r}"
            )
        if self.pricing_node_priority not in _PRICING_PRIORITY:
            raise ValueError(
                f"pricing_node_priority must be one of {_PRICING_PRIORITY}, "
                f"got {self.pricing_node_priority!r}"
            )
        if self.retain not in _RETAIN_MODES:
            raise ValueError(
                f"retain must be one of {_RETAIN_MODES[1:]}, got {self.retain!r}"
            )
        if self.retain and self.bus_groups:
            raise ValueError("retain and bus_groups are mutually exclusive")
        if self.dc_reactance_threshold < 0.0:
            raise ValueError(
                "dc_reactance_threshold must be >= 0, got "
                f"{self.dc_reactance_threshold}"
            )
        if self.dc_voltage_threshold < 0.0:
            raise ValueError(
                f"dc_voltage_threshold must be >= 0, got {self.dc_voltage_threshold}"
            )
        if self.dc_power_threshold < 0.0:
            raise ValueError(
                f"dc_power_threshold must be >= 0, got {self.dc_power_threshold}"
            )

    def as_dict(self) -> dict[str, Any]:
        return {
            "target_buses": self.target_buses,
            "distance": self.distance,
            "reactance_rule": self.reactance_rule,
            "corridor_capacity": self.corridor_capacity,
            "user_anchor_uids": list(self.user_anchor_uids),
            "min_load_mw": self.min_load_mw,
            "min_gen_capacity_mw": self.min_gen_capacity_mw,
            "include_reservoir_hosts": self.include_reservoir_hosts,
            "skip_local_simplify": self.skip_local_simplify,
            "drop_lines_below_mw": self.drop_lines_below_mw,
            "integer_uid_offset": self.integer_uid_offset,
            "dc_reactance_threshold": self.dc_reactance_threshold,
            "dc_voltage_threshold": self.dc_voltage_threshold,
            "dc_power_threshold": self.dc_power_threshold,
            "protect_constraint_lines": self.protect_constraint_lines,
            "protected_line_uids": list(self.protected_line_uids),
            "partition": self.partition,
            "nx_weight": self.nx_weight,
            "seed": self.seed,
            "transport_only": self.transport_only,
            "loss_mode": self.loss_mode,
            "loss_uplift_pct": self.loss_uplift_pct,
            "loss_uplift_collision": self.loss_uplift_collision,
            "reduced_tag": self.reduced_tag,
            "parquet_case_dir": self.parquet_case_dir,
            "bus_groups": {str(k): v for k, v in sorted(self.bus_groups.items())},
            "pricing_node_priority": self.pricing_node_priority,
            "retain": self.retain,
            # the fit keys only with the rule: the default output is unchanged
            **(
                {
                    "fit_flows_dir": self.fit_flows_dir,
                    "fit_blocks": list(self.fit_blocks),
                    "fit_regularization_mw": self.fit_regularization_mw,
                    "fit_max_decades": self.fit_max_decades,
                    "fit_weight": self.fit_weight,
                }
                if self.reactance_rule == "ptdf-fit"
                else {}
            ),
        }


@dataclass(slots=True)
class ReduceResult:
    case: Case  # the reduced case (mutated copy)
    busmap: list[BusmapRow]
    linemap: list[LinemapRow]
    aggregator: list[AggregatorRow]
    aggregated_lines: list[AggregatedLine]
    eliminated_buses: list[int] = field(default_factory=list)
    anchor_uids: list[int] = field(default_factory=list)
    #: synthetic local-simplify line uid -> how it combines its originals
    merge_trees: dict[int, MergeNode] = field(default_factory=dict)
    #: every original line as a function of the reduced line that carries it
    line_conversion: list[LineConversionRow] = field(default_factory=list)
    #: the fit report of reactance_rule="ptdf-fit" (None otherwise)
    ptdf_fit_report: dict[str, Any] | None = None
    #: parallel line groups local simplify left unmerged (LinDistFlow
    #: case, members with different r/x): surviving line uids per pair
    skipped_parallel: list[list[int]] = field(default_factory=list)
    #: the corridor capacity rule the equivalents were built with
    corridor_capacity: str = "share"
    #: original lines kept unchanged because an equivalent cannot carry
    #: their tap / phase-shift / LinDistFlow / shunt data
    kept_line_uids: list[int] = field(default_factory=list)


def reduce_case(case: Case, config: ReduceConfig) -> ReduceResult:
    """Run the full reduction pipeline against ``case`` (not mutated)."""
    # Operate on a deep copy so the caller's Case is untouched.
    work = case.deepcopy()
    schedules = None
    bus_schedules = None
    if config.parquet_case_dir:
        input_directory = work.options.get("input_directory", ".") or "."
        input_root = Path(config.parquet_case_dir) / str(input_directory)
        schedules = LineScheduleResolver(input_root / "Line")
        bus_schedules = LineScheduleResolver(input_root / "Bus")
    graph = build_line_graph(
        work,
        dc_reactance_threshold=config.dc_reactance_threshold,
        dc_voltage_threshold=config.dc_voltage_threshold,
        dc_power_threshold=config.dc_power_threshold,
        schedules=schedules,
    )
    logger.info(
        "loaded %d buses, %d lines (%d skipped, %d DC)",
        graph.n_buses,
        graph.n_lines,
        len(graph.skipped_line_uids),
        len(graph.dc_line_uids),
    )

    # 0. Constraint-referenced lines to keep intact ------------------------
    protected_line_uids: set[int] = set()
    protected_bus_uids: set[int] = set()
    if config.protect_constraint_lines:
        input_dir = Path(config.parquet_case_dir) if config.parquet_case_dir else None
        protected_line_uids, protected_bus_uids = collect_protected_lines(
            work, input_dir=input_dir
        )
    if config.protected_line_uids:
        by_uid = {int(ln["uid"]): ln for ln in work.array("line_array")}
        for u in config.protected_line_uids:
            ln = by_uid.get(int(u))
            if ln is None:
                raise ValueError(f"protected line uid {u} not in line_array")
            protected_line_uids.add(int(u))
            for end in ("bus_a", "bus_b"):
                b = resolve_bus_ref(work, ln.get(end))
                if b is not None:
                    protected_bus_uids.add(int(b))

    # 0b. Pricing nodes ----------------------------------------------------
    # The CMg reference (Quillota 220 kV) is retained by every reduction;
    # under ``retain`` every pricing node is, and local simplify must not
    # eliminate one.
    pricing_priority = config.pricing_node_priority == "on" or (
        config.pricing_node_priority == "auto" and has_pricing_metadata(work)
    )
    reference_uids: set[int] = (
        set(reference_pricing_node_uids(work))
        if pricing_priority or config.retain
        else set()
    )
    retained_pricing: set[int] = (
        pricing_node_uids(work) if config.retain == "pricing-nodes" else set()
    )
    if pricing_priority and not config.retain:
        # Ratio reduction: local simplify keeps the IDENTIFIED pricing
        # nodes (an explicit ``pricing_node: true`` or an operator key);
        # a bare series bus that is a pricing node only by default is
        # still merged (exact for the DC flows).
        retained_pricing = {
            int(b["uid"])
            for b in work.array("bus_array")
            if b.get("pricing_node") is True
            or (b.get("pricing_node_key") and b.get("pricing_node") is not False)
        }
    if config.retain and not retained_pricing:
        raise ValueError("retain='pricing-nodes': the case has no pricing node")

    # 1. Local simplify ----------------------------------------------------
    dc_mask = graph.line_is_dc
    assert dc_mask is not None  # noqa: S101 - invariant / type narrowing
    simplified_buses = list(graph.bus_uids)
    surviving_uids = list(graph.line_uids)
    surviving_a_uids = [
        graph.bus_uids[int(graph.line_a[i])] for i in range(graph.n_lines)
    ]
    surviving_b_uids = [
        graph.bus_uids[int(graph.line_b[i])] for i in range(graph.n_lines)
    ]
    surviving_x = list(map(float, graph.line_x))
    surviving_r = list(map(float, graph.line_r))
    surviving_fab = list(map(float, graph.line_fab))
    surviving_fba = list(map(float, graph.line_fba))
    surviving_dc = [bool(v) for v in dc_mask]
    local_linemap: list[LinemapRow] = []
    # surviving line uid -> the original line uids it carries (identity
    # unless local simplify merged lines into a synthetic uid)
    originals_of: dict[int, list[int]] = {}
    # surviving synthetic uid -> how it combines its originals (series /
    # parallel tree), so the line schedules fold through the merges
    merge_trees: dict[int, MergeNode] = {}
    eliminated_buses: list[int] = []
    parent_of_eliminated: dict[int, int] = {}
    skipped_parallel: list[list[int]] = []

    if not config.skip_local_simplify and not config.bus_groups:
        # DC lines are controllable devices, not impedances: exclude them
        # from the (exact-for-DC-OPF) X-based merges and pin their endpoint
        # buses so degree-2 elimination cannot swallow a converter station.
        injection_set = (
            _injection_bus_set(work)
            | _dc_endpoint_bus_uids(graph)
            | protected_bus_uids
            | reference_uids
            | retained_pricing
        )
        xfmr_uids, frozen_uids, line_kv = _line_merge_flags(work)
        sr = simplify_local(
            _ac_only_graph(graph, frozenset(protected_line_uids)),
            injection_bus_uids=injection_set,
            require_equal_rx=is_lindistflow_case(work),
            series_barrier_line_uids=xfmr_uids,
            frozen_line_uids=frozen_uids,
            line_kv=line_kv,
        )
        if sr.series_blocked_buses:
            logger.info(
                "local-simplify: %d bare bus(es) kept, the chain through them "
                "crosses a transformer or two voltage levels",
                len(sr.series_blocked_buses),
            )
        skipped_parallel = [list(g) for g in sr.skipped_parallel]
        if skipped_parallel:
            logger.info(
                "local-simplify: %d parallel group(s) left unmerged "
                "(LinDistFlow, members with different r/x)",
                len(skipped_parallel),
            )
        # Track parent-of-eliminated for busmap expansion below.
        # The simplest assignment: each eliminated bus points to whichever
        # surviving bus appears first in its outgoing series-merged lines.
        parent_of_eliminated = _eliminated_to_parent(graph, sr.eliminated_buses)
        simplified_buses = list(sr.surviving_buses)
        surviving_uids = list(sr.surviving_line_uids)
        surviving_a_uids = list(sr.surviving_a)
        surviving_b_uids = list(sr.surviving_b)
        surviving_x = list(sr.surviving_x)
        surviving_r = list(sr.surviving_r)
        surviving_fab = list(sr.surviving_fab)
        surviving_fba = list(sr.surviving_fba)
        surviving_dc = [False] * len(surviving_uids)
        for pos in range(graph.n_lines):  # re-append the untouched DC lines
            if not dc_mask[pos]:
                continue
            surviving_uids.append(graph.line_uids[pos])
            surviving_a_uids.append(graph.bus_uids[int(graph.line_a[pos])])
            surviving_b_uids.append(graph.bus_uids[int(graph.line_b[pos])])
            surviving_x.append(float("inf"))
            surviving_r.append(float(graph.line_r[pos]))
            surviving_fab.append(float(graph.line_fab[pos]))
            surviving_fba.append(float(graph.line_fba[pos]))
            surviving_dc.append(True)
        local_linemap = list(sr.linemap)
        originals_of = dict(zip(sr.surviving_line_uids, sr.surviving_absorbed))
        merge_trees = dict(zip(sr.surviving_line_uids, sr.surviving_trees))
        eliminated_buses = list(sr.eliminated_buses)
        logger.info(
            "local-simplify: %d→%d buses, %d→%d lines",
            graph.n_buses,
            len(simplified_buses),
            graph.n_lines,
            len(surviving_uids),
        )

    # 2. Sub-graph over surviving buses/lines ------------------------------
    sub_graph = LineGraph(
        bus_uids=simplified_buses,
        bus_index={u: i for i, u in enumerate(simplified_buses)},
        line_uids=surviving_uids,
        line_a=np.asarray(
            [simplified_buses.index(b) for b in surviving_a_uids], dtype=np.int64
        ),
        line_b=np.asarray(
            [simplified_buses.index(b) for b in surviving_b_uids], dtype=np.int64
        ),
        line_x=np.asarray(surviving_x, dtype=float),
        line_r=np.asarray(surviving_r, dtype=float),
        line_fab=np.asarray(surviving_fab, dtype=float),
        line_fba=np.asarray(surviving_fba, dtype=float),
        line_is_dc=np.asarray(surviving_dc, dtype=bool),
    )

    # 3. Anchors + cluster -------------------------------------------------
    # Pin the endpoints of protected lines so both survive in DISTINCT
    # clusters → the protected line stays an inter-cluster edge (kept
    # below with its original identity).
    anchor_uids = tuple(config.user_anchor_uids) + tuple(
        b for b in protected_bus_uids if b in set(simplified_buses)
    )
    anchor_bus_uids: list[int] = list(config.user_anchor_uids)
    if config.retain:
        # Retained buses: every pricing node, plus the user / protected /
        # reference anchors (a protected line keeps its two ends).
        surviving_set = set(simplified_buses)
        anchor_bus_uids = sorted(
            (retained_pricing | set(anchor_uids) | reference_uids) & surviving_set
        )
    elif not config.bus_groups:
        anchor_bus_uids = list(
            select_anchors(
                work,
                target_buses=config.target_buses,
                surviving_bus_uids=simplified_buses,
                user_anchor_uids=anchor_uids,
                min_load_mw=config.min_load_mw,
                min_gen_capacity_mw=config.min_gen_capacity_mw,
                include_reservoir_hosts=config.include_reservoir_hosts,
                pricing_priority=pricing_priority,
                reference_uids=sorted(reference_uids),
            ).bus_uids
        )
    # Pricing priority that fills all K slots with retained buses: the
    # partition is the nearest-retained-bus one (HAC would split a cluster
    # holding two anchors and leave an anchorless one, K + 1 buses).
    anchors_fill_k = (
        pricing_priority
        and not config.bus_groups
        and config.partition == "hac"
        and len(set(anchor_bus_uids) & set(simplified_buses)) >= config.target_buses
    )
    if config.retain or anchors_fill_k:
        # Nearest retained bus by the electrical distance (reactance
        # shortest path by default): a non-pricing bus (tap, collector,
        # auxiliary) folds onto the pricing node it is most tightly
        # coupled to, which moves its injection the shortest electrical
        # way and leaves the flows between retained buses least changed.
        busmap = nearest_anchor_busmap(
            simplified_buses,
            _distance_matrix(sub_graph, config.distance),
            anchor_bus_uids,
        )
    elif config.bus_groups:
        # Fixed groups: no anchor selection (the groups ARE the partition).
        busmap = busmap_from_groups(
            simplified_buses, config.bus_groups, config.user_anchor_uids
        )
    elif config.partition == "louvain-mincut":
        busmap = build_busmap_nx(
            sub_graph,
            target_buses=config.target_buses,
            anchors=anchor_bus_uids,
            weight_mode=config.nx_weight,
            seed=config.seed,
        )
    else:
        # The distance matrix is only needed by the HAC path (the ptdf
        # metric in particular is dense and expensive — skip when unused).
        distance = _distance_matrix(sub_graph, config.distance)
        busmap = build_busmap(
            simplified_buses,
            distance,
            target_buses=config.target_buses,
            anchors=anchor_bus_uids,
        )
    cluster_of_bus_simplified = {
        row.original_bus_uid: row.cluster_bus_uid for row in busmap
    }

    # 4. Expand busmap to cover eliminated buses too ----------------------
    full_busmap = expand_busmap_with_eliminated(
        busmap,
        eliminated_buses,
        parent_bus_of_eliminated=parent_of_eliminated,
    )
    cluster_of_bus_full = {
        row.original_bus_uid: row.cluster_bus_uid for row in full_busmap
    }

    # 4b. Lines whose data an equivalent cannot carry ---------------------
    # A tap, phase shift, LinDistFlow or shunt field (``_is_frozen_line``)
    # has no well-defined value on a merged corridor: such a line keeps
    # its identity (re-emitted unchanged between the cluster
    # representatives, like a protected line) when it joins two clusters;
    # inside one cluster it vanishes like every intra-cluster line, which
    # is reported.  Local simplify never merged it.
    kept_line_uids, dropped_line_uids = _split_identity_lines(
        work, graph, protected_line_uids, cluster_of_bus_full
    )
    bypass_uids = protected_line_uids | kept_line_uids | dropped_line_uids

    # 5. Aggregate inter-cluster lines ------------------------------------
    # Protected (constraint-referenced) lines bypass aggregation: they are
    # re-emitted UNCHANGED below (original uid/name/params) so their
    # constraint stays valid.  Filter them out of the aggregation input so
    # their capacity is not also folded into a corridor (double count).
    if bypass_uids:
        keep = [i for i, u in enumerate(surviving_uids) if u not in bypass_uids]
        surviving_uids = [surviving_uids[i] for i in keep]
        surviving_a_uids = [surviving_a_uids[i] for i in keep]
        surviving_b_uids = [surviving_b_uids[i] for i in keep]
        surviving_x = [surviving_x[i] for i in keep]
        surviving_r = [surviving_r[i] for i in keep]
        surviving_fab = [surviving_fab[i] for i in keep]
        surviving_fba = [surviving_fba[i] for i in keep]
        surviving_dc = [surviving_dc[i] for i in keep]

    next_uid = (max(graph.line_uids) if graph.line_uids else 0) + 100_001
    agg_lines, agg_linemap = aggregate_lines(
        surviving_uids,
        surviving_a_uids,
        surviving_b_uids,
        surviving_x,
        surviving_r,
        surviving_fab,
        surviving_fba,
        cluster_of_bus_simplified,
        next_line_uid=next_uid,
        surviving_is_dc=surviving_dc,
        corridor=CorridorRule(
            capacity=config.corridor_capacity,
            require_equal_rx=is_lindistflow_case(work),
        ),
    )
    fit_report: dict[str, Any] | None = None
    if config.reactance_rule == "ptdf-fit":
        fit_report = apply_ptdf_fit(
            agg_lines,
            graph,
            cluster_of_bus_full,
            protected_line_uids | kept_line_uids,
            PtdfFitConfig(
                flows_dir=str(config.fit_flows_dir),
                blocks=config.fit_blocks,
                regularization_mw=config.fit_regularization_mw,
                max_decades=config.fit_max_decades,
                weight=config.fit_weight,
                case_json={"simulation": work.simulation},
            ),
        )

    # An AC equivalent with a transformer among its original lines is
    # written as one (``type: "transformer"``): gtopt's sanity check then
    # judges its X/R against the transformer ceiling, not the line one.
    _mark_transformer_equivalents(work, agg_lines, originals_of)

    built_corridors = list(agg_lines)
    # Optional cap pruning.
    if config.drop_lines_below_mw is not None:
        thr = float(config.drop_lines_below_mw)
        agg_lines = [ln for ln in agg_lines if max(ln.tmax_ab, ln.tmax_ba) >= thr]

    # 6. Build the reduced JSON system arrays ------------------------------
    # Snapshot the ORIGINAL line_array before it gets replaced below — the
    # schedule aggregator needs scalar fallback values keyed by original uid.
    original_line_array = list(work.system.get("line_array", []))
    cluster_bus_uids = sorted({row.cluster_bus_uid for row in full_busmap})
    work.system["bus_array"] = _build_bus_array(
        work,
        cluster_bus_uids,
        work.bus_name_by_uid,
        members=_members_of(full_busmap),
        bus_schedules=bus_schedules,
    )
    reduced_lines = _build_line_array(
        agg_lines, work.bus_name_by_uid, default_v=default_line_voltage(case)
    )
    # Re-emit protected lines UNCHANGED (original uid/name/reactance/tmax/
    # voltage/lossfactor/type): their endpoints are anchors so they survive
    # in their own clusters, keeping each line's identity — and its
    # constraint — valid.  Bus refs are remapped to the endpoint's cluster
    # representative (itself, for an anchor) for robustness.
    if protected_line_uids:
        # Protected uids were collected from (or validated against) this
        # very line_array.
        by_uid = {int(ln["uid"]): ln for ln in original_line_array}
        for u in sorted(protected_line_uids):
            src = by_uid[u]
            if config.bus_groups:
                ends = []
                for end in ("bus_a", "bus_b"):
                    try:
                        b = resolve_bus_ref(work, src.get(end))
                    except (KeyError, TypeError):
                        b = None
                    ends.append(cluster_of_bus_full.get(b, b))
                if ends[0] == ends[1]:
                    logger.warning(
                        "protected line uid=%d lies inside one bus group; "
                        "dropped (intra-group lines vanish)",
                        u,
                    )
                    continue
            reduced_lines.append(_reemit_line(work, src, cluster_of_bus_full))
        logger.info(
            "re-emitted %d protected lines with original identity",
            len(protected_line_uids),
        )
    if kept_line_uids:
        by_uid = {int(ln["uid"]): ln for ln in original_line_array}
        for u in sorted(kept_line_uids):
            reduced_lines.append(_reemit_line(work, by_uid[u], cluster_of_bus_full))
        logger.info(
            "kept %d line(s) with tap / phase-shift / LinDistFlow / shunt "
            "data unchanged (no equivalent can carry them): uids %s",
            len(kept_line_uids),
            sorted(kept_line_uids)[:20],
        )
    work.system["line_array"] = reduced_lines

    # 7. Rewrite component bus refs ---------------------------------------
    aggregator = rewrite_component_buses(
        work,
        cluster_of_bus_full,
        bus_name_by_uid={
            u: work.bus_name_by_uid.get(u, f"bus_{u}") for u in cluster_bus_uids
        },
        move_to_pricing_node=bool(config.retain),
    )

    # Reindex bus name maps for the reduced case.
    work.bus_uid_by_name = {
        n: u for u, n in work.bus_name_by_uid.items() if u in set(cluster_bus_uids)
    }
    work.bus_name_by_uid = {
        u: n for u, n in work.bus_name_by_uid.items() if u in set(cluster_bus_uids)
    }

    # 8. Optional model-side simplifications ------------------------------
    if config.transport_only:
        apply_transport_only(work)
    if config.loss_mode != "keep":
        apply_loss_mode(
            work,
            config.loss_mode,
            config.loss_uplift_pct,
            collision=config.loss_uplift_collision,
        )

    # 9. Optional per-line parquet schedule aggregation -------------------
    if not config.reduced_tag:
        _warn_static_schedules(original_line_array, agg_lines, merge_trees)
    if config.reduced_tag and config.parquet_case_dir:
        input_directory = work.options.get("input_directory", ".") or "."
        field_to_stem = aggregate_line_schedules(
            case_dir=Path(config.parquet_case_dir),
            input_directory=str(input_directory),
            reduced_tag=config.reduced_tag,
            aggregated_lines=agg_lines,
            original_line_array=original_line_array,
            merge_trees=merge_trees,
            corridor_capacity=config.corridor_capacity,
            simulation=work.raw.get("simulation"),
            default_voltage=default_line_voltage(work),
        )
        # Rewrite each reduced line's JSON entry: replace the scalar value
        # of any aggregated field with the new parquet stem.  DC equivalent
        # lines get the commissioning / capacity schedules (active, tmax)
        # of their originals but never an impedance.
        # Only the equivalents: a protected line keeps its original uid,
        # so its field keeps pointing at the original schedule (or stays
        # a scalar); the new files carry no column for it.
        eq_uids = {ln.uid for ln in agg_lines}
        if field_to_stem:
            n_rewritten = 0
            for ln in work.array("line_array"):
                if int(ln["uid"]) not in eq_uids:
                    continue
                n_rewritten += 1
                is_dc = ln.get("type") == "dc"
                for fname, new_stem in field_to_stem.items():
                    if is_dc and fname not in _DC_SCHEDULE_FIELDS:
                        continue
                    if fname.startswith("tmax_") and fname not in ln:
                        continue  # unlimited equivalent: no limit schedule
                    ln[fname] = new_stem
            logger.info(
                "line-schedule: rewrote %d reduced line entries with stems for %s",
                n_rewritten,
                list(field_to_stem),
            )

    return ReduceResult(
        case=work,
        busmap=full_busmap,
        linemap=local_linemap
        + agg_linemap
        + [
            LinemapRow(
                original_line_uid=u,
                equivalent_line_uid=None,
                rule="intra-cluster",
            )
            for u in sorted(dropped_line_uids)
        ],
        aggregator=aggregator,
        aggregated_lines=agg_lines,
        eliminated_buses=eliminated_buses,
        anchor_uids=anchor_bus_uids,
        merge_trees=merge_trees,
        line_conversion=build_line_conversion(
            (int(ln["uid"]) for ln in original_line_array),
            graph,
            built_corridors,
            merge_trees,
            (int(ln["uid"]) for ln in reduced_lines),
        ),
        ptdf_fit_report=fit_report,
        skipped_parallel=skipped_parallel,
        corridor_capacity=config.corridor_capacity,
        kept_line_uids=sorted(kept_line_uids),
    )


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def busmap_from_groups(
    bus_uids: list[int],
    groups: dict[int, str],
    anchor_uids: tuple[int, ...] = (),
) -> list[BusmapRow]:
    """Busmap for a fixed bus → group assignment.

    Every bus in ``bus_uids`` must have a group.  The representative
    (cluster) bus of a group is its smallest anchor uid, else its smallest
    bus uid — so the reduced bus keeps a real bus identity/name.
    """
    missing = [u for u in bus_uids if u not in groups]
    if missing:
        raise ValueError(
            f"{len(missing)} bus(es) have no group (first: {missing[:5]}); "
            "every bus must be assigned when bus groups are given"
        )
    anchors = set(anchor_uids)
    members: dict[str, list[int]] = {}
    for u in bus_uids:
        members.setdefault(groups[u], []).append(u)
    rep_of: dict[str, int] = {}
    for g, us in members.items():
        g_anchors = sorted(a for a in us if a in anchors)
        rep_of[g] = g_anchors[0] if g_anchors else min(us)
    logger.info(
        "bus groups: %s",
        ", ".join(
            f"{g}={len(us)} buses (rep {rep_of[g]})" for g, us in members.items()
        ),
    )
    return [
        BusmapRow(original_bus_uid=u, cluster_bus_uid=rep_of[groups[u]])
        for u in bus_uids
    ]


def bus_groups_from_regex(case: Case, pattern: str) -> dict[int, str]:
    """Group buses by a regex on the bus name (group 1, else whole match).

    Buses whose name does not match are an error — the grouping must be
    total so no bus silently forms its own node.
    """
    import re  # pylint: disable=import-outside-toplevel

    rx = re.compile(pattern)
    out: dict[int, str] = {}
    unmatched: list[str] = []
    for uid, name in case.bus_name_by_uid.items():
        m = rx.search(str(name))
        if m is None:
            unmatched.append(str(name))
            continue
        out[int(uid)] = m.group(1) if m.groups() else m.group(0)
    if unmatched:
        raise ValueError(
            f"--bus-group-regex {pattern!r} does not match {len(unmatched)} "
            f"bus name(s) (first: {unmatched[:5]})"
        )
    return out


def bus_groups_from_csv(case: Case, path: Path) -> dict[int, str]:
    """Read a ``bus,group`` CSV (bus = uid or name) into a uid → group map."""
    import csv  # pylint: disable=import-outside-toplevel

    out: dict[int, str] = {}
    with path.open("r", encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f):
            ref: Any = row["bus"].strip()
            if ref.lstrip("-").isdigit():
                ref = int(ref)
            uid = resolve_bus_ref(case, ref)
            assert uid is not None  # noqa: S101 - invariant / type narrowing
            out[int(uid)] = row["group"].strip()
    return out


def _distance_matrix(graph: LineGraph, kind: str) -> np.ndarray:
    if kind == "reactance-shortest-path":
        return reactance_shortest_path_matrix(graph)
    if kind == "zbus":
        return zbus_distance_matrix(graph)
    if kind == "ptdf":
        return ptdf_distance_matrix(graph)
    raise ValueError(
        f"unknown distance metric {kind!r}; "
        "supported: reactance-shortest-path | zbus | ptdf"
    )


def _ac_only_graph(
    graph: LineGraph, exclude_uids: frozenset[int] = frozenset()
) -> LineGraph:
    """Copy of ``graph`` with DC and ``exclude_uids`` lines removed.

    ``exclude_uids`` holds protected (constraint-referenced) lines that
    must not be parallel-merged by local-simplify — they are re-emitted
    with their original identity later.  All buses are kept.
    """
    mask = graph.line_is_dc
    assert mask is not None  # noqa: S101 - invariant / type narrowing
    keep = [
        p
        for p in range(graph.n_lines)
        if not mask[p] and graph.line_uids[p] not in exclude_uids
    ]
    return LineGraph(
        bus_uids=list(graph.bus_uids),
        bus_index=dict(graph.bus_index),
        line_uids=[graph.line_uids[p] for p in keep],
        line_a=graph.line_a[keep],
        line_b=graph.line_b[keep],
        line_x=graph.line_x[keep],
        line_r=graph.line_r[keep],
        line_fab=graph.line_fab[keep],
        line_fba=graph.line_fba[keep],
    )


def is_lindistflow_case(case: Case) -> bool:
    """True when the case runs the LinDistFlow network model
    (``model_options.network_model = "lindistflow"``, also read at the
    top level of ``options``; the mixed per-zone model included) or a bus
    opts into it (``Bus.network_model``).  There P / Q split by r AND x,
    so local simplify merges parallel lines only when their r/x agree."""
    mo = case.options.get("model_options") or {}
    model = mo.get("network_model", case.options.get("network_model"))
    if isinstance(model, str) and model.strip().lower() == "lindistflow":
        return True
    return any(
        isinstance(b.get("network_model"), str)
        and b["network_model"].strip().lower() == "lindistflow"
        for b in case.array("bus_array")
    )


def _dc_endpoint_bus_uids(graph: LineGraph) -> set[int]:
    """Bus uids hosting a DC-line terminal (converter stations)."""
    mask = graph.line_is_dc
    assert mask is not None  # noqa: S101 - invariant / type narrowing
    out: set[int] = set()
    for pos in range(graph.n_lines):
        if mask[pos]:
            out.add(graph.bus_uids[int(graph.line_a[pos])])
            out.add(graph.bus_uids[int(graph.line_b[pos])])
    return out


#: Bus fields that make a bus untouchable for degree-2 elimination: the
#: angle / voltage reference and the LinDistFlow voltage limits / shunt.
_PINNED_BUS_FIELDS = (
    "reference_theta",
    "reference_voltage",
    "vmin_pu",
    "vmax_pu",
    "shunt_q",
)


def _injection_bus_set(case: Case) -> set[int]:
    """Buses local simplify must never eliminate: every bus an element
    of any system array attaches to through ``bus`` (generator, demand,
    battery, capacitor, gas compressor, ...) and every bus with a
    reference, voltage limit or shunt (``_PINNED_BUS_FIELDS``)."""
    out: set[int] = set()
    for name, arr in case.system.items():
        if name in ("bus_array", "line_array") or not isinstance(arr, list):
            continue
        for elem in arr:
            if not isinstance(elem, dict) or "bus" not in elem:
                continue
            try:
                bus_uid = resolve_bus_ref(case, elem.get("bus"))
            except (KeyError, TypeError):
                continue
            if bus_uid is not None:
                out.add(bus_uid)
    for bus in case.array("bus_array"):
        if any(bus.get(k) is not None for k in _PINNED_BUS_FIELDS):
            out.add(int(bus["uid"]))
    return out


#: Line fields a synthetic local-simplify equivalent cannot carry (tap /
#: phase-shift control, LinDistFlow and shunt data): such a line is never
#: merged.  ``tap_ratio`` / ``phase_shift_deg`` freeze unless neutral.
_FROZEN_LINE_FIELDS = (
    "tap_ratio_min",
    "tap_ratio_max",
    "tap_steps",
    "phase_shift_mode",
    "phase_shift_min_deg",
    "phase_shift_max_deg",
    "shunt_q",
    "smax",
    "angle_max_deg",
    "ldf_v0_pu",
    "ldf_drop_offset",
    "ldf_ploss_a",
    "ldf_ploss_b",
    "ldf_qloss_a",
    "ldf_qloss_b",
    "ldf_rating_factor",
    "ldf_phase",
    "ldf_mutual_lines",
    "ldf_mutual_resistance",
    "ldf_mutual_reactance",
)


def _is_frozen_line(line: dict[str, Any]) -> bool:
    """True when merging ``line`` would drop data the equivalent cannot
    carry (``_FROZEN_LINE_FIELDS``, a switchable line, an off-nominal or
    scheduled tap, a phase shift)."""
    if any(line.get(k) is not None for k in _FROZEN_LINE_FIELDS):
        return True
    if line.get("switchable"):
        return True
    for key, neutral in (("tap_ratio", 1.0), ("phase_shift_deg", 0.0)):
        value = line.get(key)
        if value is None:
            continue
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return True  # scheduled / non-scalar
        if float(value) != neutral:
            return True
    return False


def _line_merge_flags(
    case: Case,
) -> tuple[set[int], set[int], dict[int, float]]:
    """``(transformer uids, frozen uids, line uid → kV)`` for local
    simplify: transformers never merge in series, frozen lines never
    merge, and two known line voltages (scalar ``Line.voltage`` > 1, read
    as kV) more than ``KV_REL_TOL`` apart block a series merge."""
    frozen = {int(ln["uid"]) for ln in case.array("line_array") if _is_frozen_line(ln)}
    line_kv: dict[int, float] = {}
    for ln in case.array("line_array"):
        v = ln.get("voltage")
        if isinstance(v, (int, float)) and not isinstance(v, bool) and v > 1.0:
            line_kv[int(ln["uid"])] = float(v)
    return _transformer_line_uids(case), frozen, line_kv


def _reemit_line(
    case: Case, src: dict[str, Any], cluster_of_bus: dict[int, int]
) -> dict[str, Any]:
    """``src`` unchanged (uid, name, every field) with its bus refs
    remapped to the cluster representatives."""
    entry = dict(src)
    for end in ("bus_a", "bus_b"):
        try:
            b = resolve_bus_ref(case, src.get(end))
        except (KeyError, TypeError):
            b = None
        if b is not None:
            rep = cluster_of_bus.get(b, b)
            entry[end] = case.bus_name_by_uid.get(rep, rep)
    return entry


def _split_identity_lines(
    case: Case,
    graph: LineGraph,
    protected_line_uids: set[int],
    cluster_of_bus: dict[int, int],
) -> tuple[set[int], set[int]]:
    """``(kept, dropped)``: the lines with data no equivalent can carry
    (``_is_frozen_line``, protected ones excluded) that join two clusters
    (kept with their identity) or lie inside one (dropped, warned)."""
    pos_of = {u: i for i, u in enumerate(graph.line_uids)}
    kept: set[int] = set()
    dropped: set[int] = set()
    for ln in case.array("line_array"):
        uid = int(ln["uid"])
        pos = pos_of.get(uid)
        if pos is None or uid in protected_line_uids or not _is_frozen_line(ln):
            continue
        ca = cluster_of_bus[graph.bus_uids[int(graph.line_a[pos])]]
        cb = cluster_of_bus[graph.bus_uids[int(graph.line_b[pos])]]
        (dropped if ca == cb else kept).add(uid)
    if dropped:
        logger.warning(
            "%d line(s) with tap / phase-shift / LinDistFlow / shunt data lie "
            "inside one cluster and vanish with it: uids %s",
            len(dropped),
            sorted(dropped)[:20],
        )
    return kept, dropped


def _transformer_line_uids(case: Case) -> set[int]:
    """Uids of the original lines that are transformers
    (``is_transformer_line``, bus kV from ``Bus.voltage``)."""
    buses = {int(b["uid"]): b for b in case.array("bus_array")}

    def kv(ref: Any) -> float | None:
        try:
            uid = resolve_bus_ref(case, ref)
        except (KeyError, TypeError):
            return None
        return _known_kv(buses.get(uid)) if uid is not None else None

    return {
        int(line["uid"])
        for line in case.array("line_array")
        if is_transformer_line(line, kv(line.get("bus_a")), kv(line.get("bus_b")))
    }


def _eliminated_to_parent(
    graph: LineGraph, eliminated_buses: list[int]
) -> dict[int, int]:
    """Map each eliminated bus to a surviving neighbour via its incidence."""
    out: dict[int, int] = {}
    incident: dict[int, list[int]] = {u: [] for u in graph.bus_uids}
    for pos in range(graph.n_lines):
        a = graph.bus_uids[int(graph.line_a[pos])]
        b = graph.bus_uids[int(graph.line_b[pos])]
        incident[a].append(b)
        incident[b].append(a)
    elim_set = set(int(u) for u in eliminated_buses)
    for eb in eliminated_buses:
        for nb in incident.get(int(eb), ()):
            if nb not in elim_set:
                out[int(eb)] = int(nb)
                break
    return out


def _members_of(busmap: list[BusmapRow]) -> dict[int, list[int]]:
    out: dict[int, list[int]] = {}
    for row in busmap:
        out.setdefault(row.cluster_bus_uid, []).append(row.original_bus_uid)
    return out


def _warn_static_schedules(
    line_array: list[dict[str, Any]],
    agg_lines: list[AggregatedLine],
    merge_trees: dict[int, MergeNode],
) -> None:
    """Warn when equivalents replace lines that change over time by one
    constant value (no ``reduced_tag``): an expansion counts from stage 1."""
    fields = ("active", "voltage", "tap_ratio", "reactance", "resistance")
    varying = {
        int(ln["uid"])
        for ln in line_array
        if any(isinstance(ln.get(f), (str, list)) for f in (*fields, *_TMAX_FIELDS))
    }
    hit = 0
    for eq in agg_lines:
        members: set[int] = set()
        for u in eq.absorbed:
            tree = merge_trees.get(u)
            members.update(tree.leaf_uids() if tree is not None else [u])
        hit += bool(members & varying)
    if hit:
        logger.warning(
            "%d equivalent line(s) replace lines with schedules by one constant "
            "value (in service if ever active, largest capacity, mean X / R): "
            "expansions count from the first stage.  Pass --reduced-tag to "
            "write them per stage.",
            hit,
        )


def _bus_ever_active(
    bus: dict[str, Any] | None, bus_schedules: LineScheduleResolver | None
) -> bool | None:
    """True/False when known whether ``bus`` is active in some stage.

    None when the bus has a schedule-valued ``active`` that cannot be
    resolved (no case dir) — treated as "possibly active" by the caller.
    """
    if bus is None or "active" not in bus:
        return True
    value = bus["active"]
    if isinstance(value, str):
        if bus_schedules is None:
            return None
        arr = bus_schedules.values(value, int(bus["uid"]))
        return None if arr is None else bool(np.any(arr > 0))
    if isinstance(value, list):
        return bool(np.any(np.asarray(value, dtype=float) > 0))
    return bool(value)


def _build_bus_array(
    case: Case,
    cluster_bus_uids: list[int],
    name_by_uid: dict[int, str],
    members: dict[int, list[int]] | None = None,
    bus_schedules: LineScheduleResolver | None = None,
) -> list[dict[str, Any]]:
    """Reduced bus_array: one entry per cluster representative.

    Optional fields (voltage, region, ...) of a surviving representative
    are preserved — except ``active``: a cluster is in service whenever
    ANY member is (the same any-stage relaxation as the aggregated lines),
    so the representative's own schedule is dropped when the cluster has
    a member that is active in some stage.  Otherwise a representative
    from an old network vintage (active only in early stages) would switch
    off a cluster whose other members belong to the later network,
    islanding its components.
    """
    by_uid = {int(b["uid"]): b for b in case.array("bus_array")}
    out: list[dict[str, Any]] = []
    for u in cluster_bus_uids:
        if u in by_uid:
            entry = dict(by_uid[u])
            group = (members or {}).get(u, [u])
            if "active" in entry and len(group) > 1:
                ever = [_bus_ever_active(by_uid.get(m), bus_schedules) for m in group]
                if any(e is not False for e in ever):
                    del entry["active"]
            out.append(entry)
        else:
            out.append({"uid": int(u), "name": name_by_uid.get(u, f"bus_{u}")})
    return out


#: Relative kV difference above which a branch joins two voltage levels
#: (a transformer): the rule of gtopt's sanity check
#: (``kv_class_label`` in ``source/validate_planning_sanity.cpp``).
TRANSFORMER_KV_REL_TOL = 0.05


def _known_kv(bus: dict[str, Any] | None) -> float | None:
    """Scalar ``Bus.voltage`` [kV]; None when unset, non-scalar or <= 1
    (1.0 is gtopt's per-unit placeholder, as in the sanity check)."""
    if bus is None:
        return None
    v = bus.get("voltage")
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None
    return float(v) if v > 1.0 else None


def is_transformer_line(
    line: dict[str, Any], kv_a: float | None, kv_b: float | None
) -> bool:
    """True when an original line is a transformer.

    Either tagged (``type: "transformer"``, or a ``tap_ratio`` /
    ``phase_shift_deg``, which gtopt applies to transformers only) or
    joining two known bus voltages more than ``TRANSFORMER_KV_REL_TOL``
    apart.
    """
    tag = line.get("type")
    if isinstance(tag, str) and tag.strip().lower() == "transformer":
        return True
    if line.get("tap_ratio") is not None or line.get("phase_shift_deg") is not None:
        return True
    if kv_a is None or kv_b is None:
        return False
    return abs(kv_a - kv_b) > TRANSFORMER_KV_REL_TOL * max(kv_a, kv_b)


def _mark_transformer_equivalents(
    case: Case,
    agg_lines: list[AggregatedLine],
    originals_of: dict[int, list[int]],
) -> None:
    """Set ``has_transformer`` on every AC equivalent of ``agg_lines`` that
    carries a transformer (``originals_of``: surviving line uid -> the
    original uids it carries; a uid missing from it is itself original)."""
    xfmr = _transformer_line_uids(case)
    if not xfmr:
        return
    marked = 0
    for ln in agg_lines:
        if ln.is_dc:
            continue
        originals = (o for u in ln.absorbed for o in originals_of.get(u, [u]))
        if any(o in xfmr for o in originals):
            ln.has_transformer = True
            marked += 1
    if marked:
        logger.info(
            '%d equivalent line(s) carry a transformer: written as type "transformer"',
            marked,
        )


def _build_line_array(
    agg_lines: list[AggregatedLine],
    name_by_uid: dict[int, str],
    *,
    default_v: float = 1.0,
) -> list[dict[str, Any]]:
    """The reduced ``line_array``.  ``default_v`` is the case's V of a line
    without voltage (``default_line_voltage``): != 1 means
    ``line_impedance_units = "pu"``, where gtopt refuses a voltage, so the
    p.u. impedances are written rescaled to that base instead."""
    out: list[dict[str, Any]] = []
    # pu case: no voltage allowed; X written so that X / default_v² equals
    # x_pu / PU_LINE_VOLTAGE² (the same x_tau as with the voltage).
    pu_case = default_v != 1.0
    z_scale = (default_v / PU_LINE_VOLTAGE) ** 2
    for ln in agg_lines:
        entry: dict[str, Any] = {
            "uid": ln.uid,
            "name": ln.name,
            "bus_a": name_by_uid.get(ln.bus_a_uid, ln.bus_a_uid),
            "bus_b": name_by_uid.get(ln.bus_b_uid, ln.bus_b_uid),
        }
        # A corridor with an unlimited member (no tmax) stays unlimited.
        for key, cap in (("tmax_ab", ln.tmax_ab), ("tmax_ba", ln.tmax_ba)):
            if math.isfinite(cap):
                entry[key] = cap
        # Aggregated impedances are per-unit on MVA_BASE (see
        # ``build_line_graph``); V = √MVA_BASE makes gtopt's X/V² and
        # R/V² equal the originals' whatever their source convention.
        if ln.is_dc:
            # DC equivalent: no reactance — gtopt's KVL emitter skips the
            # line, leaving pure transport capacity (kirchhoff_node_angle).
            entry["type"] = "dc"
            if ln.resistance > 0.0:
                if pu_case:
                    entry["resistance"] = ln.resistance * z_scale
                else:
                    entry["resistance"] = ln.resistance
                    entry["voltage"] = PU_LINE_VOLTAGE
        else:
            if ln.has_transformer:
                # A transformer in the corridor: its X/R is a transformer's
                # (R = copper loss only), and the class tag says so — the
                # p.u. voltage below cannot carry the two kV levels.
                entry["type"] = "transformer"
            if pu_case:
                entry["reactance"] = float(ln.reactance or 0.0) * z_scale
                entry["resistance"] = ln.resistance * z_scale
            else:
                entry["reactance"] = ln.reactance
                entry["resistance"] = ln.resistance
                entry["voltage"] = PU_LINE_VOLTAGE
        out.append(entry)
    return out

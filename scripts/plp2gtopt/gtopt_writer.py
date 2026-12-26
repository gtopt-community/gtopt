# -*- coding: utf-8 -*-

"""GTOPT output writer classes.

Handles conversion of parsed PLP data to GTOPT JSON format.

Domain methods are split across mixin modules to keep this file
focused on orchestration:

* :mod:`._writer_time` — stages, scenarios, apertures, indhor
* :mod:`._writer_generation` — central, generator-profile, falla,
  pasada classification
* :mod:`._writer_hydro` — RoR, afluents, junctions, water rights, LNG,
  pumped storage, flow-turbine, pmin-flowright
* :mod:`._writer_network` — buses, lines, demands, batteries
* :mod:`._writer_boundary` — boundary cuts and variable scales
"""

import math
import json
import logging
from pathlib import Path
from typing import Any, Dict, Optional

import numpy as np

from gtopt_shared.cyclic_reservoirs import resolve_auto_bounds
from gtopt_shared.agreement_files import exclude_from_uninodal
from gtopt_shared.cli_flags import apply_spill_om_cost
from gtopt_shared.flow_ramp_spec import apply_flow_ramps

# JSON post-processing helpers live in ``gtopt_shared.json_utils`` so
# every converter shares a single implementation (issue #507 Phase 1).
# The aliases preserve the legacy private names plp2gtopt's existing
# tests + helpers already import.
from gtopt_shared.json_utils import sanitize_inf as _sanitize_inf
from gtopt_shared.json_utils import strip_internal_keys as _strip_internal_keys
from gtopt_shared.pricing_nodes import annotate_pricing_nodes, load_pricing_node_map
from gtopt_shared.scene_exchange import apply_exchange_groups

from ._fast_path import FAST_PATH_METHODS, apply_iterative_fast_path
from ._writer_boundary import BoundaryMixin
from ._writer_generation import GenerationMixin
from ._writer_hydro import HydroMixin
from ._writer_network import NetworkMixin
from ._writer_time import TimeMixin
from .eco_flow_writer import EcoReachData, apply_eco_flows
from .falla_segments import falla_cost_floor
from .central_relocation import apply_central_relocation
from .hydro_tables import apply_hydro_tables
from .line_parser import LineParser
from .rules_policy import DEFAULT_RULES_MODE, apply_cost_eps, apply_rules_policy
from .plp_parser import PLPParser
from .pmin_flowright_writer import resolve_flow_right_fail_cost
from .seepage_fix import DEFAULT_SEEPAGE_ANCHOR, seepage_anchor_volume
from .seepage_scope import exclude_hull_reservoirs, scope_seepage_mode
from .snowmelt import keeps_plp_snowmelt

_logger = logging.getLogger(__name__)


def _try_scalar(value: Any) -> float | None:
    """Extract a scalar float from a JSON value if possible.

    Mirrors the C++ side's ``try_scalar_value`` (validate_planning.cpp):
    a scalar Real / int collapses to ``float``; vector / file / string
    schedules return ``None`` (validation deferred to load time).
    """
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return float(value)
    return None


def _collapse_orphan_drain_outflows(system: Dict[str, Any]) -> int:
    """Convert waterway / turbine ``junction_b`` refs that target an orphan
    drain-only sink junction to **outflow mode** (drop ``junction_b``) and
    remove the now-unreferenced junction.

    A junction qualifies when:
      * ``drain=True`` AND
      * name ends in ``_sink`` or ``_ocean`` (the converter's drain-only
        synthesis convention — distinguishes from real reservoir junctions
        that may also carry ``drain=True``) AND
      * referenced ONLY as ``junction_b`` of waterway / turbine entries.

    Returns the number of junctions collapsed.  Keeps the spillage flow
    visible on its waterway / turbine while eliminating the synthetic
    ``<central>_ocean`` / ``<name>_sink`` downstream junction.
    """
    juncs = system.get("junction_array", [])
    waterways = system.get("waterway_array", [])
    turbines = system.get("turbine_array", [])

    def _is_candidate(j: Dict[str, Any]) -> bool:
        if not j.get("drain"):
            return False
        name = str(j.get("name", ""))
        return name.endswith("_sink") or name.endswith("_ocean")

    cand_names: set[str] = {j["name"] for j in juncs if _is_candidate(j)}
    if not cand_names:
        return 0

    by_uid: Dict[Any, str] = {j["uid"]: j["name"] for j in juncs}

    def _ref_name(ref: Any) -> str | None:
        if isinstance(ref, str):
            return ref
        if isinstance(ref, int):
            return by_uid.get(ref)
        return None

    BLOCK: tuple[str, Any] = ("block", None)
    refs: Dict[str, list[tuple[str, Any]]] = {n: [] for n in cand_names}

    for ww in waterways:
        nm = _ref_name(ww.get("junction_b"))
        if nm in cand_names:
            refs[nm].append(("ww_b", ww))
        nm_a = _ref_name(ww.get("junction_a"))
        if nm_a in cand_names:
            refs[nm_a].append(BLOCK)
    for t in turbines:
        nm = _ref_name(t.get("junction_b"))
        if nm in cand_names:
            refs[nm].append(("turb_b", t))
        nm_a = _ref_name(t.get("junction_a"))
        if nm_a in cand_names:
            refs[nm_a].append(BLOCK)
    for f in system.get("flow_array", []):
        nm = _ref_name(f.get("junction"))
        if nm in cand_names:
            refs[nm].append(BLOCK)
    for r in system.get("reservoir_array", []):
        for k in ("junction", "spill_junction"):
            nm = _ref_name(r.get(k))
            if nm in cand_names:
                refs[nm].append(BLOCK)
    for fr in system.get("flow_right_array", []):
        for k in ("junction_a", "junction_b"):
            nm = _ref_name(fr.get(k))
            if nm in cand_names:
                refs[nm].append(BLOCK)

    collapsed: set[str] = set()
    for nm, rlist in refs.items():
        if not rlist or any(r == BLOCK for r in rlist):
            continue
        for _kind, el in rlist:
            el.pop("junction_b", None)
        collapsed.add(nm)

    if collapsed:
        system["junction_array"] = [j for j in juncs if j["name"] not in collapsed]
        _logger.info(
            "GTOptWriter: collapsed %d orphan drain sink/ocean junction(s) "
            "to outflow waterways/turbines (junction_b unset): %s",
            len(collapsed),
            ", ".join(sorted(collapsed)),
        )

    return len(collapsed)


def _find_by_uid_or_name(
    arr: list[Dict[str, Any]], ref: Any
) -> Optional[Dict[str, Any]]:
    """Look up an element in ``arr`` by Uid (int) or Name (str)."""
    if isinstance(ref, int):
        for elem in arr:
            if elem.get("uid") == ref:
                return elem
        return None
    if isinstance(ref, str):
        for elem in arr:
            if elem.get("name") == ref:
                return elem
    return None


_BUS_ELEMENT_ARRAYS = ("generator_array", "demand_array", "battery_array")


def _find_lineless_bus_elements(planning: Dict[str, Any]) -> list[str]:
    """Warn about elements attached to a bus with no in-service line.

    In a multi-bus case an element whose bus is touched by no line (or
    only by lines with a scalar ``active = 0``) forms its own electrical
    island: its generation is stranded (or its load unservable).  Stale
    PLP network data does this when a unit keeps the bus of an older
    network vintage (e.g. a bus that was renamed or removed from
    ``plpcnfli.dat``).  Lines with a scheduled ``active`` (file / vector)
    count as in service.  Single-bus cases (no lines, or
    ``use_single_bus``) are not checked.
    """
    system = planning.get("system", {})
    lines = system.get("line_array") or []
    model_opts = planning.get("options", {}).get("model_options", {})
    if not lines or model_opts.get("use_single_bus"):
        return []
    lined: set[Any] = set()
    for line in lines:
        active = line.get("active")
        if isinstance(active, (int, float)) and not active:
            continue
        lined.update(line[k] for k in ("bus_a", "bus_b") if k in line)
    bus_names = {b.get("uid"): b.get("name") for b in system.get("bus_array") or []}
    warnings: list[str] = []
    for arr in _BUS_ELEMENT_ARRAYS:
        for elem in system.get(arr) or []:
            bus = elem.get("bus")
            if bus is None or bus in lined:
                continue
            bus_label = bus_names.get(bus, bus) if isinstance(bus, int) else bus
            warnings.append(
                f"{arr.removesuffix('_array')} '{elem.get('name')}' sits on bus "
                f"'{bus_label}' which has no in-service line: isolated "
                "island (stale network data?)"
            )
    return warnings


def _anchor_label(anchor: float, emin: float) -> str:
    """``emin=<v>`` when the anchor is emin, else ``<v> (emin=<v>)``."""
    if anchor == emin:
        return f"emin={emin:.4g}"
    return f"{anchor:.4g}, emin={emin:.4g}"


def _validate_piecewise_segments(
    planning: Dict[str, Any], seepage_anchor: str = DEFAULT_SEEPAGE_ANCHOR
) -> list[str]:
    """Per-segment range feasibility for seepage + discharge_limit.

    Mirrors the C++ ``check_piecewise_feasibility`` in
    ``source/validate_planning.cpp``.  For each piecewise segment k of a
    seepage / discharge_limit element, evaluates the linear function
    ``f(efin) = constant + slope · efin`` at the segment's active
    range ``[V_low, V_high]`` (clipped to the reservoir's
    ``[emin, emax]`` envelope) and returns a warning string when the
    resulting range violates the LP-row's flow bound:

    * ReservoirSeepage row is an equality
      ``qfilt = constant + slope · efin`` with qfilt bounded by the
      seepage's WATERWAY ``[fmin, fmax]``.  Warn when
      ``min(f(V_low), f(V_high)) < fmin``  OR
      ``max(f(V_low), f(V_high)) > fmax``.

      Also warn when the **first segment** evaluated at ``efin = emin``
      gives a non-zero qfilt (tolerance 1e-3 m³/s).  PLP filtration
      curves are physically expected to drop to zero at the lower
      operating volume; ``junction_writer._fix_first_seepage_segment``
      anchors q(vmin)=0 by default, so a violation here means the
      input bypassed that fix (``--plp-legacy``, single-segment
      curves, or hand-edited JSON) — the LP will be forced to
      discharge water that isn't physically in storage near vmin.

    * ReservoirDischargeLimit row is the inequality
      ``qeh ≤ intercept + slope · efin`` with ``qeh ≥ 0``.  Warn when
      ``min(f(V_low), f(V_high)) < 0``.

    Schedule-form ``emin`` / ``emax`` / ``fmin`` / ``fmax`` are
    skipped (they need per-stage resolution at LP-build time, not at
    static validation).  Caller logs the returned warnings — does not
    raise — to match the C++ side's "warn-only" semantics.
    """
    warnings: list[str] = []
    system = planning.get("system", {})
    reservoirs = system.get("reservoir_array", [])
    waterways = system.get("waterway_array", [])
    seepages = system.get("reservoir_seepage_array", [])
    discharge_limits = system.get("reservoir_discharge_limit_array", [])
    model_options = planning.get("options", {}).get("model_options", {}) or {}
    # gtopt's default is strict (efin >= emin hard)
    strict_emin = bool(model_options.get("strict_storage_emin", True))

    # ── Seepage ────────────────────────────────────────────────
    for seep in seepages:
        segments = seep.get("segments") or []
        if not segments:
            continue
        rsv = _find_by_uid_or_name(reservoirs, seep.get("reservoir"))
        if rsv is None:
            continue
        emin = _try_scalar(rsv.get("emin"))
        emax = _try_scalar(rsv.get("emax"))
        if emin is None or emax is None:
            continue  # schedule form — defer
        ww = _find_by_uid_or_name(waterways, seep.get("waterway"))
        if ww is None:
            continue
        fmin_val = _try_scalar(ww.get("fmin"))
        fmax_val = _try_scalar(ww.get("fmax"))
        fmin_val = 0.0 if fmin_val is None else fmin_val
        fmax_val = float("inf") if fmax_val is None else fmax_val

        # First-segment q(emin) physical-zero check + auto-fix.  Mirrors
        # `junction_writer._fix_first_seepage_segment` (which runs on
        # the way OUT of plp2gtopt for the standard path) so cases that
        # bypassed it — hand-edited JSON, --plp-legacy, single-segment
        # curves — still get anchored at q(emin)=0 with the same
        # 2-point algorithm: anchor (emin, 0) plus continuity at
        # segment-2's start volume.  A warning fires unconditionally
        # so the operator sees the (auto-)correction in the log.
        first = segments[0]
        first_slope = float(first.get("slope", 0.0))
        first_constant = float(first.get("constant", 0.0))
        # Anchor volume of --seepage-anchor: the LP's end-of-stage floor
        # (emin when strict_storage_emin, gtopt's default; 0 when the case
        # writes strict_storage_emin = false, as plp2gtopt does).
        anchor = seepage_anchor_volume(
            emin, mode=seepage_anchor, strict_storage_emin=strict_emin
        )
        q_at_emin = first_constant + first_slope * anchor
        if abs(q_at_emin) > 1e-3:
            seep_name = seep.get("name")
            rsv_name = rsv.get("name")
            ww_name = ww.get("name")
            if len(segments) >= 2:
                seg2_vol = float(segments[1].get("volume", 0.0))
            else:
                seg2_vol = float("nan")
            if len(segments) >= 2 and seg2_vol > anchor:
                # Anchor: q(emin)=0 and q(seg2_vol) preserved
                # (continuity with the rest of the curve).
                q_at_seg2 = first_constant + first_slope * seg2_vol
                new_slope = q_at_seg2 / (seg2_vol - anchor)
                new_constant = 0.0 - new_slope * anchor  # no -0.0
                # In-place mutation of the planning dict — caller's
                # reference sees the corrected coefficients.
                segments[0]["slope"] = new_slope
                segments[0]["constant"] = new_constant
                warnings.append(
                    f"ReservoirSeepage '{seep_name}' (reservoir "
                    f"'{rsv_name}', waterway '{ww_name}'): first "
                    f"segment qfilt(efin={_anchor_label(anchor, emin)}) = "
                    f"{q_at_emin:.4g} → 0 (auto-anchored: slope "
                    f"{first_slope:.6g}→{new_slope:.6g}, constant "
                    f"{first_constant:.6g}→{new_constant:.6g}, "
                    f"continuity at vol={seg2_vol:.4g} with "
                    f"q={q_at_seg2:.4g})."
                )
            else:
                # Single segment, or seg2 starts at/below emin —
                # cannot anchor cleanly without losing physical
                # meaning; warn only.
                reason = (
                    "single segment"
                    if len(segments) < 2
                    else f"second segment vol={seg2_vol:.4g} ≤ anchor={anchor:.4g}"
                )
                warnings.append(
                    f"ReservoirSeepage '{seep_name}' (reservoir "
                    f"'{rsv_name}', waterway '{ww_name}'): first "
                    f"segment qfilt(efin={_anchor_label(anchor, emin)}) = "
                    f"{q_at_emin:.4g} (slope={first_slope:.6g}, "
                    f"constant={first_constant:.6g}); cannot "
                    f"auto-anchor ({reason}) — fix the segment "
                    f"data manually so that constant + slope * anchor "
                    f"= 0."
                )

        for k, seg in enumerate(segments):
            slope = float(seg.get("slope", 0.0))
            constant = float(seg.get("constant", 0.0))
            seg_lo = float(seg.get("volume", 0.0))
            v_low = max(seg_lo, emin)
            v_high = (
                float(segments[k + 1].get("volume", 0.0))
                if k + 1 < len(segments)
                else emax
            )
            if v_high < v_low:
                continue  # empty range
            f_low = constant + slope * v_low
            f_high = constant + slope * v_high
            f_min = min(f_low, f_high)
            f_max = max(f_low, f_high)
            if f_min < fmin_val:
                warnings.append(
                    f"ReservoirSeepage '{seep.get('name')}' "
                    f"(reservoir '{rsv.get('name')}', waterway "
                    f"'{ww.get('name')}'): segment {k} "
                    f"({v_low:.3g} ≤ efin ≤ {v_high:.3g}) produces qfilt "
                    f"below waterway fmin (slope={slope:.6g}, "
                    f"constant={constant:.6g} → qfilt range "
                    f"[{f_min:.6g}, {f_max:.6g}] vs fmin={fmin_val:.6g}); "
                    "the LP will go primal-infeasible whenever efin lands "
                    "in the segment's lower portion.  Adjust the segment "
                    "data so that `constant + slope * V >= fmin` for all "
                    "V in [V_low, V_high]."
                )
            if f_max > fmax_val:
                warnings.append(
                    f"ReservoirSeepage '{seep.get('name')}' "
                    f"(reservoir '{rsv.get('name')}', waterway "
                    f"'{ww.get('name')}'): segment {k} "
                    f"({v_low:.3g} ≤ efin ≤ {v_high:.3g}) produces qfilt "
                    f"above waterway fmax (slope={slope:.6g}, "
                    f"constant={constant:.6g} → qfilt range "
                    f"[{f_min:.6g}, {f_max:.6g}] vs fmax={fmax_val:.6g})."
                )

    # ── DischargeLimit ─────────────────────────────────────────
    for ddl in discharge_limits:
        segments = ddl.get("segments") or []
        if not segments:
            continue
        rsv = _find_by_uid_or_name(reservoirs, ddl.get("reservoir"))
        if rsv is None:
            continue
        emin = _try_scalar(rsv.get("emin"))
        emax = _try_scalar(rsv.get("emax"))
        if emin is None or emax is None:
            continue

        for k, seg in enumerate(segments):
            slope = float(seg.get("slope", 0.0))
            intercept = float(seg.get("intercept", 0.0))
            seg_lo = float(seg.get("volume", 0.0))
            v_low = max(seg_lo, emin)
            v_high = (
                float(segments[k + 1].get("volume", 0.0))
                if k + 1 < len(segments)
                else emax
            )
            if v_high < v_low:
                continue
            f_low = intercept + slope * v_low
            f_high = intercept + slope * v_high
            f_min = min(f_low, f_high)
            f_max = max(f_low, f_high)
            if f_min < 0.0:
                warnings.append(
                    f"ReservoirDischargeLimit '{ddl.get('name')}' "
                    f"(reservoir '{rsv.get('name')}'): segment {k} "
                    f"({v_low:.3g} ≤ efin ≤ {v_high:.3g}) produces a "
                    f"negative discharge upper bound "
                    f"(slope={slope:.6g}, intercept={intercept:.6g} → "
                    f"bound range [{f_min:.6g}, {f_max:.6g}]); the LP "
                    "will go primal-infeasible whenever efin lands in "
                    "the segment's lower portion.  Adjust the segment so "
                    "that `intercept + slope * V >= 0` for all V in "
                    "[V_low, V_high]."
                )

    return warnings


def _model_is_lossy(model_opts: dict[str, Any]) -> bool:
    """Whether the case's ``model_options`` model line losses."""
    return model_opts.get("use_line_losses", True) is not False and (
        model_opts.get("line_losses_mode") != "none"
    )


def _with_losses(
    level_opts: dict[str, Any], model_opts: dict[str, Any]
) -> dict[str, Any]:
    """Set ``use_line_losses = true`` on a level that must carry losses.

    Cascade levels inherit the previous level's effective options, and an
    explicit ``use_line_losses = false`` (the transport levels) wins over a
    ``line_losses_mode``: a full-network level must re-enable losses
    explicitly whenever the model has them, and give the precedence back to
    the per-line values that :data:`_LOSSLESS_LEVEL` took away.
    """
    if _model_is_lossy(model_opts):
        level_opts["use_line_losses"] = True
        level_opts["line_losses_override"] = bool(
            model_opts.get("line_losses_override", False)
        )
    return level_opts


#: Loss options of a cascade level that runs without line losses.  The
#: line writer sets ``use_line_losses`` on every lossy line, and a per-line
#: value beats the global switch: without ``line_losses_override`` the
#: level would keep the losses of all those lines (and in the compiled
#: default mode, not the case's one).  ``lossless = true`` also drops the
#: other fictitious electrical / network losses of the relaxation (battery
#: and storage efficiencies and standing losses, pumps, converters, fuel
#: routes, compressors); water losses such as seepage stay.
_LOSSLESS_LEVEL: dict[str, Any] = {
    "use_line_losses": False,
    "line_losses_override": True,
    "lossless": True,
}

#: ``model_options`` of the single-bus relaxation levels (``warmup`` /
#: ``uninodal``): one bus and no fictitious electrical losses.
_UNINODAL_LEVEL: dict[str, Any] = {
    "use_single_bus": True,
    "lossless": True,
}


def _final_level_lossless(model_opts: dict[str, Any]) -> bool:
    """``model_options.lossless`` of a cascade's final (full-model) level.

    Every cascade level states ``lossless`` explicitly: levels inherit
    ``model_options`` cumulatively, so the ``lossless = true`` of the
    relaxation levels would otherwise carry into the final level.  The
    final level follows the case (``false`` unless the case itself asks
    for a lossless run).
    """
    return bool(model_opts.get("lossless", False))


# Mixed LP algorithm schedule of the emitted cascades
# (``sddp_options.algorithm_switch_iteration``): barrier on the first two
# iterations of every level, then dual simplex warm-started from the
# saved per-cell bases.  The warm-up level used 10 barrier iterations
# until 2026-12-18; re-measured with HiGHS 1.16.1-dse.3 and CPLEX 22.1.1
# (Guatemala sddp_plp, 36 phases) the warm dual forward is faster than
# barrier + crossover from the third iteration on with both solvers (only
# the second iteration, where the trial states still move a lot, was
# slower warm with CPLEX), so every level switches at 2.
CASCADE_L0_ALGORITHM_SWITCH = 2
CASCADE_LATER_ALGORITHM_SWITCH = 2
CASCADE_ALGORITHM_AFTER_SWITCH = "dual"


# ``--cascade-l0-hydrology`` default: the wettest real aperture (P0).
CASCADE_L0_HYDROLOGY_DEFAULT = "p0"


def cascade_l0_hydrology_options(spec: str | None) -> dict[str, Any]:
    """L0 ``sddp_options`` of ``--cascade-l0-hydrology``.

    The cascade L0 is a fast deterministic Benders: ONE aperture per
    phase and ONE representative scene (``forward_scenes = 1``), so the
    forward and the backward pass solve the same hydrology.

    * ``p0`` (default): the wettest aperture (``head``).
    * ``pNN`` (``0 < NN <= 100``): the aperture at exceedance probability
      ``NN / 100`` of the wettest-first list (``aperture_quantile``;
      ``p10`` = P10).
    * ``legacy``: the pre-1.5 L0 (``head``, every scene runs forward).
    """
    value = (spec or CASCADE_L0_HYDROLOGY_DEFAULT).strip().lower()
    if value == "legacy":
        return {"num_apertures": 1, "aperture_selection_mode": "head"}
    if not value.startswith("p") or not value[1:].isdigit():
        raise ValueError(
            f"--cascade-l0-hydrology must be p0, pNN (0..100) or legacy, got {spec!r}"
        )
    pct = int(value[1:])
    if pct > 100:
        raise ValueError(f"--cascade-l0-hydrology {spec!r}: NN must be in 0..100")
    if pct == 0:
        return {
            "num_apertures": 1,
            "aperture_selection_mode": "head",
            "forward_scenes": 1,
        }
    return {
        "num_apertures": 1,
        "aperture_quantile": pct / 100.0,
        "forward_scenes": 1,
    }


def _cascade_algorithm_switch(
    sddp_opts: dict[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Per-level algorithm-switch entries ``(level 0, later levels)``.

    An ``algorithm_switch_iteration`` the user already set in the SDDP
    options applies cascade-wide; no per-level value then overrides it.
    """
    if "algorithm_switch_iteration" in sddp_opts:
        return {}, {}
    after = sddp_opts.get("algorithm_after_switch", CASCADE_ALGORITHM_AFTER_SWITCH)
    return (
        {
            "algorithm_switch_iteration": CASCADE_L0_ALGORITHM_SWITCH,
            "algorithm_after_switch": after,
        },
        {
            "algorithm_switch_iteration": CASCADE_LATER_ALGORITHM_SWITCH,
            "algorithm_after_switch": after,
        },
    )


class GTOptWriter(
    TimeMixin,
    GenerationMixin,
    HydroMixin,
    NetworkMixin,
    BoundaryMixin,
):
    """Handles conversion of parsed PLP data to GTOPT JSON format."""

    def __init__(
        self, parser: PLPParser, options: Optional[Dict[str, Any]] = None
    ) -> None:
        """Initialize GTOptWriter with a PLPParser instance."""
        self.parser = parser
        self.options = options
        self.output_path = None

        # Values are NOT all dicts: besides the ``options`` / ``system`` /
        # ``simulation`` sections, the writer stashes Python-side
        # metadata under ``_``-prefixed top-level keys (e.g.
        # ``_boundary_cuts_count: int``, ``_skipped_isolated: list``)
        # read by the conversion summary.  They MUST be removed with
        # ``_strip_internal_keys`` before writing any JSON gtopt parses
        # (StrictParsePolicy rejects unknown members).
        self.planning: Dict[str, Any] = {
            "options": {},
            "system": {},
            "simulation": {},
        }
        # Set by ``process_options`` when ``method == "cascade-reduced"``;
        # consumed by ``write()`` to trigger the post-step that emits the
        # per-level reduced JSONs + CSVs.
        self._cascade_reduced_active: bool = False
        # Irrigation agreements expanded by ``process_water_rights``
        # (tag -> entities); ``write()`` moves each into its own file pair.
        self._agreement_fragments: Dict[str, Dict[str, Any]] = {}
        # The main JSON document ``write()`` wrote (the agreements moved
        # out); None before ``write()``.  ``self.planning`` stays the full
        # in-memory case.
        self._main_planning: Optional[Dict[str, Any]] = None

    @staticmethod
    def _normalize_method(method: str) -> str:
        """Normalize solver type string.

        Accepts ``'sddp'``, ``'mono'`` / ``'monolithic'``, ``'cascade'``, or
        ``'cascade-reduced'``; returns the canonical form.

        ``cascade-reduced`` is a 4-level multi-fidelity cascade that uses the
        ``gtopt_reduce_network`` package to produce reduced grids for the
        middle two levels (L1 transport-only at ONB/6 buses, L2 lossless
        DC-OPF at ONB/3 buses); the wrapper JSON is
        written alongside the main case and referenced by each level's
        ``system_file`` field.
        """
        if method in ("mono", "monolithic"):
            return "monolithic"
        if method == "cascade":
            return "cascade"
        if method in ("cascade-reduced", "cascade_reduced"):
            return "cascade-reduced"
        return "sddp"

    @staticmethod
    def _build_default_cascade_options(
        model_opts: dict[str, Any],
        sddp_opts: dict[str, Any],
        l0_hydrology: str | None = None,
    ) -> dict[str, Any]:
        """Build the 5-level default cascade configuration.

        Iteration budgets (PLP's ``PDMaxIte`` = ``total_iter``):
          - L0 ``warmup``:       ``2 × total_iter`` — cheapest iter
            (1 aperture × single-bus), worth the extra headroom for
            the bootstrap policy that every later level inherits.
          - L1 / L2 / L3 / L4:   ``total_iter`` each.  Earlier the
            deeper levels were capped at ``total_iter / 2`` on the
            rationale that inherited cuts converge them faster, but
            the asymmetric caps made the transport / full_network
            exits opaque (e.g. "why did transport stop at iter 6?").
            With uniform ``total_iter`` caps, each level either
            stationary-converges or hits its own explicit budget — no
            magic-number ratios.

        Aperture budget split (via ``SddpOptions.num_apertures`` and
        ``SddpOptions.aperture_selection_mode``):
          - L0 ``warmup``:       ``num_apertures = 1, head``  — single
            wettest hydrology.
          - L1 ``uninodal``:     ``num_apertures = 5, strata`` —
            5 quantile ranges, each with its own probability and its
            median aperture (moved wetter only as needed), never drier
            than the full list.
          - L2 ``transport``:    ``num_apertures = 9, strata`` (the
            subsets are not nested in general).
          - L3 ``full_network_lossless`` / L4 ``full_network``:
            ``num_apertures`` / ``aperture_selection_mode`` **unset** —
            iterate the full per-phase aperture list (every scenario
            emitted by :func:`aperture_writer.build_phase_apertures`).
            Robust to per-case variations in aperture count.  The split
            separates the Kirchhoff-only full network (L3) from the
            with-line-losses model (L4), per the 5-level rule
            (#1125).  L3 follows the case's ``use_kirchhoff`` /
            ``kirchhoff_mode`` (with Kirchhoff off it must not be tighter
            than L4, or its inherited cuts over-tighten L4 — the
            #1107 class), and is dropped when the case is
            already lossless (``use_line_losses = false`` or
            ``line_losses_mode = "none"``): L4 would repeat it.  The
            cascade then has 4 levels.

        Loss model per level: every level states ``model_options.lossless``
        explicitly, because levels inherit ``model_options`` cumulatively
        (an unstated ``lossless = true`` of an early level would carry into
        the final one).  ``warmup`` / ``uninodal`` / ``transport`` /
        ``full_network_lossless`` are relaxations with ``lossless = true``
        (no fictitious electrical / network losses: lines, battery and
        storage efficiencies and standing losses, pumps, converters; water
        losses such as seepage always stay); the final ``full_network``
        level follows the case (``false`` unless the case is lossless).

        Stationary-convergence settings per level.  ``stationary_tol``
        is the **ΔUB** stationarity threshold (relative iter-over-iter
        change in the realised policy cost UB), 1 % on every level.
        The UB-LB gap is not a stop criterion in gtopt: a level stops when
        its UB stops moving and its LB is moderately stationary
        (``stationary_lb_tol``) over ``stationary_window`` iterations with
        cuts.

        Each level inherits **all** optimality cuts from previous
        levels (``inherit_optimality_cuts = -1``).  The cut store
        therefore accumulates across the cascade: L1 sees L0's cuts,
        L2 sees L0 + L1, L3 sees L0 + L1 + L2.  Preserves the tightest
        available value-function envelope at every level — at the cost
        of a larger master LP at the tail.

        ``Phase.apertures`` is emitted by
        :func:`aperture_writer.build_phase_apertures` in **wettest →
        driest** order, so ``num_apertures = N`` paired with the
        selection mode controls which N apertures each level visits per
        phase.  Resolved on the C++ side by ``sddp_aperture.cpp``'s
        ``select_apertures`` helper.
        """
        total_iter = sddp_opts.get("max_iterations", 100)
        convergence_tol = sddp_opts.get("convergence_tol", 0.01)
        l0_switch, later_switch = _cascade_algorithm_switch(sddp_opts)

        # ── Iteration budgets (floored at 1; see docstring §1) ──
        # L0 gets 2 × total_iter (cheapest 1-aperture iter — doubling
        # buys the most policy-seed headroom).  L1/L2/L3 each receive
        # the full ``total_iter`` budget.  Earlier the deeper levels
        # were capped at ``total_iter / 2`` on the rationale that
        # inherited cuts would converge them faster, but the
        # asymmetric caps made the transport / full_network exits
        # opaque (e.g. "why did transport stop at iter 6?").  Each
        # level now either stationary-converges or hits its own
        # explicit cap.
        l0_iter = max(2 * total_iter, 1)
        l1_iter = max(total_iter, 1)
        l2_iter = max(total_iter, 1)
        # L3 lossless full network and L4 full network with losses each
        # receive the full ``total_iter`` budget (same uniform-cap rule).
        l3_iter = max(total_iter, 1)
        l4_iter = max(total_iter, 1)
        # A lossless case has nothing for L4 to add over L3: drop L3.
        lossless = not _model_is_lossy(model_opts)
        if lossless:
            l3_iter = 0

        # ── Cascade-global options ─────────────────────────────────────
        # ``max_iterations`` here is a GLOBAL budget across all levels
        # (cascade_method.cpp guards via "global iteration budget
        # exhausted"); set it to the sum of per-level budgets so every
        # level is reachable.
        cascade_sddp_opts = {
            **sddp_opts,
            "max_iterations": l0_iter + l1_iter + l2_iter + l3_iter + l4_iter,
            "stationary_tol": sddp_opts.get("stationary_tol", 0.01),
        }

        # ── Inter-level transition (see docstring §4) ──────────────────
        transition = {
            "inherit_optimality_cuts": -1,
        }

        # ── Per-level SDDP options (see docstring §§2, 3) ──────────────
        # Convergence settings per level:
        #
        #   * ``stationary_tol``         = ΔUB / UB threshold (policy
        #                                  stability — the realised cost
        #                                  has stopped moving by more
        #                                  than this fraction over the
        #                                  window).
        #
        # ``stationary_tol`` ladder — 0.005 % (L0 warmup) →
        # 0.01 % (L1 uninodal) → 0.25 % (L2 transport) →
        # 1 % (L3 full_network).  The ladder is calibrated to the
        # empirical Δgap noise floor at each level (the full CEN PLP case):
        #   * L0 deterministic head aperture → solver-tolerance
        #     floor ~0.02-0.06 %, so 0.025 % is meaningful.
        #   * L1 4-aperture Monte-Carlo → 2× L0's floor.
        #   * L2 multi-bus + 8-aperture → modelling+sampling noise.
        #   * L3 + Kirchhoff + full aperture list → widest noise.  The knob LOOSENS deeper into the
        # cascade rather than tightening, because the noise floor of
        # the realised Δgap rises with level fidelity:
        #
        #   * L0/L1 are single-bus.  No network-model noise; the only
        #     noise source is aperture sampling, which is narrow
        #     (1 head aperture for L0, 4 stride apertures for L1).
        #     The strictest 0.01 % floor is statistically meaningful
        #     here, so we let both levels drive Δgap down to that
        #     threshold before handing off.
        #
        #   * L2 turns the multi-bus + transport-line network on,
        #     introducing modeling-driven noise on top of aperture
        #     sampling.  0.25 % is the tightest floor compatible with
        #     this noise regime.  Before the 2026-05-15
        #     convergence-table fix surfaced the real (windowed) Δgap,
        #     L2 was running at a misleadingly loose 1 % knob.
        #
        #   * L3 adds Kirchhoff plus the FULL per-phase aperture list
        #     (every scenario), so its sampling-driven noise floor is
        #     the WIDEST of any level.  0.5 % accepts that noise; a
        #     tighter floor would burn iters on Δgap differences that
        #     are sample-noise, not policy improvement.
        #
        # ``min_iterations`` per level: gtopt's default is 1 (just
        # enough to let the convergence check fire on a qualifying
        # first iter).  Only L0 ``warmup`` overrides this with 3,
        # because its single-aperture face-value bound is structurally
        # noisy and the bootstrap iter can fluke its way into the
        # ceiling on a single sample.  L1+ inherit a converged
        # envelope and may legitimately exit on their first qualifying
        # iter.
        l0_sddp_options: dict[str, Any] = {
            "max_iterations": l0_iter,
            # min_iterations=2 + stationary_window=3 — matches the L1/L2
            # cascade-level pairing.  L0 has no prior cascade level so
            # the cross-level seed is empty here; the window=3 just
            # delays stationarity-firing until 3 in-level iters of
            # history exist, which lets the alpha-bootstrap settle
            # (otherwise the iter-0 face-value bound can fluke into
            # the ceiling and trip stationarity on iter 1).
            "min_iterations": 2,
            # stationary_window=2 across every cascade level (2026-06-02
            # ladder).  Two consecutive sub-tol iters are enough to
            # call ΔUB stationary on the realised the full CEN PLP case noise
            # regime; the previous window=3 only delayed exits without
            # changing the converged policy.  L3 already used 2 (last
            # level optimisation); flattening the rest matches.
            "stationary_window": 2,
            "convergence_tol": convergence_tol,
            # 2026-06-02 (final): flat 1 % stationary_tol across every
            # cascade level (L0..L3).  Earlier same-day ladder values
            # (0.005 % → 0.5 % progression) all converged with
            # realised Δgap well below the threshold, leaving genuine
            # policy improvement on the table while burning iters on
            # sub-noise tightening.  The new_bess_emissions PLP-2y
            # case shows the LB-overshoot pathology under
            # heterogeneous-aperture transitions where the next-level
            # cuts re-tighten the bound regardless of the within-level
            # exit criterion — so the only useful per-iter floor is
            # the one that exits every level at the same noise regime
            # as the final L3 stationarity bar.
            "stationary_tol": 0.01,
            **cascade_l0_hydrology_options(l0_hydrology),
            **l0_switch,
        }
        l1_sddp_options: dict[str, Any] = {
            "max_iterations": l1_iter,
            # min_iterations=2 paired with the C++ cross-level Δgap
            # seed (cascade_method.cpp calls
            # SDDPMethod::seed_prior_bounds with the prior level's
            # final UB/LB).  Without this min-iter guard, an iter 1
            # whose inherited envelope nearly matches L0's UB would
            # report a sub-tol Δgap and trip stationary convergence
            # immediately — defeating the cascade's purpose (L1
            # must demonstrate stationarity on its own 4-aperture
            # sample, not just inherit L0's bound).
            "min_iterations": 2,
            "stationary_window": 2,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.01,
            "num_apertures": 5,
            "aperture_selection_mode": "strata",
            **later_switch,
        }
        l2_sddp_options: dict[str, Any] = {
            "max_iterations": l2_iter,
            # See L1 sddp_options comment for the min_iterations=2
            # rationale (cross-level Δgap seed safety).  Window=2
            # across the cascade (2026-06-02 flat-ladder change).
            "min_iterations": 2,
            "stationary_window": 2,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.01,
            "num_apertures": 9,
            "aperture_selection_mode": "strata",
            **later_switch,
            # Transport inherits the base warm aperture config
            # (aperture_solve_mode=warm, aperture_chunk_mode=per_scene, dual +
            # advanced_basis) — SAME as the warmup/uninodal levels, no
            # reduced_cost override.  The former override was motivated by a
            # 2026-06-08 measurement showing warm net-negative (warm/cold
            # ≈1.2–1.4), but that predated the warm-start presolve fix: the
            # seeded solve ran barrier + presolve, which discards the basis, so
            # "warm" was silently a cold solve.  With presolve off on the warm
            # re-solve the aperture warm-start is competitive at this scale
            # too.  (Trade-off to watch: per_scene serializes apertures per
            # scene at the phase barrier — override aperture_chunk_mode from the
            # source conf if machine saturation matters more than warm reuse.)
        }
        # L3: num_apertures / aperture_selection_mode intentionally
        # unset → full per-phase list (docstring §2).
        l3_sddp_options: dict[str, Any] = {
            "max_iterations": l3_iter,
            # stationary_window=2 (no min_iterations override; gtopt's
            # default of 1 applies).  L3 is the LAST cascade level and
            # inherits the fully-converged transport envelope, so the
            # cross-level seed gives iter 1 a meaningful 2-iter lookback
            # and we want a fast exit-when-stationary path once the
            # full-fidelity multi-bus + Kirchhoff model is at a
            # stationary fixed point.
            "stationary_window": 2,
            "convergence_tol": convergence_tol,
            # Relative ΔUB/UB tolerance — 1 % on L3.  L3 runs the FULL
            # per-phase aperture list (every scenario), so its
            # Monte-Carlo noise floor is the widest of any level; a 1 %
            # per-iter stationarity bar lets the full-fidelity model
            # exit once ΔUB has flattened to sample noise instead of
            # chasing sub-noise Δgap.
            "stationary_tol": 0.01,
            **later_switch,
            # Full_network inherits the base warm aperture config
            # (aperture_solve_mode=warm, aperture_chunk_mode=per_scene, dual +
            # advanced_basis) — same as every other level, no reduced_cost
            # override.  See the L2/transport comment: the former override's
            # "warm net-negative" rationale predated the warm-start presolve
            # fix (seeded solve ran barrier+presolve → basis discarded → "warm"
            # was cold).  With presolve off the aperture warm-start is
            # competitive even at full-network scale.
        }

        # L4 (with losses): same envelope as L3 — full per-phase aperture
        # list, 1 % stationarity, dual-after-switch; it only adds the
        # line-loss model on top of the converged lossless policy.
        l4_sddp_options: dict[str, Any] = {
            "max_iterations": l4_iter,
            "stationary_window": 2,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.01,
            **later_switch,
        }

        # ── Level array ────────────────────────────────────────────────
        level_array = [
            {
                "uid": 1,
                "name": "warmup",
                "model_options": dict(_UNINODAL_LEVEL),
                "sddp_options": l0_sddp_options,
            },
            {
                "uid": 2,
                "name": "uninodal",
                "model_options": dict(_UNINODAL_LEVEL),
                "sddp_options": l1_sddp_options,
                "transition": transition,
            },
            {
                "uid": 3,
                "name": "transport",
                "model_options": {
                    "use_single_bus": False,
                    "use_kirchhoff": False,
                    **_LOSSLESS_LEVEL,
                },
                "sddp_options": l2_sddp_options,
                "transition": transition,
            },
            {
                "uid": 4,
                "name": "full_network_lossless",
                # The full network without losses: they stay off so the
                # level converges the loop-flow / angle-constrained policy
                # before L4 prices the line losses (#1125).  The
                # Kirchhoff switch and mode are the case's (as on L4):
                # with Kirchhoff off a Kirchhoff-on L3 would be tighter
                # than L4 and its inherited cuts would over-tighten L4
                # (#1107 class).
                "model_options": {
                    "use_single_bus": False,
                    "use_kirchhoff": model_opts.get("use_kirchhoff", True),
                    **_LOSSLESS_LEVEL,
                    **{
                        k: v
                        for k, v in model_opts.items()
                        if k
                        in (
                            "kirchhoff_mode",
                            "kirchhoff_threshold",
                            "strict_storage_emin",
                        )
                    },
                },
                "sddp_options": l3_sddp_options,
                "transition": transition,
            },
            {
                "uid": 5,
                "name": "full_network",
                "model_options": _with_losses(
                    {
                        # Stated, not inherited: without L3 (lossless
                        # case) the previous level is the Kirchhoff-off
                        # transport.
                        "use_kirchhoff": model_opts.get("use_kirchhoff", True),
                        # Stated, not inherited: the earlier levels are
                        # lossless relaxations.
                        "lossless": _final_level_lossless(model_opts),
                        **{
                            k: v
                            for k, v in model_opts.items()
                            if k
                            in (
                                "use_single_bus",
                                "use_kirchhoff",
                                "kirchhoff_mode",
                                "use_line_losses",
                                "kirchhoff_threshold",
                                "loss_segments",
                                # The level keeps the case's vmin mode
                                # (`strict_storage_emin`, true since
                                # #1030).
                                "strict_storage_emin",
                            )
                        },
                    },
                    model_opts,
                ),
                "sddp_options": l4_sddp_options,
                "transition": transition,
            },
        ]

        if lossless:
            # Lossless case: L4 would repeat L3, so keep only L4.
            del level_array[3]
            for uid, level in enumerate(level_array, start=1):
                level["uid"] = uid

        return {
            "model_options": model_opts,
            "sddp_options": cascade_sddp_opts,
            "level_array": level_array,
        }

    def _build_reduced_cascade_options(
        self,
        model_opts: dict[str, Any],
        sddp_opts: dict[str, Any],
        cascade_opts: dict[str, Any],
        case_stem: str,
    ) -> dict[str, Any]:
        """Build a 4-level cascade with reduced grids at L1 and L2.

        Level shape:
          - **L0 ``uninodal``** — full topology projected to a single bus
            (``use_single_bus=true``); 1 ``head`` aperture; LB bootstrap.
          - **L1 ``reduced_transport_K{K1}``** — reducer-emitted grid at
            ``K1 = max(ONB // l1_reduce_ratio, l1_min_buses)`` buses, pure
            transport (no KVL, no losses); 1 ``head`` aperture; LB
            refinement on a coarse multi-bus grid.
          - **L2 ``reduced_dcopf_K{K2}``** — reducer-emitted grid at
            ``K2 = max(ONB // l2_reduce_ratio, l2_min_buses)`` buses,
            full DC-OPF (KVL on, lossless; a per-demand ``lossfactor``
            uplift only with ``l2_uplift_pct`` > 0);
            ``max(ONA // l2_aperture_ratio, 1)`` ``stride`` apertures;
            first level with scenario diversity.
          - **L3 ``full_network``** — full topology with the user's
            original ``model_options``; full per-phase aperture list.

        Every level states ``model_options.lossless``: ``true`` on the
        three relaxation levels, the case's value (default ``false``) on
        ``full_network`` (levels inherit ``model_options`` cumulatively).

        The actual reduced JSON+CSV artefacts are written in a later step
        (``_emit_reduced_artefacts``) once the full ``self.planning`` is
        populated; this builder only emits the cascade level dict shape
        with ``system_file`` paths pointing at those future artefacts.

        ``cascade_opts`` carries the runtime knobs (reduce ratios, min
        buses, uplift pct, aperture ratio, distance metrics, disable
        flags) — typically populated by the plp2gtopt CLI.

        ``case_stem`` is the stem of the main JSON (without ``.json``
        extension) — used to derive the reduced-file basenames so the
        cascade can find them in the parent JSON's directory.
        """
        total_iter = sddp_opts.get("max_iterations", 100)
        convergence_tol = sddp_opts.get("convergence_tol", 0.01)

        l1_iter = max(total_iter // 2, 1)
        l2_iter = max(total_iter // 2, 1)
        l3_iter = max(total_iter // 4, 1)
        l0_switch, later_switch = _cascade_algorithm_switch(sddp_opts)

        disable_l1 = bool(cascade_opts.get("disable_l1", False))
        disable_l2 = bool(cascade_opts.get("disable_l2", False))

        cascade_sddp_opts = {
            **sddp_opts,
            "max_iterations": total_iter + l1_iter + l2_iter + l3_iter,
            "stationary_tol": sddp_opts.get("stationary_tol", 0.01),
        }

        transition = {
            "inherit_optimality_cuts": -1,
        }

        # Aperture inference: ONA = max apertures referenced by any phase
        # in self.planning.simulation.phase_array.  Falls back to 1 if
        # the field is absent (early-call edge case).
        #
        # L1 and L2 both use strata apertures derived from ONA.  L1 is
        # coarser (ratio 4 → fewer apertures), L2 finer (ratio 2 → more).
        ona = self._count_max_apertures_per_phase()
        l1_aperture_ratio = max(int(cascade_opts.get("l1_aperture_ratio", 4)), 1)
        l2_aperture_ratio = max(int(cascade_opts.get("l2_aperture_ratio", 2)), 1)
        l1_num_apertures = max(ona // l1_aperture_ratio, 1)
        l2_num_apertures = max(ona // l2_aperture_ratio, 1)

        # L3 model_options: same filter as _build_default_cascade_options.
        l3_model_options = {
            k: v
            for k, v in model_opts.items()
            if k
            in (
                "use_single_bus",
                "use_kirchhoff",
                "kirchhoff_mode",
                "use_line_losses",
                "kirchhoff_threshold",
                "loss_segments",
                "strict_storage_emin",
            )
        }
        # Stated, not inherited: the earlier levels are lossless.
        l3_model_options["lossless"] = _final_level_lossless(model_opts)
        _with_losses(l3_model_options, model_opts)

        l0_sddp_options: dict[str, Any] = {
            "max_iterations": total_iter,
            "min_iterations": 3,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.05,
            **cascade_l0_hydrology_options(cascade_opts.get("l0_hydrology")),
            **l0_switch,
        }
        l1_sddp_options = {
            "max_iterations": l1_iter,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.04,
            "num_apertures": l1_num_apertures,
            "aperture_selection_mode": "strata",
            **later_switch,
        }
        l2_sddp_options = {
            "max_iterations": l2_iter,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.03,
            "num_apertures": l2_num_apertures,
            "aperture_selection_mode": "strata",
            **later_switch,
        }
        l3_sddp_options = {
            "max_iterations": l3_iter,
            "convergence_tol": convergence_tol,
            "stationary_tol": 0.02,
            **later_switch,
        }

        level_array: list[dict[str, Any]] = [
            {
                "uid": 1,
                "name": "uninodal",
                "model_options": dict(_UNINODAL_LEVEL),
                "sddp_options": l0_sddp_options,
            },
        ]

        next_uid = 2
        if not disable_l1:
            level_array.append(
                {
                    "uid": next_uid,
                    "name": "reduced_transport",
                    "model_options": {
                        "use_single_bus": False,
                        "use_kirchhoff": False,
                        **_LOSSLESS_LEVEL,
                    },
                    "system_file": f"{case_stem}.L1.json",
                    "sddp_options": l1_sddp_options,
                    "transition": transition,
                }
            )
            next_uid += 1

        if not disable_l2:
            level_array.append(
                {
                    "uid": next_uid,
                    "name": "reduced_dcopf",
                    "model_options": {
                        "use_single_bus": False,
                        # The case's Kirchhoff switch: a Kirchhoff-on L2
                        # under a Kirchhoff-off full network would pass on
                        # over-tight cuts (#1107 class).
                        "use_kirchhoff": model_opts.get("use_kirchhoff", True),
                        **_LOSSLESS_LEVEL,
                    },
                    "system_file": f"{case_stem}.L2.json",
                    "sddp_options": l2_sddp_options,
                    "transition": transition,
                }
            )
            next_uid += 1

        level_array.append(
            {
                "uid": next_uid,
                "name": "full_network",
                "model_options": l3_model_options,
                "sddp_options": l3_sddp_options,
                "transition": transition,
            }
        )

        return {
            "model_options": model_opts,
            "sddp_options": cascade_sddp_opts,
            "level_array": level_array,
        }

    def _count_max_apertures_per_phase(self) -> int:
        """Return the max ``apertures`` array length across all phases.

        Used by the cascade-reduced builder to compute L2's
        ``num_apertures``.  Defaults to 1 if phases or apertures are
        absent (e.g. early-call before phases populated).
        """
        phase_array = self.planning.get("simulation", {}).get("phase_array", []) or []
        if not phase_array:
            return 1
        max_aps = 0
        for ph in phase_array:
            aps = ph.get("apertures") or []
            if isinstance(aps, list):
                max_aps = max(max_aps, len(aps))
        return max(max_aps, 1)

    def _plp_voll(self) -> float:
        """The case VOLL: cheapest PLP falla cost (``falla_cost_floor``).

        Raises ``ValueError`` when the case has no FALLA central: PLP then
        has no curtailment price, and ``demand_fail_cost`` must be given
        explicitly (``--demand-fail-cost``).
        """
        parsed = getattr(self.parser, "parsed_data", None)
        parsed = parsed if isinstance(parsed, dict) else {}
        central_parser = parsed.get("central_parser")
        stage_parser = parsed.get("stage_parser")
        stages = (
            [int(st["number"]) for st in stage_parser.items] if stage_parser else []
        )
        floor = (
            falla_cost_floor(central_parser.centrals, parsed.get("cost_parser"), stages)
            if central_parser is not None
            else None
        )
        if floor is None:
            raise ValueError(
                "plpcnfce.dat has no FALLA central, so the PLP case has no "
                "curtailment cost (VOLL): pass --demand-fail-cost <USD/MWh>"
            )
        if floor <= 0.0:
            raise ValueError(
                f"cheapest FALLA cost is {floor:g} USD/MWh: a VOLL must be "
                "positive; pass --demand-fail-cost <USD/MWh>"
            )
        _logger.info("demand_fail_cost = %g USD/MWh (cheapest FALLA cost)", floor)
        return floor

    def process_options(self, options: Dict[str, Any]) -> None:
        """Process options data to include input and output paths.

        The solver type is emitted at the top level as ``method`` so that
        the gtopt C++ JSON parser maps it directly to ``PlanningOptions::method``.
        All other SDDP-specific settings are still grouped under the nested
        ``sddp_options`` key.
        """
        if not options:
            options = {}
        discount_rate = options.get("discount_rate", 0.0)
        output_format = options.get("output_format", "parquet")
        input_format = options.get("input_format", output_format)
        compression = options.get("compression", "zstd")
        method = self._normalize_method(options.get("method", "sddp"))

        # Build the nested sddp_options block (all sddp_* fields except method).
        # NOTE: a top-level ``num_apertures`` option (legacy CLI input) is NOT
        # piped through here.  The cascade builder emits per-level
        # ``num_apertures`` directly into each level's ``sddp_options``
        # (see ``_build_default_cascade_options``); for plain SDDP the user
        # can override at the gtopt CLI with ``--sddp-num-apertures N`` or
        # ``--set sddp_options.num_apertures=N``.
        sddp_opts: dict[str, Any] = {}

        cut_sharing_mode = options.get("cut_sharing_mode")
        if cut_sharing_mode is not None:
            sddp_opts["cut_sharing_mode"] = cut_sharing_mode

        # Forward-pass sampling mode ('persistent' | 'resampled') — see
        # the --forward-sampling-mode CLI help in _parsers.py.  Unset =
        # gtopt's default ('persistent'), so nothing is emitted.
        forward_sampling_mode = options.get("forward_sampling_mode")
        if forward_sampling_mode is not None:
            sddp_opts["forward_sampling_mode"] = forward_sampling_mode

        # Integer-cut mode ('none' | 'strengthened') -- see the
        # --integer-cuts-mode CLI help in _parsers.py.  Unset = gtopt's
        # default ('none'), so nothing is emitted.
        integer_cuts_mode = options.get("integer_cuts_mode")
        if integer_cuts_mode is not None:
            sddp_opts["integer_cuts_mode"] = integer_cuts_mode

        # elastic_mode controls how the forward-pass elastic filter emits
        # feasibility cuts when a subproblem is infeasible:
        #   - "single_cut" (gtopt C++ default): one aggregated π-weighted
        #     Benders cut touching every relaxed state variable.  Tight LP
        #     but any numeric drift at the box edge makes the cut
        #     hard-infeasible (observed on the full CEN PLP case p2).
        #   - "multi_cut" (PLP convention, plp2gtopt default): one per-link
        #     Birge-Louveaux cut per relaxed state, each clamped to its own
        #     box — matches PLP's `plp-agrespd.f::AgrElastici` +
        #     `osi_lp_get_feasible_cut` path.
        # plp2gtopt always emits multi_cut so gtopt runs produced from PLP
        # cases behave like PLP by default; users can still override via
        # `--set sddp_options.elastic_mode=single_cut` on the CLI.
        # Note: the JSON key is `elastic_mode` (mapped to internal
        # `SDDPOptions.elastic_filter_mode` in `planning_method.cpp`).
        sddp_opts["elastic_mode"] = options.get("elastic_mode", "multi_cut")

        max_iter = options.get("max_iterations")
        if max_iter is None:
            # Fall back to PDMaxIte from plpmat.dat if available.
            # PDMaxIte=1 means monolithic (single LP solve) in PLP, so only
            # use values > 1 as SDDP iteration limits.
            parsed = getattr(self.parser, "parsed_data", None)
            if isinstance(parsed, dict):
                plpmat = parsed.get("plpmat_parser")
                if plpmat is not None and getattr(plpmat, "max_iterations", 0) > 1:
                    max_iter = plpmat.max_iterations
        if max_iter is not None:
            sddp_opts["max_iterations"] = max_iter

        convergence_tol = options.get("convergence_tol")
        if convergence_tol is None:
            # Fall back to PDError from plpmat.dat verbatim; use 0.01 if absent.
            # Emit the same numeric value PLP stores — no unit conversion —
            # so users can reason about a single "PDError / convergence_tol"
            # number rather than tracking a /100 translation.
            parsed = getattr(self.parser, "parsed_data", None)
            if isinstance(parsed, dict):
                plpmat = parsed.get("plpmat_parser")
                if plpmat is not None and getattr(plpmat, "pd_error", 0.0) > 0.0:
                    convergence_tol = plpmat.pd_error
            if convergence_tol is None:
                convergence_tol = 0.01
        sddp_opts["convergence_tol"] = convergence_tol

        # Secondary convergence knobs (stationary_tol, stationary_window,
        # convergence_confidence, min_iterations)
        # are *not* emitted by default — gtopt now ships a coherent set of
        # defaults (1 % gap target, 0.5 % stationary tol,
        # CI test disabled, 3-iter bootstrap) that match what plp2gtopt
        # used to override field-by-field.  Suppressing the default emits
        # keeps the JSON small and lets a future gtopt default change
        # propagate without re-running plp2gtopt.  Pass --stationary-tol /
        # --stationary-window /
        # --convergence-confidence / --min-iterations on the CLI to
        # override on a case-by-case basis (each survives unchanged here).
        for key in (
            "stationary_tol",
            "stationary_window",
            "convergence_confidence",
            "min_iterations",
        ):
            if key in options and options[key] is not None:
                sddp_opts[key] = options[key]

        # Cut coefficient tolerance (PLP OptiEPS equivalent).
        # cut_coeff_eps: drop coefficients with |value| < eps (default 1e-8).
        sddp_opts["cut_coeff_eps"] = options.get("cut_coeff_eps", 1e-8)

        # Backward-solver threads: defer to the C++ default (2).  The
        # historical override pinning to 1 was based on per-cell solve
        # being parallel-simplex-overhead-bound, but the post-2026-05
        # acceleration work (Option B + bulk add_rows + presolve OFF in
        # the CPLEX plugin) collapsed cut-replay overhead enough that
        # parallel-simplex on the cell pays off.  Override via
        # `--set sddp_options.backward_solver_options.threads=N` if
        # needed; do NOT pin to 1 by default any more.
        if options.get("backward_solver_threads") is not None:
            sddp_opts["backward_solver_options"] = {
                "threads": options["backward_solver_threads"],
            }

        # When the JSON file lives inside the output directory (the default),
        # input_directory is "." so paths are relative to the JSON location.
        # When -f places the JSON elsewhere, use the full output_dir path.
        output_dir = Path(options.get("output_dir", ""))
        output_file = Path(options.get("output_file", ""))
        if output_file.parent == output_dir:
            input_dir_val = "."
        else:
            input_dir_val = str(output_dir)

        # `output_directory` is written RELATIVE TO the input directory so each
        # case's results are isolated.  When the JSON lives outside the data
        # dir (`-f` elsewhere, input_dir_val != "."), a bare "results" would
        # resolve against gtopt's CWD and every case launched from a shared
        # parent would clobber a common ./results.  Nesting it under the
        # case-scoped input dir (e.g. `<case>/results`) keeps outputs beside
        # their inputs.  When input_dir_val == "." the JSON already lives in
        # the data dir, so "results" is already case-local.
        output_dir_val = (
            "results" if input_dir_val == "." else f"{input_dir_val}/results"
        )

        src_model = options.get("model_options", {})

        # VOLL: ``demand_fail_cost`` is the cheapest PLP falla cost
        # (``falla_cost_floor``: every FALLA central, every stage).  It
        # prices every demand without its own ``fcost`` and the SDDP
        # elastic slacks; ``process_demands`` keeps a per-demand
        # ``fcost`` only where the bus prices curtailment differently.
        # Battery charge demands (``System::expand_batteries``) pin their
        # own fcost in C++, so a positive global never forces charging.
        # An explicit ``--demand-fail-cost`` wins; a case without any
        # FALLA central needs one (0 = free curtailment is not a VOLL).
        user_demand_fail = src_model.get("demand_fail_cost")
        effective_demand_fail = (
            user_demand_fail if user_demand_fail is not None else self._plp_voll()
        )

        # Auto-promote to single-bus when the parsed PLP case has 0
        # transmission lines.  Multi-bus mode with 0 lines makes every bus an
        # isolated island, and any bus carrying must-run thermal pmin > local
        # demand cap is structurally infeasible (no transmission to dispatch
        # the excess elsewhere).  Explicit ``-b`` / ``--use-single-bus`` still
        # forces True; setting ``use_single_bus`` in the conf or JSON
        # overrides the auto-detect either way.  When the parser is a mock or
        # the line count cannot be determined, fall back to False to preserve
        # historical behaviour.
        user_single_bus = src_model.get("use_single_bus")
        if user_single_bus is None:
            line_count = -1  # unknown
            parsed = getattr(self.parser, "parsed_data", None)
            if isinstance(parsed, dict):
                lp_obj = parsed.get("line_parser")
                if isinstance(lp_obj, LineParser):
                    line_count = lp_obj.num_lines
                elif isinstance(lp_obj, list):
                    line_count = len(lp_obj)
            if line_count == 0:
                _logger.info(
                    "auto-promoting model_options.use_single_bus=true: "
                    "0 transmission lines parsed (multi-bus mode would "
                    "create isolated islands)"
                )
                effective_single_bus = True
            else:
                effective_single_bus = False
        else:
            effective_single_bus = user_single_bus

        # PLP's vmin (plpcnfce, overwritten per stage by plpmanem) is a
        # HARD bound of the stage-end volume `vf<u>` in every stage
        # (genpdcot.f:146).  gtopt has per-block volumes, so the faithful
        # translation is `strict_storage_emin = true`: `emin` bounds sini,
        # every block and the stage end (until 2026-12-10
        # plp2gtopt wrote `false`, which dropped vmin in every stage but
        # the last).  A reservoir that starts below vmin gets
        # `emin_ramp = from_eini` (junction_writer).  The dry SDDP states
        # are carried by the feasibility cuts and the elastic filter.
        # `--set model_options.strict_storage_emin=false` restores the
        # old relaxation.
        model_opts = {
            "use_single_bus": effective_single_bus,
            "use_kirchhoff": src_model.get("use_kirchhoff", True),
            "demand_fail_cost": effective_demand_fail,
            "strict_storage_emin": src_model.get("strict_storage_emin", True),
            "auto_scale": src_model.get("auto_scale", True),
        }
        # scale_objective is written as given for every method (default
        # 1000, the C++ default for monolithic, sddp and cascade alike).
        # Until 2026-11-29 an explicit 1000 was remapped to 1.0 for
        # sddp/cascade; that remap is gone.
        _src_scale = src_model.get("scale_objective")
        if _src_scale is not None:
            model_opts["scale_objective"] = _src_scale
        # Only emit scale_theta if explicitly set (C++ auto_scale_theta
        # computes the optimal value from median line reactance).
        if "scale_theta" in src_model:
            model_opts["scale_theta"] = src_model["scale_theta"]
        # §11.10 rename: gtopt canonical is `reserve_shortage_cost`;
        # accept either spelling from `src_model` for back-compat,
        # emit the new canonical.
        if "reserve_shortage_cost" in src_model:
            model_opts["reserve_shortage_cost"] = src_model["reserve_shortage_cost"]
        elif "reserve_fail_cost" in src_model:
            model_opts["reserve_shortage_cost"] = src_model["reserve_fail_cost"]
        if "use_line_losses" in src_model:
            model_opts["use_line_losses"] = src_model["use_line_losses"]
        if "line_losses_mode" in src_model:
            model_opts["line_losses_mode"] = src_model["line_losses_mode"]
        # ``loss_thermal_cost`` / ``loss_secant_segments`` ride the same
        # allowlist: ``model_opts`` is rebuilt from scratch here, so any
        # key not copied explicitly is silently DROPPED even when
        # ``main.build_options`` set it (the tangent_signed_flow CLI
        # default and any explicit --loss-thermal-cost depend on these).
        if "loss_thermal_cost" in src_model:
            model_opts["loss_thermal_cost"] = src_model["loss_thermal_cost"]
        if "battery_cost_eps" in src_model:
            model_opts["battery_cost_eps"] = src_model["battery_cost_eps"]
        # Hard-first build: small real costs on battery throughput and
        # losses (0.1 USD/MWh) unless given; legacy leaves them unset.
        apply_cost_eps(model_opts, str(options.get("rules_mode") or DEFAULT_RULES_MODE))
        if "loss_secant_segments" in src_model:
            model_opts["loss_secant_segments"] = src_model["loss_secant_segments"]
        if "line_losses_pwl" in src_model:
            model_opts["line_losses_pwl"] = src_model["line_losses_pwl"]
        if "kirchhoff_mode" in src_model:
            model_opts["kirchhoff_mode"] = src_model["kirchhoff_mode"]
        if "seepage_mode" in src_model:
            model_opts["seepage_mode"] = src_model["seepage_mode"]
        if "production_factor_mode" in src_model:
            model_opts["production_factor_mode"] = src_model["production_factor_mode"]
        if "reservoir_spill_profile" in src_model:
            model_opts["reservoir_spill_profile"] = src_model["reservoir_spill_profile"]
        for key in ("periodic_storage", "reservoir_periodic_bounds"):
            if key in src_model:
                model_opts[key] = src_model[key]
        if "storage_cap_margin" in src_model:
            model_opts["storage_cap_margin"] = src_model["storage_cap_margin"]
        # Reservoir-gate spill O&M tie-break [USD/hm3]: the --spill-om-cost
        # value threaded through main.build_options when given, else the converter
        # default 0.1 (gtopt's own default of 1 applies to cases without it).
        apply_spill_om_cost(model_opts, src_model.get("spill_om_cost"))

        # ── Iterative fast-path defaults (sddp + cascade) ──────────────────
        # Benchmarked plp2gtopt -> gtopt pipeline (~PLP parity on CEN65 2-year):
        #   * lp_reduction          — elide provably-zero LP columns (~-19% wall)
        #   * aperture_solve_mode   = warm   (dual aperture warm-start)
        #   * aperture_chunk_mode   = per_scene (all apertures of a scene
        #                                     warm-chained on one clone)
        # * NO per-pass forward/backward algorithm (gtopt's
        #     pass defaults — barrier, crossover from basis_cross_mode)
        # These are applied here (not only in main.process_options, whose nested
        # opts the writer otherwise rebuilds from an allowlist) so they actually
        # reach the emitted JSON.  They are written onto the TOP-LEVEL
        # model_options / sddp_options, which for cascade become the base options
        # (`m_base_opts_` in cascade_method.cpp) that every level copies via
        # `build_level_sddp_opts` — so the same config flows through L0..L3.
        # The bundled cplex.prm is made method-neutral for these methods (see
        # plp2gtopt.install_solver_param_files).  Every field is overridable from
        # the source conf's model_options / sddp_options.
        if method in FAST_PATH_METHODS:
            src_sddp = options.get("sddp_options") or {}
            apply_iterative_fast_path(
                model_opts,
                sddp_opts,
                src_model=src_model,
                src_sddp=src_sddp,
                invariant=bool(options.get("solver_invariant")),
            )
            # PLP-faithful cut sharing: each scene-LP carries N dedicated
            # future-cost columns (varphi_0..N-1) and scenario-s's backward
            # cut lands on varphi_s in every scene-LP, priced 1/N (matches
            # plp-agrespd.f:94 source indexing + defprbpd.f:810 averaging).
            # Defaulted here too — not just in main.build_options — so
            # writer-direct callers (convert_plp_case with a raw opts dict)
            # also emit it.  An explicit options["cut_sharing_mode"] set at
            # line ~978 above wins (setdefault is a no-op then).
            sddp_opts.setdefault("cut_sharing_mode", "multicut")
            # ``--legacy-profile cen`` (snowmelt_apertures = keep): the
            # stage / flow flags are written by StageWriter / the Flow
            # writers; PLP prices them ``persistent`` (FijaVar, see
            # docs/methods/sddp.md and plp2gtopt.snowmelt).
            if keeps_plp_snowmelt(options):
                sddp_opts.setdefault("dependent_hydrology_mode", "persistent")

        planning_opts: dict[str, Any] = {
            "method": method,
            "input_directory": input_dir_val,
            "input_format": input_format,
            "output_directory": output_dir_val,
            "output_format": output_format,
            "output_compression": compression,
            "model_options": model_opts,
            "sddp_options": sddp_opts,
            "lp_matrix_options": {
                "equilibration_method": "ruiz",
            },
        }
        # ``options.write_out`` controls which output streams gtopt
        # serialises (sol / dual / rc / extras, optionally restricted to
        # element classes).  An explicit CLI / conf value is threaded
        # through verbatim; otherwise default to a value that captures
        # everything the downstream analyses consume:
        #   * standard streams ``solution,dual,reduced_cost:Generator,Line``
        #     (mirrors the C++ default).  ``solution`` covers marginal-unit
        #     ``srmc_sol`` AND ``Line/loss_sol`` (loss_sol is solution-gated,
        #     emitted for every loss mode incl. ``piecewise_direct``); ``rc``
        #     on Generator gives ``generation_cost`` (the only hard
        #     requirement of gtopt_marginal_units); emission intensity reuses
        #     the same marginal-unit identification (the emission factor is an
        #     external catalogue, not a stream).
        #   * ``extras:Generator,Line`` — adds ``Generator/{vom,fuel}_cost_sol``
        #     and ``heat_rate`` (finer marginal-unit / consequential-emission
        #     attribution) and Line ``overload`` / directional ``lossn``
        #     diagnostics.  NOTE: loss_sol does NOT need extras (it rides
        #     ``solution``); these are opt-in audit refinements.
        # Additive only — never drops a standard stream.  Scoped to the two
        # classes the analyses read so it does not bloat every element.
        write_out = options.get("write_out")
        if not write_out:
            write_out = (
                "solution,dual,reduced_cost:Generator,Line,extras:Generator,Line"
            )
        planning_opts["write_out"] = write_out

        if method == "cascade":
            # Per-level aperture budgets use ``num_apertures`` (resolved
            # at the C++ side via ``truncate_apertures`` against the
            # wettest-first ``Phase.apertures``), so the cascade options
            # can be built once here without depending on the
            # ``aperture_array`` that ``process_apertures`` produces.
            planning_opts["cascade_options"] = self._build_default_cascade_options(
                model_opts, sddp_opts, options.get("cascade_l0_hydrology")
            )
        elif method == "cascade-reduced":
            # 4-level multi-fidelity cascade: L0 uninodal, L1 reduced
            # transport (ONB/6), L2 reduced lossless DC-OPF (ONB/3),
            # L3 full network.  Reduced JSONs + busmap/linemap
            # CSVs are written alongside the main case in a post-step
            # (``_emit_reduced_artefacts``) once the full system arrays
            # are populated — see ``write()``.
            #
            # On the C++ side this is just a regular cascade with
            # ``system_file`` set on some levels — gtopt's MethodType
            # enum still sees ``"cascade"`` in the JSON.  The Python
            # writer tracks the cascade-reduced flavour internally so
            # the post-step knows to emit the reduced artefacts.
            case_stem = Path(options.get("output_file", "case.json")).stem
            cascade_opts = {
                "l0_hydrology": options.get("cascade_l0_hydrology"),
                **(options.get("cascade_reduced_opts") or {}),
            }
            planning_opts["cascade_options"] = self._build_reduced_cascade_options(
                model_opts, sddp_opts, cascade_opts, case_stem
            )
            planning_opts["method"] = "cascade"  # ← C++-facing label
            # Remember the original label so ``write()``'s post-step
            # knows to invoke the reducer.
            self._cascade_reduced_active = True

        self.planning["options"] = planning_opts

        # FutureCost element.  It is the single source of the FCF boundary
        # cuts for every method: ``process_boundary_cuts`` (run later in
        # ``to_json``) writes ``cuts_file`` / ``mode`` / ``iteration_limit``
        # onto it whenever PLP planos exist, creating it if needed.  For the
        # SDDP / cascade fast-path methods the bare ``{uid, name}`` element
        # is emitted even without cuts: it also activates the SDDP α-output
        # (FutureCost/{alpha, alpha_<s>, rebase} from
        # ``FutureCostLP::add_to_output``), which needs the element to exist.
        if method in FAST_PATH_METHODS:
            self.planning["system"]["future_cost_array"] = [
                {"uid": 1, "name": "fcf"},
            ]

        # Set annual_discount_rate on the simulation section.
        self.planning["simulation"]["annual_discount_rate"] = discount_rate

    def to_json(self, options: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        """Convert parsed data to GTOPT JSON structure."""
        if options is None:
            options = {}

        progress = options.get("_progress")

        def _step(key: str) -> None:
            if progress is not None:
                progress.step(key)

        _step("options")
        # --relocate-centrals / --fix-battery-bus / --fix-battery-charge
        # (internal #1031): correct the PLP bars on the parsed data before
        # any element is emitted.  Idempotent; a no-op when all are off.
        parsed = getattr(self.parser, "parsed_data", None)
        if isinstance(parsed, dict):
            apply_central_relocation(parsed, options)
        self.process_options(options)
        _step("stages")
        self.process_stage_blocks(options)
        self.process_indhor(options)
        _step("scenarios")
        self.process_scenarios(options)
        self.process_apertures(options)
        self.process_deshielo(options)
        _step("buses")
        self.process_buses()
        self.process_lines(options)
        _step("generators")
        self.classify_pasada_centrals(options)
        self.process_centrals(options)
        _step("demands")
        self.process_demands(options)
        _step("hydro")
        self.process_ror_spec(options)
        self.process_afluents(options)
        self.process_generator_profiles(options)
        self.process_junctions(options)
        resolve_auto_bounds(self.planning["system"], self.planning["simulation"])
        self.process_flow_turbines(options)
        self.process_pmin_flowright(options)
        _step("water_rights")
        self.process_water_rights(options)
        _step("lng")
        self.process_lng(options)
        _step("pumped_storage")
        self.process_pumped_storage(options)
        # All reservoir-bearing phases have run (junctions, water rights,
        # pumped storage); stamp the global default water-fail value onto
        # any reservoir left with an `efin` floor but no `efin_cost`.
        self.apply_default_water_fail()
        _step("batteries")
        self.process_battery(options)
        _step("boundary")
        self.process_boundary_cuts(options)
        self.process_variable_scales(options)
        # Every seepage curve is final (seepage_fix, q(vmin) anchoring):
        # scope segment_at_start to the non-convex ones unless the user
        # (or the legacy profile) chose a seepage mode, or
        # --seepage-auto-scope off (then only warn).
        auto_scope = str(options.get("seepage_auto_scope", "on") or "on")
        scope_seepage_mode(
            self.planning,
            enabled=auto_scope != "off",
            mode="convex_hull" if auto_scope == "convex_hull" else "segment_at_start",
        )
        hull = str(options.get("seepage_hull_reservoirs", "CIPRESES") or "")
        if hull.lower() != "none":
            exclude_hull_reservoirs(self.planning, hull.split(","))

        # Organize into planning structure
        name = options.get("name", "plp2gtopt") if options else "plp2gtopt"
        self.planning["system"]["name"] = name

        # Build version string with provenance info
        from plp2gtopt import __version__ as plp2gtopt_version  # noqa: PLC0415

        version = options.get("sys_version", "") if options else ""
        input_dir = options.get("input_dir", "")
        source = Path(input_dir).name if input_dir else ""
        parts = [f"plp2gtopt {plp2gtopt_version}"]
        if source:
            parts.append(f"from {source}")
        if version:
            parts.append(version)
        self.planning["system"]["version"] = ", ".join(parts)

        # plpmanqeco.dat ecological minimum flows: the
        # gen flow + same-river spill of each central pass through a
        # ``<central>_eco`` junction whose ``_eco_min`` arc carries the
        # floor (``--eco-flow-mode``, default ``cap``).  Runs after every
        # topology writer and before the orphan-drain collapse.
        self.process_eco_flows(options)

        # Final topology pass: convert waterways / turbines whose
        # ``junction_b`` is an orphan ``*_sink`` / ``*_ocean`` drain junction
        # into outflow mode (drop ``junction_b``), and remove the now-
        # unreferenced sink/ocean junction.  Saves one synthetic junction
        # per terminal spillway (``_ver`` waterways routed to
        # ``<central>_ocean``) and per 1-ended diversion (``_sink``) while
        # keeping the flow VISIBLE on its waterway/turbine.
        _collapse_orphan_drain_outflows(self.planning["system"])

        # ``--flow-ramp NAME:key=val,...``: hydropeaking ramp / daily band
        # on a named turbine or waterway (no PLP file carries one).
        if options and options.get("flow_ramp"):
            apply_flow_ramps(self.planning["system"], options["flow_ramp"])

        # Packaged hydro tables (travel times, regulation ponds; data
        # fields only, inert under the default model options) and the
        # opt-in --topology-override re-routing.  See hydro_tables.py.
        apply_hydro_tables(
            self.planning,
            options if options is not None else {},
            (getattr(self.parser, "parsed_data", None) or {}).get("central_parser"),
        )

        # Optional PLEXOS overlay: merge heat-rate / Fuel data from a
        # plexos2gtopt-emitted gtopt JSON onto the PLP-derived planning.
        # Only continuous fields are carried (no commitment / UC /
        # integer primitives — see _plexos_overlay._FORBIDDEN_FIELDS).
        plexos_overlay_src = options.get("plexos_overlay") if options else None
        if plexos_overlay_src is not None:
            from ._plexos_overlay import apply_plexos_overlay  # noqa: PLC0415

            report_path = options.get("plexos_overlay_report") if options else None
            if report_path is None:
                out_dir = options.get("output_dir") if options else None
                if out_dir is not None:
                    report_path = Path(out_dir) / "plexos_overlay_report.json"
            # When --emissions-file is also set, pass it as the fallback
            # source for per-generator metadata the PLEXOS overlay
            # couldn't supply (cogen / geothermal / waste-heat units).
            # See _plexos_overlay.apply_plexos_overlay's
            # `emissions_fallback_path` param + GeneratorOverride.
            emissions_fallback = options.get("emissions_file") if options else None
            apply_plexos_overlay(
                self.planning,
                Path(plexos_overlay_src),
                report_path=Path(report_path) if report_path is not None else None,
                emissions_fallback_path=(
                    Path(emissions_fallback) if emissions_fallback else None
                ),
                mode=options.get("plexos_overlay_mode") or "full",
            )
            # The carried global_ghg zone keeps the source's weights;
            # bring it to --ghg-weights even when the emission-defaults
            # pass below does not run (cost mode).
            from gtopt_shared.emissions import apply_ghg_weights  # noqa: PLC0415

            apply_ghg_weights(self.planning, options.get("ghg_weights") or "gwp100")

        # IPCC emission-factor fill-in.  Runs AFTER the PLEXOS overlay so
        # any CO2 factor PLEXOS shipped wins; this step only fills
        # gaps on Fuel elements that still lack one and synthesizes the
        # ``emission_array`` pollutant row when needed.  Enabled by the
        # ``--emissions`` master switch (off by default).
        only_emissions = bool(options and options.get("only_emissions", False))
        if options and (options.get("emissions", False) or only_emissions):
            from gtopt_shared.emissions import (  # noqa: PLC0415
                apply_emission_defaults_from_file,
            )

            emissions_src = options.get("emissions_file")
            emissions_report = options.get("emissions_report")
            if emissions_report is None:
                out_dir = options.get("output_dir")
                if out_dir is not None:
                    emissions_report = Path(out_dir) / "plexos_emissions_report.json"
            # ``only_emissions`` (issue #519) → also stamps
            # ``model_options.objective_mode = "emissions"`` and
            # ``EmissionZone.price = carbon_price`` (default 35.0
            # USD/tCO2eq Chile SCC).  See gtopt_shared/emissions.py.
            apply_emission_defaults_from_file(
                self.planning,
                Path(emissions_src) if emissions_src is not None else None,
                report_path=(
                    Path(emissions_report) if emissions_report is not None else None
                ),
                only_emissions=only_emissions,
                carbon_price=options.get("carbon_price"),
                ghg_weights=options.get("ghg_weights") or "gwp100",
            )

            # Synthetic emissions ray (#520) — only in --only-emissions
            # mode.  Computes EPF per reservoir from the cascade graph
            # then writes a single-row boundary_cuts.csv that replaces
            # the dollar-FCF the emissions overlay just dropped:
            # α ≥ Σ value_r (V_r − v_r), value_r = EPF · gas_em · loss ·
            # 277.78 tCO2eq/hm³ (``--emissions-ray-mode legacy``: the
            # first EPF · gas_em · loss · 8760 · NPV(r,N) form).
            if only_emissions:
                out_dir = options.get("output_dir")
                if out_dir is not None:
                    from gtopt_shared.hydro_epf import (  # noqa: PLC0415
                        epf_per_reservoir,
                    )
                    from plp2gtopt._emissions_ray import (  # noqa: PLC0415
                        reference_volumes,
                        stamp_boundary_cuts_file_ref,
                        write_emissions_ray_csv,
                    )

                    system = self.planning.get("system", {})
                    epfs = epf_per_reservoir(system)
                    if epfs:
                        cuts_path = Path(out_dir) / "boundary_cuts.csv"
                        write_emissions_ray_csv(
                            cuts_path,
                            epfs,
                            reference_volume=reference_volumes(system),
                            mode=options.get("emissions_ray_mode") or "volume",
                            discount_rate=options.get("emissions_discount_rate", 0.05),
                            horizon_years=options.get("emissions_horizon_years"),
                        )
                        stamp_boundary_cuts_file_ref(self.planning, "boundary_cuts.csv")

        # Social prices of emissions: per-stage carbon
        # price, per-gas social costs, green-tax local pollutants.  Off
        # by default -- the planning is unchanged without the flags.
        if options and (
            (options.get("carbon_price_schedule") or "off") != "off"
            or (options.get("local_pollutants") or "off") != "off"
        ):
            from gtopt_shared.social_costs import (  # noqa: PLC0415
                apply_social_costs_from_options,
            )

            out_dir = options.get("output_dir")
            apply_social_costs_from_options(
                self.planning,
                options,
                emissions_file=options.get("emissions_file"),
                report_path=(
                    Path(out_dir) / "social_costs_report.json" if out_dir else None
                ),
            )

        # Topology-driven reservoir extraction-flow estimate (shared with
        # plexos2gtopt).  Runs LAST so the reservoir_array is fully
        # assembled AND the discharge parquet (written by
        # ``process_afluents``) exists on disk — natural inflows are
        # parquet references here, resolved from ``<output_dir>/Flow``.
        # Replaces the generic C++ ReservoirLP -9000/6000 m³/s extraction
        # defaults with tight per-reservoir bounds.  On by default;
        # ``--no-reservoir-flow-estimate`` sets the option False.
        if options is None or options.get("reservoir_flow_estimate", True):
            from gtopt_shared.reservoir_flow import (  # noqa: PLC0415
                apply_reservoir_flow_estimates,
                widen_extraction_bounds_symmetric,
            )

            out_dir = options.get("output_dir") if options else None
            # Generator NAMEPLATE capacities [MW] straight from the PLP
            # INPUT files (plpcnfce PotMax via central_parser) — NOT
            # re-read from the just-written gtopt output tables.  The
            # generators ship ``pmax`` as a string parquet/csv ref
            # (dispatch time-series) that isn't reliably resolvable at
            # estimate time (in-memory vs serialized state), so turbine
            # max-flows were dropped and reservoirs like PEHUENCHE got no
            # extraction bound.  Passing the nameplate here mirrors
            # plexos2gtopt's ``generator_capacities=case.generator_nameplates``
            # and makes the estimate deterministic and format-independent.
            central_parser = self.parser.parsed_data.get("central_parser")
            generator_capacities: dict[str, float] = {}
            if central_parser is not None:
                for central in getattr(central_parser, "centrals", []) or []:
                    name = central.get("name")
                    pmax = central.get("pmax")
                    if (
                        isinstance(name, str)
                        and isinstance(pmax, (int, float))
                        and not isinstance(pmax, bool)
                        and 0.0 < float(pmax) < 9000.0
                    ):
                        generator_capacities[name] = float(pmax)
            # Peak natural inflows straight from the ORIGINAL PLP source
            # (plpaflce.dat via aflce_parser), keyed by the emitted Flow
            # uid — so the estimate never re-reads the discharge table it
            # just wrote to ``out_dir`` (that dir is plp2gtopt's OUTPUT and
            # gtopt's INPUT; re-reading it risks stale/foreign files and
            # in-memory-vs-serialised drift).  With both the nameplate and
            # the inflow peaks sourced from *.dat, the estimate runs with
            # ``input_dir=None`` — zero output reads.
            inflow_peaks_by_uid: dict[int, float] = {}
            aflce = self.parser.parsed_data.get("aflce_parser")
            if aflce is not None:
                for flow in self.planning["system"].get("flow_array", []):
                    fuid = flow.get("uid")
                    fname = flow.get("name")
                    if not (
                        isinstance(fuid, int)
                        and not isinstance(fuid, bool)
                        and isinstance(fname, str)
                    ):
                        continue
                    entry = aflce.get_flow_by_name(fname)
                    series = entry.get("flow") if entry else None
                    if series is None:
                        continue
                    try:
                        peak = float(np.max(np.asarray(series, dtype=float)))
                    except (ValueError, TypeError):
                        continue
                    if math.isfinite(peak) and peak > 0.0:
                        inflow_peaks_by_uid[fuid] = peak
            apply_reservoir_flow_estimates(
                self.planning,
                input_dir=None,
                generator_capacities=generator_capacities or None,
                inflow_peaks_by_uid=inflow_peaks_by_uid or None,
            )
            # Replace the tight directional estimate with the SAME symmetric
            # box plexos2gtopt uses: ``[-2·e, +2·e]`` with
            # ``e = max(|fmin_est|, |fmax_est|)``.  The directional accept
            # cap (``fmin = -max_inflow``) was binding on spill at
            # PEHUENCHE s14/p7 and driving the SDDP forward pass infeasible;
            # the loose-but-finite symmetric box keeps the LP conditioned
            # (no free ±inf extraction columns) without cutting feasible
            # operation.
            widen_extraction_bounds_symmetric(self.planning, factor=2.0)

        # Hard-first hydro rules (``--rules-mode``, default hard_first):
        # screen every floor over the case's hydrologies and write it as a
        # hard row (clipped to the deliverable level).  Runs last so every
        # schedule it reads is on disk.  ``legacy`` = no-op.
        apply_rules_policy(self.planning, options)

        # Scene exchangeability (cut sharing one_phi / exchangeable):
        # Scene.exchange_group + one reason per split (internal #1006).
        # Legacy deshielo phases (--legacy-profile cen) split the scenes.
        apply_exchange_groups(self.planning, logger=_logger)

        # Cascade uninodal levels without the irrigation agreements.
        self._stamp_cascade_agreement_excludes(options)

        return self.planning

    def _stamp_cascade_agreement_excludes(self, options: Dict[str, Any]) -> None:
        """``exclude_files`` of the agreement pairs on the uninodal levels.

        Owner decisions 2026-12-22/23: in a cascade the uninodal levels
        (``use_single_bus`` true, e.g. the warm-up and ``uninodal``) solve
        WITHOUT the irrigation agreements; the network levels with them.
        ``use_single_bus`` is read with the cascade inheritance (a level
        that does not state it keeps the previous level's value, the first
        one the planning ``model_options``).  The last level always keeps
        the agreements.  Each agreement is a self-contained file pair
        (``<tag>_water_rights.json`` + ``<tag>.pampl``, see
        ``split_agreement_fragments``), so the levels list the pairs the
        case actually emits.  Nothing is added without agreements, under
        ``--no-cascade-exclude-agreements``, or for the Excel output (it
        keeps the agreements inline: no files to exclude).
        """
        if not options.get("cascade_exclude_agreements", True):
            return
        if options.get("excel_output"):
            return
        files = self.agreement_case_files()
        exclude_from_uninodal(self.planning.get("options", {}), files)

    def main_planning(self) -> Dict[str, Any]:
        """The main JSON document of the case (agreements in their files).

        After ``write()`` the document it wrote; before, the full
        in-memory planning.
        """
        return self._main_planning if self._main_planning is not None else self.planning

    def process_eco_flows(self, options: Dict[str, Any]) -> None:
        """Map ``plpmanqeco.dat`` onto the planning (see eco_flow_writer)."""
        data = self.parser.parsed_data
        apply_eco_flows(
            self.planning,
            data.get("manqeco_parser"),
            options,
            lambda: resolve_flow_right_fail_cost(
                options, data.get("plpmat_parser"), data.get("vrebemb_parser")
            ),
            self._plp_volume_bounds,
            EcoReachData(gen_pmax=self._plp_gen_pmax, inflow_min=self._plp_inflow_min),
        )

    def _plp_gen_pmax(self, name: str) -> Optional[dict[int, float]]:
        """``{block: Pmax}`` of central *name* from ``plpmance.dat``."""
        mance_parser = self.parser.parsed_data.get("mance_parser")
        mance = mance_parser.get_mance_by_name(name) if mance_parser else None
        if not mance:
            return None
        return {
            int(b): float(v)
            for b, v in zip(mance.get("block", []), mance.get("pmax", []))
        }

    def _plp_inflow_min(self, name: str) -> Optional[dict[int, float]]:
        """``{block: smallest inflow over the hydrologies}`` (plpaflce.dat)."""
        aflce = self.parser.parsed_data.get("aflce_parser")
        entry = aflce.get_flow_by_name(name) if aflce else None
        if not entry or entry.get("flow") is None:
            return None
        flows = np.asarray(entry["flow"], dtype=float)
        lows = flows.min(axis=1) if flows.ndim == 2 else flows
        return {int(b): float(v) for b, v in zip(entry.get("block", []), lows)}

    def _plp_volume_bounds(self, reservoir: str) -> Optional[tuple[float, float]]:
        """PLP base (Vmin, Vmax) of *reservoir* from plpcnfce.dat."""
        central_parser = self.parser.parsed_data.get("central_parser")
        central = (
            central_parser.get_central_by_name(reservoir) if central_parser else None
        )
        if not central or "emin" not in central or "emax" not in central:
            return None
        return float(central["emin"]), float(central["emax"])

    def write(self, options: Optional[Dict[str, Any]] = None) -> None:
        """Write JSON output to file."""
        if options is None:
            options = {}

        output_dir = Path(options["output_dir"]) if options else Path("results")
        output_dir.mkdir(parents=True, exist_ok=True)
        output_file = Path(options["output_file"]) if options else Path("gtopt.json")
        output_file.parent.mkdir(parents=True, exist_ok=True)

        planning = self.to_json(options)

        # Per-segment piecewise feasibility check on the synthesised
        # planning (mirrors `validate_planning.cpp::check_piecewise_feasibility`
        # on the C++ side so authors get the same actionable warning
        # whether they're writing JSON by hand or generating it from
        # PLP).  Warn-only — does not abort the conversion, since the
        # warning may be a known acceptable approximation in the source
        # PLP data and the gtopt run will surface real infeasibilities
        # downstream anyway.
        for warn_msg in _validate_piecewise_segments(
            planning,
            str(options.get("seepage_anchor") or DEFAULT_SEEPAGE_ANCHOR),
        ):
            _logger.warning("%s", warn_msg)
        # Elements on buses with no in-service line form isolated
        # islands (stale bus of an older network vintage).  Warn-only.
        for warn_msg in _find_lineless_bus_elements(planning):
            _logger.warning("%s", warn_msg)
        # CEN pricing nodes (pure metadata): before the cascade reducer
        # below, which retains pricing nodes first.
        if options.get("pricing_nodes", True):
            annotate_pricing_nodes(
                planning["system"],
                load_pricing_node_map(options.get("pricing_node_map")),
            )

        progress = options.get("_progress")
        if progress is not None:
            progress.step("write")
        # Each irrigation agreement goes into its own self-contained file
        # pair; the main JSON keeps the physical system and names the
        # fragments in ``system.system_files``.
        main_doc = self.split_agreement_fragments(
            planning, output_file.parent, output_dir
        )
        self._main_planning = main_doc
        with open(output_file, "w", encoding="utf-8") as f:
            json.dump(
                _sanitize_inf(_strip_internal_keys(main_doc)),
                f,
                indent=4,
            )

        # Post-step: when the cascade-reduced method is selected, run the
        # network reducer on the now-complete planning to produce the
        # per-level reduced JSONs + busmap/linemap/aggregator CSVs that
        # the cascade level dicts already reference via ``system_file``.
        if getattr(self, "_cascade_reduced_active", False):
            self._emit_reduced_artefacts(output_file, options)

    def _emit_reduced_artefacts(
        self, output_file: Path, options: dict[str, Any]
    ) -> None:
        """Run the network reducer on the completed planning and write
        the L1 (transport-only) + L2 (DC-OPF) reduced JSONs alongside the
        main case.  Both are lossless; a per-demand ``lossfactor`` uplift
        is written only when ``l1_uplift_pct`` / ``l2_uplift_pct`` > 0
        (default 0: an uplifted level is no relaxation of the full
        network, so the cuts it passes on over-tighten, internal #1107).

        ``options['cascade_reduced_opts']`` carries the runtime knobs
        (``l1_reduce_ratio``, ``l2_reduce_ratio``, ``l1_min_buses``,
        ``l2_min_buses``, ``l2_uplift_pct``, ``l2_uplift_collision``,
        ``l1_distance``, ``l2_distance``, ``disable_l1``, ``disable_l2``).
        """
        # Local import — the reducer package is a peer of plp2gtopt; we
        # import lazily so plp2gtopt cases that never use cascade-reduced
        # don't pay the import cost (and stay testable in environments
        # where gtopt_reduce_network is absent).
        # pylint: disable=import-outside-toplevel
        from gtopt_reduce_network._busmap import (  # noqa: PLC0415
            save_aggregator,
            save_busmap,
            save_linemap,
            save_reducer_config,
        )
        from gtopt_reduce_network._io import Case, _index_buses  # noqa: PLC0415
        from gtopt_reduce_network._io import save_case as _save_case  # noqa: PLC0415
        from gtopt_reduce_network._reduce import (  # noqa: PLC0415
            ReduceConfig,
            reduce_case,
        )

        # Serialise the planning ONCE without the ``_``-prefixed
        # Python-side metadata keys (``_boundary_cuts_count``,
        # ``_skipped_isolated``, ...).  ``save_case`` dumps ``case.raw``
        # verbatim, and the L1/L2 JSONs are loaded by gtopt through
        # ``system_file`` with StrictParsePolicy, which rejects any
        # unknown top-level member.
        # The main document: the agreements stay in their fragments, which
        # the reduced JSONs name through the same ``system_files``.
        clean_planning_json = json.dumps(_strip_internal_keys(self.main_planning()))

        cascade_opts = options.get("cascade_reduced_opts") or {}
        disable_l1 = bool(cascade_opts.get("disable_l1", False))
        disable_l2 = bool(cascade_opts.get("disable_l2", False))
        if disable_l1 and disable_l2:
            _logger.info(
                "cascade-reduced: both L1 and L2 disabled — no reduced "
                "artefacts emitted"
            )
            return

        out_path = Path(output_file)
        case_stem = out_path.stem
        case_dir = out_path.parent

        # Build a Case wrapping the in-memory planning (deep-copied so the
        # reducer cannot mutate the writer's own dict).
        base_case = Case(raw=json.loads(clean_planning_json))
        _index_buses(base_case)
        n_buses = len(base_case.array("bus_array"))
        if n_buses == 0:
            _logger.warning("cascade-reduced: bus_array is empty — skipping reducer")
            return

        l1_ratio = max(int(cascade_opts.get("l1_reduce_ratio", 6)), 1)
        l2_ratio = max(int(cascade_opts.get("l2_reduce_ratio", 3)), 1)
        l1_min = max(int(cascade_opts.get("l1_min_buses", 4)), 1)
        l2_min = max(int(cascade_opts.get("l2_min_buses", 8)), 1)
        l1_K = max(n_buses // l1_ratio, l1_min)
        l2_K = max(n_buses // l2_ratio, l2_min)
        # Cap at n_buses-1 so the reducer always has some merging to do
        # (k == n_buses degenerates into the identity case, which still
        # writes a valid JSON but defeats the purpose).
        l1_K = min(l1_K, max(n_buses - 1, 1))
        l2_K = min(l2_K, max(n_buses - 1, 1))

        l1_uplift = float(cascade_opts.get("l1_uplift_pct", 0.0))
        l2_uplift = float(cascade_opts.get("l2_uplift_pct", 0.0))

        # parquet_case_dir is the directory containing the main JSON; the
        # reducer reads <case_dir>/<input_directory>/Line/*.parquet there.
        parquet_case_dir_str = str(case_dir)

        for tag, cfg in (
            (
                "L1",
                ReduceConfig(
                    target_buses=l1_K,
                    distance=cascade_opts.get("l1_distance", "reactance-shortest-path"),
                    transport_only=True,
                    # No load uplift by default (internal #1107): a reduced
                    # level passes its optimality cuts on, so it must be a
                    # relaxation of the full network; a demand lossfactor
                    # makes it costlier and the inherited cuts over-tighten.
                    loss_mode=_reduced_loss_mode(l1_uplift),
                    loss_uplift_pct=l1_uplift,
                    loss_uplift_collision=cascade_opts.get(
                        "l1_uplift_collision", "replace"
                    ),
                    include_reservoir_hosts=True,
                    reduced_tag="L1",
                    parquet_case_dir=parquet_case_dir_str,
                ),
            ),
            (
                "L2",
                ReduceConfig(
                    target_buses=l2_K,
                    distance=cascade_opts.get("l2_distance", "ptdf"),
                    transport_only=False,
                    loss_mode=_reduced_loss_mode(l2_uplift),
                    loss_uplift_pct=l2_uplift,
                    loss_uplift_collision=cascade_opts.get(
                        "l2_uplift_collision", "replace"
                    ),
                    include_reservoir_hosts=True,
                    reduced_tag="L2",
                    parquet_case_dir=parquet_case_dir_str,
                ),
            ),
        ):
            if tag == "L1" and disable_l1:
                continue
            if tag == "L2" and disable_l2:
                continue

            # Each level needs a fresh deep-copied case — reduce_case
            # mutates internal caches.
            case = Case(raw=json.loads(clean_planning_json))
            _index_buses(case)
            result = reduce_case(case, cfg)

            stem = f"{case_stem}.{tag}"
            _save_case(result.case, case_dir / f"{stem}.json")
            save_busmap(result.busmap, case_dir / f"{stem}.busmap.csv")
            save_linemap(result.linemap, case_dir / f"{stem}.linemap.csv")
            save_aggregator(result.aggregator, case_dir / f"{stem}.aggregator.csv")
            save_reducer_config(cfg.as_dict(), case_dir / f"{stem}.reducer_config.json")
            _logger.info(
                "cascade-reduced %s: %d→%d buses, %d→%d lines "
                "(written: %s.json + 3 CSVs + reducer_config.json)",
                tag,
                n_buses,
                len(result.case.array("bus_array")),
                len(self.planning.get("system", {}).get("line_array", [])),
                len(result.case.array("line_array")),
                stem,
            )


def _reduced_loss_mode(uplift_pct: float) -> str:
    """Reducer ``loss_mode`` of a cascade-reduced level.

    ``off`` (losses off, loads unchanged) unless a positive per-demand
    uplift is asked for.  The uplift makes the level costlier than the
    full network, so it is no relaxation of it and the optimality cuts it
    passes on over-tighten the next level (internal #1107); it stays
    available for studies that do not inherit cuts.  A negative uplift
    is rejected (it used to mean "off" silently).
    """
    if not uplift_pct >= 0.0:
        raise ValueError(
            f"cascade uplift pct must be a finite number >= 0, got {uplift_pct!r}"
        )
    return "uplift" if uplift_pct > 0.0 else "off"


def default_cascade_options(
    model_opts: dict[str, Any],
    sddp_opts: dict[str, Any],
    l0_hydrology: str | None = None,
) -> dict[str, Any]:
    """plp2gtopt's default 5-level cascade (``warmup`` 1 aperture ->
    ``uninodal`` 4 -> ``transport`` 8 -> ``full_network_lossless`` all ->
    ``full_network`` all), as ``-M cascade`` writes it; see
    ``GTOptWriter._build_default_cascade_options``.  Public so other case
    builders (``gtopt-daily``) emit the same levels.
    """
    # pylint: disable-next=protected-access
    return GTOptWriter._build_default_cascade_options(
        model_opts, sddp_opts, l0_hydrology
    )

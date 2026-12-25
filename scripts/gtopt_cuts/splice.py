# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Splice a cut file onto a target run (the offline twin of gtopt's load-time
``FutureCost.cut_splice``).

Mirrors ``plan_splice`` / ``apply_splice`` in ``source/cut_audit.cpp`` step
for step and in the same floating-point order, so the file written by
``gtopt-cuts transform --auto`` has the same canonical payload hash as the
copy gtopt splices at load time.
"""

from __future__ import annotations

import json
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.json_input import load_json

from .canonical import CutRow, CutTable, StateKey, canonical_number, parse_state_header
from .units import UnitError, state_unit, unit_conversion

HOURS_PER_YEAR = 8760.0
TIME_MATCH_TOL_HOURS = 1.0
HOT_START_TIME_TOL_HOURS = TIME_MATCH_TOL_HOURS


class SpliceError(ValueError):
    """The splice cannot be computed."""


@dataclass
class TargetElement:
    """A state-capable element of the target."""

    cls: str
    name: str
    uid: int


@dataclass
class TargetPhase:
    """A phase of the target (hours on the target clock)."""

    uid: int
    start_hours: float
    end_hours: float
    num_stages: int = 1
    # stage ``discount_factor`` override the cost after the phase end
    # carries (first stage after the phase, or the phase's last stage at
    # the horizon end); 1 = none
    discount_override_end: float = 1.0
    # the override of the phase's own last stage (the horizon-end rule);
    # 1 = none
    discount_override_last: float = 1.0


@dataclass
class SpliceTarget:
    """The target run at its boundary."""

    horizon_hours: float = 0.0
    annual_discount_rate: float = 0.0
    scenes: list[tuple[int, float]] = field(default_factory=list)
    elements: list[TargetElement] = field(default_factory=list)
    phases: list[TargetPhase] = field(default_factory=list)
    # the last stage's ``discount_factor`` override (what the boundary
    # future cost carries in the target LP)
    boundary_discount_override: float = 1.0
    stage_discount_overrides: bool = False


@dataclass
class SpliceOverrides:  # pylint: disable=too-many-instance-attributes
    """Manual overrides (same meaning as the FutureCost ``cut_*`` options)."""

    scale: float | None = None
    phase_map: str = ""
    state_map: str = ""
    source_discount_rate: float | None = None
    target_discount_rate: float | None = None
    pv_offset_hours: float | None = None
    target_currency: str = ""
    fail_on_missing_state: bool = False
    # ``cut_target_discount``: True = ``stage`` (default; annual factor x the
    # target's stage override), False = ``annual`` (pre)
    target_stage_discount: bool = True


@dataclass
class SplicePlan:  # pylint: disable=too-many-instance-attributes
    """The computed transform."""

    select_phase: int | None = None
    time_factor: float = 1.0
    scene_factor: dict[int, float] = field(default_factory=dict)
    manual_scale: float | None = None
    renames: list[tuple[str, str]] = field(default_factory=list)
    drops: list[str] = field(default_factory=list)
    unit_factor: dict[str, float] = field(default_factory=dict)
    rhs_factor: float = 1.0
    log: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    # hot-start role (every phase kept, mapped and re-discounted per phase)
    hot_start: bool = False
    phase_map: dict[int, int] = field(default_factory=dict)
    drop_phases: set[int] = field(default_factory=set)
    phase_time_factor: dict[int, float] = field(default_factory=dict)

    def operations(self) -> list[dict[str, Any]]:
        """The applied operations (manifest ``transform.operations``)."""
        ops: list[dict[str, Any]] = []
        if self.select_phase is not None:
            ops.append({"op": "select_phase", "phase": self.select_phase})
        ops.extend(
            {"op": "map_phase", "from": a, "to": b}
            for a, b in sorted(self.phase_map.items())
            if a != b
        )
        ops.extend({"op": "drop_phase", "phase": p} for p in sorted(self.drop_phases))
        ops.extend({"op": "rename_state", "from": a, "to": b} for a, b in self.renames)
        ops.extend({"op": "drop_state", "state": d} for d in self.drops)
        if self.manual_scale is not None:
            ops.append({"op": "scale", "factor": self.manual_scale})
        elif self.hot_start:
            sfac = {str(k): v for k, v in sorted(self.scene_factor.items())}
            for p, f in sorted(self.phase_time_factor.items()):
                if f != 1.0 or sfac:
                    ops.append(
                        {
                            "op": "discount_shift",
                            "phase": p,
                            "time_factor": f,
                            "scene_factor": dict(sfac),
                        }
                    )
        elif self.time_factor != 1.0 or self.scene_factor:
            ops.append(
                {
                    "op": "discount_shift",
                    "time_factor": self.time_factor,
                    "scene_factor": {str(k): v for k, v in self.scene_factor.items()},
                }
            )
        ops.extend(
            {"op": "unit_rescale", "state": h, "factor": f}
            for h, f in sorted(self.unit_factor.items())
        )
        if self.rhs_factor != 1.0:
            ops.append({"op": "rhs_rescale", "factor": self.rhs_factor})
        return ops


def _json_value(v: Any) -> str:
    """One value as the C++ ``operations_json`` writes it."""
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return canonical_number(v)
    if isinstance(v, dict):
        return (
            "{"
            + ", ".join(
                f"{_json_value(str(k))}: {_json_value(x)}" for k, x in v.items()
            )
            + "}"
        )
    return json.dumps(str(v), ensure_ascii=False)


def operations_json(plan: SplicePlan) -> str:
    """The operations as the exact text of C++ ``SplicePlan::operations_json``.

    Compact ``{"op": ..., ...}`` objects joined by ``", "`` in ``[...]``,
    integers as such and every real as ``%.17g`` (``canonical_number``).
    """
    return "[" + ", ".join(_json_value(op) for op in plan.operations()) + "]"


def discount_factor_at(rate: float, hours: float) -> float:
    """``exp(-log1p(rate) * hours / 8760)`` (gtopt's stage discount)."""
    return math.exp(-math.log1p(rate) * (hours / HOURS_PER_YEAR))


def parse_pair_list(text: str) -> list[tuple[str, str]]:
    """``a:b,c:d`` (``=`` preferred when present; ``;`` also separates)."""
    out: list[tuple[str, str]] = []
    for raw in text.replace(";", ",").split(","):
        item = raw.strip()
        if not item:
            continue
        if "=" in item:
            sep = item.index("=")
        else:
            colons = [i for i, c in enumerate(item) if c == ":"]
            if not colons:
                raise SpliceError(f"'{item}': expected 'from:to' or 'from=to'")
            sep = colons[len(colons) // 2]
        out.append((item[:sep].strip(), item[sep + 1 :].strip()))
    return out


def _load_json(path: Path) -> dict[str, Any]:
    doc = load_json(path)
    if not isinstance(doc, dict):
        raise SpliceError(f"{path}: not a JSON object")
    return doc


def target_from_planning(*paths: str | Path) -> SpliceTarget:
    """Build the target from planning JSON file(s) (merged in order)."""
    sim: dict[str, Any] = {}
    sysd: dict[str, Any] = {}
    opts: dict[str, Any] = {}
    for p in paths:
        doc = _load_json(Path(p))
        for key, dst in (("simulation", sim), ("system", sysd), ("options", opts)):
            part = doc.get(key) or {}
            for k, v in part.items():
                if isinstance(v, list) and isinstance(dst.get(k), list):
                    dst[k] = dst[k] + v
                else:
                    dst[k] = v
    t = SpliceTarget()
    durations = [float(b.get("duration", 1.0)) for b in sim.get("block_array", [])]
    stages = [
        s for s in sim.get("stage_array", []) if s.get("active", 1) not in (0, False)
    ]
    if stages:
        last = stages[-1]
        first = int(last.get("first_block", 0))
        count = int(last.get("count_block", len(durations) - first))
        timeinit = sum(durations[:first], 0.0)
        duration = sum(durations[first : first + count], 0.0)
        t.horizon_hours = timeinit + duration
        t.boundary_discount_override = _stage_override(last)
    t.stage_discount_overrides = any(_stage_override(s) != 1.0 for s in stages)
    t.phases = _target_phases(sim, durations)
    rate = sim.get("annual_discount_rate")
    if rate is None:
        rate = opts.get("annual_discount_rate", 0.0)
    t.annual_discount_rate = float(rate or 0.0)
    scenarios = sim.get("scenario_array", [])
    for i, sc in enumerate(sim.get("scene_array", [])):
        first = int(sc.get("first_scenario", 0))
        count = int(sc.get("count_scenario", len(scenarios) - first))
        prob = sum(
            (
                float(s.get("probability_factor", 1.0))
                for s in scenarios[first : first + count]
            ),
            0.0,
        )
        t.scenes.append((int(sc.get("uid", i)), prob))
    for cls, key in (
        ("VolumeRight", "volume_right_array"),
        ("Reservoir", "reservoir_array"),
        ("Battery", "battery_array"),
        ("Junction", "junction_array"),
    ):
        for e in sysd.get(key, []):
            t.elements.append(
                TargetElement(cls, str(e.get("name", "")), int(e.get("uid", -1)))
            )
    return t


def _is_active(e: dict[str, Any]) -> bool:
    return e.get("active", 1) not in (0, False)


def _stage_override(stage: dict[str, Any]) -> float:
    df = stage.get("discount_factor")
    return 1.0 if df is None else float(df)


def _target_phases(sim: dict[str, Any], durations: list[float]) -> list[TargetPhase]:
    """Phases with their start / end hours (default: one phase uid 0)."""
    stages = sim.get("stage_array", [])
    spans: list[tuple[float, float]] = []
    for st in stages:
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(durations) - first))
        t0 = sum(durations[:first], 0.0)
        spans.append((t0, t0 + sum(durations[first : first + count], 0.0)))
    phase_array = sim.get("phase_array") or [{"uid": 0}]
    out: list[TargetPhase] = []
    first_idx: list[int] = []
    for i, ph in enumerate(phase_array):
        if not _is_active(ph):
            continue
        first = int(ph.get("first_stage", 0))
        count = ph.get("count_stage")
        last = len(spans) if count is None else min(len(spans), first + int(count))
        idx = [k for k in range(first, last) if _is_active(stages[k])]
        if not idx:
            continue
        first_idx.append(idx[0])
        out.append(
            TargetPhase(
                uid=int(ph.get("uid", i)),
                start_hours=spans[idx[0]][0],
                end_hours=spans[idx[-1]][1],
                num_stages=len(idx),
                discount_override_end=_stage_override(stages[idx[-1]]),
                discount_override_last=_stage_override(stages[idx[-1]]),
            )
        )
    # the cost after a phase carries the override of the first stage of
    # the next phase (gtopt's phase table, cut_audit_lp.cpp)
    for k in range(len(out) - 1):
        out[k].discount_override_end = _stage_override(stages[first_idx[k + 1]])
    return out


# pylint: disable-next=too-many-locals,too-many-branches,too-many-statements
def plan_splice(
    table: CutTable,
    manifest: dict[str, Any] | None,
    target: SpliceTarget,
    ov: SpliceOverrides,
    automatic: bool = True,
    role: str = "boundary",
) -> SplicePlan:
    """Compute the splice (see ``plan_splice`` in ``cut_audit.cpp``).

    @role ``boundary`` selects one source phase for the run's boundary;
    ``hot_start`` keeps every phase, maps it (``phase_map``) and shifts the
    present value per phase (docs/cut-auditing.md, "Hot-start cuts").
    """
    if role not in ("boundary", "hot_start"):
        raise SpliceError(f"unknown splice role '{role}' (boundary or hot_start)")
    plan = SplicePlan(hot_start=role == "hot_start")
    missing: list[str] = []
    phases_info = (manifest or {}).get("horizon", {}).get("phases", []) or []
    file_phases = sorted({r.phase for r in table.rows if r.phase is not None})
    offset = ov.pv_offset_hours or 0.0
    t_target = target.horizon_hours
    t_source = t_target + offset

    if plan.hot_start:
        _plan_hot_start_phases(plan, table, target, ov, file_phases)
    elif ov.phase_map:
        pairs = parse_pair_list(ov.phase_map)
        if len(pairs) != 1:
            raise SpliceError(
                "cut_phase_map: a boundary takes the cuts of ONE source phase ('src:dst')"
            )
        if not table.has_phase:
            raise SpliceError(
                "cut_phase_map is set but the cut file has no phase column"
            )
        src = int(pairs[0][0])
        if src not in file_phases:
            raise SpliceError(
                f"cut_phase_map: source phase {src} has no cuts in the file"
            )
        plan.select_phase = src
        plan.log.append(f"phase {src} selected (cut_phase_map)")
    elif table.has_phase and len(file_phases) > 1:
        if not automatic or manifest is None or not phases_info:
            raise SpliceError(
                f"the cut file holds {len(file_phases)} phases; a boundary needs "
                "one: set cut_phase_map"
            )
        best = math.inf
        for p in phases_info:
            if p["uid"] not in file_phases:
                continue
            d = abs(float(p["end_hours"]) - t_source)
            if d < best:
                best = d
                plan.select_phase = int(p["uid"])
        if plan.select_phase is None:
            raise SpliceError(
                "the manifest phase table does not cover the file's phases"
            )
        plan.log.append(
            f"phase {plan.select_phase} selected: its end is {best:.1f} h from the "
            f"target boundary ({t_source:.1f} h on the source clock)"
        )
    elif table.has_phase and len(file_phases) == 1:
        plan.select_phase = file_phases[0]

    if ov.scale is not None:
        plan.manual_scale = ov.scale
        plan.log.append(f"manual cut_scale {canonical_number(ov.scale)}")
    elif automatic and plan.hot_start:
        r_src = ov.source_discount_rate
        if r_src is None and manifest is not None:
            r_src = float(manifest.get("discount", {}).get("annual_discount_rate", 0.0))
        if r_src is None:
            missing.append("source discount rate (cut_source_discount_rate)")
        else:
            _hot_start_time_factors(
                plan, phases_info, target, ov, r_src, file_phases, manifest
            )
    elif automatic:
        t_cuts = t_source
        r_src = ov.source_discount_rate
        src_phase: int | None = None
        if manifest is not None:
            if r_src is None:
                r_src = float(
                    manifest.get("discount", {}).get("annual_discount_rate", 0.0)
                )
            from_phase = False
            if plan.select_phase is not None:
                for p in phases_info:
                    if int(p["uid"]) == plan.select_phase:
                        t_cuts = float(p["end_hours"])
                        from_phase = True
            if not from_phase:
                rep = float(manifest.get("representative", {}).get("hours") or 0.0)
                hor = float(manifest.get("horizon", {}).get("hours") or 0.0)
                if rep > 0.0:
                    t_cuts = rep
                elif hor > 0.0:
                    t_cuts = hor
                else:
                    missing.append("representative time (representative.hours)")
            if from_phase:
                src_phase = plan.select_phase
        elif r_src is None:
            missing.append("source discount rate (cut_source_discount_rate)")
        if abs(t_cuts - t_source) > TIME_MATCH_TOL_HOURS:
            plan.warnings.append(
                f"representative-date mismatch: the cuts sit at {t_cuts:.1f} h of the "
                f"source run, the target boundary is at {t_source:.1f} h on the "
                f"source clock (target horizon {t_target:.1f} h + offset {offset:.1f} h)"
            )
        if r_src is not None:
            r_tgt = (
                ov.target_discount_rate
                if ov.target_discount_rate is not None
                else target.annual_discount_rate
            )
            # a truncation of the source run: the boundary future cost
            # carries the target's last-stage override (horizon-end rule),
            # same rule on the source side
            df_src = _source_df(
                manifest,
                ov,
                r_src,
                src_phase,
                t_cuts,
                plan,
                own_last=_target_truncates_source(manifest, target, ov, offset, plan),
            )
            df_tgt = _target_df(
                ov, r_tgt, t_target, target.boundary_discount_override, plan
            )
            plan.time_factor = df_tgt / df_src
            if plan.time_factor != 1.0:
                plan.log.append(
                    f"present-value shift x{plan.time_factor:.9g}: source df = "
                    f"{df_src:.9g}, target df = {df_tgt:.9g}"
                )
            if r_src != r_tgt:
                plan.warnings.append(
                    f"discount rate changes ({canonical_number(r_src)} -> "
                    f"{canonical_number(r_tgt)}): the cost beyond the boundary "
                    "stays discounted at the source rate inside the cuts"
                )
    if automatic and ov.scale is None:
        _plan_scene_factor(plan, manifest, target)

    manual = dict(parse_pair_list(ov.state_map)) if ov.state_map else {}
    src_currency = (manifest or {}).get("units", {}).get("currency", "USD")
    tgt_currency = ov.target_currency or (src_currency if manifest else "USD")
    if automatic and manifest is not None:
        try:
            conv = unit_conversion(src_currency, tgt_currency)
        except UnitError as exc:
            raise SpliceError(f"rhs currency: {exc}") from exc
        rhs_scale = float(manifest.get("units", {}).get("rhs", {}).get("scale", 1.0))
        plan.rhs_factor = rhs_scale * conv
    states_info = {s.get("header"): s for s in (manifest or {}).get("states", [])}
    used_targets: set[str] = set()
    new_headers: set[str] = set()
    for h in table.states:
        cur = h
        if h in manual:
            if not manual[h]:
                plan.drops.append(h)
                continue
            cur = manual[h]
        elif parse_state_header(h).name in manual:
            new = manual[parse_state_header(h).name]
            if not new:
                plan.drops.append(h)
                continue
            k = parse_state_header(h)
            nk = parse_state_header(new)
            if not nk.cls:
                nk = StateKey(k.cls, nk.name, k.attribute)
            cur = nk.header()
        if automatic and target.elements:
            key = parse_state_header(cur)
            hit = next(
                (
                    e
                    for e in target.elements
                    if e.name == key.name and (not key.cls or key.cls == e.cls)
                ),
                None,
            )
            info = states_info.get(h)
            if hit is None and info is not None and int(info.get("uid", -1)) >= 0:
                hit = next(
                    (
                        e
                        for e in target.elements
                        if e.cls == info.get("class") and e.uid == int(info["uid"])
                    ),
                    None,
                )
                if hit is not None:
                    plan.log.append(
                        f"state '{h}' matched by uid to {hit.cls} '{hit.name}'"
                    )
            if hit is None:
                if ov.fail_on_missing_state:
                    raise SpliceError(
                        f"state '{h}' of the cuts has no match in the target "
                        "(class + name, then uid); map it with cut_state_map"
                    )
                plan.warnings.append(f"state '{h}' has no match in the target")
            else:
                used_targets.add(f"{hit.cls}:{hit.name}")
                cur = StateKey(hit.cls, hit.name, key.attribute).header()
        if automatic and manifest is not None and h in states_info:
            info = states_info[h]
            nk = parse_state_header(cur)
            canon = state_unit(nk.cls or info.get("class", ""), nk.attribute)
            sunit = (info.get("state") or {}).get("unit", "")
            cinfo = info.get("coefficient") or {}
            cscale = float(cinfo.get("scale", 1.0))
            if canon == "unknown" or not sunit or sunit == "unknown":
                if cscale != 1.0:
                    plan.unit_factor[cur] = cscale
            else:
                src_unit = cinfo.get("unit") or f"{src_currency}/{sunit}"
                try:
                    conv = unit_conversion(src_unit, f"{tgt_currency}/{canon}")
                except UnitError as exc:
                    raise SpliceError(f"state '{h}': {exc}") from exc
                f = cscale * conv
                if f != 1.0:
                    plan.unit_factor[cur] = f
        if cur in new_headers:
            raise SpliceError(f"two cut states map to the same target state '{cur}'")
        new_headers.add(cur)
        if cur != h:
            plan.renames.append((h, cur))
    if automatic:
        for e in target.elements:
            if e.cls != "Junction" and f"{e.cls}:{e.name}" not in used_targets:
                plan.warnings.append(
                    f"target state {e.cls} '{e.name}' has no cut coefficient (coefficient 0)"
                )
    if missing:
        raise SpliceError(
            "cannot splice the cuts automatically, missing: "
            + "; ".join(missing)
            + ".  Provide a manifest or pass the parameters explicitly"
        )
    return plan


def folded_scene_factors(manifest: dict[str, Any] | None) -> dict[int, float]:
    """``scene uid -> 1/p_s`` of a ``probability_folded`` manifest.

    A ``probability_folded`` manifest holds cuts weighted by their source
    scene's probability p_s.  Spliced cuts are written at UNIT probability
    (gtopt's loaders weigh them by the probability the scene has in the
    target run), so the factor is 1/p_s.  Unfolded cuts (PLP, PLEXOS,
    gtopt since cut schema v5) need none: empty dict.  A manifest without
    the flag counts as folded (the writers before schema v5).
    """
    out: dict[int, float] = {}
    if manifest is None or not manifest.get("discount", {}).get(
        "probability_folded", True
    ):
        return out
    for s in manifest.get("scenarios", {}).get("scenes", []):
        p = float(s.get("probability", 1.0))
        if p > 0.0 and p != 1.0:
            out[int(s["uid"])] = 1.0 / p
    return out


def _plan_scene_factor(
    plan: SplicePlan, manifest: dict[str, Any] | None, target: SpliceTarget
) -> None:
    """Divide out the source scene probability of folded cuts.

    See :func:`folded_scene_factors`.
    """
    del target  # the target weight is applied by gtopt at load
    plan.scene_factor.update(folded_scene_factors(manifest))


def _plan_hot_start_phases(
    plan: SplicePlan,
    table: CutTable,
    target: SpliceTarget,
    ov: SpliceOverrides,
    file_phases: list[int],
) -> None:
    """Phase map + dropped phases of a hot-start splice."""
    if not table.has_phase:
        raise SpliceError("hot-start cuts need a phase column")
    mapping: dict[int, int] = {}
    if ov.phase_map:
        for a, b in parse_pair_list(ov.phase_map):
            try:
                src, dst = int(a), int(b)
            except ValueError as exc:
                raise SpliceError(
                    f"hot_start_cut_phase_map: '{a}:{b}' is not 'int:int'"
                ) from exc
            if src in mapping:
                raise SpliceError(
                    f"hot_start_cut_phase_map: source phase {src} mapped twice"
                )
            mapping[src] = dst
        plan.phase_map = mapping
    tgt_uids = {p.uid for p in target.phases}
    for p in file_phases:
        if ov.phase_map and p not in mapping:
            plan.drop_phases.add(p)
            plan.log.append(f"phase {p} dropped (not in the phase map)")
            continue
        dst = mapping.get(p, p)
        if target.phases and dst not in tgt_uids:
            plan.drop_phases.add(p)
            plan.warnings.append(
                f"phase {p} -> {dst}: the target has no phase {dst}; its cuts "
                "are dropped"
            )
        elif dst != p:
            plan.log.append(f"phase {p} -> {dst} (phase map)")


def _target_df(
    ov: SpliceOverrides,
    r_tgt: float,
    hours: float,
    override_end: float,
    plan: SplicePlan,
) -> float:
    """Target present-value factor at @hours (same rule as gtopt).

    The annual factor at the target rate times the target's stage
    ``discount_factor`` override (the factor the target LP applies to the
    cost after that time), so a same-case splice is the identity.
    ``target_stage_discount = False`` (``cut_target_discount = annual``)
    drops the override (the behaviour before).
    """
    annual = discount_factor_at(r_tgt, hours)
    if (
        not ov.target_stage_discount
        or override_end == 1.0
        or not math.isfinite(override_end)
        or override_end <= 0.0
    ):
        return annual
    plan.log.append(
        f"target discount factor at {hours:.1f} h includes the stage "
        f"discount_factor override {override_end:.9g} (cut_target_discount = stage)"
    )
    return annual * override_end


def _target_truncates_source(
    manifest: dict[str, Any] | None,
    target: SpliceTarget,
    ov: SpliceOverrides,
    offset: float,
    plan: SplicePlan,
) -> bool:
    """Whether the target is the source run truncated at a phase boundary.

    Every target phase is a source phase with the same uid, end time and
    own-last-stage factor (``discount_factor_last``), on the same clock.
    Then the source factor follows the target's horizon-end rule (the
    splice is the identity); otherwise it is the next-stage factor
    ``discount_factor_end`` (same rule as ``cut_audit.cpp``).  A manifest
    without ``discount_factor_last`` (before 1.4.0) matches on times alone.
    """
    if (
        manifest is None
        or not manifest.get("discount", {}).get("stage_discount_overrides")
        or ov.source_discount_rate is not None
        or offset != 0.0
        or not target.phases
    ):
        return False
    src = {
        int(p.get("uid", -1)): p
        for p in manifest.get("horizon", {}).get("phases", []) or []
    }
    for tp in target.phases:
        sp = src.get(tp.uid)
        if sp is None or abs(float(sp.get("end_hours", 0.0)) - tp.end_hours) > (
            TIME_MATCH_TOL_HOURS
        ):
            return False
        df_s = sp.get("discount_factor_last")
        df_t = (
            discount_factor_at(target.annual_discount_rate, tp.end_hours)
            * tp.discount_override_last
        )
        if isinstance(df_s, (int, float)) and abs(df_s - df_t) > 1e-9 * abs(df_t):
            return False
    plan.log.append(
        "the target is the source run truncated at a phase boundary (same phase "
        "times and discount factors): the source factor uses the override of the "
        "phase's own last stage (discount_factor_last)"
    )
    return True


# pylint: disable-next=too-many-arguments,too-many-positional-arguments
def _source_df(
    manifest: dict[str, Any] | None,
    ov: SpliceOverrides,
    r_src: float,
    phase_uid: int | None,
    hours: float,
    plan: SplicePlan,
    *,
    own_last: bool = False,
) -> float:
    """Source present-value factor at @hours (source clock).

    An explicit source rate, or a source run without stage discount
    overrides, uses the annual rate.  A source that overrides the stage
    discount factors (plp2gtopt carries PLP's ``1/FactTasa`` there)
    records the factor its cuts carry at each phase end in the manifest
    phase table: that factor is used for the phase ending at @hours (by
    uid when @phase_uid is set).  Without one the annual rate is used with
    a warning (same rule as gtopt).

    The factor follows the stage-override rule of the target factor it is
    compared with: @own_last picks ``discount_factor_last`` (override of
    the phase's own last stage: a boundary, or the target's last phase),
    else ``discount_factor_end`` (override of the next phase's first
    stage).  A manifest written before 1.4.0 has no
    ``discount_factor_last``: for the source's last phase
    ``discount_factor_end`` is the same factor; for an earlier phase it is
    used with a warning.
    """
    if (
        ov.source_discount_rate is not None
        or manifest is None
        or not manifest.get("discount", {}).get("stage_discount_overrides")
    ):
        return discount_factor_at(r_src, hours)

    def usable(df: Any) -> bool:
        return isinstance(df, (int, float)) and math.isfinite(df) and df > 0.0

    phases = manifest.get("horizon", {}).get("phases", []) or []
    last_end = max((float(p.get("end_hours", 0.0)) for p in phases), default=0.0)
    for p in phases:
        end = float(p.get("end_hours", 0.0))
        hit = (
            int(p.get("uid", -1)) == phase_uid
            if phase_uid is not None
            else abs(end - hours) <= TIME_MATCH_TOL_HOURS
        )
        if not hit:
            continue
        df = p.get("discount_factor_end")
        key = "discount_factor_end"
        if own_last:
            if usable(p.get("discount_factor_last")):
                df = p["discount_factor_last"]
                key = "discount_factor_last"
            elif end < last_end and usable(df):
                plan.warnings.append(
                    "the manifest records no discount_factor_last for source "
                    f"phase {p.get('uid')} (written before 1.4.0); its "
                    f"discount_factor_end {float(df):.9g} is used, which carries "
                    "the override of the next phase's first stage: check the "
                    "present-value shift or set cut_scale"
                )
        if usable(df):
            plan.log.append(
                f"source discount factor {float(df):.9g} at {end:.1f} h from the "
                f"manifest phase table ({key}; the source overrides stage "
                "discount factors)"
            )
            return float(df)
    plan.warnings.append(
        "the source run overrides stage discount factors and the manifest "
        "records no factor at the cut time; the present-value shift uses the "
        "annual rate only"
    )
    return discount_factor_at(r_src, hours)


# pylint: disable-next=too-many-arguments,too-many-positional-arguments
def _hot_start_time_factors(
    plan: SplicePlan,
    phases_info: list[dict[str, Any]],
    target: SpliceTarget,
    ov: SpliceOverrides,
    r_src: float,
    file_phases: list[int],
    manifest: dict[str, Any] | None = None,
) -> None:
    """Per-phase present-value shift ``df_t(E_t(dst)) / df_s(E_s(p))``."""
    offset = ov.pv_offset_hours or 0.0
    r_tgt = (
        ov.target_discount_rate
        if ov.target_discount_rate is not None
        else target.annual_discount_rate
    )
    src_end = {int(p["uid"]): float(p["end_hours"]) for p in phases_info}
    tgt_end = {p.uid: p.end_hours for p in target.phases}
    tgt_override = {p.uid: p.discount_override_end for p in target.phases}
    truncation = _target_truncates_source(manifest, target, ov, offset, plan)
    tgt_last_uid = (
        max(target.phases, key=lambda tp: tp.end_hours).uid if target.phases else None
    )
    for p in file_phases:
        if p in plan.drop_phases:
            continue
        dst = plan.phase_map.get(p, p)
        if dst not in tgt_end:
            continue  # no target phase table: nothing to re-reference
        e_t = tgt_end[dst]
        e_s = src_end.get(p, e_t + offset)
        if abs(e_s - (e_t + offset)) > HOT_START_TIME_TOL_HOURS:
            plan.warnings.append(
                f"representative-date mismatch: source phase {p} ends at "
                f"{e_s:.1f} h, target phase {dst} at {e_t:.1f} h + offset "
                f"{offset:.1f} h"
            )
        df_s = (
            _source_df(
                manifest,
                ov,
                r_src,
                p,
                e_s,
                plan,
                own_last=truncation and dst == tgt_last_uid,
            )
            if p in src_end
            else discount_factor_at(r_src, e_s)
        )
        f = _target_df(ov, r_tgt, e_t, tgt_override.get(dst, 1.0), plan) / df_s
        plan.phase_time_factor[p] = f
        if f != 1.0:
            plan.log.append(f"phase {p}: present-value shift x{f:.9g}")
    if r_src != r_tgt:
        plan.warnings.append(
            f"discount rate changes ({canonical_number(r_src)} -> "
            f"{canonical_number(r_tgt)}): the cost beyond each phase stays "
            "discounted at the source rate inside the cuts"
        )


def is_identity(plan: SplicePlan) -> bool:
    """True when :func:`apply_splice` would not change anything."""
    if plan.select_phase is not None or plan.renames or plan.drops or plan.unit_factor:
        return False
    if plan.rhs_factor != 1.0 or plan.drop_phases:
        return False
    if any(a != b for a, b in plan.phase_map.items()):
        return False
    if plan.manual_scale is not None:
        return plan.manual_scale == 1.0
    return (
        plan.time_factor == 1.0
        and all(v == 1.0 for v in plan.phase_time_factor.values())
        and all(v == 1.0 for v in plan.scene_factor.values())
    )


def apply_splice(table: CutTable, plan: SplicePlan) -> CutTable:
    """Apply the plan (same arithmetic order as the C++ ``apply_splice``)."""
    out = CutTable(
        has_phase=table.has_phase and plan.select_phase is None,
        has_iteration=table.has_iteration,
        has_scene=table.has_scene,
    )
    renames = dict(plan.renames)
    keep: list[int] = []
    ufac: list[float] = []
    for i, h in enumerate(table.states):
        if h in plan.drops:
            continue
        nh = renames.get(h, h)
        if nh in out.states:
            raise SpliceError(f"duplicate state '{nh}' after splice")
        keep.append(i)
        ufac.append(plan.unit_factor.get(nh, 1.0))
        out.states.append(nh)
    for r in table.rows:
        if plan.select_phase is not None and r.phase != plan.select_phase:
            continue
        if r.phase is not None and r.phase in plan.drop_phases:
            continue
        if plan.manual_scale is not None:
            f = plan.manual_scale
        else:
            sf = plan.scene_factor.get(r.scene, 1.0) if r.scene is not None else 1.0
            tf = plan.time_factor
            if plan.hot_start and r.phase is not None:
                tf = plan.phase_time_factor.get(r.phase, 1.0)
            f = sf * tf
        phase = r.phase if out.has_phase else None
        if phase is not None and plan.phase_map:
            phase = plan.phase_map.get(phase, phase)
        out.rows.append(
            CutRow(
                phase=phase,
                iteration=r.iteration,
                scene=r.scene,
                rhs=(r.rhs * f) * plan.rhs_factor,
                coeffs=[
                    ((r.coeffs[i] if i < len(r.coeffs) else 0.0) * f) * u
                    for i, u in zip(keep, ufac)
                ],
            )
        )
    return out

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""SDDP scene exchangeability groups, decided by the converters.

``cut_sharing_mode = one_phi | exchangeable`` installs a cut built by one
scene on the future-cost column of another.  That is valid only between
scenes that face the same future from every phase ``t >= 1`` on
. The converters that build multi-scene SDDP cases
(``plp2gtopt``, ``sddp2gtopt``, ``gtopt_daily``) know where the scenes come
from, so they decide the groups and write them to ``Scene.exchange_group``;
gtopt verifies them on the input before building the LP
(``check_scene_exchangeability_input``).

Rules (structural: decided from the case the converter writes, no table
read):

* the scene-dependent data are the scenario-indexed series (inflows, and
  any ``[scenario][stage][block]`` inline array); two scenes whose
  scenarios carry the same hydrologies (``Scenario.hydrology``, else the
  scenario uid) with the same in-scene probabilities hold the same data;
* a backward aperture overwrites the inflows and profiles in every phase
  with apertures, so scenes of different hydrologies stay exchangeable
  unless some phase ``t >= 1``

  - has no effective backward aperture (no ``aperture_array`` and no
    explicit ``sddp_options.apertures``, ``sddp_options.apertures = []``,
    ``num_apertures = 0``, an empty or zero-weight ``Phase.apertures``), or
  - is a dependent-hydrology (deshielo / PLP ``FDesh``) phase where a
    flow not marked ``independent_hydrology`` keeps the scene's own
    inflow (``Phase.hydro_dependent`` / ``Stage.dependent_hydrology``,
    unless ``dependent_hydrology_mode = off``): only the legacy
    ``--legacy-profile cen`` conversion writes these, and it is an
    incorrect stochastic model;

* inline values by scenario in any other element (a limit or an agreement
  rule by hydrology) are never overwritten by an aperture;

* per-scene terminal boundary cuts (``FutureCost`` with ``cuts_file``,
  ``mode = separated``, ``sharing = per_scene``) differ between scenes of
  different hydrologies.

The C++ input check compares the actual values; these rules are the
converter's statement of what it built, with one reason line per split.
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

__all__ = [
    "ExchangeGroups",
    "apply_exchange_groups",
    "compute_exchange_groups",
    "phase_ranges",
]

_LOG = logging.getLogger(__name__)

_SHARING_MODES = ("one_phi", "exchangeable")


@dataclass
class ExchangeGroups:
    """Groups of exchangeable scenes (``scene_array`` order)."""

    groups: list[int] = field(default_factory=list)
    reasons: list[str] = field(default_factory=list)
    #: Uids of the dependent-hydrology (deshielo) phases that keep the
    #: scenes' own inflows.
    deshielo_phases: list[int] = field(default_factory=list)

    @property
    def num_groups(self) -> int:
        """Number of distinct groups (0 without scenes)."""
        return len(set(self.groups))


def phase_ranges(uids: Sequence[int]) -> str:
    """``"phases 20-37, 40"`` from phase uids (``"phase 3"`` for one)."""
    ordered = sorted(set(int(u) for u in uids))
    parts: list[str] = []
    start = prev = None
    for uid in ordered:
        if prev is not None and uid == prev + 1:
            prev = uid
            continue
        if start is not None:
            parts.append(str(start) if start == prev else f"{start}-{prev}")
        start = prev = uid
    if start is not None:
        parts.append(str(start) if start == prev else f"{start}-{prev}")
    noun = "phase" if len(ordered) == 1 else "phases"
    return f"{noun} {', '.join(parts)}"


def _active(entry: Mapping[str, Any]) -> bool:
    return entry.get("active", True) not in (False, 0)


def _count(entry: Mapping[str, Any], total: int, first: int) -> int:
    raw = entry.get("count_" + ("stage" if "first_stage" in entry else "scenario"))
    if raw is None or int(raw) < 0:
        return max(total - first, 0)
    return min(int(raw), max(total - first, 0))


def _phase_has_apertures(
    phase: Mapping[str, Any],
    aperture_array: Sequence[Mapping[str, Any]],
    sddp: Mapping[str, Any],
) -> bool:
    requested = sddp.get("apertures")
    if requested is not None and len(requested) == 0:
        return False
    num = sddp.get("num_apertures")
    if num is not None and int(num) == 0:
        return False
    if not aperture_array:
        # gtopt builds one per scenario only for an explicit list.
        return requested is not None
    active = {
        int(a["uid"])
        for a in aperture_array
        if _active(a) and (requested is None or int(a["uid"]) in requested)
    }
    listed = phase.get("apertures") or []
    if not listed:
        return bool(active)
    weights = phase.get("aperture_probabilities") or []
    for k, uid in enumerate(listed):
        weighted = len(weights) != len(listed) or float(weights[k]) > 0.0
        if weighted and int(uid) in active:
            return True
    return False


def _phase_dependent(
    phase: Mapping[str, Any], stages: Sequence[Mapping[str, Any]]
) -> bool:
    """A phase with a dependent-hydrology stage (last active stage for
    ``Phase.hydro_dependent``, or any stage flag)."""
    active = [s for s in stages if _active(s)]
    for k, stage in enumerate(active):
        flag = stage.get("dependent_hydrology")
        if flag is None:
            flag = bool(phase.get("hydro_dependent")) and k == len(active) - 1
        if flag:
            return True
    return False


def _scene_signature(
    scene: Mapping[str, Any], scenarios: Sequence[Mapping[str, Any]]
) -> tuple[tuple[Any, float], ...]:
    first = int(scene.get("first_scenario", 0))
    count = _count(scene, len(scenarios), first)
    members = [s for s in scenarios[first : first + count] if _active(s)]
    probs = [float(s.get("probability_factor", 1.0) or 0.0) for s in members]
    total = sum(probs)
    return tuple(
        (
            s.get("hydrology", f"uid {s.get('uid')}"),
            round(p / total, 12) if total > 0.0 else 0.0,
        )
        for s, p in zip(members, probs)
    )


#: Arrays whose series a backward aperture overwrites.
_APERTURE_ARRAYS = ("flow_array", "generator_profile_array")


def _scenario_dependent_fields(system: Mapping[str, Any]) -> list[str]:
    """``element.field`` of the inline ``[scenario][stage][block]`` values
    that differ between scenarios and that no aperture overwrites (a limit
    or an agreement rule by hydrology)."""
    out: list[str] = []
    for array, elements in system.items():
        if array in _APERTURE_ARRAYS or not isinstance(elements, list):
            continue
        for element in elements:
            if not isinstance(element, Mapping) or not _active(element):
                continue
            for name, value in element.items():
                if (
                    isinstance(value, list)
                    and len(value) > 1
                    and all(
                        isinstance(v, list) and v and isinstance(v[0], list)
                        for v in value
                    )
                    and any(v != value[0] for v in value[1:])
                ):
                    out.append(f"{element.get('name', element.get('uid'))}.{name}")
    return out


def compute_exchange_groups(planning: Mapping[str, Any]) -> ExchangeGroups:
    """Groups of the active scenes of *planning* (see the module rules)."""
    sim = planning.get("simulation") or {}
    system = planning.get("system") or {}
    options = planning.get("options") or {}
    sddp = options.get("sddp_options") or {}
    scenes = [s for s in sim.get("scene_array") or [] if _active(s)]
    scenarios = list(sim.get("scenario_array") or [])
    out = ExchangeGroups()
    if not scenes:
        return out

    stages = list(sim.get("stage_array") or [])
    phases = [p for p in sim.get("phase_array") or [] if _active(p)]
    aperture_array = list(sim.get("aperture_array") or [])
    dependent_mode = str(sddp.get("dependent_hydrology_mode") or "apertures")
    flows = list(system.get("flow_array") or [])
    has_series = bool(flows) or bool(system.get("generator_profile_array"))
    dependent_flows = [
        f for f in flows if _active(f) and not f.get("independent_hydrology", False)
    ]

    no_aperture: list[int] = []
    deshielo: list[int] = []
    for k, phase in enumerate(phases):
        first = int(phase.get("first_stage", 0))
        count = _count(phase, len(stages), first)
        phase_stages = stages[first : first + count]
        if (
            dependent_mode != "off"
            and dependent_flows
            and _phase_dependent(phase, phase_stages)
        ):
            deshielo.append(int(phase.get("uid", k + 1)))
        if k == 0:
            continue  # phase 0: the scene's own present, never shared
        if has_series and not _phase_has_apertures(phase, aperture_array, sddp):
            no_aperture.append(int(phase.get("uid", k + 1)))
    out.deshielo_phases = deshielo
    shared_deshielo = [p for p in deshielo if phases and p != phases[0].get("uid")]

    boundary = [
        fc
        for fc in system.get("future_cost_array") or []
        if _active(fc)
        and fc.get("cuts_file")
        and str(fc.get("mode") or "separated") == "separated"
        and str(fc.get("sharing") or "per_scene") == "per_scene"
    ]

    split_reasons: list[str] = []
    if shared_deshielo:
        split_reasons.append(
            f"{phase_ranges(shared_deshielo)}: snowmelt (legacy FDesh, "
            "--legacy-profile cen): each scene repeats its own hydrology in "
            "the backward apertures -- WARNING: an incorrect stochastic model, "
            "not the converter default"
        )
    if no_aperture:
        split_reasons.append(
            f"{phase_ranges(no_aperture)}: no backward aperture, each scene "
            "keeps its own hydrology"
        )
    if boundary:
        split_reasons.append(
            "per-scene boundary cuts ("
            + ", ".join(str(fc.get("name", fc.get("uid"))) for fc in boundary)
            + ")"
        )

    by_scenario = _scenario_dependent_fields(system)
    if by_scenario:
        more = f" and {len(by_scenario) - 3} more" if len(by_scenario) > 3 else ""
        split_reasons.append(
            f"data that differ by hydrology: {', '.join(by_scenario[:3])}{more}"
        )

    signatures = [_scene_signature(s, scenarios) for s in scenes]
    reps: list[int] = []
    for i, sig in enumerate(signatures):
        joined = False
        for g, rep in enumerate(reps):
            if signatures[rep] == sig or (
                not split_reasons and _same_ratios(sig, signatures[rep])
            ):
                out.groups.append(g)
                joined = True
                break
        if joined:
            continue
        if reps:
            rep_scene = scenes[reps[0]]
            if len(sig) != len(signatures[reps[0]]):
                why = f"{len(sig)} scenario(s) vs {len(signatures[reps[0]])}"
            elif not _same_ratios(sig, signatures[reps[0]]):
                why = "different in-scene scenario probabilities"
            else:
                why = "; ".join(split_reasons)
            out.reasons.append(
                f"scene {scenes[i].get('uid')} vs scene {rep_scene.get('uid')}: {why}"
            )
        out.groups.append(len(reps))
        reps.append(i)
    return out


def _same_ratios(
    a: Sequence[tuple[Any, float]], b: Sequence[tuple[Any, float]]
) -> bool:
    return len(a) == len(b) and all(x[1] == y[1] for x, y in zip(a, b))


def apply_exchange_groups(
    planning: dict[str, Any],
    *,
    logger: logging.Logger | None = None,
) -> ExchangeGroups:
    """Write ``Scene.exchange_group`` and settle ``cut_sharing_mode``.

    Only for SDDP / cascade cases with more than one active scene.  Logs
    one line per split.  A requested ``one_phi`` over more than one group
    is kept (the user's choice, as in PLP) with a warning: its cuts are
    shared across all scenes and are then an approximation.  Deshielo
    phases always get a warning.  Returns the groups (empty when not
    applied).
    """
    log = logger or _LOG
    options = planning.setdefault("options", {})
    method = str(options.get("method") or "monolithic")
    if method not in ("sddp", "cascade"):
        return ExchangeGroups()
    sim = planning.get("simulation") or {}
    scenes = [s for s in sim.get("scene_array") or [] if _active(s)]
    groups = compute_exchange_groups(planning)
    if groups.deshielo_phases:
        # INFO: the converters already log the ONE snowmelt (deshielo)
        # warning of the run.
        log.info(
            "hydro-dependent (FDesh) apertures in %s: each scene keeps its "
            "own inflow in the backward apertures (legacy PLP model, "
            "incorrect; not the converter default)",
            phase_ranges(groups.deshielo_phases),
        )
    if len(scenes) <= 1:
        return groups
    for scene, group in zip(scenes, groups.groups):
        scene["exchange_group"] = group
    for reason in groups.reasons:
        log.info("exchange groups: split: %s", reason)
    log.info(
        "exchange groups: %d scene(s) in %d group(s)",
        len(scenes),
        groups.num_groups,
    )
    sddp = options.setdefault("sddp_options", {})
    mode = sddp.get("cut_sharing_mode")
    if mode == "one_phi" and groups.num_groups > 1:
        log.warning(
            "cut_sharing_mode = one_phi requested but the scenes are not all "
            "exchangeable (%d groups: %s); keeping one_phi (user choice): "
            "the cuts are shared across all scenes, an approximation "
            "(PLP-like); 'exchangeable' or 'multicut' keep them exact",
            groups.num_groups,
            "; ".join(groups.reasons),
        )
    elif mode in _SHARING_MODES:
        log.info("cut_sharing_mode = %s on %d group(s)", mode, groups.num_groups)
    return groups

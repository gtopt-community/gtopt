# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Merge repeated SDDP apertures; rebuild PLP's snowmelt aperture block.

PLP repeats a hydrology in the backward-aperture list of a stage in two
ways: an operator weighs a year by listing it several times
(``plpidap2.dat``), and the snowmelt (``FDesh = T``) stages list the
simulation's own hydrology once per aperture (``plpidape.dat``).  Both
converters that write ``Phase.apertures`` from PLP data (``plp2gtopt``,
``gtopt_daily``) apply the same rule, kept here:

* **merge, every phase, both modes**: a source hydrology listed *k*
  times is ONE aperture whose phase probability is the summed weight of
  its copies (``k x probability_factor`` over the list total); distinct
  hydrologies keep their own accumulated probability;
* **rebuild** (default snowmelt treatment, :data:`SNOWMELT_APERTURE_MODES`):
  in a snowmelt stage the repeated block gives its mass to the full set of
  PLP hydrologies (stagewise-independent apertures); ``keep`` (PLP parity,
  only under ``--legacy-profile cen``) merges but does not rebuild.

The phase probabilities go to ``Phase.aperture_probabilities`` (parallel
to ``Phase.apertures``), written only when they differ from gtopt's
default weight (``probability_factor`` of each listed aperture,
normalised over the list).
"""

from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from typing import Any

__all__ = [
    "DEFAULT_SNOWMELT_APERTURES",
    "PHASE_PROBABILITIES_FIELD",
    "SNOWMELT_APERTURE_MODES",
    "aperture_probability_factor",
    "deshielo_warning",
    "format_ranges",
    "hydrology_apertures",
    "hydrology_weights",
    "merged_probabilities",
    "rebuild_repeated_block",
    "set_phase_apertures",
]

#: Snowmelt (PLP ``FDesh``) treatment: ``rebuild`` = stagewise-independent
#: apertures (default); ``keep`` = PLP's repeated own hydrology
#: (``--legacy-profile cen`` only, never a plain option).
SNOWMELT_APERTURE_MODES = ("rebuild", "keep")
#: Default snowmelt treatment of every converter.
DEFAULT_SNOWMELT_APERTURES = "rebuild"

#: The per-phase aperture weight field (parallel to ``Phase.apertures``).
PHASE_PROBABILITIES_FIELD = "aperture_probabilities"

_REL_TOL = 1e-12

#: The option that selects PLP's ``keep`` treatment, named in the warning.
LEGACY_SNOWMELT_OPTION = "--legacy-profile cen"


def format_ranges(numbers: Sequence[int]) -> str:
    """Compact ranges of integers: ``[20, 21, 22, 35]`` -> ``"20-22, 35"``."""
    parts: list[str] = []
    run: list[int] = []
    for n in sorted(set(int(v) for v in numbers)):
        if run and n == run[-1] + 1:
            run.append(n)
            continue
        if run:
            parts.append(str(run[0]) if len(run) == 1 else f"{run[0]}-{run[-1]}")
        run = [n]
    if run:
        parts.append(str(run[0]) if len(run) == 1 else f"{run[0]}-{run[-1]}")
    return ", ".join(parts)


def deshielo_warning(
    mode: str,
    *,
    stages: Sequence[int],
    num_phases: int,
    evidence: Sequence[str] = (),
    legacy_option: str = LEGACY_SNOWMELT_OPTION,
) -> str:
    """The one-per-run warning of a detected deshielo (snowmelt) treatment.

    Deshielo = PLP's snowmelt stages, where every simulation repeats its
    own hydrology in all the backward apertures.  *stages* are the
    stage numbers where it was detected, *num_phases* the gtopt phases
    holding them, *evidence* how it shows in the sources (``FDesh``,
    ``plpidape.dat`` / ``plpidap2.dat`` repeats).  The text says whether
    the treatment was CORRECTED (``rebuild``, default) or KEPT
    (``keep``, *legacy_option* only), and why.
    """
    if mode not in SNOWMELT_APERTURE_MODES:
        raise ValueError(
            f"snowmelt apertures {mode!r} not in {SNOWMELT_APERTURE_MODES}"
        )
    text = (
        "deshielo (snowmelt with a repeated per-scene hydrology) detected: "
        f"{len(set(stages))} stage(s) in {num_phases} phase(s) "
        f"(stages {format_ranges(stages)})"
    )
    if evidence:
        text += "; " + "; ".join(evidence)
    if mode == "keep":
        return (
            f"{text}.  KEPT as PLP does ({legacy_option}): in those stages "
            "every scene repeats its own hydrology in all the backward "
            "apertures.  This is INCORRECT and only for comparison with PLP; "
            "the default conversion rebuilds stagewise-independent apertures."
        )
    return (
        f"{text}.  CORRECTED (default): the apertures of those stages were "
        "rebuilt stagewise-independent (every aperture re-draws every inflow "
        "from the full set of hydrologies), because the repeated per-scene "
        f"hydrology is wrong.  PLP's treatment only under {legacy_option}, "
        "for comparison."
    )


def aperture_probability_factor(aperture: Mapping[str, Any]) -> float:
    """``probability_factor`` as gtopt reads it (missing / non-positive -> 1)."""
    raw = aperture.get("probability_factor")
    value = 1.0 if raw is None else float(raw)
    return value if value > 0.0 else 1.0


def _source(uid: int, by_uid: Mapping[int, Mapping[str, Any]]) -> int:
    ap = by_uid.get(int(uid))
    return int(uid) if ap is None else int(ap.get("source_scenario", uid))


def merged_probabilities(
    apertures: Sequence[int],
    by_uid: Mapping[int, Mapping[str, Any]],
    weights: Sequence[float] | None = None,
) -> tuple[dict[int, float], dict[int, int]]:
    """Per source hydrology: probability (sums to 1) and number of entries.

    The probability of a hydrology is the summed weight of its entries
    over the summed weight of the list, i.e. exactly how gtopt weighs the
    unmerged list: the entry weight is *weights* (a phase's
    ``aperture_probabilities``, parallel to *apertures*) when given, else
    the aperture's ``probability_factor`` (count / total with uniform
    factors).  An aperture uid missing from *by_uid* is its own
    hydrology, factor 1.  Keys follow first-appearance order.
    """
    if weights is not None and len(weights) != len(apertures):
        raise ValueError(
            f"{PHASE_PROBABILITIES_FIELD}: {len(weights)} values for "
            f"{len(apertures)} apertures"
        )
    weight: dict[int, float] = {}
    count: dict[int, int] = {}
    for k, uid in enumerate(apertures):
        src = _source(int(uid), by_uid)
        w = (
            float(weights[k])
            if weights is not None
            else aperture_probability_factor(by_uid.get(int(uid), {}))
        )
        weight[src] = weight.get(src, 0.0) + w
        count[src] = count.get(src, 0) + 1
    total = sum(weight.values())
    if total <= 0.0:
        return {}, count
    return {h: w / total for h, w in weight.items()}, count


def rebuild_repeated_block(
    probs: Mapping[int, float],
    counts: Mapping[int, int],
    hydrologies: Sequence[int],
    hydrology_weight: Mapping[int, float],
) -> dict[int, float]:
    """Replace the repeated block by the full stochastic set.

    The repeated hydrologies (count > 1) give up their mass *M*; every
    hydrology of *hydrologies* gets ``M x w_h / sum(w)``
    (*hydrology_weight*, uniform when empty or all zero).  The
    hydrologies listed once keep their own probability; one that is also
    in the rebuilt set is one aperture with the summed probability.
    Without a repeated block (or without *hydrologies*) *probs* is
    returned unchanged.
    """
    mass = sum(p for h, p in probs.items() if counts.get(h, 0) > 1)
    if mass <= 0.0 or not hydrologies:
        return dict(probs)
    out = {h: p for h, p in probs.items() if counts.get(h, 0) <= 1}
    weights = {h: float(hydrology_weight.get(h, 0.0)) for h in hydrologies}
    total_w = sum(weights.values())
    if total_w <= 0.0:
        weights = dict.fromkeys(hydrologies, 1.0)
        total_w = float(len(hydrologies))
    for h in hydrologies:
        out[h] = out.get(h, 0.0) + mass * weights[h] / total_w
    return out


def hydrology_weights(
    aperture_array: Sequence[Mapping[str, Any]],
    scenario_array: Sequence[Mapping[str, Any]],
) -> tuple[list[int], dict[int, float]]:
    """The PLP hydrologies of the apertures and their rebuild weights.

    Hydrologies = the distinct ``source_scenario`` of the active
    *aperture_array* entries, first-appearance order.  Weights = the
    ``scenario_array`` ``probability_factor`` when it weighs every one of
    them (> 0), else empty (uniform, see :func:`rebuild_repeated_block`).
    """
    hydrologies = list(
        dict.fromkeys(
            int(a.get("source_scenario", a["uid"]))
            for a in aperture_array
            if a.get("active", True) not in (False, 0)
        )
    )
    scen_w = {
        int(s["uid"]): float(s.get("probability_factor", 0.0) or 0.0)
        for s in scenario_array
    }
    if hydrologies and all(scen_w.get(h, 0.0) > 0.0 for h in hydrologies):
        return hydrologies, {h: scen_w[h] for h in hydrologies}
    return hydrologies, {}


def hydrology_apertures(
    aperture_array: Sequence[Mapping[str, Any]],
) -> dict[int, int]:
    """Source hydrology -> the aperture uid that represents it.

    The first active ``aperture_array`` entry of each ``source_scenario``.
    """
    out: dict[int, int] = {}
    for ap in aperture_array:
        if ap.get("active", True) in (False, 0):
            continue
        out.setdefault(int(ap.get("source_scenario", ap["uid"])), int(ap["uid"]))
    return out


def set_phase_apertures(
    phase: dict[str, Any],
    uids: Sequence[int],
    probability: Mapping[int, float],
    by_uid: Mapping[int, Mapping[str, Any]],
) -> bool:
    """Write ``apertures`` (+ ``aperture_probabilities`` when needed).

    *uids* are distinct, in solve order; *probability* gives each its
    phase probability.  ``aperture_probabilities`` is written only when
    the probabilities differ from gtopt's default weight
    (``probability_factor``, normalised over *uids*); otherwise any stale
    one is removed.  Returns True when the field was written.
    """
    phase["apertures"] = [int(u) for u in uids]
    probs = [float(probability[int(u)]) for u in uids]
    default = [aperture_probability_factor(by_uid.get(int(u), {})) for u in uids]
    total_p, total_d = sum(probs), sum(default)
    same = total_p > 0.0 and all(
        math.isclose(p / total_p, d / total_d, rel_tol=_REL_TOL, abs_tol=_REL_TOL)
        for p, d in zip(probs, default)
    )
    if same or not uids:
        phase.pop(PHASE_PROBABILITIES_FIELD, None)
        return False
    phase[PHASE_PROBABILITIES_FIELD] = probs
    return True

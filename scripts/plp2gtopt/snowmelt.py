# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLP snowmelt (deshielo) stages: stagewise-independent by default.

PLP marks the snowmelt stages with ``FDesh = T`` in ``plpeta.dat``
(``FDepHidEta``, ``leeeta.f``) and keeps every simulation on its own
hydrology there:

* the backward openings of every inflow except the rain-fed ones
  (``plpcnfce.dat`` ``Hid_Indep = T``) are the simulation's own class
  (``plpidape.dat`` repeats it once per aperture): no uncertainty;
* the future cost of an ``FDesh`` stage weighs only the simulation's own
  future-cost column (identity transition, ``plp-fijasimu.f`` /
  ``defprbpd.f``), so the melt class persists through the season.

Both are one model, the snowmelt dependence.  ``snowmelt_apertures``
(no CLI flag of its own) selects how the converter treats it:

``rebuild`` (default)
    stagewise-independent apertures in the snowmelt stages too: no flag
    is written, every aperture re-draws every inflow.  A hydrology that
    the ``plpidap2.dat`` list of an ``FDesh`` stage repeats is the
    repeated block that
    :func:`gtopt_shared.aperture_merge.rebuild_repeated_block` replaces
    by the full set of PLP hydrologies.
``keep``
    PLP / CEN parity, reachable only through ``--legacy-profile cen``:
    ``FDesh`` -> ``Stage.dependent_hydrology``, ``Hid_Indep`` ->
    ``Flow.independent_hydrology`` and
    ``sddp_options.dependent_hydrology_mode = persistent`` (PLP's
    ``FijaVar`` pricing; ``apertures`` stays reachable at run time with
    ``gtopt --set sddp_options.dependent_hydrology_mode=apertures``).

In both modes a hydrology listed several times in a phase is ONE
aperture with the summed probability (``Phase.aperture_probabilities``).

Detection (:func:`detect_deshielo`): a stage is a deshielo stage when
``plpeta.dat`` marks it ``FDesh = T`` or when a simulation of
``plpidape.dat`` lists one hydrology (its own) for every aperture of the
stage.  :func:`report_deshielo` logs ONE warning per run that says what
was found and whether it was CORRECTED (``rebuild``) or KEPT (``keep``,
incorrect, for comparison only), plus one debug line per stage.
"""

from __future__ import annotations

import logging
from collections import Counter
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.aperture_merge import (
    DEFAULT_SNOWMELT_APERTURES,
    SNOWMELT_APERTURE_MODES,
    deshielo_warning,
    format_ranges,
)

__all__ = [
    "DEFAULT_SNOWMELT_APERTURES",
    "SNOWMELT_APERTURE_MODES",
    "DeshieloDetection",
    "detect_deshielo",
    "keeps_plp_snowmelt",
    "report_deshielo",
    "snowmelt_apertures",
    "snowmelt_stages",
]


def snowmelt_apertures(options: Mapping[str, Any] | None) -> str:
    """The snowmelt treatment of *options* (default ``rebuild``)."""
    mode = (options or {}).get("snowmelt_apertures") or DEFAULT_SNOWMELT_APERTURES
    if mode not in SNOWMELT_APERTURE_MODES:
        raise ValueError(
            f"snowmelt apertures {mode!r} not in {SNOWMELT_APERTURE_MODES}"
        )
    return str(mode)


def keeps_plp_snowmelt(options: Mapping[str, Any] | None) -> bool:
    """True under ``keep`` (``--legacy-profile cen``): write PLP's flags."""
    return snowmelt_apertures(options) == "keep"


def snowmelt_stages(stage_items: Sequence[Mapping[str, Any]]) -> set[int]:
    """PLP stage numbers with ``FDesh = T`` (parsed ``plpeta.dat`` rows)."""
    return {int(st["number"]) for st in stage_items if st.get("dependent_hydrology")}


_LOG = logging.getLogger(__name__)


def describe_repeats(indices: Sequence[int]) -> str:
    """``"25x h101 + 2 distinct"`` of one aperture list (``""``: no repeat)."""
    counts = Counter(int(h) for h in indices)
    repeated = [f"{n}x h{h}" for h, n in counts.items() if n > 1]
    if not repeated:
        return ""
    single = sum(1 for n in counts.values() if n == 1)
    text = " + ".join(repeated)
    return f"{text} + {single} distinct" if single else text


@dataclass
class DeshieloDetection:
    """Where the PLP sources hold deshielo, and how it shows.

    ``fdesh``: ``FDesh = T`` stages (``plpeta.dat``).  ``own_hydrology``:
    stage -> (simulations whose ``plpidape.dat`` list is one hydrology,
    simulations listed, apertures per list).  ``idap2_repeats``: stage ->
    repeat of the ``plpidap2.dat`` list (deshielo stages only).
    ``phase_of``: stage -> phase uid.
    """

    fdesh: set[int] = field(default_factory=set)
    own_hydrology: dict[int, tuple[int, int, int]] = field(default_factory=dict)
    idap2_repeats: dict[int, str] = field(default_factory=dict)
    phase_of: dict[int, int] = field(default_factory=dict)

    @property
    def stages(self) -> list[int]:
        """Every deshielo stage, ascending."""
        return sorted(self.fdesh | set(self.own_hydrology))

    def __bool__(self) -> bool:
        return bool(self.fdesh or self.own_hydrology)

    def phases(self) -> list[int]:
        """The phase uids holding a deshielo stage."""
        return sorted({self.phase_of[s] for s in self.stages if s in self.phase_of})

    def evidence(self) -> list[str]:
        """How the deshielo shows in each source file."""
        out: list[str] = []
        if self.fdesh:
            out.append(
                f"plpeta.dat FDesh = T in {len(self.fdesh)} stage(s) "
                f"({format_ranges(sorted(self.fdesh))})"
            )
        if self.own_hydrology:
            first = min(self.own_hydrology)
            sims, total, n_ap = self.own_hydrology[first]
            out.append(
                "plpidape.dat: a simulation lists its own hydrology for all "
                f"the apertures in {len(self.own_hydrology)} stage(s) "
                f"({format_ranges(sorted(self.own_hydrology))}; stage {first}: "
                f"{sims} of {total} simulations, {n_ap}x the same hydrology)"
            )
        if self.idap2_repeats:
            first = min(self.idap2_repeats)
            out.append(
                "plpidap2.dat repeats a hydrology in "
                f"{len(self.idap2_repeats)} of them "
                f"({format_ranges(sorted(self.idap2_repeats))}; stage {first}: "
                f"{self.idap2_repeats[first]})"
            )
        return out


def detect_deshielo(
    stage_items: Sequence[Mapping[str, Any]],
    idape_parser: Any = None,
    idap2_parser: Any = None,
    phase_array: Sequence[Mapping[str, Any]] = (),
) -> DeshieloDetection:
    """Deshielo stages of the PLP sources (see the module docstring)."""
    det = DeshieloDetection(fdesh=snowmelt_stages(stage_items))
    per_stage: dict[int, list[int]] = {}
    sims: dict[int, set[int]] = {}
    for entry in idape_parser.items if idape_parser is not None else []:
        indices = list(entry.get("indices", []))
        stage = int(entry["stage"])
        sims.setdefault(stage, set()).add(int(entry.get("simulation", 0)))
        if len(indices) > 1 and len(set(indices)) == 1:
            per_stage.setdefault(stage, []).append(len(indices))
    for stage, lists in per_stage.items():
        det.own_hydrology[stage] = (len(lists), len(sims[stage]), max(lists))
    desh = set(det.stages)
    for entry in idap2_parser.items if idap2_parser is not None else []:
        stage = int(entry["stage"])
        text = describe_repeats(entry.get("indices", []))
        if stage in desh and text:
            det.idap2_repeats[stage] = text
    for ph in phase_array:
        first = int(ph.get("first_stage", 0))
        for stage_0 in range(first, first + int(ph.get("count_stage", 1))):
            det.phase_of.setdefault(stage_0 + 1, int(ph["uid"]))
    return det


def report_deshielo(
    det: DeshieloDetection,
    mode: str,
    *,
    independent_flows: int = 0,
    log: logging.Logger | None = None,
) -> str | None:
    """Log the one deshielo warning of the run; return its text.

    Silent (``None``) when nothing was detected.  Under ``keep`` the
    *independent_flows* (``Hid_Indep``) are named: they are the only
    inflows the apertures still re-draw.  One debug line per stage.
    """
    logger = log or _LOG
    if not det:
        return None
    phases = det.phases()
    evidence = det.evidence()
    if mode == "keep":
        evidence.append(
            f"the backward apertures re-draw only the {independent_flows} "
            "Hid_Indep inflow(s) there"
        )
    text = deshielo_warning(
        mode,
        stages=det.stages,
        num_phases=len(phases) or len(det.stages),
        evidence=evidence,
    )
    logger.warning("%s", text)
    action = "kept (PLP, incorrect)" if mode == "keep" else "stagewise-independent"
    for stage in det.stages:
        own = det.own_hydrology.get(stage)
        logger.debug(
            "deshielo stage %d (phase %s): FDesh=%s, plpidape own hydrology %s, "
            "plpidap2 %s: %s",
            stage,
            det.phase_of.get(stage, "-"),
            "T" if stage in det.fdesh else "F",
            f"{own[0]}/{own[1]} sims x{own[2]}" if own else "no",
            det.idap2_repeats.get(stage) or "distinct",
            action,
        )
    return text

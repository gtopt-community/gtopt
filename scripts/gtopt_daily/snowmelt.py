# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Snowmelt (deshielo) apertures of the gtopt-daily phases.

The PLP base marks its snowmelt stages with ``FDesh = T``
(``plpeta.dat``).  In those stages PLP
gives every simulation its OWN hydrology for every backward aperture
(``plpidape.dat`` lists it once per aperture): no uncertainty there.
gtopt reproduces that through ``Phase.hydro_dependent`` (with
``sddp_options.dependent_hydrology_mode``, C++ default ``apertures``): the
backward apertures of the flagged stage keep the scene's own inflows
(except ``Flow.independent_hydrology``).

``snowmelt_apertures`` selects the treatment:

``rebuild`` (default)
    stagewise-independent apertures in the snowmelt phases too: no
    ``hydro_dependent`` is written, so every aperture of
    ``Phase.apertures`` (PLP's ``plpidap2.dat`` set, sorted wettest ->
    driest by plp2gtopt) re-draws every inflow.
``keep``
    PLP parity, reachable only through ``--legacy-profile cen``:
    ``hydro_dependent: true`` on the snowmelt phases; repeated apertures
    are merged but not rebuilt.

Both modes merge a hydrology listed several times into one aperture
with the summed probability (``Phase.aperture_probabilities``); the rule
is shared with plp2gtopt (:mod:`gtopt_shared.aperture_merge`).

gtopt-daily re-cuts the calendar, so the flag is re-derived per new
phase: a phase is a snowmelt phase when the base stage that holds its
*last* hour is.  The PCP week (phase 0) is never flagged in either mode:
it has no apertures and every scene solves the same phase 0
(non-anticipativity of the UC week), with the snowmelt inflow fixed.

Source of the base flags, first found wins:

1. ``Phase.hydro_dependent`` already in the base case (a hand-made or
   other-converter base);
2. ``Stage.dependent_hydrology`` in the base case (plp2gtopt
   ``--legacy-profile cen``);
3. ``plpeta.dat`` of the PLP input directory recorded in the base's
   ``plp2gtopt_state.json`` (a default plp2gtopt base: it writes no
   snowmelt flag);
4. none: no phase is a snowmelt phase and the report says so.
"""

from __future__ import annotations

import json
from collections import Counter
from collections.abc import Mapping, Sequence
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
from gtopt_shared.aperture_merge import (
    DEFAULT_SNOWMELT_APERTURES,
    PHASE_PROBABILITIES_FIELD,
    SNOWMELT_APERTURE_MODES,
    hydrology_apertures,
    hydrology_weights,
    merged_probabilities,
    rebuild_repeated_block,
    set_phase_apertures,
)
from gtopt_shared.aperture_order import order_wettest_first
from plp2gtopt.stage_parser import StageParser

from gtopt_daily.base import BaseCase

__all__ = [
    "DEFAULT_SNOWMELT_APERTURES",
    "PHASE_FIELD",
    "SNOWMELT_APERTURE_MODES",
    "aperture_composition",
    "base_plp_directory",
    "base_stage_dependence",
    "describe_composition",
    "flag_daily_phases",
    "plan_apertures",
    "stage_inflow",
]

#: The Phase field written in ``keep`` mode (also read from the base).
PHASE_FIELD = "hydro_dependent"

_STATE_FILE = "plp2gtopt_state.json"
_STAGE_FIELD = "dependent_hydrology"


def _from_base_phases(sim: dict[str, Any]) -> list[bool] | None:
    phases = sim.get("phase_array", [])
    if not any(PHASE_FIELD in ph for ph in phases):
        return None
    n_st = len(sim["stage_array"])
    dep = [False] * n_st
    for ph in phases:
        if not ph.get(PHASE_FIELD):
            continue
        first = int(ph.get("first_stage", 0))
        count = int(ph.get("count_stage", n_st - first))
        # the flag governs the transition out of the phase: its last stage
        last = min(first + count, n_st) - 1
        if last >= 0:
            dep[last] = True
    return dep


def _from_base_stages(sim: dict[str, Any]) -> list[bool] | None:
    stages = sim["stage_array"]
    if not any(_STAGE_FIELD in st for st in stages):
        return None
    return [bool(st.get(_STAGE_FIELD)) for st in stages]


def base_plp_directory(base: BaseCase) -> Path | None:
    """PLP input directory the base was converted from (its state file)."""
    state = base.directory / _STATE_FILE
    if not state.is_file():
        return None
    data = json.loads(state.read_text(encoding="utf-8"))
    raw = (data.get("args") or {}).get("input_dir")
    return Path(raw) if raw else None


def base_stage_dependence(
    base: BaseCase, plp_input_dir: Path | None = None
) -> tuple[list[bool], str]:
    """Per base stage (stage-array order) ``FDesh`` flag and its source."""
    sim = base.simulation
    dep = _from_base_phases(sim)
    if dep is not None:
        return dep, "base Phase.hydro_dependent"
    dep = _from_base_stages(sim)
    if dep is not None:
        return dep, "base Stage.dependent_hydrology"
    in_dir = plp_input_dir or base_plp_directory(base)
    eta = in_dir / "plpeta.dat" if in_dir else None
    if eta is None or not eta.is_file():
        return [False] * len(sim["stage_array"]), "none (no plpeta.dat found)"
    parser = StageParser(str(eta))
    parser.parse()
    by_number = {int(s["number"]): bool(s["hydro_dependent"]) for s in parser.stages}
    return [by_number.get(int(st["uid"]), False) for st in sim["stage_array"]], str(eta)


def flag_daily_phases(
    phases: list[dict[str, Any]],
    last_hour_base_stage: Sequence[int],
    base_dependence: Sequence[bool],
    mode: str,
) -> list[int]:
    """Return the snowmelt phases (index >= 1) closed by an FDesh stage.

    ``last_hour_base_stage[p]`` is the base stage index of phase *p*'s
    last hour.  Writes ``hydro_dependent: true`` only in ``keep`` mode;
    the aperture lists are never touched.  Returns the snowmelt phase
    uids in either mode.
    """
    if mode not in SNOWMELT_APERTURE_MODES:
        raise ValueError(
            f"snowmelt apertures {mode!r} not in {SNOWMELT_APERTURE_MODES}"
        )
    flagged: list[int] = []
    for p_idx, ph in enumerate(phases):
        if p_idx == 0:
            continue
        if not base_dependence[int(last_hour_base_stage[p_idx])]:
            continue
        flagged.append(int(ph["uid"]))
        if mode == "keep":
            ph[PHASE_FIELD] = True
    return flagged


def aperture_composition(
    apertures: Sequence[int], source_of: Mapping[int, int]
) -> dict[int, int]:
    """Source hydrology (scenario uid) -> number of entries, list order.

    An aperture uid missing from *source_of* counts as its own source.
    """
    counts: Counter[int] = Counter()
    for uid in apertures:
        counts[int(source_of.get(int(uid), int(uid)))] += 1
    return dict(counts)


def describe_composition(comp: Mapping[int, int]) -> str:
    """``"25x h101 + 2 distinct"``, ``"33 distinct"`` or ``"none"``."""
    if not comp:
        return "none"
    repeated = [f"{n}x h{h}" for h, n in comp.items() if n > 1]
    single = sum(1 for n in comp.values() if n == 1)
    if not repeated:
        return f"{single} distinct"
    text = " + ".join(repeated)
    return f"{text} + {single} distinct" if single else text


# ---------------------------------------------------------------------------
# Merging repeated apertures, rebuilding the snowmelt block
# ---------------------------------------------------------------------------
#
# The rule (merge everywhere, rebuild the snowmelt block) is shared with
# plp2gtopt: gtopt_shared.aperture_merge.  A rewritten phase lists one
# aperture per hydrology (the first aperture_array entry of that
# source_scenario) and carries its probabilities in
# Phase.aperture_probabilities.


def stage_inflow(
    case_dir: Path, simulation: Mapping[str, Any], aperture_directory: str | None
) -> dict[tuple[int, int], float]:
    """Inflow volume [m3/s x h] per (scenario uid, stage uid).

    Sum of ``value x block duration`` over every ``Flow/*.parquet`` of the
    case: the forward files (``scenario`` column) and the aperture
    directory's (``uid`` column = scenario when there is no ``scenario``).
    """
    dur = {
        int(b["uid"]): float(b.get("duration", 1.0)) for b in simulation["block_array"]
    }
    roots = [case_dir / "Flow"]
    if aperture_directory:
        roots.append(case_dir / aperture_directory / "Flow")
    out: dict[tuple[int, int], float] = {}
    for root in roots:
        for path in sorted(root.glob("*.parquet")) if root.is_dir() else []:
            table = pq.read_table(path)
            names = table.column_names
            scen_col = "scenario" if "scenario" in names else "uid"
            if not {"stage", "block", "value", scen_col} <= set(names):
                continue
            cols = {
                k: table.column(k).to_pylist()
                for k in (scen_col, "stage", "block", "value")
            }
            for sc, st, bl, val in zip(
                cols[scen_col], cols["stage"], cols["block"], cols["value"]
            ):
                if val is None:
                    continue
                key = (int(sc), int(st))
                out[key] = out.get(key, 0.0) + float(val) * dur.get(int(bl), 1.0)
    return out


def plan_apertures(
    simulation: dict[str, Any],
    snow_phases: Sequence[int],
    mode: str,
    inflow: Any,
) -> list[dict[str, Any]]:
    """Merge repeated apertures; rebuild the snowmelt block (``rebuild``).

    Every phase whose list repeats a source hydrology is rewritten: one
    aperture per hydrology with the summed probability (both modes).  In
    ``rebuild`` mode a snowmelt phase's repeated block becomes the full
    set of PLP hydrologies (the distinct ``source_scenario`` of
    ``aperture_array``) sharing the block's mass by the base scenario
    weights (uniform when the scenario_array does not weigh them all).
    The rewritten list is ordered wettest -> driest by the phase's
    inflow (*inflow*: a callable returning the
    :func:`stage_inflow` map, read only when a phase is rewritten).
    Returns one row per rewritten phase (before / after probabilities).
    """
    if mode not in SNOWMELT_APERTURE_MODES:
        raise ValueError(
            f"snowmelt apertures {mode!r} not in {SNOWMELT_APERTURE_MODES}"
        )
    array = simulation.get("aperture_array", [])
    by_uid = {int(a["uid"]): a for a in array}
    hydrologies, hyd_w = hydrology_weights(array, simulation.get("scenario_array", []))
    weighted = bool(hyd_w)
    representative = hydrology_apertures(array)
    stage_uids = [int(st["uid"]) for st in simulation["stage_array"]]
    snow = set(int(u) for u in snow_phases)
    flows: dict[tuple[int, int], float] | None = None
    rows: list[dict[str, Any]] = []
    for ph in simulation["phase_array"]:
        aps = [int(a) for a in ph.get("apertures", [])]
        probs, counts = merged_probabilities(
            aps, by_uid, ph.get(PHASE_PROBABILITIES_FIELD) or None
        )
        if all(n <= 1 for n in counts.values()):
            continue
        uid = int(ph["uid"])
        rebuilt = mode == "rebuild" and uid in snow
        after = (
            rebuild_repeated_block(probs, counts, hydrologies, hyd_w)
            if rebuilt
            else dict(probs)
        )
        if flows is None:
            flows = inflow()
        first = int(ph.get("first_stage", 0))
        count = int(ph.get("count_stage", len(stage_uids) - first))
        ph_stages = stage_uids[first : first + count]
        wet = {h: sum(flows.get((h, s), 0.0) for s in ph_stages) for h in after}
        order = order_wettest_first(after, wet)
        uids = [representative.get(h, h) for h in order]
        set_phase_apertures(
            ph, uids, {u: after[h] for u, h in zip(uids, order)}, by_uid
        )
        rows.append(
            {
                "phase": uid,
                "name": ph.get("name"),
                "snowmelt": uid in snow,
                "rebuilt": rebuilt,
                "before": describe_composition(counts),
                "before_probability": {str(h): probs[h] for h in counts},
                "after_probability": {str(h): after[h] for h in order},
                "weights": (
                    ("scenario_array" if weighted else "uniform")
                    if rebuilt
                    else "merged"
                ),
            }
        )
    return rows

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the consistent daily ST/MT gtopt case (``gtopt-daily build``).

Inputs:

* the **base** = a ``plp2gtopt`` output directory of the PLP run in force
  on day D (topology, hydro, agreements, costs, hydrologies, apertures,
  boundary FCF);
* optionally the **PCP week** = a ``plexos2gtopt --horizon-mode hourly
  --horizon-days 7`` output directory of day D (unit commitment, hourly
  availability and load, day-D states), see :mod:`gtopt_daily.pcp_overlay`.

Output: one case directory whose stages follow
:mod:`gtopt_daily.calendar`, every base schedule resampled
(:mod:`gtopt_daily.resample`), the PCP overlay applied to phase 0, and a
two-step cascade (design doc sections 4.2 / 4.3):

* step 1, the LP levels, every phase LP (``continuous_phases = "all"``) —
  converge the water values: plp2gtopt's standard cascade (``warmup``,
  ``uninodal``, ``transport``, ``full_network``; ``--sddp-levels plp``,
  the default) or one ``L0_lp`` level (``--sddp-levels single``);
* step 2, ``L1_week1_mip``: only phase 0 integer
  (``continuous_phases = "1:"``), inheriting every cut — the UC week as a
  MIP with the LP tail spliced through the cuts.

``daily_build_report.json`` lists the layout, the name-map coverage, every
unmatched element and every parameter conflict with the rule applied.
"""

from __future__ import annotations

import copy
import json
import logging
import shutil
from dataclasses import dataclass, field
from datetime import date, timedelta
from pathlib import Path
from collections.abc import Sequence
from typing import Any

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_daily.base import BaseCase, find_case_json, load_base
from gtopt_daily.calendar import Layout, LayoutOptions, build_layout
from gtopt_daily.emissions import add_emissions, unit_fuels
from gtopt_daily.names import load_aliases
from gtopt_daily.pcp_base import (
    BASE_MODES,
    PcpBaseInputs,
    apply_pcp_base,
    default_hydro_map_path,
    load_hydro_elements,
    load_hydro_map,
    make_grid,
    merge_model_options,
    stash_base_files,
)
from gtopt_daily.pcp_overlay import (
    OverlayOptions,
    OverlayReport,
    apply_overlay,
    overlay_initial_states,
)
from gtopt_daily.pmin_check import (
    DEFAULT_BATTERY_STANDING_LOSS,
    reconcile_battery_close,
    reconcile_initial_states,
    reconcile_pmin,
)
from gtopt_daily.uc_grid import (
    apply_uc_grid,
    cells_per_day,
    mixed_fixed_cells,
    parse_uc_grid,
)
from gtopt_daily.snowmelt import (
    DEFAULT_SNOWMELT_APERTURES,
    PHASE_FIELD,
    aperture_composition,
    base_stage_dependence,
    describe_composition,
    flag_daily_phases,
    plan_apertures,
    stage_inflow,
)
from gtopt_daily.resample import (
    Resampler,
    make_resampler,
    resample_file,
    resample_inline_system,
)
from gtopt_shared.aperture_merge import (
    PHASE_PROBABILITIES_FIELD,
    deshielo_warning,
    format_ranges,
)
from gtopt_shared.cli_flags import apply_spill_om_cost
from gtopt_shared.json_input import load_json
from gtopt_shared.scene_exchange import apply_exchange_groups

_LOG = logging.getLogger("gtopt_daily.builder")

#: Classes whose resampled PLP files ``--base pcp`` rebuilds.
PCP_FILE_CLASSES = ("Generator", "Line", "Battery", "Demand", "Commitment")

_MONTHS = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)

#: Files of a converter output dir that are not case inputs.
_SKIP_NAMES = frozenset({"README.md", "logs"})

METHODS = ("cascade", "sddp")
#: LP levels of the cascade ahead of the MIP level: ``plp`` = plp2gtopt's
#: default cascade (warmup 1 aperture -> uninodal 4 -> transport 8 ->
#: full_network all), ``single`` = one ``L0_lp`` level (the old layout).
SDDP_LEVELS = ("plp", "single")
#: Name of the MIP (PCP week) level.
MIP_LEVEL = "L1_week1_mip"


@dataclass
class BuildOptions:
    """Everything ``gtopt-daily build`` can tune."""

    layout: LayoutOptions = field(default_factory=LayoutOptions)
    overlay: OverlayOptions = field(default_factory=OverlayOptions)
    method: str = "cascade"
    #: Fixed iteration caps of the LP level (L0, or the plain SDDP) and the
    #: MIP level (L1).  None (default): no cap is written and the base's
    #: ``sddp_options.max_iterations`` is dropped, so every level stops on
    #: gtopt's convergence criteria (``convergence_mode``) with gtopt's own
    #: ``max_iterations`` default as the safety cap.  An int restores the
    #: fixed-count behaviour (the old defaults were 30 and 3).
    lp_iterations: int | None = None
    mip_iterations: int | None = None
    #: LP levels ahead of the MIP level (:data:`SDDP_LEVELS`).
    sddp_levels: str = "plp"
    name: str | None = None
    aliases_file: Path | None = None
    force: bool = False
    #: Electrical base of every phase: ``plp`` (default: the PLP network and
    #: fleet, the PCP overlaid on phase 0) or ``pcp`` (the PCP network and
    #: fleet in every phase, the PLP hydro model / calendar / scenarios;
    #: see :mod:`gtopt_daily.pcp_base`).
    base: str = "plp"
    #: PCP unit -> plant map (``plexos_hydro_map.csv``) for ``base = pcp``;
    #: None = the packaged table when present, else the ``_U<n>`` rule.
    hydro_map_file: Path | None = None
    #: ``--base pcp``: keep the PCP hydro units (``units``) or absorb them
    #: into the PLP turbine generator (``absorb``)
    hydro_units: str = "units"
    #: Commitment grid of the PCP week (``gtopt_daily.uc_grid``), e.g.
    #: ``"1h:2d,2h:1d,4h:rest"``; None = one commitment per (hourly) block.
    uc_grid: str | None = None
    #: Emission accounting from the PCP fuels (gtopt_daily.emissions).
    emissions: bool = True
    #: Carbon price [USD/tCO2e] on the global_ghg zone; None = accounting only.
    emission_price: float | None = None
    #: Batteries holding energy but unable to charge in a daily-closed stage
    #: make ``efin == eini`` infeasible with the standing loss.  False
    #: (default): only reported (``battery_close_conflicts``); True: zero
    #: ``annual_standing_loss`` in those stages (changes the physics, an
    #: explicit stop-gap until gtopt can relax the close per stage).
    battery_no_loss_unchargeable: bool = False
    #: Storage cycle close of the batteries on the phase-0 (PCP week)
    #: stages, ``Battery.cycle_close``: ``"week"`` (default) =
    #: one cyclic week: ``none`` on days 1..6 (SoC carried day to day) and
    #: ``le`` on day 7 (efin_week <= eini_week); ``"none"`` / ``"le"`` on
    #: every PCP stage; ``"equal"`` / None = gtopt's daily close.
    phase0_cycle_close: str | None = "week"
    #: Social prices of emissions (gtopt_shared.social_costs):
    #: carbon schedule off / constant (emission_price, default 35) / psc-cl
    #: (Chilean social price of each stage's year), CH4/N2O pricing, and
    #: per-commune green-tax prices of MP/NOx/SO2.  All off by default.
    carbon_price_schedule: str = "off"
    pollutant_prices: str = "gwp100"
    local_pollutants: str = "off"
    commune_map: Path | None = None
    social_costs_file: Path | None = None
    #: Calendar year of the first stage for the per-year prices (default:
    #: the year of the programme day).
    price_start_year: int | None = None
    #: Snowmelt (PLP FDesh) phases (gtopt_daily.snowmelt): ``rebuild``
    #: = stagewise-independent apertures (no Phase.hydro_dependent);
    #: ``keep`` = PLP parity, Phase.hydro_dependent (``--legacy-profile
    #: cen`` only).
    snowmelt_apertures: str = DEFAULT_SNOWMELT_APERTURES
    #: ``--legacy-profile`` in effect (recorded in the report).
    legacy_profile: str | None = None
    #: ``model_options.spill_om_cost`` [USD/hm3] (``--spill-om-cost``):
    #: None keeps the base case's value, else the converter default 0.1;
    #: a number (0 = off) replaces it.
    spill_om_cost: float | None = None

    def social_costs_on(self) -> bool:
        """True when a social price is asked for."""
        return self.carbon_price_schedule != "off" or self.local_pollutants != "off"


def _phase_apertures(base: BaseCase) -> list[dict[str, Any]]:
    """Aperture fields of the base phase of every base stage.

    ``apertures`` and, when the base has it, the parallel
    ``aperture_probabilities`` (plp2gtopt writes it for merged repeats).
    """
    sim = base.simulation
    n_st = len(sim["stage_array"])
    out: list[dict[str, Any]] = [{"apertures": []} for _ in range(n_st)]
    for ph in sim.get("phase_array", []):
        first = int(ph.get("first_stage", 0))
        count = int(ph.get("count_stage", n_st - first))
        fields: dict[str, Any] = {
            "apertures": [int(a) for a in ph.get("apertures", [])]
        }
        if ph.get(PHASE_PROBABILITIES_FIELD):
            fields[PHASE_PROBABILITIES_FIELD] = [
                float(w) for w in ph[PHASE_PROBABILITIES_FIELD]
            ]
        for s in range(first, min(first + count, n_st)):
            out[s] = fields
    return out


#: Per-stage storage cycle close field.
CYCLE_CLOSE_FIELD = "cycle_close"
#: Values accepted for :attr:`BuildOptions.phase0_cycle_close`.
CYCLE_CLOSE_MODES = ("week", "none", "le", "equal")


def set_phase0_cycle_close(
    system: dict[str, Any], n_phase0_stages: int, mode: str | None
) -> int:
    """``Battery.cycle_close`` on the PCP-week stages.

    Batteries are cyclic (no state into the PLP phases).  ``week``: one
    cycle over the week, ``["none"] * (n - 1) + ["le"]``; other modes: the
    same value on the *n* stages.  One entry per active stage in simulation
    order; the missing trailing entries keep gtopt's default (``equal``,
    the daily close of the PLP phases).  Only batteries on the daily-cycle
    path (no state variable) take the field.  Returns the number written.
    """
    if mode is None or mode == "equal" or n_phase0_stages <= 0:
        return 0
    if mode not in CYCLE_CLOSE_MODES:
        raise ValueError(f"cycle close {mode!r} not in {CYCLE_CLOSE_MODES}")
    n = 0
    for bat in system.get("battery_array", []):
        if bat.get("daily_cycle") is False or bat.get("use_state_variable"):
            continue
        if mode == "week":
            bat[CYCLE_CLOSE_FIELD] = ["none"] * (n_phase0_stages - 1) + ["le"]
        else:
            bat[CYCLE_CLOSE_FIELD] = [mode] * n_phase0_stages
        n += 1
    return n


def make_simulation(
    base: BaseCase,
    layout: Layout,
    snowmelt_apertures: str = DEFAULT_SNOWMELT_APERTURES,
    base_dependence: list[bool] | None = None,
) -> dict[str, Any]:
    """The ``simulation`` section of the new case.

    ``base_dependence`` (per base stage, :func:`base_stage_dependence`)
    marks the snowmelt phases (``hydro_dependent`` written only in
    ``keep`` mode); their uids are returned in ``out["_snowmelt_phases"]``
    (popped by the caller).  ``Phase.apertures`` (and
    ``aperture_probabilities``) is the base list, copied verbatim in both
    modes.
    """
    sim = base.simulation
    blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    base_stages = sim["stage_array"]
    for s_idx, st in enumerate(layout.stages):
        first = len(blocks)
        for b in st.blocks:
            blocks.append({"uid": len(blocks) + 1, "duration": float(len(b))})
        src = base_stages[int(base.hour_stage[st.last_hour])]
        stage: dict[str, Any] = {
            "uid": s_idx + 1,
            "name": f"{st.kind}_{st.start:%Y%m%d}",
            "first_block": first,
            "count_block": len(st.blocks),
            "active": 1,
            "discount_factor": float(src.get("discount_factor", 1.0)),
            "month": _MONTHS[st.start.month - 1],
        }
        if st.chronological:
            stage["chronological"] = True
        stages.append(stage)
    ap_of_stage = _phase_apertures(base)
    phases = []
    for p_idx, (first, count) in enumerate(layout.phases):
        st = layout.stages[first]
        first_hour = min(st.blocks[0])
        aps: dict[str, Any] = (
            {"apertures": []}
            if p_idx == 0
            else ap_of_stage[int(base.hour_stage[first_hour])]
        )
        phases.append(
            {
                "uid": p_idx + 1,
                "name": f"{st.kind}_{st.start:%Y%m%d}",
                "first_stage": first,
                "count_stage": count,
                **{k: list(v) for k, v in aps.items()},
            }
        )
    last_stage = []
    for first, count in layout.phases:
        st = layout.stages[first + count - 1]
        last_stage.append(int(base.hour_stage[st.last_hour]))
    snow = flag_daily_phases(
        phases,
        last_stage,
        base_dependence or [False] * len(base_stages),
        snowmelt_apertures,
    )
    out: dict[str, Any] = {}
    for k in ("annual_discount_rate",):
        if k in sim:
            out[k] = sim[k]
    out["block_array"] = blocks
    out["stage_array"] = stages
    out["phase_array"] = phases
    out["_snowmelt_phases"] = snow
    out["block_hour_map"] = "BlockHourMap/block_hour_map"
    for k in ("scenario_array", "scene_array", "aperture_array"):
        if k in sim:
            out[k] = copy.deepcopy(sim[k])
    return out


def snowmelt_report(
    simulation: dict[str, Any],
    snow_phases: list[int],
    source: str,
    opts: BuildOptions,
    case_options: dict[str, Any],
    notes: list[str],
    *,
    fdesh_stages: Sequence[int] = (),
    merged: Sequence[dict[str, Any]] = (),
) -> dict[str, Any]:
    """Report of the snowmelt treatment; appends the notes / warnings.

    Lists, per phase, the composition of ``Phase.apertures`` by source
    hydrology (``"33 distinct"``), after :func:`plan_apertures` merged
    the repeated ones.  A detected deshielo (*fdesh_stages*: base stage
    uids with ``FDesh = T``) gets ONE warning (logger + notes): what was
    found (*merged*: the :func:`plan_apertures` rows, i.e. the repeated
    hydrology of each phase) and whether it was CORRECTED (``rebuild``)
    or KEPT (``keep``, incorrect, comparison only); one debug line per
    snowmelt phase.
    """
    mode = opts.snowmelt_apertures
    action = "kept (PLP, incorrect)" if mode == "keep" else "stagewise-independent"
    before = {int(r["phase"]): str(r["before"]) for r in merged}
    source_of = {
        int(a["uid"]): int(a.get("source_scenario", a["uid"]))
        for a in simulation.get("aperture_array", [])
    }
    snow = set(snow_phases)
    rows: list[dict[str, Any]] = []
    for ph in simulation["phase_array"]:
        comp = aperture_composition(ph.get("apertures", []), source_of)
        if not comp:
            continue
        uid = int(ph["uid"])
        row = {
            "phase": uid,
            "name": ph.get("name"),
            "snowmelt": uid in snow,
            "hydro_dependent": bool(ph.get(PHASE_FIELD)),
            "listed": sum(comp.values()),
            "distinct": len(comp),
            "composition": describe_composition(comp),
            "repeated": {str(h): n for h, n in comp.items() if n > 1},
        }
        rows.append(row)
        if uid in snow:
            _LOG.debug(
                "deshielo phase %d %s: base apertures %s, now %s%s: %s",
                uid,
                row["name"],
                before.get(uid, row["composition"]),
                row["composition"],
                " (hydro_dependent)" if row["hydro_dependent"] else "",
                action,
            )
        elif row["repeated"]:
            _LOG.debug(
                "phase %d %s: apertures %s", uid, row["name"], row["composition"]
            )
    sddp = case_options.get("sddp_options", {})
    dh_mode = sddp.get("dependent_hydrology_mode")
    out: dict[str, Any] = {
        "apertures": mode,
        "legacy_profile": opts.legacy_profile,
        "source": source,
        "snowmelt_phases": snow_phases,
        "phases_hydro_dependent": [r["phase"] for r in rows if r["hydro_dependent"]],
        "dependent_hydrology_mode": dh_mode,
        "phases": rows,
    }
    if source.startswith("none"):
        notes.append(
            "WARNING: snowmelt: the base has no FDesh data (no "
            "Phase.hydro_dependent / Stage.dependent_hydrology / plpeta.dat): "
            "no phase is treated as a snowmelt phase"
        )
    elif fdesh_stages or snow_phases:
        text = deshielo_warning(
            mode,
            stages=fdesh_stages,
            num_phases=len(snow_phases),
            evidence=_deshielo_evidence(fdesh_stages, source, snow, merged),
            legacy_option=f"--legacy-profile {opts.legacy_profile or 'cen'}",
        )
        _LOG.warning("%s", text)
        notes.append(f"WARNING: snowmelt: {text}")
        out["deshielo_warning"] = text
        if mode == "keep" and dh_mode == "off":
            notes.append(
                "WARNING: snowmelt: sddp_options.dependent_hydrology_mode = off "
                "in the base: gtopt ignores Phase.hydro_dependent, so the "
                "legacy snowmelt apertures have no effect"
            )
    return out


def _deshielo_evidence(
    fdesh_stages: Sequence[int],
    source: str,
    snow: set[int],
    merged: Sequence[dict[str, Any]],
) -> list[str]:
    """How the deshielo shows: the FDesh stages, the repeated apertures."""
    out: list[str] = []
    if fdesh_stages:
        out.append(
            f"FDesh = T in {len(set(fdesh_stages))} base stage(s) "
            f"({format_ranges(fdesh_stages)}; from {source})"
        )
    rep = [r for r in merged if int(r["phase"]) in snow]
    if rep:
        first = rep[0]
        out.append(
            f"the base apertures repeat a hydrology in {len(rep)} snowmelt "
            f"phase(s) ({format_ranges([int(r['phase']) for r in rep])}; "
            f"phase {first['phase']}: {first['before']})"
        )
    return out


def write_block_hour_map(layout: Layout, path: Path) -> None:
    """``year, month, day, hour (1..24, hour ending), block`` of the layout."""
    rows: dict[str, list[int]] = {
        k: [] for k in ("year", "month", "day", "hour", "block")
    }
    uid = 0
    for st in layout.stages:
        for b in st.blocks:
            uid += 1
            for h in b:
                t = layout.origin + timedelta(hours=h)
                rows["year"].append(t.year)
                rows["month"].append(t.month)
                rows["day"].append(t.day)
                rows["hour"].append(t.hour + 1)
                rows["block"].append(uid)
    order = np.argsort(
        np.array(rows["year"]) * 10**6
        + np.array(rows["month"]) * 10**4
        + np.array(rows["day"]) * 100
        + np.array(rows["hour"]),
        kind="stable",
    )
    table = pa.table(
        {k: pa.array(np.array(v, dtype=np.int32)[order]) for k, v in rows.items()}
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(table, path, compression="zstd")


def _lp_levels(opts: BuildOptions, mo: dict[str, Any], sddp: dict[str, Any]) -> list:
    """The LP levels ahead of the MIP level, every phase relaxed."""
    if opts.sddp_levels not in SDDP_LEVELS:
        raise ValueError(f"sddp levels {opts.sddp_levels!r} not in {SDDP_LEVELS}")
    if opts.sddp_levels == "single":
        levels: list[dict[str, Any]] = [{"uid": 1, "name": "L0_lp"}]
    else:
        # pylint: disable-next=import-outside-toplevel
        from plp2gtopt.gtopt_writer import default_cascade_options

        levels = default_cascade_options(copy.deepcopy(mo), copy.deepcopy(sddp))[
            "level_array"
        ]
    for lvl in levels:
        lvl.setdefault("model_options", {})["continuous_phases"] = "all"
        lso = lvl.setdefault("sddp_options", {})
        lso.pop("max_iterations", None)
        if opts.lp_iterations is not None:
            lso["max_iterations"] = opts.lp_iterations
        if not lso:
            lvl.pop("sddp_options")
    return levels


def make_options(base: BaseCase, opts: BuildOptions, out_name: str) -> dict[str, Any]:
    """``options`` of the new case: base options + the LP levels + the MIP level.

    The LP levels are plp2gtopt's default cascade (``sddp_levels =
    "plp"``) or one ``L0_lp`` level (``"single"``), every phase relaxed;
    the MIP level ``L1_week1_mip`` keeps phase 0 integer.  Iteration caps
    are written only when asked for (``lp_iterations`` on every LP level,
    ``mip_iterations``); by default each level stops on gtopt's
    convergence criteria.  The base's global ``max_iterations`` (the PLP
    ``PDMaxIte``) is always dropped, so it never caps a level.
    """
    o = copy.deepcopy(base.data.get("options", {}))
    o["input_directory"] = "."
    o["output_directory"] = "results"
    mo = o.setdefault("model_options", {})
    if opts.spill_om_cost is not None:
        mo.pop("spill_om_cost", None)
    # Explicit --spill-om-cost > the base's value > the converter default.
    apply_spill_om_cost(mo, opts.spill_om_cost)
    o.get("sddp_options", {}).pop("max_iterations", None)
    if opts.method == "sddp":
        o["method"] = "sddp"
        mo["continuous_phases"] = "1:"
        if opts.lp_iterations is not None:
            o.setdefault("sddp_options", {})["max_iterations"] = opts.lp_iterations
        return o
    o["method"] = "cascade"
    mo.pop("continuous_phases", None)
    levels = _lp_levels(opts, mo, o.get("sddp_options", {}))
    l1_sddp: dict[str, Any] = {"min_iterations": 1}
    if opts.mip_iterations is not None:
        l1_sddp["max_iterations"] = opts.mip_iterations
    l1: dict[str, Any] = {
        "uid": len(levels) + 1,
        "name": MIP_LEVEL,
        "model_options": {"continuous_phases": "1:"},
        "transition": {
            "inherit_optimality_cuts": -1,
            "inherit_cuts_missing_key": "skip_cut",
        },
        "sddp_options": l1_sddp,
    }
    o["cascade_options"] = {"level_array": [*levels, l1]}
    _LOG.debug("options for %s: %s", out_name, o)
    return o


def _iterations_note(opts: BuildOptions) -> str:
    """Report line: how each level stops (fixed caps or convergence)."""

    def cap(n: int | None) -> str:
        return "gtopt convergence criteria" if n is None else f"fixed {n} iterations"

    if opts.method == "sddp":
        return f"iterations: sddp stops on {cap(opts.lp_iterations)}"
    lp = (
        "L0_lp"
        if opts.sddp_levels == "single"
        else "the plp2gtopt LP levels (warmup, uninodal, transport, full_network)"
    )
    return (
        f"iterations: {lp} stop on {cap(opts.lp_iterations)}, "
        f"{MIP_LEVEL} on {cap(opts.mip_iterations)} "
        "(base sddp_options.max_iterations dropped)"
    )


def _copy_aux(base: BaseCase, out_dir: Path) -> list[str]:
    """Copy non-parquet inputs (cut files, solver params, PAMPL) verbatim."""
    copied = []
    src_root = base.input_directory
    for p in sorted(src_root.rglob("*")):
        rel = p.relative_to(src_root)
        if p.is_dir() or rel.parts[0] in _SKIP_NAMES or p.suffix == ".parquet":
            continue
        if p.resolve() == base.json_path.resolve() or p.name.endswith("_state.json"):
            continue
        dst = out_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p, dst)
        copied.append(str(rel))
    return copied


def _resample_all(base: BaseCase, rs: Resampler, out_dir: Path) -> dict[str, int]:
    weights = {
        int(s["uid"]): float(s.get("probability_factor", 1.0))
        for s in base.simulation.get("scenario_array", [])
    }
    bhm = base.simulation.get("block_hour_map")
    bhm_dir = Path(str(bhm)).parts[0] if isinstance(bhm, str) else None
    rows = {}
    src_root = base.input_directory
    for p in sorted(src_root.rglob("*.parquet")):
        rel = p.relative_to(src_root)
        if bhm_dir and rel.parts[0] == bhm_dir:
            continue
        rows[str(rel)] = resample_file(p, out_dir / rel, rs, weights)
    return rows


def layout_summary(layout: Layout) -> list[dict[str, Any]]:
    """One row per phase for the report."""
    out = []
    for p_idx, (first, count) in enumerate(layout.phases):
        a, b = layout.stages[first], layout.stages[first + count - 1]
        out.append(
            {
                "phase": p_idx,
                "kind": a.kind,
                "start": a.start.isoformat(),
                "end": b.end.isoformat(),
                "stages": count,
                "blocks": sum(
                    len(s.blocks) for s in layout.stages[first : first + count]
                ),
                "chronological": a.chronological,
            }
        )
    return out


def _apply_social_costs(
    case: dict[str, Any],
    day: date,
    opts: BuildOptions,
    fuels_of_units: dict[str, tuple[dict[str, Any], float]],
) -> dict[str, Any]:
    """Social prices of the emissions (gtopt_shared.social_costs); report."""
    # pylint: disable=import-outside-toplevel
    from gtopt_shared.social_costs import (
        apply_social_costs,
        load_commune_map,
        load_social_cost_data,
    )

    if not case["system"].get("emission_source_array"):
        raise ValueError(
            "social prices need the emission accounting: give --pcp-case and "
            "drop --no-emissions"
        )
    if opts.local_pollutants != "off" and opts.commune_map is None:
        raise ValueError("--local-pollutants green-tax needs --commune-map")
    rep = apply_social_costs(
        case,
        carbon_price_schedule=opts.carbon_price_schedule,
        carbon_price=opts.emission_price,
        pollutant_prices=opts.pollutant_prices,
        local_pollutants=opts.local_pollutants,
        start_year=opts.price_start_year or day.year,
        commune_map=load_commune_map(opts.commune_map) if opts.commune_map else None,
        data=(
            load_social_cost_data(opts.social_costs_file)
            if opts.social_costs_file
            else None
        ),
        unit_fuels=fuels_of_units,
    )
    return rep.to_dict()


def _apply_pcp_base(  # noqa: PLR0913
    pcp: dict[str, Any],
    pcp_dir: Path,
    system: dict[str, Any],
    out_dir: Path,
    layout: Any,
    n0: int,
    opts: BuildOptions,
) -> dict[str, Any]:
    """``--base pcp``: the PCP electrical system on every phase."""
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    stash_base_files(out_dir, PCP_FILE_CLASSES)
    aliases = load_aliases(opts.aliases_file)
    hmap_path = opts.hydro_map_file or default_hydro_map_path()
    rep = apply_pcp_base(
        PcpBaseInputs(
            pcp=pcp,
            pcp_dir=pcp_dir,
            system=system,
            out_dir=out_dir,
            grid=make_grid(layout, n0),
            aliases=aliases,
            hydro_map=load_hydro_map(hmap_path),
            hydro_elements=load_hydro_elements(hmap_path),
            hydro_units=opts.hydro_units,
        )
    )
    rep.lists["hydro_map"] = str(hmap_path) if hmap_path else None
    ov = OverlayReport()
    if opts.overlay.initial_states:
        overlay_initial_states(
            pcp,
            system,
            aliases,
            ov,
            opts.overlay.volume_frame,
            opts.overlay.volume_offsets,
        )
    out = rep.to_json()
    out["initial_states"] = ov.to_json()
    return out


def build_case(
    base_dir: Path,
    out_dir: Path,
    day: date,
    pcp_dir: Path | None = None,
    options: BuildOptions | None = None,
) -> dict[str, Any]:
    """Build the case; return the report (also written to the output dir)."""
    opts = options or BuildOptions()
    if opts.method not in METHODS:
        raise ValueError(f"method {opts.method!r} not in {METHODS}")
    out_dir = Path(out_dir)
    if out_dir.exists() and any(out_dir.iterdir()):
        if not opts.force:
            raise FileExistsError(f"{out_dir} exists and is not empty (use --force)")
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    base = load_base(base_dir)
    layout = build_layout(day, base.origin, base.hour_position.tolist(), opts.layout)
    rs = make_resampler(base, layout)
    rows = _resample_all(base, rs, out_dir)
    aux = _copy_aux(base, out_dir)
    write_block_hour_map(layout, out_dir / "BlockHourMap" / "block_hour_map.parquet")

    system = copy.deepcopy(base.system)
    notes: list[str] = []
    inline = resample_inline_system(system, rs, base)
    if inline:
        notes.append(
            f"{len(inline)} inline per-stage / [stage][block] schedules of the "
            "base resampled onto the new stages (see inline_resampled)"
        )
    if layout.dropped_tail_hours and system.get("future_cost_array"):
        system.pop("future_cost_array")
        notes.append(
            f"horizon ends {layout.end:%Y-%m-%d}, {layout.dropped_tail_hours} h "
            "before the base end: the base boundary FCF does not apply and "
            "was removed (no terminal water value)"
        )
    for fc in system.get("future_cost_array", []):
        # Certified cut splice (docs/cut-auditing.md).  The daily case keeps
        # the base's present-value origin (stage discount factors are copied
        # from the base) and ends at the base horizon end, so the base
        # boundary cuts fit as written: an explicit identity splice
        # (cut_scale = 1) instead of a PV offset, which would need a source
        # discount rate and would break the copied stage factors.
        fc.setdefault("cut_splice", "auto")
        fc.setdefault("cut_scale", 1.0)
        notes.append(
            f"boundary cuts {fc.get('cuts_file')}: identity splice, PV origin "
            f"{base.origin:%Y-%m-%d} kept for stages and cuts"
        )
    name = opts.name or f"daily_{day:%Y%m%d}"
    system["name"] = name
    report: dict[str, Any] = {
        "day": day.isoformat(),
        "base": str(base.json_path.name),
        "base_start": base.origin.isoformat(),
        "base_end": base.end.isoformat(),
        "layout": layout_summary(layout),
        "dropped_tail_hours": layout.dropped_tail_hours,
        "resampled_files": rows,
        "inline_resampled": inline,
        "copied_files": aux,
        "notes": notes,
    }
    n0 = 24 * opts.layout.phase0_days
    pcp_model_options: dict[str, Any] | None = None
    fuels_of_units: dict[str, tuple[dict[str, Any], float]] = {}
    if opts.base not in BASE_MODES:
        raise ValueError(f"base {opts.base!r} not in {BASE_MODES}")
    if opts.base == "pcp":
        if pcp_dir is None:
            raise ValueError("--base pcp needs --pcp-case")
        pcp_json = find_case_json(Path(pcp_dir))
        pcp = load_json(pcp_json)
        report["pcp"] = pcp_json.name
        report["pcp_base"] = _apply_pcp_base(
            pcp, Path(pcp_dir), system, out_dir, layout, n0, opts
        )
        pcp_model_options = pcp.get("options", {}).get("model_options", {})
    elif pcp_dir is not None:
        pcp_json = find_case_json(Path(pcp_dir))
        pcp = load_json(pcp_json)
        ov = apply_overlay(
            pcp,
            system,
            out_dir,
            n0,
            opts.overlay,
            load_aliases(opts.aliases_file),
        )
        report["pcp"] = pcp_json.name
        report["overlay"] = ov.to_json()
        if opts.emissions:
            report["emissions"] = add_emissions(
                system, pcp["system"], ov.maps["generator"], opts.emission_price
            )
            fuels_of_units = unit_fuels(pcp["system"], ov.maps["generator"])
    else:
        notes.append(
            "no PCP week given: phase 0 uses the base data only (no unit "
            "commitment, base initial states)"
        )
    keys, b = [], 0
    for s_idx, st in enumerate(layout.stages):
        keys += [(s_idx + 1, b + k + 1) for k in range(len(st.blocks))]
        b += len(st.blocks)
    pmin = reconcile_pmin(system, out_dir, n0, keys)
    pmin["initial_states_clamped"] = reconcile_initial_states(system, out_dir)
    loss = (
        base.data.get("options", {})
        .get("model_options", {})
        .get("battery_annual_standing_loss", DEFAULT_BATTERY_STANDING_LOSS)
    )
    n_p0 = layout.phases[0][1] if layout.phases else 0
    n_cc = set_phase0_cycle_close(system, n_p0, opts.phase0_cycle_close)
    report["battery_cycle_close"] = {
        "phase0": opts.phase0_cycle_close or "equal",
        "stages": n_p0,
        "batteries": n_cc,
    }
    if n_cc:
        notes.append(
            f"{n_cc} batteries: Battery.cycle_close = {opts.phase0_cycle_close!r} on "
            f"the {n_p0} PCP-week stages (week = one cycle: no per-day close, "
            "efin_week <= eini_week; the PCP itself has a free end); daily "
            "close from week 2 on, no state into the PLP phases.  Needs "
            "Battery.cycle_close support in gtopt"
        )
    fix = opts.battery_no_loss_unchargeable
    bat_rows = reconcile_battery_close(
        system, out_dir, len(layout.stages), float(loss), apply=fix
    )
    key = "battery_no_loss_while_unchargeable" if fix else "battery_close_conflicts"
    pmin[key] = bat_rows
    week_le = n_cc > 0 and opts.phase0_cycle_close in ("week", "le")
    for row in bat_rows:
        row["resolved_by_cycle_close"] = week_le and row["first_stage"] <= n_p0
        if fix:
            what = "no self-discharge set"
        elif row["resolved_by_cycle_close"]:
            what = "daily close would be infeasible; the week close (le) holds"
        else:
            what = "WARNING: daily close efin == eini infeasible with the standing loss"
        notes.append(
            f"battery {row['name']}: cannot charge in "
            f"{row['stages_without_charge']} stages from stage "
            f"{row['first_stage']} while holding {row['eini']:.6g}: {what}"
        )
    report["pmin_check"] = pmin
    for row in pmin["initial_states_clamped"]:
        notes.append(
            f"{row['class']} {row['name']}: eini {row['eini']:.6g} outside the "
            f"first-stage bounds, set to {row['new']:.6g}"
        )
    cleaned = len(pmin["generator_pmin_cleaned_thermal"]) + len(
        pmin["generator_pmin_dropped_thermal"]
    )
    moved = len(pmin["generator_pmin_moved_to_commitment"])
    if cleaned or moved:
        notes.append(
            f"thermal Generator.pmin from PLP cleaned on {cleaned + moved} units "
            f"({moved} carried to Commitment.pmin: no PCP minimum); see pmin_check"
        )
    fixed = pmin["generator_pmin_clamped_rows"] + pmin["commitment_pmin_clamped_rows"]
    if fixed:
        notes.append(
            f"phase-0 minimum generation made consistent with pmax on {fixed} "
            "rows (see pmin_check)"
        )
    left = pmin["pmin_conflict_rows"] + len(pmin["scalar_pmin_conflicts"])
    if left:
        notes.append(
            f"WARNING: {left} Generator.pmin > pmax rows/units remain "
            "(see pmin_check.pmin_conflicts)"
        )
    notes.append(_iterations_note(opts))

    case_options = make_options(base, opts, name)
    if pcp_model_options is not None:
        case_options["model_options"] = merge_model_options(
            case_options.get("model_options", {}), pcp_model_options
        )
    base_dep, dep_source = base_stage_dependence(base)
    simulation = make_simulation(base, layout, opts.snowmelt_apertures, base_dep)
    snow_phases = simulation.pop("_snowmelt_phases")
    ap_dir = case_options.get("sddp_options", {}).get("aperture_directory")
    merged = plan_apertures(
        simulation,
        snow_phases,
        opts.snowmelt_apertures,
        lambda: stage_inflow(out_dir, simulation, ap_dir),
    )
    report["snowmelt"] = snowmelt_report(
        simulation,
        snow_phases,
        dep_source,
        opts,
        case_options,
        notes,
        fdesh_stages=[
            int(st["uid"])
            for st, dep in zip(base.simulation["stage_array"], base_dep)
            if dep
        ],
        merged=merged,
    )
    report["snowmelt"]["merged_phases"] = merged
    if merged:
        n_rebuilt = sum(1 for r in merged if r["rebuilt"])
        notes.append(
            f"apertures: {len(merged)} phases listed a hydrology more than "
            "once: merged into one aperture with the summed probability"
            + (
                f"; {n_rebuilt} snowmelt phases rebuilt to the full "
                "stochastic set (wettest -> driest)"
                if n_rebuilt
                else ""
            )
        )
    if opts.uc_grid:
        day_grid = parse_uc_grid(opts.uc_grid, n_p0)
        n_set = apply_uc_grid(simulation["stage_array"][:n_p0], day_grid)
        by_uid = {int(c["uid"]): c["name"] for c in system.get("commitment_array", [])}
        mixed = mixed_fixed_cells(
            out_dir / "Commitment" / "fixed_status.parquet", day_grid, n0
        )
        for row in mixed:
            row["commitment"] = by_uid.get(row["uid"])
        # A fixed schedule that changes inside a coarse cell (e.g. a solar
        # unit's sunrise) cannot live on the cell: that unit keeps one
        # commitment per block (Commitment.commitment_grid = "block", which
        # gtopt ranks above Stage.commitment_breaks).
        per_block = {row["commitment"] for row in mixed}
        for c in system.get("commitment_array", []):
            if c["name"] in per_block and not c.get("commitment_period"):
                c["commitment_grid"] = "block"
        report["uc_grid"] = {
            "spec": opts.uc_grid,
            "breaks_per_day": day_grid,
            "cells_per_day": [cells_per_day(x) for x in day_grid],
            "stages_with_breaks": n_set,
            "fixed_status_mixed_in_cell": mixed,
            "units_kept_per_block": sorted(x for x in per_block if x),
        }
        notes.append(
            f"UC grid {opts.uc_grid}: Stage.commitment_breaks on {n_set} PCP "
            f"days; {len(per_block)} units whose fixed commitment changes inside "
            "a cell keep one commitment per block (needs Stage.commitment_breaks "
            "support in gtopt)"
        )
    case = {
        "options": case_options,
        "simulation": simulation,
        "system": system,
    }
    if opts.social_costs_on():
        report["social_costs"] = _apply_social_costs(case, day, opts, fuels_of_units)
    # Scene exchangeability (cut sharing one_phi / exchangeable): groups
    # written to Scene.exchange_group, one reason per split (#1006).
    exch = apply_exchange_groups(case, logger=_LOG)
    report["exchange_groups"] = {
        "groups": exch.groups,
        "reasons": exch.reasons,
        "deshielo_phases": exch.deshielo_phases,
    }
    notes.extend(f"exchange groups: split: {r}" for r in exch.reasons)
    with (out_dir / f"{name}.json").open("w", encoding="utf-8") as fh:
        json.dump(case, fh, indent=1)
    report["case_json"] = f"{name}.json"
    with (out_dir / "daily_build_report.json").open("w", encoding="utf-8") as fh:
        json.dump(report, fh, indent=1, default=str)
    return report

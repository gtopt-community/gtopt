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
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_daily.base import BaseCase, find_case_json, load_base
from gtopt_daily.battery_loss import (
    BATTERY_SELF_DISCHARGE_MODES,
    restore_lithium_loss,
)
from gtopt_daily.calendar import (
    BLOCKS_PLP,
    BLOCKS_SSCC_CNE,
    KIND_WEEK,
    MODE_MONTHS,
    Layout,
    LayoutOptions,
    NewStage,
    build_layout,
    day_type_grids,
    month_grid_at,
    month_stage,
    month_start,
    month_tail_start,
    day_order_stages,
    set_periodic_storage,
)
from gtopt_daily.day_types import DayTypes, block_demand, classify_days, day_profiles
from gtopt_daily.emissions import add_emissions, set_pcp_emissions, unit_fuels
from gtopt_daily.inflow_condition import ConditionOptions, condition_inflows
from gtopt_daily.instructions import add_instructions, instructions_file
from gtopt_daily.irrigation import (
    ledger_states,
    add_daily_drawdown_limits,
    add_daily_electric_limit,
    mark_month_ends,
    open_reserve_zone,
    remap_stage_sets,
    remap_table_stages,
    stage_map,
    stage_month_ends,
)
from gtopt_daily.month_shapes import MONTH_SHAPE_MODES, apply_month_shapes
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
    check_modes,
    overlay_forced_flows,
    overlay_inflows,
    overlay_initial_states,
)
from gtopt_daily.pcp_week import clip_pcp_week, pcp_case_date
from gtopt_daily.pmin_check import (
    reconcile_battery_close,
    reconcile_initial_states,
    reconcile_pmin,
)
from gtopt_daily.resample import (
    Resampler,
    make_resampler,
    resample_file,
    resample_inline_system,
)
from gtopt_daily.reserve_usage import BESS_ENERGY_USAGE_MODES, drop_energy_usage
from gtopt_daily.service_dates import (
    apply_service_dates,
    load_service_dates,
    week_power,
    week_service_dates,
)
from gtopt_daily.snowmelt import (
    DEFAULT_SNOWMELT_APERTURES,
    PHASE_FIELD,
    aperture_composition,
    base_plp_directory,
    base_stage_dependence,
    describe_composition,
    flag_daily_phases,
    plan_apertures,
    stage_inflow,
)
from gtopt_daily.uc_grid import (
    MIDNIGHT_MODES,
    apply_uc_cells,
    apply_uc_grid,
    cell_labels,
    cells_per_day,
    incompatible_breaks,
    mixed_fixed_cells,
    parse_uc_grid,
)
from gtopt_shared.agreement_files import (
    AgreementFile,
    case_file_names,
    exclude_from_uninodal,
    split_agreements,
)
from gtopt_shared.aperture_merge import (
    PHASE_PROBABILITIES_FIELD,
    deshielo_warning,
    format_ranges,
)
from gtopt_shared.battery_loss import LITHIUM_ANNUAL_STANDING_LOSS
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.cli_flags import apply_spill_om_cost
from gtopt_shared.cyclic_reservoirs import (
    DEFAULT_DAILY_CYCLE_RESERVOIRS,
    daily_cycle_names,
    drop_volume_state,
    plain_block_stages,
    state_reservoirs_warning,
    refresh_auto_bounds,
    reservoir_key,
)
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
_SKIP_NAMES = frozenset({"README.md", "logs", "gtopt_case.cred.json"})

METHODS = ("cascade", "sddp")
#: LP levels of the cascade ahead of the MIP level: ``plp`` = plp2gtopt's
#: default cascade (warmup 1 aperture -> uninodal 4 -> transport 8 ->
#: full_network all), ``single`` = one ``L0_lp`` level (the old layout).
SDDP_LEVELS = ("plp", "single")
#: Commitment structure of the SDDP phase LPs (:attr:`BuildOptions.sddp_uc`).
SDDP_UC_MODES = ("skip", "relaxed")
#: Name of the MIP (PCP week) level.
MIP_LEVEL = "L1_week1_mip"


@dataclass
class BuildOptions:
    """Everything ``gtopt-daily build`` can tune."""

    layout: LayoutOptions = field(default_factory=LayoutOptions)
    #: ``months`` layout (:mod:`gtopt_daily.month_shapes`): ``hourly``
    #: (default) = solar, wind and demand with their hour-of-day shape and
    #: PLP's energy; ``plp`` = the 5 PLP bands copied onto the blocks.
    month_shapes: str = MONTH_SHAPE_MODES[0]
    overlay: OverlayOptions = field(default_factory=OverlayOptions)
    #: Published PLP results (``OPLP.zip`` or its directory): the irrigation
    #: ledgers start from their value on the daily date.
    plp_results: Path | None = None
    #: ``months`` layout with PCP inflows: known weeks after the PCP week
    #: and hydrologies conditioned on it (:mod:`gtopt_daily.inflow_condition`).
    inflow: ConditionOptions = field(default_factory=ConditionOptions)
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
    #: Commitments in the SDDP phase LPs (:data:`SDDP_UC_MODES`): ``skip``
    #: (default) builds none (``skip_commitment``, SDDP sin UC);
    #: ``relaxed`` keeps the PCP week's commitments as their LP relaxation
    #: (u, v, w in [0, 1]: Commitment.pmin * u, start-up costs), so the
    #: water values see the week's UC costs; needs the PCP commitments
    #: (not ``--no-commitments``).
    sddp_uc: str = "skip"
    #: L0 hydrology of the ``plp`` levels (plp2gtopt
    #: ``--cascade-l0-hydrology``): ``p0`` (default), ``pNN`` or ``legacy``.
    cascade_l0_hydrology: str = "p0"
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
    #: ``--base pcp``: CSV of earlier service dates of PLP batteries and
    #: generators (:mod:`gtopt_daily.service_dates`); None = the PLP dates.
    service_dates_file: Path | None = None
    #: ``--base pcp``: keep the PCP hydro units (``units``) or absorb them
    #: into the PLP turbine generator (``absorb``)
    hydro_units: str = "units"
    #: Commitment grid of the PCP week (``gtopt_daily.uc_grid``), e.g.
    #: ``"1h:2d,2h:1d,4h:rest"``; None = one commitment per (hourly) block.
    uc_grid: str | None = None
    #: ``--phase0-stages week`` only (:data:`gtopt_daily.uc_grid.
    #: MIDNIGHT_MODES`): ``merge`` (default) joins the cell that ends a day
    #: with the one that starts the next when both days share the grid and
    #: midnight is not a break (``sscc_cne`` 23-02); ``split`` cuts every
    #: cell at midnight (the cells of the day layout).
    uc_grid_midnight: str = "merge"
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
    #: ``--base pcp``: ``lithium`` (default) puts the PCP batteries on
    #: gtopt's 2 %/month self-discharge, also when the PCP case was
    #: converted with explicit zeros (:mod:`gtopt_daily.battery_loss`);
    #: ``pcp`` keeps the values of the PCP case.
    battery_self_discharge: str = BATTERY_SELF_DISCHARGE_MODES[0]
    #: ``--base pcp``: ``off`` (default) drops the expected-deployment
    #: coefficients of the PCP battery reserves (``ur/dr_energy_usage``,
    #: ``reserve_energy_usage_*``); ``pcp`` keeps them
    #: (:mod:`gtopt_daily.reserve_usage`).
    bess_energy_usage: str = BESS_ENERGY_USAGE_MODES[0]
    #: Storage cycle close of the batteries on the phase-0 (PCP week)
    #: stages, ``Battery.cycle_close``: ``"week"`` (default) =
    #: one circular week: ``none`` on days 1..6 (SoC carried day to day),
    #: ``equal`` on day 7 (efin_week == start of the week) and no ``eini``
    #: (a storage without a state variable has no given start level: the
    #: start is free and the week returns to it); ``"none"`` / ``"le"`` on
    #: every PCP stage; ``"equal"`` / None = gtopt's daily close.
    phase0_cycle_close: str | None = "week"
    #: Uninodal cascade levels solve without the irrigation agreements.
    cascade_exclude_agreements: bool = True
    #: Daily maximum of the Maule electric extraction in the PCP week.
    maule_daily_electric: bool = True
    #: Daily maximum of the net drawdown (Ralco) in the PCP week.
    daily_drawdown: bool = True
    #: Daily instructions of the operator: ``cen`` or another shipped name,
    #: ``none`` or a file (``gtopt_daily.instructions``).
    instructions: str = "cen"
    #: Stages with the instructions: ``all`` or ``week`` (the PCP week).
    instructions_stages: str = "all"
    #: Reservoirs without a volume state between stages (``NAME[,NAME...]``
    #: or ``none`` = as the base case).
    daily_cycle_reservoirs: str = DEFAULT_DAILY_CYCLE_RESERVOIRS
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
    #: Lines taken out of service in every stage (``--open-line NAME``):
    #: the operating measure that removes a negative CMg made by the angle
    #: coupling of parallel corridors (a run without losses keeps it).
    open_lines: tuple[str, ...] = ()
    #: ``FutureCost.mode`` / ``cut_filter`` of the base boundary cuts
    #: (``--boundary-cuts-mode`` / ``--boundary-cut-filter``): None keeps
    #: the base's (plp2gtopt) values.  ``run_gtopt --stage mip
    #: --mip-boundary-mode case --mip-cut-filter case`` gives the UC week's
    #: imported SDDP cuts the same values, so both boundaries are set here.
    boundary_mode: str | None = None
    boundary_cut_filter: str | None = None

    def social_costs_on(self) -> bool:
        """True when a social price is asked for."""
        return self.carbon_price_schedule != "off" or self.local_pollutants != "off"


def open_lines(system: dict[str, Any], names: Iterable[str]) -> list[str]:
    """Set ``active = 0`` on the named lines; ``ValueError`` on unknown names.

    A name that several circuits share opens all of them.  Returns the
    opened names in the order given.
    """
    wanted = list(dict.fromkeys(names))
    lines = system.get("line_array", [])
    known = {ln["name"] for ln in lines}
    missing = [n for n in wanted if n not in known]
    if missing:
        raise ValueError(f"--open-line: no line named {missing} in the case")
    for ln in lines:
        if ln["name"] in wanted:
            ln["active"] = 0
    return wanted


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


def _self_discharge_note(rep: dict[str, Any], loss: float) -> str:
    """One line on the self-discharge of the PCP batteries."""
    return (
        f"PCP batteries, self-discharge {rep['mode']!r}: "
        f"{len(rep['changed'])} explicit zeros of the PCP case removed, "
        f"{len(rep['already_default'])} already on the default "
        f"({loss:g} p.u./year), {len(rep['kept'])} keep the PCP value, "
        f"{len(rep['soc_hold'])} held at a SoC by a hard row"
    )


def set_phase0_cycle_close(
    system: dict[str, Any], n_phase0_stages: int, mode: str | None
) -> int:
    """``Battery.cycle_close`` on the PCP-week stages.

    Batteries are cyclic (no state into the PLP phases).  ``week``: one
    circular week, ``["none"] * (n - 1) + ["equal"]`` (gtopt closes day 7
    back to the start of the week; with phase 0 as one stage, ``n = 1``,
    that is the stage's own ``["equal"]`` close) with ``eini`` removed, so the start
    level is free and the end equals it; other modes: the same value on
    the *n* stages.  One entry per active stage in simulation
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
            bat[CYCLE_CLOSE_FIELD] = ["none"] * (n_phase0_stages - 1) + ["equal"]
            bat.pop("eini", None)
        else:
            bat[CYCLE_CLOSE_FIELD] = [mode] * n_phase0_stages
        n += 1
    return n


def _plain_stages(base: BaseCase, layout: Layout) -> list[int]:
    """Stages of the new case whose blocks do not follow a day."""
    uids = set(plain_block_stages(base.simulation))
    plain = {
        k for k, s in enumerate(base.simulation["stage_array"]) if int(s["uid"]) in uids
    }
    ordered = day_order_stages(layout, base.hour_stage.tolist(), plain)
    return [k for k in range(1, len(layout.stages) + 1) if k not in ordered]


def _keep_volume_state(
    system: dict[str, Any], wanted: frozenset[str], plain_stages: Sequence[int]
) -> None:
    """The *wanted* reservoirs with a volume state, and the large warning."""
    ponds = [
        r
        for r in system.get("reservoir_array", [])
        if reservoir_key(str(r["name"])) in wanted
    ]
    if not ponds:
        return
    remedy = "For the daily cycle: a base converted with --typical-day-volume auto."
    if any(r.get("daily_cycle") for r in ponds):
        remedy += (
            "\n*** The base has them cyclic, without a final volume: for the PLP one "
            "convert it\n*** with --daily-cycle-reservoirs none."
        )
    for res in ponds:
        if res.pop("daily_cycle", None):
            res.pop("use_state_variable", None)
    _LOG.warning(
        "%s",
        state_reservoirs_warning([str(r["name"]) for r in ponds], plain_stages, remedy),
    )


def set_cyclic_reservoirs(
    system: dict[str, Any],
    n_phase0_stages: int,
    mode: str | None,
    names: str,
    plain_stages: Sequence[int] = (),
) -> list[str]:
    """Reservoirs without a volume state between stages.

    The listed reservoirs lose their state also when the base case was
    converted with one.  Every ``daily_cycle`` reservoir is then circular
    over the PCP week, as the batteries under ``week``, but it keeps its
    initial volume (that of every reservoir of the case: the PCP one when it
    has it, else the PLP one): the week starts and ends there, and so does
    every later stage.  ``none`` / ``le`` (an open end) would give it free
    water: only ``equal`` (a close per stage) changes the week.  Returns the
    names of the cyclic reservoirs.

    *plain_stages*: stages of load blocks that do not follow a day
    (:func:`gtopt_shared.cyclic_reservoirs.plain_block_stages`).  With any,
    the listed reservoirs keep, or take back, their volume state.
    """
    wanted = daily_cycle_names(names)
    if plain_stages:
        _keep_volume_state(system, wanted, plain_stages)
        wanted = frozenset()
    out: list[str] = []
    for res in system.get("reservoir_array", []):
        if reservoir_key(str(res["name"])) in wanted:
            if not res.get("daily_cycle"):
                _LOG.warning(
                    "reservoir %s has a volume state in the base case: dropped "
                    "(its spill route stays; convert the base again to send it "
                    "to the river)",
                    res["name"],
                )
            drop_volume_state(res)
            if res.get("eini") is None:
                _LOG.warning(
                    "cyclic reservoir %s has no initial volume in the base "
                    "case: its level is free (convert the base again)",
                    res["name"],
                )
        elif not res.get("daily_cycle"):
            continue
        out.append(str(res["name"]))
        if mode not in (None, "equal") and n_phase0_stages > 0:
            res[CYCLE_CLOSE_FIELD] = ["none"] * (n_phase0_stages - 1) + ["equal"]
    return out


def _split_agreements(
    agreements: Sequence[AgreementFile],
    system: dict[str, Any],
    options: dict[str, Any],
    out_dir: Path,
    opts: BuildOptions,
    notes: list[str],
) -> list[str]:
    """Agreements in their own files, left out of the uninodal levels."""
    split_agreements(system, agreements, out_dir)
    if not opts.cascade_exclude_agreements:
        return []
    names = case_file_names(agreements)
    levels = exclude_from_uninodal(options, names)
    if levels:
        notes.append(
            f"cascade: levels {', '.join(levels)} solve without the irrigation "
            "agreements (uninodal), the network levels with them"
        )
    elif not names and system.get("volume_right_array") and opts.method == "cascade":
        msg = (
            "WARNING: the base has irrigation agreements inside its main JSON: "
            "the uninodal cascade levels cannot leave them out (convert the "
            "base again)"
        )
        _LOG.warning("%s", msg)
        notes.append(msg)
    return levels


def typical_day_fields(st: NewStage) -> dict[str, Any]:
    """``Stage`` fields of a typical-day stage.

    The ``months`` layout has ``start_hour`` only (a grid that wraps
    midnight): its stages are not periodic.  ``workday_holiday``:

    ``period_hours`` (one circular day), ``start_hour`` (only when not
    midnight), ``cycle_group`` and ``cycle_weight`` (days of the type);
    empty for the other stages.
    """
    out: dict[str, Any] = {}
    if st.period_hours is not None:
        out["period_hours"] = st.period_hours
    if st.start_hour:
        out["start_hour"] = st.start_hour
    if st.cycle_group is not None:
        out["cycle_group"] = st.cycle_group
        out["cycle_weight"] = st.cycle_weight
    return out


def check_typical_day_commitment(
    layout: Layout, stages: list[dict[str, Any]], model_options: dict[str, Any]
) -> None:
    """Commitment grid of a chronological typical day = union of its blocks.

    The ``commitment_breaks`` that gtopt applies on the stage (its own,
    else ``model_options.commitment_breaks``) must all be block breaks,
    else a commitment cell boundary would cut a load block.  Stages that
    are not chronological build no commitment and are not checked.
    """
    default = model_options.get("commitment_breaks") or []
    for st, stage in zip(layout.stages, stages, strict=True):
        if st.breaks is None or not stage.get("chronological"):
            continue
        brk = stage.get("commitment_breaks") or default
        if bad := incompatible_breaks(brk, st.breaks):
            raise ValueError(
                f"stage {stage['name']}: commitment breaks {bad} are not block "
                f"breaks {list(st.breaks)} of the typical day"
            )


def week2_day_types(base: BaseCase, day: date, opt: LayoutOptions) -> DayTypes | None:
    """Day types of week 2 (``workday_holiday``; else None).

    ``demand``: from the base's hourly demand when every hour of the week
    lies in a 1-hour base block, else the calendar (reason recorded).
    """
    if opt.mode != "splice" or opt.week2_blocks != "workday_holiday":
        return None
    first = date.fromordinal(day.toordinal() + opt.phase0_days)
    dates = [date.fromordinal(first.toordinal() + k) for k in range(7)]
    h0 = int(
        (datetime(first.year, first.month, first.day) - base.origin).total_seconds()
    )
    h0 //= 3600
    hours = range(h0, h0 + 168)
    profiles = None
    if opt.day_types == "demand" and hours.stop <= len(base.hour_block):
        blocks = base.simulation["block_array"]
        idx = [int(base.hour_block[h]) for h in hours]
        if all(float(blocks[i]["duration"]) == 1.0 for i in idx):
            uids = [int(blocks[i]["uid"]) for i in idx]
            demand = block_demand(base.input_directory, base.system, uids)
            profiles = day_profiles(uids, demand)
    hol = opt.holiday_names(dates[0], dates[-1])
    return classify_days(dates, profiles, hol, opt.day_types)


def day_types_note(dt: DayTypes) -> str:
    """One report note on how the typical days were typed."""
    n_work = dt.types.count("workday")
    text = (
        f"workday_holiday week: {n_work} working days, "
        f"{len(dt.types) - n_work} holidays by {dt.method}"
    )
    if dt.reason:
        text += f" ({dt.reason})"
    if dt.disagreements:
        days = ", ".join(f"{r['date']} {r['weekday']}" for r in dt.disagreements)
        text += f"; demand differs from the calendar on {days}"
    return text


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
            "name": st.label,
            "first_block": first,
            "count_block": len(st.blocks),
            "active": 1,
            "discount_factor": float(src.get("discount_factor", 1.0)),
            "month": _MONTHS[st.start.month - 1],
        }
        if st.chronological:
            stage["chronological"] = True
        stage.update(typical_day_fields(st))
        if st.start.hour == int(stage.get("start_hour", 0)) % 24:
            # the `week` and `month` windows of the user constraints
            stage["start_date"] = f"{st.start:%Y-%m-%d}"
        stages.append(stage)
    ap_of_stage = _phase_apertures(base)
    phases = []
    for p_idx, (first, count) in enumerate(layout.phases):
        st = layout.stages[first]
        # phase start (typical-day stages hold the week's hours out of order)
        first_hour = int((st.start - layout.origin) / timedelta(hours=1))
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

        levels = default_cascade_options(
            copy.deepcopy(mo), copy.deepcopy(sddp), opts.cascade_l0_hydrology
        )["level_array"]
    for lvl in levels:
        lvl.setdefault("model_options", {})["continuous_phases"] = "all"
        # skip: SDDP sin UC, the LP levels carry no commitment structure
        # at all (no u/v/w, no rows, not even Commitment.pmin as a floor).
        # relaxed: the commitments stay, relaxed by continuous_phases.
        lvl["model_options"]["skip_commitment"] = opts.sddp_uc == "skip"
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
    if opts.sddp_uc not in SDDP_UC_MODES:
        raise ValueError(f"sddp uc mode {opts.sddp_uc!r} not in {SDDP_UC_MODES}")
    if opts.method == "sddp":
        o["method"] = "sddp"
        if opts.sddp_uc == "relaxed":
            mo["continuous_phases"] = "all"
            mo["skip_commitment"] = False
        else:
            mo["continuous_phases"] = "1:"
            mo["skip_commitment"] = True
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
        # Inert inside the cascade: the week runs as a standalone
        # monolithic MIP (`--stage mip`, UC sin SDDP), never as an
        # SDDP level.  Kept as the model-options source of the mip
        # stage (`run_gtopt --stage mip` reads it via
        # `_mip_model_options`).
        "active": False,
        # ``lossless`` stated, not inherited: the plp LP levels before it
        # are lossless relaxations (cascade levels inherit model_options
        # cumulatively); the week MIP follows the case.
        "model_options": {
            "continuous_phases": "1:",
            "lossless": bool(mo.get("lossless", False)),
        },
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
        else "the plp2gtopt LP levels (warmup, uninodal, transport, "
        "full_network_lossless, full_network)"
    )
    return (
        f"iterations: {lp} stop on {cap(opts.lp_iterations)}, "
        f"{MIP_LEVEL} on {cap(opts.mip_iterations)} "
        "(base sddp_options.max_iterations dropped)"
    )


def _copy_aux(base: BaseCase, out_dir: Path, layout: Layout) -> list[str]:
    """Copy non-parquet inputs (cut files, solver params, PAMPL).

    Verbatim, except the stage sets of a PAMPL file, which name PLP stages
    (:func:`gtopt_daily.irrigation.remap_stage_sets`).
    """
    copied = []
    shared = stage_map(np.asarray(base.hour_stage), layout.stages)
    src_root = base.input_directory
    for p in sorted(src_root.rglob("*")):
        rel = p.relative_to(src_root)
        if p.is_dir() or rel.parts[0] in _SKIP_NAMES or p.suffix == ".parquet":
            continue
        if p.resolve() == base.json_path.resolve() or p.name.endswith("_state.json"):
            continue
        dst = out_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if p.suffix == ".pampl":
            text, n = remap_stage_sets(
                p.read_text(encoding="utf-8"), shared, base.stage_uids()
            )
            if n:
                dst.write_text(text, encoding="utf-8")
                copied.append(str(rel))
                continue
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


def month_blocks_report(
    base: BaseCase, layout: Layout, opt: LayoutOptions
) -> dict[str, Any]:
    """Block source, the week's blocks for ``coarsen`` and the short blocks.

    ``week_groups`` = hours of the PCP week (0..167) of every block,
    ``week_start_hour`` = clock hour of the first one on a grid that wraps
    midnight.  ``short_blocks`` = blocks of less than one hour per day.
    """
    n_p0 = layout.phases[0][1]
    first, last = layout.stages[0], layout.stages[n_p0 - 1]
    position = base.hour_position.tolist()
    week = month_stage(
        0, KIND_WEEK, layout.origin, first.start, last.end, opt, position
    )
    h0 = first.blocks[0][0]
    rows = []
    for st in (week, *layout.stages[n_p0:]):
        days = st.hours / 24
        rows += [
            {
                "stage": st.label,
                "block": k + 1,
                "hours_per_day": round(len(b) / days, 3),
            }
            for k, b in enumerate(st.blocks)
            if len(b) < days
        ]
    return {
        "source": opt.month_blocks,
        **(
            {}
            if opt.month_days == "one"
            else {
                "days": opt.month_days,
                "week_day_grids": day_type_grids(first.start, last.end, opt),
            }
        ),
        "week_groups": [[h - h0 for h in b] for b in week.blocks],
        "week_start_hour": week.start_hour,
        "short_blocks": rows,
    }


def month_tail_report(
    base: BaseCase, layout: Layout, opt: LayoutOptions
) -> dict[str, Any]:
    """Where the block grid switches, next to where the base goes monthly.

    ``base_monthly_from`` = first month from which every base month is one
    base stage (the CEN monthly PLP: weekly stages, then monthly ones).
    """
    switch = month_tail_start(layout.origin, opt)
    n_stages: dict[datetime, set[int]] = {}
    for d in range(0, len(base.hour_stage), 24):
        month = month_start(layout.origin + timedelta(hours=d))
        n_stages.setdefault(month, set()).add(int(base.hour_stage[d]))
    monthly: datetime | None = None
    for month in sorted(n_stages, reverse=True):
        if len(n_stages[month]) > 1:
            break
        monthly = month
    if opt.month_tail_grid is not None and opt.month_tail_after == 0:
        note = f"block grid {opt.month_tail_grid} in every stage"
    elif switch is None or switch >= layout.end:
        note = f"block grid {opt.month_grid} in every stage (no tail)"
        switch = None
    else:
        note = (
            f"block grid {opt.month_grid} up to {switch:%Y-%m} (excluded), "
            f"{opt.month_tail_grid} from there ({opt.month_tail_after} months "
            "after the base start)"
        )
        if monthly is not None and monthly != switch:
            note += f"; the base itself goes monthly in {monthly:%Y-%m}"
    return {
        "grid": opt.month_tail_grid,
        "after_base_months": opt.month_tail_after,
        "from": f"{switch:%Y-%m-%d}" if switch else None,
        "base_monthly_from": f"{monthly:%Y-%m-%d}" if monthly else None,
        "note": note,
    }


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
        if layout.mode == MODE_MONTHS:
            group = layout.stages[first : first + count]
            out[-1]["hours"] = sum(s.hours for s in group)
            starts = [list(s.breaks) if s.breaks else None for s in group]
            two = p_idx > 0 and count > 1
            out[-1]["block_start_hours"] = starts if two else starts[0]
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
            "social prices need the emission accounting of --base plp: give "
            "--pcp-case and drop --no-emissions and --base pcp"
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
    n_scenarios: int = 1,
    report_flows: dict[int, str] | None = None,
) -> dict[str, Any]:
    """``--base pcp``: the PCP electrical system on every phase."""
    # pylint: disable=too-many-arguments,too-many-positional-arguments
    check_modes(opts.overlay)
    stash_base_files(out_dir, PCP_FILE_CLASSES)
    grid = make_grid(layout, n0)
    aliases = load_aliases(opts.aliases_file)
    rows = (
        load_service_dates(opts.service_dates_file) if opts.service_dates_file else []
    )
    dated = {(r.cls, r.name) for r in rows}
    rows += [
        r
        for r in week_service_dates(
            pcp["system"],
            system,
            aliases.get("generator"),
            layout.stages[0].start.date(),
        )
        if (r.cls, r.name) not in dated
    ]
    service_dates = apply_service_dates(
        rows,
        system,
        out_dir,
        layout.stages,
        {int(b): h for b, h in zip(grid.block, grid.hours, strict=True)},
        grid.n0_stages,
        week_power(pcp["system"]),
    )
    hmap_path = opts.hydro_map_file or default_hydro_map_path()
    rep = apply_pcp_base(
        PcpBaseInputs(
            pcp=pcp,
            pcp_dir=pcp_dir,
            system=system,
            out_dir=out_dir,
            grid=grid,
            aliases=aliases,
            hydro_map=load_hydro_map(hmap_path),
            hydro_elements=load_hydro_elements(hmap_path),
            hydro_units=opts.hydro_units,
            n_scenarios=n_scenarios,
            commitments=opts.overlay.commitments,
            phase0_plp=frozenset(
                key
                for key, mode in (
                    (("Demand", "lmax"), opts.overlay.demand),
                    (("Generator", "pmax"), opts.overlay.pmax),
                )
                if mode == "plp"
            ),
        )
    )
    rep.lists["hydro_map"] = str(hmap_path) if hmap_path else None
    rep.lists["service_dates"] = service_dates
    ov = OverlayReport()
    if opts.overlay.inflows == "pcp":
        # the hydro system is the PLP base under ``--base pcp`` too: the
        # PCP hourly inflows replace its phase-0 flows on request
        overlay_inflows(pcp, system, out_dir, n0, ov, opts.layout.phase0_stage_hours())
    if opts.overlay.initial_states:
        # the gas tanks already carry their PCP level (same element, not a
        # PLP reservoir in another volume frame)
        tanks = set(rep.lists.get("gas_tanks", []))
        hydro = [
            r
            for r in pcp["system"].get("reservoir_array", [])
            if r["name"] not in tanks
        ]
        overlay_initial_states(
            {**pcp, "system": {**pcp["system"], "reservoir_array": hydro}},
            system,
            aliases,
            ov,
            opts.overlay.volume_frame,
            opts.overlay.volume_offsets,
        )
    out = rep.to_json()
    out["initial_states"] = ov.to_json()
    out["phase0_inflows"] = {
        "mode": opts.overlay.inflows,
        "overlaid": ov.counts.get("phase0_inflows_overlaid", 0),
    }
    if report_flows is not None:
        report_flows.update(ov.inflow_flows)
    return out


def _apply_uc_grid(  # noqa: PLR0913
    opts: BuildOptions,
    simulation: dict[str, Any],
    system: dict[str, Any],
    out_dir: Path,
    case_options: dict[str, Any],
    n_p0: int,
    notes: list[str],
) -> dict[str, Any]:
    """``--uc-grid`` on phase 0; returns the report section.

    One stage per day: ``Stage.commitment_breaks`` day by day.  Phase 0 as
    one stage (``--phase0-stages week``): ``Block.commitment_cell`` on its
    hourly blocks (the grid changes from day to day, a stage pattern is
    daily), cells merged across midnight with ``uc_grid_midnight =
    merge``.
    """
    # pylint: disable=too-many-arguments,too-many-positional-arguments,too-many-locals
    if opts.uc_grid_midnight not in MIDNIGHT_MODES:
        raise ValueError(
            f"uc grid midnight {opts.uc_grid_midnight!r} not in {MIDNIGHT_MODES}"
        )
    n_days = opts.layout.phase0_days
    n0 = 24 * n_days
    day_grid = parse_uc_grid(opts.uc_grid or "", n_days)
    week = opts.layout.phase0_stages == "week"
    merge = week and opts.uc_grid_midnight == "merge"
    labels = cell_labels(day_grid, merge)
    split_cells = len(set(cell_labels(day_grid, False)))
    if week:
        if case_options.get("model_options", {}).get("commitment_breaks"):
            raise ValueError(
                "--uc-grid with --phase0-stages week writes Block.commitment_cell, "
                "which model_options.commitment_breaks would override: drop it"
            )
        n_set = apply_uc_cells(simulation["block_array"][:n0], labels)
    else:
        n_set = apply_uc_grid(simulation["stage_array"][:n_p0], day_grid)
    by_uid = {int(c["uid"]): c["name"] for c in system.get("commitment_array", [])}
    mixed = mixed_fixed_cells(
        out_dir / "Commitment" / "fixed_status.parquet", day_grid, n0, merge
    )
    for row in mixed:
        row["commitment"] = by_uid.get(row["uid"])
    # A fixed schedule that changes inside a coarse cell (e.g. a solar
    # unit's sunrise) cannot live on the cell: that unit keeps one
    # commitment per block.  Day stages: Commitment.commitment_grid =
    # "block", which gtopt ranks above Stage.commitment_breaks.  Week
    # stage: a 1 h commitment_period (Block.commitment_cell applies to
    # every unit without its own period, "block" included).
    per_block = {row["commitment"] for row in mixed}
    for c in system.get("commitment_array", []):
        if c["name"] not in per_block or c.get("commitment_period"):
            continue
        if week:
            if c.get("commitment_grid") == "block":
                c.pop("commitment_grid")
            c["commitment_period"] = 1.0
        else:
            c["commitment_grid"] = "block"
    where = (
        f"Block.commitment_cell on {n_set} phase-0 blocks"
        if week
        else f"Stage.commitment_breaks on {n_set} PCP days"
    )
    notes.append(
        f"UC grid {opts.uc_grid}: {where}, {len(set(labels))} cells "
        f"(midnight {'merged' if merge else 'split'}; {split_cells} with every "
        f"cell cut at midnight); {len(per_block)} units whose fixed commitment "
        "changes inside a cell keep one commitment per block"
    )
    return {
        "spec": opts.uc_grid,
        "layout": "block_commitment_cell" if week else "stage_commitment_breaks",
        "midnight": "merge" if merge else "split",
        "breaks_per_day": day_grid,
        "cells_per_day": [cells_per_day(x) for x in day_grid],
        "cells_total": len(set(labels)),
        "cells_total_split_at_midnight": split_cells,
        "stages_with_breaks": 0 if week else n_set,
        "blocks_with_cell": n_set if week else 0,
        "fixed_status_mixed_in_cell": mixed,
        "units_kept_per_block": sorted(x for x in per_block if x),
    }


def _irrigation_states(
    base: BaseCase,
    layout: Layout,
    system: dict[str, Any],
    opts: BuildOptions,
    report: dict[str, Any],
    notes: list[str],
) -> None:
    """Opening balance of the irrigation ledgers at the daily start."""
    rights = system.get("volume_right_array", [])
    if not rights:
        notes.append(
            "WARNING: the PLP base has no irrigation agreements (convert it with "
            "plp2gtopt --expand-water-rights): Laja and Maule run without them"
        )
        return
    start = int((layout.stages[0].start - layout.origin) / timedelta(hours=1))
    if start == 0:
        return
    if opts.plp_results is None:
        notes.append(
            "WARNING: the irrigation ledgers keep their balance of the PLP start "
            f"({layout.origin:%Y-%m-%d}); --plp-results takes the one of the day"
        )
        return
    stage = int(base.hour_stage[start])
    hours = np.flatnonzero(np.asarray(base.hour_stage) == stage)
    part = float(start - hours[0]) / len(hours)
    states = ledger_states(
        opts.plp_results, rights, stage + 1, part, hours=float(len(hours))
    )
    if open_reserve_zone(system.get("operation_table_array", []), states):
        notes.append("Laguna del Maule starts in its ordinary reserve, as PLP")
    rows = []
    for right in rights:
        if right["name"] in states:
            rows.append(
                {
                    "right": right["name"],
                    "plp_start": right.get("eini"),
                    "day": states[right["name"]],
                }
            )
            right["eini"] = states[right["name"]]
    report["irrigation_ledgers"] = rows
    notes.append(f"{len(rows)} irrigation ledgers start from the PLP results")


def _known_stages(layout: Layout, weeks: int) -> list[int]:
    """Uids of the stages that start in the *weeks* after the PCP week."""
    first = layout.phases[0][1]
    end = layout.stages[first - 1].end + timedelta(days=7 * weeks)
    return [
        uid
        for uid, st in enumerate(layout.stages[first:], start=first + 1)
        if st.start < end
    ]


def _join_inflows(
    base: BaseCase,
    layout: Layout,
    out_dir: Path,
    simulation: dict[str, Any],
    flows: Mapping[int, str],
    options: ConditionOptions,
) -> dict[str, Any]:
    """Join the PCP inflow with the PLP hydrologies (``condition_inflows``)."""
    hours: dict[tuple[int, int], float] = {}
    days: dict[int, float] = {}
    blocks = base.simulation["block_array"]
    for st in base.simulation["stage_array"]:
        first, count = int(st["first_block"]), int(st["count_block"])
        span = [
            (int(b["uid"]), float(b["duration"])) for b in blocks[first : first + count]
        ]
        hours.update({(int(st["uid"]), b): h for b, h in span})
        days[int(st["uid"])] = sum(h for _, h in span) / 24.0
    first, count = layout.phases[0]
    after = min(
        layout.stages[first + count - 1].last_hour + 1, len(base.hour_stage) - 1
    )
    return condition_inflows(
        out_dir,
        simulation,
        flows,
        pd.read_parquet(base.input_directory / "Flow" / "discharge.parquet"),
        hours,
        days,
        int(base.simulation["stage_array"][int(base.hour_stage[after])]["uid"]),
        options,
        _known_stages(layout, options.known_weeks),
    ).to_json()


def _refuse_input_as_output(out_dir: Path, inputs: Iterable[Path | None]) -> None:
    """Raise when writing (or ``--force`` emptying) *out_dir* hits an input."""
    out = out_dir.resolve()
    for path in filter(None, inputs):
        src = Path(path).resolve()
        if out == src or out in src.parents:
            raise ValueError(
                f"the output directory {out_dir} is or contains the input {path}"
            )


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
    if opts.emission_price is not None and not opts.emissions:
        raise ValueError("--emission-price and --no-emissions exclude each other")
    out_dir = Path(out_dir)
    # before anything is deleted (--force) or written
    _refuse_input_as_output(
        out_dir,
        (
            base_dir,
            pcp_dir,
            opts.plp_results,
            opts.aliases_file,
            opts.hydro_map_file,
            opts.commune_map,
            opts.social_costs_file,
        ),
    )
    pcp_day = pcp_case_date(Path(pcp_dir)) if pcp_dir is not None else None
    if pcp_day is not None and pcp_day != day:
        raise ValueError(
            f"the PCP case {pcp_dir} starts on {pcp_day.isoformat()}, not on the "
            f"programme day {day.isoformat()}"
        )
    if out_dir.exists() and any(out_dir.iterdir()):
        if not opts.force:
            raise FileExistsError(f"{out_dir} exists and is not empty (use --force)")
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    base = load_base(base_dir)
    week_types = week2_day_types(base, day, opts.layout)
    layout = build_layout(
        day,
        base.origin,
        base.hour_position.tolist(),
        opts.layout,
        week_types.of() if week_types else None,
    )
    rs = make_resampler(base, layout)
    rows = _resample_all(base, rs, out_dir)
    if opts.month_shapes not in MONTH_SHAPE_MODES:
        raise ValueError(
            f"month shapes {opts.month_shapes!r} not in {MONTH_SHAPE_MODES}"
        )
    shapes = None
    plain = opts.month_shapes == "plp" or opts.layout.month_blocks == BLOCKS_PLP
    if layout.mode == MODE_MONTHS and not plain:
        shapes = apply_month_shapes(
            base,
            layout,
            out_dir,
            base_plp_directory(base),
            load_case_planning(find_case_json(Path(pcp_dir)))
            if pcp_dir is not None
            else None,
        )
    aux = _copy_aux(base, out_dir, layout)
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
        if opts.boundary_mode is not None:
            fc["mode"] = opts.boundary_mode
        if opts.boundary_cut_filter is not None:
            fc["cut_filter"] = opts.boundary_cut_filter
        if opts.boundary_mode is not None or opts.boundary_cut_filter is not None:
            notes.append(
                f"boundary cuts {fc.get('cuts_file')}: mode "
                f"{fc.get('mode', 'separated')}, cut_filter "
                f"{fc.get('cut_filter', 'none')}"
            )
        notes.append(
            f"boundary cuts {fc.get('cuts_file')}: identity splice, PV origin "
            f"{base.origin:%Y-%m-%d} kept for stages and cuts"
        )
    if pcp_dir is not None and pcp_day is None:
        notes.append(
            "WARNING: the PCP case does not state its date (no provenance "
            f"sidecar): not checked against {day.isoformat()}"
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
    if layout.mode == MODE_MONTHS:
        report["month_blocks"] = month_blocks_report(base, layout, opts.layout)
        if opts.layout.month_blocks == BLOCKS_SSCC_CNE:
            report["month_grid"] = month_grid_at(base.origin, base.origin, opts.layout)
            report["month_tail"] = tail = month_tail_report(base, layout, opts.layout)
            notes.append(tail["note"])
        else:
            notes.append(f"blocks of every stage: {opts.layout.month_blocks}")
        if opts.layout.month_days != "one":
            work, free = opts.layout.day_type_blocks
            notes.append(
                f"two typical days, {work} working-day and {free} holiday blocks, "
                "in the weeks, the bridge and the first "
                f"{opts.layout.day_type_months} months"
            )
    if shapes is not None:
        report["month_shapes"] = shapes
        notes.append(
            "hour-of-day shapes after the PCP week: solar from the sun of each "
            "date (PLP energy per day), wind smoothed and demand from "
            f"{shapes['demand_shape']} (PLP energy per band)"
        )
    n0 = 24 * opts.layout.phase0_days
    p0_stage_hours = opts.layout.phase0_stage_hours()
    keys, b = [], 0
    for s_idx, st in enumerate(layout.stages):
        keys += [(s_idx + 1, b + k + 1) for k in range(len(st.blocks))]
        b += len(st.blocks)
    pcp_model_options: dict[str, Any] | None = None
    loss = float(
        base.data.get("options", {})
        .get("model_options", {})
        .get("battery_annual_standing_loss", LITHIUM_ANNUAL_STANDING_LOSS)
    )
    bat_loss: dict[str, Any] = {"changed": [], "soc_hold": {}}
    fuels_of_units: dict[str, tuple[dict[str, Any], float]] = {}
    #: base flows (uid -> name) on PCP inflows
    inflow_flows: dict[int, str] = {}
    if opts.base not in BASE_MODES:
        raise ValueError(f"base {opts.base!r} not in {BASE_MODES}")
    if opts.base == "pcp":
        if pcp_dir is None:
            raise ValueError("--base pcp needs --pcp-case")
        pcp_json = find_case_json(Path(pcp_dir))
        pcp = load_case_planning(pcp_json)
        report["pcp"] = pcp_json.name
        week_dir, clipped = clip_pcp_week(pcp, Path(pcp_dir), n0, out_dir / ".pcp_week")
        if clipped is not None:
            report["pcp_week_clipped"] = clipped
            lost_rows = clipped["constraints_beyond_phase0"]
            notes.append(
                f"phase 0 takes the first {n0} of the {clipped['pcp_hours']} PCP "
                "hours: schedules cut, fuel budgets prorated, "
                f"{len(lost_rows)} constraint(s) on later hours dropped"
            )
        bat_loss = restore_lithium_loss(
            pcp,
            week_dir,
            [len(st.blocks) for st in layout.stages[: layout.phases[0][1]]],
            loss=loss,
            cyclic=opts.phase0_cycle_close == "week",
            mode=opts.battery_self_discharge,
        )
        report["battery_self_discharge"] = bat_loss
        report["emissions"] = set_pcp_emissions(
            pcp["system"], opts.emissions, opts.emission_price
        )
        usage = drop_energy_usage(pcp["system"], opts.bess_energy_usage)
        report["bess_energy_usage"] = usage
        if usage["coefficients"]:
            done = "dropped" if usage["mode"] == "off" else "KEPT"
            msg = (
                f"PCP battery reserves: {usage['coefficients']} expected-"
                f"deployment coefficients on {len(usage['elements'])} elements "
                f"{done} (--bess-energy-usage {usage['mode']})"
            )
            _LOG.info("%s", msg)
            notes.append(msg)
        notes.append(_self_discharge_note(bat_loss, loss))
        report["pcp_base"] = _apply_pcp_base(
            pcp,
            week_dir,
            system,
            out_dir,
            layout,
            n0,
            opts,
            max(1, len(base.simulation.get("scenario_array", []))),
            inflow_flows,
        )
        if clipped is not None:
            shutil.rmtree(week_dir)
        pcp_model_options = pcp.get("options", {}).get("model_options", {})
    elif pcp_dir is not None:
        pcp_json = find_case_json(Path(pcp_dir))
        pcp = load_case_planning(pcp_json)
        ov = apply_overlay(
            pcp,
            system,
            out_dir,
            n0,
            opts.overlay,
            load_aliases(opts.aliases_file),
            p0_stage_hours,
            [kb for kb in keys if kb[1] > n0],
        )
        report["pcp"] = pcp_json.name
        report["overlay"] = ov.to_json()
        inflow_flows.update(ov.inflow_flows)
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
    if pcp_dir is not None and opts.overlay.inflows == "pcp":
        forced = overlay_forced_flows(
            load_case_planning(find_case_json(Path(pcp_dir))), system, out_dir, keys, n0
        )
        report["pcp_forced_flows"] = forced
        notes.extend(
            f"PCP forced flow {f['pcp_flow']}: {f['week_mean']:.1f} m3/s in the PCP "
            f"week, {f['later']:.1f} m3/s after it, on {f['target']}"
            if f["target"]
            else f"PCP forced flow {f['pcp_flow']}: {f['week_mean']:.1f} m3/s not "
            f"added, already withdrawn by {', '.join(f['covered_by'])}"
            for f in forced
        )
    remap_table_stages(
        system.get("operation_table_array", []),
        stage_map(np.asarray(base.hour_stage), layout.stages),
    )
    mark_month_ends(
        system.get("operation_table_array", []), stage_month_ends(layout.stages)
    )
    _irrigation_states(base, layout, system, opts, report, notes)
    pmin = reconcile_pmin(system, out_dir, n0, keys)
    pmin["initial_states_clamped"] = reconcile_initial_states(system, out_dir)
    if opts.open_lines:
        report["open_lines"] = open_lines(system, opts.open_lines)
        notes.append(
            f"{len(report['open_lines'])} line(s) out of service in every stage "
            f"(--open-line): {', '.join(report['open_lines'])}"
        )
    n_p0 = layout.phases[0][1] if layout.phases else 0
    n_cc = set_phase0_cycle_close(system, n_p0, opts.phase0_cycle_close)
    report["cyclic_reservoirs"] = set_cyclic_reservoirs(
        system,
        n_p0,
        opts.phase0_cycle_close,
        opts.daily_cycle_reservoirs,
        _plain_stages(base, layout),
    )
    report["battery_cycle_close"] = {
        "phase0": opts.phase0_cycle_close or "equal",
        "stages": n_p0,
        "batteries": n_cc,
    }
    if n_cc:
        notes.append(
            f"{n_cc} batteries: Battery.cycle_close = {opts.phase0_cycle_close!r} on "
            f"the {n_p0} PCP-week stage(s) (week = one circular cycle: no per-day "
            "close, free start, efin_week == start of the week); daily "
            "close from week 2 on, no state into the PLP phases.  Needs "
            "Battery.cycle_close support in gtopt"
        )
    fix = opts.battery_no_loss_unchargeable
    bat_rows = reconcile_battery_close(
        system,
        out_dir,
        len(layout.stages),
        loss,
        apply=fix,
        hold={n: h["stages"] for n, h in bat_loss["soc_hold"].items()},
        close_no_loss=(
            bat_loss["changed"] if opts.phase0_cycle_close in (None, "equal") else ()
        ),
        n_pinned=n_p0,
    )
    held_rows = [r for r in bat_rows if r["reason"] == "soc_hold"]
    bat_rows = [r for r in bat_rows if r["reason"] != "soc_hold"]
    for row in held_rows:
        msg = (
            f"battery {row['name']}: a hard PCP row holds its SoC in hour(s) "
            f"{bat_loss['soc_hold'][row['name']]['hours']} above what the "
            f"self-discharge allows: no loss in {row['stages_without_loss']} "
            "PCP-week stage(s)"
        )
        _LOG.warning("%s", msg)
        notes.append(f"WARNING: {msg}")
    key = "battery_no_loss_while_unchargeable" if fix else "battery_close_conflicts"
    pmin[key] = bat_rows
    relaxed = n_cc > 0 and opts.phase0_cycle_close in ("week", "le")
    for row in bat_rows:
        row["resolved_by_cycle_close"] = relaxed and row["first_stage"] <= n_p0
        if row["stages_without_loss"]:
            what = f"no self-discharge in {row['stages_without_loss']} stage(s)"
        elif row["resolved_by_cycle_close"]:
            what = (
                "daily close would be infeasible; the week close "
                f"({opts.phase0_cycle_close}) holds"
            )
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
    if opts.sddp_uc == "relaxed" and not opts.overlay.commitments:
        notes.append(
            "WARNING: --sddp-uc relaxed with --no-commitments: the case has "
            "no PCP commitments, so the SDDP phase LPs carry no UC to relax"
        )
    if pcp_model_options is not None:
        case_options["model_options"] = merge_model_options(
            case_options.get("model_options", {}), pcp_model_options
        )
        mode = case_options["model_options"].get("contingency_mode", "off")
        if mode != "off":
            # gtopt has the N-1 rows on method = monolithic only
            case_options["model_options"]["contingency_mode"] = "off"
            report["contingency_mode_week"] = mode
            notes.append(
                f"contingency_mode {mode!r} of the PCP is off in the SDDP / "
                "cascade (gtopt builds the N-1 rows on method = monolithic "
                "only): set it again on the monolithic PCP week"
            )
    base_dep, dep_source = base_stage_dependence(base)
    simulation = make_simulation(base, layout, opts.snowmelt_apertures, base_dep)
    check_typical_day_commitment(
        layout, simulation["stage_array"], case_options.get("model_options", {})
    )
    if week_types is not None:
        report["day_types"] = week_types.to_json()
        notes.append(day_types_note(week_types))
    note = set_periodic_storage(case_options, simulation["stage_array"])
    if note:
        notes.append(note)
    refresh_auto_bounds(
        {"options": case_options, "simulation": simulation, "system": system}
    )
    snow_phases = simulation.pop("_snowmelt_phases")
    if layout.mode == MODE_MONTHS and inflow_flows:
        report["inflow_condition"] = cond = _join_inflows(
            base, layout, out_dir, simulation, inflow_flows, opts.inflow
        )
        notes.append(
            f"inflows: PCP week, {opts.inflow.known_weeks} known week(s) at its "
            f"mean level, then PLP hydrologies ({opts.inflow.mode}) on "
            f"{len(cond['flows'])} river flows"
        )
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
        report["uc_grid"] = _apply_uc_grid(
            opts, simulation, system, out_dir, case_options, n_p0, notes
        )
    case: dict[str, Any] = {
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
    if opts.daily_drawdown:
        chronological = [st.chronological for st in layout.stages]
        report["daily_drawdown"] = add_daily_drawdown_limits(system, chronological)
        notes.extend(
            f"{d['reservoir']}: net drawdown of each day of the week <= "
            f"{d['m3s']:.1f} m3/s (maximum level drop per day)"
            for d in report["daily_drawdown"]
        )
    instructions = add_instructions(
        system,
        layout,
        out_dir,
        instructions_file(opts.instructions),
        opts.instructions_stages,
    )
    report["instructions"] = instructions
    if instructions:
        notes.append(
            f"daily instructions of the operator ({instructions['file']}): "
            + (
                ", ".join(e["id"] for e in instructions["instructions"] if e["rows"])
                or "none in force"
            )
        )
    agreements = base.agreements
    if opts.maule_daily_electric:
        agreements, limit = add_daily_electric_limit(
            system, agreements, out_dir, [st.chronological for st in layout.stages]
        )
        report["maule_daily_electric"] = limit
        if limit is not None:
            notes.append(
                f"Maule electric extraction: at most {limit:g} m3/s of daily mean "
                "in the chronological stages (1947 agreement, art. 4)"
            )
    report["levels_without_agreements"] = _split_agreements(
        agreements, system, case_options, out_dir, opts, notes
    )
    with (out_dir / f"{name}.json").open("w", encoding="utf-8") as fh:
        json.dump(case, fh, indent=1)
    report["case_json"] = f"{name}.json"
    with (out_dir / "daily_build_report.json").open("w", encoding="utf-8") as fh:
        json.dump(report, fh, indent=1, default=str)
    return report

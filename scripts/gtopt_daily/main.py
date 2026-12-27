# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily`` command line: fetch, build, compare."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from datetime import date
from pathlib import Path
from typing import Any

from gtopt_daily.battery_loss import BATTERY_SELF_DISCHARGE_MODES
from gtopt_daily.builder import (
    METHODS,
    SDDP_LEVELS,
    SDDP_UC_MODES,
    BuildOptions,
    build_case,
)
from gtopt_daily.calendar import (
    FIRST_MONTH_PHASES,
    BLOCKS_PET,
    DEFAULT_HOLIDAY_GRID,
    DEFAULT_MONTH_GRID,
    DEFAULT_MONTH_TAIL_AFTER,
    DEFAULT_MONTH_TAIL_GRID,
    DEFAULT_WORKDAY_GRID,
    LAYOUT_MODES,
    MONTH_BLOCK_SOURCES,
    MONTH_DAY_MODES,
    PHASE0_STAGE_MODES,
    WEEK2_BLOCK_MODES,
    LayoutOptions,
)
from gtopt_daily.coarsen import DEFAULT_BREAKS, WEEK_MODES, coarsen_case
from gtopt_daily.instructions import STAGES as INSTRUCTION_STAGES
from gtopt_daily.day_types import DAY_TYPE_MODES
from gtopt_daily.inflow_condition import CONDITION_MODES, ConditionOptions
from gtopt_daily.month_shapes import MONTH_SHAPE_MODES
from gtopt_daily.pcp_base import BASE_MODES, HYDRO_UNIT_MODES
from gtopt_daily.pcp_overlay import (
    PHASE0_DEMAND_MODES,
    PHASE0_INFLOW_MODES,
    PHASE0_PMAX_MODES,
    VOLUME_FRAMES,
    OverlayOptions,
    load_volume_offsets,
)
from gtopt_daily.pet_cuts import PERIOD_CELLS, parse_counts, read_cuts
from gtopt_daily.reserve_usage import BESS_ENERGY_USAGE_MODES
from gtopt_daily.snowmelt import DEFAULT_SNOWMELT_APERTURES
from gtopt_daily.uc_week import (
    BATTERY_SCHEDULE_MODES,
    DEFAULT_BOUNDARY_MODE,
    DEFAULT_CUT_FILTER,
    DEFAULT_TAG,
    STORAGE_INTEGER_MODES,
    UC_LOSSES,
    UcSolverOptions,
    UcWeekOptions,
    prepare_uc_week,
    run_uc_week,
)
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_legacy_profile_argument,
    add_social_cost_arguments,
    add_spill_om_cost_argument,
    apply_legacy_profile,
)
from gtopt_shared.cyclic_reservoirs import add_daily_cycle_argument
from gtopt_shared.future_cost import BOUNDARY_CUT_FILTERS, BOUNDARY_CUTS_MODES

DEFAULT_ROOT = Path.home() / "data" / "fuentes" / "cen"

#: ``--legacy-profile`` toggle sets of ``gtopt-daily build``.  The default
#: is the clean model; the profile restores the operator's (PLP / CEN)
#: quirks.  ``snowmelt_apertures`` has no CLI flag of its own: keeping
#: PLP's repeated snowmelt apertures is reachable only through the profile.
DAILY_LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "cen": (
        LegacyToggle(
            "snowmelt_apertures",
            "keep",
            "PLP snowmelt (FDesh) phases keep PLP's apertures "
            "(Phase.hydro_dependent: each scene's own hydrology repeated); "
            "default rebuild = stagewise-independent apertures",
        ),
        LegacyToggle(
            "battery_self_discharge",
            "pcp",
            "PCP batteries keep the self-discharge of the PCP case (PLEXOS default 0)",
            ("--battery-self-discharge",),
        ),
        LegacyToggle(
            "bess_energy_usage",
            "pcp",
            "battery reserves keep the PCP expected-deployment coefficients",
            ("--bess-energy-usage",),
        ),
        LegacyToggle(
            "daily_cycle_reservoirs",
            "none",
            "every reservoir keeps the volume state of the base case (PANGUE too)",
            ("--daily-cycle-reservoirs",),
        ),
        LegacyToggle(
            "maule_daily_electric",
            False,
            "no daily maximum of the Maule electric extraction in the PCP week",
            ("--maule-daily-electric", "--no-maule-daily-electric"),
        ),
        LegacyToggle(
            "daily_drawdown",
            False,
            "the drawdown limit of Ralco holds on the mean of the week only",
            ("--daily-drawdown", "--no-daily-drawdown"),
        ),
        LegacyToggle(
            "instructions",
            "none",
            "no daily instructions of the Coordinador (Pangue, Antuco, Angostura)",
            ("--instructions",),
        ),
    ),
}


def _day(text: str) -> date:
    try:
        return date.fromisoformat(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"not a YYYY-MM-DD date: {text!r}") from exc


def _elastic_days(text: str) -> tuple[int, int] | None:
    """``MIN,MAX`` days of the elastic week, or ``none``."""
    if text == "none":
        return None
    try:
        shortest, longest = (int(x) for x in text.split(","))
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"expected MIN,MAX or none: {text}") from exc
    return shortest, longest


def _pet_blocks(text: str) -> tuple[int, int, int]:
    try:
        return parse_counts(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


def _day_type_blocks(text: str) -> tuple[int, int]:
    try:
        work, free = (int(x) for x in text.split(","))
    except ValueError:
        work = free = 0
    if min(work, free) < 1 or max(work, free) > 24:
        raise argparse.ArgumentTypeError(f"not WORKDAY,HOLIDAY blocks: {text!r}")
    return work, free


def build_parser() -> argparse.ArgumentParser:
    """The argument parser (exposed for docs and tests)."""
    p = argparse.ArgumentParser(
        prog="gtopt-daily",
        description=(
            "One consistent short-term (hourly UC week) / medium-term "
            "(stochastic weeks + months) gtopt case per day from the CEN "
            "PLP + PCP inputs."
        ),
    )
    p.add_argument(
        "-l", "--log-level", default="INFO", help="logging level (default: %(default)s)"
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    f = sub.add_parser("fetch", help="download day D's PLP + PCP inputs")
    f.add_argument("--date", type=_day, required=True, help="programme day D")
    f.add_argument("--root", type=Path, default=DEFAULT_ROOT, help="data root")
    f.add_argument(
        "--pcp-from",
        type=Path,
        nargs="+",
        help="import local PCP bundle files (DATOS/RES) instead of the portal",
    )
    f.add_argument("--plp-month", help="force the public monthly PLP (YYYYMM)")
    f.add_argument(
        "--no-portal", action="store_true", help="skip the key-protected portal"
    )

    b = sub.add_parser("build", help="build the consistent daily case")
    b.add_argument("--date", type=_day, required=True, help="programme day D")
    b.add_argument("--plp-case", type=Path, required=True, help="plp2gtopt output dir")
    b.add_argument(
        "--pcp-case",
        type=Path,
        help="plexos2gtopt --horizon-mode hourly --horizon-days 7 output dir",
    )
    b.add_argument(
        "-o", "--output-dir", type=Path, required=True, help="output directory"
    )
    b.add_argument("-n", "--name", help="case name (default daily_<D>)")
    b.add_argument("--force", action="store_true", help="overwrite the output dir")
    b.add_argument(
        "--layout",
        choices=LAYOUT_MODES,
        default="splice",
        help="splice (default): phase 1 = week 2 + bridge to the month end, "
        "then months on the 5 PLP bands; legacy: one phase per week, a bridge "
        "phase; months: PCP week, filler week, variable bridge to the month "
        "end and calendar months, one phase each, every stage a typical day "
        "on --month-grid (then --month-tail-grid) with true hour-of-day shapes",
    )
    b.add_argument(
        "--month-blocks",
        choices=MONTH_BLOCK_SOURCES,
        default=BLOCKS_PET,
        help="--layout months: blocks of every stage. pet (default) = "
        "contiguous blocks after the ones of the transmission expansion "
        "proposal (PET), 4 in the solar hours, 4 from sunset to the end of the "
        "evening peak, 4 in the rest of the night, with cuts per calendar "
        "month; sscc_cne = the SSCC+CNE "
        "grids --month-grid / --month-tail-grid; plp = the load blocks of the "
        "PLP base with PLP's own values (comparison)",
    )
    b.add_argument(
        "--pet-cuts",
        type=Path,
        metavar="CSV",
        help="--month-blocks pet: table year,month,starts (default: the "
        "packaged PET 2027 table; python -m gtopt_daily.pet_cuts derives "
        "another one from an indhor hour map)",
    )
    b.add_argument(
        "--pet-blocks",
        type=_pet_blocks,
        default=PERIOD_CELLS,
        metavar="SOLAR,PEAK,NIGHT",
        help="--month-blocks pet: blocks from sunrise to sunset, from sunset "
        "to the end of the evening peak and in the rest of the night "
        "(default: 4,4,4)",
    )
    b.add_argument(
        "--month-days",
        choices=MONTH_DAY_MODES,
        default=MONTH_DAY_MODES[0],
        help="--layout months: typical days of a phase. one (default), or "
        "workday_holiday = a working day and a holiday (Sat, Sun, Chilean "
        "public holidays) linked by a Stage.cycle_group in the weeks, the "
        "bridge and the first --day-type-months months, then one; needs "
        "--phase0-stages day",
    )
    b.add_argument(
        "--month-weeks",
        type=int,
        default=LayoutOptions.month_weeks,
        help="--layout months: weekly stages at the start, the PCP week "
        "included (default: %(default)s, the first month in weeks)",
    )
    b.add_argument(
        "--elastic-days",
        type=_elastic_days,
        default=LayoutOptions.elastic_days,
        metavar="MIN,MAX",
        help="--layout months: days of the last, elastic week, which ends on a "
        "month boundary; weeks are added until it fits.  none = one stage of "
        "any length up to the month end (default: 4,10)",
    )
    b.add_argument(
        "--first-month-phase",
        choices=FIRST_MONTH_PHASES,
        default=LayoutOptions.first_month_phase,
        help="--layout months: weeks = one phase per week after the PCP week; "
        "one = a single phase with those weeks and the elastic week as stages "
        "(default: %(default)s)",
    )
    b.add_argument(
        "--split-weeks",
        action=argparse.BooleanOptionalAction,
        default=LayoutOptions.split_weeks,
        help="--layout months: a week that crosses a month is two stages of its "
        "phase, cut on the 1st, where the irrigation agreements reset "
        "(default: on)",
    )
    b.add_argument(
        "--weekly-months",
        type=int,
        default=LayoutOptions.weekly_months,
        help="--layout months: calendar months after the elastic week with four "
        "weekly stages inside their phase, each with its own typical day "
        "(default: %(default)s; 5 = the resolution of the operation code)",
    )
    b.add_argument(
        "--plp-results",
        type=Path,
        default=None,
        metavar="OPLP.zip|DIR",
        help="published results of the PLP base: the irrigation ledgers (Laja, "
        "Maule) start from their balance on --date",
    )
    b.add_argument(
        "--known-inflow-weeks",
        type=int,
        default=ConditionOptions.known_weeks,
        help="--layout months with PCP inflows: weeks after the PCP week that "
        "keep its mean inflow in every hydrology (default: %(default)s)",
    )
    b.add_argument(
        "--inflow-condition",
        choices=CONDITION_MODES,
        default=ConditionOptions.mode,
        help="--layout months with PCP inflows: ar1 = the later hydrologies "
        "start from the PCP inflow, which fades at the weekly persistence of "
        "each river; none = PLP hydrologies as they are (default: %(default)s)",
    )
    b.add_argument(
        "--day-type-months",
        type=int,
        default=12,
        help="--month-days workday_holiday: calendar months with two typical "
        "days (default: %(default)s)",
    )
    b.add_argument(
        "--day-type-blocks",
        type=_day_type_blocks,
        default=(8, 5),
        metavar="WORKDAY,HOLIDAY",
        help="--month-days workday_holiday: contiguous blocks of each typical "
        "day, with PET-derived cuts per month (default: 8,5)",
    )
    b.add_argument(
        "--month-grid",
        default=DEFAULT_MONTH_GRID,
        metavar="SPEC",
        help="--month-blocks sscc_cne: the one block grid of every stage before the "
        "tail ('coarsen' puts the PCP week on it too): '<p>h', a named grid or "
        "the start hours, e.g. 0,7,9,17,19,22 (default: %(default)s = "
        "12 blocks)",
    )
    b.add_argument(
        "--month-tail-grid",
        default=DEFAULT_MONTH_TAIL_GRID,
        metavar="SPEC",
        help="--month-blocks sscc_cne: grid of the calendar months after the first "
        "--month-tail-after months of the PLP base, 'none' = --month-grid "
        "everywhere (default: %(default)s = 9 blocks from 23:00)",
    )
    b.add_argument(
        "--month-tail-after",
        type=int,
        default=DEFAULT_MONTH_TAIL_AFTER,
        metavar="M",
        help="months of the PLP base, counted from its first month, before "
        "--month-tail-grid; 0 = the tail grid in every stage, weeks included "
        "(default: %(default)s = the weekly part of the CEN monthly PLP)",
    )
    b.add_argument(
        "--month-shapes",
        choices=MONTH_SHAPE_MODES,
        default=MONTH_SHAPE_MODES[0],
        help="--layout months: hourly (default) = solar from the sun of each "
        "date, wind smoothed, demand from CEN's hourly profiles, PLP energy "
        "kept; plp = the 5 PLP bands copied onto the blocks",
    )
    b.add_argument(
        "--week2-blocks",
        choices=WEEK2_BLOCK_MODES,
        default="typical_day",
        help="splice week-2 blocks: 24 hour-of-day blocks (default), "
        "--week-blocks chunks, 168 hourly blocks, or workday_holiday = two "
        "circular typical days, Mon-Fri (x5) then Sat-Sun (x2), linked by a "
        "Stage.cycle_group",
    )
    _add_day_grids(b)
    b.add_argument(
        "--phase0-days",
        type=int,
        default=7,
        help="days of phase 0, hourly blocks (default: %(default)s)",
    )
    b.add_argument(
        "--phase0-stages",
        choices=PHASE0_STAGE_MODES,
        default="week",
        help="stages of phase 0 (the PCP week, one monolithic UC MIP): week "
        "(default) = ONE stage of all its hourly blocks (no per-day stage "
        "boundary: weekly fuel budgets and start caps stay weekly; --uc-grid "
        "on Block.commitment_cell); day = one stage of 24 hourly blocks per "
        "day (splits the weekly fuel budgets into equal daily ones)",
    )
    b.add_argument("--stochastic-weeks", type=int, default=2, help="legacy layout")
    b.add_argument(
        "--week-blocks",
        type=int,
        default=24,
        help="blocks of a week stage in chunks, must divide 168 (default: %(default)s)",
    )
    b.add_argument("--min-bridge-days", type=int, default=7, help="legacy layout")
    b.add_argument(
        "--horizon-months",
        type=int,
        help="months after D (default: to the base end, keeping its boundary FCF)",
    )
    b.add_argument(
        "--chronological-weeks",
        action="store_true",
        help="mark the week stages chronological, so their commitment "
        "constraints are built",
    )
    b.add_argument(
        "--phase0-demand",
        choices=PHASE0_DEMAND_MODES,
        default="pcp-shape",
        help="phase-0 load: base demands scaled hour by hour to the PCP system "
        "load, or the base demands (default: %(default)s)",
    )
    b.add_argument(
        "--phase0-inflows",
        choices=PHASE0_INFLOW_MODES,
        default=OverlayOptions.inflows,
        help="phase-0 inflows: PCP or base scenario mean (default: %(default)s)",
    )
    b.set_defaults(snowmelt_apertures=DEFAULT_SNOWMELT_APERTURES)
    add_legacy_profile_argument(
        b, profiles=DAILY_LEGACY_PROFILES, alias=None, alias_dest=None
    )
    b.add_argument(
        "--phase0-pmax",
        choices=PHASE0_PMAX_MODES,
        default="pcp",
        help="phase-0 pmax of mapped generators: PCP hourly pmax or the base "
        "(default: %(default)s)",
    )
    b.add_argument(
        "--no-commitments", action="store_true", help="do not copy the PCP Commitments"
    )
    b.add_argument(
        "--open-line",
        action="append",
        default=[],
        metavar="NAME",
        help="take this line out of service in every stage (repeatable); to "
        "remove a negative CMg made by parallel corridors",
    )
    b.add_argument(
        "--boundary-cuts-mode",
        choices=BOUNDARY_CUTS_MODES,
        default=None,
        help="FutureCost.mode of the base boundary cuts, e.g. average or "
        "phi_expectation (default: the base's); run_gtopt --stage mip "
        "--mip-boundary-mode case gives the UC week's cuts the same mode",
    )
    b.add_argument(
        "--boundary-cut-filter",
        choices=BOUNDARY_CUT_FILTERS,
        default=None,
        help="FutureCost.cut_filter of the base boundary cuts: dominated drops "
        "the cuts dominated on the reservoir box (default: the base's); "
        "run_gtopt --stage mip --mip-cut-filter case does the same for the "
        "UC week's cuts",
    )
    b.add_argument(
        "--no-initial-states",
        action="store_true",
        help="keep the base initial reservoir / battery volumes",
    )
    b.add_argument(
        "--method",
        choices=METHODS,
        default="cascade",
        help="solution method written to the case (default: %(default)s)",
    )
    # Explicit flag > the base case's value > the converter default 0.1.
    add_spill_om_cost_argument(b, default=None)
    b.add_argument(
        "--lp-iterations",
        type=int,
        default=None,
        help="fixed max_iterations of every LP level (or the plain SDDP); "
        "default: none, the level stops on gtopt's convergence criteria and "
        "the base's sddp_options.max_iterations is dropped",
    )
    b.add_argument(
        "--mip-iterations",
        type=int,
        default=None,
        help="fixed max_iterations of the MIP level (L1); default: none, "
        "stop on gtopt's convergence criteria",
    )
    b.add_argument(
        "--sddp-uc",
        choices=SDDP_UC_MODES,
        default="skip",
        help="commitments in the SDDP phase LPs: 'skip' = none (SDDP sin "
        "UC), 'relaxed' = the PCP week's commitments as their LP relaxation "
        "(u, v, w in [0, 1]); needs the PCP commitments (not "
        "--no-commitments); default: %(default)s",
    )
    b.add_argument(
        "--sddp-levels",
        choices=SDDP_LEVELS,
        default="plp",
        help="LP cascade levels ahead of the week MIP level: 'plp' = "
        "plp2gtopt's default cascade (warmup 1 aperture, uninodal 4, "
        "transport 8, full_network all), 'single' = one L0_lp level (the "
        "old layout); default: %(default)s",
    )
    b.add_argument(
        "--cascade-l0-hydrology",
        default="p0",
        metavar="{p0,pNN,legacy}",
        help="L0 hydrology of the 'plp' levels, as plp2gtopt "
        "--cascade-l0-hydrology: p0 = wettest aperture, pNN = exceedance "
        "probability NN/100, legacy = pre-1.5 L0 (every scene); "
        "default: %(default)s",
    )
    b.add_argument("--aliases", type=Path, help="JSON {class: {pcp name: plp name}}")
    b.add_argument(
        "--base",
        choices=BASE_MODES,
        default="plp",
        help="electrical base of every phase: plp (default; the PCP overlaid on "
        "phase 0) or pcp (the PCP network and fleet in every phase, the PLP "
        "hydro model, calendar and scenarios)",
    )
    b.add_argument(
        "--hydro-map",
        type=Path,
        help="plexos_hydro_map.csv (PCP unit -> plant) for --base pcp "
        "(default: the packaged table when present, else the _U<n> rule)",
    )
    b.add_argument(
        "--service-dates",
        type=Path,
        help="--base pcp: CSV (class,name,date,source) of batteries and "
        "generators that enter service before the PLP has them; from that date "
        "they get their full PLP power. Default: the PLP dates",
    )
    b.add_argument(
        "--hydro-units",
        choices=HYDRO_UNIT_MODES,
        default="units",
        help="--base pcp: 'units' keeps the PCP hydro units (commitments, "
        "reserves, inertia, constraints) and splits each PLP turbine into one "
        "turbine per unit; 'absorb' merges the units into the PLP turbine "
        "generator (drops their commitments). Default: units",
    )
    b.add_argument(
        "--uc-grid",
        help="commitment grid of the PCP week, e.g. '1h:2d,2h:1d,cne:rest' "
        "(dispatch stays hourly; Stage.commitment_breaks per day, or "
        "Block.commitment_cell with --phase0-stages week). Grids: "
        "'<p>h' (p divides 24) or 'cne' = the CNE supply-tender blocks "
        "A 23-08 / B 08-18 / C 18-23 (Licitacion de Suministro bases 2023/01, "
        "2025/01, 2026/01, cne.cl), A split at midnight: breaks [0, 8, 18, 23]; "
        "'cne5' = A and B split in two (23-03, 03-08, 08-13, 13-18, 18-23): "
        "breaks [0, 3, 8, 13, 18, 23]. "
        "Default: one commitment per block",
    )
    b.add_argument(
        "--uc-grid-midnight",
        choices=["merge", "split"],
        default="merge",
        help="--phase0-stages week: merge (default) = the cell ending a day and "
        "the one starting the next are one cell when both days use the same "
        "grid and midnight is not a break (sscc_cne 23-02); split = every cell "
        "cut at midnight (the day-layout cells)",
    )
    b.add_argument(
        "--volume-frame",
        choices=VOLUME_FRAMES,
        default="auto",
        help="PCP -> base reservoir eini: auto (useful-band bases take eini_total "
        "- the --volume-offsets floor), plexos-band (offset = PCP emin, "
        "comparison only) or total (PCP volume as is)",
    )
    b.add_argument(
        "--volume-offsets",
        type=Path,
        help="CSV reservoir,vmin_total[,source]: total volume [base units] at the "
        "floor of each useful-band reservoir (operator / Infotecnica data)",
    )
    b.add_argument(
        "--no-emissions",
        action="store_true",
        help="no emission sources (default: accounting from the PCP fuels)",
    )
    b.add_argument(
        "--emission-price",
        type=float,
        metavar="USD_PER_TCO2E",
        help=(
            "carbon price on the global_ghg zone (Chile social price: 35); "
            "also the price of --carbon-price-schedule constant"
        ),
    )
    b.add_argument(
        "--phase0-cycle-close",
        choices=["week", "none", "le", "equal"],
        default="week",
        help="Battery.cycle_close on the PCP-week stages: week "
        "(default) = one circular week (none on days 1-6, free start, end of "
        "day 7 == start of the week); none / le on every day; equal = "
        "gtopt's daily close",
    )
    b.add_argument(
        "--cascade-exclude-agreements",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="the uninodal cascade levels (warmup, uninodal) solve without "
        "the irrigation agreements, the network levels with them "
        "(default: %(default)s)",
    )
    b.add_argument(
        "--maule-daily-electric",
        action=argparse.BooleanOptionalAction,
        default=BuildOptions.maule_daily_electric,
        help="PCP week: the electric extraction of the Maule stays under its "
        "daily maximum (30 m3/s of daily mean, 1947 agreement, art. 4); PLP "
        "has no days inside a stage (default: %(default)s)",
    )
    b.add_argument(
        "--daily-drawdown",
        action=argparse.BooleanOptionalAction,
        default=BuildOptions.daily_drawdown,
        help="PCP week: the net drawdown of Ralco, spill included, stays "
        "under its maximum of each day (operation order B-06: 25 cm per day "
        "below 710 m, 60 cm above with 2.8 m in 7 days); off = only the mean "
        "of the stage, as PLP (default: %(default)s)",
    )
    b.add_argument(
        "--instructions",
        metavar="{cen,historial,OPERATOR,none,FILE}",
        default=BuildOptions.instructions,
        help="PCP week: AMPL file with the daily operating instructions of the "
        "Coordinador that PLP and PLEXOS do not have; cen = the shipped "
        "instrucciones_cen.tampl (Pangue, Antuco, Angostura), historial = the "
        "expired ones of 2020 to 2025; OPERATOR = the orders of another operator: "
        "amm (Guatemala), coes (Peru), cammesa (Argentina), ons (Brazil), each "
        "with <operator>_historial; FILE = your edited copy (default: %(default)s)",
    )
    b.add_argument(
        "--instructions-stages",
        choices=INSTRUCTION_STAGES,
        default=BuildOptions.instructions_stages,
        help="stages with the daily instructions: all = also the SDDP stages of "
        "load blocks, each limit in the form that holds for the mean of a "
        "block; week = only the PCP week (default: %(default)s)",
    )
    add_daily_cycle_argument(
        b,
        "reservoirs that turbine their usable volume in less than one day: "
        "no volume state between stages, whatever the base case has; "
        "circular over the PCP week, daily cycle after it, each cycle from "
        "the initial volume back to it; with PLP load blocks that are not a "
        "typical day they keep the volume state, with a large warning; "
        "'none' keeps "
        "the base case. (default: %(default)s)",
    )
    b.add_argument(
        "--battery-no-loss-when-unchargeable",
        action="store_true",
        help="zero the standing loss of a battery in stages where it cannot "
        "charge (stop-gap for the infeasible daily close; default: report only)",
    )
    b.add_argument(
        "--battery-self-discharge",
        choices=BATTERY_SELF_DISCHARGE_MODES,
        default=BATTERY_SELF_DISCHARGE_MODES[0],
        help="--base pcp: lithium (default) = gtopt's 2%%/month on the PCP "
        "batteries, also where the PCP case has an explicit 0 without a "
        "PLEXOS rate (pumped storage and shipped rates are kept); pcp = the "
        "values of the PCP case",
    )
    b.add_argument(
        "--bess-energy-usage",
        choices=BESS_ENERGY_USAGE_MODES,
        default=BESS_ENERGY_USAGE_MODES[0],
        help="--base pcp: off (default) = drop the expected-deployment "
        "coefficients of the PCP battery reserves (ur/dr_energy_usage), the "
        "reserve only holds energy (reserve_sustain_hours); pcp = keep them",
    )
    add_social_cost_arguments(b, price_flag="--emission-price", emissions_mode=False)

    r = sub.add_parser(
        "run",
        help="run a built case through run_gtopt --stage all|sddp|mip",
        description=(
            "Thin wrapper of run_gtopt: 'all' runs the LP cascade SDDP "
            "(--stage sddp: no commitment, cuts to results_sddp/) and then "
            "the PCP week as a monolithic MIP (--stage mip, cuts as "
            "boundary, results_mip/) — SDDP sin UC y UC sin SDDP.  "
            "'sddp' / 'mip' run a single stage.  Arguments after a '--' go "
            "to run_gtopt unchanged (e.g. -- --plain -- --solver cplex)."
        ),
    )
    r.add_argument("case", type=Path, help="case directory or planning JSON")
    r.add_argument(
        "--stage",
        choices=("all", "sddp", "mip"),
        default="all",
        help="all: SDDP then the week MIP; sddp / mip: a single stage "
        "(default: %(default)s)",
    )
    r.add_argument("--cuts-from", type=Path, help="--stage mip: sddp stage output")
    r.add_argument("--level", help="--stage mip: cuts of this cascade level")

    _add_uc_parser(sub)

    k = sub.add_parser("coarsen", help="case with week load blocks for the SDDP stage")
    k.add_argument("case", type=Path, help="hourly case (directory or JSON)")
    k.add_argument(
        "-o", "--output-dir", type=Path, required=True, help="output directory"
    )
    k.add_argument("-n", "--name", help="case name (default <name>_blocks)")
    k.add_argument(
        "--week-blocks",
        default=None,
        metavar="SPEC",
        help="start hours of the blocks of a week day, '<p>h' or a named grid "
        "(cne, cne5); default: the --month-grid of a '--layout months' case "
        f"(another grid is an error there), else {DEFAULT_BREAKS}",
    )
    k.add_argument(
        "--week-mode",
        choices=WEEK_MODES,
        default=None,
        help="typical_day: one stage, each block the same hours of the 7 days; "
        "days: the 7 daily stages with their blocks; workday_holiday: a "
        "working-day and a holiday typical day linked by a Stage.cycle_group "
        "(--workday-grid / --holiday-grid blocks) (default: as the other phases "
        "of a '--layout months' case, else typical_day)",
    )
    _add_day_grids(k)
    k.add_argument("--force", action="store_true", help="overwrite the output dir")

    c = sub.add_parser("compare", help="consistent model vs operator chain")
    c.add_argument(
        "--daily-case", type=Path, required=True, help="daily case directory"
    )
    c.add_argument("--daily-results", type=Path, required=True, help="its results")
    c.add_argument(
        "--pcp-case",
        type=Path,
        required=True,
        help="the PCP week case (plexos2gtopt)",
    )
    c.add_argument("--pcp-results", type=Path, required=True, help="its results")
    c.add_argument(
        "--pcp-solution",
        type=Path,
        help="published PCP solution .accdb (RES bundle) for the PLEXOS end volumes",
    )
    c.add_argument("-o", "--output", type=Path, help="write the JSON report here")
    return p


def _add_uc_parser(sub: Any) -> None:
    """``gtopt-daily uc``: the weekly UC MIP from the finished SDDP."""
    u = sub.add_parser(
        "uc",
        help="weekly UC MIP sub-case from the SDDP cuts (and run it)",
        description=(
            "Step 2 of the daily case: phase 0 (the PCP week) as one "
            "monolithic UC MIP with one hydrology, the SDDP cuts of phase 0 "
            "as boundary (combined, dominated cuts dropped by gtopt), "
            "fixed battery programs freed, no battery / line binaries, and "
            "the validated solver defaults.  Writes uc_<tag>.json and "
            "uc_<tag>/ (boundary cuts, gtopt_args.txt, uc_info.json) next "
            "to the case JSON; --run solves it.  Arguments after a '--' go "
            "to gtopt unchanged."
        ),
    )
    u.add_argument("case", type=Path, help="case directory or planning JSON")
    u.add_argument(
        "--sddp-results",
        type=Path,
        required=True,
        help="output directory of the SDDP cascade (holds cuts/sddp_cuts.csv)",
    )
    u.add_argument(
        "--uc-hydrology",
        type=int,
        default=None,
        metavar="N",
        help="PLP hydrology number (the scenario's 'hydrology', not its uid) "
        "of the one hydrology of the UC week (default: the last hydrology "
        "of the case, the most recent year, closest to the PCP data)",
    )
    u.add_argument(
        "--tag", default=DEFAULT_TAG, help="sub-case tag (default: %(default)s)"
    )
    u.add_argument("--level", help="cuts of this cascade level (default: the last)")
    u.add_argument(
        "--uc-cuts", type=Path, help="SDDP text cut file (default: from --sddp-results)"
    )
    u.add_argument(
        "--force",
        action="store_true",
        help="use cuts whose stage manifest names another case",
    )
    u.add_argument(
        "--uc-losses",
        choices=UC_LOSSES,
        default="lossy",
        help="line losses of the week: lossy, lossless, or both (two runs) "
        "(default: %(default)s)",
    )
    u.add_argument(
        "--uc-seed-lossless",
        action=argparse.BooleanOptionalAction,
        default=False,
        help="seed the MIP start of the lossy run with the commitment "
        "statuses of the lossless solution "
        "(monolithic_options.mip_start.seed_solution_file = "
        "uc_<tag>/seed_from_lossless.csv); with --uc-losses both the "
        "lossless run goes first, with lossy the seed comes from --uc-seed "
        "or uc_<tag>/results_lossless (default: %(default)s)",
    )
    u.add_argument(
        "--uc-seed",
        type=Path,
        metavar="PATH",
        help="seed of the lossy run (implies --uc-seed-lossless): a seed CSV "
        "(commitment_uid,block_uid,u and/or generator_uid,block_uid,u) or a "
        "lossless results directory "
        "(default: uc_<tag>/results_lossless)",
    )
    u.add_argument(
        "--uc-boundary-mode",
        choices=BOUNDARY_CUTS_MODES,
        default=DEFAULT_BOUNDARY_MODE,
        help="FutureCost.mode of the SDDP cuts (default: %(default)s = every "
        "scene's cuts on the one scene)",
    )
    u.add_argument(
        "--uc-cut-filter",
        choices=BOUNDARY_CUT_FILTERS,
        default=DEFAULT_CUT_FILTER,
        help="FutureCost.cut_filter (default: %(default)s)",
    )
    u.add_argument(
        "--uc-cut-scale",
        type=float,
        help="FutureCost.cut_scale (default: from the cut manifest: none for "
        "cuts at unit probability, 1/p for older probability-folded files)",
    )
    u.add_argument(
        "--uc-battery-schedules",
        choices=BATTERY_SCHEDULE_MODES,
        default="free",
        help="free: deactivate user constraints that pin a battery's charge "
        "or discharge to a constant; keep: leave them (default: %(default)s)",
    )
    u.add_argument(
        "--uc-storage-integers",
        choices=STORAGE_INTEGER_MODES,
        default="off",
        help="off: no battery commitment / mode binaries, no switchable "
        "lines; keep: as the case has them (default: %(default)s)",
    )
    d = UcSolverOptions()
    u.add_argument("--uc-solver", default=d.solver, help="(default: %(default)s)")
    u.add_argument(
        "--uc-threads",
        type=int,
        default=d.threads,
        help="solver_options.threads, also GTOPT_TEST_THREADS of --run "
        "(default: %(default)s)",
    )
    u.add_argument(
        "--uc-algorithm",
        default=d.algorithm,
        help="solver_options.algorithm, also the final fixed-integer LP "
        "(default: %(default)s)",
    )
    u.add_argument(
        "--uc-mip-lp-algorithm",
        default=d.mip_lp_algorithm,
        help="solver_options.mip_lp_algorithm (default: %(default)s)",
    )
    u.add_argument(
        "--uc-mip-gap",
        type=float,
        default=d.mip_gap,
        help="solver_options.mip_gap (default: %(default)s)",
    )
    u.add_argument(
        "--uc-optimal-eps",
        type=float,
        default=d.optimal_eps,
        help="solver_options.optimal_eps (default: %(default)s)",
    )
    u.add_argument(
        "--uc-feasible-eps",
        type=float,
        default=d.feasible_eps,
        help="solver_options.feasible_eps (default: %(default)s)",
    )
    u.add_argument(
        "--uc-relax-crossover",
        default=d.relax_crossover,
        help="crossover of the MIP-start relaxation "
        "(monolithic_options.mip_start.relax.solver_options.crossover; "
        "default: %(default)s)",
    )
    u.add_argument(
        "--uc-polish-crossover",
        default=d.polish_crossover,
        help="crossover of the final cold fixed-integer LP "
        "(solver_options.mip_polish_crossover; '' leaves it unset, i.e. "
        "the case's barrier + crossover; default: %(default)s)",
    )
    u.add_argument(
        "--uc-polish-vertex",
        action=argparse.BooleanOptionalAction,
        default=d.polish_vertex,
        help="monolithic_options.mip_start.dive.polish_vertex (default: %(default)s)",
    )
    u.add_argument(
        "--uc-mip-start",
        action=argparse.BooleanOptionalAction,
        default=d.mip_start,
        help="MIP-start pipeline (default: %(default)s)",
    )
    u.add_argument("--run", action="store_true", help="solve the UC week now")
    u.add_argument(
        "--gtopt", help="gtopt binary of --run (default: GTOPT_BIN / this install)"
    )


def _add_day_grids(p: argparse.ArgumentParser) -> None:
    """``--workday-grid`` / ``--holiday-grid`` (``workday_holiday`` week)."""
    p.add_argument(
        "--workday-grid",
        default=DEFAULT_WORKDAY_GRID,
        metavar="SPEC",
        help="workday_holiday: blocks of the working-day typical day, a named "
        "grid (sscc_cne12, sscc_cne, cne, cne5), '<p>h' or the start hours "
        "(default: %(default)s = 12 blocks from midnight)",
    )
    p.add_argument(
        "--holiday-grid",
        default=DEFAULT_HOLIDAY_GRID,
        metavar="SPEC",
        help="workday_holiday: blocks of the holiday typical day; a first "
        "break above 0 wraps midnight and starts the day at the last break "
        "(default: %(default)s = 9 blocks from 23:00)",
    )
    p.add_argument(
        "--day-types",
        choices=DAY_TYPE_MODES,
        default="demand",
        help="workday_holiday: type of each day from the hourly demand "
        "(2-means; the calendar when the days have no hourly demand or no "
        "weekly pattern) or from the calendar (Mon-Fri minus holidays); the "
        "disagreements are reported (default: %(default)s)",
    )
    p.add_argument(
        "--no-holidays",
        action="store_true",
        help="calendar day types without the Chilean public holidays",
    )
    p.add_argument(
        "--holiday",
        type=date.fromisoformat,
        action="append",
        default=[],
        metavar="YYYY-MM-DD",
        help="extra holiday for the calendar day types (repeatable)",
    )


def _cmd_fetch(args: argparse.Namespace) -> int:
    from gtopt_daily.fetch import fetch_day  # pylint: disable=import-outside-toplevel

    res = fetch_day(
        args.date,
        args.root,
        pcp_from=args.pcp_from,
        plp_month=args.plp_month,
        use_portal=not args.no_portal,
    )
    for r in res.records:
        print(f"{r.path}  {r.bytes / 1e6:.1f} MB  {r.sha256[:12]}")
    for prob in res.problems:
        print(f"PROBLEM: {prob}", file=sys.stderr)
    return 0 if res.records and not res.problems else 1


def _cmd_build(args: argparse.Namespace) -> int:
    apply_legacy_profile(
        args, DAILY_LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=[]
    )
    opts = BuildOptions(
        layout=LayoutOptions(
            mode=args.layout,
            week2_blocks=args.week2_blocks,
            workday_grid=args.workday_grid,
            holiday_grid=args.holiday_grid,
            day_types=args.day_types,
            chile_holidays=not args.no_holidays,
            holidays=tuple(args.holiday),
            phase0_days=args.phase0_days,
            phase0_stages=args.phase0_stages,
            stochastic_weeks=args.stochastic_weeks,
            week_blocks=args.week_blocks,
            min_bridge_days=args.min_bridge_days,
            horizon_months=args.horizon_months,
            chronological_weeks=args.chronological_weeks,
            month_grid=args.month_grid,
            month_tail_grid=(
                None if args.month_tail_grid == "none" else args.month_tail_grid
            ),
            month_tail_after=args.month_tail_after,
            month_blocks=args.month_blocks,
            pet_cuts=read_cuts(args.pet_cuts) if args.pet_cuts else None,
            pet_blocks=args.pet_blocks,
            month_days=args.month_days,
            month_weeks=args.month_weeks,
            elastic_days=args.elastic_days,
            weekly_months=args.weekly_months,
            first_month_phase=args.first_month_phase,
            split_weeks=args.split_weeks,
            day_type_months=args.day_type_months,
            day_type_blocks=args.day_type_blocks,
        ),
        month_shapes=args.month_shapes,
        plp_results=args.plp_results,
        inflow=ConditionOptions(args.known_inflow_weeks, args.inflow_condition),
        overlay=OverlayOptions(
            demand=args.phase0_demand,
            inflows=args.phase0_inflows,
            pmax=args.phase0_pmax,
            commitments=not args.no_commitments,
            initial_states=not args.no_initial_states,
            volume_frame=args.volume_frame,
            volume_offsets=load_volume_offsets(args.volume_offsets),
        ),
        method=args.method,
        snowmelt_apertures=args.snowmelt_apertures,
        legacy_profile=args.legacy_profile,
        lp_iterations=args.lp_iterations,
        mip_iterations=args.mip_iterations,
        sddp_levels=args.sddp_levels,
        sddp_uc=args.sddp_uc,
        cascade_l0_hydrology=args.cascade_l0_hydrology,
        name=args.name,
        aliases_file=args.aliases,
        base=args.base,
        hydro_map_file=args.hydro_map,
        service_dates_file=args.service_dates,
        uc_grid=args.uc_grid,
        uc_grid_midnight=args.uc_grid_midnight,
        hydro_units=args.hydro_units,
        force=args.force,
        emissions=not args.no_emissions,
        emission_price=args.emission_price,
        battery_no_loss_unchargeable=args.battery_no_loss_when_unchargeable,
        phase0_cycle_close=args.phase0_cycle_close,
        daily_cycle_reservoirs=args.daily_cycle_reservoirs,
        cascade_exclude_agreements=args.cascade_exclude_agreements,
        maule_daily_electric=args.maule_daily_electric,
        daily_drawdown=args.daily_drawdown,
        instructions=args.instructions,
        instructions_stages=args.instructions_stages,
        battery_self_discharge=args.battery_self_discharge,
        bess_energy_usage=args.bess_energy_usage,
        carbon_price_schedule=args.carbon_price_schedule,
        pollutant_prices=args.pollutant_prices,
        local_pollutants=args.local_pollutants,
        commune_map=args.commune_map,
        social_costs_file=args.social_costs_file,
        price_start_year=args.price_start_year,
        spill_om_cost=args.spill_om_cost,
        open_lines=tuple(args.open_line),
        boundary_mode=args.boundary_cuts_mode,
        boundary_cut_filter=args.boundary_cut_filter,
    )
    report = build_case(args.plp_case, args.output_dir, args.date, args.pcp_case, opts)
    for row in report["layout"]:
        print(
            f"phase {row['phase']:2d} {row['kind']:7s} {row['start'][:10]} -> "
            f"{row['end'][:10]}  stages={row['stages']} blocks={row['blocks']}"
        )
    for name, nm in report.get("overlay", {}).get("name_maps", {}).items():
        print(f"map {name:14s} {nm['matched']}/{nm['source']} ({nm['coverage']:.1%})")
    for note in report["notes"]:
        print(f"note: {note}")
    print(f"report: {args.output_dir / 'daily_build_report.json'}")
    if opts.method == "cascade":
        print(
            f"run: gtopt-daily run {args.output_dir} --stage all  "
            "(LP cascade SDDP, then the week as a monolithic MIP; "
            "or --stage sddp / --stage mip separately)"
        )
    return 0


def case_json(case: Path) -> Path:
    """The planning JSON of a built case directory (or *case* itself)."""
    if case.is_file():
        return case
    report = case / "daily_build_report.json"
    if report.is_file():
        name = json.loads(report.read_text(encoding="utf-8")).get("case_json")
        if name and (case / Path(name).name).is_file():
            return case / Path(name).name
    found = sorted(
        j
        for j in case.glob("*.json")
        if ".stage_" not in j.name
        and j.name not in ("daily_build_report.json", "coarsen_report.json")
        and not j.name.endswith("_sanitized.json")
        # the UC week sub-case of ``gtopt-daily uc`` (uc_<tag>.json)
        and not (j.parent / j.stem / "uc_info.json").is_file()
    )
    if len(found) != 1:
        raise FileNotFoundError(f"{case}: expected one planning JSON, found {found}")
    return found[0]


def run_stage_argv(args: argparse.Namespace) -> list[str]:
    """The run_gtopt argv of ``gtopt-daily run``."""
    argv = [str(case_json(args.case)), "--stage", args.stage]
    if args.cuts_from is not None:
        argv += ["--cuts-from", str(args.cuts_from)]
    if args.level:
        argv += ["--level", args.level]
    return argv + list(getattr(args, "run_gtopt_args", None) or [])


def _cmd_run(args: argparse.Namespace) -> int:
    from run_gtopt.main import main as run_main  # pylint: disable=import-outside-toplevel

    stages = ["sddp", "mip"] if args.stage == "all" else [args.stage]
    code = 0
    for stage in stages:
        stage_args = argparse.Namespace(**{**vars(args), "stage": stage})
        try:
            run_main(run_stage_argv(stage_args))
        except SystemExit as exc:
            code = (
                exc.code
                if isinstance(exc.code, int)
                else (0 if exc.code is None else 1)
            )
        if code != 0:
            return code
    return 0


def uc_options(args: argparse.Namespace) -> UcWeekOptions:
    """The :class:`UcWeekOptions` of ``gtopt-daily uc``."""
    return UcWeekOptions(
        hydrology=args.uc_hydrology,
        tag=args.tag,
        losses=args.uc_losses,
        level=args.level,
        cuts=args.uc_cuts,
        force=args.force,
        boundary_mode=args.uc_boundary_mode,
        cut_filter=args.uc_cut_filter,
        cut_scale=args.uc_cut_scale,
        battery_schedules=args.uc_battery_schedules,
        storage_integers=args.uc_storage_integers,
        seed_lossless=args.uc_seed_lossless,
        seed=args.uc_seed,
        solver=UcSolverOptions(
            solver=args.uc_solver,
            threads=args.uc_threads,
            algorithm=args.uc_algorithm,
            mip_lp_algorithm=args.uc_mip_lp_algorithm,
            mip_gap=args.uc_mip_gap,
            optimal_eps=args.uc_optimal_eps,
            feasible_eps=args.uc_feasible_eps,
            mip_start=args.uc_mip_start,
            relax_crossover=args.uc_relax_crossover,
            polish_crossover=args.uc_polish_crossover,
            polish_vertex=args.uc_polish_vertex,
        ),
    )


def _cmd_uc(args: argparse.Namespace) -> int:
    run = prepare_uc_week(case_json(args.case), args.sddp_results, uc_options(args))
    info = run.info
    print(f"staged: {run.staged_json}")
    print(f"summary: {json.dumps(info['summary'])}")
    print(f"cut scale: {info['cut_scale']['value']} ({info['cut_scale']['why']})")
    for note in info["notes"]:
        print(f"note: {note}")
    if "seed" in info:
        seed = info["seed"]
        print(
            f"seed of lossy: {seed['file']} "
            + (
                f"({seed['pending']})"
                if "pending" in seed
                else f"({seed['units_seeded']} units, {seed['rows']} rows)"
            )
        )
    extra = list(getattr(args, "run_gtopt_args", None) or [])
    for variant, argv in run.variants.items():
        print(f"run {variant}: gtopt {' '.join([*argv, *extra])}  (cwd {run.case_dir})")
    if not args.run:
        return 0
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.gtopt_binary import require_gtopt_binary

    codes = run_uc_week(
        run, require_gtopt_binary(args.gtopt), extra, threads=args.uc_threads
    )
    for variant, code in codes.items():
        print(f"{variant}: rc {code}, log {run.uc_dir / f'log_{variant}.txt'}")
    if run.seed_pending is not None and "pending" not in run.info["seed"]:
        seed = run.info["seed"]
        print(
            f"seed of lossy: {seed['file']} ({seed['units_seeded']} units, "
            f"{seed['rows']} rows)"
        )
    return next((c for c in codes.values() if c != 0), 0)


def _cmd_coarsen(args: argparse.Namespace) -> int:
    rep = coarsen_case(
        case_json(args.case),
        args.output_dir,
        args.week_blocks,
        week_mode=args.week_mode,
        workday_grid=args.workday_grid,
        holiday_grid=args.holiday_grid,
        day_types=args.day_types,
        chile_holidays=not args.no_holidays,
        holidays=tuple(args.holiday),
        name=args.name,
        force=args.force,
    )
    print(json.dumps(rep.to_json(), indent=1))
    return 0


def _cmd_compare(args: argparse.Namespace) -> int:
    from gtopt_daily.compare import (  # pylint: disable=import-outside-toplevel
        compare,
        published_end_volumes,
    )

    pub = published_end_volumes(args.pcp_solution) if args.pcp_solution else None
    rep = compare(
        args.daily_case, args.daily_results, args.pcp_case, args.pcp_results, pub
    )
    text = json.dumps(rep, indent=1, default=str)
    if args.output:
        args.output.write_text(text, encoding="utf-8")
    print(text)
    return 0


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    argv = sys.argv[1:] if argv is None else list(argv)
    rest: list[str] = []
    head = argv[: argv.index("--")] if "--" in argv else []
    if "run" in head or "uc" in head:
        # ``gtopt-daily run|uc CASE ... -- <run_gtopt / gtopt args>``
        cut = argv.index("--")
        argv, rest = argv[:cut], argv[cut + 1 :]
    args = parse_args_checked(build_parser(), argv)
    args.run_gtopt_args = rest
    logging.basicConfig(
        level=getattr(logging, str(args.log_level).upper(), logging.INFO),
        format="%(levelname)s %(name)s: %(message)s",
    )
    handlers = {
        "fetch": _cmd_fetch,
        "build": _cmd_build,
        "coarsen": _cmd_coarsen,
        "run": _cmd_run,
        "uc": _cmd_uc,
        "compare": _cmd_compare,
    }
    try:
        return handlers[args.cmd](args)
    except (ValueError, FileNotFoundError, FileExistsError) as exc:
        print(f"gtopt-daily: error: {exc}", file=sys.stderr)
        return 2

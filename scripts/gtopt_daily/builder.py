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
two-level cascade (design doc sections 4.2 / 4.3):

* ``L0_lp``: every phase LP (``continuous_phases = "all"``) — converges
  the water values;
* ``L1_week1_mip``: only phase 0 integer (``continuous_phases = "1:"``),
  inheriting every cut — the UC week as a MIP with the LP tail spliced
  through the cuts.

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
from typing import Any

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_daily.base import BaseCase, find_case_json, load_base
from gtopt_daily.calendar import Layout, LayoutOptions, build_layout
from gtopt_daily.emissions import add_emissions, unit_fuels
from gtopt_daily.names import load_aliases
from gtopt_daily.pcp_overlay import OverlayOptions, apply_overlay
from gtopt_daily.pmin_check import (
    DEFAULT_BATTERY_STANDING_LOSS,
    reconcile_battery_close,
    reconcile_initial_states,
    reconcile_pmin,
)
from gtopt_daily.resample import Resampler, make_resampler, resample_file

_LOG = logging.getLogger("gtopt_daily.builder")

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


@dataclass
class BuildOptions:
    """Everything ``gtopt-daily build`` can tune."""

    layout: LayoutOptions = field(default_factory=LayoutOptions)
    overlay: OverlayOptions = field(default_factory=OverlayOptions)
    method: str = "cascade"
    lp_iterations: int = 30
    mip_iterations: int = 3
    name: str | None = None
    aliases_file: Path | None = None
    force: bool = False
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

    def social_costs_on(self) -> bool:
        """True when a social price is asked for."""
        return self.carbon_price_schedule != "off" or self.local_pollutants != "off"


def _phase_apertures(base: BaseCase) -> list[list[int]]:
    """Aperture list of the base phase of every base stage."""
    sim = base.simulation
    n_st = len(sim["stage_array"])
    out: list[list[int]] = [[] for _ in range(n_st)]
    for ph in sim.get("phase_array", []):
        first = int(ph.get("first_stage", 0))
        count = int(ph.get("count_stage", n_st - first))
        for s in range(first, min(first + count, n_st)):
            out[s] = [int(a) for a in ph.get("apertures", [])]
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


def make_simulation(base: BaseCase, layout: Layout) -> dict[str, Any]:
    """The ``simulation`` section of the new case."""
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
        aps = [] if p_idx == 0 else ap_of_stage[int(base.hour_stage[first_hour])]
        phases.append(
            {
                "uid": p_idx + 1,
                "name": f"{st.kind}_{st.start:%Y%m%d}",
                "first_stage": first,
                "count_stage": count,
                "apertures": aps,
            }
        )
    out: dict[str, Any] = {}
    for k in ("annual_discount_rate",):
        if k in sim:
            out[k] = sim[k]
    out["block_array"] = blocks
    out["stage_array"] = stages
    out["phase_array"] = phases
    out["block_hour_map"] = "BlockHourMap/block_hour_map"
    for k in ("scenario_array", "scene_array", "aperture_array"):
        if k in sim:
            out[k] = copy.deepcopy(sim[k])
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


def make_options(base: BaseCase, opts: BuildOptions, out_name: str) -> dict[str, Any]:
    """``options`` of the new case: base options + the two-step cascade."""
    o = copy.deepcopy(base.data.get("options", {}))
    o["input_directory"] = "."
    o["output_directory"] = "results"
    mo = o.setdefault("model_options", {})
    if opts.method == "sddp":
        o["method"] = "sddp"
        mo["continuous_phases"] = "1:"
        o.setdefault("sddp_options", {})["max_iterations"] = opts.lp_iterations
        return o
    o["method"] = "cascade"
    mo.pop("continuous_phases", None)
    o["cascade_options"] = {
        "level_array": [
            {
                "uid": 1,
                "name": "L0_lp",
                "model_options": {"continuous_phases": "all"},
                "sddp_options": {"max_iterations": opts.lp_iterations},
            },
            {
                "uid": 2,
                "name": "L1_week1_mip",
                "model_options": {"continuous_phases": "1:"},
                "transition": {
                    "inherit_optimality_cuts": -1,
                    "inherit_cuts_missing_key": "skip_cut",
                },
                "sddp_options": {
                    "max_iterations": opts.mip_iterations,
                    "min_iterations": 1,
                },
            },
        ]
    }
    _LOG.debug("options for %s: %s", out_name, o)
    return o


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
        "copied_files": aux,
        "notes": notes,
    }
    n0 = 24 * opts.layout.phase0_days
    fuels_of_units: dict[str, tuple[dict[str, Any], float]] = {}
    if pcp_dir is not None:
        pcp_json = find_case_json(Path(pcp_dir))
        with pcp_json.open(encoding="utf-8") as fh:
            pcp = json.load(fh)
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

    case = {
        "options": make_options(base, opts, name),
        "simulation": make_simulation(base, layout),
        "system": system,
    }
    if opts.social_costs_on():
        report["social_costs"] = _apply_social_costs(case, day, opts, fuels_of_units)
    with (out_dir / f"{name}.json").open("w", encoding="utf-8") as fh:
        json.dump(case, fh, indent=1)
    with (out_dir / "daily_build_report.json").open("w", encoding="utf-8") as fh:
        json.dump(report, fh, indent=1, default=str)
    return report

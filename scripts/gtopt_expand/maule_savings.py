# -*- coding: utf-8 -*-

"""Maule 2025 savings/return agreement and DOH–Enel seasonal agreement.

Stage-2 helper of :class:`gtopt_expand.maule_agreement.MauleAgreement`.
It turns the optional ``agreements`` block of the canonical Maule
configuration into a template context for ``maule_savings.tson`` /
``maule_savings.tampl``.  Those mechanisms operate ALONGSIDE the 1947
Convenio + DGA Res. 105 model; with no ``agreements`` block nothing is
emitted and the case is unchanged.

Sources (design: ``docs/irrigation/analysis/maule_savings_2025_design.md``):

* Acuerdo para la Optimización de la Distribución de las Aguas
  Colbún – Pehuenche – JVRM 1ª Sección, 2025-08-29 (2025–2035):
  savings Sep–Nov/Dec (×0.98, rainy days excluded, Colbún spills
  deducted, cap ≤ 250 hm³, ≥ 50 hm³ room in Colbún), return Dec/Jan–
  Mar/Apr (≤ a yearly % of the Res. 105 curve, total ≤ the curve), no
  carry-over after 30 Apr, the parallel "Volumen Pehuenche" account
  (§4.c), the deficit caps when Laguna del Maule holds < 800 hm³ on
  1 Sep (§4.b) and the Colbún level ≥ 422.3 m by 1 Oct net of the
  savings (§6).
* Acuerdo de Operación Porción Superior Laguna del Maule 2024-2025,
  DOH – Enel Generación Chile (CEN letter OP 030-26): ordinary
  generation volume (120 hm³ Apr–Dec 2025) and a mixed-use volume
  supplied from Laguna La Invernada (15 hm³ Feb + 30 hm³ Mar 2026)
  that is never an economía in Laguna del Maule.  Seasonal: one record
  per season.

All volumes hm³, flows m³/s.  Months are English names (full or 3-letter).
"""

from __future__ import annotations

import calendar
import functools
import logging
from collections.abc import Callable, Iterable
from typing import Any

from gtopt_expand.colbun_reach import (
    DEFAULT_SUBSTEPS,
    REACHABILITY_MODES,
    colbun_volume_ub,
    reachable_rhs,
    seepage_flow,
)

_logger = logging.getLogger(__name__)

HM3_PER_M3S_H = 0.0036
# Shortfall step of an exogenous trajectory [$/hm3 per remaining stage].
DEFAULT_SHORTFALL_PENALTY = 1.0e7

MONTHS = [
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
]

#: Res. 105 monthly maximum as quoted by the 2025 agreement (§4.a).
DEFAULT_RES105_CURVE = {
    "sep": 60.0,
    "oct": 140.0,
    "nov": 180.0,
    "dec": 200.0,
    "jan": 200.0,
    "feb": 180.0,
    "mar": 120.0,
    "apr": 80.0,
}
#: Maximum consigna under deficit when Laguna del Maule < 800 hm³ (§4.b).
DEFAULT_DEFICIT_CAPS = {
    "oct": 100.0,
    "nov": 130.0,
    "dec": 170.0,
    "jan": 170.0,
    "feb": 150.0,
    "mar": 100.0,
    "apr": 60.0,
}
#: "Volumen Pehuenche" seasonal factors (§4.c).
DEFAULT_PEHUENCHE_FACTORS = {
    "sep": 0.7,
    "oct": 0.7,
    "nov": 0.7,
    "dec": 0.7,
    "jan": 1.0,
    "feb": 1.0,
    "mar": 1.0,
    "apr": 1.0,
}
DEFAULT_PEHUENCHE_SHARES = {"melado": 0.1265, "cmna": 0.1097}
DEFAULT_SEASON = {
    "saving_months": ["sep", "oct", "nov"],
    # A25: the savings may be used up to 30 April (expiry in May).
    "return_months": ["jan", "feb", "mar", "apr"],
}
#: Fallbacks of the unserved-irrigation costs [USD/(m3/s*h)] when a
#: hand-authored config omits them: CEN PLP November 2026 plpmaulen.dat
#: ("Costo Riego no servido Conv Maule & Res 105": 600 / 400).  A
#: converted case always carries its own values.
DEFAULT_COSTO_RIEGO_NS_MAULE = 600.0
DEFAULT_COSTO_RIEGO_NS_RES105 = 400.0

#: Colbún level of A25 §6 (target on 1 Oct) and of the Pehuenche 1.6 gate.
COLBUN_LEVEL_M = 422.3


def colbun_volume_at(curve: dict[str, Any], elevation: float) -> float:
    """Volume [hm3] at *elevation* [m.s.n.m.] of a cubic elevation-volume
    curve ``{"coefficients": [c3, c2, c1, c0]}`` (V = c3 h^3 + c2 h^2 +
    c1 h + c0) valid on ``[h_min, h_max]`` when given."""
    coeffs = [float(c) for c in curve.get("coefficients") or []]
    if len(coeffs) != 4:
        raise ValueError(
            "maule savings: elevation_volume_curve needs 4 coefficients"
            " [c3, c2, c1, c0]"
        )
    lo, hi = curve.get("h_min"), curve.get("h_max")
    if (lo is not None and elevation < float(lo)) or (
        hi is not None and elevation > float(hi)
    ):
        raise ValueError(
            f"maule savings: {elevation:g} m.s.n.m. outside the Colbún curve"
            f" range [{lo}, {hi}]"
        )
    c3, c2, c1, c0 = coeffs
    return ((c3 * elevation + c2) * elevation + c1) * elevation + c0


def colbun_level_config(sav: dict[str, Any]) -> dict[str, Any]:
    """``colbun_level`` with ``volume_422_3`` filled from the Colbún
    ``elevation_volume_curve`` when only the curve is given (an explicit
    ``volume_422_3`` wins)."""
    lcfg = dict(sav.get("colbun_level") or {})
    curve = lcfg.get("elevation_volume_curve")
    if lcfg.get("volume_422_3") is None and isinstance(curve, dict):
        lcfg["volume_422_3"] = round(colbun_volume_at(curve, COLBUN_LEVEL_M), 3)
    return lcfg


#: Volume-flag scale of the 1 Sep Laguna del Maule snapshot.
SNAPSHOT_FLAG = 100.0
#: Upper bound [m³/s] of the spill-deduction columns when the case
#: gives no Colbún spill capacity.
DEFAULT_SPILL_FMAX = 5000.0
#: ``savings_seepage`` modes.  ``none`` (default): A25 §4.2 already
#: multiplies each day's saving by 0.98 "para reflejar las pérdidas por
#: evaporación e infiltración", so a seepage debit on top would count
#: the losses twice.  ``proportional``: opt-in, the savings bear their
#: stage-start share of Colbún's LP seepage (design §3.2d).
SEEPAGE_MODES = ("none", "proportional")
#: ``savings_accumulation``: ``max_allowed`` (default, the conservative
#: electrical planning assumption: the irrigators save the most the
#: agreement allows), ``user_schedule``, ``none``, ``optimised`` (the LP
#: chooses, the earlier behaviour).
ACCUMULATION_MODES = ("max_allowed", "user_schedule", "none", "optimised")
#: ``savings_near_term``: ``assumed`` (worst case) | ``reported``.
NEAR_TERM_MODES = ("assumed", "reported")


def month_number(token: Any) -> int:
    """Return the calendar month number (1..12) of a name or number."""
    if isinstance(token, int) and 1 <= token <= 12:
        return token
    key = str(token).strip().lower()
    if key.isdigit() and 1 <= int(key) <= 12:
        return int(key)
    for idx, name in enumerate(MONTHS):
        if key in (name, name[:3]):
            return idx + 1
    raise ValueError(f"unknown month {token!r}")


def _month_map(
    raw: dict[str, Any] | None, default: dict[str, float]
) -> dict[int, float]:
    """Month-keyed dict → {month number: value} (missing months → 0)."""
    src = default if raw is None else raw
    return {month_number(k): float(v) for k, v in src.items()}


def _year_month(token: str) -> tuple[int, int]:
    """Parse ``YYYY-MM``."""
    try:
        year_s, month_s = str(token).split("-")
        year, month = int(year_s), int(month_s)
    except ValueError as exc:
        raise ValueError(f"expected YYYY-MM, got {token!r}") from exc
    if not 1 <= month <= 12:
        raise ValueError(f"expected YYYY-MM, got {token!r}")
    return year, month


def _round(value: Any) -> Any:
    """Round floats (and tuples of floats) to 10 decimals for the PAMPL."""
    if isinstance(value, float):
        return round(value, 10)
    if isinstance(value, tuple):
        return tuple(_round(v) for v in value)
    return value


def _group(pairs: Iterable[tuple[Any, int]]) -> list[dict[str, Any]]:
    """Group stage uids by (rounded) value, preserving first-seen order."""
    groups: dict[Any, list[int]] = {}
    for value, uid in pairs:
        groups.setdefault(_round(value), []).append(uid)
    return [{"value": v, "stages": uids} for v, uids in groups.items()]


def domain(stages: Iterable[int]) -> str:
    """PAMPL ``for(stage in {...})`` clause."""
    return "for(stage in {" + ", ".join(str(s) for s in stages) + "})"


class MauleAgreements2025:
    """Builds the template context of the 2025 Maule agreements.

    Args:
        cfg: Canonical Maule configuration (``maule.json``) carrying an
            ``agreements`` block (see the design document).
        stages: Effective stage list (dicts with ``number``, ``month``
            and optionally ``duration`` [h]).
        to_tb: Converter of per-stage values to a FlowRight/VolumeRight
            ``TBRealFieldSched`` (``MauleAgreement._to_tb_sched``).
        hard_first: ``rules_mode = hard_first`` (owner 2026-12-06): the
            rows the agreement texts make binding are HARD (no penalty)
            and clipped only where the data prove them undeliverable;
            targets that are not obligations are dropped (see
            :meth:`_hard_first_note`).  ``False`` = the earlier output.
        report: Decision log (one dict per rule) appended to under
            ``hard_first``.
        split_cost: Tie-breaker [$/(m³/s·h)] that replaces the shortfall
            step on a trajectory the hard-first screen cannot prove
            deliverable.
        balance_cost: ``irrigation_sign_form = balance_cost``: the A25 §6
            1 Oct Colbún level row is written without the savings STATE
            (see :meth:`_level_flow_form`), so the balance keeps the
            sign of a reservoir.  ``False`` = the earlier output.
    """

    def __init__(  # noqa: PLR0913
        self,
        cfg: dict[str, Any],
        stages: list[dict[str, Any]],
        to_tb: Callable[[list[float]], Any],
        *,
        hard_first: bool = False,
        report: list[dict[str, Any]] | None = None,
        split_cost: float = 0.1,
        balance_cost: bool = False,
    ):
        self._hard_first = hard_first
        self._balance_cost = balance_cost
        self._split_cost = float(split_cost)
        #: saving-stage uid -> static §4.b deficit cap [m³/s] (hard_first)
        self._dep_caps: dict[int, float] = {}
        self._report: list[dict[str, Any]] = report if report is not None else []
        self._cfg = cfg
        self._agr: dict[str, Any] = dict(cfg.get("agreements") or {})
        self._stages = stages
        self._to_tb = to_tb
        self._months = [int(s.get("month", 1)) for s in stages]
        self._uids = [int(s.get("number", i + 1)) for i, s in enumerate(stages)]
        self._years = self._calendar_years()
        self._cap_reports: list[dict[str, Any]] = []
        self._seep: dict[str, Any] | None = None
        #: hard-fixed physical savings return out of Colbún [m³/s] per
        #: stage (mandatory release of the 422.3 m reachability bound)
        self._ret_fixed: list[float] | None = None
        self._spill_slack_cost = 1000.0
        self._return_option = str(
            (cfg.get("irrigation_variant") or {}).get("maule_savings_return", "hard")
        )
        #: hard-fixed deposit credit [hm³] per stage (the savings balance
        #: the 422.3 m rule deducts, provably present)
        self._dep_credit: list[float] | None = None
        self._lam: list[float] = []

    # ------------------------------------------------------------ calendar
    def _calendar_years(self) -> list[int | None]:
        first = self._agr.get("first_stage_year")
        if first is None:
            return [None] * len(self._stages)
        year = int(first)
        years: list[int | None] = []
        prev = None
        for month in self._months:
            if prev is not None and month < prev:
                year += 1
            years.append(year)
            prev = month
        return years

    def _stage_hours(self, idx: int) -> float:
        dur = self._stages[idx].get("duration")
        return float(dur) if dur else 1.0

    # ------------------------------------------------------------ enabled
    @property
    def savings_cfg(self) -> dict[str, Any] | None:
        """The savings block when enabled, else ``None``."""
        sav = self._agr.get("savings_2025")
        if isinstance(sav, dict) and sav.get("enabled", False):
            return sav
        return None

    @property
    def doh_cfg(self) -> dict[str, Any] | None:
        """The DOH–Enel block when enabled, else ``None``."""
        doh = self._agr.get("doh_enel_upper_portion")
        if isinstance(doh, dict) and doh.get("enabled", False):
            return doh
        return None

    # ------------------------------------------------------------ seasons
    def _savings_season(self, sav: dict[str, Any], idx: int) -> dict[str, Any] | None:
        """Season record (merged with ``default``) of stage *idx*."""
        seasons = dict(sav.get("seasons") or {})
        year = self._years[idx]
        record = None
        if year is not None:
            season_year = year if self._months[idx] >= 9 else year - 1
            record = seasons.get(str(season_year))
        named = [k for k in seasons if k != "default"]
        if named and self._years[idx] is None:
            raise ValueError(
                "maule savings: seasons keyed by year need 'first_stage_year'"
            )
        base = seasons.get("default")
        if record is None and base is None:
            return None
        merged: dict[str, Any] = dict(DEFAULT_SEASON)
        merged.update(base or {})
        merged.update(record or {})
        return merged

    # ------------------------------------------------------------ savings
    def _savings_context(self, sav: dict[str, Any]) -> dict[str, Any]:  # noqa: PLR0914
        cfg = self._cfg
        curve = _month_map(sav.get("res105_curve"), DEFAULT_RES105_CURVE)
        loss = float(sav.get("loss_factor", 0.98))
        rain = _month_map(sav.get("rain_day_fraction"), {})
        max_volume = float(sav.get("max_volume", 250.0))
        room = float(sav.get("room_guarantee", 50.0))
        expiry = month_number(sav.get("expiry_month", "may"))
        if expiry not in (5, 6, 7, 8):
            raise ValueError(
                "maule savings: expiry_month must be May..August (the balance"
                " has to be zero before the next saving season)"
            )
        spill_on = bool(sav.get("spill_deduction", True))
        if spill_on and not cfg.get("colbun_has_spill", True):
            _logger.warning(
                "maule savings: reservoir %r has no spill column — the Colbún"
                " spill deduction is NOT applied.",
                cfg.get("central_colbun"),
            )
            spill_on = False
        spill_fmax = float(cfg.get("colbun_spill_fmax") or DEFAULT_SPILL_FMAX)
        valor = float(cfg.get("valor_riego_res105", 0.0) or 0.0)
        spill_cost = float(
            sav.get("spill_slack_cost") or (valor if valor > 0 else 1000.0)
        )
        self._spill_slack_cost = spill_cost

        n = len(self._stages)
        dep_fmax = [0.0] * n
        ret_fmax = [0.0] * n
        emax = [0.0] * n
        spill_fm = [0.0] * n
        dep_curve: list[tuple[float, int]] = []
        ret_curve: list[tuple[float, int]] = []
        lam: list[tuple[float, int]] = []
        room_rows: list[tuple[float, int]] = []
        saving_stages: list[int] = []
        return_stages: list[int] = []
        seasons: list[dict[str, Any] | None] = []
        plan: list[dict[str, Any]] = []
        prev_saving = False
        for i in range(n):
            month, uid = self._months[i], self._uids[i]
            season = self._savings_season(sav, i)
            seasons.append(season)
            if season is None:
                prev_saving = False
                continue
            sm = {month_number(m) for m in season["saving_months"]}
            rm = {month_number(m) for m in season["return_months"]}
            if sm & rm:
                raise ValueError(
                    "maule savings: a month cannot be both a saving and a"
                    f" return month ({sorted(sm & rm)})"
                )
            volume = min(float(season.get("volume", max_volume)), max_volume)
            emax[i] = volume
            if month in sm:
                dep_fmax[i] = curve.get(month, 0.0)
                saving_stages.append(uid)
                target = season.get("target_volume")
                if target is not None:
                    if prev_saving and plan:
                        plan[-1]["stage"] = uid  # same window: move to its end
                    else:
                        plan.append(
                            {"stage": uid, "volume": _round(min(float(target), volume))}
                        )
                dep_curve.append((curve.get(month, 0.0), uid))
                lam.append((loss * (1.0 - rain.get(month, 0.0)), uid))
                if room > 0.0:
                    room_rows.append((min(room, volume), uid))
                if spill_on:
                    spill_fm[i] = spill_fmax
            prev_saving = month in sm
            if month in rm:
                pct = season.get("return_pct")
                if pct is None:
                    raise ValueError(
                        "maule savings: season has return months but no 'return_pct'"
                    )
                ret_fmax[i] = float(pct) * curve.get(month, 0.0)
                return_stages.append(uid)
                ret_curve.append((curve.get(month, 0.0), uid))

        self._seep = self._seepage_setup(sav)
        self._lam = [loss * (1.0 - rain.get(m, 0.0)) for m in self._months]
        traj = self._trajectories(sav, seasons, dep_fmax, ret_fmax, loss, rain, curve)
        self._apply_actuals(sav, traj, expiry, loss, rain, seasons)
        seepage = self._seepage_context(sav, traj, seasons, expiry, loss, rain)
        if traj["accumulation_exogenous"]:
            plan = []  # the deposit schedule replaces the planned-saving row
        if self._hard_first and plan:
            # A25: the plan agreed before 31 Aug caps the season's saving
            # ("Volumen de Ahorro Final <= the agreed volume", hard through
            # the account's emax); the irrigators are not obliged to save
            # it, so the penalised floor row is not a rule.
            self._hard_first_note(
                "maule_savings_plan",
                "maule_ahorro_plan",
                "dropped",
                "planned saving is a cap (emax), not an obligation (A25 §4.a)",
            )
            plan = []

        vmax = cfg.get("colbun_vmax")
        room_groups = []
        if room_rows:
            if vmax is None:
                _logger.warning(
                    "maule savings: no Colbún vmax known — the %g hm3 room"
                    " guarantee is NOT applied.",
                    room,
                )
            elif self._balance_cost:
                # balance_cost: no room row.  V_colbun - S <= vmax - 50 is
                # an upper bound on Colbún tightening with V, met in the LP
                # only through the priced undeducted spill (cost rising
                # with V: wrong-sign Colbún cuts).  The savings S lie
                # inside V, so vmax already bounds them physically; a
                # deposit that does not fit spills and is deducted (§4.a
                # 3°).  The 50 hm3 cupo (§4.a 4°) is Colbún's commitment,
                # screened, not a row.
                self._hard_first_note(
                    "maule_savings_room",
                    "maule_ahorro_cupo_colbun",
                    "dropped",
                    f"balance_cost: the {room:g} hm3 cupo is not a row (S is"
                    " inside V, vmax bounds it; a full Colbún spills and the"
                    " spill is deducted, §4.a 3°)",
                )
            else:
                room_groups = _group((float(vmax) - r, uid) for r, uid in room_rows)

        ctx: dict[str, Any] = {
            # balance_cost: free disposal at the season cap (§4.a 4°: a
            # larger saving "se ajustará a dicho valor"), so a forced
            # deposit never makes a high balance infeasible.
            "forfeit": self._balance_cost,
            "dep_fmax": self._to_tb(dep_fmax),
            "ret_fmax": self._to_tb(ret_fmax),
            "emax": self._to_tb(emax),
            "vr_fmax": max(
                max(ret_fmax, default=0.0) + max(spill_fm, default=0.0), 1.0
            ),
            "eini": self._initial_balance(sav, expiry),
            "expiry_month": MONTHS[expiry - 1],
            "saving_stages": saving_stages,
            "return_stages": return_stages,
            "saving_domain": domain(saving_stages) if saving_stages else None,
            "return_domain": domain(return_stages) if return_stages else None,
            "dep_curve_groups": self._with_domain(_group(dep_curve)),
            "ret_curve_groups": self._with_domain(_group(ret_curve)),
            "lam_groups": self._with_domain(_group(lam)),
            "room_groups": self._with_domain(room_groups),
            "spill": spill_on and bool(saving_stages),
            "spill_fmax": self._to_tb(spill_fm),
            "spill_cost": spill_cost,
            "plan": plan,
            "plan_penalty": _round(
                float(
                    sav.get("plan_penalty")
                    or float(
                        cfg.get("costo_riego_ns_maule") or DEFAULT_COSTO_RIEGO_NS_MAULE
                    )
                    / HM3_PER_M3S_H
                )
            ),
        }
        deficit = self._deficit_context(sav, curve, set(saving_stages))
        if deficit:
            self._dep_caps = {
                uid: float(grp["cap"])
                for grp in deficit["groups"]
                if grp["saving"]
                for uid in grp["stages"]
            }
        fin = self._finish_trajectories(traj)
        ctx.update(fin)
        ctx["res105_room"] = self._res105_room(fin, dep_curve, ret_curve)
        ctx["dep_mandatory"] = {
            uid: self._fixed_rate(fin.get("dep_fmin"), i)
            for i, uid in enumerate(self._uids)
            if uid in {u for _, u in dep_curve}
        }
        ctx["vr_fmax"] = max(
            ctx["vr_fmax"],
            fin["vr_rate_max"]
            + max(spill_fm, default=0.0)
            + (seepage["fmax_max"] if seepage else 0.0),
        )
        ctx["seepage"] = seepage
        ctx["seepage_mode"] = "proportional" if seepage else "none"
        ctx["deficit"] = deficit
        ctx["accumulation"] = traj["accumulation"]
        ctx["near_term"] = sav.get("near_term")
        ctx["level"] = self._level_context(sav, seasons)
        if self._balance_cost and ctx["level"]:
            ctx["level"]["flow_form"] = self._level_flow_form(
                ctx["level"], seasons, float(ctx["eini"]), expiry
            )
        ctx["pehuenche"] = self._pehuenche_context(sav, seasons, rain, ret_fmax, expiry)
        return ctx

    # ------------------------------------------------- usage trajectories
    def _runs(self, seasons: list[dict[str, Any] | None], key: str) -> list[list[int]]:
        """Contiguous runs of stage indices whose month is in ``season[key]``."""
        runs: list[list[int]] = []
        prev: int | None = None
        for i, season in enumerate(seasons):
            months = (
                {month_number(m) for m in season[key]} if season is not None else set()
            )
            if self._months[i] in months:
                if prev is not None and prev == i - 1 and runs:
                    runs[-1].append(i)
                else:
                    runs.append([i])
                prev = i
        return runs

    def _profile_rates(  # noqa: PLR0913
        self,
        run: list[int],
        season: dict[str, Any],
        profile: str,
        total: float,
        schedule: dict[str, Any] | None,
        unit: str,
        cap: list[float],
        beyond: list[tuple[tuple[int, int] | None, float, float]] | None = None,
        proj: dict[tuple[int, int], float] | None = None,
    ) -> list[float]:
        """Per-stage rate [m3/s] of one window under a preset profile."""
        hours = [self._stage_hours(i) for i in run]
        if profile == "res105_pct":
            return [cap[i] for i in run]
        if profile == "max_allowed":
            # the most the agreement allows: each month at its cap, in
            # calendar order, until the credited (x0.98) volume fills the
            # room left under the season cap (250 hm3)
            left, out = max(total, 0.0), []
            for i, h in zip(run, hours):
                lam = self._lam[i] if i < len(self._lam) else 1.0
                full = cap[i] * h * HM3_PER_M3S_H * lam
                take = min(full, left)
                left -= take
                out.append(take / (lam * h * HM3_PER_M3S_H) if lam * h > 0 else 0.0)
            if left <= 1e-9 and any(r < cap[i] - 1e-9 for i, r in zip(run, out)):
                _logger.info(
                    "maule savings: max_allowed accumulation reaches the season"
                    " cap (%.4g hm3) in stages %s",
                    total,
                    [self._uids[i] for i in run],
                )
            return out
        if profile == "level":
            return self._level_net(run, total, cap, beyond, proj)[0]
        months: list[int] = []
        for i in run:
            if self._months[i] not in months:
                months.append(self._months[i])
        if profile == "uniform":
            weights = dict.fromkeys(months, 0.0)
            for i, h in zip(run, hours):
                weights[self._months[i]] += h
            month_vol = {
                m: total * w / sum(weights.values()) for m, w in weights.items()
            }
        elif profile == "front_loaded":
            raw = {m: float(len(months) - j) for j, m in enumerate(months)}
            month_vol = {m: total * w / sum(raw.values()) for m, w in raw.items()}
        elif profile == "schedule":
            if not schedule:
                raise ValueError(
                    "maule savings: profile 'schedule' needs a schedule"
                    " ({month: value}) in the season or the savings block"
                )
            sched = _month_map(schedule, {})
            if unit == "m3s":
                return [float(sched.get(self._months[i], 0.0)) for i in run]
            if unit != "hm3":
                raise ValueError("maule savings: schedule_unit must be hm3|m3s")
            month_vol = {m: float(sched.get(m, 0.0)) for m in months}
        else:
            raise ValueError(
                f"maule savings: unknown profile {profile!r} (level,"
                " res105_pct, uniform, front_loaded, schedule)"
            )
        month_hours: dict[int, float] = {}
        for i, h in zip(run, hours):
            month_hours[self._months[i]] = month_hours.get(self._months[i], 0.0) + h
        del season
        return [
            month_vol.get(self._months[i], 0.0)
            / (month_hours[self._months[i]] * HM3_PER_M3S_H)
            if month_hours[self._months[i]] > 0.0
            else 0.0
            for i in run
        ]

    def _beyond_horizon(
        self, run: list[int], season: dict[str, Any] | None, cap_of: Any
    ) -> list[tuple[tuple[int, int] | None, float, float]]:
        """(key, hours, cap) of window months after the horizon's end."""
        last = run[-1]
        if season is None or last != len(self._stages) - 1:
            return []
        window = [month_number(m) for m in season.get("return_months", [])]
        if self._months[last] not in window:
            return []
        after = window[window.index(self._months[last]) + 1 :]
        year = self._years[last]
        out: list[tuple[tuple[int, int] | None, float, float]] = []
        for month in after:
            if year is None:
                key, days = None, calendar.monthrange(2001, month)[1]  # non-leap
            else:
                year_m = year + 1 if month < self._months[last] else year
                key, days = (year_m, month), calendar.monthrange(year_m, month)[1]
            out.append((key, 24.0 * days, cap_of(month)))
        return out

    def _level(  # noqa: PLR0912, PLR0914
        self,
        run: list[int],
        total: float,
        cap: list[float],
        beyond: list[tuple[tuple[int, int] | None, float, float]] | None = None,
        proj: dict[tuple[int, int], float] | None = None,
        report: bool = True,
    ) -> tuple[list[float], list[int], list[float]]:
        """Projections first, then one constant rate over the rest.

        The window is ``run`` plus its months after the horizon
        (``beyond``: (key, hours, cap)), so a horizon that ends before
        30 April still sees the agreement-wide rate.

        1. Months with a projection (``proj``: (year, month) -> hm3) take
           it at one constant rate, clipped to the cap; projections are
           truncated by whole months in calendar order once they exceed
           ``total`` (reported).
        2. The rest of ``total`` is levelled over the months without a
           projection, water-filling under the caps.

        Returns the rates of ``run``, the stage uids where a cap binds
        and the rates of the whole window (``run`` + ``beyond``).
        """
        items: list[tuple[tuple[int, int] | None, float, float, int]] = [
            (self._ym(i), self._stage_hours(i), cap[i], i) for i in run
        ]
        items += [(key, h, c, -1) for key, h, c in (beyond or [])]
        rates = [0.0] * len(items)
        left = max(total, 0.0)
        capped: list[int] = []
        projected: set[int] = set()
        if proj:
            keys: list[tuple[int, int]] = []
            for key, *_ in items:
                if key is not None and key in proj and key not in keys:
                    keys.append(key)
            truncated: list[tuple[int, int]] = []
            for key in keys:
                idx = [k for k, item in enumerate(items) if item[0] == key]
                hours = sum(items[k][1] for k in idx)
                vol = min(proj[key], left)
                if vol < proj[key] - 1e-9:
                    truncated.append(key)
                rate = vol / (hours * HM3_PER_M3S_H) if hours > 0.0 else 0.0
                for k in idx:
                    r = min(rate, items[k][2])
                    if r < rate - 1e-9 and items[k][3] >= 0:
                        capped.append(self._uids[items[k][3]])
                    rates[k] = r
                    left -= r * items[k][1] * HM3_PER_M3S_H
                    projected.add(k)
            if truncated and report:
                _logger.warning(
                    "maule savings: return projections exceed the remaining"
                    " balance (%.4g hm3) — truncated in %s",
                    total,
                    [f"{y}-{m:02d}" for y, m in truncated],
                )
                self._cap_reports.append(
                    {"prefix": "projection_truncated", "months": truncated}
                )
        free = [k for k in range(len(items)) if k not in projected]
        left = max(left, 0.0)
        while free:
            hours = sum(items[k][1] for k in free)
            q = left / (hours * HM3_PER_M3S_H) if hours > 0.0 else 0.0
            bound = [k for k in free if items[k][2] < q - 1e-12]
            if not bound:
                for k in free:
                    rates[k] = q
                break
            for k in bound:
                rates[k] = items[k][2]
                left -= items[k][2] * items[k][1] * HM3_PER_M3S_H
                free.remove(k)
                if items[k][3] >= 0:
                    capped.append(self._uids[items[k][3]])
        return rates[: len(run)], capped, rates

    def _seepage_frac(self, hours: float) -> float:
        """Share of the savings balance debited as seepage in *hours*."""
        if self._seep is None:
            return 0.0
        return float(self._seep["k"]) * hours * HM3_PER_M3S_H

    def _walk_debit(
        self, start: float, rates: list[float], hours: list[float]
    ) -> float:
        """Seepage debited [hm3] while *rates* draw *start* down."""
        bal, debit = max(start, 0.0), 0.0
        for rate, h in zip(rates, hours):
            d = bal * self._seepage_frac(h)
            debit += d
            bal = max(bal - d - rate * h * HM3_PER_M3S_H, 0.0)
        return debit

    def _level_net(
        self,
        run: list[int],
        total: float,
        cap: list[float],
        beyond: list[tuple[tuple[int, int] | None, float, float]] | None = None,
        proj: dict[tuple[int, int], float] | None = None,
    ) -> tuple[list[float], list[int]]:
        """``_level`` with the window's own seepage debit set aside.

        With ``savings_seepage: proportional`` the balance also pays
        its seepage share while it is being returned, so the level rate
        is the one that, net of that debit, empties the account at
        30 April: a fixed point ``T = total - debit(level(T))``.  The
        debit falls as the rate rises, with a slope far below 1, so the
        iteration contracts.
        """
        if self._seep is None:
            rates, capped, _ = self._level(run, total, cap, beyond, proj)
            return rates, capped
        hours = [self._stage_hours(i) for i in run]
        hours += [h for _, h, _ in beyond or []]
        net = max(total, 0.0)
        for _ in range(200):
            full = self._level(run, net, cap, beyond, proj, report=False)[2]
            new = max(total - self._walk_debit(total, full, hours), 0.0)
            if abs(new - net) <= 1e-10 * max(total, 1.0):
                net = new
                break
            net = new
        rates, capped, _ = self._level(run, net, cap, beyond, proj)
        return rates, capped

    def _trajectory(  # noqa: PLR0913
        self,
        sav: dict[str, Any],
        seasons: list[dict[str, Any] | None],
        key: str,
        prefix: str,
        cap: list[float],
        total_of: Any,
        default_profile: str,
        start_balance: float | None = None,
        cap_of: Callable[[dict[str, Any], int], float] | None = None,
        proj: dict[tuple[int, int], float] | None = None,
    ) -> tuple[list[float], list[float]]:
        """Soft-fixed rate schedule and its time-ordered shortfall cost."""
        n = len(self._stages)
        rate = [0.0] * n
        fcost = [0.0] * n
        step = float(sav.get("shortfall_penalty", DEFAULT_SHORTFALL_PENALTY))
        clipped = False
        for run in self._runs(seasons, key):
            season = seasons[run[0]] or {}
            profile = str(
                season.get(f"{prefix}_profile")
                or sav.get(f"{prefix}_profile")
                or default_profile
            )
            schedule = season.get(f"{prefix}_schedule") or sav.get(f"{prefix}_schedule")
            unit = str(season.get("schedule_unit") or sav.get("schedule_unit") or "hm3")
            total = total_of(season, run)
            if prefix == "deposit":
                if run[0] == 0 and start_balance is not None:
                    # already accumulated this season counts to the cap
                    total = max(total - start_balance, 0.0)
            elif run[0] == 0 and start_balance is not None:
                # the window is already open at stage 1: what can be used
                # is the known stage-1 balance, not the season plan
                total = start_balance
            elif prefix == "return" and self._seep is not None:
                # seepage debited between the end of the saving and the
                # start of the return window (e.g. December)
                j = run[0] - 1
                while j >= 0 and seasons[j] is not None:
                    if self._months[j] in {
                        month_number(m) for m in (seasons[j] or {})["saving_months"]
                    }:
                        break
                    total *= 1.0 - self._seepage_frac(self._stage_hours(j))
                    j -= 1
            beyond = (
                self._beyond_horizon(run, season, functools.partial(cap_of, season))
                if cap_of is not None
                else []
            )
            rates = self._profile_rates(
                run, season, profile, total, schedule, unit, cap, beyond, proj
            )
            if profile == "level":
                bound = self._level_net(run, total, cap, beyond, proj)[1]
                if bound:
                    _logger.warning(
                        "maule savings: the %s cap binds in stages %s — the"
                        " level rate is re-levelled over the other stages of"
                        " the window.",
                        prefix,
                        bound,
                    )
                    self._cap_reports.append({"prefix": prefix, "stages": bound})
            for k, (i, r) in enumerate(zip(run, rates)):
                if r > cap[i] + 1e-9:
                    clipped = True
                r = min(max(r, 0.0), cap[i])
                rate[i] = r
                # Shortfall is cheaper the later it falls: the LP takes
                # what the balance allows in calendar order and cannot
                # move withdrawals between stages for power-system value.
                fcost[i] = step * HM3_PER_M3S_H * float(len(run) - k)
        if clipped:
            _logger.warning(
                "maule savings: the %s schedule exceeds the agreement cap in"
                " some stages and is clipped to it.",
                prefix,
            )
        return rate, fcost

    def _trajectories(  # noqa: PLR0913
        self,
        sav: dict[str, Any],
        seasons: list[dict[str, Any] | None],
        dep_fmax: list[float],
        ret_fmax: list[float],
        loss: float,
        rain: dict[int, float],
        curve: dict[int, float] | None = None,
    ) -> dict[str, Any]:
        """Exogenous usage trajectories (design decision, §3.2)."""
        ret_mode = str(sav.get("return_mode", "exogenous"))
        release = str(sav.get("return_release", "physical"))
        if release not in ("physical", "accounting"):
            raise ValueError(
                "maule savings: return_release must be physical|accounting,"
                f" got {release!r}"
            )
        accumulation = sav.get("savings_accumulation")
        if accumulation is None:
            # legacy switch (still honoured): accumulation_mode
            legacy = sav.get("accumulation_mode")
            if legacy not in (None, "optimised", "exogenous"):
                raise ValueError(
                    "maule savings: accumulation_mode must be exogenous|optimised,"
                    f" got {legacy!r}"
                )
            accumulation = (
                "max_allowed"
                if legacy is None
                else ("optimised" if legacy == "optimised" else "legacy_exogenous")
            )
        accumulation = str(accumulation)
        if accumulation not in (*ACCUMULATION_MODES, "legacy_exogenous"):
            raise ValueError(
                "maule savings: savings_accumulation must be"
                f" {'|'.join(ACCUMULATION_MODES)}, got {accumulation!r}"
            )
        acc_mode = "optimised" if accumulation == "optimised" else "exogenous"
        for name, mode in (("return_mode", ret_mode), ("accumulation_mode", acc_mode)):
            if mode not in ("exogenous", "optimised"):
                raise ValueError(
                    f"maule savings: {name} must be exogenous|optimised, got {mode!r}"
                )
        n = len(self._stages)
        out: dict[str, Any] = {
            "ret_rate": list(ret_fmax),
            "ret_cap": list(ret_fmax),
            "ret_cost": [0.0] * n,
            "dep_rate": list(dep_fmax),
            "dep_cap": list(dep_fmax),
            "dep_cost": [0.0] * n,
            "accumulation_exogenous": acc_mode == "exogenous",
            "return_exogenous": ret_mode == "exogenous",
            "return_mode": ret_mode,
            "accumulation_mode": acc_mode,
            "accumulation": accumulation,
            "release": release,
            "colbun_junction": str(
                self._cfg.get("colbun_junction") or self._cfg.get("central_colbun")
            ),
        }

        max_volume = float(sav.get("max_volume", 250.0))

        def season_cap(season: dict[str, Any]) -> float:
            return min(float(season.get("volume", max_volume)), max_volume)

        def planned(season: dict[str, Any], run: list[int] | None = None) -> float:
            del run
            vol = season_cap(season)
            return min(float(season.get("target_volume", vol)), vol)

        curve_m = curve or {}

        def ret_cap_of(season: dict[str, Any], month: int) -> float:
            return float(season.get("return_pct") or 0.0) * curve_m.get(month, 0.0)

        out["ret_cap_of"] = ret_cap_of
        out["ret_proj"] = self._projections(sav)
        expiry = month_number(sav.get("expiry_month", "may"))
        start = self._initial_balance(sav, expiry)
        # Accumulation first: the return levels what it leaves.
        if accumulation in ("max_allowed", "user_schedule"):
            out["dep_rate"], out["dep_cost"] = self._trajectory(
                sav, seasons, "saving_months", "deposit", dep_fmax,
                lambda season, run: season_cap(season),
                "max_allowed" if accumulation == "max_allowed" else "schedule",
                float(sav.get("accumulated_balance", start)),
            )  # fmt: skip
        elif accumulation == "none":
            out["dep_rate"] = [0.0] * n
        elif accumulation == "legacy_exogenous":
            # Gross cut s; the account receives loss x (1 - rain) of it.
            mean_rain = sum(rain.values()) / len(rain) if rain else 0.0
            factor = max(loss * (1.0 - mean_rain), 1e-9)
            out["dep_rate"], out["dep_cost"] = self._trajectory(
                sav, seasons, "saving_months", "deposit", dep_fmax,
                lambda season, run: planned(season) / factor, "uniform",
            )  # fmt: skip
        saving_runs = self._runs(seasons, "saving_months")

        def ret_total(season: dict[str, Any], run: list[int]) -> float:
            if acc_mode != "exogenous":
                return planned(season)
            # what the exogenous accumulation credits before this window
            before = [r for r in saving_runs if r[-1] < run[0]]
            if not before or any(
                self._months[j] == expiry for j in range(before[-1][-1] + 1, run[0])
            ):
                return planned(season)  # saved before the horizon: worst case
            src = before[-1]
            credit = (
                sum(
                    self._lam[i] * out["dep_rate"][i] * self._stage_hours(i)
                    for i in src
                )
                * HM3_PER_M3S_H
            )
            if src[0] == 0:
                credit += start
            return min(credit, season_cap(season))

        if ret_mode == "exogenous":
            out["ret_rate"], out["ret_cost"] = self._trajectory(
                sav, seasons, "return_months", "return", ret_fmax, ret_total,
                "level", start, ret_cap_of, out["ret_proj"],
            )  # fmt: skip
        return out

    def _finish_trajectories(self, traj: dict[str, Any]) -> dict[str, Any]:
        """Per-stage lists -> the schedules the templates render."""
        ret_exo, dep_exo = traj["return_exogenous"], traj["accumulation_exogenous"]
        if self._hard_first and (ret_exo or dep_exo):
            return self._finish_hard(traj, ret_exo, dep_exo)
        if ret_exo:
            # maule_savings_return acts only on the hard-first path: say
            # so, a legacy run must not look like it honoured the option.
            _logger.warning(
                "maule savings: maule_savings_return=%s ignored under"
                " rules_mode legacy (e.g. --legacy-profile cen): the return"
                " keeps the legacy time-ordered shortfall step; pass"
                " --rules-mode hard_first to apply it",
                self._return_option,
            )
        return {
            "ret_fmax": self._to_tb(traj["ret_rate"]),
            "ret_target": self._to_tb(traj["ret_rate"]) if ret_exo else None,
            "ret_fcost": self._to_tb(traj["ret_cost"]) if ret_exo else None,
            "ret_fmin": traj.get("ret_fmin"),
            "dep_fmax": self._to_tb(traj["dep_rate"]),
            "dep_target": self._to_tb(traj["dep_rate"]) if dep_exo else None,
            "dep_fcost": self._to_tb(traj["dep_cost"]) if dep_exo else None,
            "dep_fmin": traj.get("dep_fmin"),
            "return_mode": traj["return_mode"],
            "accumulation_mode": traj["accumulation_mode"],
            "accumulation_exogenous": dep_exo,
            "plan_adjustments": traj.get("plan_adjustments", []),
            "cap_reports": list(self._cap_reports),
            "vr_rate_max": max(traj["ret_rate"], default=0.0),
            "release": traj["release"],
            "colbun_junction": traj["colbun_junction"],
        }

    def _return_guard(self, ret_rate: list[float]) -> list[dict[str, Any]]:
        """End-of-stage floor of the balance that keeps the hard return feasible.

        balance_cost with hard deposits and a hard return: the balance
        must cover the planned return that is still due, less the
        deposits still to come, ``S.efin(t) >= max(0, R_rem(t) -
        D_rem(t))``, summed up to the next expiry (the balance resets
        there).  The hard return implies this floor; written locally,
        it binds in the stage of the Colbún spill deduction, so a
        deduction can no longer drain the balance a later hard return
        needs (an infeasible later stage under SDDP, valued by the
        elastic slack).  More balance relaxes the row: monotone, and
        no penalty.
        """
        sav = self.savings_cfg or {}
        expiry = month_number(sav.get("expiry_month", "may"))
        credit = self._dep_credit or [0.0] * len(ret_rate)
        rem_ret = rem_dep = 0.0
        pairs: list[tuple[float, int]] = []
        for i in reversed(range(len(self._stages))):
            bound = rem_ret - rem_dep
            if bound > 1e-9:
                pairs.append((bound, self._uids[i]))
            rate = float(ret_rate[i]) if i < len(ret_rate) else 0.0
            rem_ret += rate * self._stage_hours(i) * HM3_PER_M3S_H
            rem_dep += float(credit[i]) if i < len(credit) else 0.0
            if self._months[i] == expiry:
                rem_ret = rem_dep = 0.0
        pairs.reverse()
        return self._with_domain(_group(pairs))

    def _deposits_provable(self, dep_rate: list[float]) -> bool:
        """True when the deposit schedule fits every static cap.

        The §4.b deficit cap (``qa105 + s <= cap`` when Laguna del Maule
        holds < 800 hm³ on 1 Sep) is state-dependent: a schedule above it
        in a saving stage is undeliverable in the deficit state.
        """
        return all(
            dep_rate[i] <= self._dep_caps[uid] + 1e-9
            for i, uid in enumerate(self._uids)
            if uid in self._dep_caps
        )

    def _finish_hard(
        self, traj: dict[str, Any], ret_exo: bool, dep_exo: bool
    ) -> dict[str, Any]:
        """Hard-first schedules of the exogenous trajectories.

        The time-ordered shortfall step (``shortfall_penalty``, 1e7 $/hm³
        per remaining stage) is dropped.  A trajectory provably
        deliverable is HARD-fixed (``fmin = fmax = schedule``):

        * the deposits (the agreed saving under the planning assumption)
          when the schedule fits the §4.b deficit caps of the saving
          stages (:meth:`_deposits_provable`);
        * the return (the irrigators' right, A25 §4.a / §5: the return
          plan binds the generators) when the deposits are exogenous and
          provable too, so the balance it draws is fixed.

        Otherwise the schedule stays a ``target`` whose shortfall is
        priced at the small tie-breaker ``rule_split_cost`` (the
        delivery is not provable: the balance or the state is the LP's).
        What the live balance cannot pay (Colbún spill deduction, seepage
        share) stays on the existing accounting slacks.
        """
        dep_hard = dep_exo and self._deposits_provable(traj["dep_rate"])
        ret_hard = ret_exo and dep_hard
        # balance_cost: --irrigation-option maule_savings_return=hard|soft.
        # hard keeps the hard return and adds the balance floor
        # (:meth:`_return_guard`); soft makes the return a target priced
        # at the irrigation value (the undeducted-spill slack's price).
        ret_soft = ret_hard and self._balance_cost and self._return_option == "soft"
        if ret_soft:
            ret_hard = False
        if dep_hard:
            self._dep_credit = [
                (self._lam[i] if i < len(self._lam) else 1.0)
                * float(rate)
                * self._stage_hours(i)
                * HM3_PER_M3S_H
                for i, rate in enumerate(traj["dep_rate"])
            ]
        if ret_hard and traj["release"] == "physical":
            self._ret_fixed = [float(r) for r in traj["ret_rate"]]
        guard = (
            self._return_guard(traj["ret_rate"])
            if ret_hard and self._balance_cost
            else []
        )
        out: dict[str, Any] = {
            "ret_fmax": self._to_tb(traj["ret_rate"]),
            "ret_target": (
                self._to_tb(traj["ret_rate"]) if ret_exo and not ret_hard else None
            ),
            "ret_fcost": (
                self._spill_slack_cost
                if ret_soft
                else (self._split_cost if ret_exo and not ret_hard else None)
            ),
            "ret_fmin": (
                self._to_tb(traj["ret_rate"])
                if ret_hard and any(traj["ret_rate"])
                else traj.get("ret_fmin")
            ),
            "dep_fmax": self._to_tb(traj["dep_rate"]),
            "dep_target": (
                self._to_tb(traj["dep_rate"]) if dep_exo and not dep_hard else None
            ),
            "dep_fcost": self._split_cost if dep_exo and not dep_hard else None,
            "dep_fmin": (
                self._to_tb(traj["dep_rate"])
                if dep_hard and any(traj["dep_rate"])
                else traj.get("dep_fmin")
            ),
            "return_mode": traj["return_mode"],
            "accumulation_mode": traj["accumulation_mode"],
            "accumulation_exogenous": dep_exo,
            "plan_adjustments": traj.get("plan_adjustments", []),
            "return_guard": guard,
            "cap_reports": list(self._cap_reports),
            "vr_rate_max": max(traj["ret_rate"], default=0.0),
            "release": traj["release"],
            "colbun_junction": traj["colbun_junction"],
        }
        for exo, hard, name in (
            (ret_exo, ret_hard, "maule_ahorro_devolucion"),
            (dep_exo, dep_hard, "maule_ahorro_deposito"),
        ):
            if not exo:
                continue
            self._hard_first_note(
                "maule_savings_trajectory",
                name,
                "hard" if hard else "adjusted",
                "exogenous schedule hard-fixed; 1e7 shortfall step dropped"
                if hard
                else "not provable (deficit caps / LP-chosen balance): target"
                f" kept, 1e7 step replaced by the {self._split_cost:g} tie-breaker",
            )
        if guard:
            # hard: the balance has no reward of its own (the return is
            # fixed, the floor only bounds it), so any positive price
            # makes the LP deduct the spill first; the undeducted slack
            # `e` takes the tie-breaker instead of the irrigation value.
            out["spill_cost"] = self._split_cost
        return out

    @staticmethod
    def _fixed_rate(sched: Any, i: int) -> float:
        """Value of stage *i* of a schedule (``None``: 0)."""
        if sched is None:
            return 0.0
        return float(sched[i][0] if isinstance(sched, list) else sched)

    def _res105_room(
        self,
        fin: dict[str, Any],
        dep_curve: list[tuple[float, int]],
        ret_curve: list[tuple[float, int]],
    ) -> dict[int, float]:
        """Largest qa105 [m³/s] that the fixed savings flows leave, per stage.

        The rows ``qa105 + s <= curve`` (saving months) and, for the
        physical release, ``qa105 + r <= curve`` (return months) take the
        mandatory part (``fmin``) of the saving / return out of the
        Res. 105 delivery.  That water is agreed, not undelivered: the
        shortfall target of qa105 is lowered to this value.
        """

        idx_of = {uid: i for i, uid in enumerate(self._uids)}
        rows = [(cap, uid, fin.get("dep_fmin")) for cap, uid in dep_curve]
        if fin["release"] == "physical":
            rows += [(cap, uid, fin.get("ret_fmin")) for cap, uid in ret_curve]
        room: dict[int, float] = {}
        for cap, uid, sched in rows:
            flow = self._fixed_rate(sched, idx_of[uid])
            if flow > 0.0:
                left = max(cap - flow, 0.0)
                room[uid] = min(room.get(uid, left), left)
        return room

    def _hard_first_note(
        self, kind: str, element: str, action: str, note: str, **extra: Any
    ) -> None:
        """Append one hard-first decision to the report (and log it)."""
        entry: dict[str, Any] = {
            "kind": kind,
            "element": element,
            "action": action,
            "note": note,
        }
        entry.update(extra)
        self._report.append(entry)
        if action == "adjusted":
            _logger.info(
                "maule savings (hard_first): %s %s adjusted: %s", kind, element, note
            )

    # ------------------------------------------------- near-term state
    def _near_term(self, sav: dict[str, Any]) -> dict[str, Any]:
        """``savings_near_term``: the current season from reported state.

        ``assumed`` (default): nothing changes, the worst case applies.
        ``reported``: the ``savings_state`` block ({as_of, remaining,
        accumulated, expected_use, unit}) becomes the stage-start
        balance (``initial_balance`` at ``as_of``, the VolumeRight
        ``eini`` exactly as the other Maule buckets load their CEN
        state) and the expected use becomes the return projections
        (weekly ``YYYY-MM-DD`` entries summed into their month, a
        month's release being one constant flow).  Months it does not
        cover are filled at a constant flow; later seasons always use
        the worst case.  Cheap checks: 0 <= remaining <= cap,
        remaining <= accumulated, expected use <= remaining (truncated
        and reported).
        """
        mode = str(sav.get("savings_near_term", "assumed"))
        if mode not in NEAR_TERM_MODES:
            raise ValueError(
                f"maule savings: savings_near_term must be assumed|reported, got {mode!r}"
            )
        if mode == "assumed":
            return sav
        state = sav.get("savings_state")
        if (
            not isinstance(state, dict)
            or "as_of" not in state
            or ("remaining" not in state)
        ):
            raise ValueError(
                "maule savings: savings_near_term = reported needs a"
                " savings_state block with as_of and remaining"
            )
        out = dict(sav)
        cap = float(sav.get("max_volume", 250.0))
        year, month = _year_month(str(state["as_of"])[:7])
        remaining = float(state["remaining"])
        if remaining < 0.0:
            raise ValueError("maule savings: savings_state.remaining must be >= 0")
        accumulated = float(state.get("accumulated", remaining))
        if remaining > accumulated + 1e-9:
            raise ValueError(
                "maule savings: savings_state.remaining exceeds accumulated"
            )
        if accumulated > cap + 1e-9:
            _logger.warning(
                "maule savings: savings_state.accumulated %.4g hm3 exceeds the"
                " %.4g hm3 cap — truncated",
                accumulated,
                cap,
            )
            accumulated = cap
        if remaining > cap + 1e-9:
            _logger.warning(
                "maule savings: savings_state.remaining %.4g hm3 exceeds the"
                " %.4g hm3 cap — truncated",
                remaining,
                cap,
            )
            remaining = cap
        # the season of as_of: Sep..Aug, keyed by its September year
        season_year = year if month >= 9 else year - 1
        unit = str(state.get("unit", "hm3"))
        if unit not in ("hm3", "m3s"):
            raise ValueError("maule savings: savings_state.unit must be hm3|m3s")
        use: dict[tuple[int, int], float] = {}
        dropped: list[str] = []
        for token, value in dict(state.get("expected_use") or {}).items():
            text = str(token)
            y, m = _year_month(text[:7])
            if (y if m >= 9 else y - 1) != season_year:
                dropped.append(text)
                continue
            hours = 168.0 if len(text) > 7 else 24.0 * calendar.monthrange(y, m)[1]
            vol = float(value) * (hours * HM3_PER_M3S_H if unit == "m3s" else 1.0)
            use[(y, m)] = use.get((y, m), 0.0) + vol
        if dropped:
            _logger.warning(
                "maule savings: savings_state.expected_use outside the current"
                " season is ignored (the worst case applies there): %s",
                dropped,
            )
        planned = sum(use.values())
        if planned > remaining + 1e-9:
            _logger.warning(
                "maule savings: savings_state.expected_use %.4g hm3 exceeds the"
                " remaining %.4g hm3 — truncated in calendar order",
                planned,
                remaining,
            )
        proj = {f"{y}-{m:02d}": v for (y, m), v in self._projections(sav).items()}
        proj.update({f"{y}-{m:02d}": v for (y, m), v in sorted(use.items())})
        out["return_projections"] = proj
        out["projection_unit"] = "hm3"
        out["initial_balance"] = remaining
        out["initial_balance_date"] = f"{year}-{month:02d}"
        out["initial_balance_source"] = "savings_state (reported)"
        out["accumulated_balance"] = accumulated
        out["near_term"] = {
            "mode": "reported",
            "as_of": f"{year}-{month:02d}",
            "remaining_hm3": _round(remaining),
            "accumulated_hm3": _round(accumulated),
            "expected_use_hm3": _round(planned),
        }
        _logger.info(
            "maule savings: near-term state reported at %d-%02d: remaining"
            " %.4g hm3, accumulated %.4g hm3, expected use %.4g hm3",
            year,
            month,
            remaining,
            accumulated,
            planned,
        )
        return out

    # ------------------------------------------------- savings seepage
    def _seepage_setup(self, sav: dict[str, Any]) -> dict[str, Any] | None:
        """``savings_seepage`` option: ``None`` (mode none) or its data."""
        mode = str(sav.get("savings_seepage", "none"))
        if mode not in SEEPAGE_MODES:
            raise ValueError(
                f"maule savings: savings_seepage must be none|proportional, got {mode!r}"
            )
        if mode == "none":
            return None
        cfg = self._cfg
        ref = sav.get("seepage_ref") or cfg.get("colbun_seepage_ref")
        segments = sav.get("seepage_segments") or cfg.get("colbun_seepage_segments")
        vref = sav.get("seepage_reference_volume", cfg.get("colbun_eini"))
        if not ref or not segments or vref is None or float(vref) <= 0.0:
            raise ValueError(
                "maule savings: savings_seepage = proportional needs Colbún's"
                " ReservoirSeepage (seepage_ref + seepage_segments, filled by"
                " plp2gtopt from plpfilemb.dat) and a reference volume"
                " (seepage_reference_volume, default the Colbún eini)"
            )
        vref = float(vref)
        q_ref = seepage_flow(segments, vref)
        vmax = cfg.get("colbun_vmax")
        q_ub = max(q_ref, seepage_flow(segments, float(vmax)) if vmax else 0.0)
        return {
            "ref": str(ref),
            "vref": vref,
            "q_ref": q_ref,
            "q_ub": q_ub,
            # (m3/s of seepage) per hm3 stored, at the reference volume
            "k": q_ref / vref,
        }

    def _seepage_context(  # noqa: PLR0913, PLR0914
        self,
        sav: dict[str, Any],
        traj: dict[str, Any],
        seasons: list[dict[str, Any] | None],
        expiry: int,
        loss: float,
        rain: dict[int, float],
    ) -> dict[str, Any] | None:
        """Stage-start seepage shares and the expected debit (design §3.2d).

        The LP debit of stage t is ``sigma_t x seepage('<ref>').flow``
        with the PARAMETER share ``sigma_t = S_t / V_ref``: ``S_t`` is the
        planned savings balance at the start of stage t (the initial
        balance, the actual / planned deposits and withdrawals and the
        earlier debits) and ``V_ref`` the Colbún reference volume.  A
        share of two LP variables (S/V) would be bilinear; with a
        parameter share the row stays linear while the seepage itself
        is the LP's (it follows the dispatch).  Stage 1 uses the
        reported balance and the Colbún eini, i.e. it is exact; later
        stages are re-anchored by the next monthly run.
        """
        seep = self._seep
        if seep is None:
            return None
        n = len(self._stages)
        fixed = set(traj.get("dep_fixed", []))
        # Planned credit per stage: fixed / exogenous deposits as given,
        # an optimised window spreads its planned volume by hours.
        credit = [0.0] * n
        for i in range(n):
            lam = loss * (1.0 - rain.get(self._months[i], 0.0))
            if i in fixed or traj["accumulation_exogenous"]:
                credit[i] = lam * float(traj["dep_rate"][i]) * self._stage_hours(i)
                credit[i] *= HM3_PER_M3S_H
        if not traj["accumulation_exogenous"]:
            max_volume = float(sav.get("max_volume", 250.0))
            for run in self._runs(seasons, "saving_months"):
                season = seasons[run[0]] or {}
                volume = min(float(season.get("volume", max_volume)), max_volume)
                target = min(float(season.get("target_volume", volume)), volume)
                free = [i for i in run if i not in fixed]
                rest = max(target - sum(credit[i] for i in run if i in fixed), 0.0)
                hours = sum(self._stage_hours(i) for i in free)
                for i in free:
                    credit[i] = rest * self._stage_hours(i) / hours if hours else 0.0
        balance = self._initial_balance(sav, expiry)
        shares: list[float] = []
        plan: list[dict[str, Any]] = []
        total = 0.0
        for i in range(n):
            if i > 0 and self._months[i] == expiry and self._months[i - 1] != expiry:
                balance = 0.0
            start = max(balance, 0.0)
            sigma = start / seep["vref"]
            debit = start * self._seepage_frac(self._stage_hours(i))
            shares.append(sigma)
            if sigma > 0.0:
                plan.append(
                    {
                        "stage": self._uids[i],
                        "share": _round(sigma),
                        "expected_debit_hm3": _round(debit),
                    }
                )
            total += debit
            wdr = float(traj["ret_rate"][i]) * self._stage_hours(i) * HM3_PER_M3S_H
            balance = max(start + credit[i] - wdr - debit, 0.0)
        _logger.info(
            "maule savings: savings_seepage = proportional — %.4g hm3 of"
            " Colbún seepage expected on the savings (q %.4g m3/s at V_ref"
            " %.4g hm3, %d stages)",
            total,
            seep["q_ref"],
            seep["vref"],
            len(plan),
        )
        step = float(sav.get("shortfall_penalty", DEFAULT_SHORTFALL_PENALTY))
        fmax = [sigma * seep["q_ub"] for sigma in shares]
        groups = _group(
            (_round(sigma), self._uids[i])
            for i, sigma in enumerate(shares)
            if sigma > 0.0
        )
        return {
            "ref": seep["ref"],
            "reference_volume": _round(seep["vref"]),
            "groups": self._with_domain(groups),
            "fmax": self._to_tb(fmax),
            "fmax_max": max(fmax, default=0.0),
            # above every return shortfall cost: the debit is taken
            # whenever the account holds it; the slack only reports a
            # planned share the live balance cannot pay.
            "slack_cost": _round(step * HM3_PER_M3S_H * float(n + 1)),
            "plan": plan,
            "expected_hm3": _round(total),
        }

    # ------------------------------------------------- reported actuals
    def _ym(self, idx: int) -> tuple[int, int] | None:
        year = self._years[idx]
        return None if year is None else (year, self._months[idx])

    @staticmethod
    def _actuals(sav: dict[str, Any], key: str) -> dict[tuple[int, int], float]:
        return {_year_month(k): float(v) for k, v in (sav.get(key) or {}).items()}

    def _projections(self, sav: dict[str, Any]) -> dict[tuple[int, int], float]:
        """Manual return projections {YYYY-MM: value} -> {(y, m): hm3}.

        ``projection_unit``: ``hm3`` (default) or ``m3s`` (a constant
        rate over the calendar month).  Projections are used by the
        ``level`` profile: actuals win over them, and the level rate
        fills the months they do not cover.
        """
        raw = sav.get("return_projections") or {}
        if not raw:
            return {}
        if any(y is None for y in self._years):
            raise ValueError("maule savings: projections need 'first_stage_year'")
        unit = str(sav.get("projection_unit", "hm3"))
        if unit not in ("hm3", "m3s"):
            raise ValueError("maule savings: projection_unit must be hm3|m3s")
        out: dict[tuple[int, int], float] = {}
        for token, value in raw.items():
            year, month = _year_month(str(token))
            vol = float(value)
            if unit == "m3s":
                hours = 24.0 * calendar.monthrange(year, month)[1]
                vol *= hours * HM3_PER_M3S_H
            out[(year, month)] = vol
        return out

    def _initial_balance(self, sav: dict[str, Any], expiry: int) -> float:
        """Account balance at the start of stage 1.

        ``initial_balance`` is the balance at the start of
        ``initial_balance_date`` (default: stage 1).  Reported actuals
        dated between that date and stage 1 are folded in, and the
        balance is forfeited (zeroed) whenever the expiry month passes.
        """
        balance = float(sav.get("initial_balance", 0.0))
        date = sav.get("initial_balance_date")
        start = self._ym(0) if self._stages else None
        if date is None or start is None:
            return balance
        year, month = _year_month(str(date))
        if (year, month) > start:
            raise ValueError(
                "maule savings: initial_balance_date is after the first stage"
            )
        deposits = self._actuals(sav, "actual_deposits")
        withdrawals = self._actuals(sav, "actual_withdrawals")
        while (year, month) < start:
            if month == expiry:
                balance = 0.0  # no carry-over past 30 Apr
            balance += deposits.get((year, month), 0.0)
            balance -= withdrawals.get((year, month), 0.0)
            balance = max(balance, 0.0)
            year, month = (year + 1, 1) if month == 12 else (year, month + 1)
        if start[1] == expiry:
            balance = 0.0
        return balance

    def _month_split(self, idx: int) -> float:
        """Share of stage ``idx`` in the hours of its (year, month)."""
        key = self._ym(idx)
        total = sum(
            self._stage_hours(j) for j in range(len(self._stages)) if self._ym(j) == key
        )
        return self._stage_hours(idx) / total if total > 0.0 else 0.0

    def _apply_actuals(  # noqa: PLR0912, PLR0913, PLR0914
        self,
        sav: dict[str, Any],
        traj: dict[str, Any],
        expiry: int,
        loss: float,
        rain: dict[int, float],
        seasons: list[dict[str, Any] | None],
    ) -> None:
        """Fix the reported actuals and adjust the plan after the last one.

        Stages whose (year, month) has a reported withdrawal / deposit
        take it as a fixed flow (fmin = fmax).  The planned withdrawals
        after the last actual are rescaled (``plan_adjust: rescale``,
        default) or truncated (``truncate``) when they exceed the
        balance the actuals leave; each change is logged and listed in
        ``plan_adjustments``.
        """
        traj["plan_adjustments"] = []
        traj["dep_fixed"] = []
        withdrawals = self._actuals(sav, "actual_withdrawals")
        deposits = self._actuals(sav, "actual_deposits")
        if not withdrawals and not deposits:
            return
        if any(y is None for y in self._years):
            raise ValueError("maule savings: actuals need 'first_stage_year'")
        mode = str(sav.get("plan_adjust", "rescale"))
        if mode not in ("rescale", "truncate"):
            raise ValueError("maule savings: plan_adjust must be rescale|truncate")
        n = len(self._stages)
        rate_of = HM3_PER_M3S_H
        ret = list(traj["ret_rate"])
        dep_fix: list[float | None] = [None] * n
        ret_fix: list[float | None] = [None] * n
        last = -1
        for i in range(n):
            key = self._ym(i)
            hours = self._stage_hours(i)
            share = self._month_split(i)
            if key in withdrawals:
                ret_fix[i] = withdrawals[key] * share / (hours * rate_of)
                last = i
            if key in deposits:
                lam = loss * (1.0 - rain.get(self._months[i], 0.0))
                dep_fix[i] = deposits[key] * share / (max(lam, 1e-9) * hours * rate_of)
                last = i
        if traj.get("accumulation") == "max_allowed" and any(
            d is not None for d in dep_fix
        ):
            # Reported deposits replace the assumed ones; the rest of the
            # window is re-filled at the caps up to the season cap.
            dep = list(traj["dep_rate"])
            cap_all = float(sav.get("max_volume", 250.0))
            for run in self._runs(seasons, "saving_months"):
                if all(dep_fix[i] is None for i in run):
                    continue
                saving_season = seasons[run[0]] or {}
                left = min(float(saving_season.get("volume", cap_all)), cap_all)
                if run[0] == 0:
                    left -= float(
                        sav.get(
                            "accumulated_balance", self._initial_balance(sav, expiry)
                        )
                    )
                for i in run:
                    unit_vol = max(self._lam[i] * self._stage_hours(i) * rate_of, 1e-12)
                    fixed_i = dep_fix[i]
                    if fixed_i is None:
                        dep[i] = min(traj["dep_cap"][i], max(left, 0.0) / unit_vol)
                        fixed_i = dep[i]
                    left -= fixed_i * unit_vol
            traj["dep_rate"] = dep
        # Known balance at the end of the last actual stage.
        balance = self._initial_balance(sav, expiry)
        known = True
        for i in range(last + 1):
            if i > 0 and self._months[i] == expiry and self._months[i - 1] != expiry:
                balance = 0.0
            season = seasons[i]
            saving = season is not None and self._months[i] in {
                month_number(m) for m in season["saving_months"]
            }
            dep_i = dep_fix[i]
            if dep_i is None:
                if saving and not traj["accumulation_exogenous"]:
                    known = False  # an optimised deposit: balance not known
                    break
                dep_i = float(traj["dep_rate"][i])
            wdr_i = ret_fix[i]
            if wdr_i is None:
                wdr_i = ret[i]
            lam = loss * (1.0 - rain.get(self._months[i], 0.0))
            start = balance
            balance += (lam * dep_i - wdr_i) * self._stage_hours(i) * rate_of
            # savings_seepage: proportional — the stage-start share
            balance -= max(start, 0.0) * self._seepage_frac(self._stage_hours(i))
            if season is not None:  # the account is capped (emax, 250 hm3)
                cap_i = float(sav.get("max_volume", 250.0))
                balance = min(balance, float(season.get("volume", cap_i)), cap_i)
        # Plan after the last actual: same season, before its expiry.
        if traj["return_exogenous"] and known and last + 1 < n:
            tail: list[int] = []
            for i in range(last + 1, n):
                if self._months[i] == expiry:
                    break
                season = seasons[i]
                if season is not None and self._months[i] in {
                    month_number(m) for m in season["saving_months"]
                }:
                    tail = []  # a new saving window: the plan is open again
                    break
                tail.append(i)
            ask = sum(ret[i] * self._stage_hours(i) * rate_of for i in tail)
            avail = max(balance, 0.0)
            season = seasons[tail[0]] if tail else None
            profile = str(
                (season or {}).get("return_profile")
                or sav.get("return_profile")
                or "level"
            )
            window = {month_number(m) for m in (season or {}).get("return_months", [])}
            tail = [i for i in tail if self._months[i] in window]
            if self._seep is not None and profile != "level":
                # the seepage the planned withdrawals leave the account
                # to bear (savings_seepage: proportional) is not available
                hours_tail = [self._stage_hours(i) for i in tail]
                avail = max(
                    avail - self._walk_debit(avail, [ret[i] for i in tail], hours_tail),
                    0.0,
                )
            if tail and profile == "level":
                # Re-level q over what is left of the window with the
                # balance the actuals leave (no rescale / truncate).
                beyond = self._beyond_horizon(
                    tail, season, lambda m: traj["ret_cap_of"](season or {}, m)
                )
                rates, bound = self._level_net(
                    tail, avail, traj["ret_cap"], beyond, traj["ret_proj"]
                )
                for i, r in zip(tail, rates):
                    ret[i] = r
                traj["plan_adjustments"].append(
                    {
                        "mode": "relevel",
                        "balance_hm3": _round(avail),
                        "planned_hm3": _round(ask),
                        "stages": [self._uids[i] for i in tail],
                        "capped_stages": bound,
                    }
                )
                _logger.info(
                    "maule savings: level rate re-levelled after the last"
                    " reported actual: %.4g hm3 over stages %s%s",
                    avail,
                    [self._uids[i] for i in tail],
                    f" (cap binds in {bound})" if bound else "",
                )
            elif ask > avail + 1e-9:
                before = {self._uids[i]: ret[i] for i in tail}
                if mode == "rescale":
                    scale = avail / ask if ask > 0.0 else 0.0
                    for i in tail:
                        ret[i] *= scale
                else:
                    # Whole months in calendar order; the month where the
                    # balance runs out gets a constant reduced rate (a
                    # month's release is one constant flow, §3.2c).
                    left = avail
                    months: list[tuple[int, int] | None] = []
                    for i in tail:
                        if self._ym(i) not in months:
                            months.append(self._ym(i))
                    for key in months:
                        idx = [i for i in tail if self._ym(i) == key]
                        vol = sum(ret[i] * self._stage_hours(i) * rate_of for i in idx)
                        take = min(vol, left)
                        factor = take / vol if vol > 0.0 else 0.0
                        for i in idx:
                            ret[i] *= factor
                        left -= take
                traj["plan_adjustments"].append(
                    {
                        "mode": mode,
                        "balance_hm3": _round(avail),
                        "planned_hm3": _round(ask),
                        "stages": [self._uids[i] for i in tail],
                    }
                )
                _logger.warning(
                    "maule savings: planned withdrawals %.4g hm3 after the last"
                    " reported actual exceed the %.4g hm3 balance — plan %s"
                    " (stages %s, rates before: %s).",
                    ask,
                    avail,
                    "rescaled" if mode == "rescale" else "truncated",
                    [self._uids[i] for i in tail],
                    {k: _round(v) for k, v in before.items()},
                )
        # Write back: actual stages are fixed (no shortfall cost).
        ret_fmin = [0.0] * n
        dep_fmin = [0.0] * n
        ret_cost = list(traj["ret_cost"])
        dep_cost = list(traj["dep_cost"])
        dep_rate = list(traj["dep_rate"])
        for i in range(n):
            fixed_ret, fixed_dep = ret_fix[i], dep_fix[i]
            if fixed_ret is not None:
                ret[i] = ret_fmin[i] = fixed_ret
                ret_cost[i] = 0.0
            if fixed_dep is not None:
                dep_rate[i] = dep_fmin[i] = fixed_dep
                dep_cost[i] = 0.0
        traj["ret_rate"], traj["dep_rate"] = ret, dep_rate
        traj["ret_cost"], traj["dep_cost"] = ret_cost, dep_cost
        traj["dep_fixed"] = [i for i in range(n) if dep_fix[i] is not None]
        traj["ret_fmin"] = self._to_tb(ret_fmin) if any(ret_fmin) else None
        traj["dep_fmin"] = self._to_tb(dep_fmin) if any(dep_fmin) else None
        traj["actuals_fixed"] = True

    @staticmethod
    def _with_domain(groups: list[dict[str, Any]]) -> list[dict[str, Any]]:
        for grp in groups:
            grp["domain"] = domain(grp["stages"])
        return groups

    def _natural_armerillo(self) -> list[float] | None:
        cfg = self._cfg
        series = [cfg.get(k) for k in ("q_hoya_inter_maule", "q_afl_invernada")]
        if any(s is None for s in series):
            return None
        extra = cfg.get("q_afl_maule")
        out = []
        for i in range(len(self._stages)):
            val = 0.0
            for s in [*series, extra]:
                if s is not None and i < len(s):
                    val += float(s[i])
            out.append(val)
        return out

    def _deficit_context(
        self,
        sav: dict[str, Any],
        curve: dict[int, float],
        saving: set[int] | None = None,
    ) -> dict[str, Any] | None:
        dcfg = dict(sav.get("deficit_caps") or {})
        if not dcfg.get("enabled", True):
            return None
        caps = _month_map(dcfg.get("caps"), DEFAULT_DEFICIT_CAPS)
        trigger = float(dcfg.get("trigger_volume", 800.0))
        mode = str(dcfg.get("stages", "auto"))
        if mode not in ("auto", "always"):
            raise ValueError("maule savings: deficit_caps.stages must be auto|always")
        natural = self._natural_armerillo() if mode == "auto" else None
        if mode == "auto" and natural is None:
            _logger.warning(
                "maule savings: no natural Armerillo series — the deficit caps"
                " are emitted in every cap month (deficit_caps.stages=always)."
            )
        natural_q: list[float] = list(natural or [])
        above = self._above_trigger_curve(dcfg, curve)
        rows: list[tuple[tuple[float, float, bool], int]] = []
        saving = saving or set()
        for i, (month, uid) in enumerate(zip(self._months, self._uids)):
            if month not in caps:
                continue
            cap = caps[month]
            # A25 §4.b: with a deficit, above 800 hm3 on 1 Sep the maxima
            # are those of the Convenio Riego-Endesa; without a deficit
            # the Res. 105 curve (the row is skipped below).
            full = max(above.get(month, curve.get(month, cap)), cap)
            if natural_q and natural_q[i] >= curve.get(month, full):
                continue  # no deficit: the Res. 105 maxima apply
            slope = max(full - cap, 0.0) / SNAPSHOT_FLAG
            # in a saving month the cap bounds the immediate right, so it
            # bounds what can be saved too: qa105 + s <= cap
            rows.append(((cap, slope, uid in saving), uid))
        v_sep = dcfg.get("lmaule_volume_1sep", self._cfg.get("v_ini_maule"))
        eini = SNAPSHOT_FLAG if v_sep is not None and float(v_sep) >= trigger else 0.0
        if v_sep is None:
            _logger.warning(
                "maule savings: no Laguna del Maule volume for the current"
                " season — the deficit caps start active."
            )
        groups = self._with_domain(_group(rows))
        for grp in groups:
            grp["cap"], grp["slope"], grp["saving"] = grp["value"]
        return {
            # stage uid -> (cap, slope on the 1 Sep flag, saving month)
            "by_stage": {uid: value for value, uid in rows},
            "trigger": trigger,
            "flag": SNAPSHOT_FLAG,
            "eini": eini,
            "groups": groups,
            "res_maule": self._cfg["central_maule"],
        }

    def _above_trigger_curve(
        self, dcfg: dict[str, Any], curve: dict[int, float]
    ) -> dict[int, float]:
        """Monthly maxima [m3/s] in a deficit with Laguna del Maule above
        the 1 Sep trigger (A25 §4.b: "los indicados en el Convenio Riego -
        Endesa").

        ``deficit_caps.above_trigger``:

        * ``convenio`` (default) — the 1947 Convenio irrigation curve,
          ``pct_riego_mensual x GastoRiegoMax`` (plpmaulen.dat, the same
          curve the Maule agreement uses), never above Res. 105;
        * ``res105`` — the Res. 105 curve (the earlier gtopt form).

        Falls back to Res. 105 when the Convenio data are missing.
        """
        mode = str(dcfg.get("above_trigger", "convenio"))
        if mode not in ("convenio", "res105"):
            raise ValueError(
                "maule savings: deficit_caps.above_trigger must be convenio|res105"
            )
        pct = self._cfg.get("pct_riego_mensual")
        gmax = self._cfg.get("gasto_riego_max")
        if mode == "res105" or not pct or gmax is None:
            return dict(curve)
        out: dict[int, float] = {}
        for month in range(1, 13):
            # plpmaulen.dat order: hydro months Apr..Mar
            conv = float(pct[(month - 4) % 12]) / 100.0 * float(gmax)
            out[month] = min(conv, curve.get(month, conv))
        return out

    def _level_context(
        self,
        sav: dict[str, Any],
        seasons: list[dict[str, Any] | None] | None = None,
    ) -> dict[str, Any] | None:
        lcfg = colbun_level_config(sav)
        if not lcfg.get("enabled", True) or lcfg.get("volume_422_3") is None:
            if lcfg.get("enabled", False):
                raise ValueError(
                    "maule savings: colbun_level needs 'volume_422_3' [hm3]"
                    " (Colbún volume at 422.3 m.s.n.m.)"
                )
            return None
        month = month_number(lcfg.get("month", "sep"))
        stages = [
            uid
            for i, uid in enumerate(self._uids)
            if self._months[i] == month
            and (i + 1 == len(self._uids) or self._months[i + 1] != month)
        ]
        ns = float(
            self._cfg.get("costo_riego_ns_maule") or DEFAULT_COSTO_RIEGO_NS_MAULE
        )
        penalty: Any = _round(float(lcfg.get("penalty") or ns / HM3_PER_M3S_H))
        volume = float(lcfg["volume_422_3"])
        if self._hard_first:
            # A25 §6: Colbún reaches >= 422.3 m.s.n.m. by 1 Oct, net of
            # the savings balance.  The clause adds "siempre que la
            # condición hidrológica así lo permita", but the owner
            # decided (2026-12-10) that the rule is HARD under
            # hard_first: no penalty.  In dry states the SDDP
            # feasibility cuts and the elastic filter carry it, as for
            # the other hard_first rules.  The priced target
            # (``colbun_level.penalty``) stays only under
            # ``rules_mode = legacy``.
            penalty = None
            self._hard_first_note(
                "maule_colbun_422_3",
                "maule_ahorro_cota_colbun_1oct",
                "hard",
                "A25 §6 Colbún volume end-Sep − savings balance >= V(422.3 m)"
                f" = {volume:g} hm3: hard row (owner decision 2026-12-10;"
                " the clause 'siempre que la condición hidrológica así lo"
                " permita' is carried by the SDDP feasibility cuts)",
                volume=volume,
            )
        rows: list[dict[str, Any]] = []
        if self._hard_first and stages:
            stages, rows = self._level_reachability(lcfg, volume, stages, seasons)
        return {
            "volume": volume,
            "stages": stages,
            "domain": domain(stages) if stages else None,
            "penalty": penalty,
            "rows": rows,
        }

    def _level_flow_form(
        self,
        level: dict[str, Any],
        seasons: list[dict[str, Any] | None],
        eini: float,
        expiry: int,
    ) -> bool:
        """Whether the 1 Oct row can drop the savings state (balance_cost).

        A25 §6: Colbún's trajectory to 422.3 m by 1 Oct is computed
        "without the volumes stored for irrigation", i.e. Colbún's own
        water ``V_colbun - S >= V(422.3)``.  Written with the state
        ``S.efin`` the row makes more balance TIGHTEN it, so the balance
        is non-monotone (a wrong-sign cut coefficient).  The balance of
        the end-of-September stage is ``S.eini + 0.0036 * sum_b dur_b *
        (saving_b - extraction_b)``; when ``S.eini`` is provably 0 the
        row is written with the stage's own deposit / debit columns
        only, exactly (no state, no constant):

            V_colbun.efin - 0.0036 sum dur (saving - extraction) >= V(422.3)

        ``S.eini`` is 0 when that stage opens its saving window (the
        A25 Periodo de Ahorro starts 1 Sep, so with monthly stages the
        September stage) and the balance was forfeited at the expiry
        month since the previous window (or the horizon starts with no
        balance and no earlier window).  Otherwise the earlier row is
        kept (logged; the documented exception).
        """
        idx_of = {uid: i for i, uid in enumerate(self._uids)}
        uids = list(level["stages"] or []) + [
            uid for row in level["rows"] for uid in row["stages"]
        ]
        runs = self._runs(seasons, "saving_months")
        failed: list[int] = []
        for uid in uids:
            i = idx_of[uid]
            run = next((r for r in runs if i in r), None)
            ok = run is not None and run[0] == i
            if ok:
                before = [r for r in runs if r[-1] < i]
                start = before[-1][-1] + 1 if before else 0
                expired = any(self._months[j] == expiry for j in range(start, i)) or (
                    start == 0 and self._months[0] == expiry
                )
                ok = expired or (not before and eini == 0.0)
            if not ok:
                failed.append(uid)
        if failed:
            _logger.warning(
                "maule savings: irrigation_sign_form = balance_cost — the"
                " 1 Oct Colbún level row keeps the savings state in"
                " stage(s) %s (the balance entering them is not provably"
                " 0); maule_vol_ahorro stays non-monotone there.",
                failed,
            )
            return False
        self._hard_first_note(
            "maule_colbun_422_3",
            "maule_ahorro_cota_colbun_1oct",
            "balance_cost",
            "A25 §6 Colbún volume without the savings: the end-of-September"
            " balance is written with the stage's deposit / debit columns"
            " (the balance entering the saving window is 0), so the"
            " savings state keeps the reservoir sign",
        )
        return True

    # ------------------------------------------- 422.3 m reachability
    def _level_deduction(
        self, idx: int, seasons: list[dict[str, Any] | None] | None
    ) -> float:
        """Savings balance provably held at the end of stage *idx* [hm³].

        The credit of the hard-fixed deposits of the saving window that
        contains *idx*, up to *idx*.  Deposits the LP may skip (not
        hard-fixed), the initial balance (the return or the spill
        deduction may have drawn it) and every other term count 0: the
        bound must hold for any decision.
        """
        if self._dep_credit is None or not seasons:
            return 0.0
        for run in self._runs(seasons, "saving_months"):
            if idx in run:
                return sum(self._dep_credit[i] for i in run if i <= idx)
        return 0.0

    def _reach_inputs(self, lcfg: dict[str, Any]) -> dict[str, Any] | None:
        """Validated hydrology data of the reachability bound, or None.

        ``None`` (with a log line) keeps the single hard row: the bound
        is only computed when every input is known.
        """
        mode = str(lcfg.get("reachability", "relax"))
        if mode not in REACHABILITY_MODES:
            raise ValueError(
                "maule savings: colbun_level.reachability must be"
                f" {'|'.join(REACHABILITY_MODES)}, got {mode!r}"
            )
        reach = self._cfg.get("colbun_reach")
        if mode == "off" or not isinstance(reach, dict):
            return None
        eini = self._cfg.get("colbun_eini")
        n = len(self._stages)
        inflow = [list(row) for row in reach.get("inflow") or []]
        scenarios = [int(u) for u in reach.get("scenarios") or []]
        why = None
        if eini is None:
            why = "no Colbún initial volume (colbun_eini)"
        elif not scenarios or len(scenarios) != len(inflow):
            why = "the scenario list does not match the inflow table"
        elif any(len(row) < n for row in inflow):
            why = f"the inflow table covers fewer than {n} stages"
        elif any(not s.get("duration") for s in self._stages):
            why = "a stage has no duration"
        if why is not None:
            _logger.warning(
                "maule savings: Colbún 422.3 m reachability not computed (%s)"
                " — the row stays hard in every scenario.",
                why,
            )
            return None
        vmax = self._cfg.get("colbun_vmax")
        emax = list(reach.get("emax") or [])
        emax += [None] * (n - len(emax))
        emax = [
            float(e) if e is not None else (float(vmax) if vmax is not None else None)
            for e in emax[:n]
        ]
        return {
            "eini": float(self._cfg["colbun_eini"]),
            "scenarios": scenarios,
            "hydrologies": (
                list(reach.get("hydrologies") or []) + [None] * len(scenarios)
            )[: len(scenarios)],
            "inflow": inflow,
            "emax": emax,
            "seepage": list(self._cfg.get("colbun_seepage_segments") or []),
            "upstream_capacity": float(reach.get("upstream_capacity", 0.0) or 0.0),
            "upstream_initial": float(reach.get("upstream_initial", 0.0) or 0.0),
            "substeps": int(lcfg.get("reach_substeps", DEFAULT_SUBSTEPS)),
        }

    def _level_reachability(
        self,
        lcfg: dict[str, Any],
        volume: float,
        stages: list[int],
        seasons: list[dict[str, Any] | None] | None,
    ) -> tuple[list[int], list[dict[str, Any]]]:
        """Split the 422.3 m row where the hydrology cannot reach it.

        Per (scenario, end-of-September stage): ``rhs = min(V(422.3),
        UB − deduction)`` with ``UB`` from :func:`colbun_volume_ub`.
        Returns the stages that keep the single all-scenario row (all
        scenarios reach the level: byte-identical output when that is
        every stage) and the extra scenario-scoped rows.
        """
        inp = self._reach_inputs(lcfg)
        if inp is None:
            return stages, []
        n = len(self._stages)
        hours = [self._stage_hours(i) for i in range(n)]
        mandatory = self._ret_fixed
        idx_of = {uid: i for i, uid in enumerate(self._uids)}
        # (stage uid) -> {scenario uid: rhs}; relaxed pairs reported
        rhs_of: dict[int, dict[int, float]] = {uid: {} for uid in stages}
        relaxed: list[dict[str, Any]] = []
        for sc, hyd, row in zip(inp["scenarios"], inp["hydrologies"], inp["inflow"]):
            ub = colbun_volume_ub(
                eini=inp["eini"],
                inflow=row[:n],
                hours=hours,
                emax=inp["emax"],
                seepage=inp["seepage"],
                mandatory=mandatory,
                upstream_capacity=inp["upstream_capacity"],
                upstream_initial=inp["upstream_initial"],
                substeps=inp["substeps"],
            )
            for uid in stages:
                i = idx_of[uid]
                ded = self._level_deduction(i, seasons)
                rhs, ub_net = reachable_rhs(volume, ub[i], ded)
                rhs_of[uid][sc] = rhs
                if rhs < volume:
                    relaxed.append(
                        {
                            "scenario": sc,
                            "hydrology": hyd,
                            "stage": uid,
                            "year": self._years[i],
                            "ub": float(ub[i]),
                            "deduction": ded,
                            "ub_net": ub_net,
                            "rhs": rhs,
                        }
                    )
        keep = [uid for uid in stages if all(r >= volume for r in rhs_of[uid].values())]
        groups: dict[tuple[float, tuple[int, ...]], list[int]] = {}
        for uid in stages:
            if uid in keep:
                continue
            by_rhs: dict[float, list[int]] = {}
            for sc, rhs in rhs_of[uid].items():
                by_rhs.setdefault(_round(rhs), []).append(sc)
            for value, members in by_rhs.items():
                groups.setdefault((value, tuple(members)), []).append(uid)
        rows: list[dict[str, Any]] = []
        for k, ((rhs, scs), uids) in enumerate(groups.items(), start=1):
            rows.append(
                {
                    "name": f"maule_ahorro_cota_colbun_1oct_{k}",
                    "rhs": rhs,
                    "relaxed": rhs < volume,
                    "scenarios": list(scs),
                    "stages": uids,
                    "domain": "for(scenario in {"
                    + ", ".join(str(s) for s in scs)
                    + "}, stage in {"
                    + ", ".join(str(u) for u in uids)
                    + "})",
                }
            )
        row_of = {
            (uid, sc): row["name"]
            for row in rows
            for uid in row["stages"]
            for sc in row["scenarios"]
        }
        for rel in relaxed:
            self._hard_first_note(
                "maule_colbun_422_3",
                row_of[(rel["stage"], rel["scenario"])],
                "relaxed",
                "A25 §6 'siempre que la condición hidrológica así lo permita':"
                f" hydrology {rel['hydrology']} cannot reach V(422.3 m) ="
                f" {volume:g} hm3 for any decision (upper bound"
                f" {rel['ub']:.3f} hm3 − fixed savings {rel['deduction']:.3f}"
                f" hm3 = {rel['ub_net']:.3f} hm3): hard row at the bound, no"
                " penalty",
                volume=volume,
                scenario=rel["scenario"],
                hydrology=rel["hydrology"],
                stage=rel["stage"],
                year=rel["year"],
                ub=_round(rel["ub"]),
                deduction=_round(rel["deduction"]),
                rhs=_round(rel["rhs"]),
            )
        return keep, rows

    def _pehuenche_context(  # noqa: PLR0913
        self,
        sav: dict[str, Any],
        seasons: list[dict[str, Any] | None],
        rain: dict[int, float],
        ret_fmax: list[float],
        expiry: int,
    ) -> dict[str, Any] | None:
        pcfg = dict(sav.get("pehuenche") or {})
        if not pcfg.get("enabled", True):
            return None
        shares = dict(pcfg.get("shares") or DEFAULT_PEHUENCHE_SHARES)
        share = sum(float(v) for v in shares.values())
        factors = _month_map(pcfg.get("factors"), DEFAULT_PEHUENCHE_FACTORS)
        f_low = float(pcfg.get("low_level_factor", 1.6))
        low_months = {
            month_number(m) for m in pcfg.get("low_level_months", ["mar", "apr"])
        }
        pspill = _month_map(pcfg.get("spill_fraction"), {})
        loss = float(sav.get("loss_factor", 0.98))
        lcfg = colbun_level_config(sav)
        v4223 = lcfg.get("volume_422_3")
        if v4223 is None:
            low_months = set()  # no level → factor never switches
            _logger.warning(
                "maule savings: no Colbún volume at 422.3 m — the Pehuenche"
                " 1.6 factor is never applied."
            )
        n = len(self._stages)
        fm_norm = [0.0] * n
        fm_high = [0.0] * n
        fm_low = [0.0] * n
        dep: list[tuple[float, int]] = []
        ret: list[tuple[tuple[float, float, float, bool], int]] = []
        for i in range(n):
            month, uid, season = self._months[i], self._uids[i], seasons[i]
            if season is None:
                continue
            keep = 1.0 - pspill.get(month, 0.0)
            fac = factors.get(month, 0.0) * keep
            sm = {month_number(m) for m in season["saving_months"]}
            if month in sm:
                # Volumes saved are counted after the ×0.98 losses, like
                # the Colbún account (§4.c registers them in both).
                dep.append((fac * share * loss * (1.0 - rain.get(month, 0.0)), uid))
            if ret_fmax[i] > 0.0:
                cap = share * ret_fmax[i]
                if month in low_months:
                    fm_high[i] = cap
                    fm_low[i] = cap
                    ret.append(((0.0, fac, f_low * keep, True), uid))
                else:
                    fm_norm[i] = cap
                    ret.append(((fac, 0.0, 0.0, False), uid))
        ret_uids = {uid for _, uid in ret}
        idle = [uid for uid in self._uids if uid not in ret_uids]
        ret_groups = self._with_domain(_group(ret))
        for grp in ret_groups:
            grp["f_norm"], grp["f_high"], grp["f_low"], grp["low"] = grp["value"]
        return {
            "share": _round(share),
            "emax": float(sav.get("max_volume", 250.0)),
            "expiry_month": MONTHS[expiry - 1],
            "fmax_norm": self._to_tb(fm_norm),
            "fmax_high": self._to_tb(fm_high),
            "fmax_low": self._to_tb(fm_low),
            "has_low": any(v > 0.0 for v in fm_low),
            "v4223": None if v4223 is None else float(v4223),
            "dep_groups": self._with_domain(_group(dep)),
            "ret_groups": ret_groups,
            "complement": bool(pcfg.get("complement_from_lmaule", True)),
            "idle_domain": domain(idle) if idle else None,
            "eini": float(pcfg.get("initial_balance", 0.0)),
        }

    # ------------------------------------------------------------ DOH–Enel
    def _doh_context(self, doh: dict[str, Any]) -> dict[str, Any]:
        records = list(doh.get("seasons") or [])
        if records and any(y is None for y in self._years):
            raise ValueError("maule DOH-Enel: seasons need 'first_stage_year'")
        n = len(self._stages)
        emax = [0.0] * n
        gen_stages: list[int] = []
        reset_months: set[int] = set()
        charged: list[str] | None = None
        mixed: list[dict[str, Any]] = []
        ns = float(
            self._cfg.get("costo_riego_ns_maule") or DEFAULT_COSTO_RIEGO_NS_MAULE
        )
        penalty = _round(float(doh.get("mixed_use_penalty") or ns / HM3_PER_M3S_H))
        eini = 0.0
        for rec in records:
            vol = rec.get("gen_ordinary_volume")
            if vol is not None:
                y0, m0 = _year_month(rec["gen_from"])
                y1, m1 = _year_month(rec["gen_to"])
                reset_months.add(m0)
                rec_charged = list(
                    rec.get(
                        "charged_rights",
                        ["maule_gasto_normal_elec", "maule_gasto_ordinario_elec"],
                    )
                )
                if charged is not None and rec_charged != charged:
                    raise ValueError(
                        "maule DOH-Enel: charged_rights must match across seasons"
                    )
                charged = rec_charged
                for i in range(n):
                    ym = (int(self._years[i] or 0), self._months[i])
                    if (y0, m0) <= ym <= (y1, m1):
                        emax[i] = float(vol)
                        gen_stages.append(self._uids[i])
                        if i == 0:
                            eini = float(rec.get("initial_remaining", vol))
            for key, vol_m in dict(rec.get("mixed_use") or {}).items():
                ym = _year_month(key)
                idxs = [
                    i
                    for i in range(n)
                    if (int(self._years[i] or 0), self._months[i]) == ym
                ]
                if not idxs:
                    continue
                total_h = sum(self._stage_hours(i) for i in idxs)
                for i in idxs:
                    mixed.append(
                        {
                            "stage": self._uids[i],
                            "volume": _round(
                                float(vol_m) * self._stage_hours(i) / total_h
                            ),
                            "label": f"{rec.get('name', '')} {key}".strip(),
                        }
                    )
        if len(reset_months) > 1:
            raise ValueError(
                "maule DOH-Enel: every season must start in the same month"
            )
        flow = doh.get("mixed_use_flow") or self._cfg.get("anchor_gen_ref_invernada")
        if mixed and not flow:
            raise ValueError(
                "maule DOH-Enel: mixed-use volume needs the Invernada release"
                " ('mixed_use_flow' or the anchored Invernada central)"
            )
        if self._hard_first and mixed:
            penalty = None
            mixed = self._hard_mixed(mixed, doh)
        return {
            "ledger": bool(gen_stages),
            "emax": self._to_tb(emax),
            "eini": eini,
            "reset_month": MONTHS[next(iter(reset_months)) - 1]
            if reset_months
            else None,
            "gen_domain": domain(gen_stages) if gen_stages else None,
            "charged": charged or [],
            "mixed": mixed,
            "mixed_flow": flow,
            "penalty": penalty,
        }

    def _hard_mixed(
        self, mixed: list[dict[str, Any]], doh: dict[str, Any]
    ) -> list[dict[str, Any]]:
        """Hard-first DOH–Enel mixed-use volumes (DOS b–d: Enel supplies).

        The supply is an obligation of Enel: a HARD row.  A stage's
        volume above what the Invernada release can turbine in the stage
        (``mixed_use_fmax`` or ``qmax_invernada`` m³/s × hours) is
        provably undeliverable and is clipped.
        """
        qmax = float(
            doh.get("mixed_use_fmax") or self._cfg.get("qmax_invernada", 200.0) or 0.0
        )
        hours = {uid: self._stage_hours(i) for i, uid in enumerate(self._uids)}
        out = []
        for m in mixed:
            cap = qmax * hours.get(m["stage"], 0.0) * HM3_PER_M3S_H
            vol = float(m["volume"])
            action = "hard"
            if 0.0 < cap < vol:
                vol = cap
                action = "adjusted"
            self._hard_first_note(
                "maule_doh_mixed_use",
                f"maule_doh_enel_uso_mixto_s{m['stage']}",
                action,
                f"{float(m['volume']):g} hm3 -> {vol:g} hm3 (release cap {cap:g} hm3)",
            )
            out.append({**m, "volume": _round(vol)})
        return out

    # ------------------------------------------------------------ public
    def context(self) -> dict[str, Any] | None:
        """Template context, or ``None`` when no mechanism is enabled."""
        sav, doh = self.savings_cfg, self.doh_cfg
        if sav is None and doh is None:
            return None
        if not self._stages:
            raise ValueError(
                "maule agreements 2025 need stage metadata (calendar months)"
            )
        ctx: dict[str, Any] = {
            "res_colbun": self._cfg["central_colbun"],
            "res_maule": self._cfg["central_maule"],
            "savings": None,
            "doh": None,
        }
        if sav is not None:
            ctx["savings"] = self._savings_context(self._near_term(sav))
        if doh is not None:
            ctx["doh"] = self._doh_context(doh)
        return ctx

    @staticmethod
    def armerillo_terms(ctx: dict[str, Any] | None) -> tuple[str, str]:
        """Extra (lhs, rhs) terms of the Res. 105 Armerillo row."""
        if not ctx or not ctx.get("savings"):
            return "", ""

        def s_sum(name: str) -> str:
            return f"sum{{b in stage}} dur[b] * flow_right('{name}').flow"

        lhs = f" + {s_sum('maule_ahorro_deposito')}"
        # physical release: r leaves Colbún to the irrigators directly, so
        # it does not raise the Armerillo allowance of qa105 (§3.2c).
        physical = ctx["savings"].get("release") == "physical"
        rhs = "" if physical else f" + {s_sum('maule_ahorro_devolucion')}"
        peh = ctx["savings"].get("pehuenche")
        if peh and peh.get("complement"):
            rhs += f" - {s_sum('maule_ahorro_peh_complemento_lmaule')}"
        return lhs, rhs

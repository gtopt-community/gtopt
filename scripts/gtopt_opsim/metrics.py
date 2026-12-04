# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Performance metrics of a simulated run.

Balancing (NERC BAL-001-2 / BAL-002-3, single balancing area, the
interconnection = the area, so ``B_S = B``):

* **CPS1** = ``(2 - CF) * 100 %`` with
  ``CF = mean_minutes[(ACE_m / (-10 B)) * dF_m] / epsilon1^2`` (clock-
  minute averages); >= 100 % passes;
* **CPS2-like** -- share of 10-minute periods with
  ``|ACE_10| <= L10 = 1.65 epsilon10 sqrt((-10 B)(-10 B_S))`` (the
  retired BAL-001-0 CPS2, kept as a diagnostic);
* **BAAL** -- per clock minute ``BAAL_high = -10 B (FTL_high - FS)^2 /
  (FA - FS)`` (over-frequency, ``FTL = FS +/- 3 epsilon1``) and the
  symmetric low limit; a violation is an exceedance longer than 30
  consecutive minutes;
* **disturbance recovery** (BAL-002 style) per unit trip: time for ACE
  to return to ``min(0, ACE_pre)``, against 15 minutes.

Economics and operations: production cost (incl. shed load at VOLL),
energy balance, curtailment, ramp shortfall (MWh the ramp limits left
between the commanded and the actual output), regulation and governor
deployment, engine latency vs deadline, network overloads.
"""

from __future__ import annotations

import math
from collections import defaultdict
from typing import Any

import numpy as np

from gtopt_opsim.simulator import SimResult

#: BAL-002 contingency event recovery period [s].
RECOVERY_PERIOD_S = 900.0
#: BAAL exceedances longer than this many clock minutes are violations.
BAAL_MINUTES = 30


def _col(rows: list[dict[str, Any]], key: str) -> np.ndarray:
    return np.array([r[key] for r in rows], dtype=float)


def _block_means(t: np.ndarray, x: np.ndarray, width_s: float) -> np.ndarray:
    keys = np.floor(t / width_s + 1e-9).astype(int)
    out = defaultdict(list)
    for k, v in zip(keys, x, strict=True):
        out[int(k)].append(float(v))
    return np.array([np.mean(out[k]) for k in sorted(out)])


def _longest_run(flags: np.ndarray) -> int:
    best = cur = 0
    for f in flags:
        cur = cur + 1 if f else 0
        best = max(best, cur)
    return best


def balancing(
    t: np.ndarray,
    df: np.ndarray,
    ace: np.ndarray,
    bias: float,
    eps1: float,
    eps10: float,
) -> dict[str, float]:
    """CPS1, CPS2-like and BAAL of the ACE / frequency series."""
    beta10 = -10.0 * bias  # MW/Hz, > 0
    ace_m = _block_means(t, ace, 60.0)
    df_m = _block_means(t, df, 60.0)
    cf = float(np.mean((ace_m / beta10) * df_m)) / (eps1 * eps1)
    ace_10 = _block_means(t, ace, 600.0)
    l10 = 1.65 * eps10 * math.sqrt(beta10 * beta10)
    ftl = 3.0 * eps1
    with np.errstate(divide="ignore", invalid="ignore"):
        baal_high = np.where(df_m > 0.0, beta10 * ftl * ftl / df_m, np.inf)
        baal_low = np.where(df_m < 0.0, -beta10 * ftl * ftl / -df_m, -np.inf)
    exceed = (ace_m > baal_high) | (ace_m < baal_low)
    longest = _longest_run(exceed)
    return {
        "cps1_pct": (2.0 - cf) * 100.0,
        "cps2_pct": float(np.mean(np.abs(ace_10) <= l10) * 100.0),
        "l10_mw": l10,
        "baal_exceed_minutes": int(np.sum(exceed)),
        "baal_longest_minutes": longest,
        "baal_violation": bool(longest > BAAL_MINUTES),
        "minutes": len(ace_m),
    }


def disturbances(
    t: np.ndarray, ace: np.ndarray, df: np.ndarray, result: SimResult
) -> list[dict[str, Any]]:
    """Recovery of ACE after every unit trip (BAL-002 style)."""
    out = []
    for ev in result.events:
        if ev.action != "trip":
            continue
        pre = (t < ev.t_s) & (t >= ev.t_s - 60.0)
        ace_pre = float(np.mean(ace[pre])) if np.any(pre) else 0.0
        target = min(0.0, ace_pre)
        after = t >= ev.t_s
        recovered = after & (ace >= target - 1e-6) & (t > ev.t_s)
        # The first instant after the ACE dipped below the target.
        dipped = after & (ace < target - 1e-6)
        rec_t = math.nan
        if np.any(dipped):
            first_dip = t[np.argmax(dipped)]
            ok = recovered & (t > first_dip)
            if np.any(ok):
                rec_t = float(t[np.argmax(ok)] - ev.t_s)
        else:
            rec_t = 0.0
        win = after & (t <= ev.t_s + 60.0)
        nadir = float(np.min(df[win])) if np.any(win) else math.nan
        out.append(
            {
                "time_s": ev.t_s,
                "unit": ev.target,
                "ace_pre_mw": ace_pre,
                "recovery_s": rec_t,
                "recovered_in_15min": bool(
                    math.isfinite(rec_t) and rec_t <= RECOVERY_PERIOD_S
                ),
                "nadir_df_hz": nadir,
            }
        )
    return out


def engine_stats(result: SimResult) -> dict[str, Any]:
    """Engine latency vs deadline and fallbacks."""
    out: dict[str, Any] = {}
    for kind in ("dispatch", "regulate"):
        recs = [r for r in result.calls if r.kind == kind]
        if not recs:
            continue
        wall = np.array([r.wall_s for r in recs])
        lat = np.array([r.latency_s for r in recs])
        out[kind] = {
            "calls": len(recs),
            "missed": int(sum(r.missed for r in recs)),
            "wall_mean_s": float(np.mean(wall)),
            "wall_p95_s": float(np.percentile(wall, 95)),
            "wall_max_s": float(np.max(wall)),
            "latency_max_s": float(np.max(lat)),
            "deadline_s": float(recs[0].deadline_s),
        }
    fallbacks = [r["fallback"] for r in result.logs.engine if r["fallback"]]
    out["fallbacks"] = len(fallbacks)
    return out


def compute(result: SimResult) -> dict[str, Any]:
    """All metrics of a run as a JSON-ready dict."""
    rows = result.logs.system
    if not rows:
        raise ValueError("no logged steps")
    sc = result.scenario
    t = _col(rows, "time_s")
    dt = _col(rows, "dt_s") * sc.options.log_every
    hours = dt / 3600.0
    df = _col(rows, "df_hz")
    ace = _col(rows, "ace_mw")
    bal = balancing(
        t,
        df,
        ace,
        result.bias_mw_per_0p1hz,
        sc.system.epsilon1_hz,
        sc.system.epsilon10_hz,
    )
    shed = _col(rows, "shed_mw")
    band_up = _col(rows, "reg_band_up_mw")
    band_dn = _col(rows, "reg_band_down_mw")
    need = _col(rows, "agc_need_mw")
    saturated = (need > band_up + 1e-6) | (need < -band_dn - 1e-6)
    metrics: dict[str, Any] = {
        "steps": len(rows),
        "duration_s": float(np.sum(dt)),
        "bias_mw_per_0p1hz": result.bias_mw_per_0p1hz,
        "base_mva": result.base_mva,
        "cost": {
            "total": float(np.sum(_col(rows, "cost_rate") * hours)),
            "shed_mwh": float(np.sum(shed * hours)),
        },
        "energy_mwh": {
            "demand": float(np.sum(_col(rows, "demand_mw") * hours)),
            "generation": float(np.sum(_col(rows, "gen_mw") * hours)),
            "renewable": float(np.sum(_col(rows, "renewable_mw") * hours)),
            "curtailed": float(np.sum(_col(rows, "curtailed_mw") * hours)),
        },
        "frequency": {
            "min_hz": float(np.min(_col(rows, "df_min_hz"))) + sc.system.f0_hz,
            "max_hz": float(np.max(df)) + sc.system.f0_hz,
            "rms_df_hz": float(np.sqrt(np.mean(df * df))),
            "pct_outside_ftl": float(
                np.mean(np.abs(df) > 3.0 * sc.system.epsilon1_hz) * 100.0
            ),
        },
        "ace": {
            "rms_mw": float(np.sqrt(np.mean(ace * ace))),
            "max_abs_mw": float(np.max(np.abs(ace))),
        },
        "nerc": bal,
        "disturbances": disturbances(t, ace, df, result),
        "ramp": {
            "shortfall_mwh": float(np.sum(_col(rows, "ramp_shortfall_mw") * hours)),
            "limited_unit_steps": int(np.sum(_col(rows, "ramp_limited_units"))),
        },
        "reserves": {
            "regulation_max_up_mw": float(np.max(_col(rows, "reg_deployed_mw"))),
            "regulation_max_down_mw": float(-np.min(_col(rows, "reg_deployed_mw"))),
            "regulation_saturated_pct": float(np.mean(saturated) * 100.0),
            "governor_max_up_mw": float(np.max(_col(rows, "governor_mw"))),
            "governor_max_down_mw": float(-np.min(_col(rows, "governor_mw"))),
        },
        "engine": engine_stats(result),
    }
    if result.telemetry:
        metrics["telemetry"] = dict(result.telemetry)
    if result.logs.lines:
        lines = result.logs.lines
        over = _col(lines, "overload_mw")
        lt = _col(lines, "time_s")
        step_h = float(hours[0])
        metrics["network"] = {
            "overload_mwh": float(np.sum(over) * step_h),
            "overload_steps": int(len({float(x) for x in lt[over > 1e-6]})),
            "islanded_steps": int(len({r["time_s"] for r in lines if r["islanded"]})),
        }
    return metrics

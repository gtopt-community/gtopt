# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cost recovery, NPV and IRR of the new unit from its market margin.

The unit is a fixed, already-decided capacity, so its economics are a
private-investor check of the margin the LMPs pay it:

* **annualised cost** ``capex·CRF(wacc, life) + fixed O&M`` (capex per MW
  of power plus, for a BESS, per MWh of energy);
* **annual margin** of each calendar year of the horizon, ``Σ λ·(gen −
  charge)·Δ − Σ c·gen·Δ``, annualised to 8760 h when the year is only
  partly in the horizon;
* **cost recovery** = mean annualised margin / annualised cost;
* **NPV / IRR** of ``[−capex, m_1 − FOM, …, m_L − FOM]``: year ``y`` of the
  economic life uses the horizon's year ``y`` margin, and the mean
  annualised margin once the horizon is exhausted (stated assumption —
  the study horizon is shorter than the life).

Per scenario (hydrology) and for the probability-weighted mean.  The
finance primitives are :mod:`gtopt_private_eval.finance`.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
import pandas as pd

from gtopt_private_eval.finance import crf, irr, npv, payback

from .stats import UnitStats

HOURS_PER_YEAR = 8760.0


@dataclass
class Economics:  # pylint: disable=too-many-instance-attributes
    """Unit economics inputs (case currency)."""

    capex: float = 0.0  #: overnight per MW
    energy_capex: float = 0.0  #: overnight per MWh (BESS)
    fixed_om: float = 0.0  #: per MW-year
    life: float = 25.0
    wacc: float = 0.07

    def total_capex(self, power: float, energy: float | None) -> float:
        """Overnight investment of the unit."""
        return self.capex * power + self.energy_capex * (energy or 0.0)

    def annual_cost(self, power: float, energy: float | None) -> float:
        """Annualised capex + fixed O&M per year."""
        cap = self.total_capex(power, energy)
        return cap * crf(self.wacc, self.life) + self.fixed_om * power


def annual_margins(stats: UnitStats) -> pd.DataFrame:
    """Annualised margin per scenario and year (+ the hours covered)."""
    by = stats.by_year[stats.by_year["statistic"] == "scenario"]
    out = by[["scenario", "hydrology", "probability", "year", "hours"]].copy()
    margin = by["revenue"] - by["opcost"]
    out["margin"] = margin.to_numpy()
    scale = HOURS_PER_YEAR / by["hours"].where(by["hours"] > 0)
    out["margin_annualised"] = (margin * scale).to_numpy()
    out["energy_annualised"] = (by["energy"] * scale).to_numpy()
    return out.reset_index(drop=True)


def _flows(
    margins: list[float], econ: Economics, cap: float, fom: float
) -> list[float]:
    life = max(int(round(econ.life)), 1)
    tail = float(np.mean(margins)) if margins else 0.0
    years = [margins[y] if y < len(margins) else tail for y in range(life)]
    return [-cap] + [m - fom for m in years]


def economics_table(stats: UnitStats, econ: Economics) -> pd.DataFrame:
    """One row per scenario plus the probability-weighted mean."""
    unit = stats.unit
    cap = econ.total_capex(unit.capacity, unit.energy)
    fom = econ.fixed_om * unit.capacity
    annual_cost = econ.annual_cost(unit.capacity, unit.energy)
    am = annual_margins(stats)
    rows = []
    weights = []
    for (suid, hyd, prob), sub in am.groupby(
        ["scenario", "hydrology", "probability"], dropna=False
    ):
        sub = sub.sort_values("year")
        # A year with few horizon hours annualises noisily: weight by hours.
        hrs = sub["hours"].to_numpy(dtype=float)
        mm = sub["margin_annualised"].to_numpy(dtype=float)
        mean_margin = float(np.average(mm, weights=hrs)) if hrs.sum() > 0 else 0.0
        energy = float(np.average(sub["energy_annualised"], weights=hrs))
        rows.append(_row(suid, hyd, mean_margin, energy, list(mm), econ, cap, fom))
        rows[-1]["annual_cost"] = annual_cost
        weights.append(float(prob))
    frame = pd.DataFrame(rows)
    w = np.asarray(weights, dtype=float)
    w = w / w.sum() if w.sum() > 0 else w
    by_year = am.pivot_table(
        index="year", columns="scenario", values="margin_annualised"
    )
    mean_years = list((by_year.fillna(0.0).to_numpy() @ w)) if len(w) else []
    mean_margin = float(frame["annual_margin"].to_numpy() @ w)
    energy = float(frame["annual_energy_mwh"].to_numpy() @ w)
    mrow = _row("mean", None, mean_margin, energy, mean_years, econ, cap, fom)
    mrow["annual_cost"] = annual_cost
    frame = pd.concat([frame, pd.DataFrame([mrow])], ignore_index=True)
    if annual_cost > 0:
        frame["cost_recovery"] = frame["annual_margin"] / annual_cost
    else:
        frame["cost_recovery"] = np.nan
    energy_mwh = frame["annual_energy_mwh"].where(frame["annual_energy_mwh"] > 0)
    frame["lcoe"] = annual_cost / energy_mwh + unit.gcost
    return frame


def _row(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    suid: object,
    hyd: object,
    margin: float,
    energy: float,
    years: list[float],
    econ: Economics,
    cap: float,
    fom: float,
) -> dict[str, object]:
    flows = _flows(years, econ, cap, fom)
    return {
        "scenario": suid,
        "hydrology": hyd,
        "capex": cap,
        "fixed_om": fom,
        "annual_margin": margin,
        "annual_energy_mwh": energy,
        "npv": npv(econ.wacc, flows),
        "irr": irr(flows),
        "payback_years": payback(flows),
        "discounted_payback_years": payback(flows, econ.wacc),
    }

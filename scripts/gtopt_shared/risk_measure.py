# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read ``risk_measure.csv`` and undo the risk weights of the duals.

In a mean-CVaR run (``model_options.risk_measure = cvar``) gtopt divides
the duals by the true probability p_s, but the LP weighted the scenario
with its risk-adjusted probability π_s: every dual written is
ζ_s = π_s / p_s times the scenario's own marginal value.  A physical price
(USD/MWh of that scenario) is the dual divided by ζ_s.
"""

from __future__ import annotations

import csv
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import TypeVar

Key = TypeVar("Key", bound=tuple[int, ...])


@dataclass
class RiskScenario:
    """One row of ``risk_measure.csv`` (mean-CVaR objective)."""

    scenario: int
    probability: float  #: p_s
    cost: float  #: O_s, the scenario's discounted operating cost
    excess: float  #: u_s = max(O_s − η, 0)
    dual: float  #: μ_s, dual of the CVaR row of s
    risk_probability: float  #: π_s = (1 − λ)·p_s + μ_s
    risk_factor: float  #: ζ_s = π_s / p_s
    eta: float = 0.0  #: η, the value at risk
    alpha: float = 0.0
    weight: float = 0.0
    measure: str = "cvar"  #: cvar | trim
    rank_by: str = "cost"  #: cost (endogenous) | index (Scenario.risk_index)
    tail: str = "upper"


def read_risk_measure_csv(rdir: Path) -> list[RiskScenario]:
    """Rows of ``<rdir>/risk_measure.csv`` (empty when absent)."""
    path = rdir / "risk_measure.csv"
    if not path.is_file():
        return []
    out: list[RiskScenario] = []
    with open(path, encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            out.append(
                RiskScenario(
                    scenario=int(row["scenario"]),
                    probability=float(row["probability"]),
                    cost=float(row["cost"]),
                    excess=float(row["excess"]),
                    dual=float(row["dual"]),
                    risk_probability=float(row["risk_probability"]),
                    risk_factor=float(row["risk_factor"]),
                    eta=float(row["eta"]),
                    alpha=float(row["alpha"]),
                    weight=float(row["weight"]),
                    measure=row.get("measure") or "cvar",
                    rank_by=row.get("rank_by") or "cost",
                    tail=row.get("tail") or "upper",
                )
            )
    return out


def physical_dual_scale(risk: Sequence[RiskScenario]) -> dict[int, float]:
    """``{scenario: 1/ζ_s}``: the factor from a written to a physical dual.

    Empty for a risk-neutral run.  A scenario with π_s = 0 (all the weight
    on the tail, the scenario outside it) gets 0: its dispatch is unpriced.
    """
    if sum(r.risk_probability for r in risk) <= 0.0:
        return {}
    return {
        r.scenario: 1.0 / r.risk_factor if r.risk_factor > 0.0 else 0.0 for r in risk
    }


def rescale_duals(
    data: dict[Key, float], scale: Mapping[int, float]
) -> dict[Key, float]:
    """Divide every dual of scenario s (first key) by ζ_s."""
    if not scale:
        return data
    return {k: v * scale.get(k[0], 1.0) for k, v in data.items()}

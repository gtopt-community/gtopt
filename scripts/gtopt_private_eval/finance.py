# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cash-flow engine: EBITDA, depreciation, NPV, IRR, payback; optional
income tax and debt.

The base analysis is deliberately **pre-tax**: no income tax and no tax
shield.  Cash flow of year ``y >= 1`` is EBITDA = revenues − operating
costs minus the year's lifecycle investments (augmentation, overhauls,
decommissioning; none by default); year 0 carries the overnight capex.
Depreciation is reported (straight line) only to form EBIT; it is not a
cash flow.  Discounting uses the project's pre-tax private WACC, the
same kind of rate gtopt's annuities use (``annual_capcost = overnight ×
CRF(wacc, life)``), so the private NPV and the planning annuity view are
directly comparable.

Two optional layers sit on top of the pre-tax flows and never change
them (both off by default):

* :func:`after_tax` — corporate income tax on EBITDA − tax depreciation
  (straight line or accelerated = normal tax life / 3), with loss
  carry-forward; NPV / IRR at an after-tax WACC (:class:`TaxResult`).
* :func:`levered` — a debt tranche (share of capex, tenor, rate;
  annuity, linear or sculpted repayment), the interest tax shield when
  the tax is on, DSCR per year and the equity IRR (:class:`DebtResult`).
"""

from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.numeric import capital_recovery_factor


def crf(rate: float, life: float) -> float:
    """Capital recovery factor ``r(1+r)^n / ((1+r)^n − 1)`` (``1/n`` at 0).

    :func:`gtopt_shared.numeric.capital_recovery_factor` with a positive
    ``life`` required (``rate <= -1`` gives 0).
    """
    if life <= 0:
        raise ValueError("life must be positive")
    return capital_recovery_factor(rate, life)


def npv(rate: float, flows: Sequence[float]) -> float:
    """Net present value of ``flows[y]`` at the end of year ``y``."""
    return sum(cf / (1.0 + rate) ** y for y, cf in enumerate(flows))


def irr(flows: Sequence[float], lo: float = -0.99, hi: float = 10.0) -> float | None:
    """Internal rate of return by bisection; ``None`` if no sign change."""
    f_lo, f_hi = npv(lo, flows), npv(hi, flows)
    if not (math.isfinite(f_lo) and math.isfinite(f_hi)) or f_lo * f_hi > 0:
        return None
    for _ in range(200):
        mid = 0.5 * (lo + hi)
        f_mid = npv(mid, flows)
        if abs(f_mid) < 1e-9 or hi - lo < 1e-12:
            return mid
        if f_lo * f_mid <= 0:
            hi = mid
        else:
            lo, f_lo = mid, f_mid
    return 0.5 * (lo + hi)


def payback(flows: Sequence[float], rate: float = 0.0) -> float | None:
    """Years until the (discounted) cumulative cash flow turns >= 0.

    Linear interpolation inside the year; ``None`` if never.
    """
    cum = 0.0
    for y, cf in enumerate(flows):
        dcf = cf / (1.0 + rate) ** y
        if cum < 0.0 <= cum + dcf and y > 0:
            return (y - 1) + (-cum / dcf if dcf > 0 else 0.0)
        cum += dcf
    return 0.0 if flows and flows[0] >= 0 else None


#: lifecycle cash items that are expenses (deducted when paid), not
#: capitalised investments (depreciated)
EXPENSED = frozenset({"decommissioning"})


@dataclass
class YearRow:
    """One operating year (all money in $ of the case currency)."""

    year: int
    revenues: dict[str, float]
    costs: dict[str, float]
    energy_mwh: float
    depreciation: float
    #: lifecycle cash out of the year outside EBITDA (augmentation,
    #: overhaul, decommissioning) [$]; empty by default
    investment: dict[str, float] = field(default_factory=dict)

    @property
    def invested(self) -> float:
        return sum(self.investment.values())

    @property
    def cash_flow(self) -> float:
        """Pre-tax cash flow of the year: EBITDA − lifecycle investment."""
        return self.ebitda - self.invested

    @property
    def revenue(self) -> float:
        return sum(self.revenues.values())

    @property
    def opex(self) -> float:
        return sum(self.costs.values())

    @property
    def ebitda(self) -> float:
        return self.revenue - self.opex

    @property
    def ebit(self) -> float:
        return self.ebitda - self.depreciation

    @property
    def ebit_margin(self) -> float | None:
        return self.ebit / self.revenue if abs(self.revenue) > 1e-9 else None

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "year": self.year,
            "revenues": dict(self.revenues),
            "costs": dict(self.costs),
            "revenue": self.revenue,
            "opex": self.opex,
            "ebitda": self.ebitda,
            "depreciation": self.depreciation,
            "ebit": self.ebit,
            "ebit_margin": self.ebit_margin,
            "energy_mwh": self.energy_mwh,
        }
        if self.investment:
            out["investment"] = dict(self.investment)
            out["cash_flow"] = self.cash_flow
        return out


@dataclass
class CashFlowResult:
    """Pre-tax evaluation of one project."""

    capex: float
    life: int
    wacc: float
    years: list[YearRow] = field(default_factory=list)
    #: after-tax view (:func:`after_tax`; None = off)
    tax: TaxResult | None = None
    #: levered view (:func:`levered`; None = off)
    debt: DebtResult | None = None

    @property
    def flows(self) -> list[float]:
        return [-self.capex] + [r.cash_flow for r in self.years]

    @property
    def npv(self) -> float:
        return npv(self.wacc, self.flows)

    @property
    def irr(self) -> float | None:
        return irr(self.flows) if self.capex > 0 else None

    @property
    def payback(self) -> float | None:
        return payback(self.flows)

    @property
    def discounted_payback(self) -> float | None:
        return payback(self.flows, self.wacc)

    @property
    def equivalent_annual(self) -> float:
        """NPV spread as an annuity over the life at the WACC [$/yr]."""
        return self.npv * crf(self.wacc, self.life)

    def lcoe(self) -> float | None:
        """(capex + PV of all operating costs) / PV of energy [$/MWh]."""
        pv_e = sum(r.energy_mwh / (1.0 + self.wacc) ** r.year for r in self.years)
        if pv_e <= 1e-9:
            return None
        pv_c = self.capex + sum(
            (r.opex + r.invested) / (1.0 + self.wacc) ** r.year for r in self.years
        )
        return pv_c / pv_e

    def totals(self, attr: str) -> dict[str, float]:
        """Undiscounted life totals of ``revenues`` or ``costs`` by component."""
        out: dict[str, float] = {}
        for r in self.years:
            for k, v in getattr(r, attr).items():
                out[k] = out.get(k, 0.0) + v
        return out

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "capex": self.capex,
            "life": self.life,
            "wacc": self.wacc,
            "npv": self.npv,
            "irr": self.irr,
            "payback": self.payback,
            "discounted_payback": self.discounted_payback,
            "equivalent_annual": self.equivalent_annual,
            "lcoe": self.lcoe(),
            "years": [r.to_dict() for r in self.years],
        }
        if self.tax is not None:
            out["after_tax"] = self.tax.to_dict()
        if self.debt is not None:
            out["levered"] = self.debt.to_dict()
        return out


def _at(value: float | Sequence[float], y: int) -> float:
    """Year-``y`` (1-based) value of a constant or a per-year list."""
    if isinstance(value, (int, float)):
        return float(value)
    if not value:
        return 0.0
    return float(value[min(y - 1, len(value) - 1)])


def build_cash_flows(
    *,
    capex: float,
    life: int,
    wacc: float,
    revenues: Mapping[str, float | Sequence[float]],
    costs: Mapping[str, float | Sequence[float]],
    energy_mwh: float | Sequence[float],
    depreciation_life: int | None = None,
    investments: Mapping[str, Mapping[int, float]] | None = None,
) -> CashFlowResult:
    """Yearly pre-tax cash flows of a project.

    ``revenues`` / ``costs`` map a component name to a constant yearly
    value or to a per-year list (the last entry repeats); so does
    ``energy_mwh``.  Depreciation is straight line over
    ``depreciation_life`` (default: ``life``).  ``investments`` maps a
    lifecycle item (``augmentation``, ``overhaul``, ``decommissioning``)
    to ``{year: $}`` paid at the end of that operating year; a
    capitalised item (not in :data:`EXPENSED`) is depreciated straight
    line over the remaining life (written off when paid in the last
    year).
    """
    if life <= 0:
        raise ValueError("life must be positive")
    dep_life = depreciation_life or life
    dep = capex / dep_life
    res = CashFlowResult(capex=capex, life=life, wacc=wacc)
    extra = [0.0] * (life + 1)
    for name, sched in (investments or {}).items():
        if name in EXPENSED:
            continue
        for k, amount in sched.items():
            if not 1 <= k <= life:
                raise ValueError(f"investment {name}: year {k} outside 1..{life}")
            if k == life:
                extra[k] += amount
                continue
            for y in range(k + 1, life + 1):
                extra[y] += amount / (life - k)
    for y in range(1, life + 1):
        inv = {
            name: float(sched[y])
            for name, sched in (investments or {}).items()
            if sched.get(y)
        }
        res.years.append(
            YearRow(
                year=y,
                revenues={k: _at(v, y) for k, v in revenues.items()},
                costs={k: _at(v, y) for k, v in costs.items()},
                energy_mwh=_at(energy_mwh, y),
                depreciation=(dep if y <= dep_life else 0.0) + extra[y],
                investment=inv,
            )
        )
    return res


# ── income tax ──────────────────────────────────────────────────────

TAX_METHODS = ("straight_line", "accelerated")
LOSS_RULES = ("carry_forward", "lost", "group_relief")


@dataclass(frozen=True)
class TaxConfig:
    """Corporate income tax of one project (``finance.tax``).

    ``life`` is the normal tax life of the assets [y] (Chile: SII table,
    Res. Ex. 43/2002); ``accelerated`` uses ``life // 3`` (LIR art. 31
    N°5: a third of the normal life, decimals dropped; assets with a
    normal life of at least 3 years).  ``losses``: ``carry_forward``
    (a tax loss offsets later taxable income, at most
    ``loss_offset_limit`` × that income per year), ``lost`` (no relief)
    or ``group_relief`` (the sponsor uses the loss at once: negative
    tax).  ``wacc``: after-tax discount rate (None = pre-tax WACC ×
    (1 − rate)).
    """

    rate: float = 0.27
    life: int = 10
    method: str = "straight_line"
    losses: str = "carry_forward"
    loss_offset_limit: float = 1.0
    wacc: float | None = None

    def __post_init__(self) -> None:
        if self.method not in TAX_METHODS:
            raise ValueError(
                f"tax.depreciation {self.method!r}: expected one of"
                f" {', '.join(TAX_METHODS)}"
            )
        if self.losses not in LOSS_RULES:
            raise ValueError(
                f"tax.losses {self.losses!r}: expected one of {', '.join(LOSS_RULES)}"
            )
        if self.life <= 0:
            raise ValueError("tax life must be positive")
        if not 0.0 <= self.rate < 1.0:
            raise ValueError("tax rate must be in [0, 1)")

    @property
    def depreciation_years(self) -> int:
        """Years over which an asset is depreciated for tax."""
        if self.method == "accelerated" and self.life >= 3:
            return self.life // 3
        return self.life

    def discount_rate(self, pre_tax: float) -> float:
        return self.wacc if self.wacc is not None else pre_tax * (1.0 - self.rate)


def _spread(amount: float, start: int, years: int, life: int, out: list[float]) -> None:
    """Straight line from year ``start + 1`` over ``years``; the basis left
    at the end of the life is written off in the last year (paid in the
    last year: all of it then)."""
    if start >= life:
        out[life - 1] += amount
        return
    end = min(start + years, life)
    for y in range(start + 1, end + 1):
        out[y - 1] += amount / years
    left = amount * (1.0 - (end - start) / years)
    if left > 1e-12:
        out[life - 1] += left


def tax_depreciation(cash: CashFlowResult, cfg: TaxConfig) -> list[float]:
    """Tax depreciation of years 1..life: the capex from year 1, each
    capitalised lifecycle investment from the year after it is paid."""
    life = cash.life
    out = [0.0] * life
    years = cfg.depreciation_years
    if cash.capex:
        _spread(cash.capex, 0, years, life, out)
    for row in cash.years:
        for name, amount in row.investment.items():
            if name not in EXPENSED:
                _spread(amount, row.year, years, life, out)
    return out


def income_tax(
    taxable: Sequence[float], cfg: TaxConfig
) -> tuple[list[float], list[float]]:
    """Tax of each year and the loss carried forward at its end."""
    taxes: list[float] = []
    carried: list[float] = []
    nol = 0.0
    for ti in taxable:
        if ti < 0.0:
            if cfg.losses == "group_relief":
                taxes.append(cfg.rate * ti)
            else:
                taxes.append(0.0)
                if cfg.losses == "carry_forward":
                    nol -= ti
        else:
            use = min(nol, cfg.loss_offset_limit * ti)
            nol -= use
            taxes.append(cfg.rate * (ti - use))
        carried.append(nol)
    return taxes, carried


def _taxable(
    cash: CashFlowResult, dep: Sequence[float], interest: Sequence[float] | None
) -> list[float]:
    out = []
    for i, row in enumerate(cash.years):
        expensed = sum(v for k, v in row.investment.items() if k in EXPENSED)
        out.append(row.ebitda - dep[i] - expensed - (interest[i] if interest else 0.0))
    return out


@dataclass
class TaxResult:
    """After-tax (unlevered) view of one project."""

    rate: float
    method: str
    tax_life: int
    losses: str
    wacc: float
    capex: float
    depreciation: list[float]
    taxable_income: list[float]
    tax: list[float]
    loss_carried: list[float]
    flows: list[float]

    @property
    def npv(self) -> float:
        return npv(self.wacc, self.flows)

    @property
    def irr(self) -> float | None:
        return irr(self.flows) if self.capex > 0 else None

    @property
    def payback(self) -> float | None:
        return payback(self.flows)

    def to_dict(self) -> dict[str, Any]:
        return {
            "rate": self.rate,
            "method": self.method,
            "tax_life": self.tax_life,
            "losses": self.losses,
            "wacc": self.wacc,
            "npv": self.npv,
            "irr": self.irr,
            "payback": self.payback,
            "years": [
                {
                    "year": y + 1,
                    "tax_depreciation": self.depreciation[y],
                    "taxable_income": self.taxable_income[y],
                    "tax": self.tax[y],
                    "loss_carried": self.loss_carried[y],
                    "cash_flow": self.flows[y + 1],
                }
                for y in range(len(self.tax))
            ],
        }


def after_tax(cash: CashFlowResult, cfg: TaxConfig) -> TaxResult:
    """Unlevered after-tax flows: pre-tax cash flow − income tax.

    Taxable income = EBITDA − tax depreciation − expensed lifecycle
    items (decommissioning); the tax follows :func:`income_tax`.
    """
    dep = tax_depreciation(cash, cfg)
    taxable = _taxable(cash, dep, None)
    taxes, carried = income_tax(taxable, cfg)
    flows = [-cash.capex] + [
        row.cash_flow - taxes[i] for i, row in enumerate(cash.years)
    ]
    return TaxResult(
        rate=cfg.rate,
        method=cfg.method,
        tax_life=cfg.depreciation_years,
        losses=cfg.losses,
        wacc=cfg.discount_rate(cash.wacc),
        capex=cash.capex,
        depreciation=dep,
        taxable_income=taxable,
        tax=taxes,
        loss_carried=carried,
        flows=flows,
    )


# ── debt ────────────────────────────────────────────────────────────

REPAYMENTS = ("annuity", "linear", "sculpted")


@dataclass(frozen=True)
class DebtConfig:
    """Senior debt of one project (``finance.debt``).

    ``share`` of the overnight capex is borrowed at ``rate`` and repaid
    over ``tenor`` years (capped at the life): ``annuity`` (constant debt
    service), ``linear`` (constant principal) or ``sculpted`` (debt
    service ∝ CFADS: a constant DSCR; with ``target_dscr`` the debt is
    sized down to PV(CFADS)/target when that is less than ``share`` ×
    capex).  ``cost_of_equity`` discounts the equity flows (None = no
    equity NPV, only the equity IRR).
    """

    share: float = 0.6
    tenor: int = 15
    rate: float = 0.06
    repayment: str = "annuity"
    target_dscr: float | None = None
    cost_of_equity: float | None = None

    def __post_init__(self) -> None:
        if self.repayment not in REPAYMENTS:
            raise ValueError(
                f"debt.repayment {self.repayment!r}: expected one of"
                f" {', '.join(REPAYMENTS)}"
            )
        if not 0.0 <= self.share <= 1.0:
            raise ValueError("debt share must be in [0, 1]")
        if self.tenor <= 0:
            raise ValueError("debt tenor must be positive")
        if self.target_dscr is not None and self.target_dscr <= 0:
            raise ValueError("debt target_dscr must be positive")


@dataclass
class DebtResult:
    """Levered (project-finance) view of one project."""

    amount: float
    rate: float
    tenor: int
    repayment: str
    capex: float
    interest: list[float]
    principal: list[float]
    service: list[float]
    balance: list[float]
    cfads: list[float]
    tax: list[float] | None
    tax_shield: list[float]
    equity_flows: list[float]
    cost_of_equity: float | None = None

    @property
    def dscr(self) -> list[float | None]:
        return [
            c / s if s > 1e-9 else None
            for c, s in zip(self.cfads, self.service, strict=True)
        ]

    @property
    def min_dscr(self) -> float | None:
        vals = [d for d in self.dscr if d is not None]
        return min(vals) if vals else None

    @property
    def avg_dscr(self) -> float | None:
        vals = [d for d in self.dscr if d is not None]
        return sum(vals) / len(vals) if vals else None

    @property
    def equity_irr(self) -> float | None:
        return irr(self.equity_flows) if self.equity_flows[0] < 0 else None

    @property
    def equity_npv(self) -> float | None:
        if self.cost_of_equity is None:
            return None
        return npv(self.cost_of_equity, self.equity_flows)

    def to_dict(self) -> dict[str, Any]:
        dscr = self.dscr
        return {
            "amount": self.amount,
            "rate": self.rate,
            "tenor": self.tenor,
            "repayment": self.repayment,
            "equity": self.capex - self.amount,
            "min_dscr": self.min_dscr,
            "avg_dscr": self.avg_dscr,
            "equity_irr": self.equity_irr,
            "equity_npv": self.equity_npv,
            "cost_of_equity": self.cost_of_equity,
            "years": [
                {
                    "year": y + 1,
                    "cfads": self.cfads[y],
                    "interest": self.interest[y],
                    "principal": self.principal[y],
                    "debt_service": self.service[y],
                    "balance": self.balance[y],
                    "dscr": dscr[y],
                    "tax": None if self.tax is None else self.tax[y],
                    "tax_shield": self.tax_shield[y],
                    "equity_flow": self.equity_flows[y + 1],
                }
                for y in range(len(self.cfads))
            ],
        }


def _service(
    amount: float, cfg: DebtConfig, tenor: int, life: int, cfads: Sequence[float]
) -> list[float] | None:
    """Debt service of each year for annuity / sculpted (None = linear)."""
    if cfg.repayment == "linear":
        return None
    out = [0.0] * life
    if cfg.repayment == "annuity" or amount <= 0:
        ds = amount * crf(cfg.rate, tenor) if amount > 0 else 0.0
        for y in range(tenor):
            out[y] = ds
        return out
    pos = [max(c, 0.0) for c in cfads[:tenor]]
    pv = sum(c / (1.0 + cfg.rate) ** (y + 1) for y, c in enumerate(pos))
    if pv <= 1e-9:
        raise ValueError("sculpted debt: no positive CFADS within the tenor")
    for y, c in enumerate(pos):
        out[y] = c * amount / pv
    return out


def _amortise(
    amount: float, cfg: DebtConfig, tenor: int, life: int, cfads: Sequence[float]
) -> tuple[list[float], list[float], list[float], list[float]]:
    """Interest, principal, debt service and closing balance per year."""
    service = _service(amount, cfg, tenor, life, cfads)
    bal = amount
    interest, principal, total, balance = [], [], [], []
    for y in range(life):
        it = cfg.rate * bal if bal > 1e-9 else 0.0
        if y >= tenor:
            pr = bal  # nothing left by construction; guards rounding
        elif service is None:
            pr = amount / tenor
        else:
            pr = service[y] - it
        if y == tenor - 1:
            pr = bal
        bal -= pr
        interest.append(it)
        principal.append(pr)
        total.append(it + pr)
        balance.append(0.0 if abs(bal) < 1e-6 else bal)
    return interest, principal, total, balance


def levered(
    cash: CashFlowResult, cfg: DebtConfig, tax: TaxConfig | None = None
) -> DebtResult:
    """Debt schedule, DSCR and equity flows of one project.

    CFADS = pre-tax cash flow (EBITDA − lifecycle investment) − income
    tax, the tax computed with the interest deducted (the interest tax
    shield) when ``tax`` is given.  Sculpting with tax is a fixed point
    (the tax depends on the interest, the interest on the CFADS): solved
    by iteration.
    """
    life = cash.life
    tenor = min(cfg.tenor, life)
    ebitda = [row.cash_flow for row in cash.years]
    dep = tax_depreciation(cash, tax) if tax is not None else []
    unlev_tax = (
        income_tax(_taxable(cash, dep, None), tax)[0]
        if tax is not None
        else [0.0] * life
    )
    cfads = [e - t for e, t in zip(ebitda, unlev_tax, strict=True)]
    amount = cfg.share * cash.capex
    lev_tax: list[float] = list(unlev_tax)
    for _ in range(100):
        if cfg.repayment == "sculpted" and cfg.target_dscr is not None:
            pv = sum(
                max(c, 0.0) / (1.0 + cfg.rate) ** (y + 1)
                for y, c in enumerate(cfads[:tenor])
            )
            amount = min(cfg.share * cash.capex, pv / cfg.target_dscr)
        interest, principal, service, balance = _amortise(
            amount, cfg, tenor, life, cfads
        )
        if tax is None:
            break
        lev_tax = income_tax(_taxable(cash, dep, interest), tax)[0]
        new = [e - t for e, t in zip(ebitda, lev_tax, strict=True)]
        diff = max((abs(a - b) for a, b in zip(new, cfads, strict=True)), default=0.0)
        cfads = new
        if cfg.repayment != "sculpted" or diff <= 1e-7 * max(1.0, cash.capex):
            interest, principal, service, balance = _amortise(
                amount, cfg, tenor, life, cfads
            )
            break
    equity = [-(cash.capex - amount)] + [
        c - s for c, s in zip(cfads, service, strict=True)
    ]
    return DebtResult(
        amount=amount,
        rate=cfg.rate,
        tenor=tenor,
        repayment=cfg.repayment,
        capex=cash.capex,
        interest=interest,
        principal=principal,
        service=service,
        balance=balance,
        cfads=cfads,
        tax=lev_tax if tax is not None else None,
        tax_shield=[u - v for u, v in zip(unlev_tax, lev_tax, strict=True)],
        equity_flows=equity,
        cost_of_equity=cfg.cost_of_equity,
    )

# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Marginal emissions (LMEF) and the LNG emission value λ of every cell.

Two independent computations, compared cell by cell:

* **reference (finite difference, scipy)** — the accounted emissions
  ``E`` of the cost dispatch (emissions not priced) with the factors
  gtopt uses, and

  - ``LMEF[bus][block] = E(load + 1 MWh at bus, block) − E``
    [tCO2e/MWh];
  - ``λ[terminal][stage] = E(+1 m³ of LNG in the tank at the stage's
    first block) − E`` [tCO2e/m³_LNG]: what one more m³ emits along its
    alternative fate (flared, burnt against free energy, displacing
    coal, replacing a purchase, rerouted abroad).

* **dual (the ``gtopt_marginal_units`` rule)** — from the LMPs, the
  dispatch and the tank value of a solution (scipy or a gtopt output
  dir): the marginal unit of the block (interior, its SRMC = the LMP)
  and, for a tank-fed unit, the consequential rate
  ``e_own + hr / (1 − α) · (e_regas − λ)`` with λ from the outlet the
  tank value matches (:func:`gtopt_marginal_units.lng.outlet_tank_value`).

Accounted emissions (gtopt's emission legs):

* a tank-fed plant: ``combustion_co2_factor`` 1.268 tCO2/m³_LNG × the
  LNG it draws (``hr`` m³/MWh); a gas turbine: 2.113 tCO2/km³ × its
  ``hr`` km³/MWh; any other unit its ``co2_rate`` (coal 0.95, diesel
  0.75 tCO2/MWh);
* every m³ of LNG vaporized (plants, send-out, flare): the regas rate
  (vaporizer fuel α + terminal fugitive methane, 0.00222 tCO2e/m³ at the
  defaults, GWP100 29.8);
* every m³ flared: the flare CO2 + GWP100 · CH4 slip (98 % destruction:
  1.47134 tCO2e/m³; 91 %, the field value of Plant et al. 2022:
  2.26423 tCO2e/m³);
* a rerouted cargo: 0 at the national boundary (it leaves the system),
  its combustion abroad (1.268 tCO2/m³) at the global one;
* boil-off, spot purchases and the city gas load: 0.

The reservoir twin (``as_reservoir``) emits nothing.
"""

from __future__ import annotations

import copy
import math
from dataclasses import dataclass, field, replace

from gtopt_marginal_units.lng import (
    CH4_GWP100,
    LNG_COMBUSTION_CO2,
    Boundary,
    FlareFactors,
    TankLink,
    UnitCost,
    outlet_tank_value,
    plant_rate,
    regas_rate_of,
    tank_fed_rate,
    tank_links_from_planning,
)

from gtopt_lng_econ.lp_ref import Result, solve
from gtopt_lng_econ.model import Case, Terminal, to_planning

#: CO2 of burning one km³ of node gas [tCO2/km³] (GasNode default).
GAS_COMBUSTION_CO2 = 2.113
#: Flare factors at the field destruction efficiency (Plant et al. 2022).
FLARE_91 = FlareFactors.from_destruction(0.91)
#: Tolerances: interior dispatch [MW], SRMC = LMP [USD/MWh].
TOL_MW = 1.0e-6
TOL_PRICE = 1.0e-4


def _flare_factors(destruction: float | None) -> FlareFactors:
    if destruction is None:
        return FlareFactors()
    return FlareFactors.from_destruction(destruction)


def emissions(
    case: Case,
    res: Result,
    *,
    boundary: Boundary = Boundary.NATIONAL,
    flare: FlareFactors | None = None,
) -> float:
    """Accounted emissions [tCO2e] of a solution (see the module doc)."""
    fl = flare or FlareFactors()
    dur = case.durations
    linked = {lk.gen for t in case.terminals for lk in t.links}
    turbines = {gt.gen: gt.hr for gt in case.gas_turbines}
    total = 0.0
    for g in case.gens:
        if g.name in linked:
            continue  # the terminal accounts for its draw
        rate = (
            GAS_COMBUSTION_CO2 * turbines[g.name] if g.name in turbines else g.co2_rate
        )
        total += rate * sum(p * d for p, d in zip(res.gen[g.name], dur, strict=True))
    for t in case.terminals:
        if t.as_reservoir:
            continue
        regas = regas_rate_of(t.regas_factor)
        drawn = 0.0
        for lk in t.links:
            drawn += lk.hr * sum(
                p * d for p, d in zip(res.gen[lk.gen], dur, strict=True)
            )
        sendout = sum(r * d for r, d in zip(res.regas.get(t.name, []), dur))
        flared = sum(f * d for f, d in zip(res.flare.get(t.name, []), dur))
        total += LNG_COMBUSTION_CO2 * drawn
        total += regas * (drawn + sendout + flared)
        total += fl.co2e * flared
        if boundary is Boundary.GLOBAL:
            rerouted = sum(
                x * d for x, d in zip(res.release.get(t.name, []), t.delivery)
            )
            total += LNG_COMBUSTION_CO2 * rerouted
    return total


def _with_load(case: Case, bus: str, block: int, mwh: float) -> Case:
    out = copy.deepcopy(case)
    extra = mwh / case.durations[block]
    if bus == "b1":
        dem = out.per_block(out.demand)
        dem[block] += extra
        out.demand = dem
    else:
        dem = out.per_block(out.bus_demands.get(bus, 0.0))
        dem[block] += extra
        out.bus_demands[bus] = dem
    return out


def _with_lng(case: Case, terminal: str, stage: int, m3: float) -> Case:
    out = copy.deepcopy(case)
    t = next(x for x in out.terminals if x.name == terminal)
    t.probe_inflow = {**t.probe_inflow, stage: t.probe_inflow.get(stage, 0.0) + m3}
    return out


@dataclass
class Marginal:  # pylint: disable=too-many-instance-attributes
    """LMP, marginal unit, LMEF and λ of one cell (per bus and block)."""

    status: str
    #: LMP [USD/MWh] per bus and block.
    lmp: dict[str, list[float]] = field(default_factory=dict)
    #: Marginal unit(s) per bus and block ("" = none found).
    unit: dict[str, list[str]] = field(default_factory=dict)
    #: Finite-difference LMEF [tCO2e/MWh], national boundary.
    lmef: dict[str, list[float]] = field(default_factory=dict)
    #: Same, global boundary (only with a reroute outlet).
    lmef_global: dict[str, list[float]] = field(default_factory=dict)
    #: Same, flare at 91 % destruction (only with a flare outlet).
    lmef_flare91: dict[str, list[float]] = field(default_factory=dict)
    #: Dual-rule LMEF [tCO2e/MWh] (gtopt_marginal_units), national.
    dual: dict[str, list[float | None]] = field(default_factory=dict)
    #: Dual-rule LMEF, global boundary (reroute only).
    dual_global: dict[str, list[float | None]] = field(default_factory=dict)
    #: λ [tCO2e/m³_LNG] per terminal and stage (finite difference).
    lam: dict[str, list[float]] = field(default_factory=dict)
    #: λ at the global boundary (reroute only).
    lam_global: dict[str, list[float]] = field(default_factory=dict)


def _has_mode(case: Case, mode: str) -> bool:
    return any(t.surplus_mode == mode and not t.as_reservoir for t in case.terminals)


def finite_difference(case: Case, base: Result | None = None) -> Marginal:
    """Reference LMEF and λ of ``case`` by finite difference (scipy)."""
    res = base or solve(case)
    if res.status != "optimal":
        return Marginal(status=res.status)
    reroute = _has_mode(case, "reroute")
    flare = _has_mode(case, "flare")
    e0 = {
        "nat": emissions(case, res),
        "glob": emissions(case, res, boundary=Boundary.GLOBAL),
        "f91": emissions(case, res, flare=FLARE_91),
    }
    out = Marginal(status="optimal", lmp=res.lmp)
    for bus in case.buses:
        nat, glob, f91 = [], [], []
        for b in range(len(case.durations)):
            r = solve(_with_load(case, bus, b, 1.0), anchor=res.x)
            if r.status != "optimal":
                nat.append(math.nan)
                glob.append(math.nan)
                f91.append(math.nan)
                continue
            nat.append(emissions(case, r) - e0["nat"])
            glob.append(emissions(case, r, boundary=Boundary.GLOBAL) - e0["glob"])
            f91.append(emissions(case, r, flare=FLARE_91) - e0["f91"])
        out.lmef[bus] = nat
        if reroute:
            out.lmef_global[bus] = glob
        if flare:
            out.lmef_flare91[bus] = f91
    for t in case.terminals:
        if t.as_reservoir:
            continue
        lam, lam_g = [], []
        for s in range(len(case.stages)):
            r = solve(_with_lng(case, t.name, s, 1.0), anchor=res.x)
            if r.status != "optimal":
                lam.append(math.nan)
                lam_g.append(math.nan)
                continue
            lam.append(emissions(case, r) - e0["nat"])
            lam_g.append(emissions(case, r, boundary=Boundary.GLOBAL) - e0["glob"])
        out.lam[t.name] = lam
        if t.surplus_mode == "reroute":
            out.lam_global[t.name] = lam_g
    return out


# ── the dual rule (what gtopt_marginal_units computes from gtopt output) ──


def _own_rates(case: Case) -> dict[str, float]:
    linked = {lk.gen: lk.hr for t in case.terminals for lk in t.links}
    twins = {lk.gen for t in case.terminals if t.as_reservoir for lk in t.links}
    turbines = {gt.gen: gt.hr for gt in case.gas_turbines}
    out = {}
    for g in case.gens:
        if g.name in twins:
            out[g.name] = 0.0
        elif g.name in linked:
            out[g.name] = plant_rate(linked[g.name])
        elif g.name in turbines:
            out[g.name] = GAS_COMBUSTION_CO2 * turbines[g.name]
        else:
            out[g.name] = g.co2_rate
    return out


def _terminal_of(case: Case) -> dict[str, tuple[Terminal, float]]:
    return {lk.gen: (t, lk.hr) for t in case.terminals for lk in t.links}


def _srmc(case: Case, res: Result, gen: str, block: int) -> float:
    g = next(x for x in case.gens if x.name == gen)
    cost = g.gcost + case.co2_price * g.co2_rate
    tank = _terminal_of(case).get(gen)
    if tank is not None:
        t, hr = tank
        cost += hr * res.value[t.name][block]
    for gt in case.gas_turbines:
        if gt.gen == gen and gt.node in res.gas_price:
            cost += gt.hr * res.gas_price[gt.node][block]
    return cost


def _derived(case: Case, gen: str) -> bool:
    """A unit whose SRMC is derived from a price (tank or gas fed)."""
    return gen in _terminal_of(case) or any(gt.gen == gen for gt in case.gas_turbines)


def marginal_units(case: Case, res: Result, bus: str, block: int) -> list[str]:
    """The unit(s) that serve one more MWh at ``bus`` (``fail`` = VOLL).

    Interior units whose SRMC is the LMP; among several, the ones with
    an exogenous cost (an energy-limited unit — tank, reservoir, gas fed
    — takes its SRMC from the price itself and is inframarginal).  When
    no interior unit prices the block (a kink: e.g. solar exactly meets
    the load), the cheapest unit with headroom: the up-direction
    marginal unit, ``name (up)``.
    """
    lmp = res.lmp[bus][block]
    if res.fail.get(bus) and res.fail[bus][block] > TOL_MW:
        return ["fail"]
    interior, headroom = [], []
    for g in case.gens:
        cap = case.per_block(g.cap)[block]
        p = res.gen[g.name][block]
        if p >= cap - TOL_MW:
            continue
        srmc = _srmc(case, res, g.name, block)
        headroom.append((srmc, g.name))
        if p > TOL_MW and abs(srmc - lmp) <= TOL_PRICE * max(1.0, abs(lmp)):
            interior.append(g.name)
    exogenous = [g for g in interior if not _derived(case, g)]
    if exogenous:
        return exogenous
    if interior:
        return interior
    if headroom:
        return [f"{min(headroom)[1]} (up)"]
    return []


def _links(case: Case) -> dict[str, TankLink]:
    planning = to_planning(case)
    names = {
        int(g["uid"]): str(g["name"])
        for g in planning["system"].get("generator_array", [])
    }
    out = {names[lk.gen_uid]: lk for lk in tank_links_from_planning(planning)}
    for t in case.terminals:
        if t.as_reservoir:  # water: no combustion, no regas
            for lk in t.links:
                out[lk.gen] = TankLink(
                    gen_uid=-1, terminal_uid=-1, heat_rate=lk.hr, combustion=0.0
                )
    return out


def dual_lmef(
    case: Case,
    res: Result,
    bus: str,
    block: int,
    *,
    boundary: Boundary = Boundary.NATIONAL,
) -> tuple[list[str], float | None]:
    """Marginal unit(s) and their consequential rate [tCO2e/MWh].

    The rate of a tank-fed unit comes from
    :mod:`gtopt_marginal_units.lng` (the planning's links, the outlet
    rule on the tank value, ``tank_fed_rate``); ``None`` when no unit
    is marginal, when the tank value matches no outlet (a value shifted
    by boil-off holding, or chained through another tank), or when the
    marginal units disagree.
    """
    units = marginal_units(case, res, bus, block)
    if units == ["fail"]:
        return units, 0.0
    if not units:
        return units, None
    own = _own_rates(case)
    links = _links(case)
    costs = [
        UnitCost(uid=i, cost=g.gcost, rate=own[g.name]) for i, g in enumerate(case.gens)
    ]
    index = {g.name: i for i, g in enumerate(case.gens)}
    tanks = _terminal_of(case)
    rates = []
    for label in units:
        name = label.removesuffix(" (up)")
        link = links.get(name)
        if link is None:
            rates.append(own[name])
            continue
        lam = outlet_tank_value(
            replace(link, gen_uid=index[name]),
            res.value[tanks[name][0].name][block],
            costs,
            own[name],
            boundary=boundary,
        )
        if lam is None:
            return units, None
        rates.append(
            tank_fed_rate(
                own[name],
                link.heat_rate,
                lam,
                regas_rate=link.regas_rate,
                own_use=link.own_use,
            )
        )
    if max(rates) - min(rates) > 1.0e-3:
        return units, None
    return units, sum(rates) / len(rates)


def fill_dual(case: Case, res: Result, out: Marginal) -> Marginal:
    """Add the marginal units and the dual-rule LMEF to ``out``."""
    reroute = _has_mode(case, "reroute")
    for bus in case.buses:
        units, nat, glob = [], [], []
        for b in range(len(case.durations)):
            u, r = dual_lmef(case, res, bus, b)
            units.append("+".join(u))
            nat.append(r)
            if reroute:
                glob.append(dual_lmef(case, res, bus, b, boundary=Boundary.GLOBAL)[1])
        out.unit[bus] = units
        out.dual[bus] = nat
        if reroute:
            out.dual_global[bus] = glob
    return out


def marginal(case: Case, res: Result | None = None) -> Marginal:
    """Finite-difference LMEF / λ plus the dual rule on ``res``.

    ``res`` is the solution the dual rule reads (a gtopt output read by
    :func:`gtopt_lng_econ.outputs.read_result`); the scipy reference by
    default.  The finite difference always uses scipy.
    """
    base = solve(case)
    out = finite_difference(case, base)
    if out.status != "optimal":
        return out
    return fill_dual(case, res or base, out)


def mismatches(m: Marginal, tol: float = 1.0e-3) -> list[str]:
    """Blocks where the dual rule and the finite difference disagree."""
    bad = []
    for bus, fd in m.lmef.items():
        for b, (ref, got) in enumerate(zip(fd, m.dual.get(bus, []), strict=False)):
            if got is None or math.isnan(ref):
                continue
            if abs(ref - got) > tol:
                bad.append(f"{bus} block {b + 1}: LMEF dual {got:.4f} ≠ FD {ref:.4f}")
    return bad


# ── reading and tables ────────────────────────────────────────────────────


def _close(a: float, b: float, tol: float = 2.0e-3) -> bool:
    return abs(a - b) <= tol


def lam_reading(case: Case, terminal: str, lam: float) -> str:
    """What one more m³ of LNG does, from its emission value λ."""
    t = next(x for x in case.terminals if x.name == terminal)
    regas = regas_rate_of(t.regas_factor)
    if math.isnan(lam):
        return "n/a"
    if _close(lam, FlareFactors().co2e + regas):
        return "flared (98 % destruction)"
    if _close(lam, LNG_COMBUSTION_CO2 + regas):
        return "burnt against free energy (forced burn)"
    if _close(lam, LNG_COMBUSTION_CO2):
        return "rerouted, burnt abroad (global boundary)"
    if abs(lam) <= 2.0e-3:
        return "replaces a purchase, leaves the system or stays in the tank"
    for g in case.gens:
        for lk in t.links:
            if g.name == lk.gen:
                continue
            disp = (plant_rate(lk.hr) - g.co2_rate) / lk.hr + regas
            if g.co2_rate > 0 and _close(lam, disp):
                return f"burnt in `{lk.gen}`, displacing `{g.name}`"
    return "mixed (boil-off holding or chained tanks)"


def _unit_text(unit: str) -> str:
    if not unit:
        return "no single unit"
    if unit == "fail":
        return "unserved load (VOLL)"
    return " / ".join(f"`{u}`" for u in unit.split("+"))


def lmef_reading(case: Case, lmef: float) -> str:
    """Economic / emissions reading of one LMEF value."""
    if math.isnan(lmef):
        return "n/a"
    hr = next((lk.hr for t in case.terminals for lk in t.links), 0.3)
    e_plant = plant_rate(hr) + hr * regas_rate_of()
    if lmef < -1.0e-3:
        return (
            "negative, the tank-fed plant burns gas the terminal would "
            "otherwise flare (the flare emits more CO2e per m³ than the "
            "plant)"
        )
    if abs(lmef) <= 1.0e-3:
        return "zero, free energy (curtailed renewables, a forced burn) or VOLL"
    if _close(lmef, e_plant):
        return (
            "the tank-fed CCGT's own combustion + regas, its gas replaces a "
            "purchase, stays in stock or leaves the system"
        )
    for g in case.gens:
        if g.co2_rate > 0 and _close(lmef, g.co2_rate) and g.name != "ccgt":
            return f"`{g.name}`'s rate"
    return "a mix (several units or a boil-off-shifted tank value)"


def _f(v: float | None, nd: int = 4) -> str:
    if v is None or (isinstance(v, float) and math.isnan(v)):
        return "—"
    if abs(v) < 0.5 * 10.0**-nd:
        v = 0.0
    return f"{v:+.{nd}f}"


def readme_lines(case: Case, m: Marginal) -> list[str]:
    """README section: per-block LMP, marginal unit, LMEF; λ per stage."""
    if m.status != "optimal":
        return []
    glob = bool(m.lmef_global)
    f91 = bool(m.lmef_flare91)
    head = [
        "block",
        "bus",
        "LMP [USD/MWh]",
        "marginal unit",
        "LMEF [tCO2e/MWh]",
        "LMEF dual rule [tCO2e/MWh]",
    ]
    if glob:
        head += ["LMEF global [tCO2e/MWh]"]
    if f91:
        head += ["LMEF flare 91 % [tCO2e/MWh]"]
    tnames = list(m.lam)
    head += [f"λ {t} [tCO2e/m³]" for t in tnames]
    rows = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    sob = case.stage_of_block
    for bus in case.buses:
        for b in range(len(case.durations)):
            row = [
                str(b + 1),
                bus,
                f"{0.0 if abs(m.lmp[bus][b]) < 5.0e-5 else m.lmp[bus][b]:.4f}",
                m.unit[bus][b] or "—",
                _f(m.lmef[bus][b]),
                _f(m.dual[bus][b]),
            ]
            if glob:
                row.append(_f(m.lmef_global[bus][b]))
            if f91:
                row.append(_f(m.lmef_flare91[bus][b]))
            row += [_f(m.lam[t][sob[b]]) for t in tnames]
            rows.append("| " + " | ".join(row) + " |")
    lines = [
        "## Marginal price and marginal emissions",
        "",
        "LMEF = accounted emissions of one more MWh at the bus "
        "(finite difference of the scipy cost dispatch, emissions not "
        "priced, the optimum nearest the base one); the dual rule is "
        "what `gtopt_marginal_units` computes from the LMPs, the "
        "dispatch and the tank value (`python -m gtopt_lng_econ marginal "
        "--cell <name> --outdir output` on a gtopt run; — = no marginal "
        "unit or a tank value that matches no outlet).  λ = emissions of "
        "one more m³ of LNG in the tank at the stage's first block.  "
        "Factors: combustion 1.268 tCO2/m³, flare 1.47134 tCO2e/m³ "
        "(98 %; 91 %: 2.26423), regas 0.00222 tCO2e/m³ (fugitive "
        "methane), coal 0.95 and diesel 0.75 tCO2/MWh, GWP100 29.8.",
        "",
        *rows,
        "",
    ]
    seen: set[str] = set()
    for bus in case.buses:
        for b in range(len(case.durations)):
            text = (
                f"- {bus}: one more MWh comes from "
                f"{_unit_text(m.unit[bus][b])} and emits "
                f"{_f(m.lmef[bus][b])} tCO2e/MWh: "
                f"{lmef_reading(case, m.lmef[bus][b])}"
            )
            if text not in seen:
                seen.add(text)
                lines.append(text + f" (block {b + 1} and alike).")
    for t in tnames:
        for s, lam in enumerate(m.lam[t]):
            text = f"- stage {s + 1}, `{t}`: one more m³ is {lam_reading(case, t, lam)}"
            if glob and t in m.lam_global:
                text += f" (λ global {_f(m.lam_global[t][s])} tCO2e/m³)"
            if text not in seen:
                seen.add(text)
                lines.append(text + ".")
    return lines


def summary_rows(name: str, case: Case, m: Marginal) -> str:
    """One row of the ``case | CMg | LMEF | λ`` table."""
    if m.status != "optimal":
        return f"| {name} | {m.status} | | |"
    bus = case.buses[0]

    def join(vals: list[float | None], nd: int = 4) -> str:
        txt = [_f(v, nd) for v in vals]
        return txt[0] if len(set(txt)) == 1 else " / ".join(txt)

    lmp = [f"{0.0 if abs(v) < 5.0e-3 else v:.2f}" for v in m.lmp[bus]]
    cmg = lmp[0] if len(set(lmp)) == 1 else " / ".join(lmp)
    lmef = join(list(m.lmef[bus]))
    if m.lmef_global:
        lmef += f" (global {join(list(m.lmef_global[bus]))})"
    if m.lmef_flare91:
        lmef += f" (91 %: {join(list(m.lmef_flare91[bus]))})"
    lam = "; ".join(f"{t}: {join(list(v))}" for t, v in m.lam.items())
    return f"| {name} | {cmg} | {lmef} | {lam} |"


def summary_table(cells: list[tuple[str, Case]]) -> str:
    """Markdown ``case | CMg | LMEF | λ`` (first bus, per block)."""
    rows = [
        "| case | CMg [USD/MWh] | LMEF [tCO2e/MWh] | λ [tCO2e/m³_LNG] per stage |",
        "|---|---|---|---|",
    ]
    for name, case in cells:
        rows.append(summary_rows(name, case, marginal(case)))
    return "\n".join(rows) + "\n"


__all__ = [
    "CH4_GWP100",
    "FLARE_91",
    "GAS_COMBUSTION_CO2",
    "Marginal",
    "dual_lmef",
    "emissions",
    "fill_dual",
    "finite_difference",
    "marginal",
    "marginal_units",
    "lam_reading",
    "lmef_reading",
    "mismatches",
    "readme_lines",
    "summary_table",
]

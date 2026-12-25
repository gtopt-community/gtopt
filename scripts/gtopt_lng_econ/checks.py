"""Economic plausibility rules of an LNG case solution.

The rules hold for any solution in gtopt output units (the scipy
reference of :mod:`gtopt_lng_econ.lp_ref` or a gtopt run read by
:mod:`gtopt_lng_econ.outputs`).  :func:`violations` returns a list of
human-readable violations (empty = plausible).  The bounds follow from
the KKT conditions of the LP (``docs/elements/gas.md``, "Use first; the
contract picks the outlet"):

* a tank-fed unit's marginal cost is ``VOM + hr · tank value``: a unit
  that runs has ``LMP ≥`` it, a unit below its cap ``LMP ≤`` it;
* the tank value is bounded below by the surplus outlet:
  ``−flare cost`` (flare), ``−(diversion_cost − diversion_value)``
  (reroute) or ``−VOM / hr`` (hard: the forced burn displaces free
  energy), stretched by the boil-off of one stage;
* hence ``LMP ≥ min(0, VOM − hr · outlet bound)``;
* an interior flare has value = −flare cost, an interior release
  ``−value − room = net release cost``, an interior spot purchase
  ``value + room = spot cost``;
* objective terms are costs (≥ 0) except a resale net-back larger than
  the diversion cost (a legitimate revenue).
"""

from __future__ import annotations

import copy

from gtopt_lng_econ.lp_ref import Result, solve
from gtopt_lng_econ.model import Case, Terminal

#: Absolute tolerance on prices [USD/MWh, USD/m³].
PRICE_TOL = 1.0e-3
#: Tolerance on quantities [MW, m³/h, share].
QTY_TOL = 1.0e-5


def _bog_stretch(case: Case, t: Terminal) -> float:
    """1/k of the longest block: the boil-off stretch of a value bound."""
    worst = max(case.durations) if case.durations else 0.0
    k = 1.0 - t.annual_standing_loss / 8760.0 * worst
    return 1.0 / k if k > 0 else 1.0


def outlet_bound(case: Case, t: Terminal) -> float:
    """Largest |tank value| a surplus can produce [USD/m³].

    The outlet cost (flare O&M, net reroute cost) or, in hard mode, the
    dearest forced burn ``VOM / hr`` (it displaces free energy); times
    the boil-off stretch of the horizon.
    """
    oc = t.outlet_cost()
    if oc is None or oc < 0:
        # hard, or a net-back reroute (selling beats any disposal): the
        # stock already in the tank can only be burnt.
        oc = max((case.gen(lk.gen).gcost / lk.hr for lk in t.links), default=0.0)
    stretch = _bog_stretch(case, t) ** max(1, len(case.stages))
    holding = max(t.ecost, 0.0) * len(case.durations)
    return oc * stretch + holding


def lmp_floor(case: Case) -> float:
    """Lowest plausible LMP [USD/MWh]: min(0, VOM − hr · outlet bound)."""
    floor = 0.0
    for t in case.terminals:
        for lk in t.links:
            vom = case.gen(lk.gen).gcost
            floor = min(floor, vom - lk.hr * outlet_bound(case, t))
    return floor


def _negative_cost_allowed(case: Case, kind: str) -> bool:
    if kind == "release":
        return any(t.reroute_cost() < 0 for t in case.terminals)
    if kind == "tank":
        return any(t.ecost < 0 for t in case.terminals)
    return False


def _check_costs(case: Case, res: Result, out: list[str]) -> None:
    for kind, value in res.costs.items():
        if value < -1.0e-6 and not _negative_cost_allowed(case, kind):
            out.append(f"negative objective term {kind} = {value:.2f} USD")


def _check_lmp(case: Case, res: Result, out: list[str]) -> None:
    floor = lmp_floor(case) - PRICE_TOL
    for bus, lmps in res.lmp.items():
        for b, lmp in enumerate(lmps):
            if lmp < floor:
                out.append(
                    f"LMP {bus}[{b}] = {lmp:.4f} USD/MWh below the floor "
                    f"{floor:.4f} USD/MWh"
                )


def _check_marginal_cost(case: Case, res: Result, out: list[str]) -> None:
    """KKT of the tank-fed units on a single-bus case."""
    if len(case.buses) != 1:
        return
    lmps = res.lmp.get(case.buses[0], [])
    for t in case.terminals:
        values = res.value.get(t.name, [])
        sendout = res.sendout_dual.get(t.name, [0.0] * len(values))
        for lk in t.links:
            g = case.gen(lk.gen)
            caps = case.per_block(g.cap)
            unit = g.gcost + case.co2_price * g.co2_rate
            for b, p in enumerate(res.gen.get(g.name, [])):
                if b >= len(values) or b >= len(lmps):
                    continue
                # send-out dual (≤ 0) adds the regas capacity rent
                mc = unit + lk.hr * (values[b] - sendout[b])
                if p > QTY_TOL and lmps[b] < mc - PRICE_TOL * max(1.0, abs(mc)):
                    out.append(
                        f"{g.name}[{b}] runs at a loss: LMP {lmps[b]:.4f} < "
                        f"VOM + hr·value {mc:.4f} USD/MWh"
                    )
                if p < caps[b] - QTY_TOL and lmps[b] > mc + PRICE_TOL * max(
                    1.0, abs(mc)
                ):
                    has_sendout = abs(sendout[b]) > PRICE_TOL
                    if not has_sendout:
                        out.append(
                            f"{g.name}[{b}] withheld: LMP {lmps[b]:.4f} > "
                            f"VOM + hr·value {mc:.4f} USD/MWh"
                        )


def _room_at(rooms: list[float | None], s: int) -> float:
    """Room dual of stage ``s`` (0 when the stage has no room row)."""
    r = rooms[s] if s < len(rooms) else None
    return 0.0 if r is None else r


def _check_tank(case: Case, res: Result, out: list[str]) -> None:
    for t in case.terminals:
        bound = outlet_bound(case, t)
        values = res.value.get(t.name, [])
        for b, v in enumerate(values):
            if v < -bound - PRICE_TOL:
                out.append(
                    f"{t.name} value[{b}] = {v:.4f} USD/m³ below "
                    f"−outlet bound {-bound:.4f}"
                )
        for s, r in enumerate(res.room.get(t.name, [])):
            if r is not None and r > PRICE_TOL:
                out.append(f"{t.name} room dual[{s}] = {r:.4f} > 0")
        first = case.first_blocks()
        for b, f in enumerate(res.flare.get(t.name, [])):
            if f > QTY_TOL and t.surplus_mode != "flare":
                out.append(f"{t.name} flares in {t.surplus_mode} mode")
            cap = t.flare_capacity()
            if QTY_TOL < f < cap - QTY_TOL and b < len(values):
                if abs(values[b] + t.flare_cost()) > PRICE_TOL:
                    out.append(
                        f"{t.name} flare[{b}] interior but value "
                        f"{values[b]:.4f} ≠ −{t.flare_cost()}"
                    )
        rooms = res.room.get(t.name, [])
        for s, x in enumerate(res.release.get(t.name, [])):
            if x > QTY_TOL and t.surplus_mode != "reroute":
                out.append(f"{t.name} releases a cargo in {t.surplus_mode} mode")
            if t.delivery_mode != "arrival" or t.delivery[s] <= 0:
                continue
            # reduced cost of the release: (c − v) + ϑ_b0 + room
            red = t.reroute_cost() + values[first[s]] + _room_at(rooms, s)
            if QTY_TOL < x < 1.0 - QTY_TOL and abs(red) > PRICE_TOL:
                out.append(
                    f"{t.name} release[{s}] interior but −value − room "
                    f"≠ {t.reroute_cost()} (reduced cost {red:.4f})"
                )
            if x <= QTY_TOL and t.surplus_mode == "reroute" and red < -PRICE_TOL:
                out.append(
                    f"{t.name} release[{s}] = 0 but the landed gas is worth "
                    f"less than the net-back (reduced cost {red:.4f})"
                )
            if x >= 1.0 - QTY_TOL and red > PRICE_TOL:
                out.append(
                    f"{t.name} release[{s}] = 1 but the gas is worth more "
                    f"than the net-back (reduced cost {red:.4f})"
                )
        for s, n in enumerate(res.spot.get(t.name, [])):
            smax = (t.spot_max or [0.0])[s] if t.spot_max else 0.0
            if QTY_TOL < n < smax - QTY_TOL:
                b0 = first[s]
                room = _room_at(rooms, s)
                if abs(values[b0] + room - t.spot_cost) > PRICE_TOL:
                    out.append(
                        f"{t.name} spot[{s}] interior but value + room "
                        f"{values[b0] + room:.4f} ≠ spot cost {t.spot_cost}"
                    )


def _check_gas(case: Case, res: Result, out: list[str]) -> None:
    for p in case.gas_pipes:
        flows = res.pipe_flow.get(p.name, [])
        pa = res.gas_price.get(p.a, [])
        pb = res.gas_price.get(p.b, [])
        for b, f in enumerate(flows):
            if b >= len(pa) or b >= len(pb):
                continue
            if QTY_TOL < f < p.fmax - QTY_TOL and abs(pa[b] - pb[b]) > 1e-2:
                out.append(
                    f"pipe {p.name}[{b}] uncongested but prices differ "
                    f"{pa[b]:.3f} vs {pb[b]:.3f} USD/km³"
                )
            if pb[b] < pa[b] - 1e-2 and f > QTY_TOL:
                out.append(f"pipe {p.name}[{b}] flows to the cheaper node")
    for t in case.terminals:
        if t.gas_node is None:
            continue
        prices = res.gas_price.get(t.gas_node, [])
        for b, r in enumerate(res.regas.get(t.name, [])):
            if r > QTY_TOL and b < len(prices):
                expect = res.value[t.name][b] / t.regas_factor
                if abs(prices[b] - expect) > 1e-2 * max(1.0, abs(expect)):
                    out.append(
                        f"{t.gas_node}[{b}] gas price {prices[b]:.3f} ≠ tank "
                        f"value / regas factor {expect:.3f} USD/km³"
                    )
    # Surplus gas is worth minus its cheapest outlet (flare O&M, forced
    # burn): only a price below that floor is an artefact.
    floor = -max(
        (
            outlet_bound(case, t) / t.regas_factor
            for t in case.terminals
            if not t.as_reservoir
        ),
        default=0.0,
    )
    for node, prices in res.gas_price.items():
        for b, pr in enumerate(prices):
            if pr < floor - 1e-2:
                out.append(
                    f"negative gas price {node}[{b}] = {pr:.3f} USD/km³ "
                    f"below the outlet floor {floor:.3f}"
                )


def no_surplus_violations(case: Case, res: Result) -> list[str]:
    """The outlet costs must not reach the prices when the gas is absorbed.

    For every terminal that neither flares nor reroutes: room duals 0,
    tank values ≥ 0, and no LMP equal to ``VOM − hr · outlet cost`` of a
    linked unit (the 1.1 / 3.21 USD/m³ signature).
    """
    out: list[str] = []
    for t in case.terminals:
        used = sum(res.flare.get(t.name, [])) + sum(res.release.get(t.name, []))
        if used > QTY_TOL:
            continue
        for s, r in enumerate(res.room.get(t.name, [])):
            if r is not None and abs(r) > PRICE_TOL:
                out.append(f"{t.name} room dual[{s}] = {r:.4f} without a surplus")
        for b, v in enumerate(res.value.get(t.name, [])):
            if v < -PRICE_TOL:
                out.append(f"{t.name} value[{b}] = {v:.4f} without a surplus")
        for oc in (t.flare_cost(), t.reroute_cost()):
            for lk in t.links:
                g = case.gen(lk.gen)
                sig = g.gcost + case.co2_price * g.co2_rate - lk.hr * oc
                for bus, lmps in res.lmp.items():
                    for b, lmp in enumerate(lmps):
                        if abs(lmp - sig) < PRICE_TOL:
                            out.append(
                                f"LMP {bus}[{b}] = {lmp:.4f} carries the "
                                f"{oc} USD/m³ outlet cost without a surplus"
                            )
    return out


def violations(case: Case, res: Result) -> list[str]:
    """All plausibility violations of ``res`` (empty = plausible)."""
    if res.status != "optimal":
        return [f"status {res.status}"]
    out: list[str] = []
    _check_costs(case, res, out)
    _check_lmp(case, res, out)
    _check_marginal_cost(case, res, out)
    _check_tank(case, res, out)
    _check_gas(case, res, out)
    return out


def chain_recovery(case: Case, res: Result) -> dict[str, dict[str, float]]:
    """Cost recovery of each terminal's LNG chain [USD].

    ``revenue`` = Σ LMP · P · Δ of the linked units, ``gas_sales`` =
    Σ node price · regas_factor · regas · Δ (gas sold into the network),
    ``resale`` = Σ released share · D · (diversion_value −
    diversion_cost) (the net-back of rerouted cargo, < 0 for a pure-cost
    reroute), ``vom`` the linked units' non-fuel cost (+ CO₂), ``flare``
    the flare O&M, ``cargo`` the contract + spot purchase; ``rent`` =
    revenue + gas_sales + resale − vom − flare − cargo (the
    inframarginal rent, or the sunk-contract loss when negative).
    ``fuel_value`` = Σ value · hr · P · Δ is the opportunity cost of the
    gas burnt (information only).
    """
    dur = case.durations
    bus = case.buses[0]
    out: dict[str, dict[str, float]] = {}
    for t in case.terminals:
        rev = vom = fuel = 0.0
        for lk in t.links:
            g = case.gen(lk.gen)
            lmps = res.lmp.get(g.bus, res.lmp.get(bus, []))
            for b, p in enumerate(res.gen.get(g.name, [])):
                rev += lmps[b] * p * dur[b]
                vom += (g.gcost + case.co2_price * g.co2_rate) * p * dur[b]
                fuel += res.value[t.name][b] * lk.hr * p * dur[b]
        sales = 0.0
        if t.gas_node is not None:
            prices = res.gas_price.get(t.gas_node, [])
            for b, r in enumerate(res.regas.get(t.name, [])):
                sales += prices[b] * t.regas_factor * r * dur[b]
        resale = -t.reroute_cost() * sum(
            x * t.delivery[s] for s, x in enumerate(res.release.get(t.name, []))
        )
        flare = t.flare_cost() * sum(
            f * dur[b] for b, f in enumerate(res.flare.get(t.name, []))
        )
        cargo = t.delivery_cost * sum(t.delivery)
        cargo += t.spot_cost * t.spot_volume * sum(res.spot.get(t.name, []))
        out[t.name] = {
            "revenue": rev,
            "gas_sales": sales,
            "resale": resale,
            "vom": vom,
            "flare": flare,
            "cargo": cargo,
            "rent": rev + sales + resale - vom - flare - cargo,
            "fuel_value": fuel,
        }
    return out


def degeneracy(case: Case, eps: float = 1.0e-4) -> dict[str, float]:
    """Probe the timing degeneracy of the tank trajectories.

    Re-solves with a holding cost ``±eps`` USD/m³ per block on every
    terminal; returns, per terminal, the largest volume difference [m³]
    between the two solutions (``> 0`` with equal objectives up to the
    perturbation = several optimal trajectories, i.e. a degenerate
    primal).  ``objective_gap`` is the objective difference [USD] net
    of the perturbation terms.
    """
    sols = []
    for sign in (1.0, -1.0):
        pert = copy.deepcopy(case)
        for t in pert.terminals:
            t.ecost += sign * eps
        sols.append(solve(pert))
    if any(s.status != "optimal" for s in sols):
        return {}
    out = {
        t.name: max(
            abs(a - b) for a, b in zip(sols[0].volume[t.name], sols[1].volume[t.name])
        )
        for t in case.terminals
    }
    net = [s.objective - s.costs.get("tank", 0.0) for s in sols]
    out["objective_gap"] = abs(net[0] - net[1])
    return out

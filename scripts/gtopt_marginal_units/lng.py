# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Consequential marginal emission rate of plants fed from an LNG tank.

A plant linked to an ``LngTerminal`` burns gas already paid for and
stored, so its own combustion rate ``e_own`` [tCO2/MWh] is not the
marginal emission of one more MWh from it: the gas it burns comes out of
the tank, and the tank's alternative use changes too.  With

* ``hr``      the link heat rate [m³_LNG/MWh];
* ``alpha``   the regasifier own-use share (the send-out is ``1 − alpha``
  of the LNG drawn), so one MWh draws ``hr / (1 − alpha)`` m³ of LNG;
* ``e_regas`` the regasification emissions [tCO2e per m³_LNG drawn]
  (SCV fuel gas, methane slip);
* ``lam``     the emission value of one more m³ of LNG in the tank
  [tCO2e/m³_LNG]: what that m³ would emit along its alternative fate
  (flared: the flare CO2 + GWP100 x CH4 slip; burnt later in the same
  or another plant: that plant's displacement; bought less: 0; rerouted
  abroad: 0 at the national boundary, its combustion abroad at the
  global one),

the consequential rate of the tank-fed plant is::

    e_cons = e_own + hr / (1 − alpha) · (e_regas − lam)

The Lagrangian ``lam`` is the tank-balance dual of an emissions-objective
solve (``gtopt_emission_dual``, stream ``LngTerminal/energy_dual``) when
the emissions solve operates the tank like the cost solve, else the
finite difference of the cost-dispatched emissions in the tank level.
The sensitivity LME (``_lme``) takes ``e_cons`` in place of the plant's
own rate for a tank-fed marginal unit (``storage_rate``).

Reference factors (``include/gtopt/lng_terminal.hpp``): combustion
1.268 tCO2/m³_LNG (IPCC 56.1 tCO2/TJ x 22.6 GJ/m³); flare 1.224 tCO2 +
0.0083 tCH4 per m³ (98 % destruction), GWP100 of fossil CH4 29.8 (AR6).
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum

#: CO2 of burning one m³ of LNG [tCO2/m³_LNG] (56.1 tCO2/TJ x 22.6 GJ/m³).
LNG_COMBUSTION_CO2 = 1.268
#: Methane in one m³ of LNG [tCH4/m³_LNG] (450 kg/m³, 92 % CH4 by mass).
LNG_CH4_CONTENT = 0.414
#: GWP100 of fossil CH4 [tCO2e/tCH4] (IPCC AR6 WG1 Table 7.15).
CH4_GWP100 = 29.8
#: Default flare factors of gtopt [t per m³_LNG flared] (gtopt's input
#: is per km³ of gas: 2.04 tCO2 and 0.01383 tCH4 per km³ at 0.6 km³/m³).
FLARE_CO2 = 1.224
FLARE_CH4 = 0.0083
#: Gas per m³ of LNG regasified [km³/m³] (LngTerminal::default_regas_factor).
REGAS_FACTOR = 0.6
#: Flare O&M [USD/m³_LNG] (LngTerminal::default_flare_cost × 0.6).
FLARE_COST = 1.1
#: Vaporizer fuel CO2 / burner slip [t per km³ fuel gas] and terminal
#: fugitive methane [tCH4 per km³ regasified] (LngTerminal defaults).
REGAS_CO2 = 0.0561 * (22.6 / REGAS_FACTOR) * 0.9986
REGAS_CH4 = 0.0014 * (LNG_CH4_CONTENT / REGAS_FACTOR)
REGAS_FUGITIVE = 0.00018 * (LNG_CH4_CONTENT / REGAS_FACTOR)


class Boundary(str, Enum):
    """Inventory boundary of a rerouted cargo."""

    #: National / system inventory: the rerouted gas leaves the boundary
    #: and its combustion abroad is not counted (gtopt's accounting).
    NATIONAL = "national"
    #: Global consequential: the rerouted gas is burnt elsewhere at the
    #: same combustion factor (no displacement abroad assumed).
    GLOBAL = "global"


@dataclass(frozen=True)
class FlareFactors:
    """Flare emissions per m³ of LNG flared."""

    co2: float = FLARE_CO2
    ch4: float = FLARE_CH4

    @property
    def co2e(self) -> float:
        """CO2-equivalent [tCO2e/m³_LNG] with the GWP100 of fossil CH4."""
        return self.co2 + CH4_GWP100 * self.ch4

    @classmethod
    def from_destruction(
        cls, destruction: float, combustion_efficiency: float | None = None
    ) -> FlareFactors:
        """Factors of a flare destroying ``destruction`` of the methane.

        The CO2 is the burnt share (``combustion_efficiency``, default
        the destruction share) of the full combustion CO2; the slip is
        the unburnt methane.  98 % destruction with gtopt's 96.5 %
        combustion efficiency gives the defaults; Plant et al. (2022)
        measured an effective 91 % on US flares.
        """
        if not 0.0 <= destruction <= 1.0:
            raise ValueError(f"destruction {destruction} outside [0, 1]")
        eff = destruction if combustion_efficiency is None else combustion_efficiency
        return cls(
            co2=LNG_COMBUSTION_CO2 * eff,
            ch4=LNG_CH4_CONTENT * (1.0 - destruction),
        )


def plant_rate(heat_rate: float, combustion: float = LNG_COMBUSTION_CO2) -> float:
    """Own combustion rate [tCO2/MWh] of a plant at ``heat_rate`` m³/MWh."""
    return heat_rate * combustion


def tank_fed_rate(
    own_rate: float,
    heat_rate: float,
    tank_value: float,
    *,
    regas_rate: float = 0.0,
    own_use: float = 0.0,
) -> float:
    """Consequential marginal emission rate [tCO2e/MWh] of a tank-fed plant.

    ``e_own + hr / (1 − alpha) · (e_regas − lam)``; see the module doc.
    """
    if not 0.0 <= own_use < 1.0:
        raise ValueError(f"own_use {own_use} outside [0, 1)")
    draw = heat_rate / (1.0 - own_use)
    return own_rate + draw * (regas_rate - tank_value)


def reroute_tank_value(
    boundary: Boundary, combustion: float = LNG_COMBUSTION_CO2
) -> float:
    """Emission value [tCO2e/m³] of an m³ that would be rerouted abroad."""
    return combustion if boundary is Boundary.GLOBAL else 0.0


# ---------------------------------------------------------------------------
# Tank links and the emission value λ of the stored LNG, per cell
# ---------------------------------------------------------------------------

#: (scenario, stage, block) of a solution cell.
CellKey = tuple[int, int, int]


@dataclass(frozen=True)
class TankLink:  # pylint: disable=too-many-instance-attributes
    """A generator fed from an LNG terminal, with the terminal's outlets."""

    gen_uid: int
    terminal_uid: int
    heat_rate: float  # m³_LNG/MWh
    combustion: float = LNG_COMBUSTION_CO2  # tCO2/m³_LNG
    flare_cost: float | None = None  # USD/m³_LNG (flare outlet only)
    flare: FlareFactors = FlareFactors()
    reroute_cost: float | None = None  # USD/m³ net (reroute outlet only)
    purchase_costs: tuple[float, ...] = ()  # spot / efin cost, USD/m³
    own_use: float = 0.0  # vaporizer fuel share α
    regas_rate: float = 0.0  # tCO2e per m³_LNG vaporized (fuel + fugitive)

    @property
    def draw(self) -> float:
        """LNG drawn per MWh [m³/MWh]: ``hr / (1 − α)``."""
        return self.heat_rate / (1.0 - self.own_use)


def regas_rate_of(
    regas_factor: float = REGAS_FACTOR,
    own_use: float = 0.0,
    *,
    co2: float = REGAS_CO2,
    ch4: float = REGAS_CH4,
    fugitive: float = REGAS_FUGITIVE,
) -> float:
    """Regasification CO2e [tCO2e per m³_LNG vaporized].

    gtopt's ``regas_*`` emissions per km³ regasified, ``α · co2 + GWP ·
    (α · ch4 + fugitive)``, times ``regas_factor`` km³/m³.
    """
    per_km3 = own_use * co2 + CH4_GWP100 * (own_use * ch4 + fugitive)
    return regas_factor * per_km3


def _ref_uid(ref: object, by_name: dict[str, int]) -> int | None:
    if isinstance(ref, bool):
        return None
    if isinstance(ref, (int, float)):
        return int(ref)
    if isinstance(ref, str):
        if ref in by_name:
            return by_name[ref]
        if ref.startswith("uid:"):
            return int(ref.split(":", 1)[1])
    return None


def _opt(value: object, default: float) -> float:
    v = _scalar(value)
    return default if v is None else v


def _scalar(value: object) -> float | None:
    """A scalar of a gtopt field (scalar, or the first of a flat list)."""
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list) and value and isinstance(value[0], (int, float)):
        return float(value[0])
    return None


def tank_links_from_planning(planning: dict) -> list[TankLink]:
    """Every (generator, LNG terminal) link of a planning JSON."""
    system = planning.get("system", {})
    by_name = {
        str(g.get("name")): int(g["uid"])
        for g in system.get("generator_array", [])
        if "uid" in g
    }
    links: list[TankLink] = []
    for term in system.get("lng_terminal_array", []):
        # gtopt's schema: the outlet is ``surplus_mode`` only (unset =
        # hard); the flare is on the gas side, its cost and factors per
        # km³ of gas (× regas_factor → per m³ of LNG).
        mode = term.get("surplus_mode")
        rho = _scalar(term.get("regas_factor")) or REGAS_FACTOR
        alpha = _scalar(term.get("regas_fuel_share")) or 0.0
        flare_on = mode == "flare" and _scalar(term.get("flare_capacity")) != 0.0
        reroute_on = mode == "reroute"
        f_co2 = _scalar(term.get("flare_co2_factor"))
        f_ch4 = _scalar(term.get("flare_ch4_factor"))
        flare = FlareFactors(
            co2=FLARE_CO2 if f_co2 is None else f_co2 * rho,
            ch4=FLARE_CH4 if f_ch4 is None else f_ch4 * rho,
        )
        f_cost = _scalar(term.get("flare_cost"))
        regas = regas_rate_of(
            rho,
            alpha,
            co2=_opt(term.get("regas_co2_factor"), REGAS_CO2),
            ch4=_opt(term.get("regas_ch4_factor"), REGAS_CH4),
            fugitive=_opt(term.get("regas_fugitive_factor"), REGAS_FUGITIVE),
        )
        purchases = tuple(
            v
            for v in (_scalar(term.get("spot_cost")), _scalar(term.get("efin_cost")))
            if v is not None
        )
        reroute = None
        if reroute_on:
            # Net release cost c − v (gtopt: diversion_cost default 0,
            # diversion_value required, v ≥ c).
            reroute = (_scalar(term.get("diversion_cost")) or 0.0) - (
                _scalar(term.get("diversion_value")) or 0.0
            )
        for link in term.get("generators", []):
            uid = _ref_uid(link.get("generator"), by_name)
            hr = float(link.get("heat_rate", 1.0))
            if uid is None or hr == 0.0:
                continue
            links.append(
                TankLink(
                    gen_uid=uid,
                    terminal_uid=int(term["uid"]),
                    heat_rate=hr,
                    combustion=float(
                        term.get("combustion_co2_factor", LNG_COMBUSTION_CO2)
                    ),
                    flare_cost=(
                        (FLARE_COST if f_cost is None else f_cost * rho)
                        if flare_on
                        else None
                    ),
                    flare=flare,
                    reroute_cost=reroute,
                    purchase_costs=purchases,
                    own_use=alpha,
                    regas_rate=regas,
                )
            )
    return links


@dataclass(frozen=True)
class UnitCost:
    """Cost [USD/MWh] and emission rate [tCO2e/MWh] of a generator."""

    uid: int
    cost: float
    rate: float


def outlet_tank_value(
    link: TankLink,
    value: float,
    units: list[UnitCost],
    own_rate: float,
    *,
    boundary: Boundary = Boundary.NATIONAL,
    rel_tol: float = 1e-4,
    abs_tol: float = 1e-6,
) -> float | None:
    """λ [tCO2e/m³] of the tank from its cost-run value (the outlet rule).

    ``value`` is the cost-run tank dual ``LngTerminal/energy_dual``
    [USD/m³] = −∂cost/∂V.  The outlet whose cost it matches is where one
    more m³ would go under the cost dispatch:

    * ``−flare_cost``: flared (vaporized first: gas-side flare) → the
      flare CO2e + the regasification rate;
    * ``−reroute_cost``: rerouted → 0 (national) / combustion (global);
    * a purchase cost (spot, terminal value): it replaces a purchase → 0;
    * 0: the tank is slack, the m³ stays in it to the horizon end → 0;
    * ``(c_m − c_link)/draw`` of a unit ``m``: burnt in the linked plant
      displacing ``m`` → ``(e_own − e_m)/draw`` + the regasification
      rate (a forced burn against free renewables gives the combustion
      factor), ``draw = hr / (1 − α)``;
    * otherwise ``None`` (no override: the plant keeps its own rate).
    """

    def near(a: float, b: float) -> bool:
        return abs(a - b) <= max(abs_tol, rel_tol * max(abs(a), abs(b)))

    if link.flare_cost is not None and near(value, -link.flare_cost):
        return link.flare.co2e + link.regas_rate
    if link.reroute_cost is not None and near(value, -link.reroute_cost):
        return reroute_tank_value(boundary, link.combustion)
    if any(near(value, c) for c in link.purchase_costs):
        return 0.0
    if near(value, 0.0):
        return 0.0  # a free m³: left in the tank at the horizon end
    link_cost = next((u.cost for u in units if u.uid == link.gen_uid), None)
    if link_cost is None:
        return None
    for u in units:
        if u.uid != link.gen_uid and near(value, (u.cost - link_cost) / link.draw):
            return (own_rate - u.rate) / link.draw + link.regas_rate
    return None


def tank_fed_rates(
    links: list[TankLink],
    lam_by_cell: dict[CellKey, dict[int, float]],
    own_rate_by_uid: dict[int, float],
    *,
    own_use: float | None = None,
    regas_rate: float | None = None,
) -> dict[CellKey, dict[int, float]]:
    """Consequential rate of every tank-fed unit per cell.

    ``lam_by_cell[cell][terminal_uid]`` is λ [tCO2e/m³]; a unit whose
    terminal has no λ in a cell is left out (it keeps its own rate).
    The own rate defaults to ``heat_rate × combustion``; ``own_use`` /
    ``regas_rate`` override the link's (planning) values.
    """
    out: dict[CellKey, dict[int, float]] = {}
    for cell, lams in lam_by_cell.items():
        rates: dict[int, float] = {}
        for link in links:
            lam = lams.get(link.terminal_uid)
            if lam is None:
                continue
            own = own_rate_by_uid.get(link.gen_uid)
            if own is None:
                own = plant_rate(link.heat_rate, link.combustion)
            rates[link.gen_uid] = tank_fed_rate(
                own,
                link.heat_rate,
                lam,
                regas_rate=link.regas_rate if regas_rate is None else regas_rate,
                own_use=link.own_use if own_use is None else own_use,
            )
        if rates:
            out[cell] = rates
    return out

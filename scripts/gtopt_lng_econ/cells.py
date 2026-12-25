"""The economic matrix of the LNG model: one :class:`Cell` per situation.

Common data (realistic magnitudes):

* one stage = one week (168 h, one block) unless stated;
* ``ccgt`` 400 MW, non-fuel VOM 3 USD/MWh, heat rate 0.3 m³ LNG/MWh
  (6.42 MMBtu/MWh), 0.37 tCO₂/MWh — fed by the tank;
* ``coal`` 300 MW, 40 USD/MWh, 0.95 tCO₂/MWh; ``diesel`` 300 MW,
  200 USD/MWh; ``solar`` free; VOLL 1 000 USD/MWh;
* LNG 10 USD/MMBtu delivered = 214 USD/m³ (21.4 MMBtu/m³), so a CCGT
  burning it at the margin costs 3 + 0.3 · 214 = 67.2 USD/MWh;
* boil-off, when on, 0.1 %/day = 0.365 p.u./year (k = 0.993 per week).

Each cell carries the hand solution (``hand``, Markdown) and the hand
numbers (``expect``) the scipy reference must reproduce; ``compare``
lists what a gtopt run must match (degenerate primal splits are left out
and stated in the hand text).
"""

from __future__ import annotations

import copy
from dataclasses import dataclass, field
from typing import Any

from gtopt_lng_econ.model import (
    Case,
    GasDemand,
    GasNode,
    GasPipe,
    GasSupply,
    GasTurbine,
    Gen,
    Line,
    Link,
    Terminal,
)

WEEK = 168.0
HR = 0.3
VOM = 3.0
PRICE = 214.0  # USD/m³ = 10 USD/MMBtu
BOG = 0.365  # p.u./year = 0.1 %/day
FORWARD_8 = 8.0 * 21.4  # USD/m³: forward 8 USD/MMBtu
FORWARD_5 = 5.0 * 21.4  # USD/m³: forward 5 USD/MMBtu


@dataclass
class Cell:  # pylint: disable=too-many-instance-attributes
    """One situation of the economic matrix."""

    name: str
    group: str
    title: str
    case: Case
    hand: str
    expect: dict[str, Any]
    #: Result fields a gtopt run must match (objective always).
    compare: tuple[str, ...] = ("lmp", "value", "room")
    #: (terminal, cargo price USD/m³, block) for the price-formation table.
    price: tuple[str, float, int] | None = None
    #: Also write ``<name>_sddp.json`` (one phase per stage).
    sddp: bool = False
    #: Extra JSON files: suffix → case (same README).
    variants: dict[str, Case] = field(default_factory=dict)
    #: Equal-probability scenario availabilities [MW] per generator,
    #: written as ``<name>_stoch_sddp.json`` (forward/backward check only).
    stochastic: dict[str, list[list[float]]] | None = None
    #: Register as an e2e case (goldens from a HiGHS gtopt run).
    e2e: bool = True


def ccgt(vom: float = VOM, bus: str = "b1") -> Gen:
    """The tank-fed combined cycle."""
    return Gen("ccgt", 400, vom, co2_rate=0.37, bus=bus)


def coal(bus: str = "b1") -> Gen:
    """The coal unit."""
    return Gen("coal", 300, 40.0, co2_rate=0.95, bus=bus)


def diesel() -> Gen:
    """The diesel peaker."""
    return Gen("diesel", 300, 200.0, co2_rate=0.75)


def solar(cap: float) -> Gen:
    """Free solar (flat weekly availability)."""
    return Gen("solar", cap, 0.0)


def _weeks(n: int) -> list[list[float]]:
    return [[WEEK] for _ in range(n)]


# ── A: price formation, no room pressure ────────────────────────────────


def _a_cells() -> list[Cell]:  # pylint: disable=too-many-locals
    cells = []
    gnl = Terminal(
        "gnl", 50000, 0, [8000, 0, 0], links=[Link("ccgt", HR)], delivery_cost=PRICE
    )
    cells.append(
        Cell(
            "lng_econ_short_diesel",
            "A price formation",
            "LNG short: inframarginal, diesel sets the price, gas saved for the peak",
            Case(
                "lng_econ_short_diesel",
                _weeks(3),
                [300, 600, 300],
                [ccgt(), coal(), diesel(), solar(100)],
                terminals=[gnl],
            ),
            hand="""\
One cargo of 8 000 m³ (paid 214 USD/m³ = 1 712 000 USD, sunk) lands in
week 1.  Net load after the 100 MW of solar: 200, 500, 200 MW.  Coal
(300 MW) covers weeks 1 and 3; week 2 needs 200 MW more, from the CCGT
or diesel.  The 8 000 m³ give 8 000 / 0.3 = 26 666.67 MWh = 158.73 MW
over week 2, so the CCGT displaces diesel only (each m³ saves
(200 − 3) / 0.3 = 656.67 USD of diesel, against (40 − 3) / 0.3 =
123.33 USD of coal): the gas is **saved** for week 2.

* dispatch week 2: CCGT 158.73 MW, coal 300 MW, diesel 41.27 MW;
* LMP 40 / 200 / 40 USD/MWh (coal, diesel, coal marginal);
* tank value 656.67 USD/m³ = 30.7 USD/MMBtu in every week (no
  boil-off: the gas carries at full value) — **scarcity rent**: the
  value exceeds the 214 USD/m³ purchase price, set by the displaced
  diesel, not by the contract;
* objective 1 344 000 · 2 + 2 016 000 + 1 386 666.67 + 80 000 +
  1 712 000 = 7 882 666.67 USD;
* LNG chain: revenue 200 · 26 666.67 = 5 333 333 USD, VOM 80 000 USD,
  cargo 1 712 000 USD → rent 3 541 333 USD > 0.""",
            expect={
                "objective": 7882666.6667,
                "lmp.b1": [40.0, 200.0, 40.0],
                "value.gnl": [656.6667] * 3,
                "gen.ccgt": [0.0, 158.7302, 0.0],
                "gen.diesel": [0.0, 41.2698, 0.0],
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 1),
            sddp=True,
        )
    )
    spot = Terminal(
        "gnl",
        100000,
        0,
        [0, 0, 0],
        links=[Link("ccgt", HR)],
        annual_standing_loss=BOG,
        spot_volume=10000,
        spot_max=[5, 5, 5],
        spot_cost=PRICE,
    )
    cells.append(
        Cell(
            "lng_econ_spot_marginal",
            "A price formation",
            "Balanced: a spot cargo is the marginal decision, LMP = VOM + HR × price",
            Case(
                "lng_econ_spot_marginal",
                _weeks(3),
                600,
                [ccgt(), coal(), diesel()],
                terminals=[spot],
            ),
            hand="""\
Empty tank, spot cargoes of 10 000 m³ at 214 USD/m³ (continuous), up
to 5 per week; boil-off 0.1 %/day.  Load 600 MW: coal 300 MW (40) is
cheaper than LNG (3 + 0.3 · 214 = 67.2 USD/MWh), the CCGT covers the
other 300 MW (cheaper than diesel 200).  Each week buys exactly its
burn, 300 · 168 · 0.3 = 15 120 m³ = 1.512 cargoes (holding gas would
only lose boil-off).

* LMP 67.2 USD/MWh every week = VOM + HR × spot price: **the sunk-fuel
  plant still prices at the gas cost**, through the tank value;
* tank value 214 USD/m³ = 10 USD/MMBtu = the spot price (KKT of the
  interior spot column);
* objective 3 · (300 · 168 · 3 + 300 · 168 · 40 + 15 120 · 214) =
  16 208 640 USD;
* cost recovery: revenue 67.2 · 50 400 = 3 386 880 USD per week =
  VOM 151 200 + cargo 3 235 680: **zero profit** (the long-run
  equilibrium of the marginal cargo).""",
            expect={
                "objective": 16208640.0,
                "lmp.b1": [67.2] * 3,
                "value.gnl": [214.0] * 3,
                "spot.gnl": [1.512] * 3,
            },
            compare=("lmp", "value", "gen", "spot"),
            price=("gnl", PRICE, 0),
            sddp=True,
        )
    )
    k = 1.0 - BOG / 8760.0 * WEEK
    cs = Terminal(
        "gnl",
        100000,
        0,
        [20000, 0, 0],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        annual_standing_loss=BOG,
        spot_volume=10000,
        spot_max=[5, 5, 5],
        spot_cost=235.4,
    )
    cells.append(
        Cell(
            "lng_econ_contract_spot",
            "A price formation",
            "Contract cargo inframarginal, dearer spot cargo marginal",
            Case(
                "lng_econ_contract_spot",
                _weeks(3),
                600,
                [ccgt(), coal(), diesel()],
                terminals=[cs],
            ),
            hand=f"""\
A 20 000 m³ contract cargo (214 USD/m³, sunk) in week 1; spot cargoes
at 235.4 USD/m³ (11 USD/MMBtu) any week.  The CCGT burns 15 120 m³ per
week (300 MW).  Week 1 uses 15 120 m³ of the contract gas, the rest
(4 880 m³) carries to week 2 losing boil-off (k = {k:.6f}); week 2
buys 15 120 − 4 880 k = 10 274 m³ spot, week 3 15 120 m³.

* tank value 235.4 USD/m³ in weeks 2–3 (spot marginal) and
  235.4 · k = 233.75 USD/m³ in week 1 (the gas carried to week 2);
* LMP 3 + 0.3 · 233.75 = 73.13 USD/MWh (week 1) and 73.62 USD/MWh
  (weeks 2–3): **the contract price (214) does not set the price**, the
  marginal spot does;
* contract rent (233.75 − 214) · 20 000 ≈ 395 000 USD: the inframarginal
  rent of the cheaper contract; the spot cargoes make zero profit.""",
            expect={
                "objective": 16759385.26,
                "lmp.b1": [73.1257, 73.62, 73.62],
                "value.gnl": [233.7522, 235.4, 235.4],
                "spot.gnl": [0.0, 1.0274, 1.512],
            },
            compare=("lmp", "value", "gen", "spot"),
            price=("gnl", 235.4, 1),
            sddp=True,
        )
    )
    long_t = Terminal("gnl", 60000, 50000, [0, 0, 0], links=[Link("ccgt", HR)])
    cells.append(
        Cell(
            "lng_econ_surplus_noterminal",
            "A price formation",
            "LNG long, no terminal value: value 0, CCGT at VOM, renewables kept",
            Case(
                "lng_econ_surplus_noterminal",
                _weeks(3),
                300,
                [ccgt(), coal(), solar(100)],
                terminals=[long_t],
            ),
            hand="""\
50 000 m³ in the tank, no ship, no room pressure, no terminal value.
The horizon needs at most 3 · 200 · 168 · 0.3 = 30 240 m³: gas is in
surplus, its value is 0, and the CCGT costs its VOM 3 USD/MWh.

* solar 100 MW **never curtailed** (0 < 3 USD/MWh): no LNG displaces
  free energy without room pressure;
* CCGT 200 MW, coal 0; LMP 3 USD/MWh (CCGT marginal at VOM);
* tank value 0 → the sunk-cost consequence: the leftover 19 760 m³ is
  worth nothing to this horizon, so LNG is priced far below its
  214 USD/m³ cost.  Plausible only for a real surplus at the end of a
  study; with gas needed after the horizon it is an **end-effect
  error**, fixed by a terminal value (next cell) or boundary cuts;
* objective 3 · 200 · 504 = 302 400 USD.""",
            expect={
                "objective": 302400.0,
                "lmp.b1": [3.0] * 3,
                "value.gnl": [0.0] * 3,
                "gen.solar": [100.0] * 3,
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 0),
            sddp=True,
        )
    )

    def term_case(name: str, value: float) -> Case:
        t = Terminal(
            "gnl",
            60000,
            50000,
            [0, 0, 0],
            links=[Link("ccgt", HR)],
            efin=50000,
            efin_cost=value,
        )
        return Case(
            name,
            _weeks(3),
            [300, 600, 300],
            [ccgt(), coal(), diesel(), solar(100)],
            terminals=[t],
        )

    cells.append(
        Cell(
            "lng_econ_surplus_terminal",
            "A price formation",
            "LNG long with a terminal value at the replacement price",
            term_case("lng_econ_surplus_terminal", PRICE),
            hand="""\
Same tank (50 000 m³), now with a terminal value: ``efin`` 50 000 m³
soft at ``efin_cost`` 214 USD/m³ (each m³ below the start level must be
replaced at the cargo price).  The gas is now worth 214 USD/m³, so the
CCGT costs 67.2 USD/MWh: above coal (40), below diesel (200).

* weeks 1, 3: coal 200 MW, CCGT 0, LMP 40 USD/MWh (gas **kept**);
* week 2: coal 300, CCGT 200 MW, LMP 67.2 USD/MWh = VOM + HR × price;
* tank value 214 USD/m³ every week; shortfall 10 080 m³ priced
  2 157 120 USD;
* objective 1 344 000 · 2 + 2 016 000 + 100 800 + 2 157 120 =
  6 961 920 USD.

**Which terminal value.**  The historical cargo price is the wrong
anchor: the literature values the stock at its forward / replacement
cost or its net-back (or carries it with boundary cuts or a decreasing
piecewise value).  Variants:

* ``_forward8`` — forward 8 USD/MMBtu = 171.2 USD/m³: CCGT 3 + 0.3 ·
  171.2 = 54.36 USD/MWh, still above coal: same dispatch, week-2 LMP
  54.36 USD/MWh (not 67.2), tank value 171.2 USD/m³, objective
  6 530 496 USD.  The price follows the forward, not the sunk cargo.
* ``_forward5`` — forward 5 USD/MMBtu = 107 USD/m³, below the
  coal-parity value (40 − 3) / 0.3 = 123.33 USD/m³ = 5.76 USD/MMBtu:
  the CCGT (35.1 USD/MWh) now runs before coal every week (200, 400,
  200 MW), LMP 35.1 / 40 / 35.1 USD/MWh, tank value 107 USD/m³,
  objective 5 389 440 USD.  The merit order flips at the forward
  coal-parity price.""",
            expect={
                "objective": 6961920.0,
                "lmp.b1": [40.0, 67.2, 40.0],
                "value.gnl": [214.0] * 3,
                "gen.ccgt": [0.0, 200.0, 0.0],
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 1),
            sddp=True,
            variants={
                "forward8": term_case("lng_econ_surplus_terminal_forward8", FORWARD_8),
                "forward5": term_case("lng_econ_surplus_terminal_forward5", FORWARD_5),
            },
        )
    )
    late = Terminal(
        "gnl",
        100000,
        5000,
        [0, 0, 30000],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        annual_standing_loss=BOG,
    )
    cells.append(
        Cell(
            "lng_econ_voll_late_ship",
            "A price formation",
            "Scarcity: the ship is late, VOLL sets the price",
            Case(
                "lng_econ_voll_late_ship",
                _weeks(3),
                600,
                [ccgt(), coal()],
                terminals=[late],
            ),
            hand="""\
5 000 m³ in the tank; the 30 000 m³ cargo due in week 2 lands in week 3.
No diesel.  Load 600 MW, coal 300 MW: the CCGT is short in weeks 1–2.
5 000 m³ give 16 666.7 MWh; boil-off makes using it in week 1 strictly
better than week 2 (same VOLL price), so all of it burns in week 1
(98.51 MW net of week-1 boil-off of 35 m³).

* weeks 1–2: unserved 201.49 / 300 MW, LMP = VOLL 1 000 USD/MWh;
* tank value (1 000 − 3) / 0.3 = 3 323.33 USD/m³ (155 USD/MMBtu: the
  value of lost load per m³);
* week 3: the cargo covers the CCGT at 400 MW, coal 200 MW marginal,
  LMP 40, tank value 0 (9 840 m³ left, no terminal value);
* objective 96 297 250 USD (84 250 000 of it unserved energy).""",
            expect={
                "objective": 96297250.0,
                "lmp.b1": [1000.0, 1000.0, 40.0],
                "value.gnl": [3323.3333, 3323.3333, 0.0],
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 0),
            sddp=True,
        )
    )
    regas = Terminal(
        "gnl", 60000, 50000, [0, 0, 0], links=[Link("ccgt", HR)], sendout_max=90
    )
    cells.append(
        Cell(
            "lng_econ_regas_cap",
            "A price formation",
            "Regas capacity binding: the rent goes to the send-out, not the gas",
            Case(
                "lng_econ_regas_cap",
                _weeks(3),
                650,
                [ccgt(), coal(), diesel()],
                terminals=[regas],
            ),
            hand="""\
Plenty of gas (50 000 m³, the horizon burns 45 360 m³), but the
regasification is capped at 90 m³/h = 300 MW of CCGT.  Load 650 MW:
coal 300, CCGT 300 (cap), diesel 50 MW marginal.

* LMP 200 USD/MWh (diesel);
* tank value 0 (the gas is not scarce, the send-out is);
* send-out dual −(200 − 3) / 0.3 = −656.67 USD/m³: the **regas
  capacity rent** per m³/h·h;
* objective 3 · 168 · (300·3 + 300·40 + 50·200) = 11 541 600 USD.""",
            expect={
                "objective": 11541600.0,
                "lmp.b1": [200.0] * 3,
                "value.gnl": [0.0] * 3,
                "sendout_dual.gnl": [-656.6667] * 3,
            },
            compare=("lmp", "value", "gen"),
            sddp=False,
        )
    )
    t1 = Terminal(
        "gnl1",
        60000,
        10000,
        [0, 0],
        links=[Link("ccgt", HR)],
        annual_standing_loss=BOG,
    )
    t2 = Terminal(
        "gnl2",
        60000,
        0,
        [0, 0],
        links=[Link("ccgt2", 0.32)],
        annual_standing_loss=BOG,
        spot_volume=10000,
        spot_max=[5, 5],
        spot_cost=250.0,
    )
    cells.append(
        Cell(
            "lng_econ_two_terminals",
            "A price formation",
            "Two terminals compete: the import parity of the marginal one",
            Case(
                "lng_econ_two_terminals",
                _weeks(2),
                700,
                [
                    ccgt(),
                    Gen("ccgt2", 400, VOM, co2_rate=0.39),
                    coal(),
                    diesel(),
                ],
                terminals=[t1, t2],
            ),
            hand="""\
``gnl1`` holds 10 000 m³ (no more ships) for ``ccgt`` (0.3 m³/MWh);
``gnl2`` buys spot at 250 USD/m³ (11.7 USD/MMBtu) for ``ccgt2``
(0.32 m³/MWh, an older unit).  Load 700 MW, coal 300 MW: 400 MW from gas.

* ``ccgt2`` is marginal: LMP = 3 + 0.32 · 250 = 83 USD/MWh in both weeks;
* ``gnl1`` value (83 − 3) / 0.3 = 266.67 USD/m³: the import parity of
  the competing terminal, not its own (zero) cost; boil-off makes it
  burn all of it in week 1 (``ccgt`` 197.02 MW);
* ``gnl2`` value 250 USD/m³ (spot interior); objective 12 539 200 USD.""",
            expect={
                "objective": 12539200.0,
                "lmp.b1": [83.0, 83.0],
                "value.gnl1": [266.6667, 266.6667],
                "value.gnl2": [250.0, 250.0],
            },
            compare=("lmp", "value", "gen"),
            price=("gnl2", 250.0, 0),
            sddp=True,
        )
    )
    co2 = Terminal(
        "gnl",
        100000,
        0,
        [0, 0, 0],
        links=[Link("ccgt", HR)],
        annual_standing_loss=BOG,
        spot_volume=10000,
        spot_max=[5, 5, 5],
        spot_cost=PRICE,
    )
    cells.append(
        Cell(
            "lng_econ_co2_switch",
            "A price formation",
            "CO₂ price 50 USD/t: coal-to-gas switch",
            Case(
                "lng_econ_co2_switch",
                _weeks(3),
                600,
                [ccgt(), coal(), diesel()],
                terminals=[co2],
                co2_price=50.0,
            ),
            hand="""\
``lng_econ_spot_marginal`` plus a CO₂ tax of 50 USD/t (emission zone
price): CCGT 3 + 18.5 + 0.3 · 214 = 85.7 USD/MWh, coal 40 + 47.5 =
87.5 USD/MWh.  The merit order flips: CCGT 400 MW, coal 200 MW marginal.

* LMP 87.5 USD/MWh; tank value 214 USD/m³ (spot interior);
* the CCGT earns (87.5 − 85.7) · 67 200 = 120 960 USD/week of rent;
* objective 26 097 120 USD (incl. the CO₂ tax).""",
            expect={
                "objective": 26097120.0,
                "lmp.b1": [87.5] * 3,
                "value.gnl": [214.0] * 3,
                "gen.ccgt": [400.0] * 3,
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 0),
        )
    )
    resale = Terminal(
        "gnl",
        100000,
        0,
        [30000, 30000, 30000],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        surplus_mode="reroute",
        diversion_cost=3.21,
        diversion_value=PRICE,
        annual_standing_loss=BOG,
    )
    cells.append(
        Cell(
            "lng_econ_resale",
            "A price formation",
            "Destination-flexible contract: resale net-back sets the gas value",
            Case(
                "lng_econ_resale",
                _weeks(3),
                600,
                [ccgt(), coal(), diesel()],
                terminals=[resale],
            ),
            hand="""\
A 30 000 m³ cargo every week, paid 214 USD/m³, divertible at 3.21 USD/m³
and resold at 214 USD/m³ (``diversion_value``): the net release cost is
3.21 − 214 = −210.79 USD/m³, a **legitimate negative objective term**
(the resale revenue).  The CCGT needs 15 120 m³ per week (300 MW), so
14 880 m³ (49.6 %) of each cargo is resold.

* tank value 210.79 USD/m³ = the net-back (release interior);
* LMP 3 + 0.3 · 210.79 = 66.24 USD/MWh ≈ VOM + HR × cargo price: with a
  resale option the contract cargo is again the marginal decision;
* objective 16 351 934.4 USD (19 260 000 contract − 9 409 665.6 resale
  + 6 501 600 generation);
* chain recovery: power revenue 10 015 034.4 + resale net-back
  9 409 665.6 − VOM 453 600 − contract 19 260 000 = −288 900 USD =
  exactly 3.21 USD/m³ × 90 000 m³: every m³ (burnt or resold) is worth
  the net-back 210.79 USD/m³, 3.21 below the price paid; no boil-off
  loss (the tank is empty at every week end).""",
            expect={
                "objective": 16351934.4,
                "lmp.b1": [66.237] * 3,
                "value.gnl": [210.79] * 3,
                "release.gnl": [0.496] * 3,
            },
            compare=("lmp", "value", "gen"),
            price=("gnl", PRICE, 0),
            sddp=True,
        )
    )
    rsv = Terminal(
        "rsv",
        30000,
        10000,
        [5000, 5000, 5000],
        links=[Link("hydro", HR)],
        delivery_mode="uniform",
        surplus_mode="flare",
        flare_om=0.0,
        room_bound=False,
        as_reservoir=True,
    )
    gnl11 = Terminal(
        "gnl", 50000, 0, [8000, 0, 0], links=[Link("ccgt", HR)], delivery_cost=PRICE
    )
    cells.append(
        Cell(
            "lng_econ_hydro_competition",
            "A price formation",
            "LNG tank and a hydro reservoir with endogenous water value",
            Case(
                "lng_econ_hydro_competition",
                _weeks(3),
                [400, 600, 400],
                [ccgt(), Gen("hydro", 200, 0.0), coal(), diesel()],
                terminals=[rsv, gnl11],
            ),
            hand="""\
A reservoir (10 000 m³ start, inflow 5 000 m³/week, 0.3 m³/MWh, free
turbine) and the LNG tank (8 000 m³ cargo, sunk) compete with coal.
Both stores are short against coal over the horizon, so coal is
marginal every week (LMP 40 USD/MWh) and each store is valued at the
coal it displaces:

* water value 40 / 0.3 = 133.33 USD/m³; LNG value (40 − 3) / 0.3 =
  123.33 USD/m³ — the same displaced fuel, net of each unit's VOM;
* the weekly split of water and gas is **degenerate** (coal marginal in
  every week), only the totals and the prices are unique;
* objective 6 800 000 USD.""",
            expect={
                "objective": 6800000.0,
                "lmp.b1": [40.0] * 3,
                "value.rsv": [133.3333] * 3,
                "value.gnl": [123.3333] * 3,
            },
            compare=("lmp",),
            e2e=True,
        )
    )
    return cells


# ── G: gas network ──────────────────────────────────────────────────────


def _gas_case(name: str, fmax: float, supply: bool) -> Case:
    t = Terminal(
        "gnl",
        100000,
        0,
        [0, 0, 0],
        gas_node="TERM",
        annual_standing_loss=BOG,
        spot_volume=10000,
        spot_max=[5, 5, 5],
        spot_cost=PRICE,
    )
    return Case(
        name,
        _weeks(3),
        600,
        [ccgt(), coal(), diesel()],
        terminals=[t],
        gas_nodes=[GasNode("TERM"), GasNode("PLANT")],
        gas_pipes=[GasPipe("TERM_PLANT", "TERM", "PLANT", fmax)],
        gas_demands=[GasDemand("CITY", "PLANT", 30.0, 3000.0)],
        gas_supplies=[GasSupply("IMPORT", "PLANT", 100.0, 428.0)] if supply else [],
        gas_turbines=[GasTurbine("ccgt", "PLANT", 0.18)],
    )


def _g_cells() -> list[Cell]:
    return [
        Cell(
            "lng_econ_gas_uncongested",
            "G gas network",
            "Terminal → pipe → plant + city: one gas price",
            _gas_case("lng_econ_gas_uncongested", 200.0, True),
            hand="""\
The terminal (spot at 214 USD/m³) feeds node TERM (0.6 km³/m³); a
pipe (200 km³/h) carries the gas to PLANT, where the CCGT (0.18 km³/MWh
= 0.3 m³ LNG/MWh) and a city load of 30 km³/h take it.  A pipeline
import at PLANT costs 428 USD/km³ (12 USD/MMBtu).  CCGT 300 MW: 54 +
30 = 84 km³/h = 140 m³ LNG/h, pipe uncongested.

* gas price 214 / 0.6 = 356.67 USD/km³ (10 USD/MMBtu) at both nodes —
  the city pays the same as the power plant;
* LMP 3 + 0.18 · 356.67 = 67.2 USD/MWh, as with the direct link;
* objective 21 601 440 USD.""",
            expect={
                "objective": 21601440.0,
                "lmp.b1": [67.2] * 3,
                "gas_price.TERM": [356.6667] * 3,
                "gas_price.PLANT": [356.6667] * 3,
                "pipe_flow.TERM_PLANT": [84.0] * 3,
            },
            compare=("lmp", "value", "gas_price", "pipe_flow"),
            price=("gnl", PRICE, 0),
            sddp=True,
        ),
        Cell(
            "lng_econ_gas_congested",
            "G gas network",
            "Pipe congested: the import sets the plant-side price, rent on the pipe",
            _gas_case("lng_econ_gas_congested", 60.0, True),
            hand="""\
Pipe capped at 60 km³/h < 84.  PLANT imports 24 km³/h at 428 USD/km³.

* PLANT 428 USD/km³, TERM 356.67 USD/km³: congestion rent
  71.33 USD/km³ · 60 km³/h · 168 h = 719 040 USD/week;
* LMP 3 + 0.18 · 428 = 80.04 USD/MWh; the city pays 428 USD/km³;
* tank value 214 USD/m³ (spot interior); objective 22 464 288 USD.""",
            expect={
                "objective": 22464288.0,
                "lmp.b1": [80.04] * 3,
                "gas_price.TERM": [356.6667] * 3,
                "gas_price.PLANT": [428.0] * 3,
            },
            compare=("lmp", "value", "gas_price", "pipe_flow"),
        ),
        Cell(
            "lng_econ_gas_city_power",
            "G gas network",
            "Pipe congested, no import: city and power compete for the gas",
            _gas_case("lng_econ_gas_city_power", 60.0, False),
            hand="""\
As above without the import.  60 km³/h reach PLANT; the city (shedding
at 3 000 USD/km³) is served first, the CCGT gets 30 km³/h = 166.67 MW,
diesel 133.33 MW is marginal.

* LMP 200 USD/MWh; PLANT gas price (200 − 3) / 0.18 = 1 094.44 USD/km³
  (the value of gas in power, set by diesel) — the city pays it;
* TERM 356.67 USD/km³ (spot); pipe rent 737.78 USD/km³;
* objective 30 525 600 USD.""",
            expect={
                "objective": 30525600.0,
                "lmp.b1": [200.0] * 3,
                "gas_price.PLANT": [1094.4444] * 3,
                "gas_fail.CITY": [0.0] * 3,
            },
            compare=("lmp", "value", "gas_price", "pipe_flow"),
        ),
    ]


# ── R: room pressure, each surplus mode ─────────────────────────────────


def _room_case(name: str, mode: str, eini: float = 30000.0, **kw: Any) -> Case:
    gens = kw.pop("gens", None) or [ccgt(), coal(), solar(300)]
    stages = kw.pop("stages", None) or _weeks(3)
    demand = kw.pop("demand", 300.0)
    co2 = kw.pop("co2_price", 0.0)
    t = Terminal(
        "gnl",
        40000,
        eini,
        [0, 25000, 0],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        surplus_mode=mode,
        **kw,
    )
    return Case(name, stages, demand, gens, terminals=[t], co2_price=co2)


_ROOM_DATA = """\
Tank 40 000 m³ holding 30 000 m³; a 25 000 m³ cargo (214 USD/m³, sunk)
lands at the start of week 2 (hard room bound): the tank must be down
to 15 000 m³ when week 1 ends, i.e. 15 000 m³ out in week 1.  Load
300 MW, free solar 300 MW, CCGT 400 MW (max burn at load:
300 · 168 · 0.3 = 15 120 m³/week)."""


def _r_cells() -> list[Cell]:  # pylint: disable=too-many-locals
    cells = [
        Cell(
            "lng_econ_room_hard",
            "R room pressure",
            "Hard take-or-pay: the gas is burnt, solar curtailed",
            _room_case("lng_econ_room_hard", "hard"),
            hand=_ROOM_DATA
            + """

``hard``: no outlet, so the 15 000 m³ burn in the CCGT in week 1
(297.62 MW, 50 000 MWh), curtailing 297.62 MW of solar.

* LMP 0 USD/MWh every week (solar marginal) — never negative;
* room dual −10 USD/m³ = −VOM / HR: one more m³ of room saves one m³
  of forced burn (3 USD/MWh · 3.33 MWh/m³), the displaced value;
* tank value −10 USD/m³ in week 1, 0 after (gas left at the end);
* objective 5 350 000 (contract, constant) + 150 000 (VOM) =
  5 500 000 USD.  **LNG displaces solar only because the contract is
  hard take-or-pay.**""",
            expect={
                "objective": 5500000.0,
                "lmp.b1": [0.0] * 3,
                "value.gnl": [-10.0, 0.0, 0.0],
                "room.gnl": [None, -10.0, None],
                "gen.ccgt": [297.619, 0.0, 0.0],
            },
            compare=("lmp", "value", "room", "gen"),
        ),
        Cell(
            "lng_econ_room_hard_infeasible",
            "R room pressure",
            "Hard take-or-pay the plants cannot absorb: infeasible",
            _room_case("lng_econ_room_hard_infeasible", "hard", eini=32000.0),
            hand=_ROOM_DATA.replace("30 000 m³;", "32 000 m³;")
            + """

With 32 000 m³ the room bound needs 17 000 m³ out in week 1, more than
the 15 120 m³ the CCGT can burn at load: no outlet → **infeasible**,
the real signal that the take-or-pay schedule cannot be honoured.""",
            expect={"status": "infeasible"},
            compare=(),
            e2e=False,
        ),
        Cell(
            "lng_econ_room_reroute",
            "R room pressure",
            "Reroute: the cargo is sold at its net-back",
            _room_case("lng_econ_room_reroute", "reroute"),
            hand=_ROOM_DATA
            + """

``reroute`` with the net-back contract (``diversion_value`` 197.95 =
214 − 16.05 USD/m³ freight, ``diversion_cost`` 0): the landed gas is
worth nothing here (free solar serves the load), so the **whole cargo
is sold** (x = 1), the tank keeps its 30 000 m³ and the CCGT stays off.

* LMP 0 USD/MWh, tank value 0 USD/m³: no negative price;
* objective 5 350 000 − 25 000 · 197.95 = 401 250 USD: the cargo loses
  only its freight (16.05 USD/m³).""",
            expect={
                "objective": 401250.0,
                "lmp.b1": [0.0] * 3,
                "release.gnl": [0.0, 1.0, 0.0],
                "gen.ccgt": [0.0] * 3,
            },
            compare=("lmp", "gen", "release"),
        ),
        Cell(
            "lng_econ_room_reroute_dear",
            "R room pressure",
            "Reroute dearer than burning: the gas is burnt",
            _room_case("lng_econ_room_reroute_dear", "reroute", diversion_cost=20.0),
            hand=_ROOM_DATA
            + """

``reroute`` at 20 USD/m³ > 10 USD/m³ (VOM / HR): burning in the CCGT
is the cheaper outlet — same dispatch and objective as ``hard``
(5 500 000 USD), tank value −10 USD/m³, LMP 0.""",
            expect={
                "objective": 5500000.0,
                "lmp.b1": [0.0] * 3,
                "gen.ccgt": [297.619, 0.0, 0.0],
                "release.gnl": [0.0, 0.0, 0.0],
            },
            compare=("lmp", "gen", "release"),
        ),
        Cell(
            "lng_econ_room_flare",
            "R room pressure",
            "Flare: 15 000 m³ flared at 1.1 USD/m³",
            _room_case("lng_econ_room_flare", "flare"),
            hand=_ROOM_DATA
            + """

``flare`` (1.1 USD/m³ < 10 USD/m³ of burning against free solar): the
surplus is flared in week 1 (89.29 m³/h), solar runs, CCGT off.

* room dual −1.1 USD/m³; tank value −1.1 USD/m³ (week 1);
* LMP 0 USD/MWh (≥ −0.33 USD/MWh, the flare bound for a VOM-0 unit);
* flare CO₂ 15 000 · 1.224 = 18 360 t, **reported only**;
* objective 5 350 000 + 16 500 = 5 366 500 USD.""",
            expect={
                "objective": 5366500.0,
                "lmp.b1": [0.0] * 3,
                "value.gnl": [-1.1, 0.0, 0.0],
                "room.gnl": [None, -1.1, None],
                "flare.gnl": [89.2857, 0.0, 0.0],
            },
            compare=("lmp", "value", "room", "flare"),
        ),
        Cell(
            "lng_econ_room_flare_co2",
            "R room pressure",
            "Flare with a CO₂ price on the plants: flare emissions unpriced",
            _room_case("lng_econ_room_flare_co2", "flare", co2_price=50.0),
            hand=_ROOM_DATA
            + """

As ``lng_econ_room_flare`` with a 50 USD/t CO₂ price on the plants
(CCGT 0.37 t/MWh).  The flare's 18 360 tCO₂ are reported, never priced:
the objective is unchanged, 5 366 500 USD.  Note: burning the same gas
in the CCGT would pay 18.5 USD/MWh = 61.7 USD/m³ of CO₂ while the flare
(1.224 tCO₂ + 0.0083 tCH₄ per m³ ≈ 1.47 tCO₂e) pays nothing — the
asymmetry tilts the room outlet further towards the flare.""",
            expect={
                "objective": 5366500.0,
                "lmp.b1": [0.0] * 3,
                "flare.gnl": [89.2857, 0.0, 0.0],
            },
            compare=("lmp", "value", "room", "flare"),
        ),
        Cell(
            "lng_econ_room_regas_flare",
            "R room pressure",
            "Regas capped under room pressure: the flare needs the vaporizers",
            _room_case(
                "lng_econ_room_regas_flare",
                "flare",
                gens=[ccgt(), coal(), solar(100)],
                demand=350.0,
                sendout_max=60.0,
            ),
            hand=_ROOM_DATA.replace("300 MW, free solar 300", "350 MW, free solar 100")
            + """

The send-out (vaporizer) capacity is capped at 60 m³/h.  The flare is
on the gas side, downstream of the vaporizers, so burning and flaring
share the cap: at most 60 · 168 = 10 080 m³ leave the tank in week 1,
less than the 15 000 m³ the room bound needs → **infeasible**.  A
terminal short of vaporizer capacity cannot flare its way out of a
cargo; the outlet for that is ``reroute`` (the cargo never lands).""",
            expect={"status": "infeasible"},
            compare=(),
            e2e=False,
        ),
        Cell(
            "lng_econ_room_hard_bog",
            "R room pressure",
            "Hard + boil-off: the forced burn is delayed to let the gas boil off",
            _room_case(
                "lng_econ_room_hard_bog",
                "hard",
                annual_standing_loss=BOG,
                stages=[[84.0, 84.0], [WEEK], [WEEK]],
            ),
            hand=_ROOM_DATA
            + """

Boil-off 0.1 %/day and week 1 split in two half-weeks.  Holding the
tank high in the first half-week boils off more gas, which the room
bound then does not have to burn: the LP burns 287.93 MW, then
300 MW (the load).  The BOG is charged its handling cost
(``boil_off_handling_cost``, default the flare O&M 1.1 USD/m³), still
cheaper than burning against solar (VOM / HR = 10 USD/m³), so the
trajectory is the same and the objective rises by exactly the BOG
volume × 1.1 (568.5 m³ → 625.35 USD): 5 498 782.98 USD.  In the second
half-week the CCGT serves the whole load and its tank value is
−10.0313 USD/m³: LMP 3 − 0.3 · 10.0313 = −0.0094 USD/MWh — slightly
negative, bounded by the boil-off of one block (VOM · loss fraction,
less the handling cost the burn saves).""",
            expect={
                "objective": 5498782.98,
                "lmp.b1": [0.0, -0.0094, 0.0, 0.0],
                "gen.ccgt": [287.927, 300.0, 0.0, 0.0],
            },
            compare=("lmp", "value", "room", "gen"),
        ),
    ]
    return cells


# ── D: degeneracy (tank full before a late ship, value 0) ───────────────


def _deg_case(name: str, mode: str, bog: float = 0.0, ecost: float = 0.0) -> Case:
    t = Terminal(
        "gnl",
        40000,
        35000,
        [0, 0, 0, 25000],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        surplus_mode=mode,
        annual_standing_loss=bog,
        ecost=ecost,
    )
    return Case(name, _weeks(4), 300, [ccgt(), coal(), solar(300)], terminals=[t])


_DEG_DATA = """\
Tank 40 000 m³ holding 35 000 m³; a late ship (25 000 m³) lands in
week 4, so 20 000 m³ must leave in weeks 1–3.  Free solar covers the
load; after the ship the gas has no use (value 0)."""


def _d_cells() -> list[Cell]:
    cells = []
    for mode, outlet, obj in (
        ("hard", "burnt in the CCGT (10 USD/m³ of VOM)", 5550000.0),
        ("flare", "flared (1.1 USD/m³)", 5372000.0),
        ("reroute", "never landed: the late cargo is sold whole", 401250.0),
    ):
        extra = ""
        compare: tuple[str, ...] = ("lmp",)
        if mode == "reroute":
            extra = (
                "\n\n``reroute`` is **not degenerate**: the sale is a "
                "decision on the ship itself (the net-back 197.95 USD/m³ "
                "beats a landed value of 0), so the 20 000 m³ need not "
                "leave; the cargo loses only its freight, "
                "25 000 · 16.05 USD."
            )
            compare = ("lmp", "release", "gen")
        else:
            extra = (
                "\n\n**Degenerate**: the 20 000 m³ leave by the same outlet "
                "at the same unit cost in any of weeks 1–3; any split is "
                "optimal (a holding cost ±1e-4 USD/m³ flips it from week 1 to "
                "week 3).  Only the objective and the prices are unique; "
                "a small positive ``ecost`` (holding cost) breaks the tie "
                "towards the earliest week.  Boil-off handled at its "
                "default cost (the flare O&M, 1.1 USD/m³) breaks it "
                "towards the latest week under ``hard`` (boiling off is "
                "cheaper than burning against solar, 10 USD/m³) and "
                "leaves it tied under ``flare`` (same 1.1 USD/m³); only a "
                "handling cost above the outlet cost moves the gas early."
            )
        cells.append(
            Cell(
                f"lng_econ_degenerate_{mode}",
                "D degeneracy",
                f"Tank full before a late ship, value 0: {mode}",
                _deg_case(f"lng_econ_degenerate_{mode}", mode),
                hand=_DEG_DATA + f"\n\n``{mode}``: the surplus is {outlet}; objective "
                f"{obj:,.0f} USD, LMP 0 USD/MWh." + extra,
                expect={"objective": obj, "lmp.b1": [0.0] * 4},
                compare=compare,
                sddp=True,
                variants={
                    "bog": _deg_case(f"lng_econ_degenerate_{mode}_bog", mode, BOG),
                    "ecost": _deg_case(
                        f"lng_econ_degenerate_{mode}_ecost", mode, 0.0, 1e-3
                    ),
                },
            )
        )
    return cells


# ── H: hydro twin ───────────────────────────────────────────────────────


def _twin(name: str, reservoir: bool) -> Case:
    t = Terminal(
        "gnl",
        40000,
        35000,
        [0, 25000, 0],
        links=[Link("ccgt", HR)],
        delivery_mode="uniform",
        surplus_mode="flare",
        room_bound=False,
        as_reservoir=reservoir,
    )
    return Case(name, _weeks(3), 300, [ccgt(), coal(), solar(200)], terminals=[t])


def _h_cells() -> list[Cell]:
    return [
        Cell(
            "lng_econ_hydro_twin",
            "H hydro analogy",
            "The tank as a reservoir: cargo = inflow, flare = spill",
            _twin("lng_econ_hydro_twin", False),
            hand="""\
The same LP written twice: an LNG terminal (uniform delivery, flare at
1.1 USD/m³, no room bound) and a hydro reservoir (inflow = the cargo
spread over week 2, spill at 1.1 per m³, turbine = the CCGT, production
factor 1 / 0.3 MWh/m³, ``spill_om_cost`` 0).  35 000 m³ + 25 000 m³ in
week 2 into a 40 000 m³ tank; load 300 MW, solar 200 MW.

* CCGT 100 MW every week (displacing nothing free), the tank fills in
  week 2 and the surplus 9 920 m³ is flared / spilled (59.05 m³/h);
* LMP 3 − 0.3 · 1.1 = 2.67 USD/MWh in weeks 1–2 (value −1.1), 3 in
  week 3 (value 0); objective 162 112 USD;
* both JSON files must give the same objective, dispatch and LMPs.""",
            expect={
                "objective": 162112.0,
                "lmp.b1": [2.67, 2.67, 3.0],
                "value.gnl": [-1.1, -1.1, 0.0],
                "flare.gnl": [0.0, 59.0476, 0.0],
            },
            compare=("lmp", "gen"),
            sddp=True,
            variants={"reservoir": _twin("lng_econ_hydro_twin_reservoir", True)},
        )
    ]


# ── S: multi-stage SDDP ─────────────────────────────────────────────────


def _sddp_case(
    name: str,
    mode: str,
    bog: float = BOG,
    eini: float = 35000.0,
    ships: tuple[int, int] = (2, 4),
) -> Case:
    delivery = [0.0] * 6
    for s in ships:
        delivery[s] = 25000.0
    t = Terminal(
        "gnl",
        40000,
        eini,
        delivery,
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        surplus_mode=mode,
        annual_standing_loss=bog,
    )
    return Case(name, _weeks(6), 300, [ccgt(), coal(), solar(150)], terminals=[t])


_SDDP_DATA = """\
Six weekly phases, two ships of 25 000 m³ (weeks 3 and 5) into a
40 000 m³ tank that starts at 35 000 m³; boil-off 0.1 %/day.  Load
300 MW, solar 150 MW, CCGT 400 MW (net load 150 MW = 7 560 m³/week).
Before each ship the tank must be at 15 000 m³: weeks 1–2 must remove
4 880 m³ more than the net load burns, weeks 3–4 9 880 m³ more."""


def _s_cells() -> list[Cell]:
    stoch = {"solar": [[150.0] * 6, [250.0] * 6]}
    return [
        Cell(
            "lng_econ_sddp_hard",
            "S SDDP multi-stage",
            "SDDP, hard: gas use rises before each ship",
            _sddp_case("lng_econ_sddp_hard", "hard"),
            hand=_SDDP_DATA
            + """

``hard``: the extra gas is burnt, displacing solar: CCGT 150, 238.19,
189.74, 300, 150, 150 MW — **the burn rises before each arrival**
(boil-off pushes it to the last week before the ship).  Tank values
−9.94, −10, −10, −10.06 USD/m³ before the ships, ≈ 0 after; LMP within
±0.019 USD/MWh of 0 in weeks 1–4 (boil-off), ≈ 3 in weeks 5–6;
objective 11 294 865.53 USD (BOG handled at 1.1 USD/m³: +1 192.44 USD,
same trajectory).  SDDP must learn the negative tank value through
the cuts on the tank state: the week-2 cut slope ≈ −10 USD/m³.""",
            expect={
                "objective": 11294865.53,
                "value.gnl": [-9.9377, -10.0, -10.0, -10.0627, -0.0077, 0.0],
                "gen.ccgt": [150.0, 238.187, 189.736, 300.0, 150.0, 150.0],
            },
            compare=("lmp", "value", "gen"),
            sddp=True,
            stochastic=stoch,
            variants={
                "nobog": _sddp_case("lng_econ_sddp_hard_nobog", "hard", 0.0),
                "infeasible": _sddp_case(
                    "lng_econ_sddp_hard_infeasible", "hard", BOG, 40000.0, (1, 4)
                ),
            },
        ),
        Cell(
            "lng_econ_sddp_reroute",
            "S SDDP multi-stage",
            "SDDP, reroute: both cargoes sold at the net-back",
            _sddp_case("lng_econ_sddp_reroute", "reroute"),
            hand=_SDDP_DATA
            + """

``reroute`` with the net-back contract (197.95 USD/m³): the stock in
the tank is worth at most the coal parity (40 − 3) / 0.3 =
123.33 USD/m³, less than the net-back, so **both cargoes are sold
whole**; the 35 000 m³ in the tank feed the CCGT at net load until they
run out in week 5, coal takes over.  Tank values 119.9 … 123.3 USD/m³
(boil-off discounted), LMP 39.0 … 40.0 USD/MWh, no negative price;
objective 2 618 754.24 USD (reference LP; BOG handled at
1.1 USD/m³).""",
            expect={
                "objective": 2618754.24,
                "release.gnl": [0.0, 0.0, 1.0, 0.0, 1.0, 0.0],
            },
            compare=("lmp", "value", "gen", "release"),
            sddp=True,
            stochastic=stoch,
        ),
        Cell(
            "lng_econ_sddp_flare",
            "S SDDP multi-stage",
            "SDDP, flare: flared in the week before each ship",
            _sddp_case("lng_econ_sddp_flare", "flare"),
            hand=_SDDP_DATA
            + """

``flare``: flaring (1.1 USD/m³) beats burning against solar.  The
boil-off is handled at the same 1.1 USD/m³ (``boil_off_handling_cost``
default), so letting a m³ boil off or flaring it costs the same: the
flare timing before each ship is **degenerate** (the reference flares
84.10 m³/h in week 2; the free-BOG LP flared 26.46 and 56.84 m³/h in
the week before each ship).  Unique: tank values −1.1 USD/m³ before
the ships, LMP 3 − 0.33 = 2.67 USD/MWh, ≈ 3 after; objective
11 170 200.48 USD.""",
            expect={
                "objective": 11170200.48,
                "lmp.b1": [2.67, 2.67, 2.67, 2.67, 2.9977, 3.0],
            },
            compare=("lmp", "value", "gen"),
            sddp=True,
            stochastic=stoch,
        ),
    ]


# ── L: lossy network (gtopt-side phantom-loss check) ────────────────────


def _loss_case(name: str, mode: str, vom: float, loss: dict[str, Any]) -> Case:
    t = Terminal(
        "gnl",
        40000,
        35000,
        [0, 25000, 0],
        links=[Link("ccgt", HR)],
        delivery_cost=PRICE,
        surplus_mode=mode,
    )
    return Case(
        name,
        _weeks(3),
        300,
        [ccgt(vom=vom, bus="lng"), coal()],
        terminals=[t],
        buses=["b1", "lng"],
        lines=[
            Line("l1", "lng", "b1", 400.0, r=5.0, x=40.0),
            Line("l2", "lng", "b1", 400.0, r=5.0, x=40.0),
        ],
        loss_options=loss,
    )


#: The ``model_options`` field of the per-MWh line-loss cost (ε).  The
#: ONE place to switch when the rename of feat/phantom-sink-costs lands
#: (``loss_thermal_cost`` → a line-loss thermal cost name).
LOSS_THERMAL_COST_FIELD = "loss_thermal_cost"

_TSF = {"line_losses_mode": "tangent_signed_flow", "line_losses_pwl": "centered"}
_ADAPTIVE = {"line_losses_mode": "adaptive"}

#: Loss settings of the lossy-network variants (ε in USD/MWh).
LOSS_SETTINGS: dict[str, dict[str, Any]] = {
    "eps1": {**_ADAPTIVE, LOSS_THERMAL_COST_FIELD: 1.0},
    "eps01": {**_ADAPTIVE, LOSS_THERMAL_COST_FIELD: 0.1},
    "tsf_eps1": {**_TSF, LOSS_THERMAL_COST_FIELD: 1.0},
    "tsf_eps01": {**_TSF, LOSS_THERMAL_COST_FIELD: 0.1},
}


def _l_cells() -> list[Cell]:
    cells = []
    for mode, lmp1, obj in (
        ("reroute", 40.0, 1782583.33),
        ("flare", -0.33, 5355368.0),
        ("hard", None, None),
    ):
        base = LOSS_SETTINGS["eps1"]
        variants = {
            key: _loss_case(f"lng_econ_loss_{mode}_{key}", mode, 0.0, opts)
            for key, opts in LOSS_SETTINGS.items()
            if key != "eps1"
        }
        variants["vom3"] = _loss_case(f"lng_econ_loss_{mode}_vom3", mode, 3.0, base)
        if lmp1 is None:
            hand = """\
``hard`` with a VOM-0 CCGT serving the whole load: the 20 000 m³ the
room bound needs out of week 1 exceed the 15 120 m³ the plant can burn
at load.  Lossless: **infeasible**.  The physical losses (≈ 2 · 5 Ω ·
150² / 220² = 4.65 MW, 234 m³/week) cannot absorb 4 880 m³: a lossy
gtopt run that turns feasible is burning the surplus in **phantom
losses**."""
            expect: dict[str, Any] = {"status": "infeasible"}
            compare: tuple[str, ...] = ()
        elif mode == "reroute":
            hand = """\
The CCGT (VOM 0 in the worst-case variants, 3 in ``_vom3``) at bus
``lng`` serves the 300 MW load at ``b1`` over two parallel 220 kV lines
(5 Ω, 40 Ω, 400 MW).  With the net-back contract (197.95 USD/m³) the
cargo is **sold whole** (the gas is worth at most the coal parity
40 / 0.3 = 133.33 USD/m³ here), so there is no room pressure: the tank
stock runs the CCGT, coal is marginal, LMP 40 USD/MWh at both buses
and the tank value 133.33 USD/m³.  No negative LMP, so no loss thermal cost can
make a phantom loss pay (the former pure-cost reroute at 3.21 USD/m³
gave −0.963 USD/MWh).  Assertion on every lossy run: line loss ≤ the
physical R f² / V² (PWL tolerance) and no bidirectional flow."""
            expect = {"objective": obj, "lmp.b1": [lmp1] * 3}
            compare = ()
        else:
            bound = "1.1"
            hand = f"""\
The CCGT (VOM 0 in the worst-case variants, 3 in ``_vom3``) at bus
``lng`` serves the 300 MW load at ``b1`` over two parallel 220 kV lines
(5 Ω, 40 Ω, 400 MW).  Room pressure in week 1 ({mode} at
{bound} USD/m³): the tank value is −{bound} USD/m³ and the CCGT, the
marginal unit, prices at 0 + 0.3 · (−{bound}) = {lmp1} USD/MWh
(lossless reference).  With losses, each extra MWh of loss burns 0.3 m³
the room needs out anyway, worth {-lmp1:.3f} USD/MWh: **phantom losses
pay when the loss thermal cost is below {-lmp1:.3f} USD/MWh** (``_eps01``,
0.1 USD/MWh) and not with ε = 1 USD/MWh (main file).  With a realistic
VOM of 3 USD/MWh (``_vom3``) the LMP stays at 3 − {-lmp1:.3f} > 0 and no
loss can pay.  Assertion on every lossy run: line loss ≤ the physical
R f² / V² (PWL tolerance) and no bidirectional flow."""
            expect = {"objective": obj, "lmp.b1": [lmp1, 0.0, 0.0]}
            compare = ()
        cells.append(
            Cell(
                f"lng_econ_loss_{mode}",
                "L lossy network",
                f"Room pressure on a lossy 2-bus network: {mode}",
                _loss_case(f"lng_econ_loss_{mode}", mode, 0.0, base),
                hand=hand,
                expect=expect,
                compare=compare,
                sddp=mode != "hard",
                variants=variants,
                e2e=False,
            )
        )
    return cells


#: Cells whose gas is never in surplus (no room pressure, no outlet).
NO_SURPLUS = (
    "lng_econ_short_diesel",
    "lng_econ_spot_marginal",
    "lng_econ_contract_spot",
    "lng_econ_surplus_noterminal",
    "lng_econ_surplus_terminal",
    "lng_econ_voll_late_ship",
    "lng_econ_regas_cap",
    "lng_econ_two_terminals",
    "lng_econ_co2_switch",
    "lng_econ_gas_uncongested",
    "lng_econ_gas_congested",
    "lng_econ_gas_city_power",
)


#: Freight / voyage cost of a diverted cargo [USD/m³]: 0.75 USD/MMBtu.
DIVERSION_FREIGHT = 16.05
#: Net-back of a diverted cargo [USD/m³] = 214 − 16.05 = 197.95.
NETBACK = PRICE - DIVERSION_FREIGHT
#: Reroute contract form — THE switch for the reroute redesign.
#: ``None``: the former pure-cost LP (``diversion_cost`` only, the
#: hand-solved cells; gtopt now rejects it: ``diversion_value`` is
#: required).  A float (the default, :data:`NETBACK`, since the net-back
#: redesign landed): every reroute terminal carries ``diversion_value`` =
#: this net-back [USD/m³] with the freight folded in (``diversion_cost``
#: 0), the pure-cost cells (:data:`PURE_COST_REROUTE`) are left out and
#: the reroute cells are checked by bounds (LMP ≥ 0, ϑ at a cargo ≥
#: net-back) instead of hand numbers.
REROUTE_NETBACK: float | None = NETBACK
#: Cells that only make sense with a pure-cost reroute.
PURE_COST_REROUTE = ("lng_econ_room_reroute_dear",)


def _netback(t: Terminal) -> None:
    """Give a reroute terminal the net-back contract (no-op otherwise)."""
    if REROUTE_NETBACK is None or t.surplus_mode != "reroute" or t.diversion_value:
        return
    t.diversion_cost = 0.0
    t.diversion_value = REROUTE_NETBACK


def is_reroute(case: Case) -> bool:
    """Some terminal of ``case`` reroutes its surplus."""
    return any(t.surplus_mode == "reroute" for t in case.terminals)


def _apply_reroute_contract(cells: list[Cell]) -> list[Cell]:
    if REROUTE_NETBACK is None:
        return cells
    out = []
    for c in cells:
        if c.name in PURE_COST_REROUTE:
            continue
        cases = [c.case, *c.variants.values()]
        if any(is_reroute(k) for k in cases):
            for k in cases:
                for t in k.terminals:
                    _netback(t)
            # The hand numbers are written for NETBACK; another net-back
            # is checked by bounds only.
            if REROUTE_NETBACK != NETBACK and not any(
                t.diversion_value == PRICE for t in c.case.terminals
            ):
                c.expect = {k: v for k, v in c.expect.items() if k == "status"}
        out.append(c)
    return out


def with_mode(case: Case, mode: str) -> Case:
    """``case`` with every LNG terminal in surplus ``mode``.

    Terminals with a resale net-back keep their mode (``reroute`` is
    their contract).
    """
    out = copy.deepcopy(case)
    out.name = f"{case.name}_{mode}"
    for t in out.terminals:
        if not t.as_reservoir and not t.diversion_value:
            t.surplus_mode = mode
            _netback(t)
    return out


def all_cells() -> list[Cell]:
    """Every cell of the matrix, group by group."""
    return _apply_reroute_contract(
        _a_cells()
        + _g_cells()
        + _r_cells()
        + _d_cells()
        + _h_cells()
        + (_s_cells() + _l_cells())
    )


def cell(name: str) -> Cell:
    """The cell called ``name``."""
    for c in all_cells():
        if c.name == name:
            return c
    raise KeyError(name)

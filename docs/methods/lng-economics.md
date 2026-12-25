# LNG terminal economics — verification matrix

Small cases that check the **economics** of the LNG terminal model
(`LngTerminal`, [gas.md](../elements/gas.md#lng-terminal-lng_terminal_array),
[formulation §5.14](../formulation/mathematical-formulation.md)), not only
that the LP solves: signs and meaning of the duals, no phantom revenue, no
negative LMP beyond the documented physical bound, cost recovery of the
LNG chain.  Each case is tiny and hand-solvable; an independent LP in
scipy/HiGHS (`scripts/gtopt_lng_econ/lp_ref.py`) reproduces the hand
solution and is the oracle for the gtopt runs.

All data are synthetic with realistic magnitudes: LNG 10 USD/MMBtu
delivered = 214 USD/m³ (21.4 MMBtu/m³), CCGT non-fuel VOM 3 USD/MWh and
0.3 m³ LNG/MWh (6.42 MMBtu/MWh), coal 40 USD/MWh, diesel 200 USD/MWh,
VOLL 1 000 USD/MWh, boil-off 0.1 %/day, weekly stages.

## Price formation in one line

A tank-fed plant pays only its VOM in the objective; its marginal cost is
`VOM + HR × ϑ`, with `ϑ` the tank value (balance dual, `energy_dual`,
USD/m³).  The sunk cargo price enters the LMP only through `ϑ`:

* **LNG is the marginal decision** (spot cargo, resale net-back, terminal
  value at the replacement price) → `ϑ` = cargo price and
  `LMP = VOM + HR × price` (67.2 USD/MWh at 10 USD/MMBtu);
* **LNG scarce** → `ϑ` > price, set by the displaced unit (diesel,
  VOLL): scarcity rent;
* **LNG in surplus** → `ϑ` < price, down to 0 (no use left) or to the
  outlet bound under room pressure: the sunk-cost consequence of a
  take-or-pay surplus.  At the horizon end it is an end effect unless a
  terminal value or boundary cuts carry the future use.

| case | cargo price [USD/MMBtu] | tank value [USD/m³] | tank value [USD/MMBtu] | VOM + HR × value [USD/MWh] | LMP [USD/MWh] |
|---|---|---|---|---|---|
| lng_econ_short_diesel (block 2) | 10.00 | 656.67 | 30.69 | 200.00 | 200.00 |
| lng_econ_spot_marginal (block 1) | 10.00 | 214.00 | 10.00 | 67.20 | 67.20 |
| lng_econ_contract_spot (block 2) | 11.00 | 235.40 | 11.00 | 73.62 | 73.62 |
| lng_econ_surplus_noterminal (block 1) | 10.00 | 0.00 | 0.00 | 3.00 | 3.00 |
| lng_econ_surplus_terminal (block 2) | 10.00 | 214.00 | 10.00 | 67.20 | 67.20 |
| lng_econ_voll_late_ship (block 1) | 10.00 | 3 323.33 | 155.30 | 1 000.00 | 1 000.00 |
| lng_econ_two_terminals (block 1) | 11.68 | 250.00 | 11.68 | 83.00 | 83.00 |
| lng_econ_co2_switch (block 1) | 10.00 | 214.00 | 10.00 | 85.70 | 87.50 |
| lng_econ_resale (block 1) | 10.00 | 210.79 | 9.85 | 66.24 | 66.24 |
| lng_econ_gas_uncongested (block 1) | 10.00 | 214.00 | 10.00 | 67.20 | 67.20 |

(`python -m gtopt_lng_econ table`; in `co2_switch` the CCGT is
inframarginal, coal + CO₂ sets the price.)

## Terminal value

The value of the stock left at the horizon end should be its forward /
replacement cost or net-back (or boundary cuts / a decreasing piecewise
value), not the historical cargo price.  `lng_econ_surplus_terminal`
(`efin_cost` 214 USD/m³) has two variants:

| variant | terminal value [USD/m³] | week-2 LMP [USD/MWh] | weeks 1/3 | objective [USD] |
|---|---|---|---|---|
| cargo price 10 USD/MMBtu | 214 | 67.2 (CCGT) | coal, LMP 40 | 6 961 920 |
| `_forward8` 8 USD/MMBtu | 171.2 | 54.36 (CCGT) | coal, LMP 40 | 6 530 496 |
| `_forward5` 5 USD/MMBtu | 107 | 40 (coal) | CCGT 200 MW, LMP 35.1 | 5 389 440 |

The LMP follows the terminal value one to one (× HR); below the
coal-parity value (40 − 3) / 0.3 = 123.33 USD/m³ = 5.76 USD/MMBtu the
merit order flips and the stock is burnt against coal.

## The matrix

| group | case | situation | price setter | tank value [USD/m³] |
|---|---|---|---|---|
| A | `lng_econ_short_diesel` | LNG short, saved for the peak | diesel 200 | 656.67 |
| A | `lng_econ_spot_marginal` | spot cargo marginal | LNG 67.2 | 214 |
| A | `lng_econ_contract_spot` | contract inframarginal, spot marginal, boil-off | LNG 73.1–73.6 | 233.75 / 235.4 |
| A | `lng_econ_surplus_noterminal` | long gas, no terminal value | CCGT VOM 3 | 0 |
| A | `lng_econ_surplus_terminal` | long gas, terminal value 214 | coal 40 / LNG 67.2 | 214 |
| A | `lng_econ_voll_late_ship` | ship late, unserved energy | VOLL 1 000 | 3 323.33 |
| A | `lng_econ_regas_cap` | send-out capacity binding | diesel 200 | 0 (send-out rent 656.67) |
| A | `lng_econ_two_terminals` | two terminals, one market | spot terminal 83 | 266.67 / 250 |
| A | `lng_econ_co2_switch` | CO₂ 50 USD/t: coal → gas switch | coal 87.5 | 214 |
| A | `lng_econ_resale` | destination flexibility, resale net-back | LNG 66.24 | 210.79 |
| A | `lng_econ_hydro_competition` | LNG vs hydro reservoir (water value) | coal 40 | 123.33 (water 133.33) |
| G | `lng_econ_gas_uncongested` | terminal → pipe → CCGT + city | LNG 67.2 | 214 (356.67 USD/km³) |
| G | `lng_econ_gas_congested` | pipe congested, import at the plant | import 80.04 | 214 (428 USD/km³ at plant) |
| G | `lng_econ_gas_city_power` | congested, city vs power | diesel 200 | 1 094.44 USD/km³ at plant |
| R | `lng_econ_room_hard` | room pressure, hard take-or-pay | solar 0 | −10 (= −VOM/HR) |
| R | `lng_econ_room_hard_infeasible` | the plants cannot absorb | infeasible | — |
| R | `lng_econ_room_reroute` | cargo sold at the net-back 197.95 | solar 0 | 0 (cargo rerouted) |
| R | `lng_econ_room_flare` | flare 1.1 | solar 0 | −1.1 |
| R | `lng_econ_room_flare_co2` | flare + CO₂ price on plants | solar 0 | −1.1 |
| R | `lng_econ_room_regas_flare` | regas cap 60 m³/h < the 89.29 m³/h to evacuate; the flare needs the vaporizers | infeasible | — |
| R | `lng_econ_room_hard_bog` | hard + boil-off | solar ≈ 0 (−0.0105) | −10.035 |
| D | `lng_econ_degenerate_{hard,flare,reroute}` | tank full before a late ship | solar 0 | −10 / −1.1 / 0 (sold) |
| H | `lng_econ_hydro_twin` | the same LP as a reservoir | CCGT 2.67 / 3 | −1.1 |
| S | `lng_econ_sddp_{hard,reroute,flare}` | 6 phases, two ships, SDDP | solar / CCGT / coal | ≈ −10 / 120–123 / −1.1 |
| L | `lng_econ_loss_{reroute,flare,hard}` | lossy 2-bus network, VOM 0 | CCGT / coal | 133.33 / −1.1 / infeasible |

Every case directory (`cases/lng_econ_*`) has its README with the data,
the hand solution, the reference table and the files: the monolithic
JSON (e2e input), `_sddp.json` (one phase per stage), variants
(`_bog`, `_ecost`, `_nobog`, `_infeasible`, `_reservoir`, loss settings)
and, for group S, `_stoch_sddp.json` (two equiprobable solar scenes).

## Findings

### Reroute by net-back

gtopt requires `diversion_value` (the net-back) on a reroute terminal
and `diversion_value ≥ diversion_cost`, so a reroute is a sale, never a
disposal cost.  `cells.REROUTE_NETBACK` is set to `cells.NETBACK` =
214 − 16.05 (freight 0.75 USD/MMBtu) = 197.95 USD/m³: every reroute
terminal carries that net-back (`diversion_cost` 0), the pure-cost cell
`lng_econ_room_reroute_dear` (reroute dearer than the burn) is dropped,
and the reroute cells are checked by bounds instead of hand numbers:
LMP ≥ 0 and the release KKT — landed gas (`x < 1`) worth ϑ + room ≥
net-back, a fully sold cargo (`x = 1`) ϑ + room ≤ net-back.  The surplus
cargo is simply sold: no negative tank value, no negative LMP
(`test_reroute_netback_switch`); a cargo that lands into a full tank
loses only the freight (16.05 USD/m³ in `lng_econ_room_reroute`).
`None` restores the former pure-cost cells for the reference LP only;
gtopt rejects them.  `lng_econ_resale` keeps its own contract
(cost 3.21, value 214 USD/m³).

### Signs and bounds (all hold in the reference)

* LMP ≥ `min(0, VOM − HR × outlet bound)`: with a realistic VOM of
  3 USD/MWh no LMP is negative in any mode (flare: 2.67 USD/MWh; the
  net-back reroute has no negative bound at all).  A VOM-0 unit gives
  −0.33 USD/MWh (flare).  Hard mode gives LMP ≥ 0 except the boil-off
  stretch: −VOM × (one block's loss fraction) ≈ −0.01 / −0.02 USD/MWh.
* room dual ≤ 0, equal to −(outlet cost) or −VOM/HR in hard mode;
  tank value ≥ −outlet bound.
* objective terms ≥ 0, except the resale net-back (legitimate revenue)
  of `diversion_value`.
* KKT of every tank-fed unit: running ⇒ `LMP ≥ VOM + HR·ϑ`, below its
  cap ⇒ `LMP ≤ VOM + HR·ϑ` (send-out rent added when binding).
* gas network: `price(node) = ϑ / regas_factor` where the terminal
  injects; equal prices on an uncongested pipe; the city pays the same
  node price as the power plant.

### Cost recovery of the LNG chain

`checks.chain_recovery`: power revenue Σ LMP·P·Δ + gas sales into the
network + resale net-back (released share × cargo × (diversion_value −
diversion_cost)) − VOM (+ CO₂) − flare O&M − cargo (contract + spot) =
rent.  `python -m gtopt_lng_econ recovery`:

| case | terminal | cargo bought [m³] | cargo cost [USD] | rent [USD] | rent [USD/m³] |
|---|---|---|---|---|---|
| lng_econ_short_diesel | gnl | 8 000 | 1 712 000.00 | 3 541 333.33 | 442.67 |
| lng_econ_spot_marginal | gnl | 45 360 | 9 707 040.00 | 0.00 | 0.00 |
| lng_econ_contract_spot | gnl | 45 394 | 10 257 785.26 | 395 044.00 | 8.70 |
| lng_econ_voll_late_ship | gnl | 30 000 | 6 420 000.00 | 12 566 750.00 | 418.89 |
| lng_econ_two_terminals | gnl2 | 32 416 | 8 104 000.00 | 0.00 | 0.00 |
| lng_econ_co2_switch | gnl | 60 480 | 12 942 720.00 | 362 880.00 | 6.00 |
| lng_econ_resale | gnl | 90 000 | 19 260 000.00 | -288 900.00 | -3.21 |
| lng_econ_hydro_competition | gnl | 8 000 | 1 712 000.00 | -725 333.33 | -90.67 |
| lng_econ_gas_uncongested | gnl | 70 560 | 15 099 840.00 | 0.00 | 0.00 |
| lng_econ_gas_congested | gnl | 50 400 | 10 785 600.00 | 0.00 | 0.00 |
| lng_econ_gas_city_power | gnl | 50 400 | 10 785 600.00 | 0.00 | 0.00 |
| lng_econ_room_hard | gnl | 25 000 | 5 350 000.00 | -5 500 000.00 | -220.00 |
| lng_econ_room_reroute | gnl | 25 000 | 5 350 000.00 | -401 250.00 | -16.05 |
| lng_econ_room_flare | gnl | 25 000 | 5 350 000.00 | -5 366 500.00 | -214.66 |
| lng_econ_room_flare_co2 | gnl | 25 000 | 5 350 000.00 | -5 366 500.00 | -214.66 |
| lng_econ_room_hard_bog | gnl | 25 000 | 5 350 000.00 | -5 498 423.16 | -219.94 |
| lng_econ_degenerate_hard | gnl | 25 000 | 5 350 000.00 | -5 550 000.00 | -222.00 |
| lng_econ_degenerate_flare | gnl | 25 000 | 5 350 000.00 | -5 372 000.00 | -214.88 |
| lng_econ_degenerate_reroute | gnl | 25 000 | 5 350 000.00 | -401 250.00 | -16.05 |
| lng_econ_sddp_hard | gnl | 50 000 | 10 700 000.00 | -11 143 009.75 | -222.86 |
| lng_econ_sddp_reroute | gnl | 50 000 | 10 700 000.00 | 3 365 183.75 | 67.30 |
| lng_econ_sddp_flare | gnl | 50 000 | 10 700 000.00 | -10 748 540.20 | -214.97 |
| lng_econ_loss_reroute | gnl | 25 000 | 5 350 000.00 | 4 265 416.67 | 170.62 |
| lng_econ_loss_flare | gnl | 25 000 | 5 350 000.00 | -5 372 000.00 | -214.88 |
| mean of group A price formation (8 regimes) | | | | | 97.80 |
| mean of group G gas network (3 regimes) | | | | | 0.00 |
| mean of group R room pressure (5 regimes) | | | | | -177.06 |
| mean of group D degeneracy (3 regimes) | | | | | -150.98 |
| mean of group S SDDP multi-stage (3 regimes) | | | | | -123.51 |
| mean of group L lossy network (2 regimes) | | | | | -22.13 |
| **mean over 24 regimes** | | | | | -40.44 |

Reading: the marginal cargo (spot, network sales at the import parity)
makes zero profit; scarcity gives large rents (short gas, late ship);
the resale contract loses exactly its diversion cost (3.21 USD/m³ ×
90 000 m³ = 288 900 USD); a take-or-pay cargo that lands into a full
tank loses almost its whole price (−214 to −223 USD/m³: the gas is
worth ≤ 0 there).  The equal-weight means only say that a contract
sized for scarcity recovers its cost on average when the surplus
regimes are rare: the cost recovery of a sunk contract is an
expected-value statement across regimes, never a per-case one.

### No surplus, no outlet cost in the prices

In the twelve no-surplus cases (groups A and G) the flare is
irrelevant: solved as `hard` and `flare` they give the same objective
and LMPs, every room dual is 0, no tank value is negative and no LMP
carries the `VOM − HR × 1.1` signature (`checks.no_surplus_violations`,
monolithic and SDDP in the gtopt tests).  A net-back `reroute` is a
sale option rather than a surplus outlet: it can only lower the cost
(a cargo worth less than the net-back is sold, e.g. the late ship of
`lng_econ_voll_late_ship`), never creates a negative price.

### Renewables displaced only by a hard contract

LNG never displaces free solar without room pressure (cases A4, D after
the ship).  Under room pressure only `hard` burns gas against solar;
`reroute` (the cargo is sold) and `flare` (1.1 USD/m³) are cheaper than
burning against free energy (VOM/HR = 10 USD/m³).  This is the reverse of the hydro order (a turbine
has no VOM, the spill costs): **"use first" holds only when the gas
displaces priced generation**.

### Degeneracy (the hydro spill analogue)

`python -m gtopt_lng_econ degeneracy` probes the tank trajectory with a
±1e-4 USD/m³ holding cost:

* `hard` and `flare` with value 0 after a late ship are **timing
  degenerate** (15 120 and 20 000 m³ of trajectory spread at equal
  cost): the forced outlet costs the same in any week before the ship.
  The flare O&M (1.1 USD/m³) does **not** break it — it orders flare
  against burn, not flare-now against flare-later — just as the hydro
  `drain_cost` orders spill against turbine.
* `reroute` is not degenerate (the sale is a decision on the ship).
* boil-off: a free BOG broke the tie towards the **latest** week (a
  free sink: holding gas longer boils more off); a positive `ecost`
  breaks it towards the earliest.
* the hydro twin (`lng_econ_hydro_twin` vs `_reservoir`) has the same
  degeneracy (9 920 m³), confirming the analogy.

**Boil-off handling cost (implemented).**  The BOG is now charged
`boil_off_handling_cost`, default the flare O&M (1.1 USD/m³ of LNG):
`c_BOG · λ/8760 · Δ · e_{b−1}`, 4.6e-5 USD/m³ per hour at 0.1 %/day.
The probe shows what a priced BOG does and does not do:

| case | free BOG | BOG at 1.1 USD/m³ | BOG at 5 USD/m³ |
|---|---|---|---|
| `degenerate_hard_bog` (burn 10 USD/m³) | unique, latest | unique, latest (+886 USD) | unique, latest |
| `degenerate_flare_bog` (flare 1.1 USD/m³) | unique, latest | **degenerate** (BOG = flare) | unique, **earliest** (flared in week 1) |
| `room_hard_bog`, `sddp_hard` | — | same trajectory, objective + BOG volume × 1.1 | — |

The boil-off is an outlet whose cost competes with the surplus outlet:
it moves the gas early only when its handling cost exceeds the outlet
cost (1.1 for the flare, VOM/HR = 10 USD/m³ for a burn against free
energy).  At the default it removes the free sink (the objective now
pays every m³ lost) but not the timing degeneracy; a 1e-6 … 1e-4
USD/m³ per block `ecost` (3·10⁻⁷ USD/MWh) still fixes that.  A
physically sharper model: real BOG comes from the heat leak through
the tank wall, nearly independent of the fill level (% of the
**capacity** per day); a level-independent BOG removes the incentive
entirely (follow-up).

### Dual intervals: what "the right price" means at a kink

At a primal-degenerate optimum (a unit at its cap or a tank empty
exactly when the load is met) the dual is not unique.  The reference
computes, per LMP and tank value, the one-sided derivatives of the
optimal cost in the row's right-hand side (±0.1 MW, ±1 m³;
`lp_ref.dual_intervals`).  For an LP they are exactly the `[min, max]`
of that dual over the optimal dual face, so the gtopt tests check
**membership** in the interval, not equality with one vertex:

* monolithic: the full-horizon interval;
* SDDP (one phase per stage): the *phase-local* interval, rows of
  stage `s` with the incoming volume (gtopt's `energy_sol` at the end of
  `s − 1`) fixed and the future free.  A converged phase LP has a tight,
  valid cut; for a lower approximation tight at the trial state its
  subdifferential is a subset of the exact one, so its duals must lie
  there.  Departures from the monolithic interval are emitted as
  warnings.

Measured with the t23 binary (HiGHS):

| cell | price | gtopt | monolithic interval | phase-local |
|---|---|---|---|---|
| `voll_late_ship` (mono) | value wk 2 [USD/m³] | 3 346.76 | [3 323.33, 3 346.76] | — |
| `short_diesel` (SDDP) | value wk 3 [USD/m³] | 123.33 | [123.33, 656.67] | same |
| `two_terminals` (SDDP) | LMP wk 2 [USD/MWh] | 200 | [83, 83.56] | [83, 200] |
| `two_terminals` (SDDP) | value gnl1 wk 2 [USD/m³] | 656.67 | [266.67, 268.55] | [266.67, ∞) |
| `sddp_hard` (SDDP) | LMP wk 4 [USD/MWh] | −0 | {−0.0211} | (−∞, 0] |
| `sddp_hard` (SDDP) | value wk 4 [USD/m³] | −10 | {−10.07} | (−∞, −10] |

In `voll_late_ship` the tank is empty in week 2: one more m³ there is burned
at VOLL (3 323.33 USD/m³), one m³ less must come from week 1, worth 3 323.33 /
k with the weekly BOG retention k = 0.993. In `two_terminals` and `sddp_hard`
SDDP reports a price that is optimal for the phase LP but not a full-horizon
marginal cost: in week 2 `gnl1` is empty and `ccgt2` at 400 MW, so with the
incoming tank fixed the next MWh is diesel (200 USD/MWh), while the monolithic
solve answers by moving `gnl1` gas from week 1 (3 + 80 / k = 83.56 USD/MWh).
SDDP prices are conditional on the incoming state; at a state on its bound
they can leave the monolithic interval. The BOG handling cost of the v2
surplus series removes the `sddp_hard` stretch (the BOG is no longer a free
sink); the `two_terminals` departure is structural.

### Negative LMPs and line losses

With losses, a negative LMP makes extra loss profitable when
`|LMP| > loss_thermal_cost`.  The LNG floor is `HR × outlet − VOM`:

| mode | unit | LMP floor [USD/MWh] | phantom loss possible at ε = 0.1 | at ε = 1 |
|---|---|---|---|---|
| reroute (net-back ≥ cost) | any | ≥ 0 | no | no |
| flare 1.1 | CCGT HR 0.3, VOM 0 | −0.33 | yes | no |
| flare 1.1 | OCGT HR 0.45, VOM 0 | −0.495 | yes | no |
| any | VOM ≥ HR × outlet | ≥ 0 | no | no |

(The former pure-cost reroute at 3.21 USD/m³ gave −0.963 for a CCGT and
−1.44 USD/MWh for an OCGT, a phantom-loss risk even at ε = 1; the
net-back contract removes it.)

The ε field name lives in one place, `cells.LOSS_THERMAL_COST_FIELD`
(`loss_thermal_cost` today), for the coming rename.

Rule: no phantom loss iff `loss_thermal_cost ≥ max(HR × outlet − VOM, 0)`
over the tank-fed units.  `hard` has no outlet: an unabsorbable cargo
must stay infeasible; a lossy run that solves it is burning the surplus
in phantom losses (`lng_econ_loss_hard`).  The `lng_econ_loss_*`
variants run the default (adaptive) and the study profile
(`tangent_signed_flow` + `centered`) at ε 1 and 0.1 USD/MWh; the gtopt
tests assert loss ≤ physical `R f² / V²` (PWL slack) at ε 1.
The scipy reference is lossless, so the SDDP runs of the lossy cells are
checked against the gtopt monolithic objective: with the t23 binary
both give 5 357 759.04 USD (`loss_flare`; reference without losses
5 355 368 USD), SDDP converged in 6 iterations with gap 0.

### Flare: gas side, emissions

The flare is a column of the terminal's gas node (gtopt input in km³ of
gas: the writer converts the cells' m³ LNG with ρ = 0.6 km³/m³ and
adds a `<terminal>_gas` node when the case has no gas network), so the
LNG it burns is vaporized first and shares the send-out capacity with
the plants — `lng_econ_room_regas_flare` is infeasible for that reason.
The cells write `flare_capacity` explicitly (1 000 m³ LNG/h =
600 km³/h): gtopt's default, 20 m³ LNG/h, is the boil-off / upset scale
of a real terminal flare.

In the cost objective the flare's CO₂ is reported only.  With a CO₂
price on the plants (`lng_econ_room_flare_co2`), burning the surplus
pays 0.37 t/MWh × 50 USD/t = 61.7 USD/m³ while flaring
(≈ 1.47 tCO₂e/m³) pays nothing: the asymmetry tilts the room outlet
towards the flare.  It does not change the dispatch when the burn
displaces free energy (the flare already wins), but it would when it
displaces coal.  Under `objective_mode = emissions` the flare and the
regasification (vaporizer fuel, terminal fugitive methane) are counted
in tCO₂-eq ([gas.md](../elements/gas.md#lng-terminal-lng_terminal_array)).

### Marginal price and marginal emissions (LMEF)

Every cell reports, per bus and block, the CMg (LMP, USD/MWh), the
marginal unit and the marginal emissions LMEF (tCO₂e/MWh), and per stage
the emission value λ of one more m³ of LNG in the tank (tCO₂e/m³_LNG);
`python -m gtopt_lng_econ marginal` prints the table below and each
README has the per-block table.  Two independent computations:

* **reference** (`gtopt_lng_econ.marginal.finite_difference`): the
  accounted emissions of the scipy cost dispatch (emissions not priced)
  with +1 MWh of load at the bus, or +1 m³ in the tank at the stage's
  first block, minus the base; the perturbed LP takes the optimum
  nearest the base one (`min Σ|x − x_base|` on the optimal face), so a
  degenerate cell does not jump across its face.  Factors are gtopt's:
  plant combustion `combustion_co2_factor` 1.268 tCO₂/m³ × HR
  (α = 0 in the cells), every m³ vaporized (plants, send-out, flare)
  the regas rate 0.00222 tCO₂e/m³ (terminal fugitive methane
  0.018 % × GWP100 29.8), every m³ flared 1.47134 tCO₂e/m³ (98 %
  destruction; 91 %, Plant et al. 2022: 2.26423), coal 0.95 and
  diesel 0.75 tCO₂/MWh; a rerouted cargo 0 at the national boundary,
  1.268 tCO₂/m³ burnt abroad at the global one.
* **dual rule** (`gtopt_marginal_units`, what the tool computes from a
  gtopt output): the marginal unit is the interior unit whose SRMC is
  the LMP (an exogenous-cost unit before an energy-limited one, whose
  SRMC is derived from the price); at a kink (solar exactly meets the
  load, LMP 0 USD/MWh) the cheapest unit with headroom (`ccgt (up)`).
  A tank-fed unit takes the consequential rate
  `e_own + hr/(1−α)·(e_regas − λ)`, λ from the outlet the tank value
  matches (`--lng-reroute-boundary`, `--lng-regas-*` defaults read
  from the planning: `regas_fuel_share`, `regas_*_factor`).
  `python -m gtopt_lng_econ marginal --cell <name> --outdir <gtopt
  output>` compares it with the reference.

Both agree within 1e-3 tCO₂e/MWh on every block where the dual rule is
defined.  It is undefined (—) where the tank value matches no single
outlet: a value shifted by the boil-off holding cost
(`lng_econ_sddp_hard` weeks 1 and 4, `lng_econ_sddp_reroute` weeks
1–4, `lng_econ_contract_spot` week 1), or chained through a second
tank (`lng_econ_two_terminals`).  `lng_econ_sddp_flare` is the tie of
the boil-off and the flare at 1.1 USD/m³: the reference moves the
extra gas between the two outlets (one accounted at 0, the other at
1.47 tCO₂e/m³), −0.0579 … −0.0672 against the dual rule's −0.0610
tCO₂e/MWh.

The anchors at HR 0.3 m³/MWh (the regas fugitive adds
0.3 × 0.00222 = 0.0007 tCO₂e/MWh to every tank-fed MWh):

| situation | cell | LMEF [tCO₂e/MWh] |
|---|---|---|
| spot purchase marginal | `lng_econ_spot_marginal` | +0.3811 (0.3804 + 0.0007) |
| coal marginal | `lng_econ_surplus_terminal` w1 | +0.95 |
| hard surplus, curtailed solar | `lng_econ_room_hard` w1 | 0 |
| flare surplus, 98 % | `lng_econ_room_flare` w1 | −0.0610 |
| flare surplus, 91 % | `lng_econ_room_flare` w1 | −0.2989 |
| reroute, national / global | `lng_econ_resale` | +0.3811 / +0.0007 |
| ship case (late cargo) | `lng_econ_short_diesel` | +0.75 … +0.95 |

The flare cells show the emissions reading of a negative LMEF: the
extra MWh burns gas that would otherwise be flared, and a flared m³
emits more CO₂e (1.47 tCO₂e/m³) than the same m³ burnt in the CCGT
(1.27 tCO₂/m³), so more load lowers the system emissions.  The
reroute cells read differently by boundary: nationally the rerouted
cargo leaves the inventory (λ = 0, LMEF = the plant's own rate),
globally it is burnt abroad (λ = 1.268, LMEF ≈ 0).  In
`lng_econ_room_reroute` the room-bound cargo is rerouted whole and the
extra MWh draws on the stock, so both boundaries give +0.3811.

| case | CMg [USD/MWh] | LMEF [tCO2e/MWh] | λ [tCO2e/m³_LNG] per stage |
|---|---|---|---|
| lng_econ_short_diesel | 40.00 / 200.00 / 40.00 | +0.9500 / +0.7500 / +0.9500 | gnl: -1.2298 / -1.2298 / -1.8964 |
| lng_econ_spot_marginal | 67.20 | +0.3811 | gnl: +0.0000 |
| lng_econ_contract_spot | 73.12 / 73.62 / 73.62 | +0.3811 | gnl: +0.0000 |
| lng_econ_surplus_noterminal | 3.00 | +0.3811 | gnl: +0.0000 |
| lng_econ_surplus_terminal | 40.00 / 67.20 / 40.00 | +0.9500 / +0.3811 / +0.9500 | gnl: +0.0000 |
| lng_econ_voll_late_ship | 1000.00 / 1000.00 / 40.00 | +0.0000 / +0.0000 / +0.9500 | gnl: +1.2702 / +1.2702 / +0.0000 |
| lng_econ_regas_cap | 200.00 | +0.7500 | gnl: +0.0000 |
| lng_econ_two_terminals | 83.00 | +0.4065 / +0.4067 | gnl1: -0.0847; gnl2: +0.0000 |
| lng_econ_co2_switch | 87.50 | +0.9500 | gnl: +0.0000 |
| lng_econ_resale | 66.24 | +0.3811 (global +0.0007) | gnl: +0.0000 |
| lng_econ_hydro_competition | 40.00 | +0.9500 | gnl: -1.8964 |
| lng_econ_gas_uncongested | 67.20 | +0.3810 | gnl: +0.0000 |
| lng_econ_gas_congested | 80.04 | +0.3803 | gnl: +0.0000 |
| lng_econ_gas_city_power | 200.00 | +0.7500 | gnl: +0.0000 |
| lng_econ_room_hard | 0.00 | +0.0000 / +0.3811 / +0.3811 | gnl: +1.2702 |
| lng_econ_room_hard_infeasible | infeasible | | |
| lng_econ_room_reroute | 0.00 | +0.3811 (global +0.3811) | gnl: +0.0000 |
| lng_econ_room_flare | 0.00 | -0.0610 / +0.3811 / +0.3811 (91 %: -0.2989 / +0.3811 / +0.3811) | gnl: +1.4736 |
| lng_econ_room_flare_co2 | 0.00 | -0.0610 / +0.3811 / +0.3811 (91 %: -0.2989 / +0.3811 / +0.3811) | gnl: +1.4736 |
| lng_econ_room_regas_flare | infeasible | | |
| lng_econ_room_hard_bog | 0.00 / -0.01 / 0.00 / 0.00 | +0.0000 / -0.0013 / +0.3811 / +0.3811 | gnl: +1.2702 / +0.0000 / +0.0000 |
| lng_econ_degenerate_hard | 0.00 | +0.0000 / +0.0000 / +0.0000 / +0.3811 | gnl: +1.2702 |
| lng_econ_degenerate_flare | 0.00 | -0.0610 / -0.0610 / -0.0610 / +0.3811 (91 %: -0.2989 / -0.2989 / -0.2989 / +0.3811) | gnl: +1.4736 |
| lng_econ_degenerate_reroute | 0.00 | +0.3811 (global +0.3811) | gnl: +0.0000 |
| lng_econ_hydro_twin | 2.67 / 2.67 / 3.00 | -0.0610 / -0.0610 / +0.3811 (91 %: -0.2989 / -0.2989 / +0.3811) | gnl: +1.4736 / +1.4736 / +0.0000 |
| lng_econ_sddp_hard | 0.02 / 0.00 / 0.00 / -0.02 / 3.00 / 3.00 | +0.0027 / +0.0000 / +0.0000 / -0.0027 / +0.3811 / +0.3811 | gnl: +1.2613 / +1.2702 / +1.2702 / +1.2792 / +0.0000 / +0.0000 |
| lng_econ_sddp_reroute | 38.97 / 39.22 / 39.48 / 39.74 / 40.00 / 40.00 | +0.9342 / +0.9381 / +0.9421 / +0.9460 / +0.9500 / +0.9500 (global +0.9342 / +0.9381 / +0.9421 / +0.9460 / +0.9500 / +0.9500) | gnl: -1.8439 / -1.8569 / -1.8700 / -1.8832 / -1.8964 / -1.8964 |
| lng_econ_sddp_flare | 2.67 / 2.67 / 2.67 / 2.67 / 3.00 / 3.00 | -0.0579 / -0.0610 / -0.0641 / -0.0673 / +0.3811 / +0.3811 (91 %: -0.2941 / -0.2989 / -0.3037 / -0.3085 / +0.3811 / +0.3811) | gnl: +1.4736 / +1.4736 / +1.4736 / +1.4736 / +0.0000 / +0.0000 |
| lng_econ_loss_reroute | 40.00 | +0.9500 (global +0.9500) | gnl: -1.8964 |
| lng_econ_loss_flare | -0.33 / 0.00 / 0.00 | -0.0610 / +0.3811 / +0.3811 (91 %: -0.2989 / +0.3811 / +0.3811) | gnl: +1.4736 / +0.0000 / +0.0000 |
| lng_econ_loss_hard | infeasible | | |


## Running

```bash
cd scripts
python -m gtopt_lng_econ list           # cells, reference status
python -m gtopt_lng_econ write ../cases # regenerate cases/lng_econ_*
python -m pytest gtopt_lng_econ -q      # reference + plausibility
ulimit -c unlimited
GTOPT_BIN=<build>/standalone/gtopt python -m pytest gtopt_lng_econ -m integration
python -m gtopt_lng_econ goldens ../cases   # e2e goldens (HiGHS)
python -m gtopt_lng_econ cmake              # add_e2e_case lines
python -m gtopt_lng_econ marginal           # case | CMg | LMEF | λ
python -m gtopt_lng_econ marginal --cell lng_econ_room_flare --outdir output
```

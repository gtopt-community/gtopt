# OSeMOSYS → gtopt mapping

This note maps every element of the OSeMOSYS model
([OSeMOSYS_GNU_MathProg](https://github.com/OSeMOSYS/OSeMOSYS_GNU_MathProg),
`src/osemosys.txt`, Apache-2.0) to a gtopt construct, says which ones
gtopt did not have (GAP), and shows how they were filled.  The first
literature case is the UTOPIA test model
([`cases/osemosys_utopia`](../../cases/osemosys_utopia/README.md)).
`scripts/osemosys2gtopt` implements the mapping
([user guide](../scripts/osemosys2gtopt.md)).

Every value below has its unit: PJ (energy), PJ/yr (activity rate),
GW (capacity), M$ (money; UTOPIA's CapitalCost is $/kW = M$/GW).

## 1. Summary

| OSeMOSYS | gtopt | Status |
|----------|-------|--------|
| `YEAR` | one stage per year | exists |
| `TIMESLICE`, `YearSplit` | one block per slice, `duration = YearSplit × 8760 h` | exists |
| `FUEL` | `CommodityNode` (generic commodity, `Carrier::Commodity`); the electric fuel → `Bus` | GAP → filled (new carrier + node) |
| `TECHNOLOGY`, `MODE_OF_OPERATION` | `CarrierProcess` with input / output flows per mode | GAP → filled (new element) |
| `InputActivityRatio`, `OutputActivityRatio` | `ProcessFlow.ratio` per mode | GAP → filled |
| `CapacityToActivityUnit` | `CarrierProcess.capacity_to_activity` | GAP → filled |
| `CapacityFactor` | `CarrierProcess.capacity_factor` (per stage × block) | GAP → filled |
| `AvailabilityFactor` (annual) | not mapped (UTOPIA: all 1) | GAP, open |
| `ResidualCapacity` | `capacity` per stage (the `C_t − C_{t−1}` term of the capacity recursion) | exists |
| `OperationalLife`, vintages | `CarrierProcess.lifetime`: each build retires after L years | GAP → filled |
| `CapitalCost` (+ salvage) | `annual_capcost` = annuity-due, mid-year stage discount | convention, exact (§3) |
| `FixedCost` | `annual_fixed_cost` on the whole installed capacity | GAP → filled |
| `VariableCost` | `vcost` per unit of activity (one value for all modes) | GAP → filled |
| `DiscountRate` (mid-year / start-of-year) | stage `discount_factor = (1+r)^−(k+½)`, `annual_discount_rate = 0` | exists |
| `SpecifiedAnnualDemand` + profile | `CommodityDemand` with `lmin = lmax = rate` | GAP → filled (generic demand) |
| `AccumulatedAnnualDemand` | `CommodityDemand.min_energy` per stage | GAP → filled |
| Energy balance `≥` (free disposal) | equality balances + one zero-cost `<fuel>_dump` process per fuel | converter option `--no-free-disposal` |
| `TotalAnnualMax/MinCapacity` | `capmax` / `capmin` | `capmin` GAP → filled |
| `TotalAnnualMaxCapacityInvestment` | `expmod` (× `expcap`) | exists |
| `CapacityOfOneTechnologyUnit` | `expcap` + `integer_expmod` | exists |
| `ReserveMargin`, tags | one `UserConstraint` per group of years on `carrier_process('X').capainst` / `.activity` | exists (PAMPL) |
| Storage (`TechnologyTo/FromStorage`, levels) | `CommodityStorage` on a `CommodityNode`; the technology's modes flow to / from that node | GAP → filled |
| `EmissionActivityRatio` | post-processed (`osemosys2gtopt compare`) | GAP, open |
| `EmissionsPenalty`, emission limits | not mapped (UTOPIA: none) | GAP, open |
| Annual / period activity limits, RE targets, trade | not mapped (UTOPIA: none) | GAP, open |

The converter refuses an input it cannot map (`NotImplementedError`
naming the parameter); `--allow-unsupported` turns that into a warning.

## 2. Time and units

* **Years → stages.**  Stage `k` (`k = y − y₀`) is one year; its blocks
  are the time slices with `duration = YearSplit[l, y] × 8760 h`.
  UTOPIA's slices add up to 1.0000 of the year, so every stage is
  8760 h long and gtopt's per-hour annuity (`annual_capcost / 8760`,
  `source/capacity_object_lp.cpp`) charges exactly one year per stage.
* **Activity as power.**  gtopt's power unit is the OSeMOSYS activity
  rate (PJ/yr).  A block's energy is `rate × hours`, so 1 PJ = 8760
  energy units: the converter writes `vcost = VariableCost / 8760`
  [M$ per PJ/yr·h], `min_energy = AccumulatedAnnualDemand × 8760`,
  storage levels `× 8760`.
* **Capacity** stays in the OSeMOSYS unit (GW): the capacity row is
  `Σ_m activity_m ≤ CapacityFactor × CapacityToActivityUnit × capainst`
  (`source/carrier_process_lp.cpp`, CarrierProcessLP::add_to_lp), as
  OSeMOSYS CAa4.

## 3. Costs and discounting

OSeMOSYS (`src/osemosys.txt`):

* `DiscountFactor = (1+r)^k` for capital (start of year), and
  `DiscountFactorMid = (1+r)^(k+½)` for fixed and variable cost.
* `CapitalInvestment = CapitalCost × CRF × PvAnnuity × NewCapacity`;
  `CRF × PvAnnuity = 1` unless `DiscountRateIdv ≠ DiscountRate`
  (the converter applies the product when they differ).
* Salvage (SV1, `DepreciationMethod = 1`, `r > 0`), for a build whose
  life ends after the horizon (`k + L > n`):
  `SV = C (1 − ((1+r)^(n−k) − 1) / ((1+r)^L − 1))`, discounted with
  `(1+r)^n`.  SV2 (straight line) applies with `r = 0` or
  `DepreciationMethod = 2`.

gtopt charges a build with its stage's annuity in every stage it is in
service.  With the stage `discount_factor` set to `(1+r)^−(k+½)` and

```text
annual_capcost = C · r(1+r)^(L−1) / ((1+r)^L − 1) · (1+r)^½
```

the annuity is an annuity-due (start of each service year), and

```text
Σ_{j=k}^{min(n,k+L)−1} annual_capcost · (1+r)^−(j+½)
    = C (1+r)^−k − SV (1+r)^−n          (sinking fund, r > 0)
```

holds exactly for every build year `k` and life `L` (proof: the sum is
a geometric series; `scripts/osemosys2gtopt/tests/test_costs.py`
checks it to 1e-12 for r ∈ {0, 3, 5, 10 %} and L ∈ {1 … 100} years).
With `r = 0` the straight-line salvage gives `annual_capcost = C / L`.
`DepreciationMethod = 2` with `r > 0` has no annuity equivalent and is
refused.  No salvage element is needed, but the annuity must stop
when the build retires: hence `lifetime` (§4).

Fixed cost: OSeMOSYS charges `FixedCost × TotalCapacityAnnual`, the
residual capacity included; `CarrierProcess.annual_fixed_cost` adds
`annual_fixed_cost × stage_ecost / 8760` to the `capainst` column
(an objective constant for a fixed, non-expandable capacity).

## 4. Vintages: `lifetime`

gtopt's capacity recursion
(`source/capacity_object_lp.cpp`, CapacityObjectBase::add_to_lp) is

```text
capainst_t = (1 − ξ) capainst_{t−1} + expcap · expmod_t + (C_t − C_{t−1})
capacost_t = capacost_{t−1} + expcap · hour_capcost_t · expmod_t
```

so a build never left the system.  In UTOPIA only TXD (L = 15 years)
and RL1 (L = 10 years) retire inside 1990–2010, but their upstream
`NewCapacity` totals (17.79 GW and 34.30 GW) differ from the 2010
`AccumulatedNewCapacity` (11.69 GW and 18.90 GW) exactly by the
retired vintages.

Filled with an opt-in `lifetime`.  The opt-in is explicit: an element
whose data struct declares `static constexpr bool has_build_lifetime =
true` (the `HasBuildLifetime` concept of
`include/gtopt/build_lifetime.hpp`; today only `CarrierProcess`), so a
field that merely happens to be called `lifetime` does not turn
retirement on.  In the stage where a build of stage `s` reaches its
life (`τ_t − τ_s ≥ L·8760 h > τ_{t−1} − τ_s`), both rows get the
build's `expmod_s` column back with the opposite sign,
`capainst −= expcap · expmod_s` and
`capacost −= expcap · hour_capcost_s · expmod_s` (the build's own
annuity, stored per build stage).  Elements without `lifetime` build
bit-identical LPs.

* **Calendar.**  Age is `Δτ / 8760 h`, the calendar of the stage
  discount factor and of the annuity.  Annual stages of 8760, 8766
  (Julian) or 8784 h (leap) retire a build after exactly `L` stages; a
  shorter calendar year (52 weeks = 8736 h) retires it one stage later.
  A fractional life retires at the next stage start (`L = 1.5` on
  annual stages: in service two years).  The test carries a relative
  tolerance of `1e-9 · L · 8760 h`, so a `τ` summed from many
  fractional block durations does not move the boundary.
* **Validation** (`validate_planning`): `lifetime` must be > 0 (unset or
  `+inf` = never retires; NaN, 0 and negative values are errors, also
  when set from C++: `CarrierProcessLP` refuses to build them); a build
  and its retirement must fall in the same phase (an error naming both
  stages and phases; SDDP across phases would need the build as a
  state variable: extension path); `lifetime` with `annual_derating`
  is an error, because the retirement removes the whole build, not the
  derated one.

## 5. Elements

* **`Carrier::Commodity`** (`include/gtopt/carrier.hpp`) and
  **`CommodityNode`** (`CarrierNodeLP<CommodityNode>`): one generic
  carrier for any fuel or service, rather than one enum per fuel; a
  node's `type` is a tag only.  `include/gtopt/carrier_node_visit.hpp`
  resolves a (carrier, node) pair to the node's balance rows for every
  carrier (used by CarrierConverter and CarrierProcess).
* **`CommodityStorage`**: `CarrierStorageLP` on a commodity node (state
  carried across stages, no daily cycle).
* **`CommodityDemand`**: the HydrogenDemand LP made a template
  (`CarrierDemandLP<Demand, NodeLP, &Demand::node>`,
  `source/carrier_demand_lp.cpp`); `HydrogenDemandLP` is now an
  instance of it, with the same LP.
* **`CarrierProcess`** (`include/gtopt/carrier_process.hpp`): flows
  `{node_carrier, node, ratio, mode}` (the key is `node_carrier`
  because the PyPSA dialect rewrites a `carrier` key to `fuel`), up to
  8 modes sharing one capacity, `vcost`, `capacity_factor`,
  `capacity_to_activity`, `annual_fixed_cost`, `capmin`, `lifetime` and
  the usual expansion fields.

## 6. UTOPIA technologies

| Technology | Mapping |
|------------|---------|
| `IMPDSL1`, `IMPGSL1`, `IMPHCO1`, `IMPOIL1`, `IMPURN1` | process with one output and a variable cost; no capacity (capital and fixed cost 0: the OSeMOSYS capacity is degenerate) |
| `RIV` | process → HYD, no capacity |
| `E01`, `E21`, `E31`, `E70` | fuel → ELC (bus), CTAU 31.536 PJ/GW-yr, residual capacity, capital, fixed cost, life |
| `E51` | two modes on one capacity: mode 1 DAM → ELC (TechnologyFromStorage), mode 2 ELC 1.3889 → DAM (TechnologyToStorage) |
| `SRE` | OIL → DSL 0.7 + GSL 0.3 (two outputs), `capmin` 0.1 GW to 1999 |
| `RHE`, `RHO`, `RL1`, `TXD`, `TXE`, `TXG` | fuel / ELC → service node, `capmax` where given |
| `RHu`, `RLu`, `TXu` | unserved-service technologies: process → service, vcost 99999 M\$/PJ in the data, capped at 28 804 M\$/PJ (below) |
| `DAM` | CommodityNode + CommodityStorage, `eini = emax = 999 PJ` |

`ReserveMargin` (1.18) is converted, but it does not bind in UTOPIA: a
glpsol run with `ReserveMargin = 0` gives the same objective,
2.944686269e+04 M$.

**Per-block reserve margin.**  OSeMOSYS RM3 holds per time slice and
year; the converter writes one row per block of each year
(`… for(stage in a..b)`): the `capainst` term is per stage, the
`activity` term per block, so the row repeats in every block of the
stage, as RM3 does.  Its coefficients (31.536 on capacity, 1.18 ×
ratio on activity) are well scaled.  A user who changes it to a
stage-scope row must sum the activity over the blocks
(`sum{b in stage}`, [user constraints](../user-constraints.md)) or the
margin is mis-stated.

**Unmet-service penalty.**  `RHu`, `RLu` and `TXu` carry a
VariableCost of 99999 M\$/PJ in the data: a Big-M about 350 times the
costliest real technology (TXE, 288 M\$/PJ of variable, annualised
capital and fixed cost), which stretches the objective coefficients to
~1e11.  The converter caps every VariableCost at or above 1e4
(`PENALTY_THRESHOLD`) at 100 × the largest real marginal cost
(`--unmet-cost-factor`, default 100: 28 804 M\$/PJ in UTOPIA).  The
penalty still dominates every supply chain of the model, the unmet
activities stay 0 and the objective stays 29446.86269 M\$;
`--no-unmet-cost-cap` keeps the data value.

**`scale_objective = 1`.**  The case keeps gtopt's objective scale at 1
(not the default 1000): UTOPIA costs are M$ (objective ~3e4) and many
VariableCosts are 1e-5 M$/PJ, ~1e-9 per PJ/yr·h, already near the
solvers' optimality tolerance; dividing them by 1000 would push them
below it.  `scale_objective` helps only large costs.

## 7. Duals

**Free disposal.**  OSeMOSYS balances are `≥` (production ≥ demand +
use).  The converter keeps that with equality balances and one
zero-cost `<fuel>_dump` process per fuel (input only, no capacity):
`Σ prod − Σ cons − dump = 0`, `dump ≥ 0`.  The dump's reduced cost is
`0 − (−1)·π = π ≥ 0` at a minimum, so every commodity and ELC price is
**≥ 0, and exactly 0 in a block with surplus** — the shadow price of an
OSeMOSYS `≥` row, the value of one more marginal unit.  Read them that
way, never as negative prices: a surplus fuel shows 0, not its
production cost, and on the ELC bus the dump floors the LMP at 0
(negative prices are suppressed by the model, not absent).  The HYD
water value reads 0: RIV (vcost 1.1e-9 per PJ/yr·h, below every
tolerance) feeds HYD with no capacity, and the HYD dump absorbs the
surplus — an artefact of the data, not a bug.  `--no-free-disposal`
gives equality balances and unsuppressed (possibly negative) duals; it
is feasible only when no surplus is forced (E31's `capmin` may force
generation above night demand).

**Sign convention.**  gtopt reports the dual of a `≥` row as ≥ 0 in a
minimisation.  The `CarrierProcess` `capacity` row is written as
`cf · cta · capainst − Σ_m activity_m ≥ 0` (fixed capacity: `−Σ_m
activity_m ≥ −cf · cta · capacity`), the form of the Generator and
CarrierConverter capacity rows, so its dual is ≥ 0 for every class:
the value of one more unit of activity rate in the block.  It carries
the block duration, probability and discount like a bus dual; divide
by them for a price per PJ.  Summed over a stage's blocks and times
`cf · cta`, it is the marginal value of one GW, which at an interior
build equals the annualised cost (the `capainst` dual).  A fixed
capacity with one mode is a column bound, so it has no `capacity` row
and no dual.

## 8. Extension paths

* **OSeMOSYS-CR (A2):** multi-region trade (`TradeRoute`) → one node
  per (region, fuel) and a transport process per route; annual and
  period activity limits and emission limits / penalties → user
  constraints or an `EmissionSource` generalised from generators to
  processes; `AvailabilityFactor` → an annual activity row per stage;
  time-varying activity ratios → `ProcessFlow.ratio` as a schedule.
* **Elastic demand:** `CommodityDemand.price` already gives a
  price-responsive offtake (one step); a stepped demand curve needs
  several offtakes per node (or a `demand_curve` of segments as on the
  electric `Demand`); MACRO-style elasticity needs a non-linear
  (piecewise) utility.
* **Vintages across phases:** carry each build stage's `expmod` as an
  SDDP state variable so `lifetime` works with phased methods.

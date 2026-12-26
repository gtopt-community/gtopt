# pbcep2gtopt — Power-Based Generation Expansion Planning (PB-CEP) → gtopt

Converts the Power-Based GEP workbooks of

> D. A. Tejada-Arango and G. Morales-España, "Power-Based Generation
> Expansion Planning for Flexibility Requirements", *IEEE Trans. Power
> Syst.* 35(3):2390–2400, 2020 ([arXiv:1902.07779](https://arxiv.org/abs/1902.07779)).
> Data: IEEE DataPort [doi:10.21227/rekw-2362](https://doi.org/10.21227/rekw-2362),
> CC BY 4.0.

into gtopt multi-scenario generation/storage expansion + unit-commitment
+ reserve + CO₂ cases.

Two case studies are published:

| Workbook | Region / system | Horizon | Scenarios |
|----------|-----------------|---------|-----------|
| `PB-CEP_IEEE_118-bus.xlsx` | Modified IEEE 118-bus (USA reference grid), 64 thermal units, 3 wind buses, PSH / CAES / Li-ION candidates | 24 h (12 × 5-min subperiods/h) | `sc01` (p = 1) |
| `PB-CEP_NL-2040-GCA.xlsx` | Stylised Netherlands target year 2040 (TYNDP 2018), 9 thermal types (CHP, CCGT, OCGT, Light Oil, with CCS variants), 77 GW wind/PV, PSH / CAES / Li-ION / FES candidates, border interchanges with BE / DE / DKw / GB / NOs | 168 h (one representative week) | `sc01`..`sc04` (k-medoids week weights 26/52, 7/52, 9/52, 10/52) |

## Quick start

```bash
pbcep2gtopt PB-CEP_IEEE_118-bus.xlsx -o cases/pbcep_ieee118/
pbcep2gtopt PB-CEP_NL-2040-GCA.xlsx  -o cases/pbcep_nl2040/

gtopt cases/pbcep_ieee118/pbcep_ieee118.json --solver cplex --mip-gap 0.01
gtopt cases/pbcep_nl2040/pbcep_nl2040.json   --solver cplex --mip-gap 0.01
```

`python -m pbcep2gtopt …` works too (from `scripts/`).  Each run writes a
single self-contained `<name>.json` plus the `gtopt_case.cred.json`
credential sidecar.

### Options

| Option | Default | Meaning |
|--------|---------|---------|
| `--name NAME` | `pbcep_<stem>` | case name |
| `-o, --output-dir DIR` | `.` | output directory |
| `--subperiods N` | `1` | blocks per hour aggregated from the 5-min `DemIG_sp` table (`1, 2, 3, 4, 6, 12`); `1` uses the hourly `DemandReserveIG` / `DemIG` table |
| `--formulation {power,energy}` | `power` | `power` selects `uc_formulation = "power_based"` when investment is off (`--no-investment`); with expandable units gtopt uses `energy_block` (see below) |
| `--no-investment` | off | fix all candidate expansion to zero (operational UC only) |
| `--relax-uc` | off | relax unit-commitment binaries `u, v, w` to `[0, 1]` |
| `--relax-investment` | off | relax integer expansion module counts to continuous |
| `--demand-fail-cost COST` | workbook `pENSCost` (10 000) | unserved-load penalty [$/MWh] |
| `--reserve-shortage-cost COST` | `pENSCost` | reserve-shortage penalty [$/MW] |
| `--reserve-minutes MIN` | `5` | reserve of each unit limited to its ramp in `MIN` minutes (τ of the paper); `0` = no ramp limit |
| `--reserve-ramp-coupling` | off | the hourly ramp and the reserve of a unit share its ramp in `--reserve-minutes` (`Commitment.reserve_ramp_minutes`) |
| `--noload-co2` | off | also price the CO₂ of the no-load heat; the paper charges CO₂ on the energy only (eq. 1) |
| `--scale-objective N` | `1000` | objective scaling |
| `--no-case-credential` | off | do not write `gtopt_case.cred.json` |
| `--author NAME`, `--case-sign-key PATH` | `git config user.name`, unsigned | case credential `gtopt_case.cred.json`: its author, and the minisign secret key that signs it (`gtopt-case keygen`; never commit the key) |
| `-l, --log-level LEVEL` | `INFO` | logging verbosity |

## Mapping

| PB-CEP workbook | gtopt |
|-----------------|-------|
| bus `i` (`Indices&Param`) | `Bus` (first bus `reference_theta = 0`) |
| `gi(g,i)`, `gtech(g,tech)` | unit → bus and technology metadata |
| `Generation` plant | one `Generator` per unit, `<plant>_u<k>` (`pmin = 0`, `gcost = OMVarCost + SlopeVarCost·FuelCost`, `emission_rate = CO2EmissFact [kg/GJ] × SlopeVarCost / 1000` [tCO₂/MWh]) + integer build decision `expcap = MaxProd`, `expmod = 1` for the units not built yet, `annual_capcost = InvestCost` [$/MW-year], `integer_expmod = true` (`pIntInvest = 1`) |
| `Generation` UC fields | one `Commitment` per unit (`pmin = MinProd`, `noload_cost = InterVarCost·FuelCost`, plus `pCO2Price·CO2EmissFact·InterVarCost/1000` with `--noload-co2` (priced in the objective; the emission zone's tonnage counts the slope part only), `startup_cost = SUcost1·FuelCost`, `shutdown_cost = ShutdownCost·FuelCost`, `min_up_time = MinTU`, `min_down_time = MinTD`, `ramp_up/ramp_down`, `startup_ramp = SUcap`, `shutdown_ramp = SDcap`) |
| `DownTtimeforSU1..3`, `SUcost1..3` | hot / warm / cold start tiers: `hot_start_time = DownTtimeforSU2`, `cold_start_time = DownTtimeforSU3` (or `hot_time + 10⁶` when tier 3 is absent) |
| `SUduration1`, `SDduration`, `SUcap`, `SDcap` | linear `startup_trajectory` / `shutdown_trajectory` (used by `power_based` on fixed-capacity units) |
| `Storage` (PSH, CAES, Li-ION, FES) | `Battery`: `input_efficiency = Efficiency`, `output_efficiency = 1` (eq. 23 of the paper applies `η_s` on charge), `discharge_cost = OMVarCost`, integer power and energy modules coupled by `energy_power_ratio = EnergyToPowerRatio` |
| `RES` (`UseProfile = 1`) | `Generator` + `GeneratorProfile` (per-scenario STB profile; MW when `MaxProd = 1`, p.u. otherwise); `scost = pRESCurtCost` |
| `RES` (`UseProfile = 0`) | `Generator` with firm capacity `MaxProd × ConstCapFact` |
| `Network` (`InService = 1`) | `Line` (`reactance = X`, `tmax_ab = tmax_ba = Pmax`), DC Kirchhoff (`pNetworkConst = 1`), no losses |
| `Power.<bus>.sc<NN>` | `Demand` (`sc00` is the fallback of every scenario without its own column).  Single scenario: inline `lmax` + `fcost = pENSCost`.  Multiple scenarios: `capacity = max(load)` + 3-D `DemandProfile` with `Demand.fcost = 0` and `DemandProfile.scost = pENSCost` (prices `unserved = capacity·profile − load` without a spurious VOLL constant on `capacity − load`) |
| `Power.<border>.sc00` of the neighbour buses `BE`, `DE`, `DKw`, `GB`, `NOs` (NL case) | fixed net interchange, a signed nodal demand like every `Power.*` column: positive hours = `Demand` `exp_<bus>` (export), negative hours = `Generator` `imp_<bus>` with a fixed profile (import); a border that changes sign gets both.  No secondary reserve on it.  Any other bus is a load |
| `p2ndResUPPerc`, `p2ndResDWPerc` (2.5 %) | one system `ReserveZone` + `ReserveProvision` per thermal unit and battery (`<bat>_gen`), limited to the 5-min ramp (`urmax` / `drmax`, `*_capacity_factor` for storage) and, for storage, to two hours of stored energy (`reserve_sustain_hours = 2`, eqs. 24-25).  Single scenario: inline `urreq` / `drreq`.  Multiple scenarios: `urreq_planes = [{demand_coef: pct}]`, `load_term = "exogenous"`, `demand_load_factor = 1` on the load demands |
| `pCO2Price` (126 €/tCO₂) | `Emission` `co2` + `EmissionZone` `price` |

### Modelling notes and differences from the paper

- **Sign of the interchange**: the workbook lists the neighbour columns
  under the heading `demand [MW] - sc00 is used for those demands that are
  the same in all scenarios`, and the paper's balance has no separate
  interchange term, so a positive value is a withdrawal.  The totals agree:
  with this sign the NL-2040 case costs 68.6 M$ (1 % gap) against 68.14 M$
  (power-based, PB) and 73.18 M$ (energy-based, EB, the model comparable to
  this conversion) in Table VI of the paper; with the opposite sign it costs
  101 M$.
- **Investment annuity**: `annual_capcost` is passed in [$/MW-year] as
  published; gtopt multiplies it by `stage.duration() / 8760 × scene_prob`,
  which yields the daily (`24/8760 = 1/365`) or weekly (`168/8760 = 7/365`)
  equivalent annuity of representative-period GEP.
- **Expandable generators and power-based UC**: gtopt's native
  `uc_formulation = "power_based"` requires a fixed `pmax` (instantaneous
  boundary-power rows).  Expandable plants therefore use gtopt's
  `energy_block` UC rows (`Pmin·u ≤ g ≤ C_built·u`), with one build
  decision and one commitment status per unit.  This is the paper's
  integer unit count (eq. 6, `u ≤ X⁰ + x`) written unit by unit.
  `--no-investment` activates native `power_based` UC with the SU/SD
  trajectories.
- **Ramps**: `RampUp` / `RampDw` bound the hourly change of output, and
  the reserve is bounded by the ramp in `--reserve-minutes`.  The paper's
  energy-based model also holds the hourly change plus the reserve within
  the 5-min ramp (eqs. 26-29); that is not modelled.
  `--reserve-ramp-coupling` adds the form of its power-based model
  (eqs. 44-45): only the part of the hourly change that falls in those 5
  minutes counts.
- **Solver**: the joint expansion + UC + DC-Kirchhoff problem is a MIP.
  Both cases solve to a 1 % gap with the supported MIP solvers; the 64-unit
  IEEE-118 MIP is the harder of the two for open-source HiGHS.

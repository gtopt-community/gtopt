# ameba2gtopt — AMEBA expansion cases to gtopt

`ameba2gtopt` converts an input package of **AMEBA**, the generation and
transmission expansion model of SPEC (Chile), into a gtopt expansion
case. Its `compare` subcommand puts a gtopt run next to AMEBA's
published results.

The first target is the Chilean 2020–2060 case of IEEE DataPort
[10.21227/32pz-5z38](https://doi.org/10.21227/32pz-5z38): PELP scenario
"Rumbo a la Carbono Neutralidad", folder "Traditional Expansion Planning
Inputs and Results". Download it from the source; it is not part of
this repository.

```bash
# convert: all 15 modeled years, one month per quarter, 4-hour blocks
ameba2gtopt convert "<data>/Input" -o ameba_cl \
    --months 1,4,7,10 --hours-per-block 4
gtopt ameba_cl/ameba_cl.json --solver highs

# compare the run with AMEBA's outputs (investments, generation, prices)
ameba2gtopt compare ameba_cl --reference "<data>/Output" \
    --ameba-input "<data>/Input" --csv-dir ameba_cl/compare
```

## Input package

The input is a directory holding:

- **Element tables** `<case>_<Class>.csv`: `System`, `Busbar`, `Branch`,
  `Load`, `Fuel`, `ThermalGenerator`, `HydroGenerator`, `PvGenerator`,
  `WindGenerator`, `CSPGenerator`, `ESS`, `Dam`, `HydroNode`,
  `HydroGroup`, `HydroConnection`, `Inflow`, `Irrigation`,
  `ControlArea` and `Profile`. Elements are referenced by name. The `,`
  and `;` CSV dialects are both read.
- **Time series** `<case>_<param>.csv` or `.zip`, in one of three
  layouts:
  - long: `name,time,value`;
  - long with scenarios: `name,time,scenario,value`;
  - wide: `time[,scenario],<element>…`.

  A value holds from its timestamp until the next one. When a series
  covers a single year (`power`, `inflows_qm3`, `irrigations_qm3`), it
  is repeated every year.
- **`<case>_Time_config.zip`**, with the stages, the block durations
  and `scenario_tuples`. The tuple selects the scenario of each series:
  the first tuple by default, or the one named by `--scenario`.

All archives are read through `gtopt_shared.safe_archive`, which
enforces size and member limits.

**Element names.** Some names in the dataset contain U+FFFD replacement
characters: a Latin-1 table was decoded as UTF-8. The dataset's note
`GENERADORES MALOS FV, corregir en generadores.rtf` lists ten PV
generators whose names are wrong in `…_Generator.xlsx`.
`…_Generator_ARREGLADO.csv` is the same table with these characters
removed, and every AMEBA output table uses those names. The published
run therefore used the ARREGLADO names. The converter removes U+FFFD
from every name, which reproduces them.

## Time structure

Each AMEBA stage is one month of a modeled year (2020–2030, 2035, 2040,
2050, 2060). It holds one representative day of 24 hourly blocks, and
each block lasts as many hours as the month has days.

The gtopt case keeps this structure: one stage per (year, month), with
`period_hours = 24`, `model_options.periodic_storage = true` and block
duration = days × hours per block. Three options reduce it:

| Option | Effect |
|--------|--------|
| `--years` | Keep only some modeled years. |
| `--months` | Representative months; each one stands for the months up to the next. `1,4,7,10` keeps one month per quarter. |
| `--hours-per-block` | Average N hours into one block (N must divide 24). |

By default the case is one monolithic LP (`method = monolithic`).
`--phases year` keeps the same stages, blocks and system but groups the
stages into a `phase_array` with one phase per modeled year (12
month-stages each on the full case) and writes `method = sddp` with
`sddp_options.max_iterations` (`--sddp-max-iterations`, default 200)
and `convergence_tol` (`--sddp-convergence-tol`, default 1e-3). The
built capacity (`capainst`) and the reservoir volumes cross the year
boundaries as SDDP state. No row the converter writes spans two years:
the penetration caps carry `for(stage in {uid})`, the CSP couplings and
the secondary-reserve rule repeat in every stage, and the CO2 zone is a
price, not a cap. `periodic_storage` wraps inside each daily stage. The
case has one hydrology, so the SDDP run is deterministic and LB and UB
meet.

`simulation.annual_discount_rate` is 0. The per-stage `discount_factor`
does two things: it discounts the stage at `System.interest_rate`, and
it weights the stage by the calendar years it stands for. The
weighting depends on `--year-weighting`:

- `fill` (the default): each modeled year also stands for the gap years
  up to the next modeled year. The last modeled year stands for
  `--last-year-span` years.
- `modeled`: each modeled year counts only for itself.
- `ameba` (`--legacy-profile ameba`): AMEBA's own accounting. Each
  modeled year counts once, and the modeled years are discounted as if
  they were consecutive: the k-th modeled year (k = 0 for 2020, 11 for
  2035, 14 for 2060) and month m get `(1 + r)^-(k + d_m/365)`, with
  d_m the days from 1 January to the end of the month. Annual costs
  (investment annuities, fixed O&M) are multiplied by
  `(1 + r)^-1 / Σ_m (days_m/365)(1 + r)^-(d_m/365)` = 0.9735 at 6 %,
  because AMEBA pays them at year end.

## Element mapping

| AMEBA | gtopt | Notes |
|-------|-------|-------|
| `Busbar` | `Bus` | `System.busbar_ref` gets `reference_theta = 0` |
| `Branch` (existing) | `Line` | `tmax_ab = max_flow`, `tmax_ba = max_flow_reverse`, zero outside `start_time`..`end_time`. `--network kvl`: `reactance = x` (p.u., `line_impedance_units = "pu"`); `--line-losses data`: `resistance = r` |
| `Branch` (candidate + dimensioned) | `Line` with `expcap = 1`, `expmod = max_flow` in the first stage of each year from `start_time` | `annual_capcost = branch_inv_cost × 1000 × CRF(rate, lifetime)` [USD/MW-year] |
| `Load` | `Demand` | `lmax = demand series / (1 − --demand-loss-allowance)`; `× factor[projection_type]` only with `--load-projection`; `fcost = voll` |
| `ThermalGenerator` + `Fuel` | `Generator` | net of auxiliary consumption: `pmax × (1 − unavailability) × (1 − forced_outage_rate) × (1 − auxserv)`; `gcost = (vomc_avg + heatrate_avg × fuel_price(year)) / (1 − auxserv)` [USD/MWh net]; the `pmax` series (retirements) overrides |
| `co2_emission_tax` | `Emission` `co2` + `EmissionZone` `co2_tax` (`price` per stage) | generator `emissions[].rate = co2_emission / (1 − auxserv)` [t/MWh net] |
| `PvGenerator`, `WindGenerator` | `Generator` (`type = pv` / `wind`) + `GeneratorProfile` | profile = zone series of `power`, else `Profile.power`, times the derating and `1 − auxserv` |
| `CSPGenerator` (candidate) | field `Generator` on an internal bus + `Battery` (thermal storage) + `Converter` + power-block `Generator` | user constraints: field = `solar_multiple` × block, storage = `hrs_storage` × block; the investment cost is carried by the block |
| `ESS` (candidate) | `Battery` with energy and power axes | one power module = 1 MW built = `δ` MW usable, `δ = (1 − unavailability)(1 − forced_outage_rate)`: `power_expcap = δ`, `power_annual_capcost = annuity / δ`, `energy_power_ratio = (ess_emax / pmax) / δ` (energy is not derated); `daily_cycle = ess_intrastage_balance`; `annual_standing_loss = 0` |
| `ESS` (existing) | `Battery` | `emax`, `pmax_charge = δ × ess_pmaxc`, `pmax_discharge = δ × pmax` |
| `Dam` | `Junction` + `Reservoir` | `emin = vmin`, `emax = vmax`, `eini = vini`, `efin = vend` (soft, `efin_cost = non_physical_inflow_penalty / 100 / 0.0036` [USD/hm³], which stands in for AMEBA's penalised artificial inflow) |
| `HydroNode`, `HydroGroup` | `Junction` | a group with no spill path, and a node with `formulate_bal = false` (the sea), get `drain` |
| `HydroGenerator` | `Generator` + `Turbine` (`junction_a` = its group, `junction_b` = the `turbinated` target) | `production_factor = eff × (1 − auxserv)`; minihydro = `is_ncre` and `pmax ≤ minihydro_power_limit` and start ≥ `minihydro_date_limit` |
| `HydroGenerator` candidate (`candidate` + `dimensioned`) alone in a group fed only by inflows | `Generator` + `GeneratorProfile`, no turbine | profile = inflow × `eff` / `pmax` (the inflow is per unit of the full-size plant: 1 m³/s runs all of `pmax`), so the water of a build scales with its size |
| `HydroConnection` `inflow` | `Flow` (`discharge` = `inflows_qm3` series) | m³/s |
| `waterway`, `released`, `spilled` | `Waterway` | `fmax = h_max_flow`, `fmin = h_min_flow` |
| `overflow` | `Reservoir.spill_junction`, `spill_crest = vol_ovf` | |
| `filtrated` | `Waterway` + `ReservoirSeepage` | `constant = a`, `slope = b` of `filt_poly` (else `filt_avg`) |
| `irrigation` | `FlowRight` | `target = fmax` = `irrigations_qm3` series, `fcost = voli × --irrigation-cost-scale` [USD/((m³/s)·h)] |
| `pumped` (`use_pump_mode`) | `Pump` on a `Waterway` from the sea node to the dam + pump `Demand` | `pump_factor = eff / eff_pump`; the sea is fed by an unlimited `Flow` |
| `ControlArea` `rpreq_*`, `rsreq_*` | `ReserveZone` `<area>_primary` / `_secondary` (hard) | `ReserveProvision` per unit from `rpmax_*` / `rsmax_*`, `shared_headroom`; with `--secondary-reserve-vre PV,WIND` two `UserConstraint`s `secondary_vre_up` / `_dn`: Σ secondary provision ≥ `rsreq` + PV × Σ PV generation + WIND × Σ wind generation [MW] |
| `max_pv_penetration`, `max_wind_penetration` | `UserConstraint` per year: Σ `expmod` of the buildable PV / wind candidates ≤ cap [MW] | only years with a cap < 45 000 MW; series entries off the hour are ignored, as AMEBA does |

Candidates (`candidate` and `dimensioned`) are continuous. They are
active from the first stage in which they may be built, which keeps
coupled elements (turbine, converter) on the same schedule. Fixed O&M
(`fom_cost`, USD/kW-year) becomes `fixed_om_cost × 1000` [USD/MW-year].
Elements with `connected = false` are skipped.

`ameba_technology.csv`, written next to the case, gives the AMEBA
technology of each element. `compare` uses it.

## Defaults that follow the published run

- **`--network transport`** (default). The published run's flows break
  the voltage law: parallel branches carry flows in opposite
  directions, for example `LC_AltoJahuel500_Ancoa500` at −135 MW while
  `L1_AltoJahuel500_Ancoa500` carries +43 MW. In addition, 27 of the 40
  existing branches carry a placeholder `x = 0.2` p.u. With
  `--network kvl` and those reactances, the 2020 case serves about
  14 TWh less load. `--network kvl` uses the reactances.
- **`--line-losses none`** (default). The published `di_flows` reports
  zero losses on every branch and block. `--line-losses data` models
  resistive losses on the branches flagged `losses`.

## `--legacy-profile ameba`

The `ameba` profile replicates AMEBA's own accounting. Explicit flags
override it.

| Toggle | Effect |
|--------|--------|
| `year_weighting = ameba` | Modeled years once each, discounted as consecutive years; annual costs × 0.9735 (year-end payment). |
| `non_physical_inflow = true` | Adds AMEBA's penalised artificial dam inflow: a `Flow` with only `fcost = penalty / 100` USD per (m³/s)·h (800), no `discharge` (gtopt pins a Flow that has one at that value). |
| `irrigation_cost_scale = 100` | Irrigation shortfall priced at 100 × `voli` = 10 000 USD/((m³/s)·h): served before any water value, as published. |
| `demand_loss_allowance = 0.03` | Every load is served as `demand / 0.97`. |
| `secondary_reserve_vre = 0.1,0.2` | Secondary reserve `rsreq` + 10 % of PV + 20 % of wind generation, up and down. |

## Changelog: audit against the published run (2026-12)

Each fix was checked against the published outputs (IEEE DataPort
32pz-5z38, scenario "Rumbo a la Carbono Neutralidad") and has a unit
test in `tests/test_audit_fixes.py` or `tests/test_convert.py`.

| Item | Published evidence | Fix |
|------|--------------------|-----|
| Auxiliary consumption | `di_generation` is gross: a unit injects `(1 − auxserv)` of it. With that, the per-bus balances of 2020 and 2030 close within 0.2 MW (load-free busbars at 0.0 MW); 3.71 TWh of auxiliary consumption in 2020 and 2.60 TWh in 2030 | Net capacity, profile and turbine factor; cost and emission rate per net MWh |
| Demand | Served load = `demand` series × 1.0310 (= 1/0.97) at every bus, in 2020, 2021 and 2025; the `LoadProjection` `factor` is not applied (it added 28 % in the north and 0.32 TWh of unserved energy in 2020) | Factor only with `--load-projection`; `--demand-loss-allowance` (0.03 in the profile) |
| Discounting | `di_system` "Stage Block generation cost" = Σ gen × variable cost × hours × `1.06^-(k + d_m/365)`, residual 5e-13 in all 180 stages; congestion rent of built lines = 0.974 × annuity | `--year-weighting ameba` |
| Penetration caps | Wind built in 2025 = 1108 MW exactly = the 2020 cap, although the package lists 2021..2025 caps stamped 00:01..00:05 | Off-the-hour entries ignored (warning) |
| ESS | Built 318.7 MW, charge / discharge at most 302.0 MW (0.9476 = derating), energy 4 × 318.7 MWh | Power derated, energy not |
| Secondary reserve | Requirement = 60 + 0.1 × PV + 0.2 × wind generation [MW], up and down, least-squares RMSE 0 | `--secondary-reserve-vre` (0.1,0.2 in the profile) |
| Irrigation | The published run leaves irrigation unserved only at `C_Melado`, 1.8 m³/s in one month a year (physically short), while its dam water values are 300–800 USD/((m³/s)·h), above `voli = 100`. With `fcost = 100` the 2030 operation check shed about 0.9 Mm³/s·h of Maule/Laja irrigation and moved that water into night-time generation | `--irrigation-cost-scale` (100 in the profile) |
| Artificial-inflow Flow | It carried `discharge = 9e4` m³/s next to its `fcost`; gtopt fixes such a Flow at its discharge, so every dam got a forced 9e4 m³/s inflow (2030 check: 39 TWh of hydro against 21.5) | No `discharge`: a priced `[0, +inf)` slack |
| Sized hydro candidates | 75 run-of-river candidates (`Hid_*`) have `eff = pmax` MW per m³/s and a per-unit inflow. A turbine on that inflow gave a small build the whole site's water: gtopt built 806 MW of them at a ~100 % capacity factor (at 204 707 USD/MW-year), the published run none | Generator with the inflow as a profile |
| ESS shorter than the block | In 4 h blocks a 2 h ESS can deliver only half its power on average: at the published Polpaico500 CMg its arbitrage is 38.9 kUSD/MW-year hourly but 21.2 in 4 h blocks (2040; annuity + FOM 38.0). The reduced 4 h case built 0 of AMEBA's 17 847 MW of 2 h ESS (4 h and 12 h ESS matched). **Confirmed 2026-12-15 by the hourly run (m5): 2 h ESS goes from 0 (m4) to 13 494 MW, total ESS 35 913 vs AMEBA 35 299 (+1.7 %)** | Warning per ESS whose hours are below `--hours-per-block`; use 1 h blocks (or `--hours-per-block` ≤ the shortest storage) when ESS matters |
| Planning `description` | `--legacy-profile` wrote a top-level `description`, which gtopt's planning schema rejects | Toggles are logged instead |
| Artificial dam inflow | Dam water values cap at exactly 800 USD/((m³/s)·h) = penalty 80 000 / 100 whenever the inflow is used (unit check: Canutillar water value = CMg × eff × (1 − aux)) | `fcost = penalty / 100`, `efin_cost = penalty / 100 / 0.0036` |
| Reproducible uids | Re-check 2026-12-16: two conversions of the published package with different `PYTHONHASHSEED` wrote different cases — the 71 sized `Hid_*` candidates got their generator / profile uids in `set` order (inputs equal by name, LP columns permuted) | Candidates in table order |

Checked and found right: existing-fleet available capacity (every unit
within 0.5 MW of `di_generation` Pmax, 2020 and 2030); variable costs
(equal to `di_generation` "Variable cost" for every unit); CO2 tax
series; annuity units (USD/kW × 1000 × CRF); CSP field = solar multiple
× pmax × profile; existing branch limits; thermal `pmin` (enforced only
through commitment in the published run — see below).

## Validation: the published run's commitment is a MIP artefact (2026-12-15)

The published run is a unit-commitment MIP (hourly, 24 blocks per
stage-month; start/stop costs are non-zero in 240 stage-months). Its
2030 solution keeps ~1.2 GW of LNG and coal committed at the derated
`pmin` through every daylight hour — deeply out of merit — and curtails
wind down to 0 MW at midday. None of the candidate constraints explains
it:

- `forced_commit` = 0 and `pg` = 0 for every one of those units in all
  180 stages;
- the inertia requirement (50 GWs) never binds: the committed fleet
  carries ≥ 96 GWs in every 2030 block;
- reserve requirements are small (60 MW secondary, 364/196 MW primary)
  and modeled identically in gtopt;
- there are no wind/PV penetration caps after 2025 (the whole
  `par-max_*_penetration` files are zero);
- AMEBA does not publish a solver configuration or gap (the
  `report_ss` / `report_tg_thoam` zips are empty files).

Against AMEBA's own published bus prices the 2030 dispatch burns
147.6 MMUSD of out-of-merit thermal cost (55.9 % of thermal energy in
blocks whose price is below the unit's variable cost; top contributors
SanIsIdroIICC 58.8, ATACAMA_CC1/2 76.2, Nehuenco1 34.1 MMUSD).
SanIsIdroIICC never exceeds its derated `pmin` when on, and the
published prices never reach its variable cost — not even at the
evening peak (59.3 vs 67.6 USD/MWh) — so no LP-feasible commitment can
be optimal with these inputs.

**Fixed-commitment experiment.** Imposing the published on/off states
as hard per-block bounds (`pmin = pmax = 0` when off, `pmin` = the
published generation when on, same 2030 op-only case), gtopt reproduces
the published dispatch almost exactly: LNG 6.05 vs 6.05, Diesel 4.38 vs
4.38, Coal 1.43 vs 1.43, Hydro 21.57 vs 21.49, Wind 29.7 vs 28.3,
PV 29.2 vs 29.0 TWh. The free LP instead produces LNG 2.25 / Diesel
3.16 / Coal 0.11 / Wind 33.1 TWh. So the entire thermal and wind delta
of the free LP is exactly AMEBA's commitment pattern, and the
conversion itself (costs, capacities, network) is validated to within
~0.01 TWh on the thermal technologies. The same experiment on the
reduced expansion case (m4) closes most of the early-build gap:
transmission 2030 11 382 → 6 431 MW against AMEBA's 3 729 (2060 within
2.5 %), wind 2030 9 175 → 5 928 against 4 800 (2060 within 4 %).

**Cost of the artefact.** The 2030 op-only objective rises from 271.6
to 482.9 MUSD (+78 %) when the published commitment is imposed — the
must-run fleet burns ~211 MUSD/yr of fuel and CO2 that an economic
dispatch would not.

**Ruled out: a native optimal UC.** gtopt's own hourly UC (three-bin,
per-block statuses) with AMEBA's commitment parameters for the 34
existing units with pmin > 0 — derated `pmin`, startup/shutdown costs,
minimum up/down times, 100 %/h ramps, AMEBA's initial states — solved
with CPLEX at AMEBA's own published gap (0.5 %) gives the *economic*
dispatch, not the published one: LNG 2.09, Coal 0.29, Diesel 3.11,
Wind 33.10 TWh, CMg 35.3 USD/MWh (Jan: SanIsIdroIICC and Nehuenco1
off; winter commits ATACAMA_CC1 at pmax). A coarser commitment grid
(`commitment_period = 4`, one status per 4 h, hourly dispatch) gives
the same picture (LNG 2.35, Wind 33.04 TWh, CMg 35.6). So the
published must-run is not a deterministic product of the UC time
structure with the published inputs — it needs the commitment states
themselves to be stuck, and on/off transitions in `di_generation`
cluster at the evening peak (hour 19), not at 4 h grid boundaries.
AMEBA's UC is hourly per SPEC's documentation, with minimum up/down
times, start/stop costs and energy + reserve co-optimization.

**CMg gap explained.** AMEBA's published CMg is not the shadow price of
its own dispatch: the fixed-commitment LP of the same solution prices
2030 at 2.4 USD/MWh average (midday 0.5–2.4 matches AMEBA's 0.4–3.7;
the gap is at night/evening), against AMEBA's 20.0. The published CMg
carries MIP commitment uplift — prices from a MIP dual reflect the
fixed integers' reduced costs, not the energy marginal cost. gtopt LP
prices bracket it (32.4 free, 2.4 fixed-commitment). Practical
consequence: compare energy and investments, not CMg levels, against
the published run; the early CSP vintages, for example, clear their
annuity + FOM only at AMEBA's uplifted prices (183 kUSD/MW-yr revenue
against 446 kUSD/MW-yr cost at published prices — already not
explained there), which is why the expansion under-builds CSP early
(825 vs 2 439 MW by 2030) and no converter mapping gap is involved.

## Features not mapped

| AMEBA feature | Status |
|---------------|--------|
| Unit commitment (`pmin`, `uc_linear`, start costs, minimum up/down times, ramps) | `--thermal-commitment relaxed|mip` maps the minimum stable output of existing thermal units: a `Commitment` with `pmin` = `pmin` × derating × (1 − `auxserv`), `startup_cost = `startcost`, one status per stage for `flex = stage_block_scenario` units (one per block otherwise). Default `none`: pure LP. The published run does keep committed units at or above the derated `pmin` (98.9 % of the on-blocks of `flexible` units, 87.7 % of the `stage_block_scenario` ones; an earlier check against the undrated `Pmin` column wrongly concluded it does not). Its on/off pattern itself is a MIP artefact — see "Validation" above. Per-block units also get `minuptime` / `mindntime` (`min_up_time` / `min_down_time` [h], windows past the 24 h stage are cut at its end) and `shutdncost` (zero in the dataset); a per-stage status has no inner transition and gets none. Ramps are not mapped: all 73 units with `pmin` > 0 ramp 100 %/h of `pmax`, which never binds on 1 h blocks. |
| Inertia requirement (`ControlArea.inertia_req`, unit `inertia` [MWs]) | Not mapped. As a capacity condition it never binds: existing synchronous inertia is 100 GWs in 2020 and 77 GWs from 2035, against 50 GWs required. It binds only through commitment, which needs `Commitment` + `InertiaZone` (MIP). |
| Tertiary reserves, reserve costs `pcost_*` | Not mapped (zero in the dataset). |
| `h_ramp`, `h_delay`, hydro `performance_curve` | Not mapped (constant `eff`). |
| Existing CSP (`CSP_Cerro_Dominador`) | Skipped; only candidates are modelled. |
| Fuel availability, `cap_payments`, `ncre_quota`, `adequacy_margin` | Not mapped (zero or off in the dataset). |
| Several hydrologies / scenarios | One scenario tuple per conversion. |

## `compare`

`compare` reports, per modeled year:

| Table | Unit | AMEBA source | gtopt source |
|-------|------|--------------|--------------|
| `gen_inv` | MW of new generation capacity, by technology | `*_Generation investment [MW].csv` | increase of `Generator/capainst_sol`; ESS as energy / duration |
| `tx_inv` | MW of new transmission capacity | `*_Transmission investment [MW].csv` | increase of `Line/capainst_sol` |
| `gen_twh` | TWh by technology (ESS net of charging) | `di_system` `<tech> gen [GW]` × block duration | `generation_sol` × duration; `Battery` `fout − finp` |
| `cmg` | USD/MWh, duration-weighted average over the busbars | `di_marginal_cost` | `Bus/balance_dual` |

When AMEBA invests in a year that gtopt does not model, the investment
is added to the next modeled year. Without `--reference`, `compare`
prints only the gtopt side.

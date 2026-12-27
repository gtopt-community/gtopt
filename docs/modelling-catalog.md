# What gtopt can model

This guide is the map of the modelling chapter.  Part 1 lists the kinds
of systems and studies that gtopt can represent, with the elements,
options and solution methods each one uses.  Part 2 lists every element
of the `system` object, grouped by domain, with a one-line description
and links to its section in the [element reference](elements/network.md),
the [input data reference](input-data.md) and the
[mathematical formulation](formulation/mathematical-formulation.md).

Everything below is available in the released code.  Features marked
*opt-in* are off by default and are switched on by an option or by
adding the element; features marked *provisional* work but their
interface may still change.

## Part 1. Systems that can be modelled

All studies share one model: a sparse LP (a MIP when integer
investment, unit commitment or switching is used) over scenarios,
stages and blocks, solved by one of three methods:

- **monolithic**: the whole horizon in one LP or MIP;
- **SDDP**: stochastic dual dynamic programming over phases, with
  Benders cuts on the state variables (reservoir volumes, storage
  levels, state decision variables);
- **cascade**: a sequence of levels (for example a reduced network,
  then the full network, then the unit-commitment MIP), each passing
  cuts or targets to the next.

The [solution methods chapter](methods/monolithic.md) describes them.
Rolling sub-hourly dispatch is done outside the solver core, by the
`gtopt_sced` tool around a solved case.

### 1.1 Generation and transmission expansion (GTEP)

The core use: choose which generators, batteries, lines and
transformers to build, and when, at minimum discounted investment plus
operating cost.  Any element with `expcap` / `expmod` (or `capmax`) and
an investment cost (`annual_capcost`, or `overnight_capcost` with
`economic_life` and a per-candidate `wacc`) is a candidate; integer
modules (`integer_expmod`) turn the LP into a MIP.  New corridors are
candidate lines with a disjunctive Kirchhoff row.  Methods: monolithic
for deterministic or few-scenario plans, SDDP and cascade for long
horizons with hydrology uncertainty; a social CVaR objective is
*opt-in*.  Cost recovery of the plan at marginal prices and a private
investor view are post-processing tools (`gtopt_cost_recovery`,
`gtopt_private_eval`).

- Elements: [Generator](elements/generation.md#generator-generator_array),
  [Line](elements/network.md#line-line_array),
  [Battery](elements/storage.md#battery-battery_array),
  [Demand](elements/demand.md#demand-demand_array).
- Guides: [capacity expansion](methods/expansion.md),
  [investment economics](methods/investment-economics.md).
- Cases: [`invest_garver_6b`](../cases/invest_garver_6b/),
  [`ieee_24b_tep`](../cases/ieee_24b_tep/),
  [`exp_gen_4b`](../cases/exp_gen_4b/),
  [`invest_screening_1b`](../cases/invest_screening_1b/).

### 1.2 Hydrothermal systems, long and medium term

Reservoirs, hydro cascades and thermal units over months to decades,
with inflow scenarios.  SDDP computes the future-cost function of the
stored water, whose duals are the water values; boundary cuts carry it
into shorter studies.  Hydro detail includes junctions and waterways,
turbines with volume-dependent production factors, pumps, seepage,
volume-dependent discharge limits, autoregressive inflows (*opt-in*)
and water rights (flow and volume rights with bound rules) for
irrigation agreements.

- Elements: the [hydro elements](elements/hydro.md),
  [FutureCost](elements/constraints.md#future-cost-future_cost_array).
- Guides: [storage and water values](storage-and-water-values.md),
  [SDDP](methods/sddp.md), [cascade](methods/cascade.md),
  [irrigation agreements](irrigation-agreements.md).
- Cases: [`hydro_valley_sddpjl`](../cases/hydro_valley_sddpjl/),
  [`sddp_hydro_3phase`](../cases/sddp_hydro_3phase/),
  [`reservoir_water_value`](../cases/reservoir_water_value/).

### 1.3 Short-term unit commitment and economic dispatch

Hourly (or finer) scheduling over a day or a week: unit commitment
with start-up, shut-down and no-load costs, minimum up and down times,
ramps, start-up tiers and plant configurations, in the three-binary or
the power-based formulation, plus storage and the network.  Typical
weekly schedules close storage cyclically over the week.  Prices of a
commitment MIP follow a selectable `pricing_mode` (fixed, relaxed or
fast-start).  A rolling sub-hourly look-ahead SCED and an AGC emulator
work on a solved case (`gtopt_sced`, `gtopt_opsim`).

- Elements: [Commitment](elements/generation.md#commitment-commitment_array),
  [Plant](elements/generation.md#plant-plant_array),
  [Fuel](elements/generation.md#fuel-fuel_array).
- Guides: [unit commitment](unit-commitment.md),
  [typical weeks and point sampling](methods/typical-week-sampling.md).
- Cases: [`uc_small`](../cases/uc_small/),
  [`uc_power_based`](../cases/uc_power_based/),
  [`uc_pricing_fixed`](../cases/uc_pricing_fixed/),
  [`sced_3b_solar`](../cases/sced_3b_solar/).

### 1.4 Reserves and ancillary services

Up and down reserve zones with provisions from generators and
batteries, co-optimised with energy; dynamic requirements as the
maximum of several planes; inertia zones with commitment-dependent
requirements; reactive and fault-level reserve (*opt-in*); and a
day-ahead reserve auction (offer book, caps, priority clearing and
pay-as-bid settlement).

- Elements: the [reserve elements](elements/reserves.md).
- Guides: [reserves and the reserve market](reserve-market.md),
  [reactive and fault-level reserve](methods/reactive-strength-reserve.md).
- Cases: [`reserve_sscc_full`](../cases/reserve_sscc_full/),
  [`reserve_cpf_planes`](../cases/reserve_cpf_planes/),
  [`rm_4b_cap`](../cases/rm_4b_cap/).

### 1.5 Network models and losses

Transport model, DC power flow with Kirchhoff's voltage law (node
angles, or a cycle basis), transformers and phase shifters, DC links,
line losses (linear, piecewise, tangent outer approximation and
others), radial one-way lines, dynamic line rating through critical
spans (`Line.dlr`, *opt-in*) and optimal transmission switching (MIP,
`line_commitment_array`, *opt-in*).

- Elements: the [network elements](elements/network.md).
- Guides: [line losses](methods/line-loss-accuracy.md),
  [loss lower bounds](methods/line-loss-tsf-lower-bound.md).
- Cases: [`ieee_14b`](../cases/ieee_14b/),
  [`ieee_118b`](../cases/ieee_118b/),
  [`line_loss_envelope`](../cases/line_loss_envelope/).

### 1.6 Distribution networks

With `model_options.network_model = "lindistflow"` (*opt-in*) buses
carry squared voltages and a reactive balance: voltage limits, tap
changers and regulators, capacitor banks, inverter reactive capability
and volt-var droop.  Studies: distribution expansion (feeder
reinforcement, reconductoring, transformer upgrades, battery
non-wires alternatives), hosting capacity of distributed generation,
and reconfiguration with switchable lines under a radiality
constraint (MIP); with `reliability_mode = "radial_flow"` the plan also
values the reliability indices EENS, SAIDI and SAIFI of the chosen
topology (reward–penalty schemes).  The OpenDSS converters import feeders and run an AC
check of the result.

- Elements: [Bus](elements/network.md#bus-bus_array),
  [Line](elements/network.md#line-line_array),
  [Capacitor](elements/network.md#capacitor-bank-capacitor_array),
  [Reliability zone](elements/network.md#reliability-zone-reliability_zone_array).
- Guides: [distribution expansion](methods/distribution-expansion.md).
- Cases: [`ldf_tiny`](../cases/ldf_tiny/),
  [`ldf_vad3`](../cases/ldf_vad3/),
  [`ldf_recon33bw`](../cases/ldf_recon33bw/).

### 1.7 AC validation

The DC (or LinDistFlow) dispatch can be checked against an AC power
flow, per block, after the solve (`ac_check`, *opt-in*): voltage and
thermal violations, reactive needs and, optionally, reactive
investment candidates.  An AC optimal power flow plugin (Ipopt) is
available when gtopt is built with it.

- Guides: [AC validation](methods/ac-opf.md).
- Cases: [`ac_check_garver`](../cases/ac_check_garver/),
  [`ac_lmp_ieee300`](../cases/ac_lmp_ieee300/).

### 1.8 Gas networks and LNG

A steady-state gas network (nodes with squared pressures, Weymouth
pipes with line pack, compressors, supplies and gas demands) coupled to
the power system through gas turbines, and LNG terminals with tank
balances, delivery schedules, spot cargoes, boil-off and take-or-pay
offtake.  Meshed gas networks use linearised pipes with a sequential LP.

- Elements: the [gas and LNG elements](elements/gas.md).
- Guides: [gas network and LNG](gas-network.md).
- Cases: [`gas_case6`](../cases/gas_case6/),
  [`gas_gaslib11_radial`](../cases/gas_gaslib11_radial/),
  [`lng_spot_1b`](../cases/lng_spot_1b/).

### 1.9 Emissions and policy

Pollutants with global-warming weights, emission zones with a price,
a hard or soft cap (per stage or over a window), sources per generator
or derived from fuels, carbon capture, and allowance pools with
banking.  An emissions-only objective (`objective_mode`) gives the
carbon value of stored water and energy.  Renewable or technology
targets are written as user constraints.

- Elements: the [emission elements](elements/emissions.md).
- Guides: [emissions](emissions.md).
- Cases: [`emission_cap_window`](../cases/emission_cap_window/),
  [`emission_objective_hydro`](../cases/emission_objective_hydro/).

### 1.10 Multi-carrier systems

Whole-energy-system balances beyond electricity: thermal, hydrogen and
ammonia networks with their own balance nodes and storages, one-stage
converters to and from electricity (electrolysers, fuel cells,
Haber–Bosch synthesis, crackers, electric boilers, power blocks), and
generic commodity chains in the OSeMOSYS style for any other carrier
(fuels, biomass, CO₂, water).

- Elements: the [energy-carrier elements](elements/carriers.md) —
  `thermal_node_array`, `hydrogen_node_array`, `ammonia_node_array`,
  `carrier_converter_array`,
  `thermal_storage_array`, `hydrogen_storage_array`,
  `ammonia_storage_array`,
  and the generic `commodity_node_array`, `commodity_storage_array`,
  `commodity_demand_array`, `carrier_process_array`, and the
  `operating_map_array` that tabulates a process's ratios over state
  axes.
- Energies are in MWh (lower heating value for hydrogen and ammonia,
  heat for thermal).  Carriers never mix except through a converter or
  a process; each node has one balance row per block whose dual is the
  marginal value of that carrier.
- Formulation:
  [§5.18 energy carriers](formulation/mathematical-formulation.md#518-energy-carriers-thermal-hydrogen-ammonia).

**Building a LEAP-style national balance.**  Model each final energy
service as a `CommodityDemand` (an annual energy target or a rate),
connect services to technologies with `CarrierProcess` chains
(inputs/outputs, modes, vintages — a refinery with several outputs, a
gas chain with regasification and transport), hold inventories with
`CommodityStorage`, and let electricity be one carrier among several,
generated at buses and fed into the chain through `CarrierConverter`s.
The reference build is the literature validation case
[`osemosys_utopia`](../cases/osemosys_utopia/): one region, 21 years,
7 fuels, 3 service demands, 21 technologies (imports, plants, a dam,
a multi-output refinery), solved against the published OSeMOSYS/GLPK
objective.  The carrier arrays are opt-in: a case without them builds
none of their rows.

### 1.11 User-defined rules

Linear constraints over any variable, written in the PAMPL expression
language (hard or soft, per block, day, stage or phase), free decision
variables with their own cost and scope, and bundles of both.  They
model operating agreements, joint limits, technology shares and
contracts that have no built-in element.

- Elements: the [user constraint elements](elements/constraints.md).
- Guides: [user constraints and PAMPL](user-constraints.md).
- Cases: [`dv_nonanticipative`](../cases/dv_nonanticipative/).

### 1.12 Imported and multi-area systems

Converters build gtopt cases from other tools and formats: PLP and
PSR SDDP hydrothermal cases, PLEXOS databases, PSS/E and MATPOWER /
pandapower networks, OpenDSS feeders, and published test systems
(RTS-GMLC, NREL, Sienna).  A multi-area or international system is
modelled with the same elements: each area is a set of buses, and the
interconnections are lines (DC links when needed) with their own
limits and costs.  See the [converters chapter](scripts/plp2gtopt.md).

A growing set of **IEEE DataPort benchmark datasets** (all CC BY 4.0)
is being converted into cases for validation against published results
— expansion planning (Jooshaki, Muñoz-Delgado, Tejada-Arango, PSR
Brazil), hydrothermal scheduling, energy and reserve markets, UC
formulations — under the cite-the-DOI, state-the-changes, never-mirror
rules.  The per-dataset status is tracked in [Studies and cases](studies-and-cases.md#ieee-dataport-benchmark-datasets).

## Part 2. Element catalogue

Every array of the `system` object, by domain.  "Input" links to the
field reference in [input data](input-data.md); each element's full
section (JSON example, generated field table and formulation) is in
the element reference.  Expansion is not a separate element: any
element with the `capacity`, `expcap`, `expmod`, `capmax` and
investment-cost fields is expandable
([formulation §5.11](formulation/mathematical-formulation.md#511-capacity-expansion-constraints)).

### Network

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `bus_array` | [Bus](elements/network.md#bus-bus_array) | Electrical node: power balance (LMP), angle or squared voltage | [§3.1](input-data.md#31-bus) |
| `line_array` | [Line](elements/network.md#line-line_array) | Line, cable, transformer, phase shifter or DC link; limits, losses, expansion | [§3.4](input-data.md#34-line) |
| `line_commitment_array` | [Line commitment](elements/network.md#line-commitment-line_commitment_array) | Binary in-service status of a line (optimal transmission switching) | [§3.31](input-data.md#331-line-commitment) |
| `capacitor_array` | [Capacitor bank](elements/network.md#capacitor-bank-capacitor_array) | Shunt capacitor or reactor bank (LinDistFlow) | [§3.1](input-data.md#capacitor-banks-capacitor_array-lindistflow) |
| `contingency_array` | [Contingency](elements/network.md#contingency-contingency_array) | Branches tripped together for N-1 / N-k security screening | [§3.37](input-data.md#337-contingency) |
| `flowgate_array` | [Flowgate](elements/network.md#flowgate-flowgate_array) | Joint limits on the signed sum of several line flows (corridor or area transfer limit, "interface") | [§3.47](input-data.md#347-flowgate) |
| `reliability_zone_array` | [Reliability zone](elements/network.md#reliability-zone-reliability_zone_array) | EENS / SAIDI / SAIFI of a radial distribution network, their value and incentive schemes | [§3.43](input-data.md#343-reliability-zone) |

### Generation

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `generator_array` | [Generator](elements/generation.md#generator-generator_array) | Generating unit at a bus: limits, cost, fuel, heat rate, expansion | [§3.2](input-data.md#32-generator) |
| `generator_profile_array` | [Generator profile](elements/generation.md#generator-profile-generator_profile_array) | Availability profile of a variable generator (wind, solar, run-of-river) | [§3.15](input-data.md#315-generator-profile) |
| `capacity_profile_array` | [Capacity profile](elements/generation.md#capacity-profile-capacity_profile_array) | Unified capacity profile of a generator or demand | [§3.16](input-data.md#capacity-profile-capacity_profile_array) |
| `commitment_array` | [Commitment](elements/generation.md#commitment-commitment_array) | Unit commitment of a generator: status, starts, ramps, minimum times | [§3.23](input-data.md#323-commitment) |
| `simple_commitment_array` | [Simple commitment](elements/generation.md#simple-commitment-simple_commitment_array) | Deprecated alias of `commitment_array` | [§3.23](input-data.md#323-commitment) |
| `plant_array` | [Plant](elements/generation.md#plant-plant_array) | Group of generator configurations of one plant (combined cycles) | [§3.30](input-data.md#330-plant) |
| `fuel_array` | [Fuel](elements/generation.md#fuel-fuel_array) | Fuel with a price, emission factors and offtake limits | [§3.29](input-data.md#329-fuel) |
| `fuel_group_array` | [Fuel group](elements/generation.md#fuel-group-fuel_group_array) | One daily cap on the burn of several fuels that share a supply | [§3.48](input-data.md#348-fuel-group) |

### Demand

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `demand_array` | [Demand](elements/demand.md#demand-demand_array) | Load at a bus with curtailment cost, optional energy target and expansion | [§3.3](input-data.md#33-demand) |
| `demand_profile_array` | [Demand profile](elements/demand.md#demand-profile-demand_profile_array) | Load shape applied to a demand | [§3.16](input-data.md#316-demand-profile) |
| `datacenter_array` | [Data center](elements/demand.md#data-center-datacenter_array) | AI data center: GPU cohorts, facility and capped token market | [§3.39](input-data.md#339-data-center) |

### Storage

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `battery_array` | [Battery](elements/storage.md#battery-battery_array) | Energy storage: state of charge, efficiencies, self-discharge, expansion | [§3.5](input-data.md#35-battery) |
| `converter_array` | [Converter](elements/storage.md#converter-converter_array) | Coupling of a battery to its charge demand and discharge generator | [§3.6](input-data.md#36-converter) |

### Hydro

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `junction_array` | [Junction](elements/hydro.md#junction-junction_array) | Hydraulic node with a water balance | [§3.7](input-data.md#37-junction) |
| `waterway_array` | [Waterway](elements/hydro.md#waterway-waterway_array) | Channel or river reach between junctions | [§3.8](input-data.md#38-waterway) |
| `flow_array` | [Flow](elements/hydro.md#flow-flow_array) | Exogenous inflow or mandatory release at a junction | [§3.11](input-data.md#311-flow-inflow) |
| `reservoir_array` | [Reservoir](elements/hydro.md#reservoir-reservoir_array) | Water storage with volume balance, limits and spill | [§3.9](input-data.md#39-reservoir) |
| `turbine_array` | [Turbine](elements/hydro.md#turbine-turbine_array) | Conversion of waterway flow into generator power | [§3.10](input-data.md#310-turbine) |
| `pump_array` | [Pump](elements/hydro.md#pump-pump_array) | Pumping of water uphill by an electric demand | [§3.33](input-data.md#333-pump) |
| `reservoir_seepage_array` | [Reservoir seepage](elements/hydro.md#reservoir-seepage-reservoir_seepage_array) | Volume-dependent seepage (filtration) from a reservoir | [§3.12](input-data.md#312-reservoir-seepage-formerly-filtration) |
| `reservoir_production_factor_array` | [Reservoir production factor](elements/hydro.md#reservoir-production-factor-reservoir_production_factor_array) | Volume-dependent turbine efficiency (head effect) | [§3.13](input-data.md#313-reservoir-production-factor) |
| `reservoir_discharge_limit_array` | [Reservoir discharge limit](elements/hydro.md#reservoir-discharge-limit-reservoir_discharge_limit_array) | Volume-dependent cap on the discharge of a reservoir | [§3.14](input-data.md#314-reservoir-discharge-limit) |
| `flow_right_array` | [Flow right](elements/hydro.md#flow-right-flow_right_array) | Flow-based water right (irrigation, environmental flow) | [§3.20](input-data.md#320-flow-right) |
| `volume_right_array` | [Volume right](elements/hydro.md#volume-right-volume_right_array) | Volume-based water right with its own balance | [§3.21](input-data.md#321-volume-right) |
| `operation_table_array` | [Operation table](elements/hydro.md#operation-table-operation_table_array) | Numbers set at each stage start from the state and the inflows (bounds and ledger starts of rights, right-hand sides of user constraints) | [§3.46](input-data.md#346-operation-table) |

### Reserves and inertia

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `reserve_zone_array` | [Reserve zone](elements/reserves.md#reserve-zone-reserve_zone_array) | Up / down reserve requirement of a zone | [§3.17](input-data.md#317-reserve-zone) |
| `reserve_provision_array` | [Reserve provision](elements/reserves.md#reserve-provision-reserve_provision_array) | Reserve offered by a generator or battery to zones | [§3.18](input-data.md#318-reserve-provision) |
| `reserve_market_array` | [Reserve market](elements/reserves.md#reserve-market-reserve_market_array) | Day-ahead reserve auction: offer book, caps, settlement | [§3.36](input-data.md#336-reserve-market) |
| `inertia_zone_array` | [Inertia zone](elements/reserves.md#inertia-zone-inertia_zone_array) | Inertia requirement of a zone | [§3.18 bis](input-data.md#318-bis-inertia-zone-commitment-dependent-requirement) |
| `inertia_provision_array` | [Inertia provision](elements/reserves.md#inertia-provision-inertia_provision_array) | Inertia contributed by a committed unit | [§3.32](input-data.md#332-inertia-provision) |

### Emissions

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `emission_array` | [Emission](elements/emissions.md#emission-emission_array) | Pollutant registry (CO₂, CH₄, NOx, …) | [§3.25](input-data.md#325-emissions) |
| `emission_zone_array` | [Emission zone](elements/emissions.md#emission-zone-emission_zone_array) | Scope of an emission price and / or cap | [§3.25](input-data.md#325-emissions) |
| `emission_source_array` | [Emission source](elements/emissions.md#emission-source-emission_source_array) | Emission rate of a generator into a zone | [§3.25](input-data.md#325-emissions) |
| `allowance_pool_array` | [Allowance pool](elements/emissions.md#allowance-pool-allowance_pool_array) | Bank of tradable allowances (cap-and-trade with banking) | [§3.25](input-data.md#325-emissions) |

### Gas network and LNG

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `gas_node_array` | [Gas node](elements/gas.md#gas-node-gas_node_array) | Gas balance node with squared pressure | [§3.27](input-data.md#327-gas-network) |
| `gas_supply_array` | [Gas supply](elements/gas.md#gas-supply-gas_supply_array) | Gas field, import or regasification injection | [§3.27](input-data.md#327-gas-network) |
| `gas_demand_array` | [Gas demand](elements/gas.md#gas-demand-gas_demand_array) | Non-power gas load with shedding cost | [§3.27](input-data.md#327-gas-network) |
| `gas_pipe_array` | [Gas pipe](elements/gas.md#gas-pipe-gas_pipe_array) | Weymouth pipe with optional line pack | [§3.27](input-data.md#327-gas-network) |
| `gas_compressor_array` | [Gas compressor](elements/gas.md#gas-compressor-gas_compressor_array) | Compressor station (gas-fired or electric drive) | [§3.27](input-data.md#327-gas-network) |
| `gas_turbine_array` | [Gas turbine](elements/gas.md#gas-turbine-gas_turbine_array) | Fuel link of a generator to a gas node | [§3.27](input-data.md#327-gas-network) |
| `lng_terminal_array` | [LNG terminal](elements/gas.md#lng-terminal-lng_terminal_array) | LNG tank with deliveries, send-out and generator fuel use | [§3.35](input-data.md#335-lng-terminal) |

### Energy carriers

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `thermal_node_array` | [Thermal node](elements/carriers.md#thermal-node-thermal_node_array) | Heat balance node | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `thermal_storage_array` | [Thermal storage](elements/carriers.md#thermal-storage-thermal_storage_array) | Heat storage (molten salt, sensible heat) | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `hydrogen_node_array` | [Hydrogen node](elements/carriers.md#hydrogen-node-hydrogen_node_array) | Hydrogen balance node | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `hydrogen_storage_array` | [Hydrogen storage](elements/carriers.md#hydrogen-storage-hydrogen_storage_array) | Hydrogen storage (cavern, tank) | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `hydrogen_demand_array` | [Hydrogen demand](elements/carriers.md#hydrogen-demand-hydrogen_demand_array) | Hydrogen offtake | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `ammonia_node_array` | [Ammonia node](elements/carriers.md#ammonia-node-ammonia_node_array) | Ammonia balance node | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `ammonia_storage_array` | [Ammonia storage](elements/carriers.md#ammonia-storage-ammonia_storage_array) | Ammonia tank | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `diesel_node_array` | [Diesel node](elements/carriers.md#diesel-node-diesel_node_array) | Diesel balance node (terminal, plant, rack) [m³] | [§3.38](input-data.md#338-diesel-carrier) |
| `diesel_tank_array` | [Diesel tank](elements/carriers.md#diesel-tank-diesel_tank_array) | Diesel tank (terminal, plant tank, cargo at berth) | [§3.38](input-data.md#338-diesel-carrier) |
| `diesel_route_array` | [Diesel route](elements/carriers.md#diesel-route-diesel_route_array) | Diesel transport between two diesel nodes (truck, pipeline, ship) | [§3.38](input-data.md#338-diesel-carrier) |
| `diesel_supply_array` | [Diesel supply](elements/carriers.md#diesel-supply-diesel_supply_array) | Diesel injection (ship arrivals, imports, refinery) | [§3.38](input-data.md#338-diesel-carrier) |
| `diesel_demand_array` | [Diesel demand](elements/carriers.md#diesel-demand-diesel_demand_array) | Non-power diesel offtake with optional shedding | [§3.38](input-data.md#338-diesel-carrier) |
| `diesel_generator_link_array` | [Diesel generator link](elements/carriers.md#diesel-generator-link-diesel_generator_link_array) | Generator fuel draw from a diesel node | [§3.38](input-data.md#338-diesel-carrier) |
| `fuel_oil_node_array` | [Fuel oil node](elements/carriers.md#fuel-oil-node-fuel_oil_node_array) | Fuel oil (búnker / IFO) balance node [m³] — experimental | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_tank_array` | [Fuel oil tank](elements/carriers.md#fuel-oil-tank-fuel_oil_tank_array) | Fuel oil tank (terminal, plant tank) | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_route_array` | [Fuel oil route](elements/carriers.md#fuel-oil-route-fuel_oil_route_array) | Fuel oil transport between two fuel oil nodes | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_supply_array` | [Fuel oil supply](elements/carriers.md#fuel-oil-supply-fuel_oil_supply_array) | Fuel oil injection (ship arrivals, imports) | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_demand_array` | [Fuel oil demand](elements/carriers.md#fuel-oil-demand-fuel_oil_demand_array) | Non-power fuel oil offtake with optional shedding | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_generator_link_array` | [Fuel oil generator link](elements/carriers.md#fuel-oil-generator-link-fuel_oil_generator_link_array) | Generator fuel draw from a fuel oil node | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `coal_grade_array` | [Coal grade](elements/carriers.md#coal-grade-coal_grade_array) | Coal quality: heating value, sulfur, emission factors per t | [§3.39](input-data.md#339-coal-carrier) |
| `coal_node_array` | [Coal node](elements/carriers.md#coal-node-coal_node_array) | Coal balance node of one grade (port, yard, plant) [t] | [§3.39](input-data.md#339-coal-carrier) |
| `coal_stockpile_array` | [Coal stockpile](elements/carriers.md#coal-stockpile-coal_stockpile_array) | Coal yard (cancha de acopio) [t] | [§3.39](input-data.md#339-coal-carrier) |
| `coal_route_array` | [Coal route](elements/carriers.md#coal-route-coal_route_array) | Coal transport between two nodes of one grade (conveyor, rail, truck, ship) | [§3.39](input-data.md#339-coal-carrier) |
| `coal_supply_array` | [Coal supply](elements/carriers.md#coal-supply-coal_supply_array) | Coal injection (ship arrivals, rail, mine) | [§3.39](input-data.md#339-coal-carrier) |
| `coal_demand_array` | [Coal demand](elements/carriers.md#coal-demand-coal_demand_array) | Non-power coal offtake with optional shedding | [§3.39](input-data.md#339-coal-carrier) |
| `coal_generator_link_array` | [Coal generator link](elements/carriers.md#coal-generator-link-coal_generator_link_array) | Generator coal draw, grade blend at the burner | [§3.39](input-data.md#339-coal-carrier) |
| `firewood_node_array` | [Firewood node](elements/carriers.md#firewood-node-firewood_node_array) | Firewood (leña) balance node [t/h] | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `firewood_supply_array` | [Firewood supply](elements/carriers.md#firewood-supply-firewood_supply_array) | Priced firewood supply with optional cap | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `firewood_demand_array` | [Firewood demand](elements/carriers.md#firewood-demand-firewood_demand_array) | Firewood offtake, fail-priced or elastic | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `firewood_generator_link_array` | [Firewood generator link](elements/carriers.md#firewood-generator-link-firewood_generator_link_array) | Biomass plant firewood draw | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `lpg_node_array` | [LPG node](elements/carriers.md#lpg-node-lpg_node_array) | LPG balance node [t/h] | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `lpg_supply_array` | [LPG supply](elements/carriers.md#lpg-supply-lpg_supply_array) | Priced LPG supply with optional cap | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `lpg_demand_array` | [LPG demand](elements/carriers.md#lpg-demand-lpg_demand_array) | LPG offtake, fail-priced or elastic | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `kerosene_node_array` | [Kerosene node](elements/carriers.md#kerosene-node-kerosene_node_array) | Kerosene balance node [m³/h] | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `kerosene_supply_array` | [Kerosene supply](elements/carriers.md#kerosene-supply-kerosene_supply_array) | Priced kerosene supply with optional cap | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `kerosene_demand_array` | [Kerosene demand](elements/carriers.md#kerosene-demand-kerosene_demand_array) | Kerosene offtake, fail-priced or elastic | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `thermal_demand_array` | [Thermal demand](elements/carriers.md#thermal-demand-thermal_demand_array) | Useful-heat demand of a heat node, fail-priced or elastic | [§3.40](input-data.md#340-thermal-use-fuels-and-useful-heat) |
| `carrier_converter_array` | [Carrier converter](elements/carriers.md#carrier-converter-carrier_converter_array) | One-stage conversion between carriers and electricity | [§3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `commodity_node_array` | [Commodity node](elements/carriers.md#commodity-node-commodity_node_array) | Balance node of a fuel or energy service | [§3.41](input-data.md#341-commodities-and-carrier-processes-osemosys-style) |
| `commodity_storage_array` | [Commodity storage](elements/carriers.md#commodity-storage-commodity_storage_array) | Stock of a commodity (tank, reservoir, stockpile) | [§3.41](input-data.md#341-commodities-and-carrier-processes-osemosys-style) |
| `commodity_demand_array` | [Commodity demand](elements/carriers.md#commodity-demand-commodity_demand_array) | Demand for a fuel or service (rate or annual energy) | [§3.41](input-data.md#341-commodities-and-carrier-processes-osemosys-style) |
| `carrier_process_array` | [Carrier process](elements/carriers.md#carrier-process-carrier_process_array) | Technology with any inputs and outputs, modes, capacity and vintages | [§3.41](input-data.md#341-commodities-and-carrier-processes-osemosys-style) |
| `fuel_oil_node_array` | [Fuel oil node](elements/carriers.md#fuel-oil-node-fuel_oil_node_array) | Fuel oil N°6 balance node (refinery, port, plant day-tank) [m³] | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_tank_array` | [Fuel oil tank](elements/carriers.md#fuel-oil-tank-fuel_oil_tank_array) | Heated fuel-oil tank (refinery, port, power-plant tank) [m³] | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_route_array` | [Fuel oil route](elements/carriers.md#fuel-oil-route-fuel_oil_route_array) | Heated fuel-oil transport between two fuel-oil nodes [m³/h] | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_supply_array` | [Fuel oil supply](elements/carriers.md#fuel-oil-supply-fuel_oil_supply_array) | Fuel-oil injection (refinery, imports, scheduled ship cargoes) [m³/h] | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_demand_array` | [Fuel oil demand](elements/carriers.md#fuel-oil-demand-fuel_oil_demand_array) | Non-power fuel-oil offtake with optional shedding [m³/h] | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `fuel_oil_generator_link_array` | [Fuel oil generator link](elements/carriers.md#fuel-oil-generator-link-fuel_oil_generator_link_array) | Generator fuel-oil draw (heat rate or fuel curve) and emissions | [§3.42](input-data.md#342-fuel-oil-carrier) |
| `operating_map_array` | [Operating map](elements/carriers.md#operating-map-operating_map_array) | Table of conversion values over state axes bound to a process's flow ratios | [§3.44](input-data.md#344-operating-map) |

### User constraints and coupling

| Array | Element | What it represents | Input |
|-------|---------|--------------------|-------|
| `user_param_array` | [User parameter](elements/constraints.md#user-parameter-user_param_array) | Named constant for user constraints | [§3.22](input-data.md#322-user-parameter) |
| `user_set_array` | [User set](elements/constraints.md#user-set-user_set_array) | Numeric AMPL set (operating-map axis grid) | [§3.45](input-data.md#345-ampl-numeric-sets-and-tables) |
| `user_table_array` | [User table](elements/constraints.md#user-table-user_table_array) | Multi-dimensional AMPL param (operating-map data, `interp()`) | [§3.45](input-data.md#345-ampl-numeric-sets-and-tables) |
| `decision_variable_array` | [Decision variable](elements/constraints.md#decision-variable-decision_variable_array) | Free LP column with bounds, cost and scope | [§3.34](input-data.md#334-decision-variables-and-user-models) |
| `user_constraint_array` | [User constraint](elements/constraints.md#user-constraint-user_constraint_array) | Linear constraint written in PAMPL | [§3.19](input-data.md#319-user-constraint) |
| `user_model_array` | [User model](elements/constraints.md#user-model-user_model_array) | Bundle of decision variables and user constraints | [§3.34](input-data.md#334-decision-variables-and-user-models) |
| `future_cost_array` | [Future cost](elements/constraints.md#future-cost-future_cost_array) | End-of-horizon cost-to-go from boundary cuts | [§3.26](input-data.md#326-future-cost) |

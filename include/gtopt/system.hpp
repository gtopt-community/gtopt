/**
 * @file      system.hpp
 * @brief     Header of System class
 * @date      Wed Mar 19 21:59:12 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the System class, which contains all the physical
 * elements of the power system: buses, generators, demands, lines, storage,
 * reserves, and hydro components.
 *
 * ### Element categories
 *
 * | Category | Elements |
 * |----------|---------|
 * | Electrical network | Bus, Generator, Demand, Line |
 * | Profiles | GeneratorProfile, DemandProfile |
 * | Energy storage | Battery, Converter |
 * | Reserve | ReserveZone, ReserveProvision |
 * | Hydro cascade | Junction, Waterway, Flow, Reservoir, ReservoirSeepage,
 * ReservoirDischargeLimit, Turbine |
 */

#pragma once

#include <gtopt/allowance_pool.hpp>
#include <gtopt/ammonia_node.hpp>
#include <gtopt/ammonia_storage.hpp>
#include <gtopt/battery.hpp>
#include <gtopt/bus.hpp>
#include <gtopt/capacitor.hpp>
#include <gtopt/capacity_profile.hpp>
#include <gtopt/carrier_converter.hpp>
#include <gtopt/carrier_process.hpp>
#include <gtopt/coal_demand.hpp>
#include <gtopt/coal_generator_link.hpp>
#include <gtopt/coal_grade.hpp>
#include <gtopt/coal_node.hpp>
#include <gtopt/coal_route.hpp>
#include <gtopt/coal_stockpile.hpp>
#include <gtopt/coal_supply.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commodity_demand.hpp>
#include <gtopt/commodity_node.hpp>
#include <gtopt/commodity_storage.hpp>
#include <gtopt/contingency.hpp>
#include <gtopt/converter.hpp>
#include <gtopt/datacenter.hpp>
#include <gtopt/decision_variable.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/demand_profile.hpp>
#include <gtopt/diesel_demand.hpp>
#include <gtopt/diesel_generator_link.hpp>
#include <gtopt/diesel_node.hpp>
#include <gtopt/diesel_route.hpp>
#include <gtopt/diesel_supply.hpp>
#include <gtopt/diesel_tank.hpp>
#include <gtopt/element_origin.hpp>
#include <gtopt/emission.hpp>
#include <gtopt/emission_source.hpp>
#include <gtopt/emission_zone.hpp>
#include <gtopt/firewood_demand.hpp>
#include <gtopt/firewood_generator_link.hpp>
#include <gtopt/firewood_node.hpp>
#include <gtopt/firewood_supply.hpp>
#include <gtopt/flow.hpp>
#include <gtopt/flow_right.hpp>
#include <gtopt/flowgate.hpp>
#include <gtopt/fuel.hpp>
#include <gtopt/fuel_group.hpp>
#include <gtopt/fuel_oil_demand.hpp>
#include <gtopt/fuel_oil_generator_link.hpp>
#include <gtopt/fuel_oil_node.hpp>
#include <gtopt/fuel_oil_route.hpp>
#include <gtopt/fuel_oil_supply.hpp>
#include <gtopt/fuel_oil_tank.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/gas_compressor.hpp>
#include <gtopt/gas_demand.hpp>
#include <gtopt/gas_node.hpp>
#include <gtopt/gas_pipe.hpp>
#include <gtopt/gas_supply.hpp>
#include <gtopt/gas_turbine.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/generator_profile.hpp>
#include <gtopt/hydrogen_demand.hpp>
#include <gtopt/hydrogen_node.hpp>
#include <gtopt/hydrogen_storage.hpp>
#include <gtopt/inertia_provision.hpp>
#include <gtopt/inertia_zone.hpp>
#include <gtopt/junction.hpp>
#include <gtopt/kerosene_demand.hpp>
#include <gtopt/kerosene_node.hpp>
#include <gtopt/kerosene_supply.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_commitment.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lpg_demand.hpp>
#include <gtopt/lpg_node.hpp>
#include <gtopt/lpg_supply.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/operation_table.hpp>
#include <gtopt/plant.hpp>
#include <gtopt/pump.hpp>
#include <gtopt/reliability_zone.hpp>
#include <gtopt/reserve_market.hpp>
#include <gtopt/reserve_provision.hpp>
#include <gtopt/reserve_zone.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/reservoir_discharge_limit.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_seepage.hpp>
#include <gtopt/simple_commitment.hpp>
#include <gtopt/thermal_demand.hpp>
#include <gtopt/thermal_node.hpp>
#include <gtopt/thermal_storage.hpp>
#include <gtopt/turbine.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/user_model.hpp>
#include <gtopt/user_param.hpp>
#include <gtopt/user_table.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/volume_right.hpp>
#include <gtopt/waterway.hpp>

namespace gtopt
{

/**
 * @brief Complete physical power system model
 *
 * Contains all component arrays that define the electrical network and
 * hydro cascade system. Multiple System objects can be merged with
 * `System::merge()`, allowing the system to be split across JSON files.
 */
struct System
{
  Name name {};  ///< System name (used in output filenames)
  String version {};  ///< Optional schema version string

  // ── Electrical network ──────────────────────────────────────────────────
  Array<Bus> bus_array {};  ///< Electrical buses (nodes)
  Array<Demand> demand_array {};  ///< Electrical demands (loads)
  Array<Generator> generator_array {};  ///< Generation units
  Array<Line> line_array {};  ///< Transmission lines

  // ── Time-varying profiles ───────────────────────────────────────────────
  Array<GeneratorProfile>
      generator_profile_array {};  ///< Capacity-factor profiles for generators
  Array<DemandProfile>
      demand_profile_array {};  ///< Load-shape profiles for demands
  /// Unified kind-tagged capacity-factor profiles (Commit 1 of the
  /// legacy → unified migration).  Parses from `"capacity_profile_array"` in
  /// JSON; per-owner-kind dispatch via `CapacityProfile::owner_kind`.
  Array<CapacityProfile> capacity_profile_array {};

  // ── Data centers (investable demand with token revenue) ─────────────────
  /// AI data center sites: GPU cohorts (expanded into sink Demands by
  /// `expand_datacenters()`), facility envelope and token market.
  Array<DataCenter> datacenter_array {};

  // ── Energy storage ──────────────────────────────────────────────────────
  Array<Battery> battery_array {};  ///< Battery energy storage systems
  /// Shunt capacitor banks (LinDistFlow reactive support).
  Array<Capacitor> capacitor_array {};
  Array<Converter>
      converter_array {};  ///< Battery ↔ generator/demand couplings

  // ── Thermal carrier (CSP / district-heat) ────────────────────────────────
  Array<ThermalNode>
      thermal_node_array {};  ///< Carrier-tagged balance nodes (MW_th).
  Array<ThermalStorage>
      thermal_storage_array {};  ///< Molten-salt / sensible-heat TES peers
                                 ///< of ``Battery`` on ``StorageLP<>``.

  // ── Hydrogen carrier (electrolyser / fuel cell / salt cavern) ────────────
  Array<HydrogenNode>
      hydrogen_node_array {};  ///< Carrier-tagged balance nodes (MWh_LHV).
  Array<HydrogenStorage>
      hydrogen_storage_array {};  ///< Salt cavern / LH₂ / LOHC peers of
                                  ///< ``Battery`` on ``StorageLP<>``.
  Array<HydrogenDemand>
      hydrogen_demand_array {};  ///< Hydrogen offtakes (sinks) with
                                 ///< optional per-stage energy targets.

  // ── Ammonia carrier (long-term H₂ via Haber-Bosch / cracker) ─────────────
  Array<AmmoniaNode>
      ammonia_node_array {};  ///< Carrier-tagged balance nodes (MWh_LHV).
  Array<AmmoniaStorage>
      ammonia_storage_array {};  ///< Refrigerated NH₃ tanks; canonical
                                 ///< seasonal-storage carrier.

  // ── Diesel carrier (m³): terminals, tanks, trucks, ships, burners ───────
  Array<DieselNode> diesel_node_array {};  ///< Diesel balance nodes [m³/h].
  Array<DieselTank> diesel_tank_array {};  ///< Terminal / plant tanks [m³].
  Array<DieselRoute>
      diesel_route_array {};  ///< Truck / pipeline / ship routes [m³/h].
  Array<DieselSupply>
      diesel_supply_array {};  ///< Ship arrivals, imports, refineries.
  Array<DieselDemand>
      diesel_demand_array {};  ///< Non-power offtake (transport, heat, …).
  Array<DieselGeneratorLink>
      diesel_generator_link_array {};  ///< Generators burning node diesel.

  // ── Fuel-oil carrier (m³, heated): refineries, tanks, tankers, burners ──
  Array<FuelOilNode>
      fuel_oil_node_array {};  ///< Fuel-oil balance nodes [m³/h].
  Array<FuelOilTank>
      fuel_oil_tank_array {};  ///< Heated tanks (refinery, port, plant) [m³].
  Array<FuelOilRoute>
      fuel_oil_route_array {};  ///< Tanker truck / pipeline / ship [m³/h].
  Array<FuelOilSupply>
      fuel_oil_supply_array {};  ///< Refinery output, imports, ship arrivals.
  Array<FuelOilDemand>
      fuel_oil_demand_array {};  ///< Non-power offtake (industry, marine).
  Array<FuelOilGeneratorLink>
      fuel_oil_generator_link_array {};  ///< Generators burning fuel oil.

  // ── Coal carrier (t): grades, ports, yards, conveyors, burners ─────────
  Array<CoalGrade> coal_grade_array {};  ///< Grades (HV, sulfur, EF/t).
  Array<CoalNode> coal_node_array {};  ///< Coal balance nodes [t/h].
  Array<CoalStockpile> coal_stockpile_array {};  ///< Port / plant yards [t].
  Array<CoalRoute>
      coal_route_array {};  ///< Conveyor / rail / truck routes [t/h].
  Array<CoalSupply> coal_supply_array {};  ///< Ship arrivals, rail, mines.
  Array<CoalDemand> coal_demand_array {};  ///< Non-power offtake (cement, …).
  Array<CoalGeneratorLink>
      coal_generator_link_array {};  ///< Generators burning coal.

  // ── Thermal-use fuels and useful heat (an internal design note) ──
  Array<FirewoodNode> firewood_node_array {};  ///< Firewood nodes [t/h].
  Array<FirewoodSupply> firewood_supply_array {};  ///< Priced supply [t/h].
  Array<FirewoodDemand> firewood_demand_array {};  ///< Offtake (elastic).
  Array<FirewoodGeneratorLink>
      firewood_generator_link_array {};  ///< Biomass plants on firewood.
  Array<LpgNode> lpg_node_array {};  ///< LPG nodes [t/h].
  Array<LpgSupply> lpg_supply_array {};  ///< Priced supply [t/h].
  Array<LpgDemand> lpg_demand_array {};  ///< Offtake (elastic).
  Array<KeroseneNode> kerosene_node_array {};  ///< Kerosene nodes [m³/h].
  Array<KeroseneSupply> kerosene_supply_array {};  ///< Priced supply.
  Array<KeroseneDemand> kerosene_demand_array {};  ///< Offtake (elastic).
  Array<ThermalDemand>
      thermal_demand_array {};  ///< Useful-heat demand of a heat node.

  // ── Multi-carrier converters (electrolyser, fuel cell, HB, cracker, …) ──
  Array<CarrierConverter>
      carrier_converter_array {};  ///< One-stage flow converters between
                                   ///< any two carrier-typed balance nodes.

  // ── Generic commodities (energy-system models: fuels, services) ─────────
  Array<CommodityNode>
      commodity_node_array {};  ///< Balance nodes of generic commodities.
  Array<CommodityStorage>
      commodity_storage_array {};  ///< Stocks of a commodity (StorageLP<>).
  Array<CommodityDemand>
      commodity_demand_array {};  ///< Exogenous withdrawals of a commodity.
  Array<CarrierProcess>
      carrier_process_array {};  ///< Multi-input / multi-output technologies
  /// State-dependent conversion tables bound to a host process
  /// (`OperatingMap`, an internal design note).
  Array<OperatingMap> operating_map_array {};
  ///< (OSeMOSYS TECHNOLOGY, TIMES process).

  // ── CO₂ / pollutant allowance pools (cap-and-trade) ─────────────────────
  Array<AllowancePool>
      allowance_pool_array {};  ///< Tradable emission-allowance pools
                                ///< (EU ETS / California C&T / RGGI).
                                ///< Banking + free allocation today;
                                ///< auction (Phase 4) + EmissionZone
                                ///< coupling (Phase 3) come later.

  // ── Fuel storage ────────────────────────────────────────────────────────
  Array<LngTerminal> lng_terminal_array {};  ///< LNG storage terminals

  // ── Natural-gas network (radial, squared-pressure LP) ───────────────────
  Array<GasNode> gas_node_array {};  ///< Nodes: π = p² + gas balance
  Array<GasSupply> gas_supply_array {};  ///< Fields / imports / regas
  Array<GasDemand> gas_demand_array {};  ///< Gas loads with shedding
  Array<GasPipe> gas_pipe_array {};  ///< Weymouth pipes (+ line pack)
  Array<GasCompressor> gas_compressor_array {};  ///< Compressor stations
  Array<GasTurbine> gas_turbine_array {};  ///< Generator fuel-gas links

  // ── Reserve modeling ────────────────────────────────────────────────────
  Array<ReserveZone>
      reserve_zone_array {};  ///< Spinning-reserve requirement zones
  Array<ReserveProvision>
      reserve_provision_array {};  ///< Generator → reserve zone links
  Array<ReserveMarket>
      reserve_market_array {};  ///< Day-ahead reserve auctions (offer
                                ///< books) on the zones above

  // ── Fuels ──────────────────────────────────────────────────────────────
  /// Time-schedulable fuel price + combustion / upstream emission
  /// factors referenced by `Generator.fuel`.  See `fuel.hpp`.
  Array<Fuel> fuel_array {};

  // ── Emissions (pollutants) ─────────────────────────────────────────────
  /// First-class pollutant entities (e.g. `co2`, `so2`, `nox`).  Carry
  /// optional per-stage `price` (tax / permit cost in $/ton) and `cap`
  /// (tons / stage, soft constraint with `cap_cost` slack).  Passive in
  /// Commit 1 — wiring of cap row and price coefficient lands in
  /// Commit 4 alongside the per-fuel `emission_factors[]` table on
  /// `Fuel`.  See `emission.hpp`.
  Array<Emission> emission_array {};

  /// Constraint-owning zones (cap / soft-cap / price) for each
  /// pollutant.  Always builds a per-(scenario, stage, block)
  /// production column + balance row aggregating all
  /// `EmissionSource` rows pointing at this zone.  Mirrors
  /// `InertiaZone` / `ReserveZone`.  Passive in Commit 2 — see
  /// `emission_zone.hpp`.
  Array<EmissionZone> emission_zone_array {};

  /// Generator → EmissionZone bridge rows.  Each row says "this
  /// generator contributes `rate` tons / MWh of dispatch to this
  /// zone's balance".  Also accepted inline on
  /// `Generator.emissions[]` and expanded here by
  /// `System::expand_emission_sources()`.  Mirrors `InertiaProvision`
  /// / `ReserveProvision`.  Passive in Commit 2 — see
  /// `emission_source.hpp`.
  Array<EmissionSource> emission_source_array {};

  // ── Unit commitment ────────────────────────────────────────────────────
  Array<Commitment>
      commitment_array {};  ///< Generator unit commitment parameters
  Array<SimpleCommitment>
      simple_commitment_array {};  ///< Simplified dispatch commitments

  // ── Optimal transmission switching (OTS, issue #509) ───────────────────
  /// Per-line OTS opt-in records.  Presence of a LineCommitment row
  /// marks the referenced Line as a switching candidate (binary
  /// ``u_l ∈ {0, 1}`` decided by the MIP); absence keeps the line as
  /// pure-LP continuous flow.  See ``line_commitment.hpp`` for the
  /// per-record field set and ``LineCommitmentLP`` for the LP
  /// formulation (capacity gating + KVL big-M disjunction).
  ///
  /// Rejected on the SDDP / cascade methods at
  /// ``validate_planning.cpp`` time per issue #509 §"Why monolithic
  /// only, not SDDP".
  Array<LineCommitment> line_commitment_array {};

  /// Branch contingencies (N-1 / N-k outage sets) checked by
  /// `model_options.contingency_mode` (`report` / `preventive`).  Inert
  /// with the default `contingency_mode = "off"`.  See
  /// ``contingency.hpp``.
  Array<Contingency> contingency_array {};

  /// Joint limits on the signed sum of several line flows (corridor and
  /// area transfer limits).  See ``flowgate.hpp``.
  Array<Flowgate> flowgate_array {};

  /// Daily caps on the burn of several fuels that share one supply.  See
  /// ``fuel_group.hpp``.
  Array<FuelGroup> fuel_group_array {};

  // ── Inertia modeling ───────────────────────────────────────────────────
  Array<InertiaZone>
      inertia_zone_array {};  ///< System inertia requirement zones
  Array<InertiaProvision>
      inertia_provision_array {};  ///< Generator → inertia zone links
  Array<ReliabilityZone>
      reliability_zone_array {};  ///< Distribution reliability indices

  // ── Hydro cascade ───────────────────────────────────────────────────────
  Array<Junction> junction_array {};  ///< Hydraulic nodes
  Array<Waterway> waterway_array {};  ///< Water channels between junctions
  Array<Flow> flow_array {};  ///< Exogenous inflows / mandatory releases
  Array<Reservoir> reservoir_array {};  ///< Water storage reservoirs
  Array<ReservoirSeepage>
      reservoir_seepage_array {};  ///< Waterway → reservoir seepage links
  Array<ReservoirDischargeLimit>
      reservoir_discharge_limit_array {};  ///< Volume-dependent discharge
                                           ///< limits
  Array<Turbine> turbine_array {};  ///< Hydro turbines (waterway → generator)
  Array<Pump> pump_array {};  ///< Hydro pumps (demand → waterway upstream)
  Array<ReservoirProductionFactor>
      reservoir_production_factor_array {};  ///< Volume-dependent turbine
                                             ///< efficiency

  // ── Water rights (NOT part of hydro topology) ───────────────────────────
  Array<FlowRight> flow_right_array {};  ///< Flow-based water rights (m³/s)
  Array<VolumeRight>
      volume_right_array {};  ///< Volume-based water rights (hm³)
  Array<OperationTable>
      operation_table_array {};  ///< Values set between stages from the state

  // ── User parameters and constraints ─────────────────────────────────────
  Array<UserParam> user_param_array {};  ///< Named parameters for constraints
  Array<UserSet> user_set_array {};  ///< Numeric sets (PAMPL `set S := ...`)
  /// Multi-dimensional params (PAMPL `param p{S1, S2}`, `table ... IN`)
  Array<UserTable> user_table_array {};
  Array<DecisionVariable>
      decision_variable_array {};  ///< Free continuous decision vars referenced
                                   ///< by user constraints (PLEXOS DV maps
                                   ///< here)
  Array<FutureCost>
      future_cost_array {};  ///< Cost-to-go (FCF / α) planning elements
  Array<Plant>
      plant_array {};  ///< Plant primitive: groups generator config variants
                       ///< (combined-cycle TGA/TGB/TV, fuel-band families)
                       ///< and emits Σ-capacity / Σ-commit / Σ-uniq rows
                       ///< natively (replaces PlantCap_* / *_Uniq UCs)
  Array<UserConstraint>
      user_constraint_array {};  ///< User-defined LP constraints
  Array<UserModel>
      user_model_array {};  ///< Self-contained AMPL model fragments (bundled
                            ///< user vars + constraints, captured to
                            ///< output/UserModel/<tag>/...)
  OptName
      user_constraint_file {};  ///< External JSON/PAMPL file with constraints
  std::vector<Name>
      user_constraint_files {};  ///< Multiple external constraint files
  /// System fragment files (planning JSONs, usually `{"system": {...}}`)
  /// merged into the case right after the file that names them, as if
  /// they followed it on the command line.  A relative entry is resolved
  /// against the directory of the naming file first, then as a planning
  /// file (`options.input_directory`).  Lets one case file pull in the
  /// self-contained fragments of an optional model (an irrigation
  /// agreement: `laja_water_rights.json`), which a cascade level can then
  /// drop with `exclude_files`.
  std::vector<Name> system_files {};

  /// Internal (not JSON): the case file each loaded element came from
  /// (`element_origin.hpp`); read by the cascade level file filter.
  ElementOrigins element_origins {};

  /**
   * @brief Merges another system into this one
   *
   * This is a unified template method that handles both lvalue and rvalue
   * references. When merging from an rvalue reference, move semantics are used
   * automatically.
   *
   * @tparam T System reference type (can be lvalue or rvalue reference)
   * @param sys The system to merge from (will be moved from if it's an rvalue)
   * @return Reference to this system after merge
   */

  void merge(System&& sys);

  /**
   * @brief Largest finite positive per-demand curtailment price [USD/MWh]
   *
   * Scans the inline `Demand.fcost` schedules (scalar or per-(stage,
   * block) arrays) and the `Demand.fail_segments` costs of every demand
   * that is not `forced`.  File-backed schedules are not read.  Returns 0
   * when no demand carries a positive price.  Feeds
   * `PlanningOptionsLP::system_voll()` when the global `demand_fail_cost`
   * is not positive.
   */
  [[nodiscard]] double max_demand_fail_price() const;

  /**
   * @brief Expands unified battery definitions into separate elements
   *
   * For each Battery that has the optional `bus` field set, this method
   * auto-generates:
   * - A Generator for the discharge path (name = battery.name + "_gen")
   * - A Demand for the charge path (name = battery.name + "_dem")
   * - A Converter linking battery, generator, and demand
   *   (name = battery.name + "_conv")
   *
   * ### Standalone battery (bus only)
   * Both the discharge Generator and charge Demand are connected to the
   * external `bus`. This is the default mode.
   *
   * ### Generation-coupled battery (bus + source_generator)
   * When `source_generator` is also set, an internal bus is created
   * (name = battery.name + "_int_bus"):
   * - The discharge Generator connects to the external `bus`
   * - The charge Demand connects to the internal bus
   * - The source generator's `bus` is set to the internal bus
   *
   * After expansion, both `bus` and `source_generator` fields on the battery
   * are cleared so that re-expansion is idempotent.
   *
   * ### Battery-mode commitments
   * A Commitment with `battery` (+ `mode`) is resolved to the battery's
   * discharge Generator (`mode = "discharge"`, default) or charge Demand
   * (`mode = "charge"`); this works for unified batteries (expanded here)
   * and for multi-element batteries (through their Converter).  An
   * explicit discharge-mode Commitment replaces the synthesised
   * `uc_<bat>_gen` (see `synthetic_commitment` for when that exists).  The mode
   * floor (`pmin_discharge` / `pmin_charge`) becomes the commitment `pmin` when
   * the commitment leaves it unset.
   *
   * @param uniform_commitment  `model_options.battery_commitment_model =
   *   "commitment"`: `Battery.commitment = true` expands to two binary
   *   Commitments (`uc_<bat>_gen` discharge, `uc_<bat>_dem` charge)
   *   instead of the Converter's own `u_charge` binary (default false =
   *   the legacy expansion).
   *
   * @param default_flow_mode  `model_options.battery_flow_mode` (unset =
   *   `split`).  A battery whose effective mode (its own `flow_mode`,
   *   else this) is `single` is NOT expanded: BatteryLP injects its one
   *   signed flow column straight into the `bus` balance, so it keeps its
   *   `bus` and gets no Generator / Demand / Converter / Commitment.
   *
   * @param synthetic_commitment  legacy always-on battery commitment
   *   (`model_options.battery_commitment_synthetic`, effective only under
   *   `method = monolithic`): synthesise the LP-relaxed `uc_<bat>_gen`
   *   for EVERY battery.  Default false: the discharge Commitment
   *   `uc_<bat>_gen` exists only when the modeller asks for battery
   *   commitment — `Battery.commitment = true`, or an explicit
   *   charge-mode Commitment of the battery (whose charge / discharge
   *   exclusivity needs the discharge status); an explicit
   *   discharge-mode Commitment replaces it.  A plain battery gets no
   *   commitment columns or rows.
   *
   * This is called automatically by PlanningLP before LP construction.
   */
  void expand_batteries(bool uniform_commitment = false,
                        const OptName& default_flow_mode = {},
                        bool synthetic_commitment = false);

  /**
   * @brief Extracts inline reservoir constraints into flat system arrays
   *
   * For each Reservoir with non-empty `seepage`, `discharge_limit`, or
   * `production_factor` inline arrays, this method moves entries into the
   * corresponding system-level arrays (reservoir_seepage_array, etc.),
   * auto-generating uids and setting the `reservoir` field from the parent.
   *
   * After extraction, the inline arrays on each Reservoir are cleared so
   * that re-expansion is idempotent.
   */
  void expand_reservoir_constraints();

  /**
   * @brief Synthesise one sink Demand per DataCenter GPU cohort
   *
   * Cohort `c` of data center `dc` becomes the Demand `<dc>_<c>` at
   * `dc.bus` with `type: "datacenter"`, `sink_price: 0` and the
   * cohort's expansion / annuity / `lifetime` fields (`active` is the
   * data center's when the cohort has none).  `DataCenterLP` then
   * reads those loads.  Idempotent: a Demand of that name that already
   * exists is kept as is.
   */
  void expand_datacenters();

  /**
   * @brief Prepare every OperatingMap for the LP (idempotent).
   *
   * - Copies the data of AMPL params (`MapValue::param`, `"param:NAME"`
   *   into `user_table_array`) into the map's inline `points`, checking
   *   units, dimensions and that every value param has the same keys;
   *   checks the points against declared axis grids (`"set:NAME"`).
   * - `fixed`: writes value(reference) × factor into the bound host
   *   flow ratios.
   * - `modes`: replaces the single-mode host's flows by one copy per
   *   choice tuple (mode k = tuple k, `map_choice_tuples` order), the
   *   bound ratios taken from the table.
   * - `indexed`: nothing (`OperatingMapLP` gives per-block ratios).
   *
   * @param override_mode `model_options.operating_map_mode`.
   * @throws std::invalid_argument naming the map on any input error.
   */
  void expand_operating_maps(const OptName& override_mode = {});

  /**
   * @brief Move inline `Generator.emissions[]` entries into the flat
   *        `emission_source_array`, stamping `generator = <this gen>`
   *        and auto-allocating uids/names where missing.
   *
   * Mirrors `expand_reservoir_constraints()` / `expand_batteries()` —
   * the inline JSON form is user ergonomics; the LP iterates the
   * top-level flat array.  Idempotent: a second call sees empty
   * `Generator.emissions` and is a no-op.
   *
   * Called from PlanningLP setup alongside the other expand methods.
   */
  void expand_emission_sources();

  /**
   * @brief Auto-fold the legacy single-pollutant
   * `Fuel.combustion_emission_factor` and `Fuel.upstream_emission_factor` (both
   * CO₂-only) into the new multi-pollutant `Fuel.emission_factors[]` table.
   *
   * For each fuel with either legacy field set: synthesize (or update)
   * a `FuelEmissionFactor` row keyed by the CO₂ `Emission` (creating
   * the CO₂ tag if absent).  Both legacy fields are cleared so a
   * second call is a no-op.  Mirrors `fold_legacy_emission_rate()`.
   */
  void fold_legacy_fuel_emission_factors();

  /**
   * @brief Synthesize `EmissionSource` rows from
   *        `Generator.fuel × Generator.heat_rate × Fuel.emission_factors[]`.
   *
   * For each `Generator` with `fuel` + scalar `heat_rate` set, for
   * each entry in the referenced `Fuel.emission_factors[]`, for each
   * `EmissionZone` covering that pollutant: append an
   * `EmissionSource{rate = heat_rate × factor.combustion,
   *                  upstream_rate = heat_rate × factor.upstream}`
   * row to `emission_source_array`.  The synthesized row name is
   * `<gen>_<pollutant>_via_fuel`.
   *
   * Time-varying heat_rate (vector / FileSched) and piecewise
   * `heat_rate_segments` get a FUEL-basis row instead:
   * `EmissionSource{fuel_rate = heat_content × factor.combustion,
   *                  upstream_fuel_rate = heat_content × factor.upstream}`
   * which the LP applies to the generator's fuel-burn legs (per-block
   * heat rate, or the convex piecewise burn including the heat-rate
   * slack columns) — exact for any heat-rate shape.  Generators with
   * `fuel_per_block` are still skipped (WARN).  Time-varying fuel factors and
   * `heat_content` collapse to their scalar arm (0 when non-scalar).
   * Idempotent on the scalar path: a re-run produces the same rows
   * with the same auto-generated names, so duplicates would collide
   * and skip.
   *
   * Mirrors `expand_emission_sources()` (the inline-on-generator
   * unwrap) — both produce the same flat `emission_source_array`
   * that the LP layer iterates.
   */
  void expand_fuel_emission_sources();

  /**
   * @brief Synthesize the `EmissionSource` rows of the carrier generator
   *        links (diesel / coal fuel chains).
   *
   * One source per (link, pollutant, covering zone) whose pollutant has
   * a factor in the link's `fuel` or, for coal, in the grade of one of
   * its nodes.  The source carries `diesel_generator_link` /
   * `coal_generator_link`; `EmissionSourceLP` reads the link's draw legs
   * with their factors (per grade for a coal blend).  Idempotent (skips
   * names already present).
   */
  void expand_link_emission_sources();

  /**
   * @brief Auto-fold the legacy `Generator.emission_rate` (scalar
   *        per-MWh CO₂ rate) into a synthetic CO₂ `Emission` +
   *        `EmissionZone` + `EmissionSource` triple, then clear the
   *        legacy field on the generator.
   *
   * For each `Generator` with a non-null scalar `emission_rate`:
   *   - If no `Emission{name="co2"}` exists, create one.
   *   - If no `EmissionZone` covers that pollutant, create
   *     `EmissionZone{name="default_co2", emissions=[{co2, 1.0}]}`
   *     (pure-reporting zone — no cap, no price).
   *   - Append an `EmissionSource{generator: <this>, zone:
   *     default_co2_zone, emission: co2, rate: emission_rate}`.
   *
   * Vector and FileSched legacy factors are NOT downgraded (warning
   * emitted and field left untouched); the user should migrate them
   * manually to the new schema.  Idempotent on already-folded
   * generators (skips when `emission_rate` is null).
   *
   * Mirrors `fold_legacy_profiles()` — same migration idiom we used
   * for `GeneratorProfile` / `DemandProfile` → `CapacityProfile`.
   */
  void fold_legacy_emission_rate();

  /**
   * @brief Combustion emissions of the plants fed from an LNG tank.
   *
   * A generator linked to an `LngTerminal` (`generators[]`) burns the
   * tank's gas.  It carries no fuel PRICE (the cargo is paid on the
   * ship), but it still emits: when no `EmissionSource` references it
   * after the other expansions (no `emission_rate`, no inline / explicit
   * source, no `Fuel` emission factor with a heat rate), one `co2`
   * source per CO₂ zone covering its bus is added, rate
   * ``link.heat_rate × LngTerminal.combustion_co2_factor`` [tCO₂/MWh]
   * (fuel basis when the terminal draws along the generator's own fuel
   * curve, `use_generator_fuel_curve`).  Creates the `co2` emission and
   * the pure-reporting `default_co2` zone when missing (no LP change in
   * the cost objective).  Idempotent (auto-generated names).  Run after
   * `fold_legacy_emission_rate()`.
   */
  void expand_lng_plant_emission_sources();

  /// Synthesise the CO₂ of every `GasTurbine` whose generator has no
  /// emission data of its own (no EmissionSource, `emission_rate` or Fuel
  /// emission factors): one source per CO₂ zone covering its bus, at
  /// `heat_rate` [km³/MWh] × `GasNode.combustion_co2_factor` [tCO₂/km³]
  /// (default 2.113, LHV).  A scheduled heat_rate is skipped with a
  /// warning.  Idempotent; runs after `expand_lng_plant_emission_sources`.
  void expand_gas_turbine_emission_sources();

  /**
   * @brief Fold legacy `generator_profile_array` / `demand_profile_array`
   *        entries into the unified `capacity_profile_array`.
   *
   * Each legacy entry becomes a `CapacityProfile` with the matching
   * `owner_kind` (Generator / Demand) and `owner = legacy.generator` /
   * `legacy.demand`.  The legacy arrays are cleared after the move so
   * the LP layer sees only `capacity_profile_array`, making the
   * unified path the single source of truth for downstream code.
   *
   * Idempotent: calling twice is safe (second call is a no-op on
   * already-cleared arrays).
   */
  void fold_legacy_profiles();

  /**
   * @brief Fold the deprecated `simple_commitment_array` into
   *        `commitment_array` (one-time deprecation warning).
   *
   * A SimpleCommitment becomes a plain Commitment (`uid`, `name`,
   * `active`, `generator`, `relax`, `must_run` kept; `dispatch_pmin` →
   * `pmin`).  The legacy element turned its generator's `pmin` into a
   * conditional minimum (it zeroed the generation column bound), while
   * `Generator.pmin` is an always-on floor for a Commitment.  To keep the
   * old results this alias path — and only it — moves the generator's
   * `pmin` onto the commitment (when `dispatch_pmin` is unset) and
   * clears it on the generator.  A soft `pmin` (`pmin_fcost` set) is left
   * on the generator, as the legacy element did not use it either.  A
   * uid already taken by a Commitment is replaced by the next free one.
   *
   * Idempotent (the legacy array is cleared).
   */
  void fold_legacy_simple_commitments();

  void setup_reference_bus(const class PlanningOptionsLP& options);

  /**
   * @brief Reactive / fault-level reserve set-up (opt-in, see
   * docs/methods/monolithic.md §4.6)
   *
   * - `ReserveProvision.battery` without a generator gets the battery's
   *   discharge generator (`<battery>_gen`, or its Converter's).
   * - With `model_options.ac_check_calibrate` = `voltage` / `both` and no
   *   zone carrying an explicit reactive requirement, the calibration
   *   zones are created by `ac_check_calibrate_zones`: `reserve`
   *   (default) gives every existing ReserveZone a calibrated
   *   `reactive_req = 0` (its provisions reused, unprovisioned capacitor
   *   banks attached to the zones holding their bus); no reserve zone, or
   *   `system`, adds one system-wide zone `ac_system` with a provision per
   *   generator with reactive data (vset / qmax / smax) and per capacitor
   *   bank; `explicit` adds nothing.
   * - `strength` / `both`: zones with a fault-level requirement are
   *   calibrated.
   *
   * A no-op without those options or fields (LP unchanged).
   */
  void expand_ac_reserve(const class PlanningOptionsLP& options);

  /**
   * @brief Turn the plants' regulation ponds into cyclic storages
   *
   * With `model_options.regulation_ponds = cyclic`, every Turbine with a
   * `regulation_volume` whose pond energy (`regulation_energy`, else
   * `regulation_volume × efficiency × production_factor / 0.0036` MWh)
   * reaches `regulation_pond_min_mwh` gets a Reservoir `<turbine>_pond`
   * on its intake junction (`junction_a`, or the junction_a of its
   * waterway): `emin = regulation_vmin` (0), `emax = capacity =
   * regulation_volume`, `daily_cycle` for `regulation_cycle = daily`
   * (default), a per-stage close (`use_state_variable = false`) for
   * `weekly` / `stage`.  The pond is therefore an ordinary ReservoirLP
   * (StorageLP): volume balance, bounds, cyclic close and outputs come
   * from the storage base; overflow leaves through the junction's own
   * outlets (drain / spill waterway, with their travel time).  No state
   * crosses a phase, so the pond is valid under SDDP too.
   *
   * A qualifying pond whose intake junction already holds a Reservoir
   * (e.g. a `--ror-as-reservoirs` promotion) is not applied, with a
   * warning: never two storages for one pond.  Throws
   * std::invalid_argument on an unknown `regulation_ponds` value or bad
   * pond fields.  A no-op with the option off.
   */
  void expand_regulation_ponds(const class PlanningOptionsLP& options);
};

}  // namespace gtopt

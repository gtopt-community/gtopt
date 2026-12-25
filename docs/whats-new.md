# What's New in GTOpt

An overview of the capabilities added since October 2026 (releases
1.1.0 to 1.5.0), with links to the pages that document them.  The first
two sections summarise the 1.5.0 and 1.4.0 lines; the sections after
them are grouped by area and cover the earlier releases.  The
authoritative list of changes, including behaviour changes and fixes,
is the [Changelog](../CHANGELOG.md).

## New in 1.5.0

> **Upgrading:** some 1.4.0 inputs need an edit (`loss_cost_eps` is now
> `loss_thermal_cost`, among others).  See "Upgrading from 1.4.0" in the
> [Changelog](../CHANGELOG.md).

- **Sparse LU as a library.**  The builtin sparse LU is now
  [gtopt-lu](https://github.com/gtopt-community/gtopt-lu) 0.4.0 (MIT OR
  Apache-2.0), with threshold pivoting, BTF + minimum-degree ordering,
  power-of-two equilibration and condition estimates; the AC check
  re-pivots a failed Newton factor before the dense fallback
  (`ac_check_lu_threshold_fallback`).  See
  [Planning options](planning-options.md) ("Threshold pivoting").
- **Operation tables.**  `operation_table_array` computes numbers at the
  start of each stage from the state and the inflows, with plain
  expressions.  Flow rights take them as bounds, volume rights as
  stage-start balances and user constraints as right-hand sides
  (`operation_table('table').output`).  The Laja and Maule agreements use
  them to do what PLP does between stages.  See
  [Input data](input-data.md#346-operation-table).
- **Pinned HiGHS fork with HiPO everywhere.**  Release tarballs, the
  Windows zip, sealed packages, `install.sh` and CI build HiGHS
  `gtopt-1.16.1-dse.8` with HiPO; OpenBLAS is linked into
  `libhighs_extras.so` with hidden symbols (prefix
  `highs-1.16.1-dse.8-b2`), so it no longer clashes with the CLP/CBC
  plugin.  `gtopt --version` / `--solvers` name the build of each solver
  library, and `solver_options.dse_carry_over` keeps DSE weights across
  added cut rows.  See [Solvers](solvers.md#solver-version-pin-highs).
- **Corrective N-1 security.**  `contingency_mode = "corrective"`
  redispatches generation and load after each outage, with generator
  contingencies, an optional NTSyCS 15-minute window, nodal security
  prices and demand-side reserves (`ReserveProvision.demand`); blocks a
  series-compensated branch cannot screen are counted in
  `unscreened_blocks`.  See
  [Contingency](elements/network.md#contingency-contingency_array).
- **Options catalogue and `--check-options`.**  Every option of gtopt
  and its Python tools is catalogued from the code
  ([reference](reference/options-catalog.md)); `--check-options`
  validates them without solving, and `gtopt_manifest.json` carries
  `model` / `result` / `config` signatures.  See [Usage](usage.md).
- **Fuel carriers.**  Diesel, fuel oil N°6 (experimental), coal,
  firewood, LPG and kerosene chains with cargo arrivals, routes, tanks
  and stockpiles, blends, useful-heat demand and
  `Generator.fuel_schedule`.  See [Carriers](elements/carriers.md).
- **SDDP forward sampling and cut validity.**  `forward_sampling_mode =
  "apertures"` draws forward states from the backward aperture list
  (#1112); under `resampled` every cut now lands on the column of the
  realization it was built from, and cuts without data of their own are
  dropped and counted (`foreign_cuts_dropped`).  **1.4.0 resampled
  studies must be rerun** (#1113).  `exchangeable` does not share cuts
  between scenes whose LP coefficients depend on the reservoir volume
  (#1006); `one_phi` warns and still shares across all scenes (the
  user's choice, an approximation as in PLP).  See [SDDP §4.2](methods/sddp.md#42-forward-pass).
- **LNG flare v2 (experimental, breaking).**  The flare is a gas-side
  column (`flare_cost`, `flare_capacity`, `flare_sol`);
  `spillway_cost` / `spillway_capacity` are removed, `surplus_mode`
  unset means `hard`, and boil-off pays `boil_off_handling_cost`.  See
  [Gas and LNG](elements/gas.md#lng-terminal-lng_terminal_array).
- **Model fixes that change results.**  A Flow with `discharge` and
  `fcost` is a priced band `[0, discharge]` (#1161); a `ReserveProvision`
  cap without a factor provides at factor 1 (#1155); expansion ceilings
  come from the accumulated offers and an expandable storage starts no
  fuller than what is built (#1152, #1153); a rated LinDistFlow
  `pf_band` boundary can export and becomes a MIP (#1044).
- **Unit commitment controls.**  `skip_commitment` (SDDP without UC, as
  gtopt-daily's LP levels use it), `uc_nonchronological_data`
  (warn / error / ignore commitment data a non-chronological stage
  drops) and `solver_options.integrality_tolerance` (big-M KVL leaks,
  #1167).  A MIP stopped at a limit keeps its incumbent (status `6` /
  `limit_incumbent` in `solution.csv`).  See
  [Unit commitment](unit-commitment.md).
- **New converters and benchmarks.**  `ameba2gtopt`, `almeida2gtopt`,
  `pdftables2gtopt`, five IEEE DataPort reserve / expansion datasets
  (`ercsv2gtopt`, `pbcep2gtopt`, `sc3002gtopt`, `ccucpdf2gtopt`,
  `dcfreq2gtopt`), `gtopt --solve-mps` and the
  `gtopt_check_solvers --corpus` matrix ([solver corpus](solver-corpus.md)).

## New in 1.4.0

- **Fewer, smaller result files.**  Each result stream is one file per
  scene (`output_partition = "per_scene"`, the new default) with compact
  Parquet encodings; on a 2-year national case the output shrinks from
  12.2 MB to 4.7 MB.  `gtopt_shared.output_reader` and every gtopt tool
  read both layouts.  Scripts that hard-code `_s0_p0` paths must read
  through the layout-agnostic reader or set `output_partition:
  "per_phase"`.  See
  [Output file layout and precision](usage.md#output-file-layout-and-precision).
- **Leaner SDDP.**  Output plans are captured at build time and replayed
  at write-out (`output_plan`), the aperture-resident state can stay in
  memory, be compressed, or spill to a checksummed on-disk store
  (`output_plan_storage`, `aperture_resident_storage`), and the LP scale
  vectors are shared per phase (`share_cell_scales`), which keeps a
  5000-cell monthly national case from running out of memory.  See
  [SDDP](methods/sddp.md).
- **Closed by default.**  Plugins load only from gtopt's own install
  tree, Python launchers run isolated (`python -I`), and the tools run
  the executables of their own install, never a bare `PATH` search;
  every opening to external code is an explicit, warned opt-in.  See
  [Security, closed by default](security.md#closed-by-default).
- **Robust files.**  Atomic writes for every result, cut and state file,
  an output pre-flight before the LP build, an `output_fsync` policy, no
  temporary left behind and truncated files detected; output write
  failures are recorded and reported (exit code 7).  See
  [Write failures and the output directory](usage.md#write-failures-and-the-output-directory).
- **Clean stops.**  A central signal manager: SIGTERM ends SDDP, cascade
  and monolithic runs at the next safe point with complete outputs
  (cuts saved hot-start-loadable); a second SIGTERM is a fast stop and a
  third an immediate exit, and usage errors now exit with code 2.  See
  [Signals and graceful stop](usage.md#signals-and-graceful-stop).
- **Compressed and spreadsheet-style inputs.**  Planning files may be
  stored as `.json.zst` / `.json.gz`, converter CSV tables as
  `.csv.zst`, and `;`-separated, decimal-comma CSV files are read with a
  warning.  See [Compressed JSON files](input-data.md#compressed-json-files)
  and [CSV dialect](input-data.md#csv-dialect).
- **Stricter input checks.**  Empty / `NA` cells, missing rows, a
  missing FutureCost `cuts_file` and unreadable tables are errors, and
  the converters report the data they used to fill silently.  See
  [Input Data](input-data.md).
- **Generic commodities and OSeMOSYS-style technologies**: commodity
  nodes, storages and demands, and conversion technologies with any
  number of inputs and outputs per unit of activity
  (`carrier_process_array`); the `osemosys2gtopt` converter and the
  OSeMOSYS UTOPIA validation case.  See
  [osemosys2gtopt](scripts/osemosys2gtopt.md).
- **New converters**: `leap2gtopt` (LEAP energy-platform databases),
  `ose2gtopt` (CNE OSE2000 databases, with network reduction and a
  cascade over network fidelities), and `gtopt_node_price` (expected
  nodal marginal cost and node-price formulas).  See
  [leap2gtopt](scripts/leap2gtopt.md),
  [ose2gtopt](scripts/ose2gtopt.md) and
  [gtopt_node_price](scripts/gtopt_node_price.md).
- **Maps and wildfire risk.**  Optional WGS84 coordinates on buses and
  point elements, line routes with towers (`Line.waypoints`), a GUI map
  view with result overlays, and the `gtopt-wildfire` prototype that
  turns per-span wildfire risk into PSPS switching costs.  See
  [Geographic metadata](input-data.md#30-geographic-metadata-optional)
  and [Wildfire span risk](methods/wildfire-span-risk.md).
- **LNG cargo arrival and release.**  `delivery_mode = "arrival"` lands
  each stage delivery as one cargo, with a hard room bound; a share of a
  scheduled cargo can be released (diverted or cancelled) at its
  avoidable cost.  See [Gas Network](gas-network.md).
- **Line pack across stages.**  The GasPipe line pack is carried across
  the stages of a phase and is an SDDP state variable across phases;
  emission-zone `cap_window` totals share the same common storage base.
- **SDDP fixes that change bounds**: per-pass
  `forward_solver_options` / `backward_solver_options` now take effect,
  `basis_cross_mode` defaults to `off`, the simulation bound matches the
  training bound, the hot-start cut splice honours the target's stage
  discount, and resampled forward draws apply under `compress`.  Read
  *Changes that affect your results* in the [Changelog](../CHANGELOG.md)
  before comparing with 1.3.0.  See [SDDP](methods/sddp.md).
- **Batteries**: the synthetic battery unit commitment is gone unless
  asked for (`Battery.commitment` or
  `model_options.battery_commitment_synthetic`, monolithic only), and a
  throughput cost (`Battery.cost_eps`) prices cycling of single-flow
  batteries.
- **More modelling**: regulation ponds of hydro plants
  (`Turbine.regulation_volume`), water travel time on waterways
  (`Waterway.travel_time`, monolithic only), overflow-only reservoir
  spill (`Reservoir.spill_mode`), the `convex_hull` seepage default,
  hydrology-dependent minimum flows (`fmin_rule`), controllable
  phase-shifting transformers (`Line.phase_shift_mode`), market price
  presets (`model_options.price_convention`), mixed DC + LinDistFlow AC
  checks (`ac_check_lindistflow`), and staging of an SDDP run into a MIP
  (`run_gtopt --stage sddp|mip`).  See [SDDP](methods/sddp.md),
  [Cascade](methods/cascade.md), [Gas Network](gas-network.md) and the
  [Scripts Guide](scripts-guide.md).
- **Exports and telemetry**: `gtopt2pf` exports a solved network to
  DIgSILENT PowerFactory (DGS), and `gtopt_opsim` can carry its SCADA
  loop over IEC 60870-5-104 or DNP3 telemetry.  See
  [gtopt2pf](scripts/gtopt2pf.md) and
  [gtopt_opsim](scripts/gtopt_opsim.md).

## New in 1.3.0

- **Distribution networks**: the LinDistFlow network model
  (`model_options.network_model`) on radial and meshed feeders, with
  reactive losses, radiality forms and per-area power scaling;
  `opendss2gtopt` / `gtopt2opendss`; distributed energy resources
  (rooftop PV, electric vehicles, home and C&I batteries, gensets) for
  distribution tariff and expansion studies.  See
  [Distribution expansion](methods/distribution-expansion.md) and
  [opendss2gtopt](scripts/opendss2gtopt.md).
- **AC validation of the DC dispatch** (`model_options.ac_check`) with a
  Newton power flow or an AC OPF validator.  See
  [AC OPF](methods/ac-opf.md).
- **Dynamic line rating** (`Line.dlr`, IEEE Std 738) with the
  `dlr2gtopt`, `gtopt_weather` and `re2gtopt` weather tools.  See
  [dlr2gtopt](scripts/dlr2gtopt.md),
  [gtopt_weather](scripts/gtopt_weather.md) and
  [re2gtopt](scripts/re2gtopt.md).
- **Typical-week sampling**: point-sampled stages, Chebyshev nodes,
  storage integration rules and `tcheby2gtopt` (details below).
- **Unit commitment**: power-based formulation, daily commitment grids,
  operation wear and maintenance adders, per-stage storage cycle close
  (`cycle_close`).  See [Unit Commitment](unit-commitment.md).
- **Investment economics**: per-candidate `wacc`, `economic_life`,
  `overnight_capcost` and fixed O&M; the `gtopt_cost_recovery`,
  `gtopt_private_eval` and `gtopt_unit_study` tools; the mean-CVaR
  planner.  See [Investment economics](methods/investment-economics.md),
  [Private investor evaluation](methods/private-investor-evaluation.md)
  and [gtopt_cost_recovery](scripts/gtopt_cost_recovery.md).
- **LNG terminals**: optional spot cargoes (`spot_cargo_volume`,
  `spot_cargo_max`, `spot_cost`, `spot_integer`, `spot_annual_max`),
  enforced send-out limits (`sendout_min` / `sendout_max`,
  `enforce_sendout`), gas-backed reserves and draw along the generator
  fuel curve.  See [Gas Network](gas-network.md) and
  [formulation §5.14](formulation/mathematical-formulation.md#514-lng-terminal).
- **Emissions**: social prices of emissions in the converters,
  multi-stage caps (`EmissionZone.cap_window`), `gtopt_emission_dual`,
  and `gtopt_marginal_units` keeping negative LMPs by default
  (`--clamp-negative-lmp` for the 1.2.0 floor).  See
  [Emissions](emissions.md).
- **Auditable runs**: run manifests and deterministic re-runs
  (`integrity_options`), signed run policies (`--policy`), signed
  Benders cut files, solver plugin integrity checks, the path sandbox,
  signed releases and an SBOM.  See [Security](security.md),
  [Cut auditing](cut-auditing.md) and [LP fingerprint](lp-fingerprint.md).
- **Solvers and performance**: HiGHS 1.16 with parallel MIP and HiPO,
  much faster HiGHS SDDP (`kappa_mode`), lower SDDP memory.  See
  [Supported Solvers](solvers.md).
- **Reserve market** (`ReserveMarket`): a day-ahead reserve auction
  with an offer book, RSI3 / θ cap filter and offer audit, bidder
  priority by a hard cut or a cap penalty, and a pay-as-bid settlement.
  See [Reserve Market](reserve-market.md).
- **Line losses**: the centered loss PWL (`line_losses_pwl`) and tangent
  placement options, with their accuracy against the AC-OPF on IEEE
  118 / 300; `plp2gtopt` writes centered K = 8 (details below).
- **Single-flow batteries** (`battery_flow_mode = "single"`) and
  **reactive / fault-level reserve** zones calibrated by the AC check.
- **Untrusted-input hardening**: PAMPL and constraint expressions are
  parsed under explicit limits (`sanity_options.pampl_limits`) with
  `file:line:column` errors; ambiguous inputs that used to give a
  silently wrong LP are rejected.  See
  [User constraints](user-constraints.md#limits-and-validation).
- **Tools**: exporters `gtopt2plp`, `gtopt2sddp`, `gtopt2plexos`;
  import of the source tool's solution (`--results`);
  `gtopt_compare_runs`; the daily short/medium-term case builder
  `gtopt_daily`; the sub-hourly `gtopt_sced` and `gtopt_opsim`;
  `infotec2gtopt` (SEN network from the CEN Infotécnica API);
  the `gtopt-mcp` server for AI assistants.  See the
  [Scripts Guide](scripts-guide.md) and [MCP server](mcp.md).

- **plexos2gtopt for PLEXOS bundles**: source profiles
  (`--source-profile {auto,cen,none}`: the clean generic conversion, or
  the CEN PCP corrections, detected automatically), PLEXOS row
  resolution of data rows (`--plexos-row-resolution`), fuel caps read
  from the PLEXOS solution (`--plexos-fuel-caps-from-res`), structural
  reserve classification, auxiliary-battery and orphan-variable pruning,
  and native reserves replacing the PLEXOS reserve constraints.  See
  [plexos2gtopt](scripts/plexos2gtopt.md#source-profile---source-profile-autocennone).
- **Diagnostics**: `gtopt_check_lp` gives each solver a 2 h budget
  (`--timeout`) and reports a timeout explicitly, keeps presolve on
  (`--no-presolve`) and runs a parallel barrier (`--threads`);
  `gtopt_check_output` warns on every negative LMP, attributes it to
  KVL coupling or an actionable cause, and adds the loss-thermal-cost exposure
  and battery simultaneity checks.  See
  [gtopt_check_lp](scripts-guide.md#gtopt_check_lp) and
  [gtopt_check_output](scripts-guide.md#gtopt_check_output).

## Time representation

- **Point-sampled stages.**  `Stage.sampling = "point"` turns block
  values into samples at node times `Block.time`; block durations become
  quadrature weights.  With `Stage.period_hours` and `Stage.periodic`
  a stage samples one typical day or week that repeats over the stage,
  and every intra-period coupling (ramps, commitment, `_prev` terms,
  daily-cycle storage) wraps around the period.  See
  [Input Data §2.2](input-data.md#22-stage).
- **Chebyshev nodes and Clenshaw–Curtis weights** for typical weeks and
  days, with a generic cell partition so that min up / down times,
  commitment periods and daily-cycle windows are counted on quadrature
  cells.  See [Typical-week sampling](methods/typical-week-sampling.md).
- **Storage integration rules on point stages**
  (`model_options.storage_integration`, `reservoir_storage_integration`,
  `battery_storage_integration`, per-element `storage_integration`):
  `block` / `cc` (Clenshaw–Curtis), `trapezoid`, `lg4` / `lg6` and the
  non-negative `lg4_pos` / `lg6_pos`.  Built-in defaults are `lg4_pos`
  for reservoirs and `block` for other storages; the converters write
  `cc` for both.  See
  [Planning Options](planning-options.md#modeloptions-fields).
- **Typical-week sampling in `plexos2gtopt`** (Chebyshev weeks and
  days, Wednesday-noon window, `--ramp-refine` sunrise / sunset
  refinement, `--point-storage-integration`) and the new
  **`tcheby2gtopt`** converter with the `cheby_small` case library.
  See [plexos2gtopt](scripts/plexos2gtopt.md) and
  [tcheby2gtopt](scripts/tcheby2gtopt.md).

## Unit commitment and pricing

- **Daily (non-uniform) commitment grid** (`commitment_breaks` on
  `Commitment`, `Stage` or `model_options`; `Stage.start_hour`):
  the status lives on cells given by daily boundaries, e.g. the
  evening peak 17:30–23:30 as one cell, on point and block stages,
  with a per-stage (seasonal) pattern.  Converters:
  `--commitment-breaks` / `--commitment-breaks-file`.  See
  [Typical-week sampling §4c](methods/typical-week-sampling.md).
- **Power-based unit commitment** (Morales-España et al.):
  `model_options.uc_formulation = "power_based"` (per unit
  `Commitment.uc_formulation`) models power at block boundaries,
  trapezoid block energy, exact ramps and start-up / shut-down
  trajectories (`startup_trajectory`, `shutdown_trajectory`,
  `trajectory_step`).  See
  [Unit Commitment §4.6](unit-commitment.md#46-power-based-formulation-uc_formulation--power_based).
- **Commitment periods and grids**: `Commitment.commitment_period`,
  `commitment_grid`, `Block.commitment_cell` and `ramp_allowance`
  (`boundary` by default) control the resolution of the binaries on
  block and point stages; cyclic commitment over a typical period with
  `Commitment.cycle` and `long_transition`.
- **Binary start-up / shut-down** columns (`transition_integrality =
  auto`); the short-lived `v ≤ u` / `w ≤ 1 − u` rows
  (`transition_status_rows`) were removed.
- **Pricing modes** after a MIP (`pricing_mode`: `fixed`, `relaxed`,
  `fast_start`), recorded in `pricing.csv`.
- **Risk-averse planner** (`risk_measure = "cvar"`, `cvar_alpha`,
  `cvar_weight`): mean-CVaR over the scenarios of a monolithic plan;
  risk-adjusted scenario probabilities in `risk_measure.csv`.  See
  [formulation §4.5](formulation/mathematical-formulation.md#45-risk-averse-objective-the-social-cvar-opt-in).
- **Numerics switches**: `lp_matrix_options.pin_logic_rows` keeps ±1
  commitment-logic rows out of row equilibration;
  `solver_options.accept_optimal_infeas` accepts an "optimal with
  unscaled infeasibilities" status with a warning;
  `solver_options.deterministic_parallel` for reproducible parallel
  solves.  See [Planning Options](planning-options.md).
- **Feasible MIP starting points** (`monolithic_options.mip_start`,
  `--mip-start`).  See [Monolithic §4.5](methods/monolithic.md).

- **Reserve market** (`ReserveMarket`, `reserve_market_options`): a
  day-ahead reserve auction on top of `ReserveZone` / `ReserveProvision`.
  The offer book (participants, configurations, capacities, caps θ,
  price-only offers per offer block; `rules: "cen"` profile) is a normal
  input with table support; the RSI3 / θ / δ cap filter removes and
  audits offers; bidders get priority either through a hard cut
  (`clearing_rule: hard_priority`, default) or a soft cap penalty on
  non-bidders (`cap_penalty`); an optional stage-2 pay-as-bid settlement
  reports awards and payments.  See [Reserve Market](reserve-market.md).

## Network

- **Loss PWL shapes of `tangent_signed_flow`** (`line_losses_pwl`,
  renamed from `line_losses_lower_bound`, which stays accepted with a
  deprecation warning): `tangent` (default; outer approximation, under
  by at most `c·(F/K)²`), `secant` (inner approximation, exact at 0, at
  the nodes and at the rating, over by at most `c·F²/(4m²)`, half the
  rows) and `centered` (the secant rows lowered by `c·w²/8`: error
  `±c·F²/(8m²)`, half of `secant` or the midpoint tangents, with the
  rows of `secant`).  `line_losses_tangent_points` (`midpoint`,
  `rating`, `minimax`) places the tangents so that the free tangent
  `ℓ ≥ 0` at 0 is used.  On IEEE 118 / 300 against the AC-OPF, 4
  secants per direction book the AC loss level, `centered` books the
  DC quadratic `c·f²`, and from 4 pieces per direction on every shape
  gives the LMP error of 4 `piecewise` segments.  `plp2gtopt` now
  writes `centered` with K = 8 (4 per direction).  See
  [tangent_signed_flow PWL shapes](methods/line-loss-tsf-lower-bound.md).
- **AC validation of DC dispatches.**  `model_options.ac_check =
  "report"` checks every block of a DC Kirchhoff solution with a full AC
  power flow (PV buses from `Generator.vset`, Q limits, switched
  shunts, distributed slack) and reports voltages, MVA overloads,
  Q-limit hits and AC losses; `"derate"` feeds the reactive flows and
  AC losses back and re-solves.  New optional AC fields: `Line.shunt_q`,
  `Line.smax`, `Generator.vset` / `smax`, `Demand.qload`.  See
  [Input Data](input-data.md#ac-validation-of-the-dc-dispatch-ac_check)
  and [Monolithic §4.6](methods/monolithic.md#46-ac-validation-of-the-dc-dispatch-ac_check).
- **Zero-impedance ties**: a relative floor
  (`tiny_reactance_rel_threshold`, default 0.01 of the median `|X/V²|`)
  on top of `dc_line_reactance_threshold`; ties are lossless by default
  (`tie_line_losses = false`) and force equal bus angles.
- **Loss model safeguards**: ordered-fill bounds on piecewise loss
  segments (`loss_segment_bound`), small loss costs
  (`loss_thermal_cost`, `loss_flow_abs_cost`) and the overflow price past a
  loss envelope (`loss_overflow_cost`).
- **Four loss segments by default** (`loss_segments`, was 1): the single
  secant booked 2-3× the AC loss.  Accuracy of every loss mode against
  AC-OPF losses and prices on IEEE 14 / 118 / 300:
  [Line-loss accuracy](methods/line-loss-accuracy.md).
- **Thermal limit with losses**: `line_thermal_limit_mode` (`flow`,
  `sending`, `full`) and line-limit duals in the output.
- **Dynamic line rating** through critical spans (`Line.dlr`,
  IEEE Std 738 ampacity, `use_line_dlr`, `dlr_limit_mode`,
  `overload_slack_bound`, `max_overload_ratio`) and the
  **`dlr2gtopt`** input builder.  See
  [Input Data §3.4](input-data.md#dynamic-line-rating-dlr) and
  [dlr2gtopt](scripts/dlr2gtopt.md).
- **Optimal transmission switching** with `LineCommitment`.
- **Per-scenario line outages**: `Line.scenario_in_service` opens a line
  in chosen scenarios (and blocks) only — a true open circuit, unlike a
  zero rating that keeps the KVL row — with investment shared across
  scenarios.  `tools/outage_equivalence.py` checks each scenario against
  the deterministic run without the line.  See
  [formulation §scenario outages](formulation/mathematical-formulation.md#scenario-line-outage).
- **Public safety power shutoffs (PSPS)**: `LineCommitment.status_cost`
  prices every hour a line stays energised (\$/h, per scenario, stage
  and block), so wildfire ignition risk is traded against unserved
  energy.  `tools/psps_ops_benchmark.py` reproduces the Rhodes-Ntaimo-
  Roald optimal power shutoff on the PowerModelsWildfire.jl networks.
  See [formulation §PSPS](formulation/mathematical-formulation.md#energised-hour-cost-psps).
- **Radial-line flow direction**: `model_options.line_direction_mode`
  (`off`, `report`, `structural`) and `Line.flow_direction` (`both`,
  `ab`, `ba`, `auto`) drop the impossible direction of one-way radial
  lines and the dead-end lines, which also removes the phantom
  two-way loss sink on them.  Preview with
  `gtopt_check_topology --directions`.  See
  [Planning Options](planning-options.md#modeloptions-fields).

## Energy carriers and hydro

- **Gas networks**: nodes with pressure limits, Weymouth pipes with
  line pack, compressors, supplies and demands, gas-fired units, and
  **LNG terminals** with deliveries, boil-off and send-out limits; all
  reachable from PAMPL.  See [Gas Network](gas-network.md) and
  [gasnet2gtopt](scripts/gasnet2gtopt.md).
- **Hydrogen, ammonia and heat**: carrier nodes, storages,
  hydrogen offtakes and `CarrierConverter` (electrolysers, fuel cells,
  …).  See [Input Data §3.28](input-data.md#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal).
- **Irrigation agreements**: `FlowRight` (target / `fcost` / `uvalue`
  kink, `flow_mode`), `VolumeRight` ledgers with reset, debit and
  credit rules and free disposal, `RightBoundRule` on reservoir volume
  or calendar month, and PAMPL files with named sets and `state(var)`.
  See [Irrigation Agreements](irrigation-agreements.md) and
  [User Constraints](user-constraints.md).
- **Emissions** per pollutant and fuel, emission zones with caps and
  prices, allowance pools.  See [Emissions](emissions.md).
- **Social prices of emissions** in the converters: the Chilean social
  price of carbon per stage year (`--carbon-price-schedule psc-cl`),
  per-gas social costs (`--pollutant-prices epa2023-ratio`) and the
  green-tax price of MP / NOx / SO2 per commune
  (`--local-pollutants green-tax`).  See
  [Emissions, Social costs](emissions.md#social-costs).

- **Single-flow batteries** (`model_options.battery_flow_mode =
  "single"`, per battery `Battery.flow_mode`): one signed flow column in
  the bus balance and two SoC rows instead of charge + discharge columns,
  exact at non-negative prices (Al Taha & Bitar 2024).  A cheap
  post-solve spill check (`battery_spill_check = warn | error | off`)
  reports energy thrown away under negative prices
  (`Battery/spill_sol`).  The default `split` model is unchanged.  See
  [Mathematical Formulation](formulation/mathematical-formulation.md)
  and `cases/bat_single_flow`.

## SDDP and cascade

- **Cut sharing** `none` / `multicut` (one α per source scene) and the
  experimental `markov` mode; the invalid broadcast modes were removed.
- **Aperture grouping** (`aperture_chunk_mode`: `per_scene` default,
  `per_aperture`, `chunked`) and solve modes (`warm` default, `cold`,
  `reduced_cost`, `dual_shared`, `screened`).
- **Memory**: `low_memory_mode = compress` with a zstd-level-1 memory
  codec by default, `release_backends = true`, deduplicated snapshots.
- **Cascade levels** with their own model options, reduced systems
  (`system_file`, `aperture_system_file`) and per-level solver options.
  See [SDDP](methods/sddp.md) and [Cascade](methods/cascade.md).

## Solvers

- Plugins for HiGHS (pinned release, HiPO parallel interior point),
  CBC / CLP, SCIP, MindOpt, cuOpt (GPU, monolithic), CPLEX and Gurobi,
  loaded at run time; plugin ABI 20.  Plugins and the solver library
  they load are verified at start-up (`--plugin-check`).
- **Kappa reporting** on every backend that has it (`kappa_mode`:
  `estimate`, `exact`, `off`) with `simulation.kappa_warning` /
  `kappa_threshold`.
- New solver options: `barrier_solver`, `mip_lp_algorithm`,
  `mip_heuristic_effort`, `crossover`, `mip_polish`.
  See [Supported Solvers](solvers.md).
- **Automatic battery and storage energy scales**
  (`model_options.auto_scale_batteries`, `auto_scale_storage`, default
  on): the reservoir's power-of-ten energy scale now also covers
  batteries, thermal / hydrogen / ammonia storage and allowance pools,
  scaling large storages down and storages below 1 MWh up.  Results are
  unchanged.  See [Numerical stability §4.1](methods/lp-numerics.md#41-physical-variable-scaling).

## Security

- **Path sandbox** (`--sandbox-root`, `$GTOPT_SANDBOX_ROOT`): every file a
  case reads or writes must stay beneath one directory; symlink escapes
  are refused.  Off by default.  See [Security](security.md).
- **Plugin trust**: plugin SHA-256 in the log and `solver_status.json`;
  opt-in `--plugin-trust strict` (pinned plugin directory, owner and
  permission checks), `--plugin-allowlist` and `--solver-param-allowlist`.
  See [Security](security.md#solver-plugin-trust---plugin-trust---plugin-allowlist).
  Under `strict` every failed plugin check is a hard error (exit code 2).
- **Security-check profile** (`--security-checks auto|full|light`,
  `$GTOPT_SECURITY_CHECKS`, `integrity_options.security_checks`): the
  costly full-file SHA-256 checks of solver plugins and libraries run
  only in an installed gtopt (or when forced); build-tree runs keep the
  cheap checks.  See
  [Security](security.md#security-check-profile---security-checks).
- **Signed releases**: release assets come with `SHA256SUMS`, GitHub
  build-provenance and SBOM attestations and optional minisign
  signatures; `tools/verify_release.sh` checks them.  Vulnerabilities are
  reported privately ([SECURITY.md](../SECURITY.md)).  See
  [Release signing](security.md#release-signing).
- **Case credentials and run certificates**: every converted case
  carries `gtopt_case.cred.json` (input hashes, tool, author, source);
  gtopt checks it before the solve (`input_verify`), including a pinned LP
  fingerprint.  Runs can write a signed `gtopt_output.cert.json` tying the
  outputs to inputs, options, LP and code (`output_cert`,
  `run_gtopt --sign-run`).  One command checks anything:
  `gtopt-case verify PATH`; auditors can use `minisign`, `sha256sum` or the
  standalone verifier instead.  See
  [Security, case credentials](security.md#case-credentials-and-run-certificates)
  and the [Certification specification](design/certification-spec.md).

## Converters and tools

New or extended converters: `plexos2gtopt` (PLEXOS 8.1–10.0, AEMO ISP
expansion), `sddp2gtopt` (PSR SDDP), `psse2gtopt`, `sienna2gtopt`,
`cucdata2gtopt` (clustered UC benchmark, power-based option),
`tcheby2gtopt`, `dlr2gtopt`, `gasnet2gtopt`, `rtsgmlc2gtopt`, and
the `run_gtopt` dashboard with plain mode and `--attach`.  The
exporters `gtopt2plp`, `gtopt2sddp` and `gtopt2plexos` write a gtopt
case and its results in PLP, PSR SDDP and PLEXOS formats, reporting
whatever the target cannot hold.  See
the [Scripts Guide](scripts-guide.md).

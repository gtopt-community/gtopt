# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

## [1.5.2] - 2026-12-27

### Known limits

- **SDDP with `cut_sharing_mode = none` and terminal cuts** can lose the
  optimality cuts of a scene in the first iterations, when an infeasible
  aperture is wetter than every feasible one of its phase or an aperture
  solve fails.  The results stay valid but need more iterations, more so
  with many hydrologies;
  `multicut` and `one_phi` avoid it (`docs/scripts/plp2gtopt.md`).
- **`--solver cuopt` with `--algorithm barrier`**: cuOpt's barrier can end
  with a numerical error on some LPs.  `gtopt` then solves the LP again
  with the dual simplex: the result was correct in the cases we measured,
  but the solve takes longer.  Measured on LPs only, not with SDDP or in a
  MIP.  The default algorithm (dual simplex) is not affected.
- **`--solver cuopt` with a MIP**: "numerical error" can also mean that the
  MIP is infeasible, or that the time limit was reached without a solution.
  Fixed in the next version.
- **`lp_reduction` in a unit commitment MIP without a MIP start**: in one
  24 h case with HiGHS and a limit of 1800 s, the reduced model found no
  solution with either of two seeds; the full model found one with both.
  With a MIP start there was no such difference.  If a run finds no
  solution, give it a MIP start or use `--no-lp-reduction`.

### Added

- **`lp_reduction` is on by default**, with every method and solver: CPLEX
  needs less memory and HiGHS is faster.  `--no-lp-reduction` (or
  `model_options.lp_reduction = false`) builds the full LP.
  `--lp-reduction=false` is no longer ignored.  An active element whose
  column it leaves out (a unit with `pmax = 0` in a block, solar at night)
  still has its rows with 0 in the outputs; an element out of service has
  none.
  Inflows and profiles become constants only when `options.method` says
  `monolithic` (`gtopt` always states it): C++ code that builds a
  `PlanningLP` without a method can still solve it with `SDDPMethod`, which
  now refuses an LP with constant inflows.  Units with `qmin` / `qmax` /
  `vset` keep their column under `lindistflow`, `ac_check` and
  `ac_opf_mode`, also with `pmax = 0` (a synchronous condenser).
- **Sums of user constraints with values that `lp_reduction` made constant**
  (`sum(lng_terminal(all).delivery)`, `allowance_pool.free_allocation`)
  lost the constant when no member had a column.
- **`gtopt-net reduce` writes `<out>.line_conversion.csv`**: every original
  line as a function of the reduced line that carries it,
  `flow_original = factor * flow_reduced`, with the sign of the original
  line, and its share of the losses.
- **`lp_reduction` builds a much smaller LP** (monolithic method): the rows of generator profiles and of turbines fed by a fixed
  flow become column bounds, and there is no column where a profile is 0
  (solar at night).  Same optimum; the outputs keep the duals and reduced
  costs of the LP with rows, and `Flow/flow_sol` now has the fixed flows.
- **`gtopt_check_output`: cause of the negative prices.**  Each negative
  bus price is split by binding row (line limits, user constraints on
  flows, flowgates, overload penalties, marginal losses, energy surplus).
  One line per cause gives bus-hours, MWh, USD, the lowest price with its cell and
  the action; the residual is always printed, and a cell it dominates is
  `unexplained`.  JSON: `negative_duals.price_split`.
- **`gtopt_check_output` knows the flowgates**: cause of a negative price
  (with hard limits or a penalty), classes A and B, and the congestion
  ranking in both directions.  A unit held up by the `output_min` of its
  reserve is named so, and a spill made by a limit on the rise of the
  volume is not called fictitious.
- **`gtopt_check_output`: one finding for the fictitious losses**
  (`fictitious_losses`) in place of three, with one amount in MWh and USD
  and the cause, read in the last lossless level of a cascade.
- **`gtopt_check_output`: noise and small prices apart.**  Prices within
  the dual tolerance of the solver, or above -0.01 USD/MWh, are counted in
  one INFO line and do not warn.  `--neg-dual-tol` sets a fixed limit.
- **Ranges of the LP in the log**: one line after the build with the
  smallest and largest matrix coefficient, cost, right-hand side and bound
  that the solver receives, each with the element, variable and constraint
  that has it.  The cost range (also in the `--lp-scales` file) leaves fixed
  columns out.
- **Irrigation deliveries limited by the available water** (irrigation item
  `offtake_requirement`, default `available` with the `agreement` model;
  needs the operation tables and `--irrigation-sign-form balance_cost`, the
  default of the cascade methods): the Res. 105 and Laja deliveries become
  hard rows, `delivery >= min(right, water available)`, without a price.
  `priced`, `--irrigation-model plp` and `--legacy-profile cen` keep the
  PLP prices.  `maule_shortage_spread = season` (default `none`, as the
  CEN data) spreads a shortage of the Laguna del Maule over the season.
  `maule_lake_supply = res105` (default) lets the lake complete the
  Res. 105 curve in the irrigation season, as PLP does;
  `convenio_1947` stops at the monthly table of the 1947 agreement.
  `maule_undelivered` says how water is kept for the dry months: `none`
  (default), `price` (140 000 USD/hm³ not delivered, or
  `maule_undelivered_price_usd_hm3`), `reserve` (hard, no price: La
  Invernada keeps the irrigation that Laguna del Maule cannot give until
  the end of the season in the driest hydrology;
  `maule_reserve_coverage` lowers it) or `data` (the PLP
  price).  `none` and `reserve` charge 1 USD/hm³ not delivered, only to
  break ties; `maule_undelivered_price_usd_hm3=0` removes it.
- **`plp2gtopt`**: the mean inflows given to the irrigation agreements
  used the hydrology before the one of the scenario and did not follow
  `plpidsim.dat` over the years.
- **`gtopt_results_summary`**: the penalties of the water rights
  (`water_right_penalties`, `total_water_right_penalty`) apart from the
  generation cost, and the undelivered water
  (`water_right_undelivered_hm3`).

- **Daily fuel cap** (`Fuel.max_offtake_day` [fuel unit/day], with
  `max_offtake_day_cost` and `offtake_day_start_hour`): one row per day of
  a chronological stage or of a typical period, and the mean day on a
  stage of load blocks.  A day cut by the stage gets its share of hours.
  Outputs `Fuel/max_offtake_day_dual` and `max_offtake_day_slack_sol`.
- **Fuel groups** (`fuel_group_array`): the same daily cap on the weighted
  burn of several fuels that share a supply; `coefficients` change the
  unit of each fuel to the unit of the group.  Outputs
  `FuelGroup/max_offtake_day_dual` and `max_offtake_day_slack_sol`; PAMPL
  `fuel_group('X').offtake`.
- **Daily discharge limit** (`ReservoirDischargeLimit.period = "day"`):
  the cap holds for the mean flow, or the mean net drawdown, of each day.
- **Rate of change of the reservoir volume**
  (`ReservoirDischargeLimit.period = "block"` and
  `applies_to = "net_rise"`): how fast a lake may fall or rise in each
  block (hm³/h, as a net flow in m³/s), and the rise per day or stage.
- **Flowgates** (`flowgate_array`): limits `min_flow` / `max_flow` [MW] on
  the signed sum of several line flows (the "interface" of PLEXOS and
  PSS/E), hard or with a `penalty` [$/MWh].  Outputs `Flowgate/flow_sol`
  and `flow_dual`; PAMPL `flowgate('X').flow`.
- **plexos2gtopt `--line-group-limits {flowgate,uc}`** (default
  `flowgate`): hard PLEXOS user constraints on the flows of two or more
  lines become native flowgates, the two directions of one group in one
  element; `uc` keeps them as user constraints.  The converted case needs a
  gtopt with `flowgate_array`.
- **Output range of a reserve** (`ReserveProvision.output_min` /
  `output_max` [MW]): the unit gives the reserve only while its output is
  in the range (AGC band, no primary reserve at the technical minimum);
  one binary per unit, block and range, continuous on load blocks and
  under SDDP.  PAMPL `let` can set both fields.  Outputs
  `ReserveProvision/in_range_sol`, `range_upper_dual`, `range_lower_dual`.
- **PAMPL variables**: `var x binary;`, `var n >= 0, <= 3, integer;`
  declare an LP column that the constraints of the file use by name
  (either-or rules).  `var slack_NAME;` still only names a slack.
- **`stage in chronological`, `typical_period` or `load_blocks`** in `for(...)`
  and `if`: a constraint names the stages by their kind (real hours, a typical
  day or week that repeats, plain load blocks) and not by their uid.
- **Minimum up time by start type** (`Commitment.hot_min_up_time`,
  `warm_min_up_time`, `cold_min_up_time`, `initial_start_type`): the hours
  in service depend on the hours offline before the start
  (`hot_start_time`, `cold_start_time`), with or without start costs by
  type.  The type is exact: the solver cannot declare another one.  Unset,
  the LP does not change.
- **Machine shared by several configurations** (`Commitment.status_sum`):
  the status of a gas or steam turbine is the sum of the statuses of the
  combined-cycle configurations that use it.  Start and shutdown costs,
  minimum times, start counts and the initial state act on the machine: a
  change of configuration is no start, a real start is counted once, and at
  most one configuration runs.  Output `Commitment/status_sum_dual`.
- **Time windows `rolling(H)`, `week` and `month`** in user constraints:
  `sum{b in rolling(12)} commitment('U1').startup <= 3` limits the starts in
  any 12 hours; `week` and `month` write one row per calendar window, also
  over several stages of one phase.  A window that needs another phase, or a
  date that the stage does not have, is an error.
- **`mean{b in W} expr`**: the mean over the hours of a time window, e.g.
  `mean{b in month} turbine('T1').flow >= 140` [m3/s].
- **`Stage.start_date`** (`YYYY-MM-DD`): date of the stage start, for the
  `week` and `month` windows.
- **PAMPL `let`**: `let commitment('U1').pmin := 20;` changes a limit of
  an element from a `.pampl` file, also to loosen it.  It also accepts a
  member of a configuration commitment (`pmin`, `startup_cost`).
- **`plexos2gtopt`: machines and one-line limits leave the user
  constraints.**  With `--plexos-native-ucs all` the PLEXOS rows
  `-status(TG) + Σ status(configurations) = 0` become `Commitment.status_sum`
  and the fictitious generators of those machines (at most 0.01 MW each) go.
  A limit on one line that N-1 also checks becomes a flowgate with one line.
- **gtopt-daily: more operating orders of other countries**: Guatemala, Peru,
  Argentina and Brazil have new types (one plant or the other, order of the
  units, power band of the units with reserve, hours of the day at each power,
  ramp of a large load, limits of an interconnection, fuel of an hour or a day,
  outflow by band of volume), and Colombia has its first file (`cno`).  New
  template functions: `horas_uc`, `unidades`, `unidades_con_reserva`,
  `potencia_minima`, `consumo`, `consumo_previo`, `intercambio`,
  `combustible`, `combustible_diario` and `tabla`.

- **`plexos2gtopt --plexos-hydro-ucs`: river rules on the water.**  The PLEXOS
  rows that limit the power of Pangue, Angostura, Machicura and Ralco to keep a
  river flow or a lake level leave the PLEXOS constraints: they are now a
  smallest flow, or a largest daily drawdown, in m3/s, and spilled water counts.
  `plexos` (and `--legacy-profile cen`) keeps the rows in MW.

- **`gtopt_daily --instructions`: rules that PLEXOS had as user constraints.**
  Allowed start hours of Nueva Ventanas, Campiche and Nueva Renca, starts and
  stops of Guacolda in a day, weighted synchronous units in service, and the
  1800 MW of Charrúa and Entre Ríos to Ancoa are now instructions, with their
  source and dates.  `fila_pcp('ROW')` takes the units and weights from the PCP
  row; when the instruction is in force all the week the row becomes inactive.
  `--instructions none` keeps the PLEXOS rows.

- **`gtopt_daily --instructions`: either-or orders and lower minimums.**  The
  shipped file now has the orders of 2025 and 2026 that need a variable
  (one unit of Colbún takes load at a time, AGC or primary reserve only in a
  range of power, two services that exclude each other) or another technical
  minimum (Pangue, Antuco, Rapel, Pehuenche, Angostura and several thermal
  units), and Sauzal at 45 m³/s while Sauzalito is out.  New names:
  `horas_uc()`, `minimo_tecnico()`, `potencia_baja()`, `potencia_alta()`,
  `potencia_max()`, `reserva_max()`, `estado_previo()`, `detencion()`,
  `horas(fuera=..., por_hora=True)` and machines with a pattern
  (`'QUINTERO_1A_G*'`).  A case without commitments gets none of them.
- **Lower bound and gap of a monolithic run.**  `solution.csv` has the new
  columns `best_bound`, `bound_gap_abs` (cost units), `bound_gap`
  (relative), `bound_kind` (`exact` / `approximate`) and
  `relaxed_tolerance`; `solver_status.json` has `solve_bounds`, one entry
  per scene and phase.  The bound is the one the solver gives (an
  `approximate` one is not a proof); without one the cells are empty.  cuOpt
  reports no MIP bound when `mip_knapsack_cuts` is turned on in `cuopt.cfg` /
  `cuopt.prm`: it can be invalid (seen on 26.10.1).
- **cuOpt says when an LP missed the requested tolerances**: its barrier also
  reports "Optimal" at its relaxed tolerances.  `relaxed_tolerance` is now
  filled for LPs, the bound is `approximate`, and gtopt warns once per
  process.  Needs the gtopt fork of cuOpt from 26.10.1-plx.2 on.
- **Value checks of the input, tables included**: battery efficiency
  outside [0, 1] or a loss factor outside [0, 1) is an error (exit 2), and
  a negative `Generator.pmax` is a bound inversion.  Warnings, one line per
  rule: negative costs, resistance or demand, a line with both ends at the
  same bus, table profiles outside [0, 1], a negative `Generator.pmin` in a
  table, and the input tables that could not be checked.  A negative
  `Generator.gcost` that only lowers a dearer fuel cost gives no warning.
- **Warning when an input price below zero can pay for fictitious losses**:
  it names the lowest source, the lines and batteries exposed, and the
  `loss_thermal_cost` and `battery_cost_eps` [$/MWh] that prevent it.

### Changed

- **`gtopt-net project-results` takes `--line-conversion`** in place of
  `--linemap`.

- **plp2gtopt: in SDDP cases every hydrology keeps its own cuts**
  (`cut_sharing_mode = none`; with backward apertures each cut averages the
  hydrologies).  Before, `multicut`: one future cost per hydrology in every
  LP, as in PLP, whose lower bound stalled in our tests.  `--legacy-profile
  cen` keeps `multicut` for the comparison with PLP;
  `--cut-sharing-mode one_phi` shares every cut.
- **PANGUE and PEHUENCHE start and end every stage with the initial volume
  of PLP** (`plp2gtopt`, `gtopt_daily`; `--daily-cycle-reservoirs`).  They
  stay cyclic: not a state; the cuts do not carry a coefficient on it.
  Until now the converters dropped `eini` and the level was free, so the LP
  chose it.  An initial volume outside `[emin, emax]` is clipped, with a
  warning.  The week of `gtopt_daily` also starts and ends there;
  `plexos2gtopt` does not change.  Convert the base cases again.
- **PANGUE and PEHUENCHE are cyclic only when the blocks follow a day**
  (typical-day or chronological stages, the default).  With
  `plp2gtopt --typical-day-volume off`, or stages of one block, they are
  reservoirs with a volume state as in PLP, with `efin` and their cut
  coefficients, and a large warning gives the reason and the option.
  `gtopt_daily` has the same rule for the PLP load blocks of its base.
- **`gtopt_check_output` reads each output stream once** for all the
  checks: 7 to 11 times faster on a run with many scenarios.
- **Tiny matrix entries are reported.**  Entries with
  `|a| < lp_matrix_options.validation.coeff_warn_min` (1e-10, after scaling)
  now count in the smallest coefficient of the log, and one warning gives
  their number and the first names.  The LP does not change.
- **`gtopt_daily` writes `Stage.start_date`**, so a user constraint can use
  the `week` and `month` windows.  The case needs a gtopt with that field.
- **Guacolda starts (`IL 2026000235`): at most three in any 12 hours**, as the
  order says, and no longer three per day.
- **One price for one Maule shortage** (`maule_shortage_price`, default
  `once` with the `agreement` model): the 1947 account no longer charges
  the water that the Res. 105 shortage already charges.  The Canelón
  intake loses its price (`maule_canelon_cost = none`).
- **`plexos2gtopt --fuel-day-limits native`** (default): the daily gas and
  fuel caps of the PCP (`Gas_MaxOpDay*`, `FueMaxOffDay_*`) are written in
  `Fuel.max_offtake_day` and no longer as `daily_sum` user constraints.
  `--fuel-day-limits constraints` goes back, and `--legacy-profile cen`
  sets it.
- **`plexos2gtopt`: `Diesel_OffTakeDay` is a daily cap.**  The fuel rows
  with a PLEXOS `RHS Day` were one row per hour with 1/24 of the cap; they
  become `Fuel.max_offtake_day` or a `FuelGroup`, one row per calendar day
  as in the PLEXOS solution.  A converted case can cost less.
- **Solver plugin ABI 32**: `SolverBackend::best_bound` and
  `accepted_relaxed_tolerance`.  Rebuild external solver plugins.
- **`gtopt --check-options` runs every input check**, the ones that read the
  tables included, without building the LP: exit 0 when the input is valid,
  2 when it is not.  Before, it passed cases that the run refused.
- **Input checks look elements up in tables of ids** and no longer scan the
  generators once per commitment and turbine.
- **The run manifest hashes the gtopt binary after the input checks**, so a
  wrong case stops without that wait.  The run policy still checks the
  binary before anything is written or solved.

### Fixed

- **Build without Arrow: hot start from a cut directory.**  The cuts were
  written as CSV but only Parquet files were looked for, so the run
  started without cuts, with a warning.
- **SCIP: prices of an LP with integers fixed.**  For a column that a row
  fixes, SCIP answers "no value" (1e99) as its reduced cost; the solution
  was refused and the run lost its duals.  The plugin now computes those
  prices from the rows.
- **`Commitment.noload_fuel` with a `commitment_period` longer than a
  block** was counted only in the first block of each period; the fuel
  offtake and the fuel-basis emissions now have it in every block.
- **Builds with `GTOPT_UNITY_BUILD=ON`** (off by default) compile again:
  two source files used the same internal name.
- **cuOpt MIP with one thread**: cuOpt refuses a MIP with fewer than 2 CPU
  threads and returned no solution; the plugin now passes at least 2.
- **Offline (cold) reserve is at most the `pmax` of the block.**  Before,
  only `urmax` limited it: a unit out of service still gave reserve in the
  full LP (up to 101 MW in a 24 h case of the CEN PCP), and a unit in
  service gave more than its `pmax` in both modes.  Results with offline
  reserve change where `urmax` is above `pmax` (+0.07 % of the cost there).

- **`gtopt-net project-results` and `cascade-run` write the flows of the
  original lines** from the line conversion.  Before, a corridor was split
  in equal parts, without reactance or direction, and lines merged by the
  local simplification kept their synthetic uid.  Duals and reduced costs
  are no longer split: only a line kept unchanged has them.
- **`cen2gtopt` heat-rate letters**: "2.939" in the CEN column [kcal/kWh]
  is 2939, not an ambiguous number: the other reading cannot be a heat
  rate.  14 tables of the published letters were lost (Guacolda, Andina,
  Hornitos and others).

- **Scenes without backward apertures no longer count as exchangeable**: a
  case with no `aperture_array` and no list in `sddp_options.apertures` has no
  apertures, but the input check and the converters assumed one per scenario,
  so `cut_sharing_mode = exchangeable` could share cuts that are not valid.
- **A cyclic pond starts and ends every stage at its initial volume**: a
  `daily_cycle` reservoir with `eini` kept it only in the first stage; in
  later phases and typical-day stages the level was free.  It is not a state:
  boundary cuts do not carry its coefficient, and this is no longer a warning.
- **plexos2gtopt: a battery no longer offers the same MW to several reserve
  products.**  The provisions of a battery without
  `reserve_sustain_hours` (no sustain time in the PLEXOS case, or
  `--bess-reserve uc`) now carry `shared_headroom`; before, each one had its
  own headroom row and none held the sum.
- **plexos2gtopt `--bess-reserve uc`** (set by `--legacy-profile cen`): the
  rows that tie the reserve of a battery to its stored energy
  (`UPStorageBound_*`, `DOWNStorageBound_*`) are kept.  `--plexos-reserve-ucs
  auto` removed the first and took the reserve out of the second, so a
  battery could offer reserve without energy to sustain it.  Convert the
  cases made with this profile again.
- **plexos2gtopt: inertia of units below 1 MW.**  A unit without minimum
  level whose `Pmax` is below the 1 MW reference now counts all its inertia
  (a 0.8 MW unit counted 80 %).
- **User constraints on `reserve_provision` and `inertia_provision`**: with
  several stages in one LP (monolithic method, or phases of several stages)
  the build stopped with `has no LP column` where the provision has nothing
  to give for a whole stage (unit out of service, maximum or factor 0).
  The term is now 0 and the row is built, as with one stage per phase.  A
  provision whose zones are all inactive at the stage is still an error.
  The same for `fuel` / `fuel_group` offtake, `converter` flows and
  `emission_source` emissions of units out of service for the whole stage.
- **Loading many cuts into a large LP was slow** (CPLEX, Gurobi, MindOpt):
  each cut row made gtopt read the bounds of all the columns again.  They
  are now read once.
- **No FREE-column warning for columns that need no bound**: the system load
  of a reserve zone with `load_term = endogenous_generation` (its own row
  fixes it), and a free column that is in no row and has no cost.  A free
  column in no row with a cost is still reported (the LP is unbounded).
- **Irrigation agreements of the Laja**: a right of 0 m3/s gives a required
  flow of exactly 0.  The operation tables left a rounding difference (about
  1e-15 m3/s) in the months without the right, and it reached the LP as the
  bound of a fixed column.  Convert the case again to get the new tables.
- **Boundary cuts with several scenarios in one scene gave wrong results.**
  The future cost was applied to the end state (reservoir volumes, battery
  charge) of the first scenario only; the other scenarios ended empty at no
  cost, without a message, and the total cost was too low.  Wrong before
  this release: every run with boundary cuts (`FutureCost.cuts_file` or its
  older option names) and more than one scenario in a scene, including cases
  with several scenarios and no `scene_array`, with the monolithic, SDDP and
  cascade methods, in every `mode` and `sharing`, and also the feasibility
  rows of the cut file.  Cases with one scenario per scene, and cases
  without boundary cuts, were right and do not change.  Each scenario now
  has its own future cost, weighted by its probability; run the affected
  cases again.
- **SDDP with several scenarios in one scene**: apertures redraw only the
  first scenario of a scene.  This is now an error with boundary cuts and a
  warning without them.  SDDP cut files (hot start, cuts inherited between
  cascade levels) do not name the scenario of a state and were applied to
  the first scenario.  Such a cut file is now an error that names the
  scene, instead of a run without the cuts: a `cuts_input_file` (base or
  cascade level), a `--hot-start` / `cut_recovery_mode` whose directory
  holds cut files, and a cascade level that inherits cuts
  (`transition.inherit_optimality_cuts` / `inherit_feasibility_cuts`, checked
  for every level before the first one is solved).  Only a checkpoint that a
  `--recover` cascade finds by itself gives a warning and a cold start.
  Such a run no longer writes cut files either (a warning says so): they
  mixed the coefficients of the scenarios.  Discard cut files written by
  such runs.  Use one scene per scenario.
- **Boundary cuts with `sharing = "multicut"`, several scenes and
  `mean_shift` (on by default): reported costs were off by a constant.**
  The constant that the shift removes was added back with weight 1 in each
  scene, not with the scene's probability times the number of source scenes
  that have cuts.  The cost of each scene was wrong unless its probability
  is 1/N; the total cost and both SDDP bounds were wrong when a source scene
  had no cuts in the file, or when the shift differs between scenes.  The
  dispatch, volumes and prices were right.  `per_scene`, `shared` and
  `phi_expectation` are not affected.
- **plexos2gtopt**: a horizon shorter than the PLEXOS week no longer stops
  the conversion with a `KeyError` in the daily fuel limits; the limits of
  the days outside the case are left out.
- **plp2gtopt / plexos2gtopt**: a reservoir whose outlet has no capacity in
  the data no longer gets a release limit of twice its peak inflow (a full
  lake could not deliver its water, and the case could be infeasible).
- **Load curtailed for free is reported.**  With `fcost: 0` or
  `demand_fail_cost: 0`, `Demand/fail_sol` and the `unserved_demand`
  indicator hid the load that was not served.  They now show it.  The idle
  capacity of a battery charger, and of the unpriced input of a Converter or
  a Pump, stays out.  Optional consumption must use `sink_price: 0` (same
  dispatch, no unserved load).  The converters now write it for managed EV
  charging and the head adjustment of the decomposition (`opendss2gtopt`),
  the electric compressor drives of `gasnet2gtopt`, the surplus absorber of
  `pf2gtopt --dispatch fixed`, and the AEMO electrolysers with a zero bid
  (`plexos2gtopt`).  Convert the cases again, or their idle capacity shows up
  as unserved load.  `run_gtopt` leaves free curtailment out of the unserved
  cost.
- **`gtopt_check_output`: false or missing warnings.**
  - Losses are compared with the loss model of the line (mode, pieces,
    centered or not, `lossless`, `line_losses_override`), and arbitrage
    needs a negative sum of the two prices.
  - Schedules and input tables are read per block: line limits of each
    direction, `emin` / `emax`, `gcost`, `pmin`.  An unset `tmax_ba` means
    no limit.
  - Battery energy is tested against `emin` / `emax`; a reservoir volume
    is negative only beyond 1e-3 hm3.
  - Sparse outputs: a battery that only charges, and a spill that is only
    in a waterway or a junction, are checked.  Hydro spill is counted once
    per junction.
  - A generator is `must-run` only at its minimum output, and a user
    constraint on a loop is angular coupling.
  - Energy and cost over several scenarios are the expected value.  The
    cost line names what it adds and shows the objective of the run.
  - Load shedding is "not available" without a `Demand` output.
  - A cascade level checked alone gets the options of its level.
  - The JSON summary has the losses, the arbitrage and the spill.
- **`mip_start.skip_proven` compared the start with the primal objective of
  the LP relaxation**, which is not a bound: a relaxation solved at a loose
  tolerance can lie above its optimum, and a MIP was skipped on a gap that
  nobody had proven.  It now uses the dual objective proven by the solver.
  Without one, or when the relaxation was accepted at a relaxed tolerance,
  the MIP is solved.  The logged gap is to that bound too.  A bound that is
  only approximate (a barrier without crossover) skips the MIP only if the gap
  still holds with its estimated error added; `solver_status.json` gives that
  error (`bound_error`) and whether the MIP was skipped (`mip_skipped`).
- **A solution with a NaN, an infinite or a 1e20 value is no longer
  accepted as optimal**, whatever status the solver reports (cuOpt did so for
  a MIP column in no row): one error line, then the usual fallback solves.
- **cuOpt: a MIP solution that breaks a row, a bound or integrality is
  refused** and treated as a numerical error.  Without presolve cuOpt can
  drop a row whose columns are all fixed and end optimal at a point that
  violates it.
- **The message of a repeated uid or name says which of the two is repeated**
  and the element that repeats it.
- **No seepage or discharge-limit warning for a rounding difference**: a
  segment that is zero at its break-point was reported at -9e-16 m³/s.
- **Daily close of a battery with `eini` above `emax`**: the check follows
  `Battery.active`, `cycle_close` and the phases, and gives the same
  verdict for inline values and for tables.  Before, a retired battery
  given inline was refused and the same data in a table passed.  It is now
  part of `sanity_options.bound_check`.
- **The bound check reads tables with a `scenario` column**, as the LP does;
  before, it skipped them without a word.
- **`gtopt_check_json`: the engine step runs `gtopt --check-options`**, with no
  LP build and no time limit.  Input errors (exit 2) are read as such, and
  an engine that could not run is critical, not a note.

## [1.5.1] - 2026-12-26

### Added

- **`gtopt_daily`: daily limits in the PCP week.**  The Maule electric
  extraction stays under 30 m3/s of daily mean (`--maule-daily-electric`) and
  the net drawdown of Ralco under its maximum of each day (`--daily-drawdown`,
  operation order B-06).  Both are on; `--legacy-profile cen` turns them off.
- **`laja_delivery_shape`** (`--irrigation-option`): irrigation deliveries of
  the Laja free over the blocks (`per_block`, default, as PLP) or one flow per
  stage (`stage_uniform`).  The Maule has the same choice in `res105_shape`.
- **`gtopt_daily --instructions FILE`: daily instructions of the Coordinador.**
  An AMPL input file with the operating instructions of the PCP week.  The
  shipped `instrucciones_cen.tampl` has the minimum flow and load pick-up of
  Pangue, the load pick-up of Antuco and the summer rule of Angostura (daily
  report, section 3.4); copy it and edit it for another day.  Every
  instruction has a description, source, date, days in force and season.
- **`gtopt_daily --instructions`: hydro orders of 2025 and 2026.**  The shipped
  file also has the levels of Pangue and Colbún, the flows of Pangue, the
  constant generation of Antuco in the irrigation season, the plants without
  CPF, CSF or CTF and the maximum power of Rapel in a flood.  New names for
  own files: `volumen`, `volumen_a_cota`, `caudal_diario`, `reserva`, `dias`
  and the conditions `bajo` / `sobre` of `horas`.
- **`gtopt_daily --instructions` in every stage.**  The daily instructions also
  hold in the later stages, in the form of each kind of stage: real hours,
  typical period or plain load blocks.  Each instruction documents whether it
  is exact, approximate or not applied there.  New: `etapas=`, `disponible=`,
  `duracion_etapa()` and `--instructions-stages {all,week}` (default `all`).
- **`gtopt_daily --instructions historial`: expired orders since 2020.**  The
  hydro orders of 2020 to 2025 that are over, written as constraints to copy
  when a similar one comes out, and an index (CSV) of every order of the daily
  reports since 2020.  New name for own files: `potencia_disponible` (full
  load).  The current file also keeps one unit of Abanico on (5 MW).
- **`gtopt_daily --instructions amm|coes|cammesa|ons`: orders of other
  operators.**  Guatemala, Peru, Argentina and Brazil, 2022 to 2026, each with
  its `_historial`.  New names for own files: `estado`, `partida`,
  `energia_diaria`, `reserva_sistema`, `demanda`, `volumen_util`,
  `caudal_previo`, `volumen_previo`, `horas(dia=, primera=)` and
  `reserva(sentido=)`.
- **`reservoir_periodic_bounds = "none"`** and
  `plp2gtopt --typical-day-volume none`: on a periodic stage only the
  start and end volumes of a reservoir keep their limits, as when the
  blocks are not chronological.
- **One file with every option default**:
  `share/gtopt/gtopt-defaults.conf` now holds the built-in default of every
  option of `options`, plus those of `FutureCost` and `simulation` (607
  entries, 289 before).  An option without a built-in value has a comment
  line that says what gtopt does when it is not given.  No default value
  changes.  `gtopt --show-defaults` and `--options-registry-json` list the
  new entries.
- **Options ordered by group**: the defaults are edited in
  `share/gtopt/defaults/<group>/<subgroup>.conf`, and
  `tools/defaults_tree.py` assembles `gtopt-defaults.conf` from them.  gtopt
  still reads that one file.  `docs/reference/options/` lists every option
  with its group, the moments of a run when it applies (build, forward,
  backward, simulation and others), and its name in the JSON, `--set`, the
  command line, igtopt and PAMPL.
- **`Reservoir.periodic_bounds`**: the same choice (`first_last`,
  `last`, `none`) per reservoir, one name or one per active stage;
  `plp2gtopt --typical-day-reservoir NAME=MODE` writes it.
- **Ramp shared with the reserve** (`Commitment.reserve_ramp_minutes`,
  off by default; `pbcep2gtopt --reserve-ramp-coupling`): the hourly ramp
  used within the delivery time of the reserve, plus the reserve, stay
  within the unit's ramp.  Outputs `reserve_ramp_up_dual` /
  `reserve_ramp_down_dual`.

### Changed

- **`maule_reserve_rows = month_end` in the `agreement` irrigation model**
  (it was `per_block`): the 129 hm3 floor of Laguna del Maule and the
  ordinary-reserve accounts are one row per stage, on its final volume, and
  the floor holds only in the stage that closes a month.  Per
  block, they held on the typical day that the month repeats: a shortage at
  its start gave SDDP cuts of up to 11.2 MUSD/hm3, now at most 0.7.
  `--irrigation-option maule_reserve_rows=per_block` goes back.
  The La Invernada economies use the same row, and the deficit of the Laja
  districts is that of the stage average (`laja_district_deficit =
  stage_average`): the agreements set volumes and mean flows of a period,
  not blocks.
- **The `agreement` irrigation model uses the operation tables**
  (`operation_tables = tables`, before only in the `plp` model).  With the
  bound rules, each month's use of the ordinary reserve of Laguna del Maule
  was capped at the rule of the volume at the start of the month, without
  the share of that month's inflow, so in dry years the lake stopped above
  its 129 hm3 floor with Resolution 105 water still short.
  `--irrigation-option operation_tables=rules` goes back.
- **`plp2gtopt --typical-day-volume` is `auto` by default** (it was `last`):
  it writes `Reservoir.periodic_bounds` per stage, `first_last` on a stage
  of up to 10 days (a PLP week) and `last` on a longer one (a month), and
  `none` in the reservoirs whose plant moves less than 1 % of the useful
  volume in a day (El Toro and Laguna del Maule).  `gtopt_daily` applies the
  rule to its own stages.  gtopt keeps `reservoir_periodic_bounds = last`.
- **`plexos2gtopt --plexos-native-ucs all|ramps|none`**: hard PLEXOS user
  constraints that one gtopt field states exactly leave the user
  constraints: units off in every hour, plants with a maximum total output,
  bans on starts and flow limits of one line.  The optimum does not change.
  Default `all`; `ramps` (set by `--legacy-profile cen`) is the previous
  output and `none` keeps every row.
- **`plexos2gtopt --min-stable-level csv|carry`**: a unit whose minimum
  output is zero (<= 0.01 MW) during a whole day keeps the hourly
  minimums of its last day with one (`carry`).  Default of
  `--source-profile cen`: the CEN PCP drops most minimums from day 3 on,
  which let a unit be on at 0.01 MW and offer its whole range as
  reserve.  `csv` keeps the file; generic conversions do not change.
- **Continuous result streams are dense by default** (`gtopt`,
  `output_dense_continuous`, default `true`): the `_sol` tables of
  continuous columns and every `_cost` table have one row per (scenario,
  stage, block) cell where the variable exists, 0 values included, like
  the dual tables and the integer `_sol` tables.  A missing row now means
  that there is no such variable in that cell (inactive element), no
  longer "zero".  Values that only round to
  0 are written as 0: `output_drop_rounded_zeros` acts on sparse streams
  only.  A stream whose values are all 0 has rows, and so a file with
  `output_write_empty = false` too.  `FlowRight/fail_sol` / `excess_sol`
  rebuilt from the flow column and `Generator/usage_on_sol` /
  `usage_ramp_sol` follow the same rule.  `--set
  output_dense_continuous=false` restores the former files.  On a CEN
  case of 36 stages x 8 blocks the tables have 55 % more rows and the
  same size on disk within 1 %.

### Fixed

- **Overflow spill on periodic stages** (`spill_mode = overflow` or
  `overflow_mip` with `periodic_bounds = last`, the default for monthly
  stages): the spill law reads the volume limits of the last cycle again.
  It used the solver's infinity (1e20) as a volume, so the rows had
  coefficients of 1e-19, the spill was capped at half the spillway
  capacity and did not depend on the level, and `overflow_mip` allowed no
  spill at all.
- **An unlimited bound was read as a number** (1e20 with CPLEX, 1e30 with
  CLP and CBC; HiGHS was not affected):
  - `ReserveZone.scr_min`: an inverter-based generator without `pmax` added
    `scr_min` x 1e20 to the fault-level requirement; it adds nothing now.
  - an `OperatingMap` on a hydro turbine rejected a reservoir without `emax`
    ("a volume axis covering the reservoir's volume range").
  - `production_factor_mode = taylor` with a reservoir without `emax` put
    the production factor at 1e20 hm3 in the guard row of the turbine.
  - SDDP feasibility cuts: an empty reservoir without `emax` could be moved
    to 1e15 hm3 before the elastic solve.
  - `ac_check` and `ldf_ac_check`: a generator without `pmax` took the whole
    distributed slack.
- **`plexos2gtopt --uc-fuel-variants merge` (the default) halved four
  units.**  A variant whose status is the sum of other variants (PLEXOS
  `CANDELARIA_1_CA_GNL`, `QUINTERO_1A_CA_GNL` and their twins) was merged with
  them, so the unit could give at most half of its output.  It now stays apart.
- **A limit read from an operation table could be lost with CPLEX.**  In a
  user constraint with one side (`<=` or `>=`), an `operation_table` term
  above 8192 also moved the open side, which CPLEX writes as 1e20; the row
  became a range with a wrong limit, without a warning.
- **`Plant.uniq_mutex` and `Plant.n_units` did nothing, without a warning,**
  when the commitments gave their generator by name.
- **Maule, `irrigation_sign_form = balance_cost`: the mandatory saving and
  return are no longer charged as undelivered Res. 105 water.**  The target of
  `maule_resolucion_105` goes down by the fixed part of the 2025 agreement.
  The dispatch is the same; the reported cost, the relative gap and the
  undelivered water were too high.
- **Crash at the end of a thread that ran HiGHS** (SIGSEGV in
  `pthread_detach`, seen in an SDDP cascade on Ubuntu 24.04, about 1 run
  in 160): HiGHS told its worker threads to leave before detaching them.
  gtopt now builds and ships the fork `gtopt-1.16.1-dse.9`.
- MIP start: the elastic repair LP uses the primal feasible point of a
  barrier that ended without a clean dual solution, as the verify LP does
  (`dive.verify_accept_tol`), in place of a second solve with crossover.
- MIP start: an LP relaxation whose barrier without crossover ends not
  optimal is solved again with crossover, before the algorithm fallbacks (a
  simplex from scratch without presolve).
- **CLP / CBC with `algorithm = barrier`**: gtopt cannot run the CLP
  barrier and runs the primal simplex.  It now says so in one warning, and
  `barrier_eps` no longer changes the dual tolerance of the simplex.
- **MindOpt with `crossover = none`**: gtopt sent a value that MindOpt
  2.3.0 refuses, so the crossover still ran, without a warning.  The solve
  now stops at the interior point.  The SDDP passes that choose `none`
  themselves get this too.
- MIP start: a repair sub-MIP proven infeasible is solved again with the
  integers one row further free, within the same time limit
  (`dive.sub_mip_time_limit`).  When nothing more can be freed, those
  integers go back to the first candidate and are held, and the elastic
  repair rounds run once more on the others.
- `gtopt --solvers`, solver validation: a message logged in the child
  process through the logger of the parent could be lost, or block the
  child until the probe timeout.  It is now written directly.
- LinDistFlow SLP in the mixed DC / LinDistFlow model: the reactive flow of
  a boundary branch was withdrawn again at every iteration, so voltages
  drifted and the re-solve could become infeasible.
- LinDistFlow SLP: a NaN or infinite AC term stops the run with an error
  and never reaches the solver.
- `install.sh` installs exactly cuOpt 26.10.1, the tested release, not the
  newest one on PyPI.
- `gtopt --help` no longer lists the deprecated flags; they are still
  accepted, with their warning.
- The build without Arrow (`GTOPT_USE_ARROW=OFF`) works again with unity
  batches and g++.
- guiservice-plus: `parse5` 8.1.1 fixes a denial-of-service advisory
  (GHSA-wp8c-jm64-5g84) in a development-only dependency.
- `tools/setup_sandbox.sh --check` warns about a small ccache or a missing
  shared level, and BUILDING.md explains how to switch a solver version.

## [1.5.0] - 2026-12-25

GTOpt 1.5.0 strengthens the numerical core, power-system security and
the solver toolchain around them.  The sparse LU moves to the standalone
gtopt-lu library and gains threshold pivoting, block-triangular ordering
and equilibration.  Every release now ships the pinned gtopt HiGHS fork
(`gtopt-1.16.1-dse.8`) with HiPO, and `gtopt --version` / `gtopt --solvers`
report the exact build of each solver library.  Corrective N-1 redispatch
with a 15-minute NTSyCS window and demand-side spinning reserves join a
central options catalogue with `--check-options` and run-config
signatures.  New converters cover AMEBA, Brazilian hydro systems and
five IEEE DataPort energy, reserve and expansion datasets, and the
fuel-carrier family adds diesel, fuel oil, coal and thermal fuels.
The default cascade of `plp2gtopt` and `gtopt_daily` adds a lossless
full-network level before re-enabling line losses.

**Some 1.4.0 inputs need an edit**; see "Upgrading from 1.4.0" below.

### Upgrading from 1.4.0

An input that still sets a renamed or removed key stops at load ("Could
not find member"), except where the table says it is ignored.

| Where | 1.4.0 | 1.5.0 |
|-------|-------|-------|
| `model_options`, `Line` | `loss_cost_eps` | renamed `loss_thermal_cost`, same default (0.1 USD/MWh); converters: `--loss-thermal-cost` |
| `sddp_options` (also per cascade level) | `stationary_gap_ceiling` | removed: delete it |
| `sddp_options` | `state_variable_lookup_mode` | removed: delete it |
| `sddp_options` | `simulation_state_mode` | ignored: the simulation pass is always free |
| `LngTerminal` | `spillway_cost`, `spillway_capacity` | `flare_cost` (\$/km³ of gas) and `flare_capacity` (km³/h) with `surplus_mode: "flare"` and a `gas_node`; the units change, so convert the values |
| `LngTerminal.surplus_mode` | unset: outlet inferred from the data | unset means `hard`: name the outlet |
| storages: `efin_cost: 0` | meant a hard end target | input error: write `efin_mode: "hard"`, or drop the key |
| Python tools | Python 3.8 or newer | Python 3.11 or newer |
| `transition.inherit_cuts_lb_failed` | `error` | removed: `warn` (default) or `purge` |
| `UserConstraint` | `penalty: 0` meant a hard row | input error: write `penalty_mode: "hard"`, or drop the key |
| `ReserveZone` `urcost`, `drcost`; `reserve_shortage_cost` | negative values accepted | rejected |

Results can also change without an edit: the CHANGELOG entries below name
each default that moved.

### Highlights

- **Builtin LU stability layer (`gtopt-lu`).**  Threshold pivoting,
  BTF + minimum-degree ordering, exact power-of-two equilibration and
  condition-number estimates let the builtin LU factor raw LP bases and
  AC Newton Jacobians without failing on the first tiny pivot.
- **Pinned HiGHS fork with HiPO everywhere.**  Linux tarballs, the
  Windows zip, sealed packages, `install.sh` and CI all build the same
  pinned `gtopt-community/HiGHS-dse` commit with HiPO; a MIP interrupt
  now reaches HiGHS's inner LP solves in ~0.3 s instead of ~39 s, and
  `solver_options.dse_carry_over` can keep DSE weights across added cut
  rows (~25 % median warm-re-solve CPU saving on the dep86 dump).
- **Corrective N-1 security and reserves.**  `contingency_mode =
  "corrective"` models post-outage generation and load redispatch with
  per-contingency DC angles, optional 15-minute NTSyCS Art. 5-30 window,
  generator contingencies, nodal `ps` / `pe` security prices and
  demand-side spinning reserves (`ReserveProvision.demand`).
- **Options catalogue, `--check-options` and run signatures.**  Every
  option of gtopt and its Python tools is extracted from the code into a
  checked catalogue, validated without solving by `--check-options`,
  fuzzed by `tools/fuzz_options.py`, and summarized by RFC 8785
  `model` / `result` / `config` SHA-256 signatures in `gtopt_manifest.json`.
- **Fuel carriers.**  Diesel, fuel oil, coal and thermal-fuel supply
  chains (supplies, cargo arrivals, routes, tanks/stockpiles, blends,
  heat demand and `Generator.fuel_schedule`) join gas and LNG on the
  shared carrier model.
- **SDDP forward sampling from apertures.**  Opt-in
  `forward_sampling_mode = "apertures"` draws forward states from the
  phase's aperture list so persistent paths cannot stall the lower bound
  at a solver tie-break vertex (#1112).
- **Laja and Maule irrigation agreements.**  `plp2gtopt` follows the inflow
  of each hydrology and PLP's between-stage values; the Maule offtakes are
  hard by default (`maule_offtake_slack = none`), and
  `agreement_requirements = error` stops the conversion instead of warning.
  Reservoirs that empty in less than a day (PANGUE) run on a daily cycle
  without a state variable.
- **New converters and benchmarks.**  `ameba2gtopt`, `almeida2gtopt`
  (`8pp1-dq41`), `pdftables2gtopt` (`lng_trailer_pgds33`), five IEEE
  DataPort reserve / expansion datasets (`79ag-as92`, `rekw-2362`,
  `fcqy-6y53`, `1pp0-9032`, `sfpe-q376`), `gtopt --solve-mps` and the
  `gtopt_check_solvers --corpus` matrix.

### Added

- **`model_options.reservoir_periodic_bounds`** (`first_last`, `last`) and
  **`plp2gtopt --typical-day-volume`** (`off`, `last`, `first_last`): the
  volume of a reservoir follows the path of the typical day that a monthly
  stage repeats, with its limits on the last day or on the first and the
  last (internal #1257).  `plp2gtopt` writes `last` by default;
  `--legacy-profile cen` keeps the balance of PLP.
- **PEHUENCHE without a volume state between stages** in `plp2gtopt`,
  `plexos2gtopt` and `gtopt_daily` (`--daily-cycle-reservoirs`, default
  now `PANGUE,PEHUENCHE`).
- **`install.sh --all`**: downloads, builds and installs every repository of
  the project from source, in order: gtopt-lu, HiGHS-dse, gtopt with its
  Python tools, gtopt-dynamics and gtopt-cases.  `--with-dynamics` and
  `--with-cases` add only that part.
- **`gtopt_daily build --service-dates FILE`**: earlier service dates of
  batteries and generators than the PLP's (CSV `class,name,date,source`).
- **`solver_options.mip_root_diving`** (`auto`, `off`, `early`, `late`;
  gtopt HiGHS fork `dse.8`): dive in the LP at the root node of a MIP for
  a first solution, before the root cuts or after the other heuristics.
  `auto` (the default) leaves the choice to the fork.
- **cuOpt LPs use the HiGHS crossover by default** when the loaded cuOpt
  has `crossover_backend` and gtopt's libhighs provides it; MIPs and older
  libraries keep cuOpt's own.  `crossover_backend = native` in `cuopt.cfg`
  (or `GTOPT_CUOPT_CROSSOVER_BACKEND=native`) restores it.
- **`solver_options.basis_lu`** (`auto`, `native`, `gtlu`): the sparse LU
  of the HiGHS simplex basis.  `auto` (the default) is gtopt-lu for an LP
  where the HiGHS fork was built with it, 8 to 18 % fewer cycles per solve
  on SDDP, hydrothermal and unit commitment LPs, and the LU of HiGHS for a
  MIP and for the retries of an LP that failed; `native` is the LU of HiGHS always.

- **`model_options.storage_cap_margin`** (hm³, default 0): lets the volume of
  a reservoir or water right pass its cap a little inside a stage, so that a
  full storage has one water value and its SDDP cuts keep the right sign.
  `plp2gtopt` writes 0.01 hm³ in cases with a Laja or Maule agreement
  (`--storage-cap-margin`; 0 = exact caps).
- **`plp2gtopt` writes `sddp_options.fcut_inward_margin = 10`** (10 solver
  tolerances, 1e-5 hm³) in SDDP and cascade cases with a Laja or Maule
  agreement: a chain of feasibility cuts no longer drops a hydrology for an
  excess of 1e-7 relative.

- **Rights granted from a lake volume keep their slope in the SDDP cuts**
  (`VolumeRight.start_set_volume`, `start_set_slope`; irrigation option
  `grant_volume_slope`, `cut` in the `agreement` model, `none` = PLP): without
  it the lake was undervalued before the January and December grants and the
  cut was not valid at larger volumes.
- **`maule_offtake_slack = none`** (default of the `agreement` model): the
  Maule offtakes have no priced deficit.  The shares are exact, and Melado, fed only by its own river, takes
  the least of its share, its canal and the river inflow of each hydrology.
  COLBUN out of service in an irrigation stage gives a warning (move the
  maintenance from March to April, or split it by unit); the offtakes stay hard.
- **`agreement_requirements`** (`warning` default, `error`): with `error`, case
  data that the Maule agreement cannot work with stops the conversion and no
  case is written (`--irrigation-option agreement_requirements=error`).
- **Irrigation options** `maule_offtake_slack = all` (a canal without water no
  longer cancels the Resolution 105 delivery of the others)
  and `maule_reserve_electric` (`once_a_year` in the `agreement` model,
  `each_entry` = PLP).

- **The `agreement` irrigation model follows the inflow of each hydrology**
  in the Maule irrigation deficit and its cap, the Laja net requirement and
  the demand of the first irrigators, as PLP does (`maule_deficit_inflow`,
  `maule_irrigation_cap_inflow`, `laja_qdefm_inflow`, `laja_primary_target`;
  `mean` = the former mean of the hydrologies).

- **`margen_piso` option of the Maule agreement** (hm³, default 0.01;
  `--set ampl.conv_maule.margen_piso=0` for the exact floor): a small margin over the 129 hm³ floor
  of Laguna del Maule that makes the water value of an empty lake unique.

- **Operation tables** (`operation_table_array`): numbers computed at the
  start of each (scenario, stage) from reservoir volumes, seepage, inflows,
  balances of rights and values of the previous stage.  They set bounds of
  flow rights (`fmin_table`, `fmax_table`), stage-start balances of volume
  rights (`start_set_if`, `start_set`, `start_add`) and right-hand sides of
  user constraints (`operation_table('table').output`), and follow each
  sampled inflow and aperture.  gtopt and `gtopt_check_json` check them;
  igtopt, the naming dialects and `gtopt_daily` know them.  See
  [input data §3.46](docs/input-data.md#346-operation-table).
- **Laja and Maule agreements with PLP's between-stage values**
  (`operation_tables = tables`, default of `--irrigation-model plp` with
  SDDP): regime, reserve rights, compensation, La Invernada class and
  economies, and Laja rights come from operation tables.

- **PAMPL run-time options `ampl.<module>.<param>`** (`gtopt`,
  `gtopt_expand`): a `.pampl` file may start with `module NAME;` (its
  params are stored as `NAME.<param>`, bare names resolve to the module
  first) and declare options as AMPL params with a default,
  `param p [>= a] [<= b] [binary|integer] default v ["doc"];`.  Values
  come from the default < `options.ampl` (planning JSON, module -> param
  -> number) < `--set ampl.NAME.p=v` < a cascade level's `ampl` map (that
  level only; it rebuilds the level).  The global values are applied
  before parsing, so they also reach folded uses (penalties, derived
  params, rhs lists); a level override of a folded param is an error
  naming the use.  An unknown key is an error with the nearest declared
  options (a warning for a module the level's file filter dropped), a
  fixed (`=`) param or a value outside the declared domain is an error.
  One INFO line per option (value, source); the effective value, default
  and source are on the param in `gtopt_state.json`.
  `gtopt --list-ampl-options` lists the declared options without
  building an LP.  `gtopt_expand` writes `module conv_laja;` /
  `module conv_maule;` under `irrigation_sign_form = balance_cost`
  (legacy output unchanged).  A case without `module` and `options.ampl`
  builds the same LP as before.

- **Cascade levels without some case files** (`gtopt`, `plp2gtopt`):
  a level's `exclude_files` / `only_files` (basename or glob) leaves
  out, or keeps only, the named case files (JSON fragments listed in
  `system.system_files` and `.pampl` files).  `plp2gtopt` writes each
  irrigation agreement as a self-contained pair
  (`<tag>_water_rights.json` + `<tag>.pampl`) and gives every uninodal
  level (`use_single_bus`, inherited; never the last level) an
  `exclude_files` with those pairs, so the uninodal levels solve
  without the agreements (`--no-cascade-exclude-agreements` keeps them
  everywhere).  The Python tools follow `system_files`.

- **VolumeRight `reset_debit_mode`** (`"spent"` default | `"remaining"`):
  state convention of the `reset_debit_right` in the `reset_debit` row.
  `spent` keeps the up-counter row `eini + g = provision` (LP unchanged);
  `remaining` takes the debit as a remaining allowance a = A − g (A = the
  debit right's `emax`) and emits `eini − a = provision − A`, the same
  feasible set with the reservoir sign in SDDP cuts (Laja
  `laja_vol_gasto_anticipado`, PLP IVGAF).  An unknown value is a parse
  error; the mode without `reset_debit_right`, or `remaining` with a debit
  right that has no `emax`, is a validation error.
  Same row name and `reset_debit_dual` in both modes.
- **Irrigation agreements r3** (`gtopt_expand`, `plp2gtopt`; agreement
  text first, PLP where the text is silent):
  - `--maule-savings-agreement a2025|off`: own switch for the 2025-2035
    Acuerdo de Ahorro y Devolución JVRM–Pehuenche–Colbún.  Unset, the
    `maule_savings` item decides (agreement on, plp off);
    `--legacy-profile cen` sets `off`; an explicit value wins.  Without
    `--maule-agreements` the built-in data
    (`gtopt_expand/templates/maule_agreements_2025.json`) apply.
  - A25 §4.b: in a deficit with Laguna del Maule above 800 hm³ on 1 Sep
    the caps follow the Convenio Riego–Endesa curve
    (`deficit_caps.above_trigger = convenio`, default; `res105` = before).
  - A25 §6 on in the built-in data: Colbún ≥ 422.3 m.s.n.m. (956.44 hm³)
    on 1 Oct net of the savings, hard under `hard_first`.
    `colbun_level.elevation_volume_curve` (cubic, CEN IPLP `Vol_COLBUN`)
    fills `volume_422_3` when it is not given; it also drives the
    Pehuenche 1.6 gate.
  - Fallback unserved-irrigation costs (configs without them) follow the
    CEN PLP November 2026 plpmaulen.dat: 600 / 400 USD/(m³/s·h) (Maule /
    Res. 105), not 1000.
  - `invernada_relaxation = elastic | plp` (agreement default
    `elastic`): 1947 art. 8 always on; La Invernada's spill counts as
    release; the storing slack is priced VOLL × energy factor; releasing
    more than the inflow is free.  `plp` keeps RelaxInvern and the
    CostoEmbalsar / CostoNoEmbalsar steering costs.
  - `laja_electric_cost = none | plp` (agreement default `none`): drops
    PLP CQVar(IQDE) (1150 USD/(m³/s·h) × 1.5 = 479 167 USD/hm³ in
    Dec–Jan), not an agreement term (2017 Acuerdo Art. 3 c);
    `laja_electric_cost_usd_hm3 = X` sets an explicit uniform cost.
  - `maule_irrigation_cap_inflow = mean | hydrology`: QDefRiego of the
    `maule_deficit_tope` cap per scenario / aperture (needs
    `FlowRight.fmax_rule`).
  - `maule_zone_thresholds`: agreement default `curve2025` (upper /
    intermediate boundary 670 hm³, JVRM Memoria 2025-26; extraordinary
    reserve from the PLP data); `plp` under the plp model.

- **`FlowRight.fmax_rule`**: hydrology-dependent cap, the twin of
  `fmin_rule` (`axis = "inflow"`): the block cap is `min(fmax, clamp(a +
  k·Q, floor, cap))` with `Q` the same-stage inflow of `flows`,
  re-evaluated as data per scenario, SDDP aperture and sampled forward
  realization (`apply_inflow_bound_rules`).  The own `fmax` always stays
  a bound; `combine` is refused.  Used by the Maule irrigation cap of
  each hydrology, `max(QRiego − QHoyaInter, 0)` (PLP GetQsMaule).

- **`monolithic_options.mip_start.reuse_verify_solution`** (default
  `true`): when the final integer solution is the verified start, the
  verify LP's primal and duals are published without solving the final
  fixed-integer LP, if no floor of the unserved guard carries a multiplier.
- **`sddp_options.aperture_timeout_floor`** (default 2 s; per cascade level
  too): shortest adaptive warm aperture time-out, a fixed 2 s before.
- **`sddp_options.aperture_barrier_after_timeouts`** (N, default 0 = off;
  per cascade level too): a (scene, phase) cell with N warm aperture
  solves stopped by their time limit solves the rest of its apertures
  directly with barrier + crossover instead of trying the dual simplex
  first.  `aperture_barrier_reset` (default true) gives it one dual
  try per backward pass and clears the count when that is optimal.

- **`plexos2gtopt --reserve-requirement-cost off|plexos`** (default
  `off`): the objective coefficient of the PLEXOS CPF requirement
  variables (CEN PCP: 10 $/MW) is no longer carried onto the native
  `ReserveZone` requirement; the provision is still priced.  `plexos`,
  set by `--legacy-profile cen`, keeps it.
  **`--reserve-contingency-cost off|plexos`** (default `off`) does the
  same for the largest-contingency variables (`MaxLoad_SEN` 1000 \$/MW,
  `MaxInjection_SEN` 0.01 \$/MW); their bounds stay.
- **`ReserveZone` with planes: `*requirement_sol` and `*contingency_sol`
  are computed from the planes and the candidates.**  They used to print
  LP columns that are bounded only from below, so without a cost they
  could show more than the requirement.  The LP is unchanged.

- **`gtopt-daily build --layout months`** (the default stays `splice`):
  the PCP week, the rest of the first month in weeks (`--month-weeks 4`),
  an elastic week of 4 to 10 days that ends on a month boundary
  (`--elastic-days`) and then the calendar months, one phase and one
  typical-day stage each.  `--weekly-months N` splits the first N
  months in four weekly stages inside their phase.  `--first-month-phase one`
  does the same with the weeks after the PCP week.  The week after the PCP week keeps the PCP
  inflow (`--known-inflow-weeks 1`) and the PLP hydrologies after it are
  conditioned on it (`--inflow-condition ar1`), so the inflows no longer
  jump from the PCP level to every historical year in one stage.  `--month-blocks pet` (default) uses 12 contiguous blocks (4
  in the solar hours, 4 from sunset to the end of the evening peak, 4 in
  the rest of the night) with cuts per month derived from the PET 2027
  load blocks (`python -m gtopt_daily.pet_cuts`), `sscc_cne` uses `--month-grid` (default `sscc_cne12`, 12 blocks) and, from
  month 23 of the PLP base on (`--month-tail-after`),
  `--month-tail-grid` (default `sscc_cne`, 9 blocks), `plp` the 5 PLP blocks as they are.  Solar, wind and
  demand get their hour-of-day shape (`--month-shapes hourly`): solar
  from the sun of each date, wind smoothed, demand from CEN's hourly
  profiles in the PLP workbook, with PLP's energy per unit kept.
  `--month-days workday_holiday` gives
  the weeks, the bridge and the first 12 months a working day and a
  holiday (8 + 5 blocks) linked by a cycle group.
  `gtopt-daily coarsen` puts the week on the blocks of such a case.

- **`plexos2gtopt --battery-self-discharge lithium|plexos`** and
  **`gtopt-daily build --battery-self-discharge lithium|pcp`** (default
  `lithium`): a PLEXOS battery without a `Self Discharge Rate` takes
  gtopt's lithium default (2 %/month) instead of an explicit 0, which left
  every operating battery of the CEN PCP lossless.  A shipped rate, 0
  included, and the 0 of pumped storage are kept.  A battery that a hard
  row holds at a state of charge the loss does not allow keeps 0 in those
  stages, with a WARNING naming the battery and the hours (CEN PCP
  2026-11-03 / 11-09: `BAT_ANDES_2A_FV`).  The daily build also removes
  the zeros of PCP cases converted earlier and reports how many.
  `--legacy-profile cen` selects `plexos` / `pcp`.
  `plexos2gtopt --default-storage-loss` now covers reservoirs only.

- **Cascade `transition.demand_loss_estimate`** (`none` default |
  `previous_level`) and **`transition.demand_loss_scale`** (default 1):
  a level solved without line losses serves an analytic estimate of
  them.  The previous level's line flows give `R/V²·f²` per line
  (`lossfactor·|f|` without resistance), and one factor per (stage,
  block), expected loss over expected served demand, is added to the
  `lossfactor` of every demand of the level; battery-charge and pump
  loads get none.  No loss variable, no second flow column.  Ignored
  with a warning on a level whose lines model losses; never passed to
  the next level; restored on `--hot-start`.  The factors are logged and
  written to `demand_loss_estimate_<level>.csv`.  Unset or `none`: the
  LP is unchanged.  See `docs/methods/cascade.md` §3.4.
- **`Reservoir.no_spill_reason`** (string, unset by default): states
  that the reservoir has NO spill route on purpose and why.  Metadata
  only, the LP is byte-identical with or without it.  `gtopt-net
  hydro-check` (`reservoir_spill`) then reports an info
  `no_spill_by_design` with the reason instead of the `no_spill`
  warning.  `plp2gtopt` and `plexos2gtopt` set it for the CEN reservoirs
  of `gtopt_shared/data/hydro_network/no_spill_by_design.csv`: ELTORO
  (Lago Laja, a natural lake that cannot fill, modelled without spillway
  or rebalse).  The same table now drives the never-drain lists of both
  converters (`_DRAIN_KILLED_RESERVOIRS`, `DEFAULT_NEVER_DRAIN`), so the
  topology is unchanged.
- **`Commitment.prohibited_zones`** (rough-running / forbidden operating
  zones, `[{"lower": L, "upper": U}]` MW, at most 15): the committed
  output never lies strictly inside `(L, U)`.  A technical minimum cannot
  express a gap inside `[pmin, pmax]`; the zones are a disjunction with
  one band binary per allowed band and block: `Σ_k y_k = u`,
  `Σ_k L_k·y_k ≤ p ≤ Σ_k U_k·y_k` (Lee & Breipohl 1993; PLEXOS Rough
  Running Point / Range).  The up / down reserve headroom of the unit's
  `ReserveProvision`s stays inside the selected band
  (`p + Σ r_up ≤ Σ U_k·y_k`, `p − Σ r_dn ≥ Σ L_k·y_k`).  Integer
  commitments only (chronological stage, not relaxed, energy-block,
  `method = monolithic`, e.g. the PCP week); under SDDP / cascade or on
  a relaxed / non-chronological stage the zones are not emitted (INFO),
  no relaxed form.  `model_options.use_prohibited_zones` (default true)
  switches them off.  `plexos2gtopt --prohibited-zones all|model|off`
  (default `all`; `--legacy-profile cen` = `model`) reads the PLEXOS
  Rough Running Point / Range per band (CEN PCP: ANTUCO_U1 60.4–79.9 MW,
  ANTUCO_U2 60.4–69.9 MW, PANGUE_U1/U2 21–80 MW).  plp2gtopt: PLP has
  no prohibited zones.
- **P2L line-loss pieces** (`tangent_signed_flow`; unset = unchanged
  LP): `line_losses_pwl = mean_value` lowers the secant pieces by
  `c·w²/6`, the least-squares (mean-value) line of `c·f²` per piece
  (zero mean error; error in `[−c·w²/6, +c·w²/12]`, so it falls below
  `c·f²` near the nodes), and always stamps them on the signed flow as a
  `±f` row pair (one-way: `s·f`): no |f| proxy, abs rows, chord, SOS2
  λ ladder or overflow columns on any line (`loss_secant_segments` /
  `loss_use_sos2` ignored with a warning), so the loss column
  bound `c·F²` is the only upper limit of the loss.  New
  `line_losses_secant_nodes = uniform | quadratic` (model_options and
  per-line `Line.line_losses_secant_nodes`) places the secant-family
  nodes at `x_j = F·(j/m)²`, narrow pieces near zero flow (kept uniform
  under an L > 1 chord of `secant` / `centered`).  `mean_value` +
  `quadratic` is the P2L layout: with K = 16 the PWL error aggregated
  over typical flow densities is below 0.1 % of `c·f²`, while
  `centered` + uniform keeps a `+c·w²/24` bias per piece.
  `--set model_options.line_losses_pwl=mean_value --set
  model_options.line_losses_secant_nodes=quadratic`.
- **Water travel times on periodic stages, also under SDDP / cascade**
  (`model_options.periodic_water_travel`, default `false`; read with
  `use_water_travel_time = true`, also `false` by default).  **Off by
  default because the travel times are unvalidated**: they come from our
  own calculations only.  With both options on, the delay of every
  routed link (Waterway, Turbine outlet, Reservoir spill, FlowRight)
  wraps around the period of a periodic stage (`Stage.periodic`, default
  `period_hours` set; block sampling): the arrival of block b is the
  release `τ` real hours earlier modulo the period (lag: time-overlap
  weights over copies of the period; buffer: the Nash cascade in its
  periodic steady state).  Mass-conserving per period, no in-transit
  state variable, so SDDP / cascade cuts keep their dimension; `τ ≥`
  period is folded (one warning per link).  Load-duration stages of
  SDDP / cascade keep instantaneous links (one INFO line).  With the
  option unset every LP is unchanged.  Cases:
  `cases/water_travel_time/travel_periodic_*` and
  `cases/water_travel_orero/orero_periodic*`.
- **Hydro outflow ramp / daily band (`Waterway.flow_ramp`,
  `Turbine.flow_ramp`)**: environmental hydropeaking limits on a hydro
  flow column — `ramp_up` / `ramp_down` [m³/s per h] between consecutive
  blocks, `daily_band` [m³/s] (max − min per 24 h day, two auxiliary
  columns per day), `initial_flow` before the horizon; the first block
  wraps on a periodic stage and links the previous stage of the same LP.
  Hard by default; `penalty` / `soft` price the slacks (default
  VOLL × energy factor, the energy value of the water).  Chronological
  stages only (one INFO line otherwise).  Switch:
  `model_options.use_flow_ramp` (default `true`; `false` keeps the data,
  builds no row).  Converters: `plp2gtopt` / `plexos2gtopt --flow-ramp
  NAME:key=val,...`.  The PCP `RALCOramp_max_e*` rows stay user
  constraints: they are daily energy budgets, not ramps.  Cases:
  `cases/hydro_flow_ramp` (e2e `flow_ramp_*`).

- **`solver_options.mip_polish_crossover`** (`none` | `auto` |
  `primal` | `dual`; unset = unchanged, always cross over): crossover of
  the cold barrier fixed-integer LP — the post-MIP polish / dual-recovery
  LP and the fixed LP of a verified MIP start whose MIP
  `mip_start.skip_proven` skips.  `none` publishes the barrier's interior
  optimum and duals without crossover (and clears
  `force_barrier_crossover` for that solve); it applies to a barrier
  picked by `mip_polish_algorithm` / its size rule, to a caller
  `algorithm: barrier`, and to the CPLEX `CPXPROB_FIXEDMILP` barrier pass.
  The fixed LP still reports optimal on CPLEX and HiGHS, with duals and
  reduced costs.  The run log says `barrier no crossover` when it
  applied.  Motivation: on the CEN weekly UC (CPLEX, 18 threads, 1.38 M
  rows) the cold fixed LP of the `skip_proven` path took 185-438 s, of
  which barrier ~30 s and the rest crossover.  `--set
  solver_options.mip_polish_crossover=none`.

- **`gtopt-daily uc --uc-seed-lossless`** (default off): the MIP start
  of the lossy UC week is seeded with the commitment statuses of the
  lossless solution (`monolithic_options.mip_start.seed_solution_file` =
  `uc_<tag>/seed_from_lossless.csv`; the LP relaxation and its bound are
  kept).  With `--uc-losses both` the lossless run goes first; with
  `--uc-losses lossy` the seed comes from an existing
  `uc_<tag>/results_lossless` or from `--uc-seed PATH` (seed CSV or
  lossless results directory).  Every integer commitment is seeded per
  commitment cell by its commitment uid, configuration commitments
  (`Commitment.members`) included; only relaxed ones are listed as not
  seeded in `uc_info.json`.
- **Commitment-keyed MIP-start seed**
  (`monolithic_options.mip_start.seed_solution_file`): the seed CSV also
  takes rows `commitment_uid,block_uid,u` (alone or mixed with
  `generator_uid,block_uid,u` rows in one file, empty cell = the other
  key).  A commitment row seeds that commitment's own integer status, for
  a configuration commitment its y (never the continuous member shares),
  and wins over a generator row.  Seeded values never override a fixed
  status bound (`fixed_status`, `initial_hours` carry-over, must-run),
  also for generator rows; generator rows no longer touch member shares.
  Unknown uids and non-integer commitments are counted in one warning;
  the log reports `MIP-start seed: loaded N statuses (G by generator, C
  by commitment), overrode K targets`.
- **`solver_options.hipo_engine`** (`auto`, `v1`, `adaptive`; gtopt HiGHS
  fork): the HiPO engine of a `barrier_solver: hipo` solve.  `auto` (the
  default) is `adaptive`, which converges where the HiPO of HiGHS 1.16.1
  (`v1`) stalls and leaves the solve to the serial IPX: 312 s vs 745 s on
  the relaxation of a 168 h unit-commitment week.  The gtopt log and the
  HiGHS log both name the engine.
- **Cut coefficients filtered after scaling**
  (`lp_matrix_options.cut_coeff_raw_rel_eps`, default `1e-9`, `0` = off).
  Every cut install (loaded boundary / hot-start cuts, generated SDDP
  optimality and feasibility cuts, shared cuts; SDDP and monolithic) now
  also drops a term whose SCALED coefficient `|a·col_scale|` is below
  that fraction of the row's largest scaled coefficient, moving the
  row's finite side by the term's worst case over the column box (the
  cut stays valid).  The physical filters saw the unscaled row only: on
  the CEN daily UC week (monolithic, 15 loaded boundary cuts) the 55
  gas-tank terms (1e-7..1e-4 USD/unit) landed at 7e-15..7e-11 of the
  row maximum in the LP under the 1e6 α scale, a 1.4e14 cut-row range
  invisible to the coefficient analysis.  The decision is taken on the
  physical row in `filter_cut_row`, so the replay record is the
  installed row.
- **LP coefficient analysis with the cut rows**: after the boundary
  cuts are installed the log adds `LP coefficient analysis with boundary
  cuts` (LP-raw range of the cut rows and the global range including
  them; the flatten-time line never saw cut rows) and `cut coefficient
  filter (boundary cuts)` (terms dropped per rule and the worst rhs
  relaxation in USD).
- **Configuration commitment: one status for several generators**
  (`Commitment.members`).  The fuel or contract variants of one physical
  unit (PLEXOS `NEHUENCO_1_TG_DIE` / `_GNL_A` / `_GNL_B`) share ONE
  integer status y: each member k gets a continuous share u_k with
  Σ u_k = y and its own band `pmin_k·u_k ≤ p_k ≤ pmax_k·u_k` (member
  `pmin`, never `Generator.pmin`).  Start / shutdown / no-load costs, min
  up / down, starts, ramps and the initial state act on y and on the
  configuration output Σ p_k, so a fuel switch while on is no start and
  two variants are never on together.  The members stay `Commitment`
  status elements (`"<name>:<generator>"`, or the member `name`), so
  reserves, inertia, plant exclusivity rows and user constraints read
  u_k unchanged.  `startup_cost_mode = "member"` adds the member start
  s_k = u_k·v (`s_k ≥ u_k + v − 1`, `s_k ≤ u_k`, `s_k ≤ v`), priced with
  the member `startup_cost` and read in PAMPL as the member's
  `commitment("<member>").startup` (a start in that fuel); default
  `"configuration"`.  A single-generator commitment builds the
  same LP as before (byte-identical on 11 UC / reserve cases; level-2
  fingerprint goldens added for `uc_small` and `reserve_sscc_wear`).
  New e2e case `cases/uc_configuration` (CCGT with a diesel and an LNG
  variant that switches fuel while on, one start-up).
- **plexos2gtopt: one configuration commitment per thermal unit
  (`--uc-fuel-variants merge|keep`, default `merge`).**  The fuel /
  contract variants of a unit (same name stem without `_DIE`, `_GN_A`,
  `_GNL`, `_CA_GNL`, ... and same bus) become one `Commitment.members`
  configuration: one integer status, a share per variant with its own
  pmin; start-up cost per variant on its member start
  (`--uc-config-startup member`, default) or the minimum over the
  variants (`min`); shut-down cost = min, min up / down = max; implied
  Σ status ≤ 1 exclusivity rows are dropped; `.startup` / `.shutdown`
  references of members are rewritten onto the configuration's start /
  stop (a start of only some variants stays on the member start, a
  fuel-specific row); pinned variants keep their own commitment.
  `keep` reproduces the old output byte for byte.  CEN PCP 2026-11-09:
  316 integer commitments → 224 (53 configurations of 145 variants,
  19 start / stop rows rewritten, 1 fuel-specific).
- **Battery: single charge/discharge mode binary** (`Battery.mode_binary`,
  `Converter.mode_binary`, global `model_options.battery_mode_binary`;
  default off, LP unchanged).  One integer `z` per battery and block with
  `p_discharge ≤ Pd·z` and `p_charge ≤ Pc·(1 − z)` (`Converter/mode`,
  rows `mode_discharge` / `mode_charge`): exact exclusivity at half the
  integers of `commitment` (two binaries + `u_charge + u_discharge ≤ 1`),
  which stays unchanged and is still required with `pmin_charge` /
  `pmin_discharge` floors.  Integer only where commitments are integer
  (relaxed in continuous / SDDP phases, omitted under `skip_commitment`),
  no-op under one signed flow.  Outputs `Converter/mode_sol` and, from the
  post-MIP fixed-integer LP, `mode_discharge_dual` / `mode_charge_dual`
  (nonzero = price conditional on the fixed mode).  Validation rejects it
  with `commitment`, a mode Commitment, a positive floor or
  `exclusive_charge_discharge = false`.  Case
  `cases/bat_negative_price/mode_binary`.
- **plexos2gtopt: minimum-technical commitment rule (`--uc-trivial
  drop|keep`, default `drop`).**  A unit with a minimum technical gets an
  integer commitment (overrides the `--uc-relax` cost-free / linear
  relaxation); a unit with no minimum and no cost or dynamics gets no
  commitment and is declared available: forced-OFF pins with capacity
  become `pmax = 0`, `commitment(...).status` in user constraints becomes
  the per-block availability on the row `rhs`.  `keep` reproduces the old
  output byte for byte.  CEN PCP 2026-11-09: 1102 commitments → 321
  (320 integer).  Batteries never carry integer variables under `drop`:
  `Battery.commitment` and `pmin_charge` / `pmin_discharge` are removed.
- **plexos2gtopt: `--commitment-pmin-table` + `--uc-small-pmin-mw`** fill
  the machine minimum of inertia / SSCC units PLEXOS gives no Min Stable
  Level (minimums < 2 MW stay 0); the table is built from the CEN
  Infotécnica API by `python -m plexos2gtopt.infotecnica_pmin`
  (11.1.7 first, turbine Qmin estimate as last resort, cached, generic
  User-Agent).  `--commitment-pmin-documented` (default the shipped
  `data/commitment_pmin_documented.csv`) takes priority: minimums
  documented and accepted by the CEN, each citing its Infotécnica
  document.  `--commitment-pmin-technologies` (default `hydro,thermal`, by
  `Generator.type`; `all` includes solar / wind) selects the units filled.
- **gtopt-daily: working-day / holiday week** (`build --week2-blocks
  workday_holiday`, `coarsen --week-mode workday_holiday`; defaults
  unchanged).  The week becomes two circular typical days in one phase:
  Monday-Friday on 12 chronological blocks (`--workday-grid`, default
  `sscc_cne12`) and Saturday-Sunday on 9 blocks from 23:00
  (`--holiday-grid`, default `sscc_cne`).  Each stage carries
  `period_hours = 24`, `cycle_group` (one per week) and `cycle_weight`
  5 / 2, so gtopt chains the battery cycle over the 5 + 2 days and closes
  the week.  New named grids `sscc_cne` / `sscc_cne12` in `--uc-grid`.
  Daily budgets become one budget per day type in `coarsen`.
- **gtopt-daily: day types from the hourly demand, Chilean holidays.**
  `--day-types demand` (default of `workday_holiday`) types each day by
  two-means on its hourly demand profile (deterministic seeds, the
  lower-energy cluster is the holiday type; calendar fallback when there
  is no hourly demand or no weekly pattern) and reports the days where it
  disagrees with the calendar.  `--day-types calendar` uses Monday-Friday
  minus the Chilean public holidays (new `gtopt_shared.cl_holidays` and
  `gtopt_shared/data/cl_holidays.csv.zst`, 2024-2035, from the laws;
  `--no-holidays`, `--holiday`).  `workday_holiday` cases set
  `model_options.periodic_storage = true` (a case value is kept).
- **SDDP `sddp_options.shared_root_phase = auto`: solve a deterministic
  first phase once.**  When every scene starts from the same phase 0
  (same data, same initial state; e.g. the daily case's hourly week before
  the tree opens to the hydrologies), a start-up check compares the
  scenes' phase-0 LPs (bounds, right-hand sides, coefficients, costs up to
  the probability ratio, future-cost columns under `multicut`, which
  agree for any scene probabilities under the M4 pricing).  If they
  are the same LP and `cut_sharing_mode` is `multicut` or `one_phi`, each
  training forward pass solves phase 0 in the first scene only; the other
  scenes adopt its solution (trial states, opex, objective, future cost,
  scaled by the probability ratio) and run phases 1..T-1.  Otherwise a
  warning says why and the run is the `off` run.  A phase-0 feasibility
  cut or a phase-0 row-count mismatch between scenes switches it off for
  the rest of the solve.  The simulation pass solves every scene.
  Works with any `forward_sampling_mode` (phase 0 is never re-drawn).
  Per cascade level: `cascade_options.level_array.N.sddp_options.
  shared_root_phase`.
  Default `off` (byte-identical).  See `docs/methods/sddp.md` §4.6.1.

- **SDDP: seed of the first backward aperture solve**
  (`sddp_options.backward_seed_source`, default `auto`).  `auto` now
  seeds the first solve of each backward aperture chain from the cell's
  forward basis unless `aperture_seed_basis` asks for the previous
  first-aperture basis, when the forward solve is a vertex (the default;
  `auto` never changes the forward crossover policy); before, `basis_cross_mode = off` (the CPLEX
  default) solved every chain start with barrier, in every iteration
  (`none` keeps that).  Guatemala `sddp_plp_2025-2026`: a several times
  faster backward pass from iteration 2 on, identical bounds; HiGHS
  (`full_cross`) is unchanged.  The later apertures of a (scene, phase)
  chain already re-solve warm off the resident basis; the chain's first
  solve now picks its seed explicitly: `forward` (the cell's forward basis
  of this iteration, whatever `basis_cross_mode` is — the forward pass
  captures it and crosses over, without seeding itself), `previous` (the
  previous iteration's first-aperture basis; iteration 1 solves barrier +
  primal crossover) or `none`.  A seeded start is a dual simplex with the
  warm-start sibling; cut rows appended since the capture enter slack
  basic; the bases live per cell and survive a `low_memory_mode =
  compress` reload; every chain of `chunked` / `per_aperture` is seeded.
  New **`sddp_options.backward_warm_fallback_ratio`** (default 0 = off):
  the forward guard's rule for the chain starts — two seeded starts in a
  row slower than that factor times the cell's cold one (or its cold
  forward solve) make the next one cold.  The `aperture chains` summary
  line now reports the wall seconds of the seeded / cold chain starts.
  Pure helpers in `sddp_backward_seed.hpp`.
- **`ReserveProvision.allow_negative_cost`** (bool, default false): an
  opt-in that accepts a signed `urcost` / `drcost` (per-block schedules
  included).  Needed by operator formulations that put an
  expected-activation credit in the provision cost (CEN PCP down
  reserve, negative for a thermal unit).  A side with a cost must then
  carry `urmax` / `drmax`; validation and the LP builder refuse a
  negative cost without a finite explicit cap.  Every use is reported
  loudly (multi-line WARN block at validation and after the build with
  the count and the most negative value, a one-line WARN at the end of
  the run); an unused opt-in logs an INFO note.  Without the flag a
  negative cost is still refused, and the message now names the opt-in.
- **plexos2gtopt `--reserve-pricing {availability,cen}`**:
  `availability` (default, clean) keeps the availability cost per MW·h
  held, up and down, ≥ 0, with no expected-activation term, the
  convention for planning and SDDP studies; `cen` (also set by
  `--legacy-profile cen`) writes the CEN minute GM-DPRO Nº05-2026 costs
  `Offer+ + (CPU+CV+CC)·γ+` and `(PCO−CV+CC+Offer−)·γ−` per hour, with γ
  from `Activation_Factors.csv` / `SSCC_Activation_BESS.csv`, CO / PCO
  from the bundle water values and `allow_negative_cost` on the
  provisions it makes negative.  `--reserve-cen-charge-cost` sets `CC`.
- **`solver_options.mip_speed_profile`** (bool, unset = off): every MIP
  solve of the HiGHS backend runs with the option set measured fastest on
  the CEN PCP unit-commitment MIP, written right before the MIP `run()`
  and restored right after it (continuous LP solves never see it):
  `ipm_cleanup_simplex_strategy = 4` and
  `ipm_cleanup_near_optimal_max_primal_infeasibility = 1e3` (primal
  clean-up of an imprecise crossover),
  `carry_over_dse_weights_when_adding_rows` / `_deleting_rows` /
  `_setting_identical_basis` = true
  (DSE weights kept across the cut rounds).  Each option is probed once
  per process and skipped silently when the loaded libhighs lacks it, so
  upstream HiGHS runs unchanged.  The root LP stays
  `mip_lp_algorithm` / `barrier_solver` (`barrier` + `hipo` for the full
  week MIP; dual simplex for small ones).
- **`transition_integrality = selective`** (model option and per
  `Commitment`; default stays `auto`): startup / shutdown columns are
  built continuous and, once the whole (scene, phase) LP is assembled,
  made binary only for the units whose v / w enter a ramp, start-up tier,
  power-based, min-starts or user / PAMPL row or carry a negative cost.
  The other units' v / w are integral through the logic row except for
  v = w ties, which the exact model reaches by lowering both to 0 (same
  or lower cost), so the MIP keeps the `auto` optimum; the output writes
  such ties as 0 / 0 (it used to round ½ to 1 / 1 under `continuous`).
  CEN PCP 12 h: 3,984 instead of 10,344 binaries, HiGHS 1,200 s instead
  of 3,038 s at the same 0.5 % gap.  CLI: `--set
  model_options.transition_integrality=selective`.
- **`gtopt-daily build --sddp-uc relaxed`: relaxed unit commitment in the
  SDDP.**  The SDDP phase LPs keep the PCP week's commitments as their LP
  relaxation (u, v, w in [0, 1]: `Commitment.pmin` · u and start-up costs
  reach the water values, still no integer variables).  Default `skip`
  keeps the SDDP without UC.
- **`gtopt-daily coarsen`: week blocks for the SDDP stage.**  Derives
  from the hourly daily case a second case whose week is a typical day of
  12 blocks of 2 h (`--week-mode days` keeps the 7 days); the hourly case
  stays for the week MIP.
- `GasCompressor.vom_cost`: maintenance per MWh of shaft work [$/MWh].
- **`solver_options.algorithm = "automatic"`.**  Explicitly selects the
  solver's own automatic LP method: CPLEX `LPMethod 0` (the concurrent
  race of dual simplex, barrier and primal on several threads), HiGHS
  `solver = choose` (simplex), Gurobi / MindOpt `Method = -1`, cuOpt
  CONCURRENT; CLP / CBC and SCIP run their default (one INFO note).  An
  unset algorithm still means the backend default (barrier for CPLEX):
  before this no setting, not even a `.prm` `LPMethod 0`, reached CPLEX
  automatic.  CLI `--set solver_options.algorithm=automatic` (or `4`).
- **SDDP: adaptive time-out of the warm aperture solves**
  (`sddp_options.aperture_timeout_barrier_factor` k, default 0 = off;
  per level `cascade_options.level_array.N.sddp_options.…`).  With
  k > 0 a warm aperture solve gets min(`aperture_timeout`, max(2 s,
  k x T_ref)), T_ref = the cell's cold barrier + crossover time
  (measured on the cell's first chain start, refreshed by every barrier
  aperture solve).  A stalled warm dual simplex (CEN: 22.4 s vs 3.2 s
  barrier + crossover) reaches its time-out rescue after about
  k x 3.2 s instead of 30 s.  One INFO line per backward pass with the
  min / median / max effective limit; failure sidecars carry
  `effective_limit_s`.
- **gtopt-daily: the weekly UC MIP from the SDDP cuts in one command**
  (`gtopt-daily uc CASE --sddp-results DIR [--uc-hydrology N] [--run]`; default hydrology = the last of the case, closest to the PCP data).
  Builds the PCP week as one monolithic UC MIP from the finished SDDP
  cascade: phase 0 only (`run_gtopt._stage.make_mip_case`), one
  hydrology at probability 1, every scene's phase-0 cuts as boundary
  (`FutureCost.mode = combined`, `cut_filter = dominated`), fixed
  battery programs deactivated, no battery / line binaries, and the
  solver defaults of the validated daily run (CPLEX, MIP start, barrier,
  relaxation without crossover, no vertex polish, 1 % gap, 1e-6
  tolerances, 18 threads) written to the case and to
  `uc_<tag>/gtopt_args.txt`; `--uc-losses lossy|lossless|both`, `--run`
  solves it.  `cut_scale` is read from the cut manifest: none for cuts
  at unit probability, `1/p` for older probability-folded files (the 18
  of the hand runs on 18 equiprobable scenes).  Every step has an option
  (`--uc-*`), so the hand settings stay reachable; replaces four ad-hoc
  scripts.  `gtopt_cuts.splice.folded_scene_factors` is the shared
  probability-folding rule.
- **`lp_matrix_options.basis_storage`** (`memory` | `compressed`;
  `disk` packs like `compressed`): how SDDP keeps each cell's saved
  forward / backward / first-aperture simplex bases between iterations.
  `compressed` stores two bits per status packed with `memory_codec` and
  an XXH3-64 checksum (`memory_checksum`), unpacked for the solve it
  seeds; a first-aperture or backward basis equal to the forward basis
  shares its payload.  Default `compressed` under `low_memory =
  compress`, else `memory`.
- **`model_options.lossless`** (bool; unset = on when the line losses are
  forced off, i.e. `--no-line-losses`).  The run without losses now also
  switches off every conversion loss that a negative price can use as a
  sink: batteries and the other storages, pumps against their turbine,
  opposite carrier converters / processes, fuel routes, gas compressors
  and LinDistFlow reactive segments.  Each charge / discharge or pump /
  turbine pair is ONE signed flow, never split: reserves, commitments,
  cycle limits, expandable ratings and user constraints that name one side
  are rewritten on it (lower limits and ramps on one side are relaxed by
  the opposite rating), and cycling costs (>= 0) become an envelope
  `z >= |p|` that enters no balance.  Standing loss, water losses, LNG
  boil-off and generator / demand `lossfactor` stay; `Waterway.lossfactor`
  now also stays under `--no-line-losses`.  `false` keeps the old scope
  (lines only).  Not covered: processes with several inputs, outputs or
  modes, and loops of three or more conversions.  Pairs on two buses,
  several units on one arc and a converter against a process keep two
  columns at equal rates.  The turbine of a pump runs
  `production_factor_mode = taylor` as `iterative` (`fixed` on two
  columns).  See the formulation, "Lossless verification run".
- **`gtopt-daily build --open-line NAME`** takes a line out of service in
  every stage (repeatable).
- **Risk-averse SDDP: nested mean-CVaR (experimental)**.
  `model_options.risk_measure = "cvar"` now also runs under
  `method = "sddp"` / `"cascade"`: every backward cell weights its
  aperture cuts by the maximiser of ρ = (1 − λ)·E + λ·CVaR_α
  (`cvar_weight`, `cvar_alpha`) at the trial point, a valid supporting
  cut of the nested (time-consistent) risk-adjusted cost-to-go (Shapiro
  2011; Philpott & de Matos 2012).  The per-cell LPs keep their
  expected-cost objective; `expected` (default) or `cvar_weight = 0`
  leave every cut unchanged.  Cells with failed apertures keep the
  risk-neutral cut (valid for ρ, looser).  The LB is the risk-adjusted
  value and the forward UB the simulated expected cost (not a bound): the
  gap and the statistical test no longer stop such a run, which stops on
  LB stationarity or `max_iterations`; `solver_status.json` gets a
  `"risk_measure"` block and a null `gap`.  Validation accepts only
  `cvar` with `risk_rank_by = "cost"` there, set once at the top level,
  rejects `FutureCost.use_user_alpha`, and warns for boundary cuts from a
  file.  Without apertures the measure has no effect (warned).  No inner
  approximation, so no upper bound of the risk-adjusted objective.  The
  monolithic end-of-horizon form is unchanged.  See
  [SDDP §4.17](docs/methods/sddp.md#417-risk-averse-sddp-nested-mean-cvar)
  and formulation §4.5.
- **`lng_terminal("X").diversion` in the static PAMPL catalogue** (#1067):
  the rerouted cargo share of `surplus_mode = "reroute"` (a stage
  column the terminal has registered since the reroute model) is now in
  the attribute catalogue and in docs/user-constraints.md §3 (161
  attributes).  The LNG attributes match the flare model: `flare` and
  `regas` (gas side), no `drain` / `spill`.
- **Fast deterministic cascade L0: quantile aperture and one scene**
  (#1049).  `sddp_options.aperture_quantile` (also per cascade level)
  keeps, with `num_apertures = N`, the N per-phase apertures nearest an
  exceedance probability of the wettest-first `Phase.apertures` list,
  weighted by `Phase.aperture_probabilities` (`0.10` = P10; replaces
  `aperture_selection_mode`).  `cascade_options.level_array[i].
  sddp_options.forward_scenes = 1` solves the level on ONE scene (the
  one holding the selected aperture's source scenario) with its forward
  pass on the selected apertures, so forward and backward see the same
  inflows and L0 is a deterministic Benders (LB = UB at convergence);
  the next level installs its inherited cuts on every scene.
  `plp2gtopt` / `gtopt_daily --cascade-l0-hydrology {p0,pNN,legacy}`
  writes it (default `p0`: the wettest aperture, one scene; `legacy` =
  the previous L0 on every scene).  See docs/methods/cascade.md §3.3.
- **Five IEEE DataPort energy, reserve and expansion datasets and their
  converters** (all CC BY 4.0, with per-solver goldens and e2e tests):
  - `ercsv2gtopt` (`10.21227/79ag-as92`): energy and spinning-reserve
    dispatch tables → `cases/er_3b_reserve` and `cases/er_ieee300_reserve`;
  - `pbcep2gtopt` (`10.21227/rekw-2362`): power-based generation
    expansion planning workbook → `cases/pbcep_ieee118` and
    `cases/pbcep_nl2040`;
  - `sc3002gtopt` (`10.21227/fcqy-6y53`): 300-bus energy/reserve case →
    `cases/fcqy300_reserve` (with corrective N-1 contingencies);
  - `ccucpdf2gtopt` (`10.21227/1pp0-9032`): lossy clustered unit
    commitment from PDF tables → `cases/ccuc_losses_ieee118` and
    `cases/ccuc_losses_rts`, and `cases/ccuc_losses_rts_negative_price`
    (the RTS data as an LP with surplus at −20 USD/MWh: fictitious line
    losses with each loss model);
  - `dcfreq2gtopt` (`10.21227/sfpe-q376`): AI data-center microgrid
    frequency / inertia reserve → `cases/dc_freq_reserve_abilene` and
    `cases/dc_freq_reserve_calgary`.
- **`almeida2gtopt`: Brazilian hydro test systems to monthly SDDP**
  (IEEE DataPort `8pp1-dq41`, K. Almeida's *Hydro Plant Data*, CC BY 4.0;
  SSE2, SSP4, SUL7, SSE15, SSE23).  Builds 12-stage monthly hydrothermal
  planning cases with one scene per historical hydrological year, SDDP
  apertures, head-dependent production (`ReservoirProductionFactor`) and
  secant thermal cost segments; `--legacy-profile almeida` reproduces the
  two-stage structure of Cicconet & Almeida (IJEPES 2019).  Includes
  `cases/bra_hydro_sse2` and `cases/bra_hydro_ssp4` with an independent
  scipy/HiGHS extensive-form reference (`golden_sddp.json`).
- **`ameba2gtopt`: AMEBA (SPEC) expansion packages to gtopt** (element
  CSVs, time series and `Time_config`), with `ameba2gtopt compare`
  checking a gtopt run against AMEBA's investment, generation and price
  outputs ([docs/scripts/ameba2gtopt.md](docs/scripts/ameba2gtopt.md)).
- **`pdftables2gtopt` and the `lng_trailer_pgds33` case** (IEEE DataPort
  `zda8-j670`): LNG trailer deliveries extracted from PDF tables into a
  power-gas restoration case with mobile LNG supply.
- **Diesel, coal and thermal-fuel carriers** on the shared carrier model:
  - diesel: `DieselNode` / `DieselTank` / `DieselRoute` / `DieselSupply`
    / `DieselDemand` / `DieselGeneratorLink`;
  - coal: `CoalNode` / `CoalGrade` / `CoalStockpile` / `CoalRoute` /
    `CoalSupply` / `CoalDemand` / `CoalGeneratorLink` (blend, sulfur and
    heating value);
  - thermal fuels: `Firewood`, `Lpg` and `Kerosene` nodes, supplies and
    demands, `ThermalDemand` (useful heat), `ElasticDemand`, `FuelPeriod`
    and `Generator.fuel_schedule`;
  - shared templates (`CarrierSupplyLP` cargo arrivals / berth queue /
    delay / cancellation, `CarrierFailDemandLP`, `CarrierLinkLP`),
    `energy_equivalent_factor` on tanks and stockpiles, link emission
    sources (`EmissionSource`) and `PlanningCheckRegistry` reference and
    fuel-schedule checks.  See docs/input-data.md.
- **SDDP `forward_sampling_mode = "apertures"`** (#1112; also
  `plp2gtopt --forward-sampling-mode apertures`).  At each phase boundary
  the forward pass draws an aperture from the phase's effective aperture
  list (with its weights) and pins that scenario's data, so the forward
  pass samples the process the aperture backward bound certifies instead
  of stalling below the optimum when a forward LP has several optimal
  vertices.  Default stays `persistent`.
- **`gtopt --solve-mps FILE`**: reads a free-format MPS file (`.mps`,
  `.mps.gz`, `.mps.zst`) and solves it once through the `--solver`
  plugin, honouring `--algorithm`, `--threads`, `--mip-gap` and
  `--time-limit` when given.
- **`gtopt_check_solvers --corpus`**: runs the small-case solver corpus
  (`test/fixtures/solver_corpus/`) across solver plugins and prints a
  case-by-case PASS / FAIL / XFAIL / XPASS / SKIP matrix, including MIP
  interrupt-latency reproducers ([docs/solver-corpus.md](docs/solver-corpus.md)).
- **Opt-in sparse LU Matrix Market dump** (`sparse_lu_dump`,
  `GTOPT_LU_DUMP_SEQ=1`) writing the raw and scaled matrices and their
  row / column scales through the shared file layer.
- **AC check `ac_check_lu_threshold_fallback` option** (default `true`;
  also `ldf_ac_check`): a failed static-order builtin-LU factorization
  re-pivots the Jacobian with threshold pivoting before falling back to
  the dense LU.
- **Fuel oil N°6 carrier (experimental)**: `Carrier::FuelOil` and the
  six `fuel_oil_*_array` elements (node, heated tank, route, supply with
  ship arrivals, demand, generator link), the diesel family on its own
  carrier (an internal design note §0); LP wiring completed in
  7e4bbad1d7 (element registry, `System::merge`, link emissions); e2e
  case `cases/fuel_oil_chain`.  Experimental: inputs and outputs may
  still change.
- **HiGHS options file applied to every solve** (`solvers/highs.opts`
  next to `param_file`, or a `param_file` named `highs*`): HiGHS
  options-file format, LP and MIP, after the per-solve reset and before
  the typed fields (which win), e.g. the fork's
  `simplex_lu_backend = gtlu_basis`.  Options the linked HiGHS lacks are
  skipped with a warning.  Before, only `highs_warmstart.opts` existed,
  for warm re-solves only.
- **`solver_options.scaling = auto_equilibrated_with_cuts`** (code `4`,
  opt-in): the `auto_equilibrated` mode without its cut-row condition, so
  a monolithic LP carrying boundary / hot-start cut rows still runs
  without the solver's own scaling where the backend gains from it.
  cuOpt PDLP on the CEN PCP week 2026-05-17 with boundary cuts: optimal in
  24 s with Curtis-Reid scaling off, still at a 1e-3 relative gap after
  1300 s with it on.  The default stays `auto_equilibrated` until HiGHS
  simplex is measured on such LPs.
- **`solver_options.mip_polish_algorithm`** (`default` | `primal` |
  `dual` | `barrier`, CPLEX): LP method of the fixed-integer polish /
  dual-recovery LP.  Unset = automatic: cold barrier + crossover with
  presolve from 500 000 rows (`mip_polish_barrier_min_rows`), warm simplex
  off the incumbent basis below.  PCP week 2025-10-05 (1.16 M rows, 6
  threads): the warm pass took 686 s, the same fixed LP by barrier 47 s;
  24 h slice (211 k rows): warm 8.4 s, barrier 22.6 s; 12 h slice
  (104 k rows): warm 0.9 s, barrier 5.2 s.  Dual-degenerate LMPs may land
  on another optimal vertex (24 h slice: 35 of 6024 bus-blocks, at most
  3.6 USD/MWh).  `default` keeps the
  former warm primal at every size.  The fixed pass now also writes its
  CPLEX trace into the cell's solver log, and the monolithic run logs its
  wall time.
- **plexos2gtopt `--battery-schedules {free,fixed}`** (default `free`):
  the operator's fixed battery programs (a single battery charge or
  discharge term with an hourly Data-File RHS, PLEXOS `GEN_BAT_*` /
  `LOAD_BAT_*`) are no longer formulated; the optimisation decides the
  battery.  A fixed program forces a charge or a discharge whatever the
  price, and under `model_options.lossless` it made the CEN PCP week
  infeasible (BAT_ARENA: the stored energy left its range without the
  conversion losses).  `fixed` (set by `--legacy-profile cen`) keeps them.
- **`solver_options.dse_carry_over`** (bool, unset = fork default off):
  the gtopt HiGHS fork (gtopt-community/HiGHS-dse) can carry the dual
  steepest-edge weights of the resident basis across added rows / columns
  and identical-basis sets on warm dual re-solves instead of recomputing
  them (`carry_over_dse_weights_when_adding_rows` / `_adding_cols` /
  `_when_setting_identical_basis`, all "experimental, default off" in the
  fork).  One gtopt flag maps to all three; written on every apply before
  the `highs_warmstart.opts` sibling, reset to the fork default under
  `reset_native_params`.  The SDDP cut loop (add cut rows, warm dual
  re-solve) and the forward-pass coordinated seed are the target pattern:
  measured on the dep86 LP dump with the gtopt warm path, ~25 % median
  warm-re-solve CPU across seeds (an internal design note).
  Upstream HiGHS and every other backend ignore the flag (probe-guarded;
  CPLEX keeps DSE weights natively).
- **Corrective N-1 redispatch and demand-side spinning reserves**
  (`contingency_mode = "corrective"`): per-contingency sparse DC angle
  copies (`contingency_copy = "angles"`) with post-outage generation and
  load redispatch bounded by scheduled `ReserveProvision` offers,
  generator contingencies (`Contingency.generators`,
  `contingency_auto = generators | all` in `report` and `corrective`),
  nodal security / energy prices (`security_prices_*.csv`: `ps`, `pe`),
  and per-unit redispatch (`redispatch_*.csv`).  With
  `contingency_corrective_minutes > 0` (NTSyCS Art. 5-30, e.g. 15 min),
  immediate (`t = 0+`) post-outage flows must satisfy the STE rating and
  recourse is capped by `Commitment` ramp rates × τ/60 back to
  `contingency_post_rating` (default `lte`).  `ReserveProvision.demand`
  adds active-power up/down reserve offers from dispatchable demands
  (`r_up <= load`, `r_dn + load <= lmax`).  `sc3002gtopt` emits demand
  provisions and supports `--contingency-mode corrective
  --contingency-auto all` (891 contingencies on IEEE 300, including the
  series-compensated branch).
- **`GasPipe.bidirectional`** (#1157, docs/gas-network.md
  "Flow direction").  `true` on a `weymouth_mode: none` pipe makes its
  flow one signed column in [−fmax, fmax], so a pipe fed from either end
  needs no manual reverse arc; `false` makes a `linearized` pipe
  one-way; `true` with `radial` is rejected (a free-sign tangent model
  needs a direction binary).  Unset keeps the LP of 1.4.0 (one-way
  `none` / `radial`, signed `linearized`).  `validate_planning` warns
  about one-way `none` pipes without a reverse arc in a gas network
  with a loop or more than one fed node.  New e2e case
  `cases/gas_pipe_bidirectional` (hand value 9 000 USD).
- **Builtin sparse LU stability layer** (docs/planning-options.md,
  "Threshold pivoting" and following).  Each part is an option of
  `sparse_lu::Options` (the library defaults that change the LU of
  1.4.0 are listed under Changed):
  - `pivoting = threshold`: threshold partial pivoting (Gilbert–Peierls
    left-looking, KLU / UMFPACK rule, `threshold_u` default 0.1), so the
    builtin LU factors matrices without a pivot order from the caller
    (an LP basis in natural order: "singular at column 0" before);
    refactors keep the pivots on the static kernel.
  - `ordering = natural | btf | btf_md | btf_amd` (default `btf_amd`):
    block triangular form (maximum transversal + Tarjan) and a minimum-
    degree order inside the blocks (exact for `btf_md`, approximate for
    `btf_amd`).  On cuOpt crossover bases of the PCP 1-day LP
    (m = 146,796) it factors in ~0.03 s with growth ~1 and fill close
    to KLU's.
  - `threshold_fallback`: a failed static-order factor re-pivots with
    threshold pivoting instead of failing; **on in the AC check and
    `ldf_ac_check`**, where a failed sparse Newton factor now re-pivots
    before the dense-LU fallback (`ac_check_lu_threshold_fallback =
    false` goes straight to the dense LU, as in 1.4.0 and earlier).
  - `threshold_retry_partial` (default on): a threshold factor failing
    with `tiny_pivot` or `growth` at u < 1 is retried once with u = 1.
  - `scaling = max`: power-of-two row / column equilibration (exact).
  - `NumericStats::last_pivot_ratio` (free), `Numeric::condest()` (Hager–
    Higham 1-norm condition estimate, on demand).
  - `Status::invalid_value`: a NaN / Inf in the matrix values is reported
    as such (was `tiny_pivot`).
- **`gtopt --version` and `gtopt --solvers` name the build of each
  solver library** (#1120).  `--version` ends with an
  "LP solver libraries:" block for the open-source plugins (HiGHS,
  CLP/CBC), opened without the validation probe: no backend, solver
  environment or licence check, and the commercial plugins are never
  opened (`--solvers` lists them all); the plugin-load log lines stay
  off stdout (warnings and errors go to stderr), e.g.
  `highs      HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.3, githash e74aa38ac, HiPO)`
  and `clp        CLP 1.17.10`; `--solvers` prints the same description
  above each plugin's version / identity line, and the run log has it at
  plugin load.  The HiGHS plugin reports the `highsGithash()` of the
  libhighs it loaded, names the fork when that githash is the pinned
  commit (or the fork tag) and says whether HiPO is built in; a library
  with the fork's DSE options at another commit reads "not the pinned
  ...".  New optional plugin entry point `gtopt_solver_library_detail`
  (bounded, versioned POD like `gtopt_solver_build_info`; informative,
  never a reason to refuse a plugin; no `k_solver_abi_version` bump).
  In `--solvers`, plugins without it show
  "<solver> <version> [build-id ...]", and a library without a runtime
  version query (libCbc, a static CPLEX) reads "runtime not reported"
  (was "runtime unknown").  The
  release smoke test checks the `--version` HiGHS line.
- **Options catalogue** (`tools/options_catalog.py`): every option of
  gtopt (CLI, planning-JSON `options` and its sub-blocks = `--set` keys,
  `.gtopt.conf`, environment), run_gtopt and the converters (argparse,
  `.gtopt.conf` sections, environment) and every enum value set with its
  aliases, extracted from the code into `docs/options-catalog.json.zst`
  and `docs/reference/options-catalog.md`: type, values, default and
  where it comes from (`gtopt-defaults.conf` or a hard-coded literal),
  source file:line, the docs that mention it.  The docs are only
  cross-checked: undocumented options, documented options that do not
  exist and doc/code default conflicts are listed.  A pytest fails when
  the committed catalogue is stale.  The schema (with empty `effect`,
  `secure_mode` and `class` fields) is the seed of the option registry.
  Each `solver_options` field also carries its option x solver-plugin
  map (`solver_plugins`: mapped / not-mapped per plugin), so "the effect
  depends on the solver" is visible (e.g. `scaling` is not mapped by the
  Gurobi, MindOpt, SCIP and cuOpt plugins).
- **`--check-options`** on gtopt, run_gtopt and every converter
  (including `ercsv2gtopt`, `pbcep2gtopt`, `sc3002gtopt`, `ccucpdf2gtopt`,
  `dcfreq2gtopt` and `almeida2gtopt`): resolve and validate the options
  from every source, print them as JSON and exit 0, or exit non-zero
  naming the bad option; nothing is built, solved or written.  Python
  tools share `gtopt_shared.check_options`.
- **Run-configuration signatures** in `gtopt_manifest.json`
  (#1103): `model_signature` (RFC 8785 SHA-256 of the `model`
  options), `result_signature` (`model` + `numerical` options plus the
  defaults SHA-256; invariant to cosmetic options such as output format,
  compression, rounding, directories, logging, pools and I/O threads) and
  `config_signature` (every option plus the defaults SHA-256).  The
  classification of every `PlanningOptions` JSON path lives in
  `include/gtopt/option_class.hpp` and is coverage-tested.
- **Options fuzz** (`tools/fuzz_options.py`): type-aware values,
  duplicates and source conflicts (CLI, planning JSON, `--set`, env,
  `.gtopt.conf`) for every catalogued option; the contract is rc 0 or a
  clean error naming the option, never a crash, hang or traceback.
  Seeded corpus, budget, parallel, secure mode (strict loader + path
  sandbox), failure dirs with `repro.sh`.  Pytest smoke + slow run; the
  nightly runs it in full (`--skip-optfuzz`).
- **Option-effect check** (`tools/verify_option_effects.py`): each
  option value vs the default on small cases (LP digest, objective in
  USD, output tables, solver status), classified EFFECT-OK / NO-EFFECT /
  WRONG-EFFECT / NOT-TESTABLE-SMALL / REJECTED into the catalogue.

- **`model_options.skip_commitment`** (default `false`): the
  Commitment elements build nothing (no u / v / w columns, no commitment
  rows, not even `Commitment.pmin` as a floor); only `Generator.pmin`
  applies, as if the units had no commitment.  For LP / SDDP levels
  ahead of a unit-commitment MIP: gtopt-daily writes it on every LP
  cascade level, writes its week MIP level inactive, and
  `gtopt-daily run --stage all` (the default) runs the SDDP stage and
  then the week as a monolithic MIP with the boundary cuts.
- **`solver_options.integrality_tolerance`** (#1167; unset = solver
  default): the MIP integrality tolerance (CPLEX `EPINT`, HiGHS
  `mip_feasibility_tolerance`, Gurobi `IntFeasTol`; other plugins ignore
  it).  A big-M row leaks `M ·` tolerance: with a `LineCommitment` or a
  disjunctive candidate-line KVL (`M = 2 · theta_max`) a closed line at
  `u = 1 − 1e-5` broke Kirchhoff by 2.56 MW; set 1e-9 for switching and
  transmission-expansion MIPs checked by a power flow.  CPLEX's fixed-LP
  dual pass now re-solves at the rounded integers when the incumbent is
  off the lattice (the portable fixed pass already pinned rounded
  values).

### Changed

- **`gtopt-daily build`: the uninodal cascade levels (`warmup`,
  `uninodal`) solve without the irrigation agreements**, as in plp2gtopt.
  The daily case had the agreements inside its main JSON, so every level
  used them.  They are now in their own files
  (`laja_water_rights.json` + `laja.pampl`, ...) and those levels list them
  in `exclude_files`; the network levels keep them.
  `--no-cascade-exclude-agreements` restores the old levels.  A base case
  with the agreements in its main JSON gives a warning: convert it again.
- **PANGUE runs on a daily cycle in PLP conversions** (plp2gtopt
  `--daily-cycle-reservoirs`, default `PANGUE`): it turbines its usable
  volume (14.4 hm3) in less than one day, so it has no volume state between
  stages, its spill is free by block (`spill_profile` auto) and goes to its
  own river (ANGOSTURA) by overflow (`spill_mode = overflow`: never more
  than the inflow), like every cyclic reservoir.  With one
  spill flow per stage, a block with the reservoir full had a water value
  down to -12,844 USD/hm3, and the cuts inherited it.  Reservoirs with a
  volume state keep one spill flow per stage.  `none` (and
  `--legacy-profile cen`) keeps the state of every embalse, as PLP.
  The same option, default and `cen` value are in **plexos2gtopt** (the
  level closes over the PCP week; the PLEXOS `Vert_` arc to ANGOSTURA is
  the only spill) and in **`gtopt-daily build`** (circular over the PCP
  week, daily cycle after it, also with a base case converted before this
  rule).
- **One spill flow per stage only for a reservoir with a state variable**:
  without one (`daily_cycle`, or `use_state_variable = false`) the spill is
  free by block under every `spill_profile`.

- **`barrier_solver = auto` is HiPO in the monolithic method** (HiGHS):
  parallel, and faster than the serial IPX on every monolithic LP measured.
  SDDP and cascade keep IPX.  `barrier_solver = ipx` restores it.
- **`gtopt-net reduce` follows lines that are expanded over time**: with
  `--reduced-tag` the equivalent corridors get their reactance, resistance
  and capacity per stage (they kept the fully expanded value from stage 1),
  and schedules written as lists in the JSON are read.  Without the option a
  warning names the case; a list schedule that cannot be read is an error.

- **plexos2gtopt: `--auxiliary-ucs eliminate` (default)**: helper decision
  variables of the PLEXOS constraints are projected out, rows that the
  ratings already satisfy are dropped, and the "no limit" hours of an
  hourly limit take the row's own size.  Same optimum with fewer rows;
  `keep` writes them as in PLEXOS (`--legacy-profile cen`).
- **plexos2gtopt: gas future values in MWh.**  The end-of-horizon value
  of a gas tank is now a shortage `gas_short_<tank>` [MWh] at its fuel cost
  [$/MWh], with the row `gas_short + k * efin >= k * V_usable` (`k` in MWh
  per volume unit).  The former `alpha_gas_<tank>`
  (money) had `g` in the row, and equilibration then gave the last block's
  tank volume bounds and a right-hand side about 200 times those of the
  other blocks (1.5e6 in a one-week PCP).  Same optimum.

- **gtopt-lu 0.4.0**: faster factorisations and solves of simplex bases and
  of the AC power flow's Jacobian.  From 0.3.0: its review fixes (sparse
  and transposed solves on block factors, refinement residuals, pivots
  judged relative to their row and column, NaN / duplicate entries refused,
  failed allocations) and a new matching module for the structural rank
  and the block order.

- **cuOpt `crossover_backend = highs` uses gtopt's own HiGHS**: the plugin
  passes `crossover_highs_library` (new key of `cuopt.cfg`, an absolute
  path; default: the libhighs of gtopt's HiGHS plugin).  It used to look for
  the symbols among the global ones, where a plugin's library never is, and
  warned that the crossover was missing.

- **Rights ledgers keep their initial balance at the first stage**
  (`VolumeRight.reset_at_start`): a horizon that starts in `reset_month`
  used to discard `eini` and re-provision the ledger.  It now keeps `eini`
  when given, as PLP; `reset_at_start: true` (plp2gtopt / gtopt_expand:
  `--irrigation-option first_stage_reset=provision`) restores the reset.

- **One reservoir spill flow per non-chronological stage**
  (`Reservoir.spill_profile`, `model_options.reservoir_spill_profile`,
  plp2gtopt `--spill-profile`; default `auto`): the blocks of such a
  stage have no order in time, so the spill no longer picks blocks.
  Chronological stages, `daily_cycle` reservoirs (regulation tanks),
  regulation ponds and reservoirs too small to absorb the change of
  their inflow between blocks
  stay free by block; `free` restores the previous LP.

- **`output_plan` defaults to `rebuild` under `low_memory = compress`**
  (`lp_matrix_options.output_plan` unset; an explicit `capture` still
  captures, `off` + dropped collections still captures by default, also
  under `release_backends`, which runs `off` as `compress` with an
  uncompressed snapshot).  A
  captured cell keeps every element type its plan cannot replay
  (generators, lines, demands, batteries, reservoirs, ... whose output
  reads the solution) resident until write-out: on the CEN 3-year half
  case (540 cells, under `output_plan_max_cells = 1024`) that was
  ~12 MB per cell, a +8313 MiB build delta against +5871 MiB on the
  1080-cell case that the cap had already switched to `rebuild`.  The
  "Resident after LP build" line now also reports the bytes and cells of
  the unplanned types a capture keeps live (counted once per plan).

- **`loss_flow_abs_cost` is opt-in; no |f| proxy by default (any
  `loss_secant_segments`).**  The option has no default value any more
  (was 0.001 $/MWh; the `[model] loss-flow-abs-cost` defaults-file
  entry is gone).  Unset (the default): no `tangent_signed_flow` line
  builds the abs-flow proxy `v` (`line_flow_abs_*` columns, the abs rows
  `Σ v ≥ ±f`, the `v` chord), for L = 1 and L > 1 alike: one signed flow
  per line, the loss capped by its column bound `c·F²`.  Projected on
  `(f, ℓ)` the proxy never cut anything for any L (its chord at `v = w`
  is `c·F²`); the pin only added a toll of 0.001 $/MWh per MWh of |f|.
  An L > 1 request without `loss_use_sos2` now builds the single-piece LP
  (one-time note).  Set to any value ≥ 0 (per line or in
  `model_options`; `0` = proxy at zero cost) it rebuilds the former
  proxy with that cost on `Σ v`, no longer gated on `loss_thermal_cost
  > 0`; `1e-6` reproduces the pre-option LP.  `PlanningOptionsLP::
  loss_flow_abs_cost()` returns `OptReal`.  Per (line, block) of an L-secant
  `tangent_signed_flow` line this removes L `v` columns (+
  the overflow `u` columns past a decoupled envelope), 2 abs rows and 1
  chord row.  Note: past a decoupled envelope with a finite cap such a
  line has no priced overflow tier any more (as L = 1 since 2026-12-21);
  `loss_thermal_cost` on `ℓ` is the guard.  Goldens of cases with
  `loss_secant_segments > 1` change by the removed toll.  No converter
  writes the option (plp2gtopt / plexos2gtopt guard tests).

- **`gtopt_expand laja`: new irrigation option `laja_districts = all |
  plp`.**  PLP's reader drops every `plplajam.dat` retiro with a blank
  injection (`leelajam.f:290`; RIEGZACO and RieTucapel in the CEN data),
  although the LP builder supports it (`genpdlajam.f:111`).  The default
  `all` keeps the three districts and warns that PLP drops them; `plp`
  (`--irrigation-model plp`, `--legacy-profile cen`) drops them.

- **`gtopt_expand maule`: new irrigation option `maule_reward_mode =
  deficit_capped | plp`.**  PLP rewards served Maule irrigation at
  `ValorRiegoMaule` (1100) and charges it to the `qdrah` account at
  `CostoRiegoNSMaule` (1000), so any release earned 100 \$/(m³/s·h)
  (≈ 27.8 k\$/hm³) whether irrigation needed it or not; on the CEN 3-year
  case the 179 hm³ ordinary-reserve irrigation account was drained in
  April with no deficit and LMAULE water spilled at Los Cóndores.  The
  default `deficit_capped` caps each Maule reward (`ValorRiegoMaule`,
  `ValorRiego105`) at the cost of its account, so a release above
  `max(QDefRiego − qinv, 0)` earns nothing and the sanity check no
  longer flags the rewards as phantom; `plp` (`--legacy-profile cen`)
  keeps 1100.  The Res. 105 offtake deficit price follows the capped
  reward (`res105_shortfall = net`: 2000 instead of 2100).

- **A MIP that fails keeps its verified start**: when a MIP solve ended in a
  solver error without any solution, gtopt dropped the start it had already
  verified and wrote no solution.  It now writes that start (integers fixed,
  LP duals), as `limit_polished` in `solution.csv`, never as optimal; the
  message gives its gap to the LP relaxation.
- **HiGHS is now the gtopt fork `gtopt-1.16.1-dse.8`**, in
  releases, `install.sh` and CI.  Adaptive HiPO engine (the one of 1.16.1
  stalled on a weekly unit commitment with losses); crossover from HiPO's
  point when it ends close to optimal (a weekly relaxation that ran out of
  3600 s finishes in about 610 s); primal simplex clean-up after an
  imprecise crossover, without perturbed bounds; no dual simplex stall on
  infeasible LPs with very large rays; the user's scaling and bounded exact
  dual steepest-edge weights inside the MIP; gtopt-lu 0.4.0 and the fix of a
  wrong MIP optimum with `basis_lu = gtlu`; fixes of upstream HiGHS after
  1.16.1.  To build from source, run
  `bash tools/build_highs_hipo.sh --fork pinned` and configure again.
- **`plexos2gtopt` writes P2L line losses by default** (`gtopt_daily`
  copies them): `line_losses_pwl = mean_value` with
  `line_losses_secant_nodes = quadratic`.  On a weekly network UC the loss
  error was −0.06 % against +11.5 % with `centered`; the solve is slower.
  `--line-losses-pwl centered` restores the previous `cen` profile shape;
  `--legacy-profile cen` uses `tangent`.  gtopt's own default is unchanged.

- **`gtopt-daily build --phase0-inflows` defaults to `pcp`** (was `plp`, the
  scenario mean of the PLP inflows): the PCP week uses the PCP inflows, as
  the operator's solution does.  The hydro network is the PLP
  one over the whole horizon; `gtopt_daily/data/pcp_inflow_map.csv` sums the
  PCP inflows of a reach and splits them among its PLP flows where the two
  models name or lump a river differently, so the water of the reach is
  kept.  A PCP inflow without a base flow is now reported.
- **The SDDP stationary stop no longer waits for an iteration without
  aperture feasibility cuts.**  With UB and LB stationary, an iteration
  whose backward pass built aperture fcuts used to go on (`criterion met
  but not converged — 0 dropped, 6 aperture fcut(s) in this backward
  pass; continuing`); it now stops and logs the number of cuts (WARNING
  above 5 % of the aperture solves).  Runs with infeasible apertures may
  do fewer iterations.  Dropped apertures beyond
  `aperture_drop_tolerance` still block the stop, and the gap,
  statistical and stateless criteria keep counting the cuts.  New option
  `stationary_stop_with_fcuts` (default `true`; global, cascade-wide and
  per cascade level); `false` restores the previous rule.  The count of
  the last iteration is `aperture_summary.fcuts_last_iteration` in the
  solver status and the column `aperture_fcuts_last_iteration` of
  `cascade_levels.csv`.
- **Signed-flow lines carry one flow variable and one overload column.**
  The overload band (`tmax_normal_*` + `overload_penalty`) of
  `tangent_signed_flow` and lossless lines is one `overload` column with
  two rows, `o >= f - tmax_normal_ab` and `o >= -f - tmax_normal_ba`,
  instead of an `overloadp` / `overloadn` pair: same optimum, one column
  less per line-block.  `overloadp_sol` / `overloadn_sol` are still
  written, split by the sign of the flow.
- **`tangent_signed_flow` has no |f| proxy column unless
  `loss_secant_segments > 1` is set** (it survived on lines with
  `loss_envelope` below `tmax`, one-way overflow and unlimited lines).
  Past the envelope the loss rows go on up to `tmax`, the loss is
  bounded by `R·tmax²/V²` and `loss_overflow_cost` is no longer charged
  there; `loss_thermal_cost` is the guard against fictitious losses.  An
  unlimited line still pays `loss_overflow_cost` on its loss above
  `R·loss_envelope²/V²`.

- **`plp2gtopt`: the `plpralco.dat` limit caps the net drawdown by
  default** (`--ralco-net-drawdown` is now on): turbine + spill net of
  inflows, stage average, as PLP's `genpdralco.f`.  Before, only the
  turbine flow of each block was capped, so the LP could spill past the
  limit.  Regenerate converted cases to pick it up; results of PLP cases
  with Ralco can change.  `--no-ralco-net-drawdown` restores the
  turbine-only cap.
- **Battery reserves no longer carry an expected deployment by default**
  (behaviour change of the converters): `plexos2gtopt
  --bess-energy-usage` has a new value `off`, now the default (was
  `file`), and `gtopt-daily build --bess-energy-usage off|pcp` (default
  `off`) drops the coefficients an older PCP case carries and reports how
  many.  `ur/dr_energy_usage` and `Battery.reserve_energy_usage_*` are not
  written, so a reserve moves neither the state of charge nor the bus
  balance.  What it needs is the energy held by
  `Battery.reserve_sustain_hours` (unchanged).  `file` / `static` stay for
  comparison with PLEXOS (`--legacy-profile cen`); the C++ fields stay as
  a study option.

- **Default battery self-discharge 4 → 2 %/month** (behaviour change):
  `model_options.battery_annual_standing_loss` = 0.24 p.u./year (was
  0.48).  It is now the lithium-ion cell alone (Battery University
  BU-802b: 1–2 %/month; Wikipedia: 2–3 %/month); the ≈ 3 %/month of the
  protection circuit of small packs and the auxiliary consumption of a
  plant are not included.  Luo et al. (2015) and IRENA (2017) are cited in
  `docs/input-data.md`.  Old value: `--set
  model_options.battery_annual_standing_loss=0.48`.

- **`loss_cost_eps` renamed to `loss_thermal_cost`** (JSON
  `model_options.loss_thermal_cost` and `Line.loss_thermal_cost`; CLI
  `--loss-thermal-cost` in plp2gtopt, plexos2gtopt and the other
  converters; check `loss_thermal_cost_exposure` in gtopt_check_output).
  It is the loss thermal cost, USD/MWh of losses: the cost of the heat
  the losses dissipate, which also prevents fictitious losses under
  negative LMPs (the literature calls this objective term a "loss
  penalty").  The old name read as a numerical epsilon.  No alias: the
  old key is rejected like any unknown key, so cases must rename
  `loss_cost_eps` to `loss_thermal_cost` (every case in this repository
  is renamed).  Default unchanged (0.1 USD/MWh).
- **`tangent_signed_flow`: no |f| proxy on single-piece lines.**  On a
  two-sided line with one chord piece (`loss_secant_segments = 1`), no
  overflow tier, a finite flow cap and an envelope that covers it, the
  LP no longer emits the abs-flow proxy `v` (`flow_abs` column), its two
  `|f|` rows and the chord row: the secant rows go on `±f` (a row pair
  per piece), the tangent rows already sit on `f`.  `v` (with its
  `loss_flow_abs_cost` pin) was there to prevent fictitious losses; that
  job is done by the loss thermal cost on the loss column
  (`loss_thermal_cost`), so `v` was redundant there.  Projected on (f, ℓ) the feasible set is
  unchanged (the chord only restated the loss column bound); the
  objective drops by the pin's toll, `loss_flow_abs_cost` (0.001
  USD/MWh) per MWh of |f|.  The LP loses 1 column and 3 rows per
  (line, block).  On 48 h slices of the CEN weekly UC (CPLEX) crossover
  went from 26.2 s to 8.3 s.  `loss_flow_abs_cost` now applies only
  where `v` remains (`loss_secant_segments > 1`, overflow / unlimited
  tiers).
- **gtopt-daily: phase 0 is one stage by default** (`build
  --phase0-stages`, default now `week`, was `day`).  The PCP week is one
  `uc_week_<D>` stage of 168 hourly blocks, as in the PCP itself.  The
  day layout split the PCP weekly fuel budget (`Fuel.max_offtake` /
  `min_offtake`) into seven equal daily budgets, so fuel could not move
  between days; weekly start caps were cut per day as well.
  `--phase0-stages day` keeps the old one-stage-per-day layout.
- **MIP start: elastic repair moves rounded per commitment unit**
  (`mip_start.dive.repair_by_unit`, default `true`).  The elastic repair
  LP moves a unit's status, startup and shutdown cells by fractions
  (u +0.15, +0.11, +0.05 over three hours, with fractional shutdowns);
  rounding each cell on its own set a status and a shutdown of the same
  hour to 1, the propagation dive undid part of the repair and a second
  round (elastic LP + verify, about 5 min on a 168 h UC week, HiGHS) was
  needed.  The status is now rounded per unit and startup / shutdown are
  derived from it.  `repair_by_unit = false` restores the per-cell
  rounding.
- **MIP start: an unclear verify LP is repaired, not re-solved with
  crossover** (`mip_start.dive.verify_unclear_retry`, default `false`).
  A no-crossover barrier verify of the fixed-integer LP that ends neither
  optimal nor proven infeasible now counts as not feasible and the
  candidate goes to the next elastic repair round.  On the daily weekly
  UC (CPLEX, 48 h UC grid) the barrier diverged on the infeasible fixed
  LP after repair round 1 and the crossover retry ran a primal phase I
  for more than 95 min.  `verify_unclear_retry = true` restores the one
  re-solve with barrier + primal crossover.
- **PAMPL: element parameters are coefficients of a product.**  An
  element attribute that is a registered parameter, not an LP variable
  (`operating_map('m').ratio_2`, `generator('g').heat_rate`,
  `generator('g').gcost`, ...), may multiply a variable in a user
  constraint: `param * var`, `var * param`, `param * param * var`.  It
  is read per scenario / stage / block like a bare parameter term.  The
  parser records a product of single element references
  (`ConstraintTerm::element_param_factors`) and the LP build classifies
  them; only `var * var` stays non-linear, now rejected at LP build
  (`user_constraint '<name>': non-linear product: ...`, naming both
  references).  Products of two variable-bearing sums are still parse
  errors.  `gtopt_check_pampl` treats such attributes as coefficients
  too.  Fixes the vsk7 `map_indexed` case
  (`ratio_2 * carrier_process('ads').capainst`).
- **MIP start: optional vertex polish of the verified start**
  (`mip_start.dive.polish_vertex`, default `false`).  `true`: the verified
  barrier start is re-solved once by a warm dual simplex from the
  relaxation basis, and the optimal vertex is injected complete with
  `check_feasibility`, so the backend runs no fixed-integer LP of its own.
  On the daily weekly UC (CPLEX) the default `solve_fixed` injection made
  CPLEX re-solve the fixed LP single-threaded for hours and then discard
  the start; `check_feasibility` with the barrier point was rejected at
  once (primal infeasibility ~3e-2).  The log line of the injected start
  reports `vertex=`.
  `mip_start.dive.polish_algorithm` (`dual` default | `primal` |
  `barrier` | `default`) picks that LP: `barrier` = cold parallel barrier
  with forced crossover (the warm dual simplex took 4 980 s, one thread,
  on the same week).
- **MIP start: the fixed-integer verify LP solves by barrier without
  crossover** (new `mip_start.dive.verify_crossover`, default `false`).
  The verify needs only the status, the objective and the primal.  On the
  daily weekly UC (CPLEX, ~950 k rows, ~70 k binaries) the barrier was fast
  but the forced primal crossover ended with primal infeasibility ~900 and
  a devex cleanup of more than 50 min.  A no-crossover result that is
  neither optimal nor proven infeasible is re-solved once with barrier +
  primal crossover.  Applies to the dive verify, the repair sub-MIP's
  fixed-LP check and the `unserved_guard` verify; `verify_crossover = true`
  restores the forced crossover.
- **MIP start: the elastic repair LP under `elastic_algorithm = barrier`
  (the default) also skips crossover** (new
  `mip_start.dive.elastic_crossover`, default `false`).  The repair reads
  only the column values (which integer cells move).  A non-optimal
  no-crossover result is re-solved once with barrier + primal crossover;
  `elastic_crossover = true` restores the forced crossover.  The warm
  `primal` / `dual` choices are unchanged.

- **SDDP: a timed-out backward aperture goes to the elastic filter
  instead of being dropped** (`sddp_options.aperture_timeout_retry`,
  new, **default `elastic`**; CLI `--aperture-timeout-retry`; per level
  `--set cascade_options.level_array.N.sddp_options.aperture_timeout_retry=none`).
  Owner request after a production run (gtopt_daily cascade, CPLEX, full
  network with losses) dropped 14 of 18 apertures of a phase (77.8 % of
  the aperture weight).  The aperture's real-cost elastic clone
  (original objective, state slacks priced at the elastic energy value)
  is solved cold with barrier + crossover, presolve on, in a fresh
  `aperture_timeout` window: zero slack gives the aperture's value cut
  (the clone with zero slacks is the aperture LP), positive slack gives
  a valid under-estimating value cut (a relaxation; apertures already
  on the staged feasibility-cut route take that route), and only a
  failed elastic solve is
  dropped (`timed_out_after_elastic`, counted separately).
  `aperture_timeout_retry = none` keeps the previous drop.  Saving a
  time-out LP stays under `aperture_failure_dump`: `no_cut` (default)
  only when the aperture is left without a cut, `all` also the resolved
  ones, and the new value **`timed_out`** every time-out (resolved or
  not) and nothing else, so the dump cap is not used up by apertures a
  feasibility cut fixes (kind `timed_out`, new sidecar fields
  `elastic_retry` and `elastic_retry_s`); confidential mode refuses
  every dump.

- **SDDP elastic clones relax only energy states; installed capacity is
  priced at its own investment cost** (owner decisions 2026-12-19).  The
  `capainst` slack of every capacity owner (generator, line, battery,
  converter, demand, ...) costs the expansion cost of one MW as the LP
  books it in the stage — `(annual_capcost + fixed_om_cost) / 8760` ×
  probability × discount × stage duration — a direct money price
  (× col_scale / scale_objective), never VOLL × an energy factor, under
  both elastic cost models.  A `capainst` without investment cost is not
  a decision and is not relaxed.  The states without
  an energy meaning — `capacost`, DecisionVariable user states, the
  FlowLP AR inflow lag, `attr_prev` cross-phase links, EmissionZone and
  AllowancePool — are no longer relaxed with slacks: they stay fixed at
  the trial in every elastic clone (no fcut coefficient on them).  A
  phase infeasible only through such a state is not repaired by the
  elastic filter (forward: the scene is infeasible for the iteration;
  apertures: `aperture_failure_value`).
- **SDDP `cut_sharing_mode = one_phi` is never refused by a failed
  exchangeability check; it warns and shares the cuts across all
  scenes** (owner decision, #1006).  Using `one_phi` is the user's
  choice, and PLP makes the same approximation.  The input validation,
  the start-up input-group check and the
  volume-dependent coefficient check (`ReservoirProductionFactor`, hydro
  `OperatingMap`, multi-segment `ReservoirSeepage` /
  `ReservoirDischargeLimit`) now log a WARNING.  The warning names the
  failing check or the elements and says that the shared cuts are an
  approximation (PLP-like). The run then goes on with one_phi sharing.
  The costly start-up LP comparison never runs under `one_phi`:
  `exchangeability_check = full / sample` is ignored with a warning and
  `both` keeps only its input check (the user must know what they do).
  `plp2gtopt`, `sddp2gtopt` and `gtopt_daily` keep a requested
  `one_phi` (warning) instead of falling back to `exchangeable` /
  `multicut`.  With `aperture_fcut_sharing = true` under `one_phi`, the
  feasibility cuts follow the optimality cuts to every scene, with a
  warning when the scenes are not proven to share the aperture LPs.
  `exchangeable` is unchanged.  `one_phi` without backward apertures is
  still refused.

- **SDDP: CPLEX defaults to `basis_cross_mode = full_cross`, like HiGHS.**
  An unset `sddp_options.basis_cross_mode` now resolves to `full_cross`
  on CPLEX too (`solver_defaults_to_full_cross`; other backends keep
  `off`, an explicit value always wins).  The backward chain start is
  already seeded from the forward basis under any mode
  (`backward_seed_source = auto`), so the mode now only decides the
  forward solve: a warm dual simplex off the backward basis
  (`forward_param_profile = warm`) instead of a cold barrier + crossover.
  On a national 2-year case (3 iterations, same binary) the forward
  solver time went down and the bounds were unchanged within solver
  tolerance.  `--set sddp_options.basis_cross_mode=off` restores the
  previous CPLEX behaviour.
- **SDDP stationary stop: new default `stationary_bound = ub_lb`** with
  the new option `stationary_lb_tol` (default `0.02`; global, cascade
  and per level).  The current UB must have stopped moving
  (`|ΔUB| < stationary_tol` over the window) and the LB be only
  moderately stationary (`ΔLB < max(stationary_tol,
  stationary_lb_tol)`): a flat UB with an LB still creeping up slowly
  stops.  The UB tested is the last iteration's, because the saved
  policy, cuts and outputs are the last iteration's: a flat best UB of a
  past iteration with a current UB drifting away no longer stops the run
  (it did under the former default `ub_best_lb`, still selectable).
- **MIP start: the unserved-energy guard re-runs the start pipeline only
  when its floors may be the cause** (new
  `mip_start.unserved_guard.rerun_unguarded`, default `false`).  When no
  start serving the relaxation's load is found, the guarded candidate is
  first checked without the floors.  If it is feasible, it is injected as a
  verified start; it may shed load.  If it is infeasible and a dive
  without the floors reproduces the guarded first dive, it is injected for
  backend repair, with no rerun.  On the CEN PCP day 2026-11-09 the rerun
  repeated the same dive, all three repair rounds and the sub-MIP, failing
  on the same rows, and took 268 s.  `rerun_unguarded = true` restores the
  unconditional rerun.  `MipStartReport::guard_rerun` records it.
- **cascade: LB above UB is a warning, never a stop or an invalid
  result.**  `transition.inherit_cuts_lb_failed = "error"` (abort the
  cascade) is removed; `warn` (default) and `purge` remain.  The
  inherited-bound banner is a WARNING instead of an ERROR, and the
  level note and summary no longer call the gap "NOT a valid
  convergence certificate": they report that LB ended above UB.  A
  level stops by its own rule (UB best no longer improving) whatever
  the sign of its gap, and its output is always written.
- **Default `solver_options.scaling` is now `auto_equilibrated`** (new
  `SolverScaling` value, code `3`; also what an unset `scaling` means).
  Resolved per LP solve by `LinearInterface`
  (`include/gtopt/solver_scaling_policy.hpp`): the solver's own scaling
  is switched off (`none`) only when gtopt equilibrated the LP, the method
  is monolithic, the LP has no cut rows and the backend reports a measured
  gain (`SolverBackend::skip_scaling_when_equilibrated`, plugin ABI 26):
  HiGHS dual / primal / default simplex (`simplex_scale_strategy = 0`;
  CEN PCP 24 h 248 -> 88 s, Santiago VAD 1.75x, same objectives) and
  cuOpt PDLP (`pdlp_hyper_enable_curtis_reid_scaling = false`, now wired
  in the cuOpt plugin; PCP 24 h / 110 h converge only with it off).
  SDDP / cascade passes, HiGHS barrier, CPLEX, Gurobi, MindOpt, CLP /
  CBC, SCIP and cuOpt's other methods keep the solver default.  An
  algorithm-fallback retry of an LP the auto mode set to `none` runs with
  `automatic`.  `--set solver_options.scaling=automatic` restores the
  previous behaviour.
- "0 always means 0" (internal #1104): a bare `UserConstraint.penalty: 0`
  (PAMPL `penalty 0`) is an input error instead of a hard row; write
  `penalty_mode: "soft"` with `penalty: 0` for a free slack, or
  `penalty_mode: "hard"`.  `hard` and `soft` are reserved PAMPL words.
- Same rule for the storage end target: `efin_mode` (`hard` | `soft`) on
  Reservoir, Battery, LngTerminal, ThermalStorage, HydrogenStorage,
  AmmoniaStorage, CommodityStorage, AllowancePool, VolumeRight, DieselTank,
  FuelOilTank and CoalStockpile; a bare
  `efin_cost: 0` is an input error (it used to make `efin` hard);
  `efin_mode: "soft"` with `efin_cost: 0` is a free slack.  plp2gtopt and
  the AEMO ISP converter no longer write a 0 water value as `efin_cost`.

- **`opendss2gtopt-atd`: the LP stage runs dual simplex.**  The LP
  relaxation and the all-built feasibility LP of every feeder get
  `solver_options.algorithm = "dual"`, and with CPLEX a
  `solvers/cplex.prm` with `CPXPARAM_Preprocessing_Dual 1` (presolve on
  the dual; gtopt writes no such key).  atd1_f1 LP (CPLEX 22.1, 4
  threads, 3 runs): 2,454 ticks / 2.1-2.6 s vs 4,447 / 3.5-3.9 s with
  the default barrier + crossover (dual alone 3,016 / 3.2-3.6 s); same
  objective, 2,135,239.53 USD/year.  HiGHS keeps dual simplex without
  dualizing (`simplex_dualize_strategy = 1` doubles its time).  The MIP
  stage is unchanged.
- `gtopt --options-registry-json`: the option registry as JSON (section,
  key, JSON path, type, class `cosmetic` / `numerical` / `model` /
  `security`, default, range, enum choices, unit, doc), first layer of
  the central option registry (internal #1103).
- `UserConstraint.penalty_mode` (`hard` | `soft`) and the PAMPL clauses
  `penalty soft <value>` / `penalty hard` (internal #1104).
- **Coupled three-phase LinDistFlow** (`model_options.ldf_phase_model =
  "coupled"`, default `"balanced"` keeps the LP unchanged; internal #1158).
  On a per-phase network the drop row of each phase line adds the
  partner phases' flows through the mutual impedance,
  `2·Re[Z_φψ·conj(S_ψ)·e^{j(θ_ψ−θ_φ)}]/V²` (balanced-voltage
  approximation, Gan & Low 2014 / Arnold et al. 2016), and the loop
  rows the imaginary part.  New optional `Line` fields `ldf_phase`,
  `ldf_mutual_lines`, `ldf_mutual_resistance`, `ldf_mutual_reactance`
  (validated by `line_ldf_phase_coupling`).  `opendss2gtopt
  --phase-model coupled` writes them from the line codes.  Case
  `eulv116_ldf3ph` (IEEE European LV feeder, checked against OpenDSS at
  2e-3 p.u.; closed form 7e-4 p.u. at the peak against 2.0e-2 for the
  decoupled model).  Design: an internal design note.
- **Distribution reliability indices** (`model_options.reliability_mode =
  "radial_flow"`, internal #1145; input-data §3.42, formulation §5.6 bis
  "Reliability indices").  New Line fields `length` [km], `failure_rate`
  [1/(km·yr)], `repair_time` / `switching_time` [h], Demand `customers`,
  and the `ReliabilityZone` element: EENS [MWh/yr], SAIDI [h/(cust·yr)]
  and SAIFI [int./(cust·yr)] of the radial topology the LP chooses
  (Jooshaki et al., IEEE TSG 2020), valued by `eens_cost` and a linear or
  five-zone reward–penalty incentive (IEEE Access 2020).
  `reliability_upstream_form = feeder_label` (default) or `first_branch`
  (the paper's path form); `ldf_radiality_form` defaults to `st_scf` under
  this mode.  Parallel circuits of one bus pair are rejected.
- **`low_memory = compress` packs every per-cell resident by default
  (SDDP memory).**  Unset `lp_matrix_options.aperture_resident_storage`,
  `solution_cache_storage` and the new `basis_storage` resolve to
  `compressed` under the resolved `low_memory = compress` (`memory` under
  `off`, unchanged); an explicit value, `memory` included, always wins.
  On CEN these were left unpacked: aperture state ~0.8 MB, solution cache
  ~1.2 MB and the three warm-start bases ~175 KB per (scene, phase) cell,
  about 2.3 GB on a 3-year (1080 cells) and 17 GB on a 23-year (8280
  cells) run.  Bounds, cuts and output are bit-identical.
- **Packed aperture state drops the element objects too.**  Under
  `aperture_resident_storage = compressed | disk` only the index maps of
  the aperture-updatable types were packed; the `FlowLP` / profile objects
  stayed resident (CEN 3y: 895 flows x 824 B x 1080 cells = 760 MiB
  "live" next to 8.7 MiB packed).  They are now dropped with the maps and
  rebuilt from the `System` input for each aperture visit, sampled
  realization or write-out, then dropped again; `memory` keeps them live.
- **`sddp_options.aperture_directory` is loaded once per process**
  (`ApertureDataCache::shared`): the validation (aperture wetness), the
  aperture ordering, the SDDP backward pass and every cascade level share
  one instance, reloaded only when the directory's files change.  An
  element's values sit on a (scenarios x (stage, block)) grid shared by
  every element with the same keys, one value per cell (8 B; 4 B when
  every value of the element is exactly a float; a presence bitmap only
  for missing cells; sparse elements keep sorted keys), looked up by
  binary search and returned bit for bit; on CEN (59.8 M entries) that is
  ~0.48 GB (doubles) instead of ~1.2 GB as keys + values, or 0.9-1.5 GB
  three times before.
- **`GTOPT_LOG_LP_MEMORY=1` prints a per-item resident breakdown**
  (compressed LP, solution cache, clamp bounds, scales, label store,
  aperture state, flat-LP side arrays, cut replay journal, element
  collections, state-variable registry, LP fingerprints, saved bases,
  aperture data; MB and KB per cell, largest first, plus the eight
  largest element classes and the cells holding a live solver backend)
  after the LP build (also in the runner, before the solve) and after
  SDDP iteration 1, besides the existing post-forward line.  The "Memory after LP build" line names the actual
  snapshot codec (zstd by default) instead of a fixed "lz4".
- **The SDDP simulation pass is free again: `simulation_state_mode` is
  removed.**  1.4.0's default `simulation_state_mode = training` re-ran a
  simulation whose upper bound departed from a converged training with its
  end states fixed to the last training trajectory.  A departure is a
  structural difference between the trained and the simulated policy, and
  the re-run did not always work: after a sampled forward pass
  (`forward_sampling_mode = apertures`) the fixed end volumes were
  unreachable with the scene's own inflows and the pinned phases were
  infeasible (PSR Brazil GEP south 2036: 94 of 110).  The simulation pass
  re-optimises its states, as before 1.4.0; `simulation_ub_check` (default
  `warn_and_unconverge`) still reports a departing simulated upper bound.
  The key is still parsed so 1.4 inputs load, and ignored with a
  validation warning.  Runs whose 1.4 simulation was re-run now write the
  free simulation (and report `simulation_ub_mismatch`).
- **Power-based UC: a start or a stop stays within the unit's ramp.**
  Under `uc_formulation = "power_based"`, a unit with `ramp_up` /
  `ramp_down` but no `startup_ramp` / `shutdown_ramp` now starts and stops
  through at most `pmin + ramp·Δ` (was `pmax`).  The old default let a
  25 MW/h unit shut down from 60 MW straight to 0 (`uc_power_based` with
  hard demand did exactly that).  Units without a ramp limit, trajectory
  units and explicit `startup_ramp` / `shutdown_ramp` are unchanged; the
  energy-block formulation is unchanged.
- **`aperture_selection_mode = "strata"`: aperture subsets with the
  water of the whole list** (owner request).  `num_apertures = N` keeps
  the N points of each phase's wetness order at cumulative water
  Σ p·E = j/(N−1) of the list's water — the wettest and the driest
  included, nested (3 ⊂ 5 ⊂ 9 ⊂ 17 ⊂ all) — each weighted by the
  probability of its range, so every subset carries the whole
  probability.  `strata_probability` cuts the points on the cumulative
  probability instead.  The weights then move (minimally, never below
  zero) until the expected inflow energy of the N equals that of the
  whole list, from below or above, so the backward pass of a reduced
  cascade level trains on the water of the full hydrology: never drier,
  as close as it can be (the wettest and the driest points bracket it).
  One aperture is the wettest with the whole probability.  On the CEN
  daily case (18 apertures) stride with equal weights was up to 3.6 %
  drier; strata matches the water in every phase.
- **SDDP apertures follow a wetness index gtopt builds itself**
  (`sddp_options.aperture_order`, owner request): `num_apertures`
  (`head` / `tail` / `stride` / `aperture_quantile`), the backward solve
  order and `aperture_failure_value = wettest` read each phase's apertures
  wettest → driest.  Under the new default `aperture_order = "auto"` gtopt
  ranks every phase's own `Phase.apertures` list by the per-phase inflow
  energy of each aperture (the `aperture_order_check` measure; equal
  energies by ascending uid) and keeps the ranking as a per-phase
  permutation index (`PhaseLP::aperture_wet_order`); the list, its
  weights and the aperture data are never reordered or copied.  A phase it
  cannot rank, or without a list of its own, keeps its order; one INFO
  line per LP build names how many phases were re-ranked.
  An inflow the `aperture_directory` has no file for (it keeps the
  forward value in every aperture, e.g. the gas allotments of a daily
  case) counts for no aperture of a phase that reads the directory,
  instead of leaving the whole phase unranked.
  `auto` is the default for every case, old and new: `plp2gtopt` and
  `sddp2gtopt` keep writing their per-phase lists and do not write the
  option (their output still loads in 1.4.0), so gtopt ranks those lists
  too, with its own energy measure.  Set `aperture_order = "given"` by
  hand to keep a list's order as written.  Under `auto` the `aperture_order_check`
  per-phase warning is only issued for `given` cases and phases without
  a list; the "could not verify" warning stays.  **Behaviour change** for
  cases whose lists are not wettest-first by gtopt's measure (e.g.
  `cases/bra_hydro_sse2`, `bra_hydro_ssp4`, `emin_ramp_hydro_thermal`,
  `hydro_thermal_eflow`, and converted PLP / PSR cases where the
  converter's energy ranks differently): the backward warm chain now walks them in
  wetness order (same aperture set and expected cut; on degenerate LPs
  cut coefficients may differ in the last digits).
- **`aperture_selection_mode = stride` now rounds**: an explicit
  `stride` (alias `spread` / `interleave`) spreads the N picks over the
  M ordered apertures at positions `round(i·(M−1)/(N−1))` (half up), the
  wettest and the driest always included (N = 1: the middle entry
  `M / 2`; N ≥ M: all).  Before, it truncated the interior positions
  (`i·(M−1)/(N−1)`), so an explicit `stride` may move an interior pick
  by one position.  `head` / `tail` are unchanged.
- **`aperture_selection_mode` defaults to `strata`** (owner decision for
  1.5.0), for plain SDDP (was `head`, the N wettest) and for every
  cascade level: a `num_apertures` with no selection rule set by hand —
  on the level, in `cascade_options.sddp_options` or in the global
  `sddp_options` (`aperture_selection_mode` or `aperture_quantile`) —
  now keeps nested quantile points never drier than the whole hydrology
  (below) instead of the N wettest.  An SDDP or cascade case with
  `num_apertures` and no explicit mode therefore changes its aperture
  set and weights; set `aperture_selection_mode = "head"` for the old
  plain-SDDP choice.  An explicitly set global rule is still inherited
  by the levels; an unset one is not.  `cascade_options.sddp_options.aperture_selection_mode`
  / `aperture_quantile`, silently ignored before, are now each level's
  default.  Converted PLP cascades write their levels' modes and are
  unchanged.  The picked entries keep their
  own weights (`Phase.aperture_probabilities`, else `probability_factor`),
  renormalised over the picks, as before.
- **Backward warm chain along the wetness index**: `aperture_solve_order`
  `given` / `reverse` (default) are monotone sweeps of the index, so each
  dual-simplex re-solve after a chunk's first starts from the basis of the
  neighbouring hydrology; `aperture_chunk_mode = chunked` cuts the ordered
  list into contiguous chunks, each its own warm chain (expected effect:
  fewer simplex iterations per aperture; not measured).  The cascade
  `forward_scenes = 1` scene pick reads the same index.
- **Validation warns about candidate lines under the plain KVL.**  With
  Kirchhoff on and `model_options.candidate_line_kvl_disjunctive` unset
  (default `false`), `validate_planning` now warns once when the system has
  candidate lines (expandable `expcap`/`expmod`, no installed capacity
  in some stage), naming up to five of them: an unbuilt candidate keeps
  the KVL equality with zero flow, ties its end-bus angles and blocks
  any existing circuit in parallel with it (in the García-Cerezo
  IEEE-118 expansion case the MIP incumbent served no load).  The fix
  is `candidate_line_kvl_disjunctive = true`; an explicit `false` keeps
  the plain equality without the warning.  Nothing in the model changes.  The `resolve_candidate_kirchhoff_mode` docs no longer claim
  the option is on by default.
- **Dependency bumps** (#1052): xxHash 0.8.3 → 0.8.4 (NEON preferred
  over SVE on aarch64, faster small streaming updates; no API change),
  strong_type 15 → 16 (const-iterator `strong::range` fix, MSVC EBO,
  `saturating_arithmetic` for C++26; nothing gtopt uses changed) and
  doctest 2.5.0 → 2.5.3 (tests only), all pinned by commit.
  daw_json_link stays at 3.31.0 until its parser audit (cached quoted
  numbers, #766).  BUILDING.md states the libzstd floor for
  CVE-2026-124851 (≥ 1.6.0 or a distro build with the patch).
- **Docs: `model_import` input validation** (#1068): the README lists the
  checks merged before it was written — the `class_name` regex before it
  reaches OMC, the `--model-name` regex and the output-directory
  confinement, dangling edges dropped as `dangling_edge` decisions, and
  the fixture format.  (gtopt-dynamics documents the `gtopt_stab` option
  validation and root budget in its solvers-dae pages.)
- **Default `plp2gtopt` / `gtopt_daily` cascade is now 5 LP levels**
  (#1125).  A `full_network_lossless` level (full network,
  Kirchhoff and line losses off) runs before `full_network` re-enables
  line losses; iteration budgets, the per-phase aperture list and cut
  inheritance apply across both levels.
- **`plp2gtopt --method cascade-reduced` defaults to no load uplift**
  (`--cascade-l1-uplift-pct` / `--cascade-l2-uplift-pct` default `0`,
  selecting the reducer's `loss_mode = off` instead of a 3 % lossfactor;
  #1107).  A positive uplift made the reduced levels costlier
  than the full network, so they were not a relaxation and the inherited
  cuts over-tightened the finer level.  Pass a positive percentage to
  keep the old behaviour.
- **LNG terminal: gas-side flare v2, boil-off handling cost
  (experimental; breaking for LNG inputs, no compatibility shims).**
  Inputs and outputs of the LNG surplus outlets may still change.
  - The flare (`surplus_mode: "flare"`) is a column of the terminal's
    `gas_node` in km³ of gas, no longer a tank drain:
    `LngTerminal.spillway_cost` / `spillway_capacity` are removed (an
    input that sets them is rejected) and replaced by `flare_cost`
    [\$/km³, default 1.1/0.6 = 1.1 \$/m³ LNG] and `flare_capacity`
    [km³/h, default 12 = 20 m³ LNG/h, the boil-off / upset scale; was
    1 000 m³ LNG/h].  Flare mode now requires `gas_node`.  Output
    `LngTerminal/flare_sol` [km³/h] replaces `drain_sol`; the
    user-constraint attribute is `lng_terminal(...).flare` (`drain` /
    `spill` are errors).  plp2gtopt's legacy vent writes a
    terminal-local `<name>_gas` node with `flare_cost = CVer / 0.6`;
    gasnet2gtopt reads a tank `spillway_cost` [\$/m³ LNG] as the flare
    at `spillway_cost / regas_factor`.
  - `surplus_mode` unset means `hard`: an outlet is no longer inferred
    from `diversion_*` / flare data (that data with another mode is a
    validation error).  Reroute needs `diversion_value` (the net-back)
    and `diversion_value >= diversion_cost`; `diversion_cost` defaults
    to 0 (was 3.21 \$/m³).
  - The send-out row (built when `sendout_max` / `sendout_min` is set)
    is the vaporizer capacity on the plants' draw plus the gas-node
    send-out, also without linked plants; its dual is the regas rent.
    New `regas_fuel_share` α (default 0): linked plants draw
    heat_rate / (1 − α), the node receives (1 − α) · `regas_factor`.
  - New outputs `LngTerminal/regas_co2_sol`, `regas_ch4_sol`,
    `regas_co2e_sol` (vaporizer fuel and terminal fugitive methane,
    `regas_fugitive_factor` default 0.000124 tCH4/km³); reported in the
    cost objective, counted under `objective_mode = emissions` like the
    flare.
  - **Changes results:** `LngTerminal.boil_off_handling_cost`
    [\$/m³ LNG lost], default `flare_cost · regas_factor` = 1.1 \$/m³,
    is charged on every m³ lost to `annual_standing_loss` (money only,
    0 in the emissions objective; `0` restores the free boil-off).  Any
    LNG case with boil-off changes its objective by BOG volume × the
    cost, and tank values carry it.  Under `objective_mode = emissions`
    every LNG terminal with regasification now counts the default
    fugitive methane.
  - `gtopt_marginal_units`: LNG tank-fed rates read the new schema
    (gas-side flare per km³, reroute net cost `diversion_cost −
    diversion_value`) and `--lng-regas-own-use` / `--lng-regas-rate`
    default to the terminal's `regas_fuel_share` / `regas_*_factor`
    (were 0); a tank value of 0 reads λ = 0.
  - `python -m gtopt_lng_econ marginal` prints the CMg / LMEF / λ of
    every `cases/lng_econ_*` case (finite-difference LMEF of the scipy
    reference against the `gtopt_marginal_units` dual rule;
    `--cell C --outdir OUT` checks a gtopt run); the case READMEs carry
    the table (docs/methods/lng-economics.md).
  Goldens refreshed: `lng_flare_2s`, `lng_bog_flare_2w`,
  `lng_bog_room_2w`, `lng_bog_divert_2w`, `lng_diversion_2s`,
  `lng_spot_1b`.  Docs: docs/elements/gas.md, docs/methods/lng-economics.md.
- gtopt-lu is now fetched from its public repository, release 0.2.0
  (https://github.com/gtopt-community/gtopt-lu); a public checkout builds
  without access to the development repository. 0.2.0 also fixes the
  LAPACK cross-check linking MKL with lld.
- SDDP: the "forward seeds are ignored" note (#1108) is INFO for
  `basis_cross_mode = full_cross` (the default HiGHS configuration, whose
  backward seeds still work) and stays a WARN for `warm` /
  `backward_to_forward`.
- **SDDP warm forward pass by default**: `sddp_options.forward_param_profile`
  now defaults to `warm` (was `main`).  Under a basis reuse mode that
  seeds the forward pass (`basis_cross_mode` warm / backward_to_forward /
  full_cross — the HiGHS default is `full_cross`) the first forward solve
  of each (scene, phase) stays cold (barrier + crossover) and every later
  one is a dual simplex off the saved basis (cut rows appended since
  enter basic).  Before, the seeds were installed but the barrier forward
  never read them (internal #1108 warning on every HiGHS SDDP run).
  Guatemala `sddp_plp_2025-2026`, HiGHS 1.16.1-dse.3, iterations 2-4:
  forward solver time -65 %, identical lower bounds.
  CPLEX's default stays `basis_cross_mode = off` (no forward seeds).
  New **`sddp_options.forward_warm_fallback_ratio`** (default 2.0, 0 =
  off): a cell whose warm forward solves are twice in a row slower than
  that factor times its last cold solve solves its next forward cold.
  `forward_param_profile = main` restores the cold forward pass.
- **The sparse LU is the library gtopt-lu** (namespace `gtlu`, licence
  **MIT OR Apache-2.0**, its own repository, history kept), consumed
  through CPM pinned to a commit (`-DGTOPT_LU_SOURCE_DIR=<checkout>` for
  a local copy).  gtopt keeps `<gtopt/sparse_lu.hpp>` as an adapter
  (`gtopt::sparse_lu::X` is `gtlu::X`), the KLU / SuperLU plugins and
  their loader (closed-by-default search path, sealed and integrity
  checks), handed to gtopt-lu through `gtlu::set_external_backend_probe`,
  and the `GTOPT_SPARSE_LU_*` options (`GTOPT_SPARSE_LU_EIGEN` sets
  gtopt-lu's `GTLU_EIGEN`).  The strict index types (`Idx`, `Count`,
  `MaybeIdx`, `IndexVector`, `ISpan`) moved with it and are the same
  types under their gtopt names.  `sparse_lu::available_backends()`
  returns by value.  The numerical LU tests and
  `tools/get_lu_test_matrices.sh` (now `GTLU_TEST_MATRICES_DIR`) moved to
  gtopt-lu; gtopt keeps the adapter, plugin and AC power flow tests and
  runs gtopt-lu's own suite at the pinned commit (`GTOPT_TEST_GTLU`,
  default on with gtopt's tests; ctest label `gtlu`), so a repin that
  breaks it fails gtopt's CI.  `sparse_lu::SymbolicCache` holds the
  gtopt-lu cache instead of deriving from it (a derived cache reached
  as `gtlu::SymbolicCache&` skipped the plugin probe); it is no longer
  convertible to the gtopt-lu type.  The installed `gtoptConfig.cmake`
  finds Threads and links it to the imported `gtopt-lu::gtlu`.
- **The builtin sparse LU of the pinned gtopt-lu differs from 1.4.0's**,
  so results can change where a pivot was marginal:
  - every builtin pivot test has an always-on roundoff floor: a pivot
    with |d| <= 1e3·eps·s (s the magnitude the test reads) fails, in
    `absolute` mode too and whatever `pivot_tolerance`; `absolute` with
    `ac_check_lu_growth_limit = 0` no longer reproduces the old builtin;
  - the default `ordering` of threshold pivoting and of the fallback is
    `btf_amd` (approximate minimum degree inside the BTF blocks);
  - `threshold_retry_partial` is on by default (see Added);
  - in the AC check and `ldf_ac_check` a static-order failure re-pivots
    (`ac_check_lu_threshold_fallback`, default true) instead of going
    straight to the dense LU.
  `GTOPT_LU_DUMP_MAX` now counts files, as documented (a dump is four
  files, one in sequence mode without scales; a dump that would pass the
  cap is skipped whole), and the AC check's dump labels name the
  scenario and stage (`acpf_s<s>_t<t>_b<b>_isl<k>_n<buses>`): blocks of
  parallel scenarios / stages overwrote each other's files.
- **The sealed package refuses a HiGHS that is not the pinned fork**
  (`tools/package_sealed_release.sh`, `tools/sealed_package.py
  highs-check`): the packaged libhighs must report the githash of the
  fork commit in `tools/highs_pin.sh`, as `release.yml` checks, and a
  HiGHS without HiPO (`libhighs_extras.so`) is now an error, not a
  warning, unless `--allow-no-hipo` (#1118, #1120).
- **HiGHS is now the gtopt fork `gtopt-1.16.1-dse.3`**
  ([gtopt-community/HiGHS-dse](https://github.com/gtopt-community/HiGHS-dse),
  MIT like upstream; commit `e74aa38ac4f9`), built with HiPO, in every
  release tarball, sealed package, `install.sh` build and CI job
  (#1118, #1120).  It is upstream HiGHS 1.16.1 plus DSE weight
  carry-over (dual steepest-edge weights kept when rows are added; off by
  default) and the MIP user interrupt forwarded to the inner LP solves:
  a user interrupt during a HiGHS MIP now takes effect in 0.3 s instead
  of 39 s.  The pin lives in `tools/highs_pin.sh` (`install.sh` carries
  a tested copy); every clone is checked against the commit, the CI
  cache keys name it, `build_highs_hipo.sh --check DIR --fork pinned`
  verifies a prefix (HConfig.h githash), the release smoke test checks
  the packaged `libhighs.so.1`, and the SBOM names the fork
  (`HiGHS-dse`, with upstream ERGO-Code HiGHS 1.16.1 as its ancestor).
  `install.sh` no longer takes a distribution `libhighs-dev`.  Rebuild
  gtopt against the fork: it is not ABI-compatible with upstream HiGHS
  headers.
- **The Windows zip ships the HiGHS fork with HiPO** (#1118,
  #1120).  `.github/workflows/windows.yml` no longer installs MSYS2's
  upstream `mingw-w64-ucrt-x86_64-highs` (no HiPO): it builds the pinned
  fork of `tools/highs_pin.sh` from source under MSYS2 UCRT64 (shared,
  Release, `-DHIPO=ON`, MSYS2's OpenBLAS), cached by fork tag, commit and
  toolchain and checked on every run (cache hit or not).  The zip
  carries `libhighs.dll`, `highs_extras.dll` (HiPO extras, loaded by
  `libhighs.dll` from its own directory) and `libopenblas.dll` next to
  `gtopt.exe`; the package smoke test checks the `--version` HiGHS line
  and solves with `barrier_solver=hipo`, requiring "Running HiPO".  The
  recipe was checked with a MinGW cross build under Wine (`highs.exe
  --solver hipo` runs HiPO, githash `e74aa38ac`).
- `sparse_lu::Options::refine_tol` default is 4·eps (was eps): c measured
  on the 1.5.0 bake-off; the refinement no longer tries a second step at
  the rounding floor.
- Docs: `expmod` / `integer_expmod` under multi-scene SDDP are
  wait-and-see per scene (no non-anticipativity across scenes; a common
  here-and-now plan needs the investment master), now stated in
  `docs/input-data.md` next to the expansion fields as well as in
  `docs/methods/sddp.md` (#1214).
- **CLP / CBC report no kappa.**  The OSI backend returned CLP's
  `largestDualError()` as the basis condition number (CLP's
  `conditionNumber()` is absent from multi-factorization builds).  It is
  a dual error, not a condition number (0 after a clean solve), so it
  no longer reaches `solution.csv` `kappa` / `max_kappa`, the kappa logs
  or the high-kappa warnings: with `--solver clp|cbc` kappa is always
  unavailable, as for MindOpt, SCIP and cuOpt, whatever `kappa_mode`.

### Removed

- **`sddp_options.stationary_gap_ceiling`** (also the per-level
  `cascade_options.level_array.N.sddp_options.stationary_gap_ceiling`,
  the `sddp.stationary-gap-ceiling` default and plp2gtopt's
  `--stationary-gap-ceiling`).  No compatibility shim: delete the key
  from cases that set it.

### Performance

- **gtopt-daily: the weekly UC's final fixed-integer LP runs without
  crossover.**  New `--uc-polish-crossover` (default `none`) writes
  `solver_options.mip_polish_crossover`; `''` leaves it unset (barrier +
  crossover).  On a lossy national week of 168 h the final LP is about
  six times faster and the whole UC more than twice as fast;
  objective within 2.1 USD, bus marginal costs within 0.03 USD/MWh.

- **MIP start: skip a MIP that the relaxation bound already proves, and
  re-solve the final fixed-integer LP warm.**  New
  `mip_start.skip_proven` (`enabled`, default `true`; `gap_factor`,
  default `0.5`): when the start is verified and `start_obj − relax_obj ≤
  gap_factor · max(mip_gap · |start_obj|, mip_gap_abs)`, the MIP solve is
  skipped, and the start's fixed-integer LP gives the solution and duals
  (cell reported optimal).  The relaxation is the Stage-0 one, solved to
  optimality before the unserved-guard floors.  On a weekly PCP UC the MIP
  returned the start at the root after 1,050 s (HiGHS) / 361 s (CPLEX).
  The MIP is kept when the gap is not set explicitly, and with SOS2 sets,
  `root_basis_cache_file`, `dump_file`, a non-`fixed` `pricing_mode`, or
  an unguarded start under `unserved_check`.  New
  `mip_start.reuse_verify_basis` (default `true`): the verify LP's basis
  (nonbasic columns moved to the bound of their verify value, for the
  lifted floors) warm-starts that final LP by dual simplex, also after a MIP
  whose incumbent has the start's integers (cold re-solve on a national
  weekly UC: 142 s HiGHS).  The verify is a barrier without
  crossover by default (`dive.verify_crossover`), which leaves no basis:
  the basis then comes from the vertex polish (`dive.polish_vertex`) or
  a `verify_crossover = true` verify, else the final LP is solved cold.
  New
  `SolverBackend::fix_mip_at_and_resolve_duals`,
  `LinearInterface::fix_integers_at_and_resolve` / `polish_mip_at`.
- **HiGHS: restore integrality in one call.**  `restore_integers` (after
  the MIP-start relaxation, and in the fixed-LP bail path) called
  `changeColIntegrality` once per column, and HiGHS scans the integrality
  vector (`HighsLp::isMip`) on each call: quadratic, 44 s of the MIP-start
  injection on a weekly PCP UC (115 k integers, 1.32 M columns; 99 % of the
  samples in that scan).  Now one `changeColsIntegrality` over the sorted
  set.
- **HiGHS warm solves from a set basis no longer compute the exact
  initial dual steepest edge weights.**  A basis set on a freshly
  loaded LP (an SDDP aperture clone, a `low_memory` reload, a seeded
  forward solve) has no DSE weights, and HiGHS computed them exactly:
  one BTRAN per row, about 85 % of a seeded backward solve on a 36-phase
  hydrothermal case (0.80 s per solve for ~140 dual pivots).  With
  `dual_pricing` unset, the HiGHS plugin now asks the HiGHS-dse option
  `dual_steepest_edge_initial_weights = 2` (Devex when no weights are
  known) on warm (advanced-basis) solves, or Devex pricing on a HiGHS
  without it.  Backward solves 0.80 s -> 0.09 s, forward warm pass
  -73 %, identical bounds.  `dual_pricing = auto` restores the exact
  weights.

### Fixed

- **`gtopt_daily`: rows that name a plant count all its units.**  With the
  hydro plants split in units, the anchors of the irrigation agreements
  (El Toro, Cipreses) and the minimum flows of Pangue and Machicura counted
  the first unit only: the other units used water without any right.
- **`plexos2gtopt`: units out for maintenance stay in the rows.**  The rows of
  a plant (Ralco daily budget, Pangue daily minimum, ...) name every unit; a
  row whose units are all out is still inactive.
- **`gtopt_daily`: opening balance of the irrigation accounts.**  A case that
  starts with a month, a year or an irrigation season opened its accounts with
  what was left of the period before; they now start renewed, as in PLP.  The
  ordinary-reserve rights of the Maule are read from the PLP results too.
  `coarsen` moves the stage lists of the operation tables to the new stages.
- **`tools/setup_sandbox.sh`** reported the Python dependencies as installed
  when the installation had failed (no root).  It now installs pandas,
  pyarrow, numpy and pynacl in the user site and stops if they cannot be imported.
- **SDDP: an accepted elastic repair moves a state only by the shortfall.**
  The forward pass kept the phase's cost in the repair, so a reservoir worth
  more than its slack price was moved by tens of hm³ to cover 1e-4 hm³
  (`forward_accept_elastic`, `forward_tolerance_factor`).  Runs without an
  accepted forward repair do not change.

- **`plexos2gtopt --irrigation-source`: the per-hydrology Maule deficit reads
  the PLEXOS inflows.**  Its `fmax_rule` kept the PLP inflow names.  With
  `--irrigation-topology plexos`, which has no inflow for two basins, the
  deficit uses the mean inflow again.  A rule that names an inflow the case
  does not have is now an error.

- **`mip_start.relax.solver_options`: every field survives a merge.**  When
  the block already existed (a case file, an earlier `--set`), a second one
  lost its `algorithm`, `crossover`, `presolve`, `threads`, `log_level` and
  `max_fallbacks`; `max_fallbacks = 0` was ignored, for example.
- **MIP start: a loose relaxation no longer reaches the published
  solution.**  The verify, polish and elastic LPs of the start took
  `barrier_eps`, `optimal_eps` and `feasible_eps` from
  `mip_start.relax.solver_options`; they now use the tolerances of
  `solver_options`.  `reuse_verify_solution` also compares the verify LP's
  objective with the MIP incumbent's and solves the final LP when they
  differ by more than 1e-4 (relative): a week was published 0.84 % above
  the MIP's own solution.
- **MIP start: the barrier LPs of the dive start cold**, as documented
  (`dive.polish_algorithm = barrier`, the verify, and the re-solves with
  crossover).  CPLEX skipped presolve and barrier and crossed over from the
  previous interior point on the full model, which is much slower.
- **`gtopt_usage`: starts, shutdowns and mileage of typical periods** are
  multiplied by the periods the stage represents (`Stage.period_hours`); they
  were counted once.  New subcommand `counter`: running hours, starts, energy
  and equivalent cycles of every unit, with optional initial values.

- **`gtopt_daily build` with the PCP base: battery power after the week.**
  Batteries present in both models kept the PCP week's power in every later
  month: the ones at 0 MW that week never entered service, and the ones under
  tests stayed at part of their power.  They now take the PLP power from the
  PLP's service date on.  Three batteries named differently in the two models
  (Bolero, San Andres 2, Salvador 2) were counted twice.  Renewable plants
  that run in the PCP week are no longer at 0 MW until a late PLP service
  date.  The build report
  lists the raised, swapped (MW / MWh), dropped and never available ones.
- **Build without Arrow** (`GTOPT_USE_ARROW=OFF`): a hot start or a cascade
  restart reads the cut file gtopt itself saved (a flat CSV; it was taken for
  a text cut file and refused); LP names spilled to disk are read back.
- **Build without Arrow: CSV files are read and written with rapidcsv 9.09**
  (BSD-3-Clause, header-only) in place of gtopt's own parser and quoting.
  The data is the same.  Only a cell or header name with a comma, a quote or
  white space is quoted, so the bytes can differ from the Arrow build's, and
  an empty text is written as an empty cell.  A line that ends in a carriage
  return alone, and UTF-16 text, are now errors that say so.
- **`solver_options.mip_gap = 0` and `mip_gap_abs = 0` are applied** (CPLEX,
  HiGHS, Gurobi, MindOpt, CBC, cuOpt; SCIP already did).  A zero was
  ignored, so a run meant to stop on `mip_gap_abs` alone kept the relative
  gap of the solver or of its parameter file (1 % in the `cplex.prm` of
  plexos2gtopt).

- **plexos2gtopt gas tanks: the end-of-horizon gas target is at most the
  gas the tank can receive** (`--gas-bands-as-tanks`).  The target came from
  what the units could burn, with every configuration of a combined cycle
  added up, so the objective carried a large constant for gas that never
  arrives, and a relative MIP gap was looser than it looked.

- **cuOpt: the barrier no longer fails for a gap it cannot reach.**  The
  optimality tolerance derived from `scale_objective` (1e-9) was sent as
  cuOpt's relative gap, and large LPs ended Suboptimal or in a numerical
  error.  The gap is now at least 1e-6 and the tolerance goes to the dual
  tolerance of cuOpt.
- **Builds without Arrow (`GTOPT_USE_ARROW=OFF`) write their CSV tables
  again**: the plain table writer deleted a file it had just written, then
  crashed or reported an error, and kept a failed one.
- **`opendss2gtopt` warns about lines without `normamps`**: OpenDSS's
  default, 400 A, becomes their limit, and a heavily loaded feeder then
  sheds load without a word.  `--line-rating none` drops the limits.
- **A build without Arrow closes the input files it reads**; each JSON or
  CSV input stayed open, so a process that loads many cases ended with
  "Too many open files".
- **CSV inputs without a `scenario`, `stage` or `block` column load in a
  build without Arrow**; they were refused as empty cells.  A failed
  `solution.csv` there now names the cause, and its directory is created.
- **Cascades that pass cuts between levels run in a build without Arrow**:
  the default cut seal (`cascade_cut_seal_digest = file`) now seals the CSV
  file too; it used to stop the run.  `rows` still needs Arrow.

- **A constant inside `sum{b in stage}` of a stage user constraint was
  counted with a double weight**; it now adds once per block, like the
  variables next to it.

- **The cut sign check knows the uniform spill**: with one spill flow per
  stage the spill cost of a full reservoir is higher by stage hours / first
  block hours, and it is no longer reported as a wrong sign.

- **`ose2gtopt --reduce-network` no longer deletes lines of the network**
  (#999): the Kron threshold dropped corridors next to a stiff station
  coupler and split PNCP January 2024 into 57 islands, with 1.66 TWh
  unserved in two months.  The threshold now applies to fill-ins only, and
  keeps a fill-in that is the only path of an island; the same case serves
  all its demand.

- **`gtopt-daily coarsen` accepts daily rows that count start-ups or
  shut-downs** (a crew limit): they are switched off in the block case and
  listed as `start_rows_off`, like the hourly ramps; before, the command
  stopped with "unsupported daily budget".

- **A build without Arrow writes CSV by default** (`GTOPT_USE_ARROW=OFF`).
  `output_format` defaulted to `parquet` there too, so a run without the
  option stopped with an error.  An explicit `parquet` is still an error.

- **`skip_commitment` no longer truncates user constraints.**  A user
  constraint with a `commitment(...)` term lost only that term on a
  level built with `model_options.skip_commitment`, so the rest of the
  row stayed: the PLEXOS inertia definition (an equality) pinned the
  inertia total to its constant part and made the daily SDDP warm-up
  infeasible against the inertia minimum.  Such a constraint is now not
  built at all on that level, with one WARN per constraint in the run
  summary.
- **`ReservoirSeepage` rows without roundoff residuals** (`gtopt`): a
  slope or constant that is only what is left of a cancellation (CEN
  Colbún: a hull slope of 3e-18 m³/s per hm³ and a constant of 1e-15 m³/s,
  in every block) is written as 0, in every `seepage_mode` and in
  `update_lp`.  The floor is `1e3·eps` times the largest flow term of the
  curve (at least 1 m³/s), so real coefficients do not change.

- **`VolumeRight.bound_rule` caps the stage volume, not each block.**
  The rule yields the volume a right may draw in the stage (PLP
  DerRiego / DerElect, 2017 Laja Acuerdo Art. 1), but it was applied as
  a per-block rate cap `rule / (0.0036 · T_stage)` on every extraction
  column, so a stage could not draw its volume in the peak blocks.  Now
  one row per stage, `Σ_b 0.0036 · Δ_b · extraction_b ≤ max(rule, 0)`
  (`rule_cap`, dual in `VolumeRight/rule_cap_dual`), refreshed by
  `update_lp`; the blocks keep only `fmax`.  No option (bug fix).

- **`gtopt_expand maule`: the La Invernada deficit gate is kept under
  `RelaxInvern`.**  With `invernada_rule = plp_flags` and `RelaxInvern =
  T` both `invernada_deficit` and `invernada_sin_deficit` stayed at
  `qmax`, so the LP chose the split.  PLP's `FInvernDesemb`
  classification (`genpdmaule.f:896-911`) now sets their per-stage
  `fmax` in every case; `RelaxInvern` only relaxes IQNINV.

- **cuOpt on WSL2: `algorithm = barrier` runs barrier alone from 26.10**
  (was 26.12).  It ran `concurrent`, where PDLP shares the GPU with barrier:
  the relaxation of a weekly unit commitment took 296 s instead of 150 s, and
  PDLP could win the repair LP of the MIP start with a loose residual.
- **SDDP: no backward cut from a phase whose future cost is still pinned
  at 0 when the future cost may be negative.**  A cell that gets no
  optimality cut (all its apertures infeasible: feasibility cuts only)
  left the phase before it with α at the bootstrap pin 0 for the rest of
  the backward pass, and the cut built from that phase counted 0 for a
  cost-to-go that can be negative.  The cut stayed too high for the rest
  of the run: on the CEN case with the Laja / Maule agreements (which pay
  per unit of irrigation) one cut was 2.5 G USD too high and the lower
  bound ended above the upper bound.  Without the `alpha_floor_mode`
  non-negativity proof such a cut is no longer built (counted per
  iteration, `pinned_alpha_cuts_skipped`), and a first-phase value
  solved with a pinned α (the first iteration of a solve or cascade
  level) no longer enters the reported best lower bound.  Models with a
  non-negative future cost are unchanged.

- **MIP start: the elastic repair ignores the barrier's residual**
  (`mip_start.dive.repair_move_tol`, default `1e-4`).  The repair LP runs
  barrier without crossover, so integer cells it keeps at their candidate
  come back a few 1e-6 off, and each was rounded to the other integer.  On
  a 168 h UC week with cuOpt the LP moved 18 cells by 1e-2 to 2e-2 and left
  4877 cells 1e-6 to 1e-5 off: the repair rounded 3075, 4649 and 9986
  cells in three rounds and found no feasible start (HiGHS: 23 cells, start
  verified in one round).  `1e-6` restores the old threshold.
- **One definition of the option classes**: `option_class.hpp` and
  `option_registry.hpp` defined `gtopt::OptionClass` with different values
  (undefined behaviour in the linked binary, and a unity batch did not
  compile).
- **`gtopt-daily build` with irrigation agreements**
  (`plp2gtopt --expand-water-rights`): the PLP stage numbers in their PAMPL
  files are rewritten to the new stages (La Invernada's season rules used
  to act on other dates), a week that crosses a month is cut on the 1st
  (`--split-weeks`) and `--plp-results OPLP.zip` opens the ledgers at their
  PLP balance of the day.  A base without agreements is now reported.
- **SDDP: a negative cost-to-go is no longer clamped at 0** when every cut
  has a state without a bound (a `VolumeRight` ledger without `emax`): the
  floor of the future-cost column stayed at its initial 0.  With the Laja /
  Maule agreements the irrigation revenues were lost from the cuts and the
  lower bound ended above the upper bound.
- **`gtopt-daily build`** carries the forced flows of the PCP that the PLP
  hydro network does not have (`gtopt_daily/data/pcp_forced_flows.csv`): the
  ecological flow of Ralco (27.1 m3/s, whole horizon) and, in the PCP week,
  the irrigation water of Rucue and Colbun that does not generate.
- **`VolumeRight.reset_month` re-provisions once per year**, at the first
  stage of the month.  With several stages in the month (the weekly stages
  of the CEN PLP) the annual right was granted again in every one of them:
  about 670 hm3 of Laja irrigation right in each December week.
- **MIP start: a feasible start no longer rejected by a stalled barrier.**
  On the CEN 168 h UC week (CPLEX, lossy, barrier without crossover) the
  fixed-integer verify LP ended `CPX_STAT_NUM_BEST` on a feasible start:
  the 23 212 served-load floors of the unserved guard
  (`unserved_guard.tolerance`, 1e-6) fixed the load at the relaxation's
  value with no slack.  (1) The default tolerance is now 1e-3 raw units
  (0.1 kW per column-block, at most ~23 MWh of extra shedding on the
  week, 1e-5 of the objective).  (2) A verify LP that ends neither
  optimal nor proven infeasible is accepted when the point it returned
  has a measured primal infeasibility at or below
  `mip_start.dive.verify_accept_tol` (relative to max|x| capped at 1e7, with a complementarity test; default 1e-8, `<= 0` off; feasible CEN point 3e-11, diverged infeasible one 3e-2); the new
  `SolverBackend::solution_quality` reads it (CPLEX `CPXgetdblquality`,
  HiGHS `HighsInfo`); no dual of such a point is published.  (3) An
  elastic repair round that shifts no integer cell (before rounding) proves the candidate
  feasible: it is re-verified with crossover and never followed by the
  repair sub-MIP.  (4) "the unserved check needs the MIP (start not
  guarded)" is decided from the start's own served load against the
  relaxation's (`start_serves_relaxation_load`) instead of solving the
  MIP of a start proven within the gap.

- **`ReservoirProductionFactor`: the first stage of the horizon is built
  with the factor at the reservoir's `eini`**, not the turbine's mean
  `production_factor`.  Monolithic runs never re-linearise the curve, so a
  low reservoir was turbined at its mean head.  Same rule as PLP's first
  stage.  SDDP already set it before its first solve.  Later stages of a
  monolithic run keep the mean; `production_factor_mode = fixed` keeps it
  everywhere.
- **`ReservoirProductionFactor` without `segments`** keeps the turbine's
  `production_factor`; `update_lp` used to replace it by 1.0.

- **plexos2gtopt: cold CTF reserve of merged fuel variants is kept.**
  The last check on offline provisions looked only at
  `Commitment.generator`, so with `--uc-fuel-variants merge` (the default)
  it dropped those of the configuration members as uncommitted.

- **Configuration commitment: heat-rate breakpoints follow the member
  share.**  A `Commitment.members` generator with `heat_rate_segments`
  kept its breakpoints at full MW whatever its share `u_k`, so a fuel mix
  ran every fuel on its cheapest segment.  They now scale with `u_k`, as
  those of an ordinary commitment do with `u`.

- **Configuration commitment: an off member no longer offers reserve.**
  The reserve provisions of `Commitment.members` generators kept the
  ungated headroom `p + r <= pmax`, so a fuel variant that was off gave
  spinning up reserve for free.  Their up, down, minimum-provision,
  reactive and fault-level rows now use the member share `u_k`, the
  down-reserve floor also respects the configuration `pmin`, and cold
  (`offline`) reserve needs the whole unit off.  Results of cases that
  combine `members` with reserves change (plexos2gtopt
  `--uc-fuel-variants merge`, the default).

- **Decision variable costs in multi-hydrology daily cases.**  The gas
  future values (`alpha_gas_<tank>`) and the other PCP decision variables
  had a `raw` cost, charged at face value in every hydrology while the
  dispatch costs carry the probability: with 18 hydrologies the tank gas was
  valued 18 times too high.  plexos2gtopt now writes the gas values with
  `cost_type = "energy"` and gtopt-daily sets it on every PCP decision
  variable with a cost.

- **gtopt-daily `--no-commitments` with merged fuel variants.**  The
  constraints that name a configuration member's status
  (`Commitment.members`) are now disabled with the commitments; they used to
  stay and stop the LP build ("unknown commitment name").

- **`--lp-label-style extended` with names that differ only in special
  characters.**  Two elements of one class such as `CC 1` and `CC-1` got
  the same label and the LP build stopped with "repeated column name".
  The colliding names now get `_<uid>` appended; other labels are
  unchanged.
- **MIP polish: a fixed-integer LP that fails without crossover is solved
  again with crossover.**  With `mip_polish_crossover = none` a barrier that
  stopped short of optimality made gtopt solve the whole MIP although its
  start was already proven within the gap (CEN 168 h UC).

- **Unit commitment: min up / down time carried in from before the
  horizon is enforced.**  `Commitment.initial_hours` only priced
  hot / warm / cold starts; nothing kept a unit online for
  `initial_hours` < `min_up_time` on (or an offline unit off), so a unit
  off for 1 h with a 4 h min down time could start in block 1.  Now
  `initial_hours` is the hours already spent in `initial_status`, and the
  status column is bounded (u = 1 / u = 0) over the first
  `min_up_time − initial_hours` / `min_down_time − initial_hours` hours,
  counted with real durations; a period (block, cell, commitment
  period) starting inside the window is fixed whole.  Plain and
  configuration commitments (on the configuration status), commitment
  cells / breaks, linked stages of a phase, and `LineCommitment` (first
  stage, with v / w).  Explicit data wins: `fixed_status`, `must_run`,
  `Generator.pmin > 0`, no capacity, `pmax < Commitment.pmin` or a
  first-block ramp from `initial_power` that cannot reach `pmin` end the
  window at that period with a warning naming the unit and blocks (the
  LP never becomes infeasible).  `initial_hours` unset keeps the old
  behaviour.  plexos2gtopt now writes non-negative `initial_hours` (the
  up hours of an ON unit, the down hours of an OFF unit; it wrote the
  down hours negative, which the start tiers read as negative offline
  time); a negative value is read as its magnitude with a validation
  warning.  gtopt_daily's `initial_power` ramp fix also covers units
  kept on by the carry-over.
- **MIP start: the cold final fixed-integer LP is really cold.**  After a
  skipped MIP (`skip_proven`) without a verify basis, the final
  fixed-integer LP (`SolverBackend::fix_at_values_and_resolve`) left
  CPLEX at its default `CPXPARAM_Advance 1`, so CPLEX crossed over
  directly from the verify's barrier point on the unpresolved model
  (about four times slower than a cold solve).  The cold
  branch now calls `clear_basis()`, which CPLEX implements as
  `ADVIND = 0` for the next solve only (restored right after it, and
  cancelled by `set_basis`), and which drops HiGHS's resident basis (it
  skipped presolve).  The other `clear_basis` callers (SDDP warm-forward
  guard, aperture clones without a basis, AC-OPF SLP retry) are now cold
  on CPLEX too, as they intended; warm re-solves are unchanged.
- **`dive.verify_crossover = true` had no effect with a case
  `mip_start.relax.solver_options.crossover = none`.**  The verify LP
  inherits the relaxation options, and CPLEX's forced barrier crossover
  (`force_barrier_crossover`) kept the inherited `SolutionType`
  NONBASIC: no crossover, no basis, and `reuse_verify_basis` had nothing
  to reuse.  The verify (and `elastic_crossover`) options now ask for a
  primal crossover explicitly, and the CPLEX backend's forced crossover
  always sets `SolutionType` AUTO.

- **SDDP elastic filter: no second pass after a barrier + crossover
  pass 1.**  `elastic_second_pass` built pass 2 from the pass-1 solver
  options and kept `force_barrier_crossover`, so after a barrier +
  crossover pass 1 the "dual" pass 2 was another full cold barrier +
  crossover of the same clone (a third when it failed).  The rule now
  lives in the elastic filter for every caller (forward elastic clone,
  aperture value / elastic clones, accept repair, aperture time-out
  retry): a pass 1 that is a cold barrier with crossover (`algorithm =
  barrier` and `crossover` not `none`, or `force_barrier_crossover`,
  and no `advanced_basis`) is the only solve; simplex, `auto` and
  barrier-without-crossover first passes keep their second pass.  With
  `elastic_algorithm = barrier` the forward elastic clone is now one
  solve too.  Owner decision 2026-12-20; the aperture time-out retry no
  longer special-cases it.
- **gtopt-daily: the PCP week's `Commitment.fixed_status` no longer pins
  the later weeks OFF.**  The builder (`--base pcp` and the PLP-base
  overlay) wrote the `fixed_status` / `pmin` long files with rows for
  the PCP-week blocks only, meaning "no row = free".  gtopt reads an
  absent long-file row as 0 (the long format drops exact zeros), and
  `fixed_status = 0` pins `u` to 0, so every unit with a PCP schedule
  was pinned off on every later block wherever a commitment is built
  (CEN daily case: "Commitment/fixed_status: 11 of 13 element(s) have
  fewer rows than the file's 362 index keys").  Every block after the
  week now has a row: `fixed_status = -1` (outside `[0, 1]`: no pin,
  `u` free, the converters' existing marker) and `pmin = 0`.  The week's
  exact zeros (pinned off) stay.  `reconcile_pmin` treats `-1` as "no
  pin" as gtopt does (it read it as "fixed off").  The gtopt reader is
  unchanged: one rule for absent long rows (0), which a replayed
  zero-dropping `status` output relies on; `Commitment.fixed_status`
  docs now say how to leave a block free in a long file.
- **Monolithic boundary cuts: safe tiny-coefficient drop.**  The cut
  coefficient filter settings (`cut_coeff_rel_eps`, `cut_coeff_safe_drop`)
  were set by the SDDP method only, so a monolithic run dropped cut terms
  below `cut_coeff_eps` plainly (no bound relaxation: the cut could cut
  off feasible end states) and had no relative rule.  Monolithic now uses
  the same defaults (relative 1e-9, safe drop).
- **SDDP aperture time-out: one barrier + crossover re-solve.**  The
  elastic retry of a timed-out aperture (`aperture_timeout_retry =
  elastic`) also ran the `elastic_second_pass` re-solve; that pass kept
  `force_barrier_crossover`, so it was a second cold barrier + crossover
  of the whole clone (a third when it failed), doubling the retry and
  letting it time out in turn.  The retry is now the single cold
  barrier + crossover solve the design calls for (crossover ends on a
  vertex); the dump sidecar reports `elastic_retry_solves`.  The rule
  that sends a failed rescue which used up the aperture's window to the
  elastic retry is now `aperture_retry_timed_out` (tested on the
  production pattern: 27 s status 1 + 3 s rescue = 30.0 s).  Windows
  stay at 30 s for both the aperture and the elastic retry (owner
  decision 2026-12-20: time-outs are not raised).
- **HiGHS: `time_limit` bounds each solve, not the life of the solver
  object.**  HiGHS checks `time_limit` against a run clock that
  accumulates over every `run()` of a `Highs` object, so on a reused
  backend a per-solve limit was a budget counted from its creation.  On
  the CEN PCP week MIP start (relaxation 1328 s, elastic LP 13073 s) every
  later solve of the same backend with `time_limit = 14400` stopped at
  once: the second dive pass's verify LPs were reported infeasible and
  its elastic LP failed in 0.2 s, all "Time limit reached" without a
  single iteration.  The plugin now restarts the run clock before each
  solve, like CPLEX's per-call limit.
- **MIP start: the elastic repair LP has its own time limit.**  New
  `mip_start.dive.elastic_time_limit`: unset = max(120 s, 2 × the LP
  relaxation solve time), capped by `time_limit`; `<= 0` restores the
  previous behaviour (the relaxation's whole `time_limit`).  Applies to
  the dive's elastic rounds and to the `unserved_guard` repair.  On the
  CEN PCP week 05-17 (HiGHS, HiPO) the dive's elastic LP stalled (HiPO
  "no progress", then a primal clean-up from the interior point) and ran
  for 13073 s of the 14400 s budget, leaving the MIP 1 s.  An elastic LP
  stopped by this limit is not re-solved with barrier + crossover (that
  re-solve could take the limit a second time); other non-optimal
  barrier exits keep the one crossover re-solve (owner decision
  2026-12-20).
- **SDDP: block_state user reservoirs are relaxed by the elastic clones
  again** (owner decision 2026-12-20).  A `DecisionVariable` with
  `block_state: true` (`UserReservoirState`) is a user storage, an
  energy state like a native reservoir: it is registered with
  `elastic_relax = true` (slack priced at the phase's mean energy price),
  so a phase infeasible through it gets a feasibility cut and an
  AMPL-text reservoir reproduces the native one under SDDP again.  The
  coarse `state` DecisionVariables stay fixed at the trial (12-19
  decision).

- **SDDP warm aperture chains no longer warm-start from an aborted
  solve.**  In a `warm` chunk (`per_scene`: every aperture of a cell on
  one clone) a time-out / abandoned / non-optimal solve left its
  aborted solver state resident and the next aperture warm-started from
  it; the apertures after a time-out then failed in turn and were
  reported `abandoned`.  The clone now gets the chain's last optimal
  basis back (else a clean cold start) before the next solve.
- **A rescue solve that hits its own time limit is reported as a
  time-out** (`timed_out_after_rescue`), not as
  `abandoned_after_rescue` ("not the timeout"): it was classified with
  0 s instead of against its own window.  Like a first-solve time-out it
  now goes to the elastic retry (`aperture_timeout_retry`), and so does
  a rescue / cold retry that used up the aperture's window.
- **SDDP time-limit stops near `aperture_timeout` are time-outs, not
  `abandoned`.**  The fallback cycle of `resolve` stops with less than
  `min_retry_time_slice_s` (1 s) left, with the status of its last
  attempt (CPLEX status 1), so a 30 s window often ended at 28.5–29.9 s,
  under the old fixed 95 % threshold (28.5 s): a production CEN run
  logged 1,598 "solve abandoned after 30.0s (status 1 ..., not the
  30.0s timeout)", whose numerics rescue then got a ~1 s window and
  failed.  A non-optimal stop (any status but 2) now counts as a
  time-out once it reaches the window less `aperture_timeout_slack_s`
  = max(5 %, 2 s), at most half the window; it goes to the elastic
  retry instead of the rescue, and is never counted as an infeasible
  drop toward `aperture_fcut_after_drops`.

- **MIP start: a stop request (SIGTERM / API stop) is never an
  "infeasible" verdict.**  On the daily UC a SIGTERM during the
  fixed-integer verify LP was logged as "fixed-integer LP infeasible"; the
  pipeline then ran the elastic repair, the sub-MIP, the unverified
  fallback and a second dive before the MIP solve saw the stop.  Every
  MIP-start solve (relaxation, verify, elastic, sub-MIP, guard, post-MIP
  unserved check) now checks the stop request: the pipeline returns at once
  with no start (`MipStartReport::interrupted`), with no crossover retry and
  no repair, and the MIP solve that follows ends on the same stop.

- **SDDP state energy factors for the GasPipe line pack and VolumeRight**:
  both states had no `energy_equivalent_factor` (their elastic slack took
  the mean price of the other states).  New field on both (validation
  fills it): the line pack = mean 1/heat_rate of the gas turbines
  [MWh/km³]; a volume right = downstream hydro chain of its source
  reservoir / its `flow_conversion_rate` [MWh/hm³] (pure ledgers stay
  without one).  The water-in-transit factor had the wrong unit (5
  MW/(m³/s) labelled MWh/hm³; now 5 / 0.0036 MWh/hm³, monolithic only).
  The per-state factors price the slacks under the opt-in
  `elastic_cost_model = energy` (default stays `penalty` until tested
  on real cases).

- **SDDP runs are reproducible bit for bit again: the warm forward guard
  is off by default** (`sddp_options.forward_warm_fallback_ratio` 2.0 →
  0).  The guard decides on wall seconds, so two runs of one case tripped
  it in different iterations, solved a degenerate forward phase cold in
  one run only and ended with another vertex, other cuts and other bounds
  (test "SDDP full_cross with a forward infeasibility: two runs are
  identical", HiGHS).  Setting a ratio > 0 keeps the guard, at the cost
  of reproducibility.

- **Cascade levels state `model_options.lossless` explicitly**
  (`plp2gtopt -M cascade` / `cascade-reduced`, `gtopt-daily`,
  `pp2gtopt`, `ose2gtopt --method cascade`,
  `opendss2gtopt-vad-cascade`).  Levels
  inherit `model_options` cumulatively, so a `lossless = true` on an
  early level silently carried into the final lossy `full_network`
  level (gtopt only warned "model_options inherited from earlier
  levels ... lossless=true").  Now `warmup`, `uninodal`, `transport`,
  `full_network_lossless` and the reduced levels set `lossless = true`
  (relaxations without fictitious electrical / network losses: lines,
  battery and storage efficiencies and standing losses, pumps,
  converters; water losses such as seepage are never affected), and the
  final `full_network` level (and the `gtopt-daily` week MIP level)
  states the case's value, `false` by default.  The single-bus levels
  were not lossless before: they kept the battery losses and cost more
  than the transport level, so their inherited cuts put the LB above
  the UB.  The other converters follow the same rule: `pp2gtopt`'s
  `uninodal` / `transport`, `ose2gtopt`'s `uninodal` /
  `reduced_transport` and the VAD `transport_lp` / `*_lossless_lp`
  levels are lossless; `ose2gtopt`'s `reduced_flowgates` and the VAD
  `ldf_lp` (both keep the line losses) and every final level take the
  case's value.

- **Lossless mode switches off the standing loss of batteries and of
  every non-water storage** (owner decision 2026-12-19,
  `model_options.lossless`, no new option).  The verification run removes
  every loss that could create fictitious electrical or network losses:
  the self-discharge of `Battery` (its own `annual_standing_loss` and the
  planning-wide `battery_annual_standing_loss` default), of the
  `CarrierStorage` family (hydrogen, ammonia, thermal, commodity, diesel,
  fuel oil, coal) and the `LngTerminal` boil-off (with its
  `boil_off_handling_cost`) are now 0; the battery recharge check of the
  bound validator follows.  Water losses never change: reservoir
  evaporation / seepage (`Reservoir.annual_standing_loss`,
  `ReservoirSeepage`) and `Waterway.lossfactor` stay as before (cleared
  only on the two arcs of a signed pump + turbine pair, where the
  reversed flow would create water).  `AllowancePool` decay is a
  regulatory rule and stays.

- **Lossless mode: two opposite fuel routes are one signed flow**
  (owner decision 2026-12-19, "single flow sin pérdidas").  A
  `DieselRoute` / `FuelOilRoute` / `CoalRoute` that runs against an earlier
  route of the same class between the same two nodes is folded into that
  route's column (the `CarrierLoop` fold of the carrier conversions): the
  earlier column runs over [−fmax_back, fmax], the later one is closed, its
  freight is priced on the negative part (an envelope of |p| when either
  route has freight), and its `flow` output is the negative part of the
  signed column.  Before, the efficiency was 1 but the pair stayed two
  columns.  Batteries need no `battery_flow_mode` change: under lossless a
  same-bus battery is already one signed flow (ConverterLP), now pinned for
  every battery class (charge-source rows, both commitment models,
  `source_generator` kept as two exchanges at 100 %).

- **strata: natural range weights, the subset is never drier than the
  list and as close as possible to its energy; weights are no longer
  moved** (owner rule 2026-12-18, `aperture_selection_mode = strata` and
  `strata_probability`).  Each range keeps the probability it covers
  as its weight, with no rescaling.  It is represented by its median
  aperture, not by the quantile point, so an end range's weight no
  longer sits on the driest (or the wettest) hydrology.  When the
  medians are drier than the whole list, representatives move to wetter
  apertures inside their own ranges, choosing the combination that
  reaches the list's expected inflow energy with the least excess.  The
  old rule put the dry range's weight (about 3.5/18 with 5 points of 18)
  on the driest aperture and then moved weights to match the mean, which
  made a 5-point level effectively drier than a 9-point one.  Its cuts
  overestimated the future cost: the uninodal LB was above the transport
  UB in the daily cascade.  The wettest and the driest are no longer
  always included, and 3 ⊂ 5 ⊂ 9 nesting no longer holds in general.

- **SDDP simulation check: LB above UB is a warning.**  When the
  simulation upper bound falls below the last training lower bound,
  `simulation_ub_check = warn_and_unconverge` no longer reports the run
  as not converged (`solver_status.json` keeps `converged: true`); it
  warns.  Owner rule 2026-12-18: LB > UB never stops a run nor marks it
  invalid.  A simulation UB above the training UB still unconverges.
- **SDDP stationary stop: the UB-LB gap is no longer a criterion.**
  Owner rule 2026-12-18: the run stops when the UB stops improving and
  the LB is moderately stationary; the goal is to minimise the UB.  The
  stationary stop of a daily case (ΔUB 0.48 %, ΔLB 0.33 %, best UB flat)
  was refused because its window-mean gap of 5.36 % was above
  `stationary_gap_ceiling` (2 %), so it would have iterated to
  `max_iterations` (about 12 hours).  A positive gap no longer blocks the
  stop, and a negative one (LB above UB) neither, unless the opt-in
  `stationary_gap_floor` (off by default) is set.  A non-gap guard keeps
  an LB frozen at exactly 0 under a non-zero UB (no cut has ever bound
  the future cost) from stopping the run.  A sampled forward pass still
  needs `stationary_window` own UB samples.
- **SDDP logs name the last iteration's solution.**  The
  `max_iterations` / stop-request warnings said "returning best
  solution"; the run returns and saves the last iteration's policy,
  cuts and outputs, and now says so.

- **Only a conclusive infeasibility proof shortens the LP fallback
  cycle** (`LinearInterface::initial_solve` / `resolve`, every caller):
  the early stop (at once under `confirm_infeasibility = false`, the SDDP
  forward pass; after one confirming algorithm otherwise) counted any
  status 2, including ambiguous verdicts — Gurobi / MindOpt
  `INF_OR_UNBD` and cuOpt (tolerance-based PDLP detection, its
  `UNBOUNDED_OR_INFEASIBLE` reported as infeasible).  Those now keep the
  whole cycle; a proof from HiGHS, CPLEX, Gurobi, MindOpt, CLP / CBC or
  SCIP still ends it (`infeasibility_verdict.hpp`).  Limits, unknown and
  numerical-error results were never treated as proofs.
- **SDDP concurrency / bookkeeping fixes found during the SDDP split.**
  (1) `solve_apertures_for_phase` joins every aperture chunk task before
  a chunk failure propagates (`FutureJoinGuard`, `work_pool.hpp`): the
  tasks capture the function's locals by reference and a mid-collection
  rethrow was a use-after-scope; the inline submit fallback now stores a
  task exception in its future.  (2) The phase-synchronized backward pass
  (cut sharing) honours stop requests at the next phase barrier and
  treats a `Cancelled` step as a cooperative stop, like the per-scene
  path.  (3) It counts `scenes_done` once per scene, not per (scene,
  phase) step.  (4) `one_phi` / `exchangeable` shared cuts go through
  the cut coefficient filter like `multicut`.  (5) The per-cell aperture
  line reports failed apertures kept by a substitute cut as `valued`,
  not `feasible`.  (6) Several async / cut-save / synchronized-backward
  log lines print iteration, scene and phase uids instead of raw
  indices.
- **SDDP async path (`max_async_spread > 0`) stops by the synchronous
  rule.**  One shared stop predicate (`decide_iteration_stop` /
  `convergence_stop`, per-scene form `evaluate_scene_gap_check`) decides
  both paths for the same options.  Before, the async path stopped a
  scene on its own gap (and the run once every scene had) also with
  bound stationarity on and under the nested mean-CVaR, where the sync
  path never stops on the gap; ran the aggregate stationary / stateless
  check only when `stationary_tol > 0` and `stationary_window > 0`; had
  no statistical CI test; and its all-scenes-converged gate ignored
  `aperture_drop_tolerance` (the per-scene gate now applies it to the
  scene's own aperture solves, `ApertureDropTracker::
  scene_solves_in_iteration`).  A negative gap (LB above UB from foreign
  or hot-start cuts) never triggers nor blocks a stop on either path;
  the async path now also emits the sync negative-gap warnings
  (`finalize_iteration_result`).  Bug fix, no option.
- **SDDP numerical infeasibility: real-cost elastic accept
  (NUMERICAL_ACCEPT) replaces the forward cold re-solve.**  A forward
  phase the solver declares infeasible whose elastic repair V_unit (unit
  cut units) is within the floor `max(c·eps·|rhs|, k·feasible_eps)`
  (c = `forward_roundoff_factor`, k = `forward_tolerance_factor`; names
  kept, they now also govern the backward apertures) no longer gets one
  cold re-solve at the elastic state (TOLERANCE_ACCEPT), which, declared
  infeasible again, fell into the fcut / no-progress path and declared a
  feasible scene infeasible.  The real-cost elastic clone
  (`elastic_value_solve`, original costs + priced state slacks) is solved
  once and its solution installed as the phase's
  (`LinearInterface::install_solution`: primal, row duals, reduced costs
  c − Aᵀy, objective without the repair); no fcut, no backtrack, no
  algorithm retry.  A backward aperture within the same floor gets no
  feasibility cut even when its cut would not be null: it is valued by
  the same real-cost solve (shared helper `elastic_accept_solve`,
  `sddp_elastic_accept.hpp`).  Logged as `NUMERICAL_ACCEPT` with V_unit,
  floor and |rhs|; the iteration line shows
  `numerical_accepted=<n> (forward) <m> (apertures)` (sync and async)
  instead of `tolerance_accepted=`, also in
  `SDDPIterationResult::{forward,aperture}_numerical_accepts`.  Test hook
  `SDDPMethod::set_forward_infeasibility_injector`.
- **SDDP: an aperture no feasibility cut can recover is valued by the
  real-cost elastic cut under every `aperture_failure_value`.**  With
  feasibility cuts active, a failed aperture that is past the soft window
  with no cut built (null cut, repeat cap, unbuildable), or timed out /
  abandoned / non-optimal, took the `wettest` transfer (default) or was
  dropped; the real-cost elastic value cut fired only under
  `aperture_failure_value = elastic`.  It is now always valued by that
  cut (`sddp_aperture_unrecoverable`); `wettest` / `stale` /
  `drop_weighting` remain the fill while feasibility cuts are in
  progress, or when the elastic solve fails.
- **SDDP null aperture feasibility cut valued at the aperture's real
  cost.** When the elastic feasibility cut of an infeasible backward
  aperture came out null (trial at its box edge, or a repair V that is
  only solver roundoff), the aperture was valued by the Phase-1 cut
  `L + V1 + g(x - x̂)`: V1 carries no operating cost, so a numerically
  feasible aperture entered the expected cut at about the alpha floor
  (valid, biased low, slow LB).  It is now valued by the optimality cut
  of the priced elastic solve (`build_aperture_elastic_value_cut`:
  original objective kept, state slacks priced at the elastic energy
  value), which equals its true cost when V is ~0; the Phase-1 cut is
  only a logged fallback.  Null cuts within the forward tolerance floor
  are logged as NUMERICAL_ACCEPT.
- **SDDP aperture backward pass: a stop request is `Cancelled`**, not
  `SolverError` (it was logged as a failed backward pass and flagged as
  a feasibility issue).
- **Async SDDP iterations report `upper_bound_net`** (and
  `agreement_rewards`); they were always 0 in solver_status.json.
- **MIP start: the dive's repair sub-MIP gets time for its root LP.**
  Unset `mip_start.dive.sub_mip_time_limit` now means max(120 s,
  4 × the LP relaxation solve time) instead of a fixed 120 s.  The
  sub-MIP's root LP is the relaxation with most integers fixed, about as
  costly on a network UC: on a national day the
  relaxation alone took longer than 120 s and both sub-MIPs spent nearly
  all of their limit in the root LP, so they could never return a start.  An
  explicit limit is kept; the log line and `MipStartReport` carry the
  limit used and the relaxation time.

- Sanitizer builds link again: `gtoptAcpfAllocCheck` (ctest
  `gtopt_core.acpf_zero_alloc`) replaces the global `operator new` to
  count allocations, which collided with the one the ThreadSanitizer /
  AddressSanitizer runtime defines (duplicate symbol), so the nightly
  TSan stage never ran.  The check is now skipped (configure status
  message) when `USE_SANITIZER` contains Address, Memory, Thread or Leak;
  it still runs in every other build.
- The algorithm fallback cycle stops once a second, different algorithm
  (presolve off) confirms that an LP is infeasible: an infeasible SDDP
  clone took three solves (barrier, dual, primal) for one verdict, now
  two; the confirming solve still rules out a numerical verdict.  The
  SDDP forward pass skips the confirmation (`SolverOptions::
  confirm_infeasibility`, internal) where its elastic tolerance accept
  runs: a numerically zero elastic repair is accepted as feasible
  (`TOLERANCE_ACCEPT`), a better test than a second algorithm, so a
  proven infeasible forward phase takes one solve before the elastic
  filter.  `forward_tolerance_factor = forward_roundoff_factor = 0`
  restores the confirmation there.
- The cut audit oracle's LP solves log as "SDDP cut oracle", not under the
  forward pass's tag, and its summary line counts the sampled states with
  an infeasible future and the rows no state could check.
- **`gtopt-daily build --base pcp` ignored `--phase0-inflows pcp`**: the
  PCP hourly inflows were overlaid only on the `--base plp` path; the PCP
  week kept the PLP inflows without a warning.
- **`saldarriaga` compressor fuel is exact.**  The fuel was only bounded
  below, so at a negative gas value (or bus price, with an electric drive)
  a station burned up to its rating without moving gas.  It is now the
  maximum of 0 and its planes, with one binary per plane and block.
- **Seeded SDDP forward solves are reproducible again.**  Under
  `forward_param_profile = main`, a forward solve with a seed basis whose
  method is left to the solver (and no `param_file`) now runs dual
  simplex.  CPLEX automatic with more than one thread is the concurrent
  optimizer, whose winner depends on the machine load in the default
  opportunistic parallel mode: the upper bound of a synchronous run moved
  by a few ulps from run to run once the aperture wetness index made the
  backward seed the wettest aperture's basis.
- **The simulation of a deterministic aperture level runs on its
  hydrology.**  Under `forward_sampling_mode = apertures`, a phase with
  one drawable aperture (a one-scenario Benders level such as the
  cascade's `forward_scenes = 1` L0 with `num_apertures = 1`) trained on
  that aperture's inflows, but the simulation pass went back to the
  scene's own inflows, so a last level of that kind simulated another
  model (on the CEN daily case: +21.6 % over the training UB and an
  elastic step at phase 8).  The simulation now keeps the aperture; with
  two or more drawable apertures it still keeps each scene's own data.
- plexos2gtopt: a PLEXOS `Penalty Price` written as a literal 0 is a free
  slack (`penalty_mode: soft, penalty: 0`), no longer a hard row.
- Build: a CPM source-cache entry left without a checkout by an interrupted
  fetch (empty index, CPM "is dirty", e.g. `target gtopt-lu::gtlu not found`)
  is now moved aside to `<entry>.incomplete-<timestamp>` at configure, under
  CPM's own lock, so it is fetched again (`cmake_local/CpmCacheGuard.cmake`,
  `-DGTOPT_CPM_CACHE_GUARD=OFF` to disable).
- **opendss2gtopt per-phase capacitors**: a 3-phase wye bank split
  per phase kept its line-to-line kV rating, so
  `finalize_capacitor_ratings` referred each phase unit to kV/√3 a
  second time and wrote a third of its kvar (IEEE 13: 67 instead of
  200 kvar per phase at bus 675).  The split now rates the phase unit
  at kV/√3.
- **`gtopt --solvers` can no longer hang on a solver-validation child**
  (#1219).  Each solver plugin is probed in a forked child.  A parent
  thread writing to the console at the moment of the fork left spdlog's
  process-wide console lock held in the child, and the child's first log
  line blocked on it for good: `gtopt --solvers` waited 5 days.  The
  child now points every logger it can reach (the default, every
  registered logger and the retired defaults) at a fresh lock-free
  stderr sink before running any code that may log.  The parent's wait
  stays bounded: a child that has not answered after 60 s is killed, its
  solver is reported as "validation timed out" and `--solvers` goes on.
  The new `GTOPT_SOLVER_PROBE_TIMEOUT` (seconds) changes that bound.
- **A sampled SDDP forward pass no longer stops on one lucky UB sample.**
  With `forward_sampling_mode = apertures` (two or more drawable
  apertures) or `resampled` (two or more scenes) each iteration's UB is a
  sample.  The stationary stop now compares the window mean of the last
  `stationary_window` own UB samples with `stationary_gap_ceiling`, an
  unset `stationary_ub_best_filter` is `clean` (a sample below the LB is
  no best UB) and, under `convergence_mode = statistical`, the CI test
  must hold too.  A persistent forward pass is unchanged.  PSR Brazil GEP
  south 2036 had stopped on a 0.89 % sample gap with the window at
  0.9–12.8 %.  Runs with a sampled forward pass, including cascade levels
  with `forward_scenes` and more than one aperture, can iterate longer.
- **`Line.tcost` paid for the reverse flow.**  On a line with one signed
  flow column (no losses, or `tangent_signed_flow`) the cost was
  `tcost * f`, a credit when the flow runs from `bus_b` to `bus_a`.  It is
  now `tcost * |f|`, one envelope column and two rows per block, only where
  `tcost > 0`.  Objectives of cases with `tcost` on such lines change.
- **Pump load was a free sink**: the conversion row of `Pump` was
  `rate · flow ≤ load`, so at a negative price the load took power without
  moving water.  It is an equality now; a load with a floor, a served-energy
  credit or a stepwise failure curve keeps the inequality.
- **plp2gtopt cascade**: the levels without line losses (`transport`,
  `full_network_lossless`, `reduced_*`) now set `line_losses_override`.
  Lines with their own `use_line_losses = true` kept their losses before,
  so the verification level was not lossless.
- **gtopt_daily `--base pcp`**: the gas / LNG tanks of the PCP week are
  kept (their units burned paid gas without a limit), the fuel is no
  longer charged twice after the week (the PLP `gcost` already holds it)
  and the weekly `Fuel.max_offtake` is split over the days instead of
  applying to each one.  `--no-commitments` works there too.
- **cuOpt vertex check no longer demotes valid vertices** (#1214 H8).
  The check behind `GTOPT_CUOPT_VERTEX_CHECK=demote` (the default, run on
  every OPTIMAL cuOpt LP with crossover) now judges feasibility at the
  solve's own `feasible_eps` (floor 1e-7) instead of a fixed 1e-6, and a
  robust re-solve (`engage_robust_solve`, tolerances loosened to 1e-4)
  only warns; equality rows and fixed columns never count as interior,
  so a basic solution whose equality residuals exceed the roundoff floor
  (kappa(B) >~ 1e3) is a vertex again; c^T x and the row activities are
  summed with Neumaier compensation in long double, so cancellation in a
  large LP no longer reads as an objective mismatch.
- **cuOpt's LP fallback reaches barrier** (#1214).  cuOpt runs
  `default`, `dual` and `primal` all as dual simplex, so the fallback
  cycle `default -> dual -> primal` (`max_fallbacks = 2`) re-ran the
  method that had just failed and never tried barrier.  Backends now
  report the method they really run (`SolverBackend::native_lp_algo`,
  plugin ABI 25) and the cycle skips a step that would repeat it: on
  cuOpt a failed default solve falls back to barrier, then dual simplex.
- **AC Newton: the dense LU fallback solves the original mismatch**
  (#1214).  A sparse solve that overflowed left its non-finite x in the
  mismatch vector, and the dense fallback then "solved" that.  The
  mismatch is kept for the fallback; the dense LU rejects a pivot below
  `n * eps * max|J|` (was an absolute 1e-300), a NaN / Inf in J and a
  non-finite solution; a refactor that failed on a NaN / Inf in J
  (`invalid_value`) is no longer re-pivoted.
- **HiGHS: `mip_feasibility_tolerance` no longer leaks between solves**
  (#1214).  It was missing from the `reset_native_params` list, so an
  `integrality_tolerance = 1e-9` of one solve stayed on every later solve
  of the same backend; it is reset to the HiGHS default like the other
  bundle options.
- **Row-max equilibration of a row with a subnormal maximum** (#1214).
  `equilibrate_row_in_place` and `apply_row_max_equilibration` multiplied
  by `1 / max|a|`, which overflows to Inf when the row maximum is below
  ~5.56e-309: the row became Inf / NaN and the bulk routine returned a
  row scale of 0.  Such a row now divides directly; other rows keep the
  reciprocal multiply, bit for bit.
- **A carrier-linked unit with a priced Fuel is rejected.**  A diesel /
  fuel-oil / coal / firewood generator link pays the fuel on its supplies
  and routes; a priced `Generator.fuel` added `price · heat_rate` again on
  the dispatch column (only a warning), and a priced `fuel_per_block` fuel
  was not checked at all.  Both are now validation errors (a file-backed
  `fuel_per_block` is warned).
- **Emission single counting is per pollutant and per zone.**  A
  generator's own CO₂ source in one zone dropped its carrier link's CO₂
  in every zone, and any own source (a NOx-only one) or any Fuel factor
  dropped the automatic CO₂ of an LNG tank-fed plant or a gas turbine.
  A link / LNG / gas-turbine CO₂ source is now left out only of the zones
  where the unit already has a CO₂ source (and, for a gas turbine, when
  its Fuel has a CO₂ factor).
- **A coal grade with a partial emission table no longer zeroes the
  other pollutants.**  A `CoalGrade.emission_factors` table replaced the
  link `fuel`'s table whole: a grade listing only SO₂ burned 0 CO₂ (no
  carbon price, no `EmissionZone.cap` use) and a link's upstream CH₄ was
  lost beside a grade's CO₂.  Factors are now resolved per pollutant:
  the grade's when it lists it, else the link fuel's.  New e2e case
  `coal_partial_emissions`.
- The "reserve terms that build no column" UserConstraint warning now
  follows what the LP builds: a standalone provision (no
  `reserve_zones`) does build its columns (no false warning), and a
  provision factor that is not > 0 in any block builds none (it was
  reported as wired).
- `ReserveZone.urcost` / `drcost` (and the `reserve_shortage_cost`
  fallback) are rejected when negative: a fixed requirement was then left
  100 % unmet on purpose, and a plane requirement (`urreq_planes`) was
  unbounded.  Inline values fail validation, file-backed ones and the
  fallback fail the build.
- **Corrective window recourse (`contingency_corrective_minutes > 0`).**
  The ramp cap used `ramp · τ/60` even in blocks shorter than τ (a
  5-minute block moved by 15 minutes of ramp); it is now
  `ramp · min(block hours, τ/60)`.  Only the first active Commitment of a
  unit was read; the tightest ramp of all of them applies.  Offline
  (cold) reserve was delivered through the online ramp with no start-up
  limit; it is now capped by `Commitment.startup_ramp` and kept out of
  the ramp row.
- Corrective N-1 threw `std::out_of_range` when a bus was inactive in a
  stage (it has no balance row); such buses now get no post-outage KCL
  row and no `security_prices` record.
- **`contingency_islanding = "shed"` works with a corrective window and
  islands with surplus.**  With `contingency_corrective_minutes > 0` an
  islanding outage was skipped like `skip` (no island balance, no `ps`);
  it now builds the per-island post-window KCL and skips only the
  immediate STE check of that outage (warning).  An island whose
  must-run output exceeds its load made the LP infeasible (only a
  deficit slack): a new `island_spill` slack absorbs it, priced at
  `demand_fail_cost` (free under `allow_oversupply`).
- **Corrective N-1 honours `Generator.lossfactor` / `Demand.lossfactor`.**
  The post-outage KCL used ±1 where the base balance has `1 − lossfactor`
  (generators) and `1 + lossfactor` (loads), and the immediate STE check
  shifted the full `p_h` of a tripped unit instead of its injection
  `(1 − lossfactor)·p_h`: post-outage flows, recourse and `ps` / `pe`
  were computed on a balance inconsistent with the base one.
- **Demand reserve and corrective N-1 use the whole served load.**
  `ReserveProvision.demand` and the post-outage KCL of
  `contingency_mode = "corrective"` read only the first load column: under
  `demand_fail_rhs_shift` (column `served − lmax`) the up offer was forced
  to 0 (infeasible with `urmin`), the down offer reached `2·lmax − served`
  and the KCL injected a phantom `lmax`; with `fail_segments` the tranches
  2..K were dropped; a `forced` demand offered up reserve.  Rows now use
  `served = Σ tranches (+ lmax)`: `r_up ≤ served − floor`,
  `r_dn ≤ lmax − served` (post-clamp `lmax`), the Option C offset on the
  KCL right-hand side, and the redispatch report prints the served load.
  The Option C single-tranche column also keeps the `lmin` floor.
- **`$GTOPT_NAMING_DIALECTS_FILE` honours `--sandbox-root`.**  The
  naming-dialects override was opened unchecked; under a path sandbox a
  file outside it is now refused (warning, compiled-in dictionary kept).
  Found by the secure-mode options fuzz.
- Python tools: a `%` in a `.gtopt.conf` value raised
  InterpolationSyntaxError; a bad-typed `[plp2gtopt]` value killed even
  `plp2gtopt --help`, and `cenpmax_check = false` read as true (now
  warned and defaulted, with booleans read properly);
  `GTOPT_CHECK_WORKERS=abc` raised ValueError (now warned and ignored).
- `run_gtopt`: an `options` block (or sub-block) that is not a JSON object
  crashed with AttributeError.
- Range checks with a clean exit 2: `pp2gtopt --block-hours 0`
  (ZeroDivisionError), `cen2gtopt` `--workers 0` and `--pause inf/-1`,
  `run_gtopt -t -1` (was written into the case).
- `--from-state` no longer copies unknown keys of the state file onto
  the parsed arguments; they are reported and dropped.
- Docs: the `[run_gtopt]` `.gtopt.conf` section was documented but is
  never read; removed from the docs.
- **SDDP multicut + `forward_sampling_mode = "resampled"` keeps the
  own-data cut on `varphi_s`** (#1113).  When the forward pass
  drew another scene `r`, the cell only cut `varphi_r`, so on identical
  scenes `varphi_s` was left uncut at its own trial state and the lower
  bound undershot the persistent one.  A foreign draw now builds both
  the own-data cut on `varphi_s` and the drawn cut on `varphi_r`
  (rescaled `p_r / p_s`); other cut-sharing modes rebuild one cut at the
  scene's own data.
- **SDDP warns when a barrier forward pass cannot read the cross-pass
  seed basis** (#1108).  With `forward_param_profile = "main"`
  (the default) and a barrier `forward_solver_options.algorithm`,
  `basis_cross_mode` seeds were installed but ignored while the summary
  still counted them as seeded; the run now warns once at start and
  reports them separately as "seed unused by barrier".
- **`validate_planning` `aperture_order_check` ranks file-backed
  inflows** (#1124).  It reads the per-scenario discharge tables
  (`Flow/discharge.parquet` / `.csv` / `.zst`, what every converter
  writes) once each, with the bound check's reader and path guards, and
  ranks the apertures by per-phase inflow energy across inline and file
  inflows together; an aperture sourced from `aperture_directory` is
  scored from that data, as in the backward pass.  Converted cases (the
  gtopt_upme_e12 kind) were never checked before: the check only warned
  that it could not verify.  That warning now remains only when scoring
  is impossible, and names the reason (missing or unreadable table,
  refused path, an inflow or source scenario absent from its table, an
  out-of-range index, no scenario-varying inflow).  With the check `off`
  or no aperture sub-selection nothing is read.
- **LP build rejects an empty stage block span** up front instead of
  failing later, and `FlowRightLP` reads flow columns through
  `flow_cols_at()`.
- **`plexos2gtopt` hard-UC list (`PLEXOS-HARD`) no longer re-activates
  an explicit `Include in ST Schedule = 0`** (#1130):
  constraints disabled by untagged `0` rows for every applicable date
  stay off, with a warning naming the constraint.
- **`run_gtopt` no longer merges plugin RUNPATHs into
  `LD_LIBRARY_PATH`** (#1114).  One plugin's directory (e.g. a
  stale `libhighs.so.1` next to a commercial plugin) could shadow
  another plugin's own dependency; each plugin's RUNPATH now applies
  only when `gtopt` loads that plugin.
- **`install.sh --from-source` source cache survives recreated tags and
  other repository URLs** (#1119): it fetches from the requested
  URL with `--force --tags` and keeps a separate default cache directory
  per `--repo` URL.
- **LinDistFlow boundary band: distribution heads can export (#1044).**
  Under `ldf_boundary_q = "pf_band"` a boundary branch with a signed
  flow column (lossless, `tangent_signed_flow`) had rows `Q ≤ k·P_in`,
  `−Q ≤ k·P_in`, which force `P_in ≥ 0`: a head could never export, so
  the MV CMg dropped to ~0 USD/MWh and local PMGD output was curtailed.
  The band now splits the flow into import / export `p⁺`, `p⁻ ≥ 0` (new
  `Line.bndpin` columns for a signed flow, the existing P⁺ / P⁻
  otherwise): `−k_cap·p⁺ − k_e·p⁻ ≤ Q_in ≤ k_ind·p⁺ + k_e·p⁻`.  New
  model options: `ldf_boundary_export_q` (`free` default: export Q
  bounded by the MVA polygon only; `band`: the symmetric band),
  `ldf_boundary_pf_ind` / `ldf_boundary_pf_cap` (asymmetric import band,
  default `ldf_boundary_pf`; NTSyCS 2026 Art. 5-18 below 30 kV: 0.93 /
  0.96) and `ldf_boundary_export_guard` (default `true`: one import /
  export binary per rated boundary branch and block, `p⁺ ≤ R⁺·z`,
  `p⁻ ≤ R⁻·(1 − z)`, because the band is not convex and its LP
  relaxation can be voided by raising p⁺ and p⁻ together; a cost on
  p⁺ + p⁻ does not fix that).  **Cases with a rated `pf_band` boundary
  therefore become MIPs.**  An unrated boundary branch keeps the old LP
  (warning).  `ldf_boundary_export_q = band` with
  `ldf_boundary_export_guard = false` restores the old LP of a
  directional-flow branch.
- LinDistFlow AC check on several radial islands, each with its own
  reference bus (#910): the AC power flow runs from one slack and reached
  one island only.  `ldf_ac_check = slp` fed the other islands' NaN AC
  terms into the LP (an `LP_VALIDATION NaN rhs` re-solve that still
  exited 0); it now stops with an error naming the slack and a bus off its
  island (exit code non-zero).  `report` checks the slack's island as
  before and warns how many buses it left unchecked.  Per-island checking
  is not implemented yet: split such a case into one case per island.
- The N-1 contingency check no longer fails a run in `report` mode on a
  series-compensated (negative series reactance) branch (#1129; IEEE 300
  `l1201_120_179`).  The LODF screening does not support such a branch:
  the blocks it is in service in are now skipped with a warning, counted
  in the new `unscreened_blocks` column of `contingency_summary_*.csv`,
  and the summary reports `converged = 0`.  `preventive` mode still stops
  with an error (it cannot secure the dispatch unscreened), now pointing
  to `report`.
- SDDP `cut_sharing_mode = one_phi | exchangeable`: the input
  exchangeability check (`exchangeability_check = input | both`, the
  default) accepted scenes with equal input whose LP coefficients are
  re-linearised at each scene's own trial state (#1006): a volume-dependent
  `ReservoirProductionFactor` (`production_factor_mode` not `fixed`), or a
  `ReservoirSeepage` / `ReservoirDischargeLimit` curve of two or more
  segments.  Their LPs drift apart during the run, and shared cuts were
  invalid (CL-BO S2_A2_150_g650: 1 428 of 20 283 shared cuts violated,
  a spurious +54 % LB jump).  `one_phi` is now a validation error naming
  the elements; `exchangeable` gives every scene its own group (no cut
  shared) with a warning.
- A monolithic MIP stopped at a time / node / solution limit with a
  feasible incumbent keeps that incumbent (#1131).  Before, the scene
  returned at once: the end-of-run output checks (contingency report, AC
  check, LinDistFlow AC check, AC-OPF) were skipped and the "PARTIAL
  output" wrote 0 files, because the write-out only accepted proven-optimal
  cells.  Now the checks run on the incumbent, its primal is written, and
  the run still exits 1 (manifest status `partial`).  An unpolished
  incumbent (`mip_polish = false`, or a failed fixed LP) has no duals:
  the dual outputs are skipped, and `solution.csv` reports the new status
  `6` / `limit_incumbent`.  Gas SLP and the reserve-market settlement,
  which re-solve or need duals, are skipped on such a cell.
- **Important — rerun 1.4.0 resampled studies:** resampled forward
  sampling in 1.4.0 put the drawn realization's cut on the driver's own
  column (none / exchangeable / one_phi / multicut); 1.4.0 resampled
  bounds and policies are invalid and must be rerun (#1113).
- SDDP resampled multicut: when the own-data re-solve of a drawn cell
  succeeded and the drawn re-solve then failed, the drawn cut on
  `varphi_r` was built from the scene's own data; it is now dropped.  The
  aperture-fallback cut of a drawn cell (resampled / apertures forward
  sampling) is dropped too without a successful re-solve at the scene's
  own data.  Dropped cuts are counted per iteration
  (`foreign_cuts_dropped`, INFO line), and `resampled` with
  `backward_resolve_target = false` warns at start-up (it drops about
  (N-1)/N of the cuts).
- SDDP warns at start-up when `resampled` (multicut) or `apertures`
  forward sampling runs on scenes that differ in scenario data the
  re-draw does not rewrite (`Generator.gcost`, DLR weather, line status
  cost): the drawn realization is a hybrid.
- `FutureCost.cuts_file = x.csv` with only `x.csv.zst` on disk loads in
  SDDP and monolithic under `missing_cuts_file = error` (one shared
  resolution, once per run); the manifest written for `x.csv` is found
  for `x.csv.zst`.
- `aperture_order_check` is silent unless an SDDP / cascade run
  sub-selects apertures (0 < `num_apertures` < list length).
- `gtopt --solve-mps`: a MIP given to an LP-only solver exits 2 (usage)
  before solving, was 8; a MIP stopped at a limit reports its incumbent
  objective.
- MindOpt / SCIP solves stop on an outside stop request (SIGTERM; they
  did not poll the interrupt); a stop whose solve has not returned after
  60 s warns once, with why and how to force the exit; optional plugin
  export `gtopt_solver_interrupt_notify` (#1115).
- plp2gtopt `-M cascade` (the default; also `gtopt_daily`) writes 5 levels:
  `full_network_lossless` (full network, losses off) now runs before
  `full_network` (#1125).  `level_array` index 3 now names
  `full_network_lossless` (`full_network` moved to index 4), and the extra
  level adds `total_iter` to the global budget (~20-25 % more SDDP
  iterations).  `full_network_lossless` takes `use_kirchhoff` /
  `kirchhoff_mode` from the case (it was always Kirchhoff-on: with Kirchhoff
  off it was tighter than `full_network` and its inherited cuts
  over-tightened it, the #1107 class), and a lossless case
  (`use_line_losses = false` or `line_losses_mode = none`) keeps the 4-level
  ladder.
- `cases/lng_trailer_pgds33`: the 4 LNG trailers are 4 fixed tanks (the
  builder wrote 5, a duplicate at gas node 3); the assignment is derived
  from the parsed Table 9 storage map.  `pdftables2gtopt` is now installed
  (`pdftables2gtopt` console script), matches a damaged line / pipe /
  compressor in either orientation and fails on one that matches no
  element.  The case's goldens still hold the 5-tank run (to be refreshed).
- ameba2gtopt: an empty boolean cell takes the column default (an empty
  `connected` dropped the element, an empty `ess_intrastage_balance` turned
  off the daily cycle); an unparseable one warns.  A thermal unit with an
  unknown `fuel_name` or an empty fuel price, a candidate that cannot be
  built in the selected years, and a battery with zero availability (it
  divided by zero) now warn instead of a silent zero cost / drop.
- almeida2gtopt: a malformed inflow row other than the last one is an
  error (dropping it shifted every later month); a short last row is still
  dropped with a note.
- run_gtopt: `readelf` / `ldconfig` calls time out (30 s).  Since the plugin
  RUNPATHs are no longer exported (#1114), a dependency without its own
  RUNPATH (`libCbc` -> `libClp`) could fail to load: the directory of such
  an indirect dependency is exported again, unless it would shadow another
  plugin's RUNPATH, and an indirect dependency found nowhere is reported.
- gtopt_check_solvers corpus: `problem`, `problem_ref` and `external.path`
  of `meta.json` must stay inside their directory (absolute paths and `..`
  are rejected), and an `interrupt` case that ignores its SIGTERM is killed
  after `--kill-after` s or 600 s by default (it waited forever) and
  reported `slow_interrupt`.
- gtopt_energy_balance: a missing output stream is reported once in the
  warnings instead of being read as zeros silently (fail / elastic / load /
  eini / efin streams, which have fallbacks, stay quiet).
- plp2gtopt: a negative `--cascade-l1-uplift-pct` /
  `--cascade-l2-uplift-pct` is rejected (it silently meant "off").
- **CBC reports its own version.**  The OSI plugin returned the CLP
  version for both of its solvers, so a CBC run wrote `cbc/1.17.10` to
  `solver_status.json` and the run log while `gtopt --solvers` listed CBC
  2.10.12.  CBC has no runtime version query: `cbc` now reports the
  `CBC_VERSION` the plugin was compiled with; `clp` keeps CLP's runtime
  version.
- **Packaging a build tree with non-redistributable plugins no longer
  fails.**  `tools/release/package_linux.sh` removes every plugin outside
  its allowlist (CPLEX, Gurobi, MindOpt, SCIP, the Ipopt NLP plugin), but
  the install manifest still listed them and its refresh failed with
  `FileNotFoundError`; the dropped files now leave the manifest and
  `install-SHA256SUMS`, one line per file.  The release CI disables those
  solvers, so only local packaging hit it.
- **HiGHS's OpenBLAS no longer breaks the CLP/CBC plugin.**  HiPO's
  CBLAS-only `libopenblas.so.0` shipped next to `libhighs` shared its
  soname with the distribution OpenBLAS: on hosts whose LAPACK is
  OpenBLAS's, once HiGHS was loaded the system `liblapack.so.3` of the
  CLP/CBC plugin failed with `undefined symbol: sgetrs_N_parallel`, and
  CLP/CBC silently vanished from `gtopt --version` / `--solvers`.  OpenBLAS
  is now linked into `libhighs_extras.so` with hidden symbols and no
  `libopenblas.so.0` is installed or shipped (`tools/build_highs_hipo.sh`,
  `install.sh`, the release and sealed packages); a HiGHS prefix with the
  old layout fails `build_highs_hipo.sh --check` and must be rebuilt into
  a new prefix (`~/opt/highs-1.16.1-dse.3-b2`, the default of the new
  `HIGHS_RECIPE` in `tools/highs_pin.sh`).  The release smoke test fails
  on any "Failed to load plugin", and a new test loads every solver
  plugin alone and in every first / last order.
- **The installed GUI service imports again.**  `guiservice/CMakeLists.txt`
  did not install `gtopt_shared.output_reader` and
  `gtopt_shared.gui_security`, which the service imports at start-up:
  an installed `gtopt_gui` waited for a service that died at import.
- **Release packages carry every compiled-in licence**: the licence files
  of the CPM dependencies linked into `gtopt` (spdlog, DAW JSON Link,
  strong_type, xxHash, gtopt-lu) go to `share/doc/gtopt/third_party/` in
  the Linux tarball and the Windows zip, and packaging fails when one is
  missing.  The SBOM now lists dependencies fetched with `GIT_REPOSITORY`
  (gtopt-lu).
- Carrier generator links (diesel, fuel oil, coal, firewood): a link or
  node out of service no longer lets the unit run on free fuel — where
  the link is the unit's fuel it is pinned to 0 (`<Link>.nofuel` row);
  a coal blend node out of service no longer throws `out_of_range` (the
  other grades carry the burn).
- Carrier links count each burn once: one link per (unit, carrier) and
  no `LngTerminal` / `GasTurbine` draw active beside a carrier link
  (validation errors); a priced `Generator.fuel` on a linked unit warns
  (double fuel cost), as for LNG; the generator's own `Fuel` no longer
  emits a pollutant its link already emits, nor at all on a multi-fuel
  (`fuel_schedule`) unit; an explicit generator source wins over the
  link's; a dual LNG / diesel unit keeps its LNG CO₂.
- Validation: a link `heat_rate` must be > 0 and route `efficiency` in
  (0, 1]; a cargo whose unloading window falls outside the active blocks
  warns with the volume lost.
- e2e: a case under `cases/` without goldens fails the configure unless
  listed in `integration_test/e2e_no_golden.txt` (`fuel_oil_chain`
  never ran: its goldens are pending).  igtopt kitchen sink and the
  PAMPL checker cover the fuel-oil arrays.
- **ReserveProvision cap without factor** (#1155): `urmax` /
  `drmax` without `ur_provision_factor` / `dr_provision_factor` now
  provides at factor 1; before, the direction was silently unwired and
  contributed 0 to its zones.  An explicit factor 0 with a positive cap
  still leaves the direction unbuilt, and `validate_planning` warns.  Changes the results of inputs
  that set a cap alone (in-tree: `cases/reserve_ac_support`, whose up
  requirement is now served instead of short).
- **Flow with `discharge` and `fcost` is the priced band
  `[0, discharge]`** (#1161), as documented: the column was forced to
  `flow = discharge` whatever `fcost`.  A priced flow is a decision:
  `--lp-reduction` never folds it, SDDP apertures move only its cap, the
  reservoir `emin` ramp does not count it, an inflow `fmin_rule` refuses
  it, and gtopt2plp / gtopt2sddp / gtopt2plexos no longer export it as a
  natural inflow.  No in-tree case sets both fields.
- **Soft thermal cap priced in both directions** (#1156): the overload
  band (`tmax_normal_*` + `overload_penalty`) read its loaded quantity
  from the A→B / B→A columns, so a line with ONE signed flow column
  (lossless or unrated lossy lines under `line_losses_mode = none`,
  `tangent_signed_flow`, `piecewise_direct`) emitted no B→A overload row
  and B→A flow above `tmax_normal_ba` was free.  Every flow
  representation now prices both directions; the LP of the `flowp` /
  `flown` modes, and of any case without `overload_penalty`, is
  unchanged.
- **cuOpt: a false "Optimal" after a failed crossover is caught**
  (#1097): cuOpt can end crossover on a singular basis and still report
  OPTIMAL with the interior point.  With crossover on, every optimal LP
  result is checked against the plugin's model (vertex, feasibility,
  objective) and a failing one is demoted to a numerical error so the
  fallback chain re-solves it (`GTOPT_CUOPT_VERTEX_CHECK=demote|warn|off`,
  docs/usage.md).  The primal and reduced-cost getters no longer overrun
  n-sized buffers when PDLP + crossover returns n + m entries.
- **Expansion ceilings come from the accumulated offers** (#1152): with
  no `capmax`, a stage's `capainst` ceiling was the capacity plus that
  stage's `expcap · expmod`, so a later stage offering no build
  (`expmod = [100, 0]`) forced the first-stage build to 0 through the
  carry-forward row (Generator, Battery, every expandable element).  The
  ceiling is now the capacity plus the largest offer of the stages up to
  this one (identical for a scalar or non-decreasing `expmod`).
- **An expandable storage starts no fuller than what is built** (#1153):
  new row `eini_capacity` (`capainst ≥ eini`) on every start-level column
  of the stage; a free start began full with nothing built.  An unbuilt
  battery converter marked for expansion now uses its existing
  `power_capacity` (0 when unset) before its first expansion stage,
  instead of charging and discharging at `power_capmax` with nothing
  built.
- **Commitment data on non-chronological stages** (#1159): new
  `model_options.uc_nonchronological_data` = `warn` (default) | `error` |
  `ignore`.  A Commitment with ramps, start-up / shut-down data, min up /
  down times, start tiers / counts, `commitment_period` or
  `initial_power` on a non-chronological stage (where the per-block
  formulation ignores them) now gets one run-level warning listing the
  affected units, or fails validation with `error`; it was an info log
  only.  The relaxed-UC $v = w$ ramp bypass is documented in
  docs/unit-commitment.md §4.3.
- cuOpt: `GTOPT_CUOPT_METHOD` and a tuning-file `method` now pin the
  first solve attempt only; algorithm-fallback retries run their own
  algorithm (before, every fallback re-ran PDLP).  Each retry writes its
  own log, `<stem>.fallback<k>.log`, instead of truncating the log of the
  failure it retried.
- MIP start: a seed LP relaxation that ends without an optimum is reported
  with its real outcome and the solver status (e.g. "was not solved: the
  solver gave up (cuopt status 6 'numerical error')"), no longer always
  as "infeasible".
- **Reserve deployment energy now conserves energy.**  The expected
  deployment of a battery reserve (`Battery.reserve_energy_usage_up/down`,
  `ReserveProvision.ur/dr_energy_usage`) entered only the state of charge:
  a down provision filled the battery with energy no bus supplied, and the
  battery discharged it later (about 14 GWh a week in the CEN PCP daily
  case; BAT_DEL_DESIERTO discharged 5 600 MWh without ever charging).
  The same energy now crosses the battery's bus balance with the physical
  sign (down = withdrawal `a·r_dn`, up = injection `a·r_up`); likewise the
  gas an LNG-fed unit burns for its up deployment
  (`LngTerminal.reserve_gas_usage`) is injected at the generator's bus
  instead of vanishing from the tank.  New tests
  (`test_reserve_energy_conservation.cpp`): every reserve term of a
  storage balance row has a bus term, and the supplier's energy equals
  demand plus the storage's net gain (batteries, reservoirs, LNG).
- **`cycle_close = none` runs close as one cycle.**  The close after a
  run of `none` stages of the same phase now returns to the start of the
  run, not to the start of its last stage: `none … none equal` is one
  circular cycle (the PCP week), as documented.  `gtopt_daily
  --phase0-cycle-close week` now writes `none … none equal` and drops the
  batteries' `eini`: a storage without a state variable has no given
  start level, so the week starts free and ends where it started (was
  `le` against the start of day 7).
- A MIP that the solver proved infeasible (or unbounded), or that stopped
  at a limit holding an incumbent, no longer runs the algorithm fallback
  cycle: each fallback only changed the root-LP method and turned presolve
  off, so it re-ran the whole branch and bound to the same verdict, slower
  (two extra MIP solves per infeasible MIP with the default
  `max_fallbacks = 2`).  LPs keep the cycle (#1115).
- cuOpt plugin: `col_solution()` / `reduced_cost()` / `row_price()`
  return a buffer of the current model size (zeros when there is no
  solve, a failed solve, or rows / columns were added since the solve)
  instead of nullptr or the shorter snapshot.  `LinearInterface` reads
  them as `get_numcols()` / `get_numrows()` spans, so the MIP-start file
  replay crashed with SIGSEGV (#1095).  A failed `cuOptSolve`
  now logs cuOpt's error string.
- cuOpt: LPs run without presolve on cuOpt < 26.12 and with PSLP from
  26.12 on (MIPs keep cuOpt's default).  cuOpt 26.10.1's PSLP drops a row
  that is infeasible at its implied bounds and reports the LP optimal
  (`cases/lng_econ_room_hard_infeasible`: "Optimal" 5520000 where HiGHS
  and CPLEX say infeasible), which would hide infeasible phases from
  SDDP's feasibility path; PAPILO is not used because PDLP + crossover
  crashes under it (#1082).  A non-zero `presolve` in `cuopt.cfg` /
  `cuopt.prm` no longer undoes this policy: for an LP it is ignored
  (warned once) whenever the policy runs presolve off (cuOpt < 26.12,
  26.12.0 pre-releases, and a lone-barrier LP on >= 26.12, whose barrier
  returns the vertex only without presolve); `presolve 0` and MIPs pass.
- cuOpt: a 26.12.0 pre-release (the `26.12.0a*` nightlies, which
  `cuOptGetVersion` reports as plain 26.12.0) is gated as 26.11: no PSLP
  presolve and no lone-barrier vertex path.  The version is read from
  the wheel's `VERSION` file next to the loaded library; no readable or
  matching file means a final release.
- cuOpt: deleting rows or columns after a solve invalidates the cached
  solution.  `delete_rows` followed by `add_rows` of the same count
  returned the previous duals on other rows, both from the getters and as
  the warm start; any add or delete now makes the getters return zeros
  until the next solve, and the cached duals are compacted with the
  deleted rows so the warm start stays aligned.
- cuOpt: gtopt's LP algorithm now maps as named: default and `dual` run
  dual simplex (was concurrent), `barrier` runs cuOpt's barrier (was
  concurrent; on a WSL2 host with cuOpt < 26.12 it stays concurrent, warned
  once, because that barrier hangs in cuStreamSynchronize there; on cuOpt
  >= 26.12 a lone-barrier LP runs without presolve, the only setting whose
  result is the exact vertex), `primal` runs dual simplex with a notice (cuOpt has no
  primal simplex).  When barrier wins the concurrent race with crossover
  on, cuOpt returns the barrier interior point (bat_single_flow_118: 1e-6
  relative above HiGHS / CPLEX with PSLP presolve, 4.5e-5 without; cuOpt
  26.10.1 and upstream 26.12 alike), not the vertex that duals and cuts
  need.  Concurrent stays available through `method` in `cuopt.prm` or
  `GTOPT_CUOPT_METHOD`; the plugin warns once whenever barrier produced an
  LP result with crossover requested (#1093).
- A UserConstraint term `reserve_provision(X).up` / `.dn` whose
  provision builds no LP column (none of its reserve zones has a
  requirement in that direction, or the direction is not wired) counted
  as 0 with only an INFO line, so the case could be infeasible with no
  hint.  `validate_planning` now logs ONE warning per run (family
  `user_constraint_reserve_terms`): the number of affected constraints,
  the first five with their dropped terms and reasons, and the
  constraints that lose every reserve term.  A zone requirement of 0
  (`urreq: 0`) is enough to build the columns (#1178).
- A LineCommitment on a non-chronological stage built nothing (no
  status column, no capacity gating, no KVL disjunction; `fixed_status`,
  `must_run` and the costs ignored) with no log line: the line simply
  stayed closed.  `model_options.uc_nonchronological_data` now covers it:
  `warn` (default) logs one warning per run with the count and the first
  five LineCommitments, `error` rejects the case, `ignore` is silent.
  The LP is unchanged (#1181).
- The PlanningLP initial build no longer waits in silence while the work
  pool's memory / CPU gates and paced growth hold its tasks back (it
  looked like a hang for 15-45 min under load).  It logs, at INFO, one
  "pool grew to N workers after T s" line when the first task runs,
  a progress line about every 60 s while tasks are still queued (done /
  running / pending, workers / ceiling, free memory, process RSS and its
  budget, CPU load and the gates that held work back), and one final
  line if the pool grew later.  Fast builds log nothing new (#1196).
- The INFO note "Commitment '...': non-chronological stage N uses the
  per-block formulation" is logged once per process instead of once per
  rebuilt LP (11M lines in one daily run); later occurrences are counted
  and the count is logged at 1000, 10000, ...  The run-level warning of
  `model_options.uc_nonchronological_data` still lists every affected
  commitment (#1200).
- Cascade level output directories are portable (#988): the level name
  is turned into a valid file name on every platform (characters such as
  `" < > : | ? *`, control and non-ASCII bytes become `_`; trailing dots
  and spaces dropped; Windows device names prefixed with `_`; empty
  falls back to `level_<index>`; a case-insensitive clash gets
  `_<index>`).  Such names are no longer rejected on Windows.  A level
  named `L0 "q"` now writes to `L0 _q_/` on POSIX too (was `L0 "q"/`);
  names that were already valid keep their directory.
- **`--check-options` of the Python tools now rejects what the run
  rejects**: the IEEE DataPort converters, `almeida2gtopt` and
  `ameba2gtopt` range-check their options (`--subperiods 5`,
  `--loss-segments 0`, `--hours 0`, `--contingency-minutes -5`,
  `--start-month 13`, `--discount-rate -1`, `--demand-loss-allowance 1`
  gave rc 0), and `nan` / `inf` are refused by `--scale-objective`,
  `--demand-fail-cost` and the converters' own numeric options (rc 2
  naming the option).  The flag is also accepted after a subcommand
  (`ameba2gtopt convert ... --check-options` was an error in every tool
  with subcommands), shows the `--legacy-profile` toggles and the
  `--from-state` reload of `plp2gtopt`, `plexos2gtopt`, `almeida2gtopt`
  and `ameba2gtopt`, and in `run_gtopt` shows the solver from
  `$GTOPT_SOLVER` and has gtopt validate the arguments after `--`.
- `ercsv2gtopt`: a CSV row with more fields than its header is an error
  naming the file and line (was an `AttributeError` traceback); `--hours
  0` is no longer ignored, a simulation `T <= 0` is an error (it wrote an
  empty `block_array` with `count_block: -1`), and `nan` / `inf` table
  values are refused.
- `ameba2gtopt`: a discount rate <= -1 is an error (division by zero or
  complex discount factors); an empty `stages.csv` or a corrupt `.zip`
  is a clean error; Latin-1 tables keep their accents (`José` was read
  as `Jos`) and two names that clean to the same one are an error; empty
  or non-finite series values are refused, and the writer never emits a
  NaN / inf into the planning JSON or the Parquet tables.
- `almeida2gtopt`: `nan` / `inf` in the system and inflow files are
  refused.
- `pdftables2gtopt`: a missing or corrupt input, a failing or slow
  `pdftotext` and unparsable tables give rc 2 with one error line
  instead of a traceback.
- `plexos2gtopt`: an `Include in ST Schedule = 0` tagged with the
  active scenario keeps the constraint off even when it is in the
  PLEXOS-HARD list (only untagged zeros counted as explicit).
- `pbcep2gtopt`: a plant of several units commits each unit
  (`<plant>_u<k>`) instead of all of them with one status; the reserve is
  limited to the 5-min ramp (`--reserve-minutes`) and to two hours of
  stored energy; `--noload-co2` prices the CO₂ of the no-load heat (off:
  the paper charges CO₂ on the energy only).
- `run_gtopt`: the `full` output-check tier no longer loses its extra
  outputs when a path contains `write_out` (the gtopt arguments were
  searched as text; `--set` keys are parsed now).
- `scripts/pyproject.toml`: `requires-python = ">=3.11"` (was `>=3.8`,
  below what pyarrow 26 needs).
- **SDDP: a scene with probability 0 no longer lifts the lower bound
  under `multicut` / `phi_expectation`.**  Its future-cost columns were
  priced at the fallback `1/N` instead of its mass 0, so the other
  scenes' cuts entered the LB through an LP that carries no probability
  (p = (0, 1), terminal cost 100: LB 150 > UB 100).  A zero-mass scene now
  prices its `varphi` / `φ_j` columns 0, as the markov pricing already
  did; the uniform fallback stays for an all-zero probability vector.
  E2E case `sddp_zero_prob_multicut`.
- **SDDP `aperture_fcut_sharing` copies a feasibility cut only to scenes
  with the same aperture LPs.**  A cut of scene s removes the states for
  which s's aperture LP is infeasible; another scene whose data the
  aperture does not rewrite (`Line.scenario_in_service`, scenario-domain
  user constraints, profiles, volume-dependent coefficients) can be
  feasible there, and the copy cut off its feasible states.  The copy now
  stays inside a group of the exchangeability check (the `exchangeable`
  groups, the input check, else the start-up LP check); without groups,
  with `exchangeability_check = off` or with coefficients re-linearised at
  each scene's trial state the option is switched off with a warning.
- **SDDP: integer-bearing backward cells get the strengthened cut also
  under the default `integer_cuts_mode = "none"`.**  With
  `integer_expmod = true` or commitment binaries in a phase, the
  pure-Benders cut read from the MIP re-solve is a flat
  `α ≥ z_MIP(v̂)` that can overshoot the MIP value function away from
  the trial state (LB > UB); only a warning said so.  Such cells now get
  the LP-relaxation cut with the Lagrangian intercept (valid by weak
  duality), with one warning per run.  `docs/methods/sddp.md` also states
  that capacity expansion in a multi-scene SDDP run is wait-and-see per
  scene (no non-anticipativity on `expmod`); a common plan is the
  investment master's job.
- **SDDP `aperture_fcut_eps` no longer charges the elastic repair twice.**
  The rhs of an aperture feasibility cut already holds the repair of the
  trial state, `Σ πᵢ Δᵢ = V(x̂)`; the margin of the k-th repeat added
  `|Δ|` again on top of `k·eps·max(1, |r|)`, removing states feasible by
  up to the whole repair distance.  The margin is now `k·eps·max(1, |r|)`
  (PLP `FactEPS` grown with k), documented as a heuristic.
- **SDDP aperture optimality cuts guard the intercept of interior
  solves.**  An aperture clone solved by barrier (or the default
  algorithm) without crossover ends above `Q_a(v̂)` by its primal-dual
  gap; the aperture cut used that value as is, while the pure-Benders
  cut lowers it by `interior_cut_rel_gap·max(1, |z|)`
  (`guarded_cut_intercept`).  The aperture cuts, including the screened
  re-solves, now use the same guard.
- **SDDP `forward_sampling_mode = "apertures"` draws the apertures of
  `aperture_directory`.**  An aperture whose source scenario is not a
  simulation scenario got weight 0 in the forward draw although the
  backward pass reads its data from the aperture cache, so such a case
  silently kept the persistent forward pass.  The forward draw now reads
  the cache too (a value the cache lacks keeps the scene's own data),
  and a warning names the phases where no aperture has data to draw.
- **SDDP refuses `use_user_alpha` with `cut_sharing_mode = one_phi` or
  `exchangeable`.**  Both copy a cut onto the destination's built-in α,
  which the user α makes inert: the copy found no α column and the run
  silently shared nothing (as `none`).  Refused at start-up like
  `multicut` / `markov`.
- Tests: the forward-sampling cut oracle (24 SDDP solves) is in the
  `heavy` tier and out of the build without
  `GTOPT_BUILD_HEAVY_UNIT_TESTS`; stale comments of the resampled
  oracle cases now describe the two-cut routing of a foreign draw.
- E2E: the `sddp_hydro_3phase` matrix of `forward_sampling_mode` ×
  `cut_sharing_mode` × `backward_resolve_target` (18 runs to
  convergence against `golden_iter50.json`, label `slow`), and
  `validate_sddp_output.py --lb-le-ub` (`add_sddp_case(... LB_LE_UB)`),
  which fails a run whose lower bound exceeds its upper bound.
- **`model_options.skip_commitment` is merged, counted and compared like
  every other model option** (#1214 H7).  It was the one field
  missing from `ModelOptions::merge()`, `has_any()` and `covers()`: a
  cascade level's `skip_commitment: true` (from
  `cascade_options.model_options`, `level_array[i].model_options`, `--set`
  or a multi-file merge) was dropped, and cascade level 0 could reuse a
  caller LP built with unit commitment.  A new test sweeps every field of
  the JSON contract through the three methods.
- **`LineCommitment` windows count real hours on typical-period stages**
  (#1214).  A non-cyclic line commitment summed the block
  weights (× repetitions) instead of `Stage.real_duration` for
  `min_up_time`, `min_down_time`, the `max_starts` window and the start
  tiers: with `period_hours = 168` a 4 h minimum up time was met by a
  fraction of a real hour.  The breaker state is still not carried across
  stages (each chronological stage restarts from `initial_status`); this
  is now documented in `docs/elements/network.md` and validation warns
  when a non-cyclic line commitment with time-coupled data spans several
  chronological stages.
- **`commitment_cross_stage` carries the start-up tiers and inactive
  stages** (#1214).  The hot / warm / cold windows of a start
  early in a stage now look back over the linked earlier stages (a 3 h
  outage across midnight is a hot start, as in one stage; it was priced
  from `initial_status` / `initial_hours`, i.e. cold for a unit that was
  on at the horizon start), and `initial_hours` applies only when the
  look-back reaches the last restart point.  A stage where the
  commitment, its generator or its demand is inactive (`active = 0`) now
  hands the next stage an OFF unit, like a stage with pmax = 0: it used
  to restart from `initial_status`, a free start for `initial_status = 1`.
  A chronological stage after a non-chronological one still restarts from
  `initial_status` (documented; the #1159 validation warning says so).
  New e2e case `uc_cross_stage_tiers`.
- **Water travel times run on real hours, and SDDP / cascade say they
  ignore them** (#1214).  On a typical-period stage
  (`period_hours`) the `lag` routing placed releases on the block weights
  (a 2 h travel time on 52 h weighted blocks barely moved the water); it
  now uses `Stage.real_duration`, and `buffer` mode rescales its storage
  constant to the time base of its StorageLP balance.  Stages without
  `period_hours` are unchanged.  `use_water_travel_time` with links that
  have `travel_time > 0` under `method = sddp` / `cascade` (where travel
  times are never applied) is now a validation warning instead of one
  INFO line during the LP build.
- **A MIP kept at a limit with its incumbent (#1131) no longer re-solves
  or leaks out-of-bound states** (#1214).  The state values it
  hands to the next phase are clamped to the source column's bounds
  (`get_col_sol()` clamps only optimal solves, so an `efin` a solver
  tolerance above `emax` pinned the next `sini` outside
  `[emin, emax]`), and the AC refinements that re-solve the cell
  (`ldf_ac_check = slp`, `ac_check = derate`) are skipped on that cell
  with a warning instead of running the stopped MIP again; the report
  modes and the AC-OPF post-check still run on the incumbent.
- **`solver_status.json` of a monolithic run always ends in a terminal
  status** (#1214).  A run that kept a MIP incumbent (Partial,
  #1131) or failed left the file at `"running"` unless a stop had been
  requested; it now writes `"done"` with `converged: false` for a Partial
  run and `"error"` for a failure (both already terminal statuses for the
  status readers).
- **Storage `cycle_window` and the reservoir `emin_ramp` count real hours
  on typical-period stages** (#1214).  `cycle_window` laid its
  window boundaries on the block weights of a `period_hours` stage (a
  2 h window on 10 h weighted blocks closed the level after every
  block); it now uses `Stage.real_duration`.  Under
  `model_options.periodic_storage` the `emin_ramp = from_eini` floor grew
  by the block weight inside a periodic stage, whose balance runs one
  period on real steps (a hard floor the storage could not reach); it now
  grows on real hours inside the stage and carries the n-fold stage gain
  (`efin = s + n·(x − s)`) into the next stage.  Without `period_hours`,
  or without `periodic_storage` for the ramp, nothing changes.
- **An expandable battery before its power build with a must-run
  `Commitment` is feasible** (#1214).  Before its first expansion
  stage the converter closes the discharge generator and charge demand
  (rating 0), but a `Commitment` gating them kept its status pinned on
  (`must_run`, `fixed_status = 1`), so `p ≥ pmin·u` made the stage
  infeasible.  The unbuilt converter now turns that status off too.
- **Up-reserve activation of carrier-fuelled units pays their fuel**
  (#1214).  With `ur_activation_factor` set and `ur_activation_cost`
  unset, the deployed energy is priced at the generator SRMC; for a unit
  fuelled through a diesel / fuel-oil / firewood link, a `GasTurbine` or
  an `LngTerminal` that SRMC held no fuel, so up reserve looked almost
  free.  The link now draws the expected deployment fuel
  (γ · heat rate · r_up) from the fuel node or LNG tank, priced there like
  the unit's energy (an `LngTerminal` with `reserve_gas_usage` keeps its
  own burn; coal blends still need an explicit `ur_activation_cost`).
  Objectives of such cases rise.
- **Libraries a plugin loads through `$ORIGIN` pass its trust checks**
  (#1214).  The loader preloaded them (e.g. `libhighs.so.1` next to the
  HiGHS plugin), running their constructors, without any check; now each
  one must pass the plugin's location rule (no world-writable file or
  directory) and, under `--plugin-trust strict`, its ownership rule, or
  the plugin is refused with `refusing $ORIGIN dependency ...`.
- **`--scale-theta` is range-checked** (#1214): 0, negative, NaN and
  infinite values are refused at parse time, like `--scale-objective`.
- **Converters refuse NaN in the planning JSON** (#1214).
  `gtopt_shared.json_utils.sanitize_inf` raises an error naming the path
  of a NaN value (`generator_array[3].pmax`) instead of writing the
  non-standard `NaN` token that gtopt rejects at load time.
- **`tools/check_committed_json.py` caps never-compressed JSON too**
  (#1214): signed / tool-owned JSON stays plain but is no longer exempt
  from the 1 MiB limit (shrink it or allow-list it); `--fix` never
  compresses it.

### Security

- **`resource_limits.max_input_file_size` also caps a plain Parquet table**:
  the decoded size is computed from the file's footer before it is read.  A
  1.9 MB file with one repeated value took 3.5 GB of memory.
- **`crossover_highs_library` works from `cuopt.cfg` and only for an
  operator**: the key was dropped as "not a number"; it is now read as an
  absolute path, and refused in a parameter file that comes with a case.
- **`gtopt_mcp` validation runs the engine in the path sandbox**: it reads
  the allowed roots only and writes only its temporary directory.
- A CSV compression level above the codec's range is clamped in builds
  without Arrow (the write failed).
- **A sealed install requires a signed install manifest by default**
  (#1214 H11).  An unsigned or untrusted `install-manifest.json` was
  accepted with a warning unless `GTOPT_SEALED_REQUIRE_SIGNATURE=1`; a
  sealed gtopt now refuses every plugin unless a key of
  `/etc/gtopt/release_keys.d` verifies it, and the refusal says what is
  missing (the `.minisig`, or the signer's key) and names the opt-out.
  `GTOPT_SEALED_REQUIRE_SIGNATURE=0` is that explicit opt-out (accepted
  with a warning, e.g. a local test install); `=1` keeps the
  requirement; an unparsable value fails closed.  **Action:** a sealed
  install made without `--sign-key` must install the release key or set
  `GTOPT_SEALED_REQUIRE_SIGNATURE=0`.  `tools/package_sealed_release.sh`
  (step 7) and `tools/check_sealed_build.sh` set the opt-out where they
  check a staged, not yet trusted tree.
- **MindOpt's `$LIBMILP_PATH` follows the plugin dependency checks**
  (#1214 H11).  MindOpt dlopen()s `libmindoptmilp.so` from
  `$LIBMILP_PATH` at the first MIP solve.  Under `--plugin-trust strict`
  or in a sealed gtopt that directory must be the one of the
  `libmindopt.so` the verified plugin loaded, and the library must pass
  the same checks as the plugin's other dependencies (strict: owner and
  modes; sealed: listed in the install manifest, hashed and loaded from
  the verified descriptor); otherwise the MindOpt backend is refused
  with the reason.  Standard trust mode is unchanged.

### Testing

- **`ccuc_losses_rts` solves to optimality (`mip_gap = 1e-9`)** (was
  0.01, then 1e-4): its goldens compare the objective to 1e-6, and
  within any looser gap the incumbent depended on the machine (at 1e-4
  the CPLEX golden and the release gate were 1.02e-6 apart).  All three
  golden directories now hold the proven optimum 835,621.78 \$ (CPLEX
  ~30 s, HiGHS ~2.2 min on the 2 test threads).  A `mip_gap` of 0 is
  ignored by the solver plugins (solver default kept), hence 1e-9.
- **`rm_4b_*` reserve-market cases solve to optimality
  (`mip_gap = 1e-9`)**: on the 2 threads ctest gives each test
  (`GTOPT_TEST_THREADS`) CPLEX stopped `rm_4b_hard*` 0.165 \$ (3e-6)
  above the optimum at the default 1e-4 gap, while the goldens had been
  produced without the cap, so the release gate failed their
  `compare_solution` and sealed checks.  `output_cplex/` regenerated
  (same objective 53 523.87 \$, another optimal vertex).
- **Goldens for 14 e2e cases that had none** (`bat_4b_24_single`, the
  four `bat_single_flow*`, `datacenter_shift_1b`,
  `emission_cap_window`, `emission_objective_hydro`, `invest_fom_1c`,
  `invest_wacc_2c`, `periodic_typical_days`, `uc_battery_modes`,
  `uc_power_based_philipsen2019`, `uc_cross_stage_tiers`): every
  objective is the one in the case README; their compare tests now run.
- **`uc_power_based` serves its load (hard demand).**  At
  `demand_fail_cost` 1000 its optimum shed 2.5 MWh in hour 2: serving them
  costs more than 1 000 $/MWh, because `g_mid`'s start-up trajectory takes
  5 MWh of hour 1 and pushes `g_base` below the level it needs to ramp to
  hour 2.  The demand is now `forced`, as its README describes.
- **`--check-options` in the options fuzz**: every parser (top level and
  each subcommand) runs a baseline with only its required arguments that
  must give rc 0 and the options JSON; an rc 2 for a missing subcommand
  no longer counts as a clean rejection (`tools/fuzz_options.py`).
- **`ameba2gtopt` public CLI end-to-end test**: converts a synthetic
  AMEBA package, solves it with HiGHS and compares the investment,
  generation and price summary tables (`scripts/tests/_cli_cases_convert.py`).
- **Corrective N-1, NTSyCS 15-min window and demand-reserve tests**:
  unit coverage of sparse angle copies, generator contingencies, ramp
  recourse, islanding shedding, `ReserveProvision.demand` (with and
  without `ReserveZone`) and the two-bus Ribeiro et al. (2025)
  benchmark (`ps` / `pe` security prices).
- **`requires-python` against the pinned dependencies** (#1214): the
  floor of `scripts/pyproject.toml` must reach the Python floor of each
  pinned major (`pyarrow>=26` needs 3.11), offline
  (`gtopt_shared/tests/test_requires_python.py`).

## [1.4.0] - 2026-12-13


GTOpt 1.4.0 makes large runs leaner and harder to break.  Results are
written one file per scene in a more compact encoding, SDDP keeps much
less in memory, every output is written atomically and a stop request
ends a run cleanly.  gtopt and its tools are now closed by default: they
load plugins, Python code and helper programs only from their own
install.  New converters read OSeMOSYS, LEAP and CNE OSE2000 models, and
cases can carry map coordinates.  Several defaults changed (output
layout, SDDP basis reuse, battery unit commitment, error exit codes):
read *Changes that affect your results* before comparing with 1.3.0.

### Highlights
- **Fewer, smaller result files.**  Each result stream is one file per
  scene (`output_partition = per_scene`, now the default) with compact
  Parquet encodings; on a 2-year national case the output shrinks from
  12.2 MB to 4.7 MB.  Every gtopt tool reads both layouts.  See
  [usage.md](docs/usage.md), "Output file layout and precision".
- **Leaner SDDP.**  Output plans replayed at write-out, resident state
  kept compressed or on disk (`output_plan_storage`,
  `aperture_resident_storage`) and scale vectors shared per phase keep a
  5,000-cell monthly case from running out of memory.
- **HiGHS SDDP warm starts.**  With the HiGHS backend and
  `basis_cross_mode` unset, SDDP now defaults to `full_cross` (every
  other backend keeps `off`): the cross-pass seed basis turns each
  per-iteration re-solve from a cold IPM+crossover into a warm dual
  re-solve — measured -30..-32 % solver time and -29..-33 % simplex
  iterations on unit_study_demo and emin_ramp inflow_sddp with
  convergence unchanged (issue #1076, branch perf/highs-hotstart).
- **Closed by default.**  Plugins load only from gtopt's own tree,
  Python launchers run isolated, tools never search `PATH`; every
  opening is an explicit, warned opt-in.  See
  [docs/security.md](docs/security.md#closed-by-default).
- **Robust files, clean stops.**  Atomic writes for every result, cut
  and state file, an output pre-flight before the LP build, one exit-code
  table (usage errors exit 2); a SIGTERM ends SDDP, cascade and
  monolithic runs at the next safe point with complete outputs.  See
  [usage.md](docs/usage.md), "Signals and graceful stop".
- **Full LNG/gas chain.**  LNG terminals with cargo contracts (arrival
  with a hard room bound, diversion / cancellation, surplus reroute or
  flare), regas into a gas network, line pack carried across stages, and
  emissions for tank-fed and gas-node-fed plants.  See
  [LNG economics](docs/methods/lng-economics.md),
  [gas networks](docs/gas-network.md) and
  [emissions](docs/emissions.md).
- **AC validation of the dispatch.**  Whole-system AC power-flow check
  over mixed DC + LinDistFlow networks, LP tie merging for the Newton
  solve, PV → PQ retry, and controllable phase-shifting transformers on
  switchable or candidate lines.  See [docs/methods/ac-opf.md](docs/methods/ac-opf.md).
- **SDDP feasibility-cut hardening.**  PLP-style re-forward of infeasible
  backward apertures, aperture rescue and failure dumps,
  probability-preserving optimality cuts for cells with failed
  apertures, and stops for no-progress backtrack loops.  See
  [docs/methods/sddp.md](docs/methods/sddp.md).
- **SDDP fixes that change bounds.**  Per-pass solver options take
  effect, the simulation bound matches the training bound, resampled
  forward draws apply under `compress`, and the hot-start cut splice
  uses the target's discount.
- **Solver plugin ecosystem.**  HiGHS 1.16.1 (reference), CPLEX, Gurobi,
  SCIP, Ipopt, cuOpt, MindOpt and CBC/CLP; solver options and the
  robust-solve state survive model reloads, installed plugins always
  load the solver library they were linked against, cuOpt reports a
  missing GPU, and an explicitly requested unavailable solver fails
  instead of falling back.  See [docs/solvers.md](docs/solvers.md).
- **Compressed and spreadsheet-style inputs, with caps.**  `.json.zst` /
  `.json.gz` planning files, `.csv.zst` tables and `;` / decimal-comma
  CSV; empty / `NA` cells, missing rows and missing cut files are errors;
  decompression is capped (`max_input_file_size`, 16 GiB default).  See
  [input data](docs/input-data.md).
- **New converters and model classes.**  Generic commodities and
  OSeMOSYS-style technologies (with the UTOPIA validation case),
  `osemosys2gtopt`, `leap2gtopt`, `ose2gtopt` (CNE OSE2000, with network
  reduction and fidelity cascades), `gtopt2pf` (PowerFactory export),
  `gtopt_node_price` and `gtopt_lp_parity`.  See
  [scripts guide](docs/scripts-guide.md).
- **70 new cases since 1.3.0.**  A real mixed transmission +
  distribution system rebuilt from public data (`aysen_sea`, Aysén 2024:
  33/23 kV DC backbone, 12 LinDistFlow feeders, 2,891 buses) and a
  distribution-expansion MIP on an área-típica feeder sized from the
  public CNE/SEC VAD 2020–2024 data (`vad_atd1_f1`: 140 buses, 156
  candidates), with `osemosys_utopia`, MATPOWER `case3375wp` and more.
  See [studies and cases](docs/studies-and-cases.md) and
  [distribution expansion](docs/methods/distribution-expansion.md).
- **LNG/gas economics case suite.**  32 cases — spot vs contract,
  flare / reroute / diversion, hydro competition, SDDP variants, CO₂,
  two terminals — plus gas networks from the literature (De Wolf's
  Belgium network, the Liu IEGS network).  See
  [gas networks](docs/gas-network.md).
- **Multi-country real systems.**  The
  [gtopt-cases](https://github.com/gtopt-community/gtopt-cases)
  collection — Chile, Peru, Guatemala, Ireland, Australia and Poland —
  includes interregional transmission planning (PET 2027).
- **RMS/transient stability.**  The
  [gtopt-dynamics](https://github.com/gtopt-community/gtopt-dynamics)
  suite is validated against reference trajectories from ANDES,
  OpenIPSL, PSS®E, PowerFactory and PSD, including a governor case
  parameterized from the CEN's official NTSyCS dynamic study (TER
  Andina U1, TGOV5).
- **Hydro expansion.**  Ecological and hydrology-dependent minimum
  flows, water travel time, regulation ponds, overflow spillways,
  convex-hull seepage, `emin` ramps from `eini`, and irrigation
  agreements selectable per mechanism.  See
  [hydro elements](docs/elements/hydro.md) and
  [irrigation agreements](docs/irrigation-agreements.md).
- **Maps and wildfire risk.**  Optional bus / element coordinates and
  line routes with towers, a GUI map view with result overlays,
  GeoJSON / KMZ export, and the `gtopt-wildfire` prototype turning span
  wildfire risk into PSPS switching costs.  See
  [input data §3.0](docs/input-data.md#30-geographic-metadata-optional)
  and [wildfire span risk](docs/methods/wildfire-span-risk.md).
- **Market and price tools.**  Market price conventions (`cl`, `pe`,
  `bo`, `pjm`, `nyiso`, `ercot`), expected nodal marginal cost
  (`gtopt_node_price`), and CMg / emissions / marginal-unit analyses
  after a run.  See
  [market price conventions](docs/market-price-conventions.md).
- **Excel template contract.**  Every numeric column of the `igtopt`
  template carries a unit, a Sheet Guide is generated from the element
  contracts, and a gate keeps the template in sync with the code.  See
  [docs/scripts/igtopt.md](docs/scripts/igtopt.md).
- **Self-contained install.**  Everything under one prefix with env
  scripts (`gtopt-env`, modulefile), the `--ai` AI working environment
  and an uninstaller.  See [install layout](docs/install-layout.md).

### Changes that affect your results
- **cuOpt 26.10 or newer is required.**  cuOpt 26.10 renumbered its
  solve-method enum (`primal_simplex` = 4, unset 4 → 5), so the plugin
  is built and validated against the 26.10 C API only; it also fixes
  cuDSS concurrency bugs and strengthens fixed-charge MIP presolve.
  `install.sh` installs `libcuopt-cu13` / `-cu12` `>= 26.10`, and the
  build refuses an older cuOpt.  The objective constant
  (`add_obj_constant`) is now added by the plugin instead of being passed
  to cuOpt, and it survives a problem reload.
- **SDDP: a null aperture feasibility cut exports the value cut of its
  own elastic solve.**  When the elastic feasibility cut of a
  proven-infeasible backward aperture comes out null (`degenerate` or
  `no_link_duals`: no state variation left for the previous phase,
  typically the trial already at the edge of its box), no feasibility
  cut can be built.  The optimality cut of the SAME elastic solve,
  α ≥ L + V₁(x̂) + Σ gᵢ (xᵢ − x̂ᵢ) (V₁ the VOLL-priced repair, gᵢ the
  fixing-row duals per physical unit, L the per-aperture cost floor of
  `aperture_drop_weighting`), now values the aperture: it counts as
  feasible (`feasible_elastic`) at its own full probability, with no
  `wettest` mass transfer, no drop and no second elastic solve.  Before,
  it was dropped or its probability moved to a wetter aperture.  No
  value cut when no floor L is known (no non-negativity proof), or when
  the elastic clone is not optimal.  One INFO line per occurrence:
  `aperture a<N> fcut null at box edge → value cut from the fcut duals`.
- **sddp2gtopt: QMin (minimum turbined flow) is soft by default (PSR
  semantics); `--qmin soft|hard|off`, `on` removed (fixes #1080).**  The
  floor is priced at the `.dat` penalty, else 1.1 × deficit cost × the
  accumulated production factor, whatever `--irrigation-mode` is; with
  `--irrigation-mode hard` only irrigation and minimum outflow enter the
  hard rows.  `--qmin hard` keeps the screened (cascade-aware) hard floor
  that made extended studies infeasible.
- **plp2gtopt: PLP's vmin binds in every block.**
  plp2gtopt now writes `model_options.strict_storage_emin = true` (was
  `false`).  PLP's vmin (plpcnfce, overwritten per stage by plpmanem) is
  a hard bound of the stage-end volume of every stage (`genpdcot.f:146`);
  the lax mode dropped `Reservoir.emin` in every stage but the last, so
  converted cases could run reservoirs below vmin (down to 0 hm³) and the
  hard_first `emin_rules` floors (screened plpmanem / plpminembh) were
  inert.  Now `emin` bounds `sini`, every block and the stage end.  A
  reservoir whose `eini` is below its first-stage vmin gets
  `emin_ramp = from_eini`.  The default `--seepage-anchor floor` anchors
  the first seepage segment at `emin` (the new LP floor).  Dry SDDP
  states are carried by the feasibility cuts and the elastic filter.
  `--set model_options.strict_storage_emin=false` restores the old
  relaxation.

- **`efin >= vmin` is an input invariant.**  `emin` is the physical
  floor (vmin, e.g. the turbine intake level) and `efin` the
  end-of-horizon target.  An `efin` below the last block's `emin` is now
  treated as `emin` (the terminal row never asks for less than the
  floor) and `validate_planning` warns.  Under the lax mode this keeps
  vmin at the end of the horizon; under strict the row is redundant.

- **Soft `efin` never breaks the hard `emin` floor.**  The `efin_cost`
  slack of the terminal row `vol_end + slack >= efin` is now bounded by
  `max(0, efin − emin_last)` (`emin_last`: hard floor of the last
  block, ramp-capped).  Before, the slack was unbounded, so with
  `strict_storage_emin = false` (plp2gtopt) the LP could end the horizon
  below `emin`/`vmin` paying only `efin_cost`; now such a run ends at
  `emin` or is infeasible when even `emin` cannot be reached.

- **plp2gtopt / gtopt_daily: one deshielo warning per run.**  A
  detected deshielo (PLP `FDesh = T` stages, or a `plpidape.dat`
  simulation that lists its own hydrology for every aperture) logs one
  WARNING with the stages, phases and repetition; default `CORRECTED`
  (apertures rebuilt stagewise-independent), `--legacy-profile cen`
  `KEPT ... INCORRECT, only for comparison`.  plp2gtopt now also rebuilds
  the repeated `plpidap2.dat` block of `plpidape`-only deshielo stages;
  the old scattered plpidape / legacy-collapse warnings are folded into
  it, and `plpidap2.dat` weights outside deshielo stages are INFO.
- **plp2gtopt / gtopt_daily: snowmelt apertures are stagewise
  independent by default; repeated apertures are merged (owner decision
  2026-12-10).**  `plp2gtopt --snowmelt-model` and
  `--dependent-hydrology` are REMOVED (no shim; the `[plp2gtopt]
  dependent_hydrology` config key too).  The default writes no snowmelt
  flag: in the PLP `FDesh = T` stages every backward aperture re-draws
  every inflow.  PLP's repeated own hydrology is reachable only through
  `--legacy-profile cen` (internal toggle `snowmelt_apertures = keep`):
  `Stage.dependent_hydrology`, `Flow.independent_hydrology` and
  `sddp_options.dependent_hydrology_mode = persistent`, the same output
  the profile gave before.  In every phase and in both modes a hydrology
  listed several times (a `plpidap2.dat` repeat, or a phase that spans
  several PLP stages) is now ONE aperture whose probability is the summed
  weight of its copies, written to `Phase.aperture_probabilities`
  (needs feat/phase-aperture-probabilities) when not uniform; the
  expected cut is the same as solving every copy.  Under the default, the
  repeated block of an `FDesh` stage gives its probability to every PLP
  hydrology (`scenario_array` weights, else uniform).  `gtopt_daily`
  writes `Phase.aperture_probabilities` instead of minting per-phase
  aperture copies (uid > 1000), and carries the base case's weights.
  The shared rule is `gtopt_shared.aperture_merge`.

- **Zero-impedance tie cycles no longer circulate.**
  Two parallel ties, or any loop of zero-impedance ties (Kirchhoff ties
  under `tiny_reactance_mode = tie`, LinDistFlow ties alike), left a
  free circulating flow: the solver could report up to the ties'
  ratings in opposite directions (Santiago: 9,999 MW each way on a
  double tie).  New `model_options.tie_cycle_mode`: `split` (default)
  adds one row per tie cycle and block, `Σ ε·f/w = 0` (`w` the tie
  rating), so parallel ties share a transfer in proportion to their
  ratings; objectives, angles and LMPs are unchanged, only the reported
  tie flows (and loading checks built on them) change.  The AC check
  splits merged loop ties with the same rule.  `keep` restores the old
  LP and warns once with the list of tie cycles.

- **plp2gtopt: `plpminembh.dat` floors stay soft, as in PLP (owner
  2026-12-10).**  `plpminembh` is PLP's minimum volume "con holgura":
  one soft end-of-stage row `vf + vmh >= VMinH`, the slack priced at
  `EmbCostoH` (USD/dam³; written ×1000 as USD/hm³).  `--rules-mode
  hard_first` used to merge it into the hard `emin` schedule
  (`Reservoir/emin_rules`); it now stays `Reservoir.soft_emin` /
  `soft_emin_cost`, gtopt's soft stage-end row, in every mode.
  Stages with `EmbCostoH = 0` are inert in PLP and are not emitted (one
  INFO line per reservoir).  `--rules-mode legacy` output is unchanged.

- **LNG tank-fed plants emit, and the flare counts in the emissions
  objective (bug fix; no option).**  Emissions are accounted, not
  priced.  A generator linked to an `LngTerminal` carries no fuel price
  (the cargo is paid on the ship), and without a `Fuel` it had no
  emission factor either, so it emitted nothing.  It now gets an
  `EmissionSource` of rate `link heat_rate × combustion_co2_factor`
  (new `LngTerminal` field, default 1.268 tCO₂/m³_LNG = 56.1 tCO₂/TJ ×
  22.6 GJ/m³; a CCGT at 0.292 m³/MWh emits 0.37 tCO₂/MWh) when it has
  no emission data of its own.  The source goes into every CO₂ zone
  covering its bus, or into a new pure-reporting `default_co2` zone.
  The cost-objective LP does not change, but a priced zone now charges
  these plants.  Under `objective_mode = emissions` the flare used to
  cost its 1.1 $/m³ O&M read as tCO₂-eq and nothing else, so flaring
  (1.47 tCO₂-eq/m³) looked cleaner than burning (1.268 tCO₂/m³).  It now
  costs its CO₂ + 29.8 × CH₄ slip there, and the money-only LNG costs
  (delivery, spot, reroute) cost 0 tCO₂-eq.  The tank dual of that run
  is the emission value of the stored LNG [tCO₂-eq/m³_LNG].  The cost
  objective is unchanged: the flare emissions are only reported there.
  `validate_planning` now asks to drop only `Fuel.price` from a
  tank-fed plant and to keep its emission factors.

- **Gas turbines fed from a `GasNode` emit without a Fuel (bug fix; no
  option).**  A `GasTurbine` generator with no emission data of its own
  (no `EmissionSource`, `emission_rate` or Fuel emission factors)
  emitted nothing.  It now gets an `EmissionSource` of rate
  `heat_rate × GasNode.combustion_co2_factor` (new field, default
  2.113 tCO₂/km³ = IPCC 56.1 tCO₂/TJ on the net calorific value × LHV
  37.67 GJ/km³, the LNG default per km³ of regasified gas; a
  0.2 km³/MWh turbine emits 0.4226 tCO₂/MWh), in the same zones as the
  LNG plants.  A scheduled `heat_rate` is skipped with a warning.
  `validate_planning` checks the factor and warns on a priced `Fuel` of
  a gas turbine (the node gas is paid by its supply): drop the price,
  keep the emission factors.
- **Carrier purchase and conversion costs count 0 tCO₂-eq in the
  emissions objective (bug fix; no option).**  Under
  `objective_mode = emissions` the money costs `GasSupply.cost`,
  `CarrierProcess.vcost` (diesel / coal imports, plants) and
  `CarrierConverter.ocost` were read as tCO₂-eq (a 300 $/km³ gas supply
  added 300 tCO₂-eq per km³).  They now cost 0 there, like
  `Generator.gcost` and the LNG cargo prices: the fuel emits where it is
  burnt.  The cost objective is unchanged.
- **`gtopt_marginal_units` gives LNG tank-fed plants their
  consequential rate (bug fix).**  The LME used the plant's own
  combustion rate; in the flare cell that is +0.3804 tCO₂/MWh instead of
  −0.0610 tCO₂-eq/MWh.  New options `--lng-emission-value`,
  `--lng-reroute-boundary`, `--lng-regas-own-use`, `--lng-regas-rate`
  ([Emissions](docs/emissions.md#lng-tank-fed-plants)).

- **Elastic slacks are priced in money at VOLL, in every filter
  (bug fix; no option keeps the old price).**  Every SDDP elastic slack
  (forward elastic filter, aperture feasibility cuts, chinneck, and the
  elastic value cut of `aperture_failure_value = elastic`) now costs
  `VOLL × energy_equivalent_factor × probability × discount` per
  physical unit (÷ `scale_objective` × col_scale on the raw LP, the
  units of every other objective coefficient).  VOLL is
  `model_options.demand_fail_cost` (`PlanningOptionsLP::elastic_voll`;
  when VOLL is absent or below 1 USD/MWh, e.g. hard demand with
  `demand_fail_cost: 0`, the slacks use the 1 USD/MWh fallback price
  with one validation warning, no error: see the 1.4.0 entry "slacks
  that had no cost get the 1 USD/MWh fallback price").  Cases that modelled shortfall with falla generators and
  `demand_fail_cost = 0` should set it to the falla cost (plp2gtopt does
  this on fix/plp2gtopt-falla-voll).
  `elastic_cost_model = penalty` (default) is the uniform money price
  (`elastic_base_cost` b × VOLL, b = the mean energy factor of the phase's
  states); `energy` is the per-state price, α-blended with the uniform
  one by `elastic_energy_alpha`.  A state without an energy factor takes
  the phase's mean energy price (warned once); water-in-transit states
  carry 5 MWh/hm³.
  - **Elastic value cut changes**: it priced its slacks at
    `elastic_penalty × discount` (≈ 1 USD/hm³) under `penalty`, and
    divided by `scale_objective` twice under `energy`; a failed aperture
    is now valued at the energy it is short, e.g. a plp_2y reservoir with
    f = 2 MWh/hm³ at 1000 USD/MWh costs about 2000 USD/hm³ × prob ×
    discount.
  - **Feasibility cuts do not change**: they are homogeneous in the
    price, and the builders divide the duals by the uniform price ratio
    κ, so the fcut rows and every tolerance on them are as before.
    `elastic_mode = state_repair` / `farkas_recursive` are on the same
    money scale (state slacks and the installed-cut z slacks at κ ×
    their unit price); their builders divide σ, ω and V by κ, so under
    `penalty` the PLP / Füllner–Rebennack cuts are unchanged; under
    `energy` the per-state weights give a different, still valid cut.
  - **Removed, no compatibility shim** (a leftover key is an unknown
    key): `model_options.state_violation_cost` (and its alias
    `state_fail_cost`), the element `scost` of `Reservoir` and
    `LngTerminal`, and `model_options.elastic_energy_value`
    (`--elastic-energy-value`, `voll | diesel | <number>`).  plp2gtopt
    and plexos2gtopt no longer write them.
  - `water_value_hint` (row scaling under `water_dual_target`) is now
    `demand_fail_cost × 5` (was `state_violation_cost × 5`); 0 (no hint)
    when `demand_fail_cost` is 0.

- **plp2gtopt cascades switch to dual simplex** after 10 iterations on
  the warm-up level and 2 on the later levels
  (`algorithm_switch_iteration`, see Added).  Bounds agree within the
  solver tolerances; per-iteration trajectories (vertex choice on
  degenerate phases) can differ.  Set
  `sddp_options.algorithm_switch_iteration = 0` to keep the former
  schedule.
- **`sddp_options.elastic_mode = "farkas_recursive"` renamed
  `"elastic_recursive"`** (the default).  gtopt builds these feasibility
  cuts from the elastic filter's optimal duals, never from a Farkas ray;
  the old name still parses (JSON, `--sddp-elastic-mode`, `--set`,
  cascade levels) with a deprecation warning, and is written back as
  `elastic_recursive`.  `build_farkas_recursive_cut` is now
  `build_elastic_recursive_cut`.
- **SDDP forward tolerance accept** (new
  `sddp_options.forward_tolerance_factor` k, default `10`, and
  `forward_roundoff_factor` c, default `1000`; both `0` = legacy).  A
  forward phase infeasible only by roundoff or by the solver's
  feasibility tolerance — its elastic repair V, in the units of the cut
  it would emit, at most `max(c·eps·|rhs|, k·feasible_eps)` — no longer
  emits a feasibility cut nor backtracks: it is re-solved once, cold,
  at the elastic solution (incoming state within ±k·feasible_eps of the
  clone's, inside the source box), logged as `TOLERANCE_ACCEPT` and
  counted as `tolerance_accepted=N` in the iteration line.  Colombia s3
  p34 (CPLEX): the phase was infeasible, its clone repaired with V =
  2.6e-13 at |rhs| = 2569, and the cut could not separate its own trial
  (`forward_no_progress_stop`).  The fcut log now prints V in the cut's
  units (`V=`) and the raw κ-priced clone objective separately
  (`V_clone=`, `V1_clone=`).
- **SDDP elastic feasibility cuts after a consumed edge nudge**
  (new `sddp_options.fcut_edge_nudge_shrink`, default
  `0.05`, `0` = legacy).  When the residual infeasibility is smaller than
  the box-edge nudge, the elastic clone was re-solved at the trial with
  degenerate edge duals: every state parked at emin / emax entered the
  cut (Colombia s3: 24 reservoirs ≥ 2604 hm³ for a 1.2e-5 hm³ Bogotá
  deficit) and the scene stopped with `forward_no_progress_stop`.  It is
  now handled by default: `sddp_options.fcut_edge_dual_mode`
  (`nudge` default, `free_bound`, `rc_strip`, `both`, `off`): `nudge`
  evaluates the edge states just inside the box (separation ≥ 0.9·V at
  κ = 0.05) and is the only mode with sparse support under every solver
  (the exact modes can still return the degenerate bus-balance duals of
  the electrical coupling: CPLEX dual simplex, barrier); `free_bound`
  drops the redundant box bound of an edge state in the elastic clone, `rc_strip` subtracts its reduced cost from the dual with
  the corrected intercept; either way the box multiplier no longer enters
  the cut (no extra solve; the cut cuts its trial by exactly V).  Every
  mode but `off` also leaves the elastic slacks uncapped (a binding
  trial cap gave |σ| > c and cuts that could miss their trial), the
  fact_eps margin is relative to V instead of |rhs|, and dropping a
  near-zero σ relaxes the RHS by the term's box maximum.  The
  `gtopt_fcut.log` records carry `V=` and a `trial:` line with the
  violation at the trial.  New `sddp_options.fcut_box_check` (`clip` default, `off` legacy):
  a new fcut row no state of the previous phase's box satisfies is
  limited to its box maximum (state_repair bounds to emin / emax), and
  a set infeasible over the box (multi_cut, or with the installed fcuts)
  gets each bound shifted by its minimal violation (small box LP); the
  residual is logged as `BOX_CLIPPED` (cut units, physical, MWh).  New
  `sddp_options.elastic_algorithm` (pass 1, `dual` default, independent
  of the forward algorithm: barrier's central bus duals spread the cut
  over electrically coupled, hydraulically disconnected basins) and
  `sddp_options.elastic_second_pass` (`dual` default, `crossover`,
  `none` = legacy): after a barrier pass 1 the clone is re-solved cold
  with dual simplex and the cut reads that vertex (barrier + crossover
  located a 1e-8 repair only to its tolerance).  With `nudge`, the nudge
  path re-solves inside the box with one uniform nudge (κ·V / Σc, floored
  at 10 × the solver feasibility tolerance).  New
  `sddp_options.forward_accept_elastic` (`box_clipped` default,
  `always`, `never` = legacy): at a forward no-progress point the phase
  is re-solved once at the incoming state repaired by an elastic clone
  that keeps the objective; incoming states stay in their box and the
  shortfall no in-box state covers is put on the requirement rows (the
  phase's installed fcuts, `+z` slack), priced at `demand_fail_cost` ×
  energy factor; the penalty enters the UB (`ELASTIC_ACCEPT` in
  gtopt_fcut.log: moved / short MWh, cost, the short row names).  `box_clipped` accepts only after a
  box-clipped fcut (no state of the previous box repairs the phase).
  The backward aperture elastic clones now follow
  `elastic_second_pass` too.

- **Planning-JSON `solver_options` are honoured.**  `threads`,
  `algorithm`, `presolve`, `log_level`, `crossover`, `max_fallbacks` and
  `advanced_basis` of a planning file's top-level `solver_options` were
  dropped (gtopt merges every planning file, even the first, into a
  default case, and that merge carried only the optional fields); only
  `--set` / the CLI reached them.  They now apply, and with several
  files a field a later file sets wins while an omitted one keeps the
  earlier value.  Omitted fields stay at the solver / per-method
  defaults, as before, except `scaling`: a `solver_options` block
  without it used to imply `automatic`, now the backend default applies
  (also `automatic` for the bundled backends).

- **gtopt-daily: step 1 is the standard PLP cascade.**  `gtopt-daily
  build` writes plp2gtopt's default cascade levels (`warmup` 1 aperture,
  `uninodal` 4, `transport` 8, `full_network` all; every phase LP, no
  iteration caps) ahead of the week MIP level, instead of one `L0_lp`
  level.  `--sddp-levels single` keeps the old layout.
- **gtopt-net reduce on `line_impedance_units = "pu"` cases**
  (commits 1884d79dd5, f608aa3b0c). Reduced cases and
  goldens of such cases (e.g. pp2gtopt output) change ON PURPOSE: the
  reducer read a line without voltage with V = 1 instead of the system
  base, so every equivalent was written 100x too weak (x_tau = X instead
  of X / 100); the equivalents are now correct and carry no `voltage`
  field (gtopt rejects a voltage under "pu"; impedances are rescaled to
  the case base instead).  Cases without the option are unchanged.
- **gtopt-net cascade-run** now calls gtopt with `--output-directory`
  (commit b4eb3e55e4); before, every cascade-run solve failed with a
  usage error (`--output` is not a gtopt option).
- **pp2gtopt: large batteries carry their state between phases**
  (`--battery-state auto|daily|carry`, `--battery-state-hours H`,
  default `auto` / 24 h).  Batteries used to get gtopt's `Battery`
  default `daily_cycle` (closed within each phase, nothing carried),
  while the converter logged "state carried between monthly phases".
  Now a battery with `emax / pmax_discharge >= H` hours is written with
  `use_state_variable: true, daily_cycle: false` (carried across stages
  and phases, like a reservoir) and the others with an explicit
  `daily_cycle: true`; `--method sddp` gets `max_iterations = 100` only
  when a battery carries state (else 0, forward pass only).  The log
  reports both counts.  `--battery-state-hours` is the same option and
  duration rule as in plexos2gtopt.  `--battery-state daily` restores
  the former battery fields (all daily-cycle).

- **Fix: slacks that had no cost get the 1 USD/MWh fallback price.**
  Some slacks priced from VOLL lost their cost when no VOLL is given,
  e.g. hard demand (`Demand.forced`) with `demand_fail_cost: 0`: the
  elastic slacks still need a price, so the 1 USD/MWh fallback applies.
  The fallback price (`PlanningOptionsLP::voll_fallback_price`) is the
  price floor used when VOLL is absent or below 1 USD/MWh; it is not a
  default, and `demand_fail_cost` keeps its own (1000 USD/MWh when
  unset, so a case with every demand forced and `demand_fail_cost`
  unset prices its slacks at 1000 USD/MWh, unchanged).  Demand
  curtailment is not affected: `demand_fail_cost: 0` still prices no
  curtailment.  Each case logs one warning when the fallback applies.
  - **SDDP elastic slacks.**  The elastic filter and state-violation
    slacks, the elastic value cut of `aperture_failure_value = elastic`
    and the `elastic_cost_model = energy` fcut weights were priced at
    0 USD/MWh × energy factor; they now use `max(1, demand_fail_cost)`
    USD/MWh (`PlanningOptionsLP::elastic_voll`): 0 or 0.5 USD/MWh →
    1 USD/MWh, 492.4 USD/MWh → 492.4 USD/MWh.  The former validation
    error "demand_fail_cost must be > 0: it prices the SDDP elastic
    slacks (VOLL)" (exit code 2) is gone; ONE warning "elastic slack
    price base = 1 USD/MWh (no VOLL: hard demand)" names every place
    (global, cascade base, level overlay) where the fallback applies.
    The reservoir `water_value_hint` keeps reading the raw
    `demand_fail_cost` (0 = no hint).
  - **Demand `emin` (`emin_mode = lman`).**  With `demand_fail_cost: 0`
    and no `ecost` / `fcost`, the emin price was 0 USD/MWh and the
    requirement had no effect; it now uses the 1 USD/MWh fallback.  An
    explicit `ecost` / `fcost` (also 0) is used as given; the `served`
    mode (hard without `ecost`) and the curtailment of `lmax` are
    unchanged.
  - **AC-OPF load shedding.**  `ac_opf_load_shed = true` with
    `demand_fail_cost: 0` silently dropped every shed column (a 0
    price); shedding now uses the 1 USD/MWh fallback
    (`ac_opf_shed_cost`), so the columns exist.  `ac_opf_load_shed` off:
    unchanged.
- **Fix: plexos2gtopt penalties derived from VoLL never go to 0.**  The
  soft forced-`pmin` / line-overload penalty
  `min(max(gcost) + 1, min(VoLL) − 1)` and the reserve shortage cost
  written as `demand_fail_cost − 1` priced their slacks at <= 0 USD/MWh
  (free, or a reward) for a VoLL <= 2 USD/MWh (0 for the reserve
  shortage at `--demand-fail-cost 0`).  Both now use the 1 USD/MWh
  fallback price (`VOLL_FALLBACK_PRICE`) in that case;
  `demand_fail_cost` itself is written as given.
- **SDDP: a failed backward aperture is filled with the wettest
  feasible one (`aperture_failure_value = wettest`, new default, alias
  `cheapest`).**  An infeasible (or timed-out / abandoned) aperture is
  no longer dropped from its (scene, phase) cell: it still gets its
  feasibility cut, and in the cell's expected optimality cut it takes
  the per-aperture cut of the WETTEST aperture that solved optimal (the
  first of the wettest → driest `Phase.apertures` list) at its own
  probability, in the same iteration.  The filler is the cheapest
  aperture so the optimality cut stays the low, valid one (no value
  inflated by elastic penalties or a pessimistic guess); valid because
  the cost-to-go is non-increasing in the inflow.  When no feasible
  aperture is wetter than the failed one: `stale`, then
  `drop_weighting`, with a WARNING.  Fewer apertures count as dropped,
  so runs that stopped on drops may converge sooner and bounds move.
  `aperture_failure_value: drop_weighting` (or the defaults-file line
  `aperture-failure-value`) restores the 1.3 behaviour; `elastic` and
  `stale` are unchanged.

- **SDDP: `aperture_failure_value = wettest` now TRANSFERS the failed
  aperture's probability instead of filling from the wettest feasible
  one (owner rule 2026-12-12).**  A proven-infeasible aperture gives its
  whole probability to the per-aperture cut of the nearest FEASIBLE
  aperture on the WET side of the ordered wetness list — the feasible
  aperture with the greatest rank strictly smaller than the failed
  one's in the wettest → driest `Phase.apertures` list — adding it to
  that cut's weight: no new row, no renormalisation, the cell keeps its
  full mass (several failures may collapse on one target; a memo-hit
  duplicate uid transfers once).  Valid under-estimator — the cost-to-go
  is non-increasing in the inflow, so for a wetter target t
  c_t ≤ Q_t ≤ Q_k — and TIGHTER than the 1.4.0 wet fill, which valued
  every failure with the cut of the wettest feasible aperture: the
  nearest wetter one carries a higher valid cut, so the cell's lower
  bound is at least as good; the feasibility cut still carries the
  infeasibility.  When no feasible aperture is wetter than the failed
  one the fallback is unchanged (`stale`, then `drop_weighting`, with a
  WARNING).  Bounds of runs with infeasible apertures move.

- **Output layout:** `output_partition` defaults to `per_scene`
  (`<field>.parquet/scene=<S>/part.parquet`, `<field>_s<S>.csv`).
  Scripts that hard-code `_s0_p0` / `phase=0` paths must use a
  layout-agnostic reader or set `output_partition: per_phase`.
  `output_drop_rounded_zeros` (default `true`) drops rows whose stored
  value rounds to 0; integer / binary `_sol` streams are written dense
  (`output_dense_integer`, default `true`).
- **SDDP:** `basis_cross_mode` defaults to `off` (was `full_cross`).
  Per-pass `forward_solver_options` / `backward_solver_options` now take
  effect: an old plp2gtopt block `{algorithm: dual, advanced_basis:
  true}` now runs dual simplex.  The forward pass crosses over when a
  simulation pass follows.
- **Batteries:** the synthetic battery unit commitment is gone unless
  `Battery.commitment`, an explicit Commitment or
  `model_options.battery_commitment_synthetic` asks for it (monolithic
  only).
- **Inputs:** empty / `NA` / `NaN` cells and a missing FutureCost
  `cuts_file` are errors; `csv_delimiter` is `auto`.
- **Hot-start cut splice:** the target discount honours the target's
  stage `discount_factor` (`cut_target_discount = annual` restores the
  old factor).
- **plp2gtopt: centrals and batteries on their physical bar**
  . The clean profile corrects PLP bar defects, with a
  WARNING per change and a `plp_bar_relocation_report.json` next to the
  case.  On the CEN PLP 2026-10 base: 17 centrals / batteries move
  (513 MW: 3 `plpcenbat` battery bars 429 MW, 3 battery / charge-plant
  co-locations 19.5 MW, 11 wrong-area plants 64.6 MW) and the crossed
  charge centrals of BAT_PLANCHON_FV / BAT_ISIDORA_SOLAR_FV are swapped.
  Nodal prices and line congestion change around the affected bars
  (Kimal / Laberinto, Arica, Coquimbo, Maule).  New flags:
  `--relocate-centrals default|none|CSV` (reviewed table
  `plp2gtopt/data/plp_bar_relocation.csv.zst`, `high` rows only;
  `--relocate-min-confidence` widens it), `--fix-battery-bus
  cnfce|cenbat`, `--fix-battery-charge on|off`.  `--legacy-profile cen`
  selects `none` / `cenbat` / `off`: PLP's bars, byte-identical to the
  previous conversion.
- **plp2gtopt:** `--seepage-auto-scope` (default `on`) scopes
  `segment_at_start` to the non-convex seepage curves.
- **CLI:** usage errors exit with 2 (was 1); an explicitly requested
  solver that is unavailable fails instead of falling back.
- **Solver:** HiGHS 1.16.1 is the reference version.
- **Converters write `model_options.spill_om_cost = 0.1` \$/hm³.**
  `plp2gtopt`, `plexos2gtopt` (and its AEMO ISP builders), `sddp2gtopt`,
  `ose2gtopt`, `sienna2gtopt` (`cascading_hydro`), `tcheby2gtopt`,
  `gridrecon2gtopt` and `gtopt-daily build` set the reservoir-gate spill
  O&M tie-break to 0.1 \$/hm³ instead of leaving gtopt's default of 1.
  New flag `--spill-om-cost USD_PER_HM3` on each (`0` writes `0`, off);
  values already in a base case / config win, and any spill price of
  the source data (`--plp-spill-costs`, `--spill-fcost`,
  `--spill-cost psr`, `spillway_cost`) stays, with this cost on top.
  The C++ default is unchanged.
- **ose2gtopt prices unserved energy at the first failure unit by
  default.**  New flag `--falla-segments first|all` (choices, help and
  default shared with `plp2gtopt --falla-segments` / `sddp2gtopt
  --deficit-segments` through `gtopt_shared.cli_flags`).  The default
  `first` (owner decision 2026-12-10: one failure level in every
  converter) gives each demand one `fail_segments` entry covering 100 %
  of its load at the cost of the first `CenFalPar` unit (lowest
  `CenITra`; the cheapest in the CNE databases); before, every demand
  carried the full curve, now `--falla-segments all`.
  `demand_fail_cost` stays the cheapest unit.  Results change only where
  a demand is curtailed beyond its first unit's share (5 % in the CNE
  databases): that energy is now priced at the first unit's cost.
  `cases/pncp_sic2006_2m` is regenerated with `first` (same Parquet
  inputs).  plexos2gtopt is unchanged (one `VoLL` per region, no
  failure curve).
- **ose2gtopt: unlimited lines are lossless, with one flow variable.**
  A line OSE2000 does not limit (`LinFMax = F`) is now gtopt's unlimited
  line: no `tmax`, `line_losses_mode = none` (one free signed flow
  column per block, no loss columns or rows; KVL still holds on its
  reactance).  Before, it kept losses over `loss_envelope` = its rating,
  with the loss above the rating priced at the `demand_fail_cost` (in
  `pncp_sic2006_2m` 4.6 GWh at 332.752 USD/MWh, 1.54 M USD of a
  34.34 M USD objective that moved with the VOLL).
  `--unlimited-line-loss-envelope` (on under `--legacy-profile ose2000`)
  keeps OSE2000's losses, with the loss above the rating at
  0.1 USD/MWh; `--unlimited-line-loss-overflow-cost` is removed.
  `pncp_sic2006_2m`: objective about 32.80 -> 31.12 M USD.
- **ose2gtopt network reduction: the equivalents' overflow loss at
  0.1 USD/MWh, not the VOLL.**  Every lossy equivalent whose flow may
  pass its `loss_envelope` (unlimited corridors, Kron fill-ins,
  `--equivalent-loss-envelope proxy`) gets `loss_overflow_cost` =
  0.1 USD/MWh (`gtopt_shared.loss_overflow.LOSS_OVERFLOW_EPS`): that loss
  is physical, not a limit violation.  Before, it was left at gtopt's
  default (`demand_fail_cost`), which also dropped the price the
  members carried.  `--equivalent-loss-overflow-cost C|gtopt` now
  applies to all of them (was `proxy` only) and also reaches the L1
  level of `--method cascade`; `gtopt` restores the old price.

### Changed
- **The HiGHS barrier stays IPX by default; HiPO is an opt-in.**
  `barrier_solver: auto` (the default) now runs IPX
  in every method (monolithic, SDDP, cascade, MIP IPM), as gtopt did
  before HiPO was shipped.  With `auto` = HiPO the eflow SDDP forward pass
  stalled: lower bound 11.6111 instead of the 11.7222 golden IPX reaches.
  HiPO stays shipped and checked (release smoke with
  `barrier_solver: hipo`); ask for it with `barrier_solver: hipo`
  (global or per pass).  The plugin's one-time "HiGHS barrier: HiPO" line
  appears only when HiPO is requested.  No new option.
- **HiPO is a required dependency of the HiGHS plugin, and is shipped.**
  HiPO (HiGHS's parallel interior point, `barrier_solver: hipo`) is
  available wherever gtopt is built or shipped; a HiGHS without
  HiPO silently ran the serial IPX (the 1.3.0 release tarball carried
  only `libhighs.so.1`, so its barrier was IPX).  The release tarball and
  the sealed package now ship `libhighs_extras.so` (HiPO) and
  `libopenblas.so.0` next to `libhighs.so.1`, and the release checks
  that an IEEE 9-bus barrier solve runs HiPO (`tools/check_hipo_smoke.sh`).
  Configure reports `HiGHS enabled (1.16.1) with HiPO`; a HiGHS without
  HiPO is a warning, and an error in Release builds
  (`GTOPT_HIGHS_REQUIRE_HIPO`, default ON for `CMAKE_BUILD_TYPE=Release`).
  The plugin logs once which interior-point code a barrier solve runs
  (a warning when IPX stands in).  `install.sh` takes an installed or
  distro HiGHS only when it has HiPO, else builds the pin with HiPO;
  `tools/setup_sandbox.sh` builds it (`tools/build_highs_hipo.sh`, into
  `~/opt/highs-1.16.1`, or `~/opt/highs-1.16.1-hipo` next to a build
  without HiPO, which FindHiGHS now prefers); the sealed static build
  links HiPO in (`tools/build_sealed_deps.sh`, OpenBLAS commit-pinned).
  Licences: HiGHS stays MIT; HiPO adds METIS (Apache-2.0), AMD
  (BSD-3-Clause), QDLDL (Apache-2.0), RCM (MIT) and OpenBLAS
  (BSD-3-Clause), all compatible with gtopt's AGPL-3.0 and listed in
  `THIRD_PARTY_NOTICES.md` (now in the release tarball) and the SBOM.
- **The release tarball is an install tree, and it solves.**
  `gtopt-<tag>-linux-x86_64.tar.gz` used to be flat (binary, plugin and
  libraries side by side, no `share/`): with 1.4.0's fixed
  install-relative defaults file (`<exe_dir>/../share/gtopt`) every solve
  from it stopped with "defaults file ... not found".  It is now made by
  `cmake --install` (`tools/package_release_tarball.sh`): `bin/gtopt`,
  `lib/libspdlog.so.1.17`, `lib/gtopt/plugins/` (HiGHS plugin, libhighs,
  HiPO, OpenBLAS), `share/gtopt/` with the install manifest, and the
  licence files; the release extracts it elsewhere and solves
  `cases/ieee_9b` with barrier on HiPO before uploading.  `install.sh`
  already expected `bin/gtopt` in the tarball.  Only the plugins the
  build produced are installed (`GTOPT_INSTALL_BUILT_PLUGINS_ONLY`).
  Fixed with it: a plugin's `$ORIGIN` RUNPATH entries never worked
  outside sealed mode, because the plugin is dlopen()ed from its verified
  descriptor (`/proc/self/fd/<n>`, the 1.4.0 verify-to-load race fix) and
  the loader expanded `$ORIGIN` to `/proc/self/fd`; the libraries a
  plugin finds through `$ORIGIN` (libhighs next to the HiGHS plugin) are
  now loaded first from the plugin's real directory
  (`origin_dependencies`).  Before, a relocated tree only worked while the
  build host's HiGHS path still existed.  The sealed loader has the same
  `/proc/self/fd` mapping, so HiGHS could not dlopen() HiPO's
  `libhighs_extras.so` there (barrier fell back to IPX); it now verifies
  and loads that manifest-listed companion together with libhighs
  (`sealed::dlopen_companions`).
- **Installs no longer carry spdlog's development files.**  spdlog's own
  install rules (headers, `lib/cmake/spdlog`, `spdlog.pc`, the
  unversioned `libspdlog.so`) run only with `GTOPT_INSTALL_LIBRARY`; a
  normal install gets just `lib/libspdlog.so.<soname>`, listed in the
  install manifest.  The sealed package's "nothing unlisted" gate failed
  on them.
- **Solver plugin ABI 24** (`k_solver_abi_version`; 1.3.0 shipped
  ABI 20).  Plugins built for 1.3.0 or earlier do not load in 1.4.0:
  rebuild out-of-tree plugins against the 1.4.0 headers.  The in-tree
  plugins (CPLEX, HiGHS, Gurobi, MindOpt, CBC / CLP, SCIP, cuOpt) are
  built with gtopt and need nothing.
- **`sddp_options.exchangeability_check` defaults to `input`** (was
  `full`): the scene comparison runs on the input data (milliseconds, any
  case size) instead of rebuilding every (scene, phase, aperture) LP.
  `full` / `sample` keep the former LP-only check, the new `both` runs
  the input check plus the LP `full` audit.

- **LNG surplus is released by contract (`LngTerminal.surplus_mode`),
  never by a penalty-priced slack.**  `hard` (take-or-pay: the gas must
  be used, else the LP is infeasible), `reroute` (release column at
  `diversion_cost`, default 3.21 \$/m³ = 0.15 \$/MMBtu) or `flare` (O&M
  `spillway_cost`, default 1.1 \$/m³; the room dual is then ≥ −1.1 \$/m³,
  so no strongly negative CMg).  Unset keeps the former LP (columns from
  the `diversion_*` / `spillway_*` data; none = `hard`).  Flare emissions
  are reported, never priced: the flare mass appears in the new
  `LngTerminal/flare_co2_sol`, `flare_ch4_sol`, `flare_co2e_sol` outputs
  [t].  The LNG example cases give the tank-fed plants their non-fuel VOM
  only (3 \$/MWh); `cases/lng_bog_room_2w` / `lng_bog_divert_2w` /
  `lng_bog_flare_2w` show the three modes against free renewables.
  `validate_planning` warns on a priced `Fuel` of a tank-fed unit.

- **Unlimited lines are lossless by default.**  A line with no `tmax`
  (or a placeholder cap >= 9999 MW, e.g. 99999 / 1e6 / 1e30), no
  `loss_envelope` and no expansion is built lossless, as one free signed
  flow column, whatever the loss mode (one info line per run lists
  them).  `model_options.unlimited_line_losses = tangent_signed_flow`
  keeps their losses over the physical range of the system; `keep`
  restores the previous behaviour.  Cases whose unrated branches carried
  losses get lower losses and objectives.

- `install.sh`: a side install, `--prefix` naming another directory than
  the default (`~/opt/gtopt`; `/opt/gtopt` as root), no longer rewrites
  the `>>> gtopt >>>` block of your shell rc file; it writes the env
  scripts and prints the `. <prefix>/env` line (`--shell-setup
  scripts`).  Rewriting the block silently changed the
  default `gtopt` of every new shell, on shared hosts too.
  `--shell-setup rc` keeps the old behaviour (make the side install the
  default); new alias `--no-shell-setup` = `--shell-setup scripts`.

- **gtopt-daily: cascade levels stop on convergence.**  `gtopt-daily
  build` no longer caps `L0_lp` at 30 and `L1_week1_mip` at 3
  iterations: each level stops on gtopt's convergence criteria, and the
  base's global `sddp_options.max_iterations` is dropped.
  `--lp-iterations N` / `--mip-iterations N` keep the fixed counts.

- **SDDP apertures: `cold` / `reduced_cost` really solve cold on HiGHS.**
  HiGHS re-optimizes off any valid resident basis, so these modes used
  to chain the apertures of a chunk like `warm`; the aperture solver
  now clears the basis between their solves (a no-op on CPLEX and the
  other backends).  **Results change on HiGHS:** bounds and the SDDP
  path under `aperture_solve_mode = cold | reduced_cost` can differ from
  the previous release.  Under `warm` (the default), `aperture_dedup`
  and `aperture_solve_order` change the warm-start chain, so at a dual
  degenerate trial state they can pick another (equally valid) dual
  vertex and change the SDDP path; the cuts stay valid.

- **Every LP / MPS model file is compressed and written through the file
  layer**. `--lp-file model.lp` now produces
  `model.lp.zst` unless `--lp-compression none` is given
  (`lp_compression`, default **zstd**); only the inline zstd / zlib
  codecs are used, and the external compressor programs are no longer
  run (other codec names fall back to zstd).  A failed `--lp-file` write
  is an output write failure (exit 7); a failed diagnostic dump logs a
  warning and the run continues.  This also removes a data race when
  parallel aperture tasks dumped LP debug files at once.

- **plp2gtopt: reservoir spill goes to a sink by default** (owner
  decision 2026-12-06: zero-cost spill out of the basin is the default
  until there is a reason otherwise).  Spilled water can no longer be
  reused downstream, so the LP has no incentive to spill past a capped
  outlet (the Ralco → Pangue → Angostura bypass of the plpralco limit):
  `VertMax > 0` reservoirs spill on their drain (capacity `VertMax`,
  cost 0) instead of a CVert-priced `_ver` arc.  `--spill-destination
  downstream` restores the old routing; `--spill-downstream NAMES` keeps
  it for listed reservoirs, by default the small CEN head ponds whose
  spill is turbined downstream (`PEHUENCHE,PANGUE,PILMAIQUEN,CIPRESES`;
  Ralco stays on the sink).  Every drain now carries an explicit
  `spillway_capacity` (`--spillway-capacity source|legal|none`, default
  `source`: PLP `VertMax`, else the cited
  `plp2gtopt/data/cl_spillway_capacity.csv`, else 6000 m³/s, logged).
  `--pehuenche-spill-route direct` (default) sends PEHUENCHE's spill to
  COLBUN instead of PLP's CMNTronco canal node (`plp` keeps it);
  `--cipreses-outlet capped|plp` (default `plp` until a cited Invernada
  bottom-outlet capacity exists) models the non-turbine release as a
  capped, cost-free bottom-outlet waterway.  The Costo de Rebalse stays
  opt-in (`--plp-spill-costs`).

- **Demand `emin` formulation option, default `served`**
  (`Demand.emin_mode`, `model_options.demand_emin_mode`).  `served`: the
  floor acts on the demand's served load, `Σ Δ·load + eshort ≥ emin` per
  stage (or per day with `emin_period = "day"`), the shortfall priced at
  `ecost`, a hard row without `ecost`.  `lman`: the legacy PLP path,
  byte-identical to the former default (an extra per-block load `lman`,
  rewarded at `ecost` with the fallback top tranche → `fcost` →
  `demand_fail_cost`).  **Behaviour change:** a demand with `emin` and
  neither `emin_mode` nor `emin_period` used `lman` and now uses
  `served` (validation warns); set `emin_mode: "lman"` (or the global
  option) to keep it.  When the floor is met and the ordinary load is
  worth nothing (`fcost: 0`) both give the same dispatch and the
  objective differs by the constant `ecost · emin` (× probability ×
  discount); with `fcost > 0`, `served` counts the ordinary load toward
  the floor, `lman` adds it on top.  `plp2gtopt --management-factor` now
  emits `emin_mode: "lman"`.  No case or golden in this repository sets
  a demand `emin`.

- **Declared per-unit lines use the system base**.
  With `model_options.line_impedance_units = "pu"` a line without
  `voltage` reads R / X in p.u. on `model_options.ac_check_base_mva`
  (default 100 MVA): `x_τ = X/S_base`, loss `R·f²/S_base`,
  `angle_max_deg` cap `S_base·δ/X`.  Undeclared, a line without voltage
  keeps `V = 1`, so every existing case keeps its LP.  When
  `line_impedance_units` is declared, the mixed-units error is skipped
  (the declared convention replaces the voltage heuristic) and
  `validate_planning` checks the convention instead.
  `pp2gtopt` declares its lossless output (R / X in p.u. on 100 MVA, no
  `voltage`), so its `phase_shift_deg` acts on the right base.
  Physical-unit output (losses, `--ac`) declares nothing.  New
  `lp_matrix_options.kvl_theta_row_scale` (on only under
  `line_impedance_units = "pu"`): the node_angle KVL rows carry the row
  scale `1/scale_theta`.  It is numerics only (objectives agree within
  1e-9 relative on the 89 cases / goldens; a few duals move by about
  1e-3 USD, solver tolerance).

- **Declared zero-impedance ties are logged at info, not warned about.**
  A line with `reactance: 0` exactly (scalar, or an inline schedule of
  zeros) is a declared tie (bus coupler, PLP/PSR auxiliary-bus link) and
  is now reported in one info line with the count and first names.  Only
  a NONZERO reactance below the tie floor (ambiguous data) keeps its
  `(line_reactance)` warning.  The LP is unchanged: both are ties.

- **The result files of a (scene, phase) cell are written on the pool
  task's own thread** instead of one writer thread per file (~55 per
  cell); the former writer and its `GTOPT_OUTPUT_SHARD_THREADS` switch
  are removed.  On the CEN 2-year case it was 3.7x slower and used
  ~1400 threads.

- **HiGHS 1.16.1 is the reference version** (was 1.16.0): it fixes MIP
  presolve / solver bugs that could report a feasible MIP infeasible or
  return a suboptimal "optimal" solution, user solutions lost in the MIP
  solution callback, a slowdown reading the CPU topology, heap corruption
  on clock steps and the `objective_bound` handling.  CI, `install.sh`,
  the sealed packages and the configure-time pin all move to 1.16.1;
  rebuild gtopt against a HiGHS 1.16.1 install.

- **GasPipe line pack on the common storage base (`StorageLP`).**  The
  pack is a StorageLP stock (`energy_balance`, `eini` pinned at
  `linepack_ini`, the cyclic close `LP_end ≥ linepack_ini` as the base's
  `efin` row on the horizon's last stage): only `linepack_def` (the
  pressure relation) stays the pipe's own row.  New: the pack is an SDDP
  state across phases (`efin` → `sini`), so `linepack_cyclic: false` is
  accepted with any number of phases and the cyclic close binds at the
  horizon's end, not at each phase's.  Same optimum as before on every
  gas case (LP rows renamed: `linepack_balance` / `linepack_end` →
  `energy_balance` / `efin`).  Outputs: `GasPipe/linepack_sol` (kept),
  `linepack_dual` (replaces `linepack_balance_dual`; positive value of
  stored gas, $/km³), `eini_sol` / `sini_sol` / `efin_sol`.

- **EmissionZone `cap_window` cumulative emissions on the common storage
  base (`StorageLP`).**  The running total is a StorageLP stock like the
  `AllowancePool` bank — a free level per block (`free_level`), the
  stage chain and the SDDP state from the base, a window start as a
  fresh start column pinned at 0 (`break_stage_chain` inside a phase, an
  unlinked `sini` via `skip_state_link` across a phase boundary).  Same
  optimum on every `cap_window` case (rows per block instead of per
  stage).  Outputs: `EmissionZone/cumulative_sol` per block (was per
  stage; the stage-end total is `efin_sol`), `cumulative_dual` per block
  (positive), `eini_sol` / `sini_sol`.

- **StorageLP base options** (all storages): `StorageOptions::eini` /
  `efin` (start level / terminal target given by the element instead of
  its `eini` / `efin` field), `free_level` (a signed stock: no floor on
  any level column), elements without `emin` / `emax` / `ecost` /
  `soft_emin` / `eini` / `efin` fields (empty schedules), and the
  `energy_sol_name` of `add_to_output`.  Unset, the LP of every storage
  is unchanged.

- **SDDP `basis_cross_mode` default `off`** (was `full_cross`).  On a
  2-year national hydrothermal case `off` is faster per iteration: the
  forward pass is barrier without crossover, and the forward-basis seed
  of each aperture chain cost as much as a cold dual (~7.8k pivots in
  iteration 1).  plp2gtopt no longer writes `basis_cross_mode:
  full_cross`.  `full_cross` and the other modes stay selectable.  New
  `sddp_options.aperture_warm_presolve` (default false) keeps presolve
  on for the warm aperture re-solves (CPLEX).

- **Battery unit commitment is opt-in.**  A bus-form battery used to get
  a synthetic, LP-relaxed, cost-free discharge Commitment `uc_<bat>_gen`
  even without any commitment input; on a 2-year national case SDDP that
  was 205 columns, 410 rows and 615 non-zeros of dead weight per phase.
  Now `uc_<bat>_gen` exists only with `Battery.commitment = true`, an
  explicit battery-mode Commitment, or the new legacy option
  `model_options.battery_commitment_synthetic = true` (default `false`),
  which restores the old always-on synthesis.  That option is honoured
  under `method = monolithic` only: under `sddp` / `cascade` it is
  ignored with a warning, and battery UC from `Battery.commitment` or an
  explicit Commitment stays allowed there, with a warning that it turns
  the phase LPs into MIPs.  The optimum does not change (the relaxed u
  was free), except where an element read that status: a user constraint
  on `commitment("uc_<bat>_gen")` now fails with an error naming the
  options, and a ReserveMarket priority cut in which `<bat>_gen` bids
  becomes a constant.  `plexos2gtopt` sets
  `battery_commitment_synthetic` whenever it emits a `uc_<bat>_gen`
  reference (PLEXOS Battery *Units* coefficients); the `rm_4b_*`
  reserve-market cases set it too, so their goldens stay valid.

- **SDDP aperture pass: no per-visit collection rebuild**
  (`lp_matrix_options.aperture_resident_collections`, default `true`).
  Under `compress` / dropped collections, the element types an aperture
  step updates (Flow with its AR rows, the generator / demand / capacity
  profiles) stay resident, so the backward aperture step no longer
  re-creates every collection and re-flattens the cell (102 rebuilds per
  iteration on a 2-year national case).  An evicted cell still rebuilds.
  Cuts and bounds are unchanged; the run log reports the rebuild count
  and the bytes of the kept types.  `false` restores the per-visit
  rebuild.

- **SDDP / cascade write-out replays an output plan instead of
  rebuilding the element collections** (`lp_matrix_options.output_plan`,
  new default `capture`).  Each cell records, right after its first
  build, what the write-out needs (stream keys, uids, grid slots, LP
  indices, factor family) and replays it against the solved LP, so the
  dropped collections are no longer re-flattened at write-out.  On a
  2-year national case (104 cells): write-out 2.7–4.2 s → 0.8–1.5 s,
  peak RSS 1.40 → 1.27–1.32 GB, all 147 Parquet files identical at
  1e-12.  `output_plan: rebuild` restores the previous path.

- **Smaller result files: new output layout defaults** (each behind an
  option, the former writer one setting away; see
  [usage.md](docs/usage.md), "Output file layout and precision").  A
  2-year national case, `per_scene`: 12.24 MB -> 4.74 MB (98 files),
  `per_phase` 11.86 MB -> 8.06 MB; the solution is unchanged.  New
  options: `output_row_group_rows` (65536); `output_key_encoding`
  (`delta`: DELTA_BINARY_PACKED key columns); `output_value_encoding`
  (`auto`: plain values, byte_stream_split only for a float64 trimmed to
  <= 20 bits); `output_compression_level` (3 with zstd); 0 / `dictionary`
  / `byte_stream_split` restore the former encodings;
  `output_drop_rounded_zeros` (`true`: `_sol` / `_cost` rows whose stored
  value rounds to 0 are dropped); `output_write_empty` (`true`, as
  before; `false` removes the schema-only files of empty streams);
  `output_precision` = `float32` (default) | `bits` | `full` with
  `output_mantissa_bits` (24: float64 with the mantissa rounded to N
  significant bits, no float32 underflow).

- **`per_scene` write-out scheduling.**  New `output_flush_parallel`
  (default `false`): each ready file is written by its own pool task,
  ahead of the queued cells.  The cells written with the probe are
  retired concurrently instead of one after the other (no cell finished
  between 0.5 s and 1.8 s of the write-out on a 2-year national case),
  and the two probe cells run on the pool with the first cells
  (`output_probe_overlap`, default `true`; they used to be written
  alone on the main thread — 1.3 s of its 5.8 s write-out).  A new log
  line splits the write-out time into open, encode, close, queue and
  final-flush time.

- **Behaviour change: result streams are written one file per scene
  (`output_partition = per_scene` is the default).**  Each stream is
  `<field>.parquet/scene=<S>/part.parquet` (CSV
  `<field>_s<S>.csv[.zst|.gz]`) with one row group per phase and an
  explicit `int32` `phase` column, instead of one file per (scene,
  phase): about `num_phases` times fewer files.  A hive-dataset read of
  the stream directory gets the same columns either way, and every gtopt
  Python tool reads both layouts (`gtopt_shared.output_reader`).  Scripts
  that hard-code `_s0_p0` / `phase=0` paths must read through a
  layout-agnostic reader or set `"output_partition": "per_phase"`.  The
  `--results` importers of `plp2gtopt`, `plexos2gtopt` and `sddp2gtopt`
  follow the case's `output_partition` the same way (unset =
  `per_scene`).

- **Integer / binary `_sol` streams are written dense
  (`options.output_dense_integer`, default `true`).**  Primal tables
  omit exact zeros, so `Commitment/status_sol` or
  `LineCommitment/status_sol` showed only the `1` blocks and an off unit
  or an open line was invisible.  Every `_sol` stream whose LP column is
  declared integer (commitment status / startup / shutdown, line
  switching, battery mode binaries, integer expansion modules, ...) now
  carries explicit `0` rows, in both writers and both partitions
  (`per_phase` / `per_scene`), Parquet and CSV.  Continuous streams stay
  sparse; `--set output_dense_integer=false` restores the former output
  byte for byte.

- **Usage errors exit with 2** (was 1): unknown flag, bad flag value,
  missing `--config` / allowlist file, bad `--plugin-check` /
  `--security-checks` / `--plugin-trust` values and "no planning files
  given", as [usage.md](docs/usage.md) documents for input errors.

- **No hand-rolled JSON / CSV** (`tools/check_handrolled_io.py`).  The
  JSON status documents are built as structs and written by a library
  (same keys and value types; non-finite numbers are left out instead of
  producing invalid JSON; user strings are escaped; `cascade_progress.json`
  decodes `\uXXXX` escapes).  The Python readers / writers of
  `solution.csv`, the golden CSVs, PSR `.dat` / graf files, AEMO traces,
  the gtopt2plexos block layout and sddp2gtopt `boundary_cuts.csv` use
  the `csv` module (quoted names with a comma now round-trip).  A
  pre-commit check refuses new hand-rolled JSON / CSV in C++ and
  Python; the remaining canonical / signed layouts and non-CSV formats
  are listed with a reason in `tools/handrolled_io_allow.txt`.

- **Closed by default.**  gtopt's scripts, installed launchers, tests
  and binary no longer pick up code from outside their own install or
  checkout; every opening is explicit and warns.  `install.sh --python`
  / `--ai` launchers run the venv Python with `-I`
  (`GTOPT_ALLOW_EXTERNAL_PYTHON=1` per run, `--open-launchers` for the
  old ones).  The Python tools run the `gtopt` / `plp2gtopt` / ... of
  their own install (`GTOPT_BIN` > `<venv>/gtopt-bindir` > the
  checkout's build tree > the install's scripts dir), never a bare `PATH`
  search (`GTOPT_ALLOW_PATH_TOOLS=1`); the CI artifact cache is no
  longer searched implicitly.  `gtopt.operators` entry points load only
  with `GTOPT_ALLOW_EXTERNAL_OPERATORS=1`.  An installed gtopt loads
  plugins only from `<prefix>/lib/gtopt/plugins` (a build tree from its
  own plugin dirs); `$GTOPT_PLUGIN_DIR` outside that tree is ignored
  with a warning unless `--allow-external-plugins`
  (`GTOPT_ALLOW_EXTERNAL_PLUGINS=1`); `LD_PRELOAD` / `LD_AUDIT` /
  `LD_LIBRARY_PATH` warn in an installed gtopt and are an error with
  `--strict-loader` (`GTOPT_STRICT_LOADER=1`).  pytest stops when a gtopt
  package resolves outside the checkout or a stray gtopt distribution is
  installed (`GTOPT_TEST_ALLOW_EXTERNAL=1`); every CTest test gets the
  checkout's `scripts/` first on `PYTHONPATH`
  (`GTOPT_TEST_HERMETIC_PYTHON`).  `install.sh --check` and
  `tools/setup_sandbox.sh --check` report stray gtopt distributions.
  See [docs/security.md](docs/security.md#closed-by-default).

### Added
- **Generator carries its inertia data: `Generator.inertia_constant` (H [s])
  and `Generator.rated_power` (S [MVA]).**  The unit's source of truth:
  an `InertiaProvision` of the generator inherits each value when its own
  field is unset (`effective_inertia` in `inertia_provision.hpp`); a
  provision value set *and* different from the Generator's wins for the
  inertia LP, and the V3 coherence check flags the contradiction with the
  dynamic model naming the origin ("inherited from Generator" vs "set on
  InertiaProvision").  No LP change: same columns, same counts.
  pf2gtopt stamps both fields on the planning generators from the dynamic
  data (DGS `TypSym` tag/h + machine-data overlay, the same effective H/S
  the side-car machine records carry); psse2gtopt emits `rated_power`
  from the RAW `MBASE` (H stays on the DYR side).  The naming dialects
  decide the fields (plexos "Inertia Constant", pypsa "H", plp "InerciaH"
  for `inertia_constant`) and the unit registry records the units.

- **`Bus.shunt_p`: constant-conductance shunt [MW at 1 p.u.].**  The pair
  of `shunt_q`: `network_from_system` now feeds `acpf::Network::g_shunt`
  from it (the AC power flow consumes `shunt_p·|V|²`), replacing the
  hardcoded zeros; the DC LP ignores it.  Decided in every naming dialect.

- **`model_options.f_base`: nominal system frequency [Hz].**  Carried in
  the operating-point hand-off so gtopt-stability does not fall back to
  its built-in 50 Hz default: serialized in the planning like any other
  model option and emitted as the `f_base` column of
  `ac_check_op_meta_*` (NaN when unset).  Consuming the value on the
  stability side is a separate change.

- **`Demand.zip`: the ZIP voltage-dependency composition of a load.**
  Six [p.u.] coefficients `pz/pi/pp/qz/qi/qp` with
  `P = (pz·|V|² + pi·|V| + pp)·P₀`, `Q` likewise; all-zero (or unset) is
  the fixed PQ load of today and the planning LP keeps treating the
  demand as fixed P — it is physical load data of the gtopt-stability
  hand-off.  The V4 coherence family gains `V4.zip`: the two sides must
  declare the same composition coefficient by coefficient.

- **Scene exchangeability decided from the input**.
  New `Scene.exchange_group`: scenes of one group share the same future
  (SDDP `cut_sharing_mode = one_phi` needs one group, `exchangeable`
  shares inside each group).  plp2gtopt, sddp2gtopt and gtopt_daily
  write it with one reason per split (only `--legacy-profile cen`
  deshielo phases, phases without apertures or per-scene boundary cuts
  split the scenes) and turn a requested `one_phi` over several groups
  into `exchangeable` / `multicut` with a warning.  gtopt checks it on
  the input before building the LP (scene-indexed fields of phases >= 1
  not overwritten by the apertures, in-scene probabilities, user
  constraint scenario domains, per-scene boundary cuts): a contradicted
  declaration or `one_phi` over several groups is a validation error
  naming the field, the scenes and the phase; deshielo phases always
  warn.

- **Logging can neither lose a warning nor hang a run**
  . New `--log-async-policy`: the default `nonblocking`
  never makes a thread wait more than a few ms — lines below warn are
  discarded (and counted) when the 65536-line queue is full; a warning
  or error waits at most 5 ms for room and otherwise is written to
  stderr with a non-blocking write (counted).  `block` makes every line
  wait, `overrun_oldest` restores the old eviction behaviour, `sync`
  (= `--no-async-logger`) uses no queue; also a `.gtopt.conf` key.  A log
  sink that fails (ENOSPC, EIO, EPIPE, ...) is counted with a
  rate-limited stderr notice instead of ending the run; every log macro
  runs inside a catch-all; a log file that cannot be created falls back
  to the console with a warning; every wait on the log worker is bounded
  (exit 5 s, phase boundary 1 s, crash 2 s).  The end of the run reports
  dropped, redirected and lost lines, log errors and flush timeouts, and
  the log file keeps its last lines on every exit path, including a
  crash.

- **Per-phase aperture weights: `Phase.aperture_probabilities`.**  An
  optional array parallel to `Phase.apertures` gives each listed entry
  its weight [p.u.] in THAT phase's backward expectation; the weight of
  an aperture is the sum of its entries, normalised over the entries the
  phase keeps (`num_apertures` truncation renormalises; a zero weight is
  not solved).  It replaces `probability_factor` × multiplicity for the
  phase, so one aperture can weigh differently in different phases
  without per-phase copies in `aperture_array`.  Used by the backward
  pass (every chunk mode, dedup, drop weighting) and the cut oracle.
  Validation: same length as `apertures`, finite, non-negative,
  positive sum (errors).  Without the list nothing changes.

- **Hydro-network hygiene: `gtopt-net hydro-check` / `hydro-reduce` /
  `hydro-recover`** (docs/scripts/gtopt_net_hydro.md), the hydro
  counterpart of the electrical leaf elimination.  Cheap checks, on by
  default: energy and free cycles; zero-cost exits a reservoir reaches
  for free; reservoirs without a spill route and without `efin_cost`;
  dangling junctions and turbines; waterways with `fmin < 0`; flow
  floors an upstream reservoir can meet by spilling below its crest; and
  run-of-river series.  Opt-in exact transformations: pass-through
  junctions and run-of-river series, `coupled` (generator tie by user
  constraint, any network) or `merged` (cumulative production factor,
  one bus), with per-plant recovery; `--fix-direction`, `--cut-arc`.
  The shared water graph is in `gtopt_shared/hydro_graph.py`.

- **LNG terminal attached to a gas network** (`LngTerminal.gas_node`,
  `regas_factor`, default 0.6 km³ of gas per m³ of LNG).  The regasified
  send-out `regas` [m³/h] drains the tank (the StorageLP outflow) and
  injects `regas_factor · regas` [km³/h] into the GasNode balance;
  `sendout_max` caps it (shared with generators linked directly to the
  tank), it has no cost (the gas is priced on the ship) and LNG is never
  vented unless `spillway_cost` is set.  Outputs `LngTerminal/regas_sol`,
  `gas_injection_sol`; PAMPL `lng_terminal.regas`.  Validation rejects
  an unknown node, a non-positive `regas_factor` and a `lng_regas`
  GasSupply at the same node (double count).  `gasnet2gtopt` emits an
  attached LngTerminal for a `lng_regas` source with `tank` data.  A
  terminal without `gas_node` builds the same LP as before.  Case
  `cases/lng_gasnode_2n`.  The emission value of the stored LNG and of
  gas at nodes is reported by `gtopt_emission_dual`
  (`LngTerminal/emission_value_dual` [tCO₂-eq/m³_LNG],
  `GasNode/emission_value_dual` [tCO₂-eq/km³]) and
  `gtopt_marginal_units.lng` (the consequential marginal emission rate
  of a tank-fed plant, `e_own + hr/(1 − α)·(e_regas − λ)` with a
  national / global boundary for rerouted cargoes; see
  [Emissions](docs/emissions.md#lng-tank-fed-plants)).

- **LNG cargo contracts: release (diversion / cancellation) and arrival
  with a hard room bound.**  With contract data, one column per stage
  releases a share `x ∈ [0, diversion_max]` of the stage `delivery`
  (`LngTerminal.diversion_cost`, `diversion_value`, `diversion_max`,
  `diversion_integer`): `fcr·D·x` leaves the tank balance and the room
  row, at `(diversion_cost − diversion_value)·D·x` (prob × discount).
  The cost is the avoidable one (reroute, cancellation fee, profit
  share); the purchase price stays sunk in `delivery_cost`.  The LP
  burns surplus gas while that is cheaper and releases the cargo
  otherwise, so the forced-use value floors at `−(c − v)/fcr` (NT GNL
  2021 Arts. 5-15 to 5-18: cancel / divert / resell before programming
  the excess).  Continuous by default; `diversion_integer` =
  all-or-nothing (MIP).  No data = no column (former LP).  Outputs
  `diversion_sol` / `diversion_cost`.  `delivery_mode: "arrival"`
  (`LngTerminal.delivery_mode`, `room_bound`) lands each stage's
  `delivery` as one cargo at the start of the stage instead of a
  constant rate over it (`"uniform"`, the default), as LNG
  annual-delivery-program / inventory-routing models do; with
  `room_bound` (default true in arrival mode) a hard row makes the tank
  have room before the ship berths — the gas is burnt beforehand (never
  vented) and the row dual `LngTerminal/room_dual` [$/m³] is the
  endogenous forced-use value.  Spot cargoes join the row in arrival
  mode.  Tests: `test_lng_terminal_arrival.cpp`; e2e `cases/lng_diversion_2s`,
  `cases/lng_room_2s`, `cases/lng_bog_room_2w` (160 000 m³ terminal,
  boil-off 0.1 %/day, heel, 150 000 m³ cargo; hand solutions in the
  READMEs).

- **SDDP solver options and one-pass stateless runs.**  Mixed LP algorithm schedule
  (`sddp_options.algorithm_switch_iteration`, `algorithm_after_switch`;
  per cascade level too): `N > 0` runs the first `N` iterations with the
  configured forward / backward algorithms and both passes switch to
  `algorithm_after_switch` (default `dual`) with `advanced_basis` from
  iteration `N`, warm-started from the per-(scene, phase) bases.  Default
  `0` = off (former behaviour); plp2gtopt cascades now emit 10 on the
  warm-up level and 2 on the later levels (a user
  `algorithm_switch_iteration` wins, cascade-wide).  New
  `solver_options.dual_pricing` (`auto` | `dantzig` | `devex` |
  `steepest`; unset = no parameter written, the former behaviour):
  CPLEX `CPXPARAM_Simplex_DGradient`, HiGHS
  `simplex_dual_edge_weight_strategy`; other solvers ignore it with one
  warning (for the SDDP aperture warm chain set it in
  `sddp_options.backward_solver_options` — devex: -16 to -22 % CPLEX
  ticks per warm re-solve on a 2-year national case. New
  `sddp_options.forward_param_profile` (`main` default | `warm`): a
  forward solve that got a seed basis keeps the forward pass's own
  method and parameters and never reads the warm-start sibling; `warm` =
  dual simplex, presolve off and the sibling.  A new per-iteration info
  line reports the SDDP warm starts (aperture chains seeded / rejected /
  unseeded and their first-solve method, warm / cold aperture solves,
  seeded forward solves).

  **SDDP without state variables runs once** (`sddp_options.stateless_mode`,
  default `auto`).  When no phase carries a state to the next (no
  storage, no expansion) and no cut is loaded, the training is skipped:
  every (scene, phase) is solved once in the simulation pass, the phases
  in parallel, with LB = UB = the sum of the phase costs (gap 0,
  converged).  A 3-phase case went from 6 iterations and 45 solves to 5
  solves.  `train` iterates and an exact zero gap stops a stateless run
  without loaded cuts; `stationary` keeps the configured rules only.
  **Repeated backward cuts skipped** (`sddp_options.cut_dedup =
  stateless | all | off`, default `stateless`): a cut equal to one
  already installed on the phase is a parallel row and is not added
  again; by default only in a problem without state variables, never
  under cut sharing across scenes.

- **LP labels, attribute catalogue and naming dialects.**  New
  `model_options.lp_label_style` (CLI `--lp-label-style`): `compact`
  (default) keeps the LP column / row labels byte-identical; `extended`
  puts the ASCII-fied element name there
  (`line_flowp_Jadresic220_II___MonteMina220_1_1_1`), resolved through a
  lazy per-simulation cache.  Design:
  the LP extended-labels design note.  PAMPL LP-variable attribute
  catalogue: one registry of the LP-variable attributes of every class;
  a term on an attribute that has no column (zero capacity,
  `lp_reduction`) is an implicit 0 instead of an "unknown attribute"
  error.  Naming dialects decide every field: each dialect lists the
  fields it spells like gtopt (`passthrough`), so a field without an
  alias is a decision, not an omission; a test keeps every dialect
  complete.  `model_options.lp_reduction` covers more elements (default
  still `false`): zero-capacity junction drains, pump capacity rows,
  zero fuel offtake floors, zero priced reserve requirements, idle gas
  supplies and demands and zero carrier demands build no column / row.

- **Controllable phase-shifting transformers.**  `Line.phase_shift_mode
  = "controllable"` makes the PST angle α [deg] a per-block LP column
  within the per-stage range `phase_shift_min_deg` / `phase_shift_max_deg`
  and replaces the fixed `phase_shift_deg` in the DC KVL row, `f = (θ_a
  − θ_b − α)/x`, in both `kirchhoff_mode`s; an optional
  `phase_shift_cost` [$/(deg·h)] tie-breaks |α| (default none).  Outputs
  `Line/phase_shift_angle_sol` [deg] and `Line/phase_shift_angle_cost`
  (marginal value of the angle range); the AC checks (`ac_check`, AC-OPF)
  use the solved angle per block; PAMPL attribute
  `line.phase_shift_angle` [deg].  A controllable PST may also carry a
  `LineCommitment` (OTS) or be an expansion candidate: the KVL big-M
  (node_angle, OTS and candidate rewrite) counts the angle range.
  Validation: missing / non-finite range, `min > max`, negative cost, a
  switchable or uninstalled-candidate PST are errors.  Literature case
  `cases/pst_3bus` (Kirschen & Strbac 2004 §6.3.2 with a PST on line
  1-2: 2835 → 2710 \$/h, angle dual −1250 \$/(rad·h)).  plp2gtopt
  `--controllable-pst off|on|CSV` (default `on`; `--legacy-profile cen`
  selects `off`, the source PLP mapping, unless the flag is given) marks
  lines from the cited table `plp2gtopt/data/cl_pst.csv` (Cerro Navia
  220 kV PST, ±18.5° nameplate, CEN Infotécnica); plp2gtopt and
  plexos2gtopt take `--pst <line>:<min_deg>:<max_deg>` (repeatable) on
  top of the packaged table.

- **Hydro time modelling: regulation ponds, storage cycle windows and
  water travel time.**  Regulation ponds of hydro plants
  (`Turbine.regulation_volume` [hm³], `regulation_vmin`,
  `regulation_cycle` = `daily` | `weekly` | `stage`, `regulation_energy`
  [MWh], `regulation_source`, or `regulation_hours` [h] of the turbine
  flow capacity; data only by default): `model_options.regulation_ponds =
  cyclic` (default `off`) turns every pond with energy >=
  `regulation_pond_min_mwh` (default 0.5 MWh) into a cyclic storage, a
  Reservoir `<turbine>_pond` on the plant intake, so balance, bounds,
  close and outputs come from the storage base; valid under SDDP (no
  cross-phase state).  Storage `cycle_window` (`Reservoir.cycle_window`,
  `Battery.cycle_window` [h]): in a closing stage, the level returns to
  the stage start level at every window boundary (e.g. 24 = one cycle
  per day inside a chronological week).  Water travel time on waterways
  (`Waterway.travel_time` [h], `travel_mode` = `none` | `lag` | `buffer`,
  `travel_buffers`, `initial_transit_flow` [m³/s]; global switch
  `model_options.use_water_travel_time`, default `false`; applied only
  in `method = monolithic`, never under SDDP / cascade): water released
  at `junction_a` reaches `junction_b` τ hours later — `lag` is a pure
  translation with an exact time-overlap split, `buffer` a cascade of
  linear reservoirs (Nash, implicit Euler, mass-conserving).  The water
  in transit at each stage end is a cross-phase state variable like a
  reservoir `efin` (buffer mode: `buffer_1..n`); the horizon starts with
  the steady-state volume `0.0036·τ·initial_transit_flow` (unset =
  empty, warned once).  The same fields, and one shared routing
  (`WaterTravelRoute`), delay every water link: the Turbine built-in
  outlet, the Reservoir spill, the FlowRight return / bypass and
  filtration through its seepage waterway; each in-transit volume is its
  own cross-phase state.  `plexos2gtopt` maps PLEXOS `Waterway.Traversal
  Time`; `plp2gtopt --travel-time-table CSV` fills those fields from a
  table keyed by element + link kind.  Geographic estimates for the
  Chilean basins: internal geographic analysis.

- **Ecological and hydrology-dependent minimum flows.**  plp2gtopt
  reads `plpmanqeco.dat` (the file CEN ships with the monthly PLP since
  October 2026 — PALMUCHO, PANGUE, ANGOSTURA, B_LaMina) and maps it per
  stage onto the release of each central (turbine flow + spill to the
  same downstream junction), routed through a `<central>_eco` junction
  whose `<central>_eco_min` waterway carries the floor and
  `<central>_eco_free` the rest. New option
  `--eco-flow-mode cap|hard|soft|drop|volume|reach` (default `cap`: the
  floor is `min(QMin, stage-mean natural inflow)`, hard; `hard`: QMin;
  `soft`: QMin priced at `--eco-flow-fcost`; `drop`: the old
  warn-and-ignore; `volume`: a volume-dependent relaxation on top of the
  cap; `reach`: the floor capped per stage at the water that can
  physically reach the central), per central with `--eco-flow-mode-for`,
  `--eco-flow-vol-ref`, `--eco-flow-vol-threshold-for` and
  `--eco-flow-mode reach` evidence from the case topology.  See
  `docs/scripts/plp2gtopt.md`, "Ecological minimum flows".  New
  hydrology-dependent minimum flows (`Waterway.fmin_rule`,
  `FlowRight.fmin_rule`; opt-in): a `bound_rule` object with `"axis":
  "inflow"`, `"flows": [...]` and `"aggregate": "block" | "stage_mean"`
  makes the floor a piecewise-linear, clamped function of the SAME-STAGE
  natural inflow, `fmin = clamp(a + k·Q, floor, cap)`, instead of a
  fixed rule that dry hydrologies cannot deliver.  It is evaluated as
  data per scenario, per SDDP backward aperture and per sampled forward
  realization (a column-bound delta after the Flow update), so every LP
  stays convex and the policy stays non-anticipative; Flows with
  `inflow_model` are refused.  Cases without a rule are unchanged.

  **Global line-loss override** (`model_options.line_losses_override`,
  default `false`; CLI `--no-line-losses`).  Per-line `use_line_losses`
  / `line_losses_mode` still win over the global ones by default, so a
  case with `use_line_losses: true` on its lines (e.g. `ose2gtopt`
  output) could not be run without losses.  With the override set, the
  global `use_line_losses` / `line_losses_mode` applies to every line
  (one INFO line counts the overridden lines); `--no-line-losses` sets
  `use_line_losses = false` plus the override.  Without it, a global off
  that leaves lines with their own losses logs one warning with the
  count and the hint `set model_options.line_losses_override=true to
  force`.  Inherited by later cascade levels like any model option.

- **Whole-system AC check of the mixed DC + LinDistFlow model**
  . `ac_check` used to skip every `network_model =
  "lindistflow"` case and `ldf_ac_check` covers only the LinDistFlow
  areas, so the DC backbone of a mixed T&D case was never AC-checked.
  New `model_options`, all opt-in (defaults keep the old behaviour):
  `ac_check_lindistflow = skip | system` (`system`: one AC power flow
  per checked block over the DC zone and the LinDistFlow zone together),
  `ac_check_slack_buses` (explicit slack per island, by name or uid),
  `ac_check_voltage_control` (default `true`; `false` turns every unit
  PQ) and `ac_check_pv_dispatched`, `ac_check_q_limits_retry` (a power
  flow that fails with every PV bus at its set point is re-solved with
  the PV buses beyond their Q range held at that limit).  `ac_check_cold_start`
  gains `ldf`.  PV units use the existing `Generator.vset` / `qmin` /
  `qmax` / `smax` with PV → PQ switching at the limit.  No LP change.
  E2E `e2e_itdep36_c1_ac_system` on the Muñoz-Delgado et al. 36-node T&D
  case and `cases/aysen_sea` (mixed variant now runs it on the default
  block subset; README "AC validation").  `gridrecon2gtopt`: plant
  `vset` and the study key `system_ac_check`.

  **AC check merges the LP's zero-impedance ties**
  (`model_options.ac_check_tie_mode`, default `merge`; `floor` = the
  behaviour before).  The lines the LP treats as ties (one
  classification, with the resolved tie floor: no second threshold) have
  their buses joined before the Newton solve, so the AC network is the
  LP's; each tie's AC flow comes from the bus balance of its planning
  buses (`op_line` `p_ac`).  Stamping them at |z| >= 1e-9 p.u. made the
  Jacobian near-singular: the CEN export (≈ 300 ties) diverged at
  PowerFactory's own operating point and converges with the merge.

- **Reservoir spill: O&M cost on by default, overflow spillways and
  net-drawdown limits.**  `model_options.spill_om_cost` [\$/hm³]
  (default 1) and the per-reservoir override `Reservoir.spill_om_cost`:
  a small operation & maintenance cost on each reservoir's own spill
  (gates, spill tunnel), priced per spilled volume, added on top of any
  user cost.  The global value is capped per reservoir so its energy
  equivalent stays below 0.01 \$/MWh everywhere.  It breaks
  spill-degenerate SDDP forward-pass faces (the gtopt2sddp tiny case:
  training and simulation agree); `0` = the previous LP, byte for byte.
  Overflow-only spill (`Reservoir.spill_mode`, `Reservoir.spill_crest`,
  `model_options.reservoir_spill_mode`; default `free` = unchanged):
  `overflow` makes the drain an uncontrolled overflow spillway with no
  cost, the volume capped at the crest (default `emax`) and the drain
  bounded by the convex hull of "no spill below the crest" (new row
  `Reservoir.spill_overflow`); `overflow_mip` is the exact law with one
  binary per block (its LP relaxation is the `overflow` hull).  Both add
  the valid inflow cap `drain_b ≤ Σ inflows of the reservoir junction`
  (row `Reservoir.spill_inflow`).  Formulation §5.10 proves that no LP
  can forbid every voluntary spill below the crest without a cost.
  Net-drawdown discharge limit (`ReservoirDischargeLimit.applies_to`,
  default `turbine` = unchanged): `net_drawdown` caps the stage-average
  net storage drawdown (extraction + drain = turbine + spill net of
  inflows), PLP's `qe`, so spill can no longer bypass the cap.  plp2gtopt:
  `--spill-mode {free,overflow,overflow_mip}` (crest from `plpvrebemb.dat`
  `VolReb`), `--ralco-net-drawdown`.

- **SDDP aperture failure handling and elastic pricing of state
  violations.** (PLP `FactEPS` / `FactMXC` analogues,
  all opt-in).  `sddp_options.aperture_fcut_eps` (default 0 = off): a
  feasibility cut that repeats the previous cut of its (scene, phase,
  aperture) within `aperture_fcut_repeat_tol` (default 1e-4) gets, on
  its k-th consecutive repeat, the outward margin `k·eps·max(1, |r|) +
  |repair distance|`, as PLP's `rhs + FactEPS·|rhs|` but growing with k;
  a changed cut is not relaxed.  `aperture_fcut_max_repeats` (default
  -1 = auto = 2N, N = state variables) caps the cuts per aperture;
  `aperture_fcut_dump_after` (default -1 = auto) saves the aperture LP +
  trial state from that repeat up to the cap.  `sddp_options.aperture_drop_tolerance`
  (default 0 = strict) lets a convergence stop through while the
  iteration's infeasible aperture solves (dropped + cut) are at most
  that share of its aperture solves.  `sddp_options.aperture_rescue =
  "numerics"` (default) retries an abandoned / non-optimal aperture once
  on the same clone with presolve off, the backend's robust mode (CPLEX
  numerical emphasis; parameters restored) and the other algorithm
  family; time-outs are never retried; `"none"` keeps the previous cold
  barrier retry.  `aperture_failure_dump = "no_cut"` (default; `"all"`,
  `"none"`) saves the clone LP of every aperture that left no valid cut
  to `log_directory/aperture_failures/` with a JSON sidecar (cap
  `aperture_failure_dump_max = 20`).  `infeasibility_dump_after`
  (default auto: ceil(`infeasibility_dump_factor` × M), M = state
  variables of the phase) dumps a (scene, phase[, aperture]) whose
  feasibility cuts keep failing to remove the trial state to
  `log_directory/infeasibility_loops/` — LP, trial state, the installed
  cuts with their violation, CPLEX conflict rows — keeping the first
  and the latest K-1 per key (`infeasibility_dump_keep = 3`) under a
  2 GiB and count cap.  Every dump is compressed, atomic, through the
  file layer, skipped below max(5 GiB, 5 %) free disk and in
  confidential mode, and never fatal; the aperture-failure dump sidecar
  carries the trial state and the repetition count, and dropped
  apertures have their own `aperture_failure_dump_max` budget.  CLI:
  `--aperture-rescue`, `--aperture-failure-dump`,
  `--aperture-failure-dump-max`, `--infeasibility-dump-after`.  See
  docs/methods/sddp.md, *Aperture failures, rescue and dumps*.

- **SDDP: `sddp_options.aperture_failure_value`** (`drop_weighting`
  default = today / `elastic` / `stale`): an aperture that stays failed
  keeps its probability when it has a valid value — its elastic solve
  (state links relaxed, objective kept: a relaxation, so a valid cut) or
  its last per-aperture cut — and only the final `aperture_drop_weighting`
  fallback counts as dropped.

  **Energy-equivalent factor and energy pricing of state violations.**
  Every state-creating storage (Reservoir, LngTerminal, Battery,
  ThermalStorage, HydrogenStorage, AmmoniaStorage, CommodityStorage)
  takes an optional `energy_equivalent_factor` [deliverable MWh per
  state unit]; `mean_production_factor` stays a deprecated JSON alias on
  Reservoir and LngTerminal.  Validation fills an unset factor (never
  the LP assembly): the downstream hydro chain of a reservoir, the mean
  1/heat_rate of the units an LNG tank feeds, the discharge efficiency
  of a battery or carrier storage, else 1 with a warning; non-energy
  states are exempt.  With `model_options.elastic_cost_model = energy`
  (opt-in) the SDDP elastic slacks of an energy state cost
  `state_violation_cost × factor × cost_factor(probability, discount) ×
  col_scale / scale_objective`, and Phase-1 clones use the weights
  normalised by the global cost, so feasibility cuts do not depend on
  `scale_objective` or VOLL.  The default stays `penalty`, the flat
  `elastic_penalty` price; `state_violation_cost` now defaults to
  `model_options.elastic_energy_value = voll | diesel | <number>`
  (default `voll` = `demand_fail_cost`; `diesel` = 150 USD/MWh), per
  cascade level too.  Carrier scaling: `model_options.energy_scale_mode
  = energy` (default) sets the auto energy scale of every storage to
  the power of ten nearest `1 / energy_equivalent_factor`, so one LP
  unit is about one MWh (water in hm³ at 160-4600 MWh/hm³ had effective
  factors 160-41000 MWh per LP unit); `band` clamps the old size rule
  into [0.1, 100] and `magnitude` keeps it, and a warning names every
  storage whose effective factor falls outside [0.1, 100].  Inputs and
  outputs keep their physical units.  See `docs/planning-options.md`,
  `docs/elements/hydro.md` and the formulation doc §6.13.

- **SDDP stopping, lower bound and simulation coupling.**  Stationary
  stop: `sddp_options.stationary_bound` now defaults to `ub_best_lb`
  (stop when the best UB AND the LB have both stalled over
  `stationary_window` = 4 iterations; `ub_best` restores the previous
  default), new `stationary_window_scope = cumulative | level`
  (default `cumulative`: at a cascade level the (UB, LB) pairs seeded
  from the previous levels count toward the window minimum and the
  look-back) and `stationary_ub_best_filter = none | clean` (default
  `none`) with `stationary_ub_best_max_gap` (0.10): `clean` ranks only
  iterations with no lost scene probability, an effective gap `<=
  max_gap` and a UB not below the current LB, so an outlier iteration
  (UB 26.384 G USD with LB −132.5 G USD on a national cascade warm-up)
  no longer freezes the best UB — all three per-level cascade options
  . α floor and reported lower bound:
  the first cut used to floor α at its box minimum and the iteration-2
  master took it (LB 42 M → −2.87 G USD on CEN R/F, recovered at
  iteration 3); `sddp_options.alpha_floor_mode = auto | box_min`
  (default `auto`: floor = max(0, box minimum) when a build-time scan
  proves the future cost ≥ 0; else the box minimum, logged once;
  `alpha_min` still applies on top) and `sddp_options.lower_bound_mode =
  best | last` (default `best`: the reported LB, gap and ΔLB are the
  running maximum of the master values, so a barrier interior master
  value does not carry noise into later iterations).  The raw master
  value is kept as `lower_bound_raw` in the iteration history,
  `solver_status.json` and the iteration log (`lb_raw=`).  New
  `sddp_options.forward_infeas_rollback_scope = all | fcuts_only`
  (default `all`): `fcuts_only` keeps a scene's optimality cuts when its
  forward pass is infeasible and rolls back only its feasibility cuts.
  Simulation coupling: `sddp_options.forward_crossover_with_simulation`
  (default `true`) makes the training forward pass cross over when a
  simulation pass follows, so both pass families read the same vertex
  (`false` keeps the training pass interior and logs a departing
  simulation bound); `sddp_options.simulation_state_mode` (`training`
  default | `free`) re-runs the final simulation pass on
  the last training forward trajectory when the free simulation upper
  bound departs from the last training upper bound by more than
  `convergence_tol` — the simulated and written policy is the one the
  training bounds certify (on a phase with a face of equally optimal
  end states the free crossover vertex could land where the cuts
  underestimate: gtopt2sddp round trip, simulation UB +27 % reported as
  converged); `sddp_options.simulation_ub_check` (`warn_and_unconverge`
  default | `warn` | `off`) reports a relative departure above
  `convergence_tol` as a WARN and, by default, the run as not converged
  (`solver_status.json`: `converged: false`, `simulation_ub_mismatch:
  true`).  See `docs/methods/sddp.md` §4.5.

- **SDDP: optimality cut next to the feasibility cuts of a cell**
  (`sddp_options.aperture_fcut_cell_cut`, default `"lower_bound"`).  A
  (scene, phase) whose infeasible apertures produced feasibility cuts
  now also installs the probability-preserving cut of
  `aperture_drop_weighting = "lower_bound"`:
  alpha >= sum_F p_k c_k(x) + sum_D p_k L, original probabilities (no
  renormalisation), every failed aperture (infeasible with or without a
  cut, timed out, abandoned, non-optimal) at the floor L.  L is 0 when
  `alpha_floor_mode = "auto"` proves the future cost non-negative.
  **`alpha_min` is no longer the floor** (drop path included): it bounds
  the expected cost-to-go, not each aperture's (Q = 0 and 100 at 0.5
  each: alpha_min = 50 is valid, the dropped cheap one at 50 gives
  75 > 50); `sddp_options.aperture_drop_floor_alpha_min = true` (default
  false) restores it for a user-proven per-aperture bound.  Apertures
  with no source scenario now count as dropped mass instead of leaving
  the denominator, and a call without a drop policy installs no cut
  instead of the renormalised one.  The opt-in logs a WARNING at solve
  start.  `aperture_drop_weighting = "renormalise"` now clears the
  run's convergence flag whenever a renormalised cut was installed, and
  a cell whose apertures all failed installs no cut (counted as skipped)
  instead of the plain Benders fallback cut.  Before,
  such a cell skipped its optimality cut (L-shaped): on CL-BO L0 about
  152 of 176 (scene, phase) backward tasks per iteration had no cut, 42 %
  of the aperture solves were infeasible and the LB stayed flat at a
  40.7 % gap after 60 iterations.  **Behaviour change**; `"skip"`
  restores the L-shaped rule.

- **SDDP cut management: cut sharing (`one_phi`,
  `exchangeable`, `cut_sharing_sync`) and the cut-validity oracle.**  `sddp_options.cut_sharing_mode = "one_phi"`: PLP's one-phi
  mode — one future-cost column per scene and every scene's cut
  installed on every other scene's column, rescaled by the probability
  ratio.  Valid only when the scenes share the same future (same
  backward apertures and stage data from the next phase on): the solver
  compares the scenes' LPs at start-up and refuses the mode otherwise,
  or when no backward apertures are active.  `cut_sharing_mode =
  "exchangeable"` copies cuts only inside the groups of scenes the
  start-up check proves to have the same future, and never refuses.
  `cut_sharing_sync = "lagged"` (with `one_phi` / `exchangeable`) drops
  the per-phase barrier of the backward pass: the iteration's cuts are
  copied when the pass ends, in a fixed order (prototype; default
  `barrier`).  Technical note with the proofs:
  `docs/formulation/sddp-cut-sharing.md`.  See `docs/methods/sddp.md`
  §4.6.

  **SDDP cut-validity oracle** (`sddp_options.cut_audit_oracle`, default
  `off`).  An independent check that every installed cut underestimates
  the true cost-to-go: it reads the phase LPs from the solver, the state
  links from the registry and the aperture data through
  `update_aperture`, and uses none of the SDDP cut code.  `full`
  stitches the phase LPs into the deterministic equivalent of the
  backward scenario tree (apertures weighted over all of them, never
  renormalised) and tests each cut with one adversarial LP, `min_x Q(x)
  - cut(x)`, on the reachable states and on the state box; it also
  checks the future-cost floors, exact repeats of a cut and the lower
  bound against the tree optimum (small cases only).  `sample` compares
  each new cut with the expected value of the next-phase LPs at the
  forward trial state, the state-box corners and random states, at about
  one backward pass per sampled state, so it runs on real cases.
  Violations are logged at WARNING with phase, scene, origin tag and
  state, and counted in each iteration result (`cut_oracle_checked`,
  `cut_oracle_violations`, `cut_oracle_max_violation`).  The oracle
  never changes a cut or a bound.  See `docs/methods/sddp.md` §4.16.

  **Feasibility-cut transfer.**  `cascade_options.level_array[].
  transition.inherit_feasibility_cuts` (default 0) hands the previous
  level's feasibility cuts to the next one, installed on the state
  variables with no α.  Cut files carry the cut type: CSV / certified
  Parquet `type` column (`optimality` / `feasibility`), and the boundary
  loader installs feasibility rows under `FutureCost.load_feasibility_cuts`
  (default false).

- **Validation framework and parallel validators**
  (`include/gtopt/validation/`; docs/validation-framework.md).
  Structured findings (`Diagnostic`: severity, family, rule, element
  class, uid, name, field, value, message) behind the unchanged
  `ValidationResult::errors` / `warnings` strings; a registry of named
  check families with a cost class (`cheap` always, `costly` opt-in); a
  deterministic runner on the work pool (per-family results merged in
  registration order, so the findings and their order never depend on
  the thread count); log and JSON reporters; a fuzz entry point
  `validate_planning_bytes`.  `validate_planning` and the bound check
  run on it; the bound check reads its input tables concurrently.  New
  option `sanity_options.validation_threads` (0 = physical cores,
  default; 1 = the historical serial path).  Python: `gtopt_shared.checks`
  shared by `gtopt_check_json` and `gtopt_check_output`, output
  unchanged.  **No synthesized Commitment in an SDDP / cascade LP (hard
  guard):** under `method` `sddp` / `cascade`, a Commitment added by the
  System expansion that is not in `commitment_array` /
  `simple_commitment_array` and not a battery-mode commitment of a
  battery with `Battery.commitment` or an explicit mode Commitment is
  now an error.

- **Cascade level options: per-level `simulation_mode`, lazy base build
  and per-level cut input files.**  Per-level `simulation_mode`
  : `cascade_options.level_array[N].sddp_options.simulation_mode`
  (also cascade-wide): the level trains no iteration and saves no cut;
  it runs its simulation pass on the cuts it inherits or loads and
  writes its output like any level (an intermediate level only with
  `write_level_outputs`).  Lazy base build (`cascade_options.lazy_base_build`,
  default `true`): when level 0 swaps in its own `system_file` (or is
  inactive) the LP built from the full `case.json` system is no longer
  built — no wasted validation / build (2.5 s and 3 GiB, resident for
  the whole run, on the 658-line Chile-Peru case) and none of the full
  system's build warnings under level 0's options; every level builds
  its own LP and the full system is built once, at the first level that
  solves it.  `--lp-only`, `--lp-file`, LP fingerprints, the output
  certificate and the run manifest keep the eager build; `false`
  restores it.  Per-level cut input file
  (`cascade_options.level_array.N.sddp_options.cuts_input_file`): the
  cascade loads the file into that level only, after the inherited cuts,
  without `--recover`; its cuts get iteration indices past the cuts
  already in the level, so the two sets never share a cut key.  Typical
  use: cuts of an earlier full-network run go to the full final level,
  not to the reduced (`system_file`) levels, where they over-tighten the
  relaxation.  A level that sets the field does not get the base
  `sddp_options.cuts_input_file`; `""` keeps the base file away from it.
  A missing level file stops the cascade before level 0.  See
  `docs/methods/cascade.md` §2.5.

- **SDDP dependent-hydrology stages and identical apertures solved
  once.**  `Stage.dependent_hydrology`, `Flow.independent_hydrology`,
  `sddp_options.dependent_hydrology_mode` (default `apertures`): PLP
  re-draws only the rain-fed inflow series (`plpcnfce.dat` `Hid_Indep =
  T`) in the backward apertures of its snowmelt stages (`plpeta.dat`
  `FDesh = T`); every other series keeps the hydrology of the simulation
  being solved.  gtopt re-drew every inflow in every stage, a different
  stochastic model and the main reason its later apertures needed more
  simplex iterations than PLP's (on the CEN 2-year case, CPLEX, 18
  scenes × 18 apertures: 399-474 vs 98-115 dual iterations per
  snowmelt-stage solve).  With the two flags an aperture of a flagged
  stage changes only the flagged flows; the others keep the scene's
  forward inflow.  `dependent_hydrology_mode = off` ignores the stage
  flag (previous behaviour); the mode also falls back to `off` (warning)
  under `cut_sharing = markov` and when a `Flow.inflow_model` is
  present; under `forward_sampling = resampled` a flagged phase keeps
  the scene's own hydrology instead of a re-draw.  `plp2gtopt
  --dependent-hydrology {off,persistent,apertures}` defaults to `off`
  (clean model); `--legacy-profile cen` implies `persistent` (PLP / CEN
  parity: flags from `FDesh` / `Hid_Indep` plus the SDDP option), and an
  explicit mode overrides the profile; the converter warns that the
  repeated hydrology is a modelling flaw of the source, reproduced on
  purpose under the profile.  `dependent_hydrology_mode = persistent`
  adds PLP's future-cost pricing (`FijaVar`): under `multicut` a
  dependent phase prices only the scene's own future-cost column.  New
  `Phase.hydro_dependent` (optional bool): phase-level spelling of the
  snowmelt flag.  Bounds are not comparable number by number with a run
  that ignores the flags (different process).  Identical apertures are
  solved once (`sddp_options.aperture_dedup`, default `true`): apertures
  of a (scene, phase) that write the same values into the aperture LP
  (exact comparison, after the dependent-hydrology rule) are merged —
  one solve, with the summed weight of the copies in the expected cut,
  the same cut as solving every copy.  A phase whose list repeats a
  hydrology is reported once (N apertures, K distinct, largest group,
  uids) and the run ends with a summary: repeating a hydrology is a
  modelling problem of the case, which gtopt makes visible without
  changing the model; `gtopt_check_output` / `run_gtopt` report it at
  every level (`aperture_repeats`, reading `aperture_repeats.json`).
  `false` solves every listed aperture.

- **SDDP aperture solve order** (`sddp_options.aperture_solve_order`:
  `reverse` (default), `given`, `uid`).  Orders the apertures of a
  (scene, phase) for the backward warm chain after `num_apertures` picked
  them: `given` keeps the `Phase.apertures` order (`plp2gtopt` writes it
  wettest first), `reverse` walks it backwards, `uid` is PLP's order
  (`plpidap2.dat`).  The aperture set and weights are unchanged, so the
  expected cut is the same up to the choice among degenerate optima.
  `reverse` is the default since it gave the shortest backward pass on
  a national 2-year case (about 13 % less time);
  `aperture_solve_order = given` restores the previous order.

- **`gtopt_lp_parity`: class-by-class parity report of a PLP and a gtopt
  phase LP.**  Reads two CPLEX-LP-format dumps (no solver needed),
  assigns every column and row to a model class and reports per class
  the counts (columns / rows, elements, nonzeros), bound kinds (fixed,
  fixed at zero, free, boxed, one-sided), objective and matrix
  coefficient ranges and the `gtopt - PLP` differences, plus the classes
  on one side only and the unclassified names.  A class is a `match`
  only when all counts, bound kinds and row senses are equal.  PLP rows
  (`cN`) are classified from the classes of their columns through one
  rule table.  Integer / binary / semi-continuous / SOS content and
  commitment elements are issues; `--strict` exits 1 on them.  Outputs:
  text, `--json`, `--csv`, `--markdown`; Python API
  `gtopt_lp_parity.compare()`.  See `docs/scripts/gtopt_lp_parity.md`.

- **Seepage: `convex_hull` is the new default; `exact_mip` for
  monolithic.**  `model_options.seepage_mode` now defaults to
  `convex_hull` (owner decision 2026-12-06; was `max_of_lines`, which
  stays available explicitly): identical rows on convex curves (segment
  lines below, chord above); on non-convex curves the hull replaces the
  forced seepage of the max of the lines.  `max_of_lines` lets the
  seepage climb above the curve up to its chord cap when the seepage
  water is worth more downstream (a fictitious flow, bounded by the
  chord gap); `convex_hull` writes the convex hull of the curve over the
  stage's efin range — the tightest LP form for any curve shape, equal
  to `max_of_lines` on a convex curve, `chord ≤ q ≤ curve` on a concave
  one; fixed rows, SDDP-valid.  `exact_mip` adds one binary per piece and
  keeps the seepage on the curve exactly (monolithic only: validation
  refuses it under `method = sddp` / `cascade`, where a phase LP holds
  no integer variable).  The hull / chord gaps (most seepage above /
  below the curve) are logged once per element at build.
  `gtopt_check_output` (`seepage_floor`) reports fictitious seepage per
  block and honours the new modes; `segment_at_start_hull` fixes the
  frozen segment of `segment_at_start` in a one-phase monolithic run
  (every stage took the segment of the case `eini`; CEN CIPRESES forced
  6.76 m³/s at the minimum volume).  `model_options.seepage_mode_reservoirs`
  limits the mode to the listed reservoirs (unset or `"all"` = every
  reservoir); `plp2gtopt --seepage-auto-scope` (default `on`) gives
  `segment_at_start` only to the non-convex curves, `convex_hull` scopes
  the fixed-row hull to them (CIPRESES, ELTORO), and
  `--seepage-overflow spill` routes the seepage the outlet cannot carry
  to the reservoir's spill junction instead of a sink drain (CIPRESES:
  `B_C_Isla`), so it stays in the Maule basin.  `plp2gtopt
  --seepage-mode` accepts the three modes.

- **Hydro LP forms: `emin` ramp from eini and head-dependent
  production inside the LP.**  `Reservoir.emin_ramp = "from_eini",
  `emin_ramp_mode = rate | inflow`, `emin_ramp_rate` [hm³/h]; global
  default `model_options.emin_ramp`, default `none`).  Under
  `strict_storage_emin = true` a reservoir that starts below `emin`
  (e.g. Pehuenche eini 60.2 hm³ vs emin 106.6 hm³) was infeasible in its
  first blocks; the floor of each block is now `min(emin, L)` with `L`
  the level deliverable from `eini` (`rate`: `eini + rate · hours`;
  `inflow`: the scenario-minimum junction inflow minus waterway `fmin`
  and seepage) until it reaches `emin`.  Only bounds change: no slack, no
  penalty, no fictitious inflow.  The schedule is computed once from the
  case `eini` and is identical in every scene and phase, so it stays
  non-anticipative under SDDP.  `validate_planning` warns on `eini <
  emin` with strict emin and no ramp.  Replaces the study script
  `cl_strict_emin.py` (which had to be rerun on every eini change).  Case
  `cases/emin_ramp_hydro_thermal` (SDDP.jl Hydro_thermal, derived)
  checked against an independent reference LP.

  **Head-dependent production factor inside the LP**
  (`model_options.production_factor_mode = fixed | iterative | taylor`,
  default `iterative` = previous behaviour).  `taylor` replaces the
  bilinear `pf(V)·q` of a `ReservoirProductionFactor` by its first-order
  plane at the last solve's operating point, `gen ≤ pf(V0)·q +
  pf'(V0)·q0·(V − V0)` with `V = (eini + efin)/2`, written into the
  turbine conversion row on the reservoir volume columns, plus the guard
  row `gen ≤ pf_max·q`.  Stored water now carries its head value inside
  one LP, and in SDDP the incoming-state column carries it into the
  cuts.  `fixed` keeps the turbine `production_factor` (curve ignored).

- **Generic infrastructure for programs built on gtopt's sources** (no
  planning header needed).  `SignalHandling` (`graceful` | `os`) moved
  to `gtopt/signal_handling.hpp`; `solver_status.json` has an optional
  generic `"progress"` block (`StatusProgress`: kind, `t` / `t_end` or
  `done` / `total`, unit, steps, rejected, iterations, factorizations,
  events, step size, ETA), written only when set, so existing documents
  are byte-identical; `write_solver_status_document` publishes a
  document atomically; `gtopt_monitor` and the `run_gtopt` dashboard
  display the block.  `gtopt/table_file_writer.hpp` (`write_table_file`):
  one `arrow::Table` to one Parquet (zstd by default, any
  `output_compression` codec and level) or CSV (`.csv.zst` / `.csv.gz`)
  file, staged and renamed atomically through the path sandbox; the
  scene / phase result streams now write through it with unchanged
  bytes.  See [scripts-guide.md](docs/scripts-guide.md#the-generic-progress-block).

- **Self-contained install (`install.sh`)**: everything goes into one
  directory, `GTOPT_HOME` (default `~/opt/gtopt`; `/opt/gtopt` as root or
  with `--system`; `$GTOPT_HOME` or `--prefix` choose another): gtopt,
  the HiGHS / cuOpt it builds, solver-tool links, the Python tools venv
  (`share/gtopt/venv`) with its launchers in `bin`, the GUI.  Nothing
  goes into `~/.local` or `/usr/local` any more.  New environment
  scripts `$GTOPT_HOME/env`, `env.csh`, `env.fish` (export `GTOPT_HOME`,
  prepend `bin` to `PATH`; idempotent; self-locating in
  bash/zsh/ksh93/fish), `bin/gtopt-env` (like `brew shellenv`) and a
  modulefile.  The shell is set up with one marked block (`# >>> gtopt
  >>>`) sourcing the env script in `~/.bashrc`, `~/.zshrc`,
  `~/.tcshrc`/`~/.cshrc`, fish `conf.d` or `~/.profile` (`--shell-setup
  rc|scripts|none`, `--no-modify-path`; root: never an rc file,
  `/etc/profile.d` with `--profile-d`).  `--uninstall` removes the block
  and the marked prefix.  `--legacy-layout` restores the old layout.  See
  `docs/install-layout.md` (with a migration guide from `~/.local`).

- **Hard-first hydro and agreement rules (plp2gtopt and gtopt_expand).**  `--rules-mode hard_first|legacy`
  (default `hard_first`; `--infeasible-rules adjust|split`, default
  `adjust`; `--rule-split-cost`, default 0.1; `--battery-cost-eps`).
  Owner decision 2026-12-06: binding hydro rules are hard rows and SDDP
  feasibility cuts handle the dry states, as already done for the
  Peruvian and Bolivian sides.  Hydro `Pmin` (was soft at the water-value
  anchor), waterway minimum flows, `plpminembh.dat` floors (`soft_emin`),
  the `plpmanem` `emin` schedule and a hard `efin` are hard again, as in
  PLP, after a perfect-operation screen over the case's hydrologies (new
  `gtopt_shared/rules_screen.py`).  A rule no operation meets in some
  hydrology is clipped to the deliverable level (`adjust`) or kept hard
  at that level with a tie-breaker on the remainder (`split`).  The inert
  `fcost` of irrigation-diversion FlowRights (`fmin = 0`, no target) is
  dropped; `model_options.battery_cost_eps` / `loss_cost_eps` default to
  0.1 USD/MWh.  Decisions go to `rules_screen.json`.  `--legacy-profile
  cen` (or `--rules-mode legacy`) restores the earlier output.  On the
  CEN `plp_5y` case: 7 hydro `Pmin`, the La Mina minimum flow, the RAPEL
  and COLBUN `plpminembh` floors and the PEHUENCHE / PILMAIQUEN `efin`
  are deliverable (hard); the PANGUE `plpmanem` floor of the last stage
  is clipped 57.6 -> 40.0 hm3 (hydrology 61).  Related flags:
  `--soft-efin {on,off}` (default `on` under `hard_first`: only the
  reservoir `efin` target becomes soft, `efin_cost` = VOLL × energy
  factor); `--invernada-embalsar {priced,hard}` (default `priced`: the
  Maule art. 8 storing slack of La Invernada stays open, priced
  energy-equivalent, as in PLP).  Hydro `Pmin` that encodes a river flow
  becomes a minimum flow (`--pmin-min-flow on|off`, default `on`,
  `hard_first` only): plants classed as an ecological flow (PALMUCHO,
  the Ralco ecological flow) or a disguised minimum flow (PANGUE,
  PILMAIQUEN, MACHICURA, ABANICO) get a hard user constraint
  `<gen>_min_flow` (turbine + the spill that reaches the same downstream
  junction >= `pmin` / production factor; `UserConstraint/pmin_min_flow`);
  the generator floor is dropped.  Operating minimums (ANTUCO,
  ANGOSTURA) stay a hard `pmin`.  The report lists each plant with its
  class and evidence.

  **gtopt_expand: hard-first agreement rules** (`rules_mode`, default
  `hard_first`; `legacy` reproduces the previous output byte for byte;
  `--rules-mode`, `--infeasible-rules adjust|split`, `--rule-split-cost`
  on `gtopt_expand laja|maule`, forwarded by plp2gtopt).  Laja district
  categories 2o_reg / emergencia / saltos get a hard `fmin` where a
  per-season screen proves them deliverable (the season's maximum
  chargeable requirement fits under the lowest-state riego rights, 570 +
  30 hm3, or the initial ledger balance for the running season);
  otherwise the deliverable share in priority order, the remainder
  keeping the CRiegoNS deficit accounting (adjust) or the tie-breaker
  (split); 1o_reg is never hardened.  PLP steering costs that are not
  agreement terms are dropped: Laja CQVar(IQDE) 1150 (the 2017 agreement
  fixes volumes, not costs) and La Invernada CostoEmbalsar 1500 /
  CostoNoEmbalsar 1000, where 1947 art. 8 (deficit-season release >=
  natural inflow) becomes a hard row.  Maule 2025 savings: the plan row
  and the 1e7 shortfall step are dropped; the deposit / return schedules
  are hard when the deposits fit the section 4.b deficit caps; the
  DOH-Enel mixed-use volumes are hard (clipped at the release capacity).
  The Colbun 422.3 m target stays a priced target (A25 section 6: "siempre
  que la condicion hidrologica asi lo permita"); the Maule deficit costs
  are unchanged compensation accounting.  Every decision is logged in
  `<laja|maule>_rules_screen.json`; docs/irrigation-agreements.md
  section 7.6.

  **Irrigation agreements: `--irrigation-model agreement|plp`.**  Every
  Laja / Maule mechanism whose PLP implementation differs from the
  agreement texts is selectable, as a whole (`agreement`, the default,
  closest to the texts; `plp`, also selected by `--legacy-profile cen`)
  or item by item (`--irrigation-option`), in `plp2gtopt` and
  `gtopt_expand laja|maule`.

  **plp2gtopt `--legacy-profile cen` implies `--expand-water-rights`.**
  PLP runs the Laja and Maule irrigation agreements (`PLP_CONVLAJA_MODE`,
  `PLP_CONVMAULE_MODE`), but a `cen` conversion left them out unless
  `--expand-water-rights` was typed: the CEN 2-year phase LP had no
  agreement rows against PLP's 64. The profile now turns
  the expansion on; `--no-expand-water-rights` keeps it off.

- **Market and run_gtopt tooling: price conventions, staged SDDP →
  MIP runs, final analyses and node prices.**
  `model_options.price_convention` (CLI `--price-convention`; run_gtopt
  `--market`): presets `default`, `cl` (CEN), `pe` (COES), `bo` (CNDC),
  `pjm`, `nyiso`, `ercot` that select the existing pricing settings of
  the market (pjm / nyiso: fast-start pricing; the others: fixed); an
  explicit `pricing_mode` wins.  Sources and unsupported conventions:
  `docs/market-price-conventions.md`.  run_gtopt final analyses
  (`--postproc cmg,emissions,marginal`): on the final output, into
  `<output>/postproc/`: expected nodal CMg (negative values kept),
  emissions per unit / block / stage with the average intensity and the
  cap duals (cheap, on by default), and the marginal units per bus and
  block with the marginal emission factor (LME / MOER) (opt-in; default
  with `--market cl`).  Also `--pricing-mode`, `--cmg-level`,
  `--no-postproc`, `--list-markets`.  `gtopt_node_price`: expected nodal
  marginal cost and node-price formulas — `cmg` writes the
  probability-weighted nodal marginal cost (mean and standard deviation,
  USD/MWh) per bus, stage and block, with served and unserved energy;
  `pbe`, `peak` and `band` compute the basic-energy price, the peak
  price and the market-band adjustment of a node-price process.  Reads
  every output layout.  See [docs/scripts/gtopt_node_price.md](docs/scripts/gtopt_node_price.md).

  **run_gtopt: staged SDDP -> MIP runs.**  `run_gtopt --stage sddp`
  runs only the LP levels of a sddp / cascade case and saves the cuts
  with a stage manifest (case and cut SHA-256) and report; `--stage mip
  [--cuts-from DIR] [--level NAME]` solves only the first phase as a
  monolithic MIP with those cuts as its future-cost boundary, without
  rerunning the SDDP.  The cut hash and the case are checked first
  (`--force`); cuts of a resumed SDDP run with `hot_start_cuts_persist =
  false` need `--allow-resumed-cuts`.  `--stage all` (default) is the
  coupled run as before.  `gtopt-daily run CASE --stage ...` wraps it.
  The `mip` stage uses the coupled run's SDDP forward-pass solver
  options by default (`--mip-solver-options sddp`), so prices on
  dual-degenerate hours match the coupled run.

- **Output checks at every cascade level** (`run_gtopt --output-checks
  cheap|full|off`, default `cheap`; `gtopt_check_output --all-levels
  [--full]`).  run_gtopt checks each intermediate cascade level as soon
  as its `level_summary.json` appears (a 2 s directory poll, the checks
  in a background thread) and then the final output, each with the model
  options of its level; a cascade gets `--set cascade_options.write_level_outputs=true`
  unless the case or the gtopt args set it.  Reports: `<output>/checks/<level>.json`
  and `<output>/checks/summary.json`, and one line per level in the
  final-validation block.  New checks: `hydro_negative_lmp` (turbine MWh
  generated and hm³ spilled while the plant bus price is negative),
  `level_bounds` (LB / UB / gap / convergence per level; LB > UB is
  INFO) and, in the `full` tier, `negative_lmp_impacts` (negative-price
  pockets, forced injections below cost vs network-set prices, loss
  above the physical curve on lines with a negative end).  A monolithic
  / SDDP run keeps its one `check_output_summary.json`; `--output-checks
  off` restores no-check.  No gtopt (C++) change.  See
  `docs/output-checks.md`.

- **LP build speed and cut-row hygiene.**  New `input_options.schedule_value_cache` and
  `input_options.uc_expression_cache` (both default `true`): a file
  schedule resolves its value column once instead of fetching and
  type-checking it on every read, and each user-constraint expression is
  parsed once per run and its parse tree shared by every (scene, phase)
  cell.  Same LP files either way (plp_2y, UC stress cases, small cases
  checked by md5); `false` restores the legacy path.  New `--malloc-thp`
  (also `$GTOPT_MALLOC_THP=1`; default off): starts the standalone
  binary with jemalloc transparent huge pages (`thp:always`) by putting
  them in front of `$MALLOC_CONF` — fewer page faults and less kernel
  time for a larger resident set.  Linux builds linked with jemalloc
  only; elsewhere the switch prints a warning and does nothing.  See
  "Allocator tuning" in `docs/usage.md`.

  **LP: cut coefficients below the LP tiny threshold are dropped with a
  valid relaxation** (`lp_matrix_options.drop_tiny_cut_coeffs`, default
  `true`).  Cut rows drop a non-pivot coefficient whose LP magnitude is
  below 1e-10 and move the finite side by the worst case of the dropped
  term over the column box, so the row stays implied by the original.
  Removes the `LP_VALIDATION tiny coefficient` warnings of the SDDP
  multicut broadcast (3e-6 $/hm³ slopes under an α scale of 1e5).  Kept
  on unbounded columns and ranged / equality rows; `false` restores the
  old rows.

- **Compressed or on-disk resident state** (`lp_matrix_options`).
  `output_plan_storage` and `aperture_resident_storage`: the captured
  output plan of each SDDP / cascade cell and
  the index state of the aperture-resident element types (`Flow`,
  generator / demand / capacity profiles) can now wait between the build
  and their use in three ways — `memory` (as before, the default),
  `compressed` (packed per cell with the low_memory snapshot codec and
  its checksum) or `disk` (packed the same way, then written to
  `<output_directory>/.gtopt-spill-<pid>-<n>/` and read back on demand;
  disk data are always compressed).  A corrupted buffer or file stops
  the run with `MemoryChecksumError`; the spill directory is removed
  when the run ends — on success, on an error and on a forced exit.
  `solution_cache_storage` does the same for the
  solution cache a released cell keeps under `low_memory` (packed and
  freed at every release point, restored on the first read).  Same
  tables, cuts and bounds in every mode.  New shared spill manager
  `SpillStore`: one temp directory per store, one background writer
  thread, checksummed blob files; the LP-label spill store now runs on
  it (its directory and Parquet files unchanged) and its directory is
  removed on a forced exit too.

- **SDDP: PLP re-forward handling of infeasible backward apertures**
  (`sddp_options.aperture_infeasibility = "feasibility_cut_reforward"`,
  alias `"reforward"`; opt-in, the default stays `"feasibility_cut"`).
  Reproduces CEN65 `plp-fasedual.f`: a proven-infeasible aperture of
  phase s gets the existing elastic feasibility cut, installed at once
  on phase s-1 of the same scene; the scene's forward pass is re-run
  over s-1..s (the first `aperture_fcut_reduced_iterations` iterations,
  default 10 = PLP `DualFactIter`) or s-1..T (the backward then restarts
  at T); the apertures of s are re-solved before the optimality cut is
  built.  Cycles per (scene, phase, iteration) are capped by
  `fact_max_cycles` (PLP `FactMXC`), then the aperture is dropped and
  renormalised.  New option `aperture_fcut_reduced_iterations` (also per
  cascade level), a per-iteration `aperture infeasibility (PLP fasedual)`
  log line comparable with `plpfact.log`, `history[].aperture_reforwards`,
  and `APERTURE_FCUT` / `APERTURE_REFORWARD` / `APERTURE_CAPPED`
  records in `gtopt_fcut.log`.  `aperture_fcut_sharing` copies are
  committed to the other scenes at the iteration boundary.  See
  `docs/methods/sddp.md` §4.4, *PLP re-forward mode*.

- **Input formats: CSV dialect (`;` / decimal-comma), compressed JSON
  and CSV files, committed-file hygiene.**
  Every CSV input table is sniffed before Arrow parses it.  A `;`
  separator or a decimal comma used to give a confusing "column is not
  numeric" error (or none).  Now, with `options.input_options.csv_delimiter`
  = `auto` (default), a `;` file is read as the semicolon / decimal-comma
  dialect (`1,5` = 1.5; `1.5` also accepted) with one WARNING naming the
  file; `,` files are silent.  A header with both separators, a decimal
  comma in a `,` file, a thousands separator, mixed decimal marks, a
  ragged row, a tab-separated or non-UTF-8 file are errors naming the
  file, the line and the fix.  `csv_delimiter: comma | semicolon` and
  `csv_decimal: point | comma` force a mode.  A UTF-8 BOM is skipped;
  LF, CRLF and lone-CR line ends all work (tested through `.csv.zst`
  too).  The Python tools apply the same dialect rules (`--csv-delimiter`
  / `--csv-decimal` / `--csv-encoding` on the converters; defaults from
  `$GTOPT_CSV_DELIMITER` / `$GTOPT_CSV_DECIMAL` / `$GTOPT_CSV_ENCODING`).
  See docs/input-data.md, "CSV dialect".

  **Compressed inputs and committed-file hygiene.**  Planning files
  (`gtopt case`, `-s case`, `gtopt case_dir/`, the CWD auto-detection,
  the `input_directory` fallback), `system_file` and JSON
  `user_constraint_file(s)` may be stored as `x.json.gz` or
  `x.json.zst` (`.json.zst` / `.json.gz` planning files): a plain
  `x.json` wins over `.json.gz`, which wins over `.json.zst` (a WARNING
  names the ignored ones); an explicit `.json.zst` name is read as
  given.  The file is decompressed in memory through the path sandbox,
  so strict validation, key canonicalisation and JSON error positions
  are those of the plain file; `--set resource_limits.max_input_file_size`
  caps the decompressed size.  The run manifest and case credentials
  hash the bytes on disk of the file actually read.  `--policy` files
  are never read compressed (the signature covers the plain bytes).  The
  Python tools read the same files through `gtopt_shared.json_input`.
  Writers stay plain.  See docs/input-data.md, "Compressed JSON files".
  Converters write `.csv.zst` tables (`--compress-csv {auto,never,always}`):
  >= 4 KiB raw as `<name>.csv.zst` (zstd -19) by default, smaller ones
  plain — covered: the FieldSched tables of every case written through
  the shared planning writer (plexos2gtopt, sddp2gtopt, pp2gtopt and the
  other `write_planning` converters), plp2gtopt (`-F csv`, aperture
  tables included), ts2gtopt, dlr2gtopt `Line/` schedules,
  gridrecon2gtopt derived tables, leap2gtopt `leap_check.csv` and the
  cen2gtopt tables.  gtopt reads `x.csv.zst` where `x.csv` is named, so
  the cases solve as before (e2e: identical solutions).  Committed-file
  rules (pre-commit): a JSON file committed to the gtopt repositories is
  plain below 1 MiB and `x.json.zst` from 1 MiB (`.json.gz` is never
  committed), enforced by `tools/check_committed_json.py`;
  `cases/case3375wp`, `cases/aysen_sea` and `cases/aysen_sea/ldf` now
  ship `.json.zst` planning files (3.9 MB -> 0.24 MB); run them as `gtopt
  case3375wp.json.zst`.  `tools/check_raw_file_io.py` fails on a raw
  C++ file write outside the shared file layer.

- **Output pre-flight, fsync policy and `per_scene` write-out.**
  Before the LP build, gtopt creates the output directory and
  probe-writes it (`output_preflight`, default on, O(1)): an unwritable
  directory now stops the run with exit code 2 instead of failing after
  the solve, and free space below `output_min_free_mb` (default 1024)
  is a warning.  `output_fsync: none|critical|all` (default `critical`)
  sets which outputs are fsync'ed before their rename: only the small
  critical files by default, so the bulk write-out is not slowed down.
  Failures of the pre-solve sidecars (`gtopt_state.json`, `README.md`)
  now count towards exit code 7.  See docs/usage.md "Write failures and
  the output directory".  New `output_partition` option (`per_scene`,
  the default, or `per_phase`): `per_scene` writes each result stream
  as one file per scene, `<field>.parquet/scene=<S>/part.parquet` (CSV
  `<field>_s<S>.csv`) with one row group per phase in phase order and an
  `int32` `phase` column, instead of one file per (scene, phase): 52x
  fewer files on a 52-phase case; hive-dataset readers see the same
  columns in both layouts and the files are deterministic whatever order
  the cells finish in.  `output_partition_effective` in the run manifest
  records the layout actually written (`per_phase` when a `per_scene`
  run fell back because of the open-file limit).  `per_scene` write-out
  now orders the phases per FILE, not per scene (a single-scene,
  many-phase SDDP no longer writes on one thread), and at most
  `output_buffer_cells` (default 512) are pending at once, which bounds
  the queued tables and the open files; when the open-file limit cannot
  hold those files, the run is written as `per_phase` with a WARNING.  A
  fast stop (second SIGTERM) during the write-out skips the cells not
  written yet but closes every file (exit 5).  `gtopt_shared.output_reader`:
  one layout-agnostic reader of an output directory (`open_results`,
  `read_stream`, ...) for both layouts, CSV shards (plain, `.zst`,
  `.gz`) and legacy single files — used by `gtopt_check_output` and the
  tools built on it, the exporters, `gtopt_results_summary`, `run_gtopt`,
  `gtopt_daily`, `gtopt2plexos` and the GUI results view.

- **Signal manager, graceful stop, run-control API hardening and one
  exit-code table.**  The standalone binary blocks the
  handled signals before any thread starts and takes them in one
  dispatcher thread.  SIGTERM / SIGINT / SIGHUP = save and stop (PLP
  `userstop`): SDDP saves its cuts (hot-start loadable), outputs and
  `solver_status.json` = `"stopped"`, a cascade stops after the running
  level, a monolithic LP / MIP is interrupted through the solver (CPLEX,
  HiGHS, Gurobi, CLP / CBC) and its incumbent written; exit 4.  A second
  SIGTERM = fast stop (exit 5), a third (or a second Ctrl-C) = immediate
  exit (exit 6).  SIGUSR1 = SDDP cut checkpoint, SIGUSR2 = one status
  line, Ctrl-Z / SIGCONT suspend and resume the whole process
  (`resumed after N s suspended`; time-limit budgets skip the suspension
  unless `time_limits_count_suspended`).  SIGPIPE is ignored (a closed
  stdout exits 7 quietly); crash signals keep their core dump.
  `--signal-handling os` restores the old behaviour.  run_gtopt
  forwards one SIGTERM per stop request and handles Ctrl-Z; the web GUI
  stop escalates one SIGTERM per click (`mode=kill` = SIGKILL).  One
  exit-code table (`gtopt::ExitCode`): 0 success, 1 non-optimal, 2 usage
  / input error, 3 internal error, 4 stopped, 5 stopped with incomplete
  outputs, 6 forced exit, 7 output failure (8 reserved).  See
  docs/usage.md "Signals and graceful stop".

  **Run-control API hardening** (shared hosts / NFS homes; audit in
  docs/security.md, "Run-control API").  New `sddp_options.api_stop_auth`
  (default `owner`: a stop or sentinel file stops a run only when it is
  an own regular file, not a symlink, not world-writable, group-writable
  only when its group is the user's primary group (a `touch` under umask
  002 works); `any` = the previous existence test) and
  `sddp_options.api_status_mode` (default `owner`: `solver_status.json`
  is 0600; `group` = 0640; `umask` = the previous mode).  The monolithic
  method now honours the API stop file and the sentinel (a graceful
  stop: the running LP / MIP keeps its incumbent).  Under a path sandbox
  a `sentinel_file` outside it is ignored; in confidential market mode
  the status document carries no bound or gap.  The per-level cascade
  status copy and the run registry are written atomically (never through
  a symlink); registry entries are `<pid>@<host>` and `run_gtopt --list`
  no longer prunes the live runs of another host sharing the home.
  `run_gtopt`, `gtopt_monitor`, the web service and the tools write the
  stop file atomically with mode 0600 and read the status through one
  capped, non-blocking reader.  New `run_gtopt --stop <dir|pid>
  [--stop-wait S]`: request a graceful stop and wait for the terminal
  status.  **Note:** a group-writable stop file is accepted only when
  its group is the user's primary group (no member enumeration); a file
  of a shared group or a world-writable one is ignored with a warning;
  use `run_gtopt --stop` or `chmod 600`.

- **Generic commodities and OSeMOSYS-style technologies; the OSeMOSYS
  UTOPIA validation case.**  New `Carrier::Commodity` with
  `commodity_node_array`, `commodity_storage_array` and
  `commodity_demand_array` (the HydrogenDemand LP made a template,
  `CarrierDemandLP`), and `carrier_process_array`: a technology with any
  inputs and outputs on any carrier in fixed ratios per unit of
  activity, up to 8 modes sharing one capacity, `capacity_factor`,
  `capacity_to_activity`, `annual_fixed_cost` (residual capacity
  included), `capmin` and `lifetime` (each build retires after its life:
  capacity and annuity leave `capainst` / `capacost`; opt-in, elements
  without it build the same LP).  New converter `osemosys2gtopt`
  (`convert` an OSeMOSYS GNU MathProg data file, `compare` a run with
  the OSeMOSYS result tables) and the case `cases/osemosys_utopia`
  (Apache-2.0), whose objective must equal the upstream
  29446.86269 M$.  See
  [docs/design/osemosys-mapping.md](docs/design/osemosys-mapping.md).

- **70 new cases since 1.3.0** (`cases/`, see
  [docs/studies-and-cases.md](docs/studies-and-cases.md)).  The
  `lng_econ_*` LNG/gas economics suite (32 cases: spot vs contract,
  flare / reroute / diversion, hydro competition, SDDP variants, CO₂,
  two terminals), the literature gas networks `gas_dewolf_belgium` and
  `gas_liu_iegs_6b7n`, the mixed transmission + distribution system
  `aysen_sea` (33/23 kV DC backbone, 12 LinDistFlow feeders, 2,891
  buses, 2024, rebuilt with `gridrecon2gtopt`), the distribution
  expansion MIP `vad_atd1_f1` (140-bus área-típica feeder, 156
  candidates, VAD 2020–2024 data), `pncp_sic2006_2m`,
  `water_travel_orero`, `datacenter_shift_1b`, `case3375wp`,
  `hydro_thermal_eflow`, `ac_check_ieee118_calibrate`,
  `sddp_aperture_reforward` and more.

- **Geographic metadata and maps: GUI map view, line routes with
  towers, and `gtopt-wildfire` span-risk → PSPS costs (prototype).**
  `R[s,d] = w(class_s) · g(danger[s,d]) · length_s`: the structural
  class of each span is sampled along its route (towers CSV or planning
  `Line.waypoints` / bus positions) on the CONAF 2024 national wildfire
  risk rasters (new optional extra `wildfire`); the LIVE fire-weather
  danger comes, in a priority order, from the DMC 30-30-30 station
  forecast, the GWIS / Copernicus EMS FWI forecast (WMS GetMap GeoTIFF,
  no account) or an FWI computed from Open-Meteo forecasts (Van Wagner
  1987).  Line risk = sum / max / mean of span risk; `status_cost = K ·
  R[l, d(b)]` is written as a `LineCommitment/` long schedule plus a
  `line_commitment_array` snippet, with a span GeoJSON for maps.  Every
  output records source, forecast issue and fetch time; live downloads
  are cached per issue (`--offline` reuses them).  See
  [docs/methods/wildfire-span-risk.md](docs/methods/wildfire-span-risk.md).

  **Geographic metadata and GUI map view; line route with towers.**
  Optional WGS84 `lat` / `lon` on buses and point elements (bus,
  generator, demand, battery, capacitor, reservoir, junction, turbine),
  written by `gridrecon2gtopt`, `opendss2gtopt` and the RTS-GMLC case;
  the GUI gains a Leaflet **Map** tab (OSM + Sentinel-2 by default,
  configurable tiles with their licences), layout checks, results
  overlays (LMP surface, loading, unserved energy, SoC) and GeoJSON /
  KMZ export.  `Line.waypoints` (the trace, `bus_a` -> `bus_b` in tower
  sequence) lists plain points, towers or a mix: each item is `{lat,
  lon}` (WGS84) plus optional `kind` (`"point"` default | `"tower"`),
  `name`, `elevation` (ground, m a.s.l.), `structure_type`,
  `attachment` and `structure_height` (m above ground) — the DLR tower
  names, aligned with OSM / CIM.  Validation errors for invalid
  positions, unknown kinds and negative heights (line name + index);
  warnings for an attachment above the structure and for a DLR critical
  span (new optional `span` link) whose azimuth is more than 5° off the
  bearing of its route towers.  The GUI map draws a small marker per
  tower; GeoJSON / KMZ export the line as a LineString and every tower
  as a Point with its attributes (2-D, lon-first, EPSG:4326).
  `gtopt_shared.geo_route`: tower CSV -> waypoints, per-span segments,
  WKT and pandapower `geo` exports.  Pure metadata: the LP is identical
  with or without it.  See
  [docs/input-data.md §3.0](docs/input-data.md#30-geographic-metadata-optional).

- **`gtopt_opsim`: IEC 60870-5-104 and DNP3 telemetry transports.**
  `scada.transport` = `iec104` / `dnp3` (default `emulated`: the loop is
  unchanged) carries the measured snapshots and the engine set points
  over a real telecontrol protocol on TCP, behind a transport-agnostic
  `TelemetryAdapter`; the emulated latency / noise / drop-out chain
  stays in front.  Pure-Python subset: IEC 104 APCI (I / S / U frames,
  sequence numbers, k / w, t0-t3) with `M_SP_NA_1`, `M_SP_TB_1`,
  `M_ME_NC_1`, `M_ME_TF_1` (CP56Time2a), `C_SE_NC_1` (select / execute)
  and `C_IC_NA_1`; DNP3 link (CRC-16/DNP), transport and application
  layers with the class 0 integrity poll, g1 / g30 inputs, g41 analog
  outputs by SELECT / OPERATE or DIRECT_OPERATE, and IIN.  In-process
  mock station and outstation on localhost (or `serve: false` for an
  external one), a configurable point map, reconnect-and-retry recovery
  with stale-value and `hold` / `participation` fallbacks, link counters
  in `summary.json` and `telemetry.parquet`.  No IEC 62351 / DNP3 Secure
  Authentication.  See
  [docs/scripts/gtopt_opsim.md](docs/scripts/gtopt_opsim.md#9-scada-telemetry-transports-iec-60870-5-104-and-dnp3).

- **New export and database converters: `gtopt2pf` (DIgSILENT
  PowerFactory) and `ose2gtopt` (CNE OSE2000 databases).**
  Reads both published database layouts (the case map and the older flat
  folders): monthly stages with block shares, hydrology sequences, the
  OSE2000 discount factor, the network with its limits, planned elements
  as commissioning schedules and BESS as batteries.  Network reduction
  options (`--reduce-network plp|ose`, Kron equivalents by default,
  flowgates, station couplers, loss folding) and `--method cascade`,
  which writes a cascade over network fidelities (single bus, reduced
  networks, full network) as level system files.  See
  [docs/scripts/ose2gtopt.md](docs/scripts/ose2gtopt.md).

  **`gtopt2pf`: export the network to DIgSILENT PowerFactory (DGS).**
  Writes buses (`ElmTerm`), lines (`ElmLne` + `TypLne`), transformers
  (`ElmTr2` + `TypTr2`, tap and phase shift on the HV winding),
  zero-impedance ties (`ElmCoup`), synchronous and static generators
  (`ElmSym` + `TypSym`, `ElmGenstat`), batteries, loads (`ElmLod`) and
  bus shunts (`ElmShnt`) as a DGS 7.0 (or 6.0 / 5.0) file, impedances
  converted from gtopt's Ω/kV or per-unit data.  `--output-dir` +
  `--block S,T,B` make one solved block the load-flow operating point;
  DC links become two HVDC static generators.  Round trip checked with
  an independent DGS parser and the `pf2gtopt` importer; a real
  PowerFactory import is still to be verified
  ([docs](docs/scripts/gtopt2pf.md)).

- **`igtopt`: a unit on every numeric column** of the Excel template and
  a Sheet Guide generated from the element contracts; a gate keeps the
  template in sync with the C++ headers.

### Fixed
- **Cascade: a failed inherited-cut bound check is actionable and never
  silent.**  New `transition.inherit_cuts_lb_failed`:
  `warn` (default, the former behaviour) keeps the cuts, `purge` removes
  the inherited cuts and every cut built on them in the level's first
  iteration and re-solves the level with its own cuts only, `error`
  aborts the cascade.  In every mode the level's log line, the cascade
  summary and `cascade_levels.csv` / `level_summary.json`
  (`inherited_lb_check_failed`, new `inherited_purged` / `purged`) say
  so; under `warn` the level states that its gap is NOT a valid
  convergence certificate (a stationary stop could report `converged`
  with a negative gap, −0.44 % on sin_2026 L3).  The check now always
  reads the level's first iteration (a forget pass used to check the
  first iteration after the forget).
- **Cascade: a level's `use_line_losses = true` is no longer defeated by
  an inherited `line_losses_mode = "none"`, and level 0's overrides no
  longer leak into later levels.**  A
  level that set only `use_line_losses: true` ran WITHOUT losses when the
  cascade base, the top-level options or level 0 declared
  `line_losses_mode: "none"`.  The named mode beats the bool, and nothing
  warned (sin_2026 L3: 3820 columns instead of 5604).  The inherited
  `"none"` is now dropped, with a WARN (`silently defeated`), and the
  repaired options are what a later cumulative level inherits.  A level
  that sets both `use_line_losses: true` and `line_losses_mode: "none"`
  stays lossless, silently.  The runner pre-merges level 0's
  `model_options` to build the level-0 LP; later levels used to be cloned
  from those merged options, so every level-0 override (here `"none"`)
  leaked into levels that did not restate it, even under
  `model_options_inherit = base`.  Later levels now build on the run's
  own options (top-level ⊕ `cascade_options.model_options`) plus their
  effective overrides, so sin_2026 L3_full runs the run's
  `tangent_signed_flow`, not the default mode.
- **`$GTOPT_NAMING_DIALECTS_FILE` is read through the sandbox.**
  With `--sandbox-root`, an override that points outside the sandbox is
  now refused and the compiled-in naming-dialects dictionary is kept;
  before, the file was read wherever it pointed.
- **Internal phase boundaries no longer force a previous value of 0 or
  re-apply `initial_power`.**  Each phase is its own LP,
  and generation is not a cross-phase state.  So at the first block of
  phase 2, 3, … `generation_prev` (and any `<attr>_prev`) resolved to the
  constant 0, and the native `Commitment` ramp rows C4/C5 re-applied
  `initial_power`.  A hard ramp row `gen − gen_prev ≤ R` then read
  `gen ≤ R`, and a must-run unit with `pmin > R` or with a high
  `initial_power` made the phase LP infeasible.  Found in CEN PCP
  validation: CPLEX IIS of `pangueramp_constraint` with `generation_prev`
  forced to 0.  This is a bug fix with no option:
  - Under the default `model_options.prev_stage_link = "stage"` there is
    no ramp coupling at an internal phase boundary.  A user-constraint row
    with a `_prev` term is not emitted at the first block of a later phase
    (one WARN per constraint).  The `Commitment` first-block ramp rows are
    not written there, and the power-based `P̂_0` is free.
  - The horizon start is unchanged: `initial_power` /
    `initial_generation` still apply there.
  - New opt-in value `prev_stage_link = "phase"` couples the boundary
    for real, as a cross-phase state variable.  It registers the producing
    phase's terminal column of every user-constraint-referenced
    `(class, element, attribute)` triple as a state source and resolves
    the consuming phase's `_prev` term to an incoming state column.  The
    monolithic / cascade sequential solve and the SDDP forward pass pin
    that column, and the SDDP backward pass gives it a cut coefficient:
    the same machinery `block_state` decision variables and reservoir
    volumes use.  Under `"phase"`, a ramp written as a user constraint is
    enforced across the boundary; an unlinked producer keeps the boundary
    value 0.  The native `Commitment` ramp is not chained (it is free at
    the boundary in both modes).
- **An infeasible monolithic solve reports `infeasible` in solution.csv.**
  A non-optimal cell proven primal infeasible is now
  written with status 1 / `infeasible` (dual infeasible: 2 /
  `unbounded`), also when its backend was released (low memory), instead
  of -1 / `unknown`; the objective of every non-optimal cell is written
  as `nan` instead of a meaningless number.  `gtopt_lng_econ` drops its
  `unknown` + `infeasible_count` workaround.
- **SDDP stop messages count aperture feasibility cuts.**
  The "criterion met but not converged" lines (sync
  and async), the stop-reason note and the cascade level note printed
  "0 aperture(s) infeasible" when the stop was refused by aperture
  feasibility cuts; they now print `<d> dropped, <f> aperture fcut(s)`.
  Log text only, the gate is unchanged.
- **Aperture time-limit failures are no longer logged as infeasible.**
  The per-iteration "aperture solve(s) dropped"
  lines (sync and async) now split the drops into infeasible and failed
  (time limit / numerical / non-optimal).
- **`use_uid_fname = false` writes the element uid in the `uid` column.**
  Every row of every output stream had uid = -1 in
  that mode; the option no longer changes the uid column.
- **An unreadable `sddp_options.aperture_directory` no longer aborts
  SDDP.**  A path longer than PATH_MAX, a permission error or a file in
  place of the directory threw `std::filesystem_error` inside the
  `noexcept` SDDP constructor (SIGABRT).  The aperture cache now uses
  the error-code overloads: it warns and the apertures read
  `input_directory`, like a missing directory (options fuzz).
- **SDDP elastic prices use the per-demand VOLL when `demand_fail_cost`
  is 0.**  Cases that carry the VOLL on every `Demand.fcost` with
  `demand_fail_cost: 0` (older `plp2gtopt` output, multi-country cases)
  priced the accepted elastic repair (`forward_accept_elastic`, default
  `box_clipped`) at 0 USD/MWh (free invented state energy, every
  feasibility-cut relax row skipped) and every elastic slack at the
  1 USD/MWh fallback.  One system VOLL
  (`PlanningOptionsLP::system_voll`: the positive `demand_fail_cost`,
  else the largest inline per-demand curtailment price) now prices the
  elastic slacks, the accepted repair (each cascade level its own), the
  `loss_overflow_cost` default, the AC reserve calibration, the `lman`
  emin fallback and the AC-OPF shed price.  Cases with a positive
  `demand_fail_cost` are unchanged.
- **Fixed-MIP record check no longer reads null bound arrays.**
  `SolverBackend::fixed_mip_live` now checks the pinned columns in a
  helper that reads `col_lower()` / `col_upper()` only when there are
  pinned columns, and treats null bound pointers (allowed by the
  pointer-getter contract) as a stale record instead of dereferencing
  them.  Not reachable with the shipped plugins (clang-analyzer
  NullDereference, full tidy run 2026-12-13).
- **`--lp-file` without `--lp-only` no longer crashes SDDP and cascade runs.**
  Every SDDP / cascade run that dumped its LP with `--lp-file` and went on to
  solve died with SIGSEGV (rc 139) before the first iteration, leaving no LP
  file.  Under the default `low_memory = compress` (and under `off` with
  `release_backends`) a cell's solver backend is not loaded until its first
  use, and `PlanningLP::write_lp` wrote those unloaded backends; only
  `--lp-only` built them first.  `write_lp` now builds each cell from its
  snapshot for the write and releases it again, so the files are written and
  the solve gives the same objective as without the dump.
  `LinearInterface::write_lp` reports an unloaded backend as an error instead
  of dereferencing it.  Monolithic runs were not affected.
- **GPU monitor reads the NVML version string within its buffer.**  The
  canary check measured the 32-byte version buffer with `strlen`; it now
  stops at the first NUL inside the buffer, so a library that fills all
  32 bytes fails the canary instead of being read past the end.
- **`gtopt` and `gtoptTests` no longer export the C++ standard library.**
  An executable puts a symbol in its dynamic symbol table
  when a shared library seen at link time defines it too, so the weak `std::`
  template instantiations shared with `libspdlog.so` (`SPDLOG_USE_STD_FORMAT`)
  and Arrow made both executables export them (g++-15 CIFast `gtopt`: 2345
  symbols, 1836 `std::`, 342 `std::format` internals).  A plugin `dlopen`'d
  later bound its own weak copies to them: libcuopt_mathopt (prebuilt, another
  GCC) shares 49 symbols with `gtopt`, 20 of them `std::format`, whose
  libstdc++ ABI is not stable across GCC releases.  A linker version script
  (`cmake_local/ExecutableExports.cmake`, lld and GNU ld) now limits `.dynsym`
  to a whitelist: `malloc_conf` (read by `libjemalloc.so`) and, in a sealed
  build, `gtopt_sealed_marker`; `gtoptTests` exports nothing (copy relocations
  such as `std::cout@GLIBCXX_3.4` stay: they are the library's own objects).
  No plugin imports a symbol from the executable, so nothing else changes;
  sanitizer builds hide only the `std::` symbols (Clang's static runtime
  exports its interceptors from the executable).  CTest
  `gtoptStandalone.dynamic_exports` / `gtoptTests.dynamic_exports` fail on any
  `std::` or non-whitelisted export.  `RTLD_DEEPBIND` is not used (it crashes
  the cuOpt probe).
- **Boundary cuts of a non-last phase are no longer mis-scaled when
  the source overrides stage `discount_factor`s.**  The manifest phase
  table recorded only `discount_factor_end`: the annual factor at the
  phase end times the override of the NEXT phase's first stage.  The
  boundary target factor uses the override of the target's OWN last
  stage.  So a case truncated at a phase boundary that loaded its own
  phase-k cuts was scaled by override(last stage of k) /
  override(first stage of k+1) instead of 1.  Example: 3 stages of
  8760 h, rate 10 %, phases [s1], [s2, s3], overrides s2 = 0.8,
  s3 = 0.7, truncated to s1: the shift was x1.25 (source factor
  0.727272727 -> target 0.909090909), and a cut rhs went from
  11,438,677.69 USD to 14,298,347.11 USD.  It affected boundary cuts with
  `cut_splice = auto` (the default) and no `cut_scale`.  The manifest
  (gtopt and `gtopt_cuts` / plp2gtopt) now also records
  `discount_factor_last` (annual factor x the override of the phase's
  own last stage).  When the target is the source truncated at a phase
  boundary (same phase uids, end times and `discount_factor_last`), the
  boundary, and a hot start into the target's last phase, compare
  against it: the shift is exactly 1.  Other targets (another rate or
  overrides, e.g. a PLP-style source into a rate-based case) keep the
  next-stage factor.  A same-case hot start is unchanged.  A
  manifest without the field (written before 1.4.0) is read as before:
  for the source's last phase (every plp2gtopt boundary file) the old
  factor is exact.  For an earlier phase gtopt uses
  `discount_factor_end` and warns.
- **The PAMPL scalar `options.annual_discount_rate` reads the canonical
  rate.**  It read only the deprecated `options.annual_discount_rate`,
  so with the rate set in `simulation.annual_discount_rate` a user
  constraint saw 0 (a 5 % case: `1000 * options.annual_discount_rate`
  was 0 instead of 50).  It now uses `simulation.annual_discount_rate`
  first, then the options field.  That is the same rule as the stage
  discount factors, the annuities and the cut manifest, which all share
  one helper now (`effective_annual_discount_rate`).

- **cuOpt: no SIGSEGV after a crossover numerical error.**
  When cuOpt's crossover ends with "A numerical
  error was encountered" (termination NUMERICAL_ERROR), its solution
  object has invalid device buffers, and `cuOptGetDualSolution` crashed
  the process inside libcuda.  It was seen with lone PDLP and a
  `time_limit`, on gtopt's re-solve with looser tolerances.  The plugin
  now reads the primal / dual / reduced-cost vectors only when the
  termination status carries a solution.  A NUMERICAL_ERROR (or
  NO_TERMINATION) result keeps empty vectors, as after a failed
  `cuOptSolve`, and still drives the fallback chain.
- **cuOpt: the objective constant reaches cuOpt as `objective_offset`.**
  The plugin solved without the constant and added
  it to the reported objective afterwards.  cuOpt's barrier stops on
  complementarity / (1 + |objective|), so with |c.x| about 30 times the
  true objective (1-day PCP LP) it stopped about 30 times too early:
  5835152.46 USD, 2.6e-4 above CPLEX (5833654.92 USD).  With the offset
  the gap is 1.8e-5, the same as cuOpt on gtopt's MPS dump of the LP.
- **cuOpt MIP: knapsack cuts are off by default.**  In
  cuOpt 26.10.1, knapsack cuts together with MIR or flow-cover cuts give
  an invalid dual bound: cuOpt reports "Optimal" at a worse objective
  (reducer `min899`: 1447.05 instead of 1430.723).  The plugin now sets
  `mip_knapsack_cuts = 0` for every MIP solve (LP solves are unchanged)
  and logs `cuOpt MIP: knapsack cuts disabled (cuOpt 26.10 invalid-bound
  bug, #1082)` once.  An explicit `mip_knapsack_cuts` in `cuopt.cfg` /
  `cuopt.prm` still wins.
  **Known issue:** this is an upstream cuOpt 26.10 bug; gtopt only works
  around it.  The hang after "Bound strengthening detected
  infeasibility" was not seen with knapsack cuts off, but it may still
  occur.  Check cuOpt MIP results against HiGHS or CPLEX.
- **Cascade with a single phase no longer crashes: it runs as monolithic
  with its cells built.**  A cascade falls back to the monolithic solver
  when it has fewer than 2 phases, but the lazy base build
  (`cascade_options.lazy_base_build`) still deferred the base cells when
  level 0 had its own `system_file`, so the monolithic solve read an
  empty cell set and segfaulted.  One shared rule
  (`multi_phase_method_runs_monolithic`) now decides both the method and
  the deferral.  As a safety net, `PlanningLP::resolve` refuses a
  cell-less shell for any method other than a real cascade (internal
  error, no crash), and `active_future_cost` returns no element when
  there are no cells.
- **HiGHS: the `scaling` option now maps to the right
  `simplex_scale_strategy` values.**  The plugin wrote
  `automatic` → 4 and `aggressive` → 1, but in HiGHS 1.16.1 the values
  are 0 off / 1 choose / 2 equilibration (the default) / 3 forced
  equilibration / 4 max value, so `automatic` ran the max-value scaling
  instead of HiGHS's default and `aggressive` was only "choose".  Now
  `none` → 0 (unchanged), `automatic` → HiGHS's own default
  (equilibration, 2; restored from HiGHS, not hard-coded, also with
  `reset_native_params = false`), `aggressive` → 3 (forced
  equilibration, never abandoned for a poor improvement).  The robust
  re-solve (`engage_robust_solve`, aperture rescue) likewise forces 3
  instead of 4.  HiGHS LPs solved with the default `scaling =
  automatic` (every SDDP pass) now use different scaling, so iteration
  counts and, on degenerate LPs, the reported vertex can differ;
  objectives agree.
- **`tools/run_tidy.sh`: the clang-tidy result cache is one shared
  directory.**  The default `CTCACHE_DIR` is now
  `${XDG_CACHE_HOME:-~/.cache}/ctcache` instead of
  `${TMPDIR:-/tmp}/ctcache-$USER`.  A per-run `TMPDIR` used to give each
  run an empty cache.  On hosts with a shared NFS home it is now one
  central cache.  An explicit `CTCACHE_DIR` still wins; CI sets its own.
- **cuOpt: a forced lone barrier returns the interior point, and gtopt
  warns about it.**  With `GTOPT_CUOPT_METHOD=barrier`,
  cuOpt 26.10.1 runs crossover but returns the pre-crossover interior
  iterate (primal, duals and objective), about 6e-7 relative off the
  vertex optimum (ieee_14b 1.45 USD, ieee_9b 1.12 USD above HiGHS).  The
  cuOpt C API has no setting or field that returns the vertex, so the
  plugin keeps the forced method and warns once per process.
  **Known issue:** when barrier wins the default concurrent race, the
  same interior result comes back.  This happens on large LPs: on a
  1-day PCP relaxation (242k rows) the objective was 2.6e-4 relative
  above CPLEX.  cuOpt stays opt-in; check results against a simplex
  solver until the fix in 1.4.1.
- **PAMPL: a param re-declared with an identical value is accepted with a
  warning instead of exit 3.** Legacy plexos2gtopt
  output declares the shared soft-penalty tier once per
  `uc_<family>.pampl` file (`param soft_floor_penalty = 10;` in
  `uc_operational.pampl`, `uc_reserve.pampl`, `uc_security.pampl`, …),
  and the batch loader rejected the second file with "param
  'soft_floor_penalty' is already defined (by an earlier user constraint
  file or user_param_array)".  A `penalty <ident>` is resolved at parse
  time against the file's own params, so an identical re-declaration is
  interchangeable: it now loads with a warning and a single
  `user_param_array` entry (the first definition wins).  A
  re-declaration with a DIFFERENT value is still rejected — there two
  definitions would fight over one name —, as is a conflicting
  `user_param_array` entry; same-file duplicates get the same
  identical-vs-conflicting treatment inside `pampl_parser.cpp`.
  New conversions emit a family-prefixed name per file
  (`operational_soft_floor_penalty`, …, #772) and never trigger this.
- **plexos2gtopt: no scratch or extraction dirs in `/tmp`
  .** Each run that read a `RES*.zip[.xz]` leaked ~270 MB
  in a `plexos_layout_*` mkdtemp dir; on a tmpfs `/tmp` they filled 32 GB
  and starved the host.  The solution `.accdb` / `Log.txt` are now
  extracted once per bundle into a cache keyed on path + size + mtime
  (`~/tmp/gtopt/plexos_layout/<key>/`, or
  `<output_dir>/plexos_cache/res_accdb/` with an explicit `--output-dir`),
  reused by re-runs, staged and renamed atomically, partial files removed
  on failure.  Every other scratch dir lives under
  `~/tmp/gtopt/plexos2gtopt/` (0o700), removed at exit
  (`GTOPT_KEEP_SCRATCH=1` keeps it).
- **plexos2gtopt: generator auxiliary use read by PLEXOS property, in
  the right units; `--apply-generation-aux-use` replaced by
  `--generation-aux-use auto|on|off`.**  The converter read
  `Gen_AuxUse.csv` as a PERCENT and wrote it as `Generator.lossfactor`;
  the file holds MW of station service, and no PLEXOS property references
  it (on the CEN PCP it is an orphan, informational file).  Now the aux
  values come only from the XML property data (`Aux Fixed` / `Aux Base`
  [MW], `Aux Incr` [%]), and `auto` (default) follows the Region `Load
  Metering Point`: applied only when every Region is `Sent Out`.  When
  applied it is an approximate `Generator.lossfactor` (warned), `pct /
  100` for Aux Incr and `aux / rating` (`--generation-aux-rating gross`,
  PLEXOS) or `aux / (rating + aux)` with pmax raised to gross (`net`).
  An unbound `Gen_AuxUse.csv` is only reported (count, total MW, aux
  share of gross) unless passed with `--generation-aux-use-file`.
  Converted CEN PCP cases are unchanged (byte-identical planning JSON for
  PCP 2026-11-03).  `--apply-generation-aux-use` /
  `GTOPT_APPLY_GENERATION_AUX_USE` are removed.

- **The log file keeps its last lines on every exit path**
  . The flushes before an error return or the end of
  `main` could leave the tail of `gtopt_N.log` in the async queue; they
  now wait (bounded, 5 s) until the worker has written everything logged
  before the call.  A crash (SIGSEGV / SIGABRT / ...), a
  `std::terminate`, the third SIGTERM (forced exit) and a SIGTERM under
  `signal_handling = os` now flush the log first, through a flusher
  thread woken async-signal-safely and waited for at most 2 s, so a core
  dump has the last lines and the handler can never deadlock.  The
  default-logger swaps keep the replaced logger alive for threads still
  logging through it, and `--trace-log` no longer mutates the sink list
  of a live async logger.

- **pp2gtopt and the MATPOWER AC-check case.**  pandapower 3.4 names the
  buses of a MATPOWER case `""`: blank names are now ignored, so an
  unnamed network falls back to the bus index.  `load@bus:<n>` addressed
  the wrong bus of a MATPOWER network (bus number = index + 1): the
  MATPOWER loader now keeps the bus number and `@bus:<n>` resolves it
  (bus names still match when they do not clash); a profile column that
  matches no element is now an error; `--allow-unmatched` restores the
  warning-and-drop behaviour.  `load.scaling = 0` no longer becomes full
  load.  `cases/ac_check_matpower/make_case.py`: the units now come from
  the original `mpc.gen` / `mpc.gencost` tables (one per in-service row
  with its `PMAX`, Q range and the average incremental cost of its cost
  curve) instead of pandapower's power-flow tables — the ext_grid was a
  `pmax = 1e9` MW slack at 10 $/MWh and every MATPOWER generator
  imported as an `sgen` was netted into the loads (ACTIVSg2000: 389 units
  instead of 432, 9 negative demands).  `PMIN` stays 0 by default;
  `--pmin mpc` keeps it.

- **Network data hygiene: placeholder caps and the zero-impedance tie
  floor.**  Placeholder line caps (>= 9999 MW) no longer inflate the
  auto `theta_max`, no longer put a loss ladder up to the placeholder
  into the LP (1e30 made the solve fail), and an unlimited generator no
  longer shrinks the loss range of unrated lines.  The relative
  zero-impedance tie floor (`model_options.tiny_reactance_rel_scope`,
  default `voltage_level`) is now taken per line voltage level: one
  median over every line let the most numerous class set it (on a
  SMART-DS feeder the LV lines tied real 12.47 kV sections, dropping
  their R and X — AC check losses 189 kW instead of 387 kW, voltage
  errors up to 0.023 p.u.).  On single-voltage data and on the CEN/PLP,
  COES and PET cases the tie set is unchanged; `global` restores the old
  rule.  **LinDistFlow buses without a voltage source**
  (`model_options.ldf_isolated_bus_mode`, default `drop`): a bus with no
  electrical path to a reference bus but with `vmin_pu` / `vmax_pu` and
  a shunt made the LinDistFlow LP infeasible; such islands now get no
  voltage column, bounds, reactive balance or voltage-drop rows (the
  load is unserved through `demand_fail`), and one warning lists the
  count and up to 10 names.  An unbounded expansion candidate ceiling
  (`expcap·expmod >= 1e20`) now fails on every solver (HiGHS accepted
  `5e30` as a finite cap and the candidate's voltage-drop rows collapsed
  to ~0).

- **Install and plugin loading: every installed binary and plugin
  resolves its own libraries.**  The install RUNPATH scan now walks the
  transitive link graph, so a non-system Arrow (conda, `~/.local`,
  `~/opt`) is no longer missing from the installed `bin/gtopt` RUNPATH
  (which failed with `libparquet.so.2600: cannot open shared object
  file`); plugins keep the order and do not get the host's
  Arrow directories.  Installed solver plugins now load the solver
  library they were linked against: the plugin RUNPATH is
  `$ORIGIN:<solver lib dirs>:$ORIGIN/../..` (a stray same-soname library
  in `<prefix>/lib`, e.g. an old `libhighs.so.1` in `~/.local/lib`, used
  to be loaded instead and the identity check refused the plugin), and
  the Ipopt plugin's install RPATH lists the Ipopt directory (a
  non-system Ipopt did not load).  `install.sh`: a stray HiGHS in the
  install prefix no longer beats `HIGHS_ROOT_DIR` (the wanted HiGHS now
  goes to every configure as `-DHIGHS_ROOT_DIR`, `-DHiGHS_ROOT`,
  `-Dhighs_DIR`, ahead of the prefix in `CMAKE_PREFIX_PATH`; a different
  HiGHS in the prefix is reported, nothing deleted, and the final report
  prints the `libhighs` path and version the installed plugin resolves
  to).  New ctests `gtopt.install_rpath_scan`, `gtopt.install_runpath`,
  `gtopt.plugin_runpath` and `gtopt.plugin_runpath.ipopt`.  See
  BUILDING.md.

  **`gtopt-net reduce --loss-mode off|uplift|gen-lossfactor` writes a
  truly lossless case.**  The reduced case kept the model
  `line_losses_mode` and every per-line `use_line_losses` /
  `line_losses_mode` / `loss_segments`; a per-line `use_line_losses =
  true` overrides the model-level `false`, so such a line kept its loss
  model in the "lossless" relaxation.  Both are now removed.

- **Throughput cost for single-flow batteries.**  `Battery.cost_eps` /
  `model_options.battery_cost_eps` now applies under
  `battery_flow_mode = single`: when ε > 0, one `throughput` column
  u ≥ 0 per block (cost ε) and two rows u ≥ p, u ≥ −p price |p|.
  Charging only to spill then pays only below a bus price of −ε
  (independent of the efficiencies).  ε = 0 (default) builds nothing: the
  LP is unchanged.  Output `Battery/throughput_sol` when built;
  `validate_planning` no longer warns that the option is ignored.

  **`Battery.charge_cost` no longer shifts the reported objective**
  . The charge cost rode on the synthetic charge
  demand as a negative `fcost`; the demand-failure substitution added
  its baseline to the objective constant, so every reported objective
  was off by `−charge_cost × pmax_charge × hours`.  The charge demand is
  now a sink (`Demand.sink_price = −charge_cost`): the same cost per MWh
  on the charging column, no failure variable, no constant.  Dispatch
  and prices are unchanged; objectives of cases with `charge_cost` move
  up by that constant.

- **GasPipe line pack is carried across stages.**  Every stage used to
  restart the pack from `linepack_ini` (the previous-block column was
  local to the stage): with `gas_options.linepack_cyclic = true` (the
  default) the end-of-stage surplus vanished at each stage boundary,
  with `false` every stage refilled the pack for free.  The first block
  of a stage now starts from the previous stage's closing pack (same
  phase), and the cyclic close binds at the phase's last stage only.
  Single-stage cases are unchanged (every in-repo gas case); multi-stage
  cases change.  An open pack (`linepack_cyclic: false`) is now accepted
  with several stages.  New e2e case `cases/gas_lp_pack_stages`
  (`gas_lp_pack` in four one-hour stages: same objective, 271755.08 $).

- **Solver parameter hygiene.**  A solve no longer inherits solver
  parameters of an earlier option bundle: one solver
  instance runs many solves (a MIP and its fixed-LP duals, SDDP passes,
  robust retries), and an option bundle wrote only the fields it set — a
  MIP gap, time limit, barrier tolerance, scaling, memory emphasis or
  MIP root algorithm of an earlier bundle stayed in force.  The new
  solver option `reset_native_params` (default `true`) restores the
  solver defaults before every apply (CPLEX `CPXsetdefaults`, HiGHS the
  options a bundle may leave unset); `false` is the previous behaviour.
  The warm-start param file now reaches the SDDP warm re-solves
  : `SolverOptions::overlay` dropped `advanced_basis`, so
  `cplex_warmstart.prm` / `highs_warmstart.opts` were never loaded; the
  flag now survives the overlay (a case-level `advanced_basis` in
  `solver_options` is dropped with one warning), the warm sibling's keys
  are undone on HiGHS, Gurobi and MindOpt before a cold solve, and the
  param-file load is logged once per file.  Solver plugins keep their
  options, robust-solve state and log across model reloads and instance
  recreation: HiGHS silently zeroed matrix entries with |a| <= 1e-9
  (above gtopt's own 1e-10 threshold), so a cut coefficient in (1e-10,
  1e-9] lost its term without the bound relaxation `drop_tiny_cut_coeffs`
  applies (a possibly invalid cut) — the plugin now sets
  `small_matrix_value = 1e-12` on every instance, and `load_problem`
  (which resets every HiGHS option) is now followed by re-applying the
  fixed options, an engaged robust solve and an open log.  CPLEX
  (`load_problem` opens a fresh env) and CBC / CLP dropped an engaged
  robust solve and an open log; Gurobi applied every option to the
  master env only, but a model reads its own copy of the env, so options
  set after `load_problem` never reached the solve — they now go to the
  model's env too.  CLP's robust solve restores the scaling it forces;
  MindOpt keeps everything; SCIP builds its instance from the options
  inside each solve.  New `SolverBackend::get_native_option(name)` reads
  a live native parameter from the solver itself (CPLEX, HiGHS, Gurobi,
  MindOpt, CBC / CLP).  Plugin ABI 21-22 (24 in the release; see
  *Changed*).

  **HiGHS no longer dropped by a late solver-validation probe.**  A
  `load_all_plugins()` after HiGHS had already solved in the process
  probed HiGHS again in a fork child; HiGHS 1.16 keeps one task scheduler
  per OS thread, the child inherited the parent's scheduler without its
  worker threads, and the probe's reset joined threads that do not
  exist: SIGSEGV in `pthread_clockjoin_ex`, a 1.1 GB core per attempt,
  and HiGHS removed from the registry.  Three layers: a solver is
  validated once per process, the fork child runs the probe on a fresh
  thread, and the HiGHS plugin never resets a scheduler inherited across
  `fork()`.

- **plp2gtopt: LNG economics match PLP.**  LNG terminals carry their own
  MWh-per-m³ factor: `LngTerminal.mean_production_factor` was left
  unset, so gtopt used its 5 MWh/m³ fallback whatever the case data; it
  is now the mean of `GnlRen × Efficiency × 3.6` over the linked
  generators — the same MWh per m³ as the heat rates — and a warning
  flags a factor outside the [0.1, 100] carrier-scale range.  LNG-linked
  generators now cost `CReg / Rendim`, as in PLP: PLP replaces the
  `plpcosce.dat` variable cost of every central linked to a terminal
  with `CReg / Rendim` (the plant pays regasification only and the tank
  gas is valued by the tank balance dual); plp2gtopt kept the `plpcosce`
  cost, so the gas was priced twice.  The linked generators' `gcost` is
  now `CReg / Efficiency`; `CGnl` stays unused, as in PLP.  LNG is no
  longer vented by default: PLP's vent cost `CVer` was copied into
  `LngTerminal.spillway_cost`, which opened a vent column the LP could
  use to dump must-take cargo; the terminal now gets `spillway_capacity
  = 0` (no vent column) and the hard `emax` is the room bound for each
  cargo (`--legacy-profile cen` and `gtopt_expand lng --allow-venting`
  keep the priced vent).  The LNG holding cost (PLP `CAlm`) was
  24×/stage-days off: `CAlm` is \$/m³/day, charged as `CAlm/24 × stage
  hours` on the end-of-stage volume; `ecost` is now a per-(stage, block)
  schedule `CAlm × duration_b / 24`.  The standalone `gtopt_expand lng`
  CLI has no block durations and drops a non-zero `CAlm` with a warning.

- **plexos2gtopt: must-run units are no longer forced ON while
  unavailable (pmax 0 MW).**  A PLEXOS `Gen_Commit` forcing of +1 over
  the whole horizon became `Commitment.must_run = true` even when the
  unit's `Gen_Rating` was 0 MW in part of it, and gtopt refused the case
  at the bound check (CEN PCP: ERSA_BIOBIO 2026-04-22, 56 of 111 blocks).
  The writer now reads the final emitted `Generator.pmax` and drops every
  forced-ON pin on the blocks where it is 0 MW: such a unit ships a
  per-block `fixed_status` (1 where available, -1 = free where pmax = 0)
  instead of `must_run`; units with pmax > 0 everywhere keep `must_run`.
  Replaces the study-side `f1_hard_patch_mustrun.py` patch.

- **plp2gtopt: five unit-conversion fixes.**  FlowRight `fail_cost` from
  `plpvrebemb.dat` was 3.6× too high: the Costo de Rebalse is already
  $/(m³/s·h) (no `FactTiempo` factor), so `2 × max(rebalse)` is now
  unscaled (LMAULE 5000 → 10 000 instead of 36 000 $/(m³/s·h)).
  `plpmat.dat` `CVert` was 3.6× too low: it is \$/dam³, so it is now ×
  3.6 (CEN 0.01 → 0.036 \$/(m³/s·h)).  `gtopt_expand` Maule
  `invernada_economy: plp_flags`: `EconInvernCosto` was 1000× too cheap
  (PLP prices the Invernada economias stock per dam³; now × 1000, CEN
  0.1 → 100 \$/hm³).  `--soft-storage-bounds` cost units: the soft
  `efin` / maintenance-`emin` price took the Costo de Rebalse unchanged
  (\$/(m³/s·h)) and `CVert` / `--soft-emin-cost` (\$/dam³): 277.8 and
  1000 times too cheap; now ÷ 0.0036 and × 1000.  `plpminembh.dat` cost
  units: `EmbCostoH` is a price per dam³ of shortfall but was written
  unchanged as `Reservoir.soft_emin_cost` (\$/hm³): the soft floor was
  1000 times too cheap (CEN COLBUN / RAPEL: 10 instead of 10 000
  \$/hm³); now × 1000 (affects `--rules-mode legacy` only; `hard_first`
  writes these floors hard).

- **SDDP forward feasibility cuts: edge-state duals, deepening,
  multi-cut projection and validity conditions.**  A state parked
  exactly at its emin / emax has a degenerate fixing-row dual in the
  elastic clone, so the feasibility cut priced every reservoir at emin
  and the previous phase met it by keeping free water in the wrong one
  (XM weekly case: 500 fcut cycles p12 → p11, `fact_max_cycles`,
  rollback stall; the 20-scene run failed the same way).  The elastic
  clone now evaluates such a state just inside its box
  (`sddp_options.fcut_strip_edge_duals`, default `true`; `false` =
  legacy clone) and the cut builders fold the nudge back into the
  right-hand side; when the whole repair costs no more than the free
  water the nudge hands out, the clone is solved again without the
  nudge.  New `sddp_options.fcut_slack_cost_factor` (default `2`, `1` =
  legacy): the farkas_recursive slacks on the phase's installed fcut
  rows cost `factor × row_scale` (at `1` a cut the incoming state
  relieves 1:1 tied with the state slack and the scene had no usable
  cut).  With both, the 20-scene XM iteration 1 went from 47 HOLGURAS /
  5 feasible scenes to 0 / 6; the infeasibility-loop dump units are
  physical now (auto-scaled reservoirs showed at 1/scale of their
  state).  Aggregated forward feasibility cuts support the feasible
  region (`sddp_options.fcut_deepen`, default `true`): the right-hand
  side is now `min π·x` over the infeasible phase's feasible region with
  the incoming states free in their boxes (valid, one LP re-solve per
  cut; with 16 substitutable reservoirs a phase took 789 cuts and three
  scenes hit `forward_max_attempts`).  Multi-cut feasibility bounds are
  valid (`sddp_options.multi_cut_projection`, default `true`): a
  multi_cut row bounded one state at the elastic repair's value, cutting
  off feasible states whenever another state can supply the same
  shortfall (2026-12-06 CL-PE: COLBUN's floor split into bounds on
  LMAULE, CIPRESES and COLBUN; the invalid chain reached p1 and the
  scene was declared infeasible from its own initial state); each bound
  is now the projection of the phase's feasible region on that state and
  is dropped when another state can substitute.  Forward feasibility
  cuts carry an opt-in inward tolerance margin
  (`sddp_options.fcut_inward_margin`, default `0`, in solver feasibility
  tolerances): a cut holding a state exactly on its boundary was met by
  p-1 only to the solver tolerance, so p came back infeasible by the
  same tolerance-sized amount and the backtrack cycled.  The
  `fcut_deepen` / `multi_cut_projection` support LPs had validity
  conditions fixed (Fable cut-oracle review): the support LP now frees
  every elastic fixing row (so the states the IIS filter re-pinned range
  over their box), uses the live box of each source column, forces
  crossover and keeps the elastic cut unless the solve is a proven
  optimum, skips MIP phases, and a deepened cut gets no inward margin.
  Tiny cut coefficients are removed without invalidating the cut
  (`sddp_options.cut_coeff_rel_eps`, default `1e-9`, and
  `cut_coeff_safe_drop`, default `true`): a term below `cut_coeff_eps`,
  or whose |a|·(box width) is below `cut_coeff_rel_eps` times the row's
  largest such product, is dropped and the row bound moved by the term's
  worst case over the column box, for every cut install path; a fixed
  column (a trial state) is never dropped, and a bound write that widens
  a column past the box of a dropped term is logged once.  The multicut
  broadcast no longer re-installs each cut on the scene that produced it
  ; `sddp_options.share_cut_own_scene = true` restores the
  legacy duplicate for one release.

- **SDDP: invalid optimality cuts from dropped backward apertures.**  When
  apertures were dropped (infeasible, timed out, abandoned, or their
  feasibility cut could not be built), the cell's expected cut was
  renormalised over the feasible apertures.  That is a valid lower bound
  only if (1 - P_F)·Q_F(x) <= sum over dropped apertures of p_k·Q_k(x),
  which fails when the cheap (wet) apertures are the infeasible ones (a
  hard storage cap without spillway): the cut overestimates Q, stays in
  the pool, and inflates the LB.  Hand example: two apertures, p = 0.5,
  at x = 9 the cut alpha >= 1200 - 100x is twice the true
  Q = 50(12 - x) on [0, 8].
  - `aperture_fcut_after_drops` now defaults to **0** (was 2): with
    `aperture_infeasibility = feasibility_cut` the L-shaped rule (a
    feasibility cut, no optimality cut) applies from the first proven
    infeasibility.  `2` stays reachable.  Expected cost: one extra
    elastic solve per infeasible aperture from its first occurrence.
  - New `sddp_options.aperture_drop_weighting` (`[sddp]
    aperture-drop-weighting`) for every cell that still drops apertures
    (`drop` mode, the soft window, every fallback): `lower_bound`
    (default; keep the probability mass, dropped apertures at
    `alpha_min`, no cut when `alpha_min` is unset), `skip_cut` (no
    optimality cut, no Benders fallback cut) or `renormalise` (the old
    cut, possibly invalid).  Renormalised cuts are tagged `rcut`, counted
    in the run summary, `solver_status.json`
    (`aperture_summary.renormalised_cuts`, plus `lb_cuts` /
    `skipped_cuts`) and `SddpSummary`, and warned about once per run.
  - New `probability_weighted_benders_cut` (no renormalisation, no
    single-cut shortcut); the drop path no longer uses
    `weighted_average_benders_cut`, which renormalises.
  - Follow-up (not done): `aperture_infeasibility = elastic_penalty`
    (solve dropped apertures with penalised slacks and keep the full
    probability).  See `docs/methods/sddp.md` (Expected cut with dropped
    apertures).

- **Cascade `system_file` / aperture systems dropped their PAMPL rules**.
  A cascade level that swapped in its own `CascadeLevel.system_file` (and
  every SDDP `aperture_system_file` system) only parsed the JSON: the
  file's `system.user_constraint_files` were never expanded, with no
  warning, so the level ran without its user constraints (repro: a `g1 <=
  10` PAMPL cap gave 500 $ per phase under cascade vs 4100 $ under
  SDDP).  Every System loaded from a file is now finished by the shared
  `finish_loading_system`: constraint files and reserve-market tables
  are loaded under the run's options, relative paths resolve against
  `input_directory`, then the level file's directory.  A missing/invalid
  file, or constraint files that expand to zero constraints, is an
  error.  INFO log per swap: `Cascade level <name>: loaded N user
  constraints from M PAMPL file(s)`.

- **SDDP stops and the forward pass: stop handling, no-progress stop
  and tolerance snap.**  A first stop no
  longer waits for a backtracking simulation pass
  (`sddp_options.stop_simulation_mode`, default `no_backtrack`): on
  2026-12-06 (CL-BO) the first SIGTERM ended training during iteration 1,
  then the simulation pass started and backtracked for more than 3
  minutes until a second SIGTERM.  Now a stop before any iteration of a
  cut-free solve completed runs no simulation pass, and in a simulation
  pass after a stop every forward backtrack attempt checks the stop
  first (the scene is cancelled and not written out); `full` restores
  the old behaviour, `skip` runs no simulation pass after any stop.  A
  second SIGTERM ends a running simulation pass: it still ignores the
  graceful stop (its output is what that stop saves) but honours the
  fast one — no retry, cancelled scenes are not written out, cuts and
  status are saved; the aperture re-forward cycle loop also checks the
  stop request on every cycle.  A stop request during the α / state-link
  setup ends the run at once (`sddp_options.setup_honours_stop`, default
  `true`): the setup (which under `compress` restores every (scene,
  phase) cell from its snapshot) never looked at the stop request, so a
  SIGTERM there let the whole setup finish, then the simulation pass
  solved every cell and the output wrote them — a large monthly SDDP run
  kept growing from 67.5 to 70.6 GB after its SIGTERM; a stop before the
  first iteration now ends the run as stopped before the solve (exit 5,
  no simulation pass, no solution output).  `false` restores the
  previous behaviour.

  **SDDP forward pass: no-progress stop and tolerance snap.**  A scene
  whose phase p is infeasible for every reachable state looped "elastic →
  fcut on p-1 → backtrack" until `forward_max_attempts` (5000 solves, 20
  min per iteration on the 2026-12-06 CL-PE run, 16 500 identical
  backtracks): the forward pass now checks each fcut at p-1's trial
  state, escalates an ineffective cut to a `farkas_recursive` certificate
  from a clone that relaxes those rows, and — if still no installed row
  is violated, or p-1 repeats a trial state — declares the scene
  infeasible for the iteration with one warning naming the phase and each
  moved state link (`sddp_options.forward_no_progress_stop`, default
  `true`; `false` restores the old loop).  A tolerance-sized
  infeasibility no longer ends a scene (`sddp_options.forward_snap_tol`,
  default `1e-6`): on the 2026-12-06 CL-PE run the no-progress stop
  dropped feasible scenes (s4, s14 at p7) because the elastic repair
  moved one reservoir by < 5e-4 hm³; such a phase is now re-solved once,
  cold, at the repaired state before the no-progress stop may fire; `0`
  disables.

- **Cascade restarts (`--recover` / `--hot-start`).**  `--recover` alone
  did nothing: a cascade restarted every level cold — the
  config-file defaults layer ran the `--recover` gate and set
  `recovery_mode = none`; the gate now runs for the command line only.
  A restart on a finished cascade ignored changed level options
  : `--hot-start` / `--recover` with every level `done`
  skipped all levels even when the last one's `max_iterations` was set to
  0 (or raised).  The checkpoint now stores each level's stopping
  options (`levels[].options`: max_iterations, min_iterations,
  convergence_tol, stationary_tol / window / gap_ceiling,
  simulation_mode), and the first `done` level whose options changed is
  re-entered with its own cuts (`max_iterations = 0`: simulation and
  output only; a raised cap: training continues), with a warning naming
  the change; `cascade_options.reenter_changed_levels = false` keeps the
  old skip.  `simulation_mode` with `--hot-start` loaded no cut
  : simulation mode clears the cut output path, so only an
  explicit `cuts_input_file` worked; a simulation-mode hot start now
  reads the combined cut file of the output cut directory.  Restarted
  cascades no longer install cuts twice: a resumed level
  took its inherited cuts from the checkpoint only, a level that
  inherits cuts takes no directory hot start, the directory load
  installs each cut once, the base `cuts_input_file` under `--recover`
  is no longer installed twice at a level after a `system_file` change
  with `-1` inheritance, and `inherit_optimality_cuts = N > 0` forgot
  self-generated cuts with several scenes (it removed the first `count`
  cuts of each scene, with `count` = the total inherited over all
  scenes) — it now removes exactly the inherited cuts, by cut key.
  Cascade cut forgetting crashed on the last level:
  right after "forgetting N inherited cuts" the run stopped with
  "snapshot reconstruct returned without restoring the backend"; phase 1
  of the forget pass now skips the simulation pass (it was wasted work:
  its policy still had the inherited cuts).

  **Directory hot-start cuts are kept**: the cuts a
  directory hot start loads now enter the SDDP cut store, so
  `cut_recovery_mode = replace` writes them back and a cascade
  transition hands them over.  `sddp_options.hot_start_cuts_persist =
  false` restores the previous behaviour.

- **User constraints and PAMPL.**  A standalone user constraint could
  not reference a variable bundled in a `UserModel`:
  `decision_variable('X')` found no column (strict mode threw; with any
  standalone `DecisionVariable` the term was silently dropped).  The
  bundled variables' block/stage columns are now built right before the
  first standalone constraint of each (scenario, stage); the models'
  constraint rows keep their place, so the row order is unchanged.
  A term on an element inactive in the first stage(s) is an implicit 0,
  for every element class: a battery (or reservoir, storage, converter,
  ...) whose `active` schedule is off in stage 1 had registered no
  column when the stage-1 row was built, so `battery(7).charge` failed
  with `unknown battery name 'uid:7'`; the resolver now asks the
  element's activity probe (single terms, `sum(...)` and PAMPL alike;
  bare-uid references get the same leniency as name references;
  `seepage` gained the activity probe).  An unknown name or uid still
  aborts.  PAMPL: products of params are linear — `a * b`, `a * b * x`
  and `pct_elec * seasonal[month]` used to fail with "Non-linear
  product"; params are coefficients resolved per stage, so only variable
  x variable is rejected now.  `p[month]` is accepted in a constraint as
  a synonym of the bare monthly param.  `gtopt_check_pampl` gains a
  `linearity` check and knows every attribute the C++ registers.

- **plp2gtopt `plpcenpmax.dat`: range/intercept form, and the default
  ignores the curve.**  PLP's Pmax(V) curve (`FPmaxvol`, intercept form
  `c + s·V`, range segments) caps the turbine flow; the converter copied
  `Const_i` as the point-slope value at `Vol_i`, which under-stated Pmax
  (COLBUN 365 MW instead of 474 MW at 1144 hm3) and made CANUTILLAR's
  production factor 0 below 118.6 hm3.  Each constant is now converted
  to the value at its own breakpoint (`--cenpmax-form range`, default);
  `--cenpmax-form point-slope` restores the raw copy.  And the curve is
  not an efficiency: plp2gtopt turned it into the turbine production
  factor, which gave plp_2y CANUTILLAR a factor of −0.27 (clamped to 0)
  at 89.94 hm³; the default now ignores the curve (`--cenpmax-mode
  off`).  `--cenpmax-mode discharge_limit` (also `--legacy-profile cen`)
  writes PLP's flow cap as one turbine `ReservoirDischargeLimit` per
  curve; the old mapping, with the point-slope conversion fixed, is
  `--cenpmax-mode production_factor`.  The optional `--cenpmax-check`
  compares Pmax(V) with pf(V) × qmax and the plpmance pmax per stage and
  reports where the curve is the binding minimum.  Regenerate PLP cases.

- **SDDP backward / aperture LPs now keep the forward LP's
  volume-dependent coefficients** (`sddp_options.backward_update_lp`,
  default `false`).  Before the aperture clones were built, the phase LP
  was updated again and re-evaluated the turbine production factor,
  seepage segment and discharge limit at the cell's forward SOLUTION, so
  each cut came from an LP whose turbine efficiencies differed from the
  one the forward solved (a 2-year national case, phase 26: CANUTILLAR 1.88 -> 0, four
  more turbines changed).  The coefficients are now refreshed only by
  the next forward pass, as PLP's `Rendim` does; it also makes the
  forward basis a usable warm start for the first aperture (CPLEX: 7,383
  -> 3,243 iterations on that cell).  `backward_update_lp = true`
  restores the old behaviour.

  **ReservoirProductionFactor on a `waterway` / `flow` turbine was never
  applied**: the LP element read only the built-in turbine arc's flow
  columns, so a curve on a classic Turbine → Waterway coupling turbine
  found no flow column and the coefficient silently stayed at the
  turbine's `production_factor`.  The flow column now comes from the
  same source the conversion row was written with.

- **Low-memory (`compress`) runs: memory fixes.**  Resampled forward
  realizations were silently not applied under `low_memory = compress`
  with `aperture_resident_collections = false`: the visit found empty
  collections and kept the scene's own data while recording the draw;
  the step now rehydrates the collections as the aperture backward step
  does.  A compressed output plan freed nothing (`output_plan = capture`
  under `compress`): the entry arrays were "emptied" with an assignment
  that keeps the capacity, so the raw arrays stayed allocated next to
  their compressed copy; they are now released.  `output_plan = capture`
  no longer holds element wrappers of thousands of cells
  (`lp_matrix_options.output_plan_max_cells`, default 1024): a captured
  cell keeps the element types whose output reads the solution resident
  from build to write-out — on a large monthly SDDP case (4998 cells)
  that was ~53 MB per cell and the run was OOM-killed at 75.6 GB during
  the LP build; a run with more cells now writes out through `rebuild`
  (INFO line); `0` restores capture on every cell.  A `compress` cell
  holds no solver backend before its first visit (the empty backend used
  to be kept idle by every cell from the LP build until the first
  visit).  `compress` cells report their LP statistics before the first
  visit, so SDDP's automatic `scale_alpha` no longer depends on the
  memory mode.  Every SDDP pass shares a released cell's scale vectors
  at once (`sddp_options.share_cell_scales`, default `true`): the scale
  vectors are now interned right after each per-cell release of the
  forward (training, simulation, re-forward), async, backward and
  aperture passes, so the scale metadata stays at one copy per phase
  (the interning registry pins the first canonical copy; a growth from
  26 to 51 GB during forward iteration 1 on a large monthly case came
  from a binary without the shared scale vectors).  SDDP setup under
  `compress` no longer grows by one copy of the scale vectors per cell
  (a 4,998-cell run grew from 12.6 GiB to 70.6 GB before any
  iteration).  Note: `--memory-limit` / `--memory-quota` throttle only
  the dispatch of pool tasks; they never free memory already held.

- **Demand `emin_period` fixes.**  The row was an equality, not a floor:
  `Σ Δt·load (+ eshort) = emin` capped the served load at `emin`, so a
  demand with a valued load (`fcost > 0`) was curtailed down to its
  floor; it is now `>= emin` (flexible loads with `fcost: 0`, the
  managed-EV use, are unchanged).  The shortfall was overpriced by the
  stage hours: the `eshort` column cost was `ecost` times the stage
  length in hours (×24 on a day-long stage); it is now `ecost` [$/MWh]
  times probability and discount, as documented.  Cases with
  `emin_period` and `ecost` on stages longer than 1 h see a lower
  shortfall cost and may now prefer the shortfall when `ecost` is below
  the energy cost.

- **plp2gtopt `--rules-mode hard_first`: waterway minimum flows stay on
  the waterway.**  The hard-first rewrite made the soft
  `*_fmin_as_flow_right` FlowRight hard (`fmin = fmax`); a FlowRight is
  a consumptive extraction at the waterway's downstream junction, so the
  minimum flow was taken out of the river (CEN plp_5y: the La Mina
  minimum, 2.2-7.0 m3/s, removed from the Maule chain below B_M_Isla in
  every block).  `hard_first` now writes it back as the waterway's hard
  `fmin` (`Waterway/fmin_rules`, screened at the upstream junction) and
  drops the FlowRight, as PLP does.  `--rules-mode legacy` still writes
  the soft consumptive FlowRight.

- **Emissions tools.**  Inline emission sources got uid 0, written as
  `null`: a missing `uid` of an `EmissionSource` parsed as 0, so
  `expand_emission_sources()` kept 0 for the first source folded from
  `Generator.emissions[]`, and the output `planning.json` wrote it as
  `"uid": null`.  A missing uid is now `unknown_uid` (folded sources are
  numbered from 1) and a set uid, 0 included, is always written as a
  number.  `gtopt_marginal_units`: emission sources whose `generator` /
  `zone` / `emission` were names (valid gtopt input), the folded sources
  written with a null uid, and zones using the single `emission`
  shortcut were dropped (zero emission factor); all foreign keys now
  resolve by uid or name.

- **Long input tables.**  The row index is built in O(rows · log rows)
  whatever the row order (`input_options.long_index_build`): the
  per-element index of a long table was built by one sorted-vector insert
  per row, so a file not written in (scenario, stage, block) order per
  element was quadratic — the ose2gtopt inflow table of a large monthly
  case (34.3 M rows) cost ~20 TB of memmove and the first LP cell waited
  1577 s; `sorted` (default) buckets the rows by `uid` and sorts each
  bucket once, then releases the key columns of the cached table;
  `incremental` restores the legacy build.  Missing rows are reported:
  an element with fewer rows than the file has keys is now a warning
  naming the file and an example uid; `options.input_options.missing_rows
  = "error"` rejects it, `"zero"` keeps the silent read (an absent
  (uid, scenario, stage, block) row reads as 0, the long format's
  zero-drop convention, now documented).

- **Cut splice: the target present-value factor honours the target's
  stage `discount_factor` overrides.**  The automatic splice built the
  target factor from `annual_discount_rate` only; a plp2gtopt case keeps
  PLP's discount in the stage `discount_factor = 1/FactTasa` at rate 0,
  so its own boundary cuts were shifted by `1 / df(last stage)`: x1.31 on
  a 2-year national case (`source df 0.763 -> target df 1`), +0.6 G USD
  on UB and LB.  The target factor is now the one the target LP applies,
  so a same-case splice is the identity.  `FutureCost.cut_target_discount`
  / `integrity_options.hot_start_cut_target_discount` = `annual`
  restores the old factor (default `stage`); the Python `gtopt-cuts
  transform` mirror follows (`--target-discount`).

- **Per-pass solver options now take effect; the simulation bound
  matches the training bound.**  The `algorithm`,
  `crossover`, `presolve`, `threads`, `log_level`, `max_fallbacks`,
  `advanced_basis` and `force_barrier_crossover` of
  `sddp_options.forward_solver_options` / `backward_solver_options`,
  `monolithic_options.solver_options` and the cascade per-level blocks
  were silently dropped (only the optional tolerance fields were
  merged), from JSON and from `--set` alike.  A per-pass value now wins
  when it is not at its "unset" value; omitted fields keep the global
  value / pass defaults.  **Behaviour change:** a case carrying an old
  plp2gtopt block `{algorithm: dual, advanced_basis: true}` now runs
  that pass by dual simplex (measured slower on a 2-year national case);
  plp2gtopt no longer emits it — drop the block from existing cases to
  keep the previous behaviour.

  **SDDP simulation upper bound matches the training bound.**  With
  aperture cuts and `basis_cross_mode` `off` / `backward_to_forward` the
  training forward pass ran barrier without crossover (the barrier
  centre) while the simulation pass crosses over (a vertex); on a
  degenerate phase the cuts were tight only around the centre and the
  simulation upper bound overshot the converged bound (gtopt2sddp round
  trip: 875,234.83 vs 690,563.10 cost units, +26.7 %).  The forward pass
  now crosses over whenever a simulation pass follows; it stays interior
  on cascade intermediate levels (`skip_simulation_pass`) and under an
  explicit `forward_solver_options.crossover: none` (warned).

- **cuOpt on a host without an NVIDIA GPU says so, and an explicitly
  requested unavailable solver fails hard.**  The cuOpt plugin checks
  the CUDA driver when a backend is created and fails with `cuOpt: no
  NVIDIA GPU available on this host (...)` instead of `cuOptSolve failed
  with status 4`; solver validation drops it as `unavailable on this
  host` with no retry, like a missing license.  `GTOPT_SOLVER=<solver>`
  now fails (exit 2, with the reason) instead of silently falling back
  to another solver when that solver has no GPU or no license, the same
  as `--solver <solver>`; `GTOPT_SOLVER_FALLBACK_ON_REFUSED=1` restores
  the fall-back.  Auto-selection skips such solvers as before.

- **SDDP: a missing `cuts_file` is an error; no false state-reader
  warnings.**  A missing or unreadable FutureCost `cuts_file`
  SDDP warned and ran with α of the last phase pinned at 0; monolithic
  warned and ran without the cuts: every result changed with only a log
  warning.  The run now fails naming the file.
  `options.input_options.missing_cuts_file = "warn"` restores the legacy
  run.  An `sddp_options.aperture_directory` that does not exist warns:
  the apertures silently read `input_directory` instead.

  **State reader: no false "solved state was dropped" warnings** after
  non-optimal solves and after an elastic forward phase: the volume
  readers warned whenever the LP had been solved at all (an SDDP forward
  phase that went elastic and is re-entered after the backtrack has only
  an infeasible solve and no efin state yet, so the case `eini` is the
  correct initial estimate; the elastic path folds the clone's solver
  counters, including its optimal solve, into the phase LP).  The
  warning now fires only when an optimal own solve's state is missing;
  results are unchanged.

- **Input and converter diagnostics.**  Empty / `NA` / `NaN` cells are an
  unreadable file is the error, never its stale twin.  An empty CSV
  field (or `NaN`, which Arrow reads as null) and a Parquet null used to
  reach the schedule readers as 0 (or as the null slot's bytes): a blank
  spreadsheet cell became a zero demand, capacity or cost.  Now the load
  fails naming the file, column and data row; `options.input_options.null_cells
  = "zero"` restores the legacy read.  When `X.csv` (or `X.parquet`)
  existed but could not be read, a `.gz` / `.zst` twin or the other
  format's file was read in its place, and the final error named only
  the other format's files: now the first existing variant of the
  `input_format` format is the file and its read error is final; both
  formats present is a warning.  **Python readers cap the decompressed
  size of compressed input**: every Python reader of `.gz` / `.xz` /
  `.bz2` / `.zst` / `.lz4` input counts the decompressed bytes while it
  reads and raises `DecompressedSizeError` past
  `$GTOPT_MAX_INPUT_FILE_SIZE` (default 16 GiB; `0` = unlimited) — a
  small decompression bomb no longer exhausts memory.  Plain files are
  unchanged.

  **Converters report the data they used to fill silently.**  leap2gtopt:
  zero-filled years are counted as `years without data (taken as 0)`.
  cen2gtopt: a unit table without `pot_neta_efectiva` / `pot_max_bruta`
  (pmax = 0 for every unit) is now an error.  plexos2gtopt: CSVs next to
  a `*.xml.xz` are reported as ignored.  ts2gtopt: uncovered stage/block
  cells warn.  infotec2gtopt: a results directory without
  `Generator/generation_sol` / `Demand/load_sol` (all-zero dispatch) is
  now an error.  sddp2gtopt: a `deme` file without its `dbf` bus factors
  is now an error (all demand used to vanish).  plp2gtopt: an orphan
  boundary-cut file (only `plpplaem1.dat`, or only `…2.dat`) is an error.
  The sanity report lists unresolved input tables (a field naming an
  absent table silently skipped that field's checks).  run_gtopt: a
  missing input class directory is reported.  igtopt: an unresolved
  `@`-sheet column is an error (a wide `Demand@lmax` column whose
  element name matched nothing was silently dropped).  AEMO ISP: a
  missing trace is an error, not a zero series (demand, capacity and
  inflow became 0 after one WARNING); `--missing-traces zero` keeps the
  old zero-fill.  Spreadsheet-style CSV is no longer misread by the
  Python tools (a `;`-separated, decimal-comma or cp1252 CSV used to
  load as one text column or with silently shifted columns).

- **Robust output files: atomic writes, no temporaries left behind
  and `per_scene` hardening.**  A
  forced exit (third SIGTERM / second Ctrl-C) and the `signal_handling =
  os` pass-through used to leave staging files, atomic temporaries and
  the cascade hand-off directory on disk: a registry of temporaries now
  removes them on every exit path, and the next run removes what a
  SIGKILL left.  A result file cut short by a fast stop is now removed;
  `keep_partial_outputs: true` keeps it (refused in confidential mode),
  and `output_anonymous_staging: true` (always on in confidential mode)
  stages result files as anonymous `O_TMPFILE` inodes, so not even a
  SIGKILL leaves a trace.  In-memory writers (basis files, the MIP-start
  dump, the LP fingerprint, the LP scale sidecars, the low-memory name
  spill files, the AC-check JSONs) were written in place, so a full disk
  left a truncated file under the final name: they, `solution.csv` and
  every CSV summary table, `planning.json`, sealed texts and the output
  directory README now go through the atomic writer — staging name
  `.<name>.tmp`, renamed only when complete, so the previous version
  stays whole; each failure counts towards exit code 7.  SDDP cut files
  are written atomically (a full disk used to truncate the previous good
  `sddp_cuts.parquet`, and a failed final save only logged a warning);
  the final save is a critical file (fsync + directory fsync).  A failed
  LP-debug compression no longer deletes the source `.lp` (the source is
  removed only after the compressed file is complete).  The SDDP status
  file could be left empty when the iteration-boundary write and the
  monitor's periodic refresh overlapped (both used the fixed temporary
  `<path>.tmp`): every "write a temporary, then rename it" site (status
  file, cascade progress, cut audit, run manifest, output certificate,
  cascade hand-offs) uses one atomic-write helper; Python tools use
  `gtopt_shared.atomic_write`; a pre-commit check refuses new
  hand-rolled temporaries.

  **`per_scene` output robustness.**  A rerun in the other
  `output_partition` no longer mixes layouts: before it writes a stream,
  gtopt removes the files the other layout left in the same output
  directory for that stream (only those files, never whole directories);
  a directory still holding both layouts raises `MixedLayoutError`,
  which names the stream, instead of reading the rows twice.  The
  open-file budget counts every stream (it counted only the streams of
  the first cell; it now also counts the last phase's terminal and
  future-cost fields, skips cells with no solution, adds a 25 % + 8
  margin, and counts every original scene of a merged LP scene).  On
  Windows the budget uses the C runtime's descriptor table (fixed at
  8192 entries; the stdio stream limit is raised to it with
  `_setmaxstdio`); elsewhere gtopt raises its soft `RLIMIT_NOFILE`
  towards the hard limit, capped at 65536.  A result file cut short no
  longer looks complete: every result file is written under a hidden
  staging name and gets its final name only once it has closed with all
  its rows (a stream whose write fails leaves no file at all; the run
  manifest lists failed writes in `output_failures` and files kept
  partial in `output_partial_files`).  A failed open or write no longer
  loses data silently: a stream whose file could not be opened was
  reopened at its next phase, so the file silently lacked the earlier
  phases; the stream is now marked failed for the run (never reopened),
  every output write failure is recorded and logged at error level, and
  a run that would exit 0 or 4 exits **7** (output failure) instead.

- **gridrecon2gtopt `build` is reproducible.**  The feeder routes
  followed the per-process string hash (networkx node sets decided the
  Steiner tie-breaks between co-located transformers), so every run wrote
  a different case.

- **Element `active` accepts JSON booleans.**  `"active": false` used to
  be refused by the strict JSON parser (only `0` / `1` worked).  Every
  `active` field (scalar, per-stage array, file schedule) now takes
  `true` / `false` as `1` / `0`, also mixed in arrays (`[1, false,
  true]`); the re-emitted planning JSON writes integers.  A boolean word
  given as a string (`"active": "yes"`, `"off"`, `"true"`) is refused
  with a clear message instead of being read as a schedule file name.

- **`gtopt_check_output` reads compressed CSV shards** (`.csv.zst`,
  `.csv.gz`): they were detected but could not be read.  The
  generation-cost pairing of two CSV streams (`srmc x generation`), or
  of two single-file Parquet streams, no longer comes out as zero.  The
  confidential-mode output policy classifies `per_scene` CSV shards by
  their stream, not as an unknown file.
- **Option values out of range are rejected (exit code 2).**  The ranges
  the defaults schema declares (`include/gtopt/*_defaults.hpp`) applied
  only to `gtopt-defaults.conf` itself; a user value out of range ran and
  silently changed the results: `model_options.scale_objective = -1`
  flipped the objective sign (`ieee_4b_ori`: 250000 USD instead of 5000),
  `= 0` ended as a solver failure, `demand_fail_cost = -1` paid the solver
  to shed load (objective -250 USD), and `--threads -4`,
  `solver_options.threads = -3` and `sddp_options.max_iterations = -5` were
  accepted.  Every numeric option of the `model`, `sddp`, `sanity` and
  `cascade` groups (global and each cascade level override) is now checked
  against its schema range before any heavy work (costs, `$` unit, also
  capped at 1e12: `demand_fail_cost = 9.2e18` hung a small SDDP case;
  `sddp_options.alpha_min` in `[-1e15, 1e15]`: at 1e20, the solver's
  infinity, it made every phase LP infeasible and ended in a stale-ColIndex
  exception, exit 3), plus the solver options
  (`threads >= 0`, `0` = automatic; `max_fallbacks >= 0`; tolerances
  `> 0`; `mip_gap`, `mip_gap_abs`, `time_limit >= 0`;
  `mip_heuristic_effort` in `[0, 1]`).  The message names the option, the
  value, the allowed range and the input that set it (planning JSON,
  config file, `--set` or a command-line flag).  A `threads` value above
  the machine's logical CPU count is clamped to it with a warning for
  every solver backend, as HiGHS already did (#1079).
- **A bad `--set` or an unknown enum name exits 2, not 1 or 3.**  Every
  `--set` failure exited 1, the code of a non-optimal solve, with
  "unknown option or invalid value"; it now exits 2 and tells an unknown
  key (with the nearest known keys: `did you mean
  'model_options.demand_fail_cost'?`) from an invalid value (with the
  reason).  An unknown name of an enum option (`output_compression`,
  `output_format`, `input_format`, `method`, `cut_sharing_mode`, ...) in
  the planning JSON or a `--set` ended as "Unexpected critical error",
  exit 3; it is now an input error, exit 2, listing the valid names.
  `model_options.regulation_ponds` (exit 3 at LP build) and the AC-OPF
  strings `ac_opf_mode`, `ac_opf_solver`, `ac_opf_blocks`,
  `ac_opf_warm_start` (exit 1 after the solve) are checked with the other
  option names at validation.
- **More option validation errors exit 2 instead of 3.**  An unknown
  `model_options.naming_dialect`, `--log-async-policy` or `--merge-rule`,
  a bad `integrity_options.security_checks`, `--log-flush-interval` not a
  finite number `>= 0`, `encrypt_outputs` without confidential mode,
  `keep_partial_outputs` in confidential mode and a case above a
  configured `resource_limits.*` limit were reported as internal errors
  (exit 3); their messages now start with "Invalid", the marker
  `classify_error_exit_code` maps to exit 2.
- **Webservice: compressed and unparsable case files no longer bypass the
  path check (security).**  `checkCaseDir` parsed only files ending in
  `.json` and skipped the ones `JSON.parse` rejected, but gtopt also reads
  `*.json.gz` / `*.json.zst` and `#` comments: such a file could point
  case paths outside the job directory.  Every file gtopt would read as
  JSON is now decompressed and checked, and a file the check cannot parse
  or inspect (`*.json.gtseal`) is refused.  Jobs also run with
  `--sandbox-root <job dir>`, so gtopt itself refuses any file outside
  the job.

- **Python option metadata knows the dominated-cut filter options.**  The
  bundled `json_contracts.json` and `gtopt-defaults.conf` of `gtopt_shared`
  now carry `sddp_options.cut_filter_{mode,interval,keep_recent_iters,
  min_cell_cuts,tol}` and `[sddp] max-iterations-level0`,
  plus `sddp_options.aperture_order_check`; the
  igtopt options sheet has a row for each of these options and
  `aperture_order_check` joins `SDDP_OPTION_KEYS` (igtopt no longer drops
  it), so igtopt / run_gtopt accept and document them.
  `max-iterations-level0` is a defaults-file-only entry (the cascade
  level-0 default of `max_iterations`), not a JSON field.

## [1.3.0] - 2026-12-03

GTOpt 1.3.0 reaches below the transmission grid and around it:
distribution feeders with an AC check of the dispatch, dynamic line
ratings driven by weather, typical-week time sampling, and a set of
tools that turn an expansion plan into the cash flows an investor or a
regulator looks at.  Runs can now be audited end to end: signed
policies, run manifests, signed cut files and checked solver plugins.
Some defaults changed (Kirchhoff formulation, loss segments), so results
of existing cases can move: read *Changes that affect your results*
before comparing with 1.2.0.

An overview of the new capabilities with links to their documentation is
in [docs/whats-new.md](docs/whats-new.md).

### Highlights

- **A real system from public data.** `cases/aysen_sea` rebuilds the
  Aysén medium-size system (Chile), from the transmission backbone down
  to every distribution feeder, using public transformer, plant and
  generation data, and runs it with the mixed DC / LinDistFlow model.
  `gridrecon2gtopt` is the reconstruction tool.
- **Distribution networks.** A LinDistFlow model of radial and meshed
  feeders, OpenDSS import and export, rooftop PV, electric vehicles,
  home batteries and other distributed resources, for distribution
  tariff and expansion studies.
- **AC validation of the DC dispatch.** A Newton AC power flow (or an
  AC OPF) checks the solved dispatch block by block and reports
  voltages, reactive power and overloads.
- **Dynamic line ratings.** Line limits can follow wind, temperature and
  solar heating along critical spans, from weather histories or a
  typical meteorological year (`dlr2gtopt`, `gtopt_weather`).
- **Typical weeks and days.** Point-sampled stages with Chebyshev
  nodes and Clenshaw–Curtis weights represent a year with a few sampled
  weeks, keeping ramps, commitment and daily storage cycles consistent.
- **Unit commitment closer to operation.** Power-based commitment with
  start-up and shut-down trajectories, daily (non-uniform) commitment
  grids, and maintenance and wear costs of starts and cycling.
- **Investment economics.** Per-project cost of capital, economic life
  and fixed O&M; cost-recovery and private-investor reports for the
  selected projects; a risk-averse (mean-CVaR) planner.
- **LNG terminals as decisions.** Optional spot cargoes, enforced
  regasification limits and gas-backed reserves of LNG-fed units.
- **Auditable runs.** Opt-in run manifests, signed run policies, signed
  Benders cut files, solver plugin integrity checks, a path sandbox,
  signed releases and an SBOM.
- **Reserve markets.** A day-ahead reserve auction on top of the
  reserve zones: an offer book with caps per technology, bidder
  priority by a hard cut or a cap penalty, and a pay-as-bid settlement.
- **Line losses tuned against the AC-OPF.** A centered PWL of the
  quadratic loss (`line_losses_pwl`) and tangent placement options,
  with accuracy measured on IEEE 118 / 300.
- **Faster open-source solving.** HiGHS SDDP runs are several times
  faster, HiGHS 1.16 solves MIPs in parallel, and SDDP uses less memory.
- **More tools around the model.** Export to PLP, PSR SDDP and PLEXOS,
  import of their solutions for comparison, a run-to-run comparison
  tool, a daily short/medium-term case builder, a sub-hourly
  re-dispatch prototype and an MCP server for AI assistants.
- **Checked number -> integer conversions of untrusted input.**
  One helper, `checked_integral<T>` (`utils.hpp`), rejects NaN, ±inf,
  fractional and out-of-range values instead of the undefined
  `static_cast`: install manifest / case credential / cut manifest JSON
  numbers, bound-check table cells, ReserveMarket `day`, MATPOWER bus
  numbers / NCOST / baseMVA (also a malformed `mpc.baseMVA` line and a
  negative NCOST, which threw out of `parse_matpower`).  64-bit integer
  columns of input schedule / aperture tables are narrowed to int32 once
  at read time, range-checked (a 4294967297 `active` cell no longer
  becomes 1).
- **Security hardening from the C++ review.**  The path sandbox is
  shared-owned (no use-after-free on replace) and its streams open the
  checked fd; user path parts (credential `inputs[].path` / `reference`,
  `<Class>@<field>`, cascade level names) refuse absolute and `..`;
  defaults file hashed and parsed from one read; owner-only files born
  0600; sparse LU plugins get the plugin integrity checks; minisign checks
  every libsodium rc, refuses multi-line trusted comments and wipes key
  copies; atomic attestation writes check flush/close; CPLEX `CPX_PARAM_*`
  aliases on the strict deny list; the output certificate escapes
  `solver_status.json` and no longer throws while walking the output.

- **spdlog 1.17.0.**  The CPM pin moves from 1.15.x to v1.17.0
  (commit 79524ddd08a4), past CVE-2025-6140 (scoped_padder resource
  consumption, fixed in 1.15.2).  gtopt still builds spdlog with
  `SPDLOG_USE_STD_FORMAT`, so the bundled {fmt} 12 of 1.16/1.17 is not
  used.  The shared library SONAME becomes `libspdlog.so.1.17`; the
  release / CI packaging steps ship that name.
- **Sparse LU: malformed CSC patterns return `invalid`, never abort.**
  `sparse_lu::analyze` validated `col_ptr` monotonicity column by column
  while already reading `row_idx`, so a `col_ptr[j] > nnz` before the
  last column (e.g. `{0, 2, 1}` with one entry) read past `row_idx`
  (SIGABRT under `_GLIBCXX_ASSERTIONS`).  The check is now a full
  O(n + nnz) pass over `col_ptr` before any row is read;
  `PatternBuilder::finish` returns an invalid pattern (all slots -1)
  for a negative n or an out-of-range entry instead of writing out of
  bounds.  Tests: one subcase per malformed kind and 1500 seeded random
  CSC mutations checked against an independent reference
  (`-tc='sparse LU builtin*'`).

- **PAMPL and user-constraint expressions are parsed as untrusted
  input** (`options.sanity_options.pampl_limits`, defaults ON;
  [docs](docs/user-constraints.md#limits-and-validation)).  Explicit
  limits on file size, statements, expression tokens, nesting depth,
  identifier / string length, set and range expansion and value
  magnitude (1e15); NaN / Inf, reserved names, constant-only and
  inverted-range constraints and invalid UTF-8 are rejected; every PAMPL
  error carries `file:line:column`.  Fixed on the way:
  - `if stage in {0..2147483647}` looped 2^31 times (signed overflow,
    8 GiB) — now bounded by `max_expansion_size`;
  - a `;` inside a comment ended the statement, so commented-out text
    after it became a live constraint (silently wrong LP);
  - input after a complete constraint (`x = 1 = 2`, `x <= 5 y`) was
    dropped silently;
  - `rhs [40 -10 60]` read as `[30, 60]` (commas are now required);
  - a negative `penalty` silently made the constraint hard; `1/0` and
    overflowing products produced Inf / NaN coefficients;
  - a param redefined in the same file was read with its first value by
    later params and with its last value by the LP; duplicate
    constraint names and `constraint c: ;` were accepted;
  - stage sets and indexed params were quadratic in their size;
  - a UTF-8 byte-order mark started a bogus constraint; control
    characters in names reached LP names, logs and error messages.
  `enable = false` restores the unbounded behaviour except for the
  crash / poisoned-LP guards.  `gtopt_check_pampl` enforces the same
  limits (check `limits`) and no longer crashes on non-UTF-8 files.

### Changes that affect your results

- **AC-OPF iteration limits split.** `ac_opf_max_iterations` now
  limits only the SLP route; the NLP route has its own
  `ac_opf_nlp_max_iterations`.
- **AC failures are reported, not hidden.** An AC power flow whose
  mismatch turns NaN is never reported as converged (Newton and radial
  sweep), a zero slack-participation sum is refused instead of dividing
  by zero, and an SLP step with a NaN merit is a solver error.  These
  blocks used to be reported as converged with invalid voltages.

- **Kirchhoff formulation.** `kirchhoff_mode` defaults to `node_angle`
  (was `cycle_basis`).  Both describe the same DC network; the KVL
  duals are now per line, and `cycle_basis` stays selectable.
- **Four loss segments by default.** `loss_segments` defaults to 4 (was
  1), and lossy lines get a small abs-flow cost (`loss_flow_abs_cost`,
  0.001 $/MWh).  Losses and prices of lossy cases change slightly.
- **Tighter loss cap.** A line's loss can no longer exceed what the
  loss model gives at its maximum flow (only lines with `loss_envelope`
  above `tmax` change), and `use_line_losses = false` now always means
  no losses.
- **`scale_objective` is 1000 for every method** (SDDP and cascade
  used 1 for a while); objectives are unchanged, solver tolerances act
  on a different scale.
- **Negative LMPs are kept** by `gtopt_marginal_units`;
  `--clamp-negative-lmp` restores the 1.2.0 floor at 0.
- **Solver plugins that fail the integrity check are refused** by
  default; `--plugin-check=warning` loads them with a warning.
- **SDDP releases solver backends** between solves by default
  (`sddp_options.release_backends = true`); bounds are unchanged, memory
  is lower.
- **Converter renames.** `rts_gmlc_to_gtopt` is now `rtsgmlc2gtopt` and
  `nrel118_to_gtopt` is `nrel2gtopt`.
- **plp2gtopt writes the centered loss PWL with K = 8.** Generated
  cases use `line_losses_pwl = centered` with 8 pieces over the signed
  range (4 per direction) on every lossy line, `Num.Tramos = 1` lines
  included (before: midpoint tangents, K = 2 × tramos, and K = 4 on
  `Num.Tramos = 1` lines).  Losses and prices
  of regenerated PLP cases move slightly;
  `--line-losses-pwl tangent --loss-tangents double
  --single-tramo-segments 4` writes the previous LP.
- **Stricter PAMPL and user-constraint parsing.** Inputs that used to
  parse into a silently wrong LP are now errors with `file:line:column`:
  params, sets and vars named after a keyword or element type, `[...]`
  lists without commas (`rhs [40 -10 60]`), constraints without any
  variable term (`0 >= 1`) and inverted ranges, input after a complete
  constraint, duplicate names, negative penalties and invalid UTF-8.
  `sanity_options.pampl_limits` relaxes the checks
  (`reject_reserved_names`, `reject_trivial_constraints`,
  `require_utf8`, or `enable = false`); the guards against crashes and
  NaN / Inf coefficients always stay on.
- **SDDP stationary stop follows the best UB.**
  `sddp_options.stationary_bound` defaults to `ub_best`: the stop fires
  when the best upper bound has not improved over the window, so noisy
  runs stop sooner; `ub` restores the previous rule.
- **Expansion lines without `capacity` get a finite bound.**
  `expansion_capacity_bound_mode = by_voltage` (default) bounds an
  expansion line with no `capacity` and no finite expansion limit by
  3·SIL at its voltage (else 5000 MW), with a warning per line;
  `off` keeps the earlier behaviour.
- **Building from source** requires Arrow/Parquet 26.0.1 (the audited
  pin, moved from 24); configure fails on another major unless
  `-DGTOPT_ALLOW_UNPINNED_ARROW=ON`.  Python tools need
  `pyarrow>=26,<27`.
- **Sparse LU backends are opt-in at build time**
  ([BUILDING.md](BUILDING.md), [docs](docs/planning-options.md)).  The
  builtin LU (always compiled in, the `ac_check_linear_solver = auto`
  choice) matched or beat KLU, SuperLU and Eigen in the bake-off, so the
  external backends are no longer built by default:
  `GTOPT_SPARSE_LU_KLU`, `GTOPT_SPARSE_LU_SUPERLU` and
  `GTOPT_SPARSE_LU_EIGEN` now default to `OFF`.  Pass
  `-DGTOPT_SPARSE_LU_KLU=ON` (etc.) to build one; an option set `ON`
  whose library is not found is now a configure error naming the
  package to install (it used to skip the backend silently).  A build
  dir configured before this change keeps `ON` in its CMake cache.  At
  run time `ac_check_linear_solver = klu | superlu | eigen` on a build
  without it stays an input error, whose message (and
  `gtopt --list-linear-solvers`) now names the CMake option;
  `ldf_ac_check` reports the same reason.  `setup_sandbox.sh
  --with-sparse-lu --configure` passes the three options;
  the nightly full run keeps building every backend whose library the
  host has.

- **Builtin sparse LU pivot test is relative by default**
  (`sparse_lu::Options::pivot_mode`, `ac_check_lu_pivot_mode`, default
  `relative`; [docs](docs/planning-options.md)).  A pivot fails when
  `|d_k| <= pivot_tolerance * s_k`, `s_k` = max of row k of A and of the
  reduced U row, so row scaling no longer gives a false `tiny_pivot`
  and a tiny pivot under large entries no longer passes silently.  A
  cheap growth check (`Options::growth_limit`, `ac_check_lu_growth_limit`,
  default `1e8`, `0` = off) flags `max|U| > limit * max|A|` as
  `tiny_pivot`; both fall back to the dense LU in the AC power flow.
  NaN / Inf pivots now fail as `tiny_pivot` in every mode, and
  `analyze` returns `invalid` for a negative / NaN `pivot_tolerance` or
  a `growth_limit` that is not 0 or a finite value >= 1.  The old
  behaviour: `ac_check_lu_pivot_mode = absolute`,
  `ac_check_lu_growth_limit = 0`.  No change expected on the IEEE / ACTIVSg
  AC goldens (no dense fallback there).

- **`gtopt_check_lp`: solver timeout 2 h, reported explicitly; presolve
  on; parallel barrier** ([docs](docs/scripts-guide.md#solver-timeout)).
  The per-solver `--timeout` default goes from 5 s to 7200 s (config,
  CLI, function defaults, `--init-config`), with no hidden smaller cap
  (highspy was limited to 30 s).  Values above 7 days are clamped with a
  warning (`--timeout 315360000` crashed with `OverflowError`), values
  below 1 are rejected.  A solver that hits it prints "<solver> stopped
  by timeout after N s (--timeout); no conflict/IIS obtained", a final
  "Solver timeout" summary closes the console output and the report, and
  the exit code is 3 (0 with `--quiet`).  highspy now gets `time_limit`
  and is cancelled on timeout.  NEOS keeps its own request timeout.
  Presolve stays on by default (CPLEX, NEOS, HiGHS); `--no-presolve`
  restores the old presolve-off commands.  The CPLEX script sets
  `set threads N` (`--threads`, default 0 = all cores) and, for a MIP,
  `set mip strategy startalgorithm 4` next to `set lpmethod 4`; an
  explicit `--algo` overrides.

### Added

- **Aysén case and `gridrecon2gtopt`.** `cases/aysen_sea` with three
  network variants (mixed DC transmission + LinDistFlow feeders, all
  LinDistFlow, DC with feeder equivalents), sources, assumptions and a
  validation table against published figures in its README.  The
  `gridrecon2gtopt` package builds such cases from geolocated
  distribution transformers, plant lists and road geometry.
- **Typed indices for the sparse LU.** `Idx<Tag>`, `MaybeIdx<Tag>` and a
  domain-checked `IndexVector`: row, column and slot indices of
  different domains no longer convert into each other.

- **Preventive N-1 security (MVP).**  `model_options.contingency_mode`
  = `report` / `preventive` (default `off`: the LP is unchanged) checks
  the post-contingency DC flows of the `contingency_array` (new system
  element: one branch = N-1, several = N-k) and, with
  `contingency_auto = lines`, of every AC branch, through PTDF / LODF
  factors on the builtin sparse LU.  `preventive` adds the violated
  rows (C81) lazily, a few per block and round, and re-solves with dual
  simplex until no violation remains.  Post-contingency limits
  `Line.ste_rating_*` / `lte_rating_*` with an ste → lte → normal
  fallback (`contingency_rating`, default `ste`); hard rows, soft with
  `contingency_penalty`; islanding outages skipped with a warning.
  Outputs `contingency_{rounds,summary,flows}_*.csv` (post-contingency
  flows, rating used, row duals in $/MWh).  plexos2gtopt
  `--contingency-mode` / `--plexos-sd-limits {keep,replace}` (default
  `replace` with N-1 on: the SD_* security rows are dropped) /
  `--contingency-file`.  Monolithic LP only; SDDP / cascade, MIP, generator
  contingencies and corrective mode are rejected with a clear error.
  See formulation §5.6 quater and input data §3.37.

- **Sealed offer books and confidential market mode.**  The
  `ReserveMarket` offer book and the operator margin δ can be given as
  sealed `*.gtseal` files (`gtopt-seal`: encrypted to the operator key,
  optionally signed by the bidder, decrypted in memory only).  Loading
  one switches the run into confidential market mode: offer prices,
  non-awarded offers, the clearing price, payments and every
  price-revealing dual go to sealed outputs only (`solution.csv`
  `obj_value` is left empty, the full row sealed); awards,
  requirements and the energy LMPs stay public; LP / MPS export, solver
  logs, debug logging, SDDP / cascade, core dumps and temp files are
  refused, and objective values in logs are redacted.  Plaintext books
  run unchanged.  `gtopt-rm-mapping` checks the plaintext unit-to-bidder
  mapping.  See [encrypted inputs](docs/security/encrypted-inputs.md)
  and [reserve market](docs/reserve-market.md#7-encrypted-sealed-offer-book).

- **Parallel output checks.**  `gtopt_check_output --workers N` runs the
  independent checks on a thread pool and the (scene, phase) partitions
  of the negative-dual attribution, loss eps exposure and battery
  simultaneity on a process pool (threads when a decrypt key is loaded,
  so the key never leaves the process); stdout, the
  summary JSON and the exit code are identical to `--workers 1`, the
  serial path.  `gtopt_check_lp` accepts several LP files and checks
  them `--workers` at a time.  `run_gtopt --check-workers N` runs the
  independent pre- and post-flight checks concurrently and passes N to
  check_output.  Default `auto`: `$GTOPT_CHECK_WORKERS`, else the cores
  given to gtopt (`--threads`, `--cpu-quota`), else every core gtopt
  detects (physical cores in the CPU affinity mask).

- **`tangent_signed_flow` PWL shapes: `line_losses_pwl` and tangent
  placement.**  `loss_segments = K` keeps its meaning (pieces over the
  whole signed range; K = 8 is 4 per direction).  Both options are per
  line or in `model_options`; the defaults build the previous LP
  unchanged.
  - `line_losses_pwl`: `tangent` (default; outer approximation,
    underestimates `c·f²` by at most `c·(F/K)²`), `secant` (inner
    approximation: m = ⌈K/2⌉ secants per direction on the |f| proxy,
    `ℓ ≥ c·(x_{j−1}+x_j)·v − c·x_{j−1}·x_j` with `x_j = j·F/m`; exact at
    0, at the nodes and at the rating, over by at most `c·F²/(4m²)`, K/2
    fewer rows than the tangents) or `centered` (the secant rows lowered
    by `c·w²/8`, `w = F/m`, with the `ℓ ≥ 0` floor kept: the error
    equi-oscillates at `±c·F²/(8m²)`, half that of `secant` or the
    midpoint tangents, with the rows of `secant`).  All shapes are
    stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen
    PWL.  The option was first called `line_losses_lower_bound`; that
    key stays accepted in JSON and `--set` as a deprecated alias (one
    warning; both spellings on one object is an error).  The defaults
    file key is `[model] line-losses-pwl`.
  - `line_losses_tangent_points` (only with `tangent`): `midpoint`
    (default, `F·(2k−K−1)/K`), `rating` (`±j·F/m`: exact at 0, where
    `ℓ ≥ 0` is the free tangent, and at the rating) or `minimax`
    (`±j·F/(m+½)`: equi-oscillating error `c·F²/(2m+1)²`, K = 8: 1/81
    of `c·F²` against 1/64).
  - Accuracy against the AC-OPF on IEEE 118 / 300 (MATPOWER data):
    [tangent_signed_flow PWL shapes](docs/methods/line-loss-tsf-lower-bound.md).
    The secants book the AC loss level; `centered` books `c·f²` itself.
    New e2e case `cases/ieee9b_tsf_lower_bound` (one directory per
    shape) and the integration test `line_loss_accuracy_case{118,300}`.

- **Reserve market (`ReserveMarket`).**  A day-ahead reserve auction on
  top of `ReserveZone` / `ReserveProvision`.  The offer book (services,
  offer blocks, participants and business groups, configurations,
  capacities, caps θ per technology, price-only offers, optional pivotal
  flags) is a normal input with table support, with a `generic` and a
  `cen` rule profile (the latter follows the published Chilean
  ancillary-services rules).  The RSI3 / θ / δ cap filter is computed
  per (day, service, offer block) and audits every offer
  (`sscc_offer_audit.csv`, `sscc_public_summary.csv`).  Bidders get
  priority through `reserve_market_options.clearing_rule`:
  `hard_priority` (default, a hard cut with one binary per service and
  hour; non-bidders cost ε) or `cap_penalty` (no cut; non-bidders cost
  their cap θ).  One reserve variable per unit and direction counts in
  every zone that contains it.  The stage-2 pay-as-bid settlement (on by
  default, monolithic only) keeps energy, commitment and state of charge
  and reports awards, payments, clearing prices and bidder MW; bidding
  batteries compete through their SoC.  See
  [Reserve Market](docs/reserve-market.md) and formulation §5.9 bis.
  e2e cases `cases/rm_4b_{hard,cap}{,_nosettle}` and a synthetic IEEE 118
  market-day integration test.

- **Single-flow battery formulation** (`model_options.battery_flow_mode =
  "single"`, per battery `Battery.flow_mode`; default `split`, unchanged).
  One signed flow column per battery block in the bus balance (no
  synthetic Generator / Demand / Converter) and two SoC rows
  `e_{t+1} ≤ a·e_t − Δ·p/η_d`, `e_{t+1} ≤ a·e_t − Δ·η_c·p`; exact at
  non-negative prices (Al Taha & Bitar, arXiv 2403.14010).  Post-solve
  spill check `battery_spill_check = warn | error | off`
  (`battery_spill_tol`, default 1e-6 of the energy capacity): log with the
  worst block and its bus LMP, `Battery/spill_sol`; spills at a zero bus
  price are degenerate and only logged.  Features one signed column
  cannot represent are rejected by `validate_planning`.  Cases
  `cases/bat_single_flow`, `cases/bat_4b_24/single`.

- **AC optimal power flow.**  `model_options.ac_opf_mode = validate |
  redispatch | cost` solves a polar AC-OPF per selected block of the
  solved plan (generator P/Q, bus |V|, MVA at both ends, angle-difference
  limits; shunts, taps and shifts fixed) and writes the point, the P/Q
  nodal prices, the multipliers, the binding constraints and the DC vs AC
  cost gap to `<output>/AcOpf/`.  Two routes (`ac_opf_solver`): `slp`, a
  trust-region sequential LP on the LP plugins with basis reuse, and
  `ipopt`, a new NLP plugin kind (`libgtopt_nlp_ipopt.so`, listed by
  `--solvers`, optional, falls back to `slp`).  A one-header API
  (`include/gtopt/ac_opf.hpp`) serves the AC check, and
  `include/gtopt/matpower_case.hpp` reads MATPOWER / PGLib cases;
  `acopf::dc_opf_start` starts it from the DC-OPF.  The AC check can use
  it as its block solver (`ac_check_validator = opf`).  Off by default.
  See [docs/methods/ac-opf.md](docs/methods/ac-opf.md) (PGLib-OPF
  results in §7).

- **Reactive and fault-level (system strength) reserve.**  A
  `ReserveZone` can require reactive injection / absorption reserve
  (`reactive_req`, `reactive_absorb_req`, `reactive_cost`,
  `reactive_kind = static|dynamic`) and a minimum fault level
  (`fault_level_req`, `scr_min` × the capacity of `ibr_generators`,
  `fault_level_base`), served by its `ReserveProvision`s, which can now
  reference a `generator` (synchronous condenser = `pmax: 0` generator),
  a `battery` (grid-forming) or a `capacitor` bank (`reactive_max`,
  `reactive_factor`, `fault_level_max`, `fault_level_factor`, `xdpp`).
  `model_options.ac_check_calibrate = voltage|strength|both` sizes the
  requirements from the AC check (virtual SVC at the zone's pilot / worst
  bus, Q–V sensitivity factors, Z-bus fault-level coefficients) and
  re-solves; requirements only rise, so the loop is monotone.
  `ac_check_calibrate_zones = reserve|system|explicit` picks the zones
  (default: the case's reserve zones, else one system-wide zone);
  `ac_check_calibrate_slack_q` also counts a slack unit beyond its qmax
  as a deficit.  The AC check no longer gives unbuilt candidates Q (a
  unit's Q range scales with its built capacity).  Validated on Garver
  (Rahmani & Rashidinejad 2009; Zhang et al. 2012) and against
  pandapower IEC 60909 fault levels.  All opt-in: without the new
  fields the LP is unchanged.  See
  [docs/methods/reactive-strength-reserve.md](docs/methods/reactive-strength-reserve.md).

- **`model_options.candidate_line_kvl_indicator` = `fraction` |
  `binary`** (with `candidate_line_kvl_disjunctive = true`).  Continuous
  candidate modules use `u = capainst / C_max` (`fraction`, default: a
  pure LP, but a partly built line relaxes its voltage law — warned once
  per case, naming the continuous candidates that lie in a loop); with
  `binary` they get the `kvlbuild` binary (`capainst ≤ C_max·u`) like
  `integer_expmod` lines.  Unknown names are rejected.

- **`model_options.expansion_capacity_bound_mode` = `by_voltage` |
  `fixed` | `off`, `model_options.default_expansion_capacity_bound`
  (5000 MW).**  An expansion line with `capacity` unset and no finite
  expansion limit (`expmod` / `capmax` ≥ 1e20) gets a finite bound where
  the formulation needs one: the `C_max` of the disjunctive candidate KVL
  and the flow range `F` of its loss model.  `by_voltage` (default) uses
  3·SIL at the line kV (St. Clair short-line loadability, Kundur
  Table 6.1; `Line.voltage`, else the lower bus kV), else the 5000 MW
  fallback; the bound becomes the line's `capainst` upper bound and is
  warned once per line.  `off` keeps the earlier behaviour.

- **Case credentials and run certificates.**  Converters write
- **Expandable element with `capacity` unset was infeasible.**  An unset
  `capacity` (meaning "unbounded" on a fixed element) put the `capainst`
  lower bound at +inf on a line / generator / battery with
  `expcap`/`expmod`, making the LP infeasible.  On an element marked for
  expansion (`expcap`·`expmod` > 0 in some stage) it now means no fixed
  capacity: the element has only what it builds (bounded by
  `expcap`·`expmod` / `capmax`), and nothing before its first expansion
  stage — the same LP as `capacity: 0`.  Elements not marked for
  expansion keep "unset = unbounded".

- **`sddp_options.release_backends` now defaults to `true`.** Under
  `low_memory_mode: off`, SDDP / cascade release each cell's solver
  backend after its solve and rebuild it from the uncompressed snapshot
  plus the saved basis (as `compress` with `memory_codec:
  uncompressed`). On a large hydrothermal SDDP case the memory peak
  drops about sixfold; wall time is unchanged within noise. The bounds match
  `compress` exactly and move ~0.025 %
  against live backends (degenerate ties). `--set
  sddp_options.release_backends=false` restores the previous behaviour
  (every LP live). Monolithic runs are unaffected.
- `run_gtopt` no longer forces `snappy` output compression: the case's
  `output_compression` (or gtopt's default, `zstd`) is used unless `-C`
  is given.  `-l` for `--log-level` is deprecated (in gtopt `-l` means
  `--lp-file`).
- `gtopt --help`: `--sddp-num-apertures` now describes the actual
  behaviour (unset = every aperture of the phase, `0` = none,
  `N` = the first `N`).
- **One rule for the output directory.** A directory given on the
  command line is relative to the current directory, whether it comes
  from `-d` or `--set output_directory=` (before, `--set` was anchored at
  the case JSON's directory, so `--set output_directory=.` wrote into the
  case directory while `-d .` used the CWD).  `--set input_directory=`
  follows the same rule.  A JSON `options.output_directory` stays
  relative to the JSON file, and the case-directory form `gtopt case/` now
  honours it instead of forcing `case/results` (`results` remains its
  default when the JSON sets none).  `run_gtopt` and `gtopt_check_cases`
  follow the same rule; `gtopt_check_cases` passes
  `--set output_directory=` instead of the deprecated `-d`.

- **New option `loss_flow_abs_cost` (default 0.001 $/MWh).** In
  `tangent_signed_flow` the abs-flow proxy columns (Σv ≥ |f|) carry a
  small cost that makes Σv = |f| at the optimum and keeps the secant
  chord on the losses anchored.  It was an internal constant of
  1e-6 $/MWh, which became 1e-9 in the LP after `scale_objective =
  1000`: below the solvers' tolerances, so it could fail to pin, and it
  stretched the objective range (9 decades on `line_loss_envelope`).
  It is now a user option in real $/MWh, in `model_options` and per
  line, default 0.001 (1e-6 in the LP).  It applies only when
  `loss_cost_eps > 0`, as before.  Effect on results: the price
  difference across a lossy line moves by at most about 0.001 $/MWh
  in the flow direction, and the objective rises by about
  0.001 · Σ|f| on those lines.  `loss_flow_abs_cost: 1e-6` reproduces
  the old LP exactly; `0` disables the pin.
- **Solver plugins that fail the integrity check are now refused by
  default.** The default of `--plugin-check` is `error` (it was
  `warning`): a plugin from another build tree, a stale install, a
  plugin without its `.so.build-id` manifest, or a solver library
  shadowed through `LD_LIBRARY_PATH` is not loaded.  The default is
  set at build time with the new CMake option
  `GTOPT_PLUGIN_CHECK_DEFAULT` (`error` or `warning`, checked at
  configure time); `$GTOPT_PLUGIN_CHECK` overrides it and
  `--plugin-check` overrides both.  `gtopt --help`, `gtopt --version`
  and `gtopt --solvers` show the effective mode and where it comes
  from.  Plugins built and installed with the same gtopt load as
  before.  To load a mismatched plugin anyway, pass
  `--plugin-check=warning` or set `GTOPT_PLUGIN_CHECK=warning`.  The CI
  artifact now ships each plugin's `.so.build-id` manifest.
- **Lower SDDP memory.** On a large hydrothermal SDDP case peak RSS
  drops by about a tenth under `low_memory_mode: off` and by almost half
  under `compress`, with identical bounds. Each low-memory backend is released
  right after
  alpha registration; the copy-out scratch of the CPLEX, Gurobi and
  MindOpt plugins is freed after each forward solve; compressed buffers
  are exact-size; with LP names off no label metadata is kept at all
  (with names on it is shared with the snapshot instead of copied);
  and SDDP / cascade under `off` drop the disposable element
  collections, rebuilding them for `write_out`. LP files and names are
  unchanged when names or LP-file output are on. Every reduction has an
  option that restores the previous behaviour:
  `lp_matrix_options.label_meta_without_names` (default `false`),
  `lp_matrix_options.share_label_meta` (default `true`),
  `lp_matrix_options.drop_element_collections` (default `true`),
  `sddp_options.release_after_alpha` (default `true`) and
  `sddp_options.free_solver_scratch` (default `true`).
- New option `sddp_options.release_backends` (default `false`, now
  `true`, see above): under
  `low_memory_mode: off`, release each solver backend after its solve and
  rebuild it from an uncompressed snapshot, warm-starting from the saved
  basis, as `compress` does. `false` keeps every LP live.
- `plp2gtopt` no longer writes `low_memory_mode: off`, so gtopt's
  `compress` default applies unless the PLP source sets a mode.

- **Tighter cap on line losses.** A line's loss can no longer exceed
  what the loss model gives at the line's maximum flow. Before, the cap
  could be up to `(loss_envelope / tmax)²` times larger when
  `loss_envelope` was above `tmax`. The extra room only served fictitious
  losses under negative prices. Results change only for lines with
  `loss_envelope` above `tmax`.

- The run log's `solver=highs/<version>` and `solver=clp/<version>` now
  give the version of the solver library loaded at run time, not the
  version of the headers the plugin was compiled with.
- HiGHS: without an explicit `threads`, a MIP now uses every physical
  core (HiGHS 1.16 runs one tree-search worker per thread); an LP keeps
  4 threads.  Before, every solve was capped at 4.
- HiGHS 1.16.0 is the reference version, for its parallel MIP solver
  (on by default) and its MIP and presolve fixes: CI builds it, and
  `install.sh` builds it from source when the distribution package is
  older (Ubuntu 26.04 and Debian 13 ship 1.12.0).  The optional
  `highspy` dependency of `gtopt_check_lp` requires 1.16 or later.
- **HiGHS is built with HiPO, its parallel interior-point solver.**
  `install.sh` and CI build HiGHS 1.16 with `-DHIPO=ON
  -DBUILD_OPENBLAS=ON`, so `algorithm: barrier` runs HiPO (multithreaded
  ordering, normal equations and factorisation) instead of the serial
  IPX. A HiGHS without HiPO still works and runs IPX. See `BUILDING.md`
  and the HiGHS section of `docs/solvers.md`.

- **plexos2gtopt `--source-profile {auto,cen,none}`**
  ([docs](docs/scripts/plexos2gtopt.md#source-profile---source-profile-autocennone)).
  The converter recognises a CEN (Chile) PLEXOS PCP bundle (the
  `DBSEN_PRGDIARIO.xml` database or a `PRGdia_*` Model), logs the
  evidence and applies the CEN corrections as option defaults: soft caps
  on the lines PLEXOS never enforces (`--el0-lines extended`), the CEN
  line-lift table shipped as package data (`--plexos-line-lifts`),
  piecewise line losses and native reserves in place of the PLEXOS
  reserve user constraints.  Bundles from other systems convert exactly
  as before; explicit flags win; `--legacy-profile cen` (the
  PLEXOS-faithful mode) wins over the profile and is unchanged.  The
  provenance sidecar records the resolved profile and the corrections
  applied.

- **Per-day reserve-market books** (`ReserveMarket` offers, capacities and
  pivotal flags take an optional `day`;
  `reserve_market_options.offer_time_scope`, default ON; [docs](docs/reserve-market.md#per-day-books-day)).
  A multi-day horizon (e.g. a PCP week) clears a different offer book on
  each auction day; a row without `day` applies to every day (unchanged
  behaviour).  Scoped offers get their cost, bound and priority-cut term
  only in the hours of their day; RSI3, caps and the audit use the
  offers in scope.  `offer_time_scope: false` ignores every `day`.
- **Builtin sparse LU test suite** (`test/source/test_sparse_lu_builtin.cpp`,
  `-tc='sparse LU builtin*'`): dense partial-pivoting reference, exact
  fill of structure classes, static-pivot / `pivot_tolerance` semantics,
  NaN / Inf, refactor and memory invariants, shared `Symbolic`, 16
  threads, a seeded property test (vs KLU when present), ill-conditioned
  literature matrices (Hilbert, Kahan, Wilkinson, Frank, Lotkin,
  randsvd, badly scaled, power-flow nose), the (A⁻¹)⁻¹ round trip, and
  opt-in SuiteSparse power matrices fetched by
  `tools/get_lu_test_matrices.sh` (`GTOPT_LU_MATRICES_DIR`; not
  committed, CC-BY 4.0).

- **Integrity checksum of the in-memory LP snapshots**
  (`sddp_options.memory_checksum`, default `true`; CLI
  `--memory-checksum on|off`;
  [docs](docs/planning-options.md)).  Every compressed `low_memory`
  snapshot stores an XXH3-64 hash of its ORIGINAL bytes (before the
  cross-scene XOR delta and before the codec, so it covers both) beside
  the codec tag (buffer header v2).  Each restore re-hashes the
  reconstructed bytes and stops the run with a `checksum mismatch`
  error (cell, codec, sizes, both hashes) instead of loading a silently
  different LP after a same-size corruption: a memory bit flip, or a
  delta applied to the wrong base.  Before, only codec errors and the
  exact-size check guarded the restore; zstd ran without its frame
  checksum and lz4 / snappy blocks carry none.  `false` keeps the
  legacy (v1) buffers byte for byte; v1 buffers still decode with the
  option on.  xxHash 0.8.3 (BSD-2-Clause) is pinned by commit via CPM
  and used header-only (`XXH_INLINE_ALL`): no new system package, no
  runtime library.  End-of-run stats add a `memory checksum[xxh3 <impl>]`
  line.  CMake `GTOPT_XXHASH_DISPATCH` (default ON, x86-64 only) picks
  the AVX512 / AVX2 / SSE2 hash kernel by CPUID at run time (no
  `-march`; same hash value on every path).

- **`line_losses_pwl = centered`.**  A third `tangent_signed_flow` loss
  PWL: the `secant` rows lowered by `c·w²/8` (`w = F/m`; each piece of
  the overflow ladder or of the L > 1 rounding by its own width), with
  the `ℓ ≥ 0` floor kept.  The error equi-oscillates at
  `±c·F²/(8m²)`, half the bound of `secant` or of the midpoint
  tangents; exact at 0, under by `c·w²/8` at the rating; same rows and
  columns as `secant`.  The shift applies to the ±f pairs (SOS2 λ),
  the one-way s·f rows, the overflow rows and the loss-column bound at
  the cap.  It targets `c·f²`, which on IEEE 118 / 300 is 0.91–0.95×
  the AC loss; accuracy rows in
  [line-loss-tsf-lower-bound](docs/methods/line-loss-tsf-lower-bound.md).
- **`line_losses_lower_bound` renamed to `line_losses_pwl`** (same values
  `tangent` | `secant`; `model_options` and per-line `Line`).  The old
  name was misleading: both shapes are stamped as `ℓ ≥` rows, but
  `secant` imposes the secant PWL, which OVERestimates `c·v²`.
  `tangent` (outer approximation, underestimates by at most `c·(F/K)²`) | `secant` (inner approximation, overestimates by at most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating).  Both are stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen PWL.  `line_losses_tangent_points` applies only
  with `line_losses_pwl = tangent`.  The old key stays accepted in JSON
  and `--set` at both levels as a deprecated `gtopt-legacy` alias
  (one-time warning); setting both spellings on one object is an error.
  The defaults-file key is now `[model] line-losses-pwl`.
- **`tangent_signed_flow` PWL options: secant rows and tangent
- **Single-flow battery formulation** (`model_options.battery_flow_mode =
  "single"`, per battery `Battery.flow_mode`; default `split`, unchanged).
  One signed flow column per battery block in the bus balance (no
  synthetic Generator / Demand / Converter) and two SoC rows
  `e_{t+1} ≤ a·e_t − Δ·p/η_d`, `e_{t+1} ≤ a·e_t − Δ·η_c·p`; exact at
  non-negative prices (Al Taha & Bitar, arXiv 2403.14010).  Post-solve
  spill check `battery_spill_check = warn | error | off`
  (`battery_spill_tol`, default 1e-6 of the energy capacity): log with the
  worst block and its bus LMP, `Battery/spill_sol`.  Features one signed
  column cannot represent are rejected by `validate_planning`.  Cases
  `cases/bat_single_flow`, `cases/bat_4b_24/single`.

- **`tangent_signed_flow` lower-bound options: secant rows and tangent
  placement.**  `loss_segments = K` keeps its meaning (pieces over the
  whole signed range; K = 8 is 4 per direction).  Both options are per
  line or in `model_options`; the defaults build the previous LP
  unchanged.
  - `line_losses_pwl` (formerly `line_losses_lower_bound`): `tangent`
    (default) or `secant`.
    `secant` replaces the K tangents by m = ⌈K/2⌉ secants of `c·|f|²`
    per direction on the |f| proxy,
    `ℓ ≥ c·(x_{j−1}+x_j)·v − c·x_{j−1}·x_j` with `x_j = j·F/m`.  It is
    exact at 0 and at the rating and overestimates by at most
    `c·F²/(4m²)`, with K/2 fewer rows than the tangents.
  - `line_losses_tangent_points`: `midpoint` (default,
    `F·(2k−K−1)/K`), `rating` (`±j·F/m`: exact at 0, where `ℓ ≥ 0` is
    the free tangent, and at the rating) or `minimax`
    (`±j·F/(m+½)`: equi-oscillating error `c·F²/(2m+1)²`, K = 8: 1/81
    of `c·F²` against 1/64).
  - Accuracy against the AC-OPF on IEEE 118 / 300:
    [tangent_signed_flow lower bounds](docs/methods/line-loss-tsf-lower-bound.md).
    New e2e case `cases/ieee9b_tsf_lower_bound`.

- **Security-check profile: costly checks only in an installed gtopt.**
  New option `integrity_options.security_checks = auto | full | light`
  (CLI `--security-checks`, env `GTOPT_SECURITY_CHECKS`; precedence:
  CLI, then env, then option, then `auto`).  `full` is the previous behaviour (every
  check, including the full-file SHA-256 of each loaded solver plugin
  and, under `GTOPT_SOLVER_LIB_FULL_HASH`, of the solver libraries);
  `light` keeps only the cheap checks (ownership, build-id manifest,
  library identity by build-id, version pins, shadowing).  `auto`
  (default) is `full` when the binary is installed -- detected by the
  marker `share/gtopt/gtopt-installed` that only `cmake --install`
  writes -- and `light` in a build tree.  The resolved mode is logged at
  start-up and shown by `--version` / `--solvers`.  An allow-list, a
  run policy or the run manifest still hash what they need.  The plugin
  hashes were 91-98 % of the instructions of every small nightly
  profiling case (~3 G instructions, ~0.7 s per run).  C++ accessor:
  `gtopt::costly_security_checks_enabled()`
  (`include/gtopt/security_checks.hpp`).
- **Case credentials and run certificates.**  Converters write
  `gtopt_case.cred.json` next to the planning JSON: the SHA-256 of every
  input file plus tool, version, author, creation time and source
  (unsigned by default; `--case-sign-key KEY` signs it, `--author NAME`,
  `--no-case-credential`).  gtopt checks it before building the LP
  (`integrity_options.input_verify`, default `warn`; `strict` refuses
  with exit 2; `case_trust_dir`, `$GTOPT_CASE_TRUST_DIR`), including the
  pinned resolved options, the pinned LP fingerprint (compared after the
  LP build and before the solve, naming the class and element uid) and
  the allowed boundary-cut files.  After a run, `gtopt_output.cert.json`
  (`integrity_options.output_cert`; on with the manifest or
  `input_verify = strict`) binds the outputs (hashed while written) to the
  inputs, options (RFC 8785 hash), LP fingerprint, code (version,
  build-ids, binary / plugin SHA-256 in the full tier) and solver status;
  signed with `output_sign_key` / `$GTOPT_OUTPUT_SIGN_KEY`.  Both files
  are in-toto Statements v1 with a minisign signature and a GNU
  `SHA256SUMS` next to them, so `minisign -Vm` and `sha256sum -c` verify
  them without gtopt.  New `gtopt-case verify | certify | inspect |
  keygen` (`verify` auto-detects a case, an output directory or a cut
  file), the single-file independent verifier
  `tools/gtopt_verify_standalone.py`, published test vectors in
  `test/fixtures/certification/`, `run_gtopt --sign-run` (per-run key,
  verified after the run) and `--sign-key`.  `cmake --install` writes
  `share/gtopt/install-manifest.json` (SLSA provenance: SHA-256 and
  build-id of the binary and every plugin, plus the build provenance:
  source-tree digest, git commit / tree / dirty flag, compiler, build
  type and flags, dependency versions, needed sonames;
  `GTOPT_INSTALL_SIGN_KEY` signs it), checked by `gtopt --verify-binary`,
  `run_gtopt --verify-binary` (which also checks that every shared
  library resolves), every `security_checks = full` run and
  `gtopt-case verify PREFIX`; `gtopt-case inspect PREFIX` shows it.
  `run_gtopt --export-json FILE` of a certified case writes a
  `.derived.json` that keeps the certification when only run-environment
  members changed (`--export-provenance none` restores the plain copy).
  See [Security, case credentials](docs/security.md#case-credentials-and-run-certificates)
  and the [Certification specification](docs/design/certification-spec.md).

- **Security-check profile: costly checks only in an installed gtopt.**
  New option `integrity_options.security_checks = auto | full | light`
  (CLI `--security-checks`, env `GTOPT_SECURITY_CHECKS`; precedence:
  CLI, then env, then option, then `auto`).  `full` is the previous
  behaviour (every check, including the full-file SHA-256 of each loaded
  solver plugin and, under `GTOPT_SOLVER_LIB_FULL_HASH`, of the solver
  libraries); `light` keeps only the cheap checks (ownership, build-id
  manifest, library identity by build-id, version pins, shadowing).
  `auto` (default) is `full` when the binary is installed (marker
  `share/gtopt/gtopt-installed`, written only by `cmake --install`) and
  `light` in a build tree.  The resolved mode is logged at start-up and
  shown by `--version` / `--solvers`.  An allow-list, a run policy or the
  run manifest still hash what they need.  On small cases the plugin
  hashes were most of the start-up work.

- **LinDistFlow: inscribed MVA polygons and an overvoltage margin.**
  `model_options.mva_polygon_inscribed` (default `false`) scales every
  MVA polygon (line, `Generator.smax`, `s_rating_pu`) by `cos(π/n)`, so
  `√(P²+Q²) ≤ S` holds exactly instead of up to `S/cos(π/n)` (1.082 S
  at n = 8).  `model_options.ldf_vmax_margin` mirrors `ldf_vmin_margin`:
  `w ≤ (vmax_pu − margin)²`, against the AC voltage rise LinDistFlow
  misses (default 0).  `tools/der_vad_study.py` gained `--vmax-margin
  EPS|auto` (auto: a uniform margin calibrated from the AC overvoltage)
  and `--inscribed-polygon`.

- **`gtopt_private_eval`: after-tax, debt and lifecycle cash; Chilean
  supply contracts.**  The cash-flow engine stays pre-tax by default
  (same numbers).  Optional layers: corporate tax with straight-line or
  accelerated tax depreciation and loss carry-forward, NPV / IRR at an
  after-tax WACC; debt (annuity, linear or sculpted repayment at a
  target DSCR) with the interest tax shield, DSCR per year, equity IRR
  and NPV; lifecycle cash (augmentation, overhauls, decommissioning,
  degradation).  `markets.cl.supply_contract` (off by default) adds the
  cash flow of a PPA / supply-tender contract settled at the node
  marginal cost, with an optional capacity price, withdrawal profiles
  and indexation.  See
  [Private investor evaluation](docs/methods/private-investor-evaluation.md).

- **AI working environment installer (`install.sh --ai`).**  Sets
  up gtopt plus an AI working environment for it, step by step
  (interactive; `--yes`, `--skip`, idempotent): gtopt (kept if found,
  else the prebuilt release on Ubuntu LTS x86_64 native or WSL, checked
  against `SHA256SUMS`, else a source build), the Python tools in a `uv`
  venv, detection of Claude Code / Codex / Cursor / VS Code / `gh` / Git
  LFS (installed only on confirmation), the new assistant package
  `ai/` (`AGENTS.md`, `CLAUDE.md`, seven `gtopt-*` skills including
  `gtopt-contribute` for issues and PRs to the public repository, and a
  Cursor rule generated from `AGENTS.md`) in a workspace
  (`~/gtopt-workspace`, git + Git LFS for Parquet, or `--team-repo URL`),
  the example cases, the GUI on localhost (optional systemd user unit),
  `--mcp`: installs `gtopt-scripts[mcp]`, checks
  `gtopt-mcp --list-tools` and registers `gtopt-mcp --root <workspace>
  --gtopt-bin <gtopt>` (read-only; `--mcp-allow-run`,
  `--mcp-allow-network`, `--mcp-max-jobs N` on request) with Claude
  Code, Claude Desktop, Cursor and Codex (diff + backup; skipped with a
  message when the server or its extra is missing), and a report
  `<workspace>/.gtopt-ai-env.json`.  Profiles
  `minimal`, `analyst` (default), `team`, `dev`.  `--ai --update`
  refreshes the package inside its marker blocks and keeps user edits.
  Never logs in and never asks for or stores keys.  New
  `install-wsl.ps1` (Windows: enables WSL2 after confirmation, installs
  Ubuntu LTS, runs `install.sh --ai`).  Tests:
  `tools/test_install_ai.sh`.  The default `install.sh` build is
  unchanged.

- **gtopt MCP server (`gtopt-mcp`).**  A Model Context Protocol server
  that gives Claude Code, Claude Desktop, Cursor, Codex and other MCP
  clients gtopt's tools with typed JSON results.  Tools:
  `gtopt_info`, `list_cases`, `validate_case`, `run_case`,
  `job_status` / `job_log` / `list_jobs` / `cancel_job`,
  `summarize_results`, `export_excel`, `unit_economics`, `diff_cases`,
  `derive_case` and `fetch_examples`.  Resources: the case schema, the
  planning options and the formulation docs.  It wraps the existing
  code (gtopt binary, `gtopt_check_json`, sanity report, `run_gtopt`,
  `gtopt_results_summary`, `gtopt_timeseries_export`,
  `gtopt_cost_recovery`) and adds no solver logic.  The server is
  read-only by default, and every path must resolve inside a `--root`
  directory (symlink escapes are refused too).  Tools that write
  files or run gtopt need `--allow-run`, and `fetch_examples` also
  needs `--allow-network`.  Transport is stdio; streamable HTTP binds
  to 127.0.0.1 only and needs a bearer token.  Solves run as background
  jobs without a timeout.  Install with
  `pip install "gtopt-scripts[mcp]"`; see [docs/mcp.md](docs/mcp.md).

- **`gtopt_unit_study` and `gtopt_shared.derive_case`: add a unit to a
  solved base and report its market.**  `gtopt_unit_study run BASE.json
  --kind solar|wind|thermal|bess --bus B --capacity MW` (or
  `--candidates C.csv`, one study per row) solves the base with SDDP,
  derives the case with the unit (symlinked inputs, donor profile),
  re-solves it cold (the reference; `--hot` adds a run hot-started from
  the base cuts as a comparison, warned), and writes an Excel
  workbook + markdown report with charts: generation, capacity factor,
  bus LMP, discounted revenue, capture price, curtailment, BESS
  arbitrage and cycles, cost recovery / NPV / IRR per hydrology and as
  mean and P10/P50/P90 by year, month and block, plus the system impact
  (cost, LMPs around the bus, displaced dispatch) and the hot-vs-cold
  convergence.  Public demo base `cases/unit_study_demo`; how-to in
  docs/examples/new-unit-hot-start.md; hot-start cut validity in
  docs/methods/sddp.md §5.9.

- **Per-stage storage cycle close (`cycle_close`).**
  `Battery.cycle_close` / `Reservoir.cycle_close` = `equal` (default,
  `efin == eini`), `le` (`efin <= eini`: the stored energy may only
  decay or be discharged) or `none` (no close: the level carries to the
  next stage, a state link across phases), one name or one per active stage,
  for storage without a state variable (`daily_cycle` or
  `use_state_variable = false`).  New option
  `model_options.auto_relax_unchargeable_close` (default `false`; `[model]
  auto-relax-unchargeable-close` in the defaults file): a battery stage
  that cannot meet `efin == eini` for lack of charging closes with `le`
  where the battery gives no explicit `cycle_close` and its start level
  is pinned by `eini > 0`; each relaxed (battery, stage) is logged.  Lack
  of charging: no charge capability on any block of the stage, or a full
  start (no charge capability in the trailing blocks and `eini` above
  `emax · Π(1 − loss·Δ)` over them).  Charge capability is
  `min(pmax_charge, pmax of the co-located source)` (`source_generator`,
  converter-emitted `<battery>_charge_source` user constraints).  The
  load-time bound check reports the same cases (with a standing loss >
  0) by battery, stage, eini, loss and field: an error under
  `bound_check = strict`,
  a warning under `warn`, nothing when the option relaxes it.  Unset,
  the LP is unchanged.

- **plexos2gtopt `--bess-simultaneous-mode {ignore,commitment,envelope}`.**
  Maps the PLEXOS Battery property `Simultaneous Charge and
  Discharge = 0` (no simultaneity, the usual setting of real batteries):
  `ignore` (default) keeps the current conversion, `commitment` sets
  `Battery.commitment` + `exclusive_charge_discharge`, `envelope` turns
  on `model_options.battery_energy_envelope`.

- **gtopt_check_output battery simultaneity check.**  Flags the
  battery blocks with `min(p_c, p_d) > tol` (default 1e-4 MW), the MWh
  cycled and burned (`min(p_c, p_d)·Δt·(1/η_out − η_in)`), and joins the
  battery bus `balance_dual`: WARNING only when a flagged block has a
  negative price (otherwise an LP tie, INFO).  On by default (one
  streaming pass); `--no-battery-simultaneity`,
  `--battery-simultaneity-tol`.

- **Built-in option defaults file (`share/gtopt/gtopt-defaults.conf`).**  The
  values of the built-in defaults of `model_options`,
  `sddp_options` and `cascade_options` moved out of the code into one INI
  file (the `.gtopt.conf` dialect, one section per group, kebab-case JSON
  field names), installed 0644 to `<prefix>/share/gtopt/`.  Values are
  unchanged.  A C++ schema next to the option definitions
  (`include/gtopt/*_options_defaults.hpp`: type, range, enum values, unit,
  doc) validates the file at start-up; an unknown key, a wrong type, a
  value out of range, an unknown enum name or a missing file is a fatal
  error naming the path, line and key.  The file is read only from
  `<exe>/../share/gtopt/` (or the build tree for an in-tree binary), never
  from the cwd, the case or an environment variable; its SHA-256 is
  compiled into the binary and a mismatch is refused (dev escape in
  test-hook builds: `GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1`).  Precedence
  is unchanged (CLI > `--set` > JSON > `.gtopt.conf` > defaults file).
  New `gtopt --show-defaults`; `--version`, the run log and the run
  manifest (`defaults` block) record the file's path, hash and schema
  version.  Python: `gtopt_shared.builtin_defaults` reads a bundled copy;
  the igtopt options sheet takes its defaults from it and a sync test
  checks the file against the C++ schema, the JSON contract, the options
  sheet and the docs.  See
  [docs/planning-options.md](docs/planning-options.md#built-in-defaults-file).

- **Load-time bound-consistency check (`sanity_options.bound_check`).**  One
  pass over the effective per-(stage, block) bounds,
  inline and file-backed schedules alike, before any LP is built:
  `Generator.pmin` (unconditional bound) above `Generator.pmax` /
  `Generator.capacity`, a must-run / fixed-on `Commitment.pmin`
  (conditional floor) above the effective Generator pmax,
  `Generator.pmin > 0` on a committed unit pinned off (warning
  "hidden must-run" elsewhere on thermal units; hydro exempt),
  `initial_power` out of range, Demand `lmin > lmax`, Line `-tmax_ba >
  tmax_ab` and inverted ratings, storage `emin > emax` and a hard
  `efin` above `emax`, Waterway `fmin > fmax`,
  reserve `urmin > urmax`.  Default `strict`: an inversion is an input
  error naming element, uid, stage / block, both values and their
  source (`warn` / `off` to downgrade).  Both defaults live in the
  built-in defaults file (`[sanity] bound-check = strict`,
  `bound-check-max-lines = 20`).  Also under `--lp-only`.  The
  SDDP "no predecessor phase to cut on" infeasibility now names the
  remedies (bound check; `--lp-error` + conflict refiner).  The
  `gtopt_shared.sanity_report` mirror runs the same checks on the
  written tables.  Docs:
  [planning-options](docs/planning-options.md#bound-consistency-check).

- **Battery simultaneous charge + discharge: check and tighter LP.**  Under
  negative prices the LP battery (no
  `commitment`) can charge and discharge in the same block and burn
  energy through its round-trip losses (Prat, Lusby & Pinson 2025).
  New post-solve check, on by default and report-only
  (`model_options.battery_simultaneity_check`, tolerance
  `battery_simultaneity_tol` = 1e-4 MW): per battery a warning with the
  flagged blocks, MWh cycled, MWh burned
  (`min(p_c, p_d)·(1/η_out − η_in)·Δ`) and the worst blocks, plus
  `Battery/simultaneous_sol` [MW] and `Battery/simultaneous_loss_sol`
  [MWh] for the flagged blocks.  New opt-in
  `model_options.battery_energy_envelope` adds the single-period
  convex-hull facets of Elgersma et al. (2024),
  `a·e_{k−1} + η_in·Δ·p_c ≤ emax` and `a·e_{k−1} − Δ·p_d/η_out ≥ emin`
  (`Battery/envelope_up|dn`): valid for every exclusive schedule, exact
  when a block starts at a bound (e.g. a battery shorter than the block
  entering a negative-price run), not exact from interior levels — use
  `Battery.commitment` for guaranteed exclusivity.  Default dispatch
  unchanged.  Docs: formulation §5.7, planning-options, input-data.

- **Sub-hourly re-dispatch prototype (`gtopt_sced`).**  Rolling
  look-ahead SCED at any interval dividing 60 min (1, 5, 15, ...)
  around a solved hourly case: commitments fixed from the upstream
  status, ramps in MW/min, state carried between binding intervals,
  storage end valued at the upstream water value, replayed
  measurements, per-interval dispatch and LMPs.  `gtopt_sced agc`:
  1-min optimal AGC inside the regulation bands at the last SCED
  prices.

- **`mip_start.root_basis_cache_refresh` / `root_basis_cache_algorithm`.**
  Re-save the cached basis after a warm run and re-optimise a loaded
  basis with the dual simplex, so a chain of runs of one LP structure
  starts each run from the previous one (CPLEX).

- **`gtopt_opsim`: operation simulator for the 1-15 min redispatch
  line.**  A closed-loop SCADA emulator drives a dispatch engine
  through a snapshot-in / set-points-out interface, under a deadline
  with `hold` / `participation` fallbacks.  The engine is a stub
  (merit order or participation factors) or `gtopt_sced`.

  The simulated system has:
  - truth demand and renewables with AR(1) forecast errors and cloud
    shocks, or replayed records;
  - units with delays, lags and ramp limits, and droop governors;
  - aggregated frequency and ACE, with AGC (participation factors,
    merit order, or the engine's 1-min AGC);
  - an events DSL: trips, derates, line trips with a DC check, load
    steps, engine outages, SCADA freezes;
  - a SCADA chain with latency, noise and drop-outs.

  Metrics: CPS1, CPS2-like, BAAL, disturbance recovery, cost, ramp
  shortfall, reserve deployment, engine latency.  Outputs are Parquet
  logs, `summary.json` and `report.md`.  See
  [docs/scripts/gtopt_opsim.md](docs/scripts/gtopt_opsim.md).

- **Social prices of emissions.**  New converter
  options of `plp2gtopt` / `plexos2gtopt`, all off by default:
  - `--carbon-price-schedule {off,constant,psc-cl}`: price of the
    `global_ghg` zone in cost and emissions mode, constant or per
    stage from the official Chilean social price of carbon
    (SNI 2025 / CEPAL 2024: 71.1 USD/tCO2e in 2025, linear to 264.2
    in 2050);
  - `--pollutant-prices {gwp100,epa2023-ratio}`: CH4 / N2O on the
    GWP-100 basket or at the US EPA 2023 social-cost ratios;
  - `--local-pollutants {off,green-tax}`: MP / NOx / SO2 per commune
    at the green-tax rate `0.1 * CCA * CSCpc * Pob` (Ley 20.780 art. 8,
    Ley 21.210; INE populations, MMA saturated / latent zones,
    EMEP/EEA 2023 Tier 1 factors).

  Tables and sources are in `gtopt_shared/data/social_costs/`; see
  docs/emissions.md, *Social costs*.  `tools/build_commune_map.py` maps
  units to communes; `tools/run_emissions_lt.py social` writes the
  variants and `summary` values every run at the same social prices.

- **Automatic energy scaling of batteries and the other storages
  (`model_options.auto_scale_batteries`, `auto_scale_storage`, default on).**
  Batteries, ThermalStorage, HydrogenStorage, AmmoniaStorage and
  AllowancePool get the reservoir's power-of-ten energy scale from their
  size `E` (`emax`, else `capacity`, else `capmax`): `10^ceil(log10(E/1000))`
  above 1000 (LP energy in (100, 1000]), `10^floor(log10(E))` below 1 (LP
  energy in [1, 10)), 1 in between, clamped to [1e-3, 1e6].  A 0.5 MWh
  battery and a 10 TWh reservoir no longer share an LP in raw magnitudes.
  An explicit `variable_scales` energy entry (per element or class-wide)
  always wins; `auto_scale = false` / `--no-scale` turns every rule off.
  Solutions, duals, outputs and SDDP cuts are unchanged (physical); only
  LP conditioning changes.  One shared rule
  (`PlanningLP::storage_energy_scale`) now also drives the reservoir and
  LNG-terminal scales (their rule is unchanged).  See
  [lp-numerics §4.1](docs/methods/lp-numerics.md#41-physical-variable-scaling).

- **`--ghg-weights {gwp100,unit}`** on plp2gtopt / plexos2gtopt.  The
  synthesised `global_ghg` EmissionZone now weights
  CH4 / N2O by AR6 GWP-100 (27.9 / 273) by default, so the zone total, the
  emissions objective and every carbon dual are tCO2-eq; unit-weight
  entries of a `global_ghg` zone carried by `--plexos-overlay` are
  re-weighted too.  `--ghg-weights unit` keeps the previous mass sum.

- **`model_options.seepage_mode`**: piecewise `ReservoirSeepage`
  curves are now evaluated at the end-of-stage volume as the upper
  envelope of their lines (`max_of_lines`, the default): one row
  `q ≥ c_k + s_k·efin` per segment and block, plus `q ≥ fmin`.  The PLP
  form (`segment_at_start`: the segment frozen at the start-of-stage
  volume, one equality row) imposed per-stage volume floors wherever a
  segment has a negative constant, well above the reservoir's `emin`;
  the envelope has none and keeps PLP's seepage values on the curve.  A chord
  row caps the
  flow from above so the seepage outlet cannot become a bypass to
  downstream plants.  The rows no longer
  depend on the trial state, so `update_lp` does nothing for them under
  SDDP.  `gtopt_check_output` (`seepage_floor`) also flags stages where
  the seepage flow sits above the envelope (water without value).
  `plp2gtopt --seepage-mode` writes the option; `--legacy-profile cen`
  selects `segment_at_start`.  **Changes results** of cases with
  piecewise seepage; set `seepage_mode = segment_at_start` to reproduce
  earlier runs.

- **`plp2gtopt --seepage-fix {adjust,raw}`**.  A
  `plpfilemb.dat` seepage segment whose line is negative at its own
  start volume `v0` gets `v0` moved up to the line's zero crossing;
  its slope and constant and every other segment stay as in PLP, and
  each correction logs a WARNING (reservoir, segment, `v0` original →
  corrected, implied floor before → after).  On real PLP cases the
  correction moves a start volume by under 1 hm³; curves without a
  negative line are unchanged, and the per-stage drawdown floors of
  the PLP form remain where the data imply them.  Default `adjust`;
  `raw` and `--legacy-profile cen` keep the PLP segments.

- **`plp2gtopt --plexos-overlay-mode emissions`**.  Adopts only
  the emission accounting from a PLEXOS conversion (heat rate, fuel,
  `Fuel.heat_content` / `emission_factors`) and leaves the PLP costs
  alone, so a long-term PLP case gets per-unit emissions without one
  PLEXOS week of fuel prices and offtake limits.  Unmatched fossil
  units borrow the heat rate and fuel of a PLEXOS sibling (same name
  stem and fuel token), of the median unit of their fuel token, or, for
  aggregate PLP units such as `NEHUENCO_1` / `KELAR`, of the median-CO2
  unit of their plant (back-up diesel left out); the overlay report
  lists them (`sibling_matched`, `fossil_unaccounted`).
  The default `full` mode is unchanged and now warns about units whose
  PLP `gcost` profile is kept next to a priced fuel (fuel cost counted
  twice).

- **Candidate-line KVL under `cycle_basis`: exact or `node_angle`.**  With
  `candidate_line_kvl_disjunctive = true` (default still `false`), a
  candidate whose ends are not joined by firm existing lines (always
  active, no `in_service`, no `LineCommitment`, capacity > 0) cannot be
  relaxed exactly cycle by cycle; `PlanningLP::resolve_candidate_kirchhoff_mode`
  switches such cases to `node_angle` with a warning, and a residual
  multi-cycle candidate at LP assembly is an error.  The union-find
  (candidates-last) spanning tree is used only when a stage has a
  candidate edge, so candidate-free LPs are byte-identical.

- **Per-area power base for LinDistFlow zones.**
  `model_options.power_scale_mode = area` (default `off`) gives each
  LinDistFlow area a column scale `s_a = 1/median(|kr|+|kx|)` (power of
  two, clamped to [1e-4, 1e3]) on its power columns via per-element
  `variable_scales`; boundary lines take `max(s_a, 1)` and scalar bound
  sentinels are clamped to 100× the area load + generation.  Exact
  change of variable: LMPs and outputs unchanged.

- **plp2gtopt: network data repairs for the Kirchhoff level**
  ([docs/scripts/plp2gtopt.md](docs/scripts/plp2gtopt.md#network-data-repairs)).
  `--line-override NAME:field=value,...` (or a CSV file) replaces
  `plpcnfli.dat` ratings, X, R or kV of named lines.
  `--trafo-rating-repair raise` lifts the rating of transformers whose
  short-circuit impedance on their own rating (`X/V²·tmax`) is below
  `--trafo-xpu-min` (0.05 p.u.) to the `--trafo-xpu-target` (0.10 p.u.)
  rating.  Both are off by default.  The sanity report gains a
  `trafo_low_xpu` finding.  One such understated 220/110 kV element in a
  long-term PLP base made the full-network (KVL) level shed load in a
  whole 110 kV pocket that the transport level served.

- **Documentation: numerical stability of gtopt LPs**
  ([docs/methods/lp-numerics.md](docs/methods/lp-numerics.md)).
  Condition number and quality indicators, scaling / equilibration / kappa
  tracking with source references, LP validation warnings, the cost of the
  tracking, proposed indicators and a two-tier (`numeric_debug`) design.

- **Documentation: LP numerics, literature and degeneracy**
  ([docs/methods/lp-numerics.md](docs/methods/lp-numerics.md)).
  Numerical quality and solve time; verified references for CPLEX /
  Gurobi / HiGHS kappa, tolerances and quality measures; numerical
  problems specific to power-system models; solver tolerances and gaps
  (battery vs reservoir example); degeneracy with a two-generator
  example and gtopt's physical tie-breakers; angles and line losses in
  one place; user constraints (with the transition-status-rows incident)
  and a warning in the user-constraint pages; indicators to monitor from
  the literature.  Fixes the DOIs of the Hager and Higham estimator
  references.

- **Emissions objective in tCO₂-eq of a reference zone
  (`model_options.emission_slack_zone`).**  Under
  `objective_mode = "emissions"` each zone's tonne now weighs
  `price_z / price_ref` (1 without a price) and every other objective term
  (unserved demand, penalties, start-ups, storage terminal values, boundary
  cuts) is read as tCO₂-eq of the reference zone — the unit the
  `--only-emissions` overlay writes.  The objective and all duals are in
  tCO₂-eq, the dispatch no longer depends on the carbon price, and an
  unserved MWh at 4.286 tCO₂-eq is no longer cheaper than a coal MWh
  charged at 35.  The piecewise heat-rate segment fuel cost is dropped too.
  Default reference: the only zone of a one-zone system;
  `emission_slack_zone = "none"` keeps the earlier absolute-price objective.

- **Multi-stage emission caps (`EmissionZone.cap_window`).**
  `"annual"`, `"monthly"`, `"horizon"` or a stage count turn `cap` into a
  budget per window: the zone carries the cumulative emissions
  (`EmissionZone/cumulative_sol`), reset at each window and bound at its
  last stage (`cap_dual`, soft with `cap_cost`).  The total is an SDDP state
  variable, so the backward pass cuts on the remaining budget; monolithic
  and SDDP bounds agree.  Case `cases/emission_cap_window`.

- **`gtopt_emission_dual`.**  Solves a case with the emissions
  objective and writes `Reservoir` / `Battery`
  `emission_value_dual.parquet`: the carbon value of stored water and
  energy in tCO₂-eq per stored unit, optionally next to the cost-mode dual.

- **SDDP feasibility cuts for infeasible backward apertures
  (`sddp_options.aperture_infeasibility = "feasibility_cut"`).**
  An aperture LP proven infeasible at the trial state is no longer only
  dropped: an elastic clone of it yields a Benders feasibility cut built
  at phase s and installed on phase s-1 (row tag `afcut`).  Cuts are
  staged in the backward pass and committed at the iteration boundary, so
  they are active from the next forward pass and never change the
  backward pass that built them; the cell installs no optimality cut in
  that iteration (L-shaped rule).  `aperture_fcut_sharing` broadcasts the
  cuts to every scene.  Both options have cascade per-level overrides.
  **This is the default**; `"drop"` keeps the 1.2.0 drop-and-renormalise
  behaviour.  `aperture_fcut_after_drops` (default 2, cascade per-level
  override) keeps each (scene, phase, aperture) soft for its first N
  proven infeasibilities and switches it to cuts from the (N+1)-th
  (INFO log; `0` = immediately; counters restart per solve / level), so
  apertures that are infeasible only on the first trajectories are never
  cut.  An infeasible aperture whose cut cannot be built (elastic
  clone not optimal, no nonzero link dual, degenerate row) falls back to
  drop with a WARNING (scene, phase, aperture, reason); the end-of-run
  aperture summary and the solver-status `aperture_summary` count built
  cuts (`fcuts`), fallbacks (`fcut_fallbacks`) and switched apertures
  (`fcut_switched`) separately, and the
  status `history` gains `aperture_fcuts` per iteration.
  See [SDDP §4.4](docs/methods/sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility).

- **Uniform commitment targets.**  `Commitment` gates a generator,
  a dispatchable demand (`demand`) or one battery mode (`battery` +
  `mode: "charge" | "discharge"`), with the same fields and LP rows for
  all of them, so every Commitment option (relax, min up / down, start
  costs, initial status, commitment periods, ...) now reaches the battery
  charge side.  `model_options.battery_commitment_model = "commitment"`
  expands `Battery.commitment: true` to the two mode Commitments; the
  default `"converter"` keeps the legacy Converter `u_charge` LP.  JSON:
  `generator` is no longer required when another target is set.

- **Disjunctive DC voltage law for candidate lines (new corridors).**
  With the plain KVL row `−θ_a + θ_b + x·f = −φ`, an UNBUILT candidate
  line (no installed capacity, `expcap`/`expmod`; flow forced to 0)
  still pinned `θ_a = θ_b`: the unbuilt corridor acted as an angle tie,
  distorting the dispatch and pushing spurious builds (IEEE 24-bus TEP
  with 7 new corridors: 6 corridors built only to undo ties, cost
  18,566 vs 16,514).  `model_options.candidate_line_kvl_disjunctive =
  true` writes `|−θ_a + θ_b + x·f + φ| ≤ M·(1 − u)` instead, in both
  `kirchhoff_mode`s (`theta` / `theta_minus` rows; cycle rows through
  the candidate get the same slack, with candidates joining the spanning
  tree last): `u = capainst / C_max`, or a binary `kvlbuild` column with
  `capainst ≤ C_max·u` under `integer_expmod` (one built module closes
  the line).  `M` per line: `Line.kvl_big_m` [rad], else the shortest
  existing-line path `Σ (x_τ·F_max + |φ|)` capped by the angle bounds.
  Replaces the LineCommitment-plus-user-constraint workaround (same
  optimum).  Default off: every LP is unchanged.  New example
  `cases/ieee_24b_tep`.

- **Cascade: level option inheritance, unresolved cut keys, strengthened
  MIP limit.**  `cascade_options.model_options_inherit` and
  `level_array[i].model_options_inherit` choose `"cumulative"`
  (default, unchanged: a level's `model_options` merge onto the
  previous level's) or `"base"` (merge onto the cascade base); in
  cumulative mode each level warns, naming every option it inherits
  from an earlier level's override.  `transition.inherit_cuts_missing_key
  = "drop" | "skip_cut" | "error"` handles inherited cuts whose state key
  does not resolve in the level (`"drop"` is the old behaviour and can
  over-tighten a capacity cut; `"skip_cut"`, the default, keeps the bound
  valid; see Changed below); the
  load warns once with the cut and coefficient counts and the first
  keys.  `sddp_options.strengthened_mip_time_limit` replaces the
  hard-coded 30 s limit of the strengthened-cut Lagrangian MIP (default
  unchanged; `0` = no limit).

- **Synthetic área-típica VAD study (`opendss2gtopt-atd`).**  Builds
  K representative MV feeders with LV networks for each of the 12 VAD
  2020-2024 áreas típicas from public CNE / SEC data (downloaded at run
  time, never committed): customers, km, kW, load factors, losses and
  unit costs decoded from the SEC installations inventory (CUDN codes).
  Sizes them with the VAD pipeline (LinDistFlow, catalogue replacement
  conductors, transformer upgrades, MV regulators and capacitors, NTD
  bands; LP → safe shortlist → MIP → OpenDSS AC check with `vmin`
  tightening) and compares VNR per km / customer / kW and losses with
  RE CNE 908.  `bench` compares the generator's structural indicators
  with the JRC / RNM representative networks, NREL SMART-DS and the
  PNNL taxonomy feeders.  `--tx-sizing peak|data`, `--runner-prefix`
  (e.g. `runq --`).  See
  [docs/methods/distribution-expansion.md](docs/methods/distribution-expansion.md).

- **DER in distribution (VAD) studies: rooftop PV, EVs, home / C&I
  batteries, gensets, temperature-driven demand.**  Opt-in fields:
  `Generator.q_capability_pu` / `s_rating_pu` (inverter reactive
  capability and apparent-power polygon, scaling with the built
  capacity) and `Generator.volt_var {v_ref, slope, deadband}` (volt-var
  droop on `w = |V|²`; binaries only with a dead band);
  `Demand.emin_period = "stage" | "day"` (energy requirement on the
  served load per stage or per calendar day — managed EV charging);
  `Battery.offtake` (exogenous energy withdrawal: EV driving, heat demand
  of a pre-heating virtual battery).  The LinDistFlow MVA polygon of a
  line with a finite reverse rating above the forward one now uses the
  larger rating (a prosumer tie with export > import, or a one-way B→A
  line, was capped at the forward limit).  Python:
  `opendss2gtopt.prosumer` (adoption scenarios, clustered allocation,
  prosumer bus behind a zero-impedance tie with import / export limits,
  EV cohorts uncontrolled / managed / V2G, C&I bundles, backup gensets),
  `opendss2gtopt.der_schedule` (customer-side rule modes and the
  per-customer tariff MILP: self-consumption, TOU, export-limited, peak
  shaving against generic billing peaks with `at43` and `cliente_libre`
  presets, battery / genset / both) and `opendss2gtopt.thermal`
  (heating / heat-pump / AC demand from degree-hours and COP/EER,
  delta-method warming, ambient-derated ratings, per-weather-scenario
  `DemandProfile` and `Line.dlr` schedules, pre-heating / pre-cooling
  virtual batteries).  With the new fields unset the LP is unchanged.
  `Line.ldf_rating_factor` (per-block thermal derate of the LinDistFlow
  MVA polygon, scaling the installed capacity) and the `Line.dlr`
  per-block rating now cap the polygon (an expandable line's polygon
  used the capacity column alone).  `Adoption.stage_scale` (adoption
  path per stage; all per-block series written per stage),
  `gtopt2opendss` `tighten_vmax` / `--tighten-vmax`,
  `tools/der_vad_study.py` (hosting pre-study, all-block AC check, AC
  tightening, export sink) and `tools/der_validation.py` (Baran–Wu
  33-bus reproduction of published losses and voltages).

- **Cascade cut transfer: fingerprints, state maps, transfer report.**
  Cut files record the element name behind every state key, the scene
  and phase layout and the cut space.  On load each coefficient
  resolves by uid, then by element name
  (`transition.inherit_cuts_key_match`), then through an explicit state
  map `x_prev = M · x_this` (`transition.inherit_cuts_state_map_file`,
  CSV; the cut becomes `α ≥ a + (Mᵀb)ᵀx`).  `gtopt-net reduce` writes
  `<out>.state_map.csv` with the Σ rows of its aggregated corridors.
  Every load reports rows read / installed / lost (unresolved keys,
  unknown phases, unknown scenes) and how each coefficient resolved; it
  escalates to ERROR above `transition.inherit_cuts_max_loss` (10 %).
  After a level's first iteration an inherited LB above the UB
  (`transition.inherit_cuts_lb_tol`) is an ERROR.  The counts go to
  `level_summary.json` (`inherited_cuts`) and `cascade_levels.csv`.

- **LinDistFlow on meshed networks.**  `model_options.ldf_loop_rows =
  "auto"` imposes the linearised angle drop
  `θ_a − θ_b = (x·P − r·Q)/(V²·v0²) + φ` on the lines of every loop, so
  the flow split around a loop follows the impedances, phase shifts and
  unequal taps; `model_options.ldf_mesh_form` chooses `"angle"`
  (default: angle columns on meshed buses, one row per meshed line,
  disjunctive big-M per candidate / switchable line) or `"cycle"` (one
  row per fundamental cycle).  `Bus.ldf_radial = false` marks a meshed
  sector: `ldf_radiality` then keeps only the feeders hanging from it
  radial.  `Line.ldf_v0_pu` sets the linearisation point.
  `opendss2gtopt --tie-switches drop|switchable|closed` keeps
  normally-open ties (`enabled=no`, `Open Line.X`) as switchable lines
  or converts them closed, and `--ldf-loop-rows` writes the option.  All
  default off: existing cases build the same LP.

- **Mixed DC / LinDistFlow per-zone model.**
  `model_options.ldf_voltage_max` keeps the DC model on the buses above
  that voltage (transmission, AT) and LinDistFlow below (MV/LV);
  `Bus.network_model` overrides per bus.  A boundary branch fixes `w` at
  the DC end and stays in a power-factor band (`ldf_boundary_q`,
  `ldf_boundary_pf` 0.95; `"free"` optional; `ldf_boundary_q_cost`
  prices `|Q|`).  Angle-form loop rows run through both zones.  Default
  unset: the plain LinDistFlow model.

- **AC validation of the DC dispatch (`model_options.ac_check`).**
  `report` runs a Newton AC power flow (new sparse LU on a
  minimum-degree ordering, complex taps / phase shifters, PV → PQ
  switching at the unit Q limits, switched-shunt control, distributed
  slack by headroom or pmax) of every (scenario, stage, block) of a
  DC Kirchhoff solution, in parallel with warm starts, and writes
  Bus `vac_sol` / `thetaac_sol`, Line `iac_sol` / `lossac_sol` /
  `sac_sol` and `ac_check_{blocks,lines,units}_s*_p*.csv` (convergence,
  V range and breaches, MVA overloads, Q-limit hits, AC vs DC losses,
  slack share per unit, units beyond pmin/pmax, time); `derate` also
  derates the line limits by the AC reactive flow, books the AC-minus-DC
  losses and re-solves (`ac_check_iterations`,
  `ac_check_derate_tolerance`).  Validated against pandapower on IEEE
  14 / 57 / 118.  Default off.

- **AC check block pool and representative blocks.**  The per-block AC
  power flows run on the solver work pool (`make_solver_work_pool`):
  blocks grouped by `ac_check_chunk_mode` (`chunked` / `per_scene` /
  `per_block`, `ac_check_chunk_size`) and ordered by net load in a task,
  per-block result slots and a serial reduction, so flows, voltages,
  derates and CSVs are bit-identical for any `ac_check_threads` (0 =
  the LP pool's count and CPU factor, 1 = sequential).  Newton warm
  starts (`ac_check_warm_start`: `previous_iteration` of the derate
  loop, `scenario` seeds, `neighbor_block` in a task, `auto`) with a
  flat-start fallback.

- Sparse LU layer (`include/gtopt/sparse_lu.hpp`): `analyze` → immutable,
  shareable `Symbolic`; per-thread `Numeric` with `factor` / `refactor` /
  `solve`, `std::expected` errors (singular / tiny pivot → the Newton
  falls back to the dense LU), memory and fill reporting, no global
  state.  Backends: builtin (always; the symbolic / numeric split of the
  former static-pivot LU), KLU and SuperLU as dlopen'd plugins
  (`libgtopt_sparse_lu_*.so`), Eigen compiled in when found.  The Newton
  power flow caches its Jacobian pattern, CSC scatter map and LU per
  structure in an `acpf::NewtonWorkspace` (one per pool task), so the
  blocks of a stage analyse once and refactor.  `ac_check_linear_solver`
  (`auto` = builtin, from the bake-off in planning-options.md),
  `gtopt --list-linear-solvers`, `setup_sandbox.sh --with-sparse-lu`.

- `ac_check_cold_start = dc | flat` (default `dc`): a block without a
  warm start starts Newton from the DC power-flow angles (flat
  magnitudes, PV setpoints), redone flat when it fails;
  `acpf::Options::cold_start`.  ACTIVSg10k converges from it (not from
  flat).  The AC check log splits its wall time (prepare, block pool,
  reduction, LP re-solves, report).

- `ac_check_loss_update = loss_factors`: the marginal loss factors of
  the AC point (2 r |P| t²/|V|², the V² correction of DCOPF-L, Eldridge
  et al. 2018) less the LP's own R f² slope, clamped at zero.  A line
  with no LP loss model books only the constant AC loss: a slope on a
  signed flow turns negative at reversed flows (phantom generation).
  `ac_check_mva_update =
  tangent`: the first-order MVA row a·C − f ≥ Q²/P_max on an overloaded
  expandable line, which prices the upgrade.  `ac_check_voltage_rows`:
  lazy linear voltage rows from ∂|V|/∂(P, Q) of the AC point
  (`acpf::voltage_sensitivities`); `ac_check_voltage_row_cost` makes
  them soft (a priced deficit), and AC-infeasible blocks that the
  reactive candidates make solvable get rows at that supported point.
  `Line.angle_max_deg`: the DC angle-difference cap V²δ/(x·tap).  A
  derate step that makes the AC power flow diverge is halved back (then
  rolled back) instead of being taken as convergence.
  `ac_check_voltage_trust_region`: the most change [p.u.] a voltage row
  asks for per iteration.  `ac_check_reoptimize_investment` (with
  `ac_check_max_mip_resolves`): on a MIP, each derate re-solve releases
  the polished plan (`unfix_mip`), so the investment re-optimizes.
  `ac_check_vmin_floor` (default 0.7 p.u.; 0 = previous behaviour):
  a Newton solution with a bus below the floor is the low-voltage
  branch of a loaded corridor, not the operating point; it is redone
  from a higher-voltage start and otherwise reported AC-unsolvable,
  never fed to the derate.
  `ac_check_shunt_dispatch = auto | steps` (default `auto`): a switched
  Capacitor with `integer_steps: false` is dispatched continuously in
  the AC check, Q in [0, capacity]·|V|² holding its bus at the band
  edge (an SVC), per-block Q in `ac_check_shunts_s*_p*.csv`.  Voltage
  rows above the band no longer count a switched bank's size (it backs
  off); the reactive candidates add reactors for buses above `vmax_pu`;
  `ac_check_reactive_candidate_model = switched | stepped | fixed`
  (default `switched`, continuous) and `ac_check_reactive_candidate_cost`
  (emit them as expansion candidates).  `ac_check_reactive_candidates_pv`
  (default true): a PV bus whose units hit a Q limit is a candidate
  site too.  `ac_check_reactive_invest` (default
  `ac_check_reoptimize_investment`): a voltage row left with a deficit
  invests in a switched bank at its most sensitive bus and re-solves,
  closing the reactive gap without the zones requirement.  Banks persist
  across stages; floors from AC-infeasible blocks are dropped once the
  block solves.  Soft voltage rows are two-sided (a priced overshoot past
  the other band edge) and a derate rollback never errors: it restores
  the previous plan (line capacities fixed) and every bound the derate
  touched since.  With `ac_check_reactive_invest`, a plan that loses
  AC-feasible blocks gets up to three iterations for their reactive
  floors before the rollback, and convergence needs every block
  AC-feasible.  `ac_check_max_mip_resolves` default 10 -> 40.
  `cases/ac_lmp_ieee300`: DC LMPs against AC-OPF LMPs (PowerModels +
  Ipopt) on IEEE 300.

- `ac_check_validator = power_flow | opf` (default `power_flow`): who
  solves a checked block.  `opf` (a per-block AC-OPF feeding the loop
  its redispatch cost, binding limits, multipliers and OPF point) runs
  the AC-OPF (see "AC optimal power flow" above).
  `ac_check_blocks = selected` (default) checks only the blocks picked by
  `ac_check_block_selectors` (default `peak_net_demand,solar_peak,night`;
  also `peak_demand`, `min_demand`, `max_flow`, `hours`, `uids`), top
  `ac_check_blocks_per_selector` per (scenario, stage) or `global`, from
  the DC dispatch, written to `ac_check_selected_blocks_s*_p*.csv`;
  `ac_check_subset_apply = stage | all` extends the tightest derate to
  the unchecked blocks.  `all` is the final validation: iterate with the
  subset, run with `all` once before reporting results.

- **Optional AC input fields.**  `Line.shunt_q` (line charging, also in
  the LinDistFlow reactive balance), `Line.smax` (MVA rating),
  `Generator.vset` / `smax` / `vmin_pu` / `vmax_pu`, `Demand.qload`
  (per-block MVAr, overrides `power_factor`), `Capacitor.vmin_pu` /
  `vmax_pu` (AC switching band) and a negative `Capacitor.q_step` (shunt
  reactors).  LinDistFlow options `ldf_use_smax` (line and generator MVA
  polygons) and `ldf_use_vset` (w = vset²).  Unset fields leave the LP
  unchanged.

- **LinDistFlow replacement hull.**  `model_options.ldf_disjunction =
  "hull"` (default `"big_m"`) writes one exact drop row over a replaced
  line and its alternatives (`Line.replaces`), the convex hull of the
  disjunction: a tighter LP bound and LP fractions that no longer hold
  the voltage band through relaxed drop rows.  Fixed equal taps only;
  parallel candidates and switchable lines keep big-M.

- **LinDistFlow per-circuit big-M.**  `model_options.ldf_big_m =
  "circuit"` (default `"bounds"`) bounds a relaxed replacement drop row
  by the largest drop of the circuit in service instead of the voltage
  band, and the radiality flow per edge (exact on bridges).

- **LinDistFlow reactive losses.**  `ldf_q_loss_segments` adds the
  `r·Q²/V²` part of the series losses as secant segments of |Q| (the P
  part stays `line_losses_mode`); `ldf_q_loss_guard` adds a direction
  binary so |Q| is exact at negative prices.

- **Radiality forms.**  `ldf_radiality_form = scf | st_scf | mcf_st`
  (spanning-tree parent rows, multi-commodity flow), after Cortés et al.
  (arXiv preprint 2411.11596).

- **opendss2gtopt conductor alternatives.**  `--conductors
  R:Z:C[,...]` offers several mutually exclusive conductors per
  replaced section.

- **opendss2gtopt shortlist safety.**  `--shortlist-keep-reactive` and
  `expansion.feasible_shortlist` (all-built feasibility check, widening
  up to the full set) so a pre-screened MIP is never infeasible.

- **LinDistFlow AC check and sequential LP.**  An in-process balanced
  AC power flow (`include/gtopt/ac_power_flow.hpp`: radial
  backward/forward sweep, Shirmohammadi loop compensation for weakly
  meshed networks, polar Newton-Raphson fallback) checks every block of
  a LinDistFlow solution under `model_options.ldf_ac_check = "report"`
  (Bus `vac_sol`, Line `iac_sol` / `lossac_sol`, `ac_check_*.csv`) and,
  under `"slp"`, feeds the neglected AC terms (|z|²ℓ in the voltage
  rows, rℓ / xℓ losses, capacitors at |V_AC|²) back and re-solves until
  the voltages agree (`ldf_ac_method`, `ldf_ac_fractional`,
  `ldf_slp_iterations`, `ldf_slp_tolerance`, `ldf_slp_obj_tolerance`,
  `ldf_slp_damping`, `ldf_slp_trust_region`, `ldf_slp_fix_integers`).
  The same terms are input fields (`Line.ldf_drop_offset`,
  `Line.ldf_{p,q}loss_{a,b}`, `Capacitor.ldf_vsq`) used by the external
  loop `gtopt2opendss slp` (OpenDSS oracle).  Default off: existing
  cases build the same LP.  Case `cases/ldf_ac_slp`.

- **LinDistFlow Phase 3: distribution planning elements.**  `Line.replaces`
  (a candidate that swaps the impedance, rating and taps of an existing
  section instead of adding a parallel circuit; alternatives exclusive),
  `capacitor_array` (shunt banks with switched integer steps and
  investment; injection at `vmin_pu²`), `Line.tap_steps` (discrete tap
  positions), `Line.switchable` with `model_options.ldf_radiality`
  (reconfiguration under spanning-forest rows), and
  `model_options.ldf_vmin_margin`.  `opendss2gtopt` gains
  `--line-candidates replace`, `--regulators`, `--discrete-taps`,
  `--capacitors`, LP pre-screening (`--shortlist-from`) and
  `--reduce-series`; `gtopt2opendss --tighten` raises `vmin_pu` by the
  LinDistFlow-minus-AC gap for an iterative AC re-solve.  All default
  off: existing cases build the same LP.  Case `cases/ldf_vad3`.

- **Scenario-indexed `Generator.gcost`.**  `gcost` now also accepts a
  `[scenario][stage][block]` inline array, or a long file with a
  `scenario` column, so a stochastic study can give each scenario its own
  fuel price.  Scalar, `[stage][block]` and scenario-free file inputs
  build a byte-identical LP (checked on the `cases/` IEEE 9/14/24 and
  other cases, plus TB-array and TB-file variants).  Each scenario's
  column cost is `π_s · δ_t · Δ_b · c_{g,s,t,b} / σ`; per-scene LPs
  (SDDP, cascade) read their own scenario.  Validation rejects a 3-D
  array whose shape differs from the simulation, the PAMPL parameter
  `generator.gcost` takes the scenario of the constraint, and
  `gtopt_pricing_uplift` / `gtopt_cost_recovery` / `gtopt_private_eval`
  read the 3-D form.  Checked against the generator-copy + profile
  workaround and against probability-weighted single-scenario runs on
  IEEE 24 (RTS); a stochastic Garver TEP with scenario gas prices builds
  a different plan than the expected-value case.  See
  [input reference §3.2.1](docs/input-data.md#321-scenario-indexed-gcost)
  and [§4.2 of the formulation](docs/formulation/mathematical-formulation.md#42-operational-costs-opex).

- **`Line.scenario_in_service` — per-scenario line outages.**  A
  per-(scenario, stage, block) 0/1 flag; `0` opens the line in that
  scenario only (no flow column, loss, balance, KVL or LinDistFlow
  row), while expansion decisions stay shared across scenarios.  The
  line is in service when both `in_service` and `scenario_in_service`
  allow it; unset leaves the LP unchanged.  Validated by equivalence:
  `tools/outage_equivalence.py` checks on Garver 6-bus, IEEE RTS
  24-bus, RTS-GMLC (both Kirchhoff modes) and `ldf_tiny` (LinDistFlow)
  that each scenario equals the deterministic run without the line,
  that a fixed stochastic expansion re-run scenario by scenario
  recovers the stochastic objective (integer-module Garver, both
  candidate-line KVL forms via `--candidate-kvl plain|disjunctive`),
  and that a zero rating is not an outage.  LinDistFlow now also skips the
  reactive-flow column and
  voltage-drop row of a line out of service (`in_service = 0` used to
  keep them).

- **`LineCommitment.status_cost` — energised-hour line cost for
  endogenous public safety power shutoffs (PSPS).**  A per-(scenario,
  stage, block) price [\$/h] charged on the line status `u` while the
  line is closed (`status_cost · duration · u`), so the MIP trades
  wildfire ignition risk against unserved energy.  Unset or zero leaves
  the LP unchanged; negative values are rejected.
  `tools/psps_ops_benchmark.py` builds the Rhodes-Ntaimo-Roald optimal
  power shutoff (IEEE TPWRS 2021) from the PowerModelsWildfire.jl test
  networks (downloaded at a pinned commit) and reproduces the reference
  implementation's published optima (`slow_psps_ops` CTest).  See
  [formulation §PSPS](docs/formulation/mathematical-formulation.md#energised-hour-cost-psps).

- **`cen2gtopt heat-rate {fetch,parse,emit,apply}`: CEN declared net
  specific-consumption curves as gtopt heat-rate segments (opt-in).**
  The tool downloads the CEN establishment letters from the public
  Infotécnica API (field 11.1.41, polite and cached), parses their
  `Potencia Neta [MW] | CEN [kcal/kWh]` tables per configuration and fuel,
  and reports a strict status (scanned letters → `no_text_needs_ocr`).
  From the latest letter it builds the convex hull of `F(P) = CEN·P`, with
  the deviation of the declared points and a non-convex flag, as
  `pmax_segments` / `heat_rate_segments` plus `Commitment.noload_fuel`.
  Duct-firing blocks become `CC+FA` curves.  The heat unit is Mcal/MWh,
  GJ, MMBtu, or a fuel unit given its PCS.  The output is a patch that
  `apply` merges into a case.  See
  [scripts/cen2gtopt/README.md](scripts/cen2gtopt/README.md).

- **`gtopt_weather`: one set of weather scenarios for transmission and
  distribution studies.**  Historical weather years (ERA5 from the
  Open-Meteo archive, 1940-present), quantile-mapped per month × local
  hour onto the Explorador Solar hourly series (2004-2016), optional
  warming pathway, mapped to the hydrology years of a planning.  Writes
  PV `GeneratorProfile` schedules (utility, PMGD, rooftop; pvlib or a
  documented simple model), temperature / max temperature / wind /
  heating and cooling degree-hour schedules, an hourly table and a
  `weather_manifest.json` whose id both levels check
  (`gtopt_weather check`).  `validate --holdout` checks the bias
  correction.  Raw downloads go to `$GTOPT_WEATHER_DIR` (else
  `~/data/fuentes/clima`, else `~/.cache/gtopt/weather`) with a
  `SOURCES.txt` per source.  See
  [docs/scripts/gtopt_weather.md](docs/scripts/gtopt_weather.md).

- **`infotec2gtopt`: SEN AC network from the CEN Infotécnica API (opt-in).**
  Fetches the public, no-login Infotécnica REST API into a resumable
  local cache (polite rate limit, generic User-Agent) and builds the
  bus-branch network: one bus per substation voltage level, lines from
  tramos with their sections in series, 2- and 3-winding transformers
  (3-winding as a star equivalent), off-nominal tap ratios and ranges,
  optional vector-group phase shifts, shunts, SVCs and condensers, unit
  Q limits, and commissioning dates.  It writes gtopt JSON with the
  existing AC fields only, plus an `ac_extras.json` sidecar for the data
  gtopt has no field for.  It also writes a name-mapping CSV to PLP/PLEXOS
  cases and a quality report: certification status per value, the
  rejected / unreviewed / missing policy, typical-value fallbacks,
  islands, and R/X/B plausibility per voltage class.  `oppoint` builds an
  operating point for every (scenario, stage, block) of a solved gtopt
  dispatch as compact Parquet tables.  `acflow` runs a pandapower AC
  power flow with distributed slack on each of them and reports
  convergence, voltages, overloads, Q violations and AC vs DC losses.
  Load Q, generator Q limits and voltage set points are documented
  approximations.  The data belong to the CEN, and none are stored in
  the repository.  Network cleaning: circuits split at the taps their
  section names give, self-loops and bypassed taps fixed from line
  names, islands joined to same-named main-island substations (scored,
  `island_joins.csv`), typical transformers between levels of one
  substation, an editable overrides file (`merge`, `tie`, `map_bus`,
  `map_unit`, `drop`; synthetic template in
  `infotec2gtopt/templates/overrides.csv`) and `islands_left.csv` for
  what is still apart.  `oppoint` places unmapped case buses by name
  score or through a case line; `acflow` opens loop-closing
  transformers that a DC flow overloads when Newton-Raphson fails.
  See [docs/scripts/infotec2gtopt.md](docs/scripts/infotec2gtopt.md).
  `gtopt_shared.infotecnica` is the shared cached client, now also used
  by `dlr2gtopt` and `re2gtopt`.

- **LinDistFlow distribution network model
  (`model_options.network_model = "lindistflow"`).**  Squared bus
  voltages with `vmin_pu`/`vmax_pu`/`reference_voltage`, a reactive balance
  per bus (`shunt_q`, Generator `qmin`/`qmax`/`power_factor`, Demand
  `power_factor`), the voltage-drop row
  `w_a/t² − w_b − 2(rP + xQ)/V² = 0` per line, exact continuous
  optimised taps (`tap_ratio_min`/`tap_ratio_max`), MVA polygons
  (`mva_polygon_sides`, default 8) bounded by the line capacity column,
  and disjunctive big-M drop rows for zero-capacity candidate lines, so
  reconductoring, transformer upgrades, BESS and PV hosting studies run
  as LP or MIP (`integer_expmod`).  The default `"dc"` builds the same
  LP as before.  New outputs `Bus/vsq`, `Bus/qbalance` dual,
  `Line/qflow`, `Line/vsqtap`, `Line/vdrop` dual and
  `Generator/qgen`.  `opendss2gtopt --study vad|hosting` builds the
  Chilean VAD sizing study and the PV hosting study on OpenDSS feeders.
  See [§5.6 bis](docs/formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)
  and [docs/methods/distribution-expansion.md](docs/methods/distribution-expansion.md).

- **`opendss2gtopt` and `gtopt2opendss` converters.** Parse OpenDSS
  `.dss` distribution circuits (own parser: Redirect/Compile, `like=`,
  continuations, RPN values; Line/LineCode/LineGeometry with modified
  Carson, Transformer, RegControl, Load, Generator, PVSystem, Storage,
  Capacitor, LoadShape) into a balanced single-phase-equivalent gtopt
  case, and write a gtopt case plus its solved dispatch back as an
  OpenDSS script for AC validation through the optional
  `opendssdirect.py` (`pip install "./scripts[opendss]"`).  Converter
  fidelity against OpenDSS: 0.01 % voltage error on the balanced IEEE
  4-bus feeder, mean 0.2-0.5 % on the unbalanced IEEE 13/34/123-bus
  feeders.  See [docs/scripts/opendss2gtopt.md](docs/scripts/opendss2gtopt.md).

- **`gtopt_private_eval` storage valuation (`storage_valuation`,
  `--storage-valuation [TYPE=]MODE`).** Units drawing from a storage
  (LNG terminal, reservoir, battery) can be valued at the storage shadow
  value (its balance dual: `LngTerminal/energy_dual`,
  `Reservoir/water_value_dual`, `Battery/energy_dual`) instead of a
  declared fuel / water cost; refills at purchase price (LNG cargoes),
  zero (natural inflow) or CMg (battery charge), and the report gives a
  per-storage account that reconciles unit margins + storage margin =
  one-owner profit and values the inventory change.  Default
  `declared`, except reservoirs in `cl` (water value, as the CEN
  dispatches hydro).

- **LNG tank draw along the generator's heat-rate curve
  (`LngTerminal.use_generator_fuel_curve`).** Opt-in: a linked unit
  draws `link heat_rate × (h₁·P + Σ Δhₖ·sₖ + noload_fuel·u)` from the
  tank — its `pmax_segments` / `heat_rate_segments`, scalar
  `Generator.heat_rate` and committed `Commitment.noload_fuel` (the
  `Fuel` offtake legs) — in the balance, send-out rows and PAMPL `fuel`,
  so holding reserve at part load costs gas; the up-reserve backing uses
  the top slope.  `gtopt_private_eval` charges thermal units the
  declared curve at the dispatched point (fuel price × upper segments +
  no-load fuel / P on top of `srmc`).  plexos2gtopt no longer uses
  `Heat Rate Base` (no-load burn per hour) as a per-MWh heat rate.
  Case `cases/lng_heat_curve_2u` (the less efficient unit is part-loaded
  to hold the reserve).

- **Gas-backed reserves of LNG-fed units (`LngTerminal.reserve_sustain_hours`,
  `reserve_gas_usage`).** Opt-in (unset = LP unchanged).  Per block the
  linked generators' up reserve must be sustainable from the tank,
  `V_end − fcr·T·Σ heat_rate·r_up ≥ emin`, and with `sendout_max`
  enforced `Σ heat_rate·(P + r_up) ≤ sendout_max`; `reserve_gas_usage`
  burns the expected deployment from the tank.  Down reserve stays
  gas-limited through the generic `r_dn ≤ P − Pmin` row (empty tank →
  P = 0 → r_dn = 0).  Duals `LngTerminal/reserve_up_energy_dual`,
  `reserve_up_sendout_dual`.  Case `cases/lng_reserve_1b` (the reserve
  price rises from 0 to the peaker bid when the tank empties); tests for
  the battery down-reserve rules (idle not full → by charging, idle full
  → none, discharging full → up to its discharge).  `gtopt_private_eval`
  SSCC revenue uses the dispatched provisions (also by generator uid).

- **`gtopt_private_eval` storages (`storage_valuation`,
  `--storage-valuation [TYPE=]MODE`).** The evaluation stays cash in
  every market (`cash`, default): units receive CMg × energy and pay
  their variable cost — hydro with a reservoir only its VOM, batteries
  their charge at the CMg, LNG-linked units VOM + heat rate × the
  terminal purchase price (`delivery_cost`, else `spot_cost`); the
  report adds the LNG terminal / owner account of the cargo purchases.
  `shadow` is an opt-in diagnostic that charges the storage balance dual
  (`LngTerminal/energy_dual`, `Reservoir/water_value_dual`,
  `Battery/energy_dual`) instead, to split profit between a storage and
  its units and value the end-of-horizon inventory; its accounts
  reconcile with the one-owner cash profit.

- **LNG spot cargoes and contract price (`LngTerminal.spot_cargo_volume`,
  `spot_cargo_max`, `spot_cost`, `spot_integer`, `spot_annual_max`,
  `delivery_cost`).** Optional cargoes, one column per stage (integer
  slots make the case a MIP: HiGHS / CPLEX, never CLP), arrive in the
  stage's first block and need room under `emax`; `spot_annual_max`
  caps them per 8760-h planning year.  `delivery_cost` prices the
  contracted deliveries (a constant for must-take cargoes); the linked
  units' `gcost` is then non-fuel VOM, the tank dual prices the gas.
  Outputs `LngTerminal/spot_sol`, `spot_cost`, `spot_annual_dual`; PAMPL
  `lng_terminal("X").spot`.  Unset fields build the same LP.  Case
  `cases/lng_spot_1b`.

- **Risk-averse planner (`model_options.risk_measure = "cvar"`,
  `cvar_alpha`, `cvar_weight`).** Minimises (1 − λ)·E[cost] +
  λ·CVaR_α[cost] over the scenarios of a monolithic single-phase LP in
  the Rockafellar–Uryasev form (one η, one excess column and one row per
  scenario; investment stays first-stage).  The duals become
  risk-adjusted probabilities, written to `risk_measure.csv`;
  `gtopt_cost_recovery --risk-weights auto|probability` values projects
  under them (zero profit) or under the true probabilities (risk
  premium).  SDDP / cascade and multi-phase runs are rejected (nested
  CVaR design in formulation §4.5).  Default `expected` leaves the LP
  byte-identical.  Case `cases/invest_cvar_1b`.

- **Daily (non-uniform) commitment grid (`commitment_breaks`).** Cell
  boundaries in hours of the day, e.g. `[3.5, 7.5, 10.5, 14.5, 17.5,
  23.5]` (the peak 17:30–23:30 as ONE cell, 3 h sunrise / sunset
  cells), per unit (`Commitment`), per stage (`Stage`, e.g. seasonal)
  or as the planning default (`model_options`).  Point and block stages
  map nodes by their clock time `Stage.start_hour + t` (new field,
  default 0); v / w only at cell boundaries, min up / down in cell
  hours, the cell straddling a cyclic week start is one cell.
  `tcheby2gtopt` and `plexos2gtopt.aemo_isp_expansion` take
  `--commitment-breaks` / `--commitment-breaks-file` (per month).
  Unset leaves the LP unchanged.  See
  [docs/methods/typical-week-sampling.md](docs/methods/typical-week-sampling.md)
  §4c.

- **Per-candidate cost of capital (`overnight_capcost`,
  `economic_life`, `wacc`).** Generators, lines, batteries (energy and
  `power_overnight_capcost`), converters, demands and carrier
  converters can give an overnight cost,
  a life and a private rate; the LP charges the annuity
  `overnight_capcost × CRF(wacc, economic_life)` when `annual_capcost`
  is unset, `wacc` falling back to `simulation.annual_discount_rate`.
  Stage discounting keeps the social rate.  Cases without the fields
  build the same LP.  See
  [docs/methods/investment-economics.md](docs/methods/investment-economics.md).

- **Fixed O&M of expansion candidates (`fixed_om_cost`,
  `Battery.power_fixed_om_cost`).** A \$/unit-year cost of the capacity
  built, charged in the LP with the annuity and the same stage
  discounting, on generators, lines, batteries (energy; power through
  the converter), converters, demands and carrier converters.  Unset
  leaves the LP unchanged.  `gtopt_cost_recovery` reports it as an opex
  component.

- **`gtopt_cost_recovery` tool and investment cases.** Per-project
  revenue, opex, annualised capex, profit and make-whole uplift at the
  marginal prices, each margin split into variable-cost margin,
  capacity rent and failure rent (`--price-blocks`: λ = set cost +
  capacity rent per block; margin earned at failure prices is warned
  about); cases `invest_screening_1b`, `invest_garver_6b`,
  `invest_bat_1b`, `invest_wacc_1b`, `invest_multi_3b` (electrolyser and
  desalination candidates) and the e2e case `invest_wacc_2c`.

- **Operation wear adders on `Commitment` (SSCC maintenance signal in
  the LP).** These are new optional fields, off by default.  With them,
  wear acts on dispatch and expansion, not only on reserve:
  - `startup_wear_cost` [$/start]: the wear part of one start, added to
    the startup column apart from `startup_cost`, also when hot / warm /
    cold tiers are used;
  - `wear_hour_cost` a [$/h] and `wear_load_cost` b [$/MWh]: hourly wear
    `a·u + b·(p − Pmin·u)`.  b may be negative (a low-load penalty); the
    LP builder checks `a + b·(Pmax − Pmin) >= 0`.

  The terms are linear, so they work with a relaxed commitment and with
  capacity expansion.  They are reported as
  `Commitment/startup_wear_cost` and `Commitment/operation_wear_cost`.
  Negative `startup_wear_cost` or `wear_hour_cost` values are rejected.
  Docs: input-data.md (Commitment), formulation §5.15 Costs.

- **gtopt_usage `maintenance`: maintenance counters, a calendar and an
  incremental cost.** Each unit keeps counters per maintenance type (EOH,
  starts, cycles and calendar years, "whichever comes first").  An event
  of type k resets k and every lower type, optionally to a fraction of the
  counter (imperfect maintenance).  EOH counts operating hours weighted
  by load, `a + b·(p − Pmin)/(Pmax − Pmin)` with b of either sign, plus
  Kd·starts, Kf·trips and α·reserve MW·h / Pmax.  Batteries count
  DoD-weighted equivalent full cycles instead.  The counters run against a
  fixed calendar (CSV, or the `outage_fraction` schedule from plp2gtopt)
  and each calendar event is classed early, late or consistent.  Only the
  difference between a run with SSCC and one without is priced, by two
  methods: a rate method (ΔEOH · Σ C/HOM) and an event method (extra
  events, advancement `C·[1 − (1+r)^−Δt]`, replacement energy, terminal
  wear; discount rate 0.06 by default).  The tool reports gross, savings
  and net per unit and technology, and θ per product for both methods.
  Wear factors (`eoh_per_reserve_mwh`, `alpha_reserve`, `service_weights`)
  take per-direction keys (`{"cpf": {"up": a, "dn": b}}` or `"cpf_up"`;
  flat per-service values still work) and θ is reported per technology,
  service and direction (the six SSCC products) in `theta` and
  `maintenance`.  Docs: scripts/gtopt_usage.md.

- **Per-service reserve costs on one unit (SSCC), guard against negative
  costs.** A unit that offers CPF, CSF and CTF at different costs uses one
  `ReserveProvision` per service with `shared_headroom: true`: each
  service keeps its own `urcost` / `drcost` and the services share one
  headroom pair `p + Σ r_up ≤ Pmax·u`, `p − Σ r_dn ≥ Pmin·u`. New tests
  show the zone prices then differ exactly by the cost gap. A negative
  `urcost` / `drcost` is now rejected by `validate_planning` and by the
  LP builder (file schedules); no existing case used one. Docs:
  input-data.md (ReserveProvision), formulation §5.9.

- **Usage accounting outputs (`output_usage_metrics`) and the
  `gtopt_usage` post-processor.** With the option on (default off, the LP
  is unchanged) gtopt also writes `Generator/usage_on` (1 when the unit
  generates), `Generator/usage_ramp` (|Δp| between consecutive
  chronological blocks), `Commitment/usage_pmin` and
  `Commitment/usage_at_pmin` (committed at the floor). `gtopt_usage usage
  RUN` turns them into hours, starts, ramp MW, hours at pmin and
  reserve MW·h per unit, and, from per-technology maintenance parameters
  (intervals in EOH / starts / cycles, cost per event, Kf / Kd), into
  equivalent operating hours, maintenance events and cost.
  `gtopt_usage theta BASE SSCC --params P` derives the SSCC wear cost
  θ per technology and service = Δ maintenance cost / reserve MW·h from a
  run without and a run with reserves. Docs: usage.md,
  scripts/gtopt_usage.md.

- **Known SSCC variable costs on `ReserveProvision` (all off by
  default).** `ur/dr_partload_cost` (part-load penalty, $/MW·h),
  `ur/dr_activation_factor` γ ∈ [0, 1] with `ur/dr_activation_cost`
  (deployed-energy cost; up defaults to the generator SRMC, down to 0)
  and `ur/dr_degradation_cost` (per MWh of deployed throughput, BESS).
  The provision column cost becomes `urcost + partload + γ·(activation +
  degradation)`; each term is written separately
  (`ReserveProvision/{up,dn}_{partload,activation,degradation}_cost`,
  $/h) so θ splits into known costs and the derived maintenance delta.
  Negative costs and γ outside [0, 1] are rejected. New accessor
  `GeneratorLP::srmc_at`. Docs: input-data.md, formulation §5.9.

- **Maintenance calendar: `Generator.outage_fraction` and
  `model_options.outage_reserve_mode`.** A per-(stage, block) fraction
  `f` ∈ [0, 1] of the unit in maintenance scales `pmin` / `pmax` (and
  the expansion capacity row) by `1 − f`, kept apart from derates and
  entry / retirement; the applied value is written as
  `Generator/outage_fraction`. `outage_reserve_mode`: `none` (default,
  only the headroom shrinks), `proportional` (`urmax` / `drmax` scaled by
  `1 − f`) or `exclude` (no reserve in a block with `f > 0`). Unset =
  the previous model. `plp2gtopt --mance-split {off,auto,xlsm}` (default
  `off`) moves `plpmance.dat` maintenance derates into this schedule:
  `auto` uses a heuristic on thermal centrals, `xlsm` takes the
  maintained centrals from the PLP workbook (`--mance-xlsm FILE`).
  Docs: input-data.md (Generator), planning-options.md, formulation.

- **Radial lines: one-way and dead-end detection
  (`model_options.line_direction_mode`, `Line.flow_direction`).** The
  bridges of the transport graph (every line ever active, DC links and
  candidates included) are classified from the injection signs on each
  side: one-way `ab` / `ba` (toward a load-only side, away from a
  generation-only side), dead end (nothing, or the same sign, behind the
  line) or both. `structural` drops the impossible direction of one-way
  lines (reverse flow / loss / segment columns; one-sided
  `tangent_signed_flow`) and does not build dead-end lines; lines in
  user constraints or line commitments stay untouched. `report` only
  logs the classification. `Line.flow_direction = ab | ba | both | auto`
  pins or opts out per line. Default `off`: the LP is unchanged.
  `gtopt_check_topology --directions` previews the classification.

- **`plp2gtopt`, `sddp2gtopt`, `plexos2gtopt --results`: import the
  source tool's solution as a gtopt output directory.** The output uses
  the same layout as a gtopt run: Parquet files with the same names,
  columns, uids and scenario / stage / block indexing, zstd by default,
  plus `solution.csv`, `solver_status.json` and `planning.json`.
  Existing readers load it unchanged.
  - Imported results: generation, served and unserved demand, LMPs,
    line flows, reservoir volumes and water values, turbined and spilled
    water, and battery operation.
  - Elements that cannot be matched are reported as warnings.
  - Output goes to `<out>/results_<tool>`; `--results-only` skips the
    conversion of the inputs.

- **`gtopt_compare_runs`: compare two gtopt output directories.** It
  reports the objective, every stream and the top differing elements,
  and lists the elements found in only one run.
  - Elements are aligned by name and by scenario / stage / block
    position.
  - Generation is summed by technology, and reservoir end-of-stage
    volumes are compared stage by stage.
  - Reports can be written as CSV, JSON and plots.
  - Tolerances are set with `--abs-tol` / `--rel-tol`; the exit code is
    1 when a stream is beyond tolerance.
  - `plexos2gtopt.compare_with_plexos` now builds on it, with a new
    `--run-diff` flag.

  See
  [docs/scripts/gtopt_compare_runs.md](docs/scripts/gtopt_compare_runs.md).

- **`gtopt2plp`, `gtopt2sddp`, `gtopt2plexos`: export a gtopt case and
  its results to PLP, PSR SDDP and PLEXOS formats.** Inputs are written in
  the layouts `plp2gtopt`, `sddp2gtopt` and `plexos2gtopt` read back;
  `--results DIR` also writes a solved run as the tool's own outputs
  (PLP `plpcen`/`plpbar`/`plplin`/`plpemb`/`plpess` CSVs, PSR graf CSVs,
  PLEXOS solution tables read by `plexos_solution`). Whatever the
  target format cannot hold (merged demands per bus,
  intra-stage variation, turbine flow capacity, battery `eini`, user
  constraints, ...) is reported as a warning and in
  `gtopt2plp.json` / `gtopt2sddp.json`; `--strict` turns warnings into
  exit code 2. `gtopt2plp` prints the `plp2gtopt` flags (`-y`, `-p`,
  `-d`) and the `gtopt --set` overrides that make the read-back case
  solve like the original. New shared helpers:
  `gtopt_shared.case_reader` (field values at full scenario x block
  resolution, inline or from tables), `gtopt_shared.results_reader` and
  `gtopt_shared.case_compare`
  (name-independent comparison of two plannings). See
  [docs/scripts/gtopt2plp.md](docs/scripts/gtopt2plp.md),
  [docs/scripts/gtopt2sddp.md](docs/scripts/gtopt2sddp.md) and
  [docs/scripts/gtopt2plexos.md](docs/scripts/gtopt2plexos.md).

- **`dlr2gtopt` / `re2gtopt`: one `--weather-source {explorador,open-meteo}`
  option for `history`**, through a weather layer both tools share
  (`gtopt_shared/weather_source.py`). `explorador` is the Explorador
  Eólico WRF 1 km hindcast (2010 or 2015); `open-meteo` is the Open-Meteo
  archive (ERA5 from 1940, ECMWF IFS from 2017). Years outside a source
  fail unless `--climatology calendar` (replay the source year on the same
  local month/day/hour) or `month-hour` (per month × hour statistic) is
  set. Each output gets a `.provenance.json`. Without the option the
  previous default is unchanged. The free Open-Meteo API is
  non-commercial only (`--api-key` / `--base-url` for commercial use).
  A third source, `explorador-solar`, reads the Explorador Solar
  (2004–2016): the hourly series (needs the site's download-profile
  declaration, `--explorador-solar-profile`, no default) or the
  month × hour means (`--explorador-solar-mode aggregate`). The hourly
  file is parsed in its real layout (metadata and variable table to the
  provenance; `difh` as DHI); its stamps were fitted as fixed UTC−4,
  centred on the hour (`--explorador-solar-label`), and its wind height
  is 5.5 m as documented by the site's SOLEVAPP report
  (`--explorador-solar-wind-height`). With no wind direction,
  `dlr2gtopt history` needs an explicit attack angle (45° study value,
  0° conservative variant, `--perpendicular-wind` 90°), or
  `--wind-angle-source explorador-eolico`: the angle per span and local
  month × hour from the Explorador Eólico WRF dominant direction
  (speed-weighted modal 22.5° sector), a rating parameter only.

- **`re2gtopt`: wind and PV plant profiles on the DLR typical year.**
  A new script turns weather into hourly output per plant and writes
  gtopt `GeneratorProfile` schedules, using the same historical hours
  that `dlr2gtopt typical-year` picks for the line ratings.
  - Weather: Explorador Eólico recon (10–140 m, the DLR grid and
    stencil) and ERA5 (Open-Meteo).
  - Wind model: density normalisation, OEDB or generic power curves,
    farm smoothing, wake, a soft cut-out and an explicit max-output
    cap (default 0.95).
  - PV model (pvlib): DIRINT, Perez, single-axis tracking with
    backtracking, Faiman cell temperature, soiling and DC/AC clipping.
  - Each plant's equipment is sized to reproduce its reported Pmax,
    with a per-plant peak check.
  - `inventory`: plant location and equipment from the CEN Infotécnica
    API. `fetch-cen`: hourly generation, curtailment and forecasts from
    CEN public files, cached and never committed.
  - `calibrate`: fits on observed output by scalar, empirical curve or
    quantile map. Curtailment is treated as censoring, so the profile
    is *potential* generation. Includes leave-one-year-out validation.
  - `typical`: the default `--case mean` preserves the long-term
    monthly energy. P90 and other quantiles are energy-yield cases.
  - `to-blocks` / `repeat`: use dlr2gtopt's own hour->block mapping.
    `--block-stat dlr-hour --cf-history` takes each block's CF at the
    DLR block's exact historical hour.
  - It reads the DLR provenance columns (blend partner, knn members)
    and the same `--timezone` / `--dst` calendar as dlr2gtopt.
  - Generic defaults for single plants: no farm smoothing (`ninja` stays
    available for fleets), and a PV DC/AC ratio by commissioning year
    (1.05 to 2015, 1.2 for 2016–2019, 1.3 from 2020; overridable).
  - Literature, defaults and data licences:
    `scripts/re2gtopt/README.md`.

- **Point-sampled stages** (`Stage.sampling = "point"`, `Block.time`,
  `Stage.period_hours`, `Stage.periodic`): block values are samples at
  node times and block durations are quadrature weights; a stage can
  sample one typical day or week that repeats; the intra-period
  couplings wrap around the period where an option asks for it
  (`Commitment.cycle = "stage"`, `model_options.periodic_storage`).  A
  generic cell partition counts
  min up / down times, commitment periods and daily-cycle windows on the
  quadrature cells.  See
  [Typical-week sampling](docs/methods/typical-week-sampling.md).

- **Storage integration rules on point stages**
  (`model_options.storage_integration`,
  `reservoir_storage_integration`, `battery_storage_integration`,
  per-element `storage_integration`): `block` (alias `cc` /
  `clenshaw_curtis`: the Clenshaw–Curtis weights on a Chebyshev grid),
  `trapezoid`, `lg4` / `lg6`, `lg4_pos` / `lg6_pos`.  Built-in defaults:
  `lg4_pos` for reservoirs, `block` for other storages; `plexos2gtopt`
  and `tcheby2gtopt` write `cc` (`--point-storage-integration`).

- **Storages on periodic stages** (`model_options.periodic_storage`,
  default `false`): a `daily_cycle` storage starts every periodic stage
  at a free level and closes on itself; a state storage (reservoir, LNG
  tank, a battery with `daily_cycle = false`) runs ONE real cycle and
  its stage-end state is `efin = s + n·(x_last − s)` (`cycle_scale` row,
  `n = duration / period_hours`), with the bounds checked on the first
  and the ⌈n⌉-th repetition (`cycle_shift` rows).  External terms in the
  storage balance (VolumeRight, LNG fuel, AllowancePool, EmissionSource)
  use the same one-cycle time scale.  Off: the LP is unchanged.

- **Cyclic line commitment** (`LineCommitment.cycle = "stage"`, default
  `"none"`, mirrors `Commitment.cycle`): the breaker transition at the
  first block wraps to the last block, min up / down windows and the
  start-up tier walk wrap around the stage on real time steps, start /
  shut-down costs are paid `duration / period_hours` times, and
  `initial_status` / `initial_hours` are ignored (validation warning).

- **`model_options.prev_stage_link = "period"`**: a user-constraint
  `<attr>_prev` term at the first block of a periodic stage (typical day /
  week, ≥ 2 blocks) reads the last block of the same stage — the period
  wraps; other stages behave as under `"stage"` (the default, unchanged).

- **Validation warning for contradictory storage flags**: a storage
  whose resolved `daily_cycle` and `use_state_variable` are both true
  (e.g. a Battery that sets only `use_state_variable: true`, its
  `daily_cycle` defaulting to true) is cyclic and the state request has
  no effect; the warning asks for `daily_cycle: false`.  Defaults and the
  LP are unchanged.

- **`plexos2gtopt` AEMO ISP expansion storage modes**:
  `--battery-state-hours H` (default `inf`, all cyclic as before) writes
  batteries of at least H hours (PHES, long-duration BESS) as state
  storages; `--periodic-storage` sets `model_options.periodic_storage`;
  `--rep-day-periodic` writes hourly representative days with
  `period_hours = 24`.  All off by default (unchanged output).

- **Typical-week sampling in `plexos2gtopt`**: Chebyshev weeks and days,
  uniform and point weeks, a Wednesday-noon window and the
  `--ramp-refine` sunrise / sunset refinement.

- **`tcheby2gtopt`** (`python -m tcheby2gtopt`): Chebyshev case
  converter and the `cheby_small` case library, with per-unit
  commitment-period classes on point stages.

- **Power-based unit commitment** (`model_options.uc_formulation =
  "power_based"`, per unit `Commitment.uc_formulation`; Morales-España,
  Gentile & Ramos 2015): power at block boundaries, trapezoid block
  energy, exact ramps, start-up / shut-down trajectories
  (`startup_trajectory`, `shutdown_trajectory`, `trajectory_step`) and
  ramp-capability reserves.  `cucdata2gtopt` can write it.

- **Commitment grids**: `Commitment.commitment_grid`,
  `Block.commitment_cell` and `Commitment.ramp_allowance` (`boundary`
  by default: only ramp rows that cross a commitment-period boundary get
  the start-up / shut-down allowance; `period` restores the looser form)
  on block and point stages; backward interval-slope ramps on point
  stages.

- **`model_options.prev_stage_link`** (`stage` default, `none`): what a
  user-constraint `<attr>_prev` term reads at the first block of a stage.

- **Gas network and LNG terminals in PAMPL**: user constraints can
  reference gas nodes, pipes, compressors, supplies, demands and LNG
  terminals.

- **`lp_matrix_options.pin_logic_rows`** (bool, default `false`) and
  `SparseRow::pin_scale`, the row-side counterpart of
  `SparseCol::pin_scale`.  With the option on, pure commitment-logic
  rows (Commitment and LineCommitment transition, exclusion, start-up
  tier and window, max / min starts; Converter charge / discharge
  exclusivity; Plant commit with unit coefficients / unique: all ±1
  rows) keep row factor 1 under `row_max`, `ruiz` and the incremental
  `add_row` / `add_rows` normalisation; column scales still apply and
  the rows still enter Ruiz's column norms.  Physical duals are
  unchanged.  Min up / down rows are never pinned: their aggregated
  form carries the window length (UT · startup), and pinning it widened
  uc_small's matrix range from 80 to 160.  Off by default: it left
  kappa unchanged on every benchmark case and slowed a 39-bus
  unit-commitment MIP by orders of magnitude.

- **`solver_options.accept_optimal_infeas`** (bool, default `true`).
  A CPLEX LP that ends `CPX_STAT_OPTIMAL_INFEAS` (5, optimal with
  unscaled infeasibilities) is accepted as optimal, with one warning per
  solve giving the max unscaled primal and dual infeasibility, instead of
  running the barrier -> dual -> primal fallback cycle (whose
  presolve-off attempts stalled or ended in a numerical "infeasible" on
  large real-system daily LPs). `false` restores the former rejection.
  Also under `--set`, per SDDP pass and in `monolithic_options`. Other
  solvers ignore it.

- **Fallback cycle logging.** Every algorithm-fallback cycle
  (`max_fallbacks`) now logs one WARN line listing each attempt's
  algorithm and native solver status (code and name, new
  `SolverBackend::raw_status()`, plugin ABI 18) and the outcome; the
  per-attempt `resolve` lines were DEBUG only, so a monolithic run's
  failing attempts were invisible.

- **Relative zero-impedance floor**
  (`model_options.tiny_reactance_rel_threshold`,
  default `0.01`). A line is a zero-impedance tie when `|X/V²|` is below
  `max(dc_line_reactance_threshold, 0.01 × median |X/V²|)`. The absolute
  `1e-6` floor missed the PLEXOS `X = 1e-4` p.u. generator-connection
  placeholders, which sit exactly at `x = 1e-6`. On a large
  PLEXOS-derived daily case it ties 44 lines instead of 1, and the x_τ
  spread drops about fivefold.
  `0` restores the absolute floor. The effective floor is written back
  into `dc_line_reactance_threshold`, so every consumer uses it.

- **Lossless ties** (`model_options.tie_line_losses`, default `false`). A
  zero-impedance tie gets no loss columns or rows. `true` keeps the
  legacy tie loss model.

- **Ordered-fill bound on PWL loss segments**
  (`model_options.loss_segment_bound`, default `true`). Each segment column
  is capped at `min(w_k, max(0, tmax − b_{k−1}))`. This is a valid
  tightening cut that only bites when the segments reach past the flow
  cap: a `loss_envelope` above `tmax` used to leave the last segment
  unbounded. It limits non-physical loss inflation; it does not fix
  arbitrage. `false` restores the width-only bounds.

- **`solver_options.deterministic_parallel`** (bool, default unset =
  opportunistic, the former behaviour). `true` runs CPLEX in
  deterministic parallel mode (`CPX_PARAM_PARALLELMODE = 1`): the same
  LP gives the same basis, duals and reduced costs whatever the machine
  load. Also under `--set`, per SDDP pass and in `monolithic_options`.
  The e2e golden tests (`run_gtopt.cmake`) now set it: under a loaded
  `ctest -j20` CPLEX run, the opportunistic barrier + crossover ended
  `exp_bat_4b_24` (a dual-degenerate LP) on another optimal basis in ~1
  run of 15, failing its `Demand/load_cost` and
  `Generator/generation_cost` reduced-cost goldens.

- **Numerical-stability monitor.** Tests that fail when a change worsens
  the scaling or conditioning of the LP (docs/numerical-stability.md):
  - `test_numerical_stability.cpp`: six canonical cases (Kirchhoff
    network, battery, hydro, piecewise losses, UC with ramps, capacity
    expansion). Matrix / objective / RHS / bound ranges per case, no
    tiny or huge matrix entries, default scaling never wider than
    `--no-scale`, and per-solver kappa baselines (HiGHS, CPLEX).
  - `gtopt_check_output --numerics`: runs a case, dumps its LPs and
    checks kappa, SDDP kappa growth and cut-coefficient range, the LP
    ranges, cell status and solver numerical warnings against
    `integration_test/numerics/numerical_stability_baselines.json`;
    `--update-baselines` rewrites it, `--top N` lists the entries that
    drive the matrix range.  CTest label `numstab` (three small cases,
    default set); a large external case runs with
    `GTOPT_NUMERICS_TESTS=ON` and `GTOPT_CASES_DIR`.

- **Dynamic line rating (DLR) through critical spans.** A line can now
  carry a `dlr` object with one or more critical spans (one
  representative span is enough). Each span has a per-block weather
  forecast: ambient temperature, wind speed and direction, and global
  horizontal solar irradiance. For every block gtopt computes the span's
  ampacity with the IEEE Std 738 steady-state heat balance, converts it
  to MW and limits the line flow by it. The weather is input data, so
  the model stays linear.
  - **PLEXOS line limits.** New optional per-block line fields
    `max_flow` / `min_flow` (aliases of `tmax_ab` / `-tmax_ba`),
    `max_rating` / `min_rating`, `overload_max_rating` /
    `overload_min_rating` (the hard cap when the band is priced),
    `outage_max_rating` / `outage_min_rating` with `units_out`
    (maintenance derate), and `limit_penalty` (alias of
    `overload_penalty`). `min_*` are signed (≤ 0), as in PLEXOS.
  - **Limit causes.** `conductor_rating_ab/ba` (replaced by DLR),
    `equipment_rating_ab/ba` (TTCC, CCSS, wave trap, breaker) and
    `security_limit_ab/ba` (stability, N-1). These follow the CEN ERST
    causes.
  - **Combining the limits.** Every field is optional: unset means no
    limit, NaN cells are unset, and an unset B→A field never copies A→B.
    The limit is the min over the set fields, carried by one bound or row
    per direction. The binding part's dual goes to
    `Line/<part>{p,n}_dual`. Every field is also a PAMPL parameter.
  - `dlr.limit_mode` / `model_options.dlr_limit_mode`: `replace` or
    `min`. `replace` makes the DLR rating replace `conductor_rating_*`
    (without one, `max_rating`) and `tmax_normal`. `min` uses
    `min(static, rating)`. When unset, the mode is `replace` with a
    conductor rating and `min` otherwise, so existing cases are
    unchanged. Flow, outage, equipment and security limits always apply.
  - The DLR rating follows `line_thermal_limit_mode` like `tmax`:
    `|f| ≤ T` (`flow`), `|f| + a·ℓ ≤ T` (`sending`), `|f| + ℓ ≤ T`
    (`full`), in both directions, both span modes and the emergency
    tier. New tests pin this. When you audit a run, `Line/loss_sol`
    already holds the total loss (`lossp + lossn`). Do not add
    `Line/lossn_sol` to it.
  - `span_mode = "min"` (default) applies the minimum over the spans
    wherever `tmax` applies today. `"rows"` adds one limit row per span
    and block instead, and drops the rows of spans that cannot bind.
    Both give the same optimum.
  - `tmax_conductor_emergency` adds an emergency rating: above the
    normal rating the flow pays `overload_penalty`, up to the emergency
    rating.
  - A precomputed per-span MW schedule (`rating`) can replace the
    weather.
  - Every behaviour is an option: `model_options.use_line_dlr` (default
    `true`; `false` ignores every `dlr` block for static-vs-DLR runs),
    `dlr.use_emergency`, `dlr.safety_factor`, `dlr.v_pu`,
    `dlr.power_factor`, the low-wind rule (`low_wind_speed`, default
    0.5 m/s, and `low_wind_angle`, default 45°) and `dlr.solar_mode`
    (`ghi`, the default, uses the irradiance as absorbed flux `α·S·D`;
    `none` ignores the sun). The conductor resistance can be given as
    `r25`/`r75` or as `r20` + `alpha_r` + `ac_factor`.
  - The overload slack of every line (`overload_penalty` band) is now
    bounded: `overload_slack_bound = "thermal"` (default) caps it at
    `min(hard − normal, max_overload_ratio × normal)` — on DLR lines the
    IEEE 738 emergency minus normal rating, the conductor's thermal
    headroom. `"ratio"` uses `max_overload_ratio × normal`, and
    `"unbounded"` keeps the old open slack. `max_overload_ratio`
    defaults to 1.5 (flow ≤ 2.5 × normal), well above reported DLR gains
    (DOE SGDP 2014: +10–25 %; up to ~40 % at windy sites, 50–72 %
    outliers; EPRI 2025: DLR below static 30–40 % of the time). Both
    options can be set per line and in `model_options`. The span duals
    stay well defined when the flow sits exactly at the emergency
    rating.
  - New outputs: `Line/dlr_rating_sol`, `Line/critical_span_sol` and
    `Line/span_thermal_dual` (the value of one more MW of rating on each
    span).
  - The span selection method is Matus, Saez, Favley, Suazo-Martinez,
    Moya, Jimenez-Estevez, Palma-Behnke, Olguin and Jorquera,
    "Identification of Critical Spans for Monitoring Systems in Dynamic
    Thermal Rating", IEEE Trans. Power Delivery 27(2):1002–1009, 2012,
    DOI 10.1109/TPWRD.2012.2185254 (open access: [ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating),
    [PDF (Universidad de
    Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf)).
    Selecting the spans is done outside
    gtopt. The ampacity follows IEEE Std 738-2012.
  - The input reference now also documents the existing Line fields
    `tmax_normal_ab` / `tmax_normal_ba`, `overload_penalty`,
    `in_service` and `enforce_level`.

- **`dlr2gtopt`: dynamic line rating inputs.** A new script builds the
  `dlr` object of a gtopt Line. It goes from tower coordinates to spans,
  per-span hourly weather, the IEEE 738 ampacity and the critical spans
  of Matus et al. (IEEE TPWRD 2012), then writes the per-block weather
  or rating schedules.
  - Tower sources: the CEN Infotécnica structure lists, OpenStreetMap,
    or a CSV/KML file.
  - Weather sources: the Explorador Eólico 1 km WRF hindcast,
    interpolated to each span (bilinear in space, log or power law in
    height, direction through u/v), Open-Meteo forecasts, or ECMWF
    open data.
  - `critical-spans` always writes the full ρ(n) curve, with the
    equidistant benchmark.
  - Every choice is an option, and downloads are cached and polite. See
    `scripts/dlr2gtopt/README.md` for the data licences.

- **`gtopt_check_cases` flags unserved energy.** After `--solve`, the
  demand failure (`Demand/fail_sol`) is summed per case (MWh, blocks
  with shedding, peak MW) and reported as a warning; `--fail-on-unserved`
  or a catalog entry with `"serves_all_load": true` makes it an error.

- **`dlr2gtopt`: typical meteorological years for long-term DLR.**
  Long-term studies have no weather forecast, and gtopt computes each
  critical span's rating itself, so the new subcommands build typical
  **weather** for `Line.dlr`.
  - `history`: a multi-year per-span table. Wind comes from the Explorador
    Eólico 1980-2017 reconstruction (1 km); temperature and GHI from ERA5
    via the Open-Meteo archive, calibrated per span to the WRF 1 km
    month × hour climatology.
  - `typical-year`: an 8760 h typical year of all critical spans, with the
    mean case (TMY month selection by the Finkelstein-Schafer statistic on
    the line rating) and the P90 case (the rating exceeded 90 % of the
    time = the 10th percentile, by analogue hours per month × hour, or a
    real low-rating month). Statistics are taken after the min over spans;
    every hour keeps all spans from one historical hour. It writes the
    month × hour rating statistics, a verification report with
    out-of-sample over/under-estimation, and plots.
  - `to-blocks` maps the typical year to PLP load blocks through
    plp2gtopt's hour→block map (or month × hour bands, or chronological
    blocks), and `repeat` tiles a month template over a 20-year horizon.
    Both write the `Line.dlr` weather schedules (or the `rating` /
    per-line `tmax` profiles).
  - Provenance (`--source-columns on`, the default): typical files
    record the blend partner of month seams (`source_time_2`) and the
    hours averaged by `knn-mean` (`knn_sources`). The blocks table
    records each block's UTC `source_time` and `source_year`, also in
    `--history` mode.
  - Calendar: `--timezone auto` (from the span coordinates) and
    `--dst off` (fixed standard time, UTC−4 for Chile, as PLP `indhor`)
    replace the UTC default. `--utc-offset` stays as an explicit
    override.

- **Line thermal limit with losses.** The new option
  `line_thermal_limit_mode` sets how a line's limit (`tmax_ab` /
  `tmax_ba`, and the installed capacity of expandable lines) treats its
  losses. It can be set per line or in `model_options`; a per-line value
  wins.
  - `flow` (default): only the flow is limited. Results do not change.
  - `full`: adds `flow + loss ≤ tmax` in each direction.
  - `sending`: limits the power leaving the sending bus, which is the
    flow plus the part of the loss charged there (see
    `loss_allocation_mode`).
  - With `sending` or `full`, the normal-rating band (`tmax_normal_ab` /
    `tmax_normal_ba` with `overload_penalty`) also counts the loss: the
    penalty is paid on `flow + loss` (or the sending-end share) above the
    normal rating, for every loss model. Under `flow` the band is
    unchanged.

- **Line limit shadow prices in the output.** `Line/thermalp_dual` and
  `Line/thermaln_dual` hold the duals of the `sending` / `full` limit
  rows, and `Line/capacityp_dual` / `Line/capacityn_dual` the duals of
  the installed-capacity rows of expandable lines, in $/MWh. Under
  `sending` / `full` the congestion rent of a full line moves from
  `flow_cost` to `thermalp_dual` / `thermaln_dual`.

- Commitment option `transition_integrality` (`auto` / `continuous` /
  `binary`), in `model_options` and per `Commitment` (the per-unit value
  wins): integrality of startup / shutdown.  `auto` (default) = binary.
  See `docs/unit-commitment.md` §4.1.

- Commitment option `startup_tier_integrality` (`continuous` /
  `integer`, `model_options` or per `Commitment`): integrality of the
  hot / warm / cold start selectors.  Default `continuous` (the tier
  rows are totally unimodular once startup is integral).

- `gtopt --solvers` shows, for each plugin, its path, build-id and
  build tag, and for each solver the compiled and run time library
  versions and the path of the solver library actually loaded.

- **`run_gtopt` dashboard and plain mode.**
  - `--ui {auto,tui,plain}` (`--no-tui` / `--plain` = `plain`): the
    live dashboard on a terminal, line-oriented output for CI, pipes
    and editors.  `--no-color` (or `NO_COLOR`) now works, and `--ascii`
    (or `GTOPT_TUI_ASCII=1`, automatic on non-UTF-8 locales) draws the
    dashboard with ASCII characters only.
  - SDDP progress shows the gap against `convergence_tol`, the phase
    being solved and an ETA; objective values use SI suffixes; the log
    panel colours lines by level and folds repeats; a compact layout is
    used below 100 columns or 40 rows; `o` shows where the run's files
    are.
  - When gtopt ends, the last frame stays on screen with a summary and
    a banner that reflects the real outcome (converged, not converged,
    stopped, failed or killed), the output, log and status paths, and,
    after an infeasibility, the error LP files with the
    `gtopt_check_lp` command to analyse them.
  - Plain mode prints one line per SDDP iteration and a heartbeat every
    30 s.
  - `--fail-on-not-converged` exits with 4 when gtopt succeeded but SDDP
    did not converge.
  - `--attach` without an argument attaches to the only live run.
  - `--list-checks` prints each check with its stage and default.
  - `--solver NAME` is forwarded to gtopt; the conversion output flag
    is now `--convert-dir` (`-o` / `--output-dir` still work).
  - What gtopt prints on its own stdout / stderr is saved under
    `<output>/logs/` and shown when a run fails.
  - Ctrl-C asks for a graceful stop first, then terminates, then kills.

  See `docs/scripts-guide.md`, "run_gtopt".

- **New solver options `barrier_solver`, `mip_lp_algorithm` and
  `mip_heuristic_effort`**, settable in `solver_options`,
  `sddp_options.forward_solver_options` / `backward_solver_options`,
  `monolithic_options.solver_options` and with `--set`.
  `barrier_solver` (`auto`, `ipx`, `hipo`; HiGHS) picks the
  interior-point code of `algorithm: barrier` and of a HiGHS MIP's IPM
  fallback; `auto` is the previous behaviour, and `ipx` restores the
  serial IPX on a HiGHS built with HiPO. `mip_lp_algorithm`
  (`default`, `primal`, `dual`, `barrier`) sets the MIP root LP
  algorithm (HiGHS `mip_lp_solver`, CPLEX `StartAlgorithm`);
  `mip_heuristic_effort` (0-1, HiGHS) the share of MIP effort spent in
  heuristics. All three are unset by default, which keeps each
  solver's own default.

- **Cascade levels take their own solver options**:
  `cascade_options.level_array.N.sddp_options.forward_solver_options`
  and `backward_solver_options` override the optional solver fields
  (tolerances, `mip_gap`, `time_limit`, `barrier_solver`, …) for that
  level.

- **gtopt_check_output reads sealed outputs** (confidential market
  mode).  `--decrypt-key-file FILE` /
  `$GTOPT_DECRYPT_KEY_FILE` (0600, owner-only, no symlink; never the key
  itself) decrypts `*.gtseal` tables and a sealed `planning.json` in
  memory only (role `output:<rel>` checked, Parquet / Arrow CSV parsed
  from the buffer, no temp file); a key that is not a recipient is a
  clear error.  Without the key every check whose inputs are plaintext
  still runs and each sealed / omitted stream a check needs is a
  `SKIPPED` WARNING with the files and the reason; the negative-dual
  attribution counts the cells a sealed stream could decide as
  `unattributed (sealed inputs)`.  In confidential mode no value read
  from a sealed price-revealing file is printed or written in the clear
  (those checks are redacted), and under `encrypt_outputs` the summary
  JSON is sealed to the run's recipients (else a redacted summary).
  `run_gtopt` forwards the key FILE given to gtopt (`-- --decrypt-key-file
  F` or `$GTOPT_DECRYPT_KEY_FILE`) to its check_output post-check.
  Plaintext runs are read exactly as before
  ([docs](docs/scripts-guide.md#sealed-outputs-confidential-market-mode)).
  Under `encrypt_outputs` no dual value and no per-bus
  LMP is shown in plaintext: the negative-dual report gives the mean LMP
  over the negative bus-hours and the system mean, counts, shares and
  bus names; binding reserve zones / user constraints are named only.

- **plexos2gtopt `--source-profile {auto,cen,none}`**
  ([docs](docs/scripts/plexos2gtopt.md#source-profile---source-profile-autocennone)).
  The converter recognises a CEN (Chile) PLEXOS PCP bundle (the
  `DBSEN_PRGDIARIO.xml` database or a `PRGdia_*` Model), logs the
  evidence and applies the CEN corrections as option defaults: soft caps
  on the lines PLEXOS never enforces (`--el0-lines extended`), the CEN
  line-lift table shipped as package data (`--plexos-line-lifts`),
  signed-flow line losses with the centered secant shape and native
  reserves in place of the PLEXOS
  reserve user constraints.  Bundles from other systems convert exactly
  as before; explicit flags win; `--legacy-profile cen` (the
  PLEXOS-faithful mode) wins over the profile and is unchanged.  The
  provenance sidecar records the resolved profile and the corrections
  applied.

- **plexos2gtopt reports the PLEXOS line-loss model.**  Each conversion
  now reads the loss settings of the PLEXOS `Transmission` object
  (`Losses Enabled`, `Loss Method` — Auto / Piecewise Linear / Conic /
  Successive MLF / Single-pass GPF —, `Max Loss Tranches`, loss
  tolerance and iterations), logs them next to the gtopt
  `line_losses_mode` with what the difference means for prices (a
  warning when they differ: e.g. PLEXOS fixes losses from a first pass
  while gtopt's piecewise losses are endogenous), and records both in
  the provenance sidecar (`plexos_loss_model`).  The LP is unchanged.

- **plexos2gtopt `--reserves {keep,off}`** (default `keep`, unchanged).
  `off` is a diagnostic for cases that must at least solve while their
  reserve formulation is under review: it removes the reserve and
  inertia zones and provisions and the battery reserve fields, removes
  the reserve terms from the user constraints (provisions fixed at 0, so
  a "generation + provision <= cap" row keeps its generation limit) and
  drops the rows left with no element term (the reserve requirements).
  What was removed is listed in the provenance sidecar (`reserves`).

- **Per-day reserve-market books** (`ReserveMarket` offers, capacities and
  pivotal flags take an optional `day`;
  `reserve_market_options.offer_time_scope`, default ON; [docs](docs/reserve-market.md#per-day-books-day)).
  A multi-day horizon (e.g. a PCP week) clears a different offer book on
  each auction day; a row without `day` applies to every day (unchanged
  behaviour).  Scoped offers get their cost, bound and priority-cut term
  only in the hours of their day; RSI3, caps and the audit use the
  offers in scope.  `offer_time_scope: false` ignores every `day`.

- **gtopt 1.3.0 User Manual.**  `docs/manual/` assembles the user guides
  into one PDF: `manual.toml` maps chapters to guides or guide sections,
  `build_manual.py` turns them into a single LaTeX document (pandoc,
  tectonic), keeps the links between included guides inside the PDF and
  points the others at the repository.  `build_manual.py --check` also
  lints the public text (host names, home paths, private repository
  names, tracker issue numbers) and reports links to anchors that do
  not exist.  The mathematical formulation is linked, not included.
  See [docs/manual/README.md](docs/manual/README.md).

- **Mathematical formulation brought up to date.**  Notation for the new
  elements (loss segments, carrier nodes, converters and storages,
  plants, user decision variables, daily cycle windows, reserve
  provision bounds, right bound rules), the loss-mode table and the
  default piecewise loss model, storage bounds and the cycle limit, UC
  ramp allowances, user-constraint scopes, objective reporting and row
  equilibration; the constraint summary follows the white paper
  numbering (C1-C61) and adds C62-C80.  See
  [docs/formulation/mathematical-formulation.md](docs/formulation/mathematical-formulation.md).

- **White paper updated for 1.3.0.**  Distribution networks
  (LinDistFlow), the AC validation of linear plans, dynamic line
  ratings, the centered loss PWL, the reserve market, LNG spot cargoes
  and send-out limits, emission windows, investment economics, the
  security and certification architecture and the new converters.  The
  benchmark and loss-accuracy tables are restated from HiGHS 1.16 runs;
  the few commercial-solver results that remain are labelled as such.
  See [docs/white_paper/](docs/white_paper/README.md).

- **LP fingerprint goldens.**  `integration_test/fingerprints/cases.json`
  lists public in-repo cases (IEEE 4/9/14-bus, `c0`, a battery case, a
  three-phase SDDP case and a unit-commitment case);
  `tools/fingerprint_goldens.py` builds each with `gtopt --lp-only` and
  compares every (scene, phase) fingerprint with the committed golden.
  Level 1 (structure) runs in CTest as `fingerprint_golden_<case>`
  (label `fingerprint`); level 2 (value digests, naming the changed
  element) is a longer maintainer check.  `fingerprint_goldens.py update
  [CASE]` regenerates them.  See
  [docs/lp-fingerprint.md](docs/lp-fingerprint.md).

### Changed

- **Integer columns are int32 everywhere.**  Integer columns of the
  Parquet / CSV outputs (uids, indices, counters, reserve-market bands
  and days) are written as int32 instead of int64, and CSV number
  columns are int32 or float64, never int64; an integral value beyond
  the int32 range is written as float64.  On input, integer columns of
  any width (int8 to int64, signed or unsigned) are cast to int32 once,
  when the file is read: a uid, scenario, stage or block value outside
  the int32 range is an error naming the file, column, row and value,
  and a value column that does not fit is read as float64.  The Python
  converters write int32 integer columns too.  Readers that expected
  int64 output columns must accept int32.

- **Cascade cut seal: fast `file` digest by default
  (`integrity_options.cascade_cut_seal_digest`).**  The level-to-level
  cut file is now sealed with a keyed BLAKE2b over its exact bytes,
  kept in a 0600 `<file>.seal` sidecar (kind, run id, size, MAC) and
  checked before the file is parsed: every byte (header, pages, footer)
  is covered and the check of 20 000 cuts × 50 coefficients drops from
  seconds to milliseconds.  The previous row digest + HMAC in the Parquet
  metadata stays reachable as `cascade_cut_seal_digest = rows`; a file of
  another or an unknown digest kind is refused.  New
  `integrity_options.cut_page_checksum` (default on): Parquet page CRC32
  on the cut files, verified on load and reported as a CRC mismatch.

- **SDDP stops when the best UB stops improving:
  `sddp_options.stationary_bound` (default `ub_best`).**  The stationary
  stop watched `|ΔUB|` only, so a noisy UB that oscillated without
  improving (a cascade level whose LB sits above the UB because of
  boundary cuts from another system, the UB moving ~0.4 % per window)
  iterated for hours.  `ub_best` tracks the best (minimum) UB seen so far
  and stops when it has not improved by more than `stationary_tol`
  (relative) over `stationary_window` iterations:
  `(best_ub[i−w] − best_ub[i]) / max(|best_ub[i−w]|, 1e-10) < tol`.  It
  ignores the LB and the gap sign.  Other modes: `ub` (the previous
  `|ΔUB|` rule), `lb` (LB stall,
  `lb_change = |LB[i] − LB[i−w]| / max(|LB[i−w]|, 1e-10)`), `either`
  (UB or LB), `both`, `off` (no stationary stop; `convergence_tol`
  decides).  The gap ceiling / floor, own-iteration window and
  `min_iterations` gates are unchanged.  Logs name what stalled (`UB best
  not improving`, `Δbest_UB=` / `ΔLB=` in the iteration line, the stop
  reason and the cascade level summary).  Per level:
  `cascade_options.level_array.N.sddp_options.stationary_bound`.

- **plp2gtopt: generated cases default to `line_losses_pwl = centered`
  with K = 8 (4 per direction)** on every lossy line
  (`--line-losses-pwl`, new; `--loss-tangents` default `double` → `8`;
  `--single-tramo-segments` default `4` → `8`, so `Num.Tramos = 1` lines
  get the same K).  K always counts pieces in total over the signed
  range; `--single-tramo-segments K` is written as ⌈K/2⌉ under the
  per-direction modes (`piecewise`, `bidirectional`, `adaptive`), so an
  explicit value there now means total, not per direction.  The previous
  LP is `--line-losses-pwl tangent --loss-tangents double
  --single-tramo-segments 4`.  The shape is emitted only under
  `tangent_signed_flow`.

- **Arrow/Parquet pin moved 24.0.0 → 26.0.1 (C++ and pyarrow).**
  `tools/dep_audit.lock` now holds 26.0.1, so the configure asks for
  `find_package(Arrow 26)` and refuses 24; `pyarrow>=26,<27` in
  `scripts/` and `guiservice/`.  26.0.1 refuses a Parquet column with an
  unknown codec instead of reading it as uncompressed (GH-53518), caps
  schema nesting depth at 100 (GH-51238) and carries the 25.x Parquet
  decoder overflow / unbounded-allocation fixes.  gtopt now calls the
  `arrow::Result` overload of `FileReader::ReadTable`;
  `parquet_read_table` reports Arrow's reason when a `.parquet` file
  exists but cannot be read.  Hosts need `libarrow-dev=26.0.1-*`
  `libparquet-dev=26.0.1-*` (BUILDING.md).

- **opendss2gtopt: the substation export sink is opt-in.**  The
  `source_export` sink Demand is now added only with `--export-sink`
  (`build_planning(..., export_sink=True)`), implied by a positive
  `--export-cap` or by `--export-price`; by default the converter again writes
  one
  Demand per load and the feeder only imports.  The VAD tooling
  (`vad_decomp`, `vad_layers`, `tools/der_vad_study.py`) turns it on.

- **SDDP notes LB above UB at a stationary stop; opt-in
  `sddp_options.stationary_gap_floor`.**  A negative gap is
  expected when the loaded cuts come from a different system (foreign
  boundary cuts, hot-start cuts from a base before adding a unit).  A
  stationary stop with gap <= −5 % now says so at INFO (`LB above UB by
  X%: expected when the loaded cuts come from a different system`).
  `stationary_gap_floor` (default `-1e30`, off) makes the stop need
  `floor < gap < stationary_gap_ceiling`; e.g. `-0.05` refuses it and
  keeps iterating.

- **`--hot-start` is a real CLI flag and loads cuts.**  The docs
  advertised `--hot-start`, but the flag was never registered, and a
  hot start set in the JSON / `--set` (`cut_recovery_mode`) loaded
  nothing without `--recover`, silently.  `--hot-start` now keeps a
  JSON / `--set` `cut_recovery_mode` (else `replace`) and implies
  cut-only recovery (`recovery_mode = cuts`) unless `--recover` is given;
  `--hot-start --recover=false` keeps the old no-load behaviour.  A hot
  start that ends with recovery off logs a WARNING naming the missing
  flags (docs/methods/sddp.md §5.8).

- **Battery throughput cost `model_options.battery_cost_eps`.**
  Default 0 (off); 0.1 $/MWh recommended to suppress simultaneous
  charge/discharge under negative prices.  A Battery with ε_b > 0 pays
  ε_b·Δ on BOTH its charge and its discharge column (the battery
  analogue of the line `loss_cost_eps`; per-battery override
  `Battery.cost_eps`).  Simultaneous charge + discharge cycling stops
  paying while the bus price stays above −ε_b·(1+η_rt)/(1−η_rt)
  (−0.95 $/MWh at η_rt = 0.81 with ε_b = 0.1) and the zero-cost
  charge/discharge degeneracy is broken.  The default leaves every
  existing LP unchanged; the new e2e case `bat_4b_24_eps` runs
  `bat_4b_24` with 0.1.

- **`--memory-saving` no longer turns on the solver memory mode.**
  It sets only `sddp_options.low_memory_mode`; CPLEX
  `CPX_PARAM_MEMORYEMPHASIS` (`solver_options.memory_emphasis`) stays
  unset unless asked for with
  `--set solver_options.memory_emphasis=true`, as
  docs/planning-options.md already stated.

- **Commitment rows `startup ≤ status` / `shutdown ≤ 1 − status` and the
  option `transition_status_rows`** (added 2026-11-25, unit and line
  commitments).  Why: with binary startup / shutdown
  (`transition_integrality = auto`) they are redundant in a MIP; at
  scale they made the LP degenerate and near-singular (the exclusion row
  is their exact sum, and they were emitted for fixed-status periods
  too: about 70 % of the rows on a large real-system daily case), the
  crossover ended at kappa 1e16 and more, and feasible daily LPs were
  declared infeasible.  Without them the same LP solves with kappa ≈ 2e7.
  `transition_integrality = auto` is binary again (it was continuous
  only while the rows were on), which is exact and is UnitCommitment.jl's
  Gar1962 model; LP relaxations and MIP sizes of commitment cases move
  back to the pre-2026-11-25 values (Hua-Baldick Ex. 2 relaxed price
  820/13 ≈ 63.08 again).  Input files that still set
  `transition_status_rows` (bool or name, in `model_options` or a
  `Commitment`) load; the key is ignored with one warning.

- **Default `kirchhoff_mode` is now `node_angle`** (was `cycle_basis`).
  The B–θ form keeps line switching, candidate lines and topology
  changes local to one row, so their big-M stays small and the rows
  stay sparse.  `cycle_basis` stays selectable with
  `model_options.kirchhoff_mode = "cycle_basis"` or
  `--kirchhoff-mode cycle_basis`.  Duals of the cycle rows become
  per-line KVL duals.  With `auto_scale = false` (`--no-scale`) the
  angle bound `theta_max` is now still derived as Σ tmax·x (it is a
  feasibility bound, not a scale), so node_angle no longer caps line
  flows at the ±2π default on p.u. reactances.

- **`scale_objective` defaults to 1000 for every method again**.  From
  2026-05-10 SDDP and cascade defaulted to 1 while
  monolithic used 1000; now `PlanningOptionsLP::scale_objective()`
  returns 1000 whenever `model_options.scale_objective` is unset, for
  monolithic, SDDP and cascade alike.  `plp2gtopt` writes 1000 by
  default and no longer remaps an explicit 1000 to 1 for sddp/cascade.
  The solution is the same (LB, UB and objective are reported in
  physical units); only the LP coefficients and basis kappa change.
  `--set model_options.scale_objective=1` (or `--scale-objective 1` in
  plp2gtopt) keeps the old SDDP behaviour.

- **`loss_segments` defaults to 4 (was 1).**  With one segment
  every lossy mode falls back to a single secant `R·fmax·|f|/V²`, which
  on IEEE 14 / 118 / 300 with realistic ratings books 2.0-3.3× the AC
  loss of the dispatch (8× the AC-OPF loss on IEEE 300 without ratings).
  Four uniform secants bring it to 1.0-1.2× and the LMP error against
  the AC-OPF to 0.2-0.4 % MAPE (1.1 % on IEEE 300), for about 3 rows and
  9 columns per line-block more.  To get the old LP back, set
  `"loss_segments": 1` in `model_options` (or on the line), or pass
  `--set model_options.loss_segments=1`.  Results of cases with lossy
  lines and no `loss_segments` change (the `cheby_small/losses` golden:
  626454.116 → 626413.546, a smaller and more accurate loss).
  Measurement:
  [docs/methods/line-loss-accuracy.md](docs/methods/line-loss-accuracy.md).

- **Warning for a single loss secant on an unrated line.**  When a
  line ends up with one secant sized by its rating and the loss factor
  `R·fmax/V²` is ≥ 0.2, gtopt warns once per line: the secant books that
  fraction of every MW as loss, and near 1 the LP sheds load rather than
  deliver over the line.  An explicit `lossfactor` stays silent.

- **plp2gtopt writes `loss_segments` on every lossy line;
  `--single-tramo-segments K` for `Num.Tramos = 1`.**
  PLP models such a line with one secant.  `--single-tramo-segments 1`
  keeps it, and `piecewise_direct` (PLP replication) always does.  The
  default is now K = 8 like the other lossy lines (see the
  `line_losses_pwl = centered` entry above).

- **Converter renames.** `rts_gmlc_to_gtopt` is now `rtsgmlc2gtopt`,
  and `nrel118_to_gtopt` is now `nrel2gtopt`, which picks the NREL
  dataset with `--case` (only `nrel118` today, the default, so existing
  calls give the same case).  The old names still work as deprecated
  console scripts and import names, with a deprecation note.  The
  `nrel2gtopt` state snapshot is now `nrel2gtopt_state.json`;
  `--from-state` still reads an old `nrel118_to_gtopt_state.json`.

- **Cut loads: a reused uid is an error, renumbered elements match by
  name, multicut α follows the scene uid.**  A cut coefficient whose uid
  now belongs to an element of another name used to be applied to that
  element silently; the load now fails (`transition
  .inherit_cuts_key_mismatch = "warn"` re-resolves it by name).  A
  coefficient whose uid no longer exists is matched by the element name
  recorded in the cut file, so a renumbered element keeps its cuts
  (`inherit_cuts_key_match = "uid"` restores uid-only matching).  Under
  `cut_sharing_mode = multicut` the α coefficient was keyed by the
  writer's scene index, so a reordered scene array put cuts on the wrong
  scene's α; it is now re-routed by scene uid.  Cut files written before
  this change carry no fingerprint and load as before (uid only).

- **Cascade: inherited cuts with unresolved state keys are now left out
  (`transition.inherit_cuts_missing_key = "skip_cut"` by default).**
  Before, a level that could not resolve an inherited cut's state key
  `(class, var, uid)` (a renumbered, aggregated or dropped element in its
  `system_file`) dropped that coefficient and kept the cut, which
  evaluates the cut at a zero state and can push the lower bound above
  the optimum (IEEE 123 VAD with renumbered lines: 16.62 M against an
  optimum of 14.96 M).  Now the whole cut is left out, so the bound stays
  valid.  Results change only for cascades whose levels have unresolved
  keys; each such level logs a warning with the counts and keys.  For the
  old behaviour set `"inherit_cuts_missing_key": "drop"` in the level's
  `transition`.  The non-cascade cut loaders (`cuts_input_file`,
  `--recover` hot start) are unchanged.

- **`sddp_options.release_backends` now defaults to `true`.** Under
  `low_memory_mode: off`, SDDP / cascade release each cell's solver
  backend after its solve and rebuild it from the uncompressed snapshot
  plus the saved basis (as `compress` with `memory_codec:
  uncompressed`). On a large hydrothermal SDDP case the memory peak
  drops about sixfold; wall time is unchanged within noise. The bounds match
  `compress` exactly and move ~0.025 %
  against live backends (degenerate ties). `--set
  sddp_options.release_backends=false` restores the previous behaviour
  (every LP live). Monolithic runs are unaffected.

- `run_gtopt` no longer forces `snappy` output compression: the case's
  `output_compression` (or gtopt's default, `zstd`) is used unless `-C`
  is given.  `-l` for `--log-level` is deprecated (in gtopt `-l` means
  `--lp-file`).

- `gtopt --help`: `--sddp-num-apertures` now describes the actual
  behaviour (unset = every aperture of the phase, `0` = none,
  `N` = the first `N`).

- **One rule for the output directory.** A directory given on the
  command line is relative to the current directory, whether it comes
  from `-d` or `--set output_directory=` (before, `--set` was anchored at
  the case JSON's directory, so `--set output_directory=.` wrote into the
  case directory while `-d .` used the CWD).  `--set input_directory=`
  follows the same rule.  A JSON `options.output_directory` stays
  relative to the JSON file, and the case-directory form `gtopt case/` now
  honours it instead of forcing `case/results` (`results` remains its
  default when the JSON sets none).  `run_gtopt` and `gtopt_check_cases`
  follow the same rule; `gtopt_check_cases` passes
  `--set output_directory=` instead of the deprecated `-d`.

- **New option `loss_flow_abs_cost` (default 0.001 $/MWh).** In
  `tangent_signed_flow` the abs-flow proxy columns (Σv ≥ |f|) carry a
  small cost that makes Σv = |f| at the optimum and keeps the secant
  chord on the losses anchored.  It was an internal constant of
  1e-6 $/MWh, which became 1e-9 in the LP after `scale_objective =
  1000`: below the solvers' tolerances, so it could fail to pin, and it
  stretched the objective range (9 decades on `line_loss_envelope`).
  It is now a user option in real $/MWh, in `model_options` and per
  line, default 0.001 (1e-6 in the LP).  It applies only when
  `loss_cost_eps > 0`, as before.  Effect on results: the price
  difference across a lossy line moves by at most about 0.001 $/MWh
  in the flow direction, and the objective rises by about
  0.001 · Σ|f| on those lines.  `loss_flow_abs_cost: 1e-6` reproduces
  the old LP exactly; `0` disables the pin.

- **Lower SDDP memory.** On a large hydrothermal case (18 scenes x 52
  phases) peak memory drops by about 10 % under `low_memory_mode: off`
  and by about 45 % under `compress`, with identical bounds. Each low-memory
  backend is released right after
  alpha registration; the copy-out scratch of the CPLEX, Gurobi and
  MindOpt plugins is freed after each forward solve; compressed buffers
  are exact-size; with LP names off no label metadata is kept at all
  (with names on it is shared with the snapshot instead of copied);
  and SDDP / cascade under `off` drop the disposable element
  collections, rebuilding them for `write_out`. LP files and names are
  unchanged when names or LP-file output are on. Every reduction has an
  option that restores the previous behaviour:
  `lp_matrix_options.label_meta_without_names` (default `false`),
  `lp_matrix_options.share_label_meta` (default `true`),
  `lp_matrix_options.drop_element_collections` (default `true`),
  `sddp_options.release_after_alpha` (default `true`) and
  `sddp_options.free_solver_scratch` (default `true`).

- New option `sddp_options.release_backends` (default `false`, now
  `true`, see above): under
  `low_memory_mode: off`, release each solver backend after its solve and
  rebuild it from an uncompressed snapshot, warm-starting from the saved
  basis, as `compress` does. `false` keeps every LP live.

- `plp2gtopt` no longer writes `low_memory_mode: off`, so gtopt's
  `compress` default applies unless the PLP source sets a mode.

- **Tighter cap on line losses.** A line's loss can no longer exceed
  what the loss model gives at the line's maximum flow. Before, the cap
  could be up to `(loss_envelope / tmax)²` times larger when
  `loss_envelope` was above `tmax`. The extra room only served fictitious
  losses under negative prices. Results change only for lines with
  `loss_envelope` above `tmax`.

- The run log's `solver=highs/<version>` and `solver=clp/<version>` now
  give the version of the solver library loaded at run time, not the
  version of the headers the plugin was compiled with.

- HiGHS: without an explicit `threads`, a MIP now uses every physical
  core (HiGHS 1.16 runs one tree-search worker per thread); an LP keeps
  4 threads.  Before, every solve was capped at 4.

- HiGHS 1.16.0 is the reference version, for its parallel MIP solver
  (on by default) and its MIP and presolve fixes: CI builds it, and
  `install.sh` builds it from source when the distribution package is
  older (Ubuntu 26.04 and Debian 13 ship 1.12.0).  The optional
  `highspy` dependency of `gtopt_check_lp` requires 1.16 or later.

- **HiGHS is built with HiPO, its parallel interior-point solver.**
  `install.sh` and CI build HiGHS 1.16 with `-DHIPO=ON
  -DBUILD_OPENBLAS=ON`, so `algorithm: barrier` runs HiPO (multithreaded
  ordering, normal equations and factorisation) instead of the serial
  IPX. A HiGHS without HiPO still works and runs IPX. See `BUILDING.md`
  and the HiGHS section of `docs/solvers.md`.

- **plexos2gtopt: the `cen` source profile converts CEN PCP bundles with
  signed-flow, centered-secant line losses**
  ([docs](docs/scripts/plexos2gtopt.md#source-profile---source-profile-autocennone)).
  The profile now sets `--line-losses-mode tangent_signed_flow` (was
  `piecewise`) and the new `--line-losses-pwl centered`: the secants of
  `c·f²` lowered by `c·w²/8`, zero-mean error `±c·F²/(8m²)`, exact at
  zero flow.  `--line-losses-pwl {tangent,secant,centered}` is a new
  plexos2gtopt option (shared helper `add_line_losses_pwl_argument` in
  `gtopt_shared.cli_flags`); unset by default, so other bundles keep
  gtopt's `tangent` and convert as before.  The value is written to
  `model_options.line_losses_pwl` only under `tangent_signed_flow`, and
  the `plexos_loss_model` provenance record and log line name it
  (`gtopt_line_losses_pwl`).  Typed flags win; the previous CEN
  conversion stays reachable with `--line-losses-mode piecewise` (or
  `--source-profile none`).

- **plexos2gtopt: PLEXOS semantics for fuel caps, spill limits, profiles,
  start-up ramps and zero-row shutoffs** (each behind a switch whose
  default is the PLEXOS meaning; the old conversion stays reachable;
  [docs](docs/scripts/plexos2gtopt.md)).
  - A fuel's daily offtake cap is enforced per calendar day instead of
    being folded into one budget for the whole horizon; daily and weekly
    caps are both kept, and every solution budget is weighted by the
    period duration (`--plexos-fuel-day-caps`).  These caps are now read
    from the PLEXOS solution by default whenever it is present — only the
    cap values, nothing else of the solution
    (`--[no-]plexos-fuel-caps-from-res`); without it the weekly caps come
    from the input files and the daily caps are reported as unavailable.
  - A `Max Flow Penalty` of -1 with a finite `Max Flow` is a hard limit:
    a spillway with Max Flow 0 now forbids spilling its reservoir,
    replacing a built-in reservoir name list (`--plexos-hard-flow-penalty`,
    `--plexos-never-drain`).
  - A time series shorter than the horizon is carried forward with a
    warning instead of being padded with silent zeros
    (`--plexos-profile-pad`).
  - The start-up ramp scales with the block duration on non-hourly
    layouts (`--plexos-startup-ramp`).
  - A single-term `= 0` constraint is disabled only for a real cause,
    never by its shape alone (`--plexos-zero-uc-shutoff`).
  - Day and Week `Max Starts` are both enforced (`--plexos-max-starts`);
    an explicit zero initial volume is data (`--plexos-zero-values`).
  - Smaller fixes: unique soft-constraint slack names on the JSON path,
    identifier-collision warnings in `uc_audit`, a warning when rows of
    another `BAND` are ignored, midnight-wrapping hour timeslices,
    `extract_case` Sense-0 default aligned with the CLI, and
    `compare_with_plexos --fail-on-gap`.

- **plexos2gtopt: the PLEXOS reserve user constraints are replaced by
  gtopt's native reserves.**  With `--reserve-model native`, the rows of
  the `reserve` family (provision coupling, Reserve Units gates, battery
  state-of-charge and deployment rows, requirement definitions) are no
  longer written next to the native reserve zones; rows the native model
  owns stay, and their orphan decision variables are pruned.  When the
  native model builds nothing for a case the rows are kept with a
  warning.  `--plexos-reserve-ucs {auto,drop,keep}` (default `auto`);
  `keep` restores the old output.

- **plexos2gtopt: rows that switch a unit's reserve offer off become a
  native zero cap**.  A PLEXOS constraint whose only terms force
  reserve provisions to zero (a unit that may not offer a reserve) is
  now `urmax = 0` / `drmax = 0` on those provisions, and the row ships
  as an inactive provenance stub.  Only exact rewrites are made (hard,
  per-block, RHS 0, provision terms only); `--plexos-provision-off uc`
  keeps the rows as user constraints.

- **Every negative nodal price is now a visible warning after every run.**
  `gtopt_check_output` warns on any negative bus-hour by default (with
  the count, share, most negative LMP and where it occurs, and the worst
  buses) and splits the negative prices into KVL angular coupling on a
  congested loop (a known, open source) and other causes it names from
  the written output -- must-run units, storage discharge, negative-cost
  injection, binding reserves or user constraints, line losses -- which
  are the ones to fix.  `run_gtopt` runs this output validation after
  every solve, including SDDP, cascade and failed runs that wrote
  output, even with `--no-check`; errors in the analysis are reported,
  not hidden, and the result is in the final summary and in
  `check_output_summary.json`.  The old behaviour stays available
  (`--neg-dual-warn-share 0.01`, `--no-neg-dual-attribution`,
  `run_gtopt --skip-all-checks`).
  ([docs](docs/scripts-guide.md#gtopt_check_output))

- **`gtopt_check_lp`: solver timeout 2 h, reported explicitly; presolve
  on; parallel barrier** ([docs](docs/scripts-guide.md#solver-timeout)).
  The per-solver `--timeout` default goes from 5 s to 7200 s (config,
  CLI, function defaults, `--init-config`), with no hidden smaller cap
  (highspy was limited to 30 s).  Values above 7 days are clamped with a
  warning (`--timeout 315360000` crashed with `OverflowError`), values
  below 1 are rejected.  A solver that hits it prints "<solver> stopped
  by timeout after N s (--timeout); no conflict/IIS obtained", a final
  "Solver timeout" summary closes the console output and the report, and
  the exit code is 3 (0 with `--quiet`).  highspy now gets `time_limit`
  and is cancelled on timeout.  NEOS keeps its own request timeout.
  Presolve stays on by default (CPLEX, NEOS, HiGHS); `--no-presolve`
  restores the old presolve-off commands.  The CPLEX script sets
  `set threads N` (`--threads`, default 0 = all cores) and, for a MIP,
  `set mip strategy startalgorithm 4` next to `set lpmethod 4`; an
  explicit `--algo` overrides.

- **`bound_check_4b` integration case uses synthetic data.**  The
  bound-consistency fixtures (out-of-service pattern, must-run floor
  above capacity) keep the same test semantics with synthetic unit
  names and values; the CLI strict-mode stderr pattern, the C++ test and
  the Python twin follow.

### Fixed

- **Sparse LU hardening.** No solve before a factorisation or after a
  failed one (every backend), RAII handles, bounds-checked backend
  slots, element growth reported as its own status, and the failing
  column of a singular matrix always given in the caller's order.
- **AC-OPF runs without the AC check.** With `ac_opf_mode` on and
  `ac_check` off, the AC-OPF skipped every block.
- **AC power flow robustness.** The best-iterate buffer is sized by
  bus, the dense fallback is capped and keeps the sparse error, backend
  factories never throw out of a route, the NLP plugin registry never
  unloads a refused plugin, MATPOWER input with a duplicate bus number
  is rejected, and the AC-OPF warm-start cache keys every unit by element
  and uid.

- **A refused solver plugin no longer crashes the next plugin load.**
  A plugin that failed the integrity check was unloaded with `dlclose`;
  when it had pulled in a library that hooks `dlopen` / `mmap` (UCX
  from an MPI stack), the next `dlopen` jumped into unmapped code and
  `gtopt --solvers` died with SIGSEGV.  Refused plugins now stay loaded
  for the life of the process, like accepted ones.
- **LP size beyond the 32-bit solver limit is an error, not a silent
  wrap.**  The solver APIs take 32-bit column starts; an LP or a row /
  column batch with more than 2 147 483 647 nonzeros, rows or columns
  now fails with a message giving the counts, instead of overflowing the
  column-start array.

- **Installed `gtopt` finds a non-system Arrow / Parquet.**  With Arrow
  in a conda or custom prefix, `cmake --install` left its directory out
  of the binary's RPATH and the installed `gtopt` failed with
  `libparquet.so.<N>: cannot open shared object file`.
- **plexos2gtopt: dropping the PLEXOS reserve rows keeps their real
  part.**  `--plexos-reserve-ucs drop` (and `auto` with native reserves)
  removed whole rows of the `reserve` family, including the line limits,
  generation bands, state-of-charge bounds and commitment rows that only
  carried reserve terms next to real ones, so the native-reserve case was
  under-constrained.  New `--plexos-reserve-uc-scope {terms,row}`:
  `terms` (default) strips only the reserve terms (provisions, reserve
  zones, decision variables only reserve rows use) and keeps the
  remainder; rows left with nothing real are dropped.  `row` = old
  behaviour.
- **plexos2gtopt `--reserves off` no longer idles batteries.**  A
  deployment row `-discharge - charge + 0.3 * provision = 0` (kept with
  `--plexos-aux-batteries keep`) became `discharge + charge = 0` once the
  provision was stripped.  Rows whose remainder only pins non-negative
  columns at 0 are now dropped with a warning
  (`--reserves-degenerate drop`, default; `keep` = old behaviour).
- **plexos2gtopt: `--pampl-uc-off` composes with `--plexos-reserve-ucs`.**
  An explicit `--pampl-uc-off` list used to switch the reserve policy off
  ("not applied"), so a list without `reserve` kept the PLEXOS reserve
  rows next to the native reserves.  The family filters now run after the
  policy; `--pampl-uc-only` naming `reserve` keeps the family under `auto`
  and is an error next to an explicit `drop`.
- **Model-correctness review fixes.**  A waterway turbine over an elided
  (zero-capacity) generator with `lp_reduction` rejects a positive
  waterway `fmin` at build time instead of silently pinning the flow to
  0 (the un-reduced LP is infeasible there); a global DecisionVariable
  inactive at phase 0's last stage still chains as an implicit state and
  charges its cost; the converter `energy_power_ratio` row is emitted
  once per stage (was once per scenario); reserve contingency / plane
  coefficients of a repeated member are summed (were overwritten), so
  the reported binding plane is the solved row; `ModelOptions::covers` /
  `has_any` include `auto_scale*` (a cascade level overriding only those
  reused the base LP) and `risk_rank_by` / `risk_tail`; validation no
  longer skips stages with an unset `count_block`; a file-scheduled
  `emission_captures[].rate/cost` and a malformed `cap_window` are
  rejected (were read as 0 / as the whole horizon); certified cuts of an
  unknown scene are skipped with a warning (were put on scene 0);
  `battery_spill_check = error` fails after the cell output is written;
  CarrierStorage filter metadata is registered for inactive stages; the
  HiGHS automatic thread count follows the model at solve time; CPLEX
  resets to defaults when the `.prm` is unreadable; the CVaR evaluation
  rejects out-of-range indices; Gurobi SOS2 bookkeeping survives a
  failed `GRBaddsos`; a DLR span uid that would overflow now needs an
  explicit `uid`.

- **Remaining hand-rolled CSV moved to Arrow.**  `solution.csv`,
  the ReserveMarket `*_offer_audit.csv` / `*_public_summary.csv`, the
  cascade state-map CSV reader and the output certificate's
  `solution.csv` reader go through the Arrow CSV helpers, so names with
  commas or quotes are quoted / read field-exact (normal files are
  byte-identical); text cut files and state maps reject ragged rows and
  empty number fields instead of reading them as 0, and the state-map
  substitution no longer searches each cut row linearly per coefficient.

- **Expandable element with `capacity` unset was infeasible.**  An unset
  `capacity` (meaning "unbounded" on a fixed element) put the `capainst`
  lower bound at +inf on a line / generator / battery with
  `expcap`/`expmod`, making the LP infeasible.  On an element marked for
  expansion (`expcap`·`expmod` > 0 in some stage) it now means no fixed
  capacity: the element has only what it builds (bounded by
  `expcap`·`expmod` / `capmax`), and nothing before its first expansion
  stage — the same LP as `capacity: 0`.  Elements not marked for
  expansion keep "unset = unbounded".
- **Memory safety and lifetime fixes.**  SuperLU plugin:
  L / U are destroyed only when `dgstrf` built them (no double free after
  an out-of-memory factor or refactor); start-up / shut-down trajectory
  interpolation no longer reads out of range for a tiny offset with a
  multi-hour step; a moved-from `StableVector` is empty and reusable;
  `SystemLP` moves keep the MIP-start / unserved reports and the
  output-written, output-skipped and drop-on-release flags (with a
  compile-time drift guard); the Parquet cut loader walks record batches,
  checks list offsets and rejects an unknown cut type byte with an error
  naming the file and row; AC-OPF warm-start caches are emptied at the
  start of every `PlanningLP::resolve` (no cross-run seeding);
  `OutputContext::dual` is bounds-checked (NaN out of range); the
  MIP-start pipeline and dive restore integrality, bounds, floors and the
  objective on every exit, also an exception; an exception in a
  LinDistFlow AC-check worker thread becomes an error instead of
  `std::terminate`; the strict-JSON shape roots are built by one
  thread-safe initialiser; `self_exe_sha256()` returns by value.
- **Option and input validation.**  `validate_planning` now rejects,
  and the use site guards for library-built plannings:
  `lp_matrix_options.water_dual_clamp` / `kvl_row_clamp` not finite or < 1,
  `Stage.period_hours` <= 0, a `GasPipe` without a finite K > 0 (`weymouth_k`,
  or `diameter` and `length`) and every zero gas divisor (gas constants,
  compressor operating point and efficiencies, turbine `pressure_band` outside
  (0, 2 `min_pressure`)), `GasPipe.segments` > 1000, a global
  `demand_fail_segments` list above 16 (also in `add_to_lp`), `Bus.vmin_pu` /
  `vmax_pu` outside 0 <= vmin <= vmax, vmax > 0, and a node-less
  `HydrogenDemand` with a positive price and no finite `lmax` / `max_energy`;
  gas `add_to_lp` errors go through `fail_lp`.  Unit expressions are capped
  (256 characters, 16 nested parentheses), the AC power-flow / AC-OPF APIs
  validate branch and unit bus indices and finite unit `pmin` / `pmax`
  (`acpf::validate`, `acopf::validate`), and the AC-OPF NLP route checks the
  sizes of `lambda`, `z_l`, `z_u`.

- **plexos2gtopt: reserve rows classified by structure, orphan decision
  variables pruned, auxiliary batteries dropped**.  A PLEXOS
  constraint whose coefficients are reserve terms plus only neutral ones
  (battery energy, decision variables, unit counts with Reserve Units,
  auxiliary-battery terms) now joins the `reserve` family, as do the
  converter's Reserve Units linking rows when only reserve rows use their
  variable, so `--pampl-uc-off reserve` removes the PLEXOS reserve
  modelling completely; rows that only count reserve headroom next to
  real dispatch keep their family (`--plexos-reserve-classification
  legacy` = names only).  Decision variables used only by the rows a
  `--pampl-uc-*` selection dropped are removed
  (`--[no-]plexos-prune-orphan-dv`).  Auxiliary batteries (fictitious
  reserve-deployment stores) are found by category or signature, never
  by name, and dropped with the rows that only reference them
  (`--plexos-aux-batteries drop`, default; `keep` and
  `--legacy-profile cen` keep the old behaviour).
- **`compare_with_plexos` no longer claims PLEXOS losses are computed
  after the solve.**  The line-loss note under the solution totals said
  PLEXOS dispatch is "effectively lossless" with losses computed
  post-solve, which is wrong for a piecewise-linear loss model (losses
  are LP variables) and for Single-pass GPF (first-pass losses enter as
  fixed loads).  The note now follows the loss model recorded by
  plexos2gtopt in the provenance sidecar and prints the ratio of the
  PLEXOS reported losses to the physical losses of its own flows,
  flagging non-physical losses when it exceeds 1.2.
- **plexos2gtopt finds the PLEXOS solution bundle next to a symlinked
  input.**  When the `DATOS<date>` input was a symlink, the `RES<date>`
  bundle was looked up only next to the link's target, so a scratch
  directory holding a link plus the `RES` silently fell back to uniform
  hourly blocks instead of the PLEXOS block layout.  The directory of
  the link is now searched first, then the target's, as before.
- **plexos2gtopt: user constraints with no element terms are not
  written** (`--[no-]plexos-drop-empty-uc`, default on).  Constant
  stubs such as `0 <= 0` (inactive / no-limit rows in both
  `--plexos-rhs-period-resolution` modes, a gas max-op with nothing
  linked) were rejected by gtopt's `reject_trivial_constraints`
  ("constraint has no element terms"), so real CEN bundles failed to
  load.  One warning per dropped row, the count in the conversion funnel
  and summary, the list in the provenance; a row infeasible as a constant
  (`0 >= 5`) is reported as an error with its limits unchanged.
- **plexos2gtopt: Constraint `RHS Day` / `Hour` / `Custom` / `Week` /
  `Month` / `Year` rows honour their Scenario and Data File tags**
  (`--plexos-rhs-period-resolution plexos`, default; `legacy` keeps the
  old static values).  Rows tagged only with Scenarios outside the Model
  are dropped; Data-File-tagged rows take the file value of the
  constraint, and a constraint with no row in the file is not formulated
  (as PLEXOS).  CEN PCP `Diesel_*` were emitted `offtake <= 0`, which
  switched off the Kelar diesel modes and made PCP day cases with config
  exclusivity infeasible.

- **Investment master under `low_memory_mode: compress`.**  The
  expansion master read the capacity duals of each scene by row label,
  but under `compress` (the SDDP / cascade default) the cells are
  released after the simulation pass, so every scene came back
  unresolved and the master fell back to a capacity cut without the
  here-and-now stage cost: an invalid lower bound and a wrong (no-build)
  plan.  The duals are now read through the solution cache on a
  released cell, identical under `off` and `compress`; a scene whose
  subgradient cannot be read is a hard error instead of a silently
  invalid bound.  Plain SDDP / cascade expansion was not affected.

- **The log file reaches disk during long runs.**  `gtopt_N.log` used
  to grow only in stdio-buffer chunks: a long MIP left a few KiB of log
  cut mid-line, so a running solve could not be followed and a killed
  one left no diagnosis.  gtopt now flushes the log every
  `--log-flush-interval SECONDS` (default 5; also a `.gtopt.conf` key),
  writes warnings and errors at once, and flushes at the phase
  boundaries (LP build, solve start / end, write-out start / end).
  `--log-flush-interval 0` restores the previous behaviour.

- **A failed solver-plugin validation probe is explained and retried
  once.**  The 1×1 LP probe run in a child process could fail
  transiently under load and the solver silently disappeared.  The load
  error now carries the child's reason (exit code, signal, timeout,
  exception text) of both attempts, and `gtopt --solvers` lists plugin
  load errors also when other solvers are available.

- **Version label from release tags only.**  The revision string in
  `--version`, `solution.csv`, `solver_status.json` and the plugin
  build tag now comes from `git describe --match "v[0-9]*"`, so other
  annotated tags in a checkout no longer leak into it.

- **`run_gtopt` signals only gtopt's own process group** on Ctrl-C, so
  helpers gtopt forked are stopped too and the caller's group never is.

- **Release signing scripts:** `sign_release.sh` / `verify_release.sh`
  no longer fail with rc 141 (SIGPIPE) on a key without a password or
  in the listed-file check.

- **`cycle_basis` OTS dropped KVL loops of the remaining network.**  A
  switchable line (LineCommitment) could be a spanning-tree edge and so
  lie in several fundamental cycles; opening it relaxed all of them,
  including the loops their sum closes without the line.  On a 4-bus
  case the open-line optimum was the KVL-free dispatch (1500 instead of
  7575), and IEEE 14 OTS solutions broke KVL by up to 5 MW·x.
  Switchable lines now enter the tree last, like candidate lines, so
  each one lies only in its own cycle; when one still lies in more
  than one cycle the build switches to `node_angle` with a warning.

- **Reservoir / LNG auto energy scale respects class-wide entries and
  sentinel sizes.**  A class-wide `variable_scales` entry
  (`{"class_name": "Reservoir", "variable": "energy", "scale": …}` without
  `uid`) was silently overridden by the automatic per-element scale of
  every reservoir with `emax > 1000`; it now wins.  A sentinel
  `Reservoir.emax = 1e30` produced a `1e27` column scale (the infinity
  test ran on `emax / 1000`); it is now ignored.

- **`--only-emissions`: plp2gtopt's `state_violation_cost` in emission
  units**.  The converter default 1000 $/MWh was left as
  1000 tCO2-eq; converter defaults listed in the cost registry
  (`CostDefault.converter_defaults`) are now bridged at SCC like the
  registry default.  Any other explicit value is kept.

- **`--only-emissions`: line-loss tie-breaker in emission units**.
  The converters' emissions overlay now stamps
  `model_options.loss_cost_eps = 0.1 / SCC` (0.00286 tCO2-eq/MWh).  gtopt's
  0.1 default is in objective units, so an emissions-objective LP charged
  0.1 tCO2-eq per MWh of losses, a quarter of a gas unit's rate.

- **`--only-emissions` planning files could not be loaded by gtopt.**  The
  emissions overlay stamped converter-side knobs
  (`water_fail_cost`, `soft_penalty_cost`, `default_uc_penalty`) into
  `model_options` and left `Reservoir.water_emission_value` in the JSON;
  gtopt's parser rejects both.  The overlay now stamps only `model_options`
  that gtopt reads and drops `water_emission_value` once it is turned into
  the reservoir's terminal carbon value.  A cost-vs-emissions round-trip
  test checks that the hydro / thermal dispatch order is the same in both
  modes.

- **`Line/flow_cost` at the B→A limit of a single signed flow column**.  Lines
  in `none` loss mode (one signed `flowp` column, no
  `flown`) reported `flow_cost = 0` when binding B→A; the reduced cost of
  the signed column is now reported for both directions (negative at the
  A→B limit, positive at the B→A limit; lossless: `pi_a - pi_b`).

- **`solver_options.mip_gap_abs` is in physical units on every backend**.
  `LinearInterface` divides it by `scale_objective` before
  `apply_options`; CPLEX `EPAGAP` used to get it unscaled (1000 times too
  loose at the default scale), and HiGHS (`mip_abs_gap`), Gurobi
  (`MIPGapAbs`), MindOpt (`MIP/GapAbs`) and CBC (`allowableGap`) ignored
  it.  New `SolverBackend::get_mip_gap_abs()` reads the native value back
  (plugin ABI 20).

- **LP-numerics audit mismatches**: `kappa_warning = diagnose`
  saves the high-kappa LP in the monolithic path too; the SDDP per-iteration
  `kappa=` log clause is the max of that iteration, not the running max;
  comments / docs for `kappa_mode`, `kappa_warning`, `cut_coeff_eps`,
  `energy_scale` and `lp_matrix_options.eps` match the code.

- **Nightly ASan + UBSan stage configured against an unpinned HiGHS**
  and failed at configure every night; it now uses the pinned prefix and
  reconfigures on a stale HiGHS cache, like the TSan stage.

- **The `plp2gtopt --emissions-ray` boundary cut priced stored water with
  the wrong sign and unit.**  The cut used positive per-hm³ slopes
  scaled by 8760 h and an NPV factor, so keeping water raised the future
  cost and the LP drained the reservoirs.  The default
  `--emissions-ray-mode volume` now writes
  `α ≥ Σ value_r · (V_ref,r − V_r)` with
  `value_r = EPF_r · gas_em · loss · 10⁶/3600` tCO₂-eq per hm³ (`V_ref` =
  `emax`, else `capacity`): a stored hm³ is worth the gas emissions it
  displaces, in the unit of the emissions objective.  `--emissions-ray-mode
  legacy` keeps the earlier cut.

- CPLEX: editing a MIP after the post-MIP fixed-integer pass (polish /
  dual recovery) no longer fails with `CPXaddrows failed with status
  1023`.  The pass left the problem in CPLEX's `CPXPROB_FIXEDMILP` view,
  which refuses every modification, so the AC check could not add rows to
  a MIP expansion plan.  All MIP backends now follow one post-fix
  contract.  After the pass the problem is the frozen-plan LP (integers
  pinned to the incumbent), and edits and re-solves keep the plan fixed.
  The new `SolverBackend::unfix_mip()` / `LinearInterface::unfix_mip()`
  restores the MIP when the caller wants the discrete decisions
  re-optimized.  Plugin ABI version 19.  See
  [docs/solvers.md](docs/solvers.md#mip-backends-the-post-fix-contract).

- CBC: re-solving a MIP after editing it now re-optimizes the integer
  decisions.  Before, CBC's branch-and-bound left the integer columns
  fixed at their last values and kept the old search's cutoff, so the
  re-solve returned the previous plan even when a better one existed.

- `use_line_losses = false` (model options or per line) now always
  means no line losses.  Before, a `line_losses_mode` of the same scope
  overrode it silently, so a case or a `--set
  model_options.use_line_losses=false` with a mode kept its losses
  (`gtopt_reduce_network --loss-mode off` on such a case, for one).  A
  warning names the ignored mode.  A per-line `line_losses_mode` or
  `use_line_losses = true` still enables that line under a global off.

- Cascade levels inherit the previous level's options, so the
  transport level's `use_line_losses = false` reached the full-network
  level (lossless where it should have losses).  plp2gtopt and
  pp2gtopt now write `use_line_losses = true` on the full-network
  level when the model has losses (also `cases/ieee_24b_rts`,
  `cases/ieee_118b`), and a level that inherits a false while a
  `line_losses_mode` is set logs an ERROR naming the level and the
  source.

- **SDDP forward-pass feasibility cut could remove feasible states with
  several coupled reservoirs**.  `build_feasibility_cut_physical`
  (aggregated cut of `elastic_mode = single_cut`, and the fallback of
  `multi_cut` / `chinneck`) dropped every state link whose elastic slack
  barely moved (PLP `osicallsc.cpp` rule).  That is exact with one
  reservoir, but when the Phase-1 repair goes through one reservoir while
  the dual still prices another, the reduced row `x1 >= v1 + delta`
  removes feasible states.  New option
  `sddp_options.feasibility_cut_links`: `all` (default) keeps every link
  with a nonzero fixing-row dual, the classical L-shaped feasibility cut
  (Van Slyke & Wets 1969; Birge & Louveaux §5.1) already used by the
  aperture cut; `plp` keeps the old rule.  Single-reservoir runs
  give the same rows under both rules.  The default `farkas_recursive`
  and `state_repair` modes are not affected.  The forward and aperture
  feasibility cuts also used the fixing-row dual per LP unit; it is now
  divided by the state column's scale (as `farkas_recursive` already
  did), so reservoirs on different energy scales are weighted correctly.

- **KVL big-M of switchable and candidate lines.**  The
  disjunctive `kirchhoff_cycle` rows used `2·θ_max·|C|` from the global
  `theta_max` (1e6-1e7 on a 118-bus case against O(1) flow
  coefficients).  New `model_options.kvl_big_m_mode`:
  `shortest_path` (default) takes `min(per-cycle bound, P_l)`, with
  `P_l` the shortest path between the line ends over the always-on
  existing lines (edge `|x_τ|·F + |φ|`, Binato, Pereira, Granville
  2001), in `cycle_basis` and `node_angle` alike; `per_cycle` bounds
  each switchable line by the cycle's own drops
  `Σ_{e≠l} |x_τ|·F_e + |Σ ε φ|` (node angle: `2·θ_max + |φ|`);
  `global_theta` keeps the old value.  `LineCommitment.kvl_big_m` caps
  the cycle big-M, cycle rows carry `SparseRow::scale = 1/scale_theta`
  (duals in $/rad, independent of `scale_theta`), `kvl_row_scale`
  applies to them, a candidate whose path big-M exceeds 1e4× the median
  line drop is warned, and the candidate path bound now adds the
  line's own `|φ|`.  Docs cite the Binato 2001 DOI correctly
  (10.1109/59.918292) and the Pineda 2024 DOI (10.1016/j.epsr.2024.110620).

- **LineCommitment left the reverse direction open on lossless lines.**
  With `line_losses_mode = none` the line has one signed `flowp` column
  (no `flown`); the reverse gating row stamped no flow term, so a line
  switched off (`u = 0`) could still carry flow from bus b to bus a.
  The signed column now gets `-f ≤ F_ba·u` like `tangent_signed_flow`.

- **PAMPL / user-constraint numbers in scientific notation were truncated
  at the exponent.** The constraint lexer read only `digits[.digits]`, so
  `generator('g1').generation <= 1e-06` silently became `<= 1` (and
  `2.5e3 * x` a coefficient of `2.5`). Both the constraint lexer and the
  PAMPL `param` value scanner now share one literal grammar
  (`scan_numeric_literal`): digits, optional fraction, optional exponent
  `[eE][+-]?digits`, and the leading-dot form `.5`. Malformed literals
  (`1e`, `2e+`, `1.2.3`, out-of-range `1e999`) are parse errors with a
  caret message instead of a truncated value; identifiers such as `e1`
  or `E` are unaffected. Integer contexts (bare UIDs `generator(3)`,
  `for(block in {...})` indices, `if` conditions) now reject `1.5` /
  `1e3` instead of reading the leading digits. The unused header-only
  `LinearParser` (`include/gtopt/linear_parser.hpp`), which had the
  same exponent bug (`2.5e3x` parsed as `2.5 * e3x`), was removed.

- **opendss2gtopt: surplus DER could not leave the feeder.**  The
  substation was a Generator with `pmin = -1e4`, but gtopt clamps a
  generator's `pmin` at 0, so the feeder could never export and surplus
  PV was curtailed (5.4 % on IEEE 123 with PV).  The substation is now
  an import Generator (`pmin = 0`) plus the export sink `source_export`
  (a Demand with the new `sink_price`, `type = export`) with
  `--export-cap` (default: the feeder-head rating) and `--export-price`
  (default: `--import-cost`); opt-in with `--export-sink`.  `Demand.sink_price`
  (opt-in) makes a
  demand optional consumption worth that price per MWh, with no failure
  variable: its unused `lmax` never shows in `fail_sol`.
  gtopt now warns on a negative Generator `pmin` (a sanity warning at
  validation and a once-per-generator warning at LP build) instead of
  clamping it silently.

- **LinDistFlow + `line_direction_mode = structural` was infeasible on
  feeders with shunts or reactive loads.** Dead-end lines were dropped,
  which removed their reactive flow and voltage coupling (a shunt
  beyond them left `B·w = 0`); they are now kept under LinDistFlow
  (only the active flow is zero). A one-way B→A line got a zero MVA
  polygon rating (only forward capacity was summed), forcing P = Q = 0;
  it now uses its reverse rating. IEEE 123 pure / VAD / hosting:
  `structural` gives the same objective as `off`.

- **Async SDDP could drop a scene from an iteration's bounds.**  The
  per-scene bound history was a ring buffer of depth
  `max_async_spread + 2`, and the spread gate only applied once some
  scene had completed an iteration.  A scene whose first forward pass
  was slow (e.g. under load) let the others run further ahead than the
  buffer, which then evicted their not-yet-aggregated bounds: the
  iteration's UB / LB silently left those scenes out, and their
  per-scene LB read as 0 (a flaky regression test).  The gate
  now holds from the first iteration (floor = the iteration before the
  run), and the tracker keeps every bound until the iteration is
  aggregated (`SceneIterationTracker::release_through`).

- **A MIP gap no longer silently accepts avoidable load shedding.**
  On the SEM PLEXOS weeks (plexos2gtopt, `--mip-gap 0.01`) the
  rounded MIP start switched off units the relaxation needed and the
  shortfall went to demand failure: 401 / 577 / 891 MWh unserved and
  5-24 h at VoLL, because that shedding cost (~0.4 % of the weekly
  objective at 500 EUR/MWh) was below the 1 % gap slack.  Two defaults
  close it.  `mip_start.unserved_guard` keeps the injected start from
  shedding more load than the LP relaxation.  The new post-MIP
  `mip_start.unserved_check` measures the unserved energy of every MIP
  result (beyond the relaxation when one was solved).  When its cost
  `C` fits inside the gap, it re-solves from the incumbent at relative
  gap `gap_fraction × C / |objective|` (default 0.5, up to `max_rounds`
  = 3), so the result is within `C/2` of the optimum.  Shedding costlier
  than the gap slack (genuine scarcity) is never re-solved.  Remaining
  avoidable shedding is logged as a warning.  `unserved_check.tighten =
  false` only reports it, and `unserved_check.enabled = false` /
  `unserved_guard.enabled = false` restore the old behaviour.  On three
  SEM weeks the check takes the unserved energy from 401.5 / 1092.2 /
  566.8 MWh (guard off) and 422.1 / 406.6 / 1518.3 MWh (no MIP start) to
  0 in 1-3 re-solves
  ([docs/methods/monolithic.md](docs/methods/monolithic.md)).

- **Warm-start parameter files no longer override the configured
  algorithm silently.**  plexos2gtopt's bundled
  `cplex_warmstart.prm` / `gurobi_warmstart.prm` /
  `mindopt_warmstart.prm` / `highs_warmstart.opts` still pinned the
  primal simplex (`CPXPARAM_LPMethod 1`, `Method 0`,
  `simplex_strategy 4`), like plp2gtopt's copies before 307ed49c5; they
  now keep only the basis-reuse settings, so the warm method follows
  `algorithm` (dual for `dual`, primal otherwise).  gtopt now checks
  every warm-start sibling of a `param_file` at startup and logs a WARN
  per options bundle (`solver_options`, `sddp_options.forward_solver_options`,
  …) when the file pins a method that differs from the one the
  configured `algorithm` selects.  The file still wins when applied;
  only the warning is new.

- **LP coefficients were silently dropped while the LP was built,
  making results depend on the solver and the memory layout.**
  `LinearProblem` kept rows and columns in a `std::vector`, and element
  builders stamp through `lp.row_at(i)` references while other code
  adds rows: `LineLP` around `line_losses::add_block` (every PWL loss
  mode adds segment / loss-link rows between the forward and reverse
  stamps) and `DemandLP` around its capacity rows (an expandable demand
  with a stage `emin`).  When the vector reallocated, the stamps that
  followed went to freed memory: the reverse `flown` / `lossn` of a
  line, or a demand's `lman`, vanished from one block's bus balance.
  Which block, if any, depended on the allocation pattern, so HiGHS /
  CLP and CPLEX / MindOpt / SCIP built different LPs from the same case.
  Rows and columns now live in `StableVector` (append-only chunks that
  never move), so a `row_at` / `col_at` reference stays valid across
  `add_row` / `add_col`; correct code builds the same LP as before.

- **PWL line losses on an unrated line no longer stamp NaN
  coefficients.**  A line with resistance but no `tmax` / capacity /
  `loss_envelope` spread its loss segments over the unbounded block cap,
  overflowing the slopes to `inf` and the row scale to 0: NaN entries in
  the loss rows, which each solver reads differently.  Such a line is now
  lossless with a warning; rate it or set `loss_envelope` to keep its
  losses.  Rated lines build the same LP as before.

- **`LngTerminal.sendout_max` / `sendout_min` were ignored.** The
  fields were parsed and documented as regasification limits but never
  written into the LP, so the linked units could draw any rate.  Each
  set limit now bounds Σ heat_rate × generation per block
  (`LngTerminal/sendout_dual`).  `enforce_sendout` (default true) turns
  it off to restore the old LP; cases without the fields are unchanged.

- **plp2gtopt: `plpmaness.dat` (ESS maintenance) clobbered the central
  and demand maintenance.** Batteries with DC maintenance went through a
  legacy path that wrote `Generator/pmax` and `Demand/lmax` under the
  battery uid (overwriting the `plpmance.dat` / demand schedules) and
  built separate `<bat>_disch` / `<bat>_chrg` elements.  The rows now set
  the unified battery's own `Battery/emin`, `emax`, `pmax_discharge`,
  `pmax_charge` (DCMax as both power limits, dense over the blocks,
  unlisted blocks at the nominal values; `DCMin` > 0 is warned), and a
  DCMod=2 regulation tank's `Reservoir/ess_emin` / `ess_emax`.  Battery
  `emin` / `emax` reference a file only when it was written.  Case
  `scripts/cases/plp_min_ess_maness`.

- **plp2gtopt: battery entry dates from `plpmance.dat`.** Maintenance
  rows of a battery central (and of its `<bat>_LOAD` charge phantom)
  were written as `Generator` schedules of the auxiliary units and
  ignored, so a battery entering mid-horizon was available from the
  first block.  They now set the battery's `pmax_discharge` /
  `pmax_charge` block schedules (`Battery/pmax_*`; unlisted blocks keep
  the `plpcnfce.dat` power).  Case `scripts/cases/plp_min_battery_entry`.

- **`Battery.integer_expmod` now also makes the converter's power
  modules integer** when the power axis is expandable (it was not
  forwarded to the expanded converter).

- **Lossless expandable lines ignored their built capacity.** With no
  loss model (`none` mode) the flow bounds used only the existing
  capacity, so a candidate line was never limited by `capainst`; the
  `capacityp`/`capacityn` rows are now added as in the other loss modes.

- **Kappa: a solver "infinity" is no kappa.** CPLEX answers
  `CPX_KAPPA` with status 0 and its huge-value sentinel 1e75 when it
  cannot bound the condition of the final basis; `solution.csv`,
  `max_kappa` and the high-kappa warning reported it as kappa = 1e+75.
  That sentinel (>= 1e75), +inf and NaN now read as unavailable (-1),
  with one CPLEX warning per process; huge finite estimates (CPLEX
  reports 2.3e16 on that LP's basis) are kept and still trip the
  high-kappa warning.

- **Cascade `solution.csv` summary.** A cascade never set the run
  summary, so `max_kappa` was -1 next to valid per-cell kappas and
  `gap` / `gap_change` were defaults; the last level's values are now
  written.

- `auto_scale_theta` logs and keeps the default `scale_theta` when every
  line is a DC link or a tie (no median). The model sanity check no longer
  reports X/R on ties or on lines below the resistance floor.
  `gtopt_shared.sanity_report` mirrors the relative tie floor.

- **HiGHS SDDP runs are several times faster.** The HiGHS plugin asked
  HiGHS for the exact basis condition number after every solve, one
  FTRAN per basis row: on a large hydrothermal case that was about 75 %
  of the HiGHS CPU time.
  It now reads the Hager estimate (as CPLEX's `CPX_KAPPA`). New option
  `kappa_mode` for every solver: `estimate` (default), `exact` (the old
  HiGHS computation, for diagnostics; CPLEX `CPX_EXACT_KAPPA`, Gurobi
  `KappaExact`) or `off` (kappa is neither queried nor printed: no
  solver call, no `kappa` / `max_kappa` columns in `solution.csv`, no
  kappa in logs or high-kappa warnings). Kappa is now read once per
  solve instead of up to three times. When `kappa_mode` is unset,
  `$GTOPT_KAPPA_MODE` applies, else the compiled default: new CMake
  option `GTOPT_KAPPA_MODE_DEFAULT` (`auto`: `off` in release builds,
  `estimate` in Debug and CIFast), printed by `gtopt --version`. The
  integration tests set `GTOPT_KAPPA_MODE=exact`; `run_gtopt
  --kappa-mode MODE` passes the mode to gtopt. `solution.csv` readers
  (`gtopt_check_cases`, `gtopt_shared`) accept files without the kappa
  columns.

- A HiGHS warm-start request (`advanced_basis`) with no basis to start
  from, such as the first forward solve of each SDDP cell, now solves
  cold with presolve. It used to turn presolve off, which made the cold
  dual simplex 2-3x slower. `cold_solve_without_basis: false` restores
  the old behaviour.

- HiGHS: `crossover` is applied on every solve. Once a solve had used
  `crossover: none`, every later barrier solve of the same LP (an SDDP
  backward re-solve, for example) also ran without crossover, and
  returned interior duals and no basis where a vertex was requested.
  To keep crossover off on every solve, set `crossover: none` in every
  pass's solver options.

- `gtopt .` and `gtopt ..` now find the case JSON named after the
  directory (e.g. `gtopt .` inside `ieee_9b/` uses `ieee_9b.json`);
  they used to look for `..json` and fail.

- **The LP fingerprint check is real.** `--set lp_fingerprint=true`
  wrote `lp_fingerprint_*.json` files with an empty hash and template
  (the option never reached the LP builder), and the C++ SHA-256 had a
  wrong message-schedule shift, so its digests matched no standard
  SHA-256.  Both are fixed.  `gtopt_check_fingerprint` now reads every
  column of an LP file (not only the bounds section), compares on
  class/variable/context arity, recomputes the stored hash and exits
  with 2 on an empty, tampered or unlabelled input instead of passing.

- **Async SDDP reported a lower bound of 0.** With `max_async_spread > 0`
  the per-scene and aggregate LB were read after the backward pass, from
  the phase-0 LP that had just received a cut and (on the aperture path)
  was not re-solved, so they came out as 0.  The LB is now captured right
  after the forward pass, as the synchronous path does.

- **HiGHS kept its options across `load_problem`.** Loading a problem
  calls `Highs::clear()`, which resets every option, so the algorithm,
  crossover, thread count and log file set before the load were lost
  (the solve ran with HiGHS defaults).  They are now re-applied after
  every load.

- Expandable lines using `piecewise` losses with the `tangent` layout
  now respect their installed capacity. Before, their flow was limited
  only by `tmax`.

- An LP already proven infeasible is no longer reported as an abandoned
  solve because a later algorithm in the fallback cycle gave up on it.
  With HiGHS 1.15, whose interior point solver fails without presolve
  on some infeasible LPs, SDDP counted infeasible apertures as solver
  failures.

- HiGHS solver errors no longer abort the solve with an exception: they
  are reported as an abandoned solve, so the algorithm fallbacks still
  run.

- SDDP apertures whose solve is abandoned or ends non-optimal (not
  proven infeasible, not timed out) are retried once from scratch
  before being dropped.  The per-phase aperture log reports how many
  were retried and recovered.

- A turbine whose generator has zero capacity no longer turns its
  waterway into a free spillway: dropping the generator also dropped the
  conversion row that kept the turbine flow at zero, so water could pass
  through an offline turbine at no cost.  The flow is now fixed at zero
  (turbines with `drain` may still pass water).

- Destroying the LP-name spill store could deadlock: the stop request
  was not made under the worker's mutex, so the worker could miss the
  wake-up and wait forever.

- Commitment startup tiers now use the same offline-time thresholds
  for a unit that shut down inside the horizon as for one that was
  already off before it: hot when offline `< hot_start_time`, warm
  when `hot_start_time ≤` offline `< cold_start_time`, cold otherwise.
  Before, a start exactly `hot_start_time` (`cold_start_time`) hours
  after an in-horizon shutdown was priced hot (warm), one tier cheaper
  than documented.  Results can change for units restarting exactly at
  a tier boundary.

- A committed unit that starts the horizon online can now shut down in
  the first block.  The first-block ramp-down row used the initial
  status where it needed the block's own status and shutdown, so a unit
  with `initial_power` above `ramp_down` was kept on for block 1.  On
  the RTS-GMLC UC.jl benchmark this cost +3.5 % (five units forced on);
  gtopt now matches UnitCommitment.jl's optimum.

- Commitment `initial_status` is rounded at 0.5 (as LineCommitment
  already did), so the first-period startup / shutdown stay 0/1.

- `pricing_mode = fast_start` now relaxes integer start-up tier
  selectors with the status: pinned at the incumbent they kept the
  fast-start unit on in every start period.

- Commitment ramp rows with `commitment_period` apply the startup /
  shutdown ramp only at the first block of the period where the unit
  starts / stops; interior blocks ramp with `ramp_up` / `ramp_down`
  only.  Before, every block of the start period could ramp by
  `startup_ramp`.

- The first-block ramp-up row uses the startup column
  (`p − startup_ramp·startup ≤ initial_power + ramp_up·initial_status`)
  instead of a constant: same integer solutions, tighter LP relaxation.

- LineCommitment startup tiers now use the same thresholds as
  Commitment (hot when open `< hot_start_time`, cold when open
  `≥ cold_start_time`), and a line open since before the horizon
  counts `initial_hours` at every block, not only the first: a later
  first close was always priced cold.  Line startup / shutdown columns
  are binary (with the line status' domain): continuous ones admitted
  startup = shutdown = ½ on a line that stayed closed.

- **plexos2gtopt: reserve rows classified by structure, orphan decision
  variables pruned, auxiliary batteries dropped**.  A PLEXOS
  constraint whose coefficients are reserve terms plus only neutral ones
  (battery energy, decision variables, unit counts with Reserve Units,
  auxiliary-battery terms) now joins the `reserve` family, as do the
  converter's Reserve Units linking rows when only reserve rows use their
  variable, so `--pampl-uc-off reserve` removes the PLEXOS reserve
  modelling completely; rows that only count reserve headroom next to
  real dispatch keep their family (`--plexos-reserve-classification
  legacy` = names only).  Decision variables used only by the rows a
  `--pampl-uc-*` selection dropped are removed
  (`--[no-]plexos-prune-orphan-dv`).  Auxiliary batteries (fictitious
  reserve-deployment stores) are found by category or signature, never
  by name, and dropped with the rows that only reference them
  (`--plexos-aux-batteries drop`, default; `keep` and
  `--legacy-profile cen` keep the old behaviour).

- **`compare_with_plexos` no longer claims PLEXOS losses are computed
  after the solve.**  The line-loss note under the solution totals said
  PLEXOS dispatch is "effectively lossless" with losses computed
  post-solve, which is wrong for a piecewise-linear loss model (losses
  are LP variables) and for Single-pass GPF (first-pass losses enter as
  fixed loads).  The note now follows the loss model recorded by
  plexos2gtopt in the provenance sidecar and prints the ratio of the
  PLEXOS reported losses to the physical losses of its own flows,
  flagging non-physical losses when it exceeds 1.2.

- **plexos2gtopt finds the PLEXOS solution bundle next to a symlinked
  input.**  When the `DATOS<date>` input was a symlink, the `RES<date>`
  bundle was looked up only next to the link's target, so a scratch
  directory holding a link plus the `RES` silently fell back to uniform
  hourly blocks instead of the PLEXOS block layout.  The directory of
  the link is now searched first, then the target's, as before.

- **plexos2gtopt: user constraints with no element terms are not
  written** (`--[no-]plexos-drop-empty-uc`, default on).  Constant
  stubs such as `0 <= 0` (inactive / no-limit rows in both
  `--plexos-rhs-period-resolution` modes, a gas max-op with nothing
  linked) were rejected by gtopt's `reject_trivial_constraints`
  ("constraint has no element terms"), so real CEN bundles failed to
  load.  One warning per dropped row, the count in the conversion funnel
  and summary, the list in the provenance; a row infeasible as a constant
  (`0 >= 5`) is reported as an error with its limits unchanged.

- **plexos2gtopt: Constraint `RHS Day` / `Hour` / `Custom` / `Week` /
  `Month` / `Year` rows honour their Scenario and Data File tags**
  (`--plexos-rhs-period-resolution plexos`, default; `legacy` keeps the
  old static values).  Rows tagged only with Scenarios outside the Model
  are dropped; Data-File-tagged rows take the file value of the
  constraint, and a constraint with no row in the file is not formulated
  (as PLEXOS).  CEN PCP `Diesel_*` were emitted `offtake <= 0`, which
  switched off the Kelar diesel modes and made PCP day cases with config
  exclusivity infeasible.

- **plexos2gtopt: PLEXOS data rows are resolved with PLEXOS semantics**
  (`--plexos-row-resolution plexos`, default for every PLEXOS source;
  `legacy` reproduces the old picks).  One resolver in `PlexosDb`
  (`resolve_rows`) now serves static properties, bands, constraint
  coefficients / Sense / RHS / Penalty Price, `Unit Commitment
  Optimality`, `Include in ST Schedule` and `Commit`: a row tagged only
  with Scenarios outside the Model does not exist, a row tagged with an
  active Scenario replaces the base row, dated rows apply only inside
  their window (latest `Date From` wins), bands are respected, and Data
  File / Variable tags never deactivate a row.  Before, static properties
  took the lowest `data_id` (blind to tags, dates and bands) and
  constraint coefficients were tag-blind.  Result changes:
  scenario-tagged rows no longer leak into static properties or
  user-constraint coefficients, which affects battery cycle limits,
  thermal ramp / minimum-down limits, spillway costs, reserve
  provision factors and the generator lists of reserve contingencies; an
  expired dated row no longer wins over the base value; an
  active-Scenario `Commit` row overrides the `Commit` Data File series;
  dated in-horizon `Capacity` rows give batteries an hourly usable
  capacity schedule, and a varying `Max Cycles Day` uses its largest
  daily value (gtopt's limit is one scalar; warning).  Ties between live
  rows, `±1e30` sentinels falling back to the default and expired-window
  fallbacks are summarised in one warning per kind.

- **plexos2gtopt: each PAMPL penalty param is defined once**.
  A soft-penalty tier used by two `uc_<family>.pampl` files was declared
  as the same `param penalty_<v>` in both, which gtopt now rejects
  ("already defined by an earlier user constraint file").  PAMPL penalties
  resolve file-locally, so each file declares a family-prefixed name
  (`operational_penalty_1000`, `reserve_penalty_1000`); distinct values
  that format to one name get a numeric suffix.  `compare_with_plexos` and
  `uc_audit` no longer pick the case credential `gtopt_case.cred.json`
  as the planning JSON.

### Security

- **Sealed install for hardened production hosts** (1.3.0;
  [docs](docs/security/sealed-install.md)).
  - **Sealed gtopt**: `-DGTOPT_SEALED=ON` (default OFF) is a link-time
    switch of the normal build (no recompile; `tools/relink_sealed.sh`).
    - Solver, NLP and sparse-LU plugins load only after verification
      against the signed install manifest: no symlink, owner root or the
      service user, not group/world-writable (file and every directory
      above it), SHA-256 computed from the opened descriptor, then
      `dlopen("/proc/self/fd/N")` of that descriptor (no TOCTOU).
      Unlisted files are refused; manifest-listed dependencies (a bundled
      `libhighs.so.1`, a site's vendor library) are verified and loaded
      first (`GTOPT_SEALED_EXTRA_LIBS`).
    - `GTOPT_PLUGIN_DIR` is ignored unless it lies inside the install;
      `GTOPT_SEALED_REQUIRE_SIGNATURE=1` refuses every plugin unless a
      trusted key verifies the manifest.
    - An installed binary verifies itself against its install manifest
      at every run.
    - Builds can be made reproducible (`GTOPT_REPRODUCIBLE`:
      `-ffile-prefix-map`, deterministic archives, `SOURCE_DATE_EPOCH`).
  - **Release asset** `gtopt-<tag>-linux-x86_64-sealed.tar.zst`: the
    release job relinks the same objects with `GTOPT_SEALED=ON`
    (`tools/package_sealed_release.sh`; the job fails if anything would
    compile), packages every plugin the build produced (HiGHS on the
    public runner) with the libraries it loads, fails on a proprietary
    plugin / library or SCIP (`GTOPT_SEALED_PUBLISH=ON`) and on any file
    the manifest does not list, signs the install manifest with the
    release minisign key when set, runs `--solvers` and an IEEE 9-bus
    `--verify-binary` solve per solver from the installed tree, and
    attests the asset like the plain tarball.  Minimum contents: at least
    one LP solver (the pinned HiGHS and its plugin are built only when
    the build has none) and the built-in sparse LU (`eigen` too when
    built with `-DGTOPT_SPARSE_LU_EIGEN=ON`), both asserted from the installed
    tree.  `--site` makes
    the same package from a site's own build with its proprietary solvers
    (never redistributed).  Sealed Python tools as a release asset: follow-up.
  - **Static site variant** (optional): `-DGTOPT_STATIC_BUILD=ON` also
    links the dependencies statically and builds HiGHS and COIN-OR
    CLP/CBC in, with a CycloneDX SBOM of linkage and licences;
    `tools/build_sealed_deps.sh` builds the pinned minimal static
    Arrow/Parquet and HiGHS.  glibc stays dynamic unless
    `GTOPT_STATIC_LIBC=ON` (site-only).
  - **Licence gate**: proprietary solvers are never linked into gtopt;
    a site installs the vendor library and plugin, hashed into its
    site-signed manifest.  `-DGTOPT_SEALED_PUBLISH=ON` also refuses SCIP
    and scans the linked binary for proprietary symbols.
  - **Sealed Python tools**: `gtopt-sealed-install` /
    `tools/sealed_python_install.sh` installs the converters into a
    fresh root-owned prefix.
    - Dependencies come from a hash lock that is a subset of the CI lock
      (`scripts/requirements-sealed-lock.txt`), installed with
      `--require-hashes --no-deps --only-binary :all:`.
    - Modules are compiled to checked-hash `.pyc`.
    - Launchers run `python -I -B -S`.
    - The install writes a minisign-signed in-toto manifest of every
      file.
    - Every launcher re-verifies the tree, the signature, the
      interpreter and the pinned `GTOPT_BIN` before running, and refuses
      with exit status 3 on any added, missing or modified file.
    - `gtopt-verify-install` prints the full report.
  - A hardened systemd unit example is included.

- **PAMPL and user-constraint expressions are parsed as untrusted
  input** (`options.sanity_options.pampl_limits`, defaults ON;
  [docs](docs/user-constraints.md#limits-and-validation)).  Explicit
  limits on file size, statements, expression tokens, nesting depth,
  identifier / string length, set and range expansion and value
  magnitude (1e15); NaN / Inf, reserved names, constant-only and
  inverted-range constraints and invalid UTF-8 are rejected; every PAMPL
  error carries `file:line:column`.  Fixed on the way:
  - `if stage in {0..2147483647}` looped 2^31 times (signed overflow,
    8 GiB) — now bounded by `max_expansion_size`;
  - a `;` inside a comment ended the statement, so commented-out text
    after it became a live constraint (silently wrong LP);
  - input after a complete constraint (`x = 1 = 2`, `x <= 5 y`) was
    dropped silently;
  - `rhs [40 -10 60]` read as `[30, 60]` (commas are now required);
  - a negative `penalty` silently made the constraint hard; `1/0` and
    overflowing products produced Inf / NaN coefficients;
  - a param redefined in the same file was read with its first value by
    later params and with its last value by the LP; duplicate
    constraint names and `constraint c: ;` were accepted;
  - stage sets and indexed params were quadratic in their size;
  - a UTF-8 byte-order mark started a bogus constraint; control
    characters in names reached LP names, logs and error messages.
  `enable = false` restores the unbounded behaviour except for the
  crash / poisoned-LP guards.  `gtopt_check_pampl` enforces the same
  limits (check `limits`) and no longer crashes on non-UTF-8 files.

- **ClusterFuzzLite runs the libFuzzer targets in public CI.**  The
  parser targets in `fuzz/` (planning JSON, PAMPL and constraint
  expressions, CSV / Parquet tables, basis files, `.gtopt.conf`, solver
  parameter files, the plugin ELF reader) are built by
  `.clusterfuzzlite/` (OSS-Fuzz base-builder pinned by digest, the
  audited Arrow/Parquet) with AddressSanitizer.  Pull requests that
  touch C++ sources, the harnesses or the build get 5 minutes of
  code-change fuzzing; master is batch-fuzzed for 30 minutes every week
  with a kept corpus.  See fuzz/README.md, "ClusterFuzzLite".

- **Code-scanning hardening.**  The guiservice token-login redirect
  stays same-origin (a `//host` or `/\host` path can no longer become a
  protocol-relative redirect); the docs workflow pins its pip installs
  and `guiservice_plus.sh` installs from the committed
  `package-lock.json`.

- **Arrow/Parquet pinned and enforced.**  The audited
  version in `tools/dep_audit.lock` (`pkg-config:arrow` /
  `pkg-config:parquet`, now 26.0.1) is the single source of truth:
  `cmake_local/ArrowPin.cmake` asks `find_package(Arrow 26)` /
  `find_package(Parquet 26)` (other majors on the path are skipped) and
  runs `tools/check_dep_audit.py` on the version it found, so the
  configure fails on any other Arrow/Parquet, naming what it found.
  `-DGTOPT_ALLOW_UNPINNED_ARROW=ON` (default OFF) builds anyway with a
  loud warning.  `check_dep_audit.py` gained `--only`, `--installed
  NAME=VERSION` (the version CMake found, also when pkg-config does not
  know the library) and `--require`, and no longer skips a missing
  dependency silently.  pyarrow is pinned to the same major
  (`pyarrow>=26,<27`); `install.sh`, `tools/setup_sandbox.sh` (also
  `--check`), the CI APT action and BUILDING.md install exactly the pin.
  BUILDING.md now states that build-tree binaries are not portable
  between hosts.

- **Auditable cut files, part 2.**
  - Parquet cut files carry the manifest and signature in their
    key-value metadata (`gtopt.cut_manifest`, `.minisig`) with the same
    format-independent payload hash as the text form; gtopt and
    `gtopt-cuts` detect the format on load, and the new
    `gtopt-cuts convert` keeps the signature valid.  The SDDP Parquet cut
    file embeds the manifest with `integrity_options.cut_parquet_manifest`
    (unset: follows `cut_text_output`).  `plp2gtopt` / `plexos2gtopt`
    gain `--cut-format text|parquet`.
  - Hot-start cuts (`cuts_input_file`) may be certified text / Parquet
    files: verified (`hot_start_cut_verify`), spliced per phase
    (`hot_start_cut_splice`, `_phase_map`, `_state_map`,
    `_source_discount_rate`, `_pv_offset_hours`) and converted;
    `gtopt-cuts transform --role hot-start` gives the same cuts offline.
  - Cascade level-to-level cut files are sealed (`cascade_cut_seal`,
    default on): per-run ephemeral HMAC key, run-id guard, row digest,
    atomic 0600 writes.
  - Cut units go through the strict SI catalog (`units_mode`; `KWh` is
    refused); the catalog gains `dam3`, `CMD` (cumec-day) and `CLP`.
  - Converter cut manifests (`plp2gtopt`, `plexos2gtopt`) record the
    source discount rate as gtopt resolves it (simulation, else options)
    and the per-phase table with start / end hours and the discount
    factor the cuts carry.  This includes PLP's `1/FactTasa` stage
    factors, flagged as `stage_discount_overrides`.  A PV-offset splice
    of such a source uses the recorded factor instead of the annual rate.

- **Auditable, signed Benders cut files.**  Cut CSVs get a
  sidecar manifest:
  - origin, status, producer and run id, case hash;
  - horizon, phases, representative point, discount convention;
  - units with `{unit, scale}`;
  - per-state identity, including the LP column names;
  - a format-independent canonical payload SHA-256;
  - lineage.

  A minisign `.minisig` signature reuses the existing Ed25519 stack.
  `integrity_options.cut_verify = off | warn (default) | strict` and
  `cut_trust_dir` control the check on load.

  Boundary cuts from a longer or differently discounted run are
  adapted automatically (`future_cost_array[].cut_splice = auto`):
  present-value shift, closest-phase selection with a mismatch warning,
  scene re-weighting, unit conversion, and state matching by
  class + name, then uid.  Manual overrides: `cut_scale`,
  `cut_phase_map`, `cut_state_map`, `cut_source_discount_rate`,
  `cut_pv_offset_hours`, `cut_missing_state`.  Each step is logged and
  recorded in the run manifest's `cut_audit`.

  Other additions:
  - SDDP writes audited text cuts with `integrity_options.cut_text_output`;
  - `plp2gtopt` writes certified planes (`--cut-sign-key`,
    `--cut-validate`, `--no-cut-manifest`);
  - the new `gtopt-cuts inspect | verify | certify | transform | keygen`
    tool (Python package `gtopt_cuts`).

  See [Cut auditing](docs/cut-auditing.md).

- **Strict JSON input check**.  Planning
  files, `--set` overlays and user-constraint JSON files are checked
  against the JSON contracts before daw_json_link parses them: integer
  members out of range (`"uid": 4294967297` used to wrap to 1), values of
  the wrong JSON type (`1.5` in an integer became 85, `[1,2]` in a string
  became `"[1,2]"` when the member came out of order), invalid numbers,
  literals and escapes (`-`, `1.`, `\u12G4`, lone surrogates, `\u0000`,
  `\x`), numbers outside the double range (`1e-400` became `+inf`),
  duplicate members (last one won) and an unknown `directive.kind`
  (became `regrange`) are now errors naming the file, the JSON path, the
  value and its line / column.  Valid input parses as before.
  `--json-lenient` (or `GTOPT_JSON_LENIENT=1`) restores the old parse.

- **`tools/check_dep_audit.py` checks installed versions** too:
  `tools/dep_audit.lock` rows prefixed `pkg-config:`, `pypi:` or `cmd:`
  (Arrow / Parquet, compression libraries, pyarrow, openpyxl, lxml,
  defusedxml, mdbtools) are compared with the version installed on the
  host; `--no-installed` checks the CPM pins only.

- **Release signing and `SECURITY.md`**.  A tag-triggered
  `.github/workflows/release.yml` (public repository only) builds the
  release tarball and the SBOM `gtopt.cdx.json`, writes `SHA256SUMS`,
  signs the assets with minisign when the repository secret
  `GTOPT_RELEASE_MINISIGN_KEY` (and `GTOPT_RELEASE_MINISIGN_PASSWORD`) is
  set (skipped with a notice otherwise), adds GitHub build-provenance and
  SBOM attestations, and uploads to a draft release.  New
  `tools/sign_release.sh` / `tools/verify_release.sh`.  `SECURITY.md`:
  supported versions, private reporting through GitHub private
  vulnerability reporting, response targets, scope.  See
  [Release signing](docs/security.md#release-signing).

- **Run integrity records (opt-in, `options.integrity_options`).**
  `manifest` / `--manifest` writes `gtopt_manifest.json`: the SHA-256 of
  every file the run read (planning JSON, PAMPL, input tables with the
  format variant opened, apertures, MIP start, cuts, `.gtopt.conf`,
  solver `.prm` files), of the gtopt binary and the solver plugins
  (hashed before `dlopen`), the resolved options, argv, `GTOPT_*`
  environment, solver version and the model input hash (SHA-256 of
  `gtopt_state.json`); an `audit` block in `solver_status.json`,
  `gtopt.manifest_id` metadata in Parquet outputs and cut files (cut
  files also carry a SHA-256 hash chain, `gtopt.cut_chain`), and a
  `provenance` member in `planning.json` (accepted on reload, recorded as
  `parent_manifest_id`).  `fingerprint_level` 2 adds per-element value
  Merkle digests and class incidence to the LP fingerprint, 3 the exact
  flat-LP hash.  `deterministic` / `--deterministic` runs with one solver
  thread, fingerprint level 3 and the manifest.  Independent Python
  verifiers: `gtopt_check_fingerprint manifest verify|show|diff`,
  `values-check`, `values-diff` and `reproduce`.  See
  [IntegrityOptions](docs/planning-options.md#integrityoptions-fields).

- **Software bill of materials.**  `tools/generate_sbom.py`
  writes a deterministic CycloneDX 1.5 SBOM (CPM dependencies with their
  pinned commits, HiGHS, Python lock entries with hashes, system library
  versions and the SHA-256 of the binary and plugins); `--check-pins`
  fails on a dependency pinned by a movable tag.  CI attaches
  `gtopt.cdx.json` to the binary artifact.  The pinned HiGHS is verified
  against its commit after cloning (CI and `install.sh`), `uv` / `ruff`
  are pinned to exact versions in CI and tectonic is a checksummed
  release download.  Signed releases: see
  [docs/security.md](docs/security.md#release-signing).

- **Fuzz targets for the input parsers.**  libFuzzer targets in
  `fuzz/` (planning JSON, PAMPL, CSV / Parquet tables, basis files,
  `.gtopt.conf`, solver parameter files and allow-lists, the plugin ELF
  reader) with a committed seed corpus, built with
  `-DGTOPT_BUILD_FUZZERS=ON` (clang) and run under ASan + UBSan by
  `tools/run_fuzzers.sh`; the seed corpora replay as ctests in a fuzz
  build.  The local nightly runs every target (stage 3e, `--skip-fuzz`).
  See [fuzz/README.md](fuzz/README.md).

- **Solver plugin trust controls.**  Every plugin file is hashed
  (SHA-256) before `dlopen`; the hash is logged, shown by `--solvers` and
  recorded in `solver_status.json` (`solver_plugins`).  Opt-in
  `--plugin-trust strict` (`$GTOPT_PLUGIN_TRUST`, CMake
  `GTOPT_PLUGIN_TRUST_DEFAULT`) pins the plugin directory
  (`GTOPT_PLUGIN_PINNED_DIR`, default `<exe>/../lib/gtopt/plugins`;
  `$GTOPT_PLUGIN_DIR` ignored), refuses plugins not owned by root / the
  running user or writable by group / others, and drops solver parameters
  that name files or servers.  `--plugin-allowlist FILE` (sha256sum
  format) and `--solver-param-allowlist FILE` restrict plugins and
  parameter names in any mode.  `$GTOPT_PLUGIN_DIR` is logged at info
  level.  Defaults unchanged.  See
  [Security](docs/security.md#solver-plugin-trust---plugin-trust---plugin-allowlist).

- **Opt-in path sandbox (`--sandbox-root DIR`, `$GTOPT_SANDBOX_ROOT`).**  Every
  case path read or written (planning JSON, input tables,
  `system_file`, `user_constraint_file`, `param_file`, cut / basis /
  MIP-start files, outputs, logs, dumps, trace) must resolve beneath the
  root; violations, including symlink escapes, are input errors (exit 2).
  Tables and cut files are opened with `openat2(RESOLVE_BENEATH)`, written
  files are never followed through a symlink, new files / directories get
  mode 0640 / 0750, and parse errors stop echoing file bytes.
  `--sandbox-read-root` adds read-only roots, `--sandbox-no-symlinks`
  refuses all symlinks.  Without the flag nothing changes.  See
  [Security](docs/security.md#path-sandbox---sandbox-root).

- **Signed run policy (`--policy FILE`, `integrity_options.policy_file`).**  An
  approver signs a JSON policy (format `gtopt-policy`) with
  the stock `minisign` tool; gtopt verifies the Ed25519 signature
  (libsodium, now a required build dependency: `libsodium-dev`) against
  a trusted key -- compiled in with `-DGTOPT_POLICY_PUBKEY_FILE=...`, or a
  root-owned `/etc/gtopt/policy.pub` (no symlinks, not group/world
  writable; never the case directory, `.gtopt.conf` or the environment)
  -- before anything is solved, and enforces its rules: allowed solvers,
  solver plugin hashes (checked before `dlopen`), binary hash, input file
  hashes, the merged-model hash, pinned options, minimum fingerprint
  level, deterministic mode, input limits, expiry and no `GTOPT_TEST_*`
  hooks.  Any failure is fatal (manifest status `policy_rejected` /
  `policy_violation`); the manifest's `policy` member records the policy
  hash, signer key id and result.  Off by default.  Independent verifier
  and approver helper: `gtopt_check_fingerprint policy
  verify|check|init|keyid` (PyNaCl, new pinned dependency).  See
  [docs/security.md](docs/security.md#signed-run-policies---policy).

- **GUI service security**: access-token authentication on non-loopback
  binds, security headers and bounded uploads (see
  `guiservice/INSTALL.md`).

- gtopt now checks that each solver plugin it loads is the one built
  with it and that it runs with the solver library it was compiled
  against.  It compares the plugin's build-id with the
  `<plugin>.so.build-id` manifest written next to it, the plugin's
  gtopt build with its own, and the solver version the plugin was
  compiled against with the version of the library loaded at run time
  (for example an old `libhighs.so.1` found through `LD_LIBRARY_PATH`).
  The new option `--plugin-check warning|error` (environment variable
  `GTOPT_PLUGIN_CHECK`) decides what a failed check does: `warning`
  logs it and loads the plugin; `error` refuses it.  See
  `docs/solvers.md`, "Plugin integrity".

- **gtopt refuses a HiGHS other than the pinned release at run time.**
  The HiGHS plugin carries `GTOPT_HIGHS_PIN_VERSION` (1.16.0, the version
  the goldens are generated with); when the `libhighs` loaded at run time
  is another release (e.g. the distro 1.12), the plugin is refused with
  the found and expected versions, the library path and how to fix it,
  and `--solver highs` fails instead of using another solver.  It only
  warns when the plugin was built with `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON`
  (as `install.sh` does), with `GTOPT_HIGHS_ALLOW_UNPINNED=1`, or under
  `--plugin-check=warning`.  `gtopt --solvers` shows the pin.  An
  unavailable solver requested by name now also lists why its plugin was
  refused.  See `docs/solvers.md`, "Solver version pin (HiGHS)".

- **gtopt refuses a foreign solver library even when it reports the right
  version.** Each plugin records, at build time, the GNU build-id (else
  the SHA-256) of every shared library it links; at load gtopt compares
  it with the solver library actually mapped in the process.  A fake
  `libhighs.so.1` found through `LD_LIBRARY_PATH`, an `LD_PRELOAD` that
  interposes the solver's functions, or a library replaced in place is
  refused with the loaded and expected path and build-id (overrides:
  `GTOPT_<SOLVER>_ALLOW_UNPINNED=1` or `--plugin-check=warning`; a
  plugin built with `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` still refuses a
  foreign library).  Applies to every plugin with a shared solver
  library; statically linked solvers (CPLEX) report `static`.  See
  `docs/solvers.md`, "Solver library identity".

- **New CMake option `GTOPT_SOLVER_LIB_FULL_HASH` (default `OFF`).** When
  `ON`, each plugin also records the SHA-256 of every linked solver
  library and gtopt hashes the loaded library file at start: a modified
  copy that kept the original build-id is refused (`SHA256 MISMATCH`).
  `gtopt --solvers` shows whether it is active and `sha256 verified`.

- **Fixed: the LP fingerprint SHA-256 was not standard SHA-256** (the
  message schedule's sigma1 shifted by 2 instead of 10).  `sha256_hex()`
  is now FIPS 180-4 (checked against the NIST vectors) and shared with
  the solver-library identity check; LP fingerprint hashes (`col_hash`,
  `row_hash`, `structural_hash`) change value and now agree with
  `gtopt_check_fingerprint` (Python `hashlib`).  No fingerprint goldens
  are stored in the repository.

- **`GTOPT_SOLVER` naming a refused plugin is now an error.** When the
  solver named by `GTOPT_SOLVER` belongs to a plugin refused by an
  integrity check (build-id, build tag, version, shadowing, HiGHS pin),
  gtopt fails like an explicit `--solver` (same error, exit code 3)
  instead of silently falling back to another solver.  A solver with no
  plugin still warns and falls back.  `GTOPT_SOLVER_FALLBACK_ON_REFUSED=1`
  restores the fallback for refused plugins.

- **`--plugin-trust strict`: every failed plugin check is a hard error**.
  Permissions / ownership, allow-list (hash or unreadable list),
  build-id / manifest, build tag, solver-library identity, version and
  pin, load errors and a failed solver probe now stop the run with exit
  code 2 (`plugin trust 'strict' refused the solver plugins: ...`) instead
  of skipping the plugin and falling back to another solver; `gtopt
  --solvers` / `--check-solvers` exit 2 too.  Strict mode forces
  `--plugin-check=error` and ignores `GTOPT_<SOLVER>_ALLOW_UNPINNED`, the
  `-DGTOPT_<SOLVER>_ALLOW_UNPINNED=ON` build flag and
  `GTOPT_SOLVER_FALLBACK_ON_REFUSED`.  Standard mode is unchanged.

- **Docs: the path sandbox stays command-line / environment only**:
  no planning-JSON, `--set` or `.gtopt.conf` key, so a case cannot relax
  its own sandbox ([Security](docs/security.md#path-sandbox---sandbox-root)).

- **Solver plugins that fail the integrity check are now refused by
  default.** The default of `--plugin-check` is `error` (it was
  `warning`): a plugin from another build tree, a stale install, a
  plugin without its `.so.build-id` manifest, or a solver library
  shadowed through `LD_LIBRARY_PATH` is not loaded.  The default is
  set at build time with the new CMake option
  `GTOPT_PLUGIN_CHECK_DEFAULT` (`error` or `warning`, checked at
  configure time); `$GTOPT_PLUGIN_CHECK` overrides it and
  `--plugin-check` overrides both.  `gtopt --help`, `gtopt --version`
  and `gtopt --solvers` show the effective mode and where it comes
  from.  Plugins built and installed with the same gtopt load as
  before.  To load a mismatched plugin anyway, pass
  `--plugin-check=warning` or set `GTOPT_PLUGIN_CHECK=warning`.  The CI
  artifact now ships each plugin's `.so.build-id` manifest.

- **JSON input: data after the top-level object was silently ignored**
  (two concatenated documents parsed as the first one only).  Planning,
  `--set` and user-constraint JSON now reject anything but whitespace and
  `#` comments after the document; user-constraint JSON also parses
  reals precisely.  The naming / units registries parse an
  owned copy so the JSON library never reads past their input.

- **JSON input: a string option holding a number or literal could make
  the JSON library read past the value** (wrong value or a read past the
  buffer).  gtopt now parses with daw_json_link's bounded scanner
  (`StrictParsePolicy`, `json_document()`); valid input parses
  identically.  Found by `fuzz/fuzz_planning_json`; reported upstream as
  beached/daw_json_link#508.

- **PAMPL: a bare constraint expression after any other statement could
  re-read earlier input** (wrong constraints, or an endless loop): the
  rewind after a non-header word rebuilt the scanner with a position of
  the previous scanner.  Found by `fuzz/fuzz_pampl`.

- **Plugin identity check: an out-of-spec PT_NOTE alignment made the ELF
  note walker loop forever** on a crafted file; the alignment is now
  read as 4 or 8 only.  Found by `fuzz/fuzz_elf_identity`.

- **spdlog 1.17.0.**  The CPM pin moves from 1.15.x to v1.17.0
  (commit 79524ddd08a4), past CVE-2025-6140 (scoped_padder resource
  consumption, fixed in 1.15.2).  gtopt still builds spdlog with
  `SPDLOG_USE_STD_FORMAT`, so the bundled {fmt} 12 of 1.16/1.17 is not
  used.  The shared library SONAME becomes `libspdlog.so.1.17`; the
  release / CI packaging steps ship that name.

- **cross-spawn 7.1.2 in the web frontends.**  `webservice` and
  `guiservice-plus` pin `cross-spawn` through an npm `overrides` entry
  (`^7.1.0`); both lockfiles resolve 7.1.2, past GHSA-ghv9-86vm-4v8m
  (command injection on Windows when spawning batch files, fixed in
  7.1.0).  It is a transitive dev dependency (eslint, jest tooling).

- **Run-policy rules for case credentials and a state-unit check of cut
  files**
  ([docs](docs/security.md#case-credentials-and-run-certificates)).  The
  signed run policy gains `integrity.min_input_verify` (e.g. `"strict"`:
  the run refuses unless `input_verify = strict`, "run policy requires
  input_verify=strict, got warn") and `case_signing_keys`, an allow-list
  of case-signing public keys: a credential signed by any other key is
  refused even when that key is in `case_trust_dir`.  The case credential
  records the units of the case's state variables (`state_variables`)
  and every loaded boundary / hot-start cut file is checked against them
  (`strict` error, `warn` warning, `off` nothing); older credentials
  without units still verify, with a note.  Python twin:
  `gtopt_check_fingerprint policy init --min-input-verify --pin-case-keys`,
  `policy check`, `gtopt-case certify [--no-state-units]` and
  `gtopt-case verify CUTS --case CASE`.  Without the new members nothing
  changes.

## [1.2.0] - 2026-11-24

GTOpt 1.2.0 adds natural-gas networks, a much richer reserve and
unit-commitment model, and an SDDP solver that is faster and stricter
about when it reports convergence.  A systematic review of how the
optimisation model is built also found and fixed many cases where an
element was cheaper, freer or more constrained than intended.  Several
defaults changed, so results of existing cases can move: read *Changes
that affect your results* before comparing with 1.1.0.

### Highlights

- **Gas and power in one model.** Gas nodes, pipelines with line pack,
  compressors, supplies, demands and gas-fired turbines can be optimised
  together with the electrical system, with nodal gas prices next to the
  electricity prices.
- **Realistic reserve requirements.** Reserve needs can follow load,
  system inertia, the largest contingency and line flows, block by block,
  and batteries can only offer reserve they can actually deliver.
- **Better prices from unit-commitment runs.** Choose how prices are
  derived from a commitment schedule (fixed, relaxed or fast-start
  pricing) and compute the matching uplift payments.
- **SDDP you can trust.** Faster backward passes, and the solver no
  longer reports convergence on a large gap, on bounds inherited from a
  previous cascade level, or while some hydrology samples are
  infeasible.
- **Losses without phantom flows.** Loss modelling now resists the
  artificial loss "burning" that negative nodal prices can induce, and
  very low-impedance branches are modelled as ideal ties.
- **Value of lost load as a curve.** Load shedding can be priced in
  steps, as in operator and regulatory practice.
- **More systems to read.** PLEXOS 8.1 to 10.0 models, the AEMO ISP as a
  monthly expansion model, the clustered unit-commitment benchmarks, and
  reserve test systems from Sienna and RTS-GMLC.

### Changes that affect your results

#### Costs and penalties

- **Unserved energy is priced at 1000 $/MWh by default.** A case that
  did not set `demand_fail_cost` used to shed load for free; it now
  serves it.  Set `demand_fail_cost: 0` for the old behaviour.
- **Penalties are weighted like every other cost.** Soft user-constraint
  penalties, water-right deficit costs and junction drain costs are now
  multiplied by scenario probability, discount factor and block duration.
  Multi-scenario, discounted or multi-hour-block cases see different
  trade-offs; single-scenario hourly cases do not change.
- **Met reserve requirements no longer lower the objective.** The
  reported total cost is the real operating cost; dispatch and prices do
  not change.
- **Start-up cost in the first hour** follows how long the unit has been
  off (hot, warm or cold start) instead of always being a cold start.

#### Network and losses

- **Losses carry a small cost** (`loss_cost_eps`, now 0.1 $/MWh).  This
  removes simultaneous flow in both directions and the loss "burning"
  that small negative prices can cause; total losses are practically
  unchanged.  Set it to 0 for the old formulation.
- **Flow beyond the loss envelope is priced** (`loss_overflow_cost`,
  default: the case's unserved-energy cost), so overloaded lines cannot
  absorb energy as fictitious losses.
- **Zero- or near-zero-reactance branches are ideal ties** (equal
  voltage angles at both ends) instead of uncontrolled DC links that
  could act as free phase shifters.  `tiny_reactance_mode: dc` restores
  the old treatment.
- **Angle scaling is back to its documented meaning** (`scale_theta`
  multiplies the angle; 1000 = milliradians).  Cases that carry a very
  small value such as `1e-4` get a warning and should invert it or drop
  it.  Angle limits are now derived from the network whenever they are
  not set, so they can no longer cap line flows by accident.
- `piecewise_direct` losses charge the full transmission toll per MWh.

#### Unit commitment and storage

- **Commitment on non-chronological stages.** Units with a commitment
  now get an on/off status and minimum stable level in every block of
  load-duration or representative-block stages (start-up, ramps and
  minimum up/down need chronology and are skipped there).  The former
  simple commitment element is merged into the regular one.
- **Reserve and inertia from committed units** respect the unit's
  minimum stable level and its on/off status, so an off unit cannot
  offer reserve and down reserve is no longer free at minimum load.
- **Battery minimum discharge** is a hard floor again for batteries
  without commitment.
- **Batteries with commitment cannot charge and discharge in the same
  block** (`exclusive_charge_discharge`, default on), so they cannot burn
  surplus energy through round-trip losses under negative prices.  Set it
  to `false` to allow simultaneous operation.
- **Hydrogen and thermal storage carry their level between stages** by
  default instead of closing a cycle in every stage (#546).
- **Fuel limits count the real fuel burn**, including piecewise and
  hourly heat rates and no-load fuel (#545).
- **Existing capacity of an expandable unit is no longer bought again**
  in its first expansion stage, which lowers the objective of such
  expansion cases.

#### Hydro and water rights

- A reservoir without an explicit flow-to-volume conversion now uses
  0.0036 hm³ per m³/s·h, as documented (the JSON default was 1000 times
  larger).  Set `flow_conversion_rate` if your case relied on it.
- Global spill and use values apply only to the water rights they are
  meant for; usage-cost rights are no longer capped at zero flow; rule
  curves read the stage-start volume; the pass-through arc of a flow
  right exists only when requested (`use_bypass`) and appears in the
  output.

#### SDDP and cascade

- **Stricter convergence.** A "stationary" stop now needs the run's own
  iterations and a gap below 2 % (was 5 %), and an iteration in which
  some hydrology samples were infeasible is never declared converged
  (#551).  Short runs may run a few more iterations; the end-of-run
  summary reports how many samples were dropped and where.
- **Hydrology samples are solved scene by scene** by default, reusing
  each solve's basis; bounds are the same, the backward pass is much
  faster (`aperture_chunk_mode: per_aperture` restores the old grouping).
- **The future-cost floor comes from the cuts.** Models with only
  non-negative costs that relied on an implicit floor of zero should set
  `alpha_min: 0`.
- **Cuts built with Ruiz scaling had wrong slopes**, so bounds could
  cross.  Cut files saved by such runs should be regenerated.
- Setting the number of hydrology samples to 0 now means none (a
  deterministic backward pass), and the per-sample time limit is 30 s.

#### Outputs

- Dual (price) tables list every block, zeros included.
- Element and block identifiers in Parquet outputs are 32-bit integers;
  large identifiers were previously wrapped.
- Renewable spillover is computed from availability minus dispatch;
  availability is capped at the unit's maximum output.

#### Configuration

- A `.gtopt.conf` in the working directory is no longer read; pass it
  with `--config`.  Options in the config file now only fill values the
  case and the command line leave unset.
- `annual_loss` is renamed `annual_standing_loss` (self-discharge while
  stored); the old name still works with a warning.

#### Converted cases

- **PLEXOS:** units without a real commitment decision are LP-relaxed
  (`--uc-relax none` for all-integer); reserves are modelled with the
  native reserve requirements (`--reserve-model uc` for the old
  emulation); constraints without a penalty price are hard, as in
  PLEXOS; lines PLEXOS does not enforce get non-binding limits; lossless
  transformers get a correct per-unit susceptance (flows and prices
  change); fuel transport charges scale with heat rate; battery
  self-discharge comes from the PLEXOS data.
- **PLP:** a battery charged by a co-located plant no longer curtails
  that plant (the plant stays on the grid and the battery charge is
  limited to its output); lines PLP treats as lossless stay lossless;
  solar and wind profiles are written per unit (re-convert affected
  cases); zero-cost soft minimum volumes are no longer emitted.
- **PSR SDDP:** branch impedances are read as % on 100 MVA (they were
  read as ohms, turning real circuits into ideal ties), and imports are
  unavailable in hours without an offer.

### New modelling capabilities

#### Network and losses

- Branches with zero or tiny impedance can be modelled as ideal ties or
  as DC links (`tiny_reactance_mode`).
- A priced overflow tier for losses beyond a line's loss envelope
  (`loss_overflow_cost`, per case or per line).

#### Unit commitment and reserves

- **Pricing modes** for commitment runs (`pricing_mode`: `fixed`,
  `relaxed`, `fast_start`), with automatic fast-start classification and
  a `gtopt_pricing_uplift` tool for make-whole and lost-opportunity
  payments.  Validated against the classic pricing literature examples.
- **Dynamic reserve requirements**: the requirement in each block is the
  largest of several planes combining load, inertia, the largest
  contingency and line flows; load enters from forecast data so reserves
  do not distort energy prices.  Equality requirements, surplus prices
  and per-plane prices are available.
- **Contingency candidates** (generators, loads or lines whose loss sets
  the requirement), **inertia credits** when enough units of a group are
  on, **cold (offline) reserve**, symmetric up/down offers, shared
  headroom and per-zone effectiveness factors.
- A check that lists every way a reserve requirement depends on dispatch
  and could create negative price credits (`reserve_coupling`).
- **Feasible commitment starting points** for large MIPs, and every MIP
  that stops at a time limit is re-solved with its commitment fixed, so
  costs, dispatch and prices are consistent.

#### Storage and batteries

- **Battery reserve deliverability**: reserve offers are backed by power
  headroom and enough state of charge to sustain them, and deployment
  energy is charged to the battery itself.
- **Battery power expansion**, with an optional fixed energy-to-power
  ratio for new storage.
- Storage can be **retired** during the horizon; a unit commissioned
  later starts from its stated initial level.

#### Demand

- **Stepwise value of lost load** per demand (`fail_segments`) or for the
  whole case (`demand_fail_segments`), with one shedding output per step.

#### Gas and emissions

- **Gas networks**: nodes with pressure limits and gas prices, pipelines
  (Weymouth flow with optional line pack and elevation), compressors
  (gas- or electric-driven, with fuel use), supplies with volume
  allotments, demands, and gas turbines linked to their generators with a
  minimum supply pressure.  Meshed networks are solved by successive
  linearisation.
- **No-load fuel** for committed units, fuel-based emission rates, and
  emission zones limited to a set of buses (#545).

#### Decision variables and user constraints

- **Here-and-now decisions** that take one value across all hydrology
  scenarios (`nonanticipative`), for example an LNG cargo plan fixed
  before inflows are known.
- Case-wide decisions that span all planning phases, integer decision
  variables, user constraints active only in some stages, and
  stage-average constraints in PAMPL files.

#### Converters

- **PLEXOS**: versions 8.1, 9.0 and 10.0; native reserve and battery
  reserve mapping; inflexible LNG tanks; horizon truncation with end
  conditions; emission tracking of imports; initial generation for ramp
  limits; AEMO ISP network augmentations by development path and a new
  monthly multi-year expansion model of the AEMO ISP (prototype).
- **PLP**: all failure (falla) tiers as a value-of-lost-load curve
  (`--falla-segments all`); loss tangent count selection
  (`--loss-tangents`, default `double` = one tangent per PLP loss
  segment in each flow direction).
- **PSR SDDP**: the full deficit cost curve (`--deficit-segments all`).
- **New converters and inputs**: `cucdata2gtopt` (the clustered
  unit-commitment benchmarks on the IEEE 39- and 118-bus systems),
  `gasnet2gtopt` (gas networks and published benchmarks), Sienna reserve
  test systems, and RTS-GMLC reserves and inertia.

#### Tools

- **Data-quality checks** after every conversion and before every solve:
  implausible line impedances and voltage levels, profiles outside 0-1,
  zero-capacity units with commitment, rewards above failure costs.
- **Topology check per stage**: electrical islands, zones and
  interconnectors as the network changes over time.
- **Network reduction** to zones (for example one bus per country) while
  keeping chosen interconnectors.
- `gtopt-fetch` downloads and verifies public operator data.
- SDDP and cascade runs can write full results for every cascade level.

### Improvements

- The SDDP log explains why each run stopped and how much solver effort
  each pass took, and reports the upper bound net of irrigation
  agreement rewards and the effect of end-of-horizon cuts on the gap.
- Unknown option or mode names are errors instead of silently falling
  back to a default formulation; invalid couplings between elements
  (for example a turbine active while its generator is not) are reported
  before the solve.
- `gtopt --version` and every result file record the exact program
  version that produced them.
- Settings priority is clear: command line, then `--set`, then the case
  file, then `.gtopt.conf`, then defaults.
- Solver parameter files are found next to the case, follow the solver
  actually used, and are recorded for reproducible re-runs; a solve time
  limit is one budget per solve.
- The installer can select and auto-detect solvers.

### Fixes

#### Network and losses

- Kirchhoff's voltage law is kept on all surviving loops when a line is
  out of service in some blocks.
- A line's loss envelope no longer caps its flow.

#### Unit commitment and reserves

- Reserve rows of units referenced by name and by number now match;
  units with both a minimum and a maximum number of starts build
  correctly; relaxed commitments report their actual status.
- Inertia contributions use the committed minimum output and are capped
  at the unit rating.

#### Storage and batteries

- Storage commissioned after the first stage no longer starts with free
  stored energy; out-of-service storage and converters no longer produce
  energy, heat or hydrogen; expandable converters pay for the capacity
  they use.
- Batteries with commitment have separate charge and discharge decisions
  again, so they can operate with both minimum charge and discharge
  levels.

#### Hydro and irrigation

- The water value of a spilling reservoir is correct with multi-hour
  blocks; water-right ledgers debit and credit in the documented
  direction.
- Irrigation agreements follow the PLP rules more closely (Laja
  withdrawal cap at the stage-start filtration, no reward for undelivered
  water).
- Converted PLP seepage no longer caps the upstream reservoir when the
  downstream outlets are too small.

#### SDDP and cascade

- Phases with several stages keep their storage chain after the first
  phase (storage used to restart from its initial level, giving free
  water); capacity built mid-horizon is carried to later phases.
- Loaded cuts apply to the end-of-phase volume; the first cut of each
  cell no longer gives an invalid lower bound with negative costs.
- With model reduction on, each hydrology sample sees its own inflows.
- The run status file always ends with a final status.

#### Gas and emissions

- Gas line pack cannot be refilled for free between stages; emission
  and fuel penalty costs are reported on the right basis.

#### Converters

- **PLEXOS:** batteries with zero rating are out of service, charge
  power uses the real rating, hourly bound and minimum-volume files are
  aligned to the right dates, and restarts after outages are allowed.
- **PLP:** the first boundary cut of the PLP cut file is kept; reduced
  cascade networks load correctly.
- **PSR SDDP:** negative water values are kept in the boundary cuts.
- **Sienna:** thermal minimum output applies only when committed (units
  were forced on all day).  The converter is now `sienna2gtopt`;
  `sienna_to_gtopt` still works as a deprecated alias.

#### Interfaces

- Result summary and time-series export tools read the current output
  layout; the topology checker handles lines defined in data files; the
  monitor exits when a run ends.

### Performance

- SDDP backward pass much faster by default (hydrology samples solved in
  sequence on one model with basis reuse), forward solves start from the
  latest backward basis, and a redundant re-solve after each cut is
  skipped.
- Lower memory use for large SDDP cases (shared, compressed model
  snapshots across scenarios).
- Solver warm starts keep the case's solver settings (threads,
  tolerances, time limits), and parameter files are read once per run.

### Security

- LP debug compression no longer goes through a shell; the external
  compressors are started directly with an argument list.
- Stages whose block range falls outside the block list, very deeply
  nested constraint expressions and very large index sets are rejected
  with an error instead of being processed.
- `.gtopt.conf` is no longer read from the current working directory
  (search order `--config`, `$GTOPT_CONFIG`, `~/.gtopt.conf`).
- Builds are hardened by default (stack protection, control-flow
  protection, fortified library calls, read-only relocations), and the
  binary and plugins no longer search the current directory or the home
  directory for libraries.
- Cascade cut files are written to a private temporary directory.
- The GUI service accepts only loopback or explicitly allowed host names
  (`GTOPT_GUI_ALLOWED_HOSTS`), requires its own header on write
  requests, and escapes case values it displays.
- Automatic LP diagnostics never send a model to the public NEOS server.
- The binary download helper accepts only verified artifacts of this
  repository.
- Operator API keys are read only from environment variables and are
  never written to logs.
- Python dependency minimums raised to versions without known
  advisories.

## [1.1.0] - 2026-11-20

GTOpt 1.1.0 is the first release with packaged binaries, and it widens
the set of real systems GTOpt can read.  Highlights:

- **Ready-to-run binaries**: a Linux x86_64 build (Ubuntu 24.04+,
  Debian 13+) with the HiGHS and COIN-OR CBC/CLP solver plugins, its
  debug symbols, and the Python tools as a wheel (`gtopt_scripts`), all
  with SHA-256 checksums.
- **More PLEXOS models**: `plexos2gtopt --plexos-model` converts general
  multi-model PLEXOS databases for a chosen window (used for the Irish
  SEM model), and `plexos2gtopt.aemo_isp` builds dispatch weeks from the
  AEMO 2026 ISP model of the Australian NEM (prototype).
- **Transmission planning inputs**: `plp2gtopt` reads the CEN works plan
  (`mantlin.csv`), so the PET 2027 transmission planning bases convert
  with lines entering service and changing ratings as planned.
- **Other converters**: `psse2gtopt` cost and line-limit overlays and
  voltage-dependent loads; `pp2gtopt` time series and representative
  blocks; `sddp2gtopt` multi-file PSR SDDP cases.
- **Real cases**: the companion repository
  [gtopt-cases](https://github.com/gtopt-community/gtopt-cases) with
  cases from Australia, Chile, Guatemala, Ireland, Peru and Poland.
- **One home for end-of-horizon cuts**: `FutureCost` is now the single
  source of the boundary cuts and every converter emits it; the old
  boundary-cut option keys still work as deprecated aliases
  (`tools/migrate_future_cost.py` rewrites them).
- **Inspection**: LP files can also be written as MPS, with an optional
  scaling sidecar; `gtopt --version` reports the exact build revision.
- **Fixes**: code-scanning security findings in the GUI service, the
  water-value unit of PLP boundary cuts, and Python data files missing
  from wheel installs.

Upgrading from 1.0.0: cases keep working; run
`tools/migrate_future_cost.py` to move deprecated boundary-cut keys to
`FutureCost`, and see *Deprecated* below.

The detailed list of changes follows.

### Added

- **`pp2gtopt` monthly stages with representative blocks**:
  `--stage-period month|week|day` (calendar dates from a date column,
  `--start-date`, or a non-leap 2023 default) and `--block-method
  ldc|hour-of-day` with `--blocks-per-stage X` build non-chronological
  blocks (net-load-duration-curve groups, `--ldc-key`, `--ldc-split
  hours|energy`; or typical-day hour groups) with every element averaged
  over the same hours, preserving each element's energy per stage.
  `BlockHourMap/block_hour_map.parquet` (+ `simulation.block_hour_map`)
  records which hours form each block.  `net.storage` now converts to
  gtopt batteries in time-series mode (`--storage`, `--storage-efficiency`).
  `--method sddp` (alias of `--solver`) emits one phase per stage with
  `sddp_options` = 100 iterations / 0.01 tolerance when the case has
  storage and `max_iterations = 0` (forward pass only, same result as
  `monolithic`) when it has none (`--sddp-max-iterations`,
  `--sddp-convergence-tol`).  `gtopt_shared.time_grid` gains `BlockGrid`,
  `calendar_stage_of_hour`, `ldc_groups`, `hour_of_day_groups`,
  `chronological_groups` and `TimeGrid.block_durations` /
  `to_block_grid` (existing signatures unchanged).

- **`pp2gtopt` time-series mode**: `--profiles FILE` (CSV/Parquet, wide or
  long) turns a pandapower / MATPOWER network plus hourly load and
  renewable series into ONE multi-block, multi-stage case covering the
  whole profile horizon (or the `--hours A:B` / `A+N` sub-window):
  `--block-hours N` averages N hours per block, `--stage-hours H`
  (`--stage-length`) sets stage length with one phase per stage
  (`--single-phase` to disable).  Writes `<out>.json` + `<out>/Demand/lmax.parquet`
  and `<out>/GeneratorProfile/profile.parquet` (`capacity_profile_array`),
  plus `<out>/pp2gtopt_state.json` (paths relative to it) replayable with
  `--from-state`.  Columns map to elements via `load:<ref>`,
  `sgen:<ref>`, `gen:<ref>`, `load@bus:<b>`, `load@zone:<z>`, `load@all`,
  bare names, or a JSON/YAML `--profiles-spec` (selectors, MW / p.u. /
  auto units, scale).  `--profiles-from-net` reads pandapower
  `ConstControl` profiles.  Also: `--matpower` / `.mat` input
  (`--mpc-var`), `net.sgen` converted as generators, `--solver
  monolithic` (default with profiles), `--output-format`.  Shared
  `gtopt_shared.time_grid` (`TimeGrid`, `parse_hour_range`,
  `write_block_schedule`) for other hourly converters.

- **`sddp2gtopt` multi-file PSR SDDP block cases**: converts classic
  `.dat` SDDP studies (COES Peru, AMM Guatemala; SDDP 17.0–18.0 layouts).
  The converted case covers demand by block and bus, thermal and hydro
  plants with maintenance and limits, renewables with block profiles, the
  hydro cascade with reservoirs and historical inflows (one scenario per
  series), and the DC network with losses and dated circuit changes.  It
  is written as a gtopt SDDP planning with one phase per monthly stage
  (Parquet schedules).  New CLI options: `--num-scenarios` and
  `--method`.

- **`FutureCost.iteration_limit`**: keeps only the boundary cuts of the
  last N iterations of the source run (`0`/unset = all), honoured by every
  method; replaces `{sddp,monolithic}_options.boundary_max_iterations`.
  `FutureCost.missing_cut_var_mode` is also new, and `FutureCost.valuation`
  is now typed `BoundaryCutsValuation` (`end_of_horizon` /
  `present_value`), the type the cut loader actually uses.
- **`tools/migrate_future_cost.py`**: rewrites the deprecated boundary-cut
  keys of planning JSON files onto `system.future_cost_array`, preserving
  formatting (`--method-rules`, `--dry-run`).
- **`gtopt_check_json` check `future_cost_aliases`**: warns on each
  deprecated boundary-cut key and reports conflicting values as critical.

- **MPS output for `--lp-file`**: new `--lp-format lp|mps` option (default
  `lp`, unchanged); a `--lp-file` ending in `.mps` also selects MPS.  Names and
  integer columns are preserved (`MARKER` sections; `BV` bounds for binaries
  on OSI/CBC) by every backend (cuOpt writes only MPS).  An explicit request
  the backend cannot honour is an error; the diagnostic dumps fall back to
  the other format.  `--lp-compression` also compresses the `--lp-file`
  dump.  `SolverBackend::write_lp(filename, LpFileFormat)` now takes the
  format and returns `bool`, and `k_solver_abi_version` is bumped to 16, so
  out-of-tree solver plugins must implement it for both formats and be
  rebuilt.

- **LP scales sidecar** (`--lp-scales`, option `lp_scales`): when an LP
  file is written with `--lp-file`, also write `<stem>.scales.json`
  (`gtopt-lp-scales/1`, serialised with daw::json) with what the
  `.lp`/`.mps` cannot carry: the objective scale, the per-block and
  per-stage `cost_factor` weights and, at the `full` level, the columns
  and rows whose scale is not 1 (columns with their gtopt element and
  physical unit) in two zstd Parquet tables, `<stem>.scales_cols.parquet`
  and `<stem>.scales_rows.parquet`.  A solution read back from an external
  solver can then be mapped to physical units.  The JSON also records the
  gtopt build (version and git revision) and the model's numerical ranges
  (matrix, objective, bounds, RHS, scale factors, per constraint family).
  Levels `none` (default), `summary` (JSON only) and `full` (`true`); the
  JSON follows `--lp-compression`.  The model file is unchanged.  See
  `docs/lp-scales.md`.
- **`gtopt::build_info()`**: version and `git describe` revision of the
  running build, refreshed at build time, for audit trails in generated
  files.

- **Unit commitment (three-bin formulation)**: full implementation of the
  Morales-España tight-and-compact UC model with status ($u$), startup ($v$),
  and shutdown ($w$) binary variables per committed generator.
  - Core constraints: logical transition (C1), generation bounds (C2),
    exclusion (C3).
  - Ramp constraints (C4–C5): tight state-dependent ramp-up/down limits
    with separate startup/shutdown ramp parameters.
  - Minimum up/down time (C6–C7): aggregated formulation at period level
    with correct handling of non-uniform block durations.
  - Hot/warm/cold startup cost tiers (C8–C10): time-dependent startup costs
    based on offline duration with validation and graceful fallback.
  - Piecewise linear heat rate curves: multi-segment fuel cost modeling with
    per-segment emission accounting and segment-bound constraints.
  - Commitment periods: optional coarser binary variable resolution to reduce
    integer variable count.
  - LP relaxation control: per-element (`relax` flag) and per-phase
    (`model_options.relaxed_phases`) with `PhaseRangeSet` expression parser
    supporting `"all"`, `"none"`, ranges, and comma-separated indices.
  - Reserve-UC integration: reserve headroom constraints become conditional
    on commitment status ($P_\max \cdot u$ instead of fixed $P_\max$).
  - Must-run mode: forces $u = 1$ for baseload or contractually committed units.
  - Chronological gating: UC only applies on stages with `chronological: true`;
    non-chronological stages dispatch normally (backward compatible).
  - New `Commitment` struct (`commitment.hpp`) with JSON serialization.
  - New `CommitmentLP` class (`commitment_lp.{hpp,cpp}`) with full output.
  - Comprehensive test suite: 40+ test cases in `test_commitment.cpp` (2600+
    lines) covering all constraint types, edge cases, and regression tests.
  - Documentation: `docs/unit-commitment.md` — dedicated guide with formulation,
    JSON reference, worked examples, and academic references.
- **Emission cost and cap framework**:
  - `generator.emission_factor` (tCO₂/MWh): per-generator CO₂ intensity.
  - `model_options.emission_cost` ($/tCO₂): system-wide carbon price, adds
    cost adder to dispatch and per-segment fuel costs.
  - `model_options.emission_cap` (tCO₂/year): per-stage CO₂ cap with
    endogenous carbon pricing via constraint dual variable.
- **Stage chronological flag**: `stage.chronological` boolean field enables
  block-sequential UC constraints on specific stages while leaving
  non-chronological stages for expansion planning.
- **SDDP cut types**: optimality and feasibility cuts are now distinguished
  in the SDDP solver, with named cut coefficients for better diagnostics.
- **Variable scaling**: `VariableScaleMap` support and decoupled `flow_scale`
  option for improved numerical conditioning of large hydro models.
- **Enum options framework**: solver options now use typed enums instead of
  raw strings, with compile-time validation.
- **Solver timeouts**: configurable time limits for LP solves; the solver
  abandons and reports partial results when the limit is exceeded.
- **Single-phase SDDP-to-monolithic fallback**: when the problem has only
  one phase, the SDDP solver automatically falls back to the monolithic
  solver instead of failing.
- **SDDP hot-start**: `sddp_hot_start` option to load cuts from a previous
  run and resume SDDP iterations.
- **plp2gtopt scale options**: `--auto-rsv-energy-scale` and `--auto-energy-scale`
  flags for automatic variable scaling during PLP conversion.
- **Hydro worked example**: Example 5 (simple hydro cascade) added to
  `PLANNING_GUIDE.md`.
- **CHANGELOG.md**: this file.

### Changed

- **Batteries now self-discharge 4 %/month by default** (behaviour
  change).  A `Battery` whose `annual_loss` is absent uses
  `0.48` p.u./year (`0.04 × 12`, linear convention: hourly drain
  `annual_loss/8760`), the combined lithium-ion cell + BMS figure from
  Battery University BU-802b (cell 1–2 %/month + ≈ 3 %/month protection
  circuit) and the Wikipedia "Self-discharge" table (Li-ion 2–3 %/month).
  Besides realism it removes the cost-free charge/discharge zig-zag across
  blocks whenever the marginal energy has a positive price (it does NOT
  break the tie when the window price is exactly 0, nor same-block
  simultaneous operation).  New `model_options.battery_annual_loss`
  overrides the default case-wide; **restore the old lossless behaviour
  with `--set model_options.battery_annual_loss=0`** (or `annual_loss: 0`
  per battery).  Explicit per-battery values, including `0`, win;
  Reservoir and other storages are unaffected.  gtopt logs once (INFO) how
  many batteries took the default.  Results of every case with batteries
  that omit `annual_loss` change slightly (CEN PCP weeks, AEMO ISP weeks,
  PLP-converted cases, PET27).
- **Battery power-envelope valid inequality on by default** (behaviour
  change): each battery converter emits, per block,
  `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` (`Converter/power_envelope`
  rows, row-scaled by `max(Pc, Pd)`), cutting simultaneous full-power
  charge + discharge — the vertex a lossy battery uses to dump surplus
  energy at zero/negative prices.  Partial simultaneous operation inside
  the envelope is still LP-feasible (only binaries remove it).  Skipped
  when one direction has no rating or the hard `pmin_*` floors force a
  point outside the envelope.  Disable with
  `--set model_options.battery_power_envelope=false`.
- **Converters write explicit `annual_loss` for non-lithium "batteries"**:
  `plexos2gtopt --plexos-model` pumped storage rewritten as a Battery (SEM
  Turlough Hill) and `sienna_to_gtopt` PHES get `annual_loss: 0`
  (`type: pumped_hydro` / `pumped`); `plp2gtopt` emits
  `annual_loss = −12·ln(1 − mloss/100)` for a nonzero `plpess.dat` `mloss`
  [%/month] (exact PLP `genpdess.f` per-block drain) and omits it for
  `mloss = 0` / `plpcenbat.dat` so the gtopt default applies.  This also
  fixes the DCMod=2 regulation-tank Reservoir `annual_loss`, previously
  `mloss × 12` (100× too large: `mloss` is a percentage).

- **FutureCost is the single source of the FCF boundary cuts**: the
  `system.future_cost_array` element configures the boundary cuts for every
  method (monolithic, SDDP, cascade); a method never reads another
  method's options.  The monolithic solver no longer honours
  `sddp_options.boundary_cuts_mean_shift`, `missing_cut_var_mode`,
  `scale_alpha` or `cut_coeff_eps` (it uses `FutureCost.scale_alpha` and
  the default `cut_coeff_eps`).  A relative `cuts_file` now resolves
  against `options.input_directory` under monolithic too, and a
  single-phase SDDP run falling back to monolithic now loads the cuts.
  `use_user_alpha` together with `cuts_file` is an error under monolithic
  as under SDDP.  Generic extra linear constraints belong in
  `UserConstraint`.
- **Converters emit FutureCost**: `plp2gtopt`, `plexos2gtopt`,
  `sddp2gtopt` and `igtopt` write `system.future_cost_array` and never the
  legacy keys; `plp2gtopt`'s emissions ray no longer overwrites a user
  `cuts_file`.

### Deprecated

- **Boundary-cut option keys** are now aliases of FutureCost fields,
  translated once at planning load (after `--set`) with a warning:
  `sddp_options.boundary_cuts_file`, `boundary_cuts_mode`,
  `boundary_cut_sharing_mode`, `boundary_cuts_mean_shift`,
  `boundary_max_iterations`, `missing_cut_var_mode` (honoured only for
  `sddp` / `cascade`); `monolithic_options.boundary_cuts_file`,
  `boundary_cuts_mode`, `boundary_cut_sharing_mode`,
  `boundary_max_iterations` (only for `monolithic`);
  `simulation.boundary_cuts_file`, `boundary_cuts_valuation` (any method).
  A key of the other method is ignored with a warning; different values
  for the same field are a hard error.

### Removed

- **`BoundaryCutSoftCost` enum**: the former type of `FutureCost.valuation`
  was never read by the cut loader.

- **Emission options replaced by `EmissionZone`**: `model_options.emission_cost`
  and `model_options.emission_cap` were removed (and are now rejected as
  unknown options).  A carbon price is now a zone `price` and a cap a zone
  `cap` (hard) or `cap` + `cap_cost` (soft); generators are linked through
  `emission_source_array` (or `Generator.emissions[]` /
  `Fuel.emission_factors[]`).  `Commitment.fuel_emission_factor` (with
  `pmax_segments`, `heat_rate_segments`, `fuel_cost`) was removed from
  `Commitment`; the piecewise curve lives on `Generator`.  Migration:

  ```json
  "emission_array": [{"uid": 1, "name": "co2"}],
  "emission_zone_array": [
    {"uid": 1, "name": "system_co2",
     "emissions": [{"emission": "co2", "weight": 1.0}],
     "price": 30.0, "cap": 500000.0}
  ],
  "emission_source_array": [
    {"uid": 1, "name": "coal_co2", "generator": "coal",
     "zone": "system_co2", "emission": "co2", "rate": 0.95}
  ]
  ```

  replaces `"model_options": {"emission_cost": 30, "emission_cap": 500000}`
  with `"emission_rate": 0.95` on `coal`.  See `docs/emissions.md`.

- **Shared arrow input-index cache**: the long-format input reader's
  `(Stage, Block)` row index is built once and shared — across every
  per-(scene, phase) LP cell within a run, and across cascade levels
  (each level previously rebuilt it cold). LP-only build on a 5-year
  8-scene case: 256 s → 30.7 s and 20 GiB → 7 GiB; the cascade
  `transport → full_network` level transition: 213 s → 28 s (7.6×).
- **`LinearInterface` decomposition (state)**: the matrix conditioning
  statistics, the name/label subsystem, and the Ruiz/equilibration
  scaling state were extracted into behaviour-free value types
  (`MatrixStats`, `LpLabelStore`, `ScalingState` + relocated
  `ScaledView` in `matrix_stats.hpp` / `lp_label_store.hpp` /
  `lp_scaling.hpp`), each with isolation unit tests. Behaviour and COW
  clone semantics are unchanged.
- **clang-tidy hygiene**: every broad file-wide `NOLINTBEGIN/END`
  blanket in production code was replaced by a real fix or a narrow,
  documented per-site suppression.
- **Options refactor**: SDDP options no longer require the `sddp_` prefix
  (e.g., `max_iterations` instead of `sddp_max_iterations`). Old names are
  still accepted for backward compatibility.
- **MonolithicOptions**: monolithic solver options are now grouped under a
  dedicated `MonolithicOptions` struct for clarity.
- **`as_label` optimization**: label generation uses `std::to_chars` for
  faster integer-to-string conversion, measurably improving LP construction
  time on large cases.
- **SDDP cut I/O refactor**: extracted `sddp_cut_io` and `sddp_monitor`
  modules from `sddp_solver` for better separation of concerns.
- **SDDP aperture module**: extracted `sddp_aperture` for cleaner
  decomposition of the SDDP algorithm.

### Fixed

- **File-backed battery schedules on the synthesized elements**: a unified
  battery's file-backed `active`, `pmax_discharge`, `discharge_cost`,
  `pmax_charge`, `pmin_charge`, `charge_cost` or `pmin_discharge` (e.g.
  `"active": "act"`) was copied verbatim onto `<bat>_gen` / `<bat>_dem` /
  `<bat>_conv` / `uc_<bat>_gen`, which then looked up their own class
  directory and uid (`Generator/act` for the generator's uid) and failed
  ("Can't read table for class 'Generator'…" / "Can't find element …").
  `expand_batteries` now rewrites such references to
  `"Battery@<field>#<battery uid>"` — a new `#<uid>` suffix of the
  `<Class>@<field>` file-reference grammar — and the synthesized elements
  also inherit the battery's `active` schedule.
- **Battery charge/discharge decoupled when one direction had no rating**:
  when `pmax_charge` was 0 in a block (or `pmax_discharge` under
  `--lp-reduction`), the synthetic charge demand (discharge generator)
  column is elided and `ConverterLP`
  skipped BOTH coupling rows, leaving the battery's `finp` column free in
  `[0, +inf)` — free charging, energy from nowhere — and the discharge
  generator as free generation at `discharge_cost`.  The uncoupled
  battery-side flow is now pinned to 0 and the surviving direction is
  still coupled.  A battery with `pmax_charge = 0` in EVERY block of a
  stage also no longer throws (`flat_map::at`) — tolerant
  `lookup_load_cols`.  Affects cases with maintenance windows that zero a
  battery's charge or discharge rating (plp2gtopt `plpmanbat`/`plpmaness`,
  PLEXOS per-block ratings).
- **Work-pool swap gate no longer latches closed on cold swap**: the
  process-`VmSwap` dispatch gate blocked new tasks whenever `VmSwap` was
  at/above a hard-coded 2048 MB.  `VmSwap` counts pages that *are* on
  swap, so once the kernel had parked cold pages there (other load on the
  host, with zero swap I/O) the gate never reopened and the pool ran only
  the one always-admitted task (`Active: 1/31`, "process VmSwap 3343 MB
  >= 2048 MB", "stall recovery nudge fired" for over an hour on a host
  with ~120 GB available).  The gate now engages only while `VmSwap` is
  over the limit **and still growing** by more than a delta per 5 s
  window (`SwapGrowthGate`), releases after one quiet window, and logs
  one info line on engage and on release with the reason.  Both knobs
  are now exposed: `sddp_options.pool_max_process_swap_mb` (default
  2048, `0` = off; CLI `--swap-limit`) and
  `sddp_options.pool_swap_growth_mb` (default 64; CLI `--swap-growth`).
- **Irrigation agreements — PLP-fidelity revision** (deep review vs
  `genpdmaule.f` / `genpdlajam.f`).  Maule: La Invernada IQRNIN/IQNINV
  rule only when `RelaxInvern = F` and no phantom `econ_invernada`
  (CIPRESES no longer taxed); ordinary-reserve ledgers provisioned per
  `FijaMaule`; annual/seasonal counters emitted as remaining-rights
  ledgers (non-negative state value); Res. 105 `qa105 ≤ min(qarmr,
  QRiego105)` with district `retiro + deficit = pct · qa105` (Melado an
  equality + deficit); manual-year tables and Cota 425 honoured.  Laja:
  `laja_retiro_maximo` no longer carries the seepage term (it priced the
  lake's water NEGATIVE), PLP costs pinned by default
  (`--no-pin-agreement-costs` to opt out), economies only under the 1958
  agreement, manual withdrawals applied, WARN for unmodelled forced flows
  and `ini_econ`.  `validate_planning` rejects a rewarded FlowRight
  (`uvalue > 0`) with no junction and no UserConstraint reference.
- **`VolumeRight.bound_rule` units**: the rule volume [hm³] is converted
  to a rate `V / (0.0036 · stage_hours)` before capping the extraction;
  `initial_rule_bound` (VolumeRight and FlowRight) reads the predecessor
  phase's reservoir `efin` instead of the case `eini`; `update_lp` no
  longer skips an unchanged bound (stale under `low_memory`).
- **SDDP stop during the forward pass**: a `request_stop` / sentinel /
  API stop hit mid-forward (`ErrorCode::Cancelled`) is no longer counted
  as an infeasible scene — no cut rollback, no "all scenes infeasible"
  abort; the partial iteration is discarded and the run proceeds to the
  simulation pass and output.
- **AMPL registry race**: the user-constraint silent-zero lookups
  (`find_ampl_variable_for_element`, `find_ampl_class_attribute`) scanned
  every (scene, phase) cell while other scene threads were writing theirs
  — a data race that segfaulted the plp_2y irrigation build.  They now
  read a mutex-guarded registration index.
- **SDDP hot start**: a requested hot start that ends cold (cuts file
  ignored because `recovery_mode = none` — i.e. no `--recover` —, load
  error, empty file or missing cut directory) now logs
  `SDDP HotStart: cuts=cold … NOT applied: <reason>` at WARN.
- **Irrigation — end-to-end findings** (new PLP → plp2gtopt → gtopt
  e2e suite): an irrigation-diversion FlowRight whose PotMax is the PLP
  9999 sentinel was emitted without `fmax`, which the C++ resolves to 0
  — the offtake was pinned shut (plp_2y: RieSur123SCDZ, hence every
  Res. 105 district, and RieSaltos); it now carries `PotMax / Rendi`.
  The season re-provision reads the stage-start reservoir volume
  (`VolIni`, genpdlajam.f:575-576) instead of `(vini + vfin)/2`.  The
  Laja anticipado up-counter has no outflow (`fmax: 0`; a free
  extraction let the LP drain it and dodge the December debit).  A
  fixed-discharge Flow folded by `lp_reduction` stays resolvable in
  user constraints (constant moved to the RHS).  `validate_planning`
  warns on a `bound_rule` with no segments.
- **Rights ledgers — free disposal** (`VolumeRight.forfeit`): a
  zero-cost `forfeit` column lets unused rights be dropped, like a free
  spillway.  On plp_2y the Maule ledgers carried negative balance duals
  (degenerate cap vertex, or `emax < eini` forcing use) that SDDP cuts
  propagated upstream (all `maule_vol_gasto_riego_temp` cut slopes were
  negative).  The Laja and Maule templates now set `forfeit: true` on
  every depletion ledger (not on up-counters or economies).

- **`plexos2gtopt.aemo_isp` hydro**: reservoirs carry
  `flow_conversion_rate = 0.0036` and `Max Spill`; pumped-storage units
  (`Pump Load` / `Pump Efficiency`: Kidston, Shoalhaven, Wivenhoe,
  Tumut 3) pump through a tail → head `Waterway` + `Pump` + flexible
  `Demand`; week-start levels follow the source data (horizon-start
  `Initial Volume`, else `Target Week` / `Target`, else `Initial Volume`
  above `Min Volume`, else mid level).  The end of the week is
  constrained only by the source data (`Target Week` → `efin`, `End
  Effects Method` Recycle → `efin = eini`); the other (Free) storages
  get a hard, unpriced `efin = eini` (`--hydro-end hold`, the default;
  `--hydro-end free` drops it).  A single week has no future value of
  water (it should come from SDDP cuts).  `--hydro-water-value V` is an
  opt-in end value (soft `efin = eini`, shortfall at V × the cascade's
  MWh per hm³).  `--legacy` is unchanged.

- **`plp2gtopt`: boundary-cut `efin_cost` used the wrong volume unit.**
  `PlanosParser.lower_bound_water_value_by_reservoir` (the cut water value
  that overwrites `Reservoir.efin_cost` under `--soft-storage-bounds`)
  still scaled plpplem2 gradients by the per-reservoir `10^(FEscala-6)`,
  the FEscala mis-reading the `boundary_cuts.csv` writer dropped on
  2026-07-12.  `efin_cost` was off from the cuts gtopt loads by
  `10^(9-FEscala)` (×10 low for FEscala=8, ×10 high for FEscala=10).
  Both now use the shared uniform `PLANOS_GRAD_SCALE` (`$/dam³ → $/hm³`,
  ×1000); the `apply_fescala` keyword became `grad_scale`.

- **Python tools: runtime data files missing from non-editable installs.**
  `pip install ./scripts` (wheel) did not ship
  `plexos2gtopt/data/cen_pcp_hard_ucs.txt`, the `plexos2gtopt`/`plp2gtopt`
  `solvers/*.prm|*.opts` files, the `gtopt_expand` whitelist CSVs, nor the
  repo-root `share/gtopt/{emissions,cogen}` tables, and every loader
  silently fell back: `plexos2gtopt` demoted ~90–110 CEN user constraints
  per case from HARD to SOFT, used the bare IPCC emission factors instead
  of `cen_chile.json`, tagged no cogen units and wrote no `solvers/`
  directory.  All files are now package data; `cen_chile.json` and
  `cen_chile_cogen.csv` moved from `share/gtopt/` to
  `scripts/gtopt_shared/data/{emissions,cogen}/` (single copy; the C++
  side only reads `share/gtopt/{naming,unit}_dialects.json`), and the
  duplicate `plp2gtopt/templates/ror_equivalence.csv` was dropped in
  favour of `gtopt_expand/templates/`.  A missing required file now raises
  `gtopt_shared.resources.MissingDataFileError` with a reinstall hint.
  The three copies of the cogen loader were merged into
  `gtopt_shared.cen_cogen` (the `gtopt_marginal_units` copy looked one
  directory above the repo root and never found the CSV).  A new
  `pytest -m wheel` test builds and installs the wheel and checks every
  file; the Scripts CI workflow runs it.  Cases converted with an
  affected install must be reconverted.

- **`future_cost_array` dropped on planning merge**: `System::merge` did
  not merge `future_cost_array`, so a FutureCost element read from a
  planning file was silently ignored.
- **Solver registry crash on failed plugin validation**: requesting a
  solver whose plugin fails subprocess validation (e.g. a transient
  license error) crashed with SIGSEGV instead of falling back to the
  next backend — an erased-iterator increment in
  `SolverRegistry::ensure_solver_loaded`.
- **Planning-level solver pin honored**: the programmatic
  `options.lp_matrix_options.solver_name` pin was silently ignored —
  LP construction always re-resolved the default solver (GTOPT_SOLVER /
  plugin priority), including across cascade levels.
- **MindOpt backend**: `MDOstartenv` license validation is retried with
  backoff (transient `MDO_INVALID_LICENSE` under heavy parallel load);
  `LIBMILP_PATH` is self-derived from the loaded `libmindopt.so` so MIP
  solves work without user environment setup.  SOS2 stays unsupported
  on purpose: MindOpt 2.3.0 mis-handles SOS2 on real models (silent
  non-enforcement or spurious infeasibility — verified with minimal
  probes), so the fail-fast "switch solver" error is kept.
- **Exit codes**: the solver now returns correct exit codes (0=optimal,
  1=non-optimal, 2=input error, 3=internal error) instead of always
  returning 0.
- **Logging**: log messages no longer interleave in multi-scene SDDP solves;
  per-scene log context is now properly scoped.
- **`flat_map` portability**: replaced `std::flat_map` with `gtopt::flat_map`
  in `sddp_cut_io` to ensure compatibility across compilers.

### Testing

- **`test_water_fail_cost_magnitude.py` runs on the published `plp_2y`
  case** (previously on a private case).  The `lost_pf`
  reference table was recomputed from plp_2y data with its derivation
  documented, and is now checked end to end on a planos-free copy of the
  case (`efin_cost = anchor × lost_pf × 1e6/3600`); the boundary-cut
  overwrite is checked separately against the emitted `boundary_cuts.csv`.
  The tests on a private national case (and `test_plp_gtopt_comparison.py::
  test_efin_cost_from_boundary_cuts`) had been silently skipped since
  2026-05 and asserted obsolete defaults: `efin_cost` is only emitted with
  `--soft-storage-bounds` (hard bounds by default since 2026-07) and
  `--no-cuts-govern-terminal`, and the default `phi_expectation` CSV is
  no longer pre-divided by `NVarPhi`.
- **Monolithic keeps the boundary cuts of an SDDP-converted case**: new
  doctest pins that a FutureCost element (what the converters emit)
  loads under `method = monolithic`.

- **+160 unit tests**: coverage increased from 71.5% to 77.3%, with new
  tests for `sddp_cut_io`, `sddp_monitor`, battery expansion, reservoir
  efficiency, variable scaling, and enum options.

[Unreleased]: https://github.com/gtopt-community/gtopt/compare/v1.5.2...HEAD
[1.5.2]: https://github.com/gtopt-community/gtopt/compare/v1.5.1...v1.5.2
[1.5.1]: https://github.com/gtopt-community/gtopt/compare/v1.5.0...v1.5.1
[1.5.0]: https://github.com/gtopt-community/gtopt/compare/v1.4.0...v1.5.0
[1.4.0]: https://github.com/gtopt-community/gtopt/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/gtopt-community/gtopt/compare/v1.2.0...v1.3.0
[1.2.0]: https://github.com/gtopt-community/gtopt/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/gtopt-community/gtopt/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/gtopt-community/gtopt/releases/tag/v1.0.0

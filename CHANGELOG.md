# Changelog

All notable changes to GTOpt (Generation, Transmission and storage
Optimization) will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added

- **`gtopt_opsim`: IEC 60870-5-104 and DNP3 telemetry transports.**
  `scada.transport` = `iec104` / `dnp3` (default `emulated`: the loop
  is unchanged) carries the measured snapshots and the engine set points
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
  with stale-value and `hold` / `participation` fallbacks, link
  counters in `summary.json` and `telemetry.parquet`.  No IEC 62351 /
  DNP3 Secure Authentication.  See
  [docs/scripts/gtopt_opsim.md](docs/scripts/gtopt_opsim.md#9-scada-telemetry-transports-iec-60870-5-104-and-dnp3).

### Changed

- HiGHS 1.16.1 is the reference version (was 1.16.0): it fixes MIP
  presolve / solver bugs that could report a feasible MIP infeasible or
  return a suboptimal "optimal" solution, user solutions lost in the MIP
  solution callback, a slowdown reading the CPU topology, heap corruption
  on clock steps and the `objective_bound` handling.  CI, `install.sh`,
  the sealed packages and the configure-time pin all move to 1.16.1;
  rebuild gtopt against a 1.16.1 prefix (`~/opt/highs-1.16.1`).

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

- **`plexos2gtopt` general PLEXOS databases**: `--plexos-model`,
  `--plexos-start-date`, `--plexos-sample` and `--plexos-data-dir` pick one
  Model of a multi-model PLEXOS XML (scenarios, dated rows, time-of-day
  patterns, wind/demand Data Files) for a dispatch window; pumped storage
  becomes a battery, demand-side bids become price-bid generators, banded
  heat-rate curves are made convex, and constraints without a penalty stay
  hard.  Missing Data Files are fatal only when a converted property needs
  them.  A bare `*.xml` / `*.xml.xz` is accepted as input.

- **`plexos2gtopt.aemo_isp`** (prototype): builds an hourly dispatch case for
  a short window of one scenario of AEMO's 2026 ISP PLEXOS model (buses,
  demand traces, generators, batteries, flow paths, hydro storages with
  inflows, daily energy limits); expansion and the PLEXOS constraint set are
  not converted yet.

- **`plp2gtopt` reads `mantlin.csv`**: the transmission works plan of CEN
  PLP cases (e.g. the PET 2027 transmission-planning bases) is merged after
  `plpmanli.dat` block by block; lines now enter/leave service and change
  rating, R and X as planned (per-stage voltage/resistance/reactance
  schedules).

- **`psse2gtopt` overlays**: `--gen-costs` (`bus,id[,pmax],mw1,cost1,…`) and
  `--line-limits` (`from,to,ckt,tmax`) CSV files.

- **Real cases in gtopt-cases**: the public case repository
  [gtopt-community/gtopt-cases](https://github.com/gtopt-community/gtopt-cases)
  (Australia, Chile, Guatemala, Ireland, Peru, Poland); `tools/get_cases.sh` and
  `tools/cases.lock` pin it for the tests that need large external cases
  (`GTOPT_CASES_DIR`).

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

### Changed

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

### Fixed

- **Security (code scanning)**: the guiservice-plus AI chat route no longer
  fetches a browser-supplied URL (Ollama/custom endpoints must be
  allow-listed in `GTOPT_AI_ALLOWED_BASE_URLS`); guiservice error responses
  return an error id instead of exception text, and `/api/logs` omits
  tracebacks.

- **`psse2gtopt` loads**: constant-current and constant-impedance load
  components are evaluated at the solved bus voltage
  (`PL + IP·VM + YP·VM²`); negative loads become fixed injections instead
  of being dropped.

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

### Testing

- **`test_water_fail_cost_magnitude.py` runs on the published `plp_2y`
  case** (previously on a private case).  The `lost_pf` reference table
  was recomputed from plp_2y data with its derivation documented, and is
  checked end to end (`efin_cost = anchor × lost_pf × 1e6/3600`); the
  boundary-cut overwrite is checked separately against the emitted
  `boundary_cuts.csv`.  The old tests asserted obsolete defaults:
  `efin_cost` is only emitted with `--soft-storage-bounds` (hard bounds by
  default) and `--no-cuts-govern-terminal`, and the default
  `phi_expectation` CSV is no longer pre-divided by `NVarPhi`.

- **Monolithic keeps the boundary cuts of an SDDP-converted case**: new
  doctest pins that a FutureCost element (what the converters emit)
  loads under `method = monolithic`.

## [1.0.0] - 2026-11-18

First public release of GTOpt, the open-source optimizer for planning
and operating energy systems, under AGPL-3.0-or-later with the GTOpt
Solver Plugin Exception.  It includes:

- **One model from minutes to decades**: expansion planning of
  generation, transmission, storage and demand; hydrothermal scheduling
  with SDDP and multi-level cascade SDDP; unit commitment (three-bin
  MIP) and economic dispatch with DC power flow and line losses.
- **Storage and hydro**: reservoirs, cascades, pumped hydro and
  batteries with water values and storage opportunity costs, and
  irrigation agreements written as PAMPL user constraints.
- **Emissions, reserves and other energy carriers**: emission prices and
  caps by zone, reserves and inertia, hydrogen, ammonia, thermal storage
  and LNG in the same LP.
- **Solvers as plugins**: HiGHS, CBC/CLP, CPLEX, Gurobi, MindOpt, SCIP
  and cuOpt, loaded at run time.
- **Converters** from PLP, PLEXOS, PSR SDDP, PSS/E, pandapower and other
  formats, with open JSON/Parquet inputs and outputs.
- **Interfaces**: command line, Python tools, a browser GUI and a REST
  web service.
- **Documentation**: the full LP/MIP formulation and the white paper,
  with validation on IEEE networks, pandapower, published SDDP
  benchmarks and the Chilean daily schedule.

1.0.0 is a source release: build from source, or use 1.1.0 or later
for packaged binaries.  The changes made just before the release are
listed below.

### Added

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

- **+160 unit tests**: coverage increased from 71.5% to 77.3%, with new
  tests for `sddp_cut_io`, `sddp_monitor`, battery expansion, reservoir
  efficiency, variable scaling, and enum options.

[Unreleased]: https://github.com/gtopt-community/gtopt/compare/v1.3.0...HEAD
[1.3.0]: https://github.com/gtopt-community/gtopt/compare/v1.2.0...v1.3.0
[1.2.0]: https://github.com/gtopt-community/gtopt/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/gtopt-community/gtopt/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/gtopt-community/gtopt/releases/tag/v1.0.0

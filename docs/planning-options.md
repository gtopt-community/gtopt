# Planning Options Reference

Comprehensive reference for the GTOpt option hierarchy, JSON interface,
merge semantics, and solver configuration.

## Option Class Hierarchy

```text
MainOptions                    (CLI-only, not in JSON)
  |
  +-- PlanningOptions          (JSON key: "options")
        |
        +-- ModelOptions           (JSON key: "model_options")
        +-- MonolithicOptions      (JSON key: "monolithic_options")
        |     +-- SolverOptions        (JSON key: "solver_options")
        +-- SddpOptions            (JSON key: "sddp_options")
        |     +-- SolverOptions        (JSON key: "forward_solver_options")
        |     +-- SolverOptions        (JSON key: "backward_solver_options")
        +-- CascadeOptions         (JSON key: "cascade_options")
        +-- SolverOptions          (JSON key: "solver_options")
        +-- LpMatrixOptions        (JSON key: "lp_matrix_options")
        +-- SanityOptions          (JSON key: "sanity_options")
        +-- ResourceLimits         (JSON key: "resource_limits")
        +-- IntegrityOptions       (JSON key: "integrity_options")
        +-- ReserveMarketOptions   (JSON key: "reserve_market_options")
        +-- GasOptions             (JSON key: "gas_options")
        +-- VariableScale[]        (JSON key: "variable_scales")
```

**C++ headers:**

| Class | Header |
|-------|--------|
| `PlanningOptions` | `planning_options.hpp` |
| `PlanningOptionsLP` | `planning_options_lp.hpp` |
| `MainOptions` | `main_options.hpp` |
| `SolverOptions` | `solver_options.hpp` |
| `SddpOptions` | `sddp_options.hpp` |
| `MonolithicOptions` | `monolithic_options.hpp` |
| `CascadeOptions` | `cascade_options.hpp` |
| `ModelOptions` | `model_options.hpp` |
| `LpMatrixOptions` | `lp_matrix_options.hpp` |
| `SanityOptions` | `sanity_options.hpp` |
| `ResourceLimits` | `resource_limits.hpp` |
| `IntegrityOptions` | `integrity_options.hpp` |
| `GasOptions` | `gas_options.hpp` |
| `VariableScale` | `variable_scale.hpp` |

> **Backward-compatibility aliases**: `Options` = `PlanningOptions`,
> `OptionsLP` = `PlanningOptionsLP`.  The JSON key `"options"` is unchanged.

## Built-in Defaults File

The value of every built-in option default is an entry of one file,
`share/gtopt/gtopt-defaults.conf`, installed to
`<prefix>/share/gtopt/gtopt-defaults.conf`.  There are no
default literals in the code: `PlanningOptionsLP::default_*` and the
other `default_*` names are handles into this file.

Precedence for users is unchanged:

```text
CLI flag > --set > planning JSON (last -s wins) > .gtopt.conf > defaults file
```

`.gtopt.conf` stays the user override layer; it never replaces the
defaults file.  To change a default for your runs, use `.gtopt.conf` or
the planning JSON.  To change gtopt's built-in default, edit the defaults
file (a reviewed change: CHANGELOG entry, docs tables), rebuild and
reinstall; no code edit is needed.

**Format.**  The INI dialect of `.gtopt.conf`: one `[section]` per option
group, keys are the JSON field names in kebab-case, full-line `#` / `;`
comments only.

| Section | JSON sub-object | Example key | JSON / CLI spelling |
|---------|-----------------|-------------|---------------------|
| `[defaults]` | -- | `schema-version = 1` | -- |
| `[model]` | `model_options` | `demand-fail-cost = 1000.0` | `model_options.demand_fail_cost` |
| `[sddp]` | `sddp_options` | `max-iterations = 100` | `sddp_options.max_iterations`, `--sddp-max-iterations` |
| `[cascade]` | `cascade_options` (incl. `level_array[].transition`) | `inherit-cuts-missing-key = drop` | `cascade_options.level_array.N.transition.inherit_cuts_missing_key` |
| `[sanity]` | `sanity_options` (bound check only) | `bound-check = strict` | `sanity_options.bound_check` |

Booleans are `true` / `false`, real values carry a decimal point or an
exponent, enum values use the canonical name (no aliases).

**Schema and validation.**  INI cannot say what a value may be, so every
entry has a C++ descriptor next to its option group
(`include/gtopt/model_options_defaults.hpp`, `sddp_options_defaults.hpp`,
`cascade_options_defaults.hpp`, ...): type, numeric range, enum values
(the option's own enum table), unit and a one-line doc.  The file is
checked against it at start-up; an unknown section or key, a missing key,
a wrong type, a value out of range, an unknown enum name, a wrong
`schema-version` or a syntax error is a fatal error naming the path, the
line and the key (exit code 2).  There is no fallback to compiled-in
values.

**Where it is read from.**  Only from a path fixed when gtopt is built
and installed: `<dir of the gtopt executable>/../share/gtopt/gtopt-defaults.conf`
(the relative path follows `CMAKE_INSTALL_BINDIR` / `CMAKE_INSTALL_DATADIR`),
or, for an executable inside its own build directory, the build tree's
copy `<build>/share/gtopt/gtopt-defaults.conf`.  Never from the current
directory, the case directory or an environment variable.  The test hook
`GTOPT_TEST_DEFAULTS_FILE=<path>` (loads another file, hash not checked)
is compiled only into builds with the `GTOPT_TEST_*` hooks (CMake
`GTOPT_TEST_HOOKS`, default: every build type except Release /
MinSizeRel).

**Integrity.**  The build embeds the SHA-256 of the file
(`cmake` prints it at configure time) and gtopt refuses a file whose hash
differs, or a file / directory writable by "others".  Development escape,
test-hook builds only: `GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1` turns the
mismatch into a warning.  An edit of `share/gtopt/gtopt-defaults.conf` in
the source tree re-runs CMake configure on the next build, which refreshes
the build-tree copy and the embedded hash.

**Seeing it.**  `gtopt --show-defaults` prints the file in use (path,
source `install` / `build_tree`, SHA-256, schema version) and every
default with its doc and unit; `gtopt --version` prints the file identity
on one line; the run log records it, and the run manifest
(`integrity_options.manifest`) has a `defaults` block with the path,
`sha256`, `schema_version`, `source` and `hash_verified`, so a result can
be tied to the exact defaults it used.

**Python tools** read the same values from the byte-identical copy bundled
in `gtopt_shared` (`gtopt_shared.builtin_defaults.builtin_default(group,
field)`); the igtopt options sheet takes its default column from it.
`python -m gtopt_shared.builtin_defaults --update` refreshes the bundled
copy; `gtopt_shared/tests/test_builtin_defaults_sync.py` fails when the
copy, the C++ schema, the JSON contract, the options sheet or the default
column of this page disagree with the file.

**Migrated groups.**  `[model]`, `[sddp]` and `[cascade]`, plus the
bound-consistency check of `sanity_options` (`[sanity] bound-check`,
`bound-check-max-lines`).  Fields of
these groups without a built-in default (unset has its own meaning, e.g.
`num_apertures` = every aperture) are listed in the sync test.
The AC feasibility-check and LinDistFlow AC options of `model_options`
(`ac_check*`, `ldf_ac_*`, `ldf_slp_*`, ...) still carry their defaults in
the code.  Other
groups (top-level `PlanningOptions`, `solver_options`,
`monolithic_options`, `lp_matrix_options`, the other sanity options,
integrity / gas options) still carry their defaults in the code.

## PlanningOptions Fields

All fields are `std::optional` -- absent fields inherit built-in defaults
(see [Built-in Defaults File](#built-in-defaults-file) and
`PlanningOptionsLP` for resolved values).

### Input/Output

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `input_directory` | string | `"input"` | Root directory for external data files |
| `input_format` | string | `"parquet"` | Input format: `"parquet"` or `"csv"` |
| `output_directory` | string | `"output"` | Root directory for result files |
| `output_format` | string | `"parquet"` | Output format: `"parquet"` or `"csv"` |
| `output_compression` | string | `"zstd"` | Compression codec for output files |
| `use_uid_fname` | bool | `true` | Use UIDs instead of names in filenames |
| `output_round_decimals` | int | `7` | Round the written value columns to N decimals (better zstd ratio); `0` or a negative value writes full precision. CLI: `--set output_round_decimals=N` |
| `output_usage_metrics` | bool | `false` | Write the per-block usage-accounting streams (`Generator/usage_on`, `Generator/usage_ramp`, `Commitment/usage_pmin`, `Commitment/usage_at_pmin`) read by `gtopt_usage`; output only, the LP is unchanged. See [usage.md](usage.md#usage-accounting-output-output_usage_metrics). CLI: `--set output_usage_metrics=true` |
| `write_out` | string | `sol,dual,rc:Generator,Line` | Which result kinds to write: comma list of `solution` (`sol`), `dual`, `reduced_cost` (`rc`, `rcost`, `cost`), `extras` (`extra`: Generator `capacity_dual`, heat-rate slacks, VOM / fuel cost split; Line segment flows, `loss_sol`, overload slacks), `all` (the four) or `none`, each optionally restricted to element classes, e.g. `"sol,dual,rc:Generator,Line"`.  Unset: every primal solution and dual, reduced costs of Generator and Line only, no extras. CLI: `--write-out` |

### Model parameters (moved to `model_options`)

The flat model keys that used to live directly under `options`
(`demand_fail_cost`, `reserve_fail_cost`, `hydro_fail_cost`,
`hydro_use_value`, `use_line_losses`, `loss_segments`, `use_kirchhoff`,
`use_single_bus`, `kirchhoff_threshold`, `scale_objective`,
`scale_theta`) were **removed** from the JSON contract: a planning file
that still places them at the top level of `options` is rejected.  Put
them inside `options.model_options` (see
[ModelOptions Fields](#modeloptions-fields)).  Two of them were also
renamed: `reserve_fail_cost` → `reserve_shortage_cost` and
`hydro_fail_cost` → `hydro_spill_cost`.

On the command line the short keys keep working: `--set
demand_fail_cost=5000` is rewritten to
`--set model_options.demand_fail_cost=5000` (and `reserve_fail_cost` /
`hydro_fail_cost` to the new names).

> **Note**: `annual_discount_rate` belongs in the `simulation` section.
> For backward compatibility it is still accepted as a flat field in
> `options`, but emits a deprecation warning.

`annual_discount_rate` is the planning-wide (social) rate of the stage
discount factors.  It is also the fallback annuity rate of a capacity
element priced by `overnight_capcost` without its own `wacc`; an element
with `wacc` set annualises its overnight cost at that private rate while
present values stay at the social rate (see
[investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)).

### Solver Selection

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `method` | string | `"monolithic"` | Planning method: `monolithic`, `sddp`, `cascade` |
| `build_mode` | string | `"scene-parallel"` | How per-cell `SystemLP` objects are assembled: `"serial"`, `"scene-parallel"`, `"full-parallel"`, `"direct-parallel"`. `serial` skips the `AdaptiveWorkPool` / build-buffer for apples-to-apples comparison against the pre-parallel code path |

### Logging and Debug

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `log_directory` | string | `"logs"` | Directory for log and trace files |
| `lp_debug` | bool | `false` | Save LP debug files before solving |
| `lp_error` | bool | `false` | Write an error LP file to `log_directory` when a cell is infeasible, and keep the row / column name metadata needed for it; independent of `lp_debug` |
| `lp_compression` | string | -- | Compression codec of the LP debug files (`zstd`, `lz4`, `gzip`, `snappy`, ..., `uncompressed` / `none`) |
| `lp_only` | bool | `false` | Build LP matrices without solving (CLI: `--lp-only` / `-c`) |
| `lp_scales` | string | `none` | Write the [LP scales](lp-scales.md) next to each LP file written by `--lp-file`: `summary` (JSON) or `full` (JSON plus Parquet tables); `true`/`false` mean `full`/`none` (CLI: `--lp-scales`) |
| `lp_fingerprint` | bool | `false` | Write [LP fingerprint](lp-fingerprint.md) JSON for formulation audit |
| `lp_debug_scene_min` | int | -- | Minimum scene UID (inclusive) for LP debug file saving |
| `lp_debug_scene_max` | int | -- | Maximum scene UID (inclusive) for LP debug file saving |
| `lp_debug_phase_min` | int | -- | Minimum phase UID (inclusive) for LP debug file saving |
| `lp_debug_phase_max` | int | -- | Maximum phase UID (inclusive) for LP debug file saving |

### Constraint Handling

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `constraint_mode` | string | `"strict"` | User-constraint runtime error policy: `"normal"` (warn + drop offending constraint), `"strict"` (default; abort with diagnostic), `"debug"` (strict + verbose per-row lowering trace). See [User Constraints → constraint_mode](user-constraints.md#constraint_mode--runtime-error-policy) |

### Grouped Sub-objects

| Field | Type | Description |
|-------|------|-------------|
| `model_options` | `ModelOptions` | Power system model configuration (**canonical location** for model fields) |
| `monolithic_options` | `MonolithicOptions` | Monolithic solver settings |
| `sddp_options` | `SddpOptions` | SDDP solver settings |
| `cascade_options` | `CascadeOptions` | Cascade solver settings |
| `solver_options` | `SolverOptions` | Global LP solver configuration |
| `lp_matrix_options` | `LpMatrixOptions` | LP assembly / equilibration / stats configuration |
| `sanity_options` | `SanityOptions` | Thresholds of the data-quality warnings emitted at load time |
| `resource_limits` | `ResourceLimits` | Opt-in size limits for services running untrusted cases (all unset = unlimited); see [ResourceLimits Fields](#resourcelimits-fields) |
| `integrity_options` | `IntegrityOptions` | Opt-in run manifest, LP fingerprint level, deterministic mode (see [Security](security.md) and [Cut auditing](cut-auditing.md)) |
| `reserve_market_options` | `ReserveMarketOptions` | Clearing rule (`hard_priority` / `cap_penalty`), priority right-hand side, stage-1 costs, operator δ, stage-2 settlement of `ReserveMarket` elements (see [Reserve Market](reserve-market.md#4-engine-options-optionsreserve_market_options)) |
| `gas_options` | `GasOptions` | Gas-network physical constants and the Weymouth SLP loop (see [Input Data — Gas Network](input-data.md#327-gas-network)) |
| `variable_scales` | `VariableScale[]` | Per-class/variable LP scale overrides |

> **Migration**: model parameter fields (`use_kirchhoff`, `use_single_bus`,
> etc.) belong in the `model_options` sub-object; the former flat copies at
> the top level of `options` are rejected (see
> [Model parameters](#model-parameters-moved-to-model_options)).

## ModelOptions Fields

The `model_options` sub-object is the **canonical location** for
LP-construction parameters.  It enables per-level overrides in cascade
solver configurations.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `use_single_bus` | bool | `false` | Collapse network to single bus (copper-plate) |
| `use_kirchhoff` | bool | `true` | Apply DC Kirchhoff voltage-law constraints |
| `use_line_losses` | bool | `true` | **Deprecated** — use `line_losses_mode` instead. Model resistive line losses (on/off).  An explicit `false` always means no losses: it wins over a `line_losses_mode` of the same scope (a warning names the ignored mode); a per-line `line_losses_mode` or `use_line_losses = true` still enables that line |
| `line_losses_mode` | string | `"adaptive"` | Line loss formulation: `"none"`, `"linear"`, `"piecewise"`, `"bidirectional"`, `"adaptive"` (piecewise for fixed lines, bidirectional for expandable ones), `"dynamic"` (falls back to piecewise), `"piecewise_direct"`, `"tangent_signed_flow"`. Per-line `Line.line_losses_mode` overrides. See [formulation §5.5](formulation/mathematical-formulation.md) |
| `kirchhoff_threshold` | float | `0.0` | Min bus voltage [kV] for Kirchhoff activation |
| `kirchhoff_mode` | string | `"node_angle"` | KVL formulation: `"node_angle"` (B–θ) or `"cycle_basis"` (loop flow) |
| `dc_line_reactance_threshold` | float | `1e-6` | Per-unit floor `\|X/V²\|` below which a line's KVL flow term is dropped (see `tiny_reactance_mode`); `0` disables |
| `tiny_reactance_mode` | string | `"tie"` | Lines with `reactance` 0 or below `dc_line_reactance_threshold`: `"tie"` = zero-impedance tie, KVL forces the two bus angles equal (`θ_a − θ_b = φ`), flow free within `tmax`; `"dc"` = legacy free-flow DC link. Lines without `reactance` are always DC links |
| `tiny_reactance_rel_threshold` | float | `0.01` | Relative tie floor: tie when `\|X/V²\|` < max(`dc_line_reactance_threshold`, this × median `\|X/V²\|`); `0` = absolute floor only |
| `tie_line_losses` | bool | `false` | `false`: zero-impedance ties are lossless; `true`: legacy, ties keep their loss model |
| `loss_segment_bound` | bool | `true` | Ordered-fill upper bound on PWL loss segment columns (valid tightening cut); `false` = width-only bounds |
| `loss_segments` | int | `4` | Piecewise-linear segments (tangents under `tangent_signed_flow`) for the quadratic loss `R·f²/V²`. `1` is the previous default: one secant `R·fmax·\|f\|/V²`, which books 2-3× the AC loss at usual loadings ([line-loss accuracy](methods/line-loss-accuracy.md)). Per-line `Line.loss_segments` overrides. Unit depends on the mode: under `tangent_signed_flow` K counts pieces in total over the signed range, K = 8 (4 per direction); under `piecewise` / `bidirectional` / `adaptive` it counts segments **per direction**. |
| `loss_cost_eps` | float | `0.1` | $/MWh on line-loss columns (degeneracy breaker / negative-LMP arbitrage guard). Per-line `Line.loss_cost_eps` overrides; `0` disables. Inert for `none`/`linear`/`piecewise_direct` |
| `loss_flow_abs_cost` | float | `0.001` | $/MWh (real units, before `scale_objective`) on the `tangent_signed_flow` abs-flow proxy columns `v` (Σv ≥ \|f\|). Degeneracy pin forcing Σv = \|f\| at the optimum, which keeps the secant chord on the losses anchored. Shifts LMP differences by at most ≈ its value per lossy line (flow direction). Applied only when `loss_cost_eps > 0`. Per-line `Line.loss_flow_abs_cost` overrides; `0` disables; `1e-6` reproduces the pre-option internal pin |
| `loss_overflow_cost` | float | `demand_fail_cost` | $/MWh on the loss carried by the overflow tier past a decoupled `Line.loss_envelope` (flow between the envelope and `tmax`); stops the tier from being a free energy sink under negative bus prices. Genuine overloads pay it on their loss above `R·env²/V²`. Per-line `Line.loss_overflow_cost` overrides; `0` disables. Unset default: the case's `demand_fail_cost` (global `model_options` value; per-demand `fcost` is not consulted), itself 1000 when unset; 1000 with a warning when it is an explicit 0. Inert without headroom past the envelope |
| `prev_stage_link` | string | `stage` | What a user-constraint `<attr>_prev` term reads at the first block of a stage whose previous stage is in the same phase: `stage` = that stage's last block; `none` = the constant 0 (legacy); `period` = as `stage`, except on a periodic stage (`Stage.periodic`, ≥ 2 blocks) the first block reads the LAST block of the same stage (the typical period wraps). The horizon start always reads `initial_<attr>` (e.g. `Generator.initial_generation`); a later-phase start reads 0 (see user-constraints.md). Also `--set model_options.prev_stage_link=none` |
| `line_thermal_limit_mode` | string | `flow` | How the line thermal limit treats losses: `flow` (flow variable only, no extra row), `sending` (sending-end power `f + a·ℓ ≤ tmax`, `a` = sending-bus loss share), `full` (`f + ℓ ≤ tmax` per direction; PyPSA convention). Per-line `Line.line_thermal_limit_mode` overrides. Also `--set model_options.line_thermal_limit_mode=full` |
| `line_losses_pwl` | string | `tangent` | PWL shape of the `tangent_signed_flow` loss rows: `tangent` (outer approximation, underestimates by at most `c·(F/K)²`) \| `secant` (inner approximation, overestimates by at most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating) \| `centered` (the secant rows shifted down by `c·w²/8`, `w = F/m`; error ±`c·F²/(8m²)` equi-oscillating, exact at 0 via `ℓ ≥ 0`, under by `c·w²/8` at the rating; same rows as `secant`; targets `c·f²`, which on IEEE 118 / 300 is 0.91–0.95× the AC loss); ⌈K/2⌉ secants per direction on the \|f\| proxy. All are stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen PWL. Deprecated alias: `line_losses_lower_bound` (warning; both keys on one object is an error). `loss_segments` = K counts pieces over the whole signed range (K = 8 (4 per direction)). Per-line `Line.line_losses_pwl` overrides |
| `line_losses_tangent_points` | string | `midpoint` | Tangent points of `tangent_signed_flow` (only with `line_losses_pwl = tangent`), m = ⌈K/2⌉ per direction: `midpoint` (`F·(2k−K−1)/K`, error `c·(F/K)²`), `rating` (`±j·F/m`: exact at 0 and at F), `minimax` (`±j·F/(m+½)`: error `c·F²/(2m+1)²`). Per-line `Line.line_losses_tangent_points` overrides |
| `line_direction_mode` | string | `off` | Radial-line flow-direction certificate. `off` (default) builds today's LP; `report` logs the classification of radial lines (bridges of the transport graph) as one-way `ab`/`ba`, dead-end or both; `structural` applies it: certified one-way lines lose their reverse columns and dead-end lines are not built. Lines in user constraints / line commitments stay untouched. Per-line `Line.flow_direction` overrides. Preview with `gtopt_check_topology --directions`. Also `--set model_options.line_direction_mode=structural` |
| `seepage_mode` | string | `max_of_lines` | Piecewise `ReservoirSeepage` formulation. `max_of_lines` (default): one row `q ≥ c_k + s_k·efin` per segment, the curve evaluated at the end-of-stage volume as the upper envelope of its lines; no per-stage volume floor, no state-dependent coefficients. `segment_at_start`: PLP form, the segment selected at the start-of-stage volume and frozen for the stage (one equality row; a negative constant is a per-stage floor). See [§ Filtration](formulation/mathematical-formulation.md#filtration-water-seepage). Also `--set model_options.seepage_mode=segment_at_start` |
| `network_model` | string | `dc` | Network power-flow model. `dc` (default) builds today's transport / DC power-flow LP; `lindistflow` adds squared bus voltages, reactive power, the voltage-drop rows, optimised taps and MVA polygons for radial distribution feeders and turns the DC angle rows off ([§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)). |
| `mva_polygon_sides` | integer | `8` | Sides of the polygon approximating the line MVA circle under `lindistflow`; it circumscribes the circle (over-estimate ≤ 1/cos(π/n) − 1); `0` keeps only the active-power `tmax`. |
| `mva_polygon_inscribed` | bool | `false` | Inscribe the `lindistflow` MVA polygons (line, `Generator.smax`, `s_rating_pu`) in the circle: radius × cos(π/n), so √(P²+Q²) ≤ S holds exactly (costs up to 1 − cos(π/n) of the rating, 7.6 % at n = 8). `false` keeps the circumscribed polygon. |
| `ldf_radiality` | bool | `false` | Radiality under `lindistflow`: the in-service lines (switchable lines, built candidates, replaced lines) form a spanning forest rooted at the source buses (single-commodity-flow rows). |
| `ldf_loop_rows` | string | `"off"` | Loop (KVL) rows under `lindistflow` on meshed networks: `"auto"` imposes the linearised angle drop `θ_a − θ_b = (x·P − r·Q)/(V²·v0²) + φ` on the lines of every loop (none on a radial network), so the flow split around a loop follows the impedances. |
| `ldf_mesh_form` | string | `"angle"` | Form of the loop rows: `"angle"` (an angle column per meshed bus and block, one row per meshed line; disjunctive big-M per candidate / switchable line, the MIP form) or `"cycle"` (one row per fundamental cycle, no angle columns; exact only when every line in a loop is fixed: with candidate or switchable lines in loops it is a relaxation, so keep `"angle"` for MIPs). |
| `ldf_voltage_max` | real | unset | Mixed per-zone model under `lindistflow`: buses above this nominal voltage [kV] keep the DC model (angles, KVL rows), the others LinDistFlow; a line between the zones is a boundary branch (`Bus.network_model` overrides per bus).  Unset: every bus is LinDistFlow. |
| `ldf_boundary_q` | string | `"pf_band"` | Reactive power of the mixed-model boundary branches: `"pf_band"` (`\|Q\| ≤ tan(acos pf)·\|P\|`) or `"free"` (only the MVA polygon). |
| `ldf_boundary_pf` | real | `0.95` | Power factor of the boundary band (an assumption: set it from the grid code of the connection point). |
| `ldf_boundary_q_cost` | real | `0` | Cost of `\|Q\|` at the boundary branches [$/MVArh]. |
| `ldf_big_m` | string | `"bounds"` | Big-M of the LinDistFlow replacement drop rows: `"bounds"` (from the voltage bounds) or `"circuit"`: while an alternative carries the section, the replaced line's row is off by at most that alternative's largest drop `S·√(k_r² + k_x²)/cos(π/n)`, and an unbuilt alternative's row by the largest drop of the other circuits (equal fixed taps only; assumes whole builds).  Under `ldf_radiality` it also bounds the fictitious flow per edge (exact on bridges). |
| `ldf_q_loss_segments` | integer | `0` | Reactive series losses `r·Q²/V²` under `lindistflow`: this many secant segments of \|Q\| up to the line rating, half the loss at each end's active balance (0: off; the P part is `use_line_losses`). |
| `ldf_q_loss_guard` | boolean | `false` | With `ldf_q_loss_segments`: a direction binary per line and block so \|Q\| is exact (no fictitious two-way Q that inflates the losses at negative prices). |
| `ldf_radiality_form` | string | `"scf"` | Radiality rows with `ldf_radiality`: `"scf"` (single-commodity flow + edge count), `"st_scf"` (spanning-tree parent rows + directed SCF) or `"mcf_st"` (spanning tree + one commodity per bus). |
| `ldf_disjunction` | string | `"big_m"` | Replacement alternatives (`Line.replaces`) under `lindistflow`: `"big_m"` (each line's drop row relaxed by big-M when not in service) or `"hull"` (one exact drop row over the replaced line and its alternatives: the convex hull, a tighter LP bound).  The hull needs fixed, equal taps on the alternative and the replaced line; elsewhere, and for parallel candidates and switchable lines, big-M stays. |
| `ldf_vmin_margin` | real | `0` | Margin [p.u.] added to every bus `vmin_pu` under `lindistflow`, to cover the LinDistFlow far-end optimism (no series losses in the drop). |
| `ldf_vmax_margin` | real | `0` | Margin [p.u.] subtracted from every bus `vmax_pu` under `lindistflow`, to cover the AC voltage rise LinDistFlow misses (the series-loss term). Calibrate it from the AC check of a first solve (`tools/der_vad_study.py --vmax-margin auto`). |
| `ldf_ac_check` | string | `off` | In-process AC power flow of the LinDistFlow solution: `off`, `report` (AC check: Bus `vac_sol`, Line `iac_sol`/`lossac_sol`, `ac_check_*.csv`), `slp` (sequential LP to AC agreement). |
| `ldf_ac_method` | string | `auto` | AC power flow: `auto` (sweep, loop compensation when meshed, Newton fallback), `sweep`, `newton`. |
| `ldf_ac_tolerance` | real | `1e-10` | AC power-flow tolerance [p.u.]. |
| `ldf_ac_fractional` | string | `scale` | Fractional lines in the AC check: `scale` (admittance x built fraction) or `skip`. |
| `ldf_slp_iterations` | int | `8` | Max re-solves of `ldf_ac_check = slp`. |
| `ldf_use_smax` | bool | `false` | LinDistFlow: `Line.smax` as the MVA polygon radius, `Generator.smax` as a (P, Q) capability polygon. |
| `ldf_use_vset` | bool | `false` | LinDistFlow: fix the bus `w = vset²` of a generator with `vset`. |
| `ac_check` | string | `off` | AC validation of the DC dispatch (blocks of `ac_check_blocks`): `off`, `report`, `derate` (derate line limits by the AC Q flow, book the AC losses, re-solve). |
| `ac_check_slack` | string | `headroom` | AC mismatch participation: `single`, `headroom` (pmax − p), `pmax`. |
| `ac_check_q_limits` | bool | `true` | PV → PQ switching at the unit Q limits. |
| `ac_check_shunt_control` | bool | `true` | Switch Capacitor steps within their vmin_pu/vmax_pu band. |
| `ac_check_shunt_dispatch` | string | `auto` | `auto`: a switched Capacitor with `integer_steps: false` is dispatched continuously, Q ∈ [0, capacity]·\|V\|² (a reactor: [−capacity, 0]), holding its bus at the band edge (vmin of a capacitor, vmax of a reactor) like an SVC and backing off to 0 inside the band; the other banks switch steps. `steps`: every bank switches `q_step` steps (the previous behaviour). Per-block Q in `ac_check_shunts_s*_p*.csv`. |
| `ac_check_tolerance` | real | `1e-8` | AC power-flow tolerance [MVA]. |
| `ac_check_threads` | int | `0` | Block pool threads: `0` = the LP solver pool's count and CPU factor (2 × physical cores, memory limit, CPU-load gate), `1` = sequential, `N` = N threads.  The results are bit-identical for any value. |
| `ac_check_chunk_mode` | string | `chunked` | Pool tasks of the blocks: `chunked` (`ac_check_chunk_size` blocks per task), `per_scene` (one task per (scenario, stage)), `per_block`.  The blocks of a task go by net load on one solver workspace.  Fixed by the case, so the results do not depend on the thread count. |
| `ac_check_chunk_size` | int | auto | Blocks per task of `chunked` (n = blocks of the (scenario, stage)); unset: K = max(⌈n / (4·threads)⌉, min(8, n)), about 4 tasks per pool thread.  The automatic K depends on the thread count; set it for results that are bit-identical across `ac_check_threads`. |
| `ac_check_warm_start` | string | `none` | Newton start: `none` (flat), `previous_iteration` (the same block of the previous derate check), `scenario` (the first scenario's same block), `neighbor_block` (the previous block of the task), `auto` (the first that exists).  A warm start that diverges, exceeds `ac_check_warm_max_iterations` or ends below 0.5 p.u. is redone flat. |
| `ac_check_warm_max_iterations` | int | `30` | Newton iterations after which a warm start is redone from a flat start. |
| `ac_check_vmin_floor` | real | `0.7` | A Newton solution with an energised bus below this \|V\| [p.u.] is a low-voltage branch (the lower power-flow solution of a loaded corridor): it is redone from the next, higher-voltage start (warm → DC → flat, shunt banks all in) and, when every start lands there, the block is AC-unsolvable, so it never feeds the derate, the loss targets or the voltage rows. `0` accepts it (the previous behaviour, which only redid warm starts below 0.5 p.u.). |
| `ac_check_cold_start` | string | `dc` | Newton start of a block without a warm start: `dc` (the DC power-flow angles, B'·θ = P on the island, with flat magnitudes and the PV setpoints) or `flat` (θ = 0).  A DC start that fails (as a suspicious warm start) is redone flat.  The flat start diverges on large meshed networks with wide angle spreads (ACTIVSg10k: 0/24 blocks flat, 24/24 from DC). |
| `ac_check_validator` | string | `power_flow` | Who solves a checked block: `power_flow` (a Newton power flow at the LP dispatch: the AC check and the derate loop as described here) or `opf` (a per-block AC-OPF through the same block pool: its redispatch cost, binding limits and multipliers, the OPF point to re-linearise at and its infeasibility slack feed the loop).  `opf` is the minimal-redispatch AC-OPF with the `ac_opf_*` solver options (unit P/Q limits and bus \|V\| bands enforced, line ratings left to the derate).  The final validation of a plan is a power flow on every block (`ac_check_blocks = all`); it can also be `opf` on every block. |
| `ac_check_linear_solver` | string | `auto` | Sparse LU of the Newton Jacobian (also `ldf_ac_check`): `builtin`, `klu`, `eigen`, `superlu` (`gtopt --list-linear-solvers`; an unavailable one is an input error).  Only `builtin` is always built: `klu`, `superlu` and `eigen` are opt-in at configure time (`-DGTOPT_SPARSE_LU_KLU=ON`, `-DGTOPT_SPARSE_LU_SUPERLU=ON`, `-DGTOPT_SPARSE_LU_EIGEN=ON`; BUILDING.md).  `auto` = `builtin` at every size and thread count: see the rule below. |
| `ac_check_lu_pivot_mode` | string | `relative` | Pivot test of the `builtin` LU (also `ldf_ac_check`): `relative` = a pivot fails when `\|d_k\| <= 1e-12 · s_k`, `s_k` the largest entry of row k of the Jacobian and of the reduced row k of U (invariant under row scaling); `absolute` = `\|d_k\| <= 1e-12` (the behaviour before `relative`).  A failing (or NaN / Inf) pivot takes the dense-LU fallback.  See the paragraph below |
| `ac_check_lu_growth_limit` | number | `1e8` | Element-growth check of the `builtin` LU: `max\|U\| > limit · max\|J\|` takes the dense-LU fallback (catches Wilkinson-type growth).  `0` = off, else >= 1.  `absolute` + `0` reproduces the old builtin exactly |
| `ac_check_base_mva` | real | `100` | Base [MVA] of per-unit line impedances (lines without a voltage). |
| `ac_check_iterations` | int | `5` | Max re-solves of `ac_check = derate`. |
| `ac_check_derate_tolerance` | real | `0.1` | `derate` stop: max limit / loss change [MW]. |
| `ac_check_derate_damping` | real | `0.5` | `derate` step after the first iteration in (0, 1]; halved while the change grows. |
| `ac_check_derate_strategy` | string | `monotone` | `derate` with expansion: `monotone`, `free`, `freeze`, `capacity_cuts`. |
| `ac_check_derate_freeze_after` | int | `2` | Re-solves before `freeze` fixes the investment. |
| `ac_check_reactive_candidates` | bool | `false` | Size shunt support at the AC-infeasible blocks; writes `ac_check_capacitors_s*_p*.json`. |
| `ac_check_reactive_step` | real | `10` | Step [MVAr] of the reactive candidates. |
| `ac_check_reactive_candidate_model` | string | `switched` | Banks written to `ac_check_capacitors_*.json`: `switched` (continuous, band 0.95–1.05), `stepped` (integer `reactive_step` steps, the previous banks) or `fixed` (always in service). A bus above its `vmax_pu` (1.1 when unset) at a converged block gets a reactor (negative `q_step`, `ac_r_<bus>`). |
| `ac_check_reactive_candidates_pv` | bool | `true` | A PV bus whose units hit a Q limit (it lost its \|V\| control) is a reactive candidate site, like a PQ bus: a capacitor at qmax, a reactor at qmin, emitted switched (it widens the units' Q range). `false`: PQ buses only (the previous search). |
| `ac_check_reactive_invest` | bool | `ac_check_reoptimize_investment` | With `ac_check_voltage_rows`: a voltage row whose deficit stays positive (no reactive source with headroom; a unit at its Q limit counts as none) gets a switched reactive investment column at the row's bus with the largest \|∂\|V\|/∂Q\| (a capacitor for a row below the band, a reactor above), capacity in [0, 100·`ac_check_reactive_step`] MVAr at `ac_check_reactive_candidate_cost` $/MVAr-year (2000 when 0) over the stage's hours; a bank persists into the later stages (C_t ≥ C_{t−1}, each stage paying the annuity of the installed size, as Capacitor `capacost`); the support the reactive candidates size at an AC-infeasible block becomes such a column too, with that size (on top of what is built) as its floor; once the block has an AC solution the floor follows what its banks dispatch there, and goes when they dispatch nothing. A re-solved plan that loses AC-feasible blocks gets up to three iterations for their floors before the rollback, and the loop converges only with every block AC-feasible. The LP is re-solved (re-optimising the investments) until no row asks for a new site. Built sizes go to `ac_check_reactive_invest_s*_p*.csv`; dispatch to `ac_check_shunts_s*_p*.csv`. |
| `ac_check_reactive_candidate_cost` | real | `0` | > 0: the emitted banks are expansion candidates (capacity 0, `expcap` = the sized MVAr, `expmod` 1) at this `annual_capcost` [$/MVAr-year]; 0 installs them at the sized MVAr. |
| `ac_check_loss_update` | string | `constant` | `derate` loss booking: `constant`, `tangent` (iterative loss factors at the LP flow) or `loss_factors` (the marginal loss factors 2 r \|P\| t²/\|V\|² of the AC point, less the LP's own R f² slope: the V² correction of DCOPF-L, Eldridge et al. 2018; `cases/ac_lmp_ieee300`). |
| `ac_check_mva_update` | string | `constant` | `derate` limit of an overloaded expandable line: `constant` (the capacity rows C − f ≥ δ, δ = C\* − √(C\*² − Q²) at the built C\*) or `tangent` (the first-order MVA row a·C − f ≥ Q²/P_max at the AC reactive flow Q, a = C\*/P_max = dP_max/dC: an upgrade relieves P by a MW per MVA, so the row's dual prices the MVA rating; needs in-place coefficient updates). |
| `ac_check_voltage_rows` | boolean | `false` | `derate`: lazy linear voltage rows at the PQ buses whose AC \|V\| left their band (`vmin_pu` / `vmax_pu`): \|V_i⁰\| + Σ_j ∂\|V_i\|/∂P_j·ΔP_j + ∂\|V_i\|/∂Q_j·ΔQ_j ∈ [vmin, vmax], the sensitivities one row of the inverse Newton Jacobian at the AC point (`acpf::voltage_sensitivities`; Yang et al., TPWRS 33(2), 2018), over the units' and demands' P (a demand's Q follows its P at qload / lmax or its power factor, a PQ unit's at its power factor) and the capacitor capacity columns (Q at 1 p.u.).  The rows are hard: an LP they make infeasible is rolled back to the last plan.  A flagged bus keeps a row, re-linearised at every AC point (the previous one released).  The duals price voltage support: a capacitor candidate earns ∂\|V\|/∂Q × the row dual. |
| `ac_check_voltage_row_cost` | number | `0` | `voltage_rows`: penalty of a voltage deficit [$/p.u.·h] × block duration.  `0`: hard rows (an LP they make infeasible is rolled back); `> 0`: each row gets a priced slack on both band edges (a deficit towards the band, an overshoot past its other edge, so a soft row never makes the LP infeasible), so a deficit no reactive source can close is reported (`voltage deficit … p.u.` in the derate log, `AcCheckStats::voltage_deficit`) and the loop does not claim convergence.  An AC-infeasible block made solvable by the reactive candidates (`ac_check_reactive_candidates`) gets its rows at that supported point, the support taken out of V⁰ (−Σ ∂\|V\|/∂Q · added), so the LP must procure it. A rollback whose restored LP is not optimal releases the voltage rows, then the derate bounds; it never errors while the original LP solves. |
| `ac_check_voltage_trust_region` | number | `0` | `voltage_rows`: trust region [p.u.].  Each row asks for a voltage change of at most this much from the AC point per derate iteration, both ways: a bus far below `vmin` asks for `+tr` now and the rest at the next AC point.  The ∂\|V\|/∂Q linearisation loses accuracy far from its point, so a full step can overshoot and make the AC power flow diverge.  `0`: no limit. |
| `ac_check_reoptimize_investment` | bool | `false` | `derate` on a MIP: re-optimize the discrete (investment) decisions at every AC iteration.  By default the post-MIP polish leaves the plan fixed (the post-fix contract, see [solvers.md](solvers.md#mip-backends-the-post-fix-contract)) and the loop only re-dispatches.  With `true`, each re-solve first releases the plan (`unfix_mip`), re-solves the full MIP with the new AC rows, warm-started from the incumbent (MIP start, `repair`), then fixes it again for the duals.  Ignored with `ac_check_derate_strategy = freeze`. |
| `ac_check_max_mip_resolves` | integer | `40` | Cap on the MIP re-solves of `ac_check_reoptimize_investment`; later iterations keep the last plan fixed.  The derate log reports the count. |
| `ac_check_blocks` | string | `selected` | `selected`: only the representative blocks of `ac_check_block_selectors` (for iterating); `all`: every (scenario, stage, block), the **final validation**.  Iterate with the subset; run with `all` once before reporting results. |
| `ac_check_block_selectors` | string | `peak_net_demand,solar_peak,night` | Comma-separated: `peak_demand`, `peak_net_demand` (demand − VRE), `solar_peak` (PV, else VRE), `night` = `min_net_demand`, `min_demand`, `max_flow` (Σ \|f\|/rating), `hours`, `uids`.  From gtopt's own DC dispatch of the first solve; ties by block uid. |
| `ac_check_blocks_per_selector` | int | `1` | Top-k blocks of each selector. |
| `ac_check_selection_scope` | string | `stage` | Top-k per (scenario, stage), or `global` over the (scene, phase). |
| `ac_check_subset_apply` | string | `checked` | Reach of a derate found on the selected blocks: `checked` (only them), `stage` (the tightest Q/rating of a line to every block of its (scenario, stage)), `all` (to the whole horizon).  A tightening only; losses stay on the checked blocks. |
| `ac_check_block_hours` | string | — | Comma-separated hours of day (0–23) of the `hours` selector: the block start, cumulative duration from the stage start mod 24. |
| `ac_check_block_uids` | string | — | Comma-separated block uids of the `uids` selector. |
| `ac_opf_mode` | string | `off` | `off`; `validate` (minimal MW redispatch for AC feasibility), `redispatch` (cheapest AC-feasible move from the dispatch, `ac_opf_redispatch_premium` per MW moved), `cost` (economic AC-OPF).  Per selected block, after the AC check; outputs in `<output>/AcOpf/`.  See [docs/methods/ac-opf.md](methods/ac-opf.md). |
| `ac_opf_solver` | string | `slp` | `slp`: trust-region sequential LP on the `--solver` LP plugin (basis reuse, ℓ1 merit); `ipopt`: the NLP plugin `libgtopt_nlp_ipopt.so` (falls back to `slp` with a warning when missing). |
| `ac_opf_blocks` | string | `selected` | `selected`: the AC check's representative blocks (`ac_check_block_selectors`); `all`: every (scenario, stage, block). |
| `ac_opf_warm_start` | string | `automatic` | `none` (DC angles), `power_flow` (NR of the dispatch), `previous_iteration` (the same block's last AC-OPF, by uid), `scenario`, `neighbor_block`, `automatic` (the first that exists). |
| `ac_opf_nlp_linear_solver` | string | `auto` | Ipopt linear solver: `auto` (`spral` when built in, else `mumps`), `mumps`, `spral`, `ma27`, … |
| `ac_opf_tolerance` | real | `1e-6` | Mismatch / KKT tolerance [p.u. of 100 MVA]. |
| `ac_opf_max_iterations` | int | `300` | Max SLP iterations per block. |
| `ac_opf_nlp_max_iterations` | int | `3000` | Max Ipopt iterations per block (Ipopt `max_iter`). |
| `ac_opf_load_shed` | bool | `false` | Offer load shedding at `demand_fail_cost` (else infeasibility shows as P/Q slack). |
| `ac_opf_redispatch_premium` | real | `1` | `redispatch`: cost [$/MWh] of each MW moved. |
| `ac_opf_vmin` | real | `0.9` | Bus |V| minimum [p.u.] where `Bus.vmin_pu` is unset. |
| `ac_opf_vmax` | real | `1.1` | Bus |V| maximum [p.u.] where `Bus.vmax_pu` is unset. |
| `ac_check_calibrate` | string | `off` | Calibrate the ReserveZone reactive / fault-level requirements from the AC check: `off`, `voltage` (virtual-SVC deficit, monotone), `strength` (Z-bus fault-level data), `both`. |
| `ac_check_calibrate_zones` | string | `reserve` | Zones when none has an explicit reactive requirement: `reserve` (the case's reserve zones, else one system-wide zone), `system`, `explicit`. |
| `ac_check_calibrate_margin` | real | `0` | Margin [MVAr] added to every calibrated reactive requirement. |
| `ac_check_calibrate_slack_q` | bool | `false` | Also raise the reactive requirement, at the zone's weakest bus, by the injection that brings a slack unit beyond its qmax back to it (only while every \|V\| is in band and the excess falls by ≥ 10 % per pass). |
| `ldf_slp_tolerance` | real | `1e-4` | SLP stop: max \|V_LDF − V_AC\| [p.u.]. |
| `ldf_slp_obj_tolerance` | real | `1e-4` | SLP stop: relative objective change. |
| `ldf_slp_damping` | real | `1` | SLP under-relaxation of the AC terms in (0, 1]. |
| `ldf_slp_trust_region` | real | `0` | SLP trust region on every bus w [p.u.^2] (0 = off). |
| `ldf_slp_fix_integers` | bool | `true` | SLP: fix the integer columns at the first MIP solution (false re-solves the MIP). |
| `ldf_calibrate` | bool | `false` | SLP: re-fit the LinDistFlow drop coefficients per line and stage from the AC points (calibrated LinDistFlow). |
| `ldf_ac_slack` | string | `single` | Who takes the AC-minus-scheduled P mismatch (the extra losses): `single` (the reference bus: a radial feeder's substation), `headroom`, `pmax` or `marginal` (distributed over the units by pmax − p, by pmax, or over the block's marginal units; Newton). |
| `ldf_ac_threads` | int | `0` | Threads of the AC check (blocks solved in parallel; 0 = hardware). |
| `ldf_ac_block_stride` | int | `1` | AC-check every k-th block of each stage (1 = every block; > 1 only for quick runs). |
| `overload_slack_bound` | string | `thermal` | Upper bound of the line overload slack (`overload_penalty` band): `thermal` = `min(hard − normal, max_overload_ratio × normal)` (DLR: IEEE 738 emergency − normal rating), `ratio` = `max_overload_ratio × normal`, `unbounded` = no bound. Per-line `Line.overload_slack_bound` overrides |
| `max_overload_ratio` | number | `1.5` | Overload headroom as a fraction of the normal threshold (slack ≤ +150 %, flow ≤ 2.5 × normal). Per-line `Line.max_overload_ratio` overrides |
| `candidate_line_kvl_disjunctive` | bool | `false` | DC voltage law of candidate lines (no installed capacity + `expcap`/`expmod`): `false` keeps the plain KVL equality, which makes an UNBUILT candidate an angle tie (`θ_a = θ_b`); `true` writes the disjunctive big-M form `\|−θ_a + θ_b + x·f + φ\| ≤ M·(1 − u)` (`u = capainst/C_max`, or a binary `kvlbuild` under `integer_expmod`), in both `kirchhoff_mode`s. `M` = `Line.kvl_big_m` or the shortest existing-line path bound. See [formulation §5.6](formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors) |
| `kvl_big_m_mode` | string | `shortest_path` | Big-M of the disjunctive KVL rows of switchable `LineCommitment` lines and disjunctive candidates, both `kirchhoff_mode`s: `shortest_path` = `min(per_cycle, P_l)` with `P_l` the shortest path between the line ends over the always-on existing lines, edge length `\|x_τ\|·F + \|φ\|` (Binato, Pereira, Granville 2001; `per_cycle` value when no path exists); `per_cycle` = in `cycle_basis` `M_l = Σ_{e∈C, e≠l} \|x_τ,e\|·F_e + \|Σ ε φ\|` from the cycle's own flow bounds, in `node_angle` the angle span `2·θ_max + \|φ\|`; `global_theta` = legacy `2·θ_max·\|C\| + Σ \|φ\|` from the global `theta_max` (1e6-1e7 on a 118-bus case). `LineCommitment.kvl_big_m` / `Line.kvl_big_m` cap `M_l`. See [formulation §OTS](formulation/mathematical-formulation.md) |
| `power_scale_mode` | string | `off` | Per-area power base under `network_model = lindistflow`: `off` = every power column in MW; `area` = each LinDistFlow area (connected zone buses) gets the column scale `s_a = 1/median(\|kr\|+\|kx\|)` (power of two, clamped to [1e-4, 1e3]) on line P/Q flows, generation, load and battery flows, a boundary line `max(s_a, 1)`, and scalar bound sentinels above 100× the area load + generation are clamped. Exact change of variable: duals (LMPs) and outputs keep $/MWh and MW. See [distribution expansion](methods/distribution-expansion.md#numerics-per-area-power-base) |
| `expansion_capacity_bound_mode` | string | `by_voltage` | Finite bound of an expansion line with `capacity` unset and no finite expansion limit (`expmod` / `capmax` ≥ 1e20), used only where the formulation needs one: the `C_max` of the disjunctive candidate KVL and the loss range `F`.  `by_voltage` = 3·SIL at the line kV (`Line.voltage`, else the lower bus kV), else `default_expansion_capacity_bound`; `fixed` = `default_expansion_capacity_bound`; `off` = no bound.  The bound becomes the line's `capainst` upper bound and is warned once per line.  See [input data](input-data.md#unset-capacity-on-an-expansion-line) |
| `default_expansion_capacity_bound` | float | `5000` | Bound [MW] of `expansion_capacity_bound_mode = fixed`, and the no-kV fallback of `by_voltage` |
| `candidate_line_kvl_indicator` | string | `fraction` | Build indicator `u` of the disjunctive candidate KVL for **continuous** modules (`integer_expmod` lines always use a binary): `fraction` keeps a pure LP with `u = capainst/C_max`, so a partly built line relaxes its voltage law in proportion to the unbuilt fraction (an LP lower bound; gtopt warns once per case naming the continuous candidates that lie in a loop); `binary` adds the `kvlbuild` binary with `capainst ≤ C_max·u`, exact once built (makes the problem a MIP). See [formulation §5.6](formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors) |
| `use_line_dlr` | bool | `true` | Global switch for the dynamic line rating: `false` ignores every `Line.dlr` block and the lines keep their static `tmax` (static-vs-DLR comparisons). DLR via critical spans (Matus et al. 2012, DOI [10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254); Open access: [ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating), [PDF (Universidad de Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf)) and IEEE Std 738-2012 ampacity. Also `--set model_options.use_line_dlr=false` |
| `dlr_limit_mode` | string | unset | How a `Line.dlr` rating combines with the static limits: `replace` = the DLR rating replaces `conductor_rating_*` (without one, `max_rating`/`min_rating`) and `tmax_normal_*`; `min` = `min(static, DLR rating)` in every block. Unset: `replace` on lines with a `conductor_rating_*`, `min` otherwise (historical `min(tmax, DLR)`). Flow, outage, equipment and security limits always apply. Per-line `Line.dlr.limit_mode` overrides |
| `scale_objective` | float | `1000` | Objective coefficient divisor, the same default for every method (monolithic, SDDP, cascade).  `1` turns the division off (the SDDP / cascade default from 2026-05 to 2026-11; lower basis kappa on some cut-heavy SDDP runs, same solution) |
| `scale_theta` | float | auto | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians. `auto_scale = false` and unset ⇒ 1. Values < 1 shrink θ and log a warning (the meaning was inverted before 2026-11). A manual value always wins over auto (`theta_max` is still auto-computed); set it with `--set model_options.scale_theta=1000` or the converters' opt-in `--scale-theta FACTOR` (`plp2gtopt`, `plexos2gtopt`), which emit nothing by default |
| `demand_fail_cost` | float | `1000` | Penalty $/MWh for unserved demand (value of lost load) for every demand without its own `fcost`. `0` = unpenalized (freely sheddable) load; for non-sheddable load set `Demand.forced = true`. See [Unserved-demand cost](input-data.md#unserved-demand-cost-and-hard-demand) |
| `demand_fail_segments` | array | -- | Default stepwise curtailment curve `[{fraction, cost}, …]` (scalar costs) for demands with neither `fcost` nor `fail_segments`; takes precedence over `demand_fail_cost`. See input-data §3.3 |
| `battery_cost_eps` | float | `0` | 0 (off); 0.1 \$/MWh recommended to suppress simultaneous charge/discharge under negative prices.  \$/MWh on BOTH the charge and the discharge column of every Battery without its own `cost_eps` (block-duration weighted, like `loss_cost_eps`). Simultaneous charge + discharge is unprofitable while the bus price stays above `−ε·(1+η_rt)/(1−η_rt)` (−0.95 \$/MWh at η_rt = 0.81). `0` is the model without the cost |
| `battery_annual_standing_loss` | float | `0.48` | Self-discharge [p.u./year] for every Battery whose `annual_standing_loss` is unset (4 %/month, Li-ion cell + BMS; linear hourly drain = value/8760). `0` restores the legacy lossless default. Explicit per-battery values win; Reservoir/other storage unaffected |
| `reserve_coupling` | string | `"warn"` | How `validate_planning` treats a ReserveZone requirement coupled to dispatch (endogenous load term, `flow_coef`, endogenous inertia, commitment inertia with a relaxed Commitment, line contingencies, `contingency_includes_reserve`): `"warn"`, `"error"` (reject the case) or `"off"`.  Such a coupling puts a $\beta\mu$ credit into the LMPs and can price buses negative (formulation §5.9) |
| `outage_reserve_mode` | string | `"none"` | Reserve reaction to `Generator.outage_fraction` (maintenance): `"none"` (the headroom rows follow the outage-scaled generation bounds; `urmax` / `drmax` untouched), `"proportional"` (`urmax` / `drmax` also scaled by `1 − f`: the unit offers reserve only for the share of the block it is in service) or `"exclude"` (no reserve in a block with `f > 0`; a `urmin` floor is clamped to 0). Inert without an outage schedule. CLI: `--set model_options.outage_reserve_mode=NAME` |
| `battery_power_envelope` | bool | `true` | Emit `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` per block on every battery converter (`Converter/power_envelope`), cutting simultaneous full-power charge + discharge |
| `battery_energy_envelope` | bool | `false` | Emit the single-period convex-hull facets `a·e_{k−1} + η_in·Δ·p_charge ≤ emax` and `a·e_{k−1} − Δ·p_discharge/η_out ≥ emin` per battery block (`Battery/envelope_up`, `Battery/envelope_dn`; Elgersma et al. 2024).  Valid for every non-simultaneous schedule; removes simultaneous charge + discharge when one direction alone would overflow / underflow the store (formulation §5.7) |
| `battery_simultaneity_check` | bool | `true` | Post-solve report of battery blocks with `min(p_charge, p_discharge) > battery_simultaneity_tol`: warning with count, MWh cycled / burned and worst blocks, plus `Battery/simultaneous_sol` [MW] and `Battery/simultaneous_loss_sol` [MWh] for the flagged blocks.  Report-only |
| `battery_simultaneity_tol` | float | `1e-4` | Tolerance [MW] of `battery_simultaneity_check` |
| `battery_flow_mode` | string | `split` | Battery formulation: `split` (charge + discharge columns, SoC equality) or `single` (one signed flow in the bus balance, two SoC rows; exact at non-negative prices, may spill energy under negative prices).  Per-battery `Battery.flow_mode` overrides.  Features `single` cannot represent are rejected by validation |
| `battery_spill_check` | string | `warn` | Post-solve energy-spill check of `single` batteries: `warn` (log count, worst block and bus LMP; write `Battery/spill_sol` [MWh]), `error` (also fail the run) or `off`; spills at a zero bus price are degenerate (no cost impact), logged at info level and never fail the run |
| `battery_spill_tol` | float | `1e-6` | Tolerance of `battery_spill_check`, relative to the block energy capacity `max(emax, 1 MWh)` |
| `reserve_shortage_cost` | float | -- | Penalty $/MWh for unserved reserve (formerly `reserve_fail_cost`) |
| `hydro_spill_cost` | float | -- | Default penalty $/m³ for unmet hydro rights (falls back to `0.0` when unset; formerly `hydro_fail_cost`). Overridden by per-element `fail_cost` |
| `hydro_use_value` | float | -- | Default benefit $/m³ for exercising hydro rights (falls back to `0.0` when unset). Overridden by per-element `use_value` |
| `state_violation_cost` | float | -- | Penalty $/MWh for state-variable violations in the SDDP elastic filter (formerly `state_fail_cost`). Fallback when an element (reservoir, etc.) does not define its own `scost`. Converted to physical units via the element's `mean_production_factor` |
| `demand_fail_rhs_shift` | bool | `false` | Write unserved demand as `load − lmax ∈ [−lmax, 0]` and move the `fail_cost·lmax` baseline into the bus-balance / capacity right-hand sides instead of the objective constant (same optimum, no large constant). Legacy alias `demand_option_c` |
| `allow_oversupply` | bool | `false` | Relax the bus balance to `≥` (free disposal of surplus energy): over-supplied buses price at 0 instead of negative. Changes the reported LMPs |
| `strict_storage_emin` | bool | `true` | Enforce the per-stage reservoir `emin` as a hard bound on the stage-start and stage-end volumes; `false` = PLP style (only the energy balance, SDDP keeps the trajectory above `emin`) |
| `periodic_storage` | bool | `false` | Storages on periodic stages (`Stage.periodic`, default `period_hours` set or point sampling): `daily_cycle` storages start each typical period free and close on themselves; state storages run one real cycle and move by `n · Δ_cycle` (`n = duration / period_hours`). `false` keeps the legacy chain / stretched balance |
| `auto_relax_unchargeable_close` | bool | `false` | A battery stage that cannot meet `efin == eini` for lack of charging (charge capability `min(pmax_charge, co-located source pmax)` 0 on every block, or a full start: none in the trailing blocks with `eini` near `emax`) and `eini > 0` closes with `efin <= eini` (the equal close is infeasible there under a standing loss). Only where the battery gives no explicit `Battery.cycle_close` for the stage and its start level is pinned by `eini`; each relaxed (battery, stage) is logged. `false` keeps the equal close |
| `lp_reduction` | bool | `false` | Skip provably-zero columns / rows at assembly (e.g. a generator with `pmax = pmin = 0` and its commitment). Helps solvers with a weak presolve; can shift the optimum slightly because such units also lose their commitment. CLI: `--lp-reduction` |
| `auto_scale` | bool | `true` | Automatic per-element scaling (reservoir energy, LNG energy, battery / storage energy, bus angle). `false` (CLI `--no-scale`) keeps raw physical units (debugging; much higher kappa) and disables the two switches below |
| `auto_scale_batteries` | bool | `true` | Battery energy auto-scale: `s = 10^ceil(log10(E/1000))` above 1000 MWh, `s = 10^floor(log10(E))` below 1 MWh, `s = 1` in between, clamped to [1e-3, 1e6]; `E` = `emax`, else `capacity`, else `capmax` (file-backed values are not read). An explicit `variable_scales` energy entry (per element or class-wide) wins. Only LP conditioning changes; solutions, duals, outputs and cuts stay physical. `false` = no battery scale (pre-2026-11 behaviour) |
| `auto_scale_storage` | bool | `true` | The same rule for ThermalStorage, HydrogenStorage, AmmoniaStorage and AllowancePool. Reservoirs and LNG terminals keep their own rule (above 1000 only) under `auto_scale` |
| `theta_max` | float | auto | Bound of the voltage-angle columns, `θ ∈ [−theta_max, theta_max]`. Auto: `Σ tmax·x_τ` over the lines (never caps a flow below `tmax`); `2π` when `auto_scale = false` |
| `dc_line_resistance_threshold` | float | `1e-7` | Per-unit floor `\|R/V²\|` below which a line is lossless (its loss model is dropped). `0` disables |
| `scale_loss_link` | float | auto | Row factor of the loss link row `loss − Σ loss_k·seg_k = 0`; auto = a power of 10 from `median(R/V²)`; `1` disables. Not used by `linear`, `piecewise_direct`, `none` |
| `loss_secant_segments` | int | `1` | `tangent_signed_flow` only: secant segments per line and block (with `loss_use_sos2`). Per-line `Line.loss_secant_segments` overrides |
| `loss_use_sos2` | bool | `false` | `tangent_signed_flow` only: SOS2 ordering of the secant segments (needs a solver with native SOS2 — CPLEX, Gurobi, SCIP — or `sos2_fallback: binary`). Per-line `Line.loss_use_sos2` overrides |
| `sos2_fallback` | string | `error` | SOS2 on a solver without native SOS2 (HiGHS, CBC, MindOpt): `error` = LP load fails with a clear message; `binary` = equivalent binary segment-selector encoding (a MIP); `binary_always` = binary encoding on every solver. See [solvers](solvers.md#sos2-special-ordered-sets) |
| `units_mode` | string | `strict` | Strictness of unit strings read from files (SI unit catalog `share/gtopt/units_catalog.json`): `strict` rejects unknown units, case-variants (`KWh`, `kwh`) and deprecated aliases; `lenient` accepts deprecated aliases (`$`, `hm³`, `tCO2`, …) with a warning and normalizes them. Case-variants are rejected in both modes. CLI: `--set model_options.units_mode=lenient` |
| `naming_dialect` | string | -- | Naming dialect to enforce (`gtopt`, `plp`, `sddp`, `plexos`, `pypsa`, `pandapower`; see `share/gtopt/naming_dialects.json`): warns on keys from another dialect and writes `planning.json` keys in that dialect. CLI: `--naming-dialect` |
| `objective_mode` | string | `"cost"` | `"emissions"` minimises total emissions: generator dispatch cost coefficients (`gcost`, fuel, piecewise heat-rate segments) are zeroed and each emission source is charged at its zone weight `price_z / price_ref` (1 when unset); every other cost is read as tCO₂-eq of the reference zone (`emission_slack_zone`), so the objective and all duals are in tCO₂-eq. Emission prices and caps are not model options; set `price`, `cap` and `cap_cost` on an `EmissionZone` (see [Emissions](emissions.md)). The former `emission_cost` / `emission_cap` options were removed |
| `emission_slack_zone` | string | auto | Reference `EmissionZone` of the emissions objective: unset = the only zone of a one-zone system; a zone name; `"none"` = absolute zone prices and segment fuel cost kept (the earlier objective) |
| `continuous_phases` | string | `"none"` | Phase-range expression controlling which phases run LP-relaxed (integers become continuous: expansion modules, commitments, and under `lindistflow` the discrete tap selectors, switched capacitor steps, switch status and radiality edges). Syntax: `"all"`, `"none"`, `"0"`, `"1,3:5,8:"`, `":3"`. Settable per cascade level |
| `pricing_mode` | string | `"fixed"` | MIP only: which LP supplies the duals (nodal prices) after the MIP; the dispatch is the same in every mode. `"fixed"` = all integers fixed at the incumbent (the polish LP); `"relaxed"` = LP relaxation of the full MIP; `"fast_start"` (alias `"fast-start"`) = integers fixed except fast-start commitments, whose status is relaxed to [0, 1]. A non-optimal pricing LP falls back to `fixed` with a warning; every (scene, phase) is recorded in `pricing.csv`. CLI: `--pricing-mode`. See formulation §5.15 "Pricing" |
| `transition_integrality` | string | `"auto"` | Integrality of the commitment startup / shutdown columns (v / w) on a MIP build: `"auto"` = binary (exact); `"continuous"` = always continuous in [0, 1] (not exact with start / stop ramps); `"binary"` = always binary. The status u is always integer; `relax`, `continuous_phases` and `--no-mip` relax u, v, w together. `Commitment.transition_integrality` overrides it per unit |
| `startup_tier_integrality` | string | `"continuous"` | Integrality of the commitment hot / warm / cold start selectors: `"continuous"` (the tier rows are totally unimodular once v / w are integral) or `"integer"`. Integer selectors are relaxed with u in `pricing_mode = "fast_start"`. `Commitment.startup_tier_integrality` overrides it per unit |
| `fast_start_max_hours` | float | `1` | Auto rule for `pricing_mode = "fast_start"`: a commitment without an explicit `fast_start` is fast-start when `min_up_time` and `min_down_time` are both ≤ this value [h] (unset = 0). Must be ≥ 0 |
| `risk_measure` | string | `"expected"` | **Social CVaR** — the planner's / regulator's risk measure of the scenario costs: `"expected"` (risk-neutral, LP byte-identical), `"cvar"` = (1 − λ)·E[C] + λ·(mean of the tail) or `"trim"` = (1 − λ)·E[C] + λ·(mean outside the tail), λ = `cvar_weight`, tail mass 1 − `cvar_alpha`, tail chosen by `risk_rank_by` / `risk_tail`. Investment is first-stage; only operating cost is risk-adjusted. Monolithic, single-phase only (SDDP / cascade rejected). Duals become risk-adjusted; `risk_measure.csv` holds the risk-adjusted scenario probabilities. Use it instead of a risk premium in `wacc`, never on top. The investor's (private) risk belongs in the ex-post evaluation, not here. See formulation §4.5 |
| `cvar_alpha` | float | `0.95` | Tail level α ∈ [0, 1): the tail is the (1 − α) share of probability mass. `cvar`: 0 = expectation, → 1 = worst scenario. `trim`: must be > 0 |
| `cvar_weight` | float | `0.5` | Weight λ ∈ [0, 1] of the tail term. 0 = expected cost; 1 = pure tail measure (`cvar` then gives the scenarios outside the tail zero weight and unpriced dispatch) |
| `risk_rank_by` | string | `"cost"` | How the tail is ranked: `"cost"` = endogenous system cost at the optimum (Rockafellar–Uryasev rows; only `cvar` with `risk_tail = "upper"` is convex and allowed); `"index"` = exogenous `Scenario.risk_index` (e.g. a hydrology index wet → dry, or a supply-risk metric), fixed risk-adjusted weights, no extra rows |
| `risk_tail` | string | `"upper"` | Side of the ranking that forms the tail: `"upper"` (highest cost / index) or `"lower"` (lowest index). With `"index"` the user decides which hydrologies are the supply risk (e.g. the dry tail) |
| `uc_formulation` | string | `"energy_block"` | Unit-commitment formulation: `"energy_block"` (block-average power) or `"power_based"` (power at block boundaries, trapezoid energy, start-up / shut-down trajectories; Morales-España et al.). `Commitment.uc_formulation` overrides it per unit. See [Unit Commitment §4.6](unit-commitment.md#46-power-based-formulation-uc_formulation--power_based) |
| `ramp_formula` | string | `"backward"` | Ramp discretisation: `"backward"` (interval slope; on point stages the step is the node spacing `t_k − t_{k−1}`) or `"central2"` (second-order node derivative; opt-in, not recommended, warns) |
| `ramp_wrap` | bool | `false` | `central2` only: wrap the first / last node around the period |
| `long_transition` | string | -- | Planning default of `Commitment.long_transition` (`"on"`, `"off"`, `"no_uc"`) for cyclic units whose min up / down time or start window exceeds the typical period. Unset: such undeclared units are a validation error |
| `battery_commitment_model` | string | `"converter"` | Expansion of `Battery.commitment = true`: `"converter"` = discharge Commitment `uc_<bat>_gen` + the Converter's per-block `u_charge` binary (legacy LP); `"commitment"` = two binary battery-mode Commitments `uc_<bat>_gen` / `uc_<bat>_dem`, so every Commitment option applies to both modes |
| `commitment_breaks` | number[] | -- | Planning default of the daily (non-uniform) commitment grid: cell boundaries in hours of the day, [0, 24), strictly increasing (e.g. `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]`), for units without their own `commitment_breaks` / `commitment_period` / `commitment_grid` `"block"` / `"cells"`; `Stage.commitment_breaks` overrides it per stage. Nodes map by their clock time `Stage.start_hour + t`. See [Typical-week sampling §4c](methods/typical-week-sampling.md) |
| `transition_status_rows` | bool | -- | **Removed**: the rows `v ≤ u` / `w ≤ 1 − u` no longer exist (binary v / w make them redundant). Still parsed so old files load; a warning is logged and the value ignored |
| `storage_integration` | string | per type | Point-sampled stages only (`Stage.sampling = "point"`; block stages always use `block`): storage-balance time integration. `block` (alias `cc` / `clenshaw_curtis`: block weights, which are the Clenshaw–Curtis weights on a Chebyshev grid), `trapezoid`, `lg4` / `lg6` (banded Lagrange rules), `lg4_pos` / `lg6_pos` (same with non-negative weights). Resolution: element `storage_integration` → `reservoir_storage_integration` / `battery_storage_integration` → this value → `lg4_pos` (reservoirs) / `block` (other storages). See [Typical-week sampling](methods/typical-week-sampling.md) |
| `reservoir_storage_integration` | string | `"lg4_pos"` | Point-stage rule of reservoirs (see `storage_integration`) |
| `battery_storage_integration` | string | `"block"` | Point-stage rule of batteries and the hydrogen / thermal / ammonia storages (see `storage_integration`) |

**`ac_check_linear_solver = auto`.**  The rule comes from the bake-off of
the four backends through the AC check's block loop (Newton from a flat
start, one cached `Symbolic` + `Numeric` per task, 168 hourly load levels,
1 / 4 / 8 / 16 threads; IEEE 118 and the synthetic Texas ACTIVSg2000).
Every backend gives the same Newton iterations and voltages within
1e-14 p.u. / 2e-13 rad, and TSan (instrumented KLU and SuperLU, 16
threads on one shared `Symbolic`) reports nothing.  `builtin` is chosen
because it is never slower end to end (ACTIVSg2000: 2.50 s builtin, 2.60 s
KLU, 7.4 s SuperLU, 9.2 s Eigen at 1 thread; 1.13 / 1.17 / 5.4 / 3.9 s at
16), it uses the least memory per thread (its index structure lives in the
shareable `Symbolic`: 0.72 MB numeric per thread vs 1.21 MB KLU, 1.7 MB
SuperLU, 12.9 MB Eigen on ACTIVSg2000), and it allocates nothing after
the first factor (Eigen and SuperLU allocate per call).  KLU refactors
1.75× faster in isolation (1.06 ms vs 1.86 ms on ACTIVSg2000) but the
Newton loop's assembly and mismatch dominate; choose it with
`ac_check_linear_solver = klu` where the factorisation is the bottleneck.
Because the builtin LU is never slower, the external backends are not
built by default: a build has them only when configured with
`-DGTOPT_SPARSE_LU_KLU=ON`, `-DGTOPT_SPARSE_LU_SUPERLU=ON` or
`-DGTOPT_SPARSE_LU_EIGEN=ON` (asking for one that is not built is an
input error that names the option).

**Builtin LU pivot test (`ac_check_lu_pivot_mode`,
`ac_check_lu_growth_limit`).**  The builtin LU never exchanges rows: it
eliminates in the minimum-degree order and only *judges* each pivot d_k.
`relative` (default) fails d_k when `|d_k| <= tol · s_k`, tol = 1e-12 and
`s_k = max(max_j |a_kj|, max_{j>k} |u_kj|)`, the largest entry of row k of
the Jacobian and of the reduced row k of U.  Both maxima are read while
the up-looking factorisation scatters and copies row k anyway, so the
test costs one `|·|` and `max` per entry of J and of L + U and no
memory.  It is invariant under row scaling (an equation written in MW
instead of p.u.), and it bounds `|u_kj / d_k| <= 1/tol`, so x_k is never
recovered from a cancellation of entries 10^12 times larger than the
pivot — the absolute test let a pivot of 1e-11 under off-diagonals of
1e6 through with an O(1) error at κ ≈ 1.  It is not invariant under
column scaling (no O(nnz) local test is; that needs equilibration).  A
NaN or Inf pivot fails in both modes, and in `relative` mode any NaN /
Inf in row k fails row k.  `ac_check_lu_growth_limit` (default 1e8)
fails the factor when `max|U| > limit · max|J|` (Wilkinson's 2^{n−1}
growth passes every single-pivot test); with `relative` it costs one
comparison per row, since the row maxima are already there, so it is on
by default.  A failed builtin factor is never an error: the Newton step
is solved by the dense LU with partial pivoting
(`NewtonWorkspace::dense_fallbacks`).  On IEEE 14 / 118 and ACTIVSg the
Jacobian pivots are of the order of their rows, so neither test fires
and the results do not change.  `absolute` with `ac_check_lu_growth_limit
= 0` reproduces the previous builtin exactly (except that a NaN / Inf
pivot now fails).

**Testing the builtin LU against external matrices.**  Besides the
generated cases of `test/source/test_sparse_lu_builtin.cpp`, the test
`sparse LU builtin: SuiteSparse power matrices` runs the builtin on
power-network matrices of the SuiteSparse Matrix Collection (the
smallest TSOPF matrices with values, and the HB/bcspwr01–10 patterns
with seeded dominant and scaled B-matrix values).  They are not shipped
with gtopt: `tools/get_lu_test_matrices.sh` downloads them from
<https://sparse.tamu.edu> (Matrix Market format, a few MB) into
`$GTOPT_LU_MATRICES_DIR` (default `~/data/fuentes/suitesparse`), checks
their SHA-256 and writes `SOURCES.txt`.  The test runs only when
`GTOPT_LU_MATRICES_DIR` is exported and skips otherwise.  License of the
collection: CC-BY 4.0; cite T. A. Davis and Y. Hu, "The University of
Florida Sparse Matrix Collection", ACM TOMS 38(1), 2011,
<https://doi.org/10.1145/2049662.2049663>.

## SolverOptions Fields

The `solver_options` sub-object (also embedded in `monolithic_options`,
`sddp_options.forward_solver_options`, and `sddp_options.backward_solver_options`)
configures the LP backend.

A `solver_options` object read from JSON fills its omitted plain fields
with `algorithm = "barrier"`, `threads = 2`, `presolve = true`,
`log_level = 0`, `crossover = "auto"`, `max_fallbacks = 2` and
`scaling = "automatic"`; without any `solver_options` object the
backend chooses (`algorithm = "default"`, `threads = 0`).  The SDDP
forward / backward passes turn a remaining `"default"` algorithm into
`"barrier"` and `threads = 0` into `1`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `algorithm` | string | `"barrier"` | LP algorithm: `"default"` (backend choice), `"primal"`, `"dual"`, `"barrier"`.  JSON takes the name only (the old integer codes are not accepted) |
| `threads` | int | `2` | Solver threads per LP (`0` = solver default; see above) |
| `presolve` | bool | `true` | Apply LP presolve before solving |
| `log_level` | int | `0` | Solver output verbosity (0 = none) |
| `log_mode` | string | `"nolog"` | Solver log-file policy: `"nolog"` or `"detailed"` (per-scene/phase/aperture file); the legacy numeric codes `0` / `1` are also accepted |
| `optimal_eps` | float | -- | Optimality (reduced-cost) tolerance, passed to the solver as given.  Unset: the solver parameter file's value if it sets one (e.g. `CPXPARAM_Simplex_Tolerances_Optimality` in `solvers/cplex.prm`), else `1e-6 / scale_objective` (clamped to [1e-9, 1e-1]) when `scale_objective != 1`, else the solver default.  The value used and why is logged once |
| `feasible_eps` | float | -- | Feasibility tolerance (nullopt = solver default) |
| `barrier_eps` | float | -- | Barrier convergence tolerance (nullopt = solver default) |
| `mip_gap` | float | -- | MIP only: target relative optimality gap (unset = solver default; HiGHS `mip_rel_gap`, CPLEX `EPGAP`, CBC `ratioGap`, …) |
| `mip_gap_abs` | float | -- | MIP only: target absolute gap in physical objective units, $ (divided by `scale_objective` before it reaches the solver; unset = solver default). Unlike `mip_gap`, insensitive to a large constant in the objective (e.g. a future-cost term) |
| `memory_emphasis` | bool | -- | Ask the backend for its memory-saving mode (CPLEX `MEMORYEMPHASIS`; other solvers ignore it). Unset leaves the solver default. Independent of `sddp_options.low_memory_mode` |
| `time_limit` | float | -- | Wall-clock budget in seconds for the whole solve of one LP/MIP (0 = no limit): MIP-start stages and algorithm-fallback retries share it — each retry gets the remaining time and retries stop once < 1 s is left.  For a MIP with `mip_polish` on, min(5 % of the budget, 300 s) is reserved for the integer-fixed LP re-solve (the polish gets the remaining time, at least 10 s) |
| `mip_polish` | bool | `true` | MIP only.  After the MIP stops — optimal, or non-optimal at a time / node / solution / memory limit or abort while holding a feasible incumbent — fix every integer column at its incumbent value and re-solve the remaining LP (CPLEX: `CPXPROB_FIXEDMILP`).  The reported objective, primal and duals are those of the fixed LP, which is never worse than the incumbent.  Runs whether or not duals are written.  A limit stop stays non-optimal: the run still exits 1 and `solution.csv` reports status `5` / `limit_polished`; the log prints the incumbent and polished objectives.  If the fixed LP fails, the incumbent is kept and a warning is logged.  `false` reports the raw incumbent (and, on a limit stop, no duals) |
| `scaling` | string | `"automatic"` | Internal solver scaling strategy: `"none"`, `"automatic"`, `"aggressive"` (or the codes `0` / `1` / `2`).  Unset in a JSON `solver_options` object, and in the SDDP passes: `"automatic"`; otherwise the solver default |
| `crossover` | string | `"auto"` | Barrier only. `"auto"`, `"primal"`, `"dual"`: cross over to a vertex (basis, vertex duals); `"none"`: keep the interior point (interior duals, no basis, the next solve starts cold). HiGHS has one crossover, so `primal` / `dual` act like `auto` there. The SDDP forward pass picks `none` itself when nothing needs its basis (see `docs/solvers.md`); an explicit value always wins. Applied per solve: a `none` solve does not leave later solves of the same LP without crossover; set `none` in every pass's options to keep it off everywhere |
| `barrier_solver` | string | `"auto"` | Which interior-point code runs `algorithm=barrier` (HiGHS only; other solvers ignore it). `"auto"`: HiPO (parallel) when HiGHS was built with HiPO, else IPX; `"hipo"`: HiPO (falls back to IPX like `auto`); `"ipx"`: IPX (serial), the barrier before HiPO builds. Also selects the IPM a HiGHS MIP falls back to (`mip_ipm_solver`) |
| `mip_lp_algorithm` | string | -- | MIP only: algorithm of the root LP relaxation, `"default"`, `"primal"`, `"dual"` or `"barrier"` (the `barrier_solver` IPM on HiGHS). Unset: the solver default (HiGHS `mip_lp_solver=choose`; CPLEX `StartAlgorithm` untouched). HiGHS `mip_lp_solver`, CPLEX `CPX_PARAM_STARTALG`; other solvers ignore it |
| `kappa_mode` | string | compiled default | Basis condition number read after each solve: `"estimate"` (HiGHS Hager estimate, CPLEX `CPX_KAPPA`), `"exact"` (HiGHS exact, one FTRAN per row, very slow on large LPs; CPLEX `CPX_EXACT_KAPPA`; for verification and studies), `"off"` (kappa is neither queried nor printed: no solver call, no `kappa` / `max_kappa` columns in `solution.csv`, no kappa in logs, stats or high-kappa warnings). Gurobi: `Kappa` / `KappaExact`; CLP: its dual-error proxy for both; MindOpt, SCIP, cuOpt have no kappa. Read once per solve. When unset: `$GTOPT_KAPPA_MODE`, else the compiled default (CMake `GTOPT_KAPPA_MODE_DEFAULT`; `auto` = `off` in release builds, `estimate` in Debug / CIFast; shown by `gtopt --version`). `run_gtopt --kappa-mode MODE` forwards it |
| `advanced_basis` | bool | `false` | Warm re-solve from the basis resident on the backend (simplex only: `primal` / `dual` from `algorithm`, primal for `default` / `barrier`).  CPLEX: `CPX_PARAM_ADVIND = 1` + `LPMETHOD`, applied after the parameter file; HiGHS: simplex, presolve and crossover off (see `cold_solve_without_basis`); Gurobi, MindOpt and CLP / CBC use their own warm-start settings.  On a backend without a basis it is a cold solve.  Mostly set internally (SDDP, MIP start); the per-pass objects do not carry it |
| `cold_solve_without_basis` | bool | `true` | HiGHS: when `advanced_basis` is requested but the LP holds no basis yet (first SDDP forward solve of a cell), solve cold with the normal settings (`algorithm`, `presolve`). `false` applies the warm settings anyway (simplex, presolve off), the behaviour before 2026-11, several times slower on the first solve of a cell |
| `deterministic_parallel` | bool | `false` | Reproducible multi-threaded solves. CPLEX: `true` sets `CPX_PARAM_PARALLELMODE` to deterministic, so the same LP, thread count and machine always give the same solution whatever the machine load; unset / `false` keeps opportunistic mode (faster, but on a degenerate LP the optimal basis, hence duals and reduced costs, can change from run to run under load). The e2e golden tests set it (`integration_test/cmake/run_gtopt.cmake`). Other solvers ignore it |
| `accept_optimal_infeas` | bool | `true` | CPLEX LP status `CPX_STAT_OPTIMAL_INFEAS` (5, "optimal with unscaled infeasibilities"). Unset / `true`: accepted as optimal with one warning per solve giving the max unscaled primal / dual infeasibility, no fallback re-solve. `false`: not optimal, so the `max_fallbacks` cycle re-solves and the cell fails when no attempt reaches OPTIMAL (the behaviour before this option). Other solvers ignore it |
| `mip_heuristic_effort` | float | -- | MIP only, HiGHS only: share of the MIP effort spent in primal heuristics, 0–1 (HiGHS default 0.05; 0.5 under `monolithic_options.mip_start.inject.effort = repair` unless this is set). Other solvers ignore it (use `param_file`) |
| `max_fallbacks` | int | `2` | On non-optimal exit, cycle through barrier → dual → primal up to this many times. `0` disables fallback. Each cycle logs one WARN line with every attempt's algorithm and native solver status (code and name) and the outcome |
| `param_file` | string | -- | Backend-native parameter file (CPLEX `.prm`, …), read before the typed fields above. A relative path is resolved against `input_directory` first (the case directory wins, so `"solvers/cplex.prm"` works when gtopt runs from an output directory); the working directory is only a fallback when the case has no such file.  The resolved path and which location supplied it are logged; a missing file is reported at WARN.  Unset: `<input_directory>/solvers/<solver>.prm` is used when it exists (auto-discovery).  Warm-start siblings in the same directory (`cplex_warmstart.prm`, `gurobi_warmstart.prm`, `mindopt_warmstart.prm`, `highs_warmstart.opts`) are applied last on advanced-basis solves; one that pins a simplex method (`CPXPARAM_LPMethod`, `Method`, `simplex_strategy`, `solver = ipm`) differing from the method the configured `algorithm` selects (dual for `dual`, primal otherwise) is reported at WARN at startup, per options bundle |

## MonolithicOptions Fields

> **Boundary cuts**: configure them on the FutureCost element
> (`system.future_cost_array`, see
> [Input Data — Future Cost](input-data.md#326-future-cost)).  The
> `boundary_*` keys below are deprecated aliases, honoured only when
> `method` is `monolithic`.  The monolithic solver never reads
> `sddp_options`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `solve_mode` | string | `"monolithic"` | Solve mode: `"monolithic"` or `"sequential"` |
| `solver_options` | `SolverOptions` | -- | Per-method LP solver configuration |
| `boundary_cuts_file` | string | -- | Deprecated alias → `future_cost_array[].cuts_file` |
| `boundary_cuts_mode` | string | -- | Deprecated alias → `future_cost_array[].mode` |
| `boundary_cut_sharing_mode` | string | -- | Deprecated alias → `future_cost_array[].sharing` |
| `boundary_max_iterations` | int | -- | Deprecated alias → `future_cost_array[].iteration_limit` |
| `mip_start` | `MipStartOptions` | off | Feasible MIP starting point for unit-commitment MIPs (LP relaxation, rounding, propagation dive, repair, injection; `enabled`, `relax`, `round`, `domain_rules`, `dive`, `scip_repair`, `inject`, `from_file`, `dump_file`, `seed_solution_file`, `skip_relaxation`, `root_basis_cache_file`, `root_basis_cache_refresh` (re-save after a warm run: rolling windows start from the previous basis), `root_basis_cache_algorithm` (`primal` default / `dual` on the loaded basis)). CLI: `--mip-start`. See [Monolithic §4.5](methods/monolithic.md#45-mip-warm-start-pipeline-mip_start) |

### MipStartOptions (`monolithic_options.mip_start`)

Every field is optional; the defaults below apply at the point of use.
`--set monolithic_options.mip_start.<path>=<value>` reaches any of them.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enabled` | bool | `false` | Run the start pipeline (relaxation, candidate, repair, injection) |
| `relax.solver_options` | `SolverOptions` | -- | Solver options of the LP-relaxation solve only, overlaid on the monolithic ones |
| `relax.check` | bool | `false` | Run the relaxation feasibility analysis even when `enabled` is off (diagnosis only) |
| `relax.report_saturated` | bool | `false` | Log the binding rows (nonzero dual) of the relaxation |
| `relax.on_infeasible` | string | `"stop"` | Infeasible relaxation: `"stop"`, `"warn"` (go on to the MIP) or `"feasopt"` (alias `"diagnose"`: diagnose, then stop) |
| `round.threshold` | float | `0.5` | Relaxed binary rounded up to 1 at or above this value |
| `domain_rules.min_up_down` | bool | `true` | Min up / down run-length rule of the legacy candidate |
| `domain_rules.commitment_logic` | bool | `true` | Commitment-logic rule of the legacy candidate |
| `domain_rules.peak_injection.enabled` | bool | `true` | Peak-injection rule; windows `peak_window` / `solar_window` = `{start, end}` hours (default 18–23 and 9–17) |
| `dive.enabled` | bool | `true` | Propagation dive generator; `false` = legacy round + domain rules |
| `dive.propagate` | bool | `true` | Bound propagation over every LP row during the dive |
| `dive.verify` | bool | `true` | Solve the fixed-integer LP of the candidate (verification, continuous dispatch) |
| `dive.repair_rounds` | int | `3` | Elastic repair rounds when the fixed-integer LP is infeasible (`0` off) |
| `dive.sub_mip` | bool | `true` | Bounded sub-MIP over the still-violating integers when the repair rounds fail |
| `dive.sub_mip_time_limit` | float [s] | `120` | Wall-clock limit of that sub-MIP |
| `dive.penalty` | float | unset | Elastic deviation penalty in raw objective units added to the original objective; unset = pure feasibility elastic LP |
| `scip_repair.enabled` | bool | `false` | Hand the candidate to SCIP's repair heuristics before injection (needs the SCIP plugin; skipped without it) |
| `unserved_guard.enabled` | bool | `true` | Build the start with served load floored at the relaxation's, so the start does not shed load the relaxation serves |
| `unserved_guard.drop_on_fail` | bool | `false` | No such start found: `false` injects the unguarded start, `true` injects nothing |
| `unserved_guard.tolerance` | float | `1e-6` | Allowed extra shedding per served-load column [raw LP units] |
| `unserved_guard.repair_rounds` | int | `3` | Elastic repair rounds of the legacy candidate's guard |
| `unserved_check.enabled` | bool | `true` | After an optimal MIP, measure unserved energy the MIP gap could hide (runs without a start too) |
| `unserved_check.tighten` | bool | `true` | Re-solve with a tightened gap (and the incumbent as start); `false` only warns |
| `unserved_check.max_rounds` | int | `3` | Maximum tightened re-solves |
| `unserved_check.gap_fraction` | float | `0.5` | Target absolute gap as a fraction of the unserved-energy cost |
| `unserved_check.min_gap` | float | `1e-6` | Floor of the tightened relative gap |
| `unserved_check.min_unserved` | float [MWh] | `1e-3` | Unserved energy below this is ignored |
| `unserved_check.tolerance` | float | `1e-6` | Per-column shedding below the reference that is ignored [raw LP units] |
| `inject.effort` | string | `"repair"` | Backend effort for the injected start: `"check_feasibility"`, `"solve_fixed"`, `"solve_mip"`, `"repair"`, `"no_check"` |
| `from_file` | string | -- | Replay a complete solution dumped by `dump_file` instead of building a candidate (cross-solver hand-off; never guarded) |
| `dump_file` | string | -- | Write this solve's complete solution (every column) for a later `from_file` replay |
| `seed_solution_file` | string | -- | External commitment seed, CSV `generator_uid,block_uid,u`: its statuses seed the rounded commitment of the units it names; the domain rules then repair transitions and run lengths |
| `skip_relaxation` | bool | `false` | With a full `seed_solution_file` or a `from_file` replay: skip the relaxation and inject the start directly (default effort then `solve_fixed`) |
| `root_basis_cache_file` | string | -- | Cache / reuse the root LP basis across runs. CLI: `--root-basis-cache` |
| `root_basis_cache_refresh` | bool | `false` | Re-save the cache after a warm run (rolling windows start from the previous basis) |
| `root_basis_cache_algorithm` | string | `"primal"` | Simplex on the loaded basis: `"primal"` or `"dual"` |

## CascadeOptions Fields

`cascade_options` holds `model_options`, `sddp_options` (global defaults
of every level; `max_iterations` is the global budget), `level_array`
(one `CascadeLevel` per level: `uid`, `name`, `active`, `model_options`,
`model_options_inherit`, `system_file`, `aperture_system_file`,
`sddp_options`, `transition`), `write_level_outputs` (default `false`)
and `model_options_inherit`.  Each level's `sddp_options` accepts the
iteration, aperture, convergence and elastic fields plus its own
`forward_solver_options` / `backward_solver_options`.

- `model_options_inherit` (cascade-wide and per level): `"cumulative"`
  (default) merges a level's `model_options` onto the previous level's
  effective options and warns, per level, naming every option inherited
  from an earlier level's override; `"base"` merges onto the cascade
  base only.
- `transition.inherit_optimality_cuts` (default `0`): carry the
  previous level's optimality cuts into this level: `0` (or unset) does
  not inherit, `-1` inherits and keeps them, `N > 0` drops them after
  `N` training iterations.
- `transition.inherit_cuts_missing_key`: `"skip_cut"` (default), `"drop"`
  or `"error"` for inherited cuts whose state key does not resolve in
  the level (renumbered or aggregated elements).  `"drop"` can
  over-tighten the bound; `"skip_cut"` keeps it valid.
- `transition.inherit_cuts_key_match`: `"uid_or_name"` (default, a
  renumbered element keeps its cuts by name) or `"uid"`.
- `transition.inherit_cuts_key_mismatch`: `"error"` (default) or
  `"warn"` when a uid resolves to an element of another name.
- `transition.inherit_cuts_state_map_file`: CSV state map
  `x_prev = M · x_this` for aggregated or split elements
  (`gtopt-net reduce` writes `<out>.state_map.csv`).
- `transition.inherit_cuts_max_loss` (default `0.10`) and
  `transition.inherit_cuts_lb_tol` (default `1e-4`): the loss fraction
  that escalates the transfer report to ERROR, and the inherited-bound
  check tolerance.

Full reference: [Cascade Method §4](methods/cascade.md#42-cascadeoptions-fields).

## GasOptions Fields

Network-wide defaults of the gas-network model (`options.gas_options`);
a `GasPipe` may override the first three (`gravity`, `temperature`,
`z`).  See [Gas network](gas-network.md).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `gas_specific_gravity` | float | `0.6` | Gas specific gravity G (air = 1) |
| `gas_temperature` | float [K] | `288.15` | Flowing gas temperature |
| `compressibility` | float | `0.9` | Compressibility factor Z |
| `slp_iterations` | int | `0` | Sequential-LP passes re-linearising `weymouth_mode: linearized` pipes at the last solution (monolithic; `0` = single pass) |
| `slp_tolerance` | float | `1e-4` | SLP stop: max \|f − f₀\| / max(\|f₀\|, f_min) |
| `slp_damping` | float | `0.5` | Damping ω of f₀ ← f₀ + ω (f − f₀) (`1` = none) |
| `slp_min_flow` | float | `1e-3` | Minimum \|f₀\| as a fraction of the pipe's `fmax` |
| `slp_initial_flow` | float | `0.1` | First-pass \|f₀\| as a fraction of `fmax` for a pipe without `reference_flow` |
| `slp_proximal_cost` | float | `1e-6` | Cost ρ of the proximal term ρ\|f̄ − f₀\| (`0` off): picks the equal-cost vertex nearest f₀ |
| `linepack_cyclic` | bool | `true` | Line pack closes each stage at least at its initial value; `false` lets it be drawn down (single-stage cases only) |

## LpMatrixOptions Fields

The `lp_matrix_options` sub-object configures how the flat (column-major)
LP representation is built and conditioned before being handed to the
backend.  Only the fields listed below are exposed in JSON; the
coefficient epsilons `eps` (|v| <= eps is dropped, 0) and `stats_eps`
are internal, and the four name
flags (`col_with_names`, `row_with_names`, `col_with_name_map`,
`row_with_name_map`) are set internally and are enabled together when
`--lp-file` is given or `lp_debug` / `lp_error` is on (CLI flag, `--set`
or JSON).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `equilibration_method` | string | topology | Matrix scaling: `"none"`, `"row_max"`, `"ruiz"`.  Unset ⇒ `"ruiz"` for multi-bus Kirchhoff models (`use_kirchhoff` and not `use_single_bus`), else `"row_max"` |
| `fast_sqrt_method` | string | `"ieee_halve"` | Approximate sqrt used by Ruiz scaling; see `FastSqrtMethod` enum |
| `ruiz_max_iterations` | int | `5` | Ruiz iteration cap |
| `ruiz_tolerance` | float | `1e-3` | Ruiz convergence tolerance |
| `pin_logic_rows` | bool | `false` | Keep pure commitment-logic rows (u / v / w transition, exclusion, start-up tiers, start limits, converter charge / discharge exclusivity, plant unit counts with unit coefficients: ±1 rows on binary columns; not min up / down, whose window-length coefficient still needs balancing) out of row equilibration: their row factor stays 1 under `row_max`, `ruiz` and incremental `add_row`. Column scales still apply. Off by default: it left kappa unchanged on the benchmark cases and slowed some MIPs down considerably |
| `water_dual_target` | float | unset (off) | Target `\|y_LP\|` for reservoir energy-balance rows; see below |
| `water_dual_clamp` | float | `1e3` | Symmetric clamp `c in [1/k, k]` for the water-row factor (finite, >= 1) |
| `kvl_row_scale` | bool | off | EXPERIMENTAL: post-equilibration factor on node-angle KVL rows; see below |
| `kvl_row_clamp` | float | `100` | Clamp `c in [1/k, k]` of the KVL row factor (finite, >= 1) |
| `kvl_x_ref` | float | median(X/V²) | Reference `x_tau` of the KVL factor `c = x_ref / x_tau` (setting it also enables the factor) |
| `compute_stats` | bool | `false` | Compute and log coefficient min/max/ratio during `flatten()` |
| `label_meta_without_names` | bool | `false` | Keep each cell's label metadata even when LP names are off. Default drops it (diagnostics fall back to row / column indices); `true` restores the previous behaviour |
| `share_label_meta` | bool | `true` | Share the label metadata between a cell's LP and its flat-LP snapshot; `false` restores the previous per-LP copy |
| `drop_element_collections` | bool | `true` | SDDP / cascade under `low_memory_mode = off`: drop the disposable element wrappers after the build and rebuild them for output, as `compress` does; `false` keeps them resident (previous behaviour). Monolithic always keeps them |
| `lp_coeff_ratio_threshold` | float | `1e7` | When global max/min coefficient ratio exceeds this, print a per-scene/phase breakdown |
| `solver_name` | string | -- | Solver backend pin (`--solver` wins; beats `.gtopt.conf` `solver`, `$GTOPT_SOLVER` and plugin priority).  gtopt writes the solver it resolved here in `gtopt_state.json`, so replaying the snapshot uses the same backend |
| `validation` | `LpValidationOptions` | on | Incremental checks while the LP is assembled; one warning per offending entry, at most `max_warnings_per_kind` per kind. Fields: `enable` (`true`), `coeff_warn_max` (`1e10`), `coeff_warn_min` (`1e-10`, non-zero coefficients below it), `bound_warn_max` (`1e12`, finite bounds), `rhs_warn_max` (`1e12`), `obj_warn_max` (`1e10`), `max_warnings_per_kind` (`50`), `non_finite_fatal` (`true`: an LP holding a NaN anywhere, or `±Inf` in a coefficient / objective cost, is logged at ERROR and its solve is refused with an error naming the first offenders; `false` logs and solves anyway (the previous behaviour); `±Inf` bounds / RHS are the normal no-bound sentinel and never count). CLI: `--set lp_matrix_options.validation.non_finite_fatal=false` |

These fields are resolved for every LP build
(`PlanningOptionsLP::resolve_lp_matrix_options`): the `gtopt` binary,
each cascade level, SDDP aperture systems and a `PlanningLP` built
directly from C++ all use the same options.  The topology default of
`equilibration_method` follows the `model_options` of the LP being
built, so a cascade level that rebuilds its LP with
`use_single_bus = true` defaults to `"row_max"` and a multi-bus
Kirchhoff level to `"ruiz"`; an explicit `equilibration_method` applies
to every level.

> **LP naming**: There is **no** `names_level` field or `--lp-names-level`
> flag.  Pass `--lp-file <path>` or `--lp-debug` to have GTOpt enable all
> four naming fields on `LpMatrixOptions` so the generated `.lp` dump is
> human-readable.

## SanityOptions Fields

`validate_planning` runs data-quality checks on every case at load time.
They **never** reject a case (the bound-consistency check below, which can,
is a separate scan): each category emits ONE `Validation:
Sanity: ...` warning with the count and the top offenders; the full list
is logged at debug level (`--log-level debug`).  Only inline values are
inspected — file-backed schedules resolve at LP-build time (the converters'
post-conversion report, `gtopt_shared.sanity_report`, also reads the
files).

| Category | Flags |
|----------|-------|
| phantom reward | `FlowRight.uvalue > 0`, `FlowRight.fcost < 0` or `model_options.hydro_use_value` above `reward_fail_cost_ratio` × demand fail cost (global `demand_fail_cost`, else the cheapest per-demand `fcost`) — the LP sheds load to collect it (Maule Res. 105: reward 1100 > deficit 1000 gave −2.1 G\$ of phantom reward) |
| coupled phantom reward | a `FlowRight` with `uvalue > 0` that shares a user constraint (inline or loaded from PAMPL) with a right whose shortfall penalty (`fcost > 0`, or `uvalue < 0` on a target-0 deficit right) is below `reward_fail_cost_ratio` × the reward — the LP books shortfall to collect the reward (Maule Res. 105: reward 1100 vs `deficit_Melado` 1000) |
| profile range | `GeneratorProfile` / `DemandProfile` / `CapacityProfile` values outside `[0, 1]` (per-unit factors) |
| dead commitment | generators with `pmax` (or `capacity`, no `expcap`) `<= 0` over the whole horizon that still have a `Commitment` or `pmin > 0`; batteries with zero `pmax_charge` and `pmax_discharge` that keep `commitment` or a `pmin_*` |
| negative pmin | generators with `pmin < 0`: the LP clamps it to 0 (a generator cannot absorb power), so an intended export direction is lost; model export with a `Demand` whose `sink_price` is the export price.  The LP build also warns once per generator, file-backed `pmin` included |
| line X/R | `\|X\| / R > line_xr_max` |
| line x p.u. | `100·\|X\|/V² > line_x_pu_max` (100 MVA base; lines with `voltage` set) |
| line x outlier | `\|X\|/V²` more than `line_x_outlier_factor` times off the median of its kV class (bus voltage, else line voltage; both bus voltages set and different = `transformer` class) — mistyped kV, impedance read in the wrong unit |
| reserve level | a reservoir without `emin` (unset or 0) whose volume drives a `FlowRight` / `VolumeRight` `bound_rule` with a breakpoint above 0 (an agreement reserve level the LP may cross) |

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enable` | bool | `true` | Master switch |
| `reward_fail_cost_ratio` | float | `1.0` | Reward / demand-fail-cost ratio above which a reward is flagged |
| `profile_tolerance` | float | `1e-6` | Slack on `[0, 1]` |
| `line_x_outlier_factor` | float | `50` | Allowed ratio to the kV-class median of `\|X\|/V²` |
| `line_x_min_class_size` | int | `5` | Minimum lines in a kV class for the outlier test |
| `line_x_pu_max` | float | `5.0` | Reactance ceiling [p.u., 100 MVA base] |
| `line_xr_max` | float | `100` | X/R ceiling |
| `max_offenders` | int | `5` | Offenders named per summary line |
| `seepage_check` | string | `"warn"` | Reservoir seepage-line check: `off`, `warn` or `strict` (see [input-data](input-data.md#312-reservoir-seepage-formerly-filtration)).  Independent of `enable`: an empty volume band is an input error under `warn` too |
| `seepage_tolerance` | float | `1e-3` | Slack of the seepage-line check: volume comparisons [hm³] and continuity at the break-points [m³/s] |
| `bound_check` | string | `"strict"` | Load-time bound-consistency check: `off`, `warn` or `strict` (see [Bound-consistency check](#bound-consistency-check)).  Independent of `enable` |
| `bound_check_max_lines` | int | `20` | Bound-check offenders listed one per line before the rest is summarised as a count |
| `pampl_limits` | object | all on | Limits and checks of the PAMPL / user-constraint expression parsers (file size, statements, tokens, nesting, identifier / string length, expansion, value magnitude, reserved names, trivial constraints, UTF-8); `enable = false` keeps only the crash / NaN guards.  Field list: [User constraints, Limits and validation](user-constraints.md#limits-and-validation) |

```json
{ "options": { "sanity_options": { "line_xr_max": 200, "max_offenders": 10 } } }
```

### Bound-consistency check

`sanity_options.bound_check` scans the **effective**
per-(stage, block) bounds of every element once, after the planning is
loaded and `input_directory` is resolved and before any LP is built.
Scalar, inline and **file-backed** schedules are resolved alike (one read
per input table; an absent cell of a listed uid is 0, as in the LP
reader).  `--lp-only` runs it too, so a case can be checked without
solving.

Inversions — the LP would be infeasible by construction:

| Element | Check |
|---------|-------|
| Generator | `Generator.pmin > min(Generator.capacity, Generator.pmax)` — the unconditional column lower bound (hard pmin; a soft pmin with `pmin_fcost > 0` is skipped; `capacity` only when not expandable) |
| Commitment | the conditional floor `Commitment.pmin` (`gen ≥ pmin·u`) above the effective Generator pmax `min(Generator.capacity, Generator.pmax)` on a block where the unit is forced on (`must_run`, or `fixed_status` = 1); `Generator.pmin > 0` on a committed generator in a block where `fixed_status` pins the unit off (`gen ≥ Generator.pmin` and `gen ≤ Pmax·u` force `u = 1`); `Commitment.initial_power < 0`; `Commitment.initial_power` above the first-block effective pmax by more than `Commitment.ramp_down × duration` on a forced-on unit |
| Demand | `Demand.lmin > min(Demand.capacity, Demand.lmax)` on blocks with `lmax > 0` |
| Line | `-tmax_ba > tmax_ab` (flow in `[-tmax_ba, tmax_ab]`); `min_flow > max_flow`; `min_rating > max_rating` (normal, overload and outage ratings); blocks with `in_service = 0` skipped |
| Reservoir / Battery | `emin > min(capacity, emax)`; hard `efin` above the last-block `emax`; Reservoir `fmin > fmax`; Battery `pmin_charge > pmax_charge`, `pmin_discharge > pmax_discharge` |
| Waterway | `Waterway.fmin > min(Waterway.capacity, Waterway.fmax)` (hard fmin) |
| ReserveProvision | `urmin > urmax`, `drmin > drmax` |

Under `strict` (default) each inversion is an input error — element
type, name, uid, the first offending stage / block, both values and
their source (`scalar`, `inline`, `file <Class>/<field>`); every message
names the exact field (`Generator.pmin`, `Commitment.pmin`,
`Generator.capacity`, ...),
plus the number of offending blocks and the largest gap — capped at
`bound_check_max_lines` lines plus a count; gtopt exits with code 2
before the LP build.  `warn` logs the same lines as warnings; `off`
skips the scan.

Feasible but suspicious data are warnings in both modes (one summary per
category): `Generator.pmax` above `Generator.capacity` (the LP takes the
minimum), `Generator.pmin > 0` on a committed thermal generator
("Generator.pmin
forces the unit on (hidden must-run); use Commitment.pmin for a
conditional minimum"; hydro generators — the generator of a Turbine —
are exempt, PLP uses `Generator.pmin` for a minimum downstream flow), a
`Commitment.pmin` above the effective Generator
pmax on a block where the unit may stay off (it can never start there),
a forced-on unit with effective pmax = 0, `Commitment.initial_power`
above the first-block pmax, a block-1 floor out of `ramp_up` reach of
`initial_power` on a hot start, `eini` outside `[emin, emax]` (the start
volume can spill or discharge in block 1), `efin` above `emax`
with a soft `efin_cost`.

Bounds are per (stage, block); tables with a `scenario` column, missing
tables and uids absent from their table are skipped (the LP build
reports them as before).  Output on the synthetic case
`integration_test/cases/bound_check_4b`:

```text
gtopt: [error] Validation: Bound check: Generator 'g_thermal_1' (uid 3): Generator.pmin > Generator.pmax — Generator.pmin 30 [file Generator/pmin] > Generator.pmax 0 [file Generator/pmax] at stage 1 block 3 (2 block(s) in total, largest gap 30)
gtopt: [error] Validation: Bound check: Commitment 'uc_g_thermal_2' (uid 2): Commitment.pmin > effective Generator pmax (forced on) — Commitment.pmin 26 [scalar] > effective Generator pmax 25 of 'g_thermal_2' (Generator.capacity [scalar]) at stage 1 block 1 while forced on (must_run) (4 block(s) in total, largest gap 1)
gtopt: [error] Validation: Bound check: 2 element bound inversion(s) make the LP infeasible by construction; fix the data, or set sanity_options.bound_check = warn (or off) to build the LP anyway
gtopt: [critical] Invalid planning: bound check failed with 2 bound inversion(s) (sanity_options.bound_check = strict)
```

## ResourceLimits Fields

`options.resource_limits` rejects an oversized case with a clear error
instead of letting it exhaust memory or disk.  It is meant for services
that run user-submitted cases.  **Every limit is unset by default
(unlimited)**, and a value `<= 0` also means unlimited, so no legitimate
run is cut short unless the operator asks for it.  There is no time
limit.

| Field | Type | Default | Checked |
|-------|------|---------|---------|
| `max_scenarios` | int | unset | `scenario_array` size, by case validation (error) |
| `max_stages` | int | unset | `stage_array` size, by case validation (error) |
| `max_blocks` | int | unset | `block_array` size, by case validation (error) |
| `max_lp_rows` | int | unset | Rows of each (scene, phase) LP, right after it is assembled (the build fails) |
| `max_lp_cols` | int | unset | Columns of each (scene, phase) LP |
| `max_lp_nonzeros` | int | unset | Matrix non-zeros of each (scene, phase) LP |
| `max_input_file_size` | float [bytes] | unset | Every Parquet / CSV input data file (each `.parquet[.gz\|.zst]` / `.csv[.gz\|.zst]` candidate) before it is read. Given on the command line it also covers the planning JSON files, which are read before the case options are known |

```json
{ "options": { "resource_limits": { "max_blocks": 100000, "max_lp_nonzeros": 50000000 } } }
```

```bash
gtopt case.json --set resource_limits.max_input_file_size=2e9 \
                --set resource_limits.max_lp_rows=20000000
```

Memory and CPU time are best bounded by the operating system, outside
gtopt: `prlimit --as=<bytes> gtopt ...` (address space), or a systemd
unit / cgroup with `MemoryMax=` and `CPUQuota=` for a service
(`systemd-run --scope -p MemoryMax=32G gtopt ...`).

## IntegrityOptions Fields

Opt-in records that tie a result to exactly what produced it.  All unset
by default: a run without them writes the same files as before.  See
[Security](security.md), [Cut auditing](cut-auditing.md) and
[LP fingerprint](lp-fingerprint.md); the run is checked with
`gtopt_check_fingerprint manifest | values-diff | reproduce`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `manifest` | bool | `false` | Write `gtopt_manifest.json` (SHA-256 of every input file, binary, solver plugins, resolved options, argv, `GTOPT_*` environment), an `audit` block in `solver_status.json`, `gtopt.manifest_id` in Parquet outputs and cut files, and `provenance` in `planning.json`.  CLI: `--manifest` |
| `fingerprint_level` | int | unset (1 with `lp_fingerprint`, else 0) | LP fingerprint depth: 1 structural, 2 + per-element value Merkle digests and class incidence, 3 + exact flat-LP hash.  Implies `lp_fingerprint` |
| `deterministic` | bool | `false` | One solver thread per LP, `fingerprint_level >= 3`, manifest on — for audit re-runs compared with `gtopt_check_fingerprint reproduce`.  CLI: `--deterministic` |
| `policy_file` | string | unset | Signed run policy (JSON, format `gtopt-policy`) the run must satisfy.  Its minisign signature is verified against the trusted key (compiled in, or a root-owned `/etc/gtopt/policy.pub`; never the case, `.gtopt.conf` or the environment) before anything is solved, and its rules (solvers, plugin / binary / input hashes, pinned options, integrity level, limits, expiry, test hooks) are enforced; any failure is fatal.  Turns the manifest on; the manifest's `policy` member records the policy hash, signer key id and result.  Relative paths are relative to the current directory.  CLI: `--policy`.  See [Security](security.md) |
| `policy_signature` | string | `<policy_file>.minisig` | Detached minisign signature of `policy_file` |
| `cut_verify` | string | `warn` | Audit of boundary-cut files (`<cuts>.manifest.json` + `.minisig`): `off`, `warn` (log payload / signature problems, load anyway) or `strict` (refuse unsigned, untrusted, tampered or manifest-less files).  See [Cut auditing](cut-auditing.md) |
| `cut_trust_dir` | string | `$GTOPT_CUT_TRUST_DIR`, else `/etc/gtopt/cut_keys.d` | Directory of trusted minisign public keys (`*.pub`) for cut signatures; group/world-writable key files are refused |
| `cut_text_output` | bool | `false` | SDDP also writes its saved cuts as audited text: `<cuts>.csv` + `<cuts>.csv.manifest.json` next to the Parquet cut file |
| `cut_parquet_manifest` | bool | follows `cut_text_output` | Embed the cut manifest in the SDDP Parquet cut file (key `gtopt.cut_manifest`); its logical payload hash equals the text twin's |
| `cascade_cut_seal` | bool | `true` | Seal the cascade level-to-level cut files: per-run ephemeral key, run-id guard (stale files of another run are refused), digest (`cascade_cut_seal_digest`), atomic 0600 writes.  `false` restores the unsealed hand-off |
| `cascade_cut_seal_digest` | string | `file` | Digest kind of the cascade cut seal: `file` = keyed BLAKE2b over the exact file bytes in a 0600 `<file>.seal` sidecar, checked before parsing (milliseconds); `rows` = SHA-256 over one canonical line per cut + HMAC in the Parquet metadata (the previous seal; survives a re-encoding, seconds on large cut sets).  A file of another or an unknown kind is refused.  See [Cut auditing](cut-auditing.md#cascade-hand-off-files) |
| `cut_page_checksum` | bool | `true` | Write the SDDP / cascade Parquet cut files with page CRC32s and verify them on load (a corrupted page is reported as a CRC mismatch) |
| `hot_start_cut_verify` | string | `warn` | Audit of hot-start cut files (`sddp_options.cuts_input_file`) that are certified text / Parquet or carry a manifest: `off`, `warn` or `strict` |
| `hot_start_cut_splice` | string | `auto` | Per-phase splice of hot-start cuts from their manifest (PV shift, units, states); `off` converts them as written |
| `hot_start_cut_phase_map` | string | unset | `src:dst,...`; phases not listed are dropped |
| `hot_start_cut_state_map` | string | unset | State renames `old:new,...` (empty new = drop) |
| `hot_start_cut_source_discount_rate` | number | manifest | Source annual discount rate of the hot-start cuts |
| `hot_start_cut_pv_offset_hours` | number | `0` | Hours from the source start to this case's start |
| `security_checks` | string | `auto` | Security-check profile: `full` (every integrity check, including the full-file SHA-256 of the solver plugins and libraries at every start), `light` (only the cheap checks) or `auto` (`full` for an installed gtopt, detected by the `share/gtopt/gtopt-installed` marker `cmake --install` writes; `light` in a build tree).  `--security-checks` and `$GTOPT_SECURITY_CHECKS` take precedence.  See [Security](security.md#security-check-profile---security-checks) |
| `input_verify` | string | `warn` | Case credential check: `off`, `warn` (log a missing, unsigned, untrusted, expired or mismatching `gtopt_case.cred.json`, continue) or `strict` (refuse; exit 2).  CLI: `--input-verify`.  See [Run integrity, section 7](design/integrity.md#7-case-credentials-and-run-certificates) |
| `case_trust_dir` | string | `$GTOPT_CASE_TRUST_DIR`, else `/etc/gtopt/case_keys.d` | Trusted minisign public keys (`*.pub`, optional `revoked.list`) for case credentials; separate from `cut_trust_dir` |
| `case_credential` | string | `gtopt_case.cred.json` next to each planning file | Explicit credential file for every planning file |
| `output_cert` | string | unset (on with `manifest` or `input_verify = strict`) | Run certificate `gtopt_output.cert.json` + `SHA256SUMS`: `on` / `off`; an explicit `off` always wins.  CLI: `--output-cert` |
| `output_sign_key` | string | `$GTOPT_OUTPUT_SIGN_KEY`, else unsigned | minisign secret key signing the run certificate; `fd:N` reads it from an inherited descriptor (`run_gtopt --sign-run`) |
| `decrypt_key_file` | string | `--decrypt-key-file`, else `$GTOPT_DECRYPT_KEY_FILE`, else unset | Operator X25519 secret key file (`gtopt-seal keygen`) that opens sealed inputs (`*.gtseal`) in memory; must be owned by the running user, mode 0600 / 0400, not a symlink.  The key itself is never given on the command line.  Opening a sealed input enters **confidential market mode**.  See [Encrypted inputs](security/encrypted-inputs.md) |
| `encrypt_outputs` | bool | `false` | Confidential mode only: seal every output file (solution tables, reserve-market files, planning snapshots) to the operator key + `seal_recipients` as `<file>.gtseal`; run metadata (`solution.csv`, `solver_status.json`, manifest, certificate, logs) stays plaintext.  An error without a sealed input.  CLI: `--encrypt-outputs` |
| `seal_recipients` | string array | `[]` | Extra recipients (public key files) of the sealed outputs and the confidential audit, e.g. a regulator; the operator key is always one (at most 15 extra) |
| `confidential_audit` | string | `sealed` | Confidential mode: the per-offer audit (prices, δ, non-awarded offers, offer reduced costs, priority duals) and the confidential part of the planning snapshots are `sealed` (written as `*.gtseal`) or `omit`ted |
| `bidder_keys_dir` | string | unset | Allow-list directory of signer public keys (minisign `*.pub`: one per bidder, one for the operator); every sealed input is verified against it before decryption.  CLI `--bidder-keys-dir`.  See [Encrypted inputs](security/encrypted-inputs.md) |
| `require_bidder_signature` | bool | `true` | Every sealed input needs a valid `<file>.gtseal.minisig` from the allow-list; a signature that is present is always verified |

```json
{ "options": { "integrity_options": { "manifest": true, "fingerprint_level": 2 } } }
```

## SddpOptions Fields

See [SDDP Method](methods/sddp.md) for full documentation with examples.

### Iteration Control

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `max_iterations` | int | `100` | Maximum forward/backward iterations |
| `min_iterations` | int | `1` | Minimum iterations before convergence is checked |
| `convergence_tol` | float | `0.01` | Relative gap tolerance; the stop criterion only when ΔUB stationarity is disabled (`stationary_tol = 0`) |

### Convergence Criteria

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `convergence_mode` | string | `"gap_stationary"` | Criterion mode: `"gap_only"`, `"gap_stationary"`, `"statistical"` (opt-in; needs `convergence_confidence > 0`) |
| `stationary_tol` | float | `0.005` | ΔUB stationarity tolerance (0 = disabled) |
| `stationary_window` | int | `4` | Look-back window (iterations) for the stationarity check |
| `stationary_gap_ceiling` | float | `0.02` | A stationary stop needs signed gap below this and `stationary_window` own iterations with cuts; `1.0` disables |
| `stationary_bound` | string | `"ub_best"` | Signal the stationary stop watches: `"ub_best"` stops when the best (minimum) UB seen so far has not improved by more than `stationary_tol` (relative) over the last `stationary_window` iterations — robust to a noisy UB, ignores the LB and the gap sign; `"ub"` is the pre-2026-12 `\|ΔUB\|` rule; `"lb"` (LB stalled), `"either"` (UB or LB stalled), `"both"`; `"off"` disables the stationary stop (`convergence_tol` decides). The gap ceiling / floor, the own window and `min_iterations` gate every mode. Per cascade level: `cascade_options.level_array.N.sddp_options.stationary_bound` |
| `stationary_gap_floor` | float | `-1e30` (off) | A stationary stop needs signed gap above this; e.g. `-0.05` refuses LB more than 5 % above UB (opt-in) and keeps iterating. LB above UB is expected when the loaded cuts come from a different system (foreign boundary / hot-start base cuts); a stationary stop with LB more than 5 % above UB logs an INFO note |
| `convergence_confidence` | float | `0.0` | Confidence level for the PLP-style statistical criterion (0 = disabled) |

### Cuts and Recovery

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `cut_directory` | string | `"cuts"` | Directory for Benders cut files |
| `cut_sharing_mode` | string | `"none"` | Cut sharing between scenes: `"none"`, `"multicut"` (one α per source scene) or `"markov"` (experimental; see `markov_states` / `markov_transition` and [SDDP Markov](formulation/sddp-markov.md)). The removed `"expected"`, `"broadcast_mean"`, `"accumulate"`, `"max"` names are rejected |
| `markov_states` | int array | -- | `markov` only: Markov state of each scene, in `[0, M)` |
| `markov_transition` | float array | -- | `markov` only: row-major M×M row-stochastic transition matrix |
| `forward_sampling_mode` | string | `"persistent"` | `"persistent"` (each scene follows its own path) or `"resampled"` (probability-weighted re-draw at each phase boundary, matching the `multicut` bound) |
| `integer_cuts_mode` | string | `"none"` | Cuts on cells with integer columns: `"none"` or `"strengthened"` (LP-relaxation cut with a Lagrangian intercept from one MIP; needs a MIP-capable solver) |
| `strengthened_mip_time_limit` | real (s) | `30` | Time limit of the auxiliary Lagrangian MIP of each strengthened cut.  An administrative limit on that one sub-solve, not on the forward or backward solves: on expiry the cell keeps the valid LP-relaxation cut and the iteration goes on.  Unset: 30 s, or the backward `solver_options.time_limit` when set; `0` (or negative): no limit |
| `cut_drain_mode` | string | `"iteration"` | Asynchronous runs: which in-flight cuts are kept after the stop signal: `"iteration"` (cuts of certified iterations; deterministic), `"count"`, `"all"` |
| `cut_coeff_eps` | float | `1e-8` | Drop cut coefficients below this absolute value (and their RHS term) |
| `scale_alpha` | float | `0` (auto) | Divisor of the future-cost column α (auto = the largest state-variable scale) |
| `alpha_min` | float | -- | Lower bound on α [$]; set `0` when every stage cost is non-negative. Not valid with negative-cost elements or `boundary_cuts_mean_shift` |
| `max_cuts_per_phase` | int | `0` | Maximum stored cuts per (scene, phase) (0 = unlimited) |
| `cut_prune_interval` | int | `10` | Iterations between cut pruning passes |
| `prune_dual_threshold` | float | `1e-8` | Dual threshold for inactive cut detection |
| `single_cut_storage` | bool | `false` | Use single-cut storage mode |
| `max_stored_cuts` | int | `0` | Maximum total stored cuts per scene (0 = unlimited) |
| `save_per_iteration` | bool | `true` | Save cuts after every iteration (not just at end) |
| `cut_recovery_mode` | string | `"none"` | Cut persistence: `"none"`, `"keep"`, `"append"`, `"replace"` |
| `recovery_mode` | string | `"full"` | Recovery from a previous run (with `cut_recovery_mode`): `"none"`, `"cuts"`, `"full"` |
| `cuts_input_file` | string | -- | CSV file for hot-start cuts |
| `boundary_cuts_file` | string | -- | Deprecated alias → `future_cost_array[].cuts_file` (sddp/cascade only) |
| `boundary_cuts_mode` | string | -- | Deprecated alias → `future_cost_array[].mode` (sddp/cascade only) |
| `boundary_cut_sharing_mode` | string | -- | Deprecated alias → `future_cost_array[].sharing` (sddp/cascade only) |
| `boundary_cuts_mean_shift` | bool | -- | Deprecated alias → `future_cost_array[].mean_shift` (sddp/cascade only) |
| `boundary_max_iterations` | int | -- | Deprecated alias → `future_cost_array[].iteration_limit` (sddp/cascade only) |
| `missing_cut_var_mode` | string | -- | Deprecated alias → `future_cost_array[].missing_cut_var_mode` (sddp/cascade only) |

The FCF boundary cuts are configured on the FutureCost element
(`system.future_cost_array`, see
[Input Data — Future Cost](input-data.md#326-future-cost)).

### Feasibility and Elastic Filter

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `elastic_penalty` | float | `1.0` | Penalty for elastic slack variables in feasibility |
| `elastic_mode` | string | `"farkas_recursive"` | Elastic filter mode: `"chinneck"` (alias `"iis"`), `"single_cut"` (alias `"cut"`), `"multi_cut"`, `"state_repair"` (alias `"plp"`), `"farkas_recursive"` (see `docs/methods/sddp.md` §5.4) |
| `fact_eps` | float | `1e-8` | PLP FactEPS tolerance for `state_repair` / `farkas_recursive` |
| `fact_max_cycles` | int | `500` | PLP FactMXC per-(scene, phase) solve-cycle cap for `state_repair` / `farkas_recursive` |
| `fcut_log` | bool | `false` | Write the PLP-style feasibility-cut debug log `gtopt_fcut.log` (`plpfact.log` analogue) to `log_directory`; CLI shorthand `--fcut-log` (see `docs/methods/sddp.md` §5.4) |
| `multi_cut_threshold` | int | `100` | Persistent cumulative infeasibility count at a (scene, phase) before switching to multi_cut (0 = always; <0 = disabled) |
| `feasibility_cut_links` | string | `"all"` | State links in the aggregated forward-pass feasibility cut (`single_cut`, and the aggregated fallback of `multi_cut` / `chinneck`): `"all"` keeps every link with a nonzero fixing-row dual (the classical L-shaped cut, valid with coupled reservoirs); `"plp"` (PLP parity) also drops links whose slack barely moved, valid only with a single reservoir (see `docs/methods/sddp.md` §5.4) |
| `terminal_failure_threshold` | int | `2` | Consecutive iterations in which the elastic filter produced no feasibility cut for a scene before that scene's forward pass is skipped until new cuts arrive (0 = off) |
| `forward_fail_stop` | bool | `false` | `true`: an infeasible phase installs its feasibility cut and ends the scene's forward pass for this iteration; `false`: PLP-style backtracking (re-solve the previous phase under the new cut) |
| `forward_infeas_rollback` | bool | `true` | Delete the cuts of a scene declared infeasible in the forward pass; the run aborts if every failed scene stalls without new cuts |
| `forward_max_fallbacks` | int | `solver_options.max_fallbacks` | Algorithm-fallback attempts for forward-pass solves |
| `backward_max_fallbacks` | int | `0` | Algorithm-fallback attempts for backward-pass and aperture solves (0 = fail at once) |
| `backward_resolve_target` | bool | `true` | Re-solve phase t at the trial state before building the cut for phase t−1, so cuts added earlier in the same backward pass are reflected |
| `max_async_spread` | int | `0` | Asynchronous scenes (with `cut_sharing_mode = none`): maximum iteration spread between the fastest and slowest scene; `0` = synchronous |

### Apertures (Backward-Pass Sampling)

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `apertures` | array of UIDs | -- | Aperture UIDs (absent = from Phase, `[]` = pure Benders) |
| `aperture_directory` | string | -- | Alternate data directory for aperture scenarios |
| `num_apertures` | int | -- | First-N selector on each phase's `Phase.apertures` (unset = all, `0` = pure Benders). With the wettest-first order written by `plp2gtopt`, picks the N wettest |
| `aperture_selection_mode` | string | `"head"` | How `num_apertures` picks: `"head"` (first N), `"stride"` (alias `interleave` / `spread`: evenly spaced), `"tail"` (alias `last`: last N) |
| `aperture_system_file` | string | -- | Planning JSON whose `system` replaces the forward system in the backward aperture solves (a cheaper model with the same state elements). Overridden by `CascadeLevel` / `Phase.aperture_system_file` |
| `aperture_solve_mode` | string | `"warm"` | Per-aperture solve and cut recovery: `"cold"`, `"warm"` (re-optimise the chunk-resident basis), `"reduced_cost"` (barrier without crossover), `"dual_shared"` (one representative solve, the other cuts synthesised), `"screened"` (`dual_shared` plus exact re-solves of the loosest cuts). See [SDDP §4.4](methods/sddp.md) |
| `aperture_screen_count` | int | `2` | `screened` only: synthesised cuts re-solved exactly |
| `aperture_seed_basis` | bool | `false` | Seed each iteration's first aperture from the previous iteration's basis (vertex modes only) |
| `aperture_infeasibility` | string | `"feasibility_cut"` | Proven-infeasible backward aperture: `"feasibility_cut"` (alias `"fcut"`): elastic feasibility cut built at phase s and installed on phase s-1 at the iteration boundary (active from the next forward pass); the cell installs no optimality cut that iteration; when the cut cannot be built the aperture falls back to drop with a WARNING.  `"drop"`: drop and renormalise the expected cut (the 1.2.0 behaviour). See [SDDP §4.4](methods/sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility) |
| `aperture_fcut_after_drops` | int | `2` | With `feasibility_cut`: an aperture is dropped on its first N proven infeasibilities in a (scene, phase) and gets feasibility cuts from the (N+1)-th on (default: cut at the 3rd infeasibility; INFO when it switches); `0` = cut from the first infeasibility. Counters restart per solve / cascade level |
| `aperture_fcut_sharing` | bool | `false` | With `feasibility_cut`: install each aperture feasibility cut on every scene (synchronous path only; valid when scenes differ only in data the apertures overwrite) |
| `aperture_use_manual_clone` | bool | `true` | Build aperture clones from the flat-LP snapshot (`load_flat`) instead of the backend's native clone, so clones are built in parallel; falls back to the native clone when no snapshot is held |
| `aperture_drop_fcuts` | bool | -- | Deprecated and ignored (a warning is logged) |
| `aperture_timeout` | float | `30.0` | Per-aperture LP solve timeout in seconds (0 = no limit) |
| `save_aperture_lp` | bool | `false` | Save LP files for infeasible apertures to log directory |
| `aperture_chunk_mode` | string | `"per_scene"` | Backward aperture grouping into pool tasks: `"per_scene"` (all apertures of a (scene, phase) in series on one LP clone, warm-start reuse; parallelism capped at the scene count), `"per_aperture"` (one task per aperture, fresh clone, cold solve), `"chunked"` (`aperture_chunk_size` = K per task). CLI: `--aperture-chunk-mode` (see `docs/methods/sddp.md`, "Aperture task grouping") |
| `aperture_chunk_size` | int | -- | K apertures per task for `aperture_chunk_mode = "chunked"` (unset = auto formula). Deprecated as a mode selector when no mode is set: `-1` → `per_scene`, `1` → `per_aperture`, `K > 1` → `chunked` (warning logged); `0` → default `per_scene`. CLI: `--aperture-chunk-size` |
| `aperture_cut_resolve` | bool | `false` | Re-solve the source phase LP after installing each aperture-built cut (an optimality check only; nothing reads that solution). Off by default since 1.2.0 |

**Infeasible apertures.**  By default a proven-infeasible aperture
yields a feasibility cut on the previous phase (see below).  With
`aperture_infeasibility = "drop"`, for a timed-out aperture, and for an
infeasible aperture whose cut cannot be built (WARNING, counted as an
fcut fallback in the end-of-run aperture summary) the aperture is
dropped and the expected cut renormalised over the remaining ones.  With
a hard terminal target (`efin` without `efin_cost`) the model lacks
relatively complete recourse and the same aperture is dropped every
iteration: the LB is then over a rescaled distribution.  gtopt warns once
per (scene, phase, aperture) after 3 consecutive drops, reports
`apertures_dropped` per iteration, and never reports `converged` for an
iteration that dropped apertures.  For aperture runs prefer a soft `efin`
(`efin_cost`) — but a meaningful penalty may not be available, and with a
soft target the solution may never reach `efin` (it just pays the
penalty, so the target is silently unmet).  The default
`aperture_infeasibility = "feasibility_cut"` keeps a hard target: once
an aperture has been dropped `aperture_fcut_after_drops` times (default
2, so from its 3rd infeasibility) the backward pass emits feasibility
cuts for it that steer the policy
to states from which every aperture is feasible.  Details:
[SDDP §4.4, *Infeasible apertures*](methods/sddp.md#infeasible-apertures-drop-and-rescale).

### LP Updates and State Variables

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `update_lp_skip` | int | `0` | Iterations to skip between LP coefficient updates (0 = every iteration) |
| `state_variable_lookup_mode` | string | `"warm_start"` | Volume lookup for LP updates: `"warm_start"` or `"cross_phase"` |
| `low_memory_mode` | string | `"compress"` (SDDP/cascade) / `"off"` (monolithic) | One of `off` (aliases `normal`, `uncompress`) or `compress` (`snapshot` and `rebuild` are back-compat aliases for `compress`; see SDDP docs §7.6). CLI: `--memory-saving` |
| `memory_codec` | string | `"auto"` | Compression codec for `compress` mode: `auto` (= zstd level 1), `zstd`, `lz4`, `snappy`, `gzip`, `uncompressed` (alias `none`) |
| `memory_checksum` | bool | `true` | Integrity checksum of the in-memory LP snapshots: each compressed snapshot stores the XXH3-64 of its original bytes (before the cross-scene XOR delta and the codec), and every restore re-hashes the reconstructed bytes and stops the run on a mismatch (RAM bit flip, dedup bug) instead of solving a different LP. `false` keeps the legacy unchecked buffers. CLI: `--memory-checksum on\|off` |
| `release_backends` | bool | `true` | Under `low_memory_mode = off`, release each solver backend after its solve and rebuild it from an uncompressed flat-LP snapshot on the next visit, warm-starting from the saved basis (same as `compress` with `memory_codec = uncompressed`). `false` keeps every LP live (the behaviour before this became the default) |
| `release_after_alpha` | bool | `true` | Release each low-memory backend right after α registration; `false` keeps them live until the post-initialisation sweep (previous behaviour) |
| `free_solver_scratch` | bool | `true` | Under `off`, free the CPLEX / Gurobi / MindOpt copy-out getter buffers after each forward solve and each iteration; `false` keeps them (previous behaviour) |
| `basis_cross_mode` | string | `"full_cross"` | Simplex-basis reuse between the forward and backward solves of a (scene, phase): `off`, `warm`, `forward_to_backward`, `backward_to_forward`, `full_cross`. Correctness-neutral |
| `lp_debug_passes` | string | `"forward,aperture"` | With `lp_debug = true`: SDDP passes whose LPs are dumped (`forward`, `backward`, `aperture`, `all`) |

### Work Pool Swap Gate

These two fields live in `sddp_options` but apply to **every** work pool
of the run (LP build, SDDP forward/backward, monolithic, output writing).
The other pool limits are command-line only: `--cpu-factor` (thread
over-commit, default 4), `--cpu-quota`, `--memory-limit` and
`--memory-quota` (see [Usage](usage.md#command-line-reference)).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `pool_max_process_swap_mb` | float | `2048` | Process swap usage (`VmSwap`, MB) at/above which the pool throttles task dispatch — but **only while `VmSwap` is still growing** (see next field). `0` = gate off. CLI: `--swap-limit` |
| `pool_swap_growth_mb` | float | `64` | `VmSwap` growth (MB per 5 s window) above which the process counts as actively swapping. `0` = any net growth counts. CLI: `--swap-growth` |

`VmSwap` counts pages that *are* on swap, not pages being moved.  Cold
pages the kernel evicted because of other load on the host stay there
with no swap I/O at all, so the gate looks at the growth of `VmSwap`
rather than its level: a process with a large but static `VmSwap` is
never throttled.  The pool logs one `swap gate ENGAGED` line (info) when
the gate closes and one `swap gate RELEASED` line, with the reason, when
it opens again (one quiet 5 s window).  Growth is a per-process signal,
so paging caused by other tenants of a shared host does not throttle
this run; the host-wide swap I/O rate is not used.

### Monitoring and Control

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `api_enabled` | bool | `true` | Write JSON status file each iteration (for monitoring tools) |
| `sentinel_file` | string | -- | File path; if it exists, solver stops gracefully after current iteration |
| `simulation_mode` | bool | `false` | Skip training (max_iterations=0), run forward-only policy evaluation |

### Per-Pass Solver Options

| Field | Type | Description |
|-------|------|-------------|
| `forward_solver_options` | `SolverOptions` | LP solver overrides for SDDP forward pass |
| `backward_solver_options` | `SolverOptions` | LP solver overrides for SDDP backward pass |

#### Forward-pass crossover

With a barrier (or solver-default) forward algorithm, the forward pass
runs crossover (`auto`) only where its vertex solution is consumed:

- **Benders cuts from the forward duals**: no aperture set resolves
  (`apertures: []`, or no `aperture_array` / per-phase apertures), so
  the backward pass builds the cut from the forward reduced costs;
- **forward basis capture**: `basis_cross_mode` is `warm`,
  `forward_to_backward` or `full_cross` (the default).

Otherwise (aperture cuts with `basis_cross_mode` `off` or
`backward_to_forward`) the forward pass is barrier with `crossover:
none`.  An explicit non-`auto` crossover (`primal` / `dual` / `none`)
in the global `solver_options` (the forward pass takes `crossover` from
it, see [Solver Options Precedence](#solver-options-precedence)) always
wins; simplex algorithms are left
untouched.  With `basis_cross_mode` `warm` / `full_cross` the forward
pass is seeded from a captured basis from iteration 2 on and solved by
warm dual simplex (a vertex anyway); an interior forward solve leaves
no basis to capture, so `crossover: none` there only affects cold
solves — pair it with `basis_cross_mode: off` to run the forward pass
by barrier throughout.  The final simulation pass always crosses over (output duals).
The rule applies per cascade level.

Cuts built from interior forward data — the aperture pass's fallback
cut, or Benders cuts under an explicit `crossover: none` — have their
intercept lowered by `1e-8 · max(1, |z|)` (the barrier relative gap), so
primal–dual gap noise cannot lift the lower bound above the upper bound.

## Solver Options Precedence

Each planning method can specify per-pass solver options that override the
global `solver_options`.  The merge chain (highest priority first):

| Method | Merge chain |
|--------|-------------|
| Monolithic | `monolithic_options.solver_options` -> `solver_options` |
| SDDP forward | `sddp_options.forward_solver_options` -> `solver_options` |
| SDDP backward | `sddp_options.backward_solver_options` -> `solver_options` |

Only the optional fields are layered per pass: tolerances
(`optimal_eps`, `feasible_eps`, `barrier_eps`), `mip_gap`, `mip_gap_abs`,
`time_limit`, `log_mode`, `scaling`, `memory_emphasis`, `mip_polish`,
`barrier_solver`, `mip_lp_algorithm`, `mip_heuristic_effort`,
`kappa_mode`, `cold_solve_without_basis`, `deterministic_parallel`,
`accept_optimal_infeas` and `param_file`.  A per-pass value wins when
set; otherwise the global value applies.  The plain fields
(`algorithm`, `threads`, `presolve`, `log_level`, `crossover`,
`max_fallbacks`, `advanced_basis`) always come from the global
`solver_options`; the SDDP passes take their fallback counts from
`sddp_options.forward_max_fallbacks` / `backward_max_fallbacks`.  The
same rule applies to the per-level `forward_solver_options` /
`backward_solver_options` of a cascade level.

### JSON Example

```json
{
  "options": {
    "solver_options": {
      "algorithm": "barrier",
      "threads": 4,
      "optimal_eps": 1e-8
    },
    "sddp_options": {
      "forward_solver_options": {
        "time_limit": 600
      },
      "backward_solver_options": {
        "optimal_eps": 1e-7
      }
    }
  }
}
```

In this example both passes run barrier with 4 threads (from the global
options); the forward pass adds a 600 s time limit and keeps the 1e-8
tolerance, the backward pass uses a 1e-7 tolerance and no time limit.

## Variable Scales Precedence

Variable scaling factors are resolved in this order (highest priority first):

1. Global options (`scale_theta` for bus voltage angles; it ENLARGES θ,
   θ_LP = scale_theta · θ, so its `Bus.theta` entry is `1 / scale_theta`)
2. `variable_scales` entries matching by `(class_name, variable, uid)`
3. `variable_scales` entries matching by `(class_name, variable, uid=-1)` (wildcard)
4. The automatic storage energy scales (`auto_scale`, `auto_scale_batteries`,
   `auto_scale_storage`): added only for elements without an entry of
   rank 2 or 3, so an explicit entry always wins
5. Default scale = 1.0

### JSON Example

```json
{
  "options": {
    "model_options": {
      "scale_theta": 1000
    },
    "variable_scales": [
      {"class_name": "Reservoir", "variable": "energy", "uid": -1, "scale": 1000.0},
      {"class_name": "Battery", "variable": "energy", "uid": 1, "scale": 10.0}
    ]
  }
}
```

## Merge Semantics

When multiple JSON files are passed to GTOpt, their `"options"` sections are
merged left to right.  For each field:

- **Optional scalars**: the last file that sets the field wins
  (unset fields in later files leave earlier values alone)
- **Sub-objects**: merged recursively (same rule per field)
- **Non-optional `solver_options` fields** (`algorithm`, `threads`,
  `presolve`, `log_level`, `crossover`, `max_fallbacks`): the first file
  wins
- **`variable_scales`**: appended (later files add entries, earlier entries
  take precedence for the same key)

### Precedence layers

The more explicit, the closer to the run, wins:

1. **Dedicated CLI flags** (`--solver highs`, `--output-format csv`)
2. **`--set`** (`--set use_single_bus=true`; the last `--set` of a key wins)
3. **JSON files** (last file that sets a field wins, see above)
4. **Config file** (`.gtopt.conf` `[gtopt]` section; only fills fields the
   layers above left unset)
5. **Built-in defaults** (`PlanningOptionsLP` compile-time defaults)

## MainOptions (CLI-only)

`MainOptions` is used only by the standalone binary and is not part of the
JSON interface.  It carries all CLI-parsed values plus the list of planning
files.

| Field | CLI flag | Description |
|-------|----------|-------------|
| `planning_files` | positional / `-s` | System JSON file paths |
| `solver` | `--solver` | LP solver backend |
| *(start-up only)* | `--plugin-check` | What a failed solver-plugin integrity check does (`error` / `warning`) |
| `policy_file` | `--policy FILE` | Signed run policy to verify and enforce (`integrity_options.policy_file`) |
| `decrypt_key_file` | `--decrypt-key-file FILE` | Operator key file that opens sealed inputs (`integrity_options.decrypt_key_file`) |
| `encrypt_outputs` | `--encrypt-outputs` | Seal every output in confidential mode (`integrity_options.encrypt_outputs`) |
| `bidder_keys_dir` | `--bidder-keys-dir DIR` | Allow-list of signer public keys of sealed inputs (`integrity_options.bidder_keys_dir`) |
| *(start-up only)* | `--config FILE` | Option-defaults file (instead of `$GTOPT_CONFIG` / `~/.gtopt.conf`) |
| *(any option)* | `--set key=value` | Set any planning option (see below) |

The full flag list is in the [Usage Guide](usage.md#command-line-reference).
There are no `--method`, `--demand-fail-cost` or `--scale-objective`
flags: use `--set method=sddp`, `--set model_options.demand_fail_cost=500`
or `--set model_options.scale_objective=1000`.

> **`--set` key=value**: all other options are now set via `--set`.
> Examples: `--set use_single_bus=true`, `--set output_directory=results/`,
> `--set solver_options.algorithm=barrier`,
> `--set sddp_options.max_iterations=300`.
>
> **Deprecated aliases** (still work, emit a warning): `-b`, `-k`,
> `-D`, `-F`, `-d`, `-f`, `-C` / `--output-compression`, `-a` /
> `--algorithm`, `-t` / `--threads`, `--sddp-cpu-factor`,
> `--sddp-max-iterations`, `--sddp-min-iterations`,
> `--sddp-convergence-tol`, `--sddp-elastic-penalty`,
> `--sddp-elastic-mode`, `--lp-debug`, `--lp-error`, `--log-directory`,
> `--cut-directory`, `--lp-compression`, `--lp-coeff-ratio`.

## Full JSON Example

```json
{
  "options": {
    "input_directory": "system_data",
    "input_format": "parquet",
    "output_directory": "output",
    "output_format": "parquet",
    "output_compression": "zstd",
    "method": "sddp",
    "lp_debug": false,
    "model_options": {
      "demand_fail_cost": 1000,
      "use_kirchhoff": true,
      "use_single_bus": false,
      "use_line_losses": true,
      "scale_objective": 1000
    },
    "solver_options": {
      "algorithm": "barrier",
      "threads": 4,
      "optimal_eps": 1e-8,
      "feasible_eps": 1e-8
    },
    "sddp_options": {
      "max_iterations": 200,
      "convergence_tol": 1e-4,
      "forward_solver_options": {
        "time_limit": 600
      }
    },
    "lp_matrix_options": {
      "equilibration_method": "ruiz",
      "compute_stats": true
    },
    "variable_scales": [
      {"class_name": "Reservoir", "variable": "energy", "uid": -1, "scale": 1000.0}
    ]
  },
  "simulation": {
    "annual_discount_rate": 0.1
  },
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "valuation": "end_of_horizon"
      }
    ]
  }
}
```

## See Also

- [Usage Guide](usage.md) -- CLI reference and examples
- [Planning Guide](planning-guide.md) -- Step-by-step planning guide
- [SDDP Method](methods/sddp.md) -- SDDP solver configuration
- [Cascade Method](methods/cascade.md) -- Cascade solver configuration
- [Monolithic Method](methods/monolithic.md) -- Monolithic solver configuration

### Water-row dual conditioning (`water_dual_target`) — EXPERIMENTAL

**Experimental, off by default.**  Measured on a 5-year hydrothermal case
(3 SDDP iterations): exact (same LB at iteration 1, unit tests over
none/row_max/ruiz) but no gain in kappa or solver effort with one factor
per reservoir, and a clamp of 1e3 raises the coefficient ratio from ~5e5
to ~5e8.  Keep `k` small.

Reservoir energy-balance rows carry the water value, typically 1e3-1e5
`$/hm3` once boundary / Benders cuts are present, i.e. LP duals 2-3 decades
above the `[1, 100]` band solvers handle best.  Row-max / Ruiz scale rows
by their *coefficients*, not by dual size, and undo any pre-scaling, so the
correction is applied **after equilibration**: the row is multiplied by `c`
(coefficients and bounds) and its stored row scale divided by `c`.

- LP dual becomes `y_LP / c`; the physical dual
  `y_LP * scale_objective / row_scale`, SDDP cut coefficients, outputs and
  saved cuts are unchanged (exactness tests in
  `test_sddp_cut_exactness.cpp`).
- `c = clamp(expected|y_LP| / water_dual_target, 1/k, k)` with
  `expected|y_LP| = water_value_hint * prob*disc * row_scale / scale_objective`.
- Per reservoir: `water_value_hint` (`$/hm3`, default = the state-violation
  cost) and `dual_scale` (explicit `c`, overrides the auto rule).
- Trade-off: the row's coefficients now have max `c` instead of 1 after
  equilibration (spread vs. the junction rows grows by `c`); keep `k`
  small (default 1e3 is an upper bound, 1e1-1e2 is safer).

### KVL row dual conditioning (`kvl_row_scale`) — EXPERIMENTAL

Node-angle KVL rows (`Line.theta`) have duals `dLMP / x_tau`
(1e5-1e7 on congested 220/500 kV corridors).  With `kvl_row_scale` each row
is multiplied after equilibration by `c = clamp(x_ref / x_tau, 1/k, k)`
(same exact mechanism as `water_dual_target`: stored row scale divided by
`c`, physical duals / cuts / outputs unchanged).  Because `y * x_tau` is
invariant per flow column, shrinking the dual by `1/x_tau` inflates the
row's coefficients by the same factor, so only a mild `x_ref` is useful.
**Measured on the same case, the first-order lever is not this option but
`scale_theta`: leave it UNSET (auto = 1 / (3 median(X/V²))).**  A case that
pins `scale_theta: 1` (older plp2gtopt conversions) runs with ~10x higher
kappa.

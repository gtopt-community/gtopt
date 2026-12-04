# GTOpt Input Data Structure Documentation

This document describes the input data structure required to define and run
optimization cases with **gtopt** (Generation and Transmission Optimization
Planning Tool).

> For a step-by-step tutorial with worked examples and time-series workflow,
> see **[Planning Guide](planning-guide.md)**.
> For auto-generated field tables from source code run:
> `python3 scripts/gtopt_field_extractor.py --format html --output field_reference.html`

---

## Overview

A GTOpt case is defined by one or more **JSON configuration files** that
contain three top-level sections:

| Section        | Description |
|----------------|-------------|
| `options`      | Global solver and I/O settings (includes `solver_options` and `variable_scales`) |
| `simulation`   | Time structure: blocks, stages, scenarios, phases, scenes, apertures |
| `system`       | Physical system: buses, generators, demands, lines, etc. |

The JSON file may reference **external data files** (CSV or Parquet) for
time-series or profile data.  These files are stored in a subdirectory
specified by `options.input_directory`.

### Directory Layout

```text
case_name/
├── case_name.json            # Main configuration file
└── <input_directory>/        # External data files
    ├── Demand/
    │   └── lmax.parquet      # Demand load profile
    ├── Generator/
    │   └── pmax.parquet      # Generator capacity profile
    └── ...
```

---

## 1. Options

Global settings that control solver behavior and I/O formats.  All fields are
optional -- when absent, the solver applies built-in defaults (shown below).
The values of the `model_options`, `sddp_options` and `cascade_options`
defaults come from the installed defaults file
`<prefix>/share/gtopt/gtopt-defaults.conf` (`gtopt --show-defaults` lists
them); see
[Built-in Defaults File](planning-options.md#built-in-defaults-file).

This section lists the commonly used options.  The complete reference of
every option class (`solver_options`, `sddp_options`, `cascade_options`,
`monolithic_options`, `lp_matrix_options`, `sanity_options`,
`integrity_options`, `resource_limits`, `gas_options`, `write_out`,
`lp_error`, ...) is [Planning Options](planning-options.md).

### Input settings

| Field              | Type   | Default      | Description |
|--------------------|--------|--------------|-------------|
| `input_directory`  | string | `"input"`    | Root directory for external data files (resolved relative to JSON file) |
| `input_format`     | string | `"parquet"`  | Preferred input format: `"parquet"` or `"csv"` |

### Model parameters (`options.model_options`)

These keys live in the `model_options` sub-object; the former flat copies
at the top level of `options` are rejected (see
[Planning Options](planning-options.md#model-parameters-moved-to-model_options)).
The table lists the commonly used ones; the full list is in
[Planning Options → ModelOptions](planning-options.md#modeloptions-fields).

| Field                  | Type    | Default   | Units         | Description |
|------------------------|---------|-----------|---------------|-------------|
| `demand_fail_cost`     | number  | `1000`    | $/MWh         | Penalty cost for unserved demand (value of lost load); see [Unserved-demand cost and hard demand](#unserved-demand-cost-and-hard-demand) |
| `battery_annual_standing_loss`  | number  | `0.48`    | p.u./year     | Self-discharge for batteries without `annual_standing_loss` (4 %/month; `0` = legacy lossless). See [Battery self-discharge default](#battery-self-discharge-default) |
| `battery_power_envelope` | boolean | `true`  | --            | Per-block valid inequality `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` on every battery; `false` restores the pre-envelope LP |
| `battery_energy_envelope` | boolean | `false` | --          | Per-block SoC facets `a·e_{k−1} + η_in·Δ·p_charge ≤ emax`, `a·e_{k−1} − Δ·p_discharge/η_out ≥ emin` (single-period convex hull; cuts simultaneous charge + discharge that one direction alone could not hold) |
| `battery_simultaneity_check` | boolean | `true` | --           | Post-solve warning + `Battery/simultaneous_sol` / `simultaneous_loss_sol` for blocks where a battery charges and discharges at once (report-only) |
| `battery_simultaneity_tol` | number | `1e-4` | MW             | Tolerance of `battery_simultaneity_check` on `min(p_charge, p_discharge)` |
| `battery_flow_mode` | string | `split` | --             | `split` (charge + discharge columns) or `single` (one signed flow, two SoC rows; exact at non-negative prices); per-battery `flow_mode` overrides |
| `battery_spill_check` | string | `warn` | --             | Post-solve spill check of `single` batteries: `warn`, `error` (fail the run) or `off`; writes `Battery/spill_sol` |
| `battery_spill_tol` | number | `1e-6` | p.u.           | Spill tolerance relative to the block energy capacity |
| `reserve_shortage_cost` | number | *(none)*  | $/MWh         | Penalty cost for unserved spinning reserve (formerly `reserve_fail_cost`) |
| `hydro_spill_cost`     | number  | *(none)*  | $/m³          | Default penalty cost for unmet hydro (irrigation) rights (formerly `hydro_fail_cost`). Per-element `fail_cost` overrides this |
| `hydro_use_value`      | number  | *(none)*  | $/m³          | Default value (benefit) of exercising hydro rights. Per-element `use_value` overrides this |
| `state_violation_cost` | number  | *(none)*  | $/MWh         | Penalty cost for SDDP state-variable violations (formerly `state_fail_cost`). Fallback when a reservoir/storage element lacks its own `scost`; converted via element's `mean_production_factor` |
| `use_line_losses`      | boolean | `true`    | --            | **Deprecated** — use `line_losses_mode` instead. Enable resistive line-loss modeling |
| `line_losses_mode`     | string  | `"adaptive"` | --         | Line-loss model: `"none"`, `"linear"`, `"piecewise"`, `"bidirectional"`, `"adaptive"`, `"dynamic"` |
| `loss_segments`        | integer | `4`       | --            | Number of piecewise-linear segments for quadratic line losses (1 = one secant at the rating, the former default; see [line-loss accuracy](methods/line-loss-accuracy.md)) Unit depends on the mode: under `tangent_signed_flow` K counts pieces in total over the signed range, K = 8 (4 per direction); under `piecewise` / `bidirectional` / `adaptive` it counts segments **per direction**. |
| `loss_cost_eps`        | number  | `0.1`     | $/MWh         | Cost on the line-loss columns: breaks bidirectional-flow degeneracy and blocks loss arbitrage under negative LMPs. Per-line `Line.loss_cost_eps` overrides; `0` disables. Inert for `none`/`linear`/`piecewise_direct` |
| `loss_flow_abs_cost`   | number  | `0.001`   | $/MWh         | Pin on the `tangent_signed_flow` abs-flow proxy columns (Σv ≥ \|f\|): forces Σv = \|f\| at the optimum. Shifts LMP differences by at most ≈ its value per lossy line. Only when `loss_cost_eps > 0`. Per-line `Line.loss_flow_abs_cost` overrides; `0` disables; `1e-6` = legacy internal pin |
| `loss_overflow_cost`   | number  | `demand_fail_cost` | $/MWh         | Price on the loss carried by the overflow tier past a decoupled `Line.loss_envelope` (flow between the envelope and `tmax`): closes the overflow energy sink under negative bus prices; genuine overloads pay it on their loss above `R·env²/V²`. Per-line `Line.loss_overflow_cost` overrides; `0` disables. Unset default: the case's `demand_fail_cost` (global `model_options` value; per-demand `fcost` is not consulted), itself 1000 when unset; 1000 with a warning when it is an explicit 0. |
| `prev_stage_link` | string | `stage` | —        | `<attr>_prev` at the first block of a stage whose previous stage is in the same phase: `stage` = that stage's last block, `none` = 0 (legacy), `period` = on a periodic stage the stage's own last block (the typical period wraps), else as `stage` |
| `overload_slack_bound` | string | `thermal` | — | Default `Line.overload_slack_bound`: `thermal` = `min(hard − normal, max_overload_ratio × normal)`, `ratio`, `unbounded` |
| `max_overload_ratio` | number | 1.5 | — | Default `Line.max_overload_ratio` (slack ≤ ratio × normal). A guard rail above reported DLR gains (+10–25 % typical, ~40 % at windy sites, 50–72 % outliers; see the formulation refs [39]–[44]) |
| `periodic_storage` | boolean | `false` | — | Storages on periodic stages (`Stage.periodic`): `true` = a `daily_cycle` storage starts every periodic stage free and closes on itself (no chain, `eini` / `efin` not applied); a state storage runs ONE real cycle and moves by `n · Δ_cycle` across the stage (`n = duration / period_hours`; rows `cycle_scale` / `cycle_shift`). `false` = legacy rules. See formulation §5.7 |
| `auto_relax_unchargeable_close` | boolean | `false` | — | `true`: a battery stage that cannot meet `efin == eini` for lack of charging (no charge capability, `min(pmax_charge, co-located source pmax)`, on the whole stage, or a full start without charge in the trailing blocks) with `eini > 0` closes with `efin <= eini` (`Battery.cycle_close = le`) where the battery gives no explicit `cycle_close` and its start level is pinned by `eini`; each relaxed (battery, stage) is logged. `false` keeps the `efin == eini` close |
| `candidate_line_kvl_disjunctive` | boolean | `false` | — | Disjunctive (big-M) KVL for candidate lines (no installed capacity + expansion): an unbuilt candidate no longer ties its end angles. See [Candidate lines](#candidate-lines-new-corridors) |
| `candidate_line_kvl_indicator` | string | `fraction` | — | Candidate KVL build indicator for continuous modules: `fraction` (`capainst/C_max`, pure LP) or `binary` (`kvlbuild` binary, exact once built). See [Candidate lines](#candidate-lines-new-corridors) |
| `expansion_capacity_bound_mode` | string | `by_voltage` | — | Finite bound of an expansion line with `capacity` unset and no finite expansion limit, used only where the LP needs one (candidate-KVL `C_max`, loss range `F`): `by_voltage` = 3·SIL at the line kV (else `default_expansion_capacity_bound`), `fixed` = `default_expansion_capacity_bound`, `off` = no bound. See [Unset capacity on an expansion line](#unset-capacity-on-an-expansion-line) |
| `default_expansion_capacity_bound` | number | `5000` | MW | The `fixed` bound, and the no-kV fallback of `by_voltage` |
| `use_line_dlr` | boolean | `true` | — | Global DLR switch: `false` ignores every `Line.dlr` block (static `tmax` applies), for static-vs-DLR comparisons. Also `--set model_options.use_line_dlr=false` |
| `line_thermal_limit_mode` | string | `flow` | —        | Default for `Line.line_thermal_limit_mode`: `flow` limits the flow variable only (no extra row); `sending` limits the sending-end power `f + a·ℓ`; `full` adds `f + ℓ ≤ tmax` per direction. Per-line value overrides |
| `line_losses_pwl` | string | `tangent` | —        | Default for `Line.line_losses_pwl`: PWL shape of the `tangent_signed_flow` loss rows, `tangent` (outer approximation, underestimates by at most `c·(F/K)²`) \| `secant` (inner approximation, overestimates by at most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating) \| `centered` (secants lowered by `c·w²/8`, `w = F/m`: error ±`c·F²/(8m²)`, exact at 0 via `ℓ ≥ 0`). All are stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen PWL. K = `loss_segments` over the signed range (K = 8 (4 per direction)). Deprecated alias: `line_losses_lower_bound` |
| `line_losses_tangent_points` | string | `midpoint` | —        | Default for `Line.line_losses_tangent_points`: `midpoint`, `rating` or `minimax` tangent points of `tangent_signed_flow` |
| `line_direction_mode` | string | `off` | — | Radial-line flow-direction certificate: `off` = today's LP; `report` = log the radial / one-way / dead-end classification only; `structural` = drop the impossible direction of certified one-way radial lines and drop dead-end lines. Lines named in user constraints are left untouched. Per-line `Line.flow_direction` overrides. See the formulation, §5.5 "Radial Lines and One-Way Flow" |
| `seepage_mode` | string | `max_of_lines` | — | Piecewise seepage formulation: `max_of_lines` = `q ≥ c_k + s_k·efin` for every segment (curve at efin, no per-stage floor); `segment_at_start` = PLP, segment selected at the start-of-stage volume (one equality row). See §3.12 |
| `network_model` | string | `dc` | — | Network power-flow model: `dc` = today's transport / DC power flow; `lindistflow` = linearised DistFlow for radial feeders (squared voltages, reactive power, taps, MVA polygons; [§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)) |
| `mva_polygon_sides` | integer | `8` | — | Sides of the line MVA polygon under `lindistflow` (0 = only the active-power limit) |
| `mva_polygon_inscribed` | boolean | `false` | — | Inscribe the `lindistflow` MVA polygons in the circle (radius × cos(π/n)): √(P²+Q²) ≤ S exactly; `false` = circumscribed (over-estimate ≤ 1/cos(π/n) − 1) |
| `ldf_radiality` | boolean | `false` | — | Radiality rows under `lindistflow`: the in-service lines (switchable, built candidates, replaced) form a spanning forest rooted at the source buses |
| `ldf_loop_rows` | string | `"off"` | — | Loop (KVL) rows under `lindistflow` on meshed networks: `"auto"` adds the linearised angle drop on the lines of every loop (see `ldf_mesh_form`) |
| `ldf_mesh_form` | string | `"angle"` | — | Form of the loop rows: `"angle"` (angle columns on meshed buses, one row per meshed line) or `"cycle"` (one row per fundamental cycle) |
| `ldf_voltage_max` | number | unset | kV | Mixed per-zone model: buses above this voltage keep the DC model, the others LinDistFlow |
| `ldf_boundary_q` | string | `"pf_band"` | — | Reactive power of the boundary branches: `"pf_band"` or `"free"` |
| `ldf_boundary_pf` | number | `0.95` | — | Power factor of the boundary band |
| `ldf_boundary_q_cost` | number | `0` | $/MVArh | Cost of `\|Q\|` at the boundary branches |
| `ldf_big_m` | string | `"bounds"` | — | Replacement drop-row M: `"bounds"` or `"circuit"` (largest drop of the circuit in service) |
| `ldf_q_loss_segments` | integer | `0` | — | Reactive series losses as N secant segments of \|Q\| (0: off) |
| `ldf_q_loss_guard` | boolean | `false` | — | Direction binary so \|Q\| is exact in the reactive losses |
| `ldf_radiality_form` | string | `"scf"` | — | `"scf"`, `"st_scf"` or `"mcf_st"` |
| `ldf_disjunction` | string | `"big_m"` | — | Replacement alternatives: `"big_m"` or `"hull"` (one exact drop row, the convex hull; fixed equal taps) |
| `ldf_vmin_margin` | number | `0` | p.u. | Margin added to every bus `vmin_pu` under `lindistflow`, against the LinDistFlow far-end optimism |
| `ldf_vmax_margin` | number | `0` | p.u. | Margin subtracted from every bus `vmax_pu` under `lindistflow`, against the AC voltage rise LinDistFlow misses |
| `ldf_ac_check` | string | `"off"` | — | In-process AC power flow of the LinDistFlow solution (monolithic): `off`, `report` (AC check of every block: Bus `vac_sol`, Line `iac_sol` / `lossac_sol`, `ac_check_s<scene>_p<phase>.csv`), `slp` (sequential LP: the AC terms are fed back and the LP re-solved until the voltages agree).  Every (scenario, stage, block) is checked; per block `ac_check_blocks_s<scene>_p<phase>.csv` (convergence, max \|ΔV\|, V min/max, AC vs LinDistFlow losses, MVA overloads, slack P/Q and Q-range violations, time) and `ac_check_slack_*.csv` (slack MW per unit, flagged beyond pmin/pmax), horizon summary in `ac_check_*.csv` and the log.  The AC check uses the LP's line data: a near-zero-reactance tie (regulator, switch) loses its resistance unless `tie_line_losses = true` ([§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)) |
| `ldf_ac_method` | string | `"auto"` | — | AC power flow: `auto` (radial sweep; loop compensation when meshed; Newton-Raphson fallback), `sweep`, `newton` |
| `ldf_ac_tolerance` | number | `1e-10` | p.u. | AC power-flow convergence tolerance |
| `ldf_ac_fractional` | string | `"scale"` | — | Fractionally built lines (LP relaxation) in the AC check: `scale` (admittance × built fraction, an approximation, warned) or `skip` (blocks with a fractional line are not checked) |
| `ldf_slp_iterations` | integer | `8` | — | Max LP re-solves of `ldf_ac_check = "slp"` |
| `ldf_use_smax` | boolean | `false` | — | LinDistFlow: `Line.smax` is the radius of the line MVA polygon (lines without a capacity column) and `Generator.smax` adds a (P, Q) capability polygon |
| `ldf_use_vset` | boolean | `false` | — | LinDistFlow: a generator with `vset` fixes its bus at `w = vset²` |
| `ac_check` | string | `"off"` | — | AC validation of the DC (Kirchhoff) dispatch, monolithic, `network_model = "dc"`: `off`, `report` (a Newton AC power flow of every (scenario, stage, block) at the LP dispatch: Bus `vac_sol` / `thetaac_sol`, Line `iac_sol` / `lossac_sol` / `sac_sol`, `ac_check_*.csv`), `derate` (report, then derate the line limits by the AC reactive flow, book the AC losses and re-solve). See [AC validation](#ac-validation-of-the-dc-dispatch-ac_check) |
| `contingency_mode` | string | `"off"` | — | Security-constrained dispatch, monolithic only: `off`, `report` (DC N-1 check of the listed contingencies via LODF, no row added), `preventive` (lazy post-contingency rows C81 + dual-simplex re-solve). `corrective` is reserved (rejected). See [Contingencies](#337-contingency) and [formulation §5.6 quater](formulation/mathematical-formulation.md#56-quater-preventive-n-1-security-contingency-screening) |
| `contingency_auto` | string | `"none"` | — | `none` (only `contingency_array`) or `lines` (also every AC branch) |
| `contingency_min_kv` | number | unset | kV | `contingency_auto = lines`: only branches with `Line.voltage` ≥ this |
| `contingency_screening` | string | `"lazy"` | — | `lazy` (violated rows round by round) or `full` (every checked pair up front; same optimum, for tests) |
| `contingency_rating` | string | `"ste"` | — | Post-contingency rating `normal`, `lte` or `ste`; per line the fallback is ste → lte → normal limit |
| `contingency_penalty` | number | unset | $/MWh | Soft-row price of a post-contingency overload; unset = hard rows |
| `contingency_tolerance` | number | `0.1` | MW | Overload above which a pair is a violation |
| `contingency_max_rows_per_round` | integer | `5` | — | Rows added per block and round (worst first, one per monitored line) |
| `contingency_max_rounds` | integer | `20` | — | Re-solve cap; residual violations are reported |
| `contingency_lodf_threshold` | number | `1e-4` | — | \|LODF\| below which the check skips a pair (rows keep exact factors) |
| `contingency_islanding` | string | `"skip"` | — | A contingency that splits an island: `skip` (warn) or `error` (`shed` reserved, rejected) |
| `contingency_phases` | string | `"operational"` | — | Reserved for SDDP / cascade (`operational` or `all`); the MVP runs on the monolithic method only |
| `ac_check_slack` | string | `"headroom"` | — | Who takes the AC-minus-DC active mismatch: `single` (the slack bus), `headroom` (the island's dispatched units by `pmax − p`), `pmax` (by `pmax`) |
| `ac_check_q_limits` | boolean | `true` | — | PV → PQ switching of the regulating units at their Q limits |
| `ac_check_shunt_control` | boolean | `true` | — | Switch `Capacitor` steps within their `vmin_pu` / `vmax_pu` band |
| `ac_check_shunt_dispatch` | string | `"auto"` | — | `auto`: a switched `Capacitor` with `integer_steps: false` is dispatched continuously (Q in [0, capacity]·\|V\|², holding the band edge, an SVC); `steps`: every bank switches `q_step` steps |
| `ac_check_tolerance` | number | `1e-8` | MVA | AC power-flow tolerance |
| `ac_check_threads` | integer | `0` | — | Threads of the block pool (`make_solver_work_pool`): `0` = the LP solver pool's count and CPU factor, `1` = sequential, `N` = N threads; the results do not depend on it |
| `ac_check_chunk_mode` | string | `"chunked"` | — | Pool tasks of the blocks: `chunked` (`ac_check_chunk_size` blocks per task), `per_scene` (one task per (scenario, stage)), `per_block` (one per block); within a task the blocks go by net load (demand − VRE, ties by uid) on one solver workspace (`acpf::Solver` per island) |
| `ac_check_chunk_size` | integer | auto | — | Blocks per task of `chunked`; unset: max(⌈n / (4·threads)⌉, min(8, n)) |
| `ac_check_warm_start` | string | `"none"` | — | Newton start of a block: `none` (flat), `previous_iteration` (the same block of the previous derate check, stored before the sweep), `scenario` (the first scenario, solved first, seeds the others), `neighbor_block` (the previous converged block of its task), `auto` (the first of these that exists); a warm start that does not converge, takes more than `ac_check_warm_max_iterations` or leaves a bus below 0.5 p.u. is redone from a flat start (counted in the log) |
| `ac_check_warm_max_iterations` | integer | `30` | — | Newton iterations after which a warm start is redone from a flat start |
| `ac_check_vmin_floor` | number | `0.7` | p.u. | A Newton solution with an energised bus below this \|V\| is a low-voltage branch: redone from a higher-voltage start, else the block is AC-unsolvable (never fed to the derate); `0` accepts it |
| `ac_check_cold_start` | string | `"dc"` | — | Newton start without a warm start: `dc` (DC power-flow angles on flat magnitudes) or `flat`; the start order is warm start → cold start → flat, each redoing a solve that diverged, took more than `ac_check_warm_max_iterations` or ended below 0.5 p.u. (`AC check: ... DC start(s), ... redone flat` in the log) |
| `ac_check_validator` | string | `"power_flow"` | — | Block solver of the AC check: `power_flow` (Newton, distributed slack, shunt band control) or `opf` (the minimal-redispatch AC-OPF, `ac_opf_*` solver options: unit P/Q limits and bus \|V\| bands enforced, line ratings left to the derate; AC-infeasibility as per-bus P/Q slack, the Q slack proposed as reactive support).  See [docs/methods/ac-opf.md](methods/ac-opf.md) §3. |
| `ac_check_linear_solver` | string | `"auto"` | — | Sparse LU of the Newton Jacobian (and of `ldf_ac_check`): `builtin` (static pivot order, always present), `klu` (SuiteSparse plugin), `eigen` (compiled in), `superlu` (plugin) — the last three are opt-in at configure time (`-DGTOPT_SPARSE_LU_KLU=ON` / `_EIGEN` / `_SUPERLU`; BUILDING.md); `auto` = `builtin` (see planning-options.md); the summary log line reports the backend, analyses, factors / refactors, nnz(J), nnz(L+U) and the LU bytes per task |
| `ac_check_lu_pivot_mode` | string | `"relative"` | — | Pivot test of the `builtin` LU: `relative` (a pivot against the largest entry of its row of J and U; row-scaling invariant) or `absolute` (against 1e-12, the old behaviour); a failing pivot takes the dense-LU fallback (planning-options.md) |
| `ac_check_lu_growth_limit` | number | `1e8` | — | Element-growth check of the `builtin` LU: `max\|U\| > limit · max\|J\|` takes the dense-LU fallback; `0` = off, else >= 1 |
| `ac_check_base_mva` | number | `100` | MVA | Base of the impedances of lines without a `voltage` (per-unit lines) |
| `ac_check_iterations` | integer | `5` | — | Max LP re-solves of `ac_check = "derate"` |
| `ac_check_derate_tolerance` | number | `0.1` | MW | `derate` stop: max change of a line limit or booked loss |
| `ac_check_derate_damping` | number | `0.5` | — | `derate` step after the first iteration, in (0, 1]: the limits and booked losses move this share of the way to the new AC targets (halved while the change grows, regrown by 1.25 while it shrinks); an LP that turns infeasible is rolled back to the last solved plan |
| `ac_check_derate_strategy` | string | `"monotone"` | — | `derate` with expansion: `monotone` (default; a line's derating never shrinks, so the limits only tighten), `free` (limits and investment move every iteration; can oscillate between investment choices), `freeze` (investment fixed after `ac_check_derate_freeze_after` re-solves, then only the operation is derated), `capacity_cuts` (an overloaded expandable line gets the capacity lower bound C ≥ its AC MVA flow, cumulative) |
| `ac_check_derate_freeze_after` | integer | `2` | — | Re-solves before `freeze` fixes the investment |
| `ac_check_reactive_candidates` | boolean | `false` | — | For every AC-infeasible block (and every converged block with a bus below its `vmin_pu` or the slack unit's Q above its `qmax`), add shunt MVAr greedily at the lowest-\|V\| PQ bus of the best Newton iterate (the largest mismatch rounded up to `ac_check_reactive_step`) until Newton converges with every bus at or above its `vmin_pu` (0.9 when unset), then a shunt at the slack bus for any slack Q above the units' range; writes `ac_check_reactive_s*_p*.csv` (per block) and `ac_check_capacitors_s*_p*.json` (a switched `Capacitor` per bus sized at the largest need, band 0.95–1.05; a fixed bank at a voltage-regulated bus, which a band cannot switch) to merge into the next run (`gtopt case.json ac_check_capacitors_s0_p0.json`).  A block whose Newton diverges retries once with every band-controlled capacitor fully in service (reactors out) before the band control steps them back |
| `ac_check_reactive_step` | number | `10` | MVAr | Step of the reactive candidates (and of the emitted banks) |
| `ac_check_reactive_candidate_model` | string | `"switched"` | — | Emitted banks: `switched` (continuous Q in [0, capacity], band 0.95–1.05), `stepped` (integer steps) or `fixed`; a bus above its `vmax_pu` gets a reactor |
| `ac_check_reactive_candidates_pv` | boolean | `true` | — | A PV bus whose units hit a Q limit is a reactive candidate site, like a PQ bus; `false`: PQ buses only |
| `ac_check_reactive_invest` | boolean | `ac_check_reoptimize_investment` | — | A voltage row left with a deficit gets a switched reactive investment column at its most sensitive bus (cost `ac_check_reactive_candidate_cost`, 2000 $/MVAr-year when 0); a bank persists into later stages |
| `ac_check_reactive_candidate_cost` | number | `0` | $/MVAr-year | > 0: emit the banks as expansion candidates (capacity 0, `expcap` = sized MVAr) at this annual cost |
| `ac_check_loss_update` | string | `"constant"` | — | `derate` loss booking per line and block at the receiving bus: `constant` (L_AC − L_DC, a fixed MW) or `tangent` (iterative loss factors: c·\|f\| − L_AC with c = (2 L_AC − L_DC)/\|f0\|, so the LP loss plus the booking is the tangent R(2 f0 \|f\| − f0²) of the AC loss at the LP flow f0; c is clamped at 0 when the LP's own loss slope exceeds the AC tangent (a 1-segment secant over ±`tmax`), since a negative loss factor rewards flow — use more `loss_segments` there; needs a solver with in-place coefficient updates) or `loss_factors` (the marginal loss factors of the AC point, m_AC = 2 r \|P\| t²/\|V_a\|² with the AC sending-end P and voltage, less the LP's own R f² slope 2 r \|f0\|, clamped at 0; the constant keeps L_AC exact at f0 — the DCOPF-L loss factors of Eldridge et al. 2018, see `cases/ac_lmp_ieee300`) |
| `ac_check_mva_update` | string | `"constant"` | — | `derate` limit of an overloaded expandable line: `constant` (C − f ≥ δ) or `tangent` (a·C − f ≥ Q²/P_max, a = C*/P_max: prices the MVA upgrade) |
| `ac_check_voltage_rows` | boolean | `false` | — | `derate`: lazy linear voltage rows (∂\|V\|/∂P, ∂\|V\|/∂Q of the AC point) at the buses outside their band, over unit / demand P and capacitor capacities; the duals price voltage support |
| `ac_check_voltage_row_cost` | number | `0` | — | `voltage_rows` deficit penalty [$/p.u.·h]: 0 = hard rows, > 0 = priced slack (reports a deficit the LP cannot close) |
| `ac_check_voltage_trust_region` | number | `0` | p.u. | `voltage_rows`: max voltage change a row asks for per derate iteration (0 = no limit) |
| `ac_check_reoptimize_investment` | boolean | `false` | — | `derate` on a MIP: re-optimize the investment at each AC iteration (default: the polished plan stays fixed) |
| `ac_check_max_mip_resolves` | integer | `40` | — | cap on the MIP re-solves of `ac_check_reoptimize_investment` |
| `ac_check_blocks` | string | `"selected"` | — | Blocks the AC check solves: `selected` (the representative blocks of `ac_check_block_selectors`, picked once from the DC dispatch of the first solve; for iterating) or `all` (every (scenario, stage, block): the final validation; run it once before reporting results).  The subset is faster but can miss binding blocks |
| `ac_check_block_selectors` | string | `"peak_net_demand,solar_peak,night"` | — | Comma-separated selectors: `peak_demand` (highest served demand), `peak_net_demand` (demand − VRE output), `solar_peak` (PV output; VRE when there is no PV unit), `night` / `min_net_demand`, `min_demand`, `max_flow` (Σ \|f\|/rating of the DC flows), `hours` (blocks starting at `ac_check_block_hours`), `uids` (`ac_check_block_uids`).  VRE: a generator of `type` solar / pv / wind, or an untyped one with a `GeneratorProfile`; ties by (scenario, stage, block) uid; the picks are logged and written to `ac_check_selected_blocks_s*_p*.csv` |
| `ac_check_blocks_per_selector` | integer | `1` | — | Top-k blocks of each selector |
| `ac_check_selection_scope` | string | `"stage"` | — | `stage` (top-k per (scenario, stage)) or `global` (over every (scenario, stage) of the (scene, phase)) |
| `ac_check_subset_apply` | string | `"checked"` | — | `derate` with a subset: `checked` (the derates and booked losses stay on the checked blocks), `stage` (every other block of the (scenario, stage) gets each line's tightest derate Q/rating of the checked blocks), `all` (the whole horizon).  Only a tightening: no loss is booked on the unchecked blocks and no capacity is cut |
| `ac_check_block_hours` | string | — | h | Comma-separated hours of day (0–23) of the `hours` selector (the block start: cumulative duration from the stage start, mod 24) |
| `ac_check_block_uids` | string | — | — | Comma-separated block uids of the `uids` selector |
| `ac_opf_mode` | string | `off` | — | `off`; `validate` (minimal MW redispatch for AC feasibility), `redispatch` (cheapest AC-feasible move from the dispatch, `ac_opf_redispatch_premium` per MW moved), `cost` (economic AC-OPF).  Per selected block, after the AC check; outputs in `<output>/AcOpf/`.  See [docs/methods/ac-opf.md](methods/ac-opf.md). |
| `ac_opf_solver` | string | `slp` | — | `slp`: trust-region sequential LP on the `--solver` LP plugin (basis reuse, ℓ1 merit); `ipopt`: the NLP plugin `libgtopt_nlp_ipopt.so` (falls back to `slp` with a warning when missing). |
| `ac_opf_blocks` | string | `selected` | — | `selected`: the AC check's representative blocks (`ac_check_block_selectors`); `all`: every (scenario, stage, block). |
| `ac_opf_warm_start` | string | `automatic` | — | `none` (DC angles), `power_flow` (NR of the dispatch), `previous_iteration` (the same block's last AC-OPF, by uid), `scenario`, `neighbor_block`, `automatic` (the first that exists). |
| `ac_opf_nlp_linear_solver` | string | `auto` | — | Ipopt linear solver: `auto` (`spral` when built in, else `mumps`), `mumps`, `spral`, `ma27`, … |
| `ac_opf_tolerance` | number | `1e-6` | — | Mismatch / KKT tolerance [p.u. of 100 MVA]. |
| `ac_opf_max_iterations` | integer | `300` | — | Max SLP iterations per block. |
| `ac_opf_nlp_max_iterations` | integer | `3000` | — | Max Ipopt iterations per block (Ipopt `max_iter`). |
| `ac_opf_load_shed` | boolean | `false` | — | Offer load shedding at `demand_fail_cost` (else infeasibility shows as P/Q slack). |
| `ac_opf_redispatch_premium` | number | `1` | — | `redispatch`: cost [$/MWh] of each MW moved. |
| `ac_opf_vmin` | number | `0.9` | — | Bus |V| minimum [p.u.] where `Bus.vmin_pu` is unset. |
| `ac_opf_vmax` | number | `1.1` | — | Bus |V| maximum [p.u.] where `Bus.vmax_pu` is unset. |
| `ac_check_calibrate` | string | `"off"` | — | Calibrate the ReserveZone reactive / fault-level requirements from the AC check and re-solve: `off`, `voltage` (virtual-SVC deficit at each zone's pilot / worst PQ bus; requirements only rise), `strength` (fault-level coefficients and S0 from the Z-bus), `both` |
| `ac_check_calibrate_zones` | string | `"reserve"` | — | Zones of the calibration when none has an explicit reactive requirement: `reserve` (the case's ReserveZones, else one system-wide zone), `system` (one system-wide zone), `explicit` (only zones with an explicit requirement) |
| `ac_check_calibrate_margin` | number | `0` | MVAr | Margin added to every calibrated reactive requirement |
| `ac_check_calibrate_slack_q` | boolean | `false` | — | Also raise the requirement by the injection that brings a slack unit beyond its qmax back to it (only while every \|V\| is in band) |
| `ldf_slp_tolerance` | number | `1e-4` | p.u. | SLP stop: max \|V_LDF − V_AC\| |
| `ldf_slp_obj_tolerance` | number | `1e-4` | — | SLP stop: relative objective change |
| `ldf_slp_damping` | number | `1` | — | Under-relaxation in (0, 1] of the AC terms between iterations |
| `ldf_slp_trust_region` | number | `0` | p.u.² | Trust region on every bus w around the previous iterate (0 = off; halved when max \|ΔV\| does not improve; dropped for an iteration that is infeasible inside it) |
| `ldf_slp_fix_integers` | boolean | `true` | — | SLP: fix the integer columns (builds, switches, taps, capacitor steps) at the first MIP solution and iterate on the LP; `false` re-solves the MIP |
| `ldf_calibrate` | boolean | `false` | — | SLP: re-fit the drop coefficients 2r/V², 2x/V² per line and stage by least squares over the blocks' AC points (calibrated LinDistFlow, Taheri, Gupta & Molzahn, IEEE TSG 2026); the block residuals stay as constants |
| `ldf_ac_slack` | string | `single` | — | Who takes the AC-minus-scheduled P mismatch (the extra losses): `single` (the reference bus: a radial feeder's substation), `headroom`, `pmax` or `marginal` (distributed over the units by pmax − p, by pmax, or over the block's marginal units; Newton) |
| `ldf_ac_threads` | integer | `0` | — | Threads of the AC check (blocks solved in parallel; 0 = hardware) |
| `ldf_ac_block_stride` | integer | `1` | — | AC-check every k-th block of each stage (1 = every block; > 1 only for quick runs) |
| `use_kirchhoff`        | boolean | `true`    | --            | Enable DC Kirchhoff voltage-law constraints |
| `use_single_bus`       | boolean | `false`   | --            | Collapse network to a single bus (copper-plate model) |
| `kirchhoff_threshold`  | number  | `0`       | kV            | Minimum bus voltage below which Kirchhoff is not applied |
| `dc_line_reactance_threshold` | number | `1e-6` | p.u.   | `\|X/V²\|` below which a line's KVL flow term is dropped (see `tiny_reactance_mode`); `0` disables |
| `tiny_reactance_mode`  | string  | `"tie"`   | --            | Lines with `reactance` 0 or below `dc_line_reactance_threshold`: `"tie"` = zero-impedance tie (bus angles forced equal, `θ_a − θ_b = φ`); `"dc"` = legacy free-flow DC link. Lines without `reactance` are always DC links |
| `tiny_reactance_rel_threshold` | number | `0.01` | -- | Relative tie floor: a line is a zero-impedance tie when `\|X/V²\|` < max(`dc_line_reactance_threshold`, this × median `\|X/V²\|`); `0` = absolute floor only |
| `tie_line_losses` | boolean | `false` | -- | `false`: zero-impedance ties are lossless (no loss rows); `true`: legacy, ties keep their loss model |
| `loss_segment_bound` | boolean | `true` | -- | Ordered-fill upper bound `min(w_k, max(0, tmax − b_{k−1}))` on PWL loss segment columns (valid tightening cut); `false` = width-only bounds |
| `scale_objective`      | number  | `1000`    | dimensionless | Divisor applied to all objective coefficients for numerical stability |
| `scale_theta`          | number  | auto      | dimensionless | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians |
| `auto_scale`           | boolean | `true`    | --            | Automatic per-element LP scales (reservoir / LNG / battery / storage energy, bus angle); `false` = raw physical units (`--no-scale`) |
| `auto_scale_batteries` | boolean | `true`    | --            | Battery energy scale from the size `E` (`emax`, else `capacity`, `capmax`): `10^ceil(log10(E/1000))` above 1000 MWh, `10^floor(log10(E))` below 1 MWh, 1 in between, clamped to [1e-3, 1e6]. Explicit `variable_scales` win; results are unchanged, only LP conditioning |
| `auto_scale_storage`   | boolean | `true`    | --            | Same rule for ThermalStorage, HydrogenStorage, AmmoniaStorage, AllowancePool |
| `objective_mode`       | string  | `"cost"`  | --            | `"emissions"` minimises emissions instead of cost (see [Emissions](#325-emissions)). Emission prices and caps are set on `EmissionZone`, not here |
| `emission_slack_zone`  | string  | auto      | --            | Reference `EmissionZone` of the emissions objective: the other objective terms are read as its tCO₂-eq and each zone's tonne weighs `price_z / price_ref`. Unset = the only zone; `"none"` = absolute zone prices (the earlier objective) |
| `continuous_phases`    | string  | `"none"`  | --            | Phase range where all integer/binary variables relax to continuous. Syntax: `"all"`, `"none"`, `"0"`, `"1,3:5,8:"`, `":3"` |
| `ramp_formula`         | string  | `"backward"` | --         | Ramp discretisation: `"backward"` (default, also on point stages: the interval slope `p_k − p_{k−1} ≤ RU·h_k`, `h_k = t_k − t_{k−1}`, cyclic wrap `h_0 = t_0 + H − t_{N−1}`) or `"central2"` (opt-in, NOT recommended: a convex combination of the adjacent slopes that lets zig-zag dispatch through; see formulation C4/C5) |
| `uc_formulation`       | string  | `"energy_block"` | --     | Unit-commitment formulation on chronological block stages: `"energy_block"` (default, block-average power) or `"power_based"` (power at the block boundaries, block energy = trapezoid, exact ramps, start-up / shut-down trajectories, ramp-capability reserves; see [Unit Commitment §4.6](unit-commitment.md#46-power-based-formulation-uc_formulation--power_based)). `Commitment.uc_formulation` overrides it per unit |
| `ramp_wrap`            | boolean | `false`   | --            | `central2` only: wrap the end nodes cyclically over the stage period |
| `storage_integration` | string | per type | -- | Point-sampled stages only (block stages always use `block`). Storage balance time integration: `block` (`e_b = e_{b−1} + f_b·Δt_b`), `trapezoid` / `lg4` / `lg6` (banded 2- / 4- / 6-point Lagrange rule on `Block.time`, level at the node; rows balanced so interval sums = interval lengths and column sums = block weights), `lg4_pos` / `lg6_pos` (nonnegative weights; `lg4_pos` is the recommended high-order rule — plain `lg4` / `lg6` have negative weights and are not recommended for LP); every banded rule adds charge-only / discharge-only envelope rows (`max(D_kj, 0)`). Resolution: element `storage_integration` → `reservoir_storage_integration` / `battery_storage_integration` → this value → `lg4_pos` (reservoirs) / `block` (others) |
| `reservoir_storage_integration` | string | `"lg4_pos"` | -- | Point-stage rule of reservoirs (see `storage_integration`) |
| `battery_storage_integration` | string | `"block"` | -- | Point-stage rule of batteries and the other energy storages (see `storage_integration`) |
| `commitment_breaks` | number[] | unset | -- | Planning default of the daily commitment grid (cell boundaries in hours of the day, e.g. `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]`) for units without their own `commitment_breaks` / `commitment_period` / `commitment_grid` `"block"` / `"cells"`; `Stage.commitment_breaks` overrides it per stage. See `Commitment.commitment_breaks` |

> **Note**: `annual_discount_rate` has moved to the `simulation`
> section (see [Section 2](#2-simulation)).  For backward
> compatibility, it is still accepted here.

### Output settings

| Field                | Type    | Default      | Description |
|----------------------|---------|--------------|-------------|
| `output_directory`   | string  | `"output"`   | Root directory for output result files |
| `output_format`      | string  | `"parquet"`  | Output format: `"parquet"` or `"csv"` |
| `output_compression` | string  | `"zstd"`     | Compression codec: `"zstd"` (default), `"snappy"`, `"lz4"`, `"gzip"`, `"brotli"`, `"uncompressed"` (alias `"none"`); a codec Parquet has no writer for (e.g. `"bzip2"`, `"xz"`) writes uncompressed |
| `use_uid_fname`      | boolean | `true`       | Use element UIDs instead of names in output filenames |

> **LP variable/row names** are enabled automatically when the CLI flag
> `--lp-file` or `--lp-debug` is set; there is no separate JSON or CLI
> option to control the naming level.  See
> [Planning Options → LpMatrixOptions](planning-options.md#lpmatrixoptions-fields).

### Solver selection

| Field         | Type   | Default        | Description |
|---------------|--------|----------------|-------------|
| `method` | string | `"monolithic"` | Planning solver: `"monolithic"` (default), `"sddp"`, or `"cascade"`. See [SDDP Solver](methods/sddp.md), [Cascade Solver](methods/cascade.md), and [Monolithic Solver](methods/monolithic.md) |
| `build_mode` | string | `"scene-parallel"` | How `PlanningLP::create_systems` assembles per-cell `SystemLP`s: `"serial"`, `"scene-parallel"` (default), `"full-parallel"`, or `"direct-parallel"`. Serial builds in the calling thread with no pool/build-buffer overhead |

### Logging and debugging

| Field                       | Type    | Default  | Description |
|-----------------------------|---------|----------|-------------|
| `log_directory`             | string  | `"logs"` | Directory for log, trace, and error LP files |
| `lp_debug`                  | boolean | `false`  | Save LP debug files to `log_directory` before solving. Monolithic: one file per `(scene, phase)` named `gtopt_lp_<scene>_<phase>.lp`. SDDP: one file per `(iteration, scene, phase)` named `gtopt_iter_<iter>_<scene>_<phase>.lp` |
| `lp_compression`            | string  | `""`     | Compression codec for LP debug files: `""` (inherit from output), `"none"` (no compression), or a codec name (`"zstd"`, `"gzip"`, `"lz4"`, `"bzip2"`, `"xz"`) |
| `lp_only`                   | boolean | `false`  | Build all LP matrices but skip solving entirely (CLI: `--lp-only` / `-c`). Combine with `lp_debug: true` to export every scene/phase LP |
| `lp_scales`               | string  | `none`   | `none`, `summary` (JSON `<lp-file>.scales.json` with objective scale, block weights, numerics) or `full` (plus Parquet tables of the scaled columns/rows); `true`/`false` mean `full`/`none` (CLI: `--lp-scales`; see [LP scales](lp-scales.md)) |
| `lp_matrix_options.lp_coeff_ratio_threshold` | number | `1e7` | When the global max/min coefficient ratio exceeds this value, per-scene/phase breakdown is printed (a `lp_matrix_options` field, not a top-level key; CLI `--lp-coeff-ratio`) |
| `lp_debug_scene_min`        | integer | —        | Minimum scene UID (inclusive) for LP debug file saving |
| `lp_debug_scene_max`        | integer | —        | Maximum scene UID (inclusive) for LP debug file saving |
| `lp_debug_phase_min`        | integer | —        | Minimum phase UID (inclusive) for LP debug file saving |
| `lp_debug_phase_max`        | integer | —        | Maximum phase UID (inclusive) for LP debug file saving |
| `lp_fingerprint`            | boolean | `false`  | Compute LP structural fingerprint after solving. Output: `lp_fingerprint_scene_{S}_phase_{P}.json` per scene/phase. See [LP Fingerprint](lp-fingerprint.md) |

### Constraint handling

| Field             | Type   | Default    | Description |
|-------------------|--------|------------|-------------|
| `constraint_mode` | string | `"strict"` | User-constraint runtime error policy: `"normal"` (warn + drop offending constraint), `"strict"` (default; abort with diagnostic), `"debug"` (strict + verbose per-row lowering trace). See [User Constraints → constraint_mode](user-constraints.md#constraint_mode--runtime-error-policy) |

### Removed LP solver fields

The former top-level `lp_algorithm`, `lp_threads` and `lp_presolve` keys
are no longer part of the JSON contract; use the `solver_options`
sub-object (`algorithm`, `threads`, `presolve`; see Section 1.1).

### Example

```json
{
  "options": {
    "output_format": "csv",
    "model_options": {
      "use_single_bus": false,
      "demand_fail_cost": 1000,
      "scale_objective": 1000,
      "use_kirchhoff": true
    },
    "input_directory": "system_c0",
    "input_format": "parquet",
    "method": "monolithic",
    "solver_options": {
      "algorithm": "barrier",
      "presolve": true
    }
  }
}
```

### 1.1 SolverOptions

LP solver configuration exposed as a sub-object under `options`.
(The former top-level `lp_algorithm`, `lp_threads` and `lp_presolve`
fields were removed.)

| Field          | Type    | Default     | Description |
|----------------|---------|-------------|-------------|
| `algorithm`    | string  | `"barrier"` | LP algorithm: `"default"` (solver's choice), `"primal"`, `"dual"`, `"barrier"`. Names only; integers are rejected |
| `threads`      | integer | `2`         | Number of solver threads (0 = automatic) |
| `presolve`     | boolean | `true`      | Enable LP presolve optimizations |
| `optimal_eps`  | number  | solver default | Optimality tolerance (omit to keep solver default) |
| `feasible_eps` | number  | solver default | Feasibility tolerance (omit to keep solver default) |
| `barrier_eps`  | number  | solver default | Barrier convergence tolerance (omit to keep solver default) |
| `log_level`    | integer | `0`         | Solver output verbosity (0 = silent) |
| `log_mode`     | string  | `"nolog"`   | Solver log-file policy: `"nolog"` (no files) or `"detailed"` (one file per scene/phase/aperture, `<solver>_sc<N>_ph<N>[_ap<N>].log`); numeric `0` / `1` also accepted |
| `time_limit`   | number  | solver default | Per-LP wall-clock time limit in seconds. Exceeding it aborts the solve; caller must check `is_optimal()` |
| `scaling`      | string  | `"automatic"` | Internal solver scaling strategy: `"none"`, `"automatic"`, `"aggressive"` (or `0` / `1` / `2`). See `SolverScaling` enum |
| `crossover`    | string  | `auto`      | `auto` / `primal` / `dual` / `none`. When `algorithm == barrier`, convert the interior-point solution to a simplex basis (vertex duals). The SDDP forward pass uses `none` only when nothing consumes its vertex solution (see [planning options](planning-options.md#forward-pass-crossover)) |
| `max_fallbacks`| integer | `2`         | On non-optimal exit, cycle through barrier → dual → primal up to this many times. `0` disables fallback |

The defaults above apply when a `solver_options` object is given;
further fields (`mip_gap`, `mip_gap_abs`, `memory_emphasis`,
`mip_polish`, `barrier_solver`, `mip_lp_algorithm`,
`mip_heuristic_effort`, `kappa_mode`, `cold_solve_without_basis`,
`deterministic_parallel`, `accept_optimal_infeas`, `param_file`,
`advanced_basis`) are described in
[Planning Options](planning-options.md#solveroptions-fields).

**Example:**

```json
{
  "options": {
    "solver_options": {
      "algorithm": "barrier",
      "threads": 4,
      "presolve": true,
      "optimal_eps": 1e-8,
      "feasible_eps": 1e-8,
      "log_level": 1
    }
  }
}
```

### 1.2 VariableScale

Per-class or per-element LP variable scaling factors. Convention:
`physical_value = LP_value * scale`. Defined as an array under
`options.variable_scales`.

Resolution priority when the solver looks up a scale:

1. Per-element entry matching `(class_name, variable, uid)`
2. Per-class entry matching `(class_name, variable)` with `uid = -1`
3. Fallback: `1.0` (no scaling)

> **Note:** Global options (`scale_theta`) take precedence over entries
> in `variable_scales`.  The automatic storage energy scales
> (`model_options.auto_scale_batteries` / `auto_scale_storage`, and the
> reservoir / LNG rule) are only added for elements that have no energy
> entry here, per element or class-wide.

| Field        | Type    | Default | Description |
|--------------|---------|---------|-------------|
| `class_name` | string  | —       | Element class (e.g. `"Bus"`, `"Reservoir"`, `"Battery"`) |
| `variable`   | string  | —       | Variable name (e.g. `"theta"`, `"volume"`, `"energy"`) |
| `uid`        | integer | `-1`    | Element UID (`-1` = apply to all elements of this class) |
| `scale`      | number  | `1.0`   | Scale factor: `physical = LP * scale` |

**Example:**

```json
{
  "options": {
    "variable_scales": [
      {"class_name": "Bus", "variable": "theta",
       "uid": -1, "scale": 0.001},
      {"class_name": "Reservoir", "variable": "volume",
       "uid": -1, "scale": 1000.0},
      {"class_name": "Battery", "variable": "energy",
       "uid": 1, "scale": 10.0}
    ]
  }
}
```

### 1.3 SDDPOptions

SDDP-specific solver configuration, specified as a sub-object under
`options.sddp_options`.  Field names omit the `sddp_` prefix since the
section name already provides the namespace.  All fields are optional.

For full algorithmic details, see [SDDP Solver](methods/sddp.md).  The
table below lists the main fields; the complete `sddp_options` reference
(apertures, fallbacks, memory, Markov, stationary-gap and per-pass
solver options) is in
[Planning Options](planning-options.md#sddpoptions-fields).

The tables below cover the common fields; the complete list with
defaults is in [Planning Options → SddpOptions](planning-options.md#sddpoptions-fields).

#### Iteration control

| Field              | Type    | Default  | Description |
|--------------------|---------|----------|-------------|
| `max_iterations`   | integer | `100`    | Maximum number of forward/backward iterations |
| `min_iterations`   | integer | `1`      | Minimum iterations before declaring convergence |
| `convergence_tol`  | number  | `0.01`   | Relative gap tolerance; the stop criterion only when stationarity is disabled (`stationary_tol = 0`) |
| `stationary_tol`   | number  | `0.005`  | ΔUB stationarity tolerance (default stop criterion under `convergence_mode = gap_stationary`); `0.0` disables it |
| `stationary_window`| integer | `4`      | Look-back window (iterations) for the stationarity check |

#### Advanced tuning

| Field                | Type    | Default        | Description |
|----------------------|---------|----------------|-------------|
| `elastic_penalty`    | number  | `1.0`          | Penalty for elastic slack variables in feasibility |
| `elastic_mode`       | string  | `"farkas_recursive"` | Elastic filter mode: `"farkas_recursive"`, `"state_repair"` (alias `"plp"`), `"chinneck"` (alias `"iis"`), `"single_cut"` (alias `"cut"`), or `"multi_cut"` |
| `multi_cut_threshold`| integer | `100`          | Cumulative forward-pass infeasibility count at a (scene, phase) before auto-switching to multi_cut (counter is persistent; 0 = always; <0 = disabled) |
| `cut_sharing_mode`   | string  | `"none"`       | Cut sharing across scenes: `"none"`, `"multicut"` or `"markov"` (experimental); the removed `"expected"` / `"accumulate"` / `"max"` names are rejected |
| `update_lp_skip` | integer | `0`        | Iterations to skip between LP coefficient updates, e.g. volume-dependent production factors (0 = every iteration) |

#### Cut file management

| Field                | Type    | Default  | Description |
|----------------------|---------|----------|-------------|
| `cut_directory`      | string  | `"cuts"` | Directory for Benders cut files |
| `save_per_iteration` | boolean | `true`   | Save cuts to CSV after each iteration (vs. only at end) |
| `cuts_input_file`    | string  | `""`     | File path for loading initial cuts (empty = cold start) |
| `sentinel_file`      | string  | `""`     | Path to a sentinel file; if it exists, the solver stops gracefully |

#### Boundary cuts (deprecated aliases)

The boundary (future-cost) cuts are configured on the FutureCost element
(`system.future_cost_array`, see [Section 3.26](#326-future-cost)).  The
keys below are **deprecated aliases**, honoured only when `method` is
`sddp` or `cascade` and translated into the FutureCost element at load
time with a warning.

| Field                       | Deprecated alias for |
|-----------------------------|----------------------|
| `boundary_cuts_file`        | `future_cost_array[].cuts_file` |
| `boundary_cuts_mode`        | `future_cost_array[].mode` |
| `boundary_cut_sharing_mode` | `future_cost_array[].sharing` |
| `boundary_cuts_mean_shift`  | `future_cost_array[].mean_shift` |
| `boundary_max_iterations`   | `future_cost_array[].iteration_limit` |
| `missing_cut_var_mode`      | `future_cost_array[].missing_cut_var_mode` |

`scale_alpha` and `cut_coeff_eps` stay genuine `sddp_options` fields
(they are SDDP algorithm settings, not aliases).

#### Apertures

| Field                 | Type      | Default   | Description |
|-----------------------|-----------|-----------|-------------|
| `apertures`           | int array | *(absent)*| Aperture UIDs for backward pass. Absent = use per-phase `apertures`. Empty `[]` = pure Benders. Non-empty = use exactly these UIDs |
| `num_apertures`       | integer   | *(absent)*| Apertures per phase taken from `Phase.apertures`: absent = all, `0` = none (pure Benders), `N` = first `N`. CLI `--sddp-num-apertures` |
| `aperture_selection_mode` | string | `"head"` | Which `num_apertures` entries are taken: `head` (first N, the wettest with `plp2gtopt` ordering), `stride` (evenly spaced), `tail` (last N) |
| `aperture_directory`  | string    | `""`      | Directory for aperture-specific scenario data (empty = use `input_directory`) |
| `aperture_timeout`    | number    | `30.0`    | Timeout in seconds for individual aperture LP solves (0 = no timeout) |
| `save_aperture_lp`    | boolean   | `false`   | Save LP files for infeasible apertures to `log_directory` |

#### Timeouts and warm-start

| Field            | Type    | Default | Description |
|------------------|---------|---------|-------------|
| `state_variable_lookup_mode` | string | `"warm_start"` | How `update_lp` elements (seepage, production factor, discharge limit) obtain reservoir volume between phases: `"warm_start"` (warm solution / vini, no cross-phase lookup) or `"cross_phase"` (previous phase's efin). Does **not** affect SDDP state-variable chaining or cut generation. |

#### Hot-start modes

| Field            | Type    | Default  | Description |
|------------------|---------|----------|-------------|
| `cut_recovery_mode` | string  | `"none"` | Hot-start mode: `"none"`, `"keep"`, `"append"`, or `"replace"`. Replaces the removed boolean `hot_start` (CLI: `--hot-start`) |

#### Cut pruning

| Field                  | Type    | Default  | Description |
|------------------------|---------|----------|-------------|
| `max_cuts_per_phase`   | integer | `0`      | Maximum retained cuts per (scene, phase) LP. 0 = unlimited |
| `cut_prune_interval`   | integer | `10`     | Iterations between cut pruning passes |
| `prune_dual_threshold` | number  | `1e-8`   | Dual threshold for inactive cut detection |
| `single_cut_storage`   | boolean | `false`  | Store cuts in per-scene vectors only |
| `max_stored_cuts`      | integer | `0`      | Maximum total stored cuts per scene (0 = unlimited) |
| `low_memory_mode`      | string  | `"compress"` (SDDP/cascade) / `"off"` (monolithic) | `off` or `compress` (`snapshot` and `rebuild` are back-compat aliases for `compress`; see SDDP method docs) |
| `memory_codec`         | string  | `"auto"` | Compression codec for `compress` mode |
| `memory_checksum`      | boolean | `true`   | XXH3-64 integrity checksum of the in-memory LP snapshots, verified on every restore (`false` = legacy unchecked buffers) |

#### Simulation mode

| Field             | Type    | Default | Description |
|-------------------|---------|---------|-------------|
| `simulation_mode` | boolean | `false` | Run in simulation mode: forward-only evaluation of the policy from loaded cuts. Sets `max_iterations=0` and disables cut saving. Feasibility cuts from the simulation pass are discarded by default for hot-start reproducibility |

#### Monitoring API

| Field         | Type    | Default | Description |
|---------------|---------|---------|-------------|
| `api_enabled` | boolean | `true`  | Enable the SDDP monitoring API (writes JSON status file each iteration) |

### 1.4 CascadeOptions (multi-level hybrid solver)

These options configure the cascade solver (`method = "cascade"`), which
runs a multi-level hybrid algorithm with progressive LP refinement.  They are
set in their own `cascade_options` sub-object (not inside `sddp_options`).
See [Cascade Method](methods/cascade.md) for full documentation, and
[SDDP Solver -- S10](methods/sddp.md#10-cascade-solver--multi-level-hybrid-solver)
for a summary.

The `cascade_options` object contains these top-level fields:

| Field           | Type   | Description |
|-----------------|--------|-------------|
| `model_options` | object | Global `ModelOptions` defaults for all levels |
| `sddp_options`  | object | Global `SddpOptions` defaults for all levels. `max_iterations` here is the global budget across all levels |
| `level_array`   | array  | Array of `CascadeLevel` objects. When empty or omitted, a single level with the global options is run (plain SDDP) |
| `write_level_outputs` | boolean | `false` (default): only the last active level writes results. `true`: every intermediate level also writes a full output set (results, `solution.csv`, cuts, `solver_status.json`, `level_summary.json`) to `<output_directory>/<level name>/`. See [Cascade Method](methods/cascade.md) |

Each element in the `level_array` is an object with the following optional
fields:

| Field           | Type    | Description |
|-----------------|---------|-------------|
| `uid`           | integer | Unique identifier for this level |
| `name`          | string  | Human-readable level name (for logging) |
| `model_options` | object  | LP formulation overrides; when present, a new LP is built. When absent, the previous level's LP is reused |
| `sddp_options`  | object  | Solver parameters for this level (per-level overrides) |
| `transition`    | object  | Transfer rules from the previous level |

**`model_options` fields** (same structure at both cascade and level scope):

| Field                  | Type    | Default | Description |
|------------------------|---------|---------|-------------|
| `use_single_bus`       | boolean | `false` | Aggregate all buses into one |
| `use_kirchhoff`        | boolean | `true`  | Enable DC power flow (voltage angles) |
| `line_losses_mode`     | string  | `"adaptive"` | Line-loss model (`use_line_losses` is the deprecated on/off form) |
| `kirchhoff_threshold`  | number  | `0.0`   | Threshold for Kirchhoff constraint activation |
| `loss_segments`        | integer | `4`     | Number of piecewise-linear loss segments (`1`: single secant, the former default). Unit depends on the mode: under `tangent_signed_flow` K counts pieces in total over the signed range, K = 8 (4 per direction); under `piecewise` / `bidirectional` / `adaptive` it counts segments **per direction**. |
| `scale_objective`      | number  | `1000`  | Divisor for objective coefficients |
| `scale_theta`          | number  | auto    | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians |
| `demand_fail_cost`     | number  | `1000`  | Penalty cost for unserved demand [$/MWh] |
| `reserve_shortage_cost` | number | *(none)*| Penalty cost for unserved reserve [$/MWh] |

> **Note**: `annual_discount_rate` has moved to the `simulation`
> section.  For backward compatibility, it is still accepted in
> `model_options`.

**`sddp_options` fields** (per-level solver parameters):

| Field             | Type      | Default              | Description |
|-------------------|-----------|----------------------|-------------|
| `max_iterations`  | integer   | from global `sddp_options` | Maximum iterations for this level |
| `min_iterations`  | integer   | from global `sddp_options` | Minimum iterations before convergence |
| `apertures`       | int array | from global `sddp_options` | Aperture UIDs (absent = inherit, `[]` = Benders) |
| `convergence_tol` | number    | from global `sddp_options` | Convergence tolerance |
| `stationary_tol`  | number    | from global `sddp_options` | Stationary gap-change tolerance (0 = disabled) |
| `stationary_window`| integer  | from global `sddp_options` | Look-back window for stationary gap check |

**`transition` fields:**

See [CASCADE_SOLVER.md §4.5](methods/cascade.md) for detailed cut
forgetting semantics and the two-phase solve behavior.

| Field                        | Type    | Default | Description |
|------------------------------|---------|---------|-------------|
| `inherit_optimality_cuts`    | integer | `0`     | `0` = do not inherit; `-1` = inherit and keep forever; `N > 0` = inherit, then forget after N training iterations |

**SDDP example:**

```json
{
  "options": {
    "method": "sddp",
    "sddp_options": {
      "max_iterations": 200,
      "convergence_tol": 1e-5,
      "stationary_tol": 0.01,
      "stationary_window": 10,
      "cut_sharing_mode": "expected",
      "cut_directory": "cuts",
      "elastic_mode": "single_cut",
      "elastic_penalty": 1e7,
      "cut_recovery_mode": "keep",
      "apertures": []
    }
  }
}
```

**Cascade example:**

```json
{
  "options": {
    "method": "cascade",
    "sddp_options": {
      "max_iterations": 30,
      "convergence_tol": 0.01
    },
    "cascade_options": {
      "level_array": [
        {
          "name": "uninodal_benders",
          "model_options": {
            "use_single_bus": true,
            "use_kirchhoff": false,
            "use_line_losses": false
          },
          "sddp_options": {
            "max_iterations": 10,
            "apertures": [],
            "convergence_tol": 0.05
          }
        },
        {
          "name": "transport_sddp",
          "model_options": {
            "use_single_bus": false,
            "use_kirchhoff": false
          },
          "sddp_options": {
            "max_iterations": 15,
            "apertures": [1, 2, 3]
          },
          "transition": {
            "inherit_optimality_cuts": -1
          }
        },
        {
          "name": "full_sddp",
          "model_options": {
            "use_kirchhoff": true,
            "use_line_losses": true
          },
          "sddp_options": {
            "max_iterations": 30,
            "apertures": [1, 2, 3]
          },
          "transition": {
            "inherit_optimality_cuts": -1
          }
        }
      ]
    }
  }
}
```

**Simulation mode example:**

```json
{
  "options": {
    "method": "sddp",
    "sddp_options": {
      "simulation_mode": true,
      "cut_recovery_mode": "keep",
      "cut_directory": "cuts"
    }
  }
}
```

### 1.5 MonolithicOptions

Monolithic-solver-specific configuration, specified as a sub-object under
`options.monolithic_options`.  All fields are optional.

For full details, see [Monolithic Solver](methods/monolithic.md).

| Field                      | Type    | Default       | Description |
|----------------------------|---------|---------------|-------------|
| `solve_mode`               | string  | `"monolithic"`| Solve mode: `"monolithic"` (all phases in one LP) or `"sequential"` (phase-by-phase) |
| `boundary_cuts_file`       | string  | —             | Deprecated alias → `future_cost_array[].cuts_file` |
| `boundary_cuts_mode`       | string  | —             | Deprecated alias → `future_cost_array[].mode` |
| `boundary_cut_sharing_mode`| string  | —             | Deprecated alias → `future_cost_array[].sharing` |
| `boundary_max_iterations`  | integer | —             | Deprecated alias → `future_cost_array[].iteration_limit` |

The `boundary_*` aliases are honoured only when `method` is `monolithic`
(the default).  The monolithic solver reads the boundary cuts only from
the FutureCost element ([Section 3.26](#326-future-cost)) and never from
`sddp_options`.

**Example:**

```json
{
  "options": {
    "method": "monolithic",
    "monolithic_options": {
      "solve_mode": "monolithic"
    }
  },
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "mode": "separated"
      }
    ]
  }
}
```

---

## 2. Simulation

Defines the temporal structure of the optimization. The `simulation`
object contains arrays of time-structure elements organized in a
hierarchy:

```text
Scenario  (probability_factor)
  └─ Phase
       └─ Stage  (discount_factor, first_block, count_block)
            └─ Block  (duration [h])
```

Scenes group scenarios; Apertures define SDDP backward-pass openings.

### Simulation-level fields

In addition to the arrays below, the `simulation` object accepts these
scalar fields:

| Field                      | Type   | Default            | Description |
|----------------------------|--------|--------------------|-------------|
| `annual_discount_rate`     | number | `0.0`              | Annual discount rate for multi-stage CAPEX discounting [p.u./year] |
| `boundary_cuts_file`       | string | —                  | Deprecated alias → `future_cost_array[].cuts_file` (any method) |
| `boundary_cuts_valuation`  | string | —                  | Deprecated alias → `future_cost_array[].valuation` (any method) |
| `probability_rescale`      | string | `"runtime"`        | Rescale scenario / scene probabilities that do not sum to 1: `none` (warn only), `build` (at validation), `runtime` (at build and run time) |
| `kappa_warning`            | string | `"warn"`           | High basis condition number after a solve: `none`, `warn` (log a warning), `save_lp` (warn and write the LP), `diagnose` (as `save_lp`; SDDP also lists the Benders cuts with the worst coefficient ranges). Needs a solver that reports kappa (`solver_options.kappa_mode`) |
| `kappa_threshold`          | number | `1e9`              | Kappa above which `kappa_warning` fires |
| `block_hour_map`           | string | —                  | Block → calendar-hour map file (written by `plp2gtopt`); metadata for post-processing, not read by the solver |
| `iteration_array`          | array  | —                  | Per-iteration SDDP control entries (`Iteration`) |

> **Backward compatibility**: `annual_discount_rate` is also accepted
> in `options` or `options.model_options`.  The boundary cuts are
> configured on the FutureCost element
> ([Section 3.26](#326-future-cost)).

| Array              | Element   | Required | Description |
|--------------------|-----------|----------|-------------|
| `block_array`      | Block     | Yes      | Indivisible time units |
| `stage_array`      | Stage     | Yes      | Planning/investment periods |
| `scenario_array`   | Scenario  | Yes      | Stochastic realizations |
| `phase_array`      | Phase     | No       | Groups of consecutive stages |
| `scene_array`      | Scene     | No       | Groups of scenarios |
| `aperture_array`   | Aperture  | No       | SDDP backward-pass openings |

When `phase_array` or `scene_array` are empty, a single default
Phase / Scene covering all stages / scenarios is created automatically.

### 2.1 Block

A block is the smallest indivisible time unit.
`energy [MWh] = power [MW] × duration [h]`.

| Field      | Type   | Units | Required | Description |
|------------|--------|-------|----------|-------------|
| `uid`      | integer| —     | Yes      | Unique identifier |
| `name`     | string | —     | No       | Optional name |
| `duration` | number | h     | Yes      | Duration of the block |
| `time` | number | h | No | Node time inside the stage period (real hours), used by `ramp_formula = central2` and point-stage storage integration. Must lie in its cell [τ_{k−1}, τ_k] (cumulative durations). Default: block midpoint |
| `commitment_cell` | integer | — | No | Commitment cell label. When the blocks of a stage carry it, consecutive blocks with the same label share one commitment status u (start-up / shut-down only at cell boundaries): a coarse binary grid under a finer dispatch grid. Block stages only, for units without their own `commitment_period` (which wins). Default: unset (per-block / period grid) |

### 2.2 Stage

A stage groups consecutive blocks into a planning/investment period.

| Field            | Type    | Units | Required | Description |
|------------------|---------|-------|----------|-------------|
| `uid`            | integer | —     | Yes      | Unique identifier |
| `name`           | string  | —     | No       | Optional name |
| `first_block`    | integer | —     | Yes      | 0-based index of the first block in this stage |
| `count_block`    | integer | —     | Yes      | Number of consecutive blocks in this stage |
| `discount_factor`| number  | p.u.  | No       | Present-value cost multiplier for this stage |
| `month`          | string  | —     | No       | Calendar month of the stage (`january` … `december`, or `jan` … `dec`), used by seasonal lookups such as `UserParam.monthly` and `RightBoundRule` with `axis = stage_month` |
| `active`         | boolean | —     | No       | Whether the stage is active |
| `chronological`  | boolean | —     | No       | Whether blocks are sequential time periods (enables unit commitment). Default: `false`. See [Unit Commitment](unit-commitment.md) |
| `cycle_group`    | integer | —     | No       | Storage cycle group: consecutive stages of one phase with the same id form one weighted cycle for `daily_cycle` storages (Σ w·ΔSoC = 0, see formulation §5.7). Default: unset (each stage closes its own day) |
| `cycle_weight`   | number  | —     | No       | Repetitions of the stage inside its `cycle_group` (e.g. days per typical week). Must be > 0. Default: duration / 24 |
| `period_hours`   | number  | —     | No       | Real length (h) of the chronological period sampled by the stage (168 typical week, 24 day). Block durations become weights; real step Δt = duration · period_hours / stage duration drives `daily_cycle` storage cycles, ramps and min up/down. Default: unset |
| `periodic`       | boolean | —     | No       | Circular typical period: the blocks sample ONE period repeated `duration / period_hours` times. Default: periodic when `period_hours` is set or `sampling = "point"`. Wrapping is opt-in per coupling: `Commitment.cycle = "stage"`, `LineCommitment.cycle = "stage"`, `model_options.periodic_storage`, `model_options.prev_stage_link = "period"` |
| `sampling`       | string  | —     | No       | `"block"` (default: a value holds constant over its block) or `"point"` (values are samples AT `Block.time`, required and increasing; durations are quadrature weights). Point stages integrate storage between nodes (`storage_integration`: `lg4_pos` for reservoirs, `block` for batteries by default), use interval-slope (`backward`) ramps scaled by `h_k = t_k − t_{k−1}`, floor commitment periods at 1 h, and count min up/down, commitment periods and `max_cycles_day` days on the quadrature cells; a periodic grid has N nodes (node N ≡ node 0 dropped, its weight added to node 0); duals ÷ duration are prices AT `t_k`; `block_time.csv` is written to the output directory |
| `start_hour`     | number  | h     | No       | Clock time of the stage start (hours after midnight, taken modulo 24; e.g. 12 for a typical week from Wednesday 12:00). Only read by the daily commitment grid (`commitment_breaks`). Default: 0 |
| `commitment_breaks` | number[] | h | No       | Daily commitment grid of this stage (cell boundaries in hours of the day, see `Commitment.commitment_breaks`), e.g. a seasonal sunrise / sunset pattern per month. Overrides `model_options.commitment_breaks` on this stage for units without their own `commitment_breaks` / `commitment_period` / legacy grid. Default: unset |

### 2.3 Scenario

A scenario represents a possible future realization (hydrology, demand level, etc.).

| Field               | Type    | Units | Required | Description |
|---------------------|---------|-------|----------|-------------|
| `uid`               | integer | —     | Yes      | Unique identifier |
| `name`              | string  | —     | No       | Optional name |
| `probability_factor`| number  | p.u.  | No       | Probability weight (values are normalised to sum to 1) |
| `risk_index`       | number  | —     | No       | Ranking index for an exogenous social-risk tail (`model_options.risk_rank_by = "index"`), e.g. a hydrology index; `risk_tail` picks the side. Unused otherwise |
| `hydrology`         | integer | —     | No       | Source-hydrology index (0-based, written by `plp2gtopt`). Metadata for post-processing; not read by the solver |
| `active`            | boolean | —     | No       | Whether the scenario is active |

`probability_factor` values are **global** probabilities: a scene's weight
is the sum of its scenarios' factors, and the total over all scenes should
be 1.  When it is not, a warning is always logged and, unless
`simulation.probability_rescale` is `none` (warn only), the values are
rescaled at build time (`build`, and `runtime`, the default):

1. total ≈ 1: left untouched;
2. every scene sums to ≈ 1 (two or more scenes; a single-scenario scene
   qualifies with factor 1): read as **conditional per-scene**
   probabilities — every factor is divided by the number of scenes, so
   the scenes get equal weight;
3. any other total: every factor is divided by the total, keeping the
   relative scene weights.  This changes the expected OPEX relative to
   CAPEX.  A total outside [0.5, 2] usually means the values are
   representative-period weights (e.g. day counts); in gtopt those belong
   in the block/stage `duration`, not in `probability_factor`.

### 2.4 Phase

A phase groups consecutive planning stages into a higher-level period.
This allows modelling distinct investment or operational windows
(e.g. a 5-year construction phase followed by a 20-year operational
phase). When only one phase is needed (the common case), it is created
automatically with defaults covering all stages.

| Field          | Type    | Units | Required | Description |
|----------------|---------|-------|----------|-------------|
| `uid`          | integer | —     | Yes      | Unique identifier |
| `name`         | string  | —     | No       | Optional name |
| `active`       | boolean | —     | No       | Whether the phase is active |
| `first_stage`  | integer | —     | Yes      | 0-based index of the first stage in this phase |
| `count_stage`  | integer | —     | No       | Number of stages (`-1` or omit = all remaining) |
| `apertures`    | array   | —     | No       | Array of aperture UIDs for this phase's SDDP backward pass (empty = use all) |

### 2.5 Scene

A scene groups consecutive scenarios into a logical set. Scenes are
used by the solver to partition scenarios when building LP sub-problems
(one LP per scene/phase combination). When no `scene_array` is
provided, a single default scene covering all scenarios is created.

| Field            | Type    | Units | Required | Description |
|------------------|---------|-------|----------|-------------|
| `uid`            | integer | —     | Yes      | Unique identifier |
| `name`           | string  | —     | No       | Optional name |
| `active`         | boolean | —     | No       | Whether the scene is active |
| `first_scenario` | integer | —     | Yes      | 0-based index of the first scenario in this scene |
| `count_scenario` | integer | —     | No       | Number of scenarios (`-1` or omit = all remaining) |

### 2.6 Aperture

An aperture represents one hydrological (or stochastic) realization
used in the SDDP backward pass. Each aperture references a **source
scenario** whose affluent data (flow bounds) are applied to the cloned
phase LP before solving. Apertures allow the backward pass to sample
a different set of scenarios than the forward pass.

When no `aperture_array` is provided, the backward pass builds a plain
Benders cut from the forward solution (no apertures), unless
`sddp_options.apertures` lists UIDs: then one aperture is synthesised
per listed UID from the first scenarios.  `sddp_options.num_apertures`
selects how many entries of each phase's `Phase.apertures` list are
used: unset = all, `0` = none, `N` = the first `N`.

| Field                | Type    | Units | Required | Description |
|----------------------|---------|-------|----------|-------------|
| `uid`                | integer | —     | Yes      | Unique identifier |
| `name`               | string  | —     | No       | Optional name |
| `active`             | boolean | —     | No       | Whether the aperture is active |
| `source_scenario`    | integer | —     | Yes      | UID of the scenario whose affluent data to use |
| `probability_factor` | number  | p.u.  | No       | Probability weight (normalised to sum 1 across active apertures; default: 1) |

> **Note:** When `aperture_directory` is set in `sddp_options`,
> the source scenario is first looked up in that directory; if not
> found there, it falls back to the regular `input_directory`.

### Example

```json
{
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1},
      {"uid": 2, "duration": 2}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1, "active": 1},
      {"uid": 2, "first_block": 1, "count_block": 1, "active": 1}
    ],
    "scenario_array": [
      {"uid": 1, "probability_factor": 1}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 2}
    ],
    "scene_array": [
      {"uid": 1, "first_scenario": 0, "count_scenario": 1}
    ],
    "aperture_array": [
      {"uid": 1, "source_scenario": 1, "probability_factor": 0.5},
      {"uid": 2, "source_scenario": 2, "probability_factor": 0.5}
    ]
  }
}
```

---

## 3. System

The system section defines all physical components of the power system.

Besides the arrays below, `system` accepts the scalars `name` and
`version` (both optional strings) and `user_constraint_file` /
`user_constraint_files` (see [§3.19](#319-user-constraint)).  Every
array is optional; an absent array is empty.

| Array | Element | Section |
|-------|---------|---------|
| `bus_array` | Bus | [§3.1](#31-bus) |
| `generator_array` | Generator | [§3.2](#32-generator) |
| `demand_array` | Demand | [§3.3](#33-demand) |
| `line_array` | Line | [§3.4](#34-line) |
| `battery_array` | Battery | [§3.5](#35-battery) |
| `capacitor_array` | Capacitor | [Capacitor banks](#capacitor-banks-capacitor_array-lindistflow) |
| `converter_array` | Converter | [§3.6](#36-converter) |
| `junction_array` | Junction | [§3.7](#37-junction) |
| `waterway_array` | Waterway | [§3.8](#38-waterway) |
| `reservoir_array` | Reservoir | [§3.9](#39-reservoir) |
| `turbine_array` | Turbine | [§3.10](#310-turbine) |
| `flow_array` | Flow | [§3.11](#311-flow-inflow) |
| `reservoir_seepage_array` | ReservoirSeepage | [§3.12](#312-reservoir-seepage-formerly-filtration) |
| `reservoir_production_factor_array` | ReservoirProductionFactor | [§3.13](#313-reservoir-production-factor) |
| `reservoir_discharge_limit_array` | ReservoirDischargeLimit | [§3.14](#314-reservoir-discharge-limit) |
| `generator_profile_array` | GeneratorProfile | [§3.15](#315-generator-profile) |
| `demand_profile_array` | DemandProfile | [§3.16](#316-demand-profile) |
| `capacity_profile_array` | CapacityProfile | [Capacity Profile](#capacity-profile-capacity_profile_array) |
| `reserve_zone_array` | ReserveZone | [§3.17](#317-reserve-zone) |
| `reserve_provision_array` | ReserveProvision | [§3.18](#318-reserve-provision) |
| `reserve_market_array` | ReserveMarket | [§3.36](#336-reserve-market) (day-ahead reserve auction: offer book, caps, settlement; guide: [Reserve Market](reserve-market.md)) |
| `inertia_zone_array` | InertiaZone | [§3.18](#318-bis-inertia-zone-commitment-dependent-requirement) |
| `user_constraint_array` | UserConstraint | [§3.19](#319-user-constraint) |
| `flow_right_array` | FlowRight | [§3.20](#320-flow-right) |
| `volume_right_array` | VolumeRight | [§3.21](#321-volume-right) |
| `user_param_array` | UserParam | [§3.22](#322-user-parameter) |
| `commitment_array` | Commitment | [§3.23](#323-commitment) |
| `simple_commitment_array` | Commitment (deprecated alias) | [§3.23](#323-commitment) |
| `emission_array` | Emission | [§3.25](#325-emissions) |
| `emission_zone_array` | EmissionZone | [§3.25](#325-emissions) |
| `emission_source_array` | EmissionSource | [§3.25](#325-emissions) |
| `allowance_pool_array` | AllowancePool | [§3.25](#325-emissions) |
| `future_cost_array` | FutureCost | [§3.26](#326-future-cost) |
| `gas_node_array`, `gas_supply_array`, `gas_demand_array`, `gas_pipe_array`, `gas_compressor_array`, `gas_turbine_array` | Gas network | [§3.27](#327-gas-network) |
| `hydrogen_node_array`, `hydrogen_storage_array`, `hydrogen_demand_array`, `ammonia_node_array`, `ammonia_storage_array`, `thermal_node_array`, `thermal_storage_array`, `carrier_converter_array` | Multi-carrier | [§3.28](#328-multi-carrier-nodes-and-storage-hydrogen-ammonia-thermal) |
| `fuel_array` | Fuel | [§3.29](#329-fuel) |
| `plant_array` | Plant | [§3.30](#330-plant) |
| `line_commitment_array` | LineCommitment | [§3.31](#331-line-commitment) |
| `inertia_provision_array` | InertiaProvision | [§3.32](#332-inertia-provision) |
| `pump_array` | Pump | [§3.33](#333-pump) |
| `decision_variable_array`, `user_model_array` | DecisionVariable, UserModel | [§3.34](#334-decision-variables-and-user-models) |
| `lng_terminal_array` | LngTerminal | [§3.35](#335-lng-terminal) |
| `contingency_array` | Contingency | [§3.37](#337-contingency) |

### 3.1 Bus

An electrical bus (node) in the network.

| Field             | Type    | Units | Required | Description |
|-------------------|---------|-------|----------|-------------|
| `uid`             | integer | —     | Yes      | Unique identifier |
| `name`            | string  | —     | Yes      | Bus name |
| `active`          | boolean | —     | No       | Whether the bus is active |
| `voltage`         | number  | kV    | No       | Nominal voltage level |
| `reference_theta` | number  | rad   | No       | Fixed voltage angle (reference bus: set to 0) |
| `use_kirchhoff`   | boolean | —     | No       | Override global Kirchhoff setting for this bus |
| `vmin_pu` / `vmax_pu` | number | p.u. | No | LinDistFlow voltage limits (unset = none) |
| `reference_voltage` | number | p.u. | No | LinDistFlow fixed voltage of the slack bus (1.0 when only `reference_theta` is set) |
| `shunt_q` | number | MVAr | No | LinDistFlow shunt injection at 1 p.u. (`shunt_q·V²`; capacitive > 0: line charging, capacitor banks) |
| `network_model` | string | — | No | Mixed per-zone model (`ldf_voltage_max` set): `"dc"` or `"lindistflow"` for this bus, overriding the voltage threshold |
| `ldf_radial` | boolean | — | No | Radial-zone membership for `ldf_radiality` (default true).  `false` marks a bus of a meshed sector: lines between two meshed buses carry no radiality rows, and a meshed bus is a root of the radial feeders hanging from it |

#### Capacitor banks (`capacitor_array`, LinDistFlow)

A shunt capacitor bank with switching steps and investment.  It adds
reactive power to the bus balance under `network_model = "lindistflow"`
and nothing to the DC model.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid`, `name`, `active` | | | Yes / Yes / No | As for every element |
| `bus` | integer\|string | — | Yes | Bus of the bank |
| `q_step` | number | MVAr | No | One switching step at 1 p.u. (default: the whole bank); **negative = a shunt reactor** (the bank size stays positive, `capacity = n · \|q_step\|`) |
| `vmin_pu` / `vmax_pu` | number | p.u. | No | Voltage band of the AC check: a switched bank adds / removes steps to keep its bus inside it (`ac_check_shunt_control`); the LP ignores it |
| `switched` | boolean | — | No | `true`: the steps in service are chosen per block; `false` (default): every installed step is always in service |
| `integer_steps` | boolean | — | No | Integer steps in service for a switched bank (default `true`) |
| `capacity`, `expcap`, `expmod`, `capmax`, `annual_capcost`, `annual_derating`, `integer_expmod` | | MVAr, $/MVAr-yr | No | Bank size and its expansion, as for a generator |

The injection of `n` steps is `n · q_step · vmin_pu²` of the bus (the
physical `n · q_step · |V|²` at the lowest allowed voltage), so the LP
never counts on more support than the bank gives at the far end.
`ldf_vsq` (number\|array\|string, p.u.², optional) replaces
`vmin_pu²` by a given squared voltage per stage / block: the AC
correction of the sequential LP (`ldf_ac_check = "slp"` sets it in
process; `gtopt2opendss slp` writes it).

### 3.2 Generator

A generation unit connected to a bus.

| Field              | Type                | Units        | Required | Description |
|--------------------|---------------------|--------------|----------|-------------|
| `uid`              | integer             | —            | Yes      | Unique identifier |
| `name`             | string              | —            | Yes      | Generator name |
| `bus`              | integer\|string     | —            | Yes      | Connected bus UID or name |
| `active`           | boolean             | —            | No       | Whether the generator is active |
| `pmin`             | number\|array\|string| MW          | No       | Minimum active power output |
| `pmin_fcost`       | number\|array\|string| $/MWh       | No       | Makes `pmin` soft: `generation + unserved ≥ pmin`, the slack priced at this cost (unset = hard `pmin`) |
| `pmax`             | number\|array\|string| MW          | No       | Maximum active power output |
| `gcost`            | number\|array\|string| $/MWh       | No       | Variable generation cost per (stage, block), optionally per scenario: scalar, `[stage][block]` array, `[scenario][stage][block]` array, or file (see [scenario-indexed `gcost`](#321-scenario-indexed-gcost)) |
| `lossfactor`       | number\|array\|string| p.u.        | No       | Network loss factor |
| `capacity`         | number\|array\|string| MW          | No       | Installed capacity |
| `expcap`           | number\|array\|string| MW          | No       | Capacity added per expansion module |
| `expmod`           | number\|array\|string| —           | No       | Maximum number of expansion modules |
| `capmax`           | number\|array\|string| MW          | No       | Absolute maximum capacity |
| `annual_capcost`   | number\|array\|string| $/MW-year   | No       | Annualized investment cost |
| `annual_derating`  | number\|array\|string| p.u./year   | No       | Annual capacity derating factor |
| `integer_expmod`   | boolean             | —            | No       | Build whole expansion modules only (integer `expmod`, MIP) |
| `fuel`             | integer\|string     | —            | No       | Fuel element (uid or name): the fuel cost `Fuel.price × heat_rate` is added to `gcost`, and fuel emissions / offtake are counted. See [Fuel](#329-fuel) |
| `fuel_per_block`   | integer\|array\|string| —        | No       | Per-(stage, block) override of `fuel` by Fuel uid; cells with `0` (or an unknown uid) fall back to `fuel` |
| `heat_rate`        | number\|array\|string| fuel unit/MWh | No    | Heat-rate slope; exclusive with `heat_rate_segments` |
| `pmax_segments` / `heat_rate_segments` | number[] | MW, fuel unit/MWh | No | Piecewise-linear convex heat rate: cumulative MW breakpoints and the slope of each segment (segment k covers [P̄ₖ₋₁, P̄ₖ], P̄₀ = `pmin`). Exclusive with `heat_rate` |
| `overnight_capcost` | number\|array\|string| $/MW | No | Overnight investment cost, used only when `annual_capcost` is unset: the LP charges `overnight_capcost × CRF(wacc, economic_life)` per MW-year ([investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)) |
| `economic_life`    | number\|array\|string| years       | No       | Life of the annuity of `overnight_capcost` (unset: perpetuity, CRF = `wacc`) |
| `wacc`             | number\|array\|string| p.u./year   | No       | Private discount rate of THIS candidate's annuity (WACC / hurdle rate). Unset: the social `annual_discount_rate`. The stage discount factors always use the social rate |
| `fixed_om_cost`    | number\|array\|string| $/MW-year   | No       | Fixed O&M of the expansion capacity, charged on the capacity built next to the annuity, with the same stage discounting; unset = none ([investment economics](methods/investment-economics.md#73-gtopt-support)) |
| `emission_rate`  | number\|array\|string| tCO₂/MWh   | No       | **Legacy** CO₂ emission rate (scalar only), folded into a `co2` `EmissionSource`. Prefer `emissions` or `emission_source_array`; see [Emissions](#325-emissions) |
| `emissions`      | array                | —            | No       | Inline `EmissionSource` rows (`zone`, `emission`, `rate`, `upstream_rate`) for this generator |
| `emission_captures` | array             | —            | No       | CCS per pollutant: `emission`, capture fraction `rate` [p.u.], `cost` [$/t captured] |
| `qmin` / `qmax` | number | MVAr | No | LinDistFlow reactive output range (makes Q a variable) |
| `power_factor` | number | p.u. | No | LinDistFlow fixed signed power factor `Q = sign·tan(acos\|pf\|)·P` (negative = absorbing); ignored with `qmin`/`qmax` |
| `vset` | number | p.u. | No | AC voltage set-point: the unit's bus is a PV bus in the AC check (Q within `qmin`/`qmax`, else `±√(smax² − P²)`); with `ldf_use_vset` LinDistFlow fixes `w = vset²` |
| `smax` | number | MVA | No | Apparent-power capability: the AC check's Q range without `qmin`/`qmax`; with `ldf_use_smax` a LinDistFlow (P, Q) polygon |
| `vmin_pu` / `vmax_pu` | number | p.u. | No | Terminal voltage limits, reported by the AC check |
| `q_capability_pu` | number | p.u. | No | LinDistFlow inverter reactive capability `\|Q\| ≤ q·C`, `C` = capacity (installed plus the expansion column, so it scales with what is built). Makes Q a variable |
| `s_rating_pu` | number | p.u. | No | LinDistFlow inverter apparent-power rating `√(P²+Q²) ≤ s·C`, as the `mva_polygon_sides`-gon (8 when that option is < 3). With only `power_factor` set, Q stays `ratio·P` and the polygon caps P |
| `volt_var` | object | — | No | LinDistFlow volt-var droop `{v_ref, slope, deadband}`: `Q = −slope·C·d`, `d = (w − v_ref²)/(2·v_ref) ≈ \|V\| − v_ref`; `slope` in p.u. of capacity per p.u. voltage; `deadband` (> 0) adds two binaries per block. Needs a fixed `capacity` (no expansion). The capability bounds still apply: choose `slope` so the droop saturates at or beyond the voltage limits ([formulation](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)) |
| `initial_generation` | number           | MW           | No       | Dispatch at `t = 0⁻` (PLEXOS *Initial Generation*). Value of `generation_prev` at the first block of the horizon, so ramp user constraints `gen − gen_prev ≤ R` see the real starting point. Also the native `Commitment` ramp `p_prev` there when `initial_power` is unset. Never applied past the horizon start. Unset → 0 (cold start) |
| `cogen_mode`       | string              | —            | No       | Cogeneration tag: `"dispatched"` or `"must_run"` (unset = not a cogeneration unit) |
| `outage_fraction` | number\|array\|string | p.u. | No | Maintenance outage schedule f ∈ [0, 1] per (stage, block): `pmin`, `pmax` and the expansion capacity row scale by `1 − f` (for a monthly block, `f = d/D` days out). Reserve reaction: `model_options.outage_reserve_mode`. Written back as `Generator/outage_fraction`. Unset = no outage |
| `uini`             | number              | —            | No       | Units online at t = 0 (informational, written by `plexos2gtopt`; commitment state comes from `Commitment.initial_status`) |

> **Note:** Fields that accept `number|array|string` can be a numeric constant,
> an inline array (indexed by `[stage][block]`), or a filename referencing an
> external Parquet/CSV file in `input_directory/Generator/`.

#### 3.2.1 Scenario-indexed `gcost`

`gcost` keeps every per-(stage, block) form and may also vary by
scenario, e.g. to model a scenario fuel price in a stochastic expansion
plan:

| Form | Example | Meaning |
|------|---------|---------|
| scalar | `"gcost": 30` | same cost everywhere |
| 2-D array | `"gcost": [[30, 32], [35, 35]]` | `[stage][block]`, same for every scenario |
| 3-D array | `"gcost": [[[30, 32]], [[45, 48]]]` | `[scenario][stage][block]` |
| file | `"gcost": "gcost"` | long table `Generator/gcost.{parquet,csv}` with columns `[scenario,] stage, block, uid, value`; without a `scenario` column the values hold for every scenario |

The 3-D array must have one row per entry of `scenario_array` (in that
order), one per stage, and the stage's block count; validation rejects
any other shape, and an array that mixes numbers and arrays at the same
depth is a parse error.  Scalar, 2-D and scenario-free file inputs build
exactly the LP they built before.  The scenario probability weights the
cost in the objective as for every other cost, so the expected cost is
optimised.  With one scene per scenario (SDDP, cascade) each scene LP
reads its own scenario's row.  The PAMPL parameter `generator("g").gcost`
returns the value of the constraint's scenario.  `vom_cost_sol` /
`srmc_sol` are written per scenario.

### 3.3 Demand

An electrical demand (load) connected to a bus.

| Field              | Type                | Units        | Required | Description |
|--------------------|---------------------|--------------|----------|-------------|
| `uid`              | integer             | —            | Yes      | Unique identifier |
| `name`             | string              | —            | Yes      | Demand name |
| `bus`              | integer\|string     | —            | Yes      | Connected bus UID or name |
| `active`           | boolean             | —            | No       | Whether the demand is active |
| `lmax`             | number\|array\|string| MW          | No       | Maximum served load |
| `lmin`             | number\|array\|string| MW          | No       | Minimum served load per (stage, block) |
| `lossfactor`       | number\|array\|string| p.u.        | No       | Network loss factor |
| `fcost`            | number\|array\|string| $/MWh       | No       | Demand curtailment cost; falls back to `model_options.demand_fail_cost` (default 1000). `0` = freely dispatchable load |
| `fail_segments`    | array of objects    | —            | No       | Stepwise curtailment (VoLL) curve `[{fraction, cost}, …]`; overrides `fcost` (see below) |
| `forced`           | boolean             | —            | No       | When `true`, load is fixed at `lmax` (hard, non-sheddable demand; no curtailment) |
| `emin`             | number\|array\|string| MWh         | No       | Minimum energy that must be served per stage |
| `ecost`            | number\|array\|string| $/MWh       | No       | Energy-shortage cost |
| `emin_period`      | string              | —            | No       | `"stage"` or `"day"`: `emin` applies to the SERVED load, `Σ Δt·load = emin` per stage, or per calendar day (`emin` in MWh/day; 24 h windows of the real block hours, a partial last day pro rata). Hard unless `ecost` is set (then a shortfall column `eshort` priced at `ecost`). Use `fcost: 0` for a flexible load (a managed EV fleet: `lmax` = plugged × charger power). Unset = the legacy stage-level extra load `lman` |
| `capacity`         | number\|array\|string| MW          | No       | Installed capacity |
| `expcap`           | number\|array\|string| MW          | No       | Capacity added per expansion module |
| `expmod`           | number\|array\|string| —           | No       | Maximum number of expansion modules |
| `capmax`           | number\|array\|string| MW          | No       | Absolute maximum capacity |
| `annual_capcost`   | number\|array\|string| $/MW-year   | No       | Annualized investment cost |
| `overnight_capcost` | number\|array\|string| $/MW | No | Overnight investment cost of an expandable demand (e.g. a desalination plant), used only when `annual_capcost` is unset: the LP charges `overnight_capcost × CRF(wacc, economic_life)` per MW-year ([investment economics](methods/investment-economics.md#9-demand-side-and-public-projects)) |
| `economic_life`    | number\|array\|string| years       | No       | Life of the annuity of `overnight_capcost` (unset: perpetuity, CRF = `wacc`) |
| `wacc`             | number\|array\|string| p.u./year   | No       | Rate of the annuity; unset = `simulation.annual_discount_rate` (a public project at the social rate) |
| `fixed_om_cost`    | number\|array\|string| $/MW-year   | No       | Fixed O&M of the expansion capacity, charged on the capacity built next to the annuity, with the same stage discounting; unset = none ([investment economics](methods/investment-economics.md#73-gtopt-support)) |
| `power_factor` | number | p.u. | No | LinDistFlow signed power factor of the served load (negative = leading); unset = unity |
| `qload` | number\|array\|string | MVAr | No | Reactive load at full `lmax` per (stage, block), scaled by the served share `load/lmax`; overrides `power_factor` (LinDistFlow and the AC check) |
| `sink_price` | number\|array\|string | $/MWh | No | Optional sink: the served load is a free variable in [`lmin`, `lmax`] worth `sink_price` per MWh (negative = a cost), with no failure variable, so unused `lmax` never appears in `fail_sol`; `fcost`, `fail_segments` and `demand_fail_cost` do not apply.  E.g. a feeder's export through the substation |
| `annual_derating`  | number\|array\|string| p.u./year   | No       | Annual capacity derating factor |
| `integer_expmod`   | boolean             | —            | No       | Build whole expansion modules only (integer `expmod`, MIP) |

#### Stepwise failure curve (`fail_segments`)

`fail_segments` is an ordered list of curtailment segments.  Each object
has `fraction` (share of the block demand `lmax`, `0 < fraction ≤ 1`) and
`cost` ($/MWh; scalar, per-stage array, or a filename under
`input_directory/Demand/`).  Only the last segment may omit `fraction`:
it is then open and covers the residual `1 − Σ fraction`.  When every
fraction is explicit and they sum to less than 1, the uncovered remainder
is firm load (it cannot be curtailed — PLP `FALLA_*` semantics).

```json
{"uid": 1, "name": "d1", "bus": "b1", "lmax": 120,
 "fail_segments": [
   {"fraction": 0.05, "cost": 492.4},
   {"fraction": 0.05, "cost": 541.7},
   {"fraction": 0.10, "cost": 648.6},
   {"cost": 742.1}]}
```

Costs should be non-decreasing (a warning is issued otherwise).  The LP
adds one served-load column per segment (no extra rows); a single
segment is identical to `fcost`.  Precedence: `forced` > `fail_segments`
> `fcost` > `model_options.demand_fail_segments` >
`model_options.demand_fail_cost`.  Outputs: `Demand/fail_sol` (total)
plus `Demand/fail_seg<k>_sol` per segment (K ≥ 2).  User constraints can
reference `demand('d1').fail` (total curtailment) and
`demand('d1').load`.  A demand with K ≥ 2 segments cannot be the charge
demand of a `Converter` nor carry a `DemandProfile` / demand
`CapacityProfile`.

### 3.4 Line

A transmission line connecting two buses.

| Field              | Type                | Units        | Required | Description |
|--------------------|---------------------|--------------|----------|-------------|
| `uid`              | integer             | —            | Yes      | Unique identifier |
| `name`             | string              | —            | Yes      | Line name |
| `bus_a`            | integer\|string     | —            | Yes      | Sending-end (from) bus |
| `bus_b`            | integer\|string     | —            | Yes      | Receiving-end (to) bus |
| `active`           | boolean             | —            | No       | Whether the line is active |
| `voltage`          | number\|array\|string| kV          | No       | Nominal voltage level. Omit or set to 1.0 for per-unit mode |
| `resistance`       | number\|array\|string| Ω (p.u.)    | No       | Series resistance. Use Ω when voltage is in kV; p.u. when voltage is omitted |
| `reactance`        | number\|array\|string| Ω (p.u.)    | No       | Series reactance (DC power flow). Use Ω when voltage is in kV; p.u. when voltage is omitted. Susceptance: $B = V^2 / X$. Omit for a DC/HVDC link (no KVL). `0` or `\|X/V²\|` below `dc_line_reactance_threshold` is a zero-impedance tie forcing equal bus angles (unless `tiny_reactance_mode = "dc"`) |
| `lossfactor`       | number\|array\|string| p.u.        | No       | Lumped loss factor |
| `line_losses_mode` | string              | —            | No       | Loss model of this line (`none`, `linear`, `piecewise`, `bidirectional`, `adaptive`, `dynamic`, `piecewise_direct`, `tangent_signed_flow`); unset inherits `model_options.line_losses_mode` |
| `loss_segments`    | integer             | —            | No       | Piecewise-linear segments of the quadratic loss curve; unset inherits `model_options.loss_segments` (4) Unit depends on the mode: under `tangent_signed_flow` K counts pieces in total over the signed range, K = 8 (4 per direction); under `piecewise` / `bidirectional` / `adaptive` it counts segments **per direction**. |
| `loss_pwl_layout`  | string              | —            | No       | Segment layout of the loss approximation: `uniform` (default), `equal_error`, `tangent`, `midpoint` |
| `loss_allocation_mode` | string          | —            | No       | Bus that carries the loss: `receiver` (default), `sender`, or `split` (half at each end) |
| `loss_envelope`    | number\|array\|string| MW          | No       | Flow range over which the loss segments are spread (e.g. the original rating when `tmax` is lifted). Unset = `max(tmax_ab, tmax_ba)`. It never caps the flow: between `loss_envelope` and `tmax` losses stay quadratic and are priced by `loss_overflow_cost` |
| `loss_secant_segments` | integer         | —            | No       | `tangent_signed_flow` only: secant segments of the loss chord (default 1); unset inherits `model_options.loss_secant_segments` |
| `loss_use_sos2`    | boolean             | —            | No       | `tangent_signed_flow` only: SOS2 fill order on the secant segments (needs native SOS2 — CPLEX, Gurobi, SCIP — or `model_options.sos2_fallback: binary`; default `false`) |
| `use_line_losses`  | boolean             | —            | No       | **Deprecated** — use `line_losses_mode` (`false` = `none`, and wins over the line's `line_losses_mode`) |
| `loss_cost_eps`    | number              | $/MWh        | No       | Per-line price on the line-loss columns; overrides `model_options.loss_cost_eps` (default 0.1). Set ≥ ½·\|π_a + π_b\| on corridors where the end-bus prices can sum negative to block loss arbitrage; `0` disables. Inert for `none`/`linear`/`piecewise_direct` |
| `loss_flow_abs_cost` | number            | $/MWh        | No       | Per-line `tangent_signed_flow` abs-flow pin; overrides `model_options.loss_flow_abs_cost` (default 0.001). Only when the line's `loss_cost_eps > 0`; `0` disables |
| `loss_overflow_cost` | number            | $/MWh        | No       | Per-line overflow-tier price; overrides `model_options.loss_overflow_cost` (default: the case's `demand_fail_cost`). Charged per MWh of loss carried between `loss_envelope` and `tmax`; `0` disables. Inert when `tmax ≤ loss_envelope` |
| `line_thermal_limit_mode` | string       | —            | No       | How the thermal limit treats losses: `flow` (flow variable only), `sending` (sending-end power `f + a·ℓ`, `a` = sending-bus loss share of `loss_allocation_mode`) or `full` (`f + ℓ ≤ tmax`). Also folded into the capacity rows of expandable lines. Unset inherits `model_options.line_thermal_limit_mode` |
| `line_losses_pwl` | string       | —            | No       | PWL shape of the `tangent_signed_flow` loss rows: `tangent` (outer approximation, underestimates by at most `c·(F/K)²`) \| `secant` (inner approximation, overestimates by at most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating) \| `centered` (the secant rows shifted down by `c·w²/8`, `w = F/m`; error ±`c·F²/(8m²)` equi-oscillating, exact at 0 via `ℓ ≥ 0`, under by `c·w²/8` at the rating; same rows as `secant`; targets `c·f²`, which on IEEE 118 / 300 is 0.91–0.95× the AC loss); secant rows `ℓ ≥ c·(x_{j−1}+x_j)·v − c·x_{j−1}·x_j`, `x_j = j·F/m`, m = ⌈K/2⌉ per direction. All are stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen PWL. Deprecated alias: `line_losses_lower_bound`. K = `loss_segments` counts pieces over the whole signed range (K = 8 (4 per direction)). Unset inherits `model_options.line_losses_pwl` |
| `line_losses_tangent_points` | string       | —            | No       | `tangent_signed_flow` tangent points (only with `line_losses_pwl = tangent`), m = ⌈K/2⌉ per direction: `midpoint` (`F·(2k−K−1)/K`), `rating` (`±j·F/m`, exact at 0 via `ℓ ≥ 0` and at F, error `c·(F/2m)²`), `minimax` (`±j·F/(m+½)`, equi-oscillating error `c·F²/(2m+1)²`). Unset inherits `model_options.line_losses_tangent_points` |
| `flow_direction`   | string              | —            | No       | Allowed flow direction: `both` (default), `ab` / `ba` (one-way: the reverse flow, loss and segment columns are not built; the reverse `tmax` is ignored) or `auto` (apply the radial certificate of `model_options.line_direction_mode = structural` to this line even when the global mode is `off`). An explicit `ab`/`ba` is a modelling decision: it is applied as given, even on a meshed line |
| `type`             | string              | —            | No       | Element type tag; use `"transformer"` for transformers |
| `tap_ratio`        | number\|array\|string| p.u.        | No       | Off-nominal tap ratio τ (default 1.0). A tap-changing transformer with τ ≠ 1 has effective susceptance $B/\tau$. Supports per-stage schedule. |
| `phase_shift_deg`  | number\|array\|string| degrees     | No       | Phase-shift angle φ in degrees (default 0). Models a Phase-Shifting Transformer (PST); shifts the Kirchhoff constraint RHS by $-\sigma_\theta \cdot \phi_{\text{rad}}$. |
| `tap_ratio_min` / `tap_ratio_max` | number | p.u. | No | LinDistFlow optimised (continuous) tap range $[\underline{t},\overline{t}]$; one side unset → `tap_ratio`; ignored by the DC model ([§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)) |
| `tap_steps` | integer | — | No | LinDistFlow discrete taps: `tap_steps + 1` evenly spaced positions of the tap range, one binary each (unset / 0 = continuous) |
| `replaces` | integer\|string | — | No | LinDistFlow replacement alternative: this candidate (capacity 0, expansion modules) replaces the named existing line when built (reconductoring, a regulator); the alternatives of one line are mutually exclusive. The replaced line needs a finite rating and must come earlier in `line_array` |
| `switchable` | boolean | — | No | LinDistFlow reconfiguration: a binary status per stage opens or closes this existing, rated, non-expandable line (see `ldf_radiality`) |
| `ldf_v0_pu` | number | p.u. | No | LinDistFlow loop rows: voltage magnitude of the linearisation point of the angle drop `(x·P − r·Q)/(V²·v0²)` (default 1; e.g. the previous successive-LP iterate) |
| `ldf_drop_offset` | number\|array\|string | p.u.² | No | LinDistFlow AC term: added to the far-end w of the drop row, `w_b = w_a/t² − 2(rP+xQ)/V² + offset` (the full-DistFlow `\|z\|²ℓ/V²`, negative when power flows B→A) |
| `ldf_ploss_a` / `ldf_ploss_b` | number\|array\|string | MW | No | LinDistFlow AC term: constant active loss withdrawn at bus A / B (scaled by α on a candidate) |
| `ldf_qloss_a` / `ldf_qloss_b` | number\|array\|string | MVAr | No | LinDistFlow AC term: constant reactive loss withdrawn at bus A / B |
| `shunt_q` | number | MVAr | No | Total line charging `B·V²` at nominal voltage, half at each end (π model). AC check: the branch `b`; LinDistFlow: `+(shunt_q/2)·w` in the reactive balance of each end (existing, non-switchable lines) |
| `smax` | number | MVA | No | Apparent-power rating, separate from the MW `tmax_*`: the AC check's overload limit (without it `max(tmax_ab, tmax_ba)` as MVA, flagged as a fallback); with `ldf_use_smax` the LinDistFlow MVA polygon radius |
| `angle_max_deg` | number | deg | No | Max voltage-angle difference \|θ_a − θ_b\| of the corridor (MATPOWER `ANGMAX`): the DC model caps the flow at V²·δ/(x·tap) MW in both directions, reported as the `security` limit part (`securityp_dual` / `securityn_dual`); its dual prices parallel capacity.  Unset or ≤ 0: no limit |
| `ldf_rating_factor` | number\|array\|string | p.u. | No | LinDistFlow per-block thermal derate of the MVA rating: the polygon becomes `S ≤ factor_b · C` (the capacity column of an expandable line, so the derate follows the installed capacity; else the flow limit). Ambient-temperature derating in warming scenarios. A DLR (`dlr`) rating also caps the polygon per block. Default 1 |
| `tmax_ab`          | number\|array\|string| MW          | No       | Max flow in A→B direction |
| `tmax_ba`          | number\|array\|string| MW          | No       | Max flow in B→A direction |
| `max_flow`, `min_flow` | number\|array\|string | MW | No | PLEXOS `Max Flow` / `Min Flow`: aliases of `tmax_ab` and `-tmax_ba` (`min_flow` is **signed**, ≤ 0). Give either the alias or `tmax_*`, not both. Never replaced by a DLR rating. See [Line limits](#line-limits) |
| `max_rating`, `min_rating` | number\|array\|string | MW | No | PLEXOS `Max Rating` / `Min Rating` (normal rating; `min_rating` signed, ≤ 0). The limit is `min` with every other set field |
| `overload_max_rating`, `overload_min_rating` | number\|array\|string | MW | No | PLEXOS `Overload Max/Min Rating` (emergency rating; min signed). The hard cap when `overload_penalty` / `limit_penalty` > 0 in the block, with the normal rating as the priced threshold; unused otherwise |
| `outage_max_rating`, `outage_min_rating` | number\|array\|string | MW | No | PLEXOS `Outage Max/Min Rating` (min signed): the rating in blocks with `units_out > 0` (maintenance derate); never replaced by a DLR rating |
| `units_out` | number\|array\|string | — | No | PLEXOS `Units Out`: `> 0` applies `outage_*_rating` in that block |
| `limit_penalty` | number\|array\|string | $/MWh | No | PLEXOS `Limit Penalty`: alias of `overload_penalty` (give one) |
| `conductor_rating_ab`, `conductor_rating_ba` | number\|array\|string | MW | No | Conductor (thermal) rating per direction; a `dlr` rating replaces it by default |
| `equipment_rating_ab`, `equipment_rating_ba` | number\|array\|string | MW | No | Series-equipment rating per direction (current transformers/TTCC, series capacitors/CCSS, wave traps, breakers); never weather-scaled |
| `security_limit_ab`, `security_limit_ba` | number\|array\|string | MW | No | Security / operational limit per direction (voltage or angle stability, N-1 transfer limits); never weather-scaled |
| `ste_rating_ab`, `ste_rating_ba` | number\|array\|string | MW | No | Short-term emergency rating: the post-contingency limit of `contingency_rating = ste` (default); never limits the base case |
| `lte_rating_ab`, `lte_rating_ba` | number\|array\|string | MW | No | Long-term emergency rating: the post-contingency limit of `lte`, and the fallback of `ste` |
| `monitored` | boolean | — | No | `false`: the contingency check never limits this line's post-contingency flow (default: monitored when a finite limit exists) |
| `tmax_normal_ab`   | number\|array\|string| MW          | No       | Soft (normal) A→B threshold. With `overload_penalty > 0`, flow above it (up to `tmax_ab`) pays the penalty; ignored when unset or `≥ tmax_ab` |
| `tmax_normal_ba`   | number\|array\|string| MW          | No       | Soft (normal) B→A threshold (same semantics as `tmax_normal_ab`) |
| `overload_penalty` | number\|array\|string| $/MWh       | No       | Price per MWh of flow above `tmax_normal_*` (per-(stage, block), weighted by block duration like any energy cost). `0` / unset: no overload columns |
| `overload_slack_bound` | string          | —            | No       | Upper bound of the overload slack: `thermal` (default: `min(hard − normal, max_overload_ratio × normal)` — on DLR lines the IEEE 738 emergency minus normal rating; ratio alone without a finite hard cap), `ratio` (`max_overload_ratio × normal`) or `unbounded`. Unset inherits `model_options.overload_slack_bound` |
| `max_overload_ratio` | number            | —            | No       | Overload headroom as a fraction of the normal threshold (default 1.5: slack ≤ +150 %, flow ≤ 2.5 × normal). Unset inherits `model_options.max_overload_ratio` |
| `in_service`       | integer\|array\|string| —          | No       | Per-(stage, block) in-service flag (PLEXOS `Units`): `0` opens the line for that block — no flow column, loss, balance or KVL contribution. Default: in service |
| `scenario_in_service` | integer\|array\|string| —       | No       | Per-(scenario, stage, block) in-service flag: `0` opens the line in that scenario and block only (same open-circuit semantics as `in_service`; investment stays shared across scenarios). Default: in service. See [formulation §scenario outages](formulation/mathematical-formulation.md#scenario-line-outage) |
| `enforce_level`    | integer             | —            | No       | Legacy PLEXOS `Enforce Limits` (0/1/2). Kept for backward compatibility; a no-op — the flow cap is always enforced (express soft limits with `tmax_normal_*` + `overload_penalty`) |
| `dlr`              | object              | —            | No       | Dynamic line rating through critical spans — see [Dynamic line rating](#dynamic-line-rating-dlr) |
| `tcost`            | number\|array\|string| $/MWh       | No       | Variable transmission cost |
| `capacity`         | number\|array\|string| MW          | No       | Installed transfer capacity. Unset: unbounded on a fixed line; on a line marked for expansion (`expcap`·`expmod` > 0 in some stage) no fixed capacity — the line carries only what it builds, see [Unset capacity on an expansion line](#unset-capacity-on-an-expansion-line) |
| `expcap`           | number\|array\|string| MW          | No       | Capacity added per expansion module |
| `expmod`           | number\|array\|string| —           | No       | Maximum number of expansion modules |
| `capmax`           | number\|array\|string| MW          | No       | Absolute maximum capacity |
| `annual_capcost`   | number\|array\|string| $/MW-year   | No       | Annualized investment cost |
| `annual_derating`  | number\|array\|string| p.u./year   | No       | Annual capacity derating factor |
| `overnight_capcost` | number\|array\|string| $/MW | No | Overnight investment cost, used only when `annual_capcost` is unset: the LP charges `overnight_capcost × CRF(wacc, economic_life)` per MW-year ([investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)) |
| `economic_life`    | number\|array\|string| years       | No       | Life of the annuity of `overnight_capcost` (unset: perpetuity, CRF = `wacc`) |
| `wacc`             | number\|array\|string| p.u./year   | No       | Private discount rate of THIS candidate's annuity (WACC / hurdle rate). Unset: the social `annual_discount_rate`. The stage discount factors always use the social rate |
| `fixed_om_cost`    | number\|array\|string| $/MW-year   | No       | Fixed O&M of the expansion capacity, charged on the capacity built next to the annuity, with the same stage discounting; unset = none ([investment economics](methods/investment-economics.md#73-gtopt-support)) |
| `integer_expmod`   | boolean             | —            | No       | Build whole expansion modules only (integer `expmod`, MIP) |
| `kvl_big_m`        | number              | rad          | No       | Candidate lines under `model_options.candidate_line_kvl_disjunctive`: big-M of the disjunctive KVL row, a bound on \|θ_a − θ_b + φ\| while the line is unbuilt (> 0). Unset: shortest existing-line path `Σ (x_τ·F_max + \|φ\|)`, capped by the angle bounds. See [Candidate lines](#candidate-lines-new-corridors) |

#### Candidate lines (new corridors)

A line with no installed `capacity` (unset or 0) and an expansion
(`expcap` + `expmod`) is a **candidate**: it carries flow only when
built (`|flow| ≤ capainst`).  With the default plain DC voltage law its
KVL row `−θ_a + θ_b + x·f = −φ` still holds when the line is **unbuilt**
(`f = 0`), so the unbuilt corridor ties `θ_a = θ_b` (minus φ) and
distorts both the dispatch and the expansion decision.  Set

```json
"model_options": { "candidate_line_kvl_disjunctive": true }
```

to write the disjunctive form `|−θ_a + θ_b + x·f + φ| ≤ M·(1 − u)`
instead, in both `kirchhoff_mode`s: `u = capainst / C_max` with
continuous modules, a binary `kvlbuild` (`capainst ≤ C_max·u`) with
`integer_expmod` (or with `candidate_line_kvl_indicator = "binary"` also
for continuous modules).  Unbuilt, the end angles are free; built, the voltage
law is exact.  `M` is per line (`kvl_big_m`, else the existing-path
bound).  In an LP (continuous modules) a fractional build relaxes the law
in proportion to the unbuilt fraction — the usual big-M relaxation, a
lower bound of the integer plan: a line built only to the 60 MW its flow
needs keeps 40 % of the big-M slack.  gtopt warns once per case, naming
the continuous candidates that lie in a loop; use `integer_expmod` or
`candidate_line_kvl_indicator = "binary"` for an exact law.  A candidate
may leave `capacity` unset (see below).  Under `cycle_basis` a candidate whose
ends are not joined by firm existing lines (a new bus reached only by
candidates) cannot be relaxed exactly cycle by cycle: gtopt switches the
case to `node_angle` and logs a warning naming the lines.  This
replaces the earlier workaround of a `LineCommitment` tied to
`capainst` by a user constraint.  Example:
[`cases/ieee_24b_tep`](../cases/ieee_24b_tep/README.md); formulation:
[§5.6 Candidate-line KVL](formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors).

#### Unset capacity on an expansion line

An element **marked for expansion** — `expcap`·`expmod` > 0 in some
stage — whose `capacity` is unset has no fixed capacity and no fixed
cap: it has only what its expansion builds, `capainst = expcap·expmod_built`,
bounded by `expcap`·`expmod` (or `capmax`).  Before its first expansion
stage it has nothing (0).  The LP is the same as with `capacity: 0`.
This holds for lines, generators and every other expandable element.
An element **not** marked for expansion keeps the old meaning of an
unset `capacity`: unbounded.  (Before 2026-12 an unset `capacity` on an
expandable element put the `capainst` lower bound at +inf: the LP was
infeasible, so no released case relied on it.)

When the expansion itself has no finite limit (`expmod` or `capmax`
given as an "unlimited" sentinel, ≥ 1e20) and the formulation needs a
finite number for the line — the `C_max` of the disjunctive candidate
KVL, and the flow range `F` that every loss mode spreads its segments,
tangents and chords over — gtopt uses a fallback bound, sets it as the
`capainst` upper bound of that line (a build above it is cut at the
bound), and warns once per line naming the line, the bound, the kV and
the reason:

- `expansion_capacity_bound_mode = "by_voltage"` (default): the
  loadability of one circuit at the line's kV, `3 · SIL(kV)`.  The kV is
  `Line.voltage` when set (> 1; 1.0 is the per-unit convention), else
  the bus voltages; when the two buses differ (a transformer) the lower
  kV.  SIL by voltage class (Kundur, *Power System Stability and
  Control*, 1994, Table 6.1, and `V²/Z_c` with `Z_c ≈ 375–400 Ω` below
  230 kV), linear between the points, `∝ V²` outside them; the multiple 3
  is the short-line (≤ 80 km) end of the St. Clair curve (St. Clair,
  AIEE Trans. PAS 72, 1953; Dunlop, Gutman & Marchenko, IEEE Trans.
  PAS-98, 1979, DOI 10.1109/TPAS.1979.319410), the largest load one
  circuit of the class carries:

  | kV | 66 | 69 | 110 | 115 | 138 | 154 | 220 | 230 | 345 | 500 | 765 |
  |----|----|----|-----|-----|-----|-----|-----|-----|-----|-----|-----|
  | SIL [MW] | 11 | 12 | 31 | 34 | 48 | 60 | 129 | 140 | 425 | 1000 | 2300 |
  | bound 3·SIL [MW] | 33 | 36 | 93 | 102 | 144 | 180 | 387 | 420 | 1275 | 3000 | 6900 |

  With no known kV: `default_expansion_capacity_bound` (5000 MW).
- `"fixed"`: `default_expansion_capacity_bound` for every such line.
- `"off"`: no bound; the candidate KVL keeps its plain equality (with a
  warning) and the loss model has no range — the behaviour before the
  option.

A finite expansion (`expcap`·`expmod` or `capmax` below 1e20) is used
as is: no fallback, no warning.  Set `capmax` (or a finite `expmod`) to
bound a line explicitly.

#### AC validation of the DC dispatch (`ac_check`)

With `model_options.ac_check = "report"` (or `"derate"`) a DC
Kirchhoff case is checked block by block by a full AC power flow at the
LP dispatch ([formulation §5.6 ter](formulation/mathematical-formulation.md#56-ter-ac-validation-of-the-dc-dispatch)).
Every AC field is optional; without them the check runs at flat
set-points (|V| of the slack = `Bus.reference_voltage` or 1, loads at
unity power factor).  The AC data:

| Element | Fields used |
|---------|-------------|
| Line | `resistance`, `reactance` [Ω, or p.u. on `ac_check_base_mva` without `voltage`], `voltage` [kV], `shunt_q`, `smax`, `tap_ratio`, `phase_shift_deg`, `active` / status; a line without reactance is a DC link (an injection pair) |
| Generator | `vset` (PV), `qmin` / `qmax` or `smax` (Q range), `power_factor` (PQ units), `vmin_pu` / `vmax_pu` |
| Demand | `qload` or `power_factor` |
| Bus | `shunt_q`, `vmin_pu` / `vmax_pu`, `reference_theta` (the slack) |
| Capacitor | `q_step` (negative = reactor), `switched`, `vmin_pu` / `vmax_pu` |

**Built candidates (fixed-X semantics).**  A line is in the AC network
of a block when its installed capacity (fixed, or the capacity column
of the stage) is above 1e-6 MW, and it enters with its own `reactance`
/ `resistance` / `shunt_q`, whatever the capacity: as in the DC
Kirchhoff rows, expansion modules raise the rating of the corridor, not
its admittance.  A corridor that adds a second identical circuit is
therefore modelled by the DC LP and by the AC check with the impedance
of one circuit (and twice the rating); model parallel circuits that
change the impedance as separate lines.

Transformer taps are on the from side (`bus_a`); a to-side tap `t` is
entered as `1/t` with the impedance scaled by `t²`.  Series capacitors
are lines with a negative `reactance`.

Outputs, per (scene, phase), in `output_directory`:

- `Bus/vac_sol`, `Bus/thetaac_sol`, `Line/iac_sol` [kA],
  `Line/lossac_sol` [MW], `Line/sac_sol` [MVA, the larger end];
- `ac_check_blocks_s<scene>_p<phase>.csv`: per block convergence,
  iterations, islands, V min/max (bus), voltage breaches, AC and DC
  losses, overloads (and fallback-rated ones), the worst loading,
  slack MW / MVAr, Q-limit switches, units beyond `pmin`/`pmax`, time;
- `ac_check_lines_*.csv`: each MVA overload (S, rating, `rating_from_tmax`);
- `ac_check_units_*.csv`: the slack share of each unit (flagged
  `beyond_pmin_pmax`) and each Q-limit hit;
- `ac_check_s*_p*.csv`: the `derate` iterations and the horizon summary.

#### Line limits

Every limit field is **optional**. An unset field gives no limit; it is
never read as 0. In each block and direction the line limit is the **min
over the fields that are set**. With none set, the line is bounded only by
`capacity` (unbounded without one), as before.

- **Directions.** An unset B→A field does **not** copy the A→B value; this
  is the same convention as `tmax_ba`. Set both directions when the limit
  is symmetric.
- **Signs (PLEXOS).** `min_flow`, `min_rating`, `overload_min_rating` and
  `outage_min_rating` are signed, as in PLEXOS: `min_rating = -490` limits
  the B→A flow to 490 MW. Validation rejects a positive `min_*` value and a
  negative `max_*` value. The `_ab` / `_ba` fields are magnitudes (≥ 0).
- **Unset cells.** In a schedule, a NaN cell (or a missing value in a
  file) means "unset in this block". An explicit `0` is a real limit of
  0 MW.

**PLEXOS ↔ gtopt.**

| PLEXOS (Line / Transformer) | gtopt field | Notes |
|-----------------------------|-------------|-------|
| Max Flow / Min Flow | `max_flow` / `min_flow` | Aliases of `tmax_ab` / `-tmax_ba` |
| Max Rating / Min Rating (Transformer: Rating) | `max_rating` / `min_rating` | Normal rating |
| Overload Max Rating / Overload Min Rating (Transformer: Overload Rating) | `overload_max_rating` / `overload_min_rating` | Emergency rating, used when the band is priced |
| Outage Max Rating / Outage Min Rating | `outage_max_rating` / `outage_min_rating` | Applies where `units_out > 0` |
| Units Out | `units_out` | Maintenance flag per block |
| Limit Penalty | `limit_penalty` | Alias of `overload_penalty` |
| Units | `in_service` | `0` opens the line |

**Limit causes.** A limit also has a **cause**, and the cause decides
whether a dynamic line rating may replace it. The CEN ERST study gives
each Chilean transmission limit a cause:

| Part | Fields | ERST causes (examples) | DLR |
|------|--------|------------------------|-----|
| Conductor | `conductor_rating_ab` / `_ba` | Conductor (conductor heating) | Replaced by the DLR rating (default when a conductor rating is set) |
| Equipment | `equipment_rating_ab` / `_ba` | TTCC (current transformers), CCSS (series capacitors), wave traps, breakers | Never weather-scaled |
| Security | `security_limit_ab` / `_ba` | Estabilidad de Tensión (voltage stability), angle stability, N-1 transfer limits | Never weather-scaled |

A converter that knows the cause writes the classified field. One that
does not writes `max_rating` (or `max_flow`). The fields combine freely,
because the limit is always the min over the set fields.

**One bound per direction, duals per part.** Every part bounds the same
loaded quantity, set by `line_thermal_limit_mode`: `|f|`, `|f| + a·ℓ` or
`|f| + ℓ`. The min is carried by one flow-column bound, one
`thermal{p,n}` row, or the DLR span row or bound. No row is added per
part. The binding part is found by comparing values; on a tie the order
is conductor (the DLR included), rating, outage, equipment, security,
flow. The dual of that bound or row is written as
`Line/<part>{p,n}_dual`: `conductor`, `rating`, `outage`, `equipment`,
`security` or `flowlimit` (for example `securityp_dual`). These outputs
are written only for lines that have a rating, outage or classified
field. `thermal{p,n}_dual` and `span_thermal_dual` are unchanged. On
these lines the loss segments are spread over the stage maximum of the
limit, and the block limit is then applied as a bound or row RHS (as for a
DLR rating). This keeps the segment widths from tying with the limit, a
tie that would split the dual arbitrarily.

- **Expansion.** On an expandable line, the installed capacity (the
  capacity rows) is the equipment that the investment adds. A DLR rating
  never replaces it.
- **PAMPL.** Every field is a `line.<field>` parameter (for example
  `line.max_rating`, `line.security_limit_ba`); the signed `min_*` fields
  are returned as given. `line.tmax_ba` also resolves `min_flow`.
- **Interfaces (follow-up).** PLEXOS `Interface` limits span several
  circuits, for example NPA–Polpaico at 2000 MW over two circuits. They
  are not modelled as line fields. Write them today as a user constraint
  on the sum of the circuit flows.

#### Dynamic line rating (DLR)

`dlr` limits the line flow, per block, by the thermal rating of its
**critical spans**: the spans whose conductor temperature binds first
(Matus et al. 2012, DOI
[10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254); Open
access:
[ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating),
[PDF (Universidad de
Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf)).
One representative
span is valid and common. Choosing the spans is a pre-processing step
(Python tooling); gtopt only consumes the list.

For each span and block gtopt evaluates the IEEE Std 738 steady-state heat
balance at the maximum conductor temperature from that block's weather,
converts the ampacity to MW and limits the flow by the minimum over the
spans (and the static `tmax`). Weather is exogenous data, so the rating is a
per-block right-hand side: the LP stays linear. See formulation §5.5
*Dynamic Line Rating*.

```json
"dlr": {
  "conductor": {"diameter": 0.02814, "r25": 7.283e-5, "r75": 8.688e-5,
                "emissivity": 0.8, "absorptivity": 0.8, "subconductors": 1},
  "tmax_conductor": 75,
  "tmax_conductor_emergency": 100,
  "voltage": 220,
  "span_mode": "min",
  "critical_spans": [
    {"uid": 101, "name": "s1", "azimuth": 35, "elevation": 420,
     "ambient_temperature": "dlr_ambient_temperature",
     "wind_speed": "dlr_wind_speed", "wind_direction": "dlr_wind_direction",
     "solar_irradiance": "dlr_solar_irradiance"},
    {"uid": 102, "name": "s2", "rating": "dlr_rating"}
  ]
}
```

| Field (`dlr.*`)             | Type    | Units | Default | Description |
|-----------------------------|---------|-------|---------|-------------|
| `conductor.diameter`        | number  | m     | —       | Conductor outside diameter (required for IEEE 738) |
| `conductor.r25`, `conductor.r75` | number | Ω/m | —     | AC resistance at 25 °C and 75 °C; `R(T)` is linear between them and extrapolated beyond |
| `conductor.r20`, `conductor.alpha_r`, `conductor.ac_factor` | number | Ω/m, 1/K, — | —, —, 1 | Alternative to `r25`/`r75` (give one form, not both): `R(T) = ac_factor · r20 · (1 + alpha_r·(T − 20))` |
| `conductor.emissivity`      | number  | —     | 0.8     | Emissivity ε ∈ [0, 1] |
| `conductor.absorptivity`    | number  | —     | 0.8     | Solar absorptivity α ∈ [0, 1] |
| `conductor.subconductors`   | integer | —     | 1       | Conductors per phase bundle (multiplies the rating) |
| `tmax_conductor`            | number  | °C    | 75      | Normal maximum conductor temperature |
| `tmax_conductor_emergency`  | number  | °C    | —       | Emergency temperature. When set (and `overload_penalty > 0` in the block) the emergency rating is the hard cap and the normal rating the soft `overload_penalty` threshold; the overload slack is bounded by `min(emergency − normal, max_overload_ratio × normal)` under the default `overload_slack_bound = thermal`. Emergency tiers are owner-defined in practice (long-term emergency 4–12 h, short-term ~15 min; ISO-NE PP7, NYISO) |
| `voltage`                   | number  | kV    | `Line.voltage` | Voltage of the A→MW conversion (must be in kV) |
| `v_pu`                      | number  | p.u.  | 1       | Operating voltage |
| `power_factor`              | number  | —     | 1       | Power factor (0, 1] |
| `safety_factor`             | number  | —     | 1       | η, multiplies the IEEE 738 rating (1 = off) |
| `span_mode`                 | string  | —     | `min`   | `min`: effective rating = min over spans; `rows`: one row pair per non-dominated span |
| `use_emergency`             | boolean | —     | `true`  | `false` drops the emergency tier (`tmax_conductor_emergency`, `rating_emergency`): the normal rating is the hard cap |
| `low_wind_speed`            | number  | m/s   | 0.5     | Below this speed the wind direction is ignored and `low_wind_angle` is used (`0` disables the rule) |
| `low_wind_angle`            | number  | deg   | 45      | Attack angle of the low-wind rule, in [0, 90] |
| `solar_mode`                | string  | —     | `ghi`   | `ghi`: `solar_irradiance` is the global horizontal irradiance used directly as absorbed flux, `q_s = α·S·D` (conservative; same convention as the Python critical-span tooling); `none`: `q_s = 0` and `solar_irradiance` becomes optional |
| `limit_mode`                | string  | —     | `model_options.dlr_limit_mode`; unset: `replace` with `conductor_rating_*`, else `min` | `replace`: the DLR rating replaces `conductor_rating_*` (without one: `max_rating` / `min_rating`) and `tmax_normal_*`; `min`: `min(static, rating)` in every block. Flow, outage, equipment and security limits apply in both |
| `critical_spans`            | array   | —     | —       | One or more spans (non-empty) |

| Field (`critical_spans[k].*`) | Type | Units | Default | Description |
|-------------------------------|------|-------|---------|-------------|
| `uid`                         | integer | — | `1000·line.uid + k` (k 1-based) | Span uid; keys the weather files and the per-span outputs, so it must be unique across the case |
| `name`                        | string | — | `<line>_s<k>` | Span name |
| `azimuth`                     | number | deg | 0 | Bearing of the span axis |
| `elevation`                   | number | m | 0 | Altitude above sea level (air density) |
| `ambient_temperature`         | number\|array\|string | °C | — | Per-(scenario, stage, block) ambient temperature |
| `wind_speed`                  | number\|array\|string | m/s | — | Wind speed (below `low_wind_speed`, default 0.5 m/s, the attack angle is `low_wind_angle`, default 45°) |
| `wind_direction`              | number\|array\|string | deg | — | Wind bearing; attack angle `φ = \|((dir − azimuth + 90) mod 180) − 90\|` |
| `solar_irradiance`            | number\|array\|string | W/m² | — | Global horizontal irradiance (GHI), used as absorbed flux `q_s = α·S·D` (conservative; no sun-geometry model). Not needed under `solar_mode = "none"` |
| `tmax_conductor`, `tmax_conductor_emergency` | number | °C | `dlr.*` | Per-span overrides |
| `rating`                      | number\|array\|string | MW | — | Precomputed normal rating; bypasses IEEE 738 and the weather fields (used verbatim — no η, `v_pu` or power factor) |
| `rating_emergency`            | number\|array\|string | MW | — | Precomputed emergency rating (requires `rating`) |

The weather fields and `rating` are STB schedules: a scalar, a 3-D inline
array `[scenario][stage][block]`, or a file name resolved as
`input/Line/<name>.parquet` (or `.csv`) in **long** layout with columns
`scenario, stage, block, uid, value`, where `uid` is the **span** uid. One
file per field can hold every span of the case.

**References.** The critical-span approach follows Matus et al.,
"Identification of Critical Spans for Monitoring Systems in Dynamic
Thermal Rating", *IEEE Trans. Power Delivery* 27(2):1002–1009, 2012,
DOI [10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254);
Open access:
[ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating),
[PDF (Universidad de
Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf)
(gtopt consumes the span list; selecting the spans is done outside
gtopt).  The ampacity follows the steady-state heat balance of IEEE Std
738-2012.  See the formulation refs [9], [38].

**Precomputed ratings are verbatim.** A span `rating` / `rating_emergency`
is used exactly as given (MW): `safety_factor` (η), `v_pu`,
`power_factor`, `subconductors` and `voltage` apply only to ratings
computed from weather with IEEE 738.  Fold any margin into the schedule
itself.

**SDDP apertures.** The DLR rating belongs to the scene (scenario): every
backward-pass aperture of a phase reuses its scene's per-block ratings.
Apertures represent hydrology; DLR weather does not vary per aperture.

**Loss envelope.** The loss PWL is never driven by the per-block DLR rating:
it keeps the static `tmax` (or `capacity`), or `loss_envelope` when set.
With neither `tmax` nor `capacity` the stage envelope `1.05 · max_b T̄_b`
stands in as the static cap and loss range. On lines that cannot be expanded,
the range under `limit_mode = "replace"`
is the larger of the static limit maximum and that envelope. The static
limit maximum covers every set field, with the overload rating where one is
given.

**DLR vs static limits (`limit_mode`).** The DLR rating *is* the
conductor's thermal capacity. It replaces the conductor rating, but never
another part (see [Line limits](#line-limits)):

- **Line with `conductor_rating_*`.** The default is `replace`. The DLR
  rating replaces the conductor rating, and the limit is the min of the
  DLR rating and the other set fields (equipment, security, rating,
  outage, flow). You no longer need to inflate `tmax` as a guard.
- **Line without a conductor rating.** The default is `min`:
  `min(static, DLR)`, which is the original `min(tmax, DLR)`. An explicit
  `replace` (`dlr.limit_mode` or `model_options.dlr_limit_mode`) replaces
  `max_rating` / `min_rating` instead. `max_flow` / `tmax` is never
  replaced.
- **Maintenance derate.** Use `outage_max_rating` with `units_out`. It
  always applies, so `min(DLR, outage)` holds in the maintenance blocks.
  `in_service = 0` opens the line.

Under `replace` the static `tmax_normal_*` (a thermal rating) is ignored.
When the emergency tier is active, the DLR normal rating sets the overload
band. On expandable lines the installed-capacity rows always stay in
place. When the DLR rating exceeds the static limit, the loss PWL is
stretched to the DLR envelope.

**Thermal-limit mode.** The DLR rating is a thermal limit like `tmax` and
follows the same `line_thermal_limit_mode` (per line, else
`model_options.line_thermal_limit_mode`), in both directions, both span modes,
the emergency tier and precomputed `rating`s: `flow` caps `|f| ≤ T` (no extra
row: `span_mode = min` only tightens the flow-column bound), `sending` caps
`|f| + a·ℓ ≤ T` (`a` = sending-bus loss share) and `full` caps
`|f| + ℓ ≤ T` (`min` lowers the RHS of the existing `thermalp` / `thermaln`
rows, no extra row). `line_thermal_limit_mode = flow` is the flow-only DLR.
To audit a run, take `ℓ` from `Line/loss_sol`, which is already the line's
total loss (`lossp + lossn`); `Line/lossn_sol` is only its B→A part, so
adding it to `loss_sol` counts a reverse-direction loss twice.

**Outputs** (`Line/…`): `dlr_rating_sol` (effective normal rating, A→B, the
remaining static cap included: a security or equipment limit, an outage
rating, or the static rating under `limit_mode = "min"`),
`dlr_rating_emergency_sol` (emergency tier),
`critical_span_sol` (uid of the binding span; `-1` when a static cap is
lower) and `span_thermal_dual` (per-span rating dual `∂obj/∂T_k`, keyed by the
**span** uid; same unfolding as the other `*_dual` outputs).

**Validation** rejects negative or out-of-range parameters, an empty
`critical_spans`, a span with neither the four weather fields nor `rating`,
weather without `conductor` or a kV voltage, inline arrays whose shape is not
`[scenario][stage][block]`, duplicate span uids, and an unknown `span_mode`; it
warns when the line is out of service (`in_service = 0`) in every block.

### 3.5 Battery

A battery energy storage system (BESS).

#### Standalone battery (unified definition)

When the optional `bus` field is set (without `source_generator`), the system
auto-generates a discharge Generator, a charge Demand, and a linking Converter
during preprocessing. Both charge and discharge connect to the same external
bus. Only a single Battery element is needed — no separate Converter,
Generator, or Demand definitions required.

```json
{
  "uid": 1, "name": "bess1",
  "bus": 3,
  "input_efficiency": 0.95, "output_efficiency": 0.95,
  "emin": 0, "emax": 200,
  "pmax_charge": 60, "pmax_discharge": 60,
  "discharge_cost": 0,
  "capacity": 200
}
```

#### Generation-coupled battery (hybrid / behind-the-meter)

When both `bus` and `source_generator` are set, the battery operates in
*generation-coupled* mode: the referenced generator directly charges the
battery through an auto-created internal bus. This models a solar or wind
plant that sits "behind" the battery (e.g. a DC-coupled or AC-coupled
hybrid system).

`System::expand_batteries()` will:
- Create an internal bus (name = `<battery.name>_int_bus`)
- Connect the **discharge Generator** to the external `bus`
- Connect the **charge Demand** to the internal bus
- Rewire the **source generator** to the internal bus

The `source_generator` value is the UID or name of a Generator element
already defined in `generator_array`. Its own `bus` field is overwritten
with the internal bus.

```json
{
  "uid": 1, "name": "bess1",
  "bus": 3,
  "source_generator": "solar1",
  "input_efficiency": 0.95, "output_efficiency": 0.95,
  "emin": 0, "emax": 200,
  "pmax_charge": 60, "pmax_discharge": 60,
  "discharge_cost": 0,
  "capacity": 200
}
```

#### Traditional definition

Without the `bus` field, a separate Converter, Generator, and Demand must
be defined manually (see §3.6 Converter).

#### Battery fields

The fields of every battery, whichever definition is used:

| Field               | Type                | Units        | Required | Description |
|---------------------|---------------------|--------------|----------|-------------|
| `uid`               | integer             | —            | Yes      | Unique identifier |
| `name`              | string              | —            | Yes      | Battery name |
| `description`       | string              | —            | No       | Optional free-text description |
| `active`            | boolean             | —            | No       | Whether the battery is active; a per-stage vector on a state-carrying battery must be one contiguous active period (see [State-carrying storage activation](#state-carrying-storage-activation)) |
| `bus`               | integer\|string     | —            | No       | Bus connection (enables unified / coupled definition) |
| `source_generator`  | integer\|string     | —            | No       | Source generator for generation-coupled mode (battery name or UID) |
| `input_efficiency`  | number\|array\|string| p.u.        | No       | Charging efficiency |
| `output_efficiency` | number\|array\|string| p.u.        | No       | Discharging efficiency |
| `annual_standing_loss`       | number\|array\|string| p.u./year   | No       | Annual self-discharge rate (linear: hourly drain = value/8760). **Default when absent: 0.48 (4 %/month)** — see [Battery self-discharge default](#battery-self-discharge-default) |
| `emin`              | number\|array\|string| MWh         | No       | Minimum state of charge |
| `emax`              | number\|array\|string| MWh         | No       | Maximum state of charge |
| `ecost`             | number\|array\|string| $/MWh       | No       | Storage usage cost (penalty) |
| `eini`              | number              | MWh          | No       | Initial state of charge |
| `efin`              | number              | MWh          | No       | Terminal state of charge |
| `efin_cost`         | number              | $/MWh        | No       | Penalty per MWh of `efin` shortfall; makes `efin` soft (see the reservoir note on [terminal targets and SDDP apertures](#terminal-targets-and-sddp-apertures)) |
| `pmax_charge`       | number\|array\|string| MW          | No       | Max charging power (unified definition) |
| `pmax_discharge`    | number\|array\|string| MW          | No       | Max discharging power (unified definition) |
| `pmin_charge`       | number\|array\|string| MW          | No       | Min charging power: hard floor every block, or the when-charging floor with `commitment` |
| `pmin_discharge`    | number\|array\|string| MW          | No       | Min discharging power: hard floor every block (`Generator.pmin`), or the when-discharging floor (`Commitment.pmin`) with `commitment` |
| `commitment`        | boolean             | —            | No       | Gate `pmin_charge` / `pmin_discharge` with per-block charge / discharge mode binaries (MIP). Shorthand: with `model_options.battery_commitment_model = "commitment"` it expands to two binary battery-mode Commitments (`uc_<bat>_gen`, `uc_<bat>_dem`), see [§3.23](#323-commitment). See formulation §5.8 *Charge / Discharge Rate Floors* |
| `exclusive_charge_discharge` | boolean    | —            | No       | With `commitment` or a charge-mode Commitment: charge/discharge exclusivity constraint `u_charge + u_discharge ≤ 1` per block. **Default when absent: `true`**; `false` allows both modes in one block. Ignored without mode binaries (warning if `true`) |
| `discharge_cost`    | number\|array\|string| $/MWh       | No       | Cost per MWh discharged, per (stage, block) (unified definition; set on the synthesized discharge generator) |
| `charge_cost`       | number\|array\|string| $/MWh       | No       | Cost per MWh charged, per (stage, block) (unified definition; counterpart of `discharge_cost`) |
| `capacity`          | number\|array\|string| MWh         | No       | Installed energy capacity |
| `expcap`            | number\|array\|string| MWh         | No       | Energy capacity per expansion module |
| `expmod`            | number\|array\|string| —           | No       | Maximum number of expansion modules |
| `capmax`            | number\|array\|string| MWh         | No       | Absolute maximum energy capacity |
| `annual_capcost`    | number\|array\|string| $/MWh-year  | No       | Annualized investment cost |
| `annual_derating`   | number\|array\|string| p.u./year   | No       | Annual capacity derating factor |
| `overnight_capcost` | number\|array\|string| $/MWh | No | Overnight investment cost, used only when `annual_capcost` is unset: the LP charges `overnight_capcost × CRF(wacc, economic_life)` per MWh-year ([investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)) |
| `economic_life`    | number\|array\|string| years       | No       | Life of the annuity of `overnight_capcost` (unset: perpetuity, CRF = `wacc`) |
| `wacc`             | number\|array\|string| p.u./year   | No       | Private discount rate of THIS candidate's annuity (WACC / hurdle rate). Unset: the social `annual_discount_rate`. The stage discount factors always use the social rate |
| `fixed_om_cost`    | number\|array\|string| $/MWh-year | No       | Fixed O&M of the expansion capacity, charged on the capacity built next to the annuity, with the same stage discounting; unset = none ([investment economics](methods/investment-economics.md#73-gtopt-support)) |
| `power_capacity`    | number\|array\|string| MW          | No       | Installed power (charge + discharge per block ≤ installed power) |
| `power_expcap`      | number\|array\|string| MW          | No       | Power per expansion module |
| `power_expmod`      | number\|array\|string| —           | No       | Maximum number of power modules |
| `power_capmax`      | number\|array\|string| MW          | No       | Absolute maximum power. Set `pmax_charge` / `pmax_discharge` at least this high on a candidate battery |
| `power_annual_capcost` | number\|array\|string| $/MW-year | No     | Annualized investment cost of power |
| `power_annual_derating` | number\|array\|string| p.u./year | No    | Annual power derating factor |
| `power_overnight_capcost` | number\|array\|string| $/MW | No | Overnight cost of power; annuity at the battery's `wacc` / `economic_life` when `power_annual_capcost` is unset |
| `power_fixed_om_cost` | number\|array\|string| $/MW-year | No | Fixed O&M of expansion power, forwarded to the converter (`fixed_om_cost`) |
| `energy_power_ratio` | number             | h            | No       | Fixed storage duration: installed energy = ratio × installed power, so both axes are built together. Unset = energy and power expand independently |
| `offtake`          | number\|array\|string | MW         | No       | Exogenous energy withdrawn from the state of charge per (stage, block) (MWh/h), never through the bus: `e_b = e_{b−1} + η_in·c·Δt − d·Δt/η_out − offtake·Δt`. EV driving of a V2G fleet; heat demand of a pre-heating virtual battery. Hard: keep `eini` / charging availability sufficient. Unset = none |
| `integer_expmod`    | boolean             | —            | No       | Build whole expansion modules only (MIP), on the energy axis and, when the power axis is expandable, on the converter's power modules too |
| `cost_eps`          | number              | $/MWh        | No       | Throughput cost on both charge and discharge (anti-cycling guard). Unset = `model_options.battery_cost_eps` (default 0, off; 0.1 $/MWh recommended to suppress simultaneous charge/discharge under negative prices); `0` disables |
| `flow_mode`         | string              | --           | No       | `split` or `single` (one signed flow in the bus balance, two SoC rows; no synthetic Generator / Demand / Converter); unset = `model_options.battery_flow_mode`.  `single` rejects `source_generator`, `commitment`, `pmin_*`, `charge_cost` / `discharge_cost`, `max_cycles_day`, `reserve_*`, `power_*` and banded `storage_integration` |
| `max_cycles_day`    | number              | cycles/day   | No       | Hard daily throughput limit `Σ discharge·Δt ≤ N · capacity` per day (PLEXOS *Max Cycles Day*); a constraint, not a cost |
| `type`              | string              | —            | No       | Optional battery type tag (metadata, e.g. `"lithium"`, `"flow"`) |
| `soft_emin`         | number\|array\|string| MWh         | No       | Soft minimum energy per stage (penalized slack below `emin`) |
| `soft_emin_cost`    | number\|array\|string| $/MWh       | No       | Penalty cost per unit of `soft_emin` slack violation |
| `use_state_variable`| boolean             | —            | No       | Enable stage/phase coupling of the battery state variable |
| `daily_cycle`       | boolean             | —            | No       | Enforce daily cycling (initial SoC equals final SoC each day). Default `true`; a state battery (carried across stages / phases) needs `daily_cycle: false` together with `use_state_variable: true` — `use_state_variable` alone has no effect (validation warning) |
| `cycle_close`       | string or array     | —            | No       | Form of the per-stage close without a state variable: `equal` (default, `efin == eini`), `le` (`efin <= eini`: energy may only decay or be discharged) or `none` (no close; the level carries to the next stage). One name, or one per active stage (`""` = default). See `model_options.auto_relax_unchargeable_close` |
| `reserve_sustain_hours` | number          | h            | No       | Native BESS reserve rows: two-sided power headroom and SoC sufficiency for $T$ hours (formulation §5.9) |
| `reserve_discharge_credit` | boolean      | —            | No       | Credit discharge in the down-reserve headroom (default false) |
| `reserve_energy_usage_up` / `reserve_energy_usage_down` | number | MWh/MW/h | No | Expected reserve deployment energy charged to the SoC (replaces the CEN AUX `CF_*_COMP`; no bus term) |
| `storage_integration` | string            | —            | No       | Point-stage storage integration of this battery (overrides `model_options.battery_storage_integration`; see `storage_integration`) |

#### File-backed battery schedules

Any battery schedule may name a long-layout table instead of an inline
value, e.g. `"active": "act"` reads `<input_dir>/Battery/act.parquet`
(or `.csv`) rows `stage, uid, value` for the battery's own `uid`.  A unified
battery (one with `bus`) is expanded into `<name>_gen`, `<name>_dem`,
`<name>_conv` and `uc_<name>_gen`; the schedules they inherit (`active`,
`pmax_discharge`, `discharge_cost`, `pmax_charge`, `pmin_charge`,
`charge_cost`, `pmin_discharge`) are rewritten to the reference
`"Battery@<field>#<battery uid>"`, so every synthesized element reads the
**battery's** rows rather than its own class directory and uid.  The
general file-reference grammar is `"<field>"`, `"<Class>@<field>"` and
`"<Class>@<field>#<uid>"` (the last reads the rows of element `<uid>`).
A file-backed `charge_cost` must still hold the **negated** value (it
lands on the charge demand's `fcost`, as for an inline cost the expansion
negates it).

#### Unserved-demand cost and hard demand

Every demand is **soft** by default: served load may fall below `lmax`
and each unserved MWh costs the demand's `fcost` or, when `fcost` is
unset, the global `model_options.demand_fail_cost`, which defaults to
**1000 $/MWh** when it is itself unset.

| Want | Set |
|------|-----|
| Value of lost load for all demands | `model_options.demand_fail_cost` (default 1000) |
| Different cost for one demand | `Demand.fcost` (scalar, per-(stage, block) array, or file) |
| Freely dispatchable load (no penalty, e.g. a charging sink or the demand linked to a `Pump`) | `Demand.fcost = 0` (or the global `demand_fail_cost = 0`) |
| Hard, non-sheddable demand | `Demand.forced = true` (load fixed at `lmax`; the LP is infeasible if it cannot be served) |

An explicit `demand_fail_cost: 0` keeps its literal meaning (zero
penalty, so unserved load is free) and gtopt warns when no demand carries
its own `fcost`/`ecost` either.  Before the 1000 $/MWh default existed,
leaving `demand_fail_cost` unset behaved like `0`; cases that relied on
that must now set it to `0` explicitly.  Converters always write an
explicit value (e.g. `plp2gtopt` writes `0` because PLP prices
curtailment per demand through its falla units).

#### State-carrying storage activation

A storage element that carries a state variable across stages / phases
(`use_state_variable` true and `daily_cycle` false: reservoirs, LNG
terminals, H2 / thermal / ammonia storage, volume rights by default; a
battery only when set explicitly) may be **commissioned** once
(inactive -> active) and **retired** once (active -> inactive): its
per-stage `active` vector must read `off* on* off*`.  At retirement the
state is simply dropped (no link into the inactive stages or phases; an
`efin` target in an inactive last stage does not apply).  Switching it
back on after a gap (on -> off -> on) is rejected by validation at the
stage where it reactivates, because the dropped state would re-enter
unlinked.  For a cyclic store set `use_state_variable: false` or
`daily_cycle: true`, or model the two periods as two elements.

#### Battery self-discharge default

A battery whose `annual_standing_loss` is **absent** self-discharges at
**0.48 p.u./year = 4 %/month** (`0.04 × 12`).  gtopt uses the linear
convention
`SoC[b] = SoC[b−1] · (1 − annual_standing_loss/8760 · Δt_b) + …`, so the
hourly drain is `0.48/8760 ≈ 5.48e-5` and a single 730 h block loses
exactly 4 %.

The value is a conservative lithium-ion cell + BMS figure:

- Battery University, "BU-802b: What does Elevated Self-discharge Do?"
  (<https://batteryuniversity.com/article/elevating-self-discharge>):
  Li-ion ≈ 5 % in the first 24 h, then 1–2 %/month, plus ≈ 3 %/month for
  the protection circuit; roughly doubles per +10 °C.
- Wikipedia, "Self-discharge"
  (<https://en.wikipedia.org/wiki/Self-discharge>): Li-ion 2–3 %/month.

The default also penalises the LP degeneracy that lets a lossless battery
cycle (charge/discharge zig-zag across blocks) at zero cost — but only
when the replaced energy has a positive price.  If the charging window is
priced at exactly 0 $/MWh (free curtailed solar), zig-zag schedules still
tie; give the zero-cost unit its physical VOM (even 0.5–2 $/MWh) or set a
datasheet degradation cost in the battery's `discharge_cost` to break it.
Same-block simultaneous charge + discharge is limited by the
**power envelope** `p_charge/pmax_charge + p_discharge/pmax_discharge ≤ 1`
(on by default, `model_options.battery_power_envelope`; partial
simultaneous operation inside it is still LP-feasible).  Under negative
prices the LP can use that partial overlap to burn energy through the
round-trip losses: the post-solve check
(`model_options.battery_simultaneity_check`, default on) reports it in
the log and in `Battery/simultaneous_sol` / `Battery/simultaneous_loss_sol`;
`model_options.battery_energy_envelope = true` adds the SoC facets that
remove it whenever one direction alone could not fit, and
`Battery.commitment = true` removes it exactly (formulation §5.7).

Rules:

- An explicit `annual_standing_loss` (including `0`) is always respected.
- `model_options.battery_annual_standing_loss` changes the default for the whole
  case; `0` restores the legacy lossless behaviour
  (`--set model_options.battery_annual_standing_loss=0`).
- Only `Battery` is affected — `Reservoir`, `LngTerminal`, and the other
  storages keep `annual_standing_loss = 0` when unset.  Converters write an
  explicit value for non-lithium storage emitted as a Battery (pumped
  hydro → `0`), and plp2gtopt converts a nonzero PLP `mloss` [%/month] to
  `−12·ln(1 − mloss/100)`.
- gtopt logs once (INFO) how many batteries took the default.
- **Deprecated alias**: the previous key `annual_loss` (on every storage
  element) and `model_options.battery_annual_loss` are still accepted
  and rewritten to `annual_standing_loss` /
  `battery_annual_standing_loss`, with a one-time deprecation warning.
  Setting both spellings on the same object is an error.

### 3.6 Converter

Links a battery to a discharge generator and a charge demand.

| Field              | Type                | Units           | Required | Description |
|--------------------|---------------------|-----------------|----------|-------------|
| `uid`              | integer             | —               | Yes      | Unique identifier |
| `name`             | string              | —               | Yes      | Converter name |
| `active`           | boolean             | —               | No       | Whether the converter is active |
| `battery`          | integer\|string     | —               | Yes      | Associated battery UID or name |
| `generator`        | integer\|string     | —               | Yes      | Discharge generator UID or name |
| `demand`           | integer\|string     | —               | Yes      | Charge demand UID or name |
| `conversion_rate`  | number\|array\|string| MW/(MWh/h)     | No       | Electrical output per unit stored energy withdrawn |
| `capacity`         | number\|array\|string| MW              | No       | Installed power capacity |
| `expcap`           | number\|array\|string| MW              | No       | Power capacity per expansion module |
| `expmod`           | number\|array\|string| —               | No       | Maximum number of expansion modules |
| `capmax`           | number\|array\|string| MW              | No       | Absolute maximum power capacity |
| `annual_capcost`   | number\|array\|string| $/MW-year       | No       | Annualized investment cost |
| `annual_derating`  | number\|array\|string| p.u./year       | No       | Annual capacity derating factor |
| `overnight_capcost` | number\|array\|string| $/MW | No | Overnight investment cost, used only when `annual_capcost` is unset: the LP charges `overnight_capcost × CRF(wacc, economic_life)` per MW-year ([investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)) |
| `economic_life`    | number\|array\|string| years       | No       | Life of the annuity of `overnight_capcost` (unset: perpetuity, CRF = `wacc`) |
| `wacc`             | number\|array\|string| p.u./year   | No       | Private discount rate of THIS candidate's annuity (WACC / hurdle rate). Unset: the social `annual_discount_rate`. The stage discount factors always use the social rate |
| `fixed_om_cost`    | number\|array\|string| $/MW-year   | No       | Fixed O&M of the expansion capacity, charged on the capacity built next to the annuity, with the same stage discounting; unset = none ([investment economics](methods/investment-economics.md#73-gtopt-support)) |
| `commitment`       | boolean             | —               | No       | Gate the charge demand / discharge generator bounds with per-block mode binaries (set from `Battery.commitment`) |
| `exclusive_charge_discharge` | boolean   | —               | No       | With `commitment`: add `u_charge + u_discharge ≤ 1` per block (row `charge_discharge_exclusive`). Default `true` |
| `energy_power_ratio` | number            | h               | No       | Fixed storage duration (set from `Battery.energy_power_ratio`) |

### 3.7 Junction

A hydraulic node in the water network.

| Field    | Type    | Units | Required | Description |
|----------|---------|-------|----------|-------------|
| `uid`    | integer | —     | Yes      | Unique identifier |
| `name`   | string  | —     | Yes      | Junction name |
| `active` | boolean | —     | No       | Whether the junction is active |
| `drain`  | boolean | —     | No       | If true, excess water can leave the system through a drain column |
| `drain_capacity` | number | m³/s | No | Upper bound on the drain flow (default +∞ = unbounded; PLP `VertMax`). Ignored unless `drain` is true |
| `drain_cost` | number | $/(m³/s·h) | No | Cost of the drained flow, weighted per block like `Waterway.fcost` (default 0 = free; PLP `CVert`). Ignored unless `drain` is true |

### 3.8 Waterway

A water channel connecting two junctions.

| Field        | Type                | Units  | Required | Description |
|--------------|---------------------|--------|----------|-------------|
| `uid`        | integer             | —      | Yes      | Unique identifier |
| `name`       | string              | —      | Yes      | Waterway name |
| `active`     | boolean             | —      | No       | Whether the waterway is active |
| `junction_a` | integer\|string     | —      | Yes      | Upstream junction UID or name |
| `junction_b` | integer\|string     | —      | Yes      | Downstream junction UID or name |
| `capacity`   | number\|array\|string| m³/s  | No       | Maximum flow capacity |
| `lossfactor` | number\|array\|string| p.u.  | No       | Transit loss coefficient |
| `fmin`       | number\|array\|string| m³/s  | No       | Minimum required water flow |
| `fmin_fcost` | number\|array\|string| $/(m³/s·h) | No | Makes `fmin` soft (`flow + unserved ≥ fmin`, e.g. an ecological flow under drought); unset = hard |
| `fmax`       | number\|array\|string| m³/s  | No       | Maximum allowed water flow |

### 3.9 Reservoir

A water reservoir connected to a junction.  Volume units: **hm³** (1 hm³ = 10⁶ m³).

| Field                  | Type                | Units       | Required | Description |
|------------------------|---------------------|-------------|----------|-------------|
| `uid`                  | integer             | —           | Yes      | Unique identifier |
| `name`                 | string              | —           | Yes      | Reservoir name |
| `active`               | boolean             | —           | No       | Whether the reservoir is active; a per-stage vector on a state-carrying reservoir must be one contiguous active period (see [State-carrying storage activation](#state-carrying-storage-activation)) |
| `junction`             | integer\|string     | —           | Yes      | Associated junction UID or name |
| `spillway_capacity`    | number              | m³/s        | No       | Maximum uncontrolled spill capacity |
| `spillway_cost`        | number              | $/(m³/s·h) | No       | Cost per unit of spilled flow; setting it (0 = free) creates the spill column |
| `spill_junction`       | integer\|string     | —           | No       | Junction that receives the spilled water (unset = spill leaves the system) |
| `capacity`             | number\|array\|string| hm³       | No       | Total usable storage capacity |
| `annual_standing_loss`          | number\|array\|string| p.u./year  | No       | Annual evaporation/seepage loss rate |
| `emin`                 | number\|array\|string| hm³       | No       | Minimum allowed stored volume |
| `emax`                 | number\|array\|string| hm³       | No       | Maximum allowed stored volume |
| `ecost`                | number\|array\|string| $/hm³     | No       | Water value (shadow cost of stored water) |
| `eini`                 | number              | hm³        | No       | Initial stored volume |
| `efin`                 | number              | hm³        | No       | Target final stored volume |
| `efin_cost`            | number              | $/hm³      | No       | Penalty per hm³ of `efin` shortfall; makes `efin` soft (`vol_end + slack >= efin`, slack priced at `efin_cost`) |
| `fmin`                 | number              | m³/s        | No       | Minimum net inflow |
| `fmax`                 | number              | m³/s        | No       | Maximum net inflow |
| `flow_conversion_rate` | number              | hm³/(m³/s·h)| No     | Converts m³/s × hours to hm³ (default: 0.0036) |
| `scost`                | number\|array\|string| $/hm³     | No       | Short-run water shortage cost |
| `soft_emin`            | number\|array\|string| hm³       | No       | Soft minimum volume per stage (penalized slack below `emin`) |
| `soft_emin_cost`       | number\|array\|string| $/hm³     | No       | Penalty cost per unit of `soft_emin` slack violation |
| `use_state_variable`   | boolean             | —           | No       | Enable stage/phase coupling of the reservoir state variable |
| `daily_cycle`          | boolean             | —           | No       | Enforce daily cycling (initial volume equals final volume each day) |
| `cycle_close`          | string or array     | —           | No       | Form of the per-stage close without a state variable: `equal` (default), `le` (`efin <= eini`) or `none` (level carries to the next stage); one name or one per active stage |
| `storage_integration`  | string              | —           | No       | Point-stage storage integration of this reservoir (overrides `model_options.reservoir_storage_integration`; default `lg4_pos`) |
| `mean_production_factor` | number          | MWh/hm³     | No       | Mean production factor; converts the state-violation cost (`scost`, \$/MWh) to \$/hm³. Default: 5 |
| `seepage`              | array               | —           | No       | Inline [Reservoir Seepage](#312-reservoir-seepage-formerly-filtration) entries; `reservoir` is filled in from this reservoir |
| `discharge_limit`      | array               | —           | No       | Inline [Reservoir Discharge Limit](#314-reservoir-discharge-limit) entries |
| `production_factor`    | array               | —           | No       | Inline [Reservoir Production Factor](#313-reservoir-production-factor) entries |
| `water_value_hint`     | number              | $/hm³       | No       | Expected magnitude of the water value; only read when `lp_matrix_options.water_dual_target > 0` to rescale the energy-balance row (outputs unchanged) |
| `dual_scale`           | number              | —           | No       | Explicit row factor `c` for the energy-balance row (overrides `water_value_hint`); the LP dual becomes `y/c`, physical duals and outputs unchanged. Unset / 1 = off |

#### Terminal targets and SDDP apertures

A hard `efin` (no `efin_cost`) is a terminal constraint every SDDP
backward-pass aperture must be able to meet from the forward trial
state.  When a dry aperture cannot, it is dropped and the expected cut is
renormalised over the feasible apertures; if that repeats every iteration
the LB is over a rescaled (wetter) distribution and gtopt does not report
the run as converged (see
[SDDP §4.4, *Infeasible apertures*](methods/sddp.md#infeasible-apertures-drop-and-rescale)).
A soft target (`efin_cost`) restores feasibility, with two caveats: a
meaningful penalty may not be available (it must exceed the value of the
stored water to bind, yet it enters the objective and the cuts), and the
solution may then never reach `efin` — it pays the penalty instead, so
the target is silently unmet.  Check the `efin` slack in the output.

All reservoir costs are opt-in: gtopt adds none by default.  A positive
`spillway_cost` (or `ecost`, or a cost on every outflow path) makes the
water value negative, down to −cost, while the reservoir spills: one
more m³ in a full reservoir must be spilled at that cost.  Set them only
when the source model publishes the value; use `spillway_cost = 0` for a
free spillway.

### 3.10 Turbine

A hydro turbine linking a waterway to a generator.

| Field             | Type                | Units      | Required | Description |
|-------------------|---------------------|------------|----------|-------------|
| `uid`             | integer             | —          | Yes      | Unique identifier |
| `name`            | string              | —          | Yes      | Turbine name |
| `active`          | boolean             | —          | No       | Whether the turbine is active |
| `waterway`        | integer\|string     | —          | One source | Waterway whose flow drives the turbine (legacy mode; ignored when `flow` or `junction_a` is set) |
| `flow`            | integer\|string     | —          | One source | Flow element whose fixed discharge drives the turbine (run-of-river); highest priority |
| `junction_a`      | integer\|string     | —          | One source | Intake junction: the turbine owns its flow column `Turbine/flow`, debited from this junction (built-in waterway mode; exclusive with `flow`, wins over `waterway`) |
| `junction_b`      | integer\|string     | —          | No       | Downstream junction credited with the turbined flow (with `junction_a`); unset = the water leaves the system |
| `generator`       | integer\|string     | —          | Yes      | Associated generator UID or name |
| `drain`           | boolean             | —          | No       | If true, the conversion row is `power ≤ efficiency × production_factor × flow`, so water can bypass the turbine without generating |
| `production_factor` | number\|array\|string| MW/(m³/s) | No     | Water-to-power production factor, per stage |
| `efficiency`      | number\|array\|string| p.u.      | No       | Turbine efficiency (default 1); the effective rate is `efficiency × production_factor` |
| `capacity`        | number\|array\|string| m³/s      | No       | Maximum turbine **flow** (the power cap is `capacity × efficiency × production_factor`) |
| `main_reservoir`  | integer\|string     | —          | No       | Reservoir whose volume drives the efficiency curve |

### 3.11 Flow (Inflow)

A water inflow or outflow at a junction.

| Field       | Type                | Units | Required | Description |
|-------------|---------------------|-------|----------|-------------|
| `uid`       | integer             | —     | Yes      | Unique identifier |
| `name`      | string              | —     | Yes      | Flow name |
| `active`    | boolean             | —     | No       | Whether the flow is active |
| `direction` | integer             | —     | No       | +1 = inflow, −1 = outflow |
| `junction`  | integer\|string     | —     | No       | Associated junction UID or name (optional for a flow read by a turbine) |
| `discharge` | number\|array\|string| m³/s | No       | Water discharge schedule per (scenario, stage, block). Unset: no column, unless `fcost` is set (then the upper bound is +∞) |
| `fcost`     | number\|array\|string| $/(m³/s·h) | No | Makes the flow a costed slack: `0 ≤ flow ≤ discharge` priced at `fcost` instead of `flow = discharge` (non-physical inflow penalty) |
| `inflow_model` | object       | —     | No       | Opt-in AR(1) inflow model `{type, phi, sigma}` for SDDP: `type` `"ar1"` (only value), `phi` lag-1 coefficient (default 0), `sigma` residual std-dev in m³/s (metadata, not read by the LP). The lagged inflow becomes a cross-phase state variable. See [AR inflows](formulation/sddp-ar-inflows.md) |

### 3.12 Reservoir Seepage (formerly Filtration)

Piecewise-linear seepage model from a waterway to an adjacent reservoir,
representing water losses due to soil permeability (Darcy's law
approximation).  The seepage flow through the waterway is
constrained to:

```text
seepage [m³/s] = slope [m³/s/hm³] × efin [hm³] + constant [m³/s]
```

where `efin` is the reservoir's end-of-stage volume (the code anchors
the row on `efin` only, never on the start-of-stage volume).  This
captures the hydrostatic-head dependence of seepage.  Corresponds to PLP
**plpfilemb.dat**.

With piecewise-linear `segments`, `model_options.seepage_mode` selects
the form: `max_of_lines` (default) writes one `>=` row per segment
(the upper envelope of the lines at `efin`, capped by its chord over
the stage's volume range); `segment_at_start` (PLP) freezes the
segment of the start-of-stage volume and writes one equality row, and
the segment, slope and RHS are re-selected between SDDP iterations.
If `segments` is empty, the static `slope` and `constant` fields are
used as a simple linear model.

**JSON array name:** `reservoir_seepage_array`

| Field       | Type    | Units        | Required | Description |
|-------------|---------|--------------|----------|-------------|
| `uid`       | integer | —            | Yes      | Unique identifier |
| `name`      | string  | —            | Yes      | Seepage element name |
| `active`    | boolean | —            | No       | Whether the seepage element is active |
| `waterway`  | integer\|string | —    | Yes      | Source waterway UID or name |
| `reservoir` | integer\|string | —    | Yes      | Receiving reservoir UID or name |
| `slope`     | number  | m³/s / hm³   | No       | Default seepage slope (used when `segments` is empty) |
| `constant`  | number  | m³/s         | No       | Default constant seepage rate (used when `segments` is empty) |
| `segments`  | array   | —            | No       | Piecewise-linear concave segments (see below) |

Each segment in the `segments` array describes one piece of the concave
filtration envelope:

| Field      | Type   | Units          | Description |
|------------|--------|----------------|-------------|
| `volume`   | number | hm³            | Volume breakpoint |
| `slope`    | number | m³/s / hm³     | Seepage slope at this breakpoint |
| `constant` | number | m³/s           | Y-intercept of the segment line (seepage at V = 0; PLP `Constante`) |

`constant` is each segment's y-intercept at V = 0.  How the segments
enter the LP is `model_options.seepage_mode`:

- `max_of_lines` (default): `q_filt ≥ constant_k + slope_k × efin` for
  every segment (plus `q_filt ≥ fmin`), i.e. the curve evaluated at the
  end-of-stage volume as the upper envelope of its lines, and one cap
  row `q_filt ≤` the chord of that envelope over the stage's efin
  range (so the outlet cannot become a bypass).  Tight while the water
  has value; no per-stage volume floor.
- `segment_at_start` (PLP): the active segment is the one with the
  largest `volume` breakpoint ≤ the start-of-stage volume (PLP
  `FFiltracionesi`), and the row of the stage is
  `q_filt = constant_k + slope_k × efin`.

**Seepage-line check.**  The seepage flow is a waterway
flow with bounds `[fmin, fmax]` (`fmin` = 0 by default), so the row also
bounds the volume (scalar / per-stage lines, and segments under
`seepage_mode = segment_at_start`; under `max_of_lines` only the
`fmax` ceiling applies): for `slope > 0`,
`(fmin − constant)/slope ≤ efin ≤ (fmax − constant)/slope`.  A negative
`constant` therefore hides a volume floor above `emin` while that line
or segment is active, and a finite `fmax` a ceiling below `emax`.
gtopt checks this by default (`options.sanity_options.seepage_check`,
see [planning-options](planning-options.md#sanityoptions-fields)):

| Finding | When | Under `warn` (default) |
|---------|------|------------------------|
| hidden vmin | `(fmin − constant)/slope > emin` | warning |
| hidden vmax | `(fmax − constant)/slope < emax` | warning |
| no feasible volume | the implied band misses `[emin, emax]` | input error |
| negative slope | `slope < 0` | warning |
| non-monotone | a `volume` breakpoint ≤ the previous one | warning |
| uncovered | first breakpoint above `emin` | warning |
| discontinuous | the lines of two segments differ at their breakpoint by more than `seepage_tolerance` m³/s | warning |

`strict` turns every warning into an input error, `off` disables the
check.  The segment structure is checked when the case is validated;
the bands at LP build, against the resolved per-stage `emin` / `emax`
and flow bounds (O(segments) per stage, warnings logged once per
element).  `python -m plp2gtopt.seepage_audit <plp_dir | case.json>`
runs the same audit on PLP sources or a planning JSON, and
`gtopt_check_output` reports stages where `efin` sits at the implied
floor with a nonzero seepage dual (`seepage_floor`) and, under
`max_of_lines`, stages where `q_filt` exceeds the envelope at the solved
`efin` (water without value).

**Example with segments:**

```json
{
  "uid": 1,
  "name": "filt1",
  "waterway": "w1_2",
  "reservoir": "r1",
  "slope": 0.001,
  "constant": 1.0,
  "segments": [
    { "volume": 0.0, "slope": 0.0003, "constant": 0.5 },
    { "volume": 5000.0, "slope": 0.0001, "constant": 2.0 }
  ]
}
```

### 3.13 Reservoir Production Factor

Piecewise-linear turbine efficiency as a function of reservoir volume
(hydraulic head).  Models the PLP "rendimiento" concept: the turbine
conversion rate varies with the current water level in the reservoir.
Corresponds to PLP **plpcenre.dat** (*Archivo de Rendimiento de Embalses*).

When the SDDP solver runs, it updates the turbine's conversion-rate LP
coefficient at each forward-pass iteration using the current reservoir
volume.  For the first iteration, the reservoir's `eini` value is used.
If the LP solver does not support in-place coefficient modification
(`supports_set_coeff()`), the static `conversion_rate` from the Turbine
element is used unchanged.

**JSON array name:** `reservoir_production_factor_array`

| Field                        | Type    | Units          | Required | Description |
|------------------------------|---------|----------------|----------|-------------|
| `uid`                        | integer | —              | Yes      | Unique identifier |
| `name`                       | string  | —              | Yes      | Production factor element name |
| `active`                     | boolean | —              | No       | Whether the element is active |
| `turbine`                    | integer\|string | —      | Yes      | Associated turbine UID or name |
| `reservoir`                  | integer\|string | —      | Yes      | Associated reservoir UID or name |
| `mean_production_factor`     | number  | MW·s/m³        | No       | Fallback production factor (default: 1.0) |
| `segments`                   | array   | —              | No       | Piecewise-linear concave segments |

Each segment in the `segments` array has the following fields:

| Field      | Type   | Units           | Description |
|------------|--------|-----------------|-------------|
| `volume`   | number | hm³             | Volume breakpoint |
| `slope`    | number | efficiency/hm³  | Slope at this breakpoint |
| `constant` | number | MW·s/m³         | Efficiency at this breakpoint (point-slope form) |

The efficiency is computed as the **minimum** over all segments:

```text
efficiency(V) = min_i { constant_i + slope_i × (V − volume_i) }
```

Segments should have slopes in **decreasing** order so the function forms
a concave envelope.  The result is clamped to zero (efficiency cannot be
negative).

**Example:**

```json
{
  "reservoir_production_factor_array": [
    {
      "uid": 1,
      "name": "eff_colbun",
      "turbine": "COLBUN",
      "reservoir": "COLBUN",
      "mean_production_factor": 1.53,
      "segments": [
        { "volume": 0.0, "slope": 0.0002294, "constant": 1.2558 },
        { "volume": 500.0, "slope": 0.0001, "constant": 1.53 }
      ]
    }
  ]
}
```

### 3.14 Reservoir Discharge Limit

Piecewise-linear volume-dependent discharge limit for reservoirs.  This is
a safety/environmental (or penstock) limit on the discharge of every
block as a function of the reservoir volume (e.g. to prevent landslides
or excessive drawdown).

The constraint, one row per block, is:

```text
flow_b ≤ slope × efin + intercept
```

where `flow_b` is the discharge of the waterway or turbine in block b
[m³/s], `efin` the reservoir's end-of-stage volume [hm³], and
slope / intercept come from the active piecewise-linear segment.  The
segment is selected by the initial volume when the LP is built and by
the average volume `(eini + efin) / 2` of the previous solve between
SDDP iterations.

Generalizes the PLP "Ralco" constraint (`plpralco.dat`).

**JSON array name:** `reservoir_discharge_limit_array`

| Field       | Type    | Units   | Required | Description |
|-------------|---------|---------|----------|-------------|
| `uid`       | integer | —       | Yes      | Unique identifier |
| `name`      | string  | —       | Yes      | Discharge limit element name |
| `active`    | boolean | —       | No       | Whether the element is active |
| `waterway`  | integer\|string | — | One of | Source waterway UID or name (classic Reservoir → Waterway topology) |
| `turbine`   | integer\|string | — | One of | Source turbine (built-in waterway mode, `junction_a`); exactly one of `waterway` / `turbine` |
| `reservoir` | integer\|string | — | Yes   | Associated reservoir UID or name |
| `segments`  | array   | —       | No       | Piecewise-linear segments |

Each segment has:

| Field       | Type   | Units        | Description |
|-------------|--------|-------------|-------------|
| `volume`    | number | hm³         | Volume breakpoint |
| `slope`     | number | m³/s / hm³  | Discharge limit slope |
| `intercept` | number | m³/s        | Discharge limit intercept |

### 3.15 Generator Profile

A time-varying capacity-factor profile for a generator.

| Field       | Type                | Units | Required | Description |
|-------------|---------------------|-------|----------|-------------|
| `uid`       | integer             | —     | Yes      | Unique identifier |
| `name`      | string              | —     | Yes      | Profile name |
| `active`    | boolean             | —     | No       | Whether the profile is active |
| `generator` | integer\|string     | —     | Yes      | Associated generator UID or name |
| `profile`   | number\|array\|string| p.u. | Yes      | Capacity-factor profile (0–1) |
| `scost`     | number\|array\|string| $/MWh| No       | Short-run generation cost override |

### 3.16 Demand Profile

A time-varying load-shape profile for a demand element.

| Field    | Type                | Units | Required | Description |
|----------|---------------------|-------|----------|-------------|
| `uid`    | integer             | —     | Yes      | Unique identifier |
| `name`   | string              | —     | Yes      | Profile name |
| `active` | boolean             | —     | No       | Whether the profile is active |
| `demand` | integer\|string     | —     | Yes      | Associated demand UID or name |
| `profile`| number\|array\|string| p.u. | Yes      | Load-scaling profile (0–1) |
| `scost`  | number\|array\|string| $/MWh| No       | Short-run load-shedding cost override |

#### Capacity Profile (`capacity_profile_array`)

The kind-tagged form of the two profiles above: one element type for
any owner.  It behaves exactly like a Generator Profile or a Demand
Profile of the same owner (output keeps the `GeneratorProfile` /
`DemandProfile` class names).

| Field        | Type                 | Units | Required | Description |
|--------------|----------------------|-------|----------|-------------|
| `uid`        | integer              | —     | Yes      | Unique identifier |
| `name`       | string               | —     | Yes      | Profile name |
| `active`     | boolean              | —     | No       | Whether the profile is active |
| `owner_kind` | string               | —     | Yes      | `"generator"` or `"demand"` |
| `owner`      | integer\|string      | —     | Yes      | Owner UID or name |
| `profile`    | number\|array\|string| p.u.  | Yes      | Capacity-factor profile per (scenario, stage, block) |
| `scost`      | number\|array\|string| $/MWh | No       | Slack cost override (`spillover` / `unserved`) |

### 3.17 Reserve Zone

A spinning-reserve requirement zone.

| Field    | Type                | Units  | Required | Description |
|----------|---------------------|--------|----------|-------------|
| `uid`    | integer             | —      | Yes      | Unique identifier |
| `name`   | string              | —      | Yes      | Zone name |
| `active` | boolean             | —      | No       | Whether the zone is active |
| `urreq`  | number\|array\|string| MW    | No       | Up-reserve requirement |
| `drreq`  | number\|array\|string| MW    | No       | Down-reserve requirement |
| `urcost` | number\|array\|string| $/MW  | No       | Up-reserve shortage penalty |
| `drcost` | number\|array\|string| $/MW  | No       | Down-reserve shortage penalty |
| `urmin` / `drmin` | number\|array\|string| MW | No | Requirement floor (Min-Provision) |
| `urreq_planes` / `drreq_planes` | array of objects | — | No | Dynamic requirement $R \ge \max_k$ plane$_k$; each object has `alpha` [MW], `demand_coef` [MW/MW], `inertia_coef` [MW/MWs], `contingency_coef` [MW/MW], `flow_coef` [MW/MW], all scalar\|array\|filename schedules |
| `load_term` | string | — | No | `"exogenous"` (default: load is a parameter) or `"endogenous_generation"` (PLEXOS-compat, creates negative LMPs) |
| `system_load` | number\|array\|string | MW | No | Given plane load $D$ (overrides the demand sum) |
| `demand_load_factor` | number | p.u. | No | $D$ = factor × Σ demand lmax (default **1.05**: conservative, over-sizes rather than under-sizes the reserve; CEN PCP ratio 1.025–1.05; `endogenous_generation` default 1) |
| `demands` | array | — | No | Demands summed into $D$ (default: all but battery charge) |
| `inertia_zone` | integer\|string | — | No | InertiaZone whose provisions give the inertia term |
| `inertia_term` | string | — | No | Plane inertia $I$: `"commitment"` (default, CEN B.1: $\sum I_c u_c$ over the zone's provisions, $I_c = \mathrm{pf}\cdot\min$(`provision_max`, pmax); uncommitted units count only when forced on; with a relaxed Commitment it can price buses negative — `validate_planning` warns), `"exogenous"` (data: `system_inertia`, else the conservative must-run sum, with a warning; the remedy for that risk), `"endogenous"` (PLEXOS-compat $`\sum \mathrm{pf}\,r`$, $r \le p$; couples dispatch, can price buses negative).  Only the CPF planes — an InertiaZone's own minimum stays commitment-based |
| `system_inertia` | number\|array\|string | MWs | No | Given plane inertia $I$ for `inertia_term: "exogenous"` (missing blocks read 0, the most conservative value) |
| `contingency_generators` | array | — | No | Up contingency: $C \ge p_g$ for each listed generator |
| `contingency_demands` | array | — | No | Down contingency: $C \ge$ load of each listed demand (e.g. `bess_dem`) |
| `urcontingencies` / `drcontingencies` | array of objects | — | No | Contingency candidates (PLEXOS `*_Comparison`): `{name, generators, generator_coefs, demands, demand_coefs, lines, line_coefs, offset}`, $`C \ge \sum a\,x + \mathrm{offset}`$ (coefs default 1) |
| `requirement_sense` | string | — | No | `"ge"` (default) or `"eq"`: equality provision balance (PLEXOS `*MinProvision` Sense 0) |
| `ursurplus_cost` / `drsurplus_cost` | number\|array\|string | $/MW | No | Surplus penalty of an `"eq"` balance (no column when unset: provision pinned).  Ignored with planes: $R$ absorbs the excess (`validate_planning` warns) |
| `contingency_includes_reserve` | boolean | — | No | $C \ge a(p + r)$: the lost unit's provision into this zone counts (default false, as PLEXOS) |
| `flow_lines` | array | — | No | Lines whose signed flow sum is the `flow_coef` term.  **Couples dispatch into the requirement** (the term enters the LMP spread; `validate_planning` warns).  Decoupled alternative: an exogenous `alpha` schedule (expected flow or fixed MW contingency) |

Example (CEN CPF+@10s, two of the twelve planes; see
[formulation §5.9](formulation/mathematical-formulation.md)):

```json
{"uid": 1, "name": "cpf10s", "urcost": 5000,
 "urreq_planes": [
   {"alpha": 516.0, "demand_coef": -0.0366, "inertia_coef": -0.0123,
    "contingency_coef": 1.25},
   {"alpha": 219.16, "demand_coef": -0.02064, "inertia_coef": -0.003164,
    "contingency_coef": 0.928}],
 "demand_load_factor": 1.025, "inertia_zone": "sen",
 "contingency_generators": ["unit_a", "unit_b", "bess_gen"]}
```

Outputs (planes mode, `ReserveZone/`): `urequirement_sol`, the plane
duals `urplane<k>_dual`, `urplane_binding_sol`, `inertia_sol`, and the
native requirement credit `reserve_credit_sol` [$/MWh] (the LMP shift
$\ell \sum_k \delta^D_k \mu_k$ of the endogenous load term, the same at
every bus; 0 with the exogenous default), `credit_transfer_sol` [\$]
(credit × generated energy) and, with `flow_lines`, `flow_credit_sol`
(the extra LMP spread across the corridor).

A plane term whose support is missing (`inertia_coef` without an
inertia source, `contingency_coef` without candidates, `flow_coef`
without `flow_lines`) is an error under `constraint_mode` strict (both
in `validate_planning` and when the LP is built) and a warning in normal
mode, where the term is dropped; `contingency_coef` must be ≥ 0.  Every
dispatch-coupling channel is reported by `validate_planning` according to
`model_options.reserve_coupling` (`warn` default, `error`, `off`).

The load term is exogenous by default so that a marginal MWh of demand
never changes the requirement (no negative LMPs); see CEN Minuta
GM-DPRO Nº05-2026
(<https://www.coordinador.cl/wp-content/uploads/2026/06/Minuta_GM-DPRO_No05-2026_Modelacion_y_Asignacion_de_SSCC_CF-ISSCC2026.pdf>).

**Stepwise reserve demand curve (ORDC).**  There is no dedicated
demand-curve element: a priced zone (`urreq` + `urcost`) is one ORDC step
exactly — its requirement column $0 \le s \le$ `urreq` costs $-c$, i.e.
the step's value, and the zone adds $+c \cdot$ `urreq` as an objective
constant so the reported objective is the shortage penalty.  A concave
ORDC with steps (width $w_k$, price $c_k$, decreasing) is therefore one
zone per step, `urreq` $= w_k$, `urcost` $= c_k$, and one provision per
eligible unit and step, all with `shared_headroom`.  The objective equals
the welfare form ($\text{cost} - \sum_k c_k s_k$) plus the constant
$\sum_t \sum_k c_k w_k \Delta t$.  `sienna2gtopt reserves` maps
PowerSimulations' `StepwiseCostReserve` this way and is cross-checked
against it (`tools/test_sienna_vs_gtopt.py`).

### 3.18 Reserve Provision

A generator's contribution to reserve zones.

| Field                  | Type                | Units  | Required | Description |
|------------------------|---------------------|--------|----------|-------------|
| `uid`                  | integer             | —      | Yes      | Unique identifier |
| `name`                 | string              | —      | Yes      | Provision name |
| `active`               | boolean             | —      | No       | Whether the provision is active |
| `generator`            | integer\|string     | —      | Yes¹     | Associated generator UID or name (¹ or `battery` / `capacitor`, see below) |
| `reserve_zones`        | string              | —      | Yes      | Comma-separated reserve zone UIDs or names |
| `urmax`                | number\|array\|string| MW    | No       | Maximum up-reserve offer |
| `drmax`                | number\|array\|string| MW    | No       | Maximum down-reserve offer |
| `ur_capacity_factor`   | number\|array\|string| p.u.  | No       | Up-reserve capacity factor |
| `dr_capacity_factor`   | number\|array\|string| p.u.  | No       | Down-reserve capacity factor |
| `ur_provision_factor`  | number\|array\|string| p.u.  | No       | Up-reserve provision factor |
| `dr_provision_factor`  | number\|array\|string| p.u.  | No       | Down-reserve provision factor |
| `urcost`               | number\|array\|string| $/MW·h | No      | Up-reserve direct provision cost (wear, regulation VOM; **not** the opportunity cost, which the LP prices).  Must be ≥ 0 |
| `drcost`               | number\|array\|string| $/MW·h | No      | Down-reserve direct provision cost.  Must be ≥ 0 |
| `ur_zone_factors` / `dr_zone_factors` | array of numbers | p.u. | No | Per-zone effectiveness factor, parallel to `reserve_zones` (default 1) |
| `shared_headroom`      | boolean             | —      | No       | One headroom row shared by all flagged provisions of the generator |
| `offline`              | boolean             | —      | No       | Cold up reserve: no headroom row, $r \le$ urmax·(1−u) |
| `symmetric`            | boolean             | —      | No       | $r^{up} = r^{dn}$ |
| `urmax_response` / `drmax_response` | number\|array\|string | MW | No | Native BESS only: cap on the discharge-side part (PLEXOS Max Response) |
| `urmax_charge_response` / `drmax_charge_response` | number\|array\|string | MW | No | Native BESS only: cap on the charge-side part (PLEXOS Max Charge Response) |
| `ur_energy_usage` / `dr_energy_usage` | number\|array\|string | MWh/MW/h | No | Native BESS only: deployment energy of this provision charged to the SoC; overrides the Battery `reserve_energy_usage_up/down` |
| `ur_partload_cost` / `dr_partload_cost` | number\|array\|string | $/MW·h | No | SSCC known cost: part-load efficiency penalty of holding reserve, added to the provision cost (default off, ≥ 0) |
| `ur_activation_factor` / `dr_activation_factor` | number\|array\|string | MWh/MW·h | No | SSCC: activation factor γ ∈ [0, 1], expected energy deployed per MW·h held (default 0) |
| `ur_activation_cost` / `dr_activation_cost` | number\|array\|string | $/MWh | No | SSCC known cost: cost of the deployed energy, adds γ·cost. Unset with γ set: generator SRMC (fuel + VOM) for up, 0 for down |
| `ur_degradation_cost` / `dr_degradation_cost` | number\|array\|string | $/MWh | No | SSCC known cost: degradation per MWh of deployed throughput (BESS), adds γ·cost (needs γ) |

**SSCC known variable costs.**  The provision column cost becomes
`urcost + ur_partload_cost + ur_activation_factor·(ur_activation_cost +
ur_degradation_cost)` (down alike); every term is off unless set.  Each term
is written separately as `ReserveProvision/{up,dn}_{partload,activation,degradation}_cost_sol`
[$/h = adder × reserve held], so an SSCC cost analysis can split
θ = known variable costs + derived maintenance delta (`gtopt_usage theta`).
`urcost` then holds only the remaining direct (wear) cost.  The part-load
penalty can alternatively be represented by the generator's piecewise heat
rate (`heat_rate_segments`): holding reserve keeps the unit on a costlier
segment, which the LP prices without an adder — use one or the other, not
both.  The activation cost is an *expected* cost of deployment; the deployed
energy itself is not dispatched in the LP.

**Per-service costs on one unit (CPF / CSF / CTF).**  A unit that offers
several services with different costs gets **one provision per service**
(one zone each), all with `shared_headroom: true`.  Each provision keeps its
own `urcost` / `drcost`, and the services share one headroom pair
$p + \sum_s r^{up}_s \le \bar P(u)$, $p - \sum_s r^{dn}_s \ge \underline P(u)$.
A single provision listing several zones has ONE column per direction that
counts towards all its zones at once (nested products, `*_zone_factors`) and
its cost is paid once — use it for nested requirements of the same service,
not for services priced apart.  Negative `urcost` / `drcost` are rejected
(validation and LP build).

```json
"reserve_provision_array": [
  {"uid": 1, "name": "U1_cpf", "generator": "U1", "reserve_zones": ["cpf"],
   "urmax": 30, "ur_provision_factor": 1, "urcost": 2.1,
   "shared_headroom": true},
  {"uid": 2, "name": "U1_csf", "generator": "U1", "reserve_zones": ["csf"],
   "urmax": 60, "ur_provision_factor": 1, "urcost": 3.4,
   "shared_headroom": true}
]
```

#### Reactive and fault-level reserve (same zones and provisions)

A ReserveZone can also require **reactive (voltage-support) reserve**
and a **minimum fault level** (system strength) on top of — or instead
of — its active reserve.  The default is to reuse the case's reserve
zones and provisions: a provision linked to the zone gives every
quantity the zone requires, with defaults from its device.  Every field
below is optional; without them the LP and outputs are unchanged.  The
requirements are entered exactly like `urreq` (scalar, per-(stage,
block) array, or a `ReserveZone/<field>.parquet|csv` schedule file); the
AC-check calibration (`model_options.ac_check_calibrate`, §4.6 of
[monolithic](methods/monolithic.md)) can raise them but never lowers a
given value.

| ReserveZone field | Type | Units | Description |
|---|---|---|---|
| `reactive_req` | number\|array\|string | MVAr | Reactive injection (capacitive) reserve requirement |
| `reactive_absorb_req` | number\|array\|string | MVAr | Reactive absorption (inductive) reserve requirement |
| `reactive_cost` | number\|array\|string | $/MVAr·h | Shortage penalty (both directions; unset: `reserve_shortage_cost`, else hard) |
| `reactive_kind` | string | — | `"static"` (default) or `"dynamic"` (capacitor banks do not count) |
| `fault_level_req` | number\|array\|string | MVA | Minimum fault level (short-circuit MVA) |
| `fault_level_cost` | number\|array\|string | $/MVA·h | Fault-level shortage penalty |
| `scr_min` | number\|array\|string | p.u. | Minimum SCR: adds `scr_min`·Σ capacity of `ibr_generators` (an expandable IBR with its capacity column) |
| `ibr_generators` | array | — | Inverter-based generators of the SCR term |
| `fault_level_base` | number\|array\|string | MVA | Fault level $S_0$ from sources that are not provisions (subtracted; unset: 0 or the calibrated Z-bus value) |
| `buses`, `pilot_bus` | array, id | — | Bus set / pilot bus of the zone (calibration only; default: the provisions' buses, the worst bus) |
| `auto_calibrate` | boolean | — | Let `ac_check_calibrate` raise the reactive requirement and set unset factors (default false) |

| ReserveProvision field | Type | Units | Description |
|---|---|---|---|
| `generator` / `battery` / `capacitor` | id | — | Exactly one source.  A synchronous condenser is a Generator with `pmax: 0` and expansion (capacity in MVA); `battery` uses the battery's discharge generator (grid-forming inverter); `capacitor` gives static reactive reserve only (never in a `dynamic` zone, never fault level; a reactor, `q_step < 0`, gives absorption) |
| `reactive_max` | number\|array\|string | MVAr | Injection capability (default `Generator.qmax`, else `smax`, else the capacity; capacitor: $V_{min}^2$·size) |
| `reactive_absorb_max` | number\|array\|string | MVAr | Absorption capability (default \|`Generator.qmin`\|) |
| `reactive_factor` | number\|array\|string | p.u. | Effectiveness $w$ (default 1; 0 disables) |
| `reactive_cost` | number\|array\|string | $/MVAr·h | Provision cost |
| `fault_level_max` | number\|array\|string | MVA | Online MVA $S_g$ (default `smax`, else the capacity) |
| `fault_level_factor` | number\|array\|string | MVA/MVA | Contribution $c$ per MVA online (default $1/x''_d$; `battery` 1.5) |
| `xdpp` | number | p.u. | Subtransient reactance $x''_d$ on the machine base (default 0.2) |
| `fault_level_cost` | number\|array\|string | $/MVA·h | Provision cost |

Capability rows (per block): a committed unit $`q \le S\,u`$; an
expandable generator / bank $`q \le \kappa\,\text{capainst}`$ ($\kappa$ =
\|q-limit\|/`capmax` with a Generator `qmax`/`qmin`, 1 for a condenser,
$V_{min}^2$ for a bank); an uncommitted unit with `pmin` > 0
$`p \ge (p_{min}/S)\,q`$; otherwise $0 \le q \le S$.  Outputs:
`ReserveZone/{q,qa,fl}requirement_{sol,dual}` (the dual is the price of
voltage support / system strength) and
`ReserveProvision/{q,qa,fl}provision_sol`.  Example (case
[`reserve_ac_support`](../cases/reserve_ac_support/README.md)): one zone
with active, reactive and fault-level requirements served by a
generator, a capacitor bank, a condenser candidate and a grid-forming
battery:

```json
"reserve_zone_array": [
  {"uid": 1, "name": "north", "urreq": 20, "urcost": 500,
   "reactive_req": [[60, 40]], "reactive_cost": 2000,
   "scr_min": 3, "ibr_generators": ["pv"], "fault_level_cost": 5000}
],
"reserve_provision_array": [
  {"uid": 1, "name": "g1_res", "generator": "g1", "reserve_zones": ["north"],
   "urmax": 30, "xdpp": 0.25},
  {"uid": 2, "name": "cap_res", "capacitor": "cap", "reserve_zones": ["north"]},
  {"uid": 3, "name": "sc_res", "generator": "sc", "reserve_zones": ["north"]},
  {"uid": 4, "name": "bess_res", "battery": "bess", "reserve_zones": ["north"],
   "fault_level_max": 50, "reactive_max": 50}
]
```

---

### 3.18 bis Inertia Zone (commitment-dependent requirement)

Besides `uid`, `name`, `active`, `requirement` [MWs] and `cost`
[$/MWs], an `inertia_zone_array` entry accepts:

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `requirement_credits` | array of objects | — | No | Relief steps `{name, generators, units, credit, integer}`: the requirement drops by `credit` [MWs]·y with `units·y ≤ Σ u_g` over `generators`; `integer: true` = exact step (binary y), default continuous as PLEXOS |

Example (Norte Grande, 13 400 / 9 500 / 7 500 MWs for 0–1 / 2–3 / ≥ 4
Guacolda units):

```json
{"uid": 2, "name": "norte_grande", "requirement": 13400,
 "requirement_credits": [
   {"generators": ["GUACOLDA_1", "GUACOLDA_2", "GUACOLDA_3",
                   "GUACOLDA_4", "GUACOLDA_5"],
    "units": 2, "credit": 3900, "integer": true},
   {"generators": ["GUACOLDA_1", "GUACOLDA_2", "GUACOLDA_3",
                   "GUACOLDA_4", "GUACOLDA_5"],
    "units": 4, "credit": 2000, "integer": true}]}
```

---

### 3.19 User Constraint

User-defined linear constraints applied to the LP formulation.
See **[User Constraints](user-constraints.md)** for the full syntax
reference and examples.

**Warning: user constraints can break the LP.**  A user row can bring
numerical problems (coefficients of very different size, mixed units),
singularity or degeneracy (rows that repeat or depend on the built-in
balances) and infeasibility.  Before adding one:

1. write it in physical units and let gtopt scale the columns;
2. prefer an inequality, and never restate a balance the model has;
3. make it soft with a `penalty` in the range of the other costs;
4. test on a small case and check the `LP_QUALITY` lines and kappa.

See
[User constraints in LP numerics](methods/lp-numerics.md#68-user-constraints)
for the reasons and a real incident.

| Field         | Type            | Unit  | Required | Description |
|---------------|-----------------|-------|----------|-------------|
| `uid`         | integer         | —     | Yes      | Unique identifier |
| `name`        | string          | —     | Yes      | Human-readable constraint name |
| `active`      | boolean         | —     | No       | Activation flag (default: true) |
| `expression`  | string          | —     | Yes      | Constraint expression in AMPL-inspired syntax |
| `description` | string          | —     | No       | Free text |
| `constraint_type` | string      | —     | No       | Scaling hint: `power` (default), `energy`, `raw`, `unitless` |
| `penalty`     | number          | $/unit | No      | When > 0 the constraint is soft: violations are paid at this price (weighted by probability, discount and block duration like every cost) |
| `penalty_class` | string        | —     | No       | Penalty unit: `raw` (default) or `hydro_flow` |
| `rhs`         | number\|array\|string | — | No    | Right-hand side per stage and block; replaces the number at the end of `expression` where set |
| `scope`       | string          | —     | No       | Row granularity: `block` (default), `stage`, `phase`, `global` |
| `active_stages` | array\|string | 0/1  | No       | Per-stage on/off (`[0, 1, 1]` or a file field); a stage with 0 gets no row. Combined with `active` |
| `daily_sum`   | boolean         | —     | No       | One row per 24 h day instead of one per block (with `constraint_type: energy` the terms are weighted by block duration) |
| `directive`   | object          | —     | No       | Typed constraint-family directive (`kind`, …); see [User Constraints](user-constraints.md) |
| `slack_name`  | string          | —     | No       | Name of the slack column of a soft constraint (LP labels only) |

**System-level fields:**

| Field                     | Type            | Description |
|---------------------------|-----------------|-------------|
| `user_constraint_array`   | array           | Inline array of UserConstraint objects |
| `user_constraint_file`    | string          | Path to external JSON file with constraint array |
| `user_constraint_files`   | array of string | Paths to multiple external JSON files with constraint arrays |

### 3.20 Flow Right

Water-right constraints on waterway flow (m³/s).  See
**[Irrigation Agreements](irrigation-agreements.md)** for the full reference.

**JSON array name:** `flow_right_array`

| Field        | Type            | Units | Required | Description |
|--------------|-----------------|-------|----------|-------------|
| `uid`        | integer         | —     | Yes      | Unique identifier |
| `name`       | string          | —     | Yes      | Flow right name |
| `active`     | boolean         | —     | No       | Activation flag (default: true) |
| `purpose`    | string          | —     | No       | Metadata tag (`irrigation`, `generation`, `environmental`, …) |
| `junction_a` | integer\|string | —     | No       | Source junction (the served flow is withdrawn there) |
| `direction`  | integer         | —     | No       | Sign in user-constraint flow balances: `+1` supply, `-1` withdrawal |
| `fmin`       | number\|array\|string | m³/s | No | Hard lower bound on the served flow (default 0) |
| `fmax`       | number\|array\|string | m³/s | No | Hard upper bound; unset = `target` when set, else `fmin` |
| `target`     | number\|array\|string | m³/s | No | Soft kink: below it `fcost` applies, above it `uvalue` (legacy alias `discharge`) |
| `fcost`      | number\|array\|string | $/m³/s·h | No | Penalty on the shortfall below `target`; unset = `model_options.hydro_spill_cost` on blocks with `target > 0` |
| `uvalue`     | number\|array\|string | $/m³/s·h | No | Value of flow above `target` (positive = benefit, negative = cost); formerly `use_value` |
| `flow_mode`  | string          | —     | No       | `per_block` (default), `stage_average` (kink and costs on the stage-average flow), `stage_uniform` (one flow for the whole stage). Legacy `use_average: true` = `stage_average` |
| `priority`   | number          | —     | No       | Allocation priority (metadata for ordering) |
| `bound_rule` | object          | —     | No       | Volume- or month-dependent bound, see [RightBoundRule](#right-bound-rule) |
| `junction_b` | integer\|string | —     | No       | Return junction (carry mode and/or the opt-in bypass) |
| `consumptive`| boolean         | —     | No       | `false` returns the served flow to `junction_b` (default: true) |
| `use_bypass` | boolean         | —     | No       | Opt-in pass-through arc `junction_a → junction_b` (default: off; implied by `bypass_cost`/`bypass_fmax`) |
| `bypass_cost`| number          | $/m³/s·h | No    | Cost on the bypass arc (default: 0) |
| `bypass_fmax`| number          | m³/s  | No       | Capacity of the bypass arc (default: unbounded) |

**Outputs** (`FlowRight/`): `flow_sol` / `flow_cost`, `fail_sol`,
`excess_sol`, `flow_kink_dual`, and — only when the bypass is built —
`bypass_sol` / `bypass_cost` (the pass-through flow, needed to close the
`junction_a` / `junction_b` balances from the output).

See [irrigation-agreements.md](irrigation-agreements.md) for details and examples.

### 3.21 Volume Right

Water-right ledgers in volume (hm³): a "dummy reservoir" that tracks the
accumulated entitlement, optionally carried between phases as an SDDP
state.  See **[Irrigation Agreements](irrigation-agreements.md)** for the
full reference.

**JSON array name:** `volume_right_array`

| Field        | Type            | Units | Required | Description |
|--------------|-----------------|-------|----------|-------------|
| `uid`        | integer         | —     | Yes      | Unique identifier |
| `name`       | string          | —     | Yes      | Volume right name |
| `active`     | boolean         | —     | No       | Activation flag (default: true) |
| `purpose`    | string          | —     | No       | Metadata tag (`irrigation`, `economy`, …) |
| `reservoir`  | integer\|string | —     | No       | Physical source reservoir: the right's extraction leaves its balance |
| `right_reservoir` | integer\|string | — | No     | Parent VolumeRight whose balance receives this right's flow (with `direction`); must appear earlier in the array |
| `direction`  | integer         | —     | No       | `+1` supply / `-1` withdrawal in the parent balance |
| `emin` / `emax` | number\|array\|string | hm³ | No | Bounds on the accumulated volume |
| `ecost`      | number\|array\|string | $/hm³ | No | Holding cost of the accumulated volume |
| `eini` / `efin` | number       | hm³   | No       | Initial volume / end-of-horizon minimum (`efin_cost` makes it soft) |
| `soft_emin` / `soft_emin_cost` | number\|array\|string | hm³, $/hm³ | No | Soft floor and its penalty |
| `demand`     | number\|array\|string | hm³/stage | No | Required delivery per stage; shortfall pays `fail_cost` |
| `fmax`       | number\|array\|string | m³/s | No | Maximum extraction rate |
| `fail_cost`  | number          | $/hm³ | No       | Penalty on unmet `demand` |
| `saving_rate`| number\|array\|string | m³/s | No | Economy rights: maximum rate at which unused rights become savings |
| `forfeit`    | boolean         | —     | No       | Free disposal of unused rights (keeps the state value ≥ 0); default `false` |
| `flow_conversion_rate` | number | hm³/(m³/s·h) | No | Default `0.0036` |
| `use_state_variable` | boolean | —   | No       | Carry the ledger between phases (SDDP state) |
| `annual_standing_loss` | number\|array\|string | p.u./year | No | Ledger decay |
| `reset_month` | string         | —     | No       | Calendar month at which the right is re-provisioned (to `reset_value`, else the `bound_rule` value, else `emax`) |
| `reset_monthly` | boolean      | —     | No       | Re-provision at every new calendar month (not with a `bound_rule` provision) |
| `reset_value` | number         | hm³   | No       | Explicit provision at reset (e.g. `0` for an up-counter) |
| `reset_debit_right` | integer\|string | — | No    | Right whose incoming volume is subtracted from this right's provision at reset |
| `reset_credit_right` | integer\|string | — | No   | Right whose remaining volume is credited at reset: provision = min(`emax`, own + credit) |
| `priority`   | number          | —     | No       | Allocation priority (metadata) |
| `bound_rule` | object          | —     | No       | See [RightBoundRule](#right-bound-rule) |

#### Right bound rule

`bound_rule` (on FlowRight and VolumeRight) is a piecewise-linear
function `bound = min(cap, max(floor, constant_k + slope_k · x))` over
segments `{volume, slope, constant}` sorted by their breakpoint
`volume`.  The input `x` depends on `axis`:

| Field      | Default            | Description |
|------------|--------------------|-------------|
| `axis`     | `reservoir_volume` | `reservoir_volume` (stage-start volume of `reservoir`) or `stage_month` (calendar month of the stage; needs stage months) |
| `reservoir`| —                  | Reservoir whose volume drives the rule (required for `reservoir_volume`) |
| `segments` | `[]`               | Breakpoints `{volume, slope, constant}`; empty = no effect |
| `cap`      | unset              | Upper cap of the computed bound |
| `floor`    | `0`                | Lower floor of the computed bound |

Rules are re-evaluated in `update_lp` each SDDP iteration from the
stage-start volume.  The agreements' coupling rows are user constraints,
usually loaded from PAMPL files that use named sets and `state(var)`
(see [User Constraints](user-constraints.md)).

See [irrigation-agreements.md](irrigation-agreements.md) for details and examples.

### 3.22 User Parameter

Named scalar parameters usable in user constraint expressions.

**JSON array name:** `user_param_array`

| Field          | Type      | Units | Required | Description |
|----------------|-----------|-------|----------|-------------|
| `name`         | string    | —     | Yes      | Parameter name (used in constraint expressions) |
| `value`        | number    | —     | No       | Scalar value; with `stage_uids`, the default for stages without an entry |
| `monthly`      | number[]  | —     | No       | 12 values (January … December), resolved by the stage's `month` |
| `stage_uids`   | integer[] | —     | No       | Stage-indexed keys (parallel to `stage_values`) |
| `stage_values` | number[]  | —     | No       | Stage-indexed values (parallel to `stage_uids`) |

Set one of `value`, `monthly` or the `stage_uids` / `stage_values` pair.
A stage-indexed parameter without `value` is an error on a stage that
has no entry.  Example:

```json
{"name": "p", "value": 0, "stage_uids": [2, 5], "stage_values": [40, 35]}
```

### 3.23 Commitment

Unit commitment parameters for a generator, a dispatchable demand or one
operating mode of a battery (charge / discharge).  Each entry links to
exactly one target and enables binary on/off scheduling with startup/shutdown costs,
ramp constraints, and minimum up/down times on stages with
`chronological: true`.  On a non-chronological stage the same element
uses the per-block formulation (status `u` per block, `p ≤ Pmax·u`,
`p ≥ pmin·u`, no-load cost per block; startup / shutdown / ramp / min
up-down data ignored).  The
deprecated `simple_commitment_array` (`dispatch_pmin` → `pmin`) is read as
Commitments.

The same fields and semantics apply to every target (one u/v/w model).
A battery with per-mode options writes two commitments:

```json
"commitment_array": [
  {"uid": 1, "name": "uc_bess_gen", "battery": "bess", "mode": "discharge",
   "relax": false, "min_up_time": 2},
  {"uid": 2, "name": "uc_bess_dem", "battery": "bess", "mode": "charge",
   "relax": false, "startup_cost": 5}
]
```

`Battery.commitment: true` with `model_options.battery_commitment_model =
"commitment"` is shorthand for exactly this pair with default fields; the
default `"converter"` keeps the legacy expansion (Converter `u_charge`).

> **Full documentation**: See [Unit Commitment Guide](unit-commitment.md)
> for the mathematical formulation, worked examples, and advanced features.

**JSON array name:** `commitment_array`

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | No | Human-readable name |
| `active` | boolean | — | No | Whether this commitment is active (default: `true`) |
| `generator` | integer\|string | — | One target | Foreign key to Generator (uid or name).  Exactly one of `generator`, `demand`, `battery` is set |
| `demand` | integer\|string | — | One target | Foreign key to a dispatchable Demand: the served load is gated (`load ≤ lmax·u`, `load ≥ pmin·u`).  `Demand.lmin` stays a hard floor (use `pmin`).  Generator-only fields (`noload_fuel`, `uc_formulation = "power_based"`, trajectories) are rejected |
| `battery` | integer\|string | — | One target | Foreign key to a Battery: commits one operating mode (`mode`).  Unified batteries: the mode's floor (`pmin_discharge` / `pmin_charge`) becomes this commitment's `pmin` when unset; a discharge-mode commitment replaces the synthetic `uc_<bat>_gen` (name it `uc_<bat>_gen` if user constraints reference that name).  Multi-element batteries resolve through their Converter |
| `mode` | string | — | No | With `battery`: `"discharge"` (default) or `"charge"`.  At most one commitment per battery mode |
| `startup_cost` | number\|array\|string | $/start | No | Cost per startup event |
| `shutdown_cost` | number\|array\|string | $/stop | No | Cost per shutdown event |
| `noload_cost` | number | $/hr | No | Fixed hourly cost when committed |
| `startup_wear_cost` | number\|array\|string | $/start | No | Wear part of one start, kept apart from `startup_cost` (output `Commitment/startup_wear_cost`); >= 0. Default off |
| `wear_hour_cost` | number\|array\|string | $/h | No | Operation wear `a` per committed hour (term `a·u`); >= 0. Default off |
| `wear_load_cost` | number\|array\|string | $/MWh | No | Operation wear `b` per MWh above the committed floor (term `b·(p − Pmin·u)`), any sign (`b < 0` = low-load penalty); `a + b·(Pmax − Pmin)` must be >= 0. Output `Commitment/operation_wear_cost` ($/h). Default off |
| `pmin` | number\|array\|string | MW | No | Minimum stable level while committed (`p ≥ pmin·u`), per stage and block. Unset: the generator's own lower bound. `Generator.pmin` stays an unconditional floor |
| `noload_fuel` | number | fuel unit/h | No | No-load fuel burn while committed (PLEXOS `Heat Rate Base`); counted in `Fuel` offtake and fuel-basis emissions (`noload_fuel · u · Δt`), not re-priced (cost stays in `noload_cost`) |
| `min_up_time` | number | hours | No | Minimum online duration after startup |
| `min_down_time` | number | hours | No | Minimum offline duration after shutdown |
| `ramp_up` | number | MW/hr | No | Normal ramp-up rate |
| `ramp_down` | number | MW/hr | No | Normal ramp-down rate |
| `startup_ramp` | number | MW | No | Max output in startup block (default: Pmax) |
| `shutdown_ramp` | number | MW | No | Max output in shutdown block (default: Pmax) |
| `initial_status` | number | — | No | Initial state: 1.0 = online, 0.0 = offline |
| `initial_hours` | number | hours | No | Hours in current state at t=0 |
| `relax` | boolean | — | No | LP relaxation: u,v,w ∈ [0,1] instead of {0,1} |
| `must_run` | boolean | — | No | Force u = 1 at all times |
| `transition_integrality` | string | — | No | Startup / shutdown integrality for this unit: `auto` (binary), `continuous`, `binary`; unset = `model_options.transition_integrality` (default `auto`) |
| `startup_tier_integrality` | string | — | No | Hot / warm / cold selector integrality: `continuous` or `integer`; unset = `model_options.startup_tier_integrality` (default `continuous`) |
| `fast_start` | boolean | — | No | Fast-start unit for `pricing_mode = "fast_start"` (unset = auto: min up and min down ≤ `fast_start_max_hours`) |
| `commitment_period` | number \| `"auto"` | hours | No | Coarser binary variable resolution. Periods are unions of whole cells (blocks; quadrature cells on `Stage.sampling = "point"` stages): cell k joins period ⌊mid_k/P⌋, so a boundary snaps to the nearer cell end. `"auto"`: P = max(block resolution, ½·min(min_up_time, min_down_time)) |
| `commitment_grid` | string | — | No | `"block"` (one status per block/cell) or `"overlay"` (per `commitment_period`). Default: overlay iff `commitment_period` is set. Point stages: default = uniform grid of max(`commitment_period`, 1 h) by node time; `"block"` / `"cells"` keep the previous per-node / quadrature-cell grids |
| `commitment_breaks` | number[] | h | No | Daily (non-uniform) commitment grid: cell boundaries in hours of the day, [0, 24), strictly increasing, at least one; the last cell wraps around midnight. E.g. `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]` = 23:30–03:30, 03:30–07:30, 07:30–10:30, 10:30–14:30, 14:30–17:30, 17:30–23:30. Nodes (point stages: `Block.time`; block stages: the block midpoint) join the cell of their clock time `Stage.start_hour + t`, half-open [a, b); v / w only at cell boundaries; min up / down count cell hours; cells with no node continue the previous status; on a cyclic whole-day stage the cell straddling the period start is one cell. Precedence: unit `commitment_breaks` > `commitment_period` > `Stage.commitment_breaks` > `model_options.commitment_breaks` > `Block.commitment_cell`. Exclusive with `commitment_period` and `commitment_grid` `"block"` / `"cells"` (validation error). Ignored on non-chronological stages |
| `ramp_allowance` | string | — | No | `"boundary"` (default: only ramp rows crossing a commitment-period boundary get the SU/SD ramp allowance) or `"period"` (every block of a commitment period gets the allowance of its period; older, looser form) |
| `uc_formulation` | string | — | No | Per-unit UC formulation, `"energy_block"` or `"power_based"` (generators only); unset = `model_options.uc_formulation` (default `energy_block`). See [Unit Commitment](unit-commitment.md) |
| `startup_trajectory` | number array | MW | No | `power_based` only: power at successive `trajectory_step` instants of the start-up, before the unit reaches `pmin` (empty = quick start) |
| `shutdown_trajectory` | number array | MW | No | `power_based` only: power at successive instants after leaving `pmin` (last entry normally 0) |
| `trajectory_step` | number | h | No | Spacing of the trajectory samples (default 1) |
| `cycle` | string | — | No | `"none"` (default) or `"stage"`: cyclic UC over the stage (typical day/week): transitions, windows and ramps wrap, no initial state, start costs × `duration / period_hours`. See [unit-commitment](unit-commitment.md) |
| `long_transition` | string | — | Cond. | `"on"`, `"off"` or `"no_uc"`; required for cyclic units whose min up/down time or start window exceeds the typical period (validation error otherwise) |
| `long_transition_schedule` | string[] | — | No | Per-stage `long_transition` (by stage position) |
| `hot_start_cost` | number | $/start | No | Startup cost for hot start |
| `warm_start_cost` | number | $/start | No | Startup cost for warm start |
| `cold_start_cost` | number | $/start | No | Startup cost for cold start |
| `hot_start_time` | number | hours | No | A start is hot when the unit has been offline less than this |
| `cold_start_time` | number | hours | No | A start is cold when the unit has been offline at least this (warm in between) |
| `initial_power` | number | MW | No | Output at `t = 0⁻` used by the first-block ramp rows; unset: `Generator.initial_generation` at the horizon start, else 0 |
| `fixed_status` | number\|array\|string | 0/1 | No | Pin the status `u` per stage and block (`1` on, `0` off); blocks without a value stay free. Wins over `must_run` where set |
| `max_starts` / `min_starts` | integer | starts | No | Hard bounds on the number of starts within each `starts_scope` window |
| `starts_scope` | string\|integer | — | No | Window of `max_starts` / `min_starts`: `hour`, `day`, `week`, `horizon` (default; `month` / `year` are treated as `horizon`), or a window length in hours |
| `ini_hours_up` / `ini_hours_down` | number | hours | No | Informational copy of the source's initial up / down hours (the LP uses `initial_status` and `initial_hours`) |

> **Removed fields**: `pmax_segments`, `heat_rate_segments`, `fuel_cost`
> and `fuel_emission_factor` are no longer `Commitment` fields.
> `transition_status_rows` (boolean or string) is still parsed so old
> files load, but it is ignored with a warning.  The
> piecewise heat rate is set on the `Generator` (`fuel`, `pmax_segments`,
> `heat_rate_segments`) with the fuel price on `Fuel.price`; emissions are
> set with `Fuel.emission_factors[]` or an `EmissionSource` (see
> [Unit Commitment §5](unit-commitment.md#5-piecewise-heat-rate-curves)).

> **Startup tiers** require all five fields (`hot_start_cost`, `warm_start_cost`,
> `cold_start_cost`, `hot_start_time`, `cold_start_time`) to be present.
> If one is missing, or `cold_start_time < hot_start_time` (physically
> invalid), tiers are skipped with a warning and every start is priced at
> the flat `startup_cost` — or, when that is unset, at the largest given
> tier cost (a start is never free).  The tier of a start is chosen from
> the unit's offline time: for a unit off since before the horizon that is
> the in-horizon time before the start plus `initial_hours`, so a
> first-block start after a short initial outage is a hot start.  A unit
> that shut down inside the horizon is offline for the blocks from its
> shutdown to the start.  In both cases the start is hot when offline
> `< hot_start_time`, warm when `hot_start_time ≤` offline
> `< cold_start_time`, and cold otherwise.

### 3.24 Model Options

System-wide modeling options that control the objective and LP relaxation.
The full list is in [Section 1](#1-options).

**JSON path:** `options.model_options`

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `objective_mode` | string | — | No | `"cost"` (default) or `"emissions"`: minimise emissions in tCO₂-eq of the reference zone (`emission_slack_zone`); the other objective terms are read in the same unit. See [Emissions](#325-emissions) |
| `emission_slack_zone` | string | — | No | Reference zone of the emissions objective. Unset = the only zone; a zone name; `"none"` = each zone charged its absolute `price` (1 when unset) |
| `continuous_phases` | string | — | No | Phase range expression for LP relaxation of UC binaries: `"all"`, `"none"`, `"1,3:5"`, etc. Default: `"none"`. See [Relaxation Control](unit-commitment.md#9-relaxation-control) |

### 3.25 Emissions

Emissions are modelled with three arrays in `system` (four with
`allowance_pool_array`) plus generator and
fuel fields.  See [Emissions](emissions.md) for the full guide (global
and local pollutants, marginal emissions) and
[Unit Commitment §6](unit-commitment.md#6-emission-cost-and-cap) for the
LP rows.

**`emission_array`** (`Emission`) — pollutant registry.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Pollutant name (`co2`, `ch4`, `n2o`, `nox`, `so2`, `pm10`, …) |

**`emission_zone_array`** (`EmissionZone`) — system-wide or regional scope
of a price and/or cap.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Zone name |
| `emissions` | array | — | Yes¹ | Covered pollutants: `{emission, weight}`; `weight` is the CO₂-eq factor (GWP-100), default 1.0. |
| `price` | number\|array\|string | $/t | No | Per-tonne price (tax) on every source in the zone |
| `cap` | number\|array\|string | t/stage | No | Cap on total weighted emissions per (scenario, stage). Hard unless `cap_cost` is set |
| `cap_cost` | number\|array\|string | $/t | No | Penalty on emissions above `cap` (soft cap) |
| `allowance_pool` | integer\|string | — | No | FK to an `AllowancePool` (cap-and-trade with banking); replaces the per-stage `cap` row |
| `cap_window` | integer\|string | — | No | Makes `cap` a budget per window of stages: `"annual"`, `"monthly"`, `"horizon"` or a stage count. A cumulative-emissions state (`EmissionZone/cumulative_sol`, an SDDP state variable) resets at each window; the cap row sits at the window's last stage. Excludes `allowance_pool` |
| `buses` | array | — | No | Bus scope (uids or names) for the fuel-derived sources synthesised from `Fuel.emission_factors`: only generators on these buses get a source in this zone. Empty = all buses. Explicit `emission_source_array` rows are not filtered |

¹ Or the single-pollutant shortcut `"emission": "co2"` (weight 1.0).

**`emission_source_array`** (`EmissionSource`) — generator → zone →
pollutant link.  Can also be written inline as `Generator.emissions[]`.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier (optional inline) |
| `name` | string | — | Yes | Source name (optional inline) |
| `generator` | integer\|string | — | Yes | FK to Generator (omitted inline) |
| `zone` | integer\|string | — | Yes | FK to EmissionZone |
| `emission` | integer\|string | — | Yes | FK to Emission; must match an entry of the zone's `emissions` |
| `rate` | number\|array\|string | t/MWh | No | Combustion (stack) rate |
| `upstream_rate` | number\|array\|string | t/MWh | No | Upstream (well-to-tank) rate |
| `fuel_rate` | number\|array\|string | t/fuel unit | No | Combustion factor applied to the generator's fuel burn (per-block or piecewise heat rate); additive with `rate` |
| `upstream_fuel_rate` | number\|array\|string | t/fuel unit | No | Upstream factor applied to the fuel burn |

`Fuel.emission_factors[]` (`{emission, combustion, upstream}` in t per
fuel unit) builds one source per covering zone for every generator with
that `fuel`: a t/MWh `rate` (heat rate × heat content × factor) when
`heat_rate` is a scalar, otherwise (per-block `heat_rate`,
`heat_rate_segments`) a `fuel_rate` (heat content × factor) that the LP
applies to the exact fuel burn, including the piecewise heat-rate
slacks and the committed no-load burn `Commitment.noload_fuel · u`.  Generators
with `fuel_per_block` are skipped with a warning.  Pollutants can be
referenced by name or by uid in zones, sources and fuels; both resolve
against `emission_array`.

Example: a 30 $/t CO₂ price on the whole system and a soft cap of
1500 t per stage:

```json
"emission_array": [{"uid": 1, "name": "co2"}],
"emission_zone_array": [
  {"uid": 1, "name": "system_co2",
   "emissions": [{"emission": "co2", "weight": 1.0}],
   "price": 30.0, "cap": 1500.0, "cap_cost": 200.0}
],
"emission_source_array": [
  {"uid": 1, "name": "g1_co2", "generator": "g1",
   "zone": "system_co2", "emission": "co2", "rate": 0.9}
]
```

Outputs: `EmissionSource/emissions_sol`, `combustion_sol`, `rate_sol`
(and `upstream_sol`, `captured_sol` when used); `EmissionZone/cap_dual`
(the endogenous price of a cap) and `cap_slack_sol` for a soft cap.

**`allowance_pool_array`** (`AllowancePool`) — a bank of emission
allowances (cap-and-trade with banking).  An `EmissionZone` with
`allowance_pool` draws its emissions from the pool instead of a per-stage
`cap` row.  The pool is a storage in tonnes.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid`, `name`, `active`, `type` | | | Yes / Yes / No / No | As for every element (`type`: free regime tag) |
| `emission` | integer\|string | — | No | Pollutant the pool covers (FK to `Emission`) |
| `emin` / `emax` | number\|array\|string | t | No | Bank bounds per (stage, block); `emin` default 0 (no borrowing; negative allows it), `emax` default unbounded |
| `ecost` | number\|array\|string | $/t | No | Holding cost |
| `eini` / `efin` / `efin_cost` | number | t, t, $/t | No | Initial bank, end-of-horizon minimum and its shortfall penalty |
| `soft_emin` / `soft_emin_cost` | number\|array\|string | t, $/t | No | Soft floor and its penalty |
| `annual_standing_loss` | number\|array\|string | p.u./year | No | Bank decay (e.g. a reserve-mechanism withdrawal); default none |
| `delivery` | number\|array\|string | t/stage | No | Free allocation per stage |
| `auction_price` | number\|array\|string | $/t | No | Price of extra allowances bought per block (adds an `auction` column) |
| `auction_cap` | number\|array\|string | t | No | Maximum allowances bought per (stage, block); default unbounded |
| `capacity`, `expcap`, `expmod`, `capmax`, `annual_capcost`, `annual_derating`, `integer_expmod` | | t | No | Pool size and its expansion (rarely used) |
| `use_state_variable` | boolean | — | No | Carry the bank between phases (default `true`) |
| `daily_cycle` | boolean | — | No | Daily-cycle scaling (default `false`) |

**Migrating from `emission_cost` / `emission_cap`.**  The options
`model_options.emission_cost` and `model_options.emission_cap` were
removed and are rejected as unknown.  Use a system-wide zone instead:
`emission_cost: X` becomes `"price": X`, and `emission_cap: Y` becomes
`"cap": Y` (hard) or `"cap": Y, "cap_cost": Z` (soft).
`Generator.emission_rate` still works but is folded into a `co2` source
that goes to the first zone listing `co2` by **uid**, or else to an
automatic unpriced `default_co2` zone; write an explicit
`EmissionSource` to attach it to a priced or capped zone.

### 3.26 Future Cost

The FutureCost element owns the end-of-horizon cost-to-go (the future-cost
function, FCF: α / `varphi_s`) and the boundary cuts that linearise it.  It
is the **single place** where the FCF boundary cuts are configured, for
every planning method: `monolithic`, `sddp`, `cascade` (and the monolithic
fallback of a single-phase SDDP run) all read only the resolved FutureCost
element.  The first active element is used.

**JSON array name:** `future_cost_array`

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `uid` | integer | — | Unique identifier |
| `name` | string | — | Element name (e.g. `"fcf"`) |
| `active` | bool/int | `true` | Inactive elements are skipped |
| `description` | string | — | Free-text provenance |
| `cuts_file` | string | — | Boundary-cut CSV (`iteration,scene,rhs,<state...>`); a relative path resolves against `options.input_directory` for every method |
| `scale_alpha` | number | auto | Scale of the α / `varphi_s` columns; auto-derived from the cut coefficients when unset |
| `mean_shift` | bool | `true` | Rebase α at the reservoirs' `efin` targets; the removed constant `c̄` is added back to the objective |
| `single_cut_equality` | bool | `true` | With a single cut per scene, install it as an equality with α freed (PLEXOS-style terminal value); `false` keeps the `≥` form |
| `sharing` | string | derived | `"per_scene"`, `"shared"` or `"multicut"`; unset → `shared` for `mode = combined`, otherwise `per_scene` |
| `mode` | string | `"separated"` | `"noload"`, `"separated"` (per scene), `"combined"` (broadcast), or `"phi_expectation"` (PLP-literal NVarPhi plane-hydrology φ columns) |
| `iteration_limit` | integer | `0` | Keep only the cuts of the last N iterations of the source run (distinct CSV `iteration` values); `0` = all |
| `missing_cut_var_mode` | string | `"skip_coeff"` | Cut naming an unknown state variable: `"skip_coeff"` (drop the coefficient) or `"skip_cut"` (drop the cut) |
| `valuation` | string | `"end_of_horizon"` | `"end_of_horizon"` or `"present_value"` (apply the last stage's discount factor on load) |
| `use_user_alpha` | bool | `false` | Replace the built-in α by a user-authored `DecisionVariable`; mutually exclusive with `cuts_file` |
| `user_alpha_uid` | integer | — | UID of the user α `DecisionVariable` (required with `use_user_alpha`) |
| `cut_splice` | string | `"auto"` | `"auto"`: rescale the cuts from their manifest to this case (present-value shift, representative phase, units, state names; logged and recorded in the run manifest); `"off"`: load as written.  See [Cut auditing](cut-auditing.md) |
| `cut_scale` | number | — | Manual factor on every rhs / coefficient (replaces the automatic present-value factor) |
| `cut_phase_map` | string | — | Source phase whose cuts form the boundary (`"5"` or `"5:2"`) |
| `cut_state_map` | string | — | State renames `"src:tgt,..."`; `"src:-"` drops a state |
| `cut_source_discount_rate` | number | manifest | Annual discount rate of the source run |
| `cut_pv_offset_hours` | number | `0` | Hours from the source start to this case's start |
| `cut_missing_state` | string | `"drop"` | Cut states with no element here: `"drop"` (warn) or `"fail"` |

**Example:**

```json
{
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "mode": "separated",
        "iteration_limit": 0
      }
    ]
  }
}
```

A boundary cut always involves α.  Any other generic linear constraint on
the terminal state belongs in a
[User Constraint](#319-user-constraint), not in FutureCost.

#### Fields that stay in `sddp_options`

- `sddp_options.scale_alpha` — the SDDP per-phase α scale.  When
  `future_cost_array[].scale_alpha` is set it overrides it for the
  boundary α; the monolithic solver reads only the FutureCost value.
- `sddp_options.cut_coeff_eps` — SDDP only; the monolithic solver uses
  the default `1e-8` when loading boundary cuts.

#### Deprecated aliases

The keys that preceded FutureCost are still accepted.  They are
translated into the first active FutureCost element (an element
`{"uid": 1, "name": "fcf"}` is created when there is none) once, after
every JSON file and every `--set` / CLI override has been merged, so
`--set sddp_options.boundary_cuts_file=...` keeps working.  Each honoured
alias logs a warning naming the old and the new key.

| Legacy key | FutureCost field | Honoured for method |
|------------|------------------|---------------------|
| `options.sddp_options.boundary_cuts_file` | `cuts_file` | `sddp`, `cascade` |
| `options.sddp_options.boundary_cuts_mode` | `mode` | `sddp`, `cascade` |
| `options.sddp_options.boundary_cut_sharing_mode` | `sharing` | `sddp`, `cascade` |
| `options.sddp_options.boundary_cuts_mean_shift` | `mean_shift` | `sddp`, `cascade` |
| `options.sddp_options.boundary_max_iterations` | `iteration_limit` | `sddp`, `cascade` |
| `options.sddp_options.missing_cut_var_mode` | `missing_cut_var_mode` | `sddp`, `cascade` |
| `options.monolithic_options.boundary_cuts_file` | `cuts_file` | `monolithic` |
| `options.monolithic_options.boundary_cuts_mode` | `mode` | `monolithic` |
| `options.monolithic_options.boundary_cut_sharing_mode` | `sharing` | `monolithic` |
| `options.monolithic_options.boundary_max_iterations` | `iteration_limit` | `monolithic` |
| `simulation.boundary_cuts_file` | `cuts_file` | any |
| `simulation.boundary_cuts_valuation` | `valuation` | any |

Rules:

- A key of the **other** method is ignored with a warning: the monolithic
  solver never reads `sddp_options`, and SDDP never reads
  `monolithic_options`.
- The same field given with **different** values (element vs. alias, or
  two aliases) is a hard error; equal values are accepted.
- `cascade_options.level_array[].sddp_options` boundary keys are not read.

To rewrite existing cases, use the migration helper (formatting is
preserved; `--method-rules` applies the per-method rules above instead of
moving every legacy key):

```bash
python tools/migrate_future_cost.py [--method-rules] [--dry-run] FILE...
```

`gtopt_check_json` reports each alias (check `future_cost_aliases`) as a
warning and conflicting values as a critical finding.

### 3.27 Gas Network

A steady-state natural-gas network (radial tangents, or linearised pipes
with a sequential LP for meshed networks) coupled to the dispatch
(pure LP; formulation in
[mathematical-formulation.md §5.19](formulation/mathematical-formulation.md);
user guide and benchmark cases in [Gas Network](gas-network.md)).
Units: flow km³/h (standard), pressure bar abs, gas cost $/km³, heat
rate km³/MWh.  The converter `gasnet2gtopt` writes these arrays from a
`*.gasnet.json` description (`--legacy` keeps the older
DecisionVariable / UserConstraint form).

Network gas properties live in `options.gas_options`:
`gas_specific_gravity` (0.6), `gas_temperature` [K] (288.15) and
`compressibility` (0.9).  They feed the Weymouth constant from geometry
and the elevation exponent; a pipe's `gravity`, `temperature` and `z`
override them.  The sequential LP of `weymouth_mode: linearized` pipes
is controlled by `slp_iterations` (0 = single pass), `slp_tolerance`
(1e-4, relative flow change), `slp_damping` (ω = 0.5), `slp_min_flow`
(1e-3 · fmax), `slp_initial_flow` (0.1 · fmax) and `slp_proximal_cost`
(ρ = 1e-6 \$ per km³/h per hour on |f̄ − f₀|).  The proximal term makes
the SLP settle when the LP is degenerate: equal-cost vertices otherwise
alternate between passes.  `linepack_cyclic` (default `true`) closes
each stage with at least its initial line pack.  Set it to `false` for
outage studies, so that the pack can be drawn down.

| `gas_options` field | Default | Description |
|---------------------|---------|-------------|
| `gas_specific_gravity` | 0.6 | Gas specific gravity G (air = 1) |
| `gas_temperature` | 288.15 | Flowing temperature T [K] |
| `compressibility` | 0.9 | Compressibility factor Z |
| `slp_iterations` | 0 | SLP passes after the first monolithic solve |
| `slp_tolerance` | 1e-4 | Stop when the largest relative flow change is below it |
| `slp_damping` | 0.5 | ω in f₀ ← f₀ + ω (f − f₀) |
| `slp_min_flow` | 1e-3 | Floor on \|f₀\| as a fraction of `fmax` |
| `slp_initial_flow` | 0.1 | First-pass \|f₀\| as a fraction of `fmax` (no `reference_flow`) |
| `slp_proximal_cost` | 1e-6 | ρ on \|f̄ − f₀\| (0 = off) |
| `linepack_cyclic` | true | Each stage closes with at least its initial line pack |

Every gas element accepts the common fields `uid` (integer, required),
`name` (string), `active` (boolean or per-stage array, default active)
and `type` (free string tag, e.g. `lng_regas`, `fuel_gas_booster`,
`ccgt`).  References to other elements (`gas_node`, `gas_node_a`,
`generator`, `bus`, …) accept a uid or a name.

**`gas_node_array`** — squared-pressure node with a gas balance per block.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid`, `name` | integer, string | — | Yes | Identity |
| `active` | boolean\|array | — | No | Activation status (default active) |
| `type` | string | — | No | Free tag (e.g. `city_gate`) |
| `pmin`, `pmax` | number\|array\|string | bar | No | Pressure band (π = p² ∈ [pmin², pmax²]) |
| `pressure_cost` | number\|array\|string | $/(bar²·h) | No | Cost on π; a tiny negative value (−1e-4) selects the highest-pressure optimum |
| `p_init` | number | bar | No | Initial pressure of adjacent line-pack pipes |
| `elevation` | number | m | No | Elevation above datum (default 0); see `elevation_exponent` |

**`gas_supply_array`** — source (field, import, LNG regasification).

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `gas_node` | uid\|name | — | Yes | Injection node |
| `fmin`, `fmax` | number\|array\|string | km³/h | No | Injection limits |
| `cost` | number\|array\|string | $/km³ | No | Gas cost |
| `type` | string | — | No | Tag, e.g. `lng_regas` |
| `volume` | number | km³ | No | Volume available over each stage: Σ Δt·flow ≤ volume (e.g. an LNG allotment); `fmax` stays the rate cap |

**`gas_demand_array`** — non-power gas load.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `gas_node` | uid\|name | — | Yes | Delivery node |
| `load` | number\|array\|string | km³/h | No | Load per block |
| `fail_cost` | number\|array\|string | $/km³ | No | Shedding cost; unset = hard load |

**`gas_pipe_array`** — Weymouth pipe, flow `gas_node_a → gas_node_b`.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `gas_node_a`, `gas_node_b` | uid\|name | — | Yes | Inlet / outlet |
| `fmax` | number\|array\|string | km³/h | Yes | Capacity (tangents span [0, fmax]) |
| `weymouth_k` | number | bar²/(km³/h)² | No | Weymouth constant; default from the geometry below (Menon SI Weymouth) |
| `length` | number | km | No* | Pipe length (*needed without `weymouth_k`, or for line pack without `linepack_coeff`) |
| `diameter` | number | mm | No* | Inner diameter (*as `length`) |
| `efficiency` | number | p.u. | No | Pipeline efficiency E (0.92) |
| `gravity`, `temperature`, `z` | number | —, K, — | No | Per-pipe overrides of `gas_options` |
| `elevation_exponent` | number | — | No | Exponent `s` of the elevation term (π_a − e^s π_b = K_e f\|f\|); default from the end nodes' `elevation` |
| `segments` | integer | — | No | Number of tangents (8) |
| `tangent_layout` | string | — | No | `uniform` (default) or `relative_pressure` |
| `weymouth_mode` | string | — | No | `radial` (default: fixed direction, tangents), `linearized` (meshed: signed flow, one equality per block, SLP) or `none` (capacity-only arc a → b, 0 ≤ f ≤ fmax, no pressure coupling: a transfer through a parallel system) |
| `linearization` | string | — | No | `linearized` mode: `secant` (default) or `tangent` |
| `reference_flow` | number | km³/h | No | `linearized` mode: signed first-pass reference flow f₀ (default `slp_initial_flow` · fmax) |
| `linepack` | boolean | — | No | Model line pack (intra-stage cycle) |
| `linepack_coeff` | number | km³/bar | No | Default: geometric volume / (Z·Pb) |
| `linepack_pressure_ref` | number | bar | No | Linearisation pressure |
| `linepack_ini` | number | km³ | No | Initial pack (default from the nodes' `p_init`) |

**`gas_compressor_array`** — station / booster `gas_node_in → gas_node_out`.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `gas_node_in`, `gas_node_out` | uid\|name | — | Yes | Suction / discharge node |
| `fmax` | number\|array\|string | km³/h | Yes | Throughput capacity |
| `max_ratio` | number | — | No | p_out ≤ max_ratio · p_in (default 1: no boost) |
| `allow_bypass` | boolean | — | No | Allow p_out < p_in (regulator); default true except `saldarriaga` |
| `bidirectional` | boolean | — | No | Open valve: signed flow, p_out = p_in; needs `max_ratio` 1 and `fuel_model` `none` (default false) |
| `fuel_model` | string | — | No | `none`, `fixed_fraction` (default), `saldarriaga` |
| `fuel_fraction` | number | — | No | Fixed fuel share of throughput |
| `gamma`, `alpha` | number | — | No | Saldarriaga γ (adiabatic default) and (κ−1)/κ |
| `efficiency`, `driver_efficiency` | number | — | No | 0.80 / 0.33 |
| `op_flow`, `op_ratio`, `op_suction_pressure` | number, array, number | km³/h, —, bar | No | Taylor operating point(s); one fuel plane per `op_ratio` |
| `drive` | string | — | No | `gas` (fuel from the suction node) or `electric` |
| `bus`, `motor_efficiency`, `power_max` | uid\|name, number, number | —, —, MW | No | Electric drive: motor load on `bus` (motor efficiency 0.95; `power_max` unset = unbounded) |

**`gas_turbine_array`** — link from a `Generator` to its fuel-gas node.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `generator`, `gas_node` | uid\|name | — | Yes | Plant and delivery node |
| `heat_rate` | number\|array\|string | km³/MWh | No | Fuel use in the node balance |
| `min_pressure` | number | bar | No | Plant minimum fuel-gas pressure (gate) |
| `pressure_band` | number | bar | No | Linear ramp below `min_pressure` (0.5; in (0, 2 `min_pressure`)) |
| `nominal_pressure` | number | bar | No | Full output pressure (derate above `min_pressure`) |
| `derate_min_output` | number | p.u. | No | Output share at `min_pressure` |

```json
"gas_node_array": [{"uid": 1, "name": "S", "pmin": 30, "pmax": 70},
                   {"uid": 2, "name": "T", "pmin": 35, "pmax": 70}],
"gas_supply_array": [{"uid": 1, "name": "LNG", "gas_node": "S",
                      "fmax": 1000, "cost": 300, "type": "lng_regas"}],
"gas_demand_array": [{"uid": 1, "name": "CITY", "gas_node": "T",
                      "load": 60, "fail_cost": 3000}],
"gas_pipe_array": [{"uid": 1, "name": "S_T", "gas_node_a": "S",
                    "gas_node_b": "T", "length": 80, "diameter": 406,
                    "fmax": 300}],
"gas_turbine_array": [{"uid": 1, "name": "CCGT_gas", "generator": "CCGT",
                       "gas_node": "T", "heat_rate": 0.2,
                       "min_pressure": 30}]
```

Outputs: `GasNode/{pressure_sol, pi_sol, balance_dual}` (gas price
$/km³), `GasSupply/flow_sol`, `GasDemand/{load_sol, fail_sol}`,
`GasPipe/{flow_sol | flow_in_sol, flow_out_sol, linepack_sol}` and the
exactness report `GasPipe/{weymouth_gap_sol, pressure_error_sol}`,
`GasCompressor/{flow_sol, fuel_sol, ratio_sol, power_sol}`,
`GasTurbine/{fuel_sol, pressure_gate_dual, derate_dual}`.

---

### 3.28 Multi-carrier nodes and storage (hydrogen, ammonia, thermal)

Besides the electric `Bus`, gtopt has carrier-tagged balance nodes.
Carriers never mix: an element on a node of one carrier cannot serve
another carrier except through a `CarrierConverter`.  Energy units are
MWh (MWh_LHV for hydrogen and ammonia, MWh_th for heat).  The LP is
given in [formulation](formulation/mathematical-formulation.md).

| Array | Element |
|-------|---------|
| `hydrogen_node_array` / `ammonia_node_array` / `thermal_node_array` | HydrogenNode / AmmoniaNode / ThermalNode |
| `hydrogen_storage_array` / `ammonia_storage_array` / `thermal_storage_array` | HydrogenStorage / AmmoniaStorage / ThermalStorage |
| `hydrogen_demand_array` | HydrogenDemand |
| `carrier_converter_array` | CarrierConverter |

**Nodes** (`HydrogenNode`, `AmmoniaNode`, `ThermalNode`): one balance
row per block, like a bus.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Node name |
| `active` | integer\|array\|string | — | No | 1 = active, 0 = inactive (default 1) |

**Storages** (`HydrogenStorage`, `AmmoniaStorage`, `ThermalStorage`;
same semantics as `Battery` / `Reservoir`).  The storage level is
carried between stages and phases by default.  On point-sampled stages
these storages follow `model_options.battery_storage_integration`.
Energy is in MWh_LHV for hydrogen and ammonia and MWh_th for heat.

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Storage name |
| `active` | integer\|array\|string | — | No | 1 = active, 0 = inactive (default 1) |
| `type` | string | — | No | Tag (e.g. `salt_cavern`, `lh2`, `molten_salt`); metadata only |
| `hydrogen_node` / `ammonia_node` / `thermal_node` | integer\|string | — | No | Node of the storage's carrier (the key matches the storage type) |
| `input_efficiency` | number\|array\|string | p.u. | No | Charge efficiency (default 1) |
| `output_efficiency` | number\|array\|string | p.u. | No | Discharge efficiency (default 1) |
| `annual_standing_loss` | number\|array\|string | p.u./year | No | Self-discharge (linear: hourly drain = value/8760) |
| `emin` / `emax` | number\|array\|string | MWh | No | Stored-energy bounds |
| `ecost` | number\|array\|string | $/MWh | No | Holding cost on the stored energy |
| `eini` / `efin` | number | MWh | No | Initial energy / minimum terminal energy |
| `efin_cost` | number | $/MWh | No | Penalty that makes `efin` soft |
| `soft_emin` / `soft_emin_cost` | number\|array\|string | MWh, $/MWh | No | Soft minimum energy and its penalty |
| `capacity`, `expcap`, `expmod`, `capmax`, `annual_capcost`, `annual_derating`, `integer_expmod` | number\|array\|string, boolean | MWh, $/MWh-year | No | Installed size and its expansion, as for a battery |
| `use_state_variable` | boolean | — | No | Carry the energy across stages / phases (default `true`) |
| `daily_cycle` | boolean | — | No | Close the level on each day (default `false`) |

**HydrogenDemand** (offtake from a `hydrogen_node`):

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid`, `name`, `active` | | — | Yes / Yes / No | As for every element |
| `type` | string | — | No | Tag (e.g. `domestic`, `export`); metadata only |
| `hydrogen_node` | integer\|string | — | Yes | Node the offtake withdraws from |
| `lmax` / `lmin` | number\|array\|string | MW_LHV | No | Offtake rate bounds per (stage, block); `lmax` unset = unbounded, `lmin` default 0 |
| `min_energy` / `max_energy` | number\|array\|string | MWh_LHV/stage | No | Energy delivered per stage, `Σ dur·load` |
| `min_energy_cost` | number\|array\|string | $/MWh_LHV | No | Penalty below `min_energy` (set = soft, unset = hard) |
| `price` | number\|array\|string | $/MWh_LHV | No | Value of the offtake (price-responsive buyer); default 0 |

**CarrierConverter** (electrolyser, fuel cell, Haber–Bosch, cracker,
power block, …) moves energy from one carrier's node to another's:

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid`, `name`, `active` | | — | Yes / Yes / No | As for every element |
| `type` | string | — | No | Tag; metadata only |
| `from_carrier` / `to_carrier` | string | — | Yes | `electric`, `hydrogen`, `thermal`, `ammonia` (`water` is reserved) |
| `from_node` / `to_node` | integer\|string | — | Yes | Node (Bus, HydrogenNode, …) of the matching carrier |
| `efficiency` | number\|array\|string | p.u. | No | Output per unit input, per (stage, block); default 1 |
| `ocost` | number\|array\|string | $/MWh input | No | Operating cost per unit of input flow; default 0 |
| `capacity`, `expcap`, `expmod`, `capmax`, `annual_capcost`, `annual_derating`, `integer_expmod` | number\|array\|string, boolean | MW input | No | Installed input capacity and capacity expansion |
| `overnight_capcost`, `economic_life`, `wacc` | number\|array\|string | $/MW, years, p.u./year | No | Annuity `overnight_capcost × CRF(wacc, economic_life)` when `annual_capcost` is unset; `wacc` unset = the social `annual_discount_rate` ([investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)) |
| `fixed_om_cost` | number\|array\|string | $/MW-year | No | Fixed O&M of the expansion capacity, charged with the annuity |

### 3.29 Fuel

**JSON array name:** `fuel_array`.  Generators reference a fuel
(`Generator.fuel`, with `heat_rate`); see
[Unit Commitment](unit-commitment.md) and [Emissions](emissions.md).

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Fuel name (e.g. `natgas`, `diesel`) |
| `active` | integer\|array\|string | — | No | 1 = active, 0 = inactive (default 1) |
| `type` / `subtype` / `description` | string | — | No | Tags (e.g. `gas` / `lng`); metadata only |
| `price` | number\|array\|string | $/fuel unit | No | Per-(stage, block) schedule; the fuel unit is the user's choice and must match `heat_rate` |
| `heat_content` | number\|array\|string | GJ/fuel unit | No | Optional, for energy reporting |
| `emission_factors` | array | t/fuel unit | No | Array of `{emission, combustion, upstream}` per pollutant |
| `combustion_emission_factor` / `upstream_emission_factor` | number\|array\|string | tCO₂/fuel unit | No | Legacy single-pollutant form, folded into `emission_factors` |
| `max_offtake` / `min_offtake` | number\|array\|string | fuel unit/stage | No | Cap / floor on the fuel burnt by all generators on this fuel per stage |
| `max_offtake_cost` / `min_offtake_cost` | number\|array\|string | $/fuel unit | No | Penalty that makes the cap / floor soft (unset = hard) |
| `max_offtake_per_block` / `min_offtake_per_block` | boolean | — | No | Enforce the stage limit per block, pro-rated by block duration |

### 3.30 Plant

**JSON array name:** `plant_array`.  Groups generators that are
configuration variants of one physical plant (e.g. combined-cycle
modes).

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Plant name |
| `active` | integer\|array\|string | — | No | 1 = active, 0 = inactive (default 1) |
| `generator_names` | array | — | Yes | Member generators (at least two for any row to be emitted) |
| `pmax` | number | MW | No | Plant capacity: `Σ generation ≤ pmax` per block |
| `n_units` | integer | — | No | Units that can be committed: `Σ commit_coeffs·status ≤ n_units`, one row per commitment period (per block, shared by the blocks of one period) |
| `commit_coeffs` | array | — | No | Per-member coefficients for `n_units` (default 1 each) |
| `uniq_mutex` | boolean | — | No | `true`: at most one configuration committed, `Σ status ≤ 1` per commitment period (default off) |

### 3.31 Line Commitment

**JSON array name:** `line_commitment_array`.  Optimal transmission
switching: a binary in-service status `u` for a `line`, with the KVL row
relaxed by a big-M when the line is open.

| Field | Description |
|-------|-------------|
| `line` | Line being switched |
| `initial_status` | Status at t = 0 (1 closed, 0 open); unset = free |
| `must_run` | Pin the line closed |
| `fixed_status` | Per-(stage, block) pin (1 closed, 0 open; other values free). A line outage always pins it open |
| `relax` | Relax `u` to [0, 1] (LP lower bound) |
| `kvl_big_m` | Per-line big-M of the KVL disjunction (> 0); default `\|b\|·(θmax − θmin)` |
| `status_cost` | Energised-hour cost [\$/h] per (scenario, stage, block), charged as `status_cost · duration · u` while the line is closed (≥ 0; unset = no term).  Prices wildfire ignition risk for endogenous public safety power shutoffs: the line opens where the price exceeds the value of the load it keeps served.  See [formulation §PSPS](formulation/mathematical-formulation.md#energised-hour-cost-psps) and `tools/psps_ops_benchmark.py` |
| `startup_cost`, `shutdown_cost`, `hot_start_cost`, `warm_start_cost`, `cold_start_cost`, `hot_start_time`, `cold_start_time`, `min_up_time`, `min_down_time`, `max_starts`, `min_starts`, `starts_scope`, `initial_hours` | Switching costs and limits with the same meaning as on `Commitment` (switching events become v / w columns) |
| `cycle` | `"none"` (default, chronological from `initial_status`) or `"stage"`: cyclic line commitment over each stage (typical day / week, mirrors `Commitment.cycle`): the transition at the first block wraps to the last, min up / down and start-tier windows wrap on real time steps, start / stop costs × `duration / period_hours`; `initial_status` / `initial_hours` ignored |

### 3.32 Inertia Provision

**JSON array name:** `inertia_provision_array`.  Inertia offered by a
`generator` to one or more inertia zones (see Section 3.18 bis).

| Field | Units | Description |
|-------|-------|-------------|
| `generator` | — | Providing generator |
| `inertia_zones` | — | Zones credited |
| `inertia_constant` | s | Machine inertia constant H |
| `rated_power` | MVA | Rated apparent power S |
| `provision_max` | MW | Maximum provision per (stage, block) |
| `provision_factor` | MWs/MW | Effectiveness factor per (stage, block) |
| `cost` | $/MW | Provision cost per (stage, block) |

### 3.33 Pump

**JSON array name:** `pump_array`.  A pump moves water through a
`waterway` using the electricity of a linked `demand`:
`pump_power = pump_factor · flow`.

| Field | Units | Description |
|-------|-------|-------------|
| `waterway` | — | Pumping waterway |
| `demand` | — | Electrical demand that carries the pump load (usually with `fcost = 0`) |
| `pump_factor` | MW/(m³/s) | Power per unit flow |
| `efficiency` | p.u. | Pump efficiency (default 1) |
| `capacity` | m³/s | Maximum pump flow |
| `main_reservoir` | — | Reservoir whose volume may drive the conversion rate |

### 3.34 Decision variables and user models

`decision_variable_array` declares free LP columns (bounds, cost,
scope, state carried between stages, non-anticipativity) that user
constraints can reference; `user_model_array` bundles variables and
constraints under one name and tag; `user_constraint_file(s)` load
PAMPL files.  All three are described in
[User Constraints](user-constraints.md).

### 3.35 LNG Terminal

**JSON array name:** `lng_terminal_array`.  An LNG tank with deliveries,
regasification and boil-off that fuels linked generators (formulation
§5.14; with a gas network, see [Gas Network](gas-network.md)).

| Field | Units | Description |
|-------|-------|-------------|
| `uid`, `name`, `active` | — | As for every element (`uid`, `name` required) |
| `emin` / `emax` | m³ | Tank level bounds per (stage, block) |
| `ecost` | $/m³ | Holding cost per (stage, block) |
| `eini` / `efin` / `efin_cost` | m³, $/m³ | Initial level, end-of-horizon minimum and its shortfall penalty |
| `soft_emin` / `soft_emin_cost` | m³, $/m³ | Soft floor and its penalty |
| `annual_standing_loss` | p.u./year | Boil-off |
| `delivery` | m³/stage | Scheduled (contracted) cargo arrivals |
| `delivery_cost` | $/m³ | Contract purchase price of `delivery` per stage (a constant of the objective; unset = costless) |
| `sendout_max` / `sendout_min` | m³/h | Regasification rate bounds on Σ heat_rate × generation, per block (each applies only when set) |
| `enforce_sendout` | — | Apply `sendout_max` / `sendout_min` (default true; false ignores them, the former behaviour) |
| `use_generator_fuel_curve` | — | Draw tank gas along each linked generator's own curve (`pmax_segments` / `heat_rate_segments`, scalar `heat_rate`, `Commitment.noload_fuel`) × the link `heat_rate` (then m³ per fuel unit); r_up backed at the top slope (default false: link `heat_rate` × P) |
| `reserve_sustain_hours` | h | Gas backing of the linked units' up reserve: `V_end − fcr·T·Σ heat_rate·r_up ≥ emin` and, with `sendout_max`, `Σ heat_rate·(P + r_up) ≤ sendout_max` per block (unset = off, LP unchanged; 0 = send-out row only) |
| `reserve_gas_usage` | MWh/MW/h | Expected up-reserve deployment burnt from the tank (`+fcr·a·heat_rate·Δ·r_up` in the balance; only with `reserve_sustain_hours`, default 0) |
| `spot_cargo_volume` | m³ | Volume of one optional spot cargo |
| `spot_cargo_max` | cargoes/stage | Spot arrival slots per stage (schedule; 0 = none) |
| `spot_cost` | $/m³ | Spot purchase price per stage |
| `spot_integer` | — | Whole cargoes (MIP: HiGHS / CPLEX, never CLP) when true; continuous by default |
| `spot_annual_max` | cargoes/year | Cap on spot cargoes per planning year (8760-h windows of the horizon) |
| `spillway_capacity` / `spillway_cost` | m³/h, $/m³ | Venting limit (default 1000 m³/h) and penalty |
| `use_state_variable` | — | Carry the tank level between phases |
| `mean_production_factor` | MWh/m³ | Used to convert the state penalty `scost` |
| `scost` | $/m³ | State-violation penalty |
| `flow_conversion_rate` | — | m³/h × h → m³ (default 1) |
| `generators` | — | Linked generators: `[{generator, heat_rate}]`, `heat_rate` in m³ LNG/MWh (default 1) |

The linked generators burn tank gas priced by the tank balance dual
(its shadow value), so their `gcost` should carry only the non-fuel VOM;
the purchase cost goes on `delivery_cost` / `spot_cost`, and
`spillway_cost` is the extra loss of venting or diverting a surplus
cargo (not its price).  A spot cargo arrives in the first block of its
stage and only fits if the tank has room (`emax`).  Outputs:
`LngTerminal/spot_sol` (cargoes per stage), `spot_cost` (reduced cost),
`spot_annual_dual`, `sendout_dual`; `lng_terminal("X").spot` is a PAMPL
variable.  Example: [`cases/lng_spot_1b`](../cases/lng_spot_1b/README.md).

### 3.36 Reserve Market

**JSON array name:** `reserve_market_array`.  A day-ahead reserve
auction (offer book) on top of the reserve zones and provisions of
§3.17 and §3.18: price-only offers per configuration, service and offer
block, caps per technology, priority clearing and an optional
pay-as-bid settlement.  The engine options live in
`options.reserve_market_options`.  The mechanics, the checks and the
outputs are described in [Reserve Market](reserve-market.md).

| Field | Type | Units | Required | Description |
|-------|------|-------|----------|-------------|
| `uid` | integer | — | Yes | Unique identifier |
| `name` | string | — | Yes | Market name |
| `active` | integer\|array\|string | — | No | 1 = active, 0 = inactive (default 1) |
| `type` / `description` | string | — | No | Tag and free text; metadata only |
| `rules` | string | — | No | Operator rule profile: `generic` (default) or `cen` |
| `auction_day`, `bases_version` | string | — | No | Provenance header |
| `resolution_ids` | array | — | No | Provenance header |
| `start_hour` | number | h | No | Clock hour of the first block of the horizon (default 0) |
| `block_array` | array | — | No | Offer blocks `{name, start_hour, end_hour}` (generic default: one block `ALL`) |
| `service_array` | array | — | Yes | Services `{name, reserve_zone, direction, gamma, min_mw}`: one direction of one reserve zone |
| `participant_array` | array | — | No | Participants `{name, group}` |
| `configuration_array` | array | — | No | Bidding units `{name, participant, generator, reserve_provision, technology, status, nominal_capacity}` |
| `capacity_array` | array | MW | No | Offered capacity `{configuration, service, enabled, max_mw, limitation, available, day}` |
| `theta_array` | array | MW | No | Caps per technology and service `{technology, service, theta}` |
| `offer_array` | array | $/MW·h | No | Price-only offers `{configuration, service, block, price, day}` |
| `pivotal_array` | array | — | No | Optional pivotal flags `{service, block, group, day}` |
| `participant_table`, `configuration_table`, `capacity_table`, `theta_table`, `offer_table`, `pivotal_table` | string | — | No | Input tables with more rows of the matching array |

Example (one zone `z1`, one unit `g1`):

```json
{
  "reserve_market_array": [
    {
      "uid": 1, "name": "sscc", "rules": "generic",
      "service_array": [
        {"name": "R+", "reserve_zone": "z1", "direction": "up"}
      ],
      "participant_array": [{"name": "p1", "group": "G1"}],
      "configuration_array": [
        {"name": "c1", "participant": "p1", "generator": "g1",
         "technology": "ccgt"}
      ],
      "capacity_array": [
        {"configuration": "c1", "service": "R+", "max_mw": 20}
      ],
      "offer_array": [
        {"configuration": "c1", "service": "R+", "block": "ALL",
         "price": 2.0}
      ]
    }
  ]
}
```

### 3.37 Contingency

**JSON array name:** `contingency_array`.  A set of branches that trip
together, checked by `model_options.contingency_mode` (`report` /
`preventive`; inert with the default `off`).  Like every element it can
live in a separate system file (`system_file`), and it needs no
converter.  See [formulation §5.6 quater](formulation/mathematical-formulation.md#56-quater-preventive-n-1-security-contingency-screening).

| Field | Units | Description |
|-------|-------|-------------|
| `uid`, `name`, `active` | — | As for every element; `active` is a scalar or one value per stage |
| `lines` | — | Branches (uid or name) opened together: one = N-1, several = N-k (e.g. a double circuit). AC branches only: a DC link (no reactance) or a zero-impedance tie is rejected |
| `rating` | — | Post-contingency rating `normal`, `lte` or `ste` (unset: `contingency_rating`) |
| `penalty` | $/MWh | Soft-row price (unset: `contingency_penalty`; both unset: hard rows) |
| `generators` | — | Reserved for generator contingencies (Phase 1): a non-empty list is rejected |

The monitored lines are every in-service AC branch with a finite
post-contingency limit and `Line.monitored` ≠ false.  The limit per
direction is `ste_rating_*`, else `lte_rating_*`, else the base-case
hard limit (`contingency_rating = ste`; `lte` skips the first step,
`normal` uses the base-case limit).  A contingency that splits an
island is skipped with a warning (`contingency_islanding = skip`).

```json
"contingency_array": [
  {"uid": 1, "name": "N-1 l1_2", "lines": ["l1_2"]},
  {"uid": 2, "name": "N-2 l2_3+l2_4", "lines": ["l2_3", "l2_4"],
   "rating": "lte", "penalty": 5000}
]
```

Outputs (tag `s<scene>_p<phase>`): `contingency_rounds_*.csv` (one
line per round), `contingency_summary_*.csv` (counts, residual
violations, convergence, rating use) and `contingency_flows_*.csv`
(`contingency, line, flow, limit, rating_used, loading, dual,
violation, binding`, then block, outaged lines, pre-contingency flow and
both directions' limits, for every added row and residual violation).
A skipped islanding contingency is warned in the run log.

## 4. External Data Files

When a field value is a **string** instead of a number, it refers to an
external data file in the `input_directory`.  Files are organized by
component type:

```text
<input_directory>/
├── Bus/
├── Generator/
│   └── pmax.parquet
├── Demand/
│   └── lmax.parquet
├── Line/
├── Battery/
└── ...
```

### File Format

External data files (CSV or Parquet) follow a tabular format with columns:

| Column     | Description |
|------------|-------------|
| `scenario` | Scenario UID |
| `stage`    | Stage UID |
| `block`    | Block UID |
| `uid:<N>`  | Value for element with UID N |

### Example CSV

```csv
"scenario","stage","block","uid:1"
1,1,1,10
1,2,2,15
1,3,3,8
```

---

## 5. Output Structure

After running GTOpt, results are written to the `output_directory`:

```text
output/
├── solution.csv              # Objective value, status
├── Bus/
│   └── balance_dual.csv      # Marginal costs per bus
├── Generator/
│   ├── generation_sol.csv    # Generation dispatch
│   └── generation_cost.csv   # Generation costs
└── Demand/
    ├── load_sol.csv           # Served load
    ├── fail_sol.csv           # Unserved demand
    ├── capacity_dual.csv      # Capacity dual values
    └── ...
```

Output files use the same tabular format as input files, with
`scenario`, `stage`, `block`, and `uid:<N>` columns.

---

## 6. Planning (Root Container)

The `Planning` object is the root of the GTOpt input data model.
A JSON configuration file represents a single `Planning` instance
with three top-level sections:

| Field        | Type       | Required | Description |
|--------------|------------|----------|-------------|
| `options`    | Options    | No       | Global solver and I/O settings (see [Section 1](#1-options)) |
| `simulation` | Simulation | Yes      | Time structure: blocks, stages, scenarios, phases, scenes, apertures (see [Section 2](#2-simulation)) |
| `system`     | System     | Yes      | Physical network components (see [Section 3](#3-system)) |

Multiple JSON files can be merged with `Planning::merge()`, allowing
the configuration to be split across files (e.g. time structure in
one file, network elements in another). The merge uses first-value
semantics for scalar options and concatenation for arrays.

**Example (minimal single-file):**

```json
{
  "options": {
    "model_options": {
      "demand_fail_cost": 1000,
      "use_single_bus": true
    },
    "input_directory": "input",
    "output_directory": "output"
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1}
    ],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "bus_array": [{"uid": 1, "name": "bus1"}],
    "generator_array": [
      {"uid": 1, "name": "gen1", "bus": 1, "pmax": 100,
       "gcost": 20}
    ],
    "demand_array": [
      {"uid": 1, "name": "dem1", "bus": 1, "lmax": 50}
    ]
  }
}
```

---

## 7. Complete Example

See `cases/c0/system_c0.json` for a minimal working example with:
- 1 bus, 1 generator, 1 demand
- 5 time blocks, 5 stages, 1 scenario
- Demand expansion planning

---

## See also

- **[Unit Commitment Guide](unit-commitment.md)** — Dedicated guide for
  the three-bin UC formulation, emission framework, and worked examples
- **[Mathematical Formulation](formulation/mathematical-formulation.md)**
  — Full LP/MIP optimization formulation with academic references
- **[Planning Guide](planning-guide.md)** — Step-by-step planning guide
  with worked examples
- **[Usage Guide](usage.md)** — Command-line options and advanced usage
- **[Scripts Guide](scripts-guide.md)** — Python conversion utilities

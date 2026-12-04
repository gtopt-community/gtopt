# AC Optimal Power Flow (validation)

gtopt plans on linear network models: DC with losses, LinDistFlow, and
the AC check's derated DC. The AC-OPF described here is the **reference**
for those models. It is a validation tool, not part of the planning core.
It answers two questions:

1. How good are gtopt's linearised AC approximations? It compares cost,
   dispatch, binding constraints and nodal prices with the AC optimum.
2. Is a final expansion plan AC-feasible? If it is, what is the minimal
   redispatch? If it is not, how much P/Q is missing, and where?

Each (scenario, stage, block) is an independent AC-OPF, given the plan
(built lines, capacitors, investments) and the inter-temporal state from
gtopt's dispatch (storage and hydro output fixed at their LP values). The
blocks run in parallel in the AC check's block pool.

Everything is off by default (`ac_opf_mode = off`). With it off, no file,
LP or output changes.

## 1. Formulation

Polar, per unit (powers on the network's own base; internally rescaled
to a 100 MVA-like base for numerics). The variables are bus voltage
magnitudes `V_i` and angles `θ_i`, and unit outputs `P_g`, `Q_g`.

```
min   w_c · Σ_g c_g(P_g) + w_d · Σ_g |P_g − P_g⁰| + Σ_i c_shed,i · f_i
s.t.  Σ_{g∈i} P_g − (1 − f_i) P_d,i − G_i V_i² − Σ_{l∋i} P_l,i(V,θ) = 0   (λ_P,i)
      Σ_{g∈i} Q_g − (1 − f_i) Q_d,i + B_i V_i² − Σ_{l∋i} Q_l,i(V,θ) = 0   (λ_Q,i)
      P_l,f² + Q_l,f² ≤ S̄_l² ,  P_l,t² + Q_l,t² ≤ S̄_l²                    (μ_S,l)
      θ_min,l ≤ θ_f − θ_t ≤ θ_max,l                                      (μ_θ,l)
      V_min,i ≤ V_i ≤ V_max,i                                            (μ_V,i)
      P_min,g ≤ P_g ≤ P_max,g ,  Q_min,g ≤ Q_g ≤ Q_max,g                 (μ_P,g, μ_Q,g)
      θ_ref = 0 ,  0 ≤ f_i ≤ 1   (load shed, only when enabled)
```

The branch model is the MATPOWER π model, the same one as
`ac_power_flow.hpp`. It has a series admittance `y = 1/(r + jx)`, line
charging `b` split half at each end, and a complex ratio `t = τ e^{jφ}`
at the from end:

```
Y_ff = (y + jb/2)/τ²   Y_ft = −y/t*   Y_tf = −y/t   Y_tt = y + jb/2
P_f = G_ff V_f² + V_f V_t (G_ft cos θ_ft + B_ft sin θ_ft)
Q_f = −B_ff V_f² + V_f V_t (G_ft sin θ_ft − B_ft cos θ_ft)
```

The to end follows by symmetry. Taps and phase shifters stay fixed at
their dispatch values (`Line::tap_ratio`, `phase_shift_deg`). Shunts are
`Bus::shunt_q`, built `Capacitor` banks at their LP size, and line
charging. Costs come from gtopt (`gcost` times the block, a linear
`c_1`). PGLib cases bring a quadratic `c_2 P² + c_1 P + c_0`.

### Objectives (`ac_opf_mode`)

| mode | `w_c` | `w_d` | meaning |
|------|-------|-------|---------|
| `cost` | 1 | 0 | economic AC-OPF: the reference optimum (PGLib) |
| `redispatch` | 1 | `ac_opf_redispatch_premium` [$/MWh] | cheapest AC-feasible move from gtopt's dispatch |
| `validate` | 0 | 1 | minimal MW redispatch for AC feasibility |

`|P_g − P_g⁰|` is split into `d⁺ − d⁻` with `d^± ≥ 0`, so it stays smooth
and exact.

### Infeasibility

Every P and Q balance carries elastic slacks `s^±` at a penalty `M`, an
exact ℓ1 penalty with `M` above every multiplier. A converged point with
non-zero slack proves the block AC-infeasible for this plan, up to local
optimality. The slack per bus (MW, MVAr) is reported as the reinforcement
requirement: missing active support, or missing reactive support (for
example a capacitor at that bus). With `ac_opf_load_shed = true`, load
shedding at `demand_fail_cost` is offered first. The block then reports
the shed load.

## 2. Solver routes

| rank | route | licence | role |
|------|-------|---------|------|
| 1 | **SLP**: sequential LP with trust region on the existing LP plugins (HiGHS, CPLEX, CLP, …) | none (HiGHS/CLP) | primary, default |
| 1 | **Ipopt**: interior point through a new NLP plugin `libgtopt_nlp_ipopt.so` | EPL-2.0, dynamically loaded | first-class alternative; cross-check |
| 2 | Gurobi nonconvex QCQP (rectangular) | commercial | offline global check (case5/case14) only |
| 3 | SOC relaxation on CPLEX | commercial | lower bound (not implemented, §8) |

Both primary routes solve the same model and must agree on the PGLib
optima (§6). That agreement also validates the derivatives.

**Why SLP is the default.**
- It uses only infrastructure gtopt already ships and trusts: the LP
  plugins, their thread safety and their basis warm start.
- Its duals at convergence are LP duals of the linearised rows. Those are
  exactly the quantities the AC check loop re-linearises and prices, so
  the loop's LP agrees with the AC multipliers on the first pass.
- It needs no third-party linear solver: no MUMPS mutex, no HSL licence.

Ipopt converges in fewer and more robust iterations from poor starts and
gives second-order KKT points. It is the cross-check, and the faster route
where SPRAL is available (§5).

### 2.1 SLP (Mhanna & Mancarella, IEEE TPWRS 37(1), 2022, doi:10.1109/TPWRS.2021.3097066)

At iterate `x^k = (V, θ, P_g, Q_g)` one LP is solved. Its columns are
absolute `V, θ, P_g, Q_g`, slacks, `d^±`, shed fractions and cost
epigraphs `t_g`:

- P and Q balance: `g(x^k) + ∇g(x^k)(x − x^k) + s⁺ − s⁻ = 0`.
- MVA at both ends: `|S|(x^k) + ∇|S|(x^k)(x − x^k) − s_S ≤ S̄`, using `|S|`
  rather than `|S|²` so the row is 1-homogeneous and well scaled.
- Angle differences: linear, exact.
- Quadratic cost, through an epigraph `t_g ≥ c_1 P + c_2(2 p_j P − p_j²)`
  with tangents at `n` static points over `[P_min, P_max]` plus one
  tangent at every accepted iterate. This is an outer approximation,
  exact at `P^k`.
- Trust region (box): `|V − V^k| ≤ r Δ_V`, `|θ − θ^k| ≤ r Δ_θ`,
  `|P − P^k| ≤ r Δ_P (P_max − P_min)`, intersected with the physical
  bounds.

The merit is `φ = f + ν (Σ|g| + Σ max(0, |S| − S̄))`. The LP prices
its elastic slacks at `M`, but the merit penalty `ν` is twice the largest
balance / MVA multiplier of the LP (rows on their slack left out),
capped at `M`, set from the first duals and then only raised; the model
decrease `m(0) − m(d)` prices the LP slacks at the same `ν`. With
`ν = M` the `O(‖d‖²)` linearisation error times `M` exceeds the
`O(‖d‖)` cost decrease near the optimum and the trust region collapses
(case5_pjm stopped 0.04 % above its optimum). The step is
accepted if `ρ = (φ(x^k) − φ(x̃)) / (m(0) − m(d)) ≥ 0.1`. The radius
doubles when `ρ > 0.75` and the step reaches the box; it is cut to
¼ of the step when `ρ < 0.25`. A rejected step first tries one
second-order correction (the same LP, with values at `x̃` and the
Jacobian at `x^k`) against the Maratos effect. The iteration stops when
the predicted decrease is ≤ `1e-9·max(1, |φ|)`, or the step vanishes at
a point with mismatch ≤ `ac_opf_tolerance`. Two stall stops end the
linear tail: five accepted feasible steps with a relative merit change
below 1e-9, or a trust radius below 1e-6 at a feasible point (the
message says `stalled`; `kkt_residual` keeps the remaining first-order
error).

The LP structure is fixed across iterations: only the coefficients,
right-hand sides and bounds change, and cost tangents are appended.
Every LP starts from the previous basis, with new rows basic, and dual
simplex re-optimises in a few pivots.

At convergence the row duals of the LP are the AC-OPF multipliers (a
first-order KKT match). The reduced costs left on trust-region bounds
measure the remaining KKT error (`kkt_residual`).

### 2.2 Ipopt (NLP plugin)

The NLP is exactly §1, with `|S|²` rows and the exact Hessian of the
Lagrangian. `include/gtopt/nlp_backend.hpp` is a small, generic C++
interface:
- the problem supplies `f`, `∇f`, `g`, `J_g` (fixed sparsity) and
  `∇²L` (lower triangle), plus bounds;
- the solve takes a primal and dual warm start (`x`, `λ`, `z_L`, `z_U`)
  and returns the same.

The plugin is `libgtopt_nlp_<name>.so`. It is found on the same path as
the LP plugins and checked the same way (world-writable location,
build-id manifest, build tag, ABI version, and a probe solve of a
2-variable NLP). It is listed by `--solvers` as kind `nlp`. When it is
missing, a warning names the search path and the run falls back to SLP.

### 2.3 Starts

Without a start, both routes begin at the DC power-flow angles of the
mid-range (or `P⁰`) dispatch with |V| = 1. `acopf::dc_opf_start` gives a
better one: the lossless DC-OPF (generator costs, MVA ratings as
`|b (θ_f − θ_t)| ≤ S̄`, angle-difference limits, quadratic costs by
tangents) solved on the LP plugin, its angles and `P_g` with |V| = 1 and
`Q_g = 0`. It falls back to the DC power-flow start when no LP solver is
available. A flat start (|V| = 1, θ = 0, `P_g` mid-range) is the
cold-start reference of §6.

## 3. Interface for the AC check loop (`ac_check_validator = opf`)

`model_options.ac_check_validator` selects the AC check's block solver:

- `power_flow` (default): Newton with the distributed slack, PV/PQ
  switching and the shunt band control.
- `opf`: per island, the minimal-redispatch AC-OPF
  (`Objective::validate`) with the `ac_opf_*` solver options
  (`ac_opf_solver`, `ac_opf_tolerance`, `ac_opf_max_iterations`,
  `ac_opf_nlp_max_iterations`, `ac_opf_nlp_linear_solver`,
  `ac_opf_vmin` / `ac_opf_vmax`; `ac_opf_mode` is independent). Every
  dispatched unit is an OPF unit within its LP column bounds of the
  block, with its dispatch as `P⁰`;
  PV units keep their Q range, PQ units their fixed Q; bus |V| stays
  within `vmin_pu` / `vmax_pu`; shunt banks stay at their steps. Line
  ratings are not imposed, so the derate loop reads the AC flows exactly
  as it reads Newton's. The redispatch is reported as the unit shares;
  a converged point with P/Q slack marks the block AC-infeasible, names
  the bus of the largest slack and, with `ac_check_reactive_candidates`,
  sizes the Q slack as shunt support (re-solved to confirm it).

`include/gtopt/ac_opf.hpp` is self-contained. It depends only on
`ac_power_flow.hpp`, the LP plugin registry and the NLP registry.

```cpp
acopf::Result acopf::solve(const acpf::Network& net,    // same units as acpf
                           const acopf::OpfData& data,  // units, limits, costs
                           const acopf::Options& opts,
                           const acopf::WarmStart* start = nullptr);
```

- **Input.** An `acpf::Network`: `s_load` is the fixed consumption at
  each bus, net of everything that is not an OPF unit. Its `b_shunt`,
  `branches` and `slack` are used. Its `v_set`, `participation`, `q_min`
  and `q_max` are ignored, because the OPF sets V and the slack itself.
  `OpfData` adds the units (bus, P/Q limits, cost, dispatch `p0`), bus
  `vmin`/`vmax`/`g_shunt`/shed cost, and branch `rate`/angle limits.
- **Warm start.** `WarmStart{vm, va, pg, qg}` holds per-bus and per-unit
  values, so the caller maps them by uid. `start.v` (a
  `span<const Complex>`, for example the NR solution) is accepted as
  well. The optional duals (`lam_p`, `lam_q`, multipliers) seed Ipopt's
  `warm_start_init_point`. The SLP basis and trust radius are reused when
  the structure signature matches.
- **Output** (`Result`):
  - status: `optimal`, `infeasible` (slack > tol), `not_converged`,
    `solver_error` or `unavailable`;
  - the point `V, θ, P_g, Q_g` and the from/to terminal flows;
  - `lmp_p`, `lmp_q`, with the P price split into energy, loss and
    congestion;
  - multipliers on `V_min`/`V_max`, `Q_min`/`Q_max`, `P_min`/`P_max`,
    MVA from/to and angle;
  - per-unit redispatch and its cost; per-bus P/Q slack and shed;
  - the list of binding limits; the warm start to keep.
- **Thread safety.** No global or static mutable state. Each call owns
  its LP backend or Ipopt application. One call per thread, any number of
  threads. The SLP throughput scales with threads (§5). Ipopt with MUMPS
  is serialised inside Ipopt (§5).

## 4. gtopt integration (`ac_opf_mode`)

After the AC check of a (scene, phase), `ac_opf_refine` builds one
problem per selected block from the solved LP:
- the network as the AC check builds it: lines with a reactance, built
  in the block, `r, x` over `voltage²`, taps, shifts and charging;
- the units with their LP column bounds (P), Q limits
  (`qmin`/`qmax`/`smax`) and `gcost`;
- the fixed injections: demand served, storage, DC links and units
  without a cost, all at their LP values;
- the reference bus.

The blocks go through `make_solver_work_pool`, chunked as in the AC
check. Outputs are written per (scene, phase) as parquet (or CSV under
`output_format = csv`) under `<output>/AcOpf/`:

| file | rows | columns |
|------|------|---------|
| `block_s*_p*` | (scenario, stage, block) | status, objective, cost, DC cost, cost gap, redispatch MW/cost, slack P/Q, iterations, seconds, warm |
| `bus_s*_p*` | × bus uid | vm, va, lmp_p, lmp_q, lmp_energy, lmp_loss, lmp_congestion, lmp_dc (the LP's own balance dual), mu_vmin, mu_vmax, slack_p, slack_q |
| `line_s*_p*` | × line uid | p_from, q_from, p_to, q_to, s_from, s_to, rate, mu_s_from, mu_s_to, mu_angle, loss |
| `generator_s*_p*` | × unit (`element` = `generator` or `capacitor`, a switched bank; `uid` of that element) | p_dc, p_ac, q_ac, redispatch, mu_pmin, mu_pmax, mu_qmin, mu_qmax |
| `binding_s*_p*` | × binding limit (`kind`; `element` = `bus`, `line`, `generator` or `capacitor`; `uid`) | value, limit, multiplier |

Options, all `model_options`:

| option | default | effect |
|--------|---------|--------|
| `ac_opf_mode` | `off` | `off`, `validate`, `redispatch`, `cost` |
| `ac_opf_solver` | `slp` | `slp` (LP plugin of `--solver`), `ipopt` (NLP plugin; falls back to `slp` when missing) |
| `ac_opf_blocks` | `selected` | `selected` (the AC check's representative blocks), `all` |
| `ac_opf_tolerance` | `1e-6` | mismatch / KKT tolerance [p.u.] |
| `ac_opf_max_iterations` | `300` | SLP iterations |
| `ac_opf_nlp_max_iterations` | `3000` | Ipopt iterations (`max_iter`) |
| `ac_opf_load_shed` | `false` | offer load shedding at `demand_fail_cost` |
| `ac_opf_redispatch_premium` | `1.0` | $/MWh on \|ΔP\| in `redispatch` |
| `ac_opf_warm_start` | `automatic` | `none` (DC-angle cold start), `power_flow`, `previous_iteration`, `scenario`, `neighbor_block`, `automatic` |
| `ac_opf_vmin` / `ac_opf_vmax` | `0.9` / `1.1` | bus limits where `Bus` has none |
| `ac_opf_nlp_linear_solver` | `auto` | Ipopt `linear_solver`: `auto` (SPRAL if present, else MUMPS), `mumps`, `spral`, `ma27`, … |

Threads and chunks reuse `ac_check_threads`, `ac_check_chunk_mode` and
`ac_check_chunk_size`.

## 5. Thread safety and throughput

(Measurements in §7.)

- **LP plugins under SLP.** gtopt already solves LPs concurrently in
  separate backend instances (SDDP forward/backward passes, cascade,
  `make_solver_work_pool`). HiGHS, CPLEX (one env per instance), CLP,
  Gurobi (one env per backend) and MindOpt are used that way in
  production. cuOpt is GPU-class and admission-controlled by the pool.
  SLP holds one backend per call, so its concurrency is the same as
  gtopt's own LP work.
- **Ipopt.** `IpoptApplication` instances are independent. MUMPS 5.x
  (sequential, libmpiseq) keeps Fortran module state that is not
  re-entrant, so Ipopt ≥ 3.14 wraps every MUMPS call in a process-wide
  mutex. Concurrent solves are correct but their factorisations
  serialise. SPRAL (BSD-3) is re-entrant, so with
  `ac_opf_nlp_linear_solver = spral` (or `auto` when Ipopt was built with
  SPRAL) the blocks scale with threads. Set `OMP_NUM_THREADS=1` and
  `OMP_CANCELLATION=TRUE`, `OMP_PROC_BIND=TRUE` as SPRAL requires.

## 6. Validation against published cases

**Data.** PGLib-OPF v23.07 [1], typical operating conditions (TYP),
read from the MATPOWER files by `include/gtopt/matpower_case.hpp`
(quadratic costs, MVA ratings `rate_a`, angle-difference limits, bus
|V| bands, shunts, taps and shifts). The reference is the AC objective
of PGLib's `BASELINE.md` (PowerModels.jl 0.19.9 + Ipopt 3.14.4, ACP
formulation), given there to five significant digits, so a gap within
±0.005 % is a match. The DC column of the same table checks
`dc_opf_start`.

**Runs.** The disabled doctest `AC-OPF PGLib benchmark`
(`test/source/test_ac_opf.cpp`) solves every case with both routes from
two starts and writes one CSV row per run:

```bash
ulimit -c unlimited
GTOPT_PGLIB_DIR=<pglib-opf checkout> \
GTOPT_PGLIB_CASES=case14_ieee,case30_ieee,case57_ieee,case118_ieee,case300_ieee,case1354_pegase,case2869_pegase \
GTOPT_PGLIB_LP_SOLVER=<lp solver> GTOPT_PGLIB_OUT=pglib_acopf.csv \
  build/test/gtoptTests -tc="AC-OPF PGLib benchmark" --no-skip
```

- **Starts.** `cold`: flat start, |V| = 1, θ = 0, P_g mid-range,
  Q_g = 0. `dc`: `acopf::dc_opf_start` (§2.3), its time included.
- **Routes.** SLP on an LP plugin (one thread, dual
  simplex, basis carried between iterations); Ipopt 3.14.19 with MUMPS
  (`ac_opf_nlp_linear_solver = auto` without `OMP_CANCELLATION`), exact
  Hessian.
- **Settings.** Defaults: tolerance 1e-6 p.u., 300 iterations; a warm
  SLP start that does not converge is redone once from the DC
  power-flow start (iterations summed, flagged as fallback).
- **Measures.** Gap = (objective − PGLib AC) / PGLib AC. Max violation =
  the largest excess over an MVA rating, a |V| band or an angle limit
  (MVA or p.u. / rad, at the returned point). Max mismatch = the largest
  P/Q balance error [MW / MVAr]. Iterations: SLP iterations (LP solves
  plus second-order corrections; simplex pivots apart) or Ipopt
  iterations. Wall time of one solve on a shared 18-core host (other
  jobs running, `nice 10`), so times are indicative; Ipopt rows only.

## 7. Results

| case | route | start | status | objective [$/h] | gap | max viol. | max mismatch | iter. (LP pivots) | time [s] |
|---|---|---|---|---:|---:|---:|---:|---:|---:|
| case5_pjm | slp | cold | optimal | 17551.89 | −0.000 % | 0 | 1.6e-13 | 510 (199) ¹ | — |
| case5_pjm | slp | dc | optimal | 17551.89 | −0.000 % | 1.5e-13 | 6.8e-14 | 196 (104) | — |
| case5_pjm | ipopt | cold | optimal | 17551.89 | −0.000 % | 1.1e-08 | 3.7e-12 | 22 | 0.02 |
| case5_pjm | ipopt | dc | optimal | 17551.89 | −0.000 % | 1.1e-08 | 3.7e-12 | 23 | 0.01 |
| case14_ieee | slp | cold | optimal | 2178.08 | −0.001 % | 0 | 2.2e-13 | 21 (56) | — |
| case14_ieee | slp | dc | optimal | 2178.08 | −0.001 % | 0 | 1.4e-14 | 16 (40) | — |
| case14_ieee | ipopt | cold | optimal | 2178.08 | −0.001 % | 0 | 3.1e-12 | 21 | 0.07 |
| case14_ieee | ipopt | dc | optimal | 2178.08 | −0.001 % | 0 | 3.1e-12 | 19 | 0.03 |
| case30_ieee | slp | cold | optimal | 8208.52 | +0.000 % | 0 | 1.2e-12 | 92 (164) | — |
| case30_ieee | slp | dc | optimal | 8208.52 | +0.000 % | 4.4e-10 | 8.2e-11 | 174 (252) | — |
| case30_ieee | ipopt | cold | optimal | 8208.52 | +0.000 % | 6.0e-09 | 2.9e-10 | 20 | 0.03 |
| case30_ieee | ipopt | dc | optimal | 8208.52 | +0.000 % | 6.0e-09 | 2.9e-10 | 19 | 0.03 |
| case57_ieee | slp | cold | optimal | 37589.34 | +0.001 % | 0 | 4.1e-13 | 41 (224) | — |
| case57_ieee | slp | dc | optimal | 37589.34 | +0.001 % | 0 | 5.4e-13 | 27 (216) | — |
| case57_ieee | ipopt | cold | optimal | 37589.34 | +0.001 % | 0 | 5.5e-14 | 19 | 0.13 |
| case57_ieee | ipopt | dc | optimal | 37589.34 | +0.001 % | 0 | 5.8e-14 | 22 | 0.07 |
| case118_ieee | slp | cold | optimal | 97213.61 | −0.000 % | 8.1e-13 | 4.0e-13 | 96 (2782) | — |
| case118_ieee | slp | dc | not converged ² | 97213.61 | −0.000 % | 9.0e-13 | 3.7e-13 | 600 (16583) ¹ | — |
| case118_ieee | ipopt | cold | optimal | 97213.61 | −0.000 % | 2.9e-09 | 6.5e-09 | 35 | 0.15 |
| case118_ieee | ipopt | dc | optimal | 97213.61 | −0.000 % | 2.9e-09 | 6.5e-09 | 33 | 0.18 |
| case300_ieee | slp | cold | optimal | 565220.27 | +0.000 % | 8.9e-16 | 1.8e-10 | 268 (7222) | — |
| case300_ieee | slp | dc | optimal | 565222.22 | +0.000 % | 1.8e-15 | 9.3e-11 | 122 (3806) | — |
| case300_ieee | ipopt | cold | optimal | 565219.97 | −0.000 % | 3.3e-08 | 6.1e-10 | 39 | 0.40 |
| case300_ieee | ipopt | dc | optimal | 565219.97 | −0.000 % | 3.3e-08 | 6.1e-10 | 42 | 0.46 |
| case1354_pegase | slp | cold | stalled ³ | 1261512.55 | +0.215 % | 1.0e-08 | 2.6e-09 | 69 (27665) | — |
| case1354_pegase | slp | dc | stalled ³ | 1259533.60 | +0.058 % | 1.4e-08 | 1.2e-08 | 457 (58952) ¹ | — |
| case1354_pegase | ipopt | cold | optimal | 1258843.99 | +0.003 % | 7.8e-08 | 3.6e-09 | 55 | 3.49 |
| case1354_pegase | ipopt | dc | optimal | 1258843.99 | +0.003 % | 7.8e-08 | 3.6e-09 | 47 | 4.49 |
| case2869_pegase | slp | cold | stalled ³ | 2464773.80 | +0.080 % | 6.3e-10 | 5.0e-08 | 358 (94915) ¹ | — |
| case2869_pegase | slp | dc | stalled ³ | 2464773.80 | +0.080 % | 6.3e-10 | 5.0e-08 | 358 (108868) ¹ | — |
| case2869_pegase | ipopt | cold | optimal | 2462790.44 | −0.000 % | 7.8e-08 | 7.2e-09 | 61 | 10.5 |
| case2869_pegase | ipopt | dc | optimal | 2462790.44 | −0.000 % | 7.8e-08 | 7.2e-09 | 53 | 14.3 |

PGLib AC references [$/h]: case5_pjm 1.7552e+04, case14_ieee 2.1781e+03,
case30_ieee 8.2085e+03, case57_ieee 3.7589e+04, case118_ieee 9.7214e+04,
case300_ieee 5.6522e+05, case1354_pegase 1.2588e+06, case2869_pegase
2.4628e+06.

¹ The start did not converge within 300 iterations and was redone from
the DC power-flow start (fallback); the count is the sum of both.
² Iteration limit at a feasible point within 3e-8 of the optimum: the
SLP tail is linear here.
³ Status `optimal` (AC-feasible, mismatch ≤ tolerance) reached by the
stall stop of §2.1, not by a first-order KKT point: the trust-box
reduced costs (`kkt_residual`, 7.7e3–3.7e4 $/h per p.u.) are far from
zero and the objective lies 0.06–0.2 % above Ipopt's.

**Findings.**

- **Ipopt** reproduces every PGLib reference within the precision of
  the published value (max gap 0.003 %), at violations ≤ 8e-8 and
  mismatches ≤ 1e-8, in 19–61 iterations; 0.01–14 s from case5 to
  case2869.
- **SLP** matches the references on every case up to 300 buses
  (|gap| ≤ 0.001 %) with exact feasibility (violations ≤ 5e-10). On the
  PEGASE cases (1354, 2869 buses) it ends AC-feasible but 0.06–0.22 %
  above the optimum: there the optimum is far from
  a vertex of the linearisation and the trust-region SLP converges
  linearly. Ipopt is the route for large networks and for the reference
  optimum; the SLP point is a valid AC-feasible dispatch.
- **DC-OPF start.** `dc_opf_start` reproduces the PGLib DC objectives
  (case14 +0.001 %, case30 −0.025 %, case57 0.000 %, case118 −0.013 %,
  case300 −0.018 %, case1354 +0.004 %; PGLib's DC model differs in
  details such as shunt losses). From it Ipopt needs 1–8 fewer iterations
  on 5 of 8 cases (1–3 more on the others), but the DC-OPF solve (about the cost of a few Ipopt
  iterations) offsets the gain: wall times are within noise of the cold
  start. For the SLP the DC start cuts the iterations by a quarter to a half on
  case5, case14, case57 and case300, doubles them on case30, and on case118 / case1354 it
  leads to a slower tail. Neither route needs it on PGLib; it matters
  for starts that are not flat (no voltage profile known) and for
  infeasible-looking DC dispatches.
- **Fixes found by this benchmark** (in the same commit series): the
  LP matrices repeated (row, col) entries (HiGHS refused the load,
  another backend crashed); the SLP merit used the LP's elastic price, which
  froze the trust region 0.04 % above the case5 optimum; the Ipopt
  plugin of a source build did not load (RUNPATH) and SPRAL failed
  without `OMP_CANCELLATION=TRUE`.

## 8. Open issues

- SLP tail on large meshed networks (PEGASE): a second-order step
  (SQP-like Hessian of the Lagrangian on the angle / voltage block) or
  switching to Ipopt after the SLP has found the feasible region.
- SPRAL concurrency numbers need `OMP_CANCELLATION=TRUE
  OMP_PROC_BIND=TRUE` in the environment of the process.

## References

1. S. Babaeinejadsarookolaee et al., "The Power Grid Library for
   Benchmarking AC Optimal Power Flow Algorithms", arXiv:1908.02788,
   2019. <https://github.com/power-grid-lib/pglib-opf> (CC BY 4.0).
2. M. Mhanna and P. Mancarella, "An Exact Sequential Linear Programming
   Algorithm for the Optimal Power Flow Problem", IEEE Trans. Power
   Syst. 37(1), 2022, doi:10.1109/TPWRS.2021.3097066.

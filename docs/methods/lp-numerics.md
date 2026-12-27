# Numerical stability of gtopt LPs

This page explains what numerical stability means for the linear programs
gtopt builds, how to measure it (the basis condition number $`\kappa`$ and
the coefficient ranges), what gtopt does to keep its LPs well behaved, and
which options and log lines help you diagnose a bad case.

Companion pages (this page links to them and does not repeat them):

- [LP scales sidecar](../lp-scales.md): the file written by `--lp-scales`
  that carries the scale factors needed to read a dumped model back in
  physical units.
- [Numerical-stability monitor](../numerical-stability.md): the CI and
  nightly tests that catch regressions in coefficient ranges and $`\kappa`$.

Every statement about gtopt below cites the source as `file:function`.
References are numbered `[N]` and listed in [section 10](#10-references).

## Contents

1. [Introduction](#1-introduction)
2. [The condition number](#2-the-condition-number)
3. [Other quality indicators](#3-other-quality-indicators)
4. [What gtopt does to keep LPs stable](#4-what-gtopt-does-to-keep-lps-stable)
5. [Options and diagnostics for users](#5-options-and-diagnostics-for-users)
6. [Numerical problems specific to power-system models](#6-numerical-problems-specific-to-power-system-models)
7. [Solver tolerances and gap](#7-solver-tolerances-and-gap)
8. [Degeneracy](#8-degeneracy)
9. [Indicators to monitor (literature)](#9-indicators-to-monitor-literature)
10. [References](#10-references)

Appendices: [Proposed indicators](#a-proposed-indicators) and
[Known gaps](#b-known-gaps).

## 1. Introduction

### 1.1 Floating point, rounding, cancellation

A computer stores a real number with a 53-bit significand (IEEE 754
double precision), so every stored value carries a relative error of at
most the unit roundoff $`u \approx 1.1\times10^{-16}`$ and the working
precision is about 16 decimal digits [1].  Each arithmetic operation adds
a rounding error of that size.  Two effects turn this harmless noise into
wrong answers:

- **Cancellation.** Subtracting two nearly equal numbers (for example
  two large cost terms that offset each other) leaves a result whose
  leading digits are gone: the absolute error is unchanged but the
  relative error grows by the ratio of the operands to the difference.
- **Mixed magnitudes.** Adding a value of order $`10^{9}`$ to one of order
  $`10^{-3}`$ discards the digits of the small one.  An LP whose
  coefficients span many decades forces the solver to do exactly this.

An algorithm is *numerically stable* when it returns the exact answer to
a slightly perturbed problem.  A *problem* is *well conditioned* when its
answer is insensitive to small perturbations of the data.  Numerical
trouble in an LP solve is almost always an ill-conditioned model, not a
buggy solver: the data themselves are close to a degenerate or singular
configuration, or are written in units that hide the structure.

### 1.2 Where it bites in an LP solve

- **Simplex (primal or dual).** Each iteration solves linear systems with
  the current basis matrix $`B`$ (a square sub-matrix of the constraint
  matrix), done through a sparse LU factorisation updated from iteration
  to iteration.  If $`B`$ is ill conditioned the computed primal values
  $`x_B = B^{-1}b`$ and the dual values $`y^\top = c_B^\top B^{-1}`$ lose
  digits, pivots become tiny, and the solver may cycle, refactor often or
  return a solution that violates its own tolerances.
- **Barrier (interior point).** Each iteration solves the normal
  equations $`A\,D\,A^\top \Delta y = r`$ with $`D`$ a diagonal matrix whose
  entries move apart by many decades as the iterates approach the
  boundary of the feasible set; the matrix is factorised by Cholesky (or
  an augmented system by $`LDL^\top`$).  Wide coefficient ranges worsen the
  conditioning of $`A D A^\top`$ directly and cause a loss of positive
  definiteness.
- **What the user sees.** Three families of results are affected, in this
  order of fragility:
  1. *Primal feasibility*: constraints violated by more than the
     tolerance (typically $`10^{-6}`$ absolute) after the solver stops, or
     "optimal but unscaled infeasibilities" messages.
  2. *Dual values* (nodal prices, water values): they are a product with
     $`B^{-1}`$ and are usually the first thing to become noisy.  They are
     also the quantities SDDP averages into cuts.
  3. *Reduced costs*: the same, and they feed the Benders cut
     coefficients.
- **Solve time.**  Numerical quality is not only about accuracy: a badly
  scaled or ill-conditioned LP also takes longer to solve, often much
  longer (section 1.4).

### 1.3 Why GTEP and SDDP models are prone to it

- **Mixed units.** MW, hm$`^3`$, m$`^3`$/s, radians, \$ and k\$ appear in the
  same rows.  A reservoir balance mixes hm$`^3`$ with m$`^3`$/s times hours
  (a factor $`3600/10^{6}`$); the Kirchhoff row mixes radians with
  MW $`\times`$ per-unit reactance ($`10^{-4}`$ to $`1`$).
- **Long horizons.** Discount factors, stage durations (up to 8760 h) and
  scenario probabilities are folded into the cost coefficients
  ($`cost\_factor = probability \times discount \times duration`$), so
  costs of the same physical meaning differ by orders of magnitude from
  the first stage to the last.
- **Big-M.** Switching a line off (transmission switching) or modelling
  a unit commitment disjunction introduces coefficients of the size of
  the largest possible value of the coupled variable.
- **Penalty costs.** Demand failure ($`10^{3}`$ \$/MWh) next to a loss
  incentive (0.1 \$/MWh) already spans four decades in the objective.
- **Cuts.** In SDDP every iteration adds Benders cuts whose coefficients
  are water values and whose right-hand sides are accumulated future
  costs of the order of $`10^{6}`$ to $`10^{10}`$ \$.  Cuts are dense rows
  added to the master LP, so they are a steady source of bad conditioning
  that grows with the iteration count.

### 1.4 Numerical quality and solve time

The same defects that cost digits also cost time.  Klotz and Newman [12]
discuss round-off and numerical instability together with the other
causes of slow LP solves, and the solver manuals describe the
mechanisms [3][14]:

- **More simplex iterations.**  Tiny pivots are rejected, so the solver
  refactorises the basis more often and takes more degenerate pivots;
  degeneracy (section 8) adds stalling and the work of the
  anti-cycling and perturbation safeguards.
- **Fallbacks.**  When the solver detects numerical trouble it restarts
  from a factorisation with a stricter pivot rule (a tightened
  Markowitz tolerance), perturbs the problem, switches to higher
  precision or reports a non-optimal status; Gurobi lists the
  corresponding log messages ("Markowitz tolerance tightened",
  "switch to quad precision") as signs of numerical issues [3].  gtopt
  adds its own cycle on a non-optimal result: up to
  `solver_options.max_fallbacks` (default 2) further solves with
  another algorithm (`include/gtopt/solver_options.hpp`,
  `LinearInterface::initial_solve` / `resolve`), each a full solve.
- **Barrier.**  The normal equations of 1.2 lose accuracy, the
  interior point needs more iterations to reach its tolerance, and the
  crossover to a basis is harder.
- **MIP.**  Big-M rows and wide ranges give weak LP bounds, so the tree
  grows; node LPs inherit the conditioning of the root, and collecting
  the kappa statistics itself has a cost (up to about 10 % with
  `sample`, [15]).
- **SDDP.**  Every effect multiplies by the number of solves: thousands
  of forward, backward and aperture LPs per iteration.  Warm starts
  from a previous basis help only while the basis stays well
  conditioned, and the cuts added each iteration (6.6) make later
  solves harder, so the cost grows with the iteration count.

**Measured on a public case.**  `case3375wp` (3374 buses, 4161 lines,
DC OPF, one block), HiGHS 1.16, exact $`\kappa`$, three runs each, on a
build of `master` (late November 2026):

| Run | Simplex iterations | HiGHS time | $`\kappa`$ (exact) | Matrix range (HiGHS log) | Objective |
|-----|--------------------|------------|-------------------|--------------------------|-----------|
| default scaling | 2044 | 0.28 to 0.33 s | $`1.31\times10^{5}`$ | $`[3\times10^{-3},1]`$ | 7 648 777.35 |
| `--no-scale` | 2031 | 0.30 to 0.34 s | $`2.86\times10^{5}`$ | $`[3\times10^{-4},1]`$ | 7 648 777.35 |

The scaling layers halve $`\kappa`$ and narrow the matrix range by a
decade, but the solve time and iteration count do not change: this case
is well conditioned either way, far inside the stable band.  The time
penalty of the list above appears only once a case is badly scaled or
nearly singular.  The SDDP benchmark quoted at
`PlanningOptionsLP::default_scale_objective` records $`\kappa`$, not
time; a timed comparison on a large ill-conditioned case is part of the
measurement proposed in A.12.  (`ieee_118b` was also run but is solved
entirely by presolve, zero simplex iterations, so it shows nothing.)

## 2. The condition number

### 2.1 Definition

For a square non-singular matrix $`A`$ and a matrix norm $`\|\cdot\|`$,

```math
\kappa(A) = \|A\|\,\|A^{-1}\|.
```

In the 1-norm, which is what simplex codes use,
$`\kappa_1(A)=\|A\|_1\|A^{-1}\|_1\ge1`$, and $`\kappa=\infty`$ for a
singular matrix [1].

### 2.2 Meaning

For a linear system $`Ax = b`$ the relative error of the computed solution
obeys, to first order,

```math
\frac{\|\delta x\|}{\|x\|}\;\lesssim\;\kappa(A)\,
\left(\frac{\|\delta A\|}{\|A\|}+\frac{\|\delta b\|}{\|b\|}\right),
```

and the perturbations $`\delta A`$, $`\delta b`$ are at least of the size of
the roundoff, $`u\approx10^{-16}`$ [1].  The rule of thumb is therefore

```math
\text{digits lost}\;\approx\;\log_{10}\kappa
\qquad\Longrightarrow\qquad
\text{digits left}\;\approx\;16-\log_{10}\kappa .
```

With $`\kappa=10^{9}`$ about seven digits remain in the basic solution, and
the *dual* values, which involve one more solve, are usually worse.  When
the solver's feasibility tolerance is $`10^{-6}`$ the margin is gone at
$`\kappa\approx10^{10}`$.

### 2.3 Basis $`\kappa`$ versus matrix $`\kappa`$

The constraint matrix $`A`$ of an LP is rectangular, so its condition
number is not defined as above.  What matters for the accuracy of the
simplex answer is the condition number of the **final basis** $`B`$, the
square sub-matrix of the optimal basic columns (structural columns and
slacks).  The solver reports this number as "kappa".  It depends on the
basis chosen, so two different optimal bases of the same degenerate LP
can have very different $`\kappa`$.  The coefficient ranges of section 3
are cheaper, solver-independent *proxies*: a wide range does not prove a
large $`\kappa`$ but makes it likely, and a narrow range does not protect
against a nearly dependent set of rows.

### 2.4 Solver guidance and reporting

- **CPLEX** reports the 1-norm condition number of the final basis
  (`CPX_KAPPA`, read with `CPXgetdblquality`; `CPX_EXACT_KAPPA` computes
  it exactly) and classifies bases as *stable* ($`\kappa<10^{7}`$),
  *suspect* ($`10^{7}\le\kappa<10^{10}`$), *unstable*
  ($`10^{10}\le\kappa<10^{14}`$) and *ill-posed* ($`\kappa\ge10^{14}`$)
  [2][16][17].  For a MIP the parameter `mip.strategy.kappastats`
  (`CPXPARAM_MIP_Strategy_KappaStats`: off, auto, sample, full) makes it
  report the share of simplex bases in each category and an *attention
  level* that combines them; the manual asks to reconsider the model when
  any basis is ill-posed or more than 5 % are unstable [15][16].  The
  user's manual explains ill conditioning and numeric difficulties in
  the simplex chapter [14], and Klotz and Newman [12] and Klotz [13] give
  the practical background.  The common
  advice, and gtopt's default warning threshold, is to keep
  $`\kappa`$ below about $`10^{9}`$ [2][3].
- **HiGHS** reports the same quantity as `Highs::getKappa` (declared in
  `Highs.h`; the user documentation does not describe it): the default is an
  estimate of $`\|B^{-1}\|_1`$ obtained with Hager's algorithm [4][5], and
  `exact` computes $`\|B^{-1}\|_1`$ explicitly (one FTRAN per basis row,
  expensive).  Higham and Tisseur generalised Hager's estimator to a
  block algorithm [18]; all of them return a lower bound that is
  usually close to the true value [1].  HiGHS prints it only when asked
  and it is unavailable after a barrier solve (no basis) [6].
- **Gurobi** exposes `Kappa` and `KappaExact` [3].  Other backends
  (MindOpt, SCIP, cuOpt, CLP/CBC) report no kappa: CLP's
  `conditionNumber()` is absent from multi-factorization builds and its
  `largestDualError()` is a dual error, not a condition number, so
  gtopt does not report it as one (1.5.0).

How gtopt asks for, logs and reports kappa is in
[section 4.5](#45-kappa-tracking-of-every-lp-solved).

## 3. Other quality indicators

Because $`\kappa`$ is only known after a solve, gtopt also measures the LP
before it is solved.  The recommended ranges below follow the Gurobi and
CPLEX numerics guides [2][3]; "range" means $`\log_{10}(\max|v|/\min|v|)`$
over the non-zero finite entries, in decades.

| Indicator | What it is | Recommended | Hard ceiling | Why |
|-----------|-----------|-------------|--------------|-----|
| Matrix coefficient range | $`\max|a_{ij}|/\min|a_{ij}|`$ over non-zeros | $`\le10^{6}`$ (values in $`[10^{-3},10^{6}]`$) | $`10^{9}`$ | LU pivoting, barrier conditioning; solvers warn at about $`10^{6}`$ to $`10^{7}`$ |
| Objective cost range | range of non-zero $`|c_j|`$ | optimal objective in $`[1,10^{4}]`$; range $`\le10^{6}`$ | $`10^{9}`$ | dual feasibility tolerance ($`10^{-6}`$): costs below it are noise |
| RHS and row-bound range | range of finite non-zero row bounds | $`|b_i|\le10^{4}`$ | $`10^{9}`$ | primal feasibility tolerance is absolute |
| Column-bound range | range of finite non-zero bounds | $`|l|,|u|\le10^{4}`$ | $`10^{9}`$ | a bound of $`10^{-6}`$ is within tolerance of zero |
| Variable magnitudes | size of the optimal $`x_j`$ in LP units | near 1 (0.1 to $`10^{3}`$) | | columns far from 1 call for a unit change |
| Row/column norm spread | range of $`\|A_{i\cdot}\|_\infty`$ and $`\|A_{\cdot j}\|_\infty`$ | $`\le10^{3}`$ after equilibration | | what equilibration (section 4.3) tries to flatten |
| Dual magnitudes | size of the optimal $`y_i`$, $`d_j`$ in LP units | within a few decades of the cost scale | | very large duals multiply roundoff into the cuts |
| Free columns | both bounds infinite | none | | no box for IPM / first-order solvers to project onto |

### How to read the solver's statistics

- CPLEX prints, with `set output clonelog`/`display`, a block
  "Matrix coefficient range, objective, bounds, RHS" with min and max of
  each; HiGHS prints "Coefficient ranges: Matrix, Cost, Bound, RHS" in
  its presolve banner and warns when the matrix range exceeds about
  $`10^{6}`$ to $`10^{7}`$ [6].  The CPLEX and HiGHS lines are the same
  figures this page calls "range".
- gtopt computes the same figures itself, on the matrix **as handed to
  the solver** (after scaling), independently of the backend: see
  `LP_QUALITY` in [section 4.5](#45-kappa-tracking-of-every-lp-solved)
  and the `numerics` block of the [LP scales sidecar](../lp-scales.md).
  The [monitor](../numerical-stability.md) tests the same metrics in
  decades.
- A single huge or tiny entry usually sets the whole range.  Look for the
  *names* of the extreme column and row (gtopt prints them) before
  reaching for solver parameters.

## 4. What gtopt does to keep LPs stable

The layers below are applied in this order when an LP is built
(`source/linear_problem.cpp:LinearProblem::flatten`): per-element unit
choices and column scales, matrix equilibration, post-equilibration row
factors, then the global objective division.

### 4.1 Physical-variable scaling

`LP value = physical value / scale` for every column that has a scale
(`include/gtopt/variable_scale.hpp:VariableScale`, convention
`physical = LP x scale`).  Scales come from `variable_scales` entries
(per class, per variable, optionally per element UID, resolved by
`VariableScaleMap::lookup`) and from the automatic rules below; the
global switch `model_options.auto_scale = false` (CLI `--no-scale`)
disables every automatic rule
(`source/planning_lp.cpp:PlanningLP::auto_scale_theta` and its siblings
all return at the top when `auto_scale` is false).

| Quantity | Rule | Source |
|----------|------|--------|
| Reservoir volume (`Reservoir.energy`) | `energy_scale = 10^ceil(log10(emax/1000))` when `emax > 1000` (hm$`^3`$), else 1; the `/1000` keeps cut state coefficients near $`10^{-2}`$ to 1 | `source/planning_lp_storage_scale.cpp:PlanningLP::auto_scale_reservoirs` |
| LNG terminal energy | same rule (`emax > 1000` m$`^3`$) | `PlanningLP::auto_scale_lng_terminals` (same file) |
| Battery, ThermalStorage, HydrogenStorage, AmmoniaStorage, AllowancePool energy | symmetric rule on `E` = `emax`, else `capacity`, else `capmax`: `10^ceil(log10(E/1000))` above 1000, `10^floor(log10(E))` below 1, 1 in between, clamped to $`[10^{-3},10^{6}]`$; LP energy in $`(100,1000]`$ resp. $`[1,10)`$.  Switches `auto_scale_batteries`, `auto_scale_storage` (default on) | `PlanningLP::auto_scale_storage`, rule `PlanningLP::storage_energy_scale` |
| Voltage angle $`\theta`$ | $`\theta_{LP}=scale\_theta\cdot\theta`$ (rad), auto $`scale\_theta = 1/(3\cdot\mathrm{median}(X/V^2))`$; the `Bus.theta` column scale is its reciprocal | `PlanningLP::auto_scale_theta`; `PlanningOptionsLP::scale_theta` |
| Angle bound | auto `theta_max` $`=\sum_l tmax_l\,x_{\tau,l}`$, clamped to $`[2\pi,10^{5}]`$ rad | `PlanningLP::auto_scale_theta` |
| Line loss-link row | per-line scale so the largest segment coefficient is about 1; global fallback `scale_loss_link = 10^{round(-log10 median(R/V^2))}` clamped to $`[1,10^{9}]`$ | `source/line_losses.cpp:make_config`; `PlanningLP::auto_scale_loss_link` |
| Storage flows | the storage builders resolve `energy_scale` and `flow_scale` from the `VariableScaleMap` (class `Battery`, `Reservoir`, ...); flows have no automatic rule, only user `variable_scales` | `source/battery_lp.cpp`; `include/gtopt/storage_lp.hpp:StorageOptions` |
| SDDP $`\alpha`$ (future cost) | `scale_alpha` $`=10^{ceil(\log_{10}\cdot)}`$ rule for cut files; the $`\alpha`$ column is pinned to scale 1 against Ruiz | `source/sddp_cut_io.cpp:effective_scale_alpha`; `source/sddp_method_alpha.cpp` |

Notes on the rules:

- **Why $`scale\_theta`$ is not 1.** The Kirchhoff row is
  $`-\theta_a+\theta_b+x_\tau f=-\varphi`$.  With $`\theta`$ in radians the
  $`\theta`$ coefficient is 1 while $`x_\tau=X/V^2`$ may be $`10^{-4}`$; the
  angle accumulates about eight line drops to the reference bus, so the
  divisor 3 ($`\approx\sqrt{8}`$) balances the angle magnitude against the
  flows (`planning_lp.cpp:k_theta_auto_divisor` and the benchmark in the
  comment of `auto_scale_theta`).  A value below 1 shrinks $`\theta`$ and
  logs a warning (`auto_scale_theta`).
- **Unit-mix detector.** If the spread $`\max x_\tau/\min x_\tau`$ exceeds
  $`10^{4}`$ gtopt warns, above $`10^{6}`$ it logs an error: no choice of
  $`scale\_theta`$ rescues a model that mixes per-unit and physical lines
  (`PlanningLP::auto_scale_theta`).
- **Reservoir flows are deliberately not scaled** automatically: the
  rule was removed because `fmax` is often a $`10^{30}`$ sentinel and
  produced absurd column scales
  (`PlanningLP::auto_scale_reservoirs`, comment "ENERGY-ONLY").
- **Sentinel infinities never become scales**: `storage_energy_scale`
  rejects `is_infinity(E, solver_infinity)` sizes (before 2026-11 the
  reservoir rule tested `emax/1000`, so `emax = 1e30` gave a `1e27`
  scale).
- **Explicit scales win.** The storage rules skip an element with any
  `variable_scales` energy entry, per element or class-wide (before
  2026-11 the reservoir rule only looked at per-element entries, so a
  class-wide entry was silently overridden).
- **Small storages are scaled up, not left at 1.**  A 0.5 MWh battery
  gets $`\sigma_E=0.1`$ (LP energy 5), mirroring the decade rounding of
  the large side: the band $`[1,1000]`$ is left alone so the common
  1-1000 MWh batteries keep their historical LP, and the clamp at
  $`10^{-3}`$ stops sub-kWh storages from pushing the energy-balance
  coefficient $`\sigma_E`$ more than three decades below the flow
  coefficients $`\eta\,\Delta t`$ of the same row.  Flows are not
  rescaled with the energy (they also enter the bus balance), which is
  why the small side is rounded to $`[1,10)`$ instead of the
  $`(100,1000]`$ target of the large side.
- **Measured effect** (2026-11, HiGHS 1.16, exact kappa, 7 stages x 24
  hourly blocks, one bus: batteries of 20 000 / 100 / 0.5 / 0.05 MWh with
  state, a $`10^{7}`$ hm$`^3`$ reservoir, row-max equilibration):
  kappa $`1.93\cdot10^{6}`$ with `auto_scale_batteries = false`,
  $`6.64\cdot10^{5}`$ with it on; the finite-bound range drops from 6 to 5
  decades and the objective agrees to 15 digits.  The whole gain comes
  from scaling the 20 GWh battery down; scaling the two sub-MWh batteries
  up is kappa-neutral on this case (same kappa with only the small or
  only the large side applied).

### 4.2 `scale_objective`

All objective coefficients are divided by `scale_objective` at the end of
`LinearProblem::flatten`.  It touches only the cost vector, never the
matrix or the RHS, so it cannot repair a bad matrix range.  The default
is 1000 for every method, `monolithic`, `sddp` and `cascade`
(`PlanningOptionsLP::default_scale_objective`); before 1.3.0 `sddp`
and `cascade` defaulted to 1.  A value of 1 is meant only for small
verification cases, set explicitly.

A user value in `model_options.scale_objective` always wins.  The value
used is written to `solution.csv` (`scale_objective` column) and to the
LP scales sidecar, and `obj_value` is reported in physical units whatever
the scale.

### 4.3 Matrix equilibration: row-max and Ruiz

`lp_matrix_options.equilibration_method` selects
(`PlanningOptionsLP::equilibration_method`,
`include/gtopt/planning_options_lp.hpp`):

- `none`;
- `row_max`: each row is divided by its largest $`|a_{ij}|`$
  (`source/lp_equilibration.cpp:apply_row_max_equilibration`);
- `ruiz`: the iterative simultaneous row and column equilibration of
  Ruiz [7] (`lp_equilibration.cpp:apply_ruiz_scaling`).  Each round
  computes the infinity norm of every row and column and multiplies by
  $`1/\sqrt{\text{norm}}`$ until the largest deviation from 1 falls under
  `ruiz_tolerance` (default $`10^{-3}`$) or `ruiz_max_iterations` (default
  5) rounds ran (`include/gtopt/lp_matrix_options.hpp`).  Column scaling
  substitutes $`y_j=x_j/\mathrm{colfactor}_j`$ and updates the bounds, the
  cost and the stored column scale.

The default is `ruiz` for a multi-bus Kirchhoff model, `row_max`
otherwise (`PlanningOptionsLP::equilibration_method`).  The default is
resolved per LP, so a cascade level with `use_single_bus = true` uses
`row_max`.

What is kept out of the pass ("pinned"), so that scaling cannot
destroy structure:

- **Integer columns and semantically binary columns** (commitment status,
  start-up, shut-down) keep column factor 1: a non-unit scale would turn
  the bound 1 into a non-integer LP bound
  (`apply_ruiz_scaling`, `colpin`; `LinearProblem::flatten`).
- **Line-loss auxiliary columns** (the $`|f|`$ rows of
  `tangent_signed_flow`) and the SDDP $`\alpha`$ column are pinned for the
  same reason: Ruiz would otherwise drive their scales to extreme values
  (`source/line_losses.cpp`, `pin_scale` comments;
  `source/sddp_method_alpha.cpp`).
- **Pure commitment-logic rows** can keep row factor 1 with
  `lp_matrix_options.pin_logic_rows` (default false: measured no
  $`\kappa`$ gain and a 60-fold slowdown on one MIP;
  `lp_matrix_options.hpp`).

**Post-equilibration row rebalancing.**  Equilibration makes every row
about the same size, which also makes the *dual* of each row whatever size
is needed to compensate.  Two opt-in factors rebalance rows after the
Ruiz/row-max pass, because equilibrating again would undo them
(`LinearProblem::flatten`, section "Post-equilibration dual
conditioning"):

- `lp_matrix_options.water_dual_target`: rows that carry a
  `dual_hint` (reservoir energy balances) are multiplied by
  $`c=\mathrm{clamp}(\text{expected}\,|y_{LP}|/\text{target},\,1/k,\,k)`$
  with $`k=`$ `water_dual_clamp` (default $`10^{3}`$), to bring the LP-space
  water value near the target.
- `lp_matrix_options.kvl_row_scale` (experimental): each node-angle KVL
  row is multiplied by $`c=\mathrm{clamp}(x_{ref}/x_\tau,\,1/k,\,k)`$,
  $`k`$ = `kvl_row_clamp` (default 100), because the KVL dual is
  $`d\mathrm{LMP}/x_\tau`$ and reaches $`10^{6}`$ to $`10^{7}`$ on
  low-impedance corridors (`PlanningOptionsLP::kvl_row_factor`).

Both are exact change-of-variable on rows: the factor $`c`$ is divided out
of the stored row scale, so physical duals, cuts and outputs do not
change.  See [4.4](#44-how-scales-are-composed-and-undone).

### 4.4 How scales are composed and undone

At the end of `LinearProblem::flatten` the scales are stored on the LP
(`m_scaling_`: one `col_scales` vector and one `row_scales` vector) and
the conventions are:

```math
x_{phys}=s_j\,x_{LP},\qquad
y_{phys}=\frac{y_{LP}\;\sigma}{r_i},\qquad
d_{phys}=\frac{d_{LP}\;\sigma}{s_j},
```

with $`s_j`$ the total column scale (element scale times the Ruiz factor),
$`r_i`$ the total row scale (the row's own scale, times the equilibration
factor, divided by any post factor $`c`$) and $`\sigma`$ the objective scale.
Where this is implemented:

- composition of the row scales (`SparseRow::scale` times equilibration
  factor): `LinearProblem::flatten`;
- column bounds `lb/s`, cost `c*s`: `LinearProblem::flatten`;
- physical accessors `LinearInterface::get_col_cost` (`rc x scale_obj /
  col_scale`, `cost_factor` still folded in) and
  `LinearInterface::get_row_dual` (same for rows) in
  `include/gtopt/linear_interface.hpp`;
- user-facing outputs: `OutputContext::add_row_dual` and `add_col_cost`
  divide by `cost_factor` to deliver $`/MWh`$ (documented at those
  accessors);
- rows added after the build (cuts): `LinearInterface::add_row` folds the
  column scales into the new row, divides by $`\sigma`$ and records it in
  the row scale, then equilibrates the row so that the round trip
  `get_row_low = phys_lb` and `get_row_dual = pi_phys` holds
  (`source/linear_interface.cpp:LinearInterface::add_row`, steps 1 to 3).

A scale never changes the optimum; it changes the numbers the solver
sees.  Any code that reads a raw LP dual must use the accessors above.
The `--lp-scales` sidecar publishes $`s_j`$, $`r_i`$ and $`\sigma`$ so external
tools can do the same ([LP scales](../lp-scales.md)).

### 4.5 Kappa tracking of every LP solved

gtopt reads kappa once per solve (`LinearInterface::query_solve_kappa`,
called from `source/linear_interface_solve.cpp`, in both
`initial_solve` and `resolve`) and keeps the largest value.

**Mode.** `solver_options.kappa_mode` is `estimate`, `exact` or `off`.
An unset value takes `$GTOPT_KAPPA_MODE`, else the compiled default,
`estimate` in Debug and CIFast builds and `off` in release builds
(`include/gtopt/kappa_mode.hpp:resolve_kappa_mode`;
`LinearInterface::backend_kappa`).  When every pass resolves to `off`
(`PlanningOptionsLP::kappa_enabled`) no kappa is read, logged or written.
`gtopt --version` prints the active mode (`source/gtopt_cli.cpp`,
`describe_kappa_mode`).  Backend mapping: HiGHS
`plugins/highs/highs_solver_backend.cpp:get_kappa`, CPLEX
`plugins/cplex/cplex_solver_backend.cpp:get_kappa`; a non-finite value is
dropped rather than stored (`finite_kappa`).

**Where it is tracked.**

| Pass | Hook |
|------|------|
| SDDP forward solve | `source/sddp_forward_pass.cpp` (`update_max_kappa`, forward solve and elastic solve) |
| SDDP backward solve | `source/sddp_method_iteration.cpp` (`update_max_kappa` after the target re-solve) |
| SDDP apertures | `source/sddp_aperture_pass.cpp` (`update_max_kappa`, per aperture clone) |
| Monolithic | `source/monolithic_method.cpp` ("Kappa threshold checking" block, after the solve of every (scene, phase) cell) |
| Cascade | each level runs an SDDP solver; the level's max is carried to the next level (`source/cascade_method.cpp`, `carry_kappa`) and written to the summary |

`SDDPMethod::update_max_kappa` (`source/sddp_method_iteration.cpp`) keeps
a grid of the running maximum per (scene, phase) and the last iteration
that updated it.

**Where it is reported.**

- *Warning per LP.* When $`\kappa>`$ `simulation.kappa_threshold` (default
  $`10^{9}`$) and `simulation.kappa_warning` is not `none`:
  `SDDP Kappa [i3 s2 p48]: high kappa 4.87e+11 (threshold 1.00e+09)`;
  monolithic: `High kappa 4.87e+11 (threshold 1.00e+09) at scene 2 phase
  48`.
- *`kappa_warning` modes* (`include/gtopt/planning_enums.hpp:
  KappaWarningMode`): `none`, `warn` (default), `save_lp` (also write the
  LP to `log_directory`, file `kappa_<scene>_<phase>_<iter>.lp`),
  `diagnose` (SDDP only: also rank the cut rows of that cell by
  coefficient ratio and log the worst five,
  `SDDPMethod::diagnose_kappa`).
- *Per-iteration headline.* `SDDP Iter [iN]: ... kappa=1.27e+08`
  (`source/sddp_iteration.cpp`, `current_iter_max_kappa`), and the
  backward timing line carries the time spent querying kappa
  (`bwd_kappa_s`, `log_backward_timing_breakdown`).
- *`solution.csv`.* Columns `kappa` (cell) and `max_kappa` (run-wide SDDP
  maximum); both dropped when kappa is off
  (`include/gtopt/solution_csv.hpp`).
- *End-of-run summary.* `Solver kappa : <max> (max across grid)`
  (`source/gtopt_lp_runner.cpp`), and at debug level one `kappa=` per cell.

**LP_QUALITY (before the solve).** At every flatten gtopt scans the matrix
it hands to the solver and warns, naming the extreme column and row
(`LinearProblem::flatten`, block "LP_QUALITY verdict"):

```text
[s14 p46] LP_QUALITY: ratio=3.02e+07 EXCEEDS threshold 1.00e+07
[s14 p46] LP_QUALITY: max |coeff|=2.10e+10 [col=40210 Line[323].flowp
          row=51 Bus[7].balance] EXCEEDS threshold 1.00e+10
```

The ratio threshold is `lp_matrix_options.lp_coeff_ratio_threshold`
(default $`10^{7}`$); the max-coefficient threshold is
`validation.coeff_warn_max` (default $`10^{10}`$).  At debug level an
`LP_QUALITY: nnz=... max=... min=... ratio=...` line is printed for every
cell even when healthy.  Section 5.3 lists the other warnings.

**Ranges of the LP (one line, always).**  After the build the log shows
the smallest and largest magnitude of the matrix, the costs, the
right-hand sides and the column bounds, with the entry that has each one.
The values are the ones the solver receives (scaled); cut rows added later
are not in them.  With several LPs (SDDP) there is one line for all, and
each extreme names its scene and phase:

```text
LP ranges (scaled, as solved): matrix 3.6e-03 (Generator[2].generation in
  Reservoir[4].volume) to 8.0e+00 (Line[7].flowp in Bus[3].balance);
  cost 4.0e-02 (...) to 9.0e+01 (...); rhs ...; bounds ...
```

Zeros and infinite bounds do not count, nor does the cost of a fixed
column, which cannot move the optimum.

### 4.5.1 Cost and contention of the tracking today

Audit of the hot path (SDDP forward, backward, apertures, cascade):

- **No extra factorisation.**  Kappa is a *query to the solver after the
  solve*, once per solve: `LinearInterface::query_solve_kappa` calls
  `backend_kappa`, which calls `backend->get_kappa()`
  (`source/linear_interface.cpp`).  `get_kappa()` afterwards returns the
  cached value (`m_cache_.kappa()`), so a second reader never queries
  the backend again.  Everything gtopt does with the value (max, warning,
  `solution.csv`) is O(1) work on a `double`.
- **The query itself is not free, and its cost depends on the mode.**
  HiGHS `estimate` is Hager's algorithm, "a handful of FTRAN/BTRAN
  passes" on the existing factorisation; `exact` runs one FTRAN per basis
  row and was about 75 % of all HiGHS CPU on the SDDP cells of a large
  hydrothermal case (about
  $`10^{4}`$ rows), several times the simplex itself
  (`plugins/highs/highs_solver_backend.cpp:HighsSolverBackend::get_kappa`,
  comment).  This is why the default is `estimate` in Debug/CIFast and
  `off` in release builds, and why `exact` is for diagnostics only.  For
  CPLEX, `CPX_KAPPA` is `CPXgetdblquality`
  (`plugins/cplex/cplex_solver_backend.cpp:get_kappa`); the backward
  pass times its kappa work separately (`bwd_kappa_s`).
- **Measurement (small case; not representative of large LPs).**
  `sddp_hydro_3phase`, current build (kappa mode available), HiGHS 1.16,
  45 solves of about 1.4 ms each, 3 runs per `kappa_mode`: summed
  `solution.csv` `solve_time_s` was 0.060 to 0.063 s for `off`, 0.063 to
  0.064 s for `estimate` and 0.061 to 0.062 s for `exact`.  The three
  are indistinguishable: on LPs of tens of rows the query is below the
  timer noise.  So no per-LP percentage can be quoted from this case;
  the only quantified figure is the code comment for HiGHS on the SDDP
  cells of a large hydrothermal case (about $`10^{4}`$ rows): `exact` about 75 % of all HiGHS
  CPU, `estimate` a handful of FTRAN/BTRAN passes.  Other solvers were
  not measured yet.  A proper measurement needs a
  large case (a real-system SDDP cell or `ieee_118b` scaled up), `kappa_mode`
  `off`, `estimate`, `exact`, three runs each, compared on summed
  `solve_time_s`; this is part of the proposal in A.12.
- **Aggregation across threads: lock-free.**
  `SDDPMethod::update_max_kappa` folds the value into the per-(scene,
  phase) cell with `relaxed_max`, a compare-and-swap loop on a
  `std::atomic_ref<double>` with relaxed ordering
  (`include/gtopt/sddp_method.hpp:relaxed_max`), and records the
  iteration with `relaxed_store`.  Cells are separate doubles, so
  threads on different (scene, phase) pairs do not share a variable;
  apertures of the same cell share one, and CAS retries only while a
  larger value is being published.  The per-LP maximum lives in the
  `LinearInterface` (`m_solver_stats_.max_kappa`, one owner per LP).  The
  run-wide maximum is read by a loop over the grid when it is logged
  (`global_max_kappa`), never on the solve path.
- **No mutex on the solve path.**  Two small points to know about:
  1. `backend_kappa` increments one process-wide counter
     `g_total_kappa_queries` with `fetch_add(relaxed)` on every query
     (`source/linear_interface.cpp`).  It is a lock-free atomic, but a
     single cache line written by every solving thread: contention in
     the strict sense (one cache-line transfer per solve, negligible
     against a solve of milliseconds).  It exists for tests and
     diagnostics and could be dropped or made per-thread.
  2. The warning path (kappa above the threshold) calls `spdlog::warn`,
     and `save_lp` / `diagnose` write an LP file and scan the cut rows
     of the cell.  That is the intended cost of a diagnostic, taken once
     per offending LP, not per solve.

No lock and no avoidable solver call was found.  The one expensive call
is the solver's own kappa evaluation, and it is already switchable by
`kappa_mode`.

### 4.5.2 Estimator or exact: which call gtopt makes

| Solver | Cheap path | Expensive path | What gtopt calls |
|--------|-----------|----------------|------------------|
| HiGHS | `Highs::getKappa(exact=false)`: Hager-type estimate of $`\|B^{-1}\|_1`$ from a handful of FTRAN/BTRAN passes on the existing LU | `getKappa(exact=true)`: one FTRAN per basis row | `estimate` by default, `exact` only with `kappa_mode = exact` (`plugins/highs/highs_solver_backend.cpp:get_kappa`) |
| CPLEX | `CPXgetdblquality(..., CPX_KAPPA)`: estimate of the final-basis condition number | `CPX_EXACT_KAPPA`: explicit, expensive | `CPX_KAPPA` unless `kappa_mode = exact` (`plugins/cplex/cplex_solver_backend.cpp:get_kappa`, line `const int what = ...`) |
| Gurobi | `Kappa` | `KappaExact` | same mapping (`kappa_mode.hpp` comment) |

Accuracy: the estimators are lower bounds of the true $`\kappa_1`$
that are usually within a small factor, but the HiGHS estimate has been
seen an order of magnitude away from the exact value (monitor page), so
absolute figures from different solvers or modes must not be compared;
compare the same solver and mode over iterations.  Neither estimator is
available after a barrier solve without crossover (no basis).

gtopt already uses the cheap path everywhere it asks for kappa, so
"switch to the estimator" is not needed for the solver call.  What is
missing for CPLEX MIPs is the per-node statistic: the parameter that
makes CPLEX count the node LPs in each kappa category (`kappastats`,
`CPX_PARAM_MIPKAPPASTATS`, see the CPLEX parameter reference [2]) is not
set anywhere in the plugin (no match in
`plugins/cplex/cplex_solver_backend.cpp`); proposed in A.12.

### 4.6 Loss-model and reactance simplifications

The reactance and loss data are checked and simplified before the LP is
built so that outlier coefficients never reach the matrix.

**Reactance** (`source/planning_lp.cpp:PlanningLP::validate_line_reactance`):

- The Kirchhoff coefficient is $`x_\tau=X/V^2`$.  A line with
  $`|x_\tau|`$ below the effective floor
  $`\max(f_{abs},\,f_{rel}\cdot\mathrm{median}|X/V^2|)`$, with
  $`f_{abs}`$ = `dc_line_reactance_threshold` ($`10^{-6}`$) and $`f_{rel}`$
  = `tiny_reactance_rel_threshold` ($`0.01`$)
  (`PlanningLP::effective_tiny_reactance_threshold`) is treated
  per `model_options.tiny_reactance_mode`: `tie` (default) keeps the
  Kirchhoff row *without* the flow term, a zero-impedance tie that makes
  the two buses share an angle; `dc` drops the row.  A real $`2\times10^{-6}`$
  p.u. 220 kV line is not caught by the absolute floor.
- Ties are lossless unless `model_options.tie_line_losses` is set
  (`PlanningOptionsLP::default_tie_line_losses`).
- Per-unit values below the floor in a schedule are rewritten to 0
  (`clamp_line_pu_schedule_below`).
- `auto_scale_theta` validates the $`x_\tau`$ spread, see 4.1.

**Resistance** (`PlanningLP::validate_line_resistance`): lines with
$`|R/V^2|<`$ `dc_line_resistance_threshold` (default $`10^{-7}`$, one decade
below the reactance floor) get $`R=0`$, i.e. no loss model, because the
loss-link coefficient scales like $`1/(R/V^2)`$ and a busbar-size line
injects the largest matrix entry for a negligible loss.

**Loss segments** (`source/line_losses.cpp:make_config`):

- `loss_segments` 1 (the default before 1.3.0; 4 since) or any non-positive-resistance case demotes
  PWL modes to `linear` with $`\lambda=R\,f_{max}/V^2`$; `loss_segments=0`
  means no losses.
- Segment coefficients below `kLossCoeffTolerance` ($`10^{-6}`$) are dropped
  before scaling and stamps below `kLossLpRowTolerance` ($`5\times10^{-5}`$)
  after scaling (`line_losses.cpp`, `add_segments` / `add_tangents`).
- The uniform-secant layout bounds the largest slope at
  $`\frac{f_{max}}{K}(2K-1)\frac{R}{V^2}`$; the per-line row scale is its
  reciprocal so the largest segment coefficient is about 1.
- `loss_thermal_cost` (default 0.1 \$/MWh,
  `PlanningOptionsLP::default_loss_thermal_cost`) gives the otherwise
  free loss column a cost above the solver dual tolerance, which removes
  degenerate ties.  No line has an $`|f|`$ column by default: the
  `tangent_signed_flow` abs-flow proxy is opt-in (`loss_flow_abs_cost`,
  unset by default; set to a value ≥ 0 it builds the proxy with that cost,
  $`10^{-6}`$ in the LP for 0.001 \$/MWh at `scale_objective = 1000`).
  The former internal value ($`10^{-9}`$ in the LP) stretched the
  objective range of the `line_loss_envelope` case to 9.0 decades
  ([monitor](../numerical-stability.md)).
- A tangent mode with `loss_secant_segments > 1`, no SOS2 and no
  `loss_flow_abs_cost` logs a one-time note: no proxy is built, the LP is
  the single-piece one (`make_config`).

**Zero-size inputs** are clamped so the LP builder drops the dead
column or row: generator `pmax`/`pmin` and line `tmax` below
$`10^{-4}`$ MW are rewritten to 0 (`PlanningLP::validate_power_bounds`,
`validate_line_transmission`, constant `k_power_bound_threshold`).

### 4.7 Cut-coefficient handling in SDDP

- **Physical-space cut with pivot-column normalisation.** The cut
  $`\alpha\ge z+\sum_i rc_i(x_i-\hat x_i)`$ is built in physical units
  (`source/benders_cut.cpp:build_benders_cut_physical`).  When it is
  added, `LinearInterface::add_row` folds the column scales, divides by
  $`\sigma`$ and normalises the row by the $`\alpha`$ coefficient
  (`pivot_col`), so $`\alpha`$ stays at 1 and the state coefficients carry
  the range.  The code comment records the alternative: row-max would
  push $`\alpha`$ to $`10^{-9}`$ and cost a $`\kappa`$ factor of $`10^{9}`$ per
  cut.
- **Tiny coefficients are dropped.** A state coefficient with
  $`|rc_{phys}|<`$ `sddp_options.cut_coeff_eps` is removed from the row and
  from the right-hand side (`build_benders_cut_physical` and sibling
  builders; feasibility cuts also test the trial displacement
  $`|dx|<(|\hat x|+10^{-8})\,\epsilon`$, `benders_cut.cpp`).  The effective
  default is $`10^{-8}`$ (`PlanningOptionsLP::default_sddp_cut_coeff_eps`,
  copied from PLP's `FactEPS`).
- **Elastic penalty.** The elastic slack penalty is 1 per physical unit
  (`default_sddp_elastic_penalty`) so the feasibility LP does not widen
  the matrix range.
- **No upper clipping.** There is no `cut_coeff_max`: large coefficients
  are only reported (`LP_QUALITY`, `diagnose_kappa`), see
  [Known gaps](#b-known-gaps).
- **Reservoir scale and cuts.** The `/1000` in the reservoir energy
  scale exists because $`rc\cdot energy\_scale/\sigma`$ must stay near 1,
  otherwise cut rows reach $`\kappa\sim10^{10}`$ as the pool grows
  (`auto_scale_reservoirs` comment).
- **Interior-point duals.** Cuts built from barrier duals without
  crossover are valid after lowering the intercept by the barrier gap
  (`interior_cut_rel_gap`, [solvers](../solvers.md)).

### 4.8 Big-M choices and bounds

gtopt has big-M only in the transmission-switching and candidate-line
disjunctions, and each is bounded from the network:

`model_options.kvl_big_m_mode` picks the rule for switchable and
candidate lines alike (`KvlBigMMode`); `Line.kvl_big_m` /
`LineCommitment.kvl_big_m` cap it in every mode.

- **Existing-path bound** (`shortest_path`, default;
  `kirchhoff::candidate::path_bounds`): $`P_l`$ = shortest path between
  the line ends over the always-on existing lines (no switchable lines,
  no candidates, in service in every block, finite flow bound), edge
  length $`|x_{\tau,e}|F_e+|\varphi_e|`$, plus $`|\varphi_l|`$.  Valid
  because the always-on lines obey KVL at every operating point; it is
  the new-right-of-way rule of Binato, Pereira and Granville [34] (also
  Bahiense et al. [35]) and the switching bound of Fattahi, Lavaei and
  Atamtürk [25].  $`P_l=+\infty`$ when no always-on path joins the ends
  (the other rules apply then).
- **Optimal transmission switching, node angle** (`LineCommitment`):
  $`M=2\,\theta_{max}+|\varphi|`$ (`source/line_commitment_lp.cpp`,
  "KVL big-M disjunction"), with the auto `theta_max` of 4.1, the same
  row at $`x_\tau\cdot2\theta_{max}/x_\tau`$ as in the derivation note
  [8]; `shortest_path` lowers it to $`\min(M, P_l)`$ once every line is
  in the LP (`LineCommitmentLP::tighten_kvl_big_m`).
- **Candidate-line KVL disjunction** (`source/kirchhoff_candidate.cpp`):
  $`M=\min(m_\theta, P_l)`$ under `shortest_path`, $`m_\theta`$ alone
  otherwise, with $`m_\theta`$ the span allowed by the bus-angle column
  bounds.
- **Cycle-basis KVL** (`source/kirchhoff_cycle_basis.cpp`): per cycle,
  block and switchable line, `per_cycle`
  $`M_l=\sum_{e\in C,e\ne l}|x_{\tau,e}|F_e+|\sum\varepsilon\varphi|`$
  from the cycle's own flow bounds, and `shortest_path`
  $`\min(M_l, P_l)`$.  The legacy `global_theta` rule
  $`2\,\theta_{max}|C|+\sum|\varphi|`$ gave $`M\approx10^{6..7}`$
  against $`O(1)`$ flow coefficients on 118-bus cases.  The cycle-based
  switching formulation is the one of Kocuk et al. [36].  The rows are
  kept in rad with row scale $`1/\sigma_\theta`$, so their duals are
  physical, and `kvl_row_scale` applies to them as to the node-angle
  rows.

Nothing sets $`M`$ to a fixed constant such as $`10^{6}`$.  Large per-line
values are visible as `LP_QUALITY` bound warnings.

### 4.9 Bounds and costs: noise avoidance

| Mechanism | What it does | Source |
|-----------|--------------|--------|
| Solver infinity | `DblMax` (the internal "no bound") is mapped to the active solver's infinity when a bound is stored, so a $`10^{30}`$ sentinel never enters the matrix | `include/gtopt/linear_problem.hpp:set_infinity` and bound clamps (`add_col`, `add_row`); `source/system_lp.cpp` calls `lp.set_infinity(solver_infinity)` |
| Infinity guards in scaling | column and row scaling skip $`\pm`$inf bounds and cap the infinity at `DblMax`, so a sentinel is not turned into a huge finite value | `source/lp_equilibration.cpp:cap_infinity`; `LinearProblem::flatten` (bound division by the column scale) |
| Tiny power bounds | generator `pmax`/`pmin`, line `tmax` below $`10^{-4}`$ MW become 0 | `PlanningLP::validate_power_bounds` |
| Angle bound | `theta_max` from the network, never the $`\pm2\pi`$ default that capped flows, never above $`10^{5}`$ rad | `auto_scale_theta` |
| Tiny reactance / resistance | ties and lossless lines, section 4.6 | `validate_line_reactance`, `validate_line_resistance` |
| Cost epsilons | `loss_thermal_cost` keeps the loss cost above the dual tolerance (the opt-in `loss_flow_abs_cost` prices the \|f\| proxy when set) | `planning_options_lp.hpp` defaults |
| Objective scale | `scale_objective`, section 4.2 | `LinearProblem::flatten` |
| Matrix eps | coefficients with $`|v|\le`$ `lp_matrix_options.eps` are not stored (default 0, i.e. only exact zeros); the sparse-row builder reports non-trivial drops | `SparseRow::to_flat`; `LinearInterface::add_row` (`note_filtered`) |
| Tiny entries | $`0<\|a\|<`$ `validation.coeff_warn_min` ($`10^{-10}`$) after scaling: counted in the minimum and reported in one warning; they stay in the matrix | `LinearProblem::flatten` (`stats_tiny`) |
| Data sanity | impedance X/R and p.u. ceilings, profile ranges, phantom rewards | `source/validate_planning_sanity.cpp:check_model_sanity` |

Not present today (see [Proposed](#a-proposed-indicators)): an automatic
tightening of loose finite bounds (for example a $`10^{9}`$ upper bound on
a flow that is physically at most `tmax`), a floor on tiny nonzero
*costs*, and rescaling of an individual row whose RHS dwarfs the rest.

### 4.10 Voltage angles and line losses in one place

The angle and loss rows are the two network families that most often set
the matrix range of a large case.  This subsection collects what 4.1,
4.3 and 4.6 say about them and adds the interaction with negative
prices.

**Angles.**

- *Scale.*  The Kirchhoff row $`-\theta_a+\theta_b+x_\tau f=-\varphi`$
  (with $`x_\tau=X/V^2`$) is solved in
  $`\theta_{LP}=scale\_theta\cdot\theta`$; the automatic value is
  $`1/(3\,\mathrm{median}(x_\tau))`$, so the angle and flow terms have
  comparable size
  (`source/planning_lp.cpp:PlanningLP::auto_scale_theta`,
  `k_theta_auto_divisor`; user override `model_options.scale_theta`).
- *Bound.*  `theta_max` defaults to $`\sum_l tmax_l\,x_{\tau,l}`$ clamped
  to $`[2\pi,10^{5}]`$ rad (`auto_scale_theta`), so the angle columns
  are boxed by the network instead of a loose constant, and the big-M of
  4.8 inherits that bound.
- *Row scale.*  `lp_matrix_options.kvl_row_scale` (experimental, off)
  multiplies each KVL row by $`\mathrm{clamp}(x_{ref}/x_\tau,1/k,k)`$,
  $`k=`$ `kvl_row_clamp` (100), to keep the KVL duals, which behave like
  $`d\mathrm{LMP}/x_\tau`$, near the other duals
  (`PlanningOptionsLP::kvl_row_factor`; 4.3).
- *Why small reactances hurt.*  A line with $`x_\tau=10^{-6}`$ next to
  lines of $`10^{-2}`$ puts four decades into the Kirchhoff rows by
  itself, and its KVL dual is $`10^{4}`$ times larger than the others.
  No single `scale_theta` can centre both, which is why the spread is
  checked (warning above $`10^{4}`$, error above $`10^{6}`$,
  `auto_scale_theta`).
- *Minimum-reactance policy.*  `PlanningLP::validate_line_reactance`
  treats lines below
  $`\max(f_{abs},f_{rel}\cdot\mathrm{median}|x_\tau|)`$ as zero-impedance
  ties (`tiny_reactance_mode = tie`, default) or drops their row
  (`dc`), and `clamp_line_pu_schedule_below` zeroes per-unit schedules
  below the floor (4.6).  The data-level `Sanity` checks flag extreme
  $`X/R`$ and per-unit outliers (5.3).

**Losses.**

- *Models.*  `model_options.line_losses_mode`: `none`, `linear` (one
  loss factor), `piecewise` / `bidirectional` (secant segments per
  direction), `adaptive` (default: piecewise for fixed lines,
  bidirectional for expandable ones), `piecewise_direct` and
  `tangent_signed_flow` (tangent cuts on a signed flow, with optional
  secant chord segments `loss_secant_segments` and the SOS2 form
  `loss_use_sos2`) (`include/gtopt/line_enums.hpp:LineLossesMode`;
  builders in `source/line_losses.cpp`).
- *Coefficient range.*  A segment slope is at most
  $`\frac{f_{max}}{K}(2K-1)\frac{R}{V^2}`$ (uniform secant layout); the
  loss-link row of each line is scaled by its reciprocal so the largest
  slope is about 1 (`line_losses.cpp:make_config`), with the global
  fallback `scale_loss_link` from the median $`R/V^2`$, clamped to
  $`[1,10^{9}]`$ (`PlanningLP::auto_scale_loss_link`).  Segment and
  stamp tolerances drop negligible terms, and lines below
  `dc_line_resistance_threshold` lose their loss model, because the
  loss-link coefficient grows like $`1/(R/V^2)`$
  (`PlanningLP::validate_line_resistance`; 4.6).
- *Phantom losses.*  In an LP the loss variable is only bounded below by
  the curve.  Whenever burning energy lowers the cost the solver can
  raise it: `tangent_signed_flow` caps it only by its column bound
  $`c\,F^2`$ (no $`|f|`$ proxy by default), a `linear` line can circulate
  $`f_p=f_n`$, and a flow cap above the loss envelope opens an overflow
  tier.  `loss_thermal_cost > 0` (default 0.1 \$/MWh) prices the loss
  column, which blocks the sink while the pair-sum stays above
  $`-2\varepsilon`$; `loss_use_sos2` blocks it exactly as a MIP;
  `Line.loss_overflow_cost` prices the overflow tier.  `make_config` warns
  once when a configuration leaves one of these sinks open.

**Losses and negative LMPs.**  A negative LMP means that consuming one
more MWh at that bus lowers the total cost (for example must-run or
subsidised generation, or a congestion pattern on a meshed network).
Then a loss model that allows losses above the physical curve will use
them: the phantom loss absorbs the surplus and pins the price at about
zero, hiding the negative price.  With phantom losses blocked
(`loss_thermal_cost > 0`) the negative LMPs that remain are real outcomes of
the model, not an artifact of the epsilon; to study them, compare with a
run that has the line losses switched off per line, not with a smaller
epsilon.

**Cycle-basis KVL and distribution equivalents.**  A static review
(no solver run, figures estimated from the case data; not verified
numerically) found:

- *Cycle-basis KVL* (`source/kirchhoff_cycle_basis.cpp`).  For
  fixed lines the rows are scaled like the node-angle form (row scale
  `scale_theta`, then the usual equilibration).  For switchable (OTS)
  lines the big-M is far too loose: `cycle_big_m` starts from the global
  `theta_max`, about $`4.5\times10^{6}`$ to $`1.5\times10^{7}`$ on
  `ieee_118b` against row coefficients of 0.02 to 1 (P0).  A per-line
  `kvl_big_m` and the `kvl_row_scale` row factor are ignored in cycle
  mode.
- *LinDistFlow and feeder models* (`source/line_lindistflow.cpp`,
  `lindistflow_loops.cpp`).  There is no power-base scale, so one
  row spreads by $`3.7\times10^{4}`$ to $`9.1\times10^{4}`$; the loop
  angle bound is loose; and `source_impedance` lines with
  $`x\approx10^{-4}\ \Omega`$ produce the smallest entries of the
  matrix.
- *Mixed transmission and distribution.*  An LP that holds MW
  transmission and kW-scale distribution together needs a power scale
  per subsystem; this part is still under review.

### 4.11 Distribution feeders (LinDistFlow)

`model_options.power_scale_mode = area` gives each LinDistFlow area one
column scale `s_a = 1/median(|kr|+|kx|)` on its power columns (exact
change of variable; duals and outputs unchanged), which brings the median
voltage-drop coefficient to O(1); measured on IEEE 123 it narrows the
range of the non-shunt entries from 1e5.4 to 1e4.2, but the line-charging
shunts in the reactive balance then set the minimum, so it stays opt-in
(default `off`).  See [distribution expansion](distribution-expansion.md#numerics-per-area-power-base).

## 5. Options and diagnostics for users

### 5.1 Options

| Option | Default | Effect |
|--------|---------|--------|
| `model_options.auto_scale` / `--no-scale` | `true` | every automatic scale rule; off = raw physical units (diagnosis only) |
| `model_options.auto_scale_batteries` | `true` | battery energy scale (4.1) |
| `model_options.auto_scale_storage` | `true` | thermal / hydrogen / ammonia storage and allowance-pool energy scale (4.1) |
| `model_options.scale_objective` | 1000 | objective divisor |
| `model_options.scale_theta` | auto | angle enlargement |
| `model_options.theta_max` | auto | angle bound |
| `model_options.scale_loss_link` | auto | loss-link row factor |
| `variable_scales` | none | per class / variable / UID column scale |
| `lp_matrix_options.equilibration_method` | `ruiz` multi-bus Kirchhoff, else `row_max` | `none`, `row_max`, `ruiz` |
| `lp_matrix_options.ruiz_max_iterations`, `ruiz_tolerance` | 5, $`10^{-3}`$ | Ruiz stop |
| `lp_matrix_options.pin_logic_rows` | false | keep logic rows at factor 1 |
| `lp_matrix_options.water_dual_target`, `water_dual_clamp` | off, $`10^{3}`$ | water-row rebalancing |
| `lp_matrix_options.kvl_row_scale`, `kvl_row_clamp`, `kvl_x_ref` | off, 100, median | KVL row rebalancing (experimental) |
| `lp_matrix_options.compute_stats` | on | statistics behind `LP_QUALITY` |
| `lp_matrix_options.lp_coeff_ratio_threshold` | $`10^{7}`$ | ratio that triggers the warning |
| `lp_matrix_options.validation.*` | see 5.3 | incremental validation |
| `solver_options.kappa_mode` / `$GTOPT_KAPPA_MODE` | `estimate` (CIFast) / `off` (release) | `estimate`, `exact`, `off` |
| `simulation.kappa_warning` | `warn` | `none`, `warn`, `save_lp`, `diagnose` |
| `simulation.kappa_threshold` | $`10^{9}`$ | warning threshold |
| `lp_debug`, `log_directory` | false, `logs` | dump every LP before the solve |
| `--lp-file`, `--lp-only`, `--lp-scales [summary\|full]` | off | write one model and its scale sidecar |
| `sddp_options.cut_coeff_eps` | $`10^{-8}`$ | tiny cut coefficient filter |
| `lp_matrix_options.validation.aggregate_warnings` | true | one LP_QUALITY / LP_VALIDATION summary line per kind and run |
| `model_options.loss_thermal_cost`, `loss_flow_abs_cost`, `loss_segments` | 0.1, unset (no \|f\| proxy), 4 | loss model |
| `sanity_options.*` | on | data-quality warnings |

`lp_debug` writes `logs/gtopt_lp_<scene>_<phase>.lp.zst` (monolithic) or
`gtopt_iter_<iter>_<scene>_<phase>.lp.zst` (SDDP) before each solve
([usage](../usage.md)); every model file is zstd-compressed by default
(`.lp.gz` with `lp_compression=gzip`, plain `.lp` with `none`).
`gtopt_check_lp`, `gtopt_check_fingerprint` and `gtopt_check_output
--numerics` read the compressed files directly; `zstd -d` gives the
plain LP for other tools.  The numerical-stability tests and baselines are
described in the [monitor](../numerical-stability.md).

### 5.2 Existing monitoring and what is missing

| Indicator | Present? | Where |
|-----------|----------|------|
| Max $`\kappa`$ per (scene, phase) cell | yes | `SDDPMethod::update_max_kappa` (`m_max_kappa_`) |
| Max $`\kappa`$ of the run | yes | `SDDPMethod::global_max_kappa`; `solution.csv` `max_kappa`; `gtopt_lp_runner.cpp` summary |
| Max $`\kappa`$ of an iteration | yes, approximately | `current_iter_max_kappa` (see [Known gaps](#b-known-gaps)) |
| Warning per LP above a threshold | yes | `update_max_kappa`, `monolithic_method.cpp` |
| LP saved for an offending cell | yes | `kappa_warning = save_lp` / `diagnose` |
| Worst cut rows of an offending cell | yes | `SDDPMethod::diagnose_kappa` |
| Matrix range with extreme names | yes | `LP_QUALITY`, `LinearProblem::flatten` |
| Per row-family ranges | yes | `compute_row_type_stats`; sidecar `row_types` |
| Cost / bound / RHS ranges | yes | "LP ranges" line of the log (`format_lp_ranges`); `--lp-scales` `numerics` block (`source/lp_scales.cpp`) |
| Free and very large bounds | yes | `LP_QUALITY` bound envelope, `scan_bound_envelope` |
| Negative bus duals (share of bus-hours, top buses, magnitude) | yes | `gtopt_check_output` `negative_duals` check, OK/WARN line in the `run_gtopt` final validation |
| Mean, median, percentiles of $`\kappa`$ | no | see A.1 |
| Count of LPs above 1e7 / 1e9 / 1e12 | no (only one warning per event) | see A.2 |
| $`\kappa`$ trend per iteration and phase | partial: one maximum per iteration in the log | see A.3 |
| Top-N largest $`\kappa`$ with identity | no | see A.4 |
| Pass identity (forward / backward / aperture / level) | no | see A.4 |

### 5.3 LP validation warnings

Incremental validation classifies every value written into the LP
(`include/gtopt/lp_validation.hpp:LpValidationStats`, hooks called from
`LinearInterface::add_col`, `add_row`, `set_coeff` and friends).  It is
on by default and configured in `options.lp_matrix_options.validation`:

| Warning | Triggers when | Option (default) | Example |
|---------|---------------|------------------|---------|
| huge coefficient | $`|a|>`$ `coeff_warn_max` | $`10^{10}`$ | `LP_VALIDATION huge coefficient |a|=2.100e+12 at row 51 col 40210` |
| tiny coefficient | $`0<|a|<`$ `coeff_warn_min` | $`10^{-10}`$ | `LP_VALIDATION tiny coefficient |a|=3.310e-12 at ...` |
| filtered coefficient | non-zero $`|v|\ge10^{-15}`$ dropped by the matrix `eps` | `lp_matrix_options.eps` (0) | `LP_VALIDATION coefficient 4.000e-09 filtered to 0 (eps=1.000e-08) at ...` |
| huge bound | finite $`|b|>`$ `bound_warn_max` | $`10^{12}`$ | `LP_VALIDATION huge bound |b|=1.000e+13 at ...` |
| huge RHS | finite $`|r|>`$ `rhs_warn_max` | $`10^{12}`$ | `LP_VALIDATION huge RHS |r|=...` |
| huge objective | $`|c|>`$ `obj_warn_max` | $`10^{10}`$ | `LP_VALIDATION huge objective |c|=...` |
| non-finite entry | NaN anywhere, or $`\pm\infty`$ in a coefficient or cost | `non_finite_fatal` (true) | `LP_VALIDATION NaN coeff at ...` (ERROR) |
| refused solve | any non-finite entry and `non_finite_fatal` | | `LP '...' holds 1 non-finite entry (...). Refusing to solve; set lp_matrix_options.validation.non_finite_fatal=false to log and continue` |

Notes: $`\pm\infty`$ bounds and RHS are legitimate and never warn.  At
most `max_warnings_per_kind` (default 50) lines are printed per kind; the
counts and the first 16 offenders are kept for the one-line summary
(`LpValidationStats::log_summary`).  `enable = false` switches all of it,
including `LP_QUALITY`, off.  The solve entry points call
`throw_if_blocks_solve` and raise `LpNonFiniteError`, so no
retry or elastic path can mistake the fault for infeasibility
(`source/linear_interface_solve.cpp`).

Post-flatten (`LinearProblem::flatten`) the `LP_QUALITY` verdict warns on
the matrix ratio and maximum (section 4.5) and on bounds:

```text
LP_QUALITY: 3 FREE column(s) [both bounds infinite] -- first Bus[4].theta (col 17)
LP_QUALITY: 2 column(s) with |bound| >= 1e+07 -- first Reservoir[7].efin (col 902)
LP_QUALITY: 1 row(s) with |bound| >= 1e+07 -- first ...
LP_QUALITY tiny matrix entries |a| < 1e-10 at build: 4 in 1 cell(s) [build]
  -- first: Line[1].flowp in Bus[1].balance = 1.1e-20, ...; smallest
  1.1e-20, smallest of the others 6.3e-06
```

A free column that is in no row and has no cost is not reported; with a
cost it is, because the LP is then unbounded.  A tiny entry is usually a
rounding difference that should be 0: find the element and fix its data.

The bound threshold is the constant $`10^{7}`$ (`kLargeBound`), not an
option.  Data-level checks run earlier, on the case rather than on the
LP, and never reject it (`check_model_sanity`):

| Check | Triggers when | Option (default) |
|-------|---------------|------------------|
| line X/R | $`|X|/R>`$ `line_xr_max` (same-kV branches) | 100 |
| transformer X/R | $`|X|/R>`$ `transformer_xr_max` (`type` transformer or bus kV differ) | 300 |
| line x p.u. | $`100|X|/V^2>`$ `line_x_pu_max` | 5.0 |
| line x outlier | $`|X|/V^2`$ more than `line_x_outlier_factor` times the kV-class median | 50 (class of $`\ge5`$ lines) |
| profile range | factors outside $`[0,1]`$ | `profile_tolerance` $`10^{-6}`$ |
| phantom reward | reward above `reward_fail_cost_ratio` times the fail cost | 1.0 |

Example: `Validation: Sanity: 2 line(s) with X/R > 100 -- top: Line 'L12'
X/R=450`.  See [Planning options](../planning-options.md).

### 5.4 Worked examples

**Example 1: reading $`\kappa`$ on a small case.**  On the `ieee_14b` case,
HiGHS, exact kappa, the cell basis has

```bash
ulimit -c unlimited
GTOPT_SOLVER=highs GTOPT_KAPPA_MODE=exact \
  gtopt cases/ieee_14b/ieee_14b.json --output-directory out
cut -d, -f1-7 out/solution.csv
#   scene,phase,status,status_name,obj_value,kappa,max_kappa
#   0,0,0,optimal,201124.3968,95.48,95.48
```

$`\kappa=95`$: the basis is far inside the stable band, about 14 digits
remain.  Repeating with `--no-scale` gives $`\kappa=323`$ on the same
objective: even a 14-bus case moves, which shows what the scaling layers
change.  (Figures from a build of mid-November 2026; absolute values
change with the formulation, the comparison is the point.)

**Example 2: a high-$`\kappa`$ SDDP case.**  Suppose the log shows

```text
SDDP Iter [i7]: ... UB=... LB=... gap=... kappa=3.1e+10
SDDP Kappa [i7 s2 p48]: high kappa 3.1e+10 (threshold 1.00e+09)
```

1. *Is it the formulation or the cuts?*  Compare `kappa=` across
   iterations.  Constant from `i0`: formulation.  Growing with the
   iteration: the cut pool.  (`gtopt_check_output --numerics` reports the
   growth in decades as `kappa_growth`, see the monitor.)
2. *Find the cell.*  The warning names iteration, scene and phase.  Set
   `simulation.kappa_warning` to `save_lp` and re-run to get
   `logs/kappa_<scene>_<phase>_<iter>.lp`; with `diagnose` the log also
   lists the five worst cut rows,
   `ratio=... [min, max] rhs=... nnz=... min_col=... max_col=...`.
3. *Read the matrix.*  Run the offending cell once with
   `--lp-file model --lp-only --lp-scales full --set
   lp_matrix_options.compute_stats=true` and open
   `model.scales.json`: the `numerics.matrix_min_col` /
   `matrix_max_col` names and the `row_types` list point to the family
   (for example `reservoir_bal` rows at $`10^{9}`$ or `kirchhoff` rows at
   $`10^{-8}`$).
4. *Act on the family.*  Kirchhoff rows: check the line data against the
   `Sanity` and `x_tau` spread warnings, then `scale_theta`.  Reservoir
   rows: `variable_scales` for the reservoir or `water_dual_target`.
   Cut rows: raise `cut_coeff_eps`.
   Loss rows: `loss_segments`, `dc_line_resistance_threshold`.
5. *Confirm.*  Re-run and compare the `kappa` column of
   `solution.csv` and the `LP_QUALITY` lines.  Keep `kappa_mode=exact`
   for the comparison: the HiGHS estimate can be an order of magnitude
   off.

**Example 3: a ratio warning at build time.**

```text
[s14 p46] LP_QUALITY: ratio=3.02e+07 EXCEEDS threshold 1.00e+07
```

This fires before any solve.  Use `--no-scale` to see whether the
scaling layers help or hurt on this case, and the sidecar `numerics`
block to see which of matrix, cost, bounds or RHS carries the range.

### 5.5 Monitoring levels today and proposed

**Today** there is no level switch.  Kappa is read after every solve of
every pass (forward, backward, apertures, cascade levels, monolithic)
unless `kappa_mode = off` for all of them; the default mode is `estimate`
in Debug / CIFast builds and `off` in release builds (4.5).  Behaviour
today therefore corresponds to **level 2 (kappa on every LP) in Debug and
CIFast builds and level 0 in release builds**, plus the structural
checks below.

**Structural indicators need no kappa and stay always on.**  They are
O(nnz) once at LP build, not per solve:

| Indicator | Computed | Cost |
|-----------|----------|------|
| matrix min / max / ratio, row-type ranges, `LP_QUALITY` warnings | in `LinearProblem::flatten` while the CSC matrix is filled, when `compute_stats` is on; production runs turn it on (`print_stats` default true, `source/gtopt_lp_runner.cpp:build_solve_and_output`), the write-out rebuild turns it off (`source/system_lp.cpp`) | one comparison per non-zero in a loop that already runs; once per LP build |
| bound envelope (free and $`\ge10^{7}`$ bounds) | `scan_bound_envelope` in `flatten`, gated by `validation.enable` | one pass over the bound vectors, once per build |
| `LP_VALIDATION` counts (huge / tiny coefficient, bound, RHS, cost, NaN) | `LpValidationStats::note_*` at every write into the LP | one comparison per value written, a hit only formats a message; none per solve |
| cut-row effects | `LinearInterface::add_row` per cut | O(nnz of the cut) once per cut |

**Proposed levels** (one option, e.g. `numeric_monitor`, an integer 0 to
3 or the names below; CLI `--numeric-monitor LEVEL`; JSON
`options.numeric_monitor`; `--set numeric_monitor=1`).  It sets the
`kappa_mode` of each pass and the aggregation.  Estimator only below
level 3; exact kappa only at level 3.

| Level | Name | Kappa read | Reports | Cost |
|-------|------|-----------|---------|------|
| 0 | `off` | never (`kappa_mode = off` everywhere) | structural indicators only | none beyond build-time stats |
| 1 | `final` | estimator, only in the SDDP **simulation** (final forward) pass and the final monolithic solve | max, mean, log-histogram (percentiles, counts above $`10^{7}`$, $`10^{9}`$, $`10^{12}`$), top-N with identification (A.1 to A.4) | one estimator query per LP of the simulation pass only: a small fraction of the SDDP solves, O(1) per LP, per-thread accumulators, no locks |
| 2 | `all` | estimator, every LP (forward, backward, apertures, cascade levels) | level 1 aggregates per pass, per iteration and per phase (A.3) | one estimator query on every solve; the backward and aperture passes dominate the solve count |
| 3 | `debug` | estimator on every LP plus exact kappa on the top-N; also enabled by `lp_debug` | per-LP records, ranges after scaling, row / column magnitude extremes, dumps of the worst LPs (A.12) | extra queries and file output, opt-in |

**Recommended default: level 1 in every build type.**  Level 0 gives up
the early warning that a case is ill conditioned; level 2 is the present
Debug behaviour and costs one query on every backward and aperture
solve, which the HiGHS code comment measured as large for `exact` and
unmeasured for `estimate` on large cells.  Level 1 costs a negligible
fraction of a run, keeps the max, histogram and top-N for the final
trajectory, and the structural indicators (always on) already catch
formulation problems in every LP.  If the owner prefers 0, level 1
remains one flag away.  The release-build default of `off` would become
`final`; this is a behaviour change in log content only.

*What already exists in `lp_debug`* (relevant for level 3):

- `lp_debug = true` (JSON `options.lp_debug`, `--lp-debug`,
  `include/gtopt/planning_options.hpp`) writes the LP of every cell:
  monolithic one file per (scene, phase) before the solve
  (`source/monolithic_method.cpp`, `LpDebugWriter`), SDDP one per
  (iteration, scene, phase) (`source/sddp_forward_pass.cpp`, `write_lp`),
  with filters `lp_debug_scene_min/max`, `lp_debug_phase_min/max` and a
  pass selector `sddp_options.lp_debug_passes` (`forward`, `backward`,
  `aperture`, `all`; default `forward,aperture`;
  `source/lp_debug_writer.cpp:lp_debug_passes_includes`).  Compression is
  `lp_compression`.  It turns on column and row names.
- `--lp-dump-backward DIR` dumps the backward-pass LPs ([usage](../usage.md)).
- `simulation.kappa_warning = save_lp | diagnose` dumps only the LP that
  exceeded the threshold and ranks its cut rows (4.5).
- `--lp-file` with `--lp-scales` writes one model plus its sidecar with
  the matrix, cost, bound and RHS ranges, the names of the extreme
  entries and per-row-family ranges ([LP scales](../lp-scales.md),
  `source/lp_scales.cpp`).
- `kappa_mode = exact` gives the exact figure.

*What is new at level 3* (see A.12): per-LP records with pass, aperture
and cascade level; exact percentiles; range statistics for every LP
solved (today only for dumped LPs); per-row and per-column magnitude
extremes; automatic dump of the top-N worst LPs; exact kappa on those
candidates only.

## 6. Numerical problems specific to power-system models

The general advice of sections 1 to 3 applies to any LP.  The literature
on power-system optimisation adds a short list of model features that
are known to cause trouble.  Each item below states the problem, the
references and what gtopt does about it.

### 6.1 Wide cost ranges

The value of lost load (`demand_fail_cost`, default 1000 \$/MWh), fuel
costs of tens of \$/MWh, small regularisation costs (`loss_thermal_cost`,
0.1 \$/MWh) and the reserve or spill penalties sit in one cost vector.
Klotz and Newman [12] and Klotz [13] explain how round-off is
magnified when data of very different magnitude meet in one LP, and
give formulation guidelines against it; the Gurobi guide [3] turns this
into ranges (an optimal objective below $`10^{6}`$, ideally above 1).
When the large costs set the scale, the reduced costs of the cheap
columns approach the optimality tolerance.  In gtopt the objective is divided by
`scale_objective` (4.2), the cost range is reported in the
`numerics` block of the sidecar (section 3), and a floor on tiny costs
is proposed in A.9.  Section 7 shows why a cost below the dual
tolerance is noise.

### 6.2 Big-M in unit commitment and transmission switching

Unit commitment (UC) written with loose big-M bounds has a weak LP
relaxation and large coefficients.  Ostrowski, Anjos and Vannelli [22]
and Morales-España, Latorre and Ramos [23] give tighter formulations,
and Knueven, Ostrowski and Watson [24] compare the UC formulations in
use and publish reference implementations.  In optimal transmission
switching the big-M of the disjunctive Kirchhoff row is the angle
difference a switched-off line may see [8]; Fattahi, Lavaei and Atamtürk
[25] show that the tightest bound is NP-hard to compute and give a
shortest-path preprocessing that still finds valid, much smaller values,
the rule Binato, Pereira and Granville [34] use for new rights-of-way in
expansion planning; Pineda et al. [37] tighten it further with one LP
per line.
gtopt derives every big-M from the network (4.8) and never uses a fixed
constant.

### 6.3 Small reactances and angle formulations

The DC model is linear in the angles, but its accuracy and conditioning
depend on the network data [26].  A line of very small reactance
$`x_\tau`$ puts a coefficient of order $`x_\tau`$ next to the angle
coefficient 1 in the Kirchhoff row, and its dual (section 4.3) scales
like $`1/x_\tau`$.  A mix of per-unit and physical reactances widens the
spread further.  gtopt scales the angle (`scale_theta`, 4.1), treats
lines below the reactance floor as zero-impedance ties (4.6), warns on
the $`x_\tau`$ spread (4.1) and offers the experimental `kvl_row_scale`
(4.3).

### 6.4 Loss approximations

A quadratic loss $`R f^2/V^2`$ is replaced in an LP by secant segments
or tangent cuts; Zhao, Tanneau and Van Hentenryck [27] describe the
outer (tangent) approximation for DC-OPF.  Each segment adds a row whose
slope is proportional to $`R f_{max}/V^2`$, so lines of very different
resistance widen the matrix range, and the LP relaxation does not force
the loss variable down to the curve: when an extra MWh of loss is
cheaper than spilling it, the solver can burn energy in fictitious
losses.  gtopt rescales each loss row (4.1), drops lines below the
resistance floor (4.6), and prices the loss columns with `loss_thermal_cost`
(default 0.1 \$/MWh), which also blocks these phantom losses (4.6).

### 6.5 Long horizons and discounting

Costs are multiplied by
$`cost\_factor = probability \times discount \times duration`$ (1.3), so
the same fuel cost differs by the discount factor of the last stage and
by a factor of up to 8760 between a one-hour block and a one-year stage.
This is the cost-range problem of 6.1 again, created by the time
structure. gtopt keeps the factor in the LP cost and divides it out of
every reported dual (4.4).

### 6.6 Benders and SDDP cut accumulation

SDDP approximates the future cost by cutting planes [11]. The
documentation of SDDP.jl [19] [20] warns that this outer approximation
is hard for LP solvers: each cut is a dense row whose coefficients are
duals of the next stage, and the cut pool grows with the iterations.
Cuts from nearby trial points are nearly parallel, which makes the basis
close to singular, and cut intercepts grow with the accumulated cost. de
Matos, Philpott and Finardi [21] report that cut selection (keeping only
cuts that are active somewhere) cut the run time of a large hydrothermal
model by about an order of magnitude with little change in the policy.
gtopt normalises each cut on the $`\alpha`$ column and drops tiny
coefficients (4.7), can limit and prune the pool
(`sddp_options.max_cuts_per_phase`, `cut_prune_interval`,
`prune_dual_threshold`, `include/gtopt/sddp_options.hpp`), and ranks the
worst cut rows of a high-$`\kappa`$ cell (`kappa_warning = diagnose`,
4.5). It does not detect near-parallel cuts (section 9).

### 6.7 Hydro storage and water values

Reservoir volumes in m$`^3`$ next to flows in m$`^3`$/s and prices in
\$/MWh produce ranges of ten or more decades; the SDDP.jl documentation
[20] shows how changing the volume unit to millions of m$`^3`$ removes
most of that spread.  The water value is the dual of the reservoir
balance and is what SDDP carries from stage to stage, so its accuracy
limits the accuracy of every cut.  gtopt expresses volumes in hm$`^3`$
with an automatic energy scale (`auto_scale_reservoirs`, 4.1) and can
rebalance the water rows (`water_dual_target`, 4.3).

### 6.8 User constraints

User rows (`UserConstraint`, PAMPL files, constraint directives), the
volume-dependent bounds of `RightBoundRule`
(`include/gtopt/right_bound_rule.hpp`) and rows written in C++ element
code (`add_to_lp`) enter the same LP as the built-in model, and the
solver cannot tell them apart.  They are the easiest way to bring back
every problem this page describes:

- **Numerical problems.**  Coefficients of very different magnitude,
  physical units mixed in one row (MW, MWh, hm$`^3`$, m$`^3`$/s), a
  huge right-hand side, or a term written in LP units next to an
  auto-scaled column.
- **Singularity and degeneracy.**  A row that repeats or is a linear
  combination of a built-in balance (bus, reservoir, storage), a
  redundant equality, or a near-parallel pair of rows makes the basis
  singular or nearly so (2.3) and adds primal degeneracy: more rows
  are active than needed, so the duals are not unique (section 8).
- **Infeasibility.**  Conflicting equalities, or a bound that
  contradicts a physical limit already in the model (for example a
  minimum on a flow above its `fmax`, or a `RightBoundRule` segment
  below a release the network forces).

**A real incident: valid literature rows, singular basis.** In November
2026 gtopt added the unit-commitment transition-status rows $`v\le u`$
and $`w\le1-u`$, one pair per commitment block, which are valid and
tighten the LP relaxation when startup $`v`$ and shutdown $`w`$ are
continuous (commits `488b1bd17`, `6ebda2f91`; the option
`transition_status_rows`, on by default at that time, no longer exists).
On a large real daily unit-commitment case they added about 220 000 rows
while the matrix, bound and RHS ranges stayed exactly the same. CPLEX's
crossover then reported numerical trouble ("Markowitz threshold set to
0.1"), ended on a numerically singular basis and returned
$`\kappa=10^{75}`$, its sentinel for a condition it cannot bound; the
same case had $`\kappa\approx1.8\times10^{7}`$ before the change (commit
`5495e7062`). The rows were redundant with the formulation already in
the model: their sum is exactly the existing start/stop exclusion row,
most of them were emitted for periods whose status was fixed, and with
binary $`v`$ / $`w`$ they add nothing to the MIP. **The fix was to
remove them**: the next day the rows and the option were deleted and the
startup and shutdown columns became binary (commit `a6277ef70`). Old
input files still load: `transition_status_rows` is parsed, a warning is
logged and the value is ignored (`source/validate_planning.cpp`;
[Planning options](../planning-options.md),
[Unit commitment](../unit-commitment.md)). gtopt also stopped treating
such sentinels as condition numbers: `finite_kappa()` /
`is_infinite_kappa()` (`include/gtopt/solver_backend.hpp`) drop values
$`\ge10^{75}`$, infinities, NaN and negatives, `solution.csv` writes
$`-1`$ ("unavailable") and CPLEX warns once; very large finite estimates
such as $`10^{16}`$ are kept and flagged. The lesson: a row that is
valid and tight in the literature can still be linearly dependent on
rows the model already has, and that makes the basis nearly singular
even when every coefficient range looks healthy. The range indicators of
section 3 cannot see it; only $`\kappa`$ and the solver log do.

What gtopt does:

- **Scaling.**  User constraints are written in physical units.  At
  flatten every row coefficient, user rows included, is multiplied by
  the column scale ($`a_{LP}=a_{phys}\,s_j`$;
  `source/linear_problem.cpp:LinearProblem::flatten`, pre-pass over
  `col_scales`), and the rows then go through the same row-max or Ruiz
  equilibration (4.3).  The scaled variables are listed in
  [User constraints, Variable Scaling](../user-constraints.md#variable-scaling).
  The dual of a user row is reported in physical units according to its
  `constraint_type` (`power`, `energy`, `raw`;
  `include/gtopt/user_constraint.hpp`).  Equilibration cannot repair a
  row whose own coefficients span many decades.
- **Validation.**  The `LP_VALIDATION` and `LP_QUALITY` warnings (4.5,
  5.3) apply to user rows and name the extreme row and column; the
  data-level `Sanity` checks look at element data only, not at user
  rows.  `gtopt_check_pampl` checks PAMPL syntax and resolution
  ([scripts guide](../scripts-guide.md#gtopt_check_pampl)).
- **Diagnosis.**  `lp_debug` or `--lp-file` writes the LP with names
  (5.5), and `gtopt_check_lp` analyses an infeasible LP file.  On CPLEX
  the MIP-start pipeline calls the conflict refiner
  (`LinearInterface::diagnose_infeasibility`, used in
  `source/mip_start.cpp`).
- **Soft constraints.**  A positive `penalty` turns a row into a soft
  one: gtopt adds slack columns, prices them with the penalty weighted
  like any other cost, registers them as visible variables and writes
  them to the output (`include/gtopt/user_constraint.hpp`, "Soft
  constraints with visible slacks"; directives carry their own
  `penalty`).  A soft row cannot make the LP infeasible, and the slack
  shows where and how much the requirement was violated.

Checklist for writing user constraints:

1. Write every term in physical units and let gtopt scale the columns;
   never pre-scale a coefficient by hand.
2. Prefer an inequality to an equality, and never restate a balance the
   model already has.
3. Make the row soft (`penalty`) with a cost above the energy costs and
   at most of the order of `demand_fail_cost`, so it is not violated for
   free and does not widen the objective range (6.1).
4. Keep the coefficients of one row within a few decades of each other
   and the right-hand side near the size of the terms.
5. Test on a small case first, then read the `LP_QUALITY` lines and
   $`\kappa`$ (`kappa_mode = exact`, 5.4) before running the full study.

## 7. Solver tolerances and gap

### 7.1 What the tolerances are

A simplex or barrier code accepts a point when a few residuals are
below fixed thresholds.  The thresholds are **absolute numbers applied
to the scaled LP the solver works on**, not to the physical model.
Defaults, from the parameter references [3][6][15]:

| Tolerance | Meaning | CPLEX | Gurobi | HiGHS |
|-----------|---------|-------|--------|-------|
| Primal feasibility | how far a basic variable may violate its bound or a row its RHS | `EpRHS` $`10^{-6}`$ | `FeasibilityTol` $`10^{-6}`$ | `primal_feasibility_tolerance` $`10^{-7}`$ |
| Dual feasibility (optimality) | how negative a reduced cost may be at the optimum | `EpOpt` $`10^{-6}`$ | `OptimalityTol` $`10^{-6}`$ | `dual_feasibility_tolerance` $`10^{-7}`$ |
| Integrality | how far an integer variable may be from an integer | `EpInt` $`10^{-5}`$ | `IntFeasTol` $`10^{-5}`$ | `mip_feasibility_tolerance` $`10^{-6}`$ |
| MIP relative gap | $`\lvert ub-lb\rvert/\lvert ub\rvert`$ at which the MIP stops | `EpGap` $`10^{-4}`$ | `MIPGap` $`10^{-4}`$ | `mip_rel_gap` $`10^{-4}`$ |
| MIP absolute gap | $`\lvert ub-lb\rvert`$ at which the MIP stops | `EpAGap` $`10^{-6}`$ | `MIPGapAbs` $`10^{-10}`$ | `mip_abs_gap` $`10^{-6}`$ |
| Barrier convergence | relative complementarity at which the interior point stops | `BarEpComp` $`10^{-8}`$ | `BarConvTol` $`10^{-8}`$ | `ipm_optimality_tolerance` $`10^{-8}`$ |
| Markowitz (pivot) | relative size a pivot must have in the LU | `EpMrk` 0.01 | `MarkowitzTol` 0.0078125 | not an option |

gtopt passes `solver_options.feasible_eps`, `optimal_eps`,
`barrier_eps`, `mip_gap` and `mip_gap_abs` to the backend when they are
set and keeps the solver default otherwise
(`include/gtopt/solver_options.hpp`).  The CPLEX guide calls
lowering the default $`10^{-6}`$ tolerances to $`10^{-8}`$ or below
ill-advised for models with large solution values [16], and the Gurobi
guide treats tighter tolerances as a diagnostic, not a fix [3].

### 7.2 Why an absolute tolerance needs values near 1

A residual of $`10^{-6}`$ is negligible for a variable of $`10^{3}`$ and
is the whole signal for a variable of $`10^{-6}`$.  The same holds for
duals: a reduced-cost tolerance of $`10^{-7}`$ separates prices of
\$1/MWh and \$1.0000001/MWh in LP units, but nothing below it.  Both
primal and dual values must therefore sit within a few decades of 1 in
the units the solver sees, which is what the scaling layers of
section 4 are for.

**Example: a battery and a reservoir chain in one LP.**  Take a 500 kWh
battery ($`0.5`$ MWh) and a reservoir chain storing 10 TWh
($`10^{7}`$ MWh), both written in MWh with no scaling.  The state
magnitudes differ by $`2\times10^{7}`$.

- *Primal side.*  With $`\kappa=10^{9}`$ the relative accuracy of the
  basic solution is about $`\kappa u\approx10^{-7}`$ (section 2.2).  On
  the reservoir state that is $`10^{7}\times10^{-7}=1`$ MWh, twice the
  whole battery.  A balance residual that the solver regards as
  converged on the reservoir row is larger than anything the battery
  can do, so the battery's dispatch is decided by round-off.
- *Dual side.*  The battery's own economics are small numbers.  Its
  default standing loss of 0.24 p.u. per year (8.5) costs
  $`0.24/8760\approx2.7\times10^{-5}`$ of the stored energy per hour; at
  50 \$/MWh that is $`1.4\times10^{-3}`$ \$/MWh per hour, and
  $`1.4\times10^{-6}`$ in the LP at `scale_objective = 1000`.  That is
  above the HiGHS dual tolerance ($`10^{-7}`$) but only 1.4 times the
  CPLEX and Gurobi default ($`10^{-6}`$): a reduced cost that small can
  be accepted with the wrong sign.  The water value of the reservoir,
  in contrast, is of the order of the thermal cost the water displaces.

### 7.3 How gtopt keeps values in range, and what is not automatic

- **Per-element energy scale.**  Reservoir volumes get
  `energy_scale = 10^ceil(log10(emax/1000))` automatically
  (`auto_scale_reservoirs`, 4.1), so a large reservoir works with LP
  values near $`10^{3}`$ and its water value is multiplied by the same
  scale in LP units (4.4).  **Batteries have no automatic rule**: their
  `energy_scale` comes only from `variable_scales` (4.1, Known gaps 6).
- **`scale_objective`** divides every cost (4.2), 1000 by default for
  every method.  It moves all duals
  by the same factor, so it does not change the spread between them.
- **Equilibration** (`ruiz` or `row_max`, 4.3) brings row and column
  norms near 1 and is applied after the element scales.
- **Physical duals** are recovered from the scaled ones by the
  accessors of 4.4 ($`y_{phys}=y_{LP}\sigma/r_i`$,
  $`d_{phys}=d_{LP}\sigma/s_j`$), so outputs and cuts do not depend on the
  scaling; only the solver's accuracy does.

What to do when a case mixes very small and very large storage:

1. Give the small storage a column scale below 1 with `variable_scales`
   (class `Battery`, variable `energy`), so a 0.5 MWh battery is not
   solved at $`10^{-7}`$ of the reservoir; or
2. aggregate many small batteries at one bus into one equivalent unit,
   which also removes the ties between identical units (section 8).
3. Check the result with `kappa_mode = exact` and the `LP_QUALITY`
   lines (5.4), not by tightening tolerances.

### 7.4 Gaps: MIP and SDDP

- **MIP relative gap** $`\lvert ub-lb\rvert/\lvert ub\rvert`$ is
  independent of `scale_objective`, but becomes meaningless when the
  objective carries a large constant (for example a future-cost term)
  or is near zero.  The **absolute gap** `solver_options.mip_gap_abs`
  is given in **physical objective units** (\$): `LinearInterface`
  divides it by `scale_objective` before the backend gets it, so with
  `scale_objective = 1000` a value of 1 reaches CPLEX `EPAGAP`, HiGHS
  `mip_abs_gap`, Gurobi `MIPGapAbs`, MindOpt `MIP/GapAbs`, SCIP
  `limits/absgap`, CBC `allowableGap` and cuOpt as $`10^{-3}`$ and means
  1 \$ physical (Known gaps 10).
- **SDDP gap.**  The SDDP lower bound comes from the first-stage LP with
  cuts, the upper bound from the simulated costs; both carry the LP
  tolerance error of every solve that built them.  A relative gap
  smaller than the relative accuracy of those solves is noise.  As a
  rule of thumb, keep `convergence_tol` (default 0.01) several orders of
  magnitude above the LP tolerances, and expect a stalled gap rather
  than convergence when $`\kappa`$ is in the unstable band.  The
  stationarity test (`stationary_tol` 0.005 over `stationary_window` 4
  iterations) and the other criteria are listed in
  [Planning options](../planning-options.md) (SddpOptions).
- **Residuals in physical units.**  How far a solution violates its rows
  after unscaling is an indicator of its own (section 9); gtopt reads it
  today only when CPLEX returns "optimal with unscaled infeasibilities"
  (`CPX_STAT_OPTIMAL_INFEAS`, logged with the maximum unscaled primal
  and dual infeasibility in `plugins/cplex/cplex_solver_backend.cpp`).

## 8. Degeneracy

### 8.1 Primal and dual degeneracy

A basic solution of an LP with $`m`$ rows has $`m`$ basic variables.
It is **primal degenerate** when some basic variables sit at a bound:
the same point is then described by several bases.  The simplex can
pivot between them without moving (a degenerate pivot), stall for many
iterations and, without safeguards, cycle [28].  At the optimum, primal
degeneracy means the **dual** solution is not unique: each of the bases
describing the optimal point has its own duals.

It is **dual degenerate** when some non-basic variables have a reduced
cost of zero: they can enter the basis without changing the objective,
so the optimal **primal** solution is not unique.  The optimum is a face
(an edge, a facet) of the feasible set, and the simplex returns one
vertex of it.

Production simplex codes fight degeneracy with bound shifting and cost
perturbation and with the two-pass ratio test of Harris [31], which
lets the solver choose large pivots inside the feasibility tolerance;
Bixby [29] and Koberstein [30] describe how these techniques are
implemented in a modern dual simplex and why they matter for real
models.  They make the solve fast and stable; they do not make the
answer unique.

### 8.2 Worked example: two generators

**Tie in cost (dual degeneracy).**  One bus, demand $`D=100`$ MW, two
generators with the same cost $`c=50`$ \$/MWh and 80 MW each:

```math
\min\;50\,g_1+50\,g_2
\quad\text{s.t.}\quad g_1+g_2=100,\qquad 0\le g_1,g_2\le80 .
```

Every point with $`g_1\in[20,80]`$ and $`g_2=100-g_1`$ is feasible and
costs 5000 \$: the level line of the objective coincides with the
feasible segment, so the optimal face is the whole edge between the
vertices $`A=(20,80)`$ and $`B=(80,20)`$.

```text
 g2
 80 +----A--------------+    box 0 <= g1, g2 <= 80
    |       \           |
    |         \         |    A-B: the feasible set g1 + g2 = 100
    |           \       |    and the level line
    |              \    |    50 g1 + 50 g2 = 5000 coincide:
    |                 \ |    every point of A-B is optimal
 20 |                   B
    |                   |
  0 +----+--------------+-- g1
    0   20              80
```

The simplex returns $`A`$ or $`B`$; which one depends on the column
order, presolve, the solver and its version, the thread count and the
warm start.  The price is unique: whichever generator is basic, the
dual of the balance row is $`\lambda=c=50`$ \$/MWh.

**Demand at a capacity limit (primal degeneracy).**  Now let
$`D=80`$ MW, $`c_1=50`$ and $`c_2=70`$ \$/MWh.  The unique optimum is
$`g_1=80`$, $`g_2=0`$, cost 4000 \$.  The balance row needs one basic
variable, and both generators are at a bound, so either can be basic at
its bound value: $`g_1`$ basic at 80 gives $`\lambda=c_1=50`$, $`g_2`$
basic at 0 gives $`\lambda=c_2=70`$.  Complementary slackness only asks
$`\lambda\ge c_1`$ (so that $`g_1`$ at its upper bound is optimal) and
$`\lambda\le c_2`$ (so that $`g_2`$ at zero is optimal): every
$`\lambda\in[50,70]`$ is a correct dual.  The demand sits exactly at the
point where the marginal unit changes, the "critical load level" at
which the LMP jumps as a step function of load [32][33].  A simplex code
returns one end of the interval; a barrier solve without crossover can
return a point inside it.

**Run with gtopt.**  The three JSON files of this example (one bus, a single
one-hour block, `use_single_bus`, `demand_fail_cost` 1000) were run on a
build of `master` with HiGHS 1.16, CLP 1.17.10 and CPLEX 22.1.1.  In the
first case the generators are listed in the order `g1`, `g2`; the
second run lists the same two generators in the order `g2`, `g1`:

| Case | Solver | $`g_1`$ | $`g_2`$ | Objective | $`\lambda`$ |
|------|--------|---------|---------|-----------|-------------|
| tie, order `g1, g2` | HiGHS | 20 | 80 | 5000 | 50 |
| tie, order `g1, g2` | CLP | 80 | 20 | 5000 | 50 |
| tie, order `g1, g2` | CPLEX | 80 | 20 | 5000 | 50 |
| tie, order `g2, g1` | HiGHS | 80 | 20 | 5000 | 50 |
| tie, order `g2, g1` | CLP | 20 | 80 | 5000 | 50 |
| tie, order `g2, g1` | CPLEX | 20 | 80 | 5000 | 50 |
| $`D=80`$, $`c=(50,70)`$ | all three | 80 | 0 | 4000 | 50 |

Each solver returns a vertex of the optimal edge, HiGHS and the CLP /
CPLEX pair pick opposite vertices, and reversing the generator order
flips the dispatch of every solver; objective and price never move.  In the
primal-degenerate case all three report the lower end of the interval,
$`\lambda=50`$; 70 would be just as correct.

### 8.3 Why power-system LPs are highly degenerate

- **Equal marginal costs.**  Identical units (a fleet of the same
  model, units built from one candidate), units whose costs become equal
  after rounding or scaling, and units with the same fuel price give
  the tie of 8.2 in every block.
- **Zero-cost energy.**  Run-of-river hydro, wind and solar all cost
  zero; with curtailment or spill available, any split of the curtailed
  energy among them is optimal.  Reservoir hydro without a water value
  (a monolithic run without future-cost cuts) is indifferent between
  blocks and between reservoirs.
- **Storage.**  A lossless battery is indifferent between charging in
  any of several equal-price blocks, and two identical batteries are
  interchangeable.
- **Network.**  Without Kirchhoff (transport model) or with parallel
  lossless paths, the flow split is not determined; with Kirchhoff the
  flows are determined but a line at its limit together with a unit at
  its limit gives primal degeneracy and an interval of LMPs.
- **Many bounds.**  Units at `pmin`/`pmax`, reservoirs at `emin`/`emax`
  and lines at `tmax` in many blocks are basic variables at bounds by
  construction.

### 8.4 Consequences

- **Dispatch is not reproducible across solvers and settings.**  Two
  runs that differ in solver, version, threads, presolve or warm start
  may return different vertices of the same optimal face: the same
  objective, different unit splits, flows, storage trajectories or
  spills.  [Solvers](../solvers.md#why-results-differ-between-solvers-degeneracy)
  lists the cases and what is a real warning sign.
- **Prices are not unique when the primal is degenerate.**  LMPs, water
  values and line duals can be any value in an interval (8.2); the
  solver reports one end.  In SDDP the cut coefficients are such duals,
  so a degenerate stage can give different but equally valid cuts.
- **Model comparisons** (gtopt against PLP, PLEXOS or another solver)
  must compare the objective, and prices only where they are known to be
  unique, or aggregates that ties do not move (total cost, energy by
  technology, total spill).  A difference in a tied unit split is not a
  modelling difference.
- **Goldens must avoid tied quantities.**  The e2e `solution.csv`
  goldens keep only the stable columns (`obj_value`, status, gap,
  `scale_objective`; `tools/update_solution_goldens.py`,
  `GOLDEN_COLUMNS`), and test fixtures that assert dispatch or duals
  should give the units distinct costs or check aggregates.

### 8.5 Physical tie-breakers already in the model

gtopt prefers to break ties with physics the model contains anyway,
because these terms are correct on their own and do not distort prices.

| Element | Tie it breaks | gtopt code / option | Default |
|---------|---------------|---------------------|---------|
| Battery standing loss (self-discharge) | holding energy costs a fraction per hour, so charging earlier than needed is strictly worse; equal-price blocks are no longer equivalent for storage | `Battery.annual_standing_loss`, planning default `model_options.battery_annual_standing_loss`; balance in `include/gtopt/storage_lp.hpp` | on: 0.24 p.u./year (`PlanningOptionsLP::default_battery_annual_standing_loss`) |
| Battery round-trip efficiency | a charge-discharge cycle loses energy, so a cycle at equal prices is never optimal | `Battery.input_efficiency`, `output_efficiency` (`source/battery_lp.cpp`) | off: 1.0 when unset |
| Discount rate | the same cost in two stages has different present values, so shifting cost or water between stages is no longer neutral; blocks of one stage share the stage factor, so ties inside a stage remain | `annual_discount_rate`, `Stage.discount_factor`; `include/gtopt/cost_helper.hpp` (`cost_factor`) | off: 0 (`default_annual_discount_rate`); `plp2gtopt` writes the source's rate |
| Line losses | in 8.2 with $`g_2`$ behind a lossy line, $`g_1`$ (local) is strictly cheaper; parallel paths with different resistance carry determined flows | `model_options.line_losses_mode` (adaptive), `loss_segments`, `loss_thermal_cost`; `source/line_losses.cpp` | on for lines with $`R>0`$ (`default_use_line_losses`) |
| Reservoir losses | stored water decays, so a reservoir is not indifferent between storing and releasing | `Reservoir.annual_standing_loss` (evaporation / seepage fraction), `ReservoirSeepage` (piecewise-linear in volume, from `plpfilemb.dat` via `plp2gtopt`; `include/gtopt/reservoir_seepage.hpp`), `Waterway.lossfactor` | off unless the case has the data |

`loss_thermal_cost` (0.1 \$/MWh) is not a tie-break cost in this sense: it
prices the loss columns so that the LP cannot create losses above the
physical curve (6.4), and it only shifts LMP differences by a fraction
of a \$/MWh.

**Policy: no artificial storage tie-break costs.**  gtopt does not add
small invented costs to storage to make a monolithic run pick a unique
trajectory.  The value of stored water and energy comes from the future
cost: SDDP cuts, or boundary cuts loaded into a monolithic run.  A tie
in a monolithic run without those cuts is an artifact of the missing
future cost, and an artificial cost would only hide it and bias the
water values.

**Caveat.**  The physical terms are small.  The battery standing loss is
$`2.7\times10^{-6}`$ per MWh-hour in the LP at 50 \$/MWh and
`scale_objective = 1000` (7.2), close to the dual tolerances of 7.1, so
a tie can survive as a near-tie that the solver resolves by round-off.
How much a physical term separates the alternatives depends on
`scale_objective` (1000, 4.2) and on the solver tolerances.

### 8.6 Other mitigations

- **Solver anti-degeneracy** (perturbation, bound shifting, the Harris
  ratio test [29][30][31]) is always on and needs no option.  It speeds
  up the solve; the returned vertex stays arbitrary.
- **Deterministic mode.**  `--deterministic` (`integrity_options.
  deterministic`) runs one solver thread per LP, so a re-run on the same
  binary, solver and data returns the same vertex
  ([Planning options](../planning-options.md)).  It makes a run
  repeatable, not unique: another solver or version can still pick
  another vertex.
- **Goldens and comparisons** keep only stable outputs (8.4).

## 9. Indicators to monitor (literature)

The solver documentation and the numerics literature agree on a short
list of indicators.  The table gives each one with its recommended
threshold, its source and whether gtopt has it today.  The last column
applies the hard constraint of A.0: an always-on indicator must be O(1)
per LP or computed once at LP build; anything more expensive is opt-in
(levels 2 and 3 of 5.5).

| Indicator | Recommended | Source | gtopt today | Tier |
|-----------|-------------|--------|-------------|------|
| Final basis $`\kappa`$ | stable $`<10^{7}`$, suspicious $`10^{7}`$ to $`10^{10}`$, unstable $`10^{10}`$ to $`10^{14}`$, ill-posed $`\ge10^{14}`$; Gurobi calls $`10^{12}`$ large | [16][3] | yes, per-LP maximum and warning above $`10^{9}`$ (4.5) | O(1) after the solver's estimate |
| Share of suspicious / unstable / ill-posed bases | reconsider the model if any basis is ill-posed or more than 5 % are unstable | [16] | no; proposed log-histogram (A.2) | O(1) per LP |
| MIP kappa statistics (`kappastats`, attention level) | attention 0 means only stable bases | [16] | not set (4.5.2) | opt-in: CPLEX cost up to about 10 % with `sample` |
| $`\kappa`$ trend over iterations and phases | flat; growth points at the cuts | 5.4 | partial: one maximum per iteration (A.3) | O(1) per LP |
| Matrix coefficient range | $`\le10^{6}`$, values in $`[10^{-3},10^{6}]`$; ratio $`<10^{9}`$ | [3][20] | yes, `LP_QUALITY` (threshold $`10^{7}`$) | at build |
| RHS and bound magnitudes | $`\le10^{6}`$ | [3] | yes, sidecar `numerics`, bound envelope $`\ge10^{7}`$ | at build |
| Smallest meaningful coefficient | at least ten times the tolerances (about $`10^{-5}`$) | [3] | partial: `coeff_warn_min` $`10^{-10}`$; cost floor proposed (A.9) | at build |
| Objective value | $`<10^{6}`$, ideally $`>1`$ | [3] | value in `solution.csv`, no check | O(1) per LP |
| Max primal infeasibility, scaled and unscaled | below the feasibility tolerance | [17] (`CPX_MAX_PRIMAL_INFEAS`, `CPX_MAX_SCALED_PRIMAL_INFEAS`), [3] (quality attributes), [6] (`max_primal_infeasibility`) | only on CPLEX `OPTIMAL_INFEAS` (7.4) | O(1) where the solver already holds it (HiGHS info); opt-in where a query computes it |
| Max dual infeasibility, scaled and unscaled | below the optimality tolerance | [17][3][6] | same | same |
| Residuals $`\lVert b-Ax\rVert`$, $`\lVert c-A^\top y-d\rVert`$ in physical units | of the order of the feasibility tolerance | [16][6] (KKT page) | no | opt-in, O(nnz) per LP |
| Complementarity / primal-dual objective error | below the solver's optimality tolerance | [17] (`CPX_MAX_COMP_SLACK`), [6] | no | opt-in |
| Solution and dual norms (max $`\lvert x\rvert`$, max $`\lvert y\rvert`$) | large values magnify round-off | [16][17] (`CPX_MAX_X`, `CPX_MAX_PI`) | no | O(1) if the solver keeps them, else opt-in |
| Sensitivity to solver settings (seed, method, permutation) | same status and objective | [3] | manual: second solver, `--deterministic` (8.6) | offline |
| Cut coefficient range per cut | the matrix ranges above | [20] | on demand (`diagnose_kappa`); `cut_coeff_max` proposed (A.10) | O(nnz of the cut) once per cut |
| Cut count per phase | bounded by selection | [21] | `cuts=` in the iteration log; `max_cuts_per_phase` | O(1) |
| Near-duplicate or near-parallel cuts | none kept | [21] | no (only exact-key dedup on load, `sddp_cut_store.hpp`) | opt-in |
| LB/UB gap and its stationarity | gap below `convergence_tol`, stationary over a window | [11] | yes (`convergence_tol`, `stationary_tol`, `stationary_window`) | O(1) per iteration |
| Gap against LP accuracy | gap not below the solve accuracy | 7.4 | no | O(1) per iteration |
| Line circulation; simultaneous storage charge and discharge | none (9.2) | 9.1, 9.2 | lines yes (`check_loss_arbitrage`); storage no | once per run, after the solve |
| Analytic vs reported losses | reported losses close to $`\sum R f^2/V^2`$ (9.2) | 4.10, 6.4 | yes: `gtopt_check_output` (9.2) | once per run, after the solve |
| Negative bus duals (LMP $`<0`$): count, share, worst buses and hours | none unexplained (9.1) | 4.10, 6.4, 6.8 | partial: `gtopt_check_output` (9.1) | from the written duals, O(buses $`\times`$ blocks) per solution |

The proposed indicators of [appendix A](#a-proposed-indicators)
cover the $`\kappa`$ rows; the residual, infeasibility and
cut-geometry rows are new candidates for the opt-in tier.

### 9.1 Negative bus duals

**Indicator.**  The count and share of (bus, block) LMPs below zero,
per scene, stage and phase, with the worst buses and hours.  It is
computed from the bus duals already written to the output
(`Bus/balance_dual`): O(buses $`\times`$ blocks) once per written
solution, not per LP solve, so it fits the always-on tier of A.0.

**What it diagnoses.**  A negative LMP means that one more MWh of load
at that bus lowers the total cost.  It has two kinds of cause:

1. *Real physics.*  In a meshed network, Kirchhoff coupling with lines
   at their thermal limits can make extra load at a bus relieve a
   binding line, so the LMP there is negative although every cost is
   positive.  Injections with a negative cost (a payment for producing)
   have the same effect.  These are correct outcomes of the model.
2. *Penalties in added or soft constraints.*  A binding soft row with a
   penalty (soft reserve constraints with penalties used in some
   real-system cases, user constraints with `penalty`, the visible
   slacks of 6.8) enters the bus duals through the columns it shares
   with the balance rows, and a large penalty can push the LMP below
   zero.  The price then reports the penalty, not the energy.

**Phantom losses are a consequence, not a cause.**  Wherever a bus price
is negative the LP gains by dissipating energy, so a loss model that
allows it inflates the losses or runs flow in both directions (4.10,
6.4).  `loss_thermal_cost > 0` blocks this while every bus price stays at or
above $`-\varepsilon`$, and by blocking it reveals the negative LMPs,
which are real.  Every block with negative LMPs is therefore a place to
check for phantom losses (the `check_loss_thermal_cost` report below), and a
block where they appear means the guard was exceeded.

**How to tell the causes apart.**  For the blocks with negative LMPs,
check whether any slack or penalty column was active in the same block
(the visible slacks of user constraints are written to the output), and
whether lines on a loop through the bus were at their limits.  Use a run
with the line losses switched off per line as the reference for the
price pattern.

**Policy: monitor and report, never clip.**  Negative duals are reported
as they are.  They must not be clipped to zero where they are used: in
the outputs, in derived marginal-cost tables, in prices passed to other
tools or in water values.  Clipping hides the physical or penalty signal
and the phantom-loss risk in the same blocks.  The one place found
where gtopt tooling clipped them is listed in Known gaps 11.

**Today.**  `gtopt_check_output` reports the overall count of negative
LMPs (`compute_lmp_statistics`; its message says "possible
over-generation", which should also name Kirchhoff coupling and active
penalties) and, for the loss guard, every
bus-hour priced below $`-\varepsilon`$ with the excess loss on the
bus's lines (`check_loss_thermal_cost`,
`scripts/gtopt_check_output/_checks.py`).  Missing: the share and the
per-scene / stage / phase breakdown, the worst-bus and worst-hour list
for all negative LMPs, and the cross-check against active slacks and
binding loop lines.

### 9.2 Analytic versus reported losses

`gtopt_check_output` already checks the loss solution against physics
(`scripts/gtopt_check_output/_checks.py`, all called from
`run_all_checks`):

- `check_transmission_losses` computes the losses two ways.  The
  *balance* method closes the energy balance, generation minus demand
  over the whole output (the phantom generator and demand of each
  battery cancel), which gives line losses plus battery round-trip
  losses plus the net storage change.  The *analytic* method sums
  $`(R/V^2)\sum f^2\,\Delta t`$ over the lines from `Line/flow_sol`,
  the physical DC loss.  It reports both, the analytic losses as a
  percentage of demand, the gap after subtracting the battery
  round-trip loss (warning when the residue exceeds 5 % of demand), and
  the top ten lines by analytic loss and by loss-to-throughput ratio.
- `check_loss_arbitrage` (`_loss_arbitrage.py`) flags per line the
  phantom-loss channels: circulation in both directions, loss inflation
  and losses on idle lines, with the worst bus-dual pair-sum that sizes
  `loss_thermal_cost`.
- `check_loss_thermal_cost` lists every bus-hour priced below
  $`-\varepsilon`$, where the `loss_thermal_cost` guard no longer holds,
  with the excess loss booked on the bus's lines.
- `check_loss_thermal_cost_exposure` (`_loss_exposure.py`) counts
  per line, block and loss mode the cells with a negative LMP at
  either end (or a negative dual sum) where
  $`\varepsilon<\tfrac12\lvert\lambda_a+\lambda_b\rvert`$, the
  residual exposure of the default `tangent_signed_flow` guard; it
  gives the % of line-hours, the worst lines and whether loss above
  $`r f^2`$ or phantom bidirectional flow is realised there.  On by
  default (one streaming pass); `not available` when a stream is not
  written.

**How to read it.**  Reported (LP) losses well above the analytic
$`R f^2`$ losses, above all in blocks with negative LMPs, are the
signature of phantom losses (9.1).  Reported losses below the analytic
ones point at the approximation itself: secant or piecewise segments
that under-estimate the curve, or lines whose loss model was dropped
by the resistance floor (4.6).

**Cost and when it runs.**  Once per run, after the solve, on the
written output.  `run_gtopt` runs it by default as the post-flight
check `check_output` (`scripts/run_gtopt/_checks.py:post_check_output`;
only `check_json` is off by default, `DEFAULT_DISABLED_CHECKS` in
`scripts/run_gtopt/main.py`); `--disable-check check_output` or
`--no-check` turns it off.  The `gtopt` binary itself does not run it;
call `gtopt_check_output` on the output directory.

**Bidirectional flows and simultaneous charge and discharge.**  Both
burn energy on purpose and are symptoms of negative LMPs or
penalty-driven duals (9.1):

- *Lines.*  `check_loss_arbitrage` flags *phantom circulation* in a
  block when both directional flows are above the tolerance and
  $`f_p+f_n>k\,\lvert f\rvert`$, with `circulation_factor` $`k=3`$ by
  default (`scripts/gtopt_check_output/_loss_arbitrage.py`).  It needs
  the directional flow streams in the output; without them the channel
  is skipped and only the loss-to-throughput ranking above remains.
- *Storage.*  There is no check today for a battery charging and
  discharging in the same block (charge and discharge both above a
  tolerance), the storage analogue that dissipates energy through the
  round-trip losses and pays when the LMP is negative; pumped hydro
  pumping and turbining at once is the same pattern.

Both are post-solve checks on the written output, once per run.

Proposed: the per-(bus, block) negative-LMP indicator of
9.1 with the share per scene, stage and phase and the worst buses and
hours, the simultaneous charge / discharge check above, and the wording
change of `compute_lmp_statistics`.

## 10. References

1. N. J. Higham, *Accuracy and Stability of Numerical Algorithms*, 2nd
   ed., SIAM, 2002.
   [doi:10.1137/1.9780898718027](https://doi.org/10.1137/1.9780898718027)
2. IBM, *ILOG CPLEX Optimization Studio: User's Manual, "Numerical
   difficulties"* and the reference of `CPXgetdblquality`
   (`CPX_KAPPA`, `CPX_EXACT_KAPPA`, `CPX_KAPPA_STABLE` ...); parameters
   `CPX_PARAM_NUMERICALEMPHASIS`, `CPX_PARAM_SCAIND`.
   <https://www.ibm.com/docs/en/icos>
3. Gurobi Optimization, *Guidelines for Numerical Issues*: "Tolerances
   and User-Scaling" (recommended ranges), "Does my Model have
   Numerical Issues?" (coefficient ratio, `KappaExact`, quality
   checks, parameter variation) and "Instability and the Geometry of
   Optimization Problems"; the quality attributes and the parameter
   reference (`FeasibilityTol`, `OptimalityTol`, `IntFeasTol`,
   `MIPGap`, `MIPGapAbs`, `BarConvTol`, `MarkowitzTol`).
   <https://docs.gurobi.com/projects/optimizer/en/current/reference/misc/numerics_guide.html>,
   <https://docs.gurobi.com/projects/optimizer/en/current/concepts/numericguide/tolerances_scaling.html>,
   <https://docs.gurobi.com/projects/optimizer/en/current/concepts/numericguide/modelissues.html>,
   <https://docs.gurobi.com/projects/optimizer/en/current/concepts/numericguide/geometry.html>,
   <https://docs.gurobi.com/projects/optimizer/en/current/reference/attributes/quality.html>,
   <https://docs.gurobi.com/projects/optimizer/en/current/reference/parameters.html>
4. W. W. Hager, "Condition estimates", *SIAM J. Sci. Stat. Comput.* 5(2),
   311-316, 1984.
   [doi:10.1137/0905023](https://doi.org/10.1137/0905023)
5. N. J. Higham, "FORTRAN codes for estimating the one-norm of a real or
   complex matrix, with applications to condition estimation", *ACM Trans.
   Math. Softw.* 14(4), 381-396, 1988.
   [doi:10.1145/50063.214386](https://doi.org/10.1145/50063.214386)
6. HiGHS: `Highs::getKappa` in the public header `highs/Highs.h`
   (<https://github.com/ERGO-Code/HiGHS>); documentation pages
   "Feasibility and optimality" (KKT tolerances and residuals),
   `HighsInfo` (`num_` / `max_` / `sum_primal_infeasibilities`, dual
   likewise) and the option list (`primal_feasibility_tolerance`,
   `dual_feasibility_tolerance`, `mip_rel_gap`, `mip_abs_gap`,
   `ipm_optimality_tolerance`).
   <https://ergo-code.github.io/HiGHS/dev/guide/kkt/>,
   <https://ergo-code.github.io/HiGHS/dev/structures/structs/HighsInfo/>,
   <https://ergo-code.github.io/HiGHS/stable/options/definitions/>
7. D. Ruiz, "A scaling algorithm to equilibrate both rows and columns
   norms in matrices", Rutherford Appleton Laboratory report
   RAL-TR-2001-034, 2001.
8. E. B. Fisher, R. P. O'Neill, M. C. Ferris, "Optimal transmission
   switching", *IEEE Trans. Power Syst.* 23(3), 1346-1355, 2008.
   [doi:10.1109/TPWRS.2008.922256](https://doi.org/10.1109/TPWRS.2008.922256)
9. A. R. Curtis, J. K. Reid, "On the automatic scaling of matrices for
   Gaussian elimination", *J. Inst. Math. Appl.* 10, 118-124, 1972.
   [doi:10.1093/imamat/10.1.118](https://doi.org/10.1093/imamat/10.1.118)
10. T. Pock, A. Chambolle, "Diagonal preconditioning for first order
    primal-dual algorithms in convex optimization", ICCV 2011.
    [doi:10.1109/ICCV.2011.6126441](https://doi.org/10.1109/ICCV.2011.6126441)
11. M. V. F. Pereira, L. M. V. G. Pinto, "Multi-stage stochastic
    optimization applied to energy planning", *Math. Programming* 52,
    359-375, 1991.
    [doi:10.1007/BF01582895](https://doi.org/10.1007/BF01582895)
12. E. Klotz, A. M. Newman, "Practical guidelines for solving difficult
    linear programs", *Surveys in Operations Research and Management
    Science* 18(1-2), 1-17, 2013.
    [doi:10.1016/j.sorms.2012.11.001](https://doi.org/10.1016/j.sorms.2012.11.001)
13. E. Klotz, "Identification, assessment, and correction of
    ill-conditioning and numerical instability in linear and integer
    programs", in *Bridging Data and Decisions*, INFORMS TutORials in
    Operations Research, 54-108, 2014.
    [doi:10.1287/educ.2014.0130](https://doi.org/10.1287/educ.2014.0130)
14. IBM, *CPLEX User's Manual* 22.1.2, "Ill conditioning" and "Numeric
    difficulties" (Solving LPs: simplex optimizers).
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/CPLEX/UsrMan/topics/cont_optim/simplex/20_ill_conditioning.html>,
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/CPLEX/UsrMan/topics/cont_optim/simplex/20_num_difficulty.html>
15. IBM, *CPLEX Parameters Reference* 22.1.2: feasibility tolerance
    (`EpRHS`), optimality tolerance (`EpOpt`), integrality tolerance
    (`EpInt`), relative and absolute MIP gap (`EpGap`, `EpAGap`),
    Markowitz tolerance (`EpMrk`), barrier convergence (`BarEpComp`) and
    MIP kappa computation (`MIPKappaStats`).
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/CPLEX/Parameters/topics/introListAlpha.html>,
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/CPLEX/Parameters/topics/MIPKappaStats.html>
16. IBM, *CPLEX User's Manual* 22.1.2, "MIP kappa: detecting and coping
    with ill-conditioned MIP models".
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/CPLEX/UsrMan/topics/discr_optim/mip/troubleshoot/60_ill_conditioned_MIP_kappa.html>
17. IBM, *CPLEX Callable Library* 22.1.2, `CPXgetdblquality` and the
    solution quality symbols (`CPX_KAPPA`, `CPX_EXACT_KAPPA`,
    `CPX_KAPPA_STABLE` ... `CPX_KAPPA_ATTENTION`,
    `CPX_MAX_PRIMAL_INFEAS`, `CPX_MAX_SCALED_PRIMAL_INFEAS`,
    `CPX_MAX_PRIMAL_RESIDUAL`, `CPX_MAX_COMP_SLACK`, `CPX_MAX_X`,
    `CPX_MAX_PI`, ...).
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/refcallablelibrary/cpxapi/getdblquality.html>,
    <https://www.ibm.com/docs/en/SSSA5P_22.1.2/ilog.odms.cplex.help/refcallablelibrary/macros/homepagesolutionquality.html>
18. N. J. Higham, F. Tisseur, "A block algorithm for matrix 1-norm
    estimation, with an application to 1-norm pseudospectra", *SIAM J.
    Matrix Anal. Appl.* 21(4), 1185-1201, 2000.
    [doi:10.1137/S0895479899356080](https://doi.org/10.1137/S0895479899356080)
19. O. Dowson, L. Kapelevich, "SDDP.jl: a Julia package for stochastic
    dual dynamic programming", *INFORMS J. Comput.* 33(1), 27-33, 2021.
    [doi:10.1287/ijoc.2020.0987](https://doi.org/10.1287/ijoc.2020.0987)
20. SDDP.jl documentation, tutorial "Words of warning", section
    "Numerical stability" (`SDDP.numerical_stability_report`).
    <https://sddp.dev/stable/tutorial/warnings/>
21. V. L. de Matos, A. B. Philpott, E. C. Finardi, "Improving the
    performance of stochastic dual dynamic programming", *J. Comput.
    Appl. Math.* 290, 196-208, 2015.
    [doi:10.1016/j.cam.2015.04.048](https://doi.org/10.1016/j.cam.2015.04.048)
22. J. Ostrowski, M. F. Anjos, A. Vannelli, "Tight mixed integer linear
    programming formulations for the unit commitment problem", *IEEE
    Trans. Power Syst.* 27(1), 39-46, 2012.
    [doi:10.1109/TPWRS.2011.2162008](https://doi.org/10.1109/TPWRS.2011.2162008)
23. G. Morales-España, J. M. Latorre, A. Ramos, "Tight and compact MILP
    formulation for the thermal unit commitment problem", *IEEE Trans.
    Power Syst.* 28(4), 4897-4908, 2013.
    [doi:10.1109/TPWRS.2013.2251373](https://doi.org/10.1109/TPWRS.2013.2251373)
24. B. Knueven, J. Ostrowski, J.-P. Watson, "On mixed-integer programming
    formulations for the unit commitment problem", *INFORMS J. Comput.*,
    2020.
    [doi:10.1287/ijoc.2019.0944](https://doi.org/10.1287/ijoc.2019.0944)
25. S. Fattahi, J. Lavaei, A. Atamtürk, "A bound strengthening method for
    optimal transmission switching in power systems", *IEEE Trans. Power
    Syst.* 34(1), 280-291, 2019.
    [doi:10.1109/TPWRS.2018.2867999](https://doi.org/10.1109/TPWRS.2018.2867999)
26. B. Stott, J. Jardim, O. Alsaç, "DC power flow revisited", *IEEE Trans.
    Power Syst.* 24(3), 1290-1300, 2009.
    [doi:10.1109/TPWRS.2009.2021235](https://doi.org/10.1109/TPWRS.2009.2021235)
27. H. Zhao, M. Tanneau, P. Van Hentenryck, "A linear outer approximation
    of line losses for DC-based optimal power flow problems", *Electric
    Power Systems Research* 212, 108272, 2022.
    [doi:10.1016/j.epsr.2022.108272](https://doi.org/10.1016/j.epsr.2022.108272)
28. T. Gal, "Degeneracy problems in mathematical programming and
    degeneracy graphs", *ORiON* 6(1), 3-36, 1990.
    [doi:10.5784/6-1-478](https://doi.org/10.5784/6-1-478)
29. R. E. Bixby, "Solving real-world linear programs: a decade and more of
    progress", *Operations Research* 50(1), 3-15, 2002.
    [doi:10.1287/opre.50.1.3.17780](https://doi.org/10.1287/opre.50.1.3.17780)
30. A. Koberstein, "Progress in the dual simplex algorithm for solving
    large scale LP problems: techniques for a fast and stable
    implementation", *Comput. Optim. Appl.* 41, 185-204, 2008.
    [doi:10.1007/s10589-008-9207-4](https://doi.org/10.1007/s10589-008-9207-4)
31. P. M. J. Harris, "Pivot selection methods of the Devex LP code",
    *Math. Programming* 5, 1-28, 1973.
    [doi:10.1007/BF01580108](https://doi.org/10.1007/BF01580108)
32. F. Li, R. Bo, "DCOPF-based LMP simulation: algorithm, comparison with
    ACOPF, and sensitivity", *IEEE Trans. Power Syst.* 22(4), 1475-1485,
    2007.
    [doi:10.1109/TPWRS.2007.907924](https://doi.org/10.1109/TPWRS.2007.907924)
33. R. Bo, F. Li, "Probabilistic LMP forecasting considering load
    uncertainty", *IEEE Trans. Power Syst.* 24(3), 1279-1289, 2009.
    [doi:10.1109/TPWRS.2009.2023268](https://doi.org/10.1109/TPWRS.2009.2023268)
34. S. Binato, M. V. F. Pereira, S. Granville, "A new Benders
    decomposition approach to solve power transmission network design
    problems", *IEEE Trans. Power Syst.* 16(2), 235-240, 2001.
    [doi:10.1109/59.918292](https://doi.org/10.1109/59.918292)
35. L. Bahiense, G. C. Oliveira, M. Pereira, S. Granville, "A mixed
    integer disjunctive model for transmission network expansion",
    *IEEE Trans. Power Syst.* 16(3), 560-565, 2001.
    [doi:10.1109/59.932295](https://doi.org/10.1109/59.932295)
36. B. Kocuk, H. Jeon, S. S. Dey, J. Linderoth, J. Luedtke, X. A. Sun,
    "A cycle-based formulation and valid inequalities for DC power
    transmission problems with switching", *Operations Research* 64(4),
    922-938, 2016.
    [doi:10.1287/opre.2015.1471](https://doi.org/10.1287/opre.2015.1471)
37. S. Pineda, J. M. Morales, Á. Porras, C. Domínguez, "Tight big-Ms for
    optimal transmission switching", *Electric Power Systems Research*
    234, 110620, 2024.
    [doi:10.1016/j.epsr.2024.110620](https://doi.org/10.1016/j.epsr.2024.110620)

## A. Proposed indicators

The owner asked which numerical indicators gtopt should add.  None of
the indicators below exists today (see the table in 5.2); each would be a
separate issue.  Section 9 lists the indicators recommended by the
solver documentation and the literature and marks which of them A.1 to
A.12 cover.

### A.0 Hard design constraint

Any new kappa indicator must cost **the same order as today's max-kappa
tracking** (section 4.5.1), both per LP and in aggregation:

1. **O(1) work per solved LP**, using the kappa value that
   `LinearInterface::query_solve_kappa` already obtained.  **No extra
   solver query**, no extra factorisation, no second `get_kappa()`.
2. **No shared mutex and no shared written cache line on the solve
   path.**  Accumulate in a per-thread (or per-task, or per-cell)
   accumulator owned by the solving thread; do not update one global
   structure per solve.
3. **Merge once per pass or iteration**, on one thread, at the point
   where the per-iteration line is already written (the loop that
   `global_max_kappa` / `current_iter_max_kappa` run today).
4. Anything that cannot meet 1 to 3 is **opt-in** (behind an option, off
   by default) or **offline** (computed from the logs / CSV after the
   run).

Building blocks that satisfy it:

| Block | Per-LP cost | Merge cost | Memory |
|-------|-------------|------------|--------|
| count, running sum (mean), min, max | 3 additions | add the fields | 3 doubles |
| fixed-bin $`\log_{10}`$ histogram, bin $`=\lfloor\log_{10}\kappa\rfloor`$ clamped to $`[0,20]`$ | one `log10` (or the exponent of the double) and one increment: O(1) | add 21 integers | 21 counters |
| top-N heap, fixed small N (default 10) | compare with the heap minimum: O(1) when not in the top, $`O(\log N)\approx O(1)`$ when it is | merge $`T`$ heaps of N: $`O(TN\log N)`$ once | N records |

### A.1 Indicators

| # | Indicator | Meets the constraint by | Where it would hook in |
|---|-----------|-------------------------|------------------------|
| A.1 | Mean and median / percentiles p90, p99 of $`\kappa`$ over all LPs solved, per pass | mean from the running sum; percentiles read from the log-histogram (one-decade resolution, enough to see "typical LP stable, p99 suspect"); O(1) per LP | accumulator next to `m_solver_stats_.max_kappa` in `LinearInterface::query_solve_kappa`; `SolverStats` already merges across LPs (`include/gtopt/solver_stats.hpp`) |
| A.2 | Count of LPs above $`10^{7}`$ (suspect), $`10^{9}`$ (warning threshold), $`10^{12}`$, and their fraction; the CPLEX stable / suspect / unstable / ill-posed bins | the same histogram: counts are suffix sums of the bins, read at the end | same accumulator; end-of-run summary (`gtopt_lp_runner.cpp`) and `solution.csv` |
| A.3 | $`\kappa`$ trend: max and histogram per iteration, per phase (max over iterations, per scene) | one accumulator per iteration, reset when the iteration line is written; the (scene, phase) max grid already exists (`m_max_kappa_`), so the per-phase view is just writing it out | `SDDPMethod` iteration end; new `kappa_stats.csv` |
| A.4 | **Largest $`\kappa`$ values**: top-N LPs (default 10) with scene, phase, iteration, pass (`forward`, `backward`, `aperture`, `elastic`, `monolithic`), aperture uid, cascade level, objective and the path of a dump if one was written | per-thread heap of fixed N, merged once per iteration; the identifiers are known at the call sites of `update_max_kappa` (4.5), which would pass the pass tag and aperture uid (today the warning shows only `i/s/p`) | per-thread accumulator in the SDDP work-pool task, merged at the iteration reduce and across cascade levels; `top_kappa.csv`; the owner then reproduces an LP with `lp_debug` or `save_lp` |
| A.5 | $`\kappa`$ of the first LP of each cell against the last, with the number of cuts present | one extra double per cell, written once per cell per iteration like the max grid | `update_max_kappa` |
| A.6 | Matrix, cost, RHS and bound ranges per cell in a CSV | already computed at flatten, only stored: O(1) per LP | `LinearProblem::flatten` result into `SolverStats` |
| A.7 | Count of solves that needed a fallback algorithm or ended with unscaled infeasibilities | counters already kept (`fallback_solves`, `infeasible_count`), only exposure | `solution.csv` |
| A.8 | Automatic tightening of loose finite bounds (for example $`10^{9}`$ on a flow) to the physical limit when known; warn otherwise | build time, once per LP, not on the solve path | `LinearProblem::flatten` or the element builders |
| A.9 | Floor on tiny non-zero *costs* ($`|c|/\sigma`$ below the dual tolerance, about $`10^{-6}`$): warn or round to 0 | build time, O(1) per cost, same hook as `obj_warn_max` | `LpValidationOptions::obj_warn_min` |
| A.10 | `cut_coeff_max` (cap or warn) and a per-cut coefficient range check ($`\le10^{6}`$ target) | O(nnz of the cut) once per cut, already scanned when the cut is built | `build_benders_cut_physical` |
| A.11 | One `numerics` option group for `kLargeBound`, the `LP_QUALITY` max and ratio thresholds | configuration only | `LpValidationOptions` |

### A.12 `numeric_monitor` option and levels

Proposed as one implementation issue.  Name `numeric_monitor`, modelled
on `lp_scales` (`include/gtopt/planning_options.hpp:lp_scales`: optional
enum, JSON key in `options`, CLI flag with an optional value).

| Form | Value |
|------|-------|
| JSON | `"numeric_monitor": "off" \| "final" \| "all" \| "debug"` (or 0 to 3) |
| CLI | `--numeric-monitor LEVEL`; `--set numeric_monitor=final` |
| Default | `final` (level 1), see 5.5 |
| Interaction | resolves the `kappa_mode` of each pass (`solver_options`, SDDP forward / backward, monolithic) when the user did not set one; an explicit `kappa_mode` wins; `lp_debug = true` implies `debug`; `$GTOPT_KAPPA_MODE` keeps its precedence |

Level behaviour is in the table of 5.5.  Level 3 output, in
`log_directory/numeric/`:

| File | Format | Content |
|------|--------|---------|
| `numeric_lp_records.parquet` (CSV if `output_format` is csv) | one row per solved LP: `scene, phase, iteration, pass, aperture, level, status, kappa, obj_value, nnz, matrix_min, matrix_max, cost_min, cost_max, rhs_min, rhs_max, bound_min, bound_max, max_col, max_row, min_col, min_row` | appended to a per-thread buffer, merged at the iteration end |
| `numeric_summary.json` | schema `gtopt-numeric/1`: counts, mean, per-decade histogram, exact p50 / p90 / p99, counts above the thresholds, per iteration and per phase | written at the end |
| `top_kappa.csv` | the N worst LPs (`numeric_top`, default 10): rank, estimate, `kappa_exact` (empty if not queried), identification columns, dump path | level 3 |
| `kappa_<rank>_s<S>_p<P>_i<I>_<pass>.lp.zst`, `.scales.json` | the LP in the `lp_debug` format and its [LP scales](../lp-scales.md) sidecar | level 3 |

Levels 1 and 2 write only the aggregates (`numeric_summary.json`
without the exact percentiles, and `top_kappa.csv` without exact
values), from the accumulators of A.0.  Also in this issue: the
benchmark of the query cost (4.5.1, `off` / `estimate` / `exact`, large
case, three runs each, per solver) to confirm the default, and for CPLEX
MIPs the `CPX_PARAM_MIPKAPPASTATS` parameter at level 2 and above.

**Opt-in or offline.**  Exact percentiles (a sorted list of every
$`\kappa`$) and any statistic needing the condition of individual cut rows
are not O(1) per LP.  They stay offline: compute them from the per-cell
`kappa` column of `solution.csv` and from the `kappa=` clause of the
iteration lines (`gtopt_check_output --numerics` already parses both), or
behind `simulation.kappa_warning = diagnose`.  `kappa_mode = exact` is
the opt-in solver-side figure, never a default.

## B. Known gaps

Mismatches found while reading the code for this page.  No production
code was changed.

1. **`scale_objective` default.** The default is 1000 for every method
   (4.2).  The code change that makes `PlanningOptionsLP::scale_objective`
   return 1000 for `sddp` and `cascade` too lands in a separate branch;
   `usage.md` still describes the old SDDP / cascade value of 1 and
   needs the same update.
2. **`kappa_mode` default.** *Fixed 2026-11: the comments now
   give the resolved default.*  The comment of `SolverOptions::kappa_mode`
   (`include/gtopt/solver_options.hpp`) says "Unset => estimate" and
   `effective_kappa_mode()` returns `estimate`, while
   `LinearInterface` resolves an unset value to
   `$GTOPT_KAPPA_MODE` / the compiled default, which is `off` in release
   builds (`kappa_mode.hpp:resolve_kappa_mode`, [solvers](../solvers.md)).
   The backend-side `effective_kappa_mode()` is only a fallback.
3. **`kappa_warning = diagnose`.** *Fixed 2026-11: documented in
   `simulation.hpp` and `input-data.md`; the monolithic path saves the
   LP for `diagnose` as for `save_lp` (the cut analysis is SDDP-only).*
   Implemented
   (`KappaWarningMode::diagnose`) but missing from the comment of
   `Simulation::kappa_warning` (`include/gtopt/simulation.hpp`) and the
   table in `input-data.md`; the monolithic path handles `save_lp` but
   not `diagnose` (`source/monolithic_method.cpp`: only
   `KappaWarningMode::save_lp` saves the LP).  The saved LP name in SDDP
   is `kappa_<scene>_<phase>_<iter>`, in monolithic
   `kappa_<scene>_<phase>`.
4. **`current_iter_max_kappa` is not strictly per iteration.** *Fixed
   2026-11: each cell now keeps a separate per-iteration max
   (`m_iter_max_kappa_`, `SDDPMethod::record_kappa`).*  The grid
   `m_max_kappa_` holds a running maximum over all iterations and
   `m_max_kappa_iter_` only the last iteration that touched the cell, so
   the "this iteration" value can return a historical maximum for a cell
   touched in the current iteration (`include/gtopt/sddp_method.hpp`).
5. **Cut-eps default.** *Fixed 2026-11: the comments give the
   $`10^{-8}`$ option default (the builder parameter default 0 is kept).*
   `SDDPOptions::cut_coeff_eps` and
   `build_benders_cut_physical` document "default 0 (no filtering)"
   (`include/gtopt/sddp_options.hpp`, `include/gtopt/benders_cut.hpp`),
   but the effective default is $`10^{-8}`$
   (`PlanningOptionsLP::default_sddp_cut_coeff_eps`).
6. **Storage scale defaults.** *Fixed 2026-11.*  The comment of
   `StorageOptions::energy_scale` said reservoirs default to 100000 and
   batteries to 0.01, and batteries had no automatic rule.  The comment
   now points at `PlanningLP::storage_energy_scale`, and batteries and the
   other StorageLP storages get the automatic rule of 4.1
   (`auto_scale_batteries`, `auto_scale_storage`).
7. **"Rebalanced Ruiz".** The issue refers to a rebalanced Ruiz
   equilibration; no code or comment uses that name.  What exists is the
   Ruiz pass with pinned columns and rows plus the post-equilibration row
   factors of 4.3 (`water_dual_target`, `kvl_row_scale`), which is the
   closest "rebalancing" step.  If a different change was meant, this
   page needs updating.
8. **Validation options are undocumented for users.** *Fixed 2026-11
  : `validation.*` is in `planning-options.md`; `eps` is internal,
   now stated there and in the `planning_options.hpp` example.*
   `lp_matrix_options.validation.*` (section 5.3) does not appear in
   `planning-options.md` or `usage.md`, and `lp_matrix_options.eps` is not
   exposed in the JSON contract
   (`include/gtopt/json/json_lp_matrix_options.hpp`) although
   `planning_options.hpp` shows it in an example.
9. **`LP_QUALITY` default threshold documentation.** The comment in
   `lp_validation.hpp` calls $`10^{7}`$ the "poor" ratio, which is the
   `lp_coeff_ratio_threshold` default; the Gurobi guideline of this page
   is $`10^{6}`$.
10. **`mip_gap_abs` units and mapping.**  *Fixed 2026-11:
    `LinearInterface` divides `mip_gap_abs` by `scale_objective` before
    every backend receives it (physical units, as documented), and HiGHS
    (`mip_abs_gap`), Gurobi (`MIPGapAbs`), MindOpt (`MIP/GapAbs`) and CBC
    (`allowableGap`) now set it too.*  The comment of
    `SolverOptions::mip_gap_abs` (`include/gtopt/solver_options.hpp`)
    says the value is in physical objective units and lists HiGHS
    `mip_abs_gap` and Gurobi `MIPGapAbs` as targets.  The CPLEX backend
    passes it unchanged to `CPX_PARAM_EPAGAP`, whose own comment says the
    value is in scaled (`scale_objective`) units
    (`plugins/cplex/cplex_solver_backend.cpp`), and the HiGHS backend
    sets only `mip_rel_gap` (`plugins/highs/highs_solver_backend.cpp`).
    Either the value should be divided by `scale_objective` before it is
    passed, or the comment corrected; HiGHS ignores the option (7.4).
11. **Negative LMPs clipped in `gtopt_marginal_units`.**  The merit-order
    reconstruction clamps a negative zone price to 0
    (`scripts/gtopt_marginal_units/_reconstruct.py:_maybe_clamp`, reason
    `clamped_negative_to_zero`, confidence `fallback`), and the recipe
    rows set `r_lmp` and the emission factor to 0 on every negative-LMP
    cell (`scripts/gtopt_marginal_units/_recipes.py`, `storage_neg_clamp`
    and `NO_MARGINAL_NEG_LMP`; `constants.py`).  The original negative
    value is kept in the per-zone output and the cells are flagged, but
    the derived marginal-cost table carries 0, which conflicts with the
    policy of 9.1.  Proposed: keep the negative value in the derived
    columns and leave the zero treatment to the consumer, behind an
    option if the old behaviour is still wanted.  No clipping of duals
    was found in `source/` (the only "clamp" on a dual is the
    `water_dual_clamp` row-factor bound of 4.3, which is undone on
    output).  Resolved on `feat/lmp-no-clamp-default`: negative values
    are now kept by default; the old floor at 0 is opt-in via
    `--clamp-negative-lmp`.

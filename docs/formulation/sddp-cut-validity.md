# SDDP Cut Validity — Theorem Document

> **Status**: deliverable 1 of the cut-validity certification campaign
> (2026-07-07/08).  States and proves the underestimator property for
> every Benders-cut path in GTOpt's SDDP/cascade machinery, and makes
> every tolerance and assumption explicit.  Companion artifacts: the
> findings ledger
> (`docs/analysis/investigations/sddp/sddp_cut_validity_findings_ledger_2026-07-08.md`)
> and the extensive-form cut oracle (§14, `SddpCutOracle`).
>
> **Rendering note**: GitHub Flavored Markdown math — `$$...$$` display
> blocks, `$...$` inline.
>
> All `file:line` references are as of branch `handoff/sddp-cut-validity`
> (commit `e93290fe`).  Spot-check line numbers before relying on them.

## Table of Contents

1. [Setting and Notation](#1-setting-and-notation)
2. [Spaces, Scaling, and Scale Invariance](#2-spaces-scaling-and-scale-invariance)
3. [The Fresh Backward Optimality Cut](#3-the-fresh-backward-optimality-cut)
4. [ε-Validity: the `cut_coeff_eps` Family](#4-ε-validity-the-cut_coeff_eps-family)
5. [Cut Combinators](#5-cut-combinators)
6. [Aperture Expected Cuts](#6-aperture-expected-cuts)
7. [Cut Sharing: Mode-by-Mode Validity](#7-cut-sharing-mode-by-mode-validity)
8. [Multicut: the Resampled-Process Theorem](#8-multicut-the-resampled-process-theorem)
9. [Terminal α, Boundary Cuts, and the α-Rebase](#9-terminal-α-boundary-cuts-and-the-α-rebase)
10. [α Floors and Ceilings](#10-α-floors-and-ceilings)
11. [Feasibility Cuts](#11-feasibility-cuts)
12. [Persistence: Save, Reload, Recover, Cascade Inheritance](#12-persistence-save-reload-recover-cascade-inheritance)
13. [Assumption Registry and Open Defects](#13-assumption-registry-and-open-defects)
14. [Independent Verification: the Cut Oracle](#14-independent-verification-the-cut-oracle)
15. [References](#15-references)

---

## 1. Setting and Notation

GTOpt's SDDP decomposes the planning horizon into **phases**
$t = 0, \dots, T$ and the uncertainty into **scenes**
$s = 1, \dots, N$ with probabilities $p_s$ ($\sum_s p_s = 1$ assumed;
see A7).  Each (scene, phase) cell owns an LP.  Scene $s$ is a single
persistent sample path: its inflow/demand/cost realizations are fixed
for the whole horizon.

**Cost folding.**  Every LP cost coefficient carries
$\text{cost\_factor} = p_s \cdot \text{discount} \cdot \text{duration}$
via `CostHelper::block_ecost` (`include/gtopt/cost_helper.hpp`).  We
write $c_s(u)$ for the *unfolded* (physical, undiscounted-by-$p_s$)
stage cost and fold explicitly, so a scene-LP objective is
$`p_s\, c_s(u) + (\text{future term})`$.  Discount and duration are
absorbed into $c_s$ throughout (they are phase-local constants and play
no role in cut validity).

**State variables and links.**  A state variable $x_i$ produced at
phase $t$ (e.g. reservoir `efin`) is consumed at phase $t{+}1$ through
a **dependent column** pinned to the trial value
$\hat v_i$ by `propagate_trial_values` (`benders_cut.cpp:100-134`):
the dependent column's bounds are set $lo = hi = \hat v_i$.

**Value functions.**  For scene $s$, let

```math
V_s^{(t)}(x) \;=\; \text{optimal value of scene-}s\text{'s phase-}t
\text{ LP at incoming state } x,
```

in **folded physical** units (i.e. including the $p_s$ factor on
costs).  $V_s^{(t)}$ is convex piecewise-linear in $x$ (LP value
function of a right-hand-side/bound parametrization).

**Future-cost columns.**  Each cell's LP carries future-cost columns
$\varphi$ registered by `register_alpha_variables`
(`sddp_method_alpha.cpp:136-265`):

- single-α modes: one column, priced $1.0$;
- `multicut`: $N$ columns $\varphi_0, \dots, \varphi_{N-1}$ (uid
  $= \texttt{sddp\_alpha\_uid} + s$), each priced $w_r = p_s$ — the
  normalized probability of the scene owning the LP, uniform across
  the $N$ columns (`alpha_unit_cost`, Prop. M4 §8; $= 1/N$ under
  uniform probabilities) — in **every** scene-LP.

All $\varphi$ columns are bootstrap-pinned $[0, 0]$ until the first cut
referencing them arrives (`bound_alpha_for_cut`, §10).

**Cut row convention.**  All cuts are built in physical space as

```math
\alpha + \sum_i (-g_i)\, x_i \;\ge\; b
\qquad\Longleftrightarrow\qquad
\alpha \;\ge\; b + \sum_i g_i\, x_i ,
```

stored as a `SparseRow` with `lowb` $= b$, α-coefficient $1.0$, and
`pivot_col` = the α column (§2).

---

## 2. Spaces, Scaling, and Scale Invariance

Cuts are built in physical units and translated to LP (solver) units by
`LinearInterface::add_row` (`linear_interface.cpp:1908-2126`).  The
composition, in order:

1. **Column scaling** — each coefficient is multiplied by
   `col_scales[col]` (physical → LP column units).  The α column's
   scale is `scale_alpha` and is exempt from Ruiz equilibration
   (`pin_scale = true`, `sddp_method_alpha.cpp:190-193`) so all scenes
   share one α scale.
2. **`SparseRow::scale` division** — the row's own scale contract
   (cuts use $1.0$).
3. **Objective scaling** — coefficients and finite bounds divided by
   `scale_objective`, and the divisor folded into the recorded
   `composite_scale` (`linear_interface.cpp:2023-2062`).  This keeps
   α-bearing cut rows consistent with the objective, which was itself
   divided by `scale_objective` at `flatten()`.
4. **Per-row equilibration** — when the LP was built with
   equilibration: divide by the α-pivot coefficient
   (`row.pivot_col`, `linear_interface.cpp:2071-2115`), falling back to
   row-max.  The pivot choice keeps α's LP coefficient at $1.0$; it is
   a conditioning device only.

**Lemma S1 (scale invariance).**  *Steps 1–4 multiply the inequality
$\alpha + \sum (-g_i) x_i \ge b$ by a positive scalar and apply a
positive diagonal change of variables
($x^{LP}_i = x_i / \text{col\_scale}_i$).  Both operations preserve the feasible
set
exactly; hence a cut valid in physical space is valid in LP space and
vice versa.*

*Proof.*  Positive row scaling preserves an inequality's solution set.
The diagonal substitution is applied consistently to every row and the
objective at `flatten()`, so the LP is the image of the physical
problem under an invertible positive diagonal map. $\qquad\blacksquare$

**Readback invariants** (needed so that values *read back* from the LP
are in the units the cut builders assume; verified in
`linear_interface.cpp:1997-2062` comments and the round-trip tests):

$$
\texttt{get\_row\_low}[i] = b_{\text{phys}}, \qquad
\texttt{get\_row\_dual}[i] = \pi_{\text{phys}}, \qquad
\texttt{get\_obj\_value}() = z_{\text{phys}} .
$$

**Reduced-cost units.**  `StateVariable::reduced_cost_physical(σ)`
returns $rc\_{LP} \cdot \sigma / \text{col\_scale}\_{dep}$, where
$rc\_{LP}$ is the reduced cost of the *dependent* column (phase $t{+}1$
`sini`) and $\text{col\_scale}\_{dep}$ is **that column's own**
post-equilibration scale, recorded with the rc by
`set_reduced_cost(rc, col_scale_dep)`.  It equals
`get_col_cost()[dep]` on the target LP, so the state-variable and
`LinearInterface` cut-builder overloads agree.  The source column's
`var_scale` ($\text{col\_scale}\_{src}$, phase-$t$ `efin`) must not be
used here: Ruiz equilibration gives the two columns independent factors,
and dividing by $\text{col\_scale}\_{src}$ skews every slope by
$\text{col\_scale}\_{dep}/\text{col\_scale}\_{src}$ (the pre-2026-11
bug: LB above the single-LP optimum).  The source-side scale enters
only through `add_row`'s column scaling (step 1).  Despite the name this is the folded
physical reduced cost: the `cost_factor` ($p_s \cdot$ discount $\cdot$
duration) baked into the objective is still present.  §3 shows this is
exactly the right object — cut RHS and coefficients are *uniformly*
folded, and the cut bounds the folded value function $V_s^{(t)}$; no
unit cancellation is required (this replaces the "cancellation" claim
in the header comment; ledger C1).

---

## 3. The Fresh Backward Optimality Cut

Built by `build_benders_cut_physical` (three overloads,
`benders_cut.cpp:137, 176, 247`) and installed on the *previous*
phase's α by `add_cut_row`
(`sddp_method_iteration.cpp:627-674`).

**Theorem O1 (support inequality).**  *Let the phase-$(t{+}1)$ LP of
scene $s$ be solved at trial state $\hat v$ (dependent columns pinned
$lo = hi = \hat v_i$), with optimal value $z^\* = V_s^{(t+1)}(\hat v)$
and reduced costs $rc_i$ on the dependent columns.  Then for every
state $x$:*

```math
V_s^{(t+1)}(x) \;\ge\; z^* + \sum_i rc_i\,(x_i - \hat v_i).
```

*Proof.*  For a column pinned at both bounds, the reduced cost equals
the multiplier of the implicit constraint $x_i = \hat v_i$, i.e.
$rc \in \partial_{\hat v} V_s^{(t+1)}(\hat v)$ (LP sensitivity /
strong duality).  Convexity of the LP value function in the pin
right-hand side gives the subgradient inequality. $\qquad\blacksquare$

The emitted row is precisely
$`\alpha + \sum_i(-rc_i)\,x_i \ge z^* - \sum_i rc_i \hat v_i`$
(modulo the ε-filter of §4).

**Theorem O2 (recursive validity).**  *Suppose every cut installed on
the phase-$(t{+}1)$ LP's future-cost columns is a valid underestimator
of the corresponding true cost-to-go (per the mode-specific semantics
of §7–§9), and every α-floor applied is implied or assumed valid
(§10).  Then the phase-$(t{+}1)$ LP's value function $\widehat V(x)$
satisfies $\widehat V(x) \le V^{\text{true}}(x)$ for all $x$, and the
fresh cut of Theorem O1 — a support of $\widehat V$ — underestimates
$V^{\text{true}}$ everywhere:*

```math
z^* + \langle rc, x - \hat v\rangle
\;\le\; \widehat V(x) \;\le\; V^{\text{true}}(x).
```

*Proof.*  Relaxing the future term (cuts underestimate) can only
decrease the LP optimum pointwise, so $\widehat V \le V^{\text{true}}$.
Theorem O1 makes the cut a global support of $\widehat V$.  Chain the
inequalities.  Backward induction over phases closes the recursion:
the base case is the terminal phase, whose α is either pinned at $0$
(the model's *definition* of zero post-horizon cost) or bounded by
boundary cuts assumed to support the supplied terminal FCF (§9,
A5). $\qquad\blacksquare$

*Remarks.*

- $z^\*$ is `forward_full_obj_physical` — the **full** objective
  including the target's own future term — or the
  `backward_resolve_target` re-solve.  Either way it is the LP optimum
  at $\hat v$, which is what Theorem O1 needs.
- Non-finite cuts are dropped with an error log
  (`sddp_method_iteration.cpp:640-663`); dropping a cut never breaks
  validity (one fewer underestimator).
- MIP subproblems are relaxed to LPs before duals are read
  (`sddp_aperture.cpp:672-683` and the backward path): the cut then
  supports $V_{LP} \le V_{MIP}$ — valid but weaker for MIP recursions.

---

## 4. ε-Validity: the `cut_coeff_eps` Family

Exact validity is deliberately traded for numerical hygiene at several
sites.  The correct statement everywhere is **ε-validity**: the cut may
over-tighten by a bounded amount.  The oracle harness must assert with
tolerances derived from this section (ledger §2 has the full table).

**Theorem O3 (build-time filter).**  *`build_benders_cut_physical`
drops link $i$ when $|rc_i| < \varepsilon$
(`benders_cut.cpp:161, 207, 276`), removing both the coefficient and
its $rc_i \hat v_i$ RHS correction.  The emitted cut $\tilde\alpha(x)$
satisfies*

```math
\tilde\alpha(x) \;\le\; V^{\text{true}}(x)
  \;+\; \varepsilon \sum_{i \in \text{dropped}} |x_i - \hat v_i|
```

*and in particular is valid up to
$\varepsilon \cdot \sum_{i\in\text{dropped}} \mathrm{diam}(\text{box}_i)$
over the state box.*

*Proof.*  The dropped term $rc_i (x_i - \hat v_i)$ has magnitude at
most $\varepsilon |x_i - \hat v_i|$; removing it shifts the cut
function by at most that amount in either direction.
$\qquad\blacksquare$

Additional filter sites (each with the analogous bound; ledger E2–E7):

| Site | Semantics |
|------|-----------|
| install (`add_cut_row` → `to_flat(eps)`) | absolute drop of physical coefficients, RHS unchanged — error $\le \varepsilon\,|x_i|$ per drop (not recentred at $\hat v$) |
| parquet reload (`sddp_cut_parquet.cpp:904-918`) | **relative** drop below $\varepsilon \cdot \max_j |g_j|$ (α included in the max), RHS unchanged |
| boundary CSV install (`sddp_boundary_cuts.cpp:652-657`) | absolute, as install |
| per-link feasibility RHS bump (`benders_cut.cpp:1225`) | deliberate escalating over-tightening, §11 |

**Compounding.**  Emit-side (absolute) and reload-side (relative)
filters apply in sequence across a cascade level transition; their
error bounds add.  Reload additionally *silently drops* coefficients
whose `(class, var, uid)` no longer resolves
(`sddp_cut_parquet.cpp:893-901`) with an unbounded a-priori error —
this is stated as precondition A6 (state-variable universe preserved
across save/load), not as a tolerance.

---

## 5. Cut Combinators

`benders_cut.cpp` provides the cut combinators used by the sharing and
aperture paths.  (Since 2026-07-08 only `weighted_average_benders_cut`
remains in the code — `average_benders_cut` and
`accumulate_benders_cuts` were deleted with the invalid sharing modes;
the analysis below is kept as the record of why.)

**Lemma A1 (convex combinations).**  *If cuts
$\alpha \ge b_k + \langle g_k, x\rangle$, $k = 1..K$, are each valid
underestimators of the same function $F$ on the same α column, then
for any weights $w_k \ge 0$, $\sum w_k = 1$, the combined cut
$`\alpha \ge \sum_k w_k b_k + \langle \sum_k w_k g_k,\, x\rangle`$ is
valid for $F$.*

*Proof.*
$\sum_k w_k (b_k + \langle g_k, x\rangle) \le \sum_k w_k F(x) = F(x)$.
$\qquad\blacksquare$

- `average_benders_cut` ($w_k = 1/K$) and
  `weighted_average_benders_cut` (weights normalized internally) are
  instances of Lemma A1 — valid *provided all inputs bound the same
  function on the same α* (see §6 for what "the same function" means
  on the aperture path).
- `accumulate_benders_cuts` is a plain **sum**: RHS and coefficients
  add without normalization.  A sum of $K$ valid cuts asserts
  $\alpha \ge \sum_k(\cdot) \approx K \cdot F(x)$ — **invalid** for
  $K > 1$.  This is the broken `accumulate` sharing mode (§7).
- Implementation note: the combined row inherits
  `cuts.front().scale`; all current callers build inputs with
  `scale = 1.0`.  Combining mixed-scale rows would be incorrect
  (ledger F8) — a latent hazard, not a live one.

---

## 6. Aperture Expected Cuts

The backward pass may replace the single target re-solve with a set of
**apertures** — perturbed realizations (inflow scenarios) of the target
phase — solved on a shared clone
(`sddp_aperture.cpp`, `solve_apertures_for_phase`).

Per aperture $a$: solve the clone at $\hat v$ under aperture data,
build a Theorem-O1 cut with $z^\*_a$ and clone reduced costs
(`sddp_aperture.cpp:789-793`), weight
$w_a = \text{count}_a \times \text{probability\_factor}_a$
(`:562`).  The **expected cut** is the $w$-weighted average
(`weighted_average_benders_cut`, `:980`), landing on the source
phase's α (own $\varphi_S$ under multicut).

**Theorem AP1.**  *Let $Q_a(x)$ be the aperture-$a$ value function and
$q_a = w_a / \sum_{a'} w_{a'}$ over the solved-and-feasible aperture
set $\mathcal F$.  The expected cut is a valid underestimator of
$\bar Q(x) = \sum_{a \in \mathcal F} q_a Q_a(x)$ — the cost-to-go of
the aperture-modified process under measure $q$.*

*Proof.*  Each per-aperture cut is valid for its $Q_a$ (Theorem O1 on
the clone); apply Lemma A1 with weights $q_a$. $\qquad\blacksquare$

**Measure-change caveats** — the LB statements are relative to the
modified measure $q$, *not* automatically to the full aperture list:

1. **`num_apertures` truncation** (`sddp_aperture.cpp:95-104`): only
   the first $N$ apertures (wettest-first after `plp2gtopt`'s sort)
   enter; $q$ renormalizes over the survivors.  Deliberate
   approximation; the model being bounded is the truncated process.
2. **Genuine infeasibility** (`:892-916`): an infeasible aperture has
   $Q_a = +\infty$, so *any* finite expected cut trivially
   underestimates the full-measure expectation — dropping it is safe.
3. **Timeout treated as infeasible** (`:894-905`): the dropped
   aperture has a *finite* $Q_a$; renormalizing over the rest can
   over-tighten when the dropped aperture is cheaper than the
   surviving average.  Operational caveat (ledger F3); the oracle
   harness must avoid timeouts.
4. **Non-positive `probability_factor` fallback to 1.0** (`:550-561`):
   changes $q$; WARN-logged.

### Dual-shared aperture cuts (Infanger–Morton)

The opt-in `aperture_solve_mode = dual_shared` replaces every
non-representative aperture solve with a *synthesized* cut derived from
one exact solve — implemented in `solve_apertures_for_phase`
(`sddp_aperture.cpp`) with the intercept correction isolated in
`dual_shared_bound_correction`.

**Lemma AP2 (dual-shared intercept correction).**  *Fix one
(scene, phase) cell.  All aperture LPs of the cell are min-LPs with
identical constraint matrix $A$, right-hand side $b$ and cost $c$,
differing only in column bounds $(l^a, u^a)$ (the `update_aperture`
flow-column rewrites).  Their dual feasible set*

```math
D = \{\, (y, \lambda, \mu) : A^\top y + \lambda - \mu = c,\;
\lambda \ge 0,\; \mu \ge 0 \,\}
```

*is bound-independent, so any dual point of the representative
aperture's LP is dual-feasible for every aperture.  Let the
representative solve to a vertex optimum with objective $z^\*$ and
reduced costs $d$, and split $\lambda = d^+ = \max(d, 0)$,
$\mu = d^- = -\min(d, 0)$ (complementarity: at a vertex each column's
$\lambda_j$, $\mu_j$ cannot both be active).  Then for every aperture
$a$ and* **any** *state pin $\hat v$ shared by the cell:*

```math
Q_a(x) \;\ge\; L_a + \sum_i rc_i\,(x_i - \hat v_i), \qquad
L_a = z^* + \sum_j \max(d_j, 0)\,\Delta l_j +
          \sum_j \min(d_j, 0)\,\Delta u_j,
```

*where $\Delta l_j = l_j^a - l_j^{rep}$,
$\Delta u_j = u_j^a - u_j^{rep}$ range over the changed (flow) columns and
$rc_i$ are the
representative's state-column reduced costs — i.e. the representative's
cut with its slope unchanged and its intercept moved by the
bound-delta correction.*

*Proof.*  The dual objective of aperture $a$'s LP at the shared dual
point is

$$
y^\top b + \lambda^\top l^a - \mu^\top u^a
= (y^\top b + \lambda^\top l^{rep} - \mu^\top u^{rep}) +
\lambda^\top \Delta l - \mu^\top \Delta u = z^\* + \text{corr}_a
$$

(strong duality on the representative, then the delta terms).  Weak
duality bounds $Q_a(\hat v) \ge z^\* + \text{corr}_a = L_a$.  The
state-column slope argument of Theorem O1 applies verbatim — the state
columns are pinned identically ($lo = hi = \hat v$) in every aperture
LP, so re-pinning to $x$ perturbs the shared dual point's objective by
$\sum_i rc_i (x_i - \hat v_i)$ on every aperture alike.
$\qquad\blacksquare$

**Units (GTOpt readback).**  $d_j$ is read from the representative
clone's `get_col_cost()[j]` (physical view,
$rc_{LP} \cdot \sigma / \text{col\_scale}_j$) and the bound deltas
from `get_col_low()` / `get_col_upp()` (physical,
$\text{raw} \times \text{col\_scale}_j$): the `col_scale` cancels in
the product and the $\sigma$/`cost_factor` folding matches
$z^\* = $ `get_obj_value()` (§2 readback invariants) — the correction
lands in the same folded physical space as the cut RHS.

**ε-terms.**  The synthesized cut inherits E1 (solver optimality
tolerance on $z^\*$ and $d$) and E7 (`cut_coeff_eps` slope filtering —
note the *filtered* slope is what the synthesized cut copies, while
`corr` uses the unfiltered $d$; both directions are covered by the §4
budget).  On backends whose duals are ε-optimal interior points rather
than vertex duals (PDLP/cuOpt; ledger F10), $\lambda$/$\mu$ from the
$d$-split violate complementarity by the PDLP residual: the shared
point is still dual-feasible, so the bound holds with $z^\*$ replaced
by the dual objective — using the primal $z^\*$ over-states $L_a$ by
at most the primal–dual gap.  One more ε-term, same family.

**Implementation guards** (`solve_apertures_for_phase`):

- **Row-touching updates**: profile elements (`ProfileObjectLP`
  subclasses) rewrite row RHS or matrix coefficients in
  `update_aperture`, violating the identical-$(A, b, c)$ premise.  The
  same applies to an **AR-mode `FlowLP`** (`Flow.inflow_model`, ledger
  F12): its aperture hydrology enters through the AR equality-row RHS
  (`flow_lp.cpp`), so the column-bound correction above would silently
  drop the $y^\top \Delta b$ row term — a state-independent intercept
  error of arbitrary sign.  A detection wrap (`FlowLP::has_ar_rows`
  selects the AR case) disables synthesis for the remainder of the
  chunk the moment any such element receives an aperture value; those
  apertures fall back to exact (warm) solves.
- **Setup guard (AR × dual-shared)**: `SDDPMethod::initialize_solver`
  additionally WARNs and downgrades `aperture_solve_mode ∈
  {dual_shared, screened}` to `warm` whenever any `Flow.inflow_model`
  is present in the planning, so the exact-solve cost is paid
  deliberately from iteration 1 instead of via per-chunk gate trips.
  Snapshotting the representative's row duals $y$ and adding the
  $y^\top \Delta b$ term for RHS-only deltas would make dual-shared
  *correct* (and fast) under AR — sanctioned future work, not
  implemented.
- **Sentinel/non-finite deltas**: a bound that becomes (un)bounded
  between the representative and an aperture has no finite delta;
  `dual_shared_bound_correction` returns `nullopt` and the aperture
  exact-solves.
- **Infeasible representative**: apertures exact-solve until a first
  feasible representative exists (an infeasible LP has no optimal dual
  point to share).
- **`screened` mode**: after synthesis, the `aperture_screen_count`
  cuts with the largest $|\text{corr}_a|$ — where the shared support is
  loosest — are re-solved exactly on the resident basis and replaced by
  Theorem-O1 cuts.  Replacing a valid cut by another valid (tighter)
  cut preserves every statement above; in-chunk duplicates that copied
  a synthesized cut before the screen keep the looser valid version.

*Remark (representative anchor).*  The representative is the
highest-weight aperture (rotated to the front), which minimizes the
weighted mass of corrected intercepts but not necessarily the mixture
gap.  A probability-weighted **mean-realization anchor** — solving one
synthetic aperture at the $q$-mean inflow and correcting every real
aperture from it — would center the corrections and is a sanctioned
follow-up; it requires synthesizing a mean `ApertureValueFn`, not new
theory (Lemma AP2 applies to any representative).

---

## 7. Cut Sharing: Mode-by-Mode Validity

`share_cuts_for_phase` (`sddp_cut_sharing.cpp`) redistributes each
iteration's backward cuts.  Verdicts, with the architecture fact that
under all modes except `multicut` every cut references the single
shared-per-LP α column ($\varphi_0$):

| Mode | Mechanism | Verdict |
|------|-----------|---------|
| `none` | scene-$s$ cuts stay on scene-$s$'s own α | **VALID** unconditionally (Theorem O2 per scene; Theorem N1 below) |
| `accumulate` | sum of all scenes' cuts broadcast to every α | **INVALID** — **REMOVED 2026-07-08** — for $K>1$ cuts (Lemma A1 remark: sums over-count) — even for identical scenes the RHS sums; only degenerate single-cut iterations escape |
| `broadcast_mean` | per-scene average, then **sum** across scenes, broadcast | **INVALID** — **REMOVED 2026-07-08** — for heterogeneous scenes; the cross-scene *sum* of per-scene averages is again an over-count unless the per-scene averages coincide and... see remark below |
| `max` | every cut broadcast onto every LP's shared α | **INVALID** — **REMOVED 2026-07-08** — for heterogeneous scenes: forces $\varphi_0^D \ge p_S Q_S^\*(\cdot)$ for all $S$, i.e. the max of unrelated bounds; valid only for literally identical sample paths (identical-Q).  The conditionally valid form — rescaled by $p_d/p_s$ and gated by a start-up exchangeability check — is `one_phi` (§7.1) |
| `one_phi` | scene-$s$ cuts stay on $s$'s single α **and** are copied onto every other scene's single α with RHS and state coefficients multiplied by $p_d/p_s$ | **VALID under A9 (scene exchangeability)** — Theorem OP1 (§7.1); invalid without it (Proposition OP2).  When the start-up check fails the solver warns and still shares across all scenes (the user's choice; an approximation, as in PLP); refused only without backward apertures |
| `multicut` | scene-$S$ cuts land on dedicated $\varphi_S$ in every LP | **VALID for the resampled process** — see Theorems M1/M4 (§8): with the M4 pricing $w_r = p_s$ (implemented 2026-07-08) the LB bounds the process resampled with measure $q_r = p_r$ for **any** probability vector.  (The pre-M4 uniform $1/N$ pricing was unsound for non-uniform probabilities — Theorem M3, historical.) |

**Theorem N1 (`none` is valid).**  *Under `cut_sharing = none`, at
every iteration $LB = \sum_s V_s^{(0)}(\text{initial state})$ computed
by `compute_iteration_bounds`
(`sddp_method_iteration.cpp:1781-1846`) satisfies
$LB \le \sum_s p_s\, C_s^{\text{opt}} = $ the true expected cost of the
persistent-scene process.*

*Proof.*  Scene-$s$'s cuts are built exclusively from scene-$s$'s own
subproblems, so by Theorem O2 (induction over phases within the fixed
scene) the master value $V_s^{(0)} \le p_s C_s^{\text{opt}}$, the
folded optimal cost of scene $s$'s deterministic path problem.  Sum
over feasible scenes; infeasible scenes contribute
$0 \le p_s C_s^{\text{opt}}$ under A2 (non-negative costs) — with A2 relaxed, the
statement holds over the feasible subset only (the bounds are
$E[\text{cost} \cdot 1_{\text{feasible}}]$; ledger U6).
$\qquad\blacksquare$

*Remark (identical scenes).*  When all scenes realize the same sample
path and probabilities are equal, every scene's value function
coincides, and `max`/`broadcast_mean`/`multicut` all degenerate to
duplicating valid cuts — the strict `CHECK`s in
`test_sddp_bounds_sanity.cpp` (identical-scene fixture) are the
correct pins.  `accumulate` remains structurally wrong even there
(summed RHS); it passes those fixtures only because the aggregated
cut's α-coefficient also sums (K·α ≥ K·rhs reduces to the average
when all cuts coincide — the coefficient sum rescales the row).  Do
not read that as validity for non-coinciding cuts.

**Removal (2026-07-08).**  The `accumulate` / `broadcast_mean` (alias
`expected`) / `max` modes — whose verdicts were settled in the
2026-04-30 audit (`sddp_cut_sharing_fix_plan_2026-04-30.md`) — were
deleted from `CutSharingMode`, together with the
`accumulate_benders_cuts` / `average_benders_cut` combinators whose
only production callers they were.  Their names now hard-error at
every ingestion path (JSON `cut_sharing_mode`, `parse_cut_sharing_mode`)
with a message pointing at `none` / `multicut`.  The rows above are
retained as the historical record; the implementation survives only in
git history.  The modes available are `none`, `multicut`, `markov`
([sddp-markov.md](sddp-markov.md)) and, under assumption A9 only,
`one_phi` (§7.1).  §7.2 compares all the options for the other
scenes' cuts (removed ones included) side by side.

### 7.1 `one_phi`: Cross-Scene Sharing Under Exchangeability

`CutSharingMode::one_phi` (`include/gtopt/sddp_enums.hpp`, opt-in) is
PLP's "one phi" mode.  Each scene-LP keeps its single α priced $1$
(§1); the backward pass installs scene $s$'s cut on $s$'s own α as
under `none`.  `share_cuts_for_phase` then copies it, in the branch
`mode == CutSharingMode::one_phi` (`source/sddp_cut_sharing.cpp`),
onto the α of every other scene $d \ne s$, with probabilities from
`scene_probability_masses` (source scenes with $p_s \le 0$ are
skipped):

```math
\alpha + \sum_i (-g_i)\, x_i \;\ge\; b \quad (\text{scene } s)
\qquad\longmapsto\qquad
\alpha + \frac{p_d}{p_s} \sum_i (-g_i)\, x_i \;\ge\; \frac{p_d}{p_s}\, b
\quad (\text{scene } d).
```

The source cut is not re-installed on scene $s$.

**Setting.**  Every LP cost carries $p_s$ (cost folding, §1).
`one_phi` requires backward apertures, so by Theorem AP1 the cut of
(scene $s$, phase $t$) supports the aperture-expected value of scene
$s$'s phase-$(t{+}1)$ LP.  In this subsection $V_s^{(k)}$ denotes that
aperture-expected folded cost-to-go of scene $s$ from phase $k$ (the
$\bar Q$ of §6, with the true future in every node):

```math
V_s^{(k)}(x) = \sum_a q_a^{(k)}\, V_{s,a}^{(k)}(x), \qquad
V_{s,a}^{(k)}(x) = \min_{u \in X_{s,a}^{(k)}(x)}
  \Big[\, c_{s,a}^{(k)}(u) + V_s^{(k+1)}(x'(u)) \Big],
```

where $X_{s,a}^{(k)}(x)$ and $c_{s,a}^{(k)}$ are the feasible set and the
folded cost of scene $s$'s phase-$k$ LP with aperture $a$ applied and
incoming state $x$.  The terminal phase's future term is its
terminal future cost $F_s$ ($\alpha$ pinned at $0$, or boundary cuts,
§9).

**Assumption A9 (scene exchangeability, A-EX).**  *For every phase
$k \ge 1$ and every backward aperture $a$ of phase $k$: (i) the phase-$k$
LPs of all scenes with aperture $a$ applied have the same feasible set
$X_a^{(k)}(x)$ (same columns, rows, bounds and coefficients in physical
units; incoming-state and future-cost columns excepted); (ii) their
objectives are proportional to the scene probabilities,
$c_{s,a}^{(k)} = p_s \bar c_a^{(k)}$; (iii) the aperture weights
$q_a^{(k)}$ are common to the scenes (true in gtopt: `Phase.apertures`
is scene-independent); (iv) the terminal future costs are proportional,
$F_s = p_s \bar F$.*

**Lemma EX1.**  *Under A9, $V_s^{(k)}(x) = p_s \bar V^{(k)}(x)$ for
every $k \ge 1$, with $\bar V^{(k)}$ independent of $s$.*

*Proof.*  Backward induction over $k$.  Base: (iv).  Step: if
$V_s^{(k+1)} = p_s \bar V^{(k+1)}$, then by (i)–(ii)

```math
V_{s,a}^{(k)}(x) = \min_{u \in X_a^{(k)}(x)}
  p_s \big[\bar c_a^{(k)}(u) + \bar V^{(k+1)}(x'(u))\big]
  = p_s\, \bar V_a^{(k)}(x)
```

($p_s > 0$ factors out of the minimum), and averaging with the common
weights (iii) gives the claim. $\qquad\blacksquare$

**Theorem OP1 (`one_phi` validity).**  *Under A9, if
$\alpha + \sum_i (-g_i) x_i \ge b$ is a valid cut of scene $s$ at phase
$t$, i.e. $b + \sum_i g_i x_i \le V_s^{(t+1)}(x)$ for all $x$, then
$\alpha + \frac{p_d}{p_s}\sum_i (-g_i) x_i \ge \frac{p_d}{p_s} b$ is a
valid cut of scene $d$ at phase $t$.  Consequently every cut that
`one_phi` installs, own or shared, underestimates the cost-to-go of the
LP it lands on.*

*Proof.*  Single cut: by Lemma EX1,

```math
\frac{p_d}{p_s}\Big(b + \sum_i g_i x_i\Big) \le \frac{p_d}{p_s}\, p_s
\bar V^{(t+1)}(x) = V_d^{(t+1)}(x).
```

All cuts: backward induction over
phases.  At the terminal phase α is model data (A5, A9 (iv)).  Assume
every row on the α of every phase-$(t{+}1)$ LP is valid — own cuts by
the induction hypothesis, shared copies by the single-cut statement
applied to valid source cuts.  Then by Theorem O2 each aperture LP's
value underestimates $V_{s,a}^{(t+1)}$, the expected cut of Theorem AP1
is valid for $V_s^{(t+1)}$, and so are its rescaled copies.
$\qquad\blacksquare$

`one_phi` only adds valid cuts, so its lower bound carries the
statement of `none` with apertures (the aperture-tree measure and the
caveats of §6).

**Proposition OP2 (A9 is needed).**  *Without A9 a shared cut can
exceed $V_d^{(t+1)}$.*  Two scenes, $p_1 = p_2 = \tfrac12$, no
apertures (persistent paths), phase-1 LP of scene $s$:
$\min p_s c g$ s.t. $g + x \ge D - w_s$, $g \ge 0$, so
$V_s^{(1)}(x) = p_s c (D - w_s - x)^+$.  Take a wet scene
$w_1 = D$ ($V_1^{(1)} \equiv 0$) and a dry one $w_2 = 0$.  Scene 2's
exact cut at $\hat x = 0$, $\alpha \ge p_2 c D - p_2 c x$, copied
with ratio $1$, asserts $V_1^{(1)}(0) \ge p_1 c D > 0$. $\qquad\blacksquare$

This is why the `max` broadcast was removed.  `one_phi` is that
broadcast plus the $p_d/p_s$ rescale (without it the copy is invalid
even under A9 when $p_s > p_d$) plus a start-up check that warns in
the case above (and refuses it when no backward apertures are active).
The pins: `test_cut_oracle_one_phi.cpp` ("valid and faster on
exchangeable scenes"; "invalid on different sample paths (measured)",
forced past the aperture refusal, shows reachable violations and an LB
above the tree optimum; "unexchangeable scenes: warning, cuts shared by
all scenes").

**Start-up check** (`SDDPMethod`, `source/sddp_method.cpp`, block
"cut_sharing = one_phi: do the scenes share the same future?"; more
than one scene): the run fails with `InvalidInput` when no backward
apertures are active (`aperture_cuts_effective()`).  Under `one_phi`
the LP comparison below (`SddpCutOracle::check_scene_exchangeability`,
`source/sddp_cut_oracle.cpp`) is NOT run — it is costly and using
`one_phi` is the user's decision: a requested `full` / `sample` / `both`
is ignored with a WARNING (`both` keeps its input check), and the input
groups and volume-dependent elements only warn.  The cuts are always
shared across all scenes, an approximation (PLP-like) when the futures
differ.  The LP comparison serves `exchangeable` (and
`aperture_fcut_sharing` outside `one_phi`).  The check
compares, for every phase $k \ge 1$ and every backward aperture of
the phase applied, each scene's LP with scene 0's: column and row
bounds, right-hand sides and costs always, coefficients when the cell
is small enough (below), all in physical units, costs up to the ratio
$p_s/p_0$ (relative tolerance $10^{-9}$); incoming-state and α columns
are skipped.  Theorem OP1 then no longer applies to the shared cuts.
`one_phi_allow_unexchangeable = true` (C++ only, for tests) turns the
remaining no-apertures refusal into a warning too.

The check reads no LP data from the solver and builds no backend: each
(scene, phase) LP is rebuilt from gtopt's own model data
(`LinearInterface::model_view`: the flat-LP snapshot gtopt built, the
columns, rows and cuts it added and the bound / right-hand-side /
coefficient writes it recorded; a compressed snapshot is decompressed
into a private copy), and each aperture's element-level writes
(`update_aperture`) are captured (`LinearInterface::WriteCaptureScope`)
instead of being applied to a clone.  A cell that cannot be rebuilt from
those data counts as different.  A scene is compared with the reference
once on the shared data and, per aperture, only on the entries either
aperture writes; phases run in parallel on the SDDP work pool, with a
progress line every 30 s, and the check polls the stop request (SIGTERM ends the run with the usual
cancelled status).  `exchangeability_check = sample` compares at most
three apertures per phase (first, middle, last); `off` skips the check
under `one_phi` (with a warning; `exchangeable` needs the groups and
refuses `off`).

**Input check (default, `exchangeability_check = input`, #1006).**
The LP of a (scene, phase) is built deterministically from the input,
and the scene enters it only through scenario-indexed data, the
scene → scenario map and probabilities, user-constraint scenario
domains and per-scene boundary cuts.  `check_scene_exchangeability_input`
(`source/scene_exchangeability_input.cpp`, called from `gtopt_main`
before the LP build) compares exactly those, phase by phase for
$k \ge 1$ (phase 0 is the scene's own present and never compared):

- the number of scenarios of each scene and their probability ratios
  inside the scene (relative tolerance $10^{-12}$);
- every scenario-indexed field, inline 3-D arrays and long tables with a
  `scenario` column (an absent cell is 0): `Flow.discharge` and the
  generator / demand / capacity profiles only where no effective backward
  aperture overwrites them (a phase without apertures, a missing aperture
  uid, all-zero weights, or a deshielo stage — `Stage.dependent_hydrology`
  / `Phase.hydro_dependent` with `dependent_hydrology_mode != off` — for a
  flow not marked `independent_hydrology`); the other scenario-indexed
  fields (`Generator.gcost`, `Line.scenario_in_service`, DLR inputs,
  `LineCommitment.status_cost`) always;
- user constraints whose expression or domain names scenarios;
- boundary cuts in `separated` + `per_scene` mode (the rows of each scene).

Phase-level data (`Phase.apertures`, `Phase.aperture_probabilities`, the
aperture array) and the initial state (`eini`, `vini`: scalars) are
common to every scene by construction; hot-start cuts approximate the
same $V$ and are not compared.  The scenes are grouped greedily against
each group's first scene; each split carries one reason
(`scene 3 vs scene 1 (group 0): phase 3: phase 3 stage 3 block 3
(deshielo ...): Flow 'inflow' (uid 1).discharge [inline] = 9 vs 5`).
Groups declared in `Scene.exchange_group` (the converters write them) are
verified: two scenes declared together whose data differ is a validation
error, a finer declaration is kept.  Otherwise the computed groups are
written into the scenes.  `one_phi` over more than one group is a
validation WARNING (the shared cuts are an approximation, PLP-like; the
run goes on and shares across all scenes); SDDP uses
`Scene.exchange_group` directly and skips the LP comparison.  Deshielo phases always raise a
warning naming them: an incorrect stochastic model (the converter default
rebuilds them stagewise independent).

What neither check sees: the state-dependent re-linearisation during the
run (`update_lp`: production factor, seepage, discharge limit, below);
the LP comparison sees nothing at start-up the input check does not, and
skips the matrix on large cases.  `full` / `sample` keep the former LP
comparison only, `both` runs the input check and the LP `full` audit and
intersects the groups; scenes without `exchange_group` (SDDP driven
directly, without `gtopt_main`) fall back to the LP `full` comparison.

**Proposition OP3 (tightness).**  *Under A9, for one collection of
generated cuts, let $m_r(x)$ be the maximum of scene $r$'s cuts divided
by $p_r$ (each $\le \bar V^{(t+1)}$ by Lemma EX1).  The future term of
scene $s$'s phase-$t$ LP is bounded below by $p_s m_s(x)$ under
`none`, by $p_s \sum_r p_r m_r(x)$ under `multicut` (M4 pricing), and
by $p_s \max_r m_r(x)$ under `one_phi`; the last is the largest and
still $\le V_s^{(t+1)}$.*

*Proof.*  $m_s \le \max_r m_r$, and $\sum_r p_r m_r \le \max_r m_r$
(convex combination, A7). $\qquad\blacksquare$

Each scene thus holds the upper envelope of all scenes' cuts: $N$ rows
per LP per iteration on one column (`multicut`: $N$ rows on $N$
columns; `none`: one row).  Under A9 the three modes bound the same
function — phases $k \ge 1$ do not depend on the scene, so resampling
at phase boundaries changes nothing.

**Limits.**

- *Volume-dependent coefficients* (`update_lp`: production factor,
  seepage, discharge limit) re-linearise each scene's LP at its own
  trial state after the first forward pass, which breaks A9 (i).  The
  input check therefore lists such elements (a `ReservoirProductionFactor`
  with `production_factor_mode` not `fixed`, a `ReservoirSeepage` or
  `ReservoirDischargeLimit` curve of two or more segments): `one_phi`
  gets a validation WARNING naming them (the cuts are still shared
  across all scenes, an approximation PLP also makes: using `one_phi`
  is the user's decision), and `exchangeable` gives every scene its own
  group (no cut shared) with a warning (#1006).
- *Large cells*: a cell above `max_probe_entries` ($5\times10^6$
  rows × columns) is compared on bounds, right-hand sides and costs
  only (`matrix_checked = false`, warning suggesting
  `cut_audit_oracle = sample`).
- *Terminal clause*: the check runs before hot-start and boundary cuts
  are loaded and skips α columns, so A9 (iv) is assumed, not checked.

**PLP origin** (CEN65 Fortran source).  The flag `FOnePhi` is set by
the environment variable `PLP_ONEPHI_MODE=si` (`getopts.f:211-215`).
Each LP has a single column `varphi` with objective `ScalePhi/ScaleObj`
(`defprbpd.f:987-997`).  The cut row is added to the LP of every
simulation (`IColx = NCol`) unless
`FSeparaCortes = (FSeparaLP .AND. FSeparaFCF) .OR. (FOnePhi .AND.
FSeparaFCF) .OR. (FOnePhi .AND. FDepHidEta(IEtapa))`
(`plp-agrespd.f:75-95, 403-407`): PLP keeps the cuts per simulation in
hydrologically dependent stages, i.e. where A9 fails.  PLP has no
scene probabilities — simulations and apertures are equiprobable
(`plp-espercnd.f:43-47`) — so it needs no $p_d/p_s$ rescale.

### 7.2 What to do with the cuts of the other scenes: options

Scene $s$'s backward cut at phase $t$ is valid for its own
$V_s^{(t+1)}$ (Theorems O2, AP1).  The options below differ only in
what the other scenes' LPs do with it.  $N$ scenes; "rows" counts the
optimality-cut rows one iteration adds to one scene LP at one phase;
"LB above the optimum" means above the optimum of the persistent-path
process that the forward pass simulates.

| Option | Mechanism | Rows | Future-cost columns | Valid when | LB above the optimum? | External cuts on load |
|--------|-----------|------|---------------------|------------|-----------------------|-----------------------|
| (a) `none` | own cut on own α | 1 | 1 | always (Theorem N1) | no: LB $\le \sum_s p_s C_s^{\text{opt}}$ | origin scene only |
| (b) `one_phi` | own cut + the other scenes' cuts on the single α, scaled by $p_d/p_s$ | $N$ | 1 | iff A9 (Theorem OP1) | yes without A9 (Prop. OP2, measured below) | origin scene only; copies not rebuilt |
| (c) raw union | every cut on every scene's α, unscaled (removed `max`; PLP one-phi) | $N$ | 1 | iff A9 and equal $p_s$ (then = (b)) | yes without A9; with A9, a copy from $p_s > p_d$ over-tightens by $p_s/p_d$ | name rejected; files without a `scene` column load this way |
| (d) averaged cut | $\sum_s p_s$-average of the scenes' cuts on one α | 1 | 1 | for the expected value function only; on a scene's own α iff A9 | yes without A9 | not available |
| (d') `multicut` | cut of $S$ on $\varphi_S$ in every LP, objective averages the $\varphi_S$ | $N$ ($N{+}1$ on the owner, see (g)) | $N$ | always, for the stagewise-resampled process (Theorems M1/M4) | not above the resampled optimum; may be above the persistent one (Cor. M2) | broadcast rebuilt on reload |

Short justifications:

- **(a)** Every row comes from the scene's own subproblems.
- **(b)** Exact under A9 (Lemma EX1: $V_d = (p_d/p_s) V_s$).  Measured
  without A9 by the oracle test `test_cut_oracle_one_phi.cpp` ("invalid
  on different sample paths (measured)": three equiprobable scenes on
  different inflow paths, no apertures, forced past the start-up
  check): 50 invalid rows, largest overestimate 12.5 USD, LB
  20.33 USD against a true optimum of 13.17 USD.
- **(c)** Under A9 and A2 the copy asserts $p_s \bar V \le p_d \bar V$,
  true iff $p_s \le p_d$; for every pair that means equal
  probabilities, where (c) and (b) install the same rows.
- **(d)** Writing $a_s \le V_s = p_s \bar V_s$ for the folded cuts,
  $\sum_s a_s \le \sum_s p_s \bar V_s$: the average is a valid cut of
  the expected unfolded value function.  Scaled by $p_d$ onto scene
  $d$'s α it bounds $V_d$ only if $\sum_s p_s \bar V_s \le \bar V_d$,
  false in general (the wettest scene); under A9 it holds and is weaker
  than (b), an average instead of an envelope (Prop. OP3).  The removed
  `broadcast_mean` (alias `expected`) did not even install this
  average: it summed per-scene averages (§7 table).  The valid form of
  "expectation" is (d'): `multicut` keeps one column per source scene
  and averages in the objective, valid for any data at the price of
  $N$ columns and $N$ rows.
- **(e) max / pointwise envelope** is not a separate option: an LP with
  several rows on one α already takes their maximum.  "Max" is (b) or
  (c); what differs is which rows are installed and how they are scaled.
- **(f) clone to all with a probability rescale** (PLP-style) is
  exactly (b).  PLP itself does (c), which coincides because its
  simulations are equiprobable.
- **(g) selection / dominance filtering** sits on top of any option.
  Dropping a row removes one underestimator, so validity is never
  lost; only the bound is looser.  What exists:
  `SDDPCutManager::prune_inactive_cuts` (`source/sddp_cut_store.cpp`)
  deletes, every `cut_prune_interval` iterations, the cut rows of a
  cell above `max_cuts_per_phase` whose absolute dual is below
  `prune_dual_threshold` (smallest first).  Redundancy under
  `multicut`: the backward pass installs the owner's cut on the
  owner's LP (`add_cut_row`, `source/sddp_method_iteration.cpp`), and
  the broadcast in `share_cuts_for_phase`
  (`source/sddp_cut_sharing.cpp`) installs every cut on every LP,
  owner included, so each cut appears twice there: one redundant row
  per scene, phase and iteration, reported by the oracle's duplicate
  check, validity-neutral.  `one_phi` skips the owner (`src == dst`).

**External cuts.**  *PLP (CEN65 Fortran).*  `AddPlane` writes every
installed row once per destination LP to `plpplanos.csv`, record
`iter, isimul, ieta, nz, rowlb, rowub` with `isimul` the destination,
then the column indices, values and names (`addplane.f:47-48`).
`LoadPlanes` puts each row back into `lp(isimul, ieta)`, matching
columns by name (`addplane.f:113-171`); a file written in the default
mode names `varphiK`, a one-phi LP has only `varphi`, so loading
across modes stops with "nombre de col no encontrado"
(`addplane.f:142-147`).  Two filters apply: the `PlaneIterBeg..End`
window, and rows with `isimul` $\ne 1$ are skipped when `FSeparaLP` is
false (one LP shared by all simulations, `addplane.f:162-169`).  Save
and load are therefore symmetric within a mode.  Boundary cuts
(`plpplem*.dat`) are not: each carries a simulation index
(`PlaCFIndCol(IFila) = ISimul`, `leeplaem.f:221-227`).  The default
mode routes a cut to the terminal column `xvarphi<ISimul>`, present
in every LP and priced $1/\text{PXNCol}$ (`FSeparaX` is hard-wired
false, `defprbpd.f:735-800`); one-phi adds every boundary cut of every
simulation to the single `varphi` of every LP unless `FSeparaFCF`
(`defprbpd.f:1000-1014`), also in the stages where in-run cuts stay
per simulation (`FDepHidEta`, `plp-agrespd.f:75-95`).  So one-phi
prices the maximum over all simulations' cuts, the default mode the
average over simulations of each one's maximum: the same boundary file
gives a higher terminal cost (and lower bound) under one-phi.  No
probability rescale exists anywhere in PLP.

*gtopt `one_phi`.*  (i) The copies are rows on the LP and in the
low-memory replay buffer (`add_rows` + `record_cut_row` in
`share_cuts_for_phase`), never `store_cut`, so a saved cut file holds
origin cuts only.  `load_cuts_parquet` (`source/sddp_cut_parquet.cpp`)
rebuilds the broadcast for `multicut` / `markov` only: a reload under
`one_phi` restores each scene's own cuts but not the copies, which is
valid and looser until the next backward pass.  (ii) Boundary cuts
follow `boundary_cuts_mode` and the FutureCost `sharing`, independently
of `cut_sharing_mode`; the start-up check runs before they are loaded
(it warns), so A9 (iv), $F_s = p_s \bar F$, is assumed.  Boundary rows
are raw (no $p_s$) on a terminal α priced $1$ (`load_boundary_cuts_csv`,
`source/sddp_boundary_cuts.cpp`).  Per mode: no file or `noload`,
$F_s = 0$: holds.  `combined`, $F_s = \Phi$ for every scene: holds iff
the probabilities are equal.  `separated`, $F_s$ = maximum of the cuts
tagged with scene $s$: holds only if the data make these functions
proportional to $p_s$; not by construction, and false for the usual
one-FCF-per-hydrology export.  `phi_expectation`,
$F_s = p_s \frac{1}{\text{NVarPhi}} \sum_j \Phi_j$ (columns priced
$p_s/\text{NVarPhi}$, `alpha_col_weights`): holds by construction.
Terminal `sharing = multicut`, $F_s = p_s \sum_r \Phi_r$: holds by
construction; no check rejecting it together with `one_phi` was found,
but no test covers the pair.  (iii) Cascade-inherited and hot-start
cuts are origin cuts keyed by (scene, phase) and are installed on
their own scene only, except files without a `scene` column, which the
loader installs unscaled on every scene (option (c)).

**Recommendation for the owner to decide** (ordered by what is
proven).  1. Default stays `none`: always valid.  2. `multicut` when a
bound on the resampled process is acceptable.  3. `one_phi` only on
cases that pass the start-up check and whose boundary cuts satisfy
A9 (iv), ideally run once with `cut_audit_oracle = sample`.  4. Never
(c) or (d) on one α.  Open items: boundary cuts not covered by the
check; reload not rebuilding the `one_phi` copies.

One phi against averaging, sharing without the per-phase barrier,
dropped apertures and CVaR, theorem by theorem:
[sddp-cut-sharing.md](sddp-cut-sharing.md).

---

## 8. Multicut: the Resampled-Process Theorem

Architecture (verified against
`sddp_method_alpha.cpp:136-265`,
`sddp_method_iteration.cpp:593-631`,
`sddp_cut_sharing.cpp:235-342`):

- every scene-LP at phase $t$ carries $\varphi_0..\varphi_{N-1}$, each
  priced $w_r = p_s$ — the normalized probability of the scene owning
  the LP, uniform across the $N$ columns (`alpha_unit_cost`,
  Prop. M4 below; $= 1/N$ under uniform probabilities, which was the
  only pricing before 2026-07-08);
- scene-$S$'s backward cut (Theorem O1, built from scene-$S$'s
  phase-$(t{+}1)$ LP with $z^\*$ = **full** objective including its
  own $p_S \sum_r \varphi_r$ term) lands on $\varphi_S$ at phase $t$
  and is broadcast to $\varphi_S$ in *every* scene-LP;
- PLP parity: `plp-agrespd.f:94` source indexing, `defprbpd.f:812-818`
  pricing `(ScalePhi/ScaleObj)/NVarPhi` — identical to GTOpt under
  uniform probabilities.  (PLP leaves $\varphi$ free, $\pm\infty$;
  GTOpt adds the §10 floors.)

The scene-LP recursion is therefore, with cuts converging to their
envelopes,

```math
V_s^{(t)}(x) \;=\; \min_u\Big[\, p_s\, c_s(u)
  \;+\; p_s \textstyle\sum_r \varphi_r \,\Big],
\qquad \varphi_r \approx V_r^{(t+1)}(x') .
```

Theorems M1 and M3 below analyse the **historical** uniform $1/N$
pricing (they motivated the M4 fix and remain the record of why);
Prop. M4 states the pricing now implemented.

**Theorem M1 (uniform probabilities).**  *Let $p_s = 1/N$ for all
$s$.  Substitute $\tilde V_s := V_s / p_s = N V_s$.  Then*

```math
\tilde V_s^{(t)}(x) \;=\; \min_u\Big[\, c_s(u) +
  \tfrac1N \textstyle\sum_r \tilde V_r^{(t+1)}(x') \Big]
  \;=\; \min_u\Big[\, c_s(u) + \mathbb E_{r \sim \mathrm{Unif}}
  \tilde V_r^{(t+1)}(x') \Big],
```

*which is exactly the Bellman recursion of the **stagewise-independent
resampled process**: scene data redrawn uniformly at every phase
boundary.  Consequently the multicut LB
$\sum_s V_s^{(0)} = \frac1N\sum_s \tilde V_s^{(0)}$ is a valid lower
bound on the optimal expected cost of that resampled process (with
the phase-0 scene drawn uniformly), degraded only by the ε-tolerances
of §4 and the finiteness of the cut collection.*

*Proof.*  Direct substitution; each $\varphi_r$ is bounded by cuts
that underestimate $V_r^{(t+1)}$ (Theorem O2, induction), and the
Bellman operator is monotone, so LP values underestimate the
resampled-process value functions phase by phase.
$\qquad\blacksquare$

**Corollary M2 (process mismatch, not a cut bug).**  *The forward UB
simulates **persistent** per-scene paths (no resampling).  The
resampled-process optimum and the persistent-process optimum are not
ordered in general for heterogeneous scenes.  Hence LB > UB under
multicut on heterogeneous scenes does not indicate cut invalidity —
the two bounds refer to different stochastic processes.  (Under the M4
pricing this holds for any probability vector, with the resampling
measure $q_r = p_r$.)  The WARN-only pin on the heterogeneous multicut test is
therefore permanent; the correct strict test compares the multicut LB
against the extensive form of the resampled process — what the cut
oracle of §14 does (`test_cut_oracle_persistence.cpp`).*

> **Remark (forward resampling, 2026-07-08).**  The
> `forward_sampling_mode = resampled` option makes the forward pass
> simulate the resampled process itself: at every phase boundary the
> scene-driver re-draws a realization with probability $p_r$
> (deterministic in (iteration, scene, phase)) and pins the drawn
> scene's stochastic bounds onto the phase LP via the per-element
> `update_aperture` machinery (column-bound pins; the AR equality-row
> RHS under `Flow.inflow_model`, replay-covered via `pending_rhs`).  The forward
> UB then estimates the SAME
> $q_r = p_r$ process the multicut LB certifies, dissolving the
> Corollary-M2 mismatch by construction.  Default `persistent` is
> byte-identical to the historical forward pass.
>
> **Cut routing under resampling (#1113, 2026-12-14).**  The
> pure-Benders backward pass of driver $s$ re-solves the target phase at
> the forward trial state.  If the forward pass drew realization
> $r \ne s$ there, a cut built at $r$'s data is a cut of
> $p_s \tilde V_r$, not of $p_s \tilde V_s$.  Up to 2026-12-13 it was
> installed on the driver's own column ($\varphi_s$, or the single α),
> which over-tightens: on the eflow Latin-square case without apertures
> (`cases/hydro_thermal_eflow`, tree value 11.722) the LB reached 20.78
> under `multicut` and 21.33 under `none` / `exchangeable`.  Now
> (`resampled_cut_route`):
>
> - `multicut`: two cuts.  One is built at $r$ and installed on
>   $\varphi_r$, with the intercept and state coefficients scaled by
>   $p_r / p_s$: scene $s$'s LP folds $p_s$ into its costs, so at $r$'s
>   data it returns $p_s \tilde V_r$, and the rescale makes the cut
>   bound $p_r \tilde V_r$ — the quantity $\varphi_r$ carries (Prop. M4:
>   $\varphi_r$ is cut on scene $r$'s $p_r$-folded LP and priced $p_s$
>   in scene $s$'s LP, so
>   $p_s \sum_r \varphi_r = p_s \sum_r p_r \tilde V_r$).  The other is built at the driver's own data and installed on
>   $\varphi_s$, exactly the cut the persistent forward pass gives that
>   cell, so on identical scenes the resampled run keeps the persistent
>   bounds.  Every $\varphi_r$ then receives cuts at the trial states of
>   every driver, which the bound of the resampled process needs to
>   reach its value: a column cut only at its own scene's trial states
>   stays loose at the states the other scenes visit (below).
> - every other mode: the target is re-solved at the driver's own data
>   at the same trial state (the draw only moves the trial state); the
>   cut is dropped when that re-solve does not run
>   (`backward_resolve_target = false`) or is not optimal.
>
> The rule behind both: the cached cut data of a cell belong to ONE
> realization (the forward draw, or the last successful re-solve), and a
> cut is built only from data of the realization of its column.  Under
> `multicut` the own-data cut runs first; when its re-solve succeeded the
> cache holds $s$'s data, so the drawn cut on $\varphi_r$ needs its own
> successful re-solve at $r$ or is dropped (2026-12-16; before, a failed
> drawn re-solve put $s$'s data on $\varphi_r$).  Dropped cuts are counted
> per iteration (`foreign_cuts_dropped`); with
> `backward_resolve_target = false` about $(N-1)/N$ of the cells lose
> their cut, which the solver warns about at start-up.
>
> The aperture backward pass is unaffected: its expected cut comes from
> the aperture data, which overwrite the drawn bounds.  Its fallback cut
> (bcut) of a drawn cell follows the same rule: re-solved at the scene's
> own data, or dropped.  The re-draw rewrites the inflows and profiles
> only (`update_aperture`); other scenario data (generation cost, DLR
> weather) keep the solving scene's values, and the solver warns when
> the scenes differ there.
>
> **Coverage of $\varphi_r$ under the aperture backward pass.**  With
> apertures the cut of driver $s$ still bounds $\varphi_s$, built at
> $s$'s trial states only.  The phase-0 trial state of $s$ depends on
> $s$'s own first-phase data (never re-drawn), so $\varphi_r$ is never
> cut at the first-phase states of the other scenes, and the LB can
> stay below the value of the resampled process although every cut is
> valid — the eflow cases with `multicut` stop at 11.648148 instead of
> 11.722222 (#1113).  When the scenes face the same future
> (the exchangeability check), `cut_sharing_mode = exchangeable` shares
> the cuts and reaches 11.722222.

**Theorem M3 (non-uniform probabilities under the historical $1/N$
pricing — unsound; superseded by M4).**  *For general $p_s$, with every
$\varphi_r$ priced $1/N$, the substitution gives*

```math
\tilde V_s^{(t)}(x) = \min_u\Big[\, c_s(u) +
  \tfrac{1}{N p_s} \textstyle\sum_r p_r\, \tilde V_r^{(t+1)}(x')
  \Big].
```

*The future term carries weight
$\frac{1}{Np_s}\sum_r p_r = \frac{1}{N p_s}$, which exceeds 1 whenever
$p_s < 1/N$.  The recursion is then
the Bellman operator of no proper stochastic process (transition
weights fail to sum to 1), and the fixed point can exceed every
process value; the resulting LB can overshoot the true optimum of both
the persistent and any resampled process.  Multicut with non-uniform
scene probabilities was therefore **not certified** under the $1/N$
pricing.  This configuration was demonstrated by the identical-dynamics
0.6/0.4 oracle case in `test_sddp_cut_oracle.cpp` (pre-fix, the
low-probability scene's non-terminal cuts overshot their
$p_s$-folded persistent tail — resampled ≡ persistent there, so the
tail oracle is exact) and is fixed by the M4 pricing below.*

**Proposition M4 (corrected pricing — IMPLEMENTED 2026-07-08).**
*Price every $\varphi_r$ in scene-$s$'s LP at $w_r = p_s$ (the
normalized probability of the scene owning the LP, uniform across the
$N$ columns).  Then*

```math
\tilde V_s^{(t)}(x) = \min_u\Big[\, c_s(u) +
  \textstyle\sum_r p_r\, \tilde V_r^{(t+1)}(x') \Big],
```

*the Bellman recursion of the process resampled with measure
$q_r = p_r$; the LB $\sum_s V_s^{(0)} = \sum_s p_s \tilde V_s^{(0)}$
is valid for that process with the phase-0 scene drawn from $p$.
Under uniform probabilities $w_r = p_s = 1/N$ reproduces the current
pricing.*

*Derivation.*  With pricing $w_r$ and
$\varphi_r \approx V_r^{(t+1)} = p_r \tilde V_r^{(t+1)}$, the future term is
$\sum_r w_r p_r \tilde V_r^{(t+1)}$; dividing the LP by $p_s$ requires
$w_r p_r / p_s = q_r$.  Choosing $q_r = p_r$ forces $w_r = p_s$.
$\qquad\blacksquare$

> **Implementation status (2026-07-08)**: M4 shipped in commit
> `feat(sddp): M4 multicut pricing — price every varphi_r at w_r = p_s`
> on `agent-a/sddp-stochastic`.  The pricing rule lives in ONE named
> free function — `alpha_unit_cost` (`sddp_types.hpp` /
> `sddp_method_alpha.cpp`) — consumed by `register_alpha_variables` for
> both the intermediate-phase (`CutSharingMode::multicut`) and terminal
> (`BoundaryCutSharingMode::multicut`) α columns; probabilities are
> normalized over scenes with a $\Sigma p > 0$ guard (fallback: uniform
> $1/N$).  The mandated failing-then-passing gate is the
> identical-dynamics 0.6/0.4 oracle case in
> `test_sddp_cut_oracle.cpp`, which fails under the $1/N$ pricing and
> passes strictly under M4.  The `initialize_solver` runtime WARN for
> non-uniform multicut was replaced by an INFO documenting the M4
> measure and the Corollary-M2 process mismatch.
>
> **Mean-shift interaction (open, §13 item)**: Lemma B1's terminal-
> multicut argument (§9) uses the fact that the future term
> $\sum_r w \varphi_r$ drops by exactly $\bar c$ when every cut is
> shifted by $\bar c$ — true when $w N = 1$, i.e. under uniform
> probabilities.  Under M4 with non-uniform probabilities the drop is
> $p_s N \bar c \ne \bar c$, so the FutureCost `mean_shift` opt-in
> combined with terminal multicut and non-uniform probabilities is not
> exactly restituted.  Follow-up: scale the restitution by $p_s N$ (or
> gate the combination).

**UB strip (defect — FIXED 2026-07-08).**  The forward-pass opex strip
in `sddp_forward_pass.cpp` used to remove only $\varphi_0$ at full
weight from the realised opex, while under multicut the objective's
future term is $w \sum_s \varphi_s$ with the M4 weight $w = p_s$
(historically $1/N$).  The two coincide only while all $\varphi_s$
carry equal value — true on iteration 0 (all bootstrap-pinned $[0,0]$)
and, by symmetry, on identical scenes with uniform probabilities —
but with non-uniform probabilities $\varphi_r \approx p_r \tilde V$
differ per column even on identical dynamics, and the strip biased
`forward_objective`, the UB, and the reported gap by
$(w\sum_s \varphi_s - \varphi_0)\cdot \text{scale\_alpha}$ per cell
(either sign).  Confirmed via the offset-0 semantics of
`find_alpha_state_var` (`sddp_method.cpp:57-74`).  The fix strips
$`w \sum_s \varphi_s\,\text{scale_alpha}`$ by enumerating the cell's α
registry (same contiguous-uid walk as `alpha_cols_on_cell`) and reading
the weight from the SAME shared `alpha_unit_cost` helper that priced
the columns, so pricing and strip can never diverge again.  Single-α
modes take the $w = 1$, one-column path — byte-identical to the legacy
strip.  Regression gate: the identical-dynamics UB-parity test in
`test_sddp_bounds_sanity.cpp` (multicut UB ≡ none UB per iteration
from iteration 2 on; the 0.6/0.4 split fails under the varphi_0-only
strip and passes under the weighted sum).

---

## 9. Terminal α, Boundary Cuts, and the α-Rebase

**Terminal α.**  With no boundary data, the terminal α stays pinned
$[0,0]$: the model *defines* the post-horizon cost as zero.  With
boundary cuts (`load_boundary_cuts_csv`,
`sddp_boundary_cuts.cpp:42+`), rows

```math
\alpha \;+\; \sum_i (-\gamma_i\, d)\, x_i \;\ge\; \rho\, d,
\qquad d = \texttt{bc_discount},
```

encode the supplied terminal FCF's supports, scaled by the boundary
discount.  Their validity is **assumption A5**: the CSV rows are
supports of a convex terminal value function (they originate from
PLP's `planos` data, which is such an FCF by construction).  Scaling
both $\rho$ and $\gamma$ by $d$ encodes the discounted FCF
$d \cdot \Phi(x)$ — consistent as long as the same discounting convention is
used in the UB accounting (it is: under every mode except
`phi_expectation` below, the UB never adds a terminal term and the LB
carries it through α; under `phi_expectation` **both** bounds carry
the same discounted term).

**Several scenarios in one scene.**  The terminal FCF is a function of
ONE end state, so a scene with $K > 1$ scenarios carries $K$ sets of
terminal α columns, and every row above is installed once per scenario on
that scenario's α and state columns.  The scenario probability $p_k$ is on
the cut when the column price is 1, and on the price under
`phi_expectation` and multicut over several scenes.  At the earlier phases
one α per scene is enough: the backward pass builds its cuts over the state
columns of all the scenarios.  Two limits: the aperture pass redraws only
the first scenario of a scene (an error with boundary cuts, a warning
without them), and an SDDP cut file names no scenario, so loading one into
such a scene (hot start, cascade inheritance) is an error.

Terminal α under `boundary_cut_sharing = multicut` routes each
scenario's cuts to its own terminal $\varphi_s$
(`sddp_boundary_cuts.cpp:540-575`) — same semantics as §8 at the
horizon.

<!-- markdownlint-disable MD013 -->
**FutureCost `mode = phi_expectation` (PLP-literal terminal FCF,
2026-07-12).**  PLP's last-stage LP carries `NVarPhi` φ columns — one
per *plane hydrology* $j$ of `plpplem2.dat` (`leeplaem.f`), each priced
$1/\text{NVarPhi}$ (`PlaCFFO`, `defprbpd.f`), each bounded below by the
cuts of ITS hydrology only.  The terminal FCF is therefore the
**expectation over plane hydrologies of per-hydrology maxima**,
$\Phi(x) = \frac{1}{\text{NVarPhi}} \sum_j \max_{c \in j} (\rho_c + \langle \gamma_c, x\rangle)$
— independent of the run's
scene count.  GTOpt replicates this verbatim:
<!-- markdownlint-enable MD013 -->

- the CSV `scene` column is read as the plane index $j$ (NOT a GTOpt
  scene UID); `register_alpha_variables` lays down NVarPhi terminal
  $\varphi_j$ columns in EVERY scene-LP
  (uid $= \texttt{sddp\_alpha\_uid} + \text{rank}(j)$, ranks from the
  sorted distinct `scene` values — `boundary_cut_scene_count` pre-scan
  and the loader's `plane_rank` map read the same file);
- each $\varphi_j$ is priced $w_j = p_s/\text{NVarPhi}$ through the
  same `alpha_col_weights` accessor as the M4 pricing.  The cuts are
  installed at **full magnitude** (RAW CSV, no $1/\text{NVarPhi}$
  pre-division, no $p_s$ folding), so the probability composition rides
  entirely on the column price and composes exactly once: the folded
  future term is $`\sum_j w_j \varphi_j = p_s\, \mathbb E_j[\Phi_j(x)]`$
  — the M4 discipline (§8) with the cut-side folding moved to the
  column side;
- **UB contract change**: the forward pass does NOT strip the terminal
  $\varphi$ term (`sddp_forward_pass.cpp`, `phi_terminal` branch), so
  the scene UB carries $`p_s\,\mathbb E_j[\Phi_j(V_{\text{end}})]`$ at
  the *realized* terminal volumes — exactly PLP's `ZSPF` accounting
  (`getprim.f`: `ZSPFAdd` keeps the full last-stage $Z$, terminal
  $\Phi$ included).  The LB carries the same term through the α
  recursion, so UB and LB refer to the same objective and the gap is
  meaningful.  Intermediate phases strip normally;
- the α-rebase is force-disabled (Lemma B1's restitution closes only
  for a single column priced $1.0$: with $N$ columns priced
  $p_s/N$ a uniform shift $\bar c$ drops the future term by
  $p_s \bar c \ne \bar c$ — the same failure family as the M4 caveat
  below), `single_cut_equality` never fires (each $\varphi_j$ is the
  max of its plane's `≥` supports, PLP leaves φ free), and
  `boundary_cut_sharing = multicut` is rejected up front (the terminal
  layout is the plane-keyed one).

Validity: each $\varphi_j$'s cuts are supports of hydrology-$j$'s
convex FCF (A5), and the $w_j$-priced sum is a convex combination of
those value functions — Theorem O2's induction goes through with
$\Phi = \mathbb E_j[\Phi_j]$ as the terminal condition.  The
`combined` broadcast, by contrast, bounds ONE α by the max over ALL
hydrologies' (pre-divided) supports — the *upper envelope of scaled
supports* instead of the *mean of per-hydrology maxima* — which
under-represents the terminal value by up to
$\approx \text{NVarPhi}\times$ when the per-hydrology FCFs are
comparable in size (the 2026-07 cost-gap audit measured 0.94e9 vs
PLP's 2.02e9 on the 2-year parity case).

**Reported gap with boundary cuts.**  Because the UB strips the
terminal α and (with the rebase below) carries $\bar c$ through the
first-phase objective offset, a converged run reports exactly

$$
\text{LB} - \text{UB} = \Phi(v_T^\star) - \bar c ,
$$

so LB > UB is the expected reading whenever the terminal FCF at the
final volumes exceeds $\bar c$ — also for exact, self-generated
boundary cuts.  It is a property of the cuts and of this accounting,
identical under every equilibration (pinned by
`test_sddp_cut_exactness.cpp`, "boundary cuts from the same system" /
"foreign overshooting boundary cuts").

**Terminal α ≥ 0 floor** (`sddp_method_alpha.cpp:277-297`): valid iff
stage costs are non-negative (assumption A2).  Deliberately violated
by design features: the *user* α is released to go negative
(`sddp_method_alpha.cpp:108-114`), and mean-shifted boundary cuts make
negative α legitimate — under A2's failure the 0-floor becomes an
over-tightening; see also the §10 fallback caveat.

**α-rebase (mean shift)** (`sddp_boundary_cuts.cpp:664-1000`,
opt-in FutureCost `mean_shift`):

**Lemma B1.**  *Subtracting a per-scene constant $\bar c$ from every
boundary-cut RHS and adding $\bar c$, times the prices of the shifted α
columns, to the scene's first-phase master LP native objective offset
(`add_obj_constant`) is an exact change of
variables $\alpha' = \alpha - \bar c$: every LP optimum, dual, and the
reported LB/UB are unchanged.*

*Proof.*  In each terminal LP, the feasible set of $(\alpha', x)$ is
the $\bar c$-translate of that of $(\alpha, x)$.  With single-α priced
$1.0$ the objective drops by exactly $\bar c$.  In general it drops by
$\bar c$ times the prices of the shifted columns: under terminal multicut
each $\varphi_r$ is priced $p_s$ and only the $M \le N$ columns of the
source scenes that have cuts are shifted (the others stay at $0$), so the
drop is $p_s M \bar c$; under `phi_expectation` it is $p_s \bar c$.
The loader returns that amount (`terminal_shift_weight`,
`CutLoadResult::alpha_restitution_per_scene`) and it is the constant that
is added.  Restoring it via the native offset makes `get_obj_value()`
algebraically identical.  `compute_iteration_bounds` reads the master
objective directly and adds nothing (
`sddp_method_iteration.cpp:1833-1837`) — no double count.
$\qquad\blacksquare$

The per-scene $\bar c$ is surfaced as the `FutureCost/rebase` output
stream (`future_cost_lp.cpp:149-156`) so `alpha + rebase` reconstructs
the un-rebased FCF.

---

## 10. α Floors and Ceilings

`apply_alpha_floor` (`sddp_method_alpha.cpp:421-640`) pins each
$\varphi$'s column bounds from the cuts that reference it.  For a cut
$\alpha + \sum_j \tilde g_j x_j \ge b$ (so $\tilde g_j = -g_j$) and the
physical state box $[x_j^{\min}, x_j^{\max}]$:

```math
\text{floor}_k = b_k - \sum_j \max(g_j x_j^{\min},\, g_j x_j^{\max}),
\qquad
\text{ceil}_k = b_k - \sum_j \min(g_j x_j^{\min},\, g_j x_j^{\max}).
```

**Proposition F1 (floor).**  *Each installed cut $k$ implies
$\alpha \ge \text{floor}_k$ at every box-feasible state; hence pinning
the column lower bound at any value $\le \max_k \text{floor}_k$ leaves
the LP optimum unchanged.  The code pins at $\min_k \text{floor}_k$
(over cuts with bounded box-suprema) — weaker than the admissible
$\max_k$, hence safe.*  (The accumulator variable is named
`tightest_floor_phys` but accumulates the loosest — naming only.)

*Proof.*  Within the box, $\sum_j g_j x_j \le \sum_j \max(\cdot)$, so
the cut row forces $\alpha \ge b_k - \sum_j\max(\cdot)$.  A column
bound implied by existing rows never cuts feasible points.
$\qquad\blacksquare$

**Install order.**  The floor is derived from `active_cuts()`, so every
install site (`add_cut_row`, cut sharing, Parquet reload, aperture dual
install) records the row first and floors α afterwards.  Before
2026-11-22 the order was reversed: a cell's first cut was floored from
an empty cut set (the zero fallback below), so with negative
cost-to-go (negative-cost units, rebased FCFs) LB stayed above the
optimum for one extra iteration.  The bootstrap pin $\alpha = 0$ of
iteration 0 itself is still assumption A2.  The accidental first-cut
$\alpha \ge 0$ also steered the trial trajectory of non-negative-cost
models; those should state A2 explicitly with `sddp_options.alpha_min = 0`
(the SDDP.jl `lower_bound = 0` analogue, as the A1 literature benchmark
now does).

**Pinned state columns.**  The box in F1 is the state variable's own
box, not the column's current LP bounds.  A column pinned by an
incoming state link (a dependent of phase $p-1$) carries the forward
trial value $[\hat x, \hat x]$ as bounds, and a floor computed from
those bounds is the cut's value at $\hat x$.  It does not hold at the
next trial, so it can push LB above the optimum.  Hydro cuts never
reference a pinned column, since they are written on `efin` and the
dependent is `sini`.  An implicit cross-phase state such as a `global`
`DecisionVariable` uses one column per phase as both the dependent of
$p-1$ and the source of $p+1$, so its cuts do.  `apply_alpha_floor`
therefore treats every dependent column of the previous phase's state
variables as unbounded: such a cut contributes no floor.  Before this
fix, the 3-phase global-DV test converged to LB = UB = 1990 against a
1980 optimum.

**Caveat (zero fallback).**  When *no* referencing cut yields a
bounded box-floor, the code writes floor $= 0.0$
(`sddp_method_alpha.cpp:568, 622-628`) — this is *not* implied by the
rows and is valid only under A2/A5-style non-negativity of the true
cost-to-go.  With a rebased FCF (negative legitimate α) and unbounded
coupled columns, it can cut the optimum.  Ledger C7; candidate
follow-up fix.

**Proposition F2 (ceiling, `bound_above`).**  *Suppose α appears only
in $\ge$-cut rows and in the objective with a positive price, and the
LP optimum $x^\*$ lies in the state box.  Then
$\alpha^\* \le \max_k \text{ceil}_k$, so pinning the column upper
bound there never cuts the optimum.*

*Proof.*  At a minimum with positive α price, α sits on its highest
binding cut $k^\*$:

$$
\alpha^\* = b_{k^\*} + \sum_j g_j x_j^\* \le b_{k^\*} - \sum_j \min
(g_j x_j^{\min}, g_j x_j^{\max}) = \text{ceil}_{k^\*} \le \max_k
\text{ceil}_k. \qquad\blacksquare
$$

Floors are recomputed per-$\varphi$ from that column's own cuts
(`:485-496`) — a scenario-$s$ cut never floors $\varphi_d$, matching
the §8 routing.

---

## 11. Feasibility Cuts

### 11.1 Aggregated form

`build_feasibility_cut_physical` (`benders_cut.cpp:312-471`): after
the elastic (Chinneck Phase-1) solve — objective zeroed, slacks
$s^+, s^-$ priced on the fixing rows $dep + s^+ - s^- = \hat v$ — the
cut is

```math
\sum_i \pi_i\, x_i \;\ge\; \sum_i \pi_i\,
\mathrm{clamp}\big(\hat v_i + \delta_i,\; [x_i^{\min}, x_i^{\max}]\big),
\qquad \pi_i = -\text{dual}_i,\;\;
\delta_i = s^-_i - s^+_i \text{ (rescaled)} .
```

**Theorem FC1.**  *Let $\mu(\hat v) > 0$ be the elastic optimum
(minimum total slack penalty) and $\pi$ the fixing-row duals.  Every
master state $x$ whose subproblem is feasible satisfies the exact
Benders feasibility cut
$\sum_i \pi_i x_i \ge \sum_i \pi_i \hat v_i + \mu(\hat v)$.
The code's RHS $\sum_i \pi_i(\hat v_i + \delta_i)$ equals the exact RHS
whenever each activated slack's dual sits at its penalty bound
(complementarity at a vertex optimum — guaranteed by the crossover
requirement on the elastic solve), and the per-link clamp only ever
*weakens* the RHS in the reachable sign configurations ($\pi_i > 0$
with $\hat v_i + \delta_i > x_i^{\max}$; symmetric for $\pi_i < 0$),
preserving validity.*

*Proof sketch.*  Convexity of $\mu$ and the subgradient property of
row duals give
$0 = \mu(x) \ge \mu(\hat v) + \sum_i \text{dual}_i (x_i - \hat v_i)$
for feasible $x$, which rearranges to
the exact cut.  At a vertex optimum with active slacks nonbasic at
bound, $\mu(\hat v) = \sum_i \pi_i \delta_i$ by complementary
slackness.  Clamping moves each RHS contribution toward the box, i.e.
downward for $\pi_i > 0$ clamping from above (and analogously),
weakening the inequality.  The unreachable direction
($\pi_i > 0$, $\hat v_i + \delta_i < x_i^{\min}$) would tighten; it
requires the clone to have *lowered* dep while its dual asks for more
— excluded at a complementary vertex.  A fully rigorous case analysis
belongs to the oracle harness's randomized checks.
$\qquad\blacksquare$

**States the clone keeps fixed.**  A state registered with
`elastic_relax = false` (capacost, coarse DecisionVariable, AR inflow
lag, `attr_prev`, EmissionZone, AllowancePool) has no slack: its dependent
column stays at $lo = hi = \hat v_i$.  $\mu$ is a function of that trial
too, with partial subgradient $rc_i$, the reduced cost of the fixed
column.  FC1 then reads, with $R$ the relaxed and $F$ the fixed states,

```math
\sum_{i \in R} \pi_i x_i - \sum_{i \in F} rc_i\, x_i \;\ge\;
\sum_{i \in R} \pi_i \hat v_i - \sum_{i \in F} rc_i\, \hat v_i
+ \mu(\hat v) ,
```

by the same convexity argument in the joint variable $(x_R, x_F)$.
Leaving the $F$ terms out proves the row only on the slice
$x_F = \hat v_F$ and removes feasible states elsewhere.  All builders take
the terms from `pinned_link_terms`; physical reduced costs
(`get_col_cost()`) are already per physical state unit, so only $\kappa$
is divided out.

Filters on this path: non-finite duals skipped;
$|\pi| < \varepsilon$ dropped (Theorem-O3-style bound); the PLP-parity
$|\delta|$-relative drop (`:392-394`); RHS bump **disabled**
(`kFactEps = 0.0`, `:467`) — the aggregated cut is *not* deliberately
over-tightened.

### 11.2 Per-link form (`build_multi_cuts`)

`benders_cut.cpp:1170-1578` mirrors PLP `plp-agrespd.f::AgrElastici`:
one single-variable cut
$`\pi_i\, x_i \ge \pi_i\, (\text{clone dep value})_i`$ per relaxed link.

**Example FC2 (over-cut by substitution).**  Two reservoirs $A, B$
feed one deficit; the subproblem is feasible iff $x_A + x_B \ge R$.
At $\hat v = (0, 0)$ the elastic optimum picks one mix, say
$(a^\*, b^\*)$ with $a^\* + b^\* = R$, and (with equal penalties)
$\pi_A = \pi_B = \pi > 0$.  The aggregated cut asserts
$\pi x_A + \pi x_B \ge \pi R$ — exact.  The per-link cuts assert
$x_A \ge a^\*$ **and** $x_B \ge b^\*$, which excludes the feasible
master point $(R, 0)$: **over-cut** whenever the relaxed links are
substitutable in the failed constraint set.

**Separability condition.**  Per-link cuts are exact when the
infeasibility decomposes per link: the failed constraints partition
into groups each involving a single relaxed link (e.g. each
reservoir's own balance is independently infeasible).  Then each
$\pi_i x_i \ge \pi_i d_i$ is the aggregated cut of its own group.
Cross-link substitutability (shared deficit rows, cascade
downstream coupling) breaks exactness.

**Statement.**  Per-link feasibility cuts are **heuristic separators**,
not certified cuts: in addition to Example FC2, the escalating outward
perturbation `kFactEps` $`= 0.01\,\varepsilon\,\text{niter}`$
(`:1225`) *deliberately* over-tightens to escape cycling, with error
growing linearly in the repeat count.  Guards that bound the damage:
the BoxEdgeStats family-drop, the per-cut saturation drop
(`:1511-1516`), and the $|\pi| < \varepsilon$ drop.  The theorem-level
guarantee is therefore: per-link cuts never *mislabel* a
subproblem-feasible trial point as requiring more state than the
aggregated cut plus the quantified perturbations — i.e. they are
sound only up to (a) substitutability over-cuts and (b) the
$k$FactEps schedule.  When $\mu$ depends on a fixed state
($rc_i \ne 0$, $i \in F$) no per-link cut is emitted and the aggregated
form is used.  Runs where exactness matters should use the
aggregated form (`multi_cut` off) — this is the configuration the
oracle harness certifies.

---

## 12. Persistence: Save, Reload, Recover, Cascade Inheritance

**Physical round-trip.**  `StoredCut` holds the pre-compose *physical*
row (`sddp_cut_store.hpp:97-117`); `save_cuts_parquet` writes RHS +
typed `(cls, var, uid, val)` coefficients as-is
(`sddp_cut_parquet.cpp:166-364`).  The `scale_objective` schema
metadata (`:119-126`) is **provenance-only** — never read at load.
This is correct by design: on reload, `add_row`'s compose path (§2)
re-applies whatever scaling the *reloading* run uses, so cuts survive
a change of `scale_objective`, `scale_alpha` (via the α column's own
`col_scale`), and equilibration method (Lemma S1).

**Name-based coefficient resolution.**  Coefficients rebind by
`(class, var, uid)` against the destination's state-variable registry
(`:872-902`).  A multi-stage phase registers one `efin` per stage under
the same identity; `find_phase_state_col` picks the **last** stage's —
the phase state the cut was written on.  (Before 2026-11-22 the first
registry match, i.e. the first stage's end volume, was taken, both
here and in `load_boundary_cuts_csv`: reloaded cuts and terminal FCFs on
multi-stage phases — always the case for the monolithic single-phase LP
— priced the wrong column.)  Precondition A6: the registry must contain
every saved identity; misses are dropped with a WARN and *unbounded*
one-sided error (§4).  The oracle harness should include a
same-universe-reload invariance test.

**Multicut broadcast reconstruction** (fix `9300306da`;
`sddp_cut_parquet.cpp:669-695, 1013-1020, 1096-1119`): saves are
origin-only; the loader re-installs each inherited optimality cut on
its $\varphi_S$ in every non-origin scene-LP (install + replay buffer,
never stored).  This exactly reproduces the in-run
`share_cuts_for_phase` state, so Theorems M1/M3 apply unchanged to
reloaded cut sets.  Feasibility cuts are per-scene and not broadcast —
correct, they are scene-local statements.

**De-dup and identity.**  Loaded rows dedup on the full 5-tuple
`(type, scene_uid, phase_uid, iteration, extra)` (`:697-706`);
`bound_alpha_for_cut` releases exactly the referenced $\varphi$; the
`cut_store` mirror keeps `forget_first_cuts` consistent
(`:1034-1042`).  These are bookkeeping invariants (no validity
content) but they gate the *replayability* of everything above under
`low_memory = compress`.

**Legacy files** (no `scene` column) broadcast every cut to every
scene as origin (`:1021-1028`) — for heterogeneous scenes this
*persists* what the in-run path deliberately never stores.  Compat
caveat A8; regenerate cut files with a current build for certified
runs.

**Cascade inheritance.**  A level-$k{+}1$ run loading level-$k$ cuts
is a reload with a (possibly) different phase/scene universe; validity
is inherited per Theorem O2 + A6, degraded by the §4 reload filters.
The `cut_coeff_eps` reload filter is *relative* while the emit filter
is absolute — the tolerances compound across level transitions
(ledger §2, E1+E3).

---

## 13. Assumption Registry and Open Defects

Assumptions the theorems rely on (violations void the affected
statements):

| # | Assumption | Where it bites |
|---|------------|----------------|
| A1 | LP subproblems solved to optimality; vertex duals (crossover) on elastic solves | O1, FC1 |
| A2 | Stage costs non-negative | terminal α ≥ 0, §10 zero fallback, N1's infeasible-scene term |
| A3 | ~~Uniform scene probabilities~~ **RETIRED 2026-07-08** — the M4 pricing (`alpha_unit_cost`, $w_r = p_s$) certifies the multicut LB for the $q_r = p_r$ resampled process for any probability vector | historical: multicut LB (M1) required uniformity under the pre-M4 $1/N$ pricing (M3) |
| A4 | UB and LB compare like processes | Corollary M2 — persistent-path UB vs resampled-process LB are incomparable on heterogeneous scenes |
| A5 | Boundary-cut CSV rows support a convex terminal FCF | §9 |
| A6 | State-variable universe preserved across save/load boundaries | §12, E4 |
| A7 | $\sum_s p_s = 1$ (bounds are plain sums of folded values) | N1, M1 |
| A8 | Cut files written by a current (scene-column) emitter | §12 legacy caveat |
| A9 | Scene exchangeability (A-EX): from phase 1 on the scenes' LPs, with a common aperture applied, coincide up to costs proportional to $p_s$ (§7.1) | `one_phi` (Theorem OP1); checked at start-up except under `update_lp` drift and the terminal clause |

Open defects / follow-ups (all documented, none fixed here by design):

1. ~~**UB strip under multicut** (§8)~~ — **FIXED 2026-07-08**: the
   strip now removes $`w\sum_s \varphi_s\,\text{scale_alpha}`$ using the
   shared `alpha_unit_cost` weight (see the §8 UB-strip note); gated by
   the identical-dynamics UB-parity test in
   `test_sddp_bounds_sanity.cpp`.
2. ~~**Multicut non-uniform pricing** (M3/M4)~~ — **FIXED 2026-07-08**:
   M4 pricing implemented in `alpha_unit_cost` (see §8 implementation
   note), gated by the failing-then-passing identical-dynamics 0.6/0.4
   oracle case in `test_sddp_cut_oracle.cpp`.
3. **Zero-fallback α floor** (§10) — over-tightens when A2 fails.
4. **Aperture timeout-as-infeasible** (§6) — conditional-measure bias.
5. **Per-link feasibility cuts** (§11.2) — heuristic; certified runs
   use the aggregated form.
6. Comment corrections queued: `sddp_cut_sharing.cpp:258-260` (U2),
   `sddp_method_alpha.cpp:148-153` (C2), `state_variable.hpp:310-325`
   (C1), `sddp_boundary_cuts.cpp:831-836` (C8),
   `tightest_floor_phys` naming (C6).

## 14. Independent Verification: the Cut Oracle

`SddpCutOracle` (`include/gtopt/sddp_cut_oracle.hpp`,
`source/sddp_cut_oracle.cpp`; option `cut_audit_oracle`, operational
description in [`docs/methods/sddp.md` §4.16](../methods/sddp.md)) is
the oracle harness of deliverable 2.  It shares no code with the cut
path (`benders_cut.cpp`, `sddp_cut_sharing.cpp`, the cut store, the
aperture cut builders): it reads the phase LPs from the solver backend
coefficient by coefficient, the state-variable registry, and the
aperture data through the elements' `update_aperture`.  It checks the
*conclusion* of the theorems above, $\text{cut}(x) \le Q(x)$, against a
truth model built independently; a wrong cut passes only if the cut
builder and the oracle err in the same way.

**Truth model.**  For scene $s$ the phase LPs are stitched into the
deterministic equivalent of the backward tree: the chain of the
scene's own phases without apertures; with apertures every phase
$k \ge 1$ branches into its effective apertures with weights
$`\text{count}_a \times \text{probability_factor}_a`$ normalised over
**all** of them — an infeasible aperture makes $Q = +\infty$ at that
state and is never renormalised away, so the measure changes of §6
(caveats 2–3) show up as violations.  Non-terminal nodes keep their
structural rows (below `base_numrows`) and lose their future-cost
columns; the terminal phase is kept literally (its α and boundary cuts
are model data, A5).  Incoming-state columns are tied to the parent's
source columns in physical units,
$`\text{scale}_{dep}\, y_{dep} = \text{scale}_{src}\, y_{src}`$ (§2).  A
single α stands for its own scene's subtree, price $1$ — so under
`one_phi` a shared cut is tested against the destination scene's tree,
the statement of Theorem OP1; under `multicut` $\varphi_r$ stands for
the next-phase value of scene $r$, priced by its subtree weight $p_s$
(the resampled process of Prop. M4).

**Proposition OR1 (exactness).**  *For an optimality row
$A_\alpha \alpha + \sum_j A_j y_j \ge b$ of the phase-$t$ LP, let*

```math
\text{cut}(x) = \frac{\sigma_\alpha}{A_\alpha}
  \Big(b - \sum_j \frac{A_j}{\sigma_j} x_j\Big)
```

*be the implied bound in physical units ($\sigma$ = column scales).
The row is valid on a state domain $\mathcal X$ iff
$\min_{x \in \mathcal X} [Q(x) - \text{cut}(x)] \ge 0$, and this
minimum is the optimum of one LP.*

*Proof.*  The first claim is the definition of validity.  $Q(x)$ is the
optimum of the tree LP with the source state fixed at $x$ — convex
piecewise linear in $x$ — and $\text{cut}$ is affine, so

```math
\min_x \big[Q(x) - \text{cut}(x)\big]
  = \min_{x \in \mathcal X,\, y} \big[c^\top y - \text{cut}(x)\big]
```

over the tree's constraints with $x$ free: a single LP.  Its
minimiser is the state where the cut is most violated. $\qquad\blacksquare$

The search is adversarial and exact, not sampled.  Two domains:
`reachable` (the chain of scene $s$'s phases $0..t$ prepended as
constraints at zero cost) and `box` (the state-variable bounds).  A
violation found only on `box` cannot bite the forward pass, but marks a
cut that is not a global underestimator.  The same machinery checks a
feasibility row ($\min_x \sum_j \frac{A_j}{\sigma_j} x_j - b \ge 0$
over the states whose tail is feasible, §11) and the α floor
($\sigma_\alpha \cdot \text{lower}(\alpha) \le \min_x Q(x)$, §10).
`true_optimum()` solves the whole tree from phase 0: no reported LB may
exceed it.  The tree has $\prod_t |\mathcal A_t|$ leaves; size guards
(`max_tree_nodes`, `max_probe_entries`) limit `full` to small cases.

**One-step sampled variant** (`audit_one_step`, mode `sample`).  A row
of phase $t$ is compared at sampled outgoing states $x$ — the forward
trial point, the low and high corners of the state box and a few
uniform interior points (deterministic seed) — with the live next-phase
LPs (their own cuts and floors installed), every backward aperture
solved, weights over all apertures:

```math
\text{cut}(x) \;\le\; \sum_a w_a\, \widehat V_{t+1,a}(x).
```

*Induction.*  The terminal LP is exact.  If every row of phase $t{+}1$
is valid, then $\widehat V_{t+1,a} \le V_{t+1,a}$ (Theorem O2), and a
row of phase $t$ passing the test at **every** $x$ is valid; backward
over the phases, rows that pass everywhere underestimate the true
cost-to-go.  A row built by an exact backward step passes at every $x$
(it supports the right-hand side, Theorem AP1).  *Blind spot*: at
finitely many states the test is necessary, not sufficient — a row
violated only away from the samples passes — and it reads the LPs at
call time, so a coefficient changed between the forward and the
backward pass (`update_lp`) is not seen; `full` captures each LP right
after its forward solve.  Cost: about one backward pass per sampled
state and iteration, so it runs on real cases.

## 15. References

1. M. V. F. Pereira, L. M. V. G. Pinto, "Multi-stage stochastic
   optimization applied to energy planning", *Mathematical
   Programming* 52, 359–375 (1991).
2. V. Guigues, V. L. de Matos, A. B. Philpott, "Single cut and
   multicut SDDP with cut selection", 2019 — single-cut vs multicut
   semantics.
3. J. W. Chinneck, "Feasibility and Infeasibility in Optimization",
   Springer (2008) — elastic filter (Phase-1) background.
4. In-repo prior art:
   `docs/analysis/investigations/sddp/sddp_cut_sharing_fix_plan_2026-04-30.md`;
   `docs/methods/sddp.md` (operational documentation, updated in
   lockstep with this document).

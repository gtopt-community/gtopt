# Sharing the Future Cost Across Scenes: One Phi, Averaging, and Asynchrony

> **Status**: technical note, 2026-12-06 (branch `feat/sddp-cut-oracle`).
> Answers two questions.  **(A)** Should the scenes share one future-cost
> function ("one phi") rather than PLP's averaging (`multicut`)?
> **(B)** If so, how to share it without the per-phase barrier of the
> backward pass.  Every claim is a theorem with a proof, a
> counterexample, a measurement, or a citation; labels O1, O2, AP1, N1,
> M1, M4, OP1–OP3, A9 and OR1, and section references V§n, refer to
> [sddp-cut-validity.md](sddp-cut-validity.md).  Part B (§5) is a
> **design**; only `lagged` is prototyped (§5.6).  §6 (dropped
> apertures) and §7 (CVaR) apply to every sharing mode.

## 1. Model

Phases $t = 0, \dots, T$; state $x_t$ = reservoir volumes, battery and
other storage levels (the registered state variables).  With
`Flow.inflow_model` (AR(1) rows, [sddp-ar-inflows.md](sddp-ar-inflows.md))
the state also holds the last inflow of each modelled `Flow`; without it
gtopt has **no inflow-lag state**.  Noise $\xi_t$ = the stochastic data
of phase $t$ (inflows, possibly demands and profiles).  Three laws:

- **(I) stagewise independent**: $\xi_{t+1}$ independent of
  $\xi_{[t]} = (\xi_0, \dots, \xi_t)$.
- **(II) Markov / PAR**: the law of $\xi_{t+1}$ depends on $\xi_{[t]}$
  through a Markov state or through inflow lags.
- **(III) as PLP and gtopt run it**: scene $s$ is one persistent path
  $\xi^s$ with probability $p_s$, simulated by the forward pass; the
  backward pass of scene $s$ at phase $t+1$ solves a list of
  **apertures**.  gtopt: one list `Phase.apertures` per phase, common to
  all scenes, weights $q_a$.  PLP: one list per (simulation, stage),
  `ApertInd(IApe, ISim, IEta)` read from `plpidape.dat`; its default is
  one aperture equal to the simulation's own hydrology
  (`plp-leeidape.f:49-59`, read `:86-90`, stored `:151-154`).

Bellman recursion.  Under (I) the cost-to-go depends on the state only,

```math
Q_{t+1}(x) = \mathbb E_{\xi_{t+1}} \Big[ \min_{u \in X_{t+1}(x, \xi_{t+1})}
  c_{t+1}(u, \xi_{t+1}) + Q_{t+2}(x'(u)) \Big];
```

under (II) it is $Q_{t+1}(x, \xi_{[t]})$, one function per history class.

**Which process each pass samples (gtopt, common apertures).**  By
Theorem AP1 and backward induction, the cut of (scene $s$, phase $t$)
underestimates the cost-to-go of the process in which phase 0 carries
scene $s$'s own data and every phase $k \ge 1$ draws an aperture
independently with weights $q_a$ (aperture weights are written $q_a$
throughout; aperture data overwrite the
stochastic elements; all other data are scene $s$'s).  If the apertures
cover all stochastic data, this is **law (I) from phase 1 on, phase 0
deterministic per scene**.  The forward pass instead simulates each
scene's own path.  Two different processes:

- $LB = \sum_s \widehat V_s^{(0)}$ bounds the optimum of the
  aperture process (Theorems N1, OP1 with the measure caveats of V§6);
- $UB$ is the exact expected cost, over the $N$ persistent paths, of
  the current policy; it bounds from above the optimum of the
  persistent-path process.

The two optima are not ordered in general (as Corollary M2 shows for
`multicut`), so $UB - LB$ certifies convergence only when the two
processes coincide, and a negative gap is not a cut error.

## 2. What a cut is, and of which function

A cut is a dual-based supporting hyperplane of a convex LP value
function: Theorem O1 for one LP, Theorem AP1 for the aperture average.
What matters for sharing is **which** function it supports.  The cut of
scene $s$ supports $V_s^{(t+1)}$, the **scene-conditional** cost-to-go:
scene $s$'s phase-$(t{+}1)$ data and future.  A cut can be given to
scene $d$ only if it also underestimates $V_d^{(t+1)}$.  When
$V_s^{(t+1)} = p_s \bar V^{(t+1)}$ for one **common** function
$\bar V$ (Lemma EX1 under A9), every scene approximates the same object
and sharing is a matter of units; when not, the cut is a statement about
scene $s$ only.

## 3. Theorems

Write unfolded cuts $`\hat c = c / p_s`$ (cost folding, §1 of the
validity document) and $`m_r(x) = \max_k \hat c_{r,k}(x)`$ for the
envelope of scene $r$'s cuts.

**T1 (common future: one phi is valid and tightest).**  *Under A9,
with $p_s, p_d > 0$ (the code skips sources with $p_s \le 0$) and the
rescale using the same probability fold as the LP costs:
(a) a valid cut of scene $s$, rescaled by $p_d/p_s$, is valid for
scene $d$; (b) the union of all scenes' rescaled cuts on one α is valid,
and for one collection of cuts it bounds the future at least as tightly
as `none` or `multicut`; (c) with the per-phase barrier, `one_phi` is
classical single-cut SDDP for law (I) from phase 1 on: one function
$\bar V^{(t+1)}$ per phase $t+1 \ge 1$ (0-based; phase 0 stays per
scene), approximated from $N$ trial points per iteration.*

*Proof.*  (a) is Theorem OP1.  (b): the LP takes the maximum of its
rows, and a maximum of underestimators is an underestimator; tightness
is Proposition OP3.  (c): divide scene $d$'s phase-$t$ LP by $p_d$ and
substitute $`\tilde\alpha = \alpha / p_d`$; the rows become
$`\tilde\alpha \ge \hat c_{r,k}(x)`$ for every source $r$ and cut $k$:
the same unfolded cut set in every scene, up to per-LP pruning and α
floors (the rest of each LP is scene $d$'s own, and differs at phase 0).
With the barrier every scene's phase-$(t{+}1)$ LP holds that cut set
when the phase-$t$ cuts are built
(`run_backward_pass_synchronized` shares before moving to phase $t$),
so all $N$ cuts of phase $t$ are cuts of one function at $N$ points.
$\qquad\blacksquare$

**T2 (averaging = `multicut`: valid for a resampled process).**  *(a)
For any scene data, `multicut` with the M4 pricing $w_r = p_s$ yields
$LB \le$ the optimum of the process that redraws the scene with
probabilities $p$ at every phase boundary (Theorems M1/M4).  PLP's
default is this scheme with $p_s = 1/N$: one column `varphi<j>` per
simulation priced `(ScalePhi/ScaleObj)/NVarPhi` with `NVarPhi = NSimul`
(`defprbpd.f:812-818`, `genmatpd.f:204`), the cut of simulation $s$ on
column $s$ (`IColx = NCol - NSimul + ISimul`, `plp-agrespd.f:91-95`) in
the LP of every simulation (`:398-407`), built as the plain mean of the
aperture duals and objectives (`plp-espercnd.f:43-47`, infeasible
apertures removed from the count, `plp-fasedual.f:905`).  The averaging
is in the objective, not of the cut coefficients.  (b) Under A9, one
collection of cuts and $\sum_r p_r = 1$ over the scenes whose cuts
exist:*

```math
\sum_r p_r\, m_r(x) \;\le\; \max_r m_r(x) \;\le\; \bar V^{(t+1)}(x),
```

*with equality in the first inequality at $x$ iff
$`m_r(x) = \max_{r'} m_{r'}(x)`$ for every $r$ with $p_r > 0$; strict
as soon as a scene with $p_r > 0$ has its envelope below the maximum
at $x$.  (c) Under A9 both recursions have
the same exact solution $\bar V$: the difference is speed and LP size,
not the target.*

*Proof.*  (a) is M1/M4.  (b) a convex combination is at most the
maximum (A7); each $m_r \le \bar V$ by Lemma EX1.  (c) under A9 the
resampled process's cost-to-go $\sum_r p_r \tilde V_r$ equals
$\bar V$ because every $\tilde V_r = \bar V$.  $\qquad\blacksquare$

Sizes per scene LP and phase: `multicut` carries $N$ α columns and
adds $N$ rows per iteration ($N{+}1$ on the owner, V§7.2 (g)); `one_phi`
one column and $N$ rows.  T2(b) does not order the lower bounds of two
*runs*: the runs generate different cuts at different trial points.

**Averaging the coefficients on one α** (the removed `broadcast_mean` /
`expected`, option (d) of V§7.2).  The cut
$`\bar c(x) = \sum_s p_s \hat c_s(x)`$ is valid on every scene under A9
(a convex combination of underestimators of $\bar V$) and weaker than
the union (T2(b)).  Without A9 it is invalid.  *Counterexample*: two
scenes, $p_1 = p_2 = 1/2$, next-phase demand $D = 10$ MWh, thermal cost
$c = 10$ USD/MWh, inflow $w_1 = 10$ (wet), $w_2 = 0$ (dry); then
$\tilde V_1 \equiv 0$ and $\tilde V_2(x) = 10 (10 - x)^+$ USD.  Exact
cuts at $\hat x = 0$: $\hat c_1 = 0$, $\hat c_2 = 100 - 10x$; the
average $50 - 5x$ placed on scene 1 asserts $\tilde V_1(0) \ge 50$ USD
against a true 0 USD.  It remains valid for the *expected* function
$\frac12(\tilde V_1 + \tilde V_2)$, i.e. for the resampled process:
it is single-cut SDDP of that process.

**T3 (interstage dependence: shared cuts are invalid).**  *If the law
of phase $t+1$ depends on the scene (law II, PLP's per-simulation
aperture lists, or no apertures) a shared cut can overestimate the
destination's cost-to-go.*  *Counterexample* (same data as above,
phase 0 with demand 5 MWh and a free hydro inflow of 10 MWh into a
reservoir of 10 MWh, carry-over $x$): the persistent-path optimum is
$\frac12 \cdot 0 + \frac12 \cdot 50 = 25$ USD (dry scene: 15 MWh of
demand, 10 of water).  Scene 2's exact cut $\hat c_2 = 100 - 10x$
copied to scene 1 forces scene 1 to buy 5 MWh of thermal at phase 0 to
store $x = 10$, value 50 USD; $LB = 50 > 25$ USD.  Measured on the
three-scene hydro-thermal example without apertures, forced past the
start-up check: 50 invalid cuts, largest overestimate 12.5 USD,
$LB = 20.33$ USD against an optimum of 13.17 USD (V§7.2).  *What such a
union bounds* — Proposition T3b: without A9 the `one_phi` rows of scene
$d$ underestimate $\max_r W_r^{(t+1)}$, where
$`W_s^{(t)}(x) = \sum_a q_a \min_u [c_{s,a}(u) + \max_r W_r^{(t+1)}(x')]`$
(unfolded): the min-max process in which an adversary picks the next
scene after each decision.  *Proof*: induction over phases; each scene
LP's value is at most $W_s$ because its rows are at most
$\max_r W_r$, and a cut of $s$ is at most $W_s \le \max_r W_r$.
$\blacksquare$  In the counterexample $\max_r W_r = W_2$: one phi
priced the dry future on the wet scene.

*Remedies.*  (i) Keep one cost-to-go function per conditional class:
Markov-chain SDDP [Philpott–de Matos 2012; Löhndorf–Shapiro 2019] —
gtopt `markov` ([sddp-markov.md](sddp-markov.md)), and `exchangeable`
(copies only inside groups the start-up check proves equal; a group is
one class).  (ii) Augment the state with the inflow lags so that the
residual noise is stagewise independent (PAR); then the cost-to-go is
common as a function of (volume, lags) when the residual apertures and
coefficients are common, and for affine dependence in the right-hand
side cuts can be shared across realisations with an intercept
correction [Infanger–Morton 1996].  gtopt implements (i) as `markov`
and `exchangeable`; (ii) only as the AR(1) state of
`Flow.inflow_model` (single lag; its aperture right-hand side is
anchored at the scene's own previous-phase pin, so cross-scene sharing
under AR is not covered by A9 in general; not measured), and the
Infanger–Morton correction only within one cell (`dual_shared`,
Lemma AP2, disabled under AR).  A9 (i) also fails after the first
forward pass whenever volume-dependent coefficients (`update_lp`:
production factor, seepage, discharge limit) re-linearise each scene's
LP at its own trial state; the input check lists such elements and
warns under `one_phi` (the cuts are still shared across all scenes, an
approximation as in PLP) / gives `exchangeable` one group per scene
(#1006, V§7.1 "Limits").

**T4 (convergence).**  *(a) Literature: for linear multistage problems
with finitely supported stagewise-independent noise, SDDP converges in
finitely many iterations with probability 1 when the forward pass
samples independently so that every scenario is sampled infinitely
often [Philpott–Guan 2008; extensions: Girardeau–Leclère–Philpott 2015;
analysis: Shapiro 2011].  (b) gtopt and PLP do not meet that
hypothesis: the forward paths are fixed and are not samples of the
aperture process; in no sharing mode is convergence to the tree optimum
guaranteed.  (c) Assume a deterministic dual selection (the solver
returns the same vertex for the same LP), no pruning, fixed
apertures, and sharing `none` or `barrier`.  If the forward solutions
of iteration $k+1$ equal those of
iteration $k$, every later iteration repeats them and $LB$ is frozen;
whether the frozen value is below the optimum depends on the case
(the illustrations below show cases where it is).*

*Proof of (c).*  Equal forward solutions give equal trial points.
Backward induction over phases: the last phase's LP is unchanged; if
the phase-$(t{+}1)$ LPs hold the same rows as in the backward pass of
iteration $k$ up to duplicates, the same LPs are solved at the same
points and (same vertex) yield duplicates of existing rows of phase
$t$.  Duplicates leave every LP's feasible set unchanged, so the
forward solutions of iteration $k+2$ equal those of $k+1$.  Induction
on the iteration.
$\qquad\blacksquare$

Illustrations (oracle, three-stage hydro-thermal example, three scenes,
three common apertures; optimum 11.7222 USD uniform, 13.3667 USD for
$p = (0.5, 0.3, 0.2)$): CPLEX `none` does not reach it in 26 iterations
(stalls at 10.3889 USD / 12 USD), `one_phi` in 4; HiGHS `none` in 4,
`one_phi` in 3.  The stall of `none` depends on which degenerate dual
vertex the solver returns.  With one dry forward path and a soft
river-flow penalty all cuts are valid but $LB$ stays at $-1189.84$ USD
against an optimum of 40.21 USD: no cut is ever built at the states the
wet apertures reach, and the α floor `box_min` extrapolates the one cut
there.  (Branch `fix/sddp-alpha-floor-lb`, #947, not in this
branch: with `alpha_floor_mode = auto` the same case reaches 36.81 USD,
still below the optimum.)  *Why one phi helps in practice*: by T1(c) each
common function receives $N$ trial points per iteration instead of one
(`none`: each function only its own path; `multicut`: each column only
its own source).  This is a statement about information per iteration,
not a rate; no rate result is claimed.

**T5 (external cuts).**  *A loaded cut is valid on a destination LP iff
it underestimates that LP's cost-to-go.  (a) and (c) assume the same
cost folding ($p_s$, discount, duration, `scale_objective` handled by
the physical round trip, V§12) and the same scene set as when the cuts
were written.  (a) Hot-start and reloaded
in-run cuts of origin scene $s$ are valid for $s$; under A9 their
$p_d/p_s$ copies are valid for every $d$ (T1(a)); without A9 copies are
invalid (T3).  Today a `one_phi` reload restores origin cuts only: all
copies are lost, since only `multicut` / `markov` are rebuilt on load
(`source/sddp_cut_parquet.cpp`); valid, looser (V§7.2).  (b) Boundary
cuts are terminal data: the shared cuts stay
valid iff A9 (iv), $F_s = p_s \bar F$, which holds for `noload`,
`phi_expectation` and terminal `multicut` by construction, for
`combined` iff the $p_s$ are equal, and not by construction for
`separated` (V§7.2).  (c) Cascade-inherited cuts: if the source level's
LPs are relaxations of the destination's (feasible sets
$X^{\text{src}} \supseteq X^{\text{dst}}$, same costs and future), then
$V^{\text{src}} \le V^{\text{dst}}$ and its cuts are valid.  (d) Under
averaging a cut is valid in its own column $\varphi_s$ for any data
(T2(a)); the same file under one phi needs A9.*

*Proof of (c).*  Backward induction: a minimum over a larger set is
smaller, and the future terms are ordered by the induction hypothesis.
$\qquad\blacksquare$

## 4. PLP's one phi: concrete limitations (CEN65 source)

1. **No probabilities.**  Simulations and apertures are equiprobable:
   the aperture cut is a plain mean (`plp-espercnd.f:43-47`), the
   one-phi column has weight `ScalePhi/ScaleObj` (`defprbpd.f:987-997`)
   and copies are not rescaled.  Correct only with $p_s = 1/N$.
2. **One global flag.**  `FOnePhi` comes from `PLP_ONEPHI_MODE=si`
   (`getopts.f:211-215`).  The only per-stage exception is
   `FDepHidEta`, which keeps cuts in their own LP
   (`FSeparaCortes`, `plp-agrespd.f:76-78`); under the default mode the
   same flag sets the own column's weight to one
   (`plp-fijasimu.f:95-111`).
3. **No check of the hypothesis.**  Nothing verifies that the
   simulations share their aperture lists; the default list is the
   simulation's own hydrology (`plp-leeidape.f:49-59`), exactly the
   case of T3.
4. **Boundary cuts pooled.**  One phi adds every boundary cut of every
   simulation to the single `varphi` of every LP unless `FSeparaFCF`
   (`defprbpd.f:1000-1014`), while the default mode routes each to its
   simulation's terminal column (V§7.2 "External cuts"): the same file
   yields a maximum in one mode and an average in the other.
5. **Plane files not portable across modes.**  A default-mode file names
   `varphiK`; a one-phi LP has only `varphi`; loading stops with "nombre
   de col no encontrado" (`addplane.f:142-147`).
6. **Row growth.**  $N$ rows per LP per iteration
   (`plp-agrespd.f:403-407`), with no dominance test or selection.

## 5. Sharing without the per-phase barrier (part B)

**Publish and consume.**  A cut is *published* as soon as it is built;
*consuming* means installing published cuts of other scenes on a scene
LP.  Option `sddp_options.cut_sharing_sync`, used with
`cut_sharing_mode = one_phi | exchangeable`:

| Mode | Phase-$(t{+}1)$ LP, iteration $k$, holds | Waits | Repro. |
|------|------------------------------------------|-------|--------|
| `barrier` | all scenes' cuts up to $k$ | each phase | yes |
| `lagged` | own cuts up to $k$, others' up to $k-1$ | end of pass | yes\* |
| `async` | whatever is published at solve time | end of pass | no |

\* Assuming no scene fails or is cancelled in the iteration, and that
the stored rows are in the same units as the rows `barrier` copies.

`barrier` is today's behaviour, `lagged` is the approved design (a
prototype exists, §5.6), `async` is a design kept for production only
if it measures clearly better.  All keep the end-of-iteration barrier:
the forward pass of iteration $k+1$ sees every cut of iteration $k$.

**Pool (production design).**  Per phase, an append-only list of cuts
in **common units** $`\hat c = (b/p_s, g/p_s)`$ with α coefficient 1,
tagged (iteration, origin scene, phase, sequence) and with the α
identity (class/var/uid, not a column index); destination $d$ installs
$p_d \hat c$.  One scaling and one attribution for every cut, in-run
or loaded.

### 5.1 Validity

**Theorem MV (monotone validity).**  *Under A9, let every published
cut be valid for the common function of its phase, and let each LP's
α bootstrap pin and floor be valid (non-negative costs, or
`alpha_min` $\le V$; floors derived from valid cuts are implied).  A
scene LP of
phase $t+1$ holding any subset of the published cuts (rescaled) plus
its own rows has value at most $p_s \bar V^{(t+1)}$, and the cut it
produces is valid.  Hence every interleaving of publications and
consumptions — `barrier`, `lagged`, `async` — produces only valid
cuts; a smaller subset gives a weaker bound, never an invalid one.*

*Proof.*  Order the publications in time, $c_1, c_2, \dots$ (appends
are serialised per phase; across phases the order is any linear
extension).  Induction on $n$: $c_n$ was built from an LP holding a
subset of $\lbrace c_1, \dots, c_{n-1} \rbrace$ plus terminal data
(A9 (iv)), all valid; removing rows of a valid future term lowers the
LP value (Theorem O2), and Theorem AP1 makes $c_n$ a valid cut of
$\bar V$.  $\qquad\blacksquare$

The same proof holds for `exchangeable` with one pool per group, and
for `multicut` column by column (each $\varphi_r$ holding a subset of
$r$'s valid cuts keeps Theorem M4).  A lagged `multicut` is therefore
equally valid; it is not implemented because `multicut` and `markov`
always take the synchronised path and their copies are cheap rows on
dedicated columns.

**Lower bound.**  Any $LB$ computed from LPs whose rows are valid is a
valid bound.  It is a *consistent snapshot* when every scene's phase-0
LP sees the same pool lengths; with `barrier` and `lagged` the
end-of-iteration barrier makes it one by construction.  Under `async`
the forward pass of iteration $k+1$ fixes the snapshot at its start.
The bound is non-decreasing across iterations if the snapshots are
nested (sufficient only), which append-only pools and per-LP pruning
only of inactive
rows (§5.3) do not guarantee exactly; as today, pruning may lower it.

### 5.2 Cost of the lag

Under `barrier` the phase-$(t{+}1)$ LP that builds scene $s$'s
phase-$t$ cut holds the other scenes' iteration-$k$ cuts of phase
$t+1$: within one backward pass information can hop between scenes at
every phase.  Under `lagged` a foreign cut of phase $t+1$ reaches
scene $s$'s phase-$t$ cut in iteration $k+1$, then travels along $s$'s
own phases in that pass; a chain of $h$ cross-scene hops takes $h$
iterations.  What can be proven: at equal trial points the `barrier`
LP holds a superset of the `lagged` LP's rows, so its cut is at least as
tight there; across runs trial points differ, so cut sets and bounds
of the two runs are not ordered, and the literature gives no rate
result to compare iteration counts.  First measurements: Appendix A
(one iteration lost on the small case).  Questions:
(1) how many iterations does `lagged` lose against `barrier`?
(2) does `async` gain enough wall time over `lagged` to justify
non-reproducible runs?

**Realistic gain** (from the concurrency review).  With $t_{sp}$ the
time of scene $s$ at phase $p$ and the scenes on $N$ workers,

```math
\text{idle}_{\text{barrier}} = \sum_p \Big( N \max_s t_{sp}
  - \sum_s t_{sp} \Big), \qquad
\text{idle}_{\text{lagged}} = N \max_s \sum_p t_{sp}
  - \sum_s \sum_p t_{sp}.
```

`lagged` recovers only the imbalance that is **not** persistent across
phases: if the same scenes are slow at every phase the gain is near
zero.  The serial $N(N-1)$ row copies per phase remain, as one lump
after the pass.  The 31–38 s figure is therefore an upper bound of the
gain; it is to be measured by logging per-scene pass totals under
`barrier`.

### 5.3 Interactions

- **Cut selection** (`max_cuts_per_phase`,
  `SDDPCutManager::prune_inactive_cuts`): prune per LP at the iteration
  barrier only; never remove a pool entry or the stored source of a
  cut not yet copied.  Dropping rows never breaks validity.
- **External cuts** (hot-start, reloaded, cascade-inherited): loaded
  before the first pass as epoch 0, visible to every scene of the
  origin's group with the $p_d/p_s$ rescale; validity per T5.
  Boundary cuts are terminal data, not pool entries (T5(b)).
- **Aperture chunk modes**: inside one scene's step; unchanged.  Pool
  cuts must be installed before the aperture clone is taken.
- **Feasibility cuts** (elastic, forward-pass and aperture fcuts):
  scene-local, never shared by this path; `aperture_fcut_sharing`
  keeps its own staging.
- **Cascade levels**: each level's solver applies its own option;
  inherited cuts are epoch 0.
- **low_memory**: the prototype's end-of-pass copy reopens every
  released cell serially on the coordinator thread and leaves it live
  until the bulk release, so the peak memory is the `off` footprint
  (concurrency review).  Production: no shared structure during the
  pass; the coordinator merges the pass's cuts into the per-phase pools
  at the iteration barrier in sorted order, and each scene task
  installs from its per-(scene, phase) cursor when it next opens the
  cell, through the replay buffer (`record_cut_row`).
- **Checkpoint / restart**: cut files hold origin cuts only
  (`share_cuts_for_phase` never calls `store_cut`), and the loader
  rebuilds copies only for `multicut` / `markov`
  (`source/sddp_cut_parquet.cpp`): a `one_phi` restart loses **all**
  copies, not one iteration's — valid, looser.  Rebuilding them on load
  belongs to the pool design.

### 5.4 Concurrency design (production)

- Pool owned by `SDDPCutManager` (`include/gtopt/sddp_cut_store.hpp`):
  per phase a vector and a short mutex for append and copy-out; readers
  hold no iterator across the lock.  A few inserts per second make a
  lock-free structure not worth it.  Nothing is removed during a pass,
  so there is no ABA.
- **`lagged` cuts off by epoch** (iteration $\le k-1$), never by the
  published length at read time, or the consumed set depends on timing.
- **Deterministic install order**: a consumer installs the new entries
  sorted by (iteration, source scene, phase, sequence), never by
  arrival, so under `lagged` the LP row order is timing-independent.
- **Single writer per LP**: each scene's own task installs pending
  entries on its own LP (per-(scene, phase) consumed cursor) at the
  start of `backward_pass_single_phase` /
  `backward_pass_with_apertures_single_phase` and of each forward
  solve, then calls `bound_alpha_for_cuts`.  The cross-thread
  `add_rows` of `share_cuts_for_phase` disappears.
- Pruning only at the iteration barrier.
- **Exceptions**: drain all scene futures, then copy, then rethrow; in
  the prototype an exception in a scene driver skips the copy.

### 5.5 Implementation plan and tests

Files: `include/gtopt/sddp_cut_store.hpp` / `source/sddp_cut_store.cpp`
(pool, cursors, save/load from the pool), `source/sddp_cut_sharing.cpp`
(publish replaces broadcast), `source/sddp_method_iteration.cpp`
(`run_backward_pass_all_scenes`: per-scene path for `lagged`/`async`;
`run_backward_pass_synchronized` kept for `barrier`),
`source/sddp_aperture_pass.cpp` (install before the clone),
`source/sddp_cut_parquet.cpp` (rebuild copies on load).  Option:
`cut_sharing_sync = barrier | lagged | async`, default `barrier`.

Tests: (1) reproducibility doctest — two `lagged` runs with 1 and 8
threads give identical cuts and bounds; (2) oracle
(`cut_audit_oracle = full`) on the hydro-thermal and one-phi fixtures
under every mode, `async` with randomised task delays: zero invalid
rows and $LB \le$ the tree optimum for every seed; (3) negative
control: `async` forced without A9 must show violations; (4) CEN
2-year: idle time, iterations and wall time to a fixed gap for
`barrier`, `lagged`, `async`.

### 5.6 Prototype and measurements

`CutSharingSync { barrier, lagged }` exists
(`include/gtopt/sddp_enums.hpp`, JSON `sddp_options.cut_sharing_sync`).
In `SDDPMethod::run_backward_pass_all_scenes`
(`source/sddp_method_iteration.cpp`), `lagged` with `one_phi` or
`exchangeable` takes the per-scene path of `none` (each scene's own
cuts installed at once, no per-phase barrier); after joining all scenes
it copies the pass's optimality cuts phase by phase through
`share_cuts_for_phase` on one thread.  The "pool" is still the
per-scene cut store plus that end-of-pass copy, installed in a fixed
order (phase, source scene, cut order), so LP row order does not depend
on timing.  Reviewed (not measured): no race, no double copy,
deterministic order.  There is no per-phase pool object and no
`async` mode.
Measurements: the owner reports 31–38 s idle per iteration under
`barrier` on the CEN 2-year case with 13.4 of 18 threads busy;
`lagged` is measured on the small case only (Appendix A); the CEN
comparison is not finished.

## 6. Infeasible backward apertures: weights

Apertures $k$ with probabilities $q_k$ ($\sum_k q_k = 1$; a duplicated
aperture counts `count` × `probability_factor`, `build_effective_apertures`),
feasible set $F$ and dropped set $D$ at the trial state $\hat x$,
$`P_F = \sum_{k \in F} q_k`$, per-aperture cuts $c_k \le Q_k$ and
$`Q(x) = \sum_k q_k Q_k(x)`$.  An aperture infeasible at $\hat x$ means
recourse is not complete there: $Q_k(\hat x) = +\infty$, so
$Q(\hat x) = +\infty$ and $\hat x$ must be cut off.  Options as in
branch `fix/aperture-drop-valid-cut` (not merged here):
`aperture_infeasibility`, `aperture_fcut_after_drops` (default 2 there
changed to 0), `aperture_drop_weighting = lower_bound | skip_cut |
renormalise` (default `lower_bound`).

**(a) Feasibility cut** (elastic Phase-1 filter).  Let $\phi_k(x)$ be
the optimal infeasibility of aperture $k$'s elastic LP: convex,
$\phi_k \ge 0$, and $\phi_k(x) = 0$ iff $Q_k(x) < \infty$.  The cut
$\phi_k(\hat x) + g^\top (x - \hat x) \le 0$, $g \in \partial \phi_k(\hat x)$,
keeps every state with a feasible future (subgradient inequality:
there the left side is at most $\phi_k(x) = 0$) and removes $\hat x$
($\phi_k(\hat x) > 0$).  *Valid iff it keeps every such state*, which
the proof gives when the elastic LP is solved exactly (A1).  Exact
treatment; no optimality cut for that cell in that iteration, so an
extra forward pass is needed before one exists.

**(b) `lower_bound`**: $`\sum_{k \in F} q_k c_k(x) + \sum_{k \in D} q_k L`$
with $L \le Q_k(x)$ for all $k$ and $x$ (the declared floor
`alpha_min`; $0$ when the costs are provably non-negative, the `auto`
floor of #947).  *Valid everywhere*: termwise $q_k c_k \le q_k Q_k$ and
$q_k L \le q_k Q_k$; where $Q = +\infty$ any finite value is below.
Not tight at $\hat x$.  Without a finite $L$ skip the cut
(`skip_cut`): dropping a cut is always valid.

**(c) `renormalise`**: $`\frac{1}{P_F}\sum_{k \in F} q_k c_k(x)`$,
the cut of $`Q_F = \frac{1}{P_F}\sum_{k \in F} q_k Q_k`$, i.e. of
$E[Q \mid F]$.  Since $Q = P_F Q_F + \sum_{k \in D} q_k Q_k$,

```math
Q_F(x) \le Q(x) \iff (1 - P_F)\, Q_F(x) \le \sum_{k \in D} q_k\, Q_k(x),
```

so the cut is valid on a domain if this holds there (and, with exact
per-aperture cuts, only if).  *Counterexample* ("wet cap",
`test_cut_oracle_aperture_drop.cpp`): two apertures, $p = 0.5$ each;
wet A feasible iff $x \le 8$ with $Q_A = 12$; dry
$Q_B(x) = 1200 - 99x$; $Q(x) = 606 - 49.5x$ on $[0, 8]$.  The trial
$\hat x = 10$ drops A; the renormalised cut is
$\alpha \ge 1200 - 99x$: 247.5 USD above $Q$ at the reachable $x = 7$,
594 USD at $x = 0$.  Measured with the master defaults
(`aperture_fcut_after_drops = 2`, renormalised; CPLEX and HiGHS):
2 invalid cuts, $LB = 410$ USD against the optimum 212 USD, declared
converged.  With feasibility cuts from the first infeasibility (and with
`feasibility_cut_reforward`): 0 invalid rows, $LB = 212$ USD.  The
`lower_bound` weighting (the fix branch, default options): 0 invalid
rows, $LB = 212$ USD (Appendix A).

**(d) Elastic penalised solve** (slacks priced $\pi$).  Its value
$Q_k^\pi \le Q_k$ wherever $Q_k$ is finite (slacks at zero recover every
original solution), so its cuts are valid lower bounds of the original
$Q$; but $Q_k^\pi$ is finite where $Q_k = +\infty$, so it never excludes
$\hat x$ by itself: either the penalty dominates the duals (exact
penalty) or a feasibility cut is still needed.

Convergence: (a) exact; (b) valid, looser; (c) can declare convergence
with $LB$ above the optimum (measured); (d) depends on $\pi$.

**Numerical versus proven infeasibility.**  A time limit, numerical
trouble or "infeasible or unbounded" from presolve is not a proof.
Re-solve without presolve or with another algorithm, then elastic; only
a **proven** infeasibility may produce a feasibility cut (a wrong one
removes feasible states); an unproven failure is handled by (b) with a
valid floor or by skipping the cut, never by (c).  The oracle separates
them because it solves its deterministic equivalent independently: a
state the solver called infeasible but the tree accepts shows up as a
violated feasibility row; a dropped feasible aperture as an optimality
cut above $Q$.

**Interactions.**  One phi / `exchangeable`: a cut built by (a) or (b)
is valid for the common function, hence for every scene of the group; a
renormalised cut is copied to every scene, so sharing multiplies its
error.  `lagged` / `async`: unchanged, validity is per cut (Theorem MV).
Dedup: one infeasible distinct aperture drops its whole
count × `probability_factor` mass.  `multicut`: the cut bounds the
source's own column; same rule.  External cuts: nothing is re-checked
on load; a file written by a renormalising run carries its invalid cuts,
which only the oracle can find afterwards.

**Recommendation** (consistent with the fix branch).
`aperture_infeasibility = feasibility_cut` with
`aperture_fcut_after_drops = 0`; `aperture_drop_weighting = lower_bound`
where no feasibility cut can be built; `renormalise` only as the
legacy / PLP-parity value (PLP drops infeasible apertures from the
count, `plp-fasedual.f:905`, `plp-espercnd.f:43-47`).  Tests: the
wet-cap oracle cases above.

### 6.5 Cut and feasibility cut in the same cell

A cell with infeasible apertures may emit, in one iteration, the
feasibility cut of the infeasible apertures AND an optimality cut that
keeps the original weights and prices the failed mass at a constant
$L$ (treatment (b)):

```math
\alpha \;\ge\; \sum_{k \in F} q_k\, c_k(x) \;+\; \Big(\sum_{k \in D} q_k\Big) L ,
\qquad \sum_{k \in F \cup D} q_k = 1 .
```

**Proposition FC.**  *The pair is valid iff $L \le Q_k(x)$ for every
failed aperture $k \in D$ at every state where $Q_k$ is finite.*

*Proof.*  Termwise: $c_k \le Q_k$ for $k \in F$ (Theorem O1) and
$L \le Q_k$ for $k \in D$ where finite; where some $Q_k = +\infty$ the
right-hand side is finite and the claim is trivial.  The states the
feasibility cut removes are exactly states with $Q = +\infty$, so the
two rows do not interact.  Conversely, if $L > Q_k(\bar x)$ for one
$k \in D$ and the $c_k$ are tight at $\bar x$, the row exceeds
$Q(\bar x)$. $\qquad\blacksquare$

The condition is on EACH aperture's whole value (its stage cost plus
its future term), not on the expected future cost.  A lower bound of
the α column is a bound of an expectation and does not qualify: with
two apertures of weight 0.5, $Q_1 = 0$, $Q_2 = 100$ and a bound 50 that
is valid for α ($E[Q] = 50$), dropping aperture 1 gives
$0.5 \cdot 100 + 0.5 \cdot 50 = 75 > 50$.  So:

- $L = 0$ is valid exactly when every cost of the remaining phases is
  proven non-negative (the proof behind `alpha_floor_mode = auto`,
  #947, covers every later stage and is per aperture);
- a user `alpha_min` is not a valid $L$ unless it is declared and
  checked as a per-aperture bound in the folded units of the scene;
- when no proven bound exists the cell must skip the optimality cut
  (valid) — never renormalise;
- an aperture that leaves the denominator for any other reason (no
  data source) is an implicit renormalisation and must be counted in
  $D$.

Under sharing the constant $(\sum_D q_k) L$ is part of the right-hand
side and is rescaled with the row; $L = 0$ is invariant, a non-zero
unfolded constant is not.

## 7. Expected value and CVaR

**Today.**  `model_options.risk_measure = expected | cvar | trim`
(`include/gtopt/risk_measure.hpp`) is **monolithic only**: an
end-of-horizon mean-CVaR of the scenario costs (Rockafellar–Uryasev
rows), which couples the scenarios; SDDP and cascade are risk-neutral.
The nested (time-consistent) mean-CVaR used in SDDP is a **different
risk measure**: two phases with independent costs $Z_1, Z_2$ equal to
0 or 1 USD with probability $1/2$, $\lambda = 1$, $\alpha = 0.5$:
end-of-horizon $\mathrm{CVaR}(Z_1 + Z_2) = 1.5$ USD, nested
$\mathrm{CVaR}(Z_1 + \mathrm{CVaR}(Z_2)) = 2$ USD.  Different values,
so the optimal policies need not coincide.

**Stage measure.**  On the aperture distribution $q$ of a phase,
$`\rho(Z) = (1-\lambda) E[Z] + \lambda \mathrm{CVaR}_\alpha(Z)`$, with
the dual representation

```math
\rho(Z) = \max_{\zeta \in \mathcal Z} \sum_a \zeta_a Z_a, \quad
\mathcal Z = \Big\lbrace \zeta : \zeta_a = (1-\lambda) q_a + \lambda \mu_a,\;
0 \le \mu_a \le \frac{q_a}{1-\alpha},\; \sum_a \mu_a = 1 \Big\rbrace.
```

The maximiser at given values: rank the apertures by $Z_a$, give
$`\mu_a = q_a/(1-\alpha)`$ to the worst until the mass reaches 1 (a
fractional weight on the VaR atom), $\mu_a = 0$ elsewhere.  Nested
recursion: $`V^{(t)}(x) = \rho_a [Q_a(x)]`$ with $Q_a$ the aperture LP
value including the future $V^{(t+1)}$.

**Theorem R1 (risk-adjusted cut).**  *For any $\zeta \in \mathcal Z$ and
aperture cuts $c_a \le Q_a$, $\sum_a \zeta_a c_a(x) \le V^{(t)}(x)$ for
all $x$; with $\zeta$ the maximiser at $\hat x$ and $c_a$ exact at $\hat x$
the cut is tight there.*  *Proof.*  $\zeta \ge 0$, so
$`\sum \zeta_a c_a \le \sum \zeta_a Q_a \le \max_{\zeta'} \sum \zeta'_a Q_a`$,
which is $V^{(t)}$; at $\hat x$ both inequalities are equalities.
$V^{(t)}$ is convex as a maximum of convex functions.  $\blacksquare$
The weights may be
computed from the LP values actually obtained (under-approximated
futures): any $\zeta \in \mathcal Z$ is valid.  The forward sample mean of
path costs estimates the *expected* cost of the policy, not its nested
risk value, so it is no longer an upper bound of the objective;
upper bounds need other methods [Philpott–de Matos–Finardi 2013;
Kozmík–Morton 2015].

**One phi.**  $\rho$ is positively homogeneous,
$`\rho(p_s Z) = p_s \rho(Z)`$, and the maximiser does not change under
a positive scale, so
Lemma EX1 holds with $\rho$ in place of the aperture average:
$V_s = p_s \bar V$ under A9, and T1 (with the $p_d/p_s$ rescale)
carries over.  **Averaging** (`multicut`): the objective takes
$\sum_r p_r \tilde V_r$ with each $\tilde V_r$ a nested risk value —
an expectation across scenes on top of the nested measure within a
scene.  It is not the nested CVaR of the scene mixture: CVaR is concave
under mixtures, $\rho(\sum_r p_r P_r) \ge \sum_r p_r \rho(P_r)$
(the mixture of the component maximisers lies in the mixture's
envelope), strictly e.g. for two point masses 0 and 1 USD with
$\lambda = 1$, $\alpha = 0.5$: 1 USD against 0.5 USD.

**Dropped apertures.**  Any $\zeta \in \mathcal Z$ with a valid floor on
the dropped atoms keeps (b) valid; the maximiser at $\hat x$, where
$Q_D = +\infty$, gives the dropped atoms the largest weight, up to
$q_a (1-\lambda+\lambda/(1-\alpha))$.  Renormalising over $F$ bounds
$\rho(Q \mid F)$; it is valid wherever the dropped atoms cost at least
as much as every feasible one ($Q \mid F$ is then stochastically
smaller and $\rho$ is monotone in that order); it is invalid in the
example below, and no converse is proved.
Its error is **not** larger in general than risk-neutral: on the wet
cap with $\lambda = \alpha = 0.5$, $\rho(Q)(x) = 903 - 74.25x$ on
$[0, 8]$ and the renormalised cut $1200 - 99x$ overestimates by
123.75 USD at $x = 7$ (247.5 USD risk-neutral).  Still invalid.

**Dedup and ties.**  $\rho$ is law-invariant, so merging identical
atoms with summed probability is exact.  At a tie at the VaR quantile
the fractional weight can be split arbitrarily among the tied atoms:
the cut value at $\hat x$ is the same and every split is in
$\mathcal Z$, hence valid (Theorem R1).

**Lagged / async.**  Unchanged: a subset of valid risk-adjusted cuts
underestimates (Theorem MV with R1), and the phase-0 value is a valid
lower bound of the risk-adjusted optimum.

**Proposal** (design, for the owner to decide).  Options
`sddp_options.risk_measure = expected | cvar`, `cvar_alpha`,
`cvar_lambda` (optionally per phase).  Implementation: in the expected
aperture cut of `source/sddp_aperture.cpp` the weights
`count × probability_factor` become the maximiser $\zeta$ computed from the
aperture objective values at $\hat x$; nothing else in the cut path
changes.  Tests: a two-aperture hand case; the oracle needs the nested
measure in its tree (per-node Rockafellar–Uryasev rows keep it an LP;
the present oracle is risk-neutral).  The monolithic end-of-horizon
CVaR stays a separate, non-comparable measure.

## 8. Verdict

- **One phi is correct when the scenes share the future** (A9: common
  apertures and data from phase 1 on, costs proportional to $p_s$,
  proportional terminal cost).  Then it is valid (T1(a)), it is
  single-cut SDDP of the common function (T1(c)), and for one cut
  collection it is at least as tight as averaging (T2(b)).
- **Averaging is not wrong**: it is valid for any data, but for the
  resampled process (T2(a)); under A9 it has the same target as one phi
  (T2(c)) with $N$ columns and weaker per-iteration information.
- **One phi is wrong without A9** (T3): it then bounds a min-max
  process (T3b) and can put $LB$ above the optimum (measured).  The
  owner's view fails exactly there; the start-up check and
  `exchangeable` exist for it.
- **Neither fixes T4**: fixed forward paths give no convergence
  guarantee in any mode; one phi only feeds more trial points to the
  common function.
- **Fast sharing** (part B): any consumption order is valid under A9
  (Theorem MV); `lagged` is reproducible and removes the per-phase
  barrier; whether it costs iterations is open.
- **Dropped apertures** (§6): feasibility cuts or the `lower_bound`
  weighting are valid; renormalisation is not (wet cap, measured), and
  sharing copies its error to every scene.
- **CVaR** (§7): nested mean-CVaR keeps every result above (Theorem R1,
  positive homogeneity); it is not the monolithic end-of-horizon CVaR,
  and the forward mean is no longer an upper bound.

## 9. References

1. M. V. F. Pereira, L. M. V. G. Pinto, "Multi-stage stochastic
   optimization applied to energy planning", *Mathematical Programming*
   52 (1991).  Cited for: SDDP.
2. G. Infanger, D. P. Morton, "Cut sharing for multistage stochastic
   linear programs with interstage dependency", *Mathematical
   Programming* 75 (1996).  Cited for: sharing cuts under affine
   interstage dependence.
3. A. B. Philpott, Z. Guan, "On the convergence of stochastic dual
   dynamic programming and related methods", *Operations Research
   Letters* 36 (2008).  Cited for: T4(a).
4. A. Shapiro, "Analysis of stochastic dual dynamic programming
   method", *European Journal of Operational Research* 209 (2011).
   Cited for: T4(a), sampling and bounds.
5. P. Girardeau, V. Leclère, A. B. Philpott, "On the convergence of
   decomposition methods for multistage stochastic convex programs",
   *Mathematics of Operations Research* 40 (2015).  Cited for: T4(a).
6. A. B. Philpott, V. L. de Matos, "Dynamic sampling algorithms for
   multi-stage stochastic programs with risk aversion", *European
   Journal of Operational Research* 218 (2012).  Cited for: Markov-chain
   SDDP (T3 remedy (i)), nested risk measures (§7).
7. N. Löhndorf, A. Shapiro, "Modeling time-dependent randomness in
   stochastic dual dynamic programming", *European Journal of
   Operational Research* 273 (2019).  Cited for: Markov chain versus
   autoregressive state (T3).
8. V. L. de Matos, A. B. Philpott, E. C. Finardi, "Improving the
   performance of stochastic dual dynamic programming", *Journal of
   Computational and Applied Mathematics* 290 (2015).  Cited for: cut
   selection (row growth, §4 item 6, §5 pruning).
9. O. Dowson, L. Kapelevich, "SDDP.jl: a Julia package for stochastic
   dual dynamic programming", *INFORMS Journal on Computing* 33 (2021).
   Cited for: the hydro-thermal example and SDDP.jl's parallel scheme
   (details of the latter not verified here).

10. R. T. Rockafellar, S. Uryasev, "Optimization of conditional
    value-at-risk", *Journal of Risk* 2 (2000).  Cited for: CVaR and
    its minimisation formula (§7).
11. A. Shapiro, W. Tekaya, J. P. da Costa, M. P. Soares, "Risk neutral
    and risk averse stochastic dual dynamic programming method",
    *European Journal of Operational Research* 224 (2013).  Cited for:
    nested mean-CVaR in SDDP (§7).
12. A. Philpott, V. de Matos, E. Finardi, "On solving multistage
    stochastic programs with coherent risk measures", *Operations
    Research* 61 (2013).  Cited for: upper bounds under risk aversion.
13. V. Kozmík, D. P. Morton, "Evaluating policies in risk-averse
    multi-stage stochastic programming", *Mathematical Programming* 152
    (2015).  Cited for: policy evaluation under nested CVaR.

**To verify** (not cited; existence or details uncertain): Pinto,
Borges, Maceira on a parallel SDDP for hydrothermal planning (venue and
year uncertain); Machado et al. on asynchronous parallel SDDP (2021);
Ávila, Papavasiliou, Löhndorf on parallel and distributed SDDP.

## Appendix A. Measurements (oracle, 2026-12-06)

All values in USD.  "Invalid rows" are rows the oracle finds above the
true cost-to-go on the reachable states.  Solvers: CPLEX and HiGHS,
g++-15 CIFast build.  Tests: `test/source/test_cut_oracle_*.cpp`.

**A.1 Sharing modes** — three-stage hydro-thermal example, three scenes
(dry, mid, wet) with three common apertures, 26 iterations at most.
Tree optimum 13.3667 for $p = (0.5, 0.3, 0.2)$ and 11.7222 for uniform
probabilities.  Entries: lower bound after 26 iterations / iterations
until the lower bound equals the optimum ("n.r." = not reached).

| mode | CPLEX, $p = (0.5, 0.3, 0.2)$ | HiGHS, same | CPLEX, uniform | HiGHS, uniform |
|------|------------------------------|-------------|----------------|----------------|
| `none` | 12.0 / n.r. | 13.3667 / 4 | 10.3889 / n.r. | 11.7222 / 4 |
| `multicut` (PLP averaging) | 12.6747 / n.r. | 12.8717 / n.r. | 10.9938 / n.r. | 11.2778 / n.r. |
| `one_phi`, `barrier` | 13.3667 / 4 | 13.3667 / 3 | 11.7222 / 4 | 11.7222 / 3 |
| `one_phi`, `lagged` | 13.3667 / 5 | 13.3667 / 4 | not measured | not measured |

Invalid rows: 0 in every entry.  Two `lagged` runs give identical
bounds at every iteration.  Rows audited per run (26 iterations):
312 (`none`), 912 (`one_phi`), 1236 (`multicut`).

**A.2 Where sharing is invalid** — the same system without apertures
(each scene follows its own inflow path), uniform probabilities,
optimum 13.1667: `one_phi` forced past the start-up check gives 50
invalid rows, largest overestimate 12.5, lower bound 20.3333;
`exchangeable` gives 0 invalid rows (three singleton groups, no copy)
and lower bound 13.1667 in 4 iterations.  With two scenes on the same
path and one apart ($p = (0.3, 0.3, 0.4)$, optimum 5.7) `exchangeable`
forms the groups $\lbrace 0, 1 \rbrace$, $\lbrace 2 \rbrace$, copies
inside the first, and gives 0 invalid rows.

**A.3 Infeasible apertures** — the wet-cap system (§6), optimum 212.

| options | invalid rows | largest overestimate | final lower bound |
|---------|--------------|----------------------|-------------------|
| master defaults (2 soft drops, renormalised) | 2 | 594 (box), 247.5 (reachable) | 410 |
| `aperture_fcut_after_drops = 0` | 0 | 0 | 212 |
| `feasibility_cut_reforward` | 0 | 0 | 212 |
| fix branch defaults (`lower_bound` weighting) | 0 | 0 | 212 |

**A.4 Fixed forward paths (T4)** — the hydro-thermal example with the
soft river flow; cuts and floors valid in every case.

| forward scenes | lower bound, `box_min` floor | lower bound, `auto` floor | optimum |
|----------------|------------------------------|---------------------------|---------|
| dry path | -1189.84 | 36.81 | 40.21 |
| dry, mid, wet | -391.75 | 17.13 | 19.71 |

**A.5 CEN 2-year case** (4 scenes, 52 phases, `num_apertures = 4`,
CPLEX, four training iterations plus the final forward pass, a shared
host whose load changed between runs: times are indicative only).
`one_phi` passes the start-up check on bounds, right-hand sides and
costs (the matrices are too large to compare); the case has
volume-dependent coefficients, so A9 (i) holds only approximately, and
the runs use the master aperture-drop handling (§6).  The oracle did
not audit these runs: a higher lower bound under sharing is NOT proven
valid here.

| mode | LB it. 1 | LB it. 2 | LB it. 3 | LB it. 4 | LB final | gap final | backward pass per iteration [s] | wall |
|------|----------|----------|----------|----------|----------|-----------|---------------------------------|------|
| `none` | 1.928e9 | 1.674e9 | 2.173e9 | 2.173e9 | 2.188e9 | 18.6 % | 213, 294, 203, 154 | 24:01 |
| `multicut` | 1.928e9 | 1.731e9 | 2.121e9 | 2.123e9 | 2.124e9 | 21.5 % | 224, 318, 210, 202 | 24:39 |
| `one_phi`, `barrier` | 1.928e9 | 2.012e9 | 2.197e9 | 2.225e9 | 2.248e9 | 16.8 % | 324, 457, 329, 327 | 36:48 |
| `one_phi`, `lagged` | 1.928e9 | 1.885e9 | 2.178e9 | 2.196e9 | 2.260e9 | 17.4 % | 225, 285, 226, 266 | 28:38 |

Observations, within those limits: after four iterations the sharing
modes hold a lower bound 2.8 % (`barrier`) and 3.3 % (`lagged`) above
`none`, and `multicut` is 2.9 % below it; the lower bound of `none`,
`multicut` and `lagged` DROPS at the second iteration (the α floor
effect of #947), that of `barrier` does not; the `barrier` run ran on
a more loaded host, so its longer backward pass cannot be attributed
to the barrier.  Four iterations do not reach a 1 % gap: iterations
and time to a gap are not measured.

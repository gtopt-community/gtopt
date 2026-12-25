# Elastic-filter feasibility cuts in SDDP: validity proof

This page proves that the SDDP feasibility cut of
`elastic_mode = elastic_recursive` (the old name was `farkas_recursive`)
is valid. It covers the recursive `+z` slacks on the installed cuts and
the box-edge nudge (`fcut_strip_edge_duals`, `fcut_edge_nudge_shrink`,
#1029). It also states what the published literature proves and
what it does not. Last, it lists where the code needs more than the
proof gives.

The cut is an **elastic-filter feasibility cut**: an ordinary optimal
dual of a Phase-1 (elastic) LP. It never uses a solver ray API.

The method itself is described in [SDDP §5.4](sddp.md) (mode 5) and in
[planning options](../planning-options.md) (`elastic_mode`,
`fcut_strip_edge_duals`, `fcut_slack_cost_factor`,
`fcut_edge_nudge_shrink`, `elastic_cost_model`).

## Contents

1. [Literature](#1-literature)
2. [Setting and assumptions](#2-setting-and-assumptions)
3. [The elastic value function](#3-the-elastic-value-function)
4. [Validity](#4-validity)
5. [Separation and the edge nudge](#5-separation-and-the-edge-nudge)
6. [Which duals the nudge selects](#6-which-duals-the-nudge-selects)
7. [Finite termination of the forward repair](#7-finite-termination-of-the-forward-repair)
8. [Units and scaling in the code](#8-units-and-scaling-in-the-code)
9. [Where the code needs more than the proof](#9-where-the-code-needs-more-than-the-proof)
10. [Numerical check](#10-numerical-check)
11. [References](#11-references)

## 1. Literature

| Topic | Source | What it proves |
|-------|--------|----------------|
| Phase-1 feasibility cut | Van Slyke & Wets 1969 [1] | L-shaped method: when the second stage is infeasible, the Phase-1 LP $`\min e^\top v^+ + e^\top v^-`$ gives a dual $`\sigma`$ and the cut $`\sigma^\top(h - Tx) \le 0`$. The cut is valid, and the method ends after finitely many cuts. |
| Nested decomposition | Birge 1985 [2]; Birge & Louveaux [3, ch. 5 and 7] | The same cut for multistage problems, sent one stage back; finite convergence of nested Benders with feasibility cuts. |
| SDDP | Pereira & Pinto 1991 [4]; Shapiro 2011 [5]; Philpott & Guan 2008 [6] | These assume complete or relatively complete recourse (deficit or penalty variables). They do **not** treat feasibility cuts. |
| Feasibility cuts in SDDP | Guigues 2014 [7] | Feasibility cuts in an SDDP setting with interstage dependence. Füllner & Rebennack take §17.1 from this paper. |
| Recursive cut with `+Iz` | Füllner & Rebennack 2025 [8, §17.1, eqs. (17.1)–(17.3)] | The auxiliary problem $`\min e^\top y^+ + e^\top y^- + e^\top z`$, in which the feasibility cuts already installed get a slack $`z`$, and the cut (17.3) on stage $`t-1`$, whose intercept contains $`\omega^\top \alpha^f`$. It is a statement with no proof. §17.2 of that paper is *Penalization*, not this cut. |
| Elastic filter | Chinneck & Dravnieks 1991 [9]; Chinneck 2008 [10] | Elastic variables on the constraints of an infeasible LP; the elastic filter finds an irreducible infeasible subsystem (IIS). It is about **support**, not about cuts. |
| Cut selection and degenerate duals | Magnanti & Wong 1981 [11]; Papadakos 2008 [12]; Sherali & Lunday 2013 [13]; Fischetti, Salvagnin & Zanette 2010 [14]; Brandenberg & Stursberg 2021 [15]; Hosseini & Turner [16] | When the subproblem is degenerate, there are many optimal duals and so many cuts. MW: the Pareto-optimal cut is the dual that is optimal at a core point. Papadakos: other points than core points also work. Sherali–Lunday: solving with a slightly **perturbed right-hand side** gives a maximal nondominated cut. FSZ: a normalisation that picks cuts linked to minimal infeasible subsystems, the same way for feasibility and optimality cuts. |

What the literature covers verbatim:

- Validity of the Phase-1 cut, when the slacks are unbounded and the
  state has no box ([1], [3]).
- The recursive form with `+Iz` ([8], stated without proof).

What it does **not** cover, and what this page proves:

- The intercept form $`\sigma^\top x \ge \sigma^\top y + V(y)`$
  evaluated at a point $`y`$ other than the trial.
- The box on the incoming state, together with slack upper bounds that
  depend on the trial.
- Weighted (energy) slack costs.
- The edge nudge and its shrink.
- Which duals a nudge selects.

The nudge is a right-hand-side perturbation in the sense of
Sherali–Lunday [13]. §6 makes that link precise for the Phase-1 value
function.

## 2. Setting and assumptions

Fix one scene (scenario path) and one phase $`t \ge 2`$. Its incoming
state is $`x \in \mathbb{R}^n`$, in physical units (hm³, MWh, …). The
source column of state $`i`$ in phase $`t-1`$ has the box
$`B = \prod_i [l_i, u_i]`$ (`StateVarLink::source_low/upp`).

In phase $`t`$:

- $`s`$ is the copy of the incoming state (the dependent columns).
- $`w`$ are all the other columns.
- $`H(s)`$ is the set of $`w`$ that satisfy the hard rows of phase
  $`t`$.
- The feasibility cuts installed on phase $`t`$ are the rows
  $`a_r^\top w \ge b_r`$, $`r \in R`$.

We define two sets:

```math
F_t = \{\, s \in B : \exists\, w \in H(s),\ a_r^\top w \ge b_r\ \forall r \in R \,\},
```

```math
X_t^\ast = \{\, x \in B : \text{phases } t, \dots, T \text{ of the scene are feasible from } x \,\}.
```

The elastic clone at a point $`y \in B`$ (`elastic_filter_solve`) is the
LP below. In gtopt names, `sup` = $`p`$ pulls the state down, `sdn` =
$`q`$ lifts it up, and the fixing row is `dep + sup − sdn = trial`:

```math
\begin{aligned}
V(y) = \min\ & \textstyle\sum_i c_i (p_i + q_i) + \sum_{r} f_r z_r \\
\text{s.t. } & s + p - q = y && (\pi) \\
& s \in B,\ w \in H(s),\ a_r^\top w + z_r \ge b_r && (\omega_r) \\
& p, q, z \ge 0,\quad [\,p_i \le y_i - l_i,\ q_i \le u_i - y_i\,].
\end{aligned}
```

The bracketed slack bounds are what the code does today (§9, G1). The
cut that gtopt installs on phase $`t-1`$, with $`\sigma = -\pi`$, is

```math
\sigma^\top x \;\ge\; \sigma^\top y + V(y) \qquad (\text{plus the margin of §9, G4}).
```

Assumptions:

- **A1.** Phase $`t`$ is an LP: $`H`$ is polyhedral and the clone has
  no integer columns. Integer phases need a Lagrangian cut instead.
- **A2.** $`c_i > 0`$ and $`f_r > 0`$. The code uses
  $`c_i = 1`$ (`unit`) or the energy weight $`w_i > 0`$ (floored by
  `k_elastic_cost_floor`), and $`f_r > 0`$ (`fcut_slack_cost_factor`).
- **A3.** $`B`$ is bounded, and it is the same box as that of the
  phase-$`t-1`$ source column on which the cut is installed.
- **A4.** The clone's objective is only the slack costs: every column
  cost and the objective constant are zeroed. If optimality cuts are
  present, the future-cost column $`\alpha`$ has no finite upper bound
  in the clone, so optimality cuts never act as constraints.
- **A5.** The clone is solved to an optimal **basic** solution
  (crossover on), and $`\pi`$ is its dual.
- **A6.** The cut is local to the scene. It is valid for the phase-$`t`$
  data of this scene only. gtopt never shares feasibility cuts across
  scenes.
- **A7 (induction hypothesis).** Every installed cut on phase $`t`$
  is satisfied by every phase-$`t`$ solution whose outgoing state lies
  in $`X_{t+1}^\ast`$.

## 3. The elastic value function

Let

```math
h(s) = \min\Big\{\sum_r f_r z_r : w \in H(s),\ a_r^\top w + z_r \ge b_r,\ z \ge 0\Big\},
```

with $`h = +\infty`$ when $`H(s) = \emptyset`$.

**Lemma 1.** For $`y \in B`$, with or without the bracketed slack
bounds,

```math
V(y) = \min_{s \in B}\ \Big[\ \sum_i c_i\, |s_i - y_i| + h(s)\ \Big].
```

It follows that:

- (a) $`V \ge 0`$, and $`V(y) = 0`$ if and only if $`y \in F_t`$.
- (b) $`V`$ is convex and polyhedral on $`B`$.
- (c) $`V`$ is Lipschitz in the weighted $`\ell_1`$ norm:
  $`|V(y) - V(y')| \le \sum_i c_i |y_i - y'_i|`$ for all $`y, y' \in B`$.

*Proof.* Take an $`s \in B`$. The cheapest $`(p, q)`$ with
$`s + p - q = y`$ is $`p_i = (y_i - s_i)^+`$, $`q_i = (s_i - y_i)^+`$,
because $`c_i > 0`$ makes a pair with $`p_i, q_i > 0`$ suboptimal. The
bracketed bounds hold for this pair because $`l_i \le s_i \le u_i`$.
That gives the formula.

(a) $`V(y) = 0`$ forces $`s = y`$ (since $`c > 0`$) and $`h(y) = 0`$,
that is $`z = 0`$ (since $`f > 0`$). This is exactly $`y \in F_t`$.

(b) $`h`$ is the value function of a parametric LP, so it is convex and
polyhedral. $`V`$ is its infimal convolution with a polyhedral norm, so
it is convex and polyhedral too.

(c) Take the minimiser $`s^\ast`$ of $`V(y')`$. Then

```math
V(y) \le \sum_i c_i|s^\ast_i - y_i| + h(s^\ast) \le V(y') + \sum_i c_i |y_i - y'_i| .
```

Swap $`y`$ and $`y'`$. $`\square`$

The bound (c) is the Lipschitz claim of #1029. It is correct,
with constant $`c_i`$ per state in physical units, and it holds for the
value $`V`$ whatever the slack bounds are. It does **not** bound the
duals (see §5).

LP sensitivity works with the value function at fixed bounds. Freeze the
bracketed slack bounds at $`y`$, and let $`\varphi_y(t)`$ be the clone's
value as a function of the fixing right-hand side $`t`$ alone.

- $`\varphi_y`$ is convex and polyhedral.
- $`\varphi_y(y) = V(y)`$.
- Every optimal dual satisfies $`\pi \in \partial\varphi_y(y)`$.
- $`\varphi_y(x) = 0`$ for $`x \in F_t`$: take $`s = x`$, $`p = q = 0`$
  and $`z = 0`$.

With unbounded slacks, $`\varphi_y = V`$ on $`B`$.

## 4. Validity

**Theorem 1 (validity).** Assume A1–A7, and take any $`y \in B`$ (the
trial or a nudged trial), any optimal dual $`\pi`$ (degenerate or not),
any $`c > 0`$ and any $`f > 0`$. Then every $`x \in X_t^\ast`$
satisfies $`\sigma^\top x \ge \sigma^\top y + V(y)`$.

*Proof.* Let $`x \in X_t^\ast`$. There is a phase-$`t`$ solution
$`w \in H(x)`$ whose outgoing state lies in $`X_{t+1}^\ast`$. By A7 it
satisfies every installed cut, so $`x \in F_t`$ and
$`\varphi_y(x) = 0`$. Because $`\pi \in \partial \varphi_y(y)`$:

```math
0 = \varphi_y(x) \ \ge\ \varphi_y(y) + \pi^\top (x - y) = V(y) - \sigma^\top (x - y).
\qquad \square
```

**Corollary (recursion).** Apply induction backwards over phases, and
forwards over the order in which cuts are generated:

- Phase $`T`$ has no installed cuts, so A7 holds there trivially.
- Each new cut on phase $`t-1`$ is built from a clone whose installed
  rows are valid. By Theorem 1 the new cut is valid, so A7 still holds
  for phase $`t-1`$.

So every `elastic_recursive` cut is valid.

**Part (c): the recursive slacks keep the cut valid.**

- The slacks $`z_r`$ enter the proof only through $`h(x) = 0`$ for
  $`x \in F_t`$. For any $`f_r > 0`$ that holds by setting
  $`z = 0`$.
- They are what makes $`V`$ finite: without them, a clone whose
  installed cuts cannot be met from any $`s \in B`$ is infeasible
  ($`V = +\infty`$), and then no cut exists. This is the "relaxed clone
  infeasible" chain in [SDDP §5.4](sddp.md).
- Strong duality gives
  $`V(y) = \pi^\top y + \sum_r \omega_r b_r + (\text{box terms})`$.
  So the term $`\omega^\top \alpha^f`$ of [8, eq. (17.3)] is already
  inside $`V`$, and the code is right not to add it a second time.
- With unbounded slacks and no box, the cut is algebraically the same
  as (17.3): $`\sigma^\top x \ge \sigma^\top y + V(y)`$ is equivalent to
  $`\pi^\top x + \sum_r \omega_r b_r \le 0`$.

**Remark.** Validity needs neither Lipschitz continuity nor a small
nudge, nor any condition on how the dual is selected. A cut built at the
nudged point $`y = \hat x + \delta`$ is an ordinary valid cut. Its
intercept must use the same $`y`$ that is in the fixing rows, and the
code does this: `v_hat_phys` adds `trial_nudge × col_scale`.

## 5. Separation and the edge nudge

Let $`\hat x`$ be the trial, $`y = \hat x + \delta`$, and let
$`W = \sum_i c_i |\delta_i|`$ be the "free water" of the nudge
(`EdgeNudgeWater::nudge_raw`, up to the factor `scale_objective`). The
amount by which the cut cuts off $`\hat x`$ is

```math
\Delta := \sigma^\top y + V(y) - \sigma^\top \hat x = V(y) + \sigma^\top \delta .
```

**Theorem 2 (separation).**

1. **Without a nudge**, $`\Delta = V(\hat x) > 0`$ exactly.
2. **Upper bound:** $`\Delta \le \varphi_y(\hat x)`$. This is
   $`= V(\hat x)`$ with unbounded slacks.
3. **Lower bound:** if $`|\sigma_i| \le c_i`$ for every nudged state,
   then $`\Delta \ge V(y) - W \ge V(\hat x) - 2W`$.
4. **The consumed test:** if $`|\sigma_i| \le c_i`$ on the nudged
   states and $`V(y) > W`$, then $`\Delta > 0`$. The code's test "the
   nudge is consumed iff $`V(y) \le W`$" is therefore exactly the
   failure of this certificate.
5. **The shrink** (`fcut_edge_nudge_shrink` $`= \kappa`$): scale the
   nudge so that $`W' = \kappa V(\hat x)`$. Then
   $`V(y') \ge (1-\kappa) V(\hat x)`$ by Lemma 1(c), and
   $`\Delta \ge (1 - 2\kappa) V(\hat x)`$. When $`\kappa < 1/2`$, the
   shrunk solve is never consumed again, because
   $`V(y') \ge (1-\kappa)V > \kappa V = W'`$. The bound $`1 - 2\kappa`$
   is tight (§10, check 3).
6. **The dual bound:** if the slacks have no upper bound, every optimal
   dual has $`|\pi_i| \le c_i`$. The reduced costs of $`p_i`$ and
   $`q_i`$ are $`c_i - \pi_i \ge 0`$ and $`c_i + \pi_i \ge 0`$.

*Proof.*

1. Put $`\delta = 0`$ in the formula for $`\Delta`$.
2. Use the subgradient inequality of $`\varphi_y`$ at $`\hat x`$.
3. $`\sigma^\top\delta \ge -\sum_i |\sigma_i||\delta_i| \ge -W`$.
   Then apply Lemma 1(c) to $`V(y)`$.
4. Follows from point 3.
5. Put $`W' = \kappa V(\hat x)`$ into point 3.
6. Shown in the statement. $`\square`$

The commit of #1029 claims that the cut "cuts $`\hat v`$ off by
at least $`V(\hat v + \delta)`$". This is not true in general. The
correct bounds are point 3 and point 5, and they need
$`|\sigma_i| \le c_i`$ on the nudged states.

**The trial-dependent slack bounds break the dual bound (counterexample).**
Take two states with box $`[0, 10]^2`$, $`c = (1, 1)`$, and

```math
F = \{x : x_2 - k x_1 \ge 5\},\qquad k = 50,\qquad \hat x = (0,\ 5 - \varepsilon),\qquad \varepsilon = 10^{-3}.
```

State 1 sits at its lower edge, so it is nudged to $`y_1 = \delta = 10^{-4}`$.

- The cheapest repair at $`y`$ pulls $`x_1`$ back to the edge. So
  the slack `sup` of state 1 reaches its bound $`y_1 - l_1 = \delta`$,
  and $`\varphi_y`$ has slopes $`1`$ (left) and $`k`$ (right) in
  $`t_1`$.
- HiGHS returns $`\sigma_1 = -50`$, and
  $`\Delta = \varepsilon + \delta - k\delta = -3.9 \cdot 10^{-3} < 0`$.
  The cut is valid but does **not** cut off the trial.
- The consumed test does not fire either:
  $`V(y) = 1.1\cdot10^{-3} > W = 10^{-4}`$.
- With unbounded slacks the dual is $`\sigma_1 = -1`$, and
  $`\Delta = V(\hat x)`$ exactly.

This is a "no progress" event of the same kind as #1029. The
cut moves the edge state by an amount of the order of the margin and
nothing else changes. It needs $`k > (\varepsilon + \delta)/\delta`$, so
small residual infeasibilities are exposed to it. A large $`k`$ is
common when a constraint mixes states in different units (production
factors, MWh against hm³).

## 6. Which duals the nudge selects

Let $`d`$ be the direction of the nudge. For a coordinate on its lower
edge, $`d_i > 0`$. For one on its upper edge, $`d_i < 0`$. For all other
coordinates, $`d_i = 0`$. For a polyhedral convex $`V`$ there is a
radius $`\bar s > 0`$ such that $`V`$ is affine on the segment
$`[\hat x, \hat x + \bar s d]`$.

**Theorem 3 (perturbation selects a face).** Assume unbounded slacks
(so $`\varphi = V`$) and $`\delta = s d`$ with $`0 < s < \bar s`$. Then
every optimal dual at $`y`$ satisfies

```math
g := -\sigma \in \partial V(\hat x),\qquad
g^\top d = V'(\hat x; d) = \max_{g' \in \partial V(\hat x)} g'^\top d .
```

*Proof.* Write $`V = \max_k (\gamma_k^\top x + \beta_k)`$ near
$`\hat x`$; this is possible because $`V`$ is polyhedral. Let
$`K(x)`$ be the set of pieces active at $`x`$.

- For $`s`$ small enough, $`K(\hat x + s d) \subseteq K(\hat x)`$. So
  the subdifferential
  $`\partial V(\hat x + sd) = \mathrm{conv}\{\gamma_k : k \in K(\hat x + sd)\}`$
  is contained in $`\partial V(\hat x)`$.
- $`V`$ is affine on the open segment around $`\hat x + sd`$ in
  direction $`\pm d`$. So every subgradient there satisfies
  $`g^\top d = V'(\hat x; d)`$.
- Finally,
  $`V'(\hat x; d) = \max_{g' \in \partial V(\hat x)} g'^\top d`$
  (Danskin). $`\square`$

This is the Sherali–Lunday right-hand-side perturbation [13] applied to
the Phase-1 value function. It is also the Magnanti–Wong idea [11] with
the direction $`d`$ in place of a core point.

**Corollary (part d: the duals are supported only where repair is
needed).** Split the states into blocks $`I`$ and $`J`$, and assume:

- (i) near $`\hat x`$, $`V(x) = V_I(x_I) + V_J(x_J)`$. This holds when
  no row of the clone couples $`I`$ and $`J`$, including the cuts
  already installed;
- (ii) $`\hat x_J \in F^J`$, and the only constraints active at
  $`\hat x_J`$ are box edges, all of them nudged.

Then $`\partial V_J(\hat x_J)`$ is the product of the intervals
$`[-c_i, 0]`$ (state $`i`$ on its lower edge) or $`[0, c_i]`$ (upper
edge) over the nudged states, and $`\{0\}`$ on the others. Maximising
$`g_J^\top d_J`$ over this set gives $`g_J = 0`$, so
**$`\sigma_J = 0`$**. The cut has support only on $`I`$.

**When it fails.**

1. **A block that is feasible but sits on a face that is not a box
   edge** (counterexample). Take
   $`F = \{x_1 \ge 2\} \times \{x_2 \ge 3\}`$ and $`\hat x = (1, 3)`$.
   - Block $`J = \{2\}`$ is feasible but sits exactly on its constraint.
     This is "a backtrack met the previous cut at equality" (the XM
     case), and it is also the cross-basin aggregation of
     #1029.
   - $`x_2`$ is inside its box, so it is not nudged and $`d_2 = 0`$.
   - $`\partial_2 V(\hat x) = [-1, 0]`$, and every element ties.
     HiGHS returns $`\sigma = (1, 1)`$.
   - The cut $`x_1 + x_2 \ge 5`$ is valid. The master can satisfy it by
     raising $`x_2`$ in the other basin, so the trial changes but the
     infeasible basin does not.
2. **A nudge larger than $`\bar s`$.** This is the consumed case, where
   the residual is smaller than the nudge. The dual is then a
   subgradient at $`y`$, not at $`\hat x`$, so Theorem 3 does not
   apply. The shrink restores separation (Theorem 2, point 5) but does
   not restore this support property.
3. **Several nudged states at once.** The selected $`g`$ maximises
   $`g^\top d`$ jointly. Without (i), it can trade one coordinate
   against another.
4. **The finite slack bounds of §9, G1.** Then $`\varphi_y \ne V`$ and
   Theorem 3 does not apply.

**What follows for the remedies in #1029.**

- *Split the cut by basin.* This is valid exactly when (i) holds. Then
  the cut per block,
  $`\sigma_I^\top x_I \ge \sigma_I^\top y_I + V_I(y_I)`$,
  dominates the aggregated cut, and Theorem 1 applies to each block.
  Any installed aggregated cut or coupling row breaks (i), and then
  splitting is not valid.
- *Perturb towards a core point.* Take $`d = x^\circ - \hat x`$, where
  $`x^\circ`$ is a point in the relative interior of the
  phase-$`(t-1)`$ state set, for example the last feasible trial. This
  generalises the edge nudge (Magnanti–Wong [11], Papadakos [12]). Every
  active face $`a^\top x \ge b`$ that $`x^\circ`$ satisfies strictly has
  $`a^\top d > 0`$, so Theorem 3 sets its multiplier to 0. That covers
  counterexample 1 as well.
- *Normalisation.* The FSZ normalisation [14] selects duals that belong
  to minimal infeasible subsystems. It is the cut-selection analogue of
  the elastic filter [9].

## 7. Finite termination of the forward repair

**Theorem 4.** Fix the scene. Assume A1–A7, exact arithmetic, unbounded
slacks, no margin and no zero-guard drop. Also assume that whenever a
nudge is used, it is accepted only if $`V(y) > W`$; otherwise the
un-nudged or shrunk solve is used. Then the forward pass with
backtracking adds only finitely many cuts. It ends in one of two ways:

- with a feasible trajectory; or
- at a phase where $`V(y) > 0`$ and $`\sigma = 0`$. This proves
  $`F_t = \emptyset`$ (PLP "holguras"), so the scene is infeasible from
  every state in $`B`$.

*Proof.*

1. **Finitely many cuts per clone.** Fix the set $`R`$ of installed rows
   of phase $`t`$. The dual polyhedron $`D`$ of the clone does not
   depend on $`y`$: $`y`$ enters only the dual objective, through
   $`\pi^\top y`$, and the box terms are constant. A basic optimal dual
   is a vertex $`v`$ of $`D`$. Write $`V(y) = \pi^\top y + q(v)`$. The
   cut is then $`\sigma^\top x \ge q(v)`$, which does not depend on
   $`y`$, so at most $`|\mathrm{vert}(D)|`$ cuts exist. A nudge only
   changes which vertex is chosen.
2. **Every cut is new.** The trial $`\hat x`$ is optimal for phase
   $`t-1`$, so it satisfies all cuts installed there. By Theorem 2 it
   violates the new cut ($`\Delta > 0`$). So the new cut is not one of
   the installed cuts.
3. **Induction from $`T`$ downwards.** $`R_T`$ is fixed, so phase $`T`$
   sends only finitely many cuts to $`T-1`$. So $`R_{T-1}`$ takes only
   finitely many values, and so on down to phase 1.
4. **Holguras.** If $`\sigma = 0`$, then $`0 \in \partial V(y)`$, so
   $`V \ge V(y) > 0`$ on $`B`$. $`\square`$

This is the argument of Van Slyke–Wets [1] and Birge [2], extended to
`+z` and to the box. Two features of the current code break it:

- With trial-dependent slack bounds, $`D`$ still does not depend on
  $`y`$, but the intercept gains the term
  $`\mu^\top(y - l) + \nu^\top(u - y)`$ from the bound multipliers. The
  family of possible cuts is then infinite, and $`\Delta \le 0`$ is
  possible (§5).
- With the margin and the drop of small duals, termination holds only
  up to tolerances.

Convergence of SDDP sampling with feasibility cuts (the optimality side)
is not covered by [4]–[6], which assume relatively complete recourse.
See Guigues [7].

## 8. Units and scaling in the code

The proof needs one thing: the cost $`c_i`$, the dual $`\sigma_i`$, the
state $`x_i`$ and the value $`V`$ must all be in the same physical
convention. The code checks out as follows (line numbers are those of
`origin/fix/elastic-fcut-edge-nudge-1029` at `f7413451d9`):

- **Slack cost per raw unit** is $`c_i \cdot \mathrm{col\_scale}(dep)`$
  (`compute_relaxation_specs`, `source/benders_cut.cpp`, the `unit`
  model). `add_cols_disposable` divides it by `scale_objective`. So
  $`V`$ = `get_obj_value()` is $`\sum_i c_i \times`$ (physical
  violation). Here $`c_i = 1`$, or the energy weight under
  `elastic_cost_model = energy`.
- **The dual.** `get_row_dual()` multiplies the raw dual by
  `scale_objective`, and the builder divides it by `col_scale(dep)`
  (`sigma_phys`). So $`|\sigma^{phys}_i| \le c_i`$ whenever the
  reduced-cost bound holds. `scale_objective` cancels. `cost_factor`,
  `elastic_penalty` and the phase discount do not enter the `unit`
  model.
- **The Lipschitz constant** of Lemma 1(c) is therefore
  $`c_i \in \{1, w_i\}`$ per physical unit, the same in every LP
  scaling.
- **The nudge water** is computed as
  $`\sum \mathrm{obj}_{raw} |\delta_{raw}| = W / \mathrm{scale\_objective}`$,
  and $`V`$ is computed the same way (`elastic_repair_raw`), so their
  ratio is consistent.
- **$`z_r`$ costs** $`f \cdot \mathrm{row\_scale}(r)`$ per raw unit,
  which is $`f`$ per physical unit of cut violation. Any $`f > 0`$
  keeps the cut valid.
- **The intercept point:** `v_hat_phys` = `col_sol_physical()` +
  `trial_nudge` × `col_scale(dep)` = (`trial_value` + `trial_nudge`)
  × `col_scale(dep)`, which is the right-hand side of the fixing row.
  There is no mismatch between the intercept and $`y`$.

## 9. Where the code needs more than the proof

| # | Where | What | Effect | Suggested change |
|---|-------|------|--------|------------------|
| G1 | `source/benders_cut.cpp:1166-1169` (`sdn_uppb`, `sup_uppb` = room to the box from the **trial**) | The slack upper bounds depend on the trial. With the nudge, `sup` ≤ δ is tight when the repair pulls the state back to the edge. | Duals with $`\lvert\sigma_i\rvert > c_i`$ (up to 93 × in the random check of §10). The cut may not cut off the trial (§5 counterexample). Theorem 3 does not apply, and the family of cuts is infinite (§7). | Under `elastic_recursive`, make the slacks unbounded above (the box on `dep` already holds the state). This gives $`\lvert\sigma\rvert \le c`$, $`\varphi = V`$, a finite family of cuts, and $`\Delta \ge V(\hat x) - 2W`$. |
| G2 | `include/gtopt/sddp_options_defaults.hpp:57` (`fcut-edge-nudge-shrink`, `non_negative`) and the commit text of 67454e72d4 | $`\kappa \ge 1/2`$ is accepted. The guarantee stated is $`\Delta \ge V(y)`$. | With $`\kappa \ge 1/2`$ there is no separation guarantee. The bound that is actually guaranteed is $`(1-2\kappa)V(\hat x)`$. | Limit the range to $`[0, 0.5)`$ and correct the comments in `retry_consumed_nudge` and `sddp.md`. |
| G3 | `source/benders_cut.cpp:1156-1158` (`width > 4·delta` gate on the **scaled** nudge) | A shrunk nudge can let through states that were not nudged before. Their free water is not in the measured `nudge_raw`. | $`W'`$ can exceed $`\kappa V(\hat x)`$. Only boxes narrower than about $`4 \cdot 10^{-5}`$ LP units are affected. | Gate on the unscaled nudge, or recompute $`W'`$ after the gate. |
| G4 | `source/benders_cut.cpp:3080` (`rhs += fact_eps·abs(rhs)`) | An outward (tightening) margin, proportional to $`\lvert\sigma^\top y + V\rvert`$, which grows with the storage levels rather than with $`V`$. | The cut is only $`\epsilon`$-valid. It can cut off feasible states by up to $`10^{-8}\lvert rhs \rvert`$. Colombia s3 p43: rhs ≈ 2604 hm³ gives a margin of 2.6e-5 hm³, larger than the repair $`V`$ = 1.2e-5 hm³. | Make the margin relative to $`V`$ (or to the LP tolerance), or document that the cut is $`\epsilon`$-valid. |
| G5 | `source/benders_cut.cpp:2997` (`abs(σ) < dual_eps` → drop the term) | The term $`\sigma_i(x_i - y_i)`$ is dropped, and the right-hand side is not corrected. | The cut is $`\epsilon`$-invalid by up to $`\lvert\sigma_i\rvert \max(y_i - l_i, u_i - y_i)`$ per dropped state. | A safe drop subtracts $`\sum_{\text{drop}} \lvert\sigma_i\rvert \max(y_i - l_i, u_i - y_i)`$ from the right-hand side. |
| G6 | `include/gtopt/benders_cut.hpp:1115`, `docs/methods/sddp.md:2294,2475-2482`, and the comments that cite "§17.2" | The citation reads "SIAM Review 2023 §17.2–17.3". | The `+Iz` problem and the cut are in **§17.1**, eqs. (17.1)–(17.3), of SIAM Review 67(3), 2025. §17.2 is *Penalization*. | Correct the citation. |
| G7 | `source/benders_cut.cpp:1639`, comment "α is intentionally NOT pinned" | A4 is assumed, not checked: if $`\alpha`$ is fixed (for example $`[0, 0]`$ at bootstrap) while an optimality cut is in the clone, the optimality cut becomes a constraint. | $`\varphi_y(x)`$ can be $`> 0`$ for a feasible $`x`$, and then the cut is **invalid**. | Assert in the clone that $`\alpha`$ is unbounded above whenever optimality cuts are present. |

## 10. Numerical check

A small script checks the claims above on toy LPs with SciPy's HiGHS
backend. It solves the clone of §2 exactly as written there, with the
slack bounds either as in the code (`trial`) or unbounded (`inf`). The
results:

1. **Random LPs** (300 instances, 4 states, 3 rows, $`c \in [0.5, 3]`$).
   - $`\max |V(t) - V(t')| / \sum c_i|t_i - t'_i|`$ is 0.957 (`trial`)
     and 1.000 (`inf`): the Lipschitz bound holds in both cases.
   - $`\max_i |\sigma_i| / c_i`$ is **92.8** with the bounds of the code
     and **1.000** with unbounded slacks.
   - The cut was valid at every sampled feasible point in both modes.
2. **The §5 counterexample** ($`k = 50`$). With the bounds of the
   code, HiGHS gives $`\sigma_1 = -50`$ and $`\Delta = -3.9\cdot10^{-3}`$.
   With unbounded slacks, $`\sigma_1 = -1`$ and
   $`\Delta = V(\hat x) = 10^{-3}`$.
3. **Tightness of $`1 - 2\kappa`$.** Take
   $`F = \{x_1 = a,\ x_2 \ge 5\}`$, $`\hat x = (0, 4)`$, and a nudge
   with $`W = \kappa V(\hat x)`$ for $`\kappa = 0.1`$. Then
   $`V(y)/V(\hat x) = 0.9`$ and $`\Delta / V(\hat x) = 0.8`$.
4. **The §6 counterexample.** HiGHS returns $`\sigma = (1, 1)`$, with a
   nonzero coefficient on the feasible block.

## 11. References

1. R. M. Van Slyke, R. Wets, "L-shaped linear programs with applications
   to optimal control and stochastic programming", *SIAM J. Appl.
   Math.* 17(4):638–663, 1969. doi:10.1137/0117061
2. J. R. Birge, "Decomposition and partitioning methods for multistage
   stochastic linear programs", *Oper. Res.* 33(5):989–1007, 1985.
   doi:10.1287/opre.33.5.989
3. J. R. Birge, F. Louveaux, *Introduction to Stochastic Programming*,
   2nd ed., Springer, 2011. doi:10.1007/978-1-4614-0237-4
4. M. V. F. Pereira, L. M. V. G. Pinto, "Multi-stage stochastic
   optimization applied to energy planning", *Math. Program.*
   52:359–375, 1991. doi:10.1007/BF01582895
5. A. Shapiro, "Analysis of stochastic dual dynamic programming method",
   *Eur. J. Oper. Res.* 209(1):63–72, 2011.
   doi:10.1016/j.ejor.2010.08.007
6. A. B. Philpott, Z. Guan, "On the convergence of stochastic dual
   dynamic programming and related methods", *Oper. Res. Lett.*
   36(4):450–455, 2008. doi:10.1016/j.orl.2008.01.013
7. V. Guigues, "SDDP for some interstage dependent risk-averse problems
   and application to hydro-thermal planning", *Comput. Optim. Appl.*
   57:167–203, 2014. doi:10.1007/s10589-013-9584-1
8. C. Füllner, S. Rebennack, "Stochastic dual dynamic programming and
   its variants: a review", *SIAM Review* 67(3):415–539, 2025,
   §17.1 (eqs. 17.1–17.3). doi:10.1137/23M1575093 (CC BY 4.0;
   preprint: Optimization Online, 2021)
9. J. W. Chinneck, E. W. Dravnieks, "Locating minimal infeasible
   constraint sets in linear programs", *ORSA J. Comput.* 3(2):157–168,
   1991. doi:10.1287/ijoc.3.2.157
10. J. W. Chinneck, *Feasibility and Infeasibility in Optimization*,
    Springer, 2008. doi:10.1007/978-0-387-74932-7
11. T. L. Magnanti, R. T. Wong, "Accelerating Benders decomposition:
    algorithmic enhancement and model selection criteria", *Oper. Res.*
    29(3):464–484, 1981. doi:10.1287/opre.29.3.464
12. N. Papadakos, "Practical enhancements to the Magnanti–Wong method",
    *Oper. Res. Lett.* 36(4):444–449, 2008.
    doi:10.1016/j.orl.2008.01.005
13. H. D. Sherali, B. J. Lunday, "On generating maximal nondominated
    Benders cuts", *Ann. Oper. Res.* 210:57–72, 2013.
    doi:10.1007/s10479-011-0883-6
14. M. Fischetti, D. Salvagnin, A. Zanette, "A note on the selection of
    Benders' cuts", *Math. Program.* 124:175–182, 2010.
    doi:10.1007/s10107-010-0365-7
15. R. Brandenberg, P. Stursberg, "Refined cut selection for Benders
    decomposition: applied to network capacity expansion problems",
    *Math. Methods Oper. Res.* 94:383–412, 2021.
    doi:10.1007/s00186-021-00756-8
16. M. Hosseini, J. G. Turner, "Deepest cuts for Benders decomposition",
    arXiv:2110.08448, 2024. <https://arxiv.org/abs/2110.08448>

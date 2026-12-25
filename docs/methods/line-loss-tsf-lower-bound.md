# `tangent_signed_flow` PWL shapes: tangent placement and secants

How the PWL shape of the `tangent_signed_flow` loss rows changes its accuracy
against the AC optimal power flow, and what they cost in LP size.  The
options are `line_losses_tangent_points` and `line_losses_pwl`
([Planning Options](../planning-options.md), formulation in
[Mathematical Formulation](../formulation/mathematical-formulation.md),
"PWL variants").  `line_losses_pwl` was called
`line_losses_lower_bound` before; the old key is still accepted with a
deprecation warning.  Only `tangent` is a lower bound of `c·f²` (outer
approximation); `secant` is an inner approximation that overestimates.

## The variants

`tangent_signed_flow` books the loss `ℓ` of a line between an upper
chord on the |f| proxy `v` and K lower-bound rows; `K = loss_segments`
counts pieces over the whole signed range `[−F, +F]`: K = 8 (4 per
direction), m = K/2 pieces per flow direction.  With `c = R/V²`:

| variant | option | rows per line-block | error of `ℓ` vs `c·f²` | at `±F` |
|---|---|---|---|---|
| tangent, `midpoint` (default) | — | K | under, ≤ `c·(F/K)²` | under `c·(F/K)²` |
| tangent, `rating` | `line_losses_tangent_points = rating` | K | under, ≤ `c·(F/2m)²` | exact |
| tangent, `minimax` | `line_losses_tangent_points = minimax` | K | under, ≤ `c·F²/(2m+1)²` | under `c·F²/(2m+1)²` |
| secant | `line_losses_pwl = secant` | K/2 | over, ≤ `c·F²/(4m²)` | exact |
| centered | `line_losses_pwl = centered` | K/2 | ±`c·F²/(8m²)` (equi-oscillating) | under `c·F²/(8m²)` |
| mean_value | `line_losses_pwl = mean_value` | K (±f pairs) | `[−c·w²/6, +c·w²/12]`, zero mean per piece | under `c·w_m²/6` |
| P2L | `mean_value` + `line_losses_secant_nodes = quadratic` | K (±f pairs) | as `mean_value`, `w_j = F·(2j−1)/m²` | under `c·w_m²/6` |

`ℓ ≥ 0` is the tangent at `f = 0`, so `rating` and `minimax` place all
their points away from 0.  `minimax` spaces them at `F/(m + ½)`, which
makes the error equal at every intersection and at the rating (K = 8:
1/81 of `c·F²` against 1/64; K = 16: 1/289 against 1/256).  The secants
go through `(x_j, c·x_j²)` with `x_j = j·F/m` and sit on `v`, one row
per piece, so the secant model has K/2 fewer rows than the tangents at
the same K.  The tangents converge from below, the secants from above.
`centered` lowers every secant by `c·w²/8` (`w = F/m`, each piece by
its own width): with the floor `ℓ ≥ 0` it is exact at 0, and the error
equi-oscillates at `±c·w²/8`, half the bound of the secants or the
midpoint tangents, with the rows of `secant`.  Lowering by `c·w²/4`
would give exactly the midpoint tangents; `c·w²/8` is the minimax in
absolute error.  It targets `c·f²` itself, not the AC loss.
`centered` is not unbiased, even for flows spread evenly over a piece:
the secant over-states `c·f²` by `c·w²/6` on average, so the centered
piece keeps `+c·w²/24` per piece, a large share of the loss when most
flows sit in the first piece.  `mean_value` lowers
the secants by `c·w²/6` instead (the least-squares line per piece; zero
mean error, but below `c·f²` near the nodes, so neither `centered` nor
`mean_value` is a bound of `c·f²`), and `line_losses_secant_nodes =
quadratic` narrows the pieces near zero flow (`x_j = F·(j/m)²`).  The
two together (P2L, K = 16) keep the error aggregated over typical flow
densities below 0.1 % of `c·f²`.
`mean_value` always sits on the signed flow: no |f| proxy, chord or
λ ladder, the loss column bound `c·F²` the only upper limit
([formulation](../formulation/mathematical-formulation.md)).

## Accuracy against the AC-OPF

Setup: IEEE 118 and IEEE 300 from MATPOWER 8.0 (BSD-licensed data),
one snapshot, in the setting of Eldridge, O'Neill and Castillo [1]:
20-segment convex PWL costs through the MATPOWER quadratic costs, shunt
conductances as constant-power load.  Every branch is rated
`tmax = 2·|f| + 10` MW, `|f|` from the DC power flow at the MATPOWER
dispatch, so a few lines bind.  Reference: the polar AC-OPF of the same
rated network (PowerModels with Ipopt, `tol = 1e-9`).  The rated cases
and the AC-OPF LMPs are committed under
`integration_test/cases/line_loss_accuracy_ieee/`.  Metrics:

- LP loss: generation − load, in % of the load.  In brackets, the AC
  loss of the LP's own dispatch (AC power flow with the LP generation
  fixed, the slack bus absorbing the mismatch).
- MAPE: mean absolute percentage error of the bus duals against the
  AC-OPF LMPs.
- LP size: rows and columns added per line and block over the lossless
  LP (IEEE 300, all lines counted).

Solver: HiGHS 1.16.  `loss_thermal_cost = 0.1`,
gtopt defaults otherwise.  "pieces/dir" is m = K/2 for
`tangent_signed_flow`.  For `piecewise` the K column is its
`loss_segments`, which counts segments **per direction** in that mode,
so there pieces/dir = K.

| model | K | pieces/dir | IEEE 118 LP loss % (AC) | IEEE 118 MAPE % | IEEE 300 LP loss % (AC) | IEEE 300 MAPE % | +rows / +cols per line-block |
|---|---|---|---|---|---|---|---|
| AC-OPF reference | | | 1.80 | | 1.26 | | |
| piecewise (secants, upper bound) | 4 | 4 | 2.10 (2.09) | 0.42 | 1.37 (1.36) | 1.11 | 3.4 / 9.3 |
| TSF tangent, midpoint (default) | 6 | 3 | 1.73 (2.09) | 0.73 | 1.18 (1.33) | 1.39 | 7.6 / 1.7 |
| TSF tangent, rating | 6 | 3 | 1.83 (2.10) | 0.45 | 1.22 (1.38) | 1.11 | 7.6 / 1.7 |
| TSF tangent, minimax | 6 | 3 | 1.77 (2.11) | 0.40 | 1.23 (1.38) | 1.07 | 7.6 / 1.7 |
| TSF secant | 6 | 3 | 2.10 (2.07) | 0.72 | 1.39 (1.34) | 1.42 | 5.1 / 1.7 |
| TSF tangent, midpoint (default) | 8 | 4 | 1.87 (2.10) | 0.37 | 1.24 (1.36) | 1.06 | 9.3 / 1.7 |
| TSF tangent, rating | 8 | 4 | 1.77 (2.05) | 0.44 | 1.24 (1.36) | 1.17 | 9.3 / 1.7 |
| TSF tangent, minimax | 8 | 4 | 1.82 (2.05) | 0.53 | 1.23 (1.34) | 1.17 | 9.3 / 1.7 |
| TSF secant | 8 | 4 | 2.07 (2.09) | 0.38 | 1.35 (1.36) | 1.10 | 5.9 / 1.7 |
| TSF tangent, midpoint (default) | 16 | 8 | 1.84 (2.04) | 0.34 | 1.27 (1.37) | 1.06 | 16.0 / 1.7 |
| TSF tangent, rating | 16 | 8 | 1.90 (2.11) | 0.33 | 1.27 (1.36) | 0.95 | 16.0 / 1.7 |
| TSF tangent, minimax | 16 | 8 | 1.87 (2.07) | 0.35 | 1.27 (1.36) | 0.97 | 16.0 / 1.7 |
| TSF secant | 16 | 8 | 1.90 (2.04) | 0.34 | 1.30 (1.37) | 1.07 | 9.3 / 1.7 |
| TSF centered | 6 | 3 | 1.91 (2.08) | 0.72 | 1.29 (1.34) | 1.41 | 5.1 / 1.7 |
| TSF centered | 8 | 4 | 1.97 (2.10) | 0.38 | 1.29 (1.36) | 1.07 | 5.9 / 1.7 |
| TSF centered | 16 | 8 | 1.87 (2.04) | 0.34 | 1.28 (1.37) | 1.07 | 9.3 / 1.7 |

Every row, `centered` included, is a HiGHS 1.16 optimum; the AC column
is the AC power flow at that LP dispatch as above.

## Findings

1. **The secants book the AC loss level.**  The DC quadratic `c·f²`
   itself is only 0.91–0.95× the AC loss of the same dispatch (reactive
   flows and voltages below 1 pu are not in it).  The secants' over-
   estimate offsets that: the secant LP loss is 0.99× the AC loss of its
   own dispatch at 4 pieces per direction on both networks (1.01–1.04×
   at 3, 0.93–0.95× at 8), against 0.83–0.93× for the tangents.  At
   4 pieces per direction (K = 8) the secants match `piecewise` with 4
   segments in loss and LMP error (0.38 % / 1.10 % vs 0.42 % / 1.11 %)
   with 5.9 rows and 1.7 columns per line-block instead of 3.4 rows and
   9.3 columns.
2. **Fewer rows for the same pieces.**  The secants sit on the |f|
   proxy, one row per piece, so K = 8 secants cost 5.9 rows per
   line-block against 9.3 for the K = 8 tangents (−37 %), and K = 16
   secants cost what the K = 8 tangents cost.
3. **`midpoint` is weak at 3 pieces per direction.**  K = 6, the
   `plp2gtopt` default, gives 0.73 % / 1.39 % with `midpoint`.  The same
   LP with `minimax` points gives 0.40 % / 1.07 %, and `rating` 0.45 % /
   1.11 %: the free tangent at 0 and a point at or near the rating
   remove the largest errors at no cost.  The secants do not help at
   3 pieces (0.72 % / 1.42 %).
4. **At 4 or more pieces per direction the LMP errors converge.**  From
   K = 8 on, every variant lands at 0.33–0.53 % on IEEE 118 and
   0.95–1.17 % on IEEE 300.  The differences there are within the
   noise of which piece binds on the few congested lines, not a
   ranking (IEEE 300 keeps ~1 % for every lossy model, set by its
   binding lines).
5. **The two families bracket `c·f²`.**  Tangents under-book and
   secants over-book it by bounds of the same order (`c·F²/K²`); at
   K = 16 both are within 1–3 % of `c·f²` at their dispatch, and the
   remaining gap to the AC loss is the DC model's own.

6. **`centered` books `c·f²`, not the AC loss.**  Its LP loss is
   1.00–1.03× `c·f²` at its own dispatch on both networks (secant:
   1.05–1.08×), which is 0.92–0.96× the AC loss, like the DC quadratic
   itself.  The LMP errors are those of the secants at the same K
   (0.72 / 1.41 % at K = 6, 0.38 / 1.07 % at K = 8, 0.34 / 1.07 % at
   K = 16): halving the PWL error does not move the prices on these
   networks.

## Recommendation

- `plp2gtopt` generates `centered` with K = 8 (4 per direction) on
  every lossy line, including `Num.Tramos = 1` lines.
- With tangents at 3 pieces per direction (K = 6 (3 per direction), the
  previous `plp2gtopt` default), use
  `line_losses_tangent_points = minimax`: same LP size, LMP error of
  `piecewise` with 4 segments per direction.
- When the loss level matters (energy balance, loss totals against an
  AC reference) or rows are the constraint, use
  `line_losses_pwl = secant` with K = 8 (4 per direction): unbiased loss level, LMP error of the K = 8 tangents, 37 %
  fewer loss rows.
- When the target is the DC quadratic `c·f²` itself (comparison with a
  QP / exact DC-loss model), use `line_losses_pwl = centered`: half the
  PWL error of `secant` at the same LP size.
- More than 4 pieces per direction does not improve the prices on
  these networks.

## References

[1] B. Eldridge, R. O'Neill, A. Castillo, "An Improved Method for the DCOPF
With Losses", IEEE Trans. Power Systems 33(4):3779-3788, 2018,
doi:10.1109/TPWRS.2017.2776081.

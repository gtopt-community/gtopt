# Line-loss accuracy against AC losses

How close each DC line-loss model of gtopt (`line_losses_mode` ×
`loss_segments`) comes to the AC losses and to the AC-OPF prices, and what
it costs in LP size.  This is the measurement behind the `loss_segments`
default (4 since 1.2.0, was 1) and plp2gtopt's `--single-tramo-segments`.

## Setup

- **Networks**: MATPOWER 8.0 `case14`, `case118` and `case300`, one 1-hour
  snapshot, in the setting of Eldridge, O'Neill and Castillo [1]: the
  quadratic costs become 20-segment convex piecewise-linear costs and bus
  shunt conductances become constant-power load, identically in the gtopt
  case and in the AC-OPF input (the `cases/ac_lmp_ieee300` recipe of the
  AC-transmission work, extended to the three networks).
- **AC reference**: PowerModels polar AC-OPF with Ipopt.  AC-OPF losses:
  IEEE 14 9.66 MW (3.73 % of the load), IEEE 118 76.2 MW (1.80 %),
  IEEE 300 301.0 MW (1.28 %, as in [1]).  The lossless gtopt dispatch
  reproduces the PowerModels DC-OPF objective on all three.
- **Ratings**: MATPOWER gives these networks no line ratings, and the loss
  models are sized by the rating (`tmax`, or `loss_envelope` when set).
  Two settings:
  - *rated*: `tmax = 2·|f| + 10` MW, where `f` is the DC flow at the
    MATPOWER dispatch.  The mean loading at the optimum is 0.34-0.43;
    at most 1 (IEEE 14), 2 (IEEE 118) and 8 (IEEE 300) lines bind, so the
    LMPs also carry some congestion that the unlimited AC-OPF does not.
  - *unrated*: `tmax = 5·|f| + 200` MW, as in [1] (no limit binds).  Every
    flow is far below its rating, which is the worst case for a model sized
    by the rating.
- **Metrics**:
  - LP loss: generation − load, in % of the load.  In brackets, the AC
    loss of the LP's own dispatch: an AC power flow with the LP generation
    fixed and the slack bus absorbing the mismatch.
  - LMP error: MAPE of the bus duals against the AC-OPF LMPs.
  - LP size: rows and columns added per line over the lossless LP (one
    block).
- gtopt defaults otherwise (`loss_thermal_cost = 0.1`).
  `bidirectional` and `adaptive` build the same LP as `piecewise` on these
  fixed lines, and `equal_error` builds the same LP as `uniform` (an alias,
  see `LinePwlLayout`), so these are not listed.

## Results: rated lines (`tmax = 2·|f| + 10`)

| mode | K | +rows / +cols per line | IEEE 14 loss % (AC) | IEEE 14 MAPE % | IEEE 118 loss % (AC) | IEEE 118 MAPE % | IEEE 300 loss % (AC) | IEEE 300 MAPE % |
|---|---|---|---|---|---|---|---|---|
| none | - | 0.0 / 0.0 | 0.00 (5.13) | 2.69 | 0.00 (3.19) | 2.30 | 0.00 (1.71) | 3.95 |
| single secant (`loss_segments = 1`) | 1 | 0.0 / 0.8 | 8.81 (2.68) | 0.86 | 4.54 (1.79) | 1.76 | 2.96 (1.46) | 2.90 |
| piecewise, uniform | 2 | 3.4 / 5.9 | 4.93 (3.58) | 0.54 | 2.69 (2.34) | 0.63 | 1.58 (1.47) | 1.11 |
| piecewise, uniform | 4 | 3.4 / 9.3 | 4.36 (3.64) | 0.18 | 2.10 (2.09) | 0.42 | 1.37 (1.36) | 1.11 |
| piecewise, uniform | 8 | 3.4 / 16.0 | 3.92 (3.50) | 0.35 | 1.92 (2.03) | 0.38 | 1.32 (1.36) | 1.08 |
| piecewise, uniform | 12 | 3.4 / 22.7 | 3.77 (3.42) | 0.12 | 1.90 (2.03) | 0.42 | 1.30 (1.36) | 1.08 |
| piecewise, midpoint | 4 | 3.4 / 9.3 | 3.97 (3.68) | 0.18 | 1.90 (2.10) | 0.39 | 1.25 (1.36) | 1.08 |
| piecewise, midpoint | 8 | 3.4 / 16.0 | 3.81 (3.50) | 0.32 | 1.87 (2.03) | 0.38 | 1.29 (1.36) | 1.07 |
| piecewise_direct | 4 | 0.0 / 5.9 | 4.37 (3.66) | 0.18 | 2.10 (2.09) | 0.41 | 1.37 (1.36) | 1.10 |
| tangent_signed_flow | 2 | 4.2 / 1.7 | 2.96 (3.19) | 1.18 | 1.47 (1.99) | 0.76 | 1.15 (1.33) | 1.68 |
| tangent_signed_flow | 4 | 5.9 / 1.7 | 3.35 (3.74) | 0.61 | 1.85 (2.41) | 0.58 | 1.10 (1.44) | 1.19 |
| tangent_signed_flow | 6 | 7.6 / 1.7 | 3.02 (3.19) | 0.81 | 1.73 (2.09) | 0.73 | 1.18 (1.33) | 1.39 |
| tangent_signed_flow | 8 | 9.3 / 1.7 | 3.90 (3.71) | 0.20 | 1.87 (2.10) | 0.37 | 1.24 (1.36) | 1.06 |
| tangent_signed_flow | 12 | 12.6 / 1.7 | 3.78 (3.57) | 0.16 | 1.85 (2.05) | 0.43 | 1.25 (1.35) | 1.05 |

The LP size columns are for IEEE 300, one block; they are per line, counting
the lossless lines too.  IEEE 300 AC-OPF loss: 1.28 %.

## Results: unrated lines (`tmax = 5·|f| + 200`)

| mode | K | +rows / +cols per line | IEEE 14 loss % (AC) | IEEE 14 MAPE % | IEEE 118 loss % (AC) | IEEE 118 MAPE % | IEEE 300 loss % (AC) | IEEE 300 MAPE % |
|---|---|---|---|---|---|---|---|---|
| none | - | 0.0 / 0.0 | 0.00 (5.13) | 2.69 | 0.00 (3.19) | 2.30 | 0.00 (n/c) | 3.94 |
| single secant (`loss_segments = 1`) | 1 | 0.0 / 0.8 | 15.37 (0.42) | 13.89 | 11.10 (1.21) | 10.12 | 10.20 (n/c) | 662.63 |
| piecewise, uniform | 2 | 3.4 / 5.9 | 14.08 (1.43) | 5.77 | 6.45 (1.32) | 4.00 | 4.72 (n/c) | 292.54 |
| piecewise, uniform | 4 | 3.4 / 9.3 | 8.71 (2.68) | 2.28 | 4.08 (1.74) | 1.53 | 2.43 (n/c) | 5.98 |
| piecewise, uniform | 8 | 3.4 / 16.0 | 5.12 (3.57) | 0.92 | 2.42 (2.02) | 0.45 | 1.49 (n/c) | 1.92 |
| piecewise, uniform | 12 | 3.4 / 22.7 | 4.01 (3.08) | 0.73 | 2.17 (2.09) | 0.41 | 1.38 (n/c) | 1.26 |
| piecewise, midpoint | 4 | 3.4 / 9.3 | 3.07 (3.22) | 0.75 | 1.56 (2.06) | 0.63 | 1.13 (n/c) | 1.00 |
| piecewise, midpoint | 8 | 3.4 / 16.0 | 3.39 (3.79) | 0.79 | 1.66 (2.07) | 0.41 | 1.15 (n/c) | 0.71 |
| piecewise_direct | 4 | 0.0 / 5.9 | 8.71 (2.68) | 2.27 | 4.08 (1.74) | 1.52 | 2.44 (1.40) | 5.96 |
| tangent_signed_flow | 2 | 4.2 / 1.7 | 0.00 (5.13) | 2.69 | 0.00 (3.19) | 2.29 | 0.00 (n/c) | 3.93 |
| tangent_signed_flow | 4 | 5.9 / 1.7 | 0.53 (4.21) | 1.32 | 0.34 (2.59) | 1.27 | 0.51 (n/c) | 1.69 |
| tangent_signed_flow | 6 | 7.6 / 1.7 | 2.02 (3.29) | 1.08 | 1.19 (2.15) | 0.77 | 1.00 (n/c) | 1.26 |
| tangent_signed_flow | 8 | 9.3 / 1.7 | 2.98 (3.23) | 0.71 | 1.57 (2.09) | 0.60 | 1.12 (n/c) | 0.95 |
| tangent_signed_flow | 12 | 12.6 / 1.7 | 3.46 (3.75) | 0.63 | 1.70 (2.16) | 0.40 | 1.10 (n/c) | 1.10 |

`n/c`: the AC power flow at that dispatch did not converge (IEEE 300 has
no slack reserve for such re-dispatch).  The single secant and two uniform
segments shed load on IEEE 300 (10.4 MW and 1.8 MW, priced at
`demand_fail_cost`, hence the MAPE of 663 % and 293 %).  On a high-R,
low-voltage branch with the loose rating, the secant loss factor
`R·tmax/V²` reaches 1, so delivering 1 MW costs more than 1 MW.  gtopt
warns once per line when a single secant has a loss factor ≥ 0.2
(`line_losses: line '…' uses a single loss secant`).

## Findings

1. **The single secant is the worst lossy model.**  With
   `loss_segments = 1` every mode falls back to `linear`
   (`λ = R·fmax/V²`), which books the chord of the loss parabola at the
   rating.  On rated lines that is 2.0-3.3× the AC loss of the same
   dispatch.  On unrated lines the LP loss is 10-15 % of the load, against
   1.3-3.7 % AC, and the LMPs are further from the AC-OPF than the
   lossless model's (10-14 % MAPE, and shed load on IEEE 300).  The
   ~2× seen on a real 2-year case is the same effect.
2. **Uniform secants converge from above.**  The loss is always an upper
   bound.  On rated lines K = 4 books 1.0-1.2× the AC loss, with LMP
   errors of 0.2-0.4 % (1.1 % on IEEE 300, where the 8 binding lines
   leave every lossy model at about 1.05-1.1 %).  On unrated lines it needs K ≥ 8.
   `piecewise_direct` gives the same losses and prices as `piecewise`
   with no extra rows, but it is not arbitrage-safe (see `LineLossesMode`).
3. **`midpoint` removes the bias at the same LP size.**  At K = 4 it is
   the closest secant model on unrated lines (0.76-0.95× AC).  It keeps
   the negative-LMP caveat of its inequality row, so it stays opt-in.
4. **`tangent_signed_flow` converges from below.**  It has the fewest
   columns, and its rows grow with K.  Its tangents span `[−fmax, fmax]`:
   with K = 2 every flow below `fmax/4` books no loss, which on unrated
   lines is every flow (0 % loss).  On rated lines K = 6 books 0.83-0.95×
   the AC loss and K ≥ 8 0.9-1.05×.
5. **The rating matters as much as K.**  Every model is sized by
   `tmax` / `loss_envelope`.  A loose rating pushes the secants up and
   the tangents down.  With unrated or generously rated data, set
   `loss_envelope` near the expected flow range.

## Invariant: no model prices below the lossless optimum

Every loss model books its loss as withdrawals `ℓ ≥ 0`.  The lossless
optimum `V(d)` is convex in the withdrawals `d`, with the LMPs `λ` as a
subgradient, so `V(ℓ) ≥ V(0) + λᵀℓ ≥ V(0)` whenever the lossless LMPs are
non-negative.  On such a network no mode, segment count, layout or
`loss_thermal_cost` may return an objective below the lossless one.  A
negative (signed) loss booking breaks this: on IEEE 300, an AC-check loss
correction without an LP loss model went negative and produced phantom
generation, an LMP of −20.7 $/MWh and an objective below the lossless
optimum.  `test/source/test_line_losses_lossless_bound.cpp` checks the
bound for 7 modes × K ∈ {1, 2, 3, 4, 8, 12} × 4 layouts × two
`loss_thermal_cost` values.  It also checks that the net booked loss stays
≥ 0 under negative and counter-flow prices, where the objective bound
does not apply.

## Defaults

- **gtopt**: `loss_segments` defaults to 4.  `line_losses_mode = adaptive`
  then resolves to `piecewise` (uniform secants, an upper bound with an
  equality loss row) for fixed lines.  `loss_segments = 1` restores the
  previous single secant.
- **plp2gtopt**: keeps `tangent_signed_flow` with `--loss-tangents double`
  (K = 2·Num.Tramos: 6 for the usual Num.Tramos = 3, 0.83-0.95× the AC loss
  at rated loadings).  It now always writes `loss_segments` on lossy lines,
  so gtopt's default never decides.  Lines with Num.Tramos = 1, which PLP
  models as a single secant, get `--single-tramo-segments` (default 4;
  `1` keeps PLP's secant; `piecewise_direct` always keeps 1).
  `--loss-tangents 12` (4 tangents per tramo for Num.Tramos = 3) reaches
  0.9-1.05× for about 6 more rows per line-block.

## Running a case without losses

Per-line values win over the global ones: a case whose lines carry
`use_line_losses: true` (as `ose2gtopt` writes) keeps its losses under
`--set model_options.use_line_losses=false` or
`line_losses_mode=none`, and the build warns with the count of such
lines.  To compare with a lossless run use `--no-line-losses`, i.e.
`use_line_losses = false` plus `model_options.line_losses_override =
true`, which applies the global switch to every line.  The override
also forces a global `line_losses_mode` on every line.

## References

[1] B. Eldridge, R. O'Neill, A. Castillo, "An Improved Method for the DCOPF
With Losses", IEEE Trans. Power Systems 33(4):3779-3788, 2018,
doi:10.1109/TPWRS.2017.2776081 (FERC staff paper, 2016,
https://www.osti.gov/servlets/purl/1340633).

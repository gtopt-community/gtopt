# ieee9b_tsf_lower_bound

The PWL shapes of the `tangent_signed_flow` loss rows on a congested
lossy line (`line_losses_pwl`, formerly `line_losses_lower_bound`):
`line_losses_tangent_points` (`midpoint`, `rating`, `minimax`) and
`line_losses_pwl = secant` / `centered`.

The network is `cases/ieee9b_line_limit/flow` (MATPOWER / pandapower
`case9`, linear costs, line 5–6 limited to 120 MW and binding;
`loss_segments` K = 8 (4 per direction),
`loss_thermal_cost = 0`; see that README for the source and the AC-OPF
reference).  Only the two options change:

| Directory | Option | Lower bound of `ℓ` on line 5–6 |
|-----------|--------|--------------------------------|
| `midpoint/` | defaults | tangents at `±F/8, ±3F/8, ±5F/8, ±7F/8`: short by `c·F²/64` at the rating |
| `rating/` | `line_losses_tangent_points = rating` | tangents at `±F/4 … ±F`: exact at the rating |
| `minimax/` | `line_losses_tangent_points = minimax` | tangents at `±j·F/4.5`: short by at most `c·F²/81` |
| `secant/` | `line_losses_pwl = secant` | 4 secants per direction: exact at 0 and at the rating, over by at most `c·F²/64` |
| `centered/` | `line_losses_pwl = centered` | the 4 secants lowered by `c·w²/8` (`w = F/4`): exact at 0, ±`c·F²/128`, under by `c·F²/128` at the rating |

CTest: `ieee9b_tsf_lower_bound_<variant>` (goldens from HiGHS 1.16,
`deterministic_parallel`).

## Results

Line 5–6 carries 120 MW (mid-line flow, B→A) at its limit in every run.
HiGHS 1.16.  AC: the pandapower
AC-OPF of `cases/ieee9b_line_limit`.

| | P sending 5–6 [MW] | Loss 5–6 [MW] | Total loss [MW] | LMP bus 6 | LMP bus 5 | Cost [$/h] |
|-|----|----|----|----|----|----|
| AC-OPF | 124.59 | 5.62 | 10.27 | 1.001 | 1.611 | 378.30 |
| `midpoint` | 122.76 | 5.53 | 9.73 | 1.000 | 1.598 | 381.08 |
| `rating` | 122.81 | 5.62 | 9.44 | 1.000 | 1.570 | 380.65 |
| `minimax` | 122.77 | 5.55 | 9.46 | 1.000 | 1.620 | 380.69 |
| `secant` | 122.81 | 5.62 | 10.49 | 1.000 | 1.586 | 382.10 |
| `centered` | 122.79 | 5.57 | 10.09 | 1.000 | 1.586 | 381.57 |

The congested line sits at its rating, where `rating` and `secant` are
exact (`c·F² = 5.616` MW, the AC loss of the line) and `midpoint` books
1/64 less.  On the unloaded lines the tangents book less than `c·f²`
and the secants more, so the total loss brackets the AC value from
both sides.  `centered` books `c·F²/128 = 0.044` MW less than `c·F²`
at the rating and lands between the two families on the total.
`midpoint` reproduces the `ieee9b_line_limit_flow` golden
exactly (same LP).

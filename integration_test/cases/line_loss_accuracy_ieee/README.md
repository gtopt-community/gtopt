# line_loss_accuracy_ieee — loss PWL accuracy on IEEE 118 / 300

Large-tier integration test of `line_losses_pwl` (`secant`, `centered`)
under `tangent_signed_flow` with `loss_segments` K = 8 (4 per
direction).  `check_loss_accuracy.py` solves each case and checks, against
the bands measured in
[docs/methods/line-loss-tsf-lower-bound.md](../../../docs/methods/line-loss-tsf-lower-bound.md):

- the LP loss (generation − load) in % of the load;
- the LP loss over `Σ c·f²` at the LP's own flows (`c = R/V²`): `secant`
  over-books the quadratic (1.05–1.08×), `centered` books it within
  `c·w²/8` per line (1.01–1.02×);
- the MAPE of the bus duals against the AC-OPF LMPs;
- `centered` books less than `secant` (same rows, each lowered).

CTest: `line_loss_accuracy_case118`, `line_loss_accuracy_case300`
(labels `integration;line_losses;slow`, registered with
`GTOPT_BUILD_INTEGRATION_TESTS`).  Each solves two LPs in seconds.

## Data (public literature)

- Networks: MATPOWER 8.0 `case118` and `case300`
  (github.com/MATPOWER/matpower, `data/`; BSD 3-clause, Copyright (c)
  1996-2024, Power Systems Engineering Research Center (PSERC) and
  contributors), in the setting of Eldridge, O'Neill and Castillo,
  "An Improved Method for the DCOPF With Losses", IEEE TPWRS 33(4):
  3779-3788, 2018, doi:10.1109/TPWRS.2017.2776081: one snapshot,
  20-segment convex PWL costs through the MATPOWER quadratic costs,
  shunt conductances as constant-power load (see
  `cases/ac_lmp_ieee300/make_case.py`).  Rated variant: every branch has
  `tmax = 2·|f| + 10` MW, `|f|` from the DC power flow at the MATPOWER
  dispatch, so a few lines bind.  `<case>_rated.json.gz` is that gtopt
  case (minified JSON).
- `<case>_acopf_lmp.csv`: AC-OPF bus LMPs [$/MWh] of the same network
  and ratings (PowerModels polar AC-OPF, Ipopt `tol = 1e-9`), computed
  for the accuracy comparison.  AC-OPF loss: 1.80 % (118), 1.26 % (300).

## Measured values (HiGHS 1.16)

| case | pwl | LP loss % | LP / c·f² | MAPE % |
|---|---|---|---|---|
| IEEE 118 | secant | 2.07 | 1.08 | 0.38 |
| IEEE 118 | centered | 1.97 | 1.02 | 0.38 |
| IEEE 300 | secant | 1.35 | 1.05 | 1.10 |
| IEEE 300 | centered | 1.29 | 1.01 | 1.07 |

```bash
python check_loss_accuracy.py --gtopt <build>/standalone/gtopt --case case118
```

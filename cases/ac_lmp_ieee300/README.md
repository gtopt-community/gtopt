# ac_lmp_ieee300 — DC-model LMPs against AC-OPF LMPs (IEEE 300)

Validation of the loss pricing of the DC model and of the AC check loss
updates (`ac_check_loss_update`), after Eldridge, O'Neill and Castillo,
"An Improved Method for the DCOPF With Losses", IEEE TPWRS 33(4),
3779-3788, 2018, doi:10.1109/TPWRS.2017.2776081 (FERC staff paper,
2016, https://www.osti.gov/servlets/purl/1340633): MATPOWER `case300`,
no line ratings (uncongested), one snapshot; the bus LMPs of each DC
model are compared with the AC-OPF LMPs by their mean absolute
percentage error (MAPE).

The network is downloaded on demand from MATPOWER 8.0 and not
redistributed.  `make_case.py` writes the gtopt case and the AC-OPF
input with the same two edits (see its docstring): 20-segment convex
piecewise-linear costs through the MATPOWER quadratic costs, and bus
shunt conductances as constant-power load.

```bash
python make_case.py --out-dir run                    # needs numpy
julia --project=<env: PowerModels, Ipopt> acopf_reference.jl \
      run/case300_lmp.m run/acopf_lmp.csv            # AC-OPF + DC-OPF
ulimit -c unlimited
cd run
gtopt -s ac_lmp_ieee300.json --set output_directory=tsf12
gtopt -s ac_lmp_ieee300.json --set output_directory=lf \
  --set model_options.ac_check=derate \
  --set model_options.ac_check_loss_update=loss_factors
python ../compare_lmp.py acopf_lmp.csv tsf12=tsf12 lf=lf
```

The reference AC-OPF (PowerModels polar AC, Ipopt) reaches 719 850 \$/h
(MATPOWER's quadratic-cost optimum is 719 725 \$/h), losses 301 MW
(1.28 % of the load), LMPs 37.07-46.68 \$/MWh (the paper: 37.19-46.76).
The lossless gtopt DC dispatch reproduces the PowerModels DC-OPF
objective (706 387 \$/h) and its single 40.03 \$/MWh price.

Results (MAPE against the AC-OPF LMPs):

| model | MAPE % | max err [\$/MWh] | paper |
|---|---|---|---|
| lossless DC (`line_losses_mode = none`) | 3.94 | 6.65 | 3.77 (DCOPF) |
| DC, 12 tangents of R f²/V² (`tangent_signed_flow`) | 1.10 | 2.68 | 1.54 (DCOPF-Q) |
| + `ac_check = derate`, `loss_update = constant` | 1.33 | 2.80 | |
| + `ac_check = derate`, `loss_update = tangent` | 1.74 | 4.19 | |
| + `ac_check = derate`, `loss_update = loss_factors` | 1.32 | 2.82 | 0.24 (DCOPF-L) |

Derate runs: 10 iterations, `ac_check_blocks = all`; every run ends
AC-feasible.  `constant` and `loss_factors` settle (max change 0.18 /
0.15 MW at step 0.5); `tangent` is damped to a step of 0.16 and still
moves 0.5 MW (see docs/methods/monolithic.md §4.6 for why).  None of
them beats the 12-tangent LP itself here.  The derate books the AC loss
at the LP dispatch, while the AC-OPF prices it at its own (different)
dispatch.  The paper's DCOPF-L (0.24 %) takes its loss factors from the
AC-OPF point.

Without LP losses (`line_losses_mode = none`), every derate mode gives
3.68 %.  On a line without LP loss the booking would be the whole loss,
linear in the signed flow, so any slope c > 0 makes c·s·f + (L_AC −
c|f0|) negative at small or reversed flows.  That is phantom generation:
an LMP of −20.7 \$/MWh and an objective below the lossless optimum in
an earlier version.  Such lines therefore book the constant only (a
warning says so).  Loss pricing needs the LP's own loss model.

`make_case.py` sizes `tmax` from |f| = |Δθ / (x·tap)| of the DC flow.
An earlier version took the absolute value of Δθ only, which gave the
one negative-reactance branch (`l1201_120_179`, x = −48.9 Ω) a 40.6 MW
tmax instead of 359.4 MW.  Its flow was 29–32 MW in every run, so the
limit never bound; only its loss tangents changed, and the table above
uses the fixed case.

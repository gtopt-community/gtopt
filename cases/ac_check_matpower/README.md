# ac_check_matpower — large MATPOWER networks, hourly, for the AC check

Benchmark cases for the AC check block pool and the sparse LU backends
(`ac_check_threads`, `ac_check_linear_solver`): a MATPOWER 8.0 network
(default the synthetic Texas `case_ACTIVSg2000`, Birchfield et al., IEEE
TPWRS 32(4), 2017, doi:10.1109/TPWRS.2016.2616385) as a multi-block DC
Kirchhoff dispatch with the RTS-GMLC area-1 hourly load shape.  The data
is downloaded on demand (`~/.cache/gtopt/matpower`), not redistributed;
`make_case.py` needs pandapower.

```bash
python make_case.py --case case_ACTIVSg2000 --days 7    # 168 blocks
python make_case.py --case case_ACTIVSg10k --days 1
ulimit -c unlimited
gtopt ac_check_case_ACTIVSg2000.json --set model_options.ac_check_linear_solver=klu
```

`klu` needs a build configured with `-DGTOPT_SPARSE_LU_KLU=ON` (the
external sparse LU backends are opt-in; BUILDING.md); the default
`auto` (builtin LU) needs nothing.

Ratings are MATPOWER `RATE_A` (110 % of the base flow when it is 0).
Every in-service MATPOWER generator (`mpc.gen` row) is one unit with its
`PMAX`, Q range and the average incremental cost of its `mpc.gencost`
curve over [`PMIN`, `PMAX`] as a linear cost; units on PQ buses are kept
(pandapower turns them into static generators) and the slack unit keeps
its real limits.  No unit commitment: `PMIN` is 0 by default because the
RTS load shape runs the loads at 30-50 % of the MATPOWER peak, below the
sum of the units' `PMIN`; `--pmin mpc` keeps it.  A bus with a negative
load is a fixed injection.  The case measures the AC check, not a market
outcome.

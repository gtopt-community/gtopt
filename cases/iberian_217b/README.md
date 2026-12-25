# iberian_217b: Iberian 217-bus DC-OPF (TSCOPF data) + gtopt-dynamics inputs

Source: as `cases/iberian_217b_pf` (IEEE DataPort DOI
[10.21227/jmrt-dh93](https://doi.org/10.21227/jmrt-dh93), CC BY 4.0;
network from Zhou & Bialek 2005, DOI
[10.1109/TPWRS.2005.846178](https://doi.org/10.1109/TPWRS.2005.846178);
paper DOI [10.1109/ACCESS.2022.3187403](https://doi.org/10.1109/ACCESS.2022.3187403)).

| File of the dataset | SHA-256 |
|---------------------|---------|
| `Supplementary materials.zip` | `fdfaa59bcef713f61f2293055434289fa50367a0c5c0f73da0ad06c9e5fcf15c` |
| `power system data.xlsx` | `80bb27199e4b95dcfe219458b57a5b6f2c0801fc70ba5d891486a9d90ade45fb` |
| `system constraints.gms` | `3cdb9c7853c151825ed8875754203484d2120d55a3658f3812861f28f3089dac` |

The GAMS file is code: `pwxlsx2gtopt` reads only its data blocks
(loads, Y matrix, machine data); none of it is copied here.

## How it was made

```bash
pwxlsx2gtopt "power system data.xlsx" --name iberian_217b \
  --legacy-profile tscopf --gams "system constraints.gms" --slack-bus 144 \
  --ac-check report --dynamics --dynamics-dir cases/iberian_217b/dynamics \
  --dispatch-from <gtopt output dir> --no-case-credential -o cases/iberian_217b
```

Changes made to the data (profile `tscopf`, i.e. the GAMS model's data):

- Available capacity = Max MW x `genfactor` (hydro 0.3, wind 0.25,
  thermal 1); wind fixed at 0.25 x Max MW.
- Loads = GAMS `Pl`, `Ql` (power factor 0.95).  `Pl` is zero at seven
  buses where the workbook has 4,685.34 MW of load (36, 44, 100, 145,
  147, 204, 206); the converter logs them.  The paper is not reachable,
  so the reason is unknown.
- Bus shunts from the GAMS Y matrix: 36 buses, 4,690 MVAr in total.
- Fixed exports: bus 531 −700 MW, bus 1251 −497 MW (the bus record of
  1251 says −700 MW; the gen record, GAMS and the report say −497 MW).
- Every line rated 2,500 MVA (GAMS |I| <= 25 p.u.), V in [0.90, 1.05]
  p.u., reference bus 144.

## Result (HiGHS)

DC-OPF 3,613,946.36 EUR/h (36,139.46 in the GAMS objective unit,
EUR/h / 100), flat LMP 131.1 EUR/MWh, no congestion; an independent
SciPy-HiGHS DC-OPF (`gtopt_shared.dc_reference`) and pandapower
`rundcopp` give the same cost.  The dataset publishes no OPF/TSCOPF
numbers and the paper text was not reachable: there is no published
value to compare with.

AC: the AC check of this dispatch does not converge (lowest |V| 0.72
p.u. at bus 22 in the Newton iterate), and neither does an independent
pandapower Newton (converges up to ~75 % of the loading).  The gtopt
AC-OPF (`ac_opf_mode=cost`, SLP) stops at 300 iterations without
convergence (AC cost 3,963,969 EUR/h, +9.7 %, 12,059 MW redispatched,
280 MVAr Q slack); pandapower PIPS fails too.  An Ipopt AC-OPF is the
next check (no NLP plugin on the run host); no gtopt bug is claimed.

## gtopt-dynamics inputs (not run)

`dynamics/iberian_217b.{net,dyn}.json` start from this case's gtopt
dispatch: 67 GENCLS machines (H = 3.3 s, D = 2.2, x'd = 0.04545 p.u. on
each unit's Max MW, converted to 100 MVA), 8 wind units unmodelled
(constant power), 136 constant-impedance loads.  Events: a bolted
fault at bus 136 at 0.1 s, cleared at 0.3 s (clearing time 0.2 s) by
tripping line 136-159.  `iberian_217b.tscopf_reference.json` carries
the stability criterion of the paper's model: rotor angle within
110 deg of the COI (buses 531 and 1251 excluded), speed deviation
<= 0.03, 2 s at 0.025 s steps.  The run needs an AC-feasible operating
point first (see above).

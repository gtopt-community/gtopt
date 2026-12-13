# gas_liu_iegs_6b7n — IEGS-6-7 coupled power–gas system (Liu et al. 2023)

## Source

R.-P. Liu, X. Wang, B. Zeng and R. Zgheib, "Modeling Load
Redistribution Attacks in Integrated Electricity-Gas Systems",
arXiv:2312.16712, 2023, <https://arxiv.org/abs/2312.16712>
(Tables V–IX), with the authors' public IEGS-6-7 data workbook (linked
from the paper; no licence stated, so it is **not** redistributed).
Only the small numeric data (6 buses, 7 lines, 3 units, 7 gas nodes,
5 pipes, 1 compressor, 2 wells, load shares and prices) is transcribed
in `make_case.py`, with citation.  The system is the classic 6-bus /
7-node test system of the gas–electric literature.

## Model

The paper's lower-level problem is a deterministic one-period economic
dispatch: DC power flow, Weymouth pipes `f² = W² (π_m − π_n)`, the
compressor `π₂ ≤ 2 π₄` (squared pressure, so `max_ratio` = √2), gas
wells at 0.40 / 0.36 \$/Sm³, gas units G2 / G3 at 40 / 50 Sm³/MWh, coal
G1 at 13.5 \$/MWh, power shedding at 100 / 90 / 80 \$/MWh and gas
shedding at 5 / 4 / 3 \$/Sm³.  gtopt units: km³/h (`weymouth_k =
1e6 / W²`), 1-h block; radial tangent pipes (32 tangents).

Corrections, each checked against the published objectives:

- gas loads GL1 / GL2 / GL3 (1/3, 1/2, 1/6 of the total) at nodes
  1 / 2 / 3: the workbook's node column (2, 1, 3) and the topology
  figure (2, 4, 5) reproduce none of the published points;
- line capacity 125 MW (the paper's tables; the workbook says 120);
- unit commitment relaxed (pmin = 0); constant costs not counted (the
  published objectives are G1's linear cost + well cost + shedding,
  e.g. A1: 13.5·220 + 0.4·4924 + 0.36·6000 = 7099.6 \$).

## Results (HiGHS; CPLEX identical to 1e-12)

| Point | Source | Published [\$] | gtopt [\$] |
|-------|--------|---------------|-----------|
| A1 | Table V | 7099.6 | 7099.600 |
| A3 | Table V / VIII M-R&D | 7592.4 | 7592.355 |
| A4 | Table V / IX | 8567.4 | 8567.420 |
| A5 | Table V | 4987.4 | 4987.440 |
| A6 | Table V | 1538.6 | 1538.640 |
| VII_125 / _150 / _200 | Table VII, normal state | 6571.6 | 6571.600 |
| VII_110 | Table VII, 110 MW / 5500 Sm³/h | 6707.1 | 6707.100 |
| VIII_U252 | Table VIII, U-R&D | 6190.3 | 6190.268 |
| VIII_M252 | Table VIII, M-R&D | 6395.0 | 6395.006 |
| IX_352 | Table IX, 125 MW / 7000 Sm³/h | 7513.8 | 7513.759 |
| IX_ext2 | Table IX, second extension | 8406.3 | 8406.348 |

All 13 points agree within 0.05 \$ (the paper prints one decimal); the
A1 dispatch is the published one (G1/G2/G3 = 220/100/32 MW, wells
4924/6000 Sm³/h).  An independent scipy/HiGHS LP in `make_case.py`
(`expected.json`) gives the same values to 1e-6 relative.

Not reproduced: Table V A2 (its attack vector is not printed) and the
Table IX "extension 1" column (7124.4 \$; the printed load deltas give
7099.6 \$, a sign is likely lost in the source).  Weymouth does not bind
at any published point (the binding limits are pipe / compressor / well
capacities and G2's gas): the case validates the power–gas coupling,
not the pipe model; the pressures are not published.

`gas_liu_iegs_6b7n.json` is point A1 (CTest goldens); `make_case.py`'s
`planning(point)` builds the others.  Tests:
`scripts/gasnet2gtopt/tests/test_literature_liu_iegs.py` (all points),
`test/source/test_gas_literature_cases.cpp` (A1).
Regenerate with `python3 cases/gas_liu_iegs_6b7n/make_case.py`.

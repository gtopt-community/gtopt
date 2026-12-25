# `bra_hydro_sse2` — Brazilian 2-plant hydrothermal test system (SSE2)

Nova Ponte (storage) → Miranda (storage) cascade on the Araguari river
plus one quadratic-cost thermal equivalent. The time horizon is one year,
from May to April, in 12 monthly stages. There is one scene per
historical hydrological year, 19 in all (May/2004 to Apr/2023).
Converted by [`almeida2gtopt`](../../docs/scripts/almeida2gtopt.md).

## Sources and attribution

* **System and inflow data**: K. C. Almeida, "Hydro Plant Data", IEEE
  DataPort, 2024, doi:[10.21227/8pp1-dq41](https://doi.org/10.21227/8pp1-dq41),
  licensed **CC BY 4.0**. Files `SSE2.txt` (SHA-256 `52f2c16e…`) and
  `inflows_SS2.txt` (SHA-256 `f33e48ca…`).
* **Inflows**: monthly natural flows of the ONS (Operador Nacional do
  Sistema Elétrico), as published in the dataset:
  <https://www.ons.org.br/Paginas/resultados-da-operacao/historico-da-operacao/dados_hidrologicos_vazoes.aspx>.
* **Model**: F. Cicconet, K. C. Almeida, "Moment-SOS relaxation of the
  medium term hydrothermal dispatch problem", *Int. J. Electr. Power
  Energy Syst.* 104 (2019) 124–133,
  doi:[10.1016/j.ijepes.2018.06.004](https://doi.org/10.1016/j.ijepes.2018.06.004).
  The paper is closed access, so its numbers are **not** reproduced here.
* **Changes made to the data** (CC BY 4.0 §3(a)(1)(B)):
  * the data were converted to the gtopt JSON format;
  * incremental inflows are derived as natural flow minus the natural
    flow of the plant directly upstream. Negative months are set to 0 and
    the window volume is conserved;
  * the thermal quadratic cost is replaced by 8 secant segments, and its
    constant term c0 = 2014.8 USD/yr is dropped;
  * the month-1 inflow is set to the mean over the years.

## Files

| File | Model | Solve |
|------|-------|-------|
| `bra_hydro_sse2.json` | default: monthly phases, head-dependent production (`ReservoirProductionFactor`, iterative) | SDDP, 100 iterations, about 70 s |
| `bra_hydro_sse2_two_stage.json` | `--legacy-profile almeida`: the paper's two-stage structure (month 1, then months 2–12 per year) | SDDP, 8 iterations, about 3 s |
| `bra_hydro_sse2_lp_sddp.json` | two-stage, **fixed head**, spill O&M 0 (a plain LP) | SDDP, 7 iterations, about 1.7 s |
| `bra_hydro_sse2_lp_mono.json` | fixed head, one phase (wait-and-see) | monolithic, about 0.3 s |
| `golden_sddp.json` | LB = UB of `bra_hydro_sse2_lp_sddp.json` | |
| `reference_nlp.py` | independent reference (scipy/HiGHS): nonlinear-head SLP, the `--head fixed` extensive-form LP, and an exact re-evaluation of a gtopt solution | |

## Element mapping

| Almeida | gtopt |
|---------|-------|
| plant *i* | `Junction j_<name>` + `Reservoir rs_<name>` (vmin < vmax; hm³, `flow_conversion_rate` 0.0036 hm³/(m³/s·h)) |
| turbined flow ≤ q_max | `Turbine tb_<name>` → downstream junction, `production_factor` κ(v0, Q_ref) MW/(m³/s) |
| head h = cv0 + cv1·v − cq0 − cq1·(q+u) | κ = produt·h; `ReservoirProductionFactor` (slope produt·cv1) under `--head-model volume` |
| spill | `Waterway sp_<name>` to the downstream plant; `drain` at the last plant |
| incremental inflow | `Flow in_<name>`, discharge [scenario][stage][block] |
| demand pd·factor | `Demand load` (lmax per stage) on one bus |
| c0 + c1·P/100 + c2·(P/100)² | 8 `thermal_k` generators (secant slopes, $/MWh) |

## Results (expected thermal cost, USD/yr, without c0)

| Run | LP bounds | Exact cost of the policy* |
|-----|-----------|---------------------------|
| `lp_mono` (fixed head, wait-and-see) | 511.57 | 16,590 |
| `lp_sddp` (fixed head, two-stage) | LB = UB = 511.57 | 16,394 |
| `two_stage` (iterative κ) | UB 14,725 / LB 14,785 | 16,180 |
| default (monthly, iterative κ) | UB 14,800 / LB 14,292 (100 iterations) | 16,244 |
| `reference_nlp.py` two-stage, nonlinear head | — | 14,975 |
| `reference_nlp.py` wait-and-see, nonlinear head | — | 14,945 |

\* "Exact cost" re-evaluates the gtopt turbine and spill decisions with the
nonlinear head and the quadratic cost, and lets the thermal plant close
the load (`reference_nlp.py --gtopt-out`).

* `lp_sddp` and `lp_mono` agree with the extensive-form LP of
  `reference_nlp.py --head fixed` to 1e-9: 511.5697592 USD/yr. The
  two-stage and wait-and-see values coincide because the second stage is
  one phase per year.
* With a fixed head, the LP sees 7.11 TWh of hydro where the true head
  allows 5.10 TWh. This explains the small LP cost of 512 USD/yr.
* Under iterative κ, the LB is above the UB (`simulation_ub_mismatch`):
  cuts computed with an earlier κ are stale. This is documented in
  `docs/formulation/mathematical-formulation.md` (production-factor
  modes).
* The gtopt policy costs about 8 % more than the nonlinear optimum,
  16,180 vs 14,975 USD/yr. The LP has no value for keeping the head high:
  κ is updated between iterations, but it is not a variable in the LP.
  The tailrace simplification (afterbay level at the mean flow) accounts
  for only 0.4 % (15,040 vs 14,975 USD/yr).

## Regeneration

```bash
D=~/data/fuentes/ieee_dataport/8pp1-dq41_brazil_hydro_plants
cd scripts
python -m almeida2gtopt $D/SSE2.txt --name bra_hydro_sse2 -o ../cases/bra_hydro_sse2/bra_hydro_sse2.json
python -m almeida2gtopt $D/SSE2.txt --name bra_hydro_sse2 --legacy-profile almeida \
  -o ../cases/bra_hydro_sse2/bra_hydro_sse2_two_stage.json
python -m almeida2gtopt $D/SSE2.txt --name bra_hydro_sse2 --legacy-profile almeida \
  --head-model fixed --spill-om-cost 0 --sddp-max-iterations 30 --sddp-convergence-tol 1e-6 \
  -o ../cases/bra_hydro_sse2/bra_hydro_sse2_lp_sddp.json
python -m almeida2gtopt $D/SSE2.txt --name bra_hydro_sse2 --method monolithic \
  --head-model fixed --spill-om-cost 0 -o ../cases/bra_hydro_sse2/bra_hydro_sse2_lp_mono.json
# reference (needs scipy):
PYTHONPATH=$PWD python ../cases/bra_hydro_sse2/reference_nlp.py $D/SSE2.txt --head fixed
PYTHONPATH=$PWD python ../cases/bra_hydro_sse2/reference_nlp.py $D/SSE2.txt --structure two-stage
```

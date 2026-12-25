# `bra_hydro_ssp4` — Brazilian 4-plant hydrothermal test system (SSP4)

Água Vermelha → Ilha Solteira → Jupiá → 4th plant, plus one quadratic-cost
thermal equivalent. The 4th plant is labelled Passo Fundo; see the quirks
below. The horizon is May–April in 12 monthly stages, with 19 scenes, one
per historical hydrological year. Converted by
[`almeida2gtopt`](../../docs/scripts/almeida2gtopt.md); the mapping,
attribution format and reference script are those of
[`bra_hydro_sse2`](../bra_hydro_sse2/README.md).

## Sources and attribution

* K. C. Almeida, "Hydro Plant Data", IEEE DataPort, 2024,
  doi:[10.21227/8pp1-dq41](https://doi.org/10.21227/8pp1-dq41), **CC BY
  4.0**. Files `SSP4.txt` (SHA-256 `8e6faabe…`) and `inflows_SSP4.txt`
  (SHA-256 `f231dd9b…`).
* The inflows are ONS natural flows:
  <https://www.ons.org.br/Paginas/resultados-da-operacao/historico-da-operacao/dados_hidrologicos_vazoes.aspx>.
* Changes made to the data: the same as in `bra_hydro_sse2`, plus `q_max`
  converted from hm³/h to m³/s (× 1/0.0036).

## Data quirks

* The header declares `nh = 7`, but the table lists 4 plants. The rows
  are used.
* Row 4 is labelled Passo Fundo, and its inflow column is Passo Fundo's,
  but its coefficients look like Capivara's (with a different cv0).
  The converter keeps the data as published.
* `q_max` is given in hm³/h, not m³/s. The unit is auto-detected against
  the generation capacity.
* One negative incremental month, handled with
  `--negative-inflow conserve`.

## Files and results (expected thermal cost, USD/yr, without c0)

| File | Solve | Result |
|------|-------|--------|
| `bra_hydro_ssp4_lp_sddp.json` | fixed head, two-stage SDDP, about 3 s | LB = UB = 195,511.65; extensive-form LP reference = 195,511.65 (`golden_sddp.json`) |
| `bra_hydro_ssp4.json` | default monthly SDDP, iterative κ, 16 iterations, about 11 s | UB 259,855 / LB 261,915 (LB > UB: stale κ cuts); exact cost of the policy 265,921 |

Nonlinear-head reference (`reference_nlp.py --structure two-stage`):
227,065 USD/yr. The two-stage iterative-κ policy of gtopt costs 274,152
USD/yr when evaluated exactly (+20.7 %). The reason is the same as for
SSE2: the LP gives no value to keeping the head high.

## Regeneration

```bash
D=~/data/fuentes/ieee_dataport/8pp1-dq41_brazil_hydro_plants
cd scripts
python -m almeida2gtopt $D/SSP4.txt --name bra_hydro_ssp4 -o ../cases/bra_hydro_ssp4/bra_hydro_ssp4.json
python -m almeida2gtopt $D/SSP4.txt --name bra_hydro_ssp4 --legacy-profile almeida \
  --head-model fixed --spill-om-cost 0 --sddp-max-iterations 30 --sddp-convergence-tol 1e-6 \
  -o ../cases/bra_hydro_ssp4/bra_hydro_ssp4_lp_sddp.json
PYTHONPATH=$PWD python ../cases/bra_hydro_sse2/reference_nlp.py $D/SSP4.txt --head fixed
```

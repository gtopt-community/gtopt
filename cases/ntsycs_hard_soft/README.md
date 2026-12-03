# `ntsycs_hard_soft` — infeasible N-1: hard error vs soft penalty

Synthetic case (no CEN data) for the owner decision "hard rows unless a
penalty is given" (docs/analysis/security_constrained_dispatch.md §12,
item 4).

## Norm

NTSyCS [1], Título 5-2: operation planning applies the N-1 criterion;
Art. 5-30: after the loss of one circuit the remaining one may carry at
most its short-duration (STE) rating.  When no dispatch can meet that,
the programme is infeasible and the operator must know: a hard model
stops, a soft model prices and reports the violation.

## System

| Element | Data |
|---------|------|
| Buses | `n`, `s` |
| Lines | `c1_n_s`, `c2_n_s`: x = 0.05, normal 200 MW, LTE 225, STE 250 |
| `g_mr` (n) | must-run, pmin 300, pmax 400 MW, 10 \$/MWh |
| `g_s` (s) | 200 MW, 50 \$/MWh |
| `d_s` (s) | 400 MW |
| Contingencies | `ctg_c1_n_s`, `ctg_c2_n_s` |

Two equal parallel circuits: the LODF is 1, so after one trips the other
carries the whole north-south flow, i.e. `g_mr`.  `g_mr >= 300 > 250`.

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Expected |
|---------|----------|
| `hs_hard` | **infeasible**: gtopt must stop with an error / non-optimal status |
| `hs_soft_100` (`contingency_penalty` 100 \$/MWh) | objective **18 000**: `g_mr` = 300, `g_s` = 100; 50 MW violation on each circuit (2 rows), penalty 10 000 |
| `hs_soft_10` (10 \$/MWh) | objective **7 000**: `g_mr` = 400 (violating is cheaper than the 40 \$/MWh redispatch); 150 MW per row, penalty 3 000 |

Hand check: cost = 10 p + 50 (400 − p) + 2 c (p − 250) for p in [300,
400]; the slope is −40 + 2c, so p = 300 when c > 20 \$/MWh, else 400.

The violation per (contingency, line) row is in
`reference/<variant>_post_contingency.csv` (`violation` column).

## Running

```bash
cd cases/ntsycs_hard_soft
gtopt hs_soft_100.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case hs_soft_100
gtopt hs_hard.json --output-directory results_hard   # must fail
```

CTest: `ctest -R '^e2e_n1_hs_'` (skipped until the binary has
`model_options.contingency_mode`).  The goldens are regenerated with
`python tools/n1_cases.py --case ntsycs_hard_soft`.

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio*, September 2020,
<https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

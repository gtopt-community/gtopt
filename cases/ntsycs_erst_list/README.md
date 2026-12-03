# `ntsycs_erst_list` — the operator's explicit contingency list

Synthetic 3-bus case (no CEN data) for the default `contingency_auto =
none`: only the contingencies the operator lists constrain the dispatch
(docs/analysis/security_constrained_dispatch.md §12, item 5).

## Norm

NTSyCS [1], **Título 6-5** (Estudio de Restricciones en el Sistema de
Transmisión, ERST): the Coordinador decides which contingencies
(Art. 5-32) are studied and adopts transmission restrictions as
preventive control for the critical facilities.  The studied set is a
list, not "every branch".

## System

| Element | Data |
|---------|------|
| 220 kV trunk `a`–`d` | `t1_a_d`, `t2_a_d`: x 0.05, normal 500, STE 450 |
| 66 kV loop `a`–`e`–`d` | `tie66_a_e`, `tie66_d_e`: x 0.40, normal 60, STE 70 |
| Units | `g_a` 900 MW 25 \$/MWh, `g_d` 400 MW 75, `g_e` 100 MW 120 |
| Loads | `d` 600 MW, `e` 100 MW |

The operator lists the trunk circuits only (`ctg_t1_a_d`,
`ctg_t2_a_d`).  `erst_auto_lines` uses `contingency_auto = lines`
(every branch).

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Contingencies | Objective | `g_a` / `g_d` / `g_e` [MW] | Binding |
|---------|---------------|----------:|-------------------------|---------|
| `erst_base` | none | 19 288.24 | 681.18 / 0 / 18.82 | — |
| `erst_list` | listed (default) | **27 231.25** | 520 / 163.75 / 16.25 | `t1` ↔ `t2`, `t1`/`t2` → `tie66_a_e` |
| `erst_auto_lines` | all branches | **28 193.75** | 513.13 / 156.88 / 30 | `t1` ↔ `t2`, `tie66_a_e` ↔ `tie66_d_e` |

The loss of one 66 kV tie (not listed by the operator) would force
`g_e` up to 30 MW: it binds only under `contingency_auto = lines`, which
costs 962.50 \$/h more.  The default must therefore give the
`erst_list` result, not the `erst_auto_lines` one.

## Running

```bash
cd cases/ntsycs_erst_list
gtopt erst_list.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case erst_list
```

CTest: `ctest -R '^e2e_n1_erst_'`.

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020, <https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

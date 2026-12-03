# `ntsycs_double_circuit` — N-1 transfer limit of a double-circuit trunk

Synthetic case (no CEN data) of a typical Chilean 220/500 kV
double-circuit trunk with a weak parallel path.  N-1 is the loss of one
circuit; the maximum north-south transfer under N-1 must equal the value
an ERST-style study computes by hand.

## Norm

NTSyCS [1] **Art. 5-30**: the steady-state contingency is the loss of one
circuit (line or transformer), and the surviving elements may carry up
to their short-duration (STE) rating; **Título 6-5** (ERST): the study
gives the maximum transfer on the critical facility as a preventive
limit.  Art. 1-7 num. 32 ("Límite por Contingencias") is that maximum
normal-state flow.

## System

| Element | Data |
|---------|------|
| Trunk `n`–`s` | `c1_n_s`, `c2_n_s`: x 0.04 each, normal 700, LTE 800, **STE 900** |
| Weak path `n`–`m`–`s` | `w_n_m`, `w_m_s`: x 0.3 each, normal 120, STE 140 |
| `g_n` | 1 500 MW, 20 \$/MWh |
| `g_s` | 1 000 MW, 90 \$/MWh |
| Load `s` | 1 200 MW |
| Contingencies | each circuit and each weak line |

## Hand calculation (ERST style)

A transfer T from `n` to `s` splits between the trunk (x = 0.02 with
both circuits) and the weak path (x = 0.6):

| State | Share of T on the monitored element | Limit | T max |
|-------|-------------------------------------|------:|------:|
| base, each circuit | 0.6 / 0.62 / 2 = 0.4839 | 700 | 1 446.7 |
| `c1` out, `c2` | 0.6 / 0.64 = **0.9375** | STE 900 | **960.0** |
| `c1` out, weak path | 0.04 / 0.64 = 0.0625 | STE 140 | 2 240 |
| weak line out, each circuit | 0.5 | STE 900 | 1 800 |

So the N-1 transfer limit is **960 MW**, set by the loss of one circuit.
The LODF of `c1` on `c2` is 2 · 0.9375 / 0.9677 − 1 = 0.9375.
`tools/n1_cases.py::corridor_transfer_limit` computes this table and a
unit test checks it.

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Objective | `g_n` / `g_s` [MW] | Binding | LMP n / m / s |
|---------|----------:|------------------|---------|---------------|
| `dc_base` | 24 000 | 1 200 / 0 | — | 20 / 20 / 20 |
| `dc_n1_ste` | **40 800** | **960** / 240 | `c1` ↔ `c2` | 20 / 55 / 90 |

## Running

```bash
cd cases/ntsycs_double_circuit
gtopt dc_n1_ste.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case dc_n1_ste
```

CTest: `ctest -R '^e2e_n1_dc_'`.

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020, <https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

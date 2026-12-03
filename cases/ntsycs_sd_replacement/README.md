# `ntsycs_sd_replacement` — exogenous `SD_*` limit vs endogenous N-1

The corridor of [`../ntsycs_double_circuit`](../ntsycs_double_circuit/README.md)
solved two ways at three operating points (synthetic, no CEN data):

* `*_sd`: N-1 **off**, one `UserConstraint` standing in for the PLEXOS
  `SD_*` row of the CEN PCP: `c1 + c2 ≤ T_SD`;
* `*_n1`: endogenous preventive N-1 (STE), no `SD_*` row.

## Norm

NTSyCS [1] **Título 6-5** (ERST): yearly study, 12-month horizon, gives
maximum transfers on critical facilities as preventive control.  The CEN
PCP carries them as exogenous generic constraints (`SD_*`).  The owner
decision (docs/analysis/security_constrained_dispatch.md §12, item 2) is
to replace them by endogenous N-1 when it is on.

## The SD limit

Computed for the study topology (op1) exactly as an ERST study would:
after the loss of one of two equal circuits the other carries
(1 + LODF) times its pre-contingency flow, so

  c1 + c2 ≤ 2 · STE / (1 + LODF) = 2 · 900 / 1.9375 = **929.032 MW**

(`tools/n1_cases.py::sd_limit`; rounded to 1e-6, the value both the JSON and the reference use).

## Expected results (reference: `tools/n1_reference.py`)

| Operating point | `_sd` objective | `_n1` objective | N-1 violation of the `_sd` dispatch | Reading |
|-----------------|-----------------:|-----------------:|------------------------------------:|---------|
| `op1`: study topology | 40 800.00 | **40 800.00** | 0 MW | SD = N-1 (same dispatch `g_n` 960, `g_s` 240) |
| `op2_pv_m`: 300 MW solar at `m` | 31 006.45 | **33 100.00** | **38.06 MW** | SD is too **lax**: it misses the weak-path overload after a weak line trips |
| `op3_reinforced`: weak path x 0.08, STE 340 | 34 838.71 | **29 250.00** | 0 MW | SD is too **conservative**: the stronger loop raises the real limit |

The violation column is the largest post-contingency overload of the
`_sd` dispatch checked against the same N-1 list
(`n1_audit_max_violation_mw` in `expected.json`).  A fixed transfer
limit is right only at the operating point it was computed for; the
endogenous rows follow the topology and the injections, which is why
replacing `SD_*` is better.

## Running

```bash
cd cases/ntsycs_sd_replacement
for v in op1 op2_pv_m op3_reinforced; do
  gtopt sd_${v}_n1.json --output-directory results_${v}_n1 --write-out all
  gtopt sd_${v}_sd.json --output-directory results_${v}_sd --write-out all
done
```

CTest: `ctest -R '^e2e_n1_sd_'`.

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020, <https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

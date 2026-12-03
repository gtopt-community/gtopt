# `ntsycs_ste_15min` — post-contingency overload up to the STE (Art. 5-30)

Synthetic 4-bus meshed case (no CEN data) for the default
`contingency_rating = ste` (docs/analysis/security_constrained_dispatch.md
§12, item 3).

## Norm

NTSyCS [1], **Art. 5-30**: in normal state, after a single contingency
(loss of one circuit) a series element may stay overloaded below its
short-duration limit for at most **15 minutes**, while redispatch brings
the flow back to the continuous rating.  The preventive dispatch may
therefore use the short-term emergency rating (STE) as the
post-contingency limit.  Art. 1-7 (definitions 20, 32, 64) and Título
5-2 (N-1 criterion) give the context.

## System

| Element | Data |
|---------|------|
| Ring | `n`–`e`–`s` (x 0.10 + 0.10; normal 300, LTE 330, STE 375) and `n`–`w`–`s` (x 0.15 + 0.15; normal 250, LTE 275, STE 310) |
| `g_n` (n) | 800 MW, 20 \$/MWh |
| `g_s` (s) | 600 MW, 80 \$/MWh |
| Loads | `e` 50 MW, `s` 450 MW |
| Contingencies | the four circuits |

Hand check: when `l_n_e` trips, all of `g_n` leaves `n` on the west
path, so `g_n` ≤ limit of `l_n_w` (310 / 275 / 250).  Cost = 20 g_n +
80 (500 − g_n).

## Expected results (reference: `tools/n1_reference.py`)

| Variant | `contingency_rating` | Objective | `g_n` / `g_s` [MW] | Binding |
|---------|----------------------|----------:|------------------|---------|
| `ste15_base` | (N-1 off) | 11 000 | 483.33 / 16.67 | — |
| `ste15_n1_ste` | `ste` (default) | **21 400** | 310 / 190 | `l_n_e` → `l_n_w`, `l_w_s` |
| `ste15_n1_lte` | `lte` | **23 500** | 275 / 225 | same |
| `ste15_n1_normal` | `normal` | **25 000** | 250 / 250 | same |

The STE dispatch is 2 100 \$/h cheaper than LTE and 3 600 \$/h cheaper
than the normal rating: the value of the 15-minute overload allowance.

## Running

```bash
cd cases/ntsycs_ste_15min
gtopt ste15_n1_ste.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case ste15_n1_ste
```

CTest: `ctest -R '^e2e_n1_ste15_'` (skipped until the binary has
`model_options.contingency_mode`).

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020, <https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

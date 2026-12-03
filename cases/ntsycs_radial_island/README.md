# `ntsycs_radial_island` — radial line to a load pocket (islanding)

The trunk of [`../ntsycs_double_circuit`](../ntsycs_double_circuit/README.md)
plus a load pocket `p` (80 MW) fed radially from `s` by `r_s_p`
(x 0.2, normal 100, STE 110).  Synthetic, no CEN data.

## Norm

NTSyCS [1] Título 5-2 / Art. 5-30: N-1 covers the loss of one circuit.
The loss of a radial circuit disconnects its load: that is a supply
interruption handled by the contingency-control schemes (EDAC / ERAG,
which Título 5-2 excludes from the programming criterion), not a flow
that redispatch can fix.  gtopt therefore skips islanding contingencies
with a warning by default (docs/analysis/security_constrained_dispatch.md
§12, item 7; option `contingency_islanding`).

## Expected results (reference: `tools/n1_reference.py`)

| Variant | List | Expected |
|---------|------|----------|
| `radial_listed_skip` | trunk + weak lines + **`r_s_p`** | objective **48 000**, `g_n` 960, `g_s` 320; `ctg_r_s_p` **skipped with a warning** |
| `radial_not_listed` | trunk + weak lines | objective **48 000**: identical to the skipped case |
| `radial_listed_error` | as `_skip`, `contingency_islanding = error` | gtopt must **refuse** the case (non-zero exit) |

48 000 = 20 · 960 + 90 · (1 280 − 960): the pocket load is served by
`g_s`, the trunk transfer stays at the 960 MW N-1 limit.

## Running

```bash
cd cases/ntsycs_radial_island
gtopt radial_listed_skip.json --output-directory results --write-out all
# the log must warn that ctg_r_s_p islands bus p and is skipped
gtopt radial_listed_error.json --output-directory results_err  # must fail
```

CTest: `ctest -R '^e2e_n1_radial_'`; `radial_listed_error` passes only
when gtopt fails (`tools/n1_gate.py --expect fail`).

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020, <https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

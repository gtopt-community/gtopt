# `tep_n1_second_circuit` — a second circuit built only for N-1

Synthetic Chilean-style trunk (no CEN data): a north-south line with one
existing circuit, its second circuit as the investment candidate, and a
weak 154 kV-like path `n`–`m`–`s` in parallel.  The second circuit is not
needed for the base-case transfer; it is built only to satisfy N-1
(NTSyCS [1] Título 5-2: planning applies the N-1 criterion; Art. 5-30:
the contingency is the loss of one circuit).

## Model

The candidate is a separate `Line` in the same corridor (`capacity` 0,
`expcap` 1 000, `expmod` 1, `integer_expmod`), the expansion schema of
[`../tep_binato`](../tep_binato/README.md).  It is not an expansion
module of the existing `Line`: a module adds MW to one element with one
reactance and trips with it, while a second circuit halves the corridor
reactance and trips alone, which is what N-1 needs.

| Element | Data |
|---------|------|
| `e1_n_s` (existing) | x 0.04, normal 1 000, LTE 1 050, STE 1 100 |
| `c2_n_s` (candidate) | same, **50 M\$/yr** |
| `w_n_m`, `w_m_s` | x 0.3, normal 120, STE 140 |
| `g_n` / `g_s` | 1 500 MW at 20 \$/MWh / 1 000 MW at 90 \$/MWh |
| Load `s` | 900 MW, one 8 760 h block |
| Contingencies | `e1_n_s`, `c2_n_s`, `w_n_m`, `w_m_s` |

## Expected results (reference: `tools/n1_reference.py`, MILP)

| Variant | Objective [\$] | Built | Dispatch |
|---------|--------------:|-------|----------|
| `sc_base` (no N-1) | 157 680 000 | — | `g_n` 900 |
| `sc_n1` (N-1, STE) | **207 680 000** | **`c2_n_s`** | `g_n` 900 |

Hand check: without the second circuit, losing `e1_n_s` leaves only the
weak path (STE 140 MW), so `g_s` would have to cover 760 MW:
20·140·8 760 + 90·760·8 760 = 623.7 M\$ > 157.68 + 50 M\$.  With both
circuits the loss of one leaves the other (post-contingency 0.9375 · 900
= 844 MW < 1 100).

## Running

```bash
cd cases/tep_n1_second_circuit
gtopt sc_n1.json --solver highs --output-directory results
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case sc_n1
```

CTest only with `-DGTOPT_N1_TEP_TESTS=ON` (N-1 in expansion is roadmap
Phase 3).

## References

[1] Comisión Nacional de Energía, *Norma Técnica de Seguridad y Calidad
de Servicio* (NTSyCS), September 2020,
<https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>.

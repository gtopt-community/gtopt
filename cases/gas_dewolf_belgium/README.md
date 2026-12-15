# gas_dewolf_belgium — De Wolf & Smeers (2000) Belgian gas network

## Source

D. De Wolf and Y. Smeers, "The gas transmission problem solved by an
extension of the simplex algorithm", *Management Science*
46(11):1454–1465, 2000, doi:10.1287/mnsc.46.11.1454.12087 (node and arc
tables, pp. 1463–1464).  The numbers are taken from the open
transcription in the GAMS model library, `gastrans.gms` (SEQ=217,
<https://www.gams.com/latest/gamslib_ml/libhtml/gamslib_gastrans.html>),
which is also MINLPLib instance `gastrans`
(<https://www.minlplib.org/gastrans.html>).  Only the small numeric data
of the paper is used (20 nodes, 24 arcs, 5 gas constants), with
citation; no code or text of the sources is copied.

## Model

- Pipe constant `C²` of `f|f| = C² (p_i² − p_j²)` from the paper's
  formula (p. 1463): `C² = 96.07483e-15 D⁵ / (λ z T L δ)`, with
  `λ = (2 log10(3.7 D / ε))⁻²`, D in mm, L in km, T = 281.15 K,
  ε = 0.05 mm, δ = 0.616, z = 0.8.
- The 5 pairs of parallel arcs are merged (`C_eq = C₁ + C₂`): 19 pipes
  on 20 nodes, a tree.
- The two active arcs (Voeren–Berneau, Wanze–Sinsin) are a pipe into the
  station's suction node followed by a `GasCompressor` into
  `<town>_out` (ratio ≤ 1.6, discharge ≤ 66.2 bar), as in Bakhouya &
  De Wolf (2008), Tables 3–5.
- `weymouth_mode: linearized` pipes with the gas SLP (exact Weymouth at
  the fixed point); the first reference flows are the tree flows of the
  merit-order supply.
- Units: flows in km³/h (`Mm³/d × 1000/24`), one 24-h block, supply
  cost `c/1000` \$/km³, so the objective is `Σ c_i s_i` in the paper's
  units ($/MBTU × Mm³/d).

## Results (HiGHS)

| Reference | Objective |
|-----------|-----------|
| Published: MINLPLib best known (SCIP, SHOT) / GAMS `gastrans` | 89.08584 |
| Merit-order bound (`make_case.py`, network ignored) | 89.08584 |
| gtopt (HiGHS and CPLEX, SLP converged) | 89.08584 |

The published optimum equals the merit-order bound: the network does
not bind at the cost optimum.  The case still checks the whole chain
(units, merged constants, compressor stations, SLP feasibility): gtopt
reaches the published value to 1e-12 relative with every pipe on the
exact Weymouth curve.  The three 2.28 \$/MBTU supplies (Zeebrugge,
Dudzele, Loenhout) make the dispatch degenerate, so only
`output/solution.csv` is a golden.

Variants: [`../gas_dewolf_belgium_fixed`](../gas_dewolf_belgium_fixed/README.md)
(published flows and pressures) and
[`../gas_dewolf_belgium_lng`](../gas_dewolf_belgium_lng/README.md)
(Zeebrugge as an LNG terminal).

Regenerate all three with `python3 cases/gas_dewolf_belgium/make_case.py`.
Tests: `scripts/gasnet2gtopt/tests/test_literature_dewolf.py`,
`test/source/test_gas_literature_cases.cpp`, CTest `e2e_gas_dewolf_*`.

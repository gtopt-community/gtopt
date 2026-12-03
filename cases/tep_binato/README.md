# tep_binato — static DC TEP benchmarks of the disjunctive model

Classic static transmission expansion planning (TEP) instances. Each one
minimises the cost of the added circuits under the DC load flow, with
every possible added circuit modelled as a separate 0/1 candidate. These
are the test systems of the disjunctive-model literature:

- Binato, Pereira and Granville, IEEE TPWRS 16(2), 235-240, 2001,
  [doi:10.1109/59.918292](https://doi.org/10.1109/59.918292). This paper
  gives the existing-path big-M rule.
- Bahiense, Oliveira, Pereira and Granville, IEEE TPWRS 16(3), 560-565,
  2001, [doi:10.1109/59.932295](https://doi.org/10.1109/59.932295).
- The best-known solutions are collected by Romero, Monticelli, Garcia
  and Haffner, IEE Proc. GTD 149(1), 27-36, 2002,
  [doi:10.1049/ip-gtd:20020026](https://doi.org/10.1049/ip-gtd:20020026).

The cases exercise `model_options.kvl_big_m_mode` (see
[planning options](../../docs/planning-options.md) and
[formulation §5.6](../../docs/formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors)).

| File | System | Optimum (published) |
|------|--------|---------------------|
| `garver6.json` | Garver 6-bus, generation redispatch | 110 (10^3 US$): 1×(3-5) + 3×(4-6) |
| `garver6_fixed.json` | Garver 6-bus, fixed generation 50 / 165 / 545 MW | 200: 4×(2-6) + 1×(3-5) + 2×(4-6) |
| `ieee24.json` (generated) | IEEE 24-bus, redispatch | 152 (MUS$) |
| `south46.json` (generated) | Southern Brazil 46-bus, redispatch | 72.87 (MUS$) |

## Data

The Garver data are Romero 2002, Tables 1-2, written by
`make_cases.py`. The IEEE 24-bus and 46-bus data are **not** stored
here. `python make_cases.py --fetch` downloads the public thesis that
tabulates them and parses it with `pdftotext -layout` (poppler-utils):

- M. D. Schiavinato, "Análise comparativa de modelos relaxados no
  planejamento da expansão de sistemas de transmissão", UNESP Ilha
  Solteira, 2024, Appendix B. The optima are the MLD column of its
  Table 1.
- <https://repositorio.unesp.br/bitstreams/2a0491c4-adf9-45dd-9043-4f24353b4e29/download>

The thesis prints the loads of 46-bus buses 20 and 42 without their
thousands digit. The script restores 1091.2 and 1607.9 MW, which gives
the published 6880 MW total. It also reads ratings printed as `1.800`
as 1800 MW.

## Model

- **Circuits.** Each added circuit is its own candidate line: 0 MW
  installed, one integer module of the circuit rating
  (`integer_expmod`). A second circuit therefore halves the corridor
  reactance. Existing circuits are separate lines.
- **Costs.** There is one 8760 h block, and `annual_capcost` = cost /
  rating, so the objective is the investment cost in the units of the
  source. Generation is free.
- **Load.** Load shedding costs 1 per MWh (8760 per MW-year), far
  above any plan.
- **KVL.** `candidate_line_kvl_disjunctive` is on.
- **Isolated buses.** Garver bus 6 and several 46-bus buses are
  initially isolated. `kirchhoff_mode = cycle_basis` therefore falls
  back to `node_angle` on those cases.

```bash
python make_cases.py --fetch
gtopt south46.json --solver highs --output-directory out \
  --set model_options.kvl_big_m_mode=shortest_path
```

## Results (HiGHS 1.16, default solver options)

Every mode reproduces the published optimum and plan. The big-M range
comes from the `big-M in [...]` log line.

| Case | `kvl_big_m_mode` | big-M range [rad] | B&B nodes | MIP solver time | LP bound |
|------|------------------|-------------------|----------:|----------------:|---------:|
| garver6_fixed (200) | shortest_path | 20 – 5934 | 1 | < 1 s | 175.75 |
| garver6_fixed (200) | global_theta | 2967 – 5934 | 1 | < 1 s | 175.75 |
| ieee24 node_angle (152) | shortest_path | 2.43 – 61.6 | 9 | 6.2 s | 74.529 |
| ieee24 node_angle (152) | per_cycle / global_theta | 6695 – 13390 | 11 | 3.3–3.4 s | 74.529 |
| ieee24 cycle_basis (152) | shortest_path | 2.43 – 61.6 | 11 | 4.0 s | 74.529 |
| ieee24 cycle_basis (152) | per_cycle | 2.43 – 187.1 | 17 | 1.8 s | 74.529 |
| ieee24 cycle_basis (152) | global_theta | 26780 – 107100 | 9 | 1.8 s | 74.529 |
| south46 node_angle (72.87) | shortest_path | 7.5 – 24720 | 60 | 6.5 s | 41.018 |
| south46 node_angle (72.87) | per_cycle / global_theta | 12360 – 24720 | 287 | 8.5–8.7 s | 41.018 |

Timings are single sequential runs and noisy. The smaller M helps the
46-bus case (4.8x fewer nodes) but not the IEEE 24 case, where the
solve time is dominated by heuristics, not by the tree. The upper end
of the south46 range comes from candidates at buses with no existing
line, which keep the angle-span bound.

`per_cycle` equals `global_theta` in `node_angle`. In `cycle_basis`
(IEEE 24) it bounds each candidate by its own fundamental cycle. The
LP relaxation bound (`continuous_phases=all`) does not depend on the
big-M on these cases.

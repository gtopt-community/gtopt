# `tep_n1_binato` — IEEE 24-bus and South Brazil 46-bus TEP with N-1

The two medium TEP systems of [`../tep_binato`](../tep_binato/README.md)
(data from the Schiavinato thesis [1], as parsed by
`cases/tep_binato/make_cases.py`, with its load errata), with an N-1 list
of one outage per existing corridor and **rescheduling per contingency**
(corrective, the model of Silva et al. [2]), using the normal rating.

The thesis data are **not redistributed**:

```bash
python tools/n1_cases.py --case tep_n1_binato --fetch --backend cplex
```

writes the JSONs here (git-ignored) and `expected.json`.  N-1 in expansion
is roadmap **Phase 3**: CTest registers these only with
`-DGTOPT_N1_TEP_TESTS=ON`, and only when the JSONs exist.

## Results (10^3 US\$)

| Variant | Status | Computed (exact, gap 0) | Published | Source |
|---------|--------|------------------------:|----------:|--------|
| `ieee24_base` (no N-1, redispatch) | golden | **152.000**, unique plan: 6-10, 7-8 ×2, 10-12, 14-16 (next best 155) | 152 | Romero et al. [3] |
| `south46_base` (no N-1, redispatch) | golden | **72.870**, unique plan: 2-5, 5-6 ×2, 13-20, 20-21 ×2, 20-23, 42-43, 46-6 (next best 74.733) | 72.87 | [3] |
| `ieee24_n1_corrective` | **benchmark, not a test** | partial: incumbent 441, bound 394.80 (gap 10.5 %) after 28 min | 441 (genetic algorithm); 329 with a 120 % emergency rating | [2], E. F. da Silva 2013 [4] |
| `south46_n1_corrective` | **benchmark, not a test** | partial: no N-1 feasible plan, root bound 136.99 after 22 min | 213 (genetic algorithm) | [2] |

Goldens: CPLEX 22.1.1 (`--backend cplex`), gap 0, 2 threads
(`reference/solver_versions.json`).  A no-good cut proves each base plan
unique (`plan_unique`).  `cases/tep_binato` solved by gtopt (CPLEX)
gives the same 72.87.  The South 46 plan leaves buses that have no load
and no generation unconnected; the operation re-check drops those dead
islands (`n1_reference.drop_dead_islands`).

**The exact N-1 corrective MILPs are benchmarks, not tests** (owner
decision 2026-12-03): one DC network copy per contingency on 24 / 46
buses is too heavy.  `expected.json` keeps their published values and
the partial CPLEX bounds above (`"expect": "benchmark"`), no planning
JSON is written for them, CTest does not register them, and no pytest
solves them.  To run them on purpose:

```bash
python tools/n1_cases.py --case tep_n1_binato --fetch --benchmark \
  --backend cplex --threads 8 [--big-m shortest_path]
```

`--big-m shortest_path` bounds each unbuilt candidate's angle difference
by the shortest path over the existing lines of each state, instead of
one global span.  It gives the same optimum (tested on Garver) and a
tighter relaxation.  It is off by default and was not used for the
partial runs above.

## Running

```bash
cd cases/tep_n1_binato
gtopt ieee24_n1_corrective.json --solver highs --output-directory results
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case ieee24_n1_corrective
```

## References

[1] M. Schiavinato, MSc thesis (TEP test-system data), UNESP,
<https://repositorio.unesp.br/bitstreams/2a0491c4-adf9-45dd-9043-4f24353b4e29/download>.
[2] I. de J. Silva et al., "Transmission network expansion planning with
security constraints," IEE Proc. GTD 152(6), 2005,
DOI [10.1049/ip-gtd:20045217](https://doi.org/10.1049/ip-gtd:20045217).
[3] R. Romero et al., IEE Proc. GTD 149(1), 2002,
DOI [10.1049/ip-gtd:20020026](https://doi.org/10.1049/ip-gtd:20020026).
[4] E. F. da Silva, MSc thesis, UNESP Ilha Solteira, 2013.

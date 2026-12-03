# `tep_n1_binato` — IEEE 24-bus and South Brazil 46-bus TEP with N-1

The two medium TEP systems of [`../tep_binato`](../tep_binato/README.md)
(data from the Schiavinato thesis [1], as parsed by
`cases/tep_binato/make_cases.py`, with its load errata), with an N-1 list
of one outage per existing corridor and **rescheduling per contingency**
(corrective, the model of Silva et al. [2]), using the normal rating.

The thesis data are **not redistributed**:

```bash
python tools/n1_cases.py --case tep_n1_binato --fetch   # long MILPs
```

writes the JSONs here (git-ignored) and `expected.json`.  N-1 in expansion
is roadmap **Phase 3**: CTest registers these only with
`-DGTOPT_N1_TEP_TESTS=ON`, and only when the JSONs exist.

## Published values (10^3 US\$)

| Variant | Published | Source |
|---------|----------:|--------|
| `ieee24_base` (no N-1, redispatch) | 152 | Romero et al. [3] |
| `ieee24_n1_corrective` | 441 (metaheuristic upper bound); 329 with 120 % emergency rating | [2], E. F. da Silva 2013 [4] |
| `south46_base` (no N-1, redispatch) | 72.87 | [3] |
| `south46_n1_corrective` | 213 (metaheuristic) | [2] |

The N-1 values in [2] come from a genetic algorithm, so the exact
reference MILP (`tools/n1_reference.py::solve_copies`, HiGHS, gap 0) may
find a cheaper plan; any difference is recorded in `expected.json`
(`published`) and in the report of the generating run.  These MILPs are
heavy (one DC network copy per contingency on 24 / 46 buses with up to 3
candidates per corridor): run them on a big host through `runq`.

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

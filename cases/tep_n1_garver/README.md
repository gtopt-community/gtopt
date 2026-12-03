# `tep_n1_garver` — Garver 6-bus transmission expansion with N-1

Static DC transmission expansion (TEP) of Garver's 6-bus system [1]
with the corridor data of Romero et al. [2], as in
[`../tep_binato`](../tep_binato/README.md) (same `make_cases.py`
tables, same model: one 0/1 candidate line per added circuit, at most 5
per corridor, one 8 760 h block, `annual_capcost` = cost / rating, so the
objective is the investment cost in 10^3 US\$), plus an **N-1 list with
one contingency per corridor**: the loss of one circuit (its first
existing circuit, or its first candidate; parallel candidates are built
in order, so that is "one circuit out" whenever the corridor has one).

N-1 in expansion is roadmap **Phase 3**; the CTest entries register
only with `-DGTOPT_N1_TEP_TESTS=ON`.

## Published optima

The N-1 Garver results of Silva et al. [3] (paywalled) are reproduced,
with the same plans, by the exact MIP of Trpovski & Hamacher [4]
(§IV.A, which states that its results match [3]) and by Khorasani's
thesis [5] (§7.2.1):

| Variant | Published (10^3 US\$) | Published plan | Reference here | Plan here |
|---------|---------------------:|----------------|---------------:|-----------|
| `garver_fixed_base` (generation 50 / 165 / 545 MW) | 200 [2] | 4×(2-6), 1×(3-5), 2×(4-6) | **200** | same |
| `garver_fixed_n1` | **298** [4] [5] | 4×(2-6), 2×(3-5), 1×(3-6), 3×(4-6) | **298** | **same** |
| `garver_redisp_base` (redispatch) | 110 [2] | 1×(3-5), 3×(4-6) | **110** | same |
| `garver_redisp_n1` (preventive) | **180** [4] | 1×(2-3), 1×(2-6), 2×(3-5), 3×(4-6) | **180** | **same** |
| `garver_redisp_n1_corrective` (redispatch per contingency, model of [3]) | **180** [5] | same | **180** | **same** |

Other published values use different assumptions and are **not**
comparable: 160 (E. F. da Silva 2013, 120 % emergency rating, at most 3
per corridor) and 250 (Lemos 2015, at most 10 per corridor).

## Reference model (`tools/n1_reference.py::solve_copies`)

A MILP with one explicit DC angle network per state (base + each
contingency), the disjunctive (big-M) KVL row for every candidate in
every state, `|f| ≤ rating · y`, symmetry breaking `y_k ≥ y_{k+1}` among
the parallel candidates, and the injections shared by all states
(preventive) or free per state (`_corrective`).  Big-M = Σ over
corridors of x · rating (a valid angle-span bound).  Islanding states are
**infeasible**, not skipped, as in the TEP literature (bus 6 is isolated
in the base network, so it needs two circuits).  HiGHS, optimality gap 0;
each Garver variant solves in seconds.  Every non-corrective plan is
re-checked with the PTDF N-1 LP on the built network (`operation_gap` =
0).

**For gtopt Phase 3:** the literature treats an islanding outage as
infeasible, whereas the gtopt default (`contingency_islanding = skip`)
would skip it and could leave bus 6 on a single circuit.  The TEP
variants must therefore run with islanding treated as a constraint;
which option value implements that is a Phase 3 design point.  Which
parallel candidate of a corridor gets built is arbitrary, so
`expected.json` pins the objective and `built_per_corridor`, and only
the flows of existing lines.

## Running

```bash
cd cases/tep_n1_garver
gtopt garver_fixed_n1.json --solver highs --output-directory results
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case garver_fixed_n1
```

## References

[1] L. L. Garver, "Transmission network estimation using linear
programming," IEEE Trans. PAS 89(7), 1970,
DOI [10.1109/TPAS.1970.292825](https://doi.org/10.1109/TPAS.1970.292825).
[2] R. Romero et al., "Test systems and mathematical models for
transmission network expansion planning," IEE Proc. GTD 149(1), 2002,
DOI [10.1049/ip-gtd:20020026](https://doi.org/10.1049/ip-gtd:20020026).
[3] I. de J. Silva, M. J. Rider, R. Romero, A. V. Garcia, C. A. Murari,
"Transmission network expansion planning with security constraints,"
IEE Proc. GTD 152(6), 828-836, 2005,
DOI [10.1049/ip-gtd:20045217](https://doi.org/10.1049/ip-gtd:20045217).
[4] A. Trpovski, T. Hamacher, "Scenario based N-1 transmission
expansion planning using DC mixed integer programming," TUM CREATE,
<https://web.archive.org/web/2022id_/https://www.tum-create.edu.sg/sites/default/files/files/Trpovski_ScenarioBasedN_2019.pdf>.
[5] H. Khorasani, PhD thesis, UNESP Ilha Solteira, 2015, ch. 7,
<https://repositorio.unesp.br/server/api/core/bitstreams/49de7fa6-4ac0-48eb-b6ea-0a23ccbb0abd/content>.

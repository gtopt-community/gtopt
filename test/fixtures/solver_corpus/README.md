# Solver corpus

Small LP/MIP cases that isolate solver failures (crash, wrong objective,
wrong status, stall), each with a `meta.json` (reference objective,
expected status, known failures per solver and version, issue links) and a
`README.md`.

```bash
gtopt_check_solvers --corpus --solver all          # case x solver matrix
ctest -L solver_corpus                             # default solver only
```

Layout, meta.json schema and how to add a case:
[docs/solver-corpus.md](../../../docs/solver-corpus.md).

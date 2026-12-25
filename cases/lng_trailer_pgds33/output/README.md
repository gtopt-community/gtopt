# gtopt output directory

This directory contains the output of a `gtopt` run.

| File / dir | Purpose |
|---|---|
| `planning.json` | Post-solve planning sidecar (Planning as gtopt left it after solving — useful for downstream tooling). |
| `gtopt_state.json` | **Pre-solve state snapshot** — fully-merged Planning (all `-s` inputs unified + every CLI override applied) written immediately BEFORE solve.  See *Reproducing this run* below. |
| `solver_status.json` | One-line solver outcome (status, method, elapsed time, scenes done). |
| `<Class>/` | Per-LP-class output Parquet streams (`Generator/generation_sol.parquet`, `Bus/balance_dual.parquet`, `Line/flowp_sol.parquet`, …).  Which fields appear depends on `--write-out`. |
| `logs/` | Per-(scene, phase) solver logs (`cplex_sc0_ph0.log`, `gtopt_1.log`). |
| `block_time.csv` | Only with point-sampled stages (`Stage.sampling = "point"`): node time of each block — values are samples at `time`, `duration` is a quadrature weight. |
| `README.md` | This file. |

## Reproducing this run

`gtopt` writes a **pre-solve state snapshot** to `gtopt_state.json` at the
START of every run, capturing the fully-merged Planning (all `-s` input
files unified + every CLI override applied — `--set`, `--no-mip`,
`--solver`, `--no-scale`, `--method`, etc.).

### Re-run with the same options

```bash
gtopt -s gtopt_state.json
```

The snapshot is self-contained; PAMPL `user_constraint_file` references
are stripped before write (constraints are inlined into
`user_constraint_array`), so a reload doesn't re-parse them on top of
already-merged constraints.

### Reproducibility contract

Re-running with no other CLI flags produces a **stable** LP across
iterations: snapshot N=2 vs snapshot N=3 written from a snapshot reload
are byte-identical, including the per-block LP coefficients.  Use the
snapshot for bug reports, audit trails, and regression-test fixtures.

### Inspect the snapshot

```bash
jq '.options' gtopt_state.json
jq '.simulation' gtopt_state.json
jq '.system | keys' gtopt_state.json
```

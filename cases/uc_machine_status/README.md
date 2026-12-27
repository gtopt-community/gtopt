# uc_machine_status — a machine shared by two configurations

Hand-solved cases of `Commitment.status_sum`
([unit commitment §4.5.2](../../docs/unit-commitment.md#452-machine-shared-by-several-configurations)).
A small combined cycle runs in open cycle (gas turbine TG alone) or in
closed cycle (TG and steam turbine TV).  The configurations carry the
energy; the machines carry the start cost and the limit on starts.

| Unit | Output \[MW\] | Cost \[\$/MWh\] | Uses |
|------|-------------|----------------|------|
| `TG_open` | 10 to 50 | 60 | TG |
| `TG_TV_closed` | 40 to 100 | 40 | TG, TV |
| `peaker` | 0 to 500 | 300 | — |

A start costs 1 000 \$ for TG and 500 \$ for TV.  Blocks of 1 h.

| Case | Load \[MW\] | What happens | Objective \[\$\] |
|------|-----------|--------------|---------------|
| `switch` | 30, 100, 30 | open, closed, open: TG starts once, also with `max_starts = 1` | 9 100 |
| `restart` | 30, 0, 30 | TG starts twice and stops once (200 \$) | 5 800 |
| `max_starts` | 30, 0, 30 | one start allowed: the peaker serves one hour | 11 800 |
| `exclusive` | 150 | TG cannot be in both cycles: 100 MW closed, 50 MW peaker | 20 500 |

Registered in `integration_test/CMakeLists.txt`, checked by
`tools/check_expected_values.py` against `expected.json`.

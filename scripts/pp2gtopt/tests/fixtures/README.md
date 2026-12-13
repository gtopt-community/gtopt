# pp2gtopt test fixtures

Expected outputs of the pandapower converter, used as golden files.

| Path | Contents |
|------|----------|
| `entities/build_<element>.json` | The GTOpt arrays (buses, demands, generators, external-grid generator, lines, transformers, physical lines) that each step of the converter produces for the reference network of the tests |
| `p5_mini.m` | Hand-made 4-bus MATPOWER case of the P5 converter regressions: a line, an `impedance` branch (TAP 1 between 230 / 115 kV), a trafo, an unrated branch (RATE_A 0), bus shunts, a unit with PMIN < 0 |
| `pglib_opf_case30_ieee.m` | PGLib-OPF v23.07 `case30_ieee` (CC BY 4.0, https://github.com/power-grid-lib/pglib-opf), unmodified: 3 `impedance` branches with RATE_A (#963) |
| `ieee30b_golden.json` | The full conversion of pandapower's `case_ieee30`, which must match [`cases/ieee30b`](../../../../cases/ieee30b/README.md) |

## Running the tests

```bash
cd scripts
pip install -e ".[dev]"
python -m pytest pp2gtopt/tests -q
```

`test_entity_snapshots.py` and `test_golden_round_trip.py` compare
the converter output with these files; after a deliberate change,
regenerate them with `PYTEST_UPDATE_GOLDEN=1 python -m pytest
pp2gtopt/tests` and review the diff.  The tests need pandapower.

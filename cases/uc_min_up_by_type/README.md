# uc_min_up_by_type — minimum up time by start type

Hand-solved cases of `Commitment.hot_min_up_time`, `warm_min_up_time` and
`cold_min_up_time`
([unit commitment §4.5.1](../../docs/unit-commitment.md#451-minimum-up-time-by-start-type)).
The times are those of an environmental rule for a coal unit: 36 h in
service after a cold start (48 h offline or more), 36 h after a warm one
and 20 h after a hot one (less than 8 h).

One bus, 48 blocks of 1 h, a load of 100 MW in the first hour only.  Unit
`u3`: 100 MW, 10 \$/MWh, 20 \$/h while on.  The backup costs 100 \$/MWh, so
`u3` serves the first hour (1 000 \$) and then stays on, at 20 \$/h, only as
long as it must.

| Case | Initial state | Hours on | Objective \[\$\] |
|------|---------------|----------|---------------|
| `hot_start` | off for 5 h | 20 | 1 400 |
| `cold_start` | off for 60 h | 36 | 1 720 |
| `online_cold` | on for 10 h after a cold start | 26 | 1 520 |

Registered in `integration_test/CMakeLists.txt`, checked by
`tools/check_expected_values.py` against `expected.json`.

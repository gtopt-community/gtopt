# uc_reserve_ramp — ramp shared with the reserve

Hand-solved cases of `Commitment.reserve_ramp_minutes`
([unit commitment §4.3](../../docs/unit-commitment.md#43-ramp-constraints-c4c5)).
One bus and one 200 MW unit at 10 \$/MWh with a ramp of 60 MW/h; the load
is 100, 130, 130, 100 MW in four blocks of 1 h.  The zone asks for 10 MW
of reserve each way; a missing MW costs 100 \$/MW per hour.

| Case | Option | Objective \[\$\] | Why |
|------|--------|---------------|-----|
| `reserve_ramp_off` | unset | 4 600 | 460 MWh; the unit gives 10 MW each way in every block |
| `reserve_ramp_tau5` | 5 min | 8 600 | the unit has 5 MW of ramp in 5 min; a change of 30 MW/h uses 2.5 MW of it: up 5, 2.5, 5, 7.5 MW, down 5, 7.5, 5, 2.5 MW; 40 MW·h missing |

Registered in `integration_test/CMakeLists.txt`, checked by
`tools/check_expected_values.py` against `expected.json`.

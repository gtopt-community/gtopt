# uc_reserve_output_range — reserve only inside an output range

Hand-solved cases of `ReserveProvision.output_min` / `output_max`
([unit commitment §7](../../docs/unit-commitment.md#output-range-of-a-reserve-output_min-output_max)).
One bus; g1 (1 \$/MWh, 10 to 100 MW) and g2 (10 \$/MWh).  The load is 25,
50, 80, 100 MW in four blocks of 1 h.  The zone asks for 10 MW of up
reserve; only g1 gives it, at 1 \$/MW, and a missing MW costs 100 \$.
With the range, g1 gives the reserve only between 35 and 60 MW.

| Case | Objective \[\$\] | Reserve by block \[MW\] | Why |
|------|--------------|------------------------|-----|
| `output_range_off` | 385 | 10, 10, 10, 10 | 35 + 60 + 90 + 200; g1 at 90 MW in block 4 |
| `output_range_on` | 2 005 | 0, 10, 10, 10 | 1 025 + 60 + 360 + 560; g1 at 25, 50, 50, 50 MW |
| `output_range_load_blocks` | 1 411 | 6, 10, 10, 10 | same data on load blocks: in block 1 the unit is in the range for 0.6 of the block (10 + 25 z ≤ 25), so 431 in place of 1 025 |

Registered in `integration_test/CMakeLists.txt`, checked by
`tools/check_expected_values.py` against `expected.json`.

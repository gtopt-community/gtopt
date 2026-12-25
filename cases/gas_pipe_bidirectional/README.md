# gas_pipe_bidirectional — two-way capacity-only gas pipes

Synthetic verification case for `GasPipe.bidirectional`
(#1157).  Every number is chosen for a hand check.

A distribution line A – B – C – D fed in the middle: one supply at B
(an LNG station, 100 USD/km³), loads A 30, C 40 and D 20 km³/h for one
1-h block, shed at 1000 USD/km³.  The three pipes are capacity-only
(`weymouth_mode: none`, 300 km³/h) and are declared in the direction a
data source might list them, not in the direction the gas flows:

| Pipe | Declared | `bidirectional` | Flow |
|------|----------|-----------------|------|
| `P_AB` | A → B | true | −30 (B → A) |
| `P_BC` | B → C | unset (one-way) | +60 |
| `P_DC` | D → C | true | −20 (C → D) |

Hand solution: the 90 km³/h of load is bought at B, cost
90 · 100 = **9 000 USD**.  With `bidirectional` unset on `P_AB` and
`P_DC` (one-way arcs) A and D are cut off and the cost is
50 · 1000 + 40 · 100 = 54 000 USD; the old work-around was a manual
reverse arc per pipe.

Run: `gtopt gas_pipe_bidirectional.json` (HiGHS).  Goldens (the hand
values): `output/solution.csv` and `output/GasPipe/flow_sol.csv`.
Pressures are not coupled to the flows (`none`), so they have no
golden.

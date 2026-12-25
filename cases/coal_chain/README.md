# coal_chain — coal supply chain with grades, ships and a dual-fuel unit

Synthetic verification case for the coal carrier (phase 2,
[design §7.3c](../../docs/design/diesel-carrier.md)).  Every number is
chosen for a hand check, not taken from a real system.

## Data

- Time: 2 stages × 2 blocks of 12 h (blocks 1–2 = hours 0–24, blocks
  3–4 = hours 24–48); scenarios `on_time` and `late_ship`, 0.5 each.
  Load 70 MW in the first block of each stage, 35 MW in the second.
- Grades: `sub` (20 GJ/t, 1.0 % S, 1.9 t CO₂/t) and `bit` (25 GJ/t,
  0.4 % S, 2.4 t CO₂/t).
- Sub-bituminous chain: ships unload at `port_sub` (berth `quay`,
  200 t/h, 40 \$/t): `ship1` 2000 t at hour 0 (24 h late in
  `late_ship`), `ship2` 1000 t at hour 6 (cancelled in `late_ship`);
  port yard with 120 t at the start; conveyor to `plant_sub`
  (≤ 100 t/h, 2 \$/t).
- Bituminous: rail into `plant_bit` (≤ 50 t/h, 75 \$/t).
- `u1_blend` (40 MW, VOM 2 \$/MWh) burns a blend of both plant nodes at
  10 GJ/MWh with `max_sulfur` 0.7 % (so t_sub ≤ t_bit).
- `u2_dual` (40 MW, VOM 2) burns sub coal at 10 GJ/MWh (0.5 t/MWh) in
  stage 1 and, by its `fuel_schedule`, diesel in stage 2 (0.25 m³/MWh,
  truck supply ≤ 2 m³/h at 800 \$/m³, so ≤ 8 MW).
- `backup` at 300 \$/MWh.

## Hand solution

Ship windows: `on_time` ship1 hours 0–10, ship2 waits for the berth and
unloads 10–15 (fixed injection 200 t/h in block 1, 50 t/h in block 2);
`late_ship` ship1 unloads 24–34 (stage 2), ship2 never comes.  Cargo
coal is fixed input: surplus goes to the port yard, so sub coal is worth
0 \$/t at the port and 2 \$/t at the plant when it is plentiful.

- `on_time`, block 1: U2 40 MW (20 t/h sub), U1 30 MW on an equal-tonnes
  blend (6.67 t/h of each grade); price = U1 cost
  2 + 10 · (2 + 75)/45 = **19.11 \$/MWh**.  Block 2: U2 35 MW, price
  2 + 0.5 · 2 = **3 \$/MWh**.
- `late_ship`, stage 1: only the 120 t of the yard; U2 burns them in
  block 1 (10 t/h = 20 MW), U1 runs on bituminous only (40 MW), the
  backup covers 10 MW: price **300 \$/MWh**, sub coal worth
  2 · (300 − 2) = 596 \$/t at the plant, 594 at the port.  Block 2: U1
  35 MW all-bit, price 2 + 10 · 75/25 = **32 \$/MWh**.
- Stage 2 (both scenarios): U2 on diesel; block 3 U1 40 + U2 8 + backup
  22, price **300**, diesel dual 4 · (300 − 2) = 1192 \$/m³; block 4 U1
  35, price **19.11**, diesel dual 800 \$/m³.
- Emissions (t/h): U1 blend 0.9556 · P, all-bit 0.96 · P, U2 coal
  0.95 · P, diesel 0.67 · P.

## Run

`gtopt coal_chain.json` (HiGHS).  Objective
0.5 · (245 372 + 261 312) = **253 342**.  Goldens (all equal to the hand
values): `output/solution.csv`, `output/Bus/balance_dual.csv`,
`output/CoalNode/balance_dual.csv`, `output/DieselNode/balance_dual.csv`,
`output/Generator/generation_sol.csv`,
`output/CoalGeneratorLink/fuel_sol.csv` (t per hour) and
`output/EmissionSource/emissions_sol.csv` (t CO₂ per block, one
synthesized source per link).

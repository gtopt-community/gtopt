# diesel_chain — smallest diesel supply chain (diesel carrier, phase 1)

Synthetic verification case for the diesel carrier
([design](../../docs/design/diesel-carrier.md)).  Every number is
chosen for a hand check, not taken from a real system.

- Electric: one bus, 10 MW load for 4 h (2 stages × 2 blocks of 1 h);
  a diesel unit (VOM 5 $/MWh, 0.25 m³/MWh through a
  `DieselGeneratorLink`) and a backup unit at 1000 $/MWh.
- Diesel: a ship supply at the terminal (800 $/m³, ≤ 3 m³/h), a truck
  route terminal → plant (20 $/m³, ≤ 1.5 m³/h), a plant tank holding
  2 m³ at the start, and a non-power load of 0.5 m³/h at the terminal
  (shed at 5000 $/m³).

Hand solution: the truck carries 1.5 m³/h × 4 h = 6 m³ and the tank
gives its 2 m³, so the plant burns 8 m³ = 32 MWh of diesel generation;
the backup covers the other 8 MWh.  Cost = 32 · 5 + 8 · 1000 +
(1.5 + 0.5) · 4 · 800 + 6 · 20 = **14 680**.  Duals: terminal 800 $/m³
(marginal supply), plant 4 · (1000 − 5) = 3980 $/m³ (truck limit
binds).

Run: `gtopt diesel_chain.json` (HiGHS).  Goldens (all equal to the hand
values): `output/solution.csv`, `output/DieselNode/balance_dual.csv`
and `output/DieselRoute/flow_sol.csv`.  The per-block split of the tank
draw is degenerate (any timing costs the same), so the tank and the
generator-link draw per block have no golden.

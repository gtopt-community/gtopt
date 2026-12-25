# fuel_oil_chain — smallest fuel-oil supply chain (FuelOil carrier)

Synthetic verification case for the fuel oil N°6 carrier
([design note](../../docs/design/diesel-carrier.md) §0, §2: the diesel
family on the `Carrier::FuelOil` instantiation).  Every number is
chosen for a hand check, not taken from a real system.

- Electric: one bus, 12 MW load for 4 h (1 stage × 4 blocks of 1 h);
  a fuel-oil unit (VOM 4 $/MWh, 0.25 m³/MWh through a
  `FuelOilGeneratorLink`) and a backup unit at 900 $/MWh.
- Fuel oil: a refinery supply (600 $/m³, ≤ 4 m³/h), a tanker route
  refinery → plant (15 $/m³, ≤ 2 m³/h), a plant tank holding 3 m³ at
  the start, and a non-power load of 0.5 m³/h at the refinery (shed
  at 4000 $/m³).

Hand solution: the tanker carries 2 m³/h × 4 h = 8 m³ and the tank
gives its 3 m³, so the plant burns 11 m³ = 44 MWh of fuel-oil
generation; the backup covers the other 4 MWh.  Cost = 44 · 4 + 4 · 900
+ (2 + 0.5) · 4 · 600 + 8 · 15 = **9896**.  Duals: refinery 600 $/m³
(marginal supply), plant 4 · (900 − 4) = 3584 $/m³ (tanker limit
binds).

Run: `gtopt fuel_oil_chain.json` (HiGHS).  Goldens (all equal to the
hand values): `output/solution.csv`,
`output/FuelOilNode/balance_dual.csv` and
`output/FuelOilRoute/flow_sol.csv`.  The per-block split of the tank
draw is degenerate (any timing costs the same), so the tank and the
generator-link draw per block have no golden.

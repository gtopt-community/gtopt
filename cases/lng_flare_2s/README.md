# lng_flare_2s — the flare outlet takes what the plant cannot use

The tank of `lng_room_2s`: 900 m³ in a 1 000 m³ tank, and a 600 m³
cargo that lands at the start of stage 2 (`delivery_mode: "arrival"`,
hard room bound). The tank therefore has to end stage 1 at 400 m³ or
less. Two 10-h stages, demand 100 MW:

- `gas` burns 1 m³/MWh from the tank. The gas was paid on the ship, so
  its `gcost` is only the non-fuel VOM, 3 \$/MWh. It is a small plant:
  **30 MW**, at most 300 m³ in a stage.
- `backup` costs 50 \$/MWh (100 MW).

The gas is used first: the plant burns all it can (300 m³, saving
47 \$/m³ of backup), but the ship needs 500 m³ of room, so the other
**200 m³ cannot be used** before the ship berths. Where they go is the
terminal's `surplus_mode`, never a penalty:

- `"hard"` (take-or-pay): nowhere, the LP is infeasible (a real data /
  physics signal; in SDDP the elastic filter handles it);
- `"reroute"`: part of the cargo is sold for its net-back
  `diversion_value` (`cases/lng_diversion_2s`);
- `"flare"` (this case): the vaporizers send the 200 m³ to the terminal
  GasNode `tank_gas` and the flare burns them there as gas, 120 km³
  (1 m³_LNG = 0.6 km³) at the O&M default
  `LngTerminal.default_flare_cost` = 1.1/0.6 \$/km³ (1.1 \$/m³_LNG, its
  whole LP cost): 12 km³/h in stage 1.  `flare_capacity: 30` km³/h is
  set explicitly: the 12 km³/h default (20 m³_LNG/h, the BOG / upset
  scale) would bind exactly here and leave the room dual degenerate.

There is no emission zone, and none is needed: the flare emissions are
**reported, not priced** (even with a priced zone, the LP is unchanged):

- `flare_co2_sol` = 2.04 tCO₂/km³ × 120 km³ = 244.8 tCO₂ (IPCC 2006,
  56.1 tCO₂/TJ × 22.6 GJ/m³_LNG ÷ 0.6 × 96.5 % combustion efficiency);
- `flare_ch4_sol` = 0.01383 tCH₄/km³ × 120 km³ = 1.66 tCH₄ (2 % unburnt
  at 98 % destruction efficiency, 40 CFR 98.233(n); field sensitivity
  ≈ 91 %, Plant et al. 2022);
- `flare_co2e_sol` = 244.8 + 29.8 × 1.66 = 294.268 tCO₂-eq (GWP100,
  IPCC AR6).

| Stage | gas [MW] | backup [MW] | flare [km³/h] | tank end [m³] |
|-------|---------:|------------:|-------------:|--------------:|
| 1 | 30 | 70 | 12 | 400 |
| 2 | 30 | 70 | 0 | 700 |

The objective is **72 020 \$**:

- dispatch: 2 × (30 × 3 + 70 × 50) × 10 = 71 800 \$;
- flare O&M: 120 km³ × 1.1/0.6 \$/km³ = 220 \$.

One more m³ of room saves one m³ of flaring, so the room dual is
−1.1 \$/m³ (`room_dual`), and so is the stage-1 tank value
(`energy_dual`): an extra m³ there could only be flared. Bus prices are
50 \$/MWh (backup marginal). Because the outlet costs only 1.1 \$/m³,
the room can lower a linked unit's bus price by at most
1.1 \$/m³ × heat rate (here 1.1 \$/MWh): no strongly negative CMg.

With a 500 MW plant the gas is all burnt (1 500 m³, 29 500 \$) and the
flare stays at 0, whatever the flare cost or the emission price. The
C++ unit tests cover that case, the three modes with free renewables
(`surplus_mode` hard / reroute / flare), and the per-terminal factors
(`test_lng_terminal_flare.cpp`, `test_lng_terminal_arrival.cpp`).

Run: `gtopt lng_flare_2s.json` (HiGHS).

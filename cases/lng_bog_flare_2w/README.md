# lng_bog_flare_2w — the gas-side flare is a BOG/upset outlet, not a cargo outlet

`cases/lng_bog_room_2w` (160 000 m³ terminal, heel 10 000 m³, boil-off
0.1 %/day, 150 000 m³ cargo at the start of week 2 at 300 \$/m³, CCGT
at VOM 3 \$/MWh and 0.3 m³/MWh, 2 000 MW of free renewables, load
2 500 MW) with the flare outlet: `surplus_mode: "flare"` at the terminal
GasNode `terminal_gas`.  The vaporizers send gas to the node and the
flare burns it there, in km³ of gas (1 m³_LNG = 0.6 km³): O&M default
1.1/0.6 \$/km³ (1.1 \$/m³_LNG), capacity default 12 km³/h
(20 m³_LNG/h, the boil-off / unloading-vapour scale of an import
terminal); emissions reported, not priced.

The ship needs the tank at the heel when it berths: 83 960 m³ must go
in week 1 beyond the economic burn (500 MW = 25 200 m³).  The flare
takes only 12 km³/h × 168 h = 2 016 km³ = 3 360 m³; the CCGT burns the
other 80 600 m³ against the free renewables — a terminal flare cannot
dispose of a cargo (terminal practice: displacement → recondenser →
compression to the pipeline → flare, the flare for vapour, BOG and
upsets only):

| Week | CCGT [MW] | renewables [MW] | flare [km³/h] | tank end [m³] | bus price [\$/MWh] |
|------|----------:|----------------:|--------------:|--------------:|-------------------:|
| 1 | 2 099.206 | 400.794 | 12 | 10 000 | 0 |
| 2 | 500 | 2 000 | 0 | 134 730 | 3 |

* Objective `3 · (105 800 + 25 200)/0.3 + 1.1 · 3 360 + 1 001 +
  300 · 150 000` = 1 310 000 + 3 696 + 1 001 + 45 000 000 =
  46 314 697 \$ (1 001 \$ = the boil-off, (840 + 70) m³, handled at
  `boil_off_handling_cost`, default 1.1 \$/m³).
* The capacity binds, so the burn is the marginal outlet: stage-1 tank
  value −10 \$/m³ (3/0.3), room dual −9.9923 \$/m³ (less the BOG
  handling of the m³ kept into week 2), bus price 0 \$/MWh (curtailed
  renewables) — not negative.
* Reported flare emissions in week 1: 2 016 km³ × 2.04 = 4 112.64 tCO₂,
  × 0.01383 = 27.888 tCH₄, 4 943.70 tCO₂-eq (GWP100 29.8).
  Regasification emissions (`regas_*_sol`): terminal fugitive methane
  on the gas regasified (0.018 % of the throughput).

With `flare_capacity: 600` (km³/h, not physical) the LP would flare all
83 960 m³ at 1.1 \$/m³ (45 597 357 \$, price 2.67 \$/MWh).  Compare
`lng_bog_room_2w` (`"hard"`: burn, 46 344 601 \$) and
`lng_bog_divert_2w` (`"reroute"`, net-back 150 \$/m³:
23 005 647.49 \$).

Run: `gtopt lng_bog_flare_2w.json` (HiGHS).

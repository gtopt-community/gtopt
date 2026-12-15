# lng_bog_flare_2w — flare outlet against free renewables

`cases/lng_bog_room_2w` (160 000 m³ terminal, heel 10 000 m³, boil-off
0.1 %/day, 150 000 m³ cargo at the start of week 2 at 300 \$/m³, CCGT
at VOM 3 \$/MWh and 0.3 m³/MWh, 2 000 MW of free renewables, load
2 500 MW) with the flare outlet: `surplus_mode: "flare"` (O&M default
1.1 \$/m³, capacity default 1 000 m³/h; emissions reported, not priced).

The economic burn is 500 MW (25 200 m³ a week).  The ship needs the tank
at the heel when it berths: `120 000 · 0.993 − 25 200 − flare = 10 000`,
so 83 960 m³ must go.  Burning them would only curtail the free
renewables (3/0.3 = 10 \$/m³ of VOM); flaring costs 1.1 \$/m³, so the LP
flares — the cheap physical outcome:

| Week | CCGT [MW] | renewables [MW] | flare [m³/h] | tank end [m³] | bus price [\$/MWh] |
|------|----------:|----------------:|-------------:|--------------:|-------------------:|
| 1 | 500 | 2 000 | 499.762 | 10 000 | 2.67 |
| 2 | 500 | 2 000 | 0 | 134 730 | 3 |

* Objective `3 · 50 400/0.3 + 1.1 · 83 960 + 300 · 150 000`
  = 504 000 + 92 356 + 45 000 000 = 45 596 356 \$.
* Room dual −1.1 \$/m³, stage-1 tank value −1.1 \$/m³: the week-1 bus
  price is 3 − 0.3 · 1.1 = 2.67 \$/MWh.  The flare outlet can lower a
  linked unit's price by at most 1.1 \$/m³ × 0.3 m³/MWh = 0.33 \$/MWh:
  no strongly negative CMg.
* Reported flare emissions in week 1: 1.224 · 83 960 = 102 767.04 tCO₂,
  0.0083 · 83 960 = 696.868 tCH₄, 123 533.71 tCO₂-eq (GWP100 29.8).

Compare `lng_bog_room_2w` (`"hard"`: burn, 46 343 600 \$) and
`lng_bog_divert_2w` (`"reroute"` at 2.9 \$/m³: 45 747 484 \$).

Run: `gtopt lng_bog_flare_2w.json` (HiGHS).

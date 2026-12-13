# lng_bog_room_2w — terminal with boil-off, heel and a cargo arrival

A literature-scale regasification terminal (orders of magnitude as GNL
Quintero / Mejillones and the LNG inventory-routing literature):

| Item | Value |
|------|-------|
| Tank | 160 000 m³ (`emax`), heel 10 000 m³ (`emin`) |
| Boil-off | 0.1 %/day = 0.365 p.u./year (0.7 % per 168-h week) |
| Initial level | 120 000 m³ |
| Cargo | 150 000 m³ at the start of week 2 (`delivery_mode: "arrival"`), 300 \$/m³ (≈ 12.5 \$/MMBtu at 24 MMBtu/m³) |
| Send-out | ≤ 1 000 m³/h |
| CCGT | 2 400 MW, 0.3 m³/MWh (≈ 3.3 MWh/m³), VOM 3 \$/MWh (non-fuel only: the gas is paid on the ship) |
| Renewables | 2 000 MW at 0 \$/MWh |
| Load | 2 500 MW, two 168-h weeks |

Hard take-or-pay (`surplus_mode: "hard"`: no reroute, no flare): the
gas must be used, so the CCGT burns it and the free
renewables are curtailed.

Hand solution (room row binding):

* Week 1: `120 000 · (1 − 0.007) − b₁ ≤ 160 000 − 150 000` ⇒
  b₁ = 109 160 m³ = 363 866.67 MWh = 2 165.873 MW of CCGT (send-out
  649.76 m³/h); renewables curtailed to 334.127 MW.  The tank ends at
  the heel, 10 000 m³, when the ship berths.
* Week 2: the economic 500 MW = 25 200 m³; the tank ends at
  `10 000 · 0.993 + 150 000 − 25 200 = 134 730` m³.
* Objective `3 · (109 160 + 25 200)/0.3 + 300 · 150 000`
  = 1 343 600 + 45 000 000 = 46 343 600 \$.
* Room dual −3/0.3 = −10 \$/m³ (`room_dual`, cost decrease per m³ of
  extra room); the bus price is 0 \$/MWh in week 1 (curtailed
  renewables are marginal) and 3 \$/MWh in week 2 (CCGT VOM).

With `delivery_mode: "uniform"` the room comes from week 2's own burn
(one m³ burnt in week 1 frees only 0.993 m³ after boil-off):
b₂ = (119 160 − 25 200) · 0.993 − 10 000 = 83 302.28 m³.

Run: `gtopt lng_bog_room_2w.json` (HiGHS).

The same terminal under the other outlets (`surplus_mode`):
`"reroute"` releases the cargo when its contract cost is below the
10 \$/m³ burn (`cases/lng_bog_divert_2w`); `"flare"` flares the
83 960 m³ at the 1.1 \$/m³ O&M instead of curtailing the free
renewables (`cases/lng_bog_flare_2w`), the cheap physical outcome.
The room dual is −10 \$/m³ here, but the bus price stays the
curtailed renewables' 0 \$/MWh, never negative.

# lng_bog_divert_2w — terminal with boil-off, heel and a releasable cargo

`cases/lng_bog_room_2w` (160 000 m³ tank, heel 10 000 m³, boil-off
0.1 %/day, 150 000 m³ cargo at the start of week 2, 300 \$/m³ purchase
price) under a reroute contract (`surplus_mode: "reroute"`) with
`diversion_cost: 2.9` \$/m³: a reroute of about 10 extra
voyage days at 50 000 \$/day for a ~4 TBtu cargo, ≈ 0.12 \$/MMBtu at
24 MMBtu/m³ (estimate; no published figure).

The forced burn costs 3/0.3 = 10 \$/m³ (CCGT VOM 3 \$/MWh, the gas
being paid on the ship, displacing free renewables), more than the
release, so:

* week 1 burns only the economic 500 MW = 25 200 m³ and ends at
  `120 000 · 0.993 − 25 200 = 93 960` m³;
* the room row `93 960 − 150 000·x ≤ 10 000` gives
  x = 83 960 / 150 000 = 0.559733 (83 960 m³ released);
* week 2 burns 25 200 m³ and ends at
  `93 960 · 0.993 + 66 040 − 25 200 = 134 142.28` m³;
* objective `3 · 50 400/0.3 + 300 · 150 000 + 2.9 · 83 960`
  = 504 000 + 45 000 000 + 243 484 = 45 747 484 \$ (the purchase price
  of the whole cargo is paid: take-or-pay is sunk);
* room dual −2.9 \$/m³; the week-1 bus price is 3 − 0.3 · 2.9 =
  2.13 \$/MWh (the CCGT is marginal at VOM plus the tank value), the
  week-2 price 3 \$/MWh;
* saving against burning (`lng_bog_room_2w`, 46 343 600 \$):
  596 116 \$ = 83 960 m³ × (10 − 2.9) \$/m³.

Run: `gtopt lng_bog_divert_2w.json` (HiGHS).

The reroute cost is declared in the contract (`diversion_cost`); with
`surplus_mode: "reroute"` and no `diversion_cost` the literature default
3.21 \$/m³ (0.15 \$/MMBtu) would give x = 0.559733 too, at
504 000 + 45 000 000 + 3.21 · 83 960 = 45 773 511.6 \$.  A reroute cost
above 10 \$/m³ makes burning cheaper (`lng_bog_room_2w`).  No flare
in this mode.

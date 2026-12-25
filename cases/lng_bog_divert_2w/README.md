# lng_bog_divert_2w — terminal with boil-off, heel and a releasable cargo

`cases/lng_bog_room_2w` (160 000 m³ tank, heel 10 000 m³, boil-off
0.1 %/day, 150 000 m³ cargo at the start of week 2, 300 \$/m³ purchase
price, sunk under take-or-pay) under a reroute contract
(`surplus_mode: "reroute"`) with the net-back `diversion_value: 150`
\$/m³ (≈ 7 \$/MMBtu at 21.4 MMBtu/m³: destination price − freight /
regas differential − the seller's profit share; illustrative).  No
separate `diversion_cost` (default 0).

The CCGT needs 500 MW (demand 2 500 MW, 2 000 MW of free renewables),
25 200 m³ a week; the tank holds enough for both weeks, so the cargo is
worth only its net-back here and is sold whole:

* week 1 burns the economic 500 MW = 25 200 m³ and ends at
  `120 000 · 0.993 − 25 200 = 93 960` m³;
* x = 1 (`LngTerminal/diversion_sol`): the room row is slack;
* week 2 burns 25 200 m³ and ends at
  `93 960 · 0.993 − 25 200 = 68 102.28` m³;
* boil-off handled at `boil_off_handling_cost` (default 1.1 \$/m³):
  (840 + 0.007 · 93 960) m³ · 1.1 = 1 647.492 \$;
* objective `3 · 50 400/0.3 + 1 647.492 + 300 · 150 000 −
  150 · 150 000` = 504 000 + 1 647.492 + 45 000 000 − 22 500 000 =
  23 005 647.492 \$;
* room dual 0; tank value −0.0077 \$/m³ in week 1 (a m³ kept into
  week 2 costs the handling of its boil-off, 0.007 · 1.1), 0 in week 2;
  bus price 3 − 0.3 · 0.0077 = 2.99769 \$/MWh in week 1, 3 \$/MWh in
  week 2 (the CCGT VOM): the reroute never pushes a price below it.
* against burning (`lng_bog_room_2w`, 46 344 601 \$, renewables
  curtailed, week-1 price 0 \$/MWh): 23 338 953.51 \$ less.

When the tank gas is scarce the marginal m³ is either burnt or sold,
and the CCGT's price is VOM + heat_rate × net-back
(`test_lng_terminal_arrival.cpp`, "bus price = VOM + heat_rate x
net-back").  No flare in this mode.  The reroute is decided with the
foresight of the arrival stage (no `diversion_notice` lag yet).

Run: `gtopt lng_bog_divert_2w.json` (HiGHS).

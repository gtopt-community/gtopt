# lng_diversion_2s — rerouting a cargo the plant cannot use

`cases/lng_flare_2s` (a 30 MW tank plant at its VOM 3 \$/MWh, a
50 \$/MWh backup), but under a reroute contract
(`surplus_mode: "reroute"`: the release column, no flare).  The
reroute cost is the literature default `LngTerminal.default_diversion_cost`
= 3.21 \$/m³: 0.15 \$/MMBtu × 21.4 MMBtu/m³, the middle of the
0.05–0.25 \$/MMBtu physical-diversion range (extra voyage days,
boil-off, port fees); `diversion_cost` overrides it.  The purchase price
stays sunk.

The plant burns all it can (300 m³ in stage 1); the ship still needs
200 m³ of room.  The order is use, then reroute: releasing a share x of
the 600 m³ cargo relaxes the room row by 600·x m³ at 3.21 \$/m³:

* x = 200 / 600 = 1/3 (`LngTerminal/diversion_sol`);
* stage 1: gas 30 MW, backup 70 MW, tank ends at 600 m³;
* stage 2: 600 + 400 − 300 = 700 m³ at the end;
* objective 71 800 + 200 · 3.21 = 72 442 \$;
* room dual −3.21 \$/m³ (the value of room is the reroute cost),
  stage-1 tank value −3.21 \$/m³; bus price 50 \$/MWh in both stages
  (backup marginal).

Under hard take-or-pay (`surplus_mode: "hard"`) the same data
is infeasible: the gas cannot be used before the ship.  With
`diversion_integer: true` the whole cargo is rerouted (600 · 3.21 =
1 926 \$, 73 726 \$).  The C++ unit tests (`test_lng_terminal_arrival.cpp`)
cover these.

Run: `gtopt lng_diversion_2s.json` (HiGHS).

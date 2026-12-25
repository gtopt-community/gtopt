# lng_diversion_2s — rerouting a cargo the plant cannot use

`cases/lng_flare_2s` (a 30 MW tank plant at its VOM 3 \$/MWh, a
50 \$/MWh backup), but under a reroute contract
(`surplus_mode: "reroute"`: the release column, no flare).  A rerouted
cargo earns its net-back `diversion_value` = 20 \$/m³ (required: resale
or destination price − freight / regas differential − the seller's
profit share; never the historical cargo price).  The separate
`diversion_cost` is unset (0): no published source fixes a physical
"diversion cost", so the net-back carries the whole economics.  The
purchase price stays sunk.

The plant burns all it can (300 m³ per stage: the 47 \$/m³ it saves
against the backup beat the 20 \$/m³ net-back).  The gas it cannot use
(no end value) is sold, the whole cargo (x = 1, column cost
(0 − 20) · 600 = −12 000 \$, a legitimate revenue):

* x = 1 (`LngTerminal/diversion_sol`);
* stage 1: gas 30 MW, backup 70 MW, tank ends at 600 m³;
* stage 2: 600 − 300 = 300 m³ at the end;
* objective 71 800 − 20 · 600 = 59 800 \$;
* room dual 0 (the room row is slack), tank value 0 \$/m³; bus price
  50 \$/MWh in both stages (backup marginal) — never negative: the
  reroute is revenue, not a penalty.

Under hard take-or-pay (`surplus_mode: "hard"`) the same data is
infeasible: the gas cannot be used before the ship.  The reroute is
decided with the foresight of the arrival stage (no `diversion_notice`
lag yet, see `docs/elements/gas.md`).  The C++ unit tests
(`test_lng_terminal_arrival.cpp`) cover these and the scarce-gas price
CMg = VOM + heat_rate × net-back.

Run: `gtopt lng_diversion_2s.json` (HiGHS).

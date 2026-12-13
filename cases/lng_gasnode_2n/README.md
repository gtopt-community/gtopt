# lng_gasnode_2n — LNG tank feeding a gas network

Synthetic case: an LNG terminal attached to a gas network
(`LngTerminal.gas_node`).  Its regasified send-out is a gas injection at
node `TERM` and drains the tank; a pipe carries the gas to the plant
node `PLANT`, where a CCGT and a city load take it.

One bus, three daily stages (one 24-h block each), demand 300 MW.

| Element | Data |
|---|---|
| `ccgt` | 100 MW, `gcost` 3 \$/MWh (non-fuel VOM only: the gas was paid on the ship), fuel from `PLANT` at 0.2 km³/MWh (`GasTurbine`) |
| `cheap` | 250 MW, 10 \$/MWh (not gas-fired) |
| `TERM` → `PLANT` | one Weymouth pipe, 50 km, 406 mm, 300 km³/h |
| `CITY` | 5 km³/h at `PLANT` (shedding 3 000 \$/km³) |
| `GNL` | tank 0–10 000 m³, `eini` 3 000 m³, no boil-off, hard take-or-pay (`surplus_mode: "hard"`: no reroute, no flare), `sendout_max` 100 m³/h, `regas_factor` 0.6 km³/m³ (1 m³ LNG ≈ 600 Sm³) |
| cargo | 8 000 m³ lands at the start of stage 2 (`delivery_mode: arrival`, hard room bound) |

One m³ of LNG is 0.6 km³ of gas = 3 MWh of CCGT output.

## Hand solution

- **Use first.** The CCGT is the cheapest unit (3 \$/MWh against
  10 \$/MWh), so it runs at its 100 MW in every stage: 20 km³/h of gas,
  plus the city's 5 km³/h, = 25 km³/h injected at `TERM`, a send-out of
  25 / 0.6 = 41.667 m³/h = 1 000 m³ per day.
- **Room before the ship**: `V_start(2) + 8 000 ≤ 10 000`, so the tank
  must be down to 2 000 m³ when stage 2 starts.  The network use of
  stage 1 (1 000 m³) makes exactly that room.
- Stages 2 and 3: tank 2 000 + 8 000 − 1 000 = 9 000 m³, then
  8 000 m³ (no end value).

| | Stage 1 | Stage 2 | Stage 3 |
|---|--:|--:|--:|
| ccgt [MW] | 100 | 100 | 100 |
| cheap [MW] | 200 | 200 | 200 |
| send-out `regas` [m³/h] | 41.667 | 41.667 | 41.667 |
| injection at `TERM` [km³/h] | 25 | 25 | 25 |
| pipe flow [km³/h] | 25 | 25 | 25 |
| tank at end [m³] | 2 000 | 9 000 | 8 000 |
| cost [\$] | 55 200 | 55 200 | 55 200 |

Objective 165 600 \$ (per stage 100 · 3 · 24 + 200 · 10 · 24).  The
pressures are degenerate (no `pressure_cost`) and the stage-1 room row
is exactly tight, so only the primal quantities above are compared.

Run: `gtopt lng_gasnode_2n.json`.

Gas the plants and the network cannot take before the ship: rerouted
under `surplus_mode: "reroute"` (`cases/lng_diversion_2s`), infeasible
under hard take-or-pay, flared under `surplus_mode: "flare"`
(`cases/lng_flare_2s`).

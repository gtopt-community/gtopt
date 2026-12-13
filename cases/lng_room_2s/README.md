# lng_room_2s — hard room bound before a cargo lands

One bus, demand 100 MW, stage 1 of 10 h and stage 2 of 15 h.  The tank
gas was paid on the ship, so the linked plant `gas` (1 m³/MWh, 500 MW)
costs only its non-fuel VOM, 3 \$/MWh.  `coal` (20 \$/MWh, 100 MW) is out
for maintenance in stage 2 (`capacity: [100, 0]`); `diesel` (80 \$/MWh,
100 MW) is the stage-2 alternative.  The LNG tank holds 900 m³ of
1 000 m³; a 600 m³ cargo lands at the start of stage 2
(`delivery_mode: "arrival"`) under hard take-or-pay
(`surplus_mode: "hard"`: no reroute, no flare; the gas must be used).

Without the room bound the gas is worth more in stage 2 (it displaces
diesel, 80 − 3 = 77 \$/m³) than in stage 1 (coal, 20 − 3 = 17 \$/m³):
all of it would wait for stage 2.  Room before the ship berths
(`room_bound`, default on): `V_end(1) + 600 ≤ 1 000`, so stage 1 must
use 500 m³ = 50 MW × 10 h.  The plant can take it, so the gas is
**used**: burning it saves 17 \$/m³ of coal.

| Stage | gas [MW] | coal [MW] | diesel [MW] | tank end [m³] | cost [\$] |
|-------|---------:|----------:|------------:|--------------:|---------:|
| 1 | 50 | 50 | 0 | 400 | 1 500 + 10 000 |
| 2 | 66.667 | 0 | 33.333 | 0 | 3 000 + 40 000 |

Objective 54 500 \$.  The room row dual is −60 \$/m³
(`room_dual`): one more m³ of room keeps one m³ for stage 2, where it
displaces diesel instead of coal (77 − 17 = 60 \$/m³).  Bus prices
20 \$/MWh (stage 1, coal marginal) and 80 \$/MWh (stage 2, diesel
marginal); tank values (`energy_dual`) 17 \$/m³ in stage 1 (the room
bound caps the carry-over) and 77 \$/m³ in stage 2.

With `delivery_mode: "uniform"` (or `room_bound: false`) the cargo only
has to fit at the end of stage 2: stage 1 runs coal only and stage 2
burns all 1 500 m³, 24 500 \$.  The room bound costs 30 000 \$ =
500 m³ × 60 \$/m³.

Run: `gtopt lng_room_2s.json` (HiGHS).  Gas the plants cannot take
before the ship: rerouted under a reroute contract
(`cases/lng_diversion_2s`), infeasible under hard take-or-pay, or flared
under `surplus_mode: "flare"` (`cases/lng_flare_2s`).

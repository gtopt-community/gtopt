# water_travel_time — waterway travel time, hand-solved

Two-junction river reach checked against hand-derived values
(`expected.json`, asserted by `tools/check_expected_values.py`).

## System

- 6 hourly stages, one 1 h block each, one scenario.
- `j_up` receives a fixed release `q = [0, 100, 0, 50, 0, 30]` m³/s.
  There is no storage, so `ww_river` carries exactly `q`.
- `ww_river` runs `j_up → j_down` with `travel_time` τ.
- `j_down` has no storage: its turbine `tur_down` (production factor
  1 MW/(m³/s), `g_hydro`, 0 USD/MWh) must pass the arrival `a_t`.
- Demand is 100 MW, with `g_thermal` at 50 USD/MWh.
- Hydro output is `g_hydro = a_t`, thermal is `100 − a_t`, and the
  objective is `50 · Σ_t (100 − a_t)` USD.
- `initial_transit_flow = 20` m³/s means the reach was carrying a steady
  20 m³/s before t = 0.

## Hand solutions

| Case | Routing | a_t [m³/s] | Objective [USD] |
|------|---------|------------|-----------------|
| `travel_off` | option unset (default off): instantaneous, though the data has τ | 0, 100, 0, 50, 0, 30 | 21000 |
| `travel_lag` | lag, τ = 2 h: `a_t = q_{t−2}`, `q_{<0} = 20` | 20, 20, 0, 100, 0, 50 | 20500 |
| `travel_lag_frac` | lag, τ = 1.5 h: `a_t = ½ q_{t−1} + ½ q_{t−2}` | 20, 10, 50, 50, 25, 25 | 21000 |
| `travel_buffer` | 1 linear reservoir, k = 2 h, implicit Euler | 13.333, 42.222, 28.148, 35.432, 23.621, 25.748 | 21574.76 |

Buffer recursion, in m³/s·h units with `s = S / 0.0036`:
`s_t (1 + 1/k) = s_{t−1} + q_t`, then `a_t = s_t / k`.
The steady start is `s_0 = k · 20 = 40`.

Water still in transit at the end of the horizon, `Waterway/transit_sol`
of stage 6:

- `travel_lag`: `0.0036 · (q_5 + q_6) = 0.108` hm³.
- `travel_lag_frac`: `0.0036 · (q_6 + ½ q_5) = 0.108` hm³.

Mass check for `travel_lag`: release 180 m³/s·h plus 40 m³/s·h initially
in transit equals arrivals 190 m³/s·h plus 30 m³/s·h still in transit
(30 · 0.0036 = 0.108 hm³).

## SDDP variants (one phase per hour)

Water travel times are an hourly-UC feature: under `method = sddp` (and
`cascade`) gtopt never applies them, even with
`model_options.use_water_travel_time = true` (one info line).  The SDDP
variants `travel_lag_sddp`, `travel_buffer_sddp` and `travel_spill_sddp`
carry the delays and the option on, and must reproduce the instantaneous
dispatch of `travel_off` (21000 USD).

The routing itself keeps cross-phase state (the in-transit volume, or
each buffer's content) for multi-phase monolithic builds; under SDDP it
is simply not built.

The other cases (`travel_*` without `_sddp`) set
`use_water_travel_time = true`; `travel_turbine` (41500 USD) and
`travel_spill` (20500 USD) delay the built-in outlet of a turbine and
the spill of a full reservoir.

The cases with a spill (`travel_spill*`) set
`model_options.spill_om_cost = 0` so the hand-solved objectives do not
carry the default spill O&M cost of the drain (spill_om_cost.hpp).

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

Under `method = sddp` (and `cascade`) gtopt applies water travel times
only on periodic stages with `periodic_water_travel = true` (below); these one-hour stages are not
periodic, so their links stay instantaneous even with
`model_options.use_water_travel_time = true` (one info line).  The SDDP
variants `travel_lag_sddp`, `travel_buffer_sddp` and `travel_spill_sddp`
carry the delays and the option on, and must reproduce the instantaneous
dispatch of `travel_off` (21000 USD).

The routing itself keeps cross-phase state (the in-transit volume, or
each buffer's content) for multi-phase monolithic builds; under SDDP it
is simply not built.

## Periodic typical periods (`travel_periodic_*`)

Two periodic stages (`period_hours = 4`, four blocks weighted 3 h each:
the typical 4 h period stands for 3 repetitions), τ = 1.5 h,
`g_hydro` capacity 60 MW and a drain at `j_down` (surplus arrival is
spilled, so the timing matters).  `travel_periodic_sddp` and
`travel_periodic_mono` set `periodic_water_travel = true`.  Their
`initial_transit_flow = 0` must be ignored by the wrap (the chained
rules would start from an empty channel: 76500 USD in monolithic).

Releases: stage 1 `q = [0, 100, 40, 40]`, stage 2 `q = [60, 0, 40, 40]`
m³/s.  The delay wraps around the period: `a_b = ½ q_{(b−1) mod 4} + ½ q_{(b−2) mod 4}`.

| Case | Method / option | a_t [m³/s] | Objective [USD] |
|------|-----------------|------------|-----------------|
| `travel_periodic_sddp` | SDDP, 2 phases | 40, 20, 50, 70 / 40, 50, 30, 20 | 73500 |
| `travel_periodic_mono` | monolithic, same stages | same | 73500 |
| `travel_periodic_chrono` | monolithic, chronological: each profile repeated 3 times hourly, `initial_transit_flow = 40` | the same day repeated | 73500 |
| `travel_periodic_off` | SDDP, `periodic_water_travel` unset (default off) | instantaneous | 78000 |

Objective: `50 · 3 · Σ_b (100 − min(a_b, 60))` per stage = 34500 +
39000.  The last 1.5 h of both profiles release 40 m³/s, so the
chronological repetition with a steady 40 m³/s history sees exactly
the wrapped arrivals: the periodic SDDP run, the periodic monolithic
run and the chronological monolithic run have the same objective.
Per period the arrivals sum to the releases (180 and 140 m³/s·h); the
steady volume in transit at the period boundary is `0.0036 · 40 · 1.5
= 0.216` hm³ (`Waterway/transit_sol`, not a state variable).

The other cases (`travel_*` without `_sddp`) set
`use_water_travel_time = true`; `travel_turbine` (41500 USD) and
`travel_spill` (20500 USD) delay the built-in outlet of a turbine and
the spill of a full reservoir.

The cases with a spill (`travel_spill*`) set
`model_options.spill_om_cost = 0` so the hand-solved objectives do not
carry the default spill O&M cost of the drain (spill_om_cost.hpp).

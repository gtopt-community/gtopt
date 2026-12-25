# water_travel_orero — Orero & Irving cascade with travel times

Literature validation of `Waterway.travel_time` (lag mode).

Source system:

- Orero & Irving (1998), "A genetic algorithm modelling framework and
  solution technique for short term optimal hydrothermal scheduling",
  IEEE Trans. Power Syst. 13(2):501–518, doi:10.1109/59.667375.
- Four reservoirs in cascade: 1 → 3 (τ = 2 h), 2 → 3 (3 h), 3 → 4 (4 h),
  4 → sea.
- 24 hourly periods and one equivalent thermal unit.
- Data as reproduced by Sindhu & Chandrasekharan (NPSC 2002), cross-checked
  against Duan & Jiang (Energies 15:4633, 2022) and Akram et al.
  (Sustainability 14:11673, 2022).

## Linear counterpart

The paper's model is nonlinear (P = f(V, Q), quadratic fuel cost).
`tools/water_travel_orero.py` writes its linear counterpart twice:

1. as gtopt JSON (one stage per hour, one turbine waterway and one spill
   waterway per plant, both carrying the plant's τ);
2. as an independent scipy/HiGHS LP written straight from the paper's
   lagged balance,
   `V(i,t) = V(i,t−1) + I − Q − S + Σ_m [Q(m,t−τ_m) + S(m,t−τ_m)]`.

Linearisation choices, identical in both:

- each plant's production factor is fixed at P(V_mid, Q_mid) / Q_mid:
  9.045, 7.719, 2.243 and 13.106 MW per 10⁴ m³/h;
- the thermal cost is linear at 25.2 USD/MWh (the marginal cost at
  1500 MW), and the constant 5000 USD/h is dropped;
- V(24) ≥ V_end, and spill is free.

The reference objectives are in `expected.json` (rtol 1e-6):

| Variant | Lagged flows before t = 1 | Reference objective [USD] |
|---------|---------------------------|---------------------------|
| `orero_lag` | 0 (as in the papers) | 928 221.21 |
| `orero_lag_q0` | steady Q_min on the turbined paths | 904 180.47 |
| `orero_nodelay` | no delays (`travel_time` unset) | 904 180.47 |
| `orero_outlet` | 0, delays on turbine outlets and spills | 928 221.21 |
| `orero_outlet_q0` | steady Q_min, delays on turbine outlets and spills | 904 180.47 |
| `orero_periodic` | one periodic day (`Stage.periodic`), lags wrapped around the day | 904 180.47 |
| `orero_periodic_outlet` | same, delays on turbine outlets and spills | 904 180.47 |

The `orero_outlet*` variants build the same LP through the other two
delayed links:

- turbines in built-in waterway mode, with `Turbine.junction_b` and
  `travel_time`. Q_min enters as the generator `pmin`, Q_max as the
  turbine `capacity`;
- reservoir spills with `spill_junction` and `spill_travel_time`.

They must match the waterway variants and the independent reference.

The literature optimum of the nonlinear model is about 922 000 USD. That
value includes the fixed thermal term and the nonlinear P(V, Q), so it is
not comparable one-to-one.

Without delays, the water released in the last τ hours still reaches the
downstream reservoirs. With delays and empty channels at t = 0, the
cascade has less water in the horizon. With the steady Q_min history,
the water arriving at the start matches what the end leaves in transit,
so the objective returns to the no-delay value.

The `orero_periodic*` variants put the 24 hours in ONE periodic stage
(a typical day) and the reference LP wraps the lag,
`Q(m, (t − τ_m) mod 24)` (`model_options.periodic_water_travel = true`).  No water is lost in the channels (unlike `orero_lag`), and
the large downstream reservoirs absorb the shift in timing, so the
optimum equals the no-delay one; the variant checks the wrapped rows
and their mass balance against the independent LP.

Regenerate with `python3 tools/water_travel_orero.py`.

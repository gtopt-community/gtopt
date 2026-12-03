uc_battery_modes — per-mode battery commitment

One bus, an 8-hour chronological day, a cheap `base` unit (20 \$/MWh,
100 MW), a `peaker` (85 \$/MWh) and a battery `bess` (60 MWh, 25 / 25 MW,
η = 0.95 / 0.95, eini = efin = 10 MWh, floors 10 MW charging / 8 MW
discharging).  Load: 60, 60, 55, 90, 135, 140, 110, 70 MW.

The battery's two operating modes are committed with explicit
battery-mode Commitments, each with its own options:

```json
"commitment_array": [
  {"uid": 1, "name": "uc_bess_gen", "battery": "bess", "mode": "discharge",
   "relax": false, "startup_cost": 40, "min_up_time": 2},
  {"uid": 2, "name": "uc_bess_dem", "battery": "bess", "mode": "charge",
   "relax": false, "startup_cost": 25, "min_up_time": 3}
]
```

The charge-side start cost and minimum up time are not reachable with the
legacy `Battery.commitment: true` (Converter `u_charge` binary).  The
charge / discharge exclusivity row (`Battery.exclusive_charge_discharge`,
default on) acts on the two Commitment statuses.

The goldens in `output/` were produced with HiGHS 1.16 (MIP).

See docs/input-data.md §3.23 and docs/unit-commitment.md §10.1.

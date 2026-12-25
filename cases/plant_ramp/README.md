# plant_ramp — plant-level ramp and a battery charged only by its plant

One bus, four 1 h blocks, `scale_objective = 1`.  Two native features:

- `Plant.ramp_up` / `ramp_down` (30 MW/h) on the SUM of the two hydro
  units `HYD_U1` + `HYD_U2` (each 100 MW, 10 $/MWh; each unit alone could
  jump 100 MW).  `HYD_U1.initial_generation = 20` gives the first block
  its previous value.  This is the native form of the PLEXOS
  `<plant>maxramp` user constraints (`ANGOSTURAmaxramp`).
- `Battery.charge_source = "PV"`: `BAT_PV` (30 MW / 60 MWh, η = 1) may
  charge only up to the PV output of the same block (PV 30 MW in blocks
  1–2, 0 after).  The PV keeps its own bus.  This is the native form of
  the PLEXOS `CRCA_<battery>` rows.

Load 20, 20, 120, 120 MW; `PEAKER` 100 $/MWh covers the rest.

Hand optimum.  In blocks 1–2 the hydro output is `20 + charge − PV ≤ 20`
(the charge is capped by the PV output), so the plant sits at 20 MW and
can only ramp to 50 MW in block 3 and 80 MW in block 4.  The battery
stores 2 × 30 MWh from the PV and discharges 30 MW in blocks 3 and 4:

| Block | Load | Hydro Σ | PV | Charge | Discharge | Peaker |
|-------|------|---------|----|--------|-----------|--------|
| 1 | 20 | 20 | 30 | 30 | 0 | 0 |
| 2 | 20 | 20 | 30 | 30 | 0 | 0 |
| 3 | 120 | 50 | 0 | 0 | 30 | 40 |
| 4 | 120 | 80 | 0 | 0 | 30 | 10 |

Objective = (20 + 20 + 50 + 80)·10 + (40 + 10)·100 = 1700 + 5000 =
**6700 $**.  Without the plant ramp the hydro would cover blocks 3–4
alone; without `charge_source` the battery would also charge from the
hydro units.

```bash
gtopt cases/plant_ramp/plant_ramp.json -d out_plant_ramp
```

Unit tests: `test/source/test_plant_ramp.cpp`,
`test/source/test_battery_charge_source.cpp`.

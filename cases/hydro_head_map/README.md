# `hydro_head_map` — production factor as an OperatingMap table

One reservoir, one turbine and two thermal units over three phases
(one stage of six 4-hour blocks each), solved with SDDP.  The turbine's
production factor rises with the stored volume (the head), given as an
`OperatingMap` on the turbine (`host_class: turbine`) instead of a `ReservoirProductionFactor`:

| volume [hm³] | 0 | 20 | 60 | 100 |
|---|---|---|---|---|
| pf [MW/(m³/s)] | 1.0 | 1.3 | 1.5 | 1.6 |

## Source

Written for GTOpt (synthetic; the concave pf(V) shape of a storage
plant, as in the Orero–Irving cascade of formulation §5.10).

## System

| Element | Data |
|---------|------|
| Time | 3 phases × 1 stage × 6 blocks of 4 h |
| Reservoir | `rsv1`: 0–100 hm³, starts at 20, inflow 10 m³/s |
| Hydro | `hydro_gen` 320 MW through `tur1` (waterway up to 200 m³/s); map `tur1_head`, `formulation: taylor` |
| Thermal | `coal` 100 MW at 30 USD/MWh, `diesel` 300 MW at 100 USD/MWh |
| Demand | `load`: 80, 80, 400, 400, 400, 300 MW per stage |

The water is scarce (about 23 hm³ against some 32 hm³ of diesel
energy to displace), so the reservoir's end volumes are a real choice.

## Running

```bash
cd cases/hydro_head_map
gtopt hydro_head_map.json --output-directory results
```

`tools/check_hydro_head_map.py --gtopt <gtopt> --work-dir <dir>` solves
five variants (map / RPF × taylor / iterative, and map fixed) and checks
that the map equals the RPF on the same curve (objective and end
volumes) and that the reported ratio is the curve at the reported
volume.  It does not compare the water held by `taylor` and `iterative`:
they stop at different operating points, so either can hold more.  CTest:
`e2e_hydro_head_map` and `slow_hydro_head_map_12phases`.

# flex33bw — TSO–DSO flexibility of the Baran & Wu 33-bus feeder

This case is one direction of the flexibility-region sweep of
`opendss2gtopt.bench_flex`: the **maximum export** direction
(θ = 180°: minimise the TSO→DSO active power).  It covers 24 hourly
blocks with the PV and load profiles of IEEE DataPort bphb-a466 on the
Baran & Wu 33-bus, 12.66 kV feeder.  The model is LinDistFlow with a
0.95–1.05 p.u. band; the slack is at 1.0 p.u.  The 15 PV inverters can
curtail and supply Q inside `P² + Q² ≤ S²` (`s_rating_pu = 1`).
`output/` is the HiGHS golden (status, objective, `Demand/load_sol`:
the export sink per hour).

## Data and attribution

- G. C. Kryonidis, "Hourly generation and consumption data for
  estimating flexibility at the TSO-DSO interface", IEEE DataPort,
  doi:[10.21227/bphb-a466](https://doi.org/10.21227/bphb-a466), CC BY
  4.0.  File `Input Data (33-bus network).zip`, SHA-256
  `d7bbf71c6480dbe384521496f9e54e8c24a6f037e52e715547a714b3af833a9c`.
  The dataset also cites Kryonidis et al., IEEE TSTE 11(2) 2020.
- Network: M. E. Baran, F. F. Wu, IEEE TPWRD 4(2) 1989,
  doi:10.1109/61.25627.  It is taken from MATPOWER 8.0 `case33bw`
  (BSD-3-Clause); the five ties are left open.
- Changes made: W became MW.  Each load's constant power factor comes
  from its `Qload / Pload`.  Each PV profile is divided by its
  `Pgen_rated`.  No original file is committed.

## Sweep devices (optimisation only, not physical)

gtopt prices active power only.  So the interface `P` and `Q` are
carried by priced devices at the slack:

- `tso_import` / `tso_export`: the active power, at `∓cos θ · 10 $/MWh`;
- `tso_q_inj` / `tso_q_abs`: the reactive power, fixed-power-factor
  units with `Q = ±1000 P`, at `∓sin θ · 10 $/MVArh`.

Series losses are priced at 30 $/MWh (`loss_thermal_cost`).  This is above
every bus dual of the sweep, so a direction that pays for import cannot
fill the piecewise loss relaxation with phantom losses.  A first run
without this price showed 13.16 MW of "import" against a load of
about 3 MW.

## Rebuild and the full sweep

```bash
cd scripts
python -m opendss2gtopt.bench_flex build --mat '<dir>/Input Data.mat' \
  --buses 33 --theta-deg 180 -o ../cases/flex33bw/flex33bw.json
GTOPT=<build>/standalone/gtopt
python -m opendss2gtopt.bench_flex sweep --mat '<dir>/Input Data.mat' \
  --buses 33 --directions 16 --gtopt $GTOPT -o /tmp/flex33
```

## Results (16 directions, HiGHS 1.16.1, gtopt v1.4.0-110-gfaf2fc028e)

Interface exchange TSO→DSO, in MW and MVAr, for selected hours.  The
area is that of the 16-point support-point hull, in MW·MVAr.

| hour | P min | P max | Q min | Q max | area |
|---|---|---|---|---|---|
| 01 | 1.349 | 1.349 | −5.270 | 3.762 | 0.00 |
| 08 | 2.657 | 2.657 | −5.213 | 2.886 | 0.00 |
| 12 | −2.693 | 2.784 | −5.279 | 7.719 | 48.65 |
| 15 | −4.238 | 2.713 | −5.275 | 7.872 | 54.67 |
| 20 | 1.209 | 3.008 | −5.119 | 5.414 | 16.46 |

- **P range.**  The upper bound is load + losses (all PV curtailed).
  The lower bound is load − available PV + losses, with the voltage band
  binding.  At hour 15 the exporting LP curtails 0.07 MW of 7.37 MW and
  bus voltages reach 1.05 p.u.
- **Q range at night.**  It comes from the inverters' full
  `S` rating at P = 0 (a STATCOM-at-night assumption).
  `--no-pv-q` removes it.
- **No published numbers.**  The dataset gives none, so this is a
  reproduction of the method, not of a published table.

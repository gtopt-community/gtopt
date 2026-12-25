# pbcep_ieee118: IEEE 118-bus generation expansion with UC and reserves

Source: D. A. Tejada-Arango and G. Morales-España, "Power-Based
Generation Expansion Planning Data", IEEE DataPort, DOI
[10.21227/rekw-2362](https://doi.org/10.21227/rekw-2362), CC BY 4.0
(`PB-CEP_IEEE_118-bus.xlsx`, SHA-256
`3de96e9620bff1d96e7c3b08a1db0f8a58947a0aa1ce49361e816e245501be65`).
Paper: *IEEE Trans. Power Syst.* 35(3):2390–2400, 2020
([arXiv:1902.07779](https://arxiv.org/abs/1902.07779)).

Region: modified IEEE 118-bus reference system (USA), 24 h.

## How it was made

```bash
pbcep2gtopt PB-CEP_IEEE_118-bus.xlsx --name pbcep_ieee118 \
  -o cases/pbcep_ieee118
```

Changes made to the data:

- 24 hourly blocks (`DemandReserveIG`); the 5-min subperiod table
  (`DemIG_sp`) is available via `--subperiods {2,3,4,6,12}`.
- `sc02` and `sc03` have zero probability in the workbook; only `sc01`
  (p = 1) is kept.
- Each thermal plant has one generator per unit (`MaxUnits = 2`), each with
  its own integer build decision and `Commitment` (hot/warm/cold start
  tiers, no-load cost, ramps).  Wind output (`Pw.Wind01..03`, in MW) is normalised by its
  24-h maximum into `GeneratorProfile`; `pRESCurtCost = 0`.
- Storage efficiency `Efficiency` is applied on charge
  (`input_efficiency = Efficiency`, `output_efficiency = 1`), matching
  eq. (23) of the paper.  Power and energy modules are coupled by
  `energy_power_ratio` (PSH 12 h, CAES 24 h, Li-ION 4 h).
- Secondary up/down reserve = 2.5 % of total hourly demand
  (`p2ndResUPPerc` / `p2ndResDWPerc`), shortage priced at `pENSCost`
  = 10,000 \$/MWh.  A unit offers at most its 5-min ramp; storage also
  needs two hours of stored energy behind its offer.
- CO₂ price = 126 \$/tCO₂ on `CO2EmissFact × SlopeVarCost / 1000`
  [tCO₂/MWh]; the CO₂ of the no-load heat is not priced, as in eq. (1) of
  the paper (`--noload-co2` adds it).
- Expandable units use gtopt's `energy_block` UC rows (native
  `power_based` requires fixed `pmax`; pass `--no-investment` for
  native power-based UC).

## Result

- Tight-gap CPLEX 22.1 reference (gap 1e-4, ~90 s on a loaded host):
  **9,627,528.87 \$** per day.
- The committed JSON sets `solver_options.mip_gap = 0.01` so CI finishes
  in bounded time; at a 1 % gap CPLEX reaches the same plan and HiGHS
  1.16.1 gives 9,656,439.52 \$ (~130 s).
- Paper Tables II-IV, stage 1 (Gurobi 8.1, 0.1 % gap).  The case uses
  gtopt's energy-based UC, so the EB column is the one to compare; PB is
  the paper's power-based model:

  | | gtopt | EB | PB |
  |---|---|---|---|
  | Total cost \[M\$\] | 9.63 | 10.15 | 8.94 |
  | Storage investment \[M\$\] | 0.27 | 0.43 | 0.19 |
  | Thermal investment \[M\$\] | 0.90 | 1.01 | 1.17 |
  | Operation \[M\$\] | 8.46 | 8.71 | 7.58 |
  | CO₂ \[kt\] | 61.9 | 63.1 | 54.0 |
  | Wind curtailment \[%\] | 0.0 | 5.8 | 0.7 |
  | PSH / Li-ion \[MW\] | 750 / 150 | 1250 / 150 | 500 / 150 |
  | Coal / gas / oil \[MW\] | 3830 / 210 / 250 | 4380 / 360 / 50 | 5030 / 420 / 100 |
  | Coal / wind energy \[MWh\] | 65870 / 20033 | 67540 / 18880 | 62913 / 19887 |

- gtopt is 5.1 % below EB, with all the wind placed and less coal and
  pumped storage.  EB holds the change from one hour to the next, plus the
  reserve, within the ramp of 5 minutes (eqs. 26-29).  gtopt does not:
  the hourly ramp is the hourly one, and the reserve is limited to 5
  minutes of ramp separately.  With the hourly ramps cut to 5 minutes (an
  approximation of those equations) gtopt gives 11.18 M\$, so EB lies
  between the two.
- Until 2026-12-23 the case committed each plant with one status over its
  two units, took the load at bus 117 as free generation and had no ramp
  or energy limit on the reserve: 9,876,039.90 \$.

Registered as the slow case `e2e_pbcep_ieee118_{solve,check}`
(`GTOPT_SLOW_TESTS=ON`), which checks the objective within 1.2 % plus
zero-unserved-load and zero-reserve-shortage bounds in `expected.json`
(no CSV golden is pinned because near-tie expansion plans vary with the
solver and thread determinism).

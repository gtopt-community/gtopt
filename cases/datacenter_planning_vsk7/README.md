# datacenter_planning_vsk7 — data-center cooling planning with waste-heat ADS

An approximation, built only from existing gtopt elements, of the
data-center planning case in IEEE DataPort dataset vsk7-rt36.  It plans
the cooling plant of a 5500-server data center: integer adsorption
chillers (ADS) driven by the server waste heat, and continuous
vapour-compression chillers (VCR).  It also schedules the servers
(DVFS level, interactive tasks served at once, batch tasks deferred
within the day) against an hourly electricity price with a CO2 price.

## Source and citation

- Data: Kang Wang (University of Macau), "Dataset for Optimal Planning
  of Data Center", IEEE DataPort, 2026,
  doi:[10.21227/vsk7-rt36](https://doi.org/10.21227/vsk7-rt36),
  licensed [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  File used: `Case_Study_Parameters_final.xlsx`.
- Paper the data supports (identified from the author's ORCID; the
  DataPort page names no paper): K. Wang, H. Hui, C. Ye, Y. Ding,
  "Optimal Planning of Data Center Coupled with On-site
  Electricity–Heat–Cooling Conversion", *IEEE Transactions on Smart
  Grid*, 2026 (early access),
  doi:[10.1109/TSG.2026.3750936](https://doi.org/10.1109/TSG.2026.3750936).
  It is not open access, so its numerical results are not reproduced
  here; the open abstract describes a MILP that uses a 2-D SOS2
  approximation of the temperature-dependent ADS map and is solved by
  Benders decomposition.

### Changes made to the data (CC BY 4.0 notice)

- Values come from the xlsx, not from the dataset README.  The two
  disagree.  The xlsx gives:
  - redundancy factor 1.25 (README: 1.1);
  - ADS cost 127 550 USD/unit (README: 124 500 USD/unit);
  - carbon price 29 USD/tCO2 (README: 20 USD/tCO2);
  - price curve 0.0473–0.0785 USD/kWh, mean 0.0606 USD/kWh (README:
    0.0333–0.0552 USD/kWh);
  - several flow rates.

  The xlsx header gives the workload in tasks/s (README: tasks/h).
  With 50 tasks/s per server and at most 5500 servers, only tasks/s
  is consistent, so the case uses tasks/s.
- Unit changes: kW → MW, tasks/s → ktask/s, servers → kservers.
- The VCR COP is not in the dataset.  The case assumes 4.0
  (`--vcr-cop`; sensitivity runs at 3.0 and 5.0 below).
- The ADS map (1000 points) is reduced to a single operating point (see
  below).

## Mapping to gtopt elements

| Paper / data | gtopt element |
|--------------|---------------|
| Grid purchase at hourly price | `Generator` `grid`, `gcost` = price [USD/MWh] |
| CO2 0.392 kgCO2/kWh at 29 USD/t | `EmissionSource` `rate` 0.392 tCO2/MWh + `EmissionZone` `price` 29 USD/tCO2 |
| Servers, DVFS levels 1.8/2.1/2.4/2.7/3.0 GHz | `CarrierProcess` `servers`, one mode per level. Activity = running kservers (capacity 5.5). In: P_idle + k f³ [MW/kserver]. Out: 50 f/3 ktask/s, and heat = power (70 % `liquid_loop`, 30 % `air_room`) |
| Interactive workload | `CommodityDemand` (lmin = lmax) on `CommodityNode` `compute` |
| Batch workload, deferrable within the day | `CommodityDemand` of the arrivals on node `batch`, fed from `compute` by `batch_dispatch`. A `CommodityStorage` `batch_queue` has emax = eini = efin = daily batch volume, so cumulative service ≤ cumulative arrivals (no service before arrival) and the queue is empty at the end of the day |
| Liquid cooling, COP 17.5 | `CarrierProcess` `liquid_cooler`: liquid heat in, 1/17.5 MW_e in |
| VCR, 358.7 USD/kW | `CarrierProcess` `vcr`: air heat in, 1/COP MW_e in; continuous expansion (`expcap` 1 kW), `overnight_capcost` + `economic_life` 35 y + `wacc` 0.03 |
| ADS, 127 550 USD/unit, aux 2.685 kW/unit | `CarrierProcess` `ads`. Activity = running units. Per unit it takes in q/COP of liquid heat, q of air heat and 2.685 kW_e. Integer modules (`integer_expmod`), same annuity |
| Redundancy: cooling capacity ≥ 1.25 × air heat load | PAMPL constraint `cooling_redundancy` per block (`<case>.pampl`, `system.user_constraint_file`): q·N_ads + C_vcr ≥ 1.25 × 0.3 × server power |
| Annualisation CRF(3 %, 35 y) = 0.04654 1/yr | native annuity (`overnight_capcost`, `economic_life`, `wacc`) |
| 24-h day as a year | 24 blocks of 365 h each (one representative day, 8760 h). Variants `_rpw` and later also set `Stage.period_hours` = 24 and make the queue a `daily_cycle` storage: durations stay the cost weights, the queue runs on real 1-h steps |
| Batch deadline D h (`_deadline4`, sweep) | per-block `emin` of `batch_queue`: L_b ≥ Q − (A_b − A_{b−D}), i.e. cumulative service S_b ≥ cumulative arrivals A_{b−D} |
| Interactive QoS (`_qos`) | second server class `servers_inter` (5 DVFS modes + idle mode at P_idle) on node `compute_inter`; PAMPL rows `server_count` (both classes ≤ 5500 servers) and `interactive_headroom` ((1−ρ)·busy ≤ ρ·idle, ρ = 0.7) |
| ADS map (`_map8`) | 8 ADS modes = map points T_gen {45, 47.7, 50.41, 52.21} °C × T_cond {22, 25.31} °C; block-scope `DecisionVariable` `ads_avail_m` (units at point m) so the redundancy row counts each point at its own capacity |

### Approximations

- **ADS map → one point.**  The default is the map point nearest the
  mean temperatures: T_gen 48.83 °C, T_cond 25.31 °C, COP 0.584,
  q 33.87 kW/unit.  Variant `_best` uses 52.21 °C / 22 °C, COP 0.664,
  q 56.58 kW/unit.
  - The case has no generator, condenser or cooling-tower temperatures,
    and no ambient wet-bulb data.  With all 1000 map points as modes,
    the LP would just pick the best one, so the map is not used that
    way.
  - COP is constant at part load.  The running unit count is
    continuous and at most the installed integer count.
- **DVFS f³.**  The 5 discrete levels are exact at each level; mixing
  levels is time sharing.
  - A fully loaded server needs P_idle + k f³ (0.2 kW + 0.0075 f³ kW).
    At 3 GHz that is 0.4025 kW, against the dataset's 0.4 kW peak.
  - The cost per task, (P_idle + k f³)/(μ₀ f/f₀), is lowest at
    f* = (P_idle / 2k)^(1/3) = 2.37 GHz.  The LP picks the 2.4 GHz
    level, the closest one.
- **Server on/off.**  The default lets the LP switch servers off (the
  count is continuous).  Variant `_always_on` keeps all 5500 servers on,
  with an idle mode at P_idle.
- **Not modelled:**
  - pump and fan cube laws (the pump is about 1.5 W at the largest flow;
    the tower fan could reach about 61 kW at 150 m³/s);
  - heat-exchanger temperatures and the flow–temperature (bilinear)
    balances;
  - the generator / condenser temperatures as states (see the gap
    table below).
- **QoS ρ = 0.7 is an assumption.**  The dataset gives no utilisation
  or latency limit.  The headroom model is exact when the server power
  is linear in utilisation at a fixed frequency (n servers at load ρ =
  ρn busy + (1−ρ)n idle servers); the headroom is counted in servers,
  not in tasks/s at a frequency.
- **Deadline.**  Arrivals of hour k are served by the end of hour
  k + D, and all by the end of the day (the queue closes at `efin`).
  D = 0 is the no-deferral case.

## Results (HiGHS 1.16.1, gtopt master binary 78fdcfc901, VCR COP 4.0 unless noted)

| Variant | ADS units | VCR kW | Annual cost USD/yr | Grid MWh/day | tCO2/yr | PUE |
|---------|-----------|--------|--------------------|--------------|---------|-----|
| base (mean ADS point) | 5 | 457.0 | 784 660 | 29.36 | 4201 | 1.075 |
| `_best` ADS point | 6 | 286.9 | 765 162 | 28.43 | 4067 | 1.041 |
| `_vcr_only` | 0 | 626.3 | 786 479 | 30.45 | 4357 | 1.115 |
| `_always_on` servers | 11 | 144.6 | 934 370 | 33.08 | 4733 | 1.040 |
| base, VCR COP 3.0 | 7 | 389.3 | 792 139 | 29.20 | 4178 | 1.069 |
| base, VCR COP 5.0 | 0 | 626.3 | 776 040 | 30.04 | 4299 | 1.100 |
| `_rpw` (representative-day weight) | 5 | 457.0 | 784 660 | 29.36 | 4201 | 1.075 |
| `_deadline4` (D = 4 h) | 5 | 457.0 | 785 131 | 29.36 | 4201 | 1.075 |
| `_qos` (ρ = 0.7) | 6 | 422.8 | 939 065 | 34.87 | 4989 | 1.075 |
| `_qos`, ρ = 0.9 | 5 | 479.3 | 826 963 | 30.96 | 4429 | 1.077 |
| `_qos`, ρ = 0.6 | 7 | 422.2 | 1 020 172 | 37.68 | 5391 | 1.072 |
| `_qos`, ρ = 0.5 | infeasible | | | | | |
| `_map8` (8 ADS map points) | 6 | 286.9 | 765 162 | 28.43 | 4067 | 1.041 |
| `_all` (rpw + D 4 h + QoS 0.7 + map8) | 8 | 173.3 | 912 526 | 33.50 | 4793 | 1.033 |

Deadline sweep (`make_case.py --sweep`), with and without the
representative-day weight fix; both give the same numbers:

| Deadline D | ADS units | VCR kW | Annual cost USD/yr | Energy USD/yr | tCO2/yr | PUE | Peak IT MW |
|------------|-----------|--------|--------------------|---------------|---------|-----|------------|
| 0 h (no deferral) | 7 | 300.1 | 803 604 | 637 020 | 4139 | 1.059 | 1.433 |
| 2 h | 5 | 457.0 | 789 746 | 630 603 | 4201 | 1.075 | 1.670 |
| 4 h | 5 | 457.0 | 785 131 | 625 988 | 4201 | 1.075 | 1.670 |
| 8 h | 5 | 457.0 | 784 660 | 625 517 | 4201 | 1.075 | 1.670 |
| 24 h / none (within the day) | 5 | 457.0 | 784 660 | 625 517 | 4201 | 1.075 | 1.670 |

- Annual cost = annualised capex + energy + CO2 cost.  It matches the
  gtopt objective to within 0.01 USD/yr.
- IT energy is 27.31 MWh/day (31.82 MWh/day always-on, 32.44 MWh/day
  with the QoS headroom at ρ = 0.7).
- The `cooling_redundancy` row is binding: the installed cooling
  equals 1.25 × the peak air heat.  The ADS covers the base air load
  and the cheap VCR covers the redundancy margin.
- Deferring batch work saves 18 944 USD/yr (2.4 %) against no
  deferral.  It also raises the peak IT load (1.43 → 1.67 MW) and the
  cooling capacity needed.  A 2 h deadline keeps 73 % of the saving,
  4 h keeps 97.5 %, 8 h all of it.
- The representative-day weight fix changes no decision and no cost
  (the queue closes inside the day); it changes the queue level from
  393 937 to 1 079.3 ktask/s·h, the physical batch volume of one day.
- QoS headroom is the largest effect: +154 405 USD/yr (+19.7 %) and
  +788 tCO2/yr at ρ = 0.7, from 5.13 MWh/day of idle server energy.  At
  ρ = 0.5 the 5500 servers cannot carry the interactive peak
  (132.09 ktask/s needs 2.64 k busy + 2.64 k idle servers at 3 GHz) plus
  the batch work.
- `_map8` reproduces `_best` exactly: every block runs the 52.21 °C /
  22 °C point.  The map is monotone (higher T_gen and lower T_cond
  are better), so with no temperature physics the LP always takes its
  corner.  Covering the map needs the temperature states (gap 1).

## OperatingMap stage-0 prototype (`_map_<form>8`, PAMPL only)

Prototype of the `OperatingMap` formulations of
an internal design note, with
existing elements only.  The condenser temperature becomes a priced
decision:

- **Cooling tower (assumption):** condenser inlet T_cond ≥ T_wb +
  approach.  The approach is 8 K with no fan effort and 2 K at full fan
  power (61 kW, the estimate above), linear in between.  Process
  `tower_fan` (activity = approach reduction, K; 0.0102 MW_e per K).
- **Wet bulb:** the annual-mean hourly wet-bulb profile of Macau 2023,
  19.87–21.60 °C (Open-Meteo historical API, ERA5, CC BY 4.0, "Weather
  data by Open-Meteo.com").  With no fan the floor is 27.87–29.60 °C.
- **Map:** 8 exact map points, T_gen {48.6, 51.31} °C × T_cond {22,
  24.21, 26.41, 28.62} °C, plus an idle point (ADS off, T_cond free up
  to 37 °C).  T_gen is a `choice` axis (no link row).
- **Rows (block-scope DVs, `ads_lam_k`, `t_cond`):** perspective
  avail_k ≤ N̄·λ_k (running ≤ avail as in `_map8`), Σλ = 1, T_cond =
  Σ T_k λ_k, tower floor with a per-block `rhs [...]`.
  - `hull`: λ continuous (LP), N̄ = 100 units (the `expmod` bound);
  - `hull8_tight`: the same with N̄ = 6 units;
  - `simplex`: one binary per T_cond segment (+ idle segment),
    λ_k ≤ Σ adjacent segment binaries (MIP);
  - `select`: λ binary, one point per block (MIP, exact on the grid).

| Variant | ADS units | VCR kW | Annual cost USD/yr | PUE | HiGHS time |
|---------|-----------|--------|--------------------|-----|------------|
| `_map8` (no tower, T_cond free at 22 °C) | 6 | 286.9 | 765 162 | 1.041 | 0.2 s |
| `_map_hull8` (N̄ = 100) | 6 | 302.5 | 766 959 | 1.043 | 0.8 s |
| `_map_hull8_tight` (N̄ = 6) | 3 | 464.4 | 772 361 | 1.074 | 0.5 s |
| `_map_select8` (exact on the grid) | 0 | 626.3 | 786 479 | 1.115 | 3.9 s |
| `_map_simplex8` | 8 | 194.6 | 785 639 | 1.056 | 300 s (loaded host) |

Findings:

- With the condenser temperature priced through the tower fan, the
  exact formulation builds **no ADS**: the 61 kW fan needed to bring
  T_cond from ~28–29.6 °C down to 22 °C costs more than the ADS saves.
  The cost equals `_vcr_only` (786 479 USD/yr).  The earlier `_map8` /
  `_best` result (6 ADS) relied on an unpriced 22 °C condenser.
- The **hull is weak** with a capacity-sized perspective bound.  It
  puts λ ≈ 0.03–0.06 on the best point (51.31 °C / 22 °C), so
  100·λ ≈ 3–6 units run there, and the remaining weight on hot or
  idle points satisfies the T_cond floor without fan (the fan never
  runs).  Its cost is 19 520 USD/yr (2.5 %) below the exact one, with
  the wrong decision.  A tight bound (N̄ = 6) halves the leak but still
  builds 3 ADS.
- **Σλ = 1 without an idle point** forces the state into the map
  domain even when the host is off.  A first run without it charged
  the fan with the ADS off (+1 920 USD/yr, 788 399 USD/yr).
- **Simplex is not exact for ratio values** with bounded coupling: it
  gives 785 639 USD/yr (8 ADS), with and without the idle point,
  against 786 479 USD/yr for `select` (788 399 USD/yr without the idle
  point), by running the units at the better vertex of the selected
  segment.  It takes 213-300 s in HiGHS against 3.9 s for `select`
  (24 blocks).

## OperatingMap stage 1 (`_map_modes8`, `_map_indexed*`, native element)

The native `OperatingMap` element replaces the
hand-written modes and PAMPL rows of stage 0.  The full map is in
`datacenter_planning_vsk7_ads_map.csv.zst`: the 1000 dataset points (TGEN,
TCOND [°C], COP [-], q_cap_kW) and the derived heat input per running
unit heat_in_kW = q_cap / COP [kW/unit].  The grid is 33 T_gen × 39
T_cond nodes; 287 nodes at high T_cond are absent (partial domain).

| Variant | Formulation | Map data | ADS [units] | Total [USD/yr] |
|---------|-------------|----------|-------------|----------------|
| `_map_modes8` | `modes`, axes T_gen, T_cond both `choice` | 8 points inline (the `_map8` points) | 6 | 765 162.26 (= `_map8`) |
| `_map_indexed` | `indexed`, both axes `schedule` | 1000 points, PAMPL `table … IN` of the CSV (`param:heat_in`, `param:q_cap`, `set:TGEN`, `set:TCOND`) | 6 | 773 987.70 |
| `_map_indexed_pampl` | no element; `ads_heat` / `ads_chill` draws tied to the ADS by `interp(heat_in, t_gen, [T_cond])` rows | same table | 6 | 773 987.70 |
| `_map_indexed_ref` | no element; the same rows with per-block coefficients computed by `make_case.py` (bilinear) | none | 6 | 773 987.70 |

- Indexed state: T_gen = 51 °C, T_cond = wet bulb + 3 K (22.9–24.6 °C,
  a tower near full fan; the fan is not priced here).  Every state lies
  in a complete grid cell, so the weights are bilinear.  With the no-fan
  8 K approach (27.9–29.6 °C) the q_cap is too low and no ADS is built
  (786 479 USD/yr, = `_vcr_only`).
- The redundancy row reads the per-block capacity as
  `operating_map('ads_map').ratio_2 * carrier_process('ads').capainst`
  (`_map_indexed`) or `0.001 * interp(q_cap, …)` (`_map_indexed_pampl`).
- `_map_indexed_ref` needs no OperatingMap support: it is the
  independent reference.  Its result (HiGHS 1.16.1, gtopt 1.4.0 master
  build) is the expected value of the other two in `expected.json`; the
  CTest cases `e2e_vsk7_map_*` check all four.

## Modelling gaps and AMPL/PAMPL coverage

| # | Gap | Verdict | How |
|---|-----|---------|-----|
| 1 | ADS COP / capacity vs T_gen, T_cond; flow × temperature balances | (c) not expressible; (b) only as fixed-point modes (`_map8`) | Linear rows only (products of variables rejected), no temperature attribute on `ThermalNode`, `ProcessFlow.ratio` is a scalar (no per-block COP), at most 8 modes, SOS2 exists in the LP layer (`LinearProblem::add_sos2`, line losses) but not in PAMPL |
| 2 | Deferrable demand, max delay D, causality | (b) | queue `CommodityStorage` + per-block `emin` (exact for one class with one deadline) |
| 3 | Interactive QoS headroom per class | (b) | split server process + idle mode + 2 PAMPL rows |
| 4 | Reserve margin on a thermal node | (a) | PAMPL `cooling_redundancy`, validated with `gtopt_check_pampl` |
| 5 | Representative-day weight | (a) | `Stage.period_hours` + `daily_cycle` storage |

The generic C++ extensions for gaps 1–4 are designed in
an internal design note.

## Run

```bash
python make_case.py                      # rewrite the JSONs + PAMPL from the xlsx
gtopt_check_pampl --no-ai *.pampl         # validate the constraint files
gtopt datacenter_planning_vsk7.json --solver highs --output-directory out
python make_case.py --report out --json datacenter_planning_vsk7.json
python make_case.py --sweep <dir>         # deadline x rp-weight sweep cases
```

`make_case.py` reads the xlsx from
`~/data/fuentes/ieee_dataport/vsk7-rt36_datacenter_planning/`
(`--xlsx` to change it) and needs `openpyxl`.

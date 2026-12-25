# lng_trailer_pgds33 — LNG tube-trailer resilience restoration of an integrated power–gas distribution system

33-bus distribution feeder + 20-node gas network + LNG tube trailers
after an extreme event, restored over 12 hourly blocks.  Everything is
extracted from the DataGTT.pdf tables of the IEEE DataPort dataset
(except the few declared synthetic values listed below); gtopt solves the
restoration as one monolithic LP.

## Source

B. Li (Tsinghua), "Data for Online Coordination of LNG Tube Trailer
Dispatch and Resilience Restoration of Integrated Power-Gas Distribution
Systems", *IEEE Trans. Smart Grid* 2022 (companion data),
doi:10.21227/zda8-j670, CC BY 4.0
(<https://creativecommons.org/licenses/by/4.0/>).  The dataset is a single
PDF of parameter tables (`DataGTT.zip` → `DataGTT.pdf`); the JSON in this
directory is a derived small numeric table.  Changes from the source are
listed under "Simplifications" below.

A second IEEE DataPort LNG dataset (doi:10.21227/s30t-8452, a real LNG
terminal xlsx) is **not** used: its catalog entry marks it private until
the author confirms the release.  It is noted here only as future
calibration data for the gtopt LNG terminal model.

## Why

The paper's system is a coupled power–gas *distribution* resilience case:
an extreme event damages 8 distribution lines, 5 gas pipelines, one
compressor and both gas sources; three gas-fired generators must sustain
their islands while repair crews bring the network back, and the only fuel
during the first hours is the LNG carried by four tube trailers.  It
exercises in one LP: LinDistFlow, per-stage element outages, the steady
gas network, LNG tanks feeding gas nodes, and the generator↔gas-node
coupling.

## What was extracted (DataGTT.pdf)

| Table | Content | Used as |
|---|---|---|
| 1 | 37 distribution lines, R/X [Ω] at 12.66 kV | `line_array` |
| 2 | bus loads P/Q [kW/kVAr], per-bus "Value (\$/kW)", V ∈ [0.9, 1.1] | `demand_array` (lmax, qload, fcost), bus vmin/vmax |
| 3 | 8 damaged lines + repair times 240–660 min | `in_service` profiles |
| 4 | 20 gas nodes, loads [kcf/h], 105–170 psig | `gas_node_array`, `gas_demand_array` |
| 5 | 17 pipelines, linear coefficient φ [kcf/h/psig], From→To | `gas_pipe_array` (capacity-only, one-way) |
| 6 | compressors 9→5, 17→18, ratio 1.1 | `gas_compressor_array` |
| 7 | gas sources at nodes 1 and 8, ≤ 6000 kcf/h | `gas_supply_array` |
| 8 | 3 gas-fired generators 3000 kW / 3000 kVAr at dist buses 13/21/31 ↔ gas nodes 9/3/11 | `generator_array` + `gas_turbine_array` |
| 9 | 3 storage stations: dist/gas/transportation node mapping | trailer→gas-node assignment |
| 10–12 | damaged pipes (repair 300–660 min), compressor (17,18) (360 min), sources (660/700 min) | `active` profiles |
| 13 | 20-edge transportation network, travel 10–20 min | trailer travel-time matrix only |
| §4 | 4 trailers: 15 t, 30 t/h charge/discharge, η = 0.9999, initially at road nodes 1, 1, 6, 6 | fixed LNG tanks |

## Simplifications (declared)

gtopt has no mobile-LNG / trailer-routing feature, so per the integration
plan the four trailers are modelled as **four fixed LNG tanks** at gas
nodes: trailer 1 (road node 1) → station 1 (gas node 3), trailer 2 (road
node 1) → station 2 (gas node 9), trailers 3–4 (road node 6) → station 3
(gas node 11) — the assignment of least total travel time (20 min each)
that serves every station, so every gas-fired plant starts with fuel
(derived from Table 9 by `pdftables2gtopt.model.trailer_assignment`).  Shortest paths (Dijkstra over
Table 13): from road node 1 to stations (4, 7, 12) = (20, 20, 40) min;
from road node 6 = (30, 40, 20) min.  Trailer capacity becomes the tank
size (15 t ≈ 33.33 m³ at the declared 450 kg/m³), the 30 t/h trailer rate
becomes `sendout_max` (66.67 m³/h), and each tank starts full at its gas
node, regasifying into it (`regas_factor` 0.6 km³/m³).  The routing, the
road network dynamics and the station storage capacities are not modelled
(Table 9's rate rows are garbled in the PDF text layer and unused).

* **Gas hydraulics**: the paper's linear pipe law `f = φ·Δp` becomes a
  one-way capacity-only arc (`weymouth_mode: none`) with
  `fmax = φ·(pmax−pmin)` (its largest possible flow, ≈ 265–337 km³/h) in
  the listed From→To direction; reverse service and pressure drops are
  dropped.  Nodal pressures keep the 105–170 psig band (8.25–12.73 bar
  abs).  Compressor capacities are not published: 300 km³/h, non-binding,
  `fuel_model: none`; the compression ratio is kept (`max_ratio` 1.1).
* **Repairs**: the paper schedules repair crews online; here every
  element returns exactly at its published repair time (a per-stage
  `in_service`/`active` profile; horizon 12 × 1 h blocks).  Source 2
  (700 min) is back for the last block.
* **Not in the PDF (declared synthetic)**: uniform 5 MW line rating
  (only R/X are given; non-binding — max flow ≈ 4 MW); the bus-1
  substation as a 5 MW, 50 \$/mWh generator (the damage tables leave the
  upstream grid intact, so the feeder stays connected at bus 1); the
  gas-generator heat rate 0.18 km³/MWh (same value as
  `cases/lng_econ_gas_city_power`) and VOM 0; gas source cost 0; a
  city-gas VOLL of 3000 \$/km³ (electric VOLLs come from Table 2's
  "Value (\$/kW)", which gives no time unit: read as \$/kWh of energy not
  served, i.e. × 1000 → \$/MWh; the "Factor 0.9" column is not
  modelled).
* **Losses**: LinDistFlow with 16 piecewise loss segments over a 2 MW
  `loss_envelope` — the feeder flows are kW-scale (trunk ≈ 4 MW) and the
  default [0, 5 MW] envelope overestimates the tail losses tenfold.
* The paper's rolling-horizon MIP is solved here as a single monolithic
  LP (no repair-order or trailer binaries).

## Expected results (HiGHS, this repo's pinned build)

Objective **327 753.68 USD** (4 tanks, one per trailer); solve ≈ 0.3 s (12 stages, ~23 k columns).
Goldens in `output/`.

* Electric: the {b24…b29} island (1.14 MW) is shed for the first 4 h
  (lines (23,24) and (6,26) out); everything else is served from t = 0.
  The grid carries 0.61 MW while the feeder is split, ramps up as lines
  return (1.78 MW at stage 5, 3.97 MW by stage 8) and hands the last
  block to the gas generators once the sources are back (gas price drops
  from 3000 to 0 \$/km³).
* Gas: both sources are dead until the last hour; the city-gas load is
  largely shed (101 km³ over the horizon — one-way arcs and dead
  pipes cut off most nodes) and the three generators run on the trailer
  tanks, which drain from 33.3 m³ to 2.7–15.0 m³ depending on the node.

## How to regenerate

The JSON is generated from the dataset PDF (not mirrored in this repo):

```bash
python3 -m pdftables2gtopt write cases/ \
    --pdf ~/data/fuentes/ieee_dataport/zda8-j670_lng_tube_trailer_pgds/DataGTT.zip
# (pass the zip or an extracted DataGTT.pdf; requires pdftotext)
```

Run and compare:

```bash
gtopt lng_trailer_pgds33.json --solver highs
```

## Files

- `lng_trailer_pgds33.json` — the case (monolithic, 12 stages × 1 h).
- `output/` — e2e goldens (HiGHS; CSVs ≥ 4 KiB stored as `.csv.zst`).

Size / runtime: single scene, monolithic LP, ~0.4 s wall on the pinned
HiGHS 1.16.1 (solve time ~0.02 s); optimal objective 327 753.68
(e2e-registered, `integration_test`: `add_e2e_case(lng_trailer_pgds33
lng_trailer_pgds33.json)`).
- Builder: [`scripts/pdftables2gtopt`](../../scripts/pdftables2gtopt)
  (`tables.py` parses the PDF strictly, `model.py` holds the conversions
  and every declared constant).

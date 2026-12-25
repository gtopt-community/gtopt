# `lng_trailer_pgds33_spot` — LNG tube trailers in a power–gas distribution restoration

An integrated power–gas distribution system after a disaster: the
33-bus feeder, a 20-node gas distribution network, three gas-fired
distributed generators (DGs), three LNG satellite stations and four LNG
tube trailers.  Eight lines, five pipes, one compressor and both gas
sources are damaged and come back at their repair times; until then the
LNG stations and the trailers are the only gas.  gtopt decides the DG
dispatch, the regasification, the trailer unloading and the load
shedding (electric and gas) over 14 h in 30-min stages.

## Source

Based on: Boda Li, "Data for 'Online Coordination of LNG Tube Trailer
Dispatch and Resilience Restoration of Integrated Power-Gas Distribution
Systems'", IEEE DataPort, https://doi.org/10.21227/zda8-j670, for the
paper B. Li, Y. Chen, W. Wei, Z. Wang, S. Mei, "Online Coordination of
LNG Tube Trailer Dispatch and Resilience Restoration of Integrated
Power-Gas Distribution Systems", *IEEE Trans. Smart Grid*
13(3):1938–1951, 2022, doi:10.1109/TSG.2022.3141548.  Licensed under CC BY 4.0
(https://creativecommons.org/licenses/by/4.0/).  The 33-bus feeder is
the Baran & Wu (1989) system, doi:10.1109/61.25627.  The original
authors do not endorse this adaptation.

Source file: `DataGTT.zip` (SHA-256
`5ddb87022c7a382e07db464fc8de2a2f2ec40dbd068e8827fe8f25b7ed0b270a`)
holding `DataGTT.pdf` (SHA-256
`b8676e6deb0da14fde4a178c7e356b53552accf00b8b483439c177da2ca57bb2`),
tables only, no results.

**Changes made**: `extract_dataset.py` reads the 13 tables with
`pdftotext -layout` into `data/*.csv` (row counts checked); `make_case.py`
writes the gtopt JSON with the unit conversions and assumptions below.

## Model and gtopt mapping

| Dataset | gtopt |
|---|---|
| 33 buses, 37 lines (R, X in Ω, 12.66 kV) | `Bus`, `Line` (R, X kept as data); transport model (`use_kirchhoff: false`, `line_losses_mode: none`), 10 MW per line (non-binding) |
| loads P (kW), value (USD/kW) | `Demand` `lmax` in MW, `fcost` = 1000 × value USD/MWh (2 000–10 000 USD/MWh) |
| damaged lines + repair time | `Line.active` per stage: on from the first stage that starts at or after the repair time |
| 20 gas nodes, load (kcf/h), 105–170 psig | `GasNode` (pmin/pmax in bar abs), `GasDemand` load in km³/h (1 kcf = 0.0283168 km³) |
| 17 pipes, φ (kcf/psig) | two `GasPipe` arcs per pipe (a → b and b → a), `weymouth_mode: none`, `fmax = φ · 65 psig` (non-binding) |
| 2 compressors, ratio 1.1 | `GasCompressor`, `max_ratio 1.1`, `fuel_model none`, `fmax` 169.9 km³/h |
| 2 gas sources, 6 000 kcf/h | `GasSupply`, `fmax` 169.9 km³/h, cost 0, `active` after repair |
| 3 gas-fired DGs, 3 000 kW | `Generator` + `GasTurbine`, heat rate 0.28 km³/MWh |
| 3 LNG stations, 22 500 kg, discharge 150 t/h | `LngTerminal` with `gas_node`: `emax = eini = 50 m³` LNG, `sendout_max` 333 m³/h, `regas_factor` 0.6 km³/m³ |
| 4 trailers × 15 t, 30 t/h; station port 15 t/h | `spot_cargo_volume` 33.33 m³ per trailer; `spot_cargo_max` 0.5 cargo per 30-min stage (15 t/h) from stage 3; `room_bound: false` (unloading is a rate, not a landing cargo) |
| fleet of 4 trailers | `DecisionVariable fleet` (`block_state`, initial 4) and `UserConstraint fleet_balance`: `fleet − prev(fleet) + Σ spot = 0`, `fleet ≥ 0` |

**Mobile storage routing is a declared simplification.**  The paper
routes each trailer over the 12-node transportation network (Table 13,
10–20 min per edge) between the stations.  Here the trailers are a
shared pool of cargoes: any station can unload any part of the fleet
from the second hour on (every origin–station shortest path is at most
50 min).  Lost: travel times per trailer, the initial positions (nodes
1, 1, 6, 6), return trips and the integrality of a trailer (a cargo may
split across stations).  The relaxed fleet is an upper bound on what the
routed fleet delivers.  The routed model (LNG satellite trucking) is
not implemented yet.

Assumptions (not in the dataset):
- LNG density 450 kg/m³; 1 m³ LNG = 0.6 km³ gas (gtopt default);
- DG heat rate 0.28 km³/MWh (about 10 MMBtu/MWh);
- gas load shedding 10 000 USD/km³ for every node;
- the upstream grid (bus 1) is lost for the whole horizon;
- stations start full; efficiencies 0.999 / 0.9999 ignored;
- repair times rounded up to the next 30-min stage start (700 min →
  720 min).

## Data findings

- Table 8 places DG 1 (bus 13) at gas node 9 and DG 2 (bus 21) at gas
  node 3, while Table 9 places the LNG station at bus 13 on gas node 3
  and the one at bus 21 on gas node 9.  The case follows each table for
  its own element; one of them is probably swapped.
- The pipe coefficients φ (kcf/psig) and the 105–170 psig band allow
  ~9 000 kcf/h per pipe against 575 kcf/h of total gas load: pressure
  never limits, so capacity-only arcs lose nothing at this load level.
- The dataset has no results; the paper's numbers (TSG 2022) are not
  compared here.

## Check

`add_expected_values_case` (label `gas`), expected values from
`reference_lp.py`, an independent scipy/HiGHS LP written from the
balances above (it reads only the data of the case JSON):

| Quantity | gtopt 1.4.0 + HiGHS | reference |
|---|---|---|
| objective | 405 079.26 USD | 405 079.26 USD |
| electric shedding | 8.75 MWh (1.75 MW until the 300-min repair) | 8.75 MWh |
| gas shedding | 36.37 km³ | 36.37 km³ |
| gas node 2 shed (Σ rate over stages) | 22.3816 km³/h | 22.3816 km³/h |
| gas node 16 shed | 17.9982 km³/h | 17.9982 km³/h |
| bus 2 shed | 1.0 MW | 1.0 MW |

The trailer use is degenerate (3.66–3.95 of 4 cargoes): once the
sources are back the last cargo has no value.

Two documented gtopt behaviours matter for this mapping (not bugs):
`weymouth_mode: none` pipes carry flow a → b only, hence the reverse
arcs (with one arc per pipe gas node 2 stays cut off after its pipe is
repaired and the objective is 447 044.76 USD); and an `arrival` LNG
cargo needs tank room at the stage start (`room_bound`).  A trailer
unloads at a rate, so the case sets `room_bound: false`; at these rates
it does not bind (`room_bound: true` gives the same 405 079.26 USD).

## Regenerate

```bash
python extract_dataset.py <download>/DataGTT.pdf data/   # once
python make_case.py
python reference_lp.py expected.json
```

> **Two versions of this dataset.** `cases/lng_trailer_pgds33` is the
> `pdftables2gtopt` build (the trailers as 4 fixed LNG tanks, e2e golden).
> This directory, `lng_trailer_pgds33_spot`, is the independent build from
> the DataPort CSVs (`make_case.py`): trailer cargoes as spot slots plus a
> fleet budget, with its own scipy/HiGHS reference (`reference_lp.py`) and
> expected values.  Both are kept (owner, 2026-12-18).

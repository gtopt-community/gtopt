# `hydro_pumped_wpv_24h` — cascade hydro + pumped storage + wind/PV, 24 h

A four-plant hydro cascade (A → B → C → D) with one reversible
pumped-storage unit (A4), wind and PV, over one day of 24 one-hour
blocks.  The objective is the second objective of the source study: the
**peak–valley difference of the residual load** (load − hydro − wind −
PV + pumping), with the day's water fixed by the inflow.  The case also
checks that gtopt can express the units' **forbidden (vibration)
operating zones**.

## Source

Based on: Gang Zhang, "Data of <Short term optimization scheduling of
cascade hydropower with hybrid pumped storage and wind-PV coordinated
operation>", IEEE DataPort, 2025, https://doi.org/10.21227/ywev-jn88
(the DOI currently resolves to a different dataset; the live page is
https://ieee-dataport.org/documents/data-11).  Licensed under CC BY 4.0
(https://creativecommons.org/licenses/by/4.0/).  The original author
does not endorse this adaptation.

Source file used: `Dataset.xlsx`, SHA-256
`247ee1e9e103c0ab5ce2fcc8694becb95d8f5a7cba1024c2116ce6aff84d3c95`
(the `Dataset Description.docx`, SHA-256
`91b25af45db02a6a4d7deec8376197c67533675c1ace0660d174ec2bbaf923f7`, only
repeats the title and lists the sheets).  No paper is linked from the
page and none was found; the dataset is the only reference.

**Changes made** (`extract_dataset.py` → `data/*.csv`, then
`make_case.py`):

- Excel had turned the ranges "60-130", "58-130", "100-250", "75-200" and
  "200-350" MW into the numbers −60130 … −200350; they are split back
  (the one digit split with `0 < lo < hi ≤ pmax`).
- In the Pareto sheet the first two columns of sets B1, B2, D1 and D2
  are swapped; `pareto.csv` orders them as (joint output, reciprocal).
- Units rows "1#、2#、3#" are expanded to one row per unit.
- Everything listed under "Assumptions" below is ours, not the dataset's.

## What the dataset has, and what it lacks

| Has | Lacks (named in the description, absent from the file) |
|---|---|
| Normal / dead water level, installed MW, maximum flow per plant | Storage–level and tailwater–flow curves |
| Unit MW limits, A4 pumping limit 400 MW, vibration ranges, start/stop 1 h | Inflows, initial / final levels, pump efficiency |
| 24 h load, wind and PV ("full" and "lack" days) | Which Pareto set belongs to which day / configuration |
| Pareto sets A1 … D2 (joint output vs residual peak–valley) | The model and the paper |

Two internal inconsistencies, reported as data findings:

1. In every Pareto set the column "Reciprocal of peak valley difference
   of residual load" equals exactly **1 / joint output** (|J·R − 1| <
   1e-12 for all 112 points), not 1 / (peak–valley difference)
   (|P·R − 1| ≈ 0.91–0.96).
2. Plant A has normal level 2 600 m and dead level 1 530 m, a 1 070 m
   drawdown, while its rated output / flow (1 280 MW / 1 192 m³/s) means
   a head near 120 m; one of the levels is probably a typo.

## Model and gtopt mapping

| Model | gtopt |
|---|---|
| plant p, production factor ρ_p = MW_p / Qmax_p (A 1.0738, B 1.3263, C 0.8855, D 0.5899 MW/(m³/s)) | `Turbine` per unit, `production_factor = ρ_p`, on a unit `Waterway` with `fmax = pmax_u / ρ_p` |
| reservoirs A, B, C, D | `Reservoir rA … rD`, `use_state_variable: false` (cyclic: end volume = start volume), `spillway_capacity: 0` (all water turbined) |
| inflow into A | `Flow inflow_A`, 300 m³/s every hour |
| A4 pumping 400 MW, B → A | `Pump p_A4` on `Waterway wwp_A4` (jB → jA), `pump_factor = ρ_A`, `efficiency = 0.85`, load `Demand pump_A4` (`fcost 0`) |
| pump load = k · pumped flow | the Pump row gives `load ≥ k·flow`; `UserConstraint pump_eq_A4` adds `load − k·flow ≤ 0` (without it the pump load is a phantom sink that raises the valley for free) |
| wind, PV, must-take | `Generator wind / pv`, `pmin = pmax = profile` |
| residual load r_t | `Generator grid` (0 USD/MWh, 20 000 MW) |
| min (peak − valley) | `DecisionVariable peak` (cost +1) and `valley` (cost −1), `scope: "stage"`; `UserConstraint`s `grid ≤ peak`, `grid ≥ valley` every block |
| forbidden zone (lo, hi) of unit u | binary `DecisionVariable fz_<u>_<k>` (block scope, `integer: true`) and `g − (pmax−lo)·y ≤ lo`, `g − hi·y ≥ 0`; two zones: `y₂ ≤ y₁` |
| A4 cannot pump and generate in the same hour | binary `mode_A4`: `g_A4 + 380·m ≤ 380`, `load_pump − 400·m ≤ 0` (fz variant only) |

Assumptions (not in the dataset): no lateral inflows; reservoir A
2 000 hm³ (non-binding); B, C, D usable volume = 8 h of plant maximum
flow; pump efficiency 0.85; no head variation; no minimum output, ramp
or start/stop time.

## Variants and checks

`add_expected_values_case` (label `hydro`), expected values in
`expected.json`, written by `reference_lp.py` (scipy `milp`/HiGHS, built
from the equations above, not from gtopt):

| Variant | Day | Pump | Zones | Joint output | Peak–valley (objective) |
|---|---|---|---|---|---|
| `hp_full` | full | yes | no | 38 229 MWh | **100.57 MW** |
| `hp_full_nopump` | full | no | no | 37 420 MWh | **543.16 MW** |
| `hp_lack` | lack | yes | no | 33 316 MWh | **191.82 MW** |
| `hp_full_fz` | full | yes | yes (MIP) | 38 229 MWh | **100.57 MW** |
| `fz_d4_3h_lp` | — | — | no | — | 2 800 USD (hand) |
| `fz_d4_3h` | — | — | yes (MIP) | — | 3 280 USD (hand) |
| `hp_full_fz_native` | full | yes | yes (MIP, native zones) | — | = `hp_full_fz` |
| `fz_d4_3h_native` | — | — | yes (MIP) | — | 3 280 USD (hand) |
| `fz_d4_3h_native_off` | — | — | no | — | 2 800 USD (hand) |

gtopt 1.4.0 + HiGHS reproduces every reference objective to < 1e-8
relative.  `fz_d4_3h` is a hand-solvable check of the zone rows on D4
alone (zones (56, 64) and (112, 136) MW, loads 60 / 120 / 100 MW, D4
10 USD/MWh, grid 50 USD/MWh): D4 is pushed to 56 and 112 MW and the grid
supplies 4 and 8 MW.  `fz_d4_3h_native` states the same zones as the
native `Commitment.prohibited_zones` of a chronological commitment of D4
(band binaries instead of user rows) and must give the same optimum;
`fz_d4_3h_native_off` sets `model_options.use_prohibited_zones = false`
and must give the LP optimum.  `hp_full_fz_native` puts every vibration
zone of `hp_full_fz` on a `Commitment` of its unit (chronological stage)
instead of the binary DecisionVariables + UserConstraints: the feasible
set is the same, so the expected objective is `hp_full_fz`'s.  All three
are written by `make_case.py` (`NATIVE_VARIANTS`, `build_fz_demo`).

**Forbidden zones in the cascade.**  The LP dispatch of `hp_full` puts 8
unit-hours inside a vibration range (e.g. B2 at 147.9 MW in hour 16, C3
at 295.8 MW in hour 3); `hp_full_fz` has none and the **same optimum**:
with 3–5 identical units per plant the plant output can always be split
around the zones.  The zones bind only for single units (the D4 check)
or with start/stop and minimum-output rules, which the dataset does not
give.

## Comparison with the published Pareto sets

The published points span joint output 18 173–48 924 MWh and residual
peak–valley 1 429–3 414 MW, and in every set peak–valley *grows* with
joint output.  In this model more water always flattens the residual
load (peak–valley falls with joint output), and at a joint output of
37 420–38 229 MWh gtopt finds 101 MW with pumping and 543 MW without,
against 1 524–2 214 MW in the 14 published points with joint output
36 000–39 000 MWh (sets A1, A2, B1, B2).
An aggregate relaxation (one 5 800 MW hydro pool with only the daily
energy budget) gives 411–671 MW without pumping in the same range, so
the published values are consistent with being a much more constrained
model, not with a gtopt error.

The difference is the model, not gtopt: the published trade-off (more
energy costs flatness) is the signature of head-dependent output
(keeping reservoirs high produces more MWh per m³ but less flexibility)
and of inflow / level constraints, none of which is in the dataset.  The
published front cannot be reproduced from this data; only the bound
direction is checked.

## Regenerate

```bash
python extract_dataset.py <download>/Dataset.xlsx data/   # once
python make_case.py                                         # *.json
python reference_lp.py expected.json                        # expected values
```

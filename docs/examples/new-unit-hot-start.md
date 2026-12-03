# How to: add a new unit to a solved base and report its market

Question this answers: *"Start from a base case, add a new unit at a bus,
and give me its marginal revenue and the rest of its market statistics,
using the gtopt hot start."*

Short answer on the hot start: the base cuts are **not** valid for a
system with more capacity (§5), so the statistics come from a **cold**
SDDP run of the case with the unit.  The hot start from the base cuts is
available as a comparison (`--hot`).

One command does the whole chain:

```text
base case ──gtopt (SDDP)──► base results + cuts/sddp_cuts.parquet
    │
    └─ derive_case (+ unit) ─► case with the unit ──gtopt cold──► cold results ─┐
                                        └──gtopt --hot-start (--hot only)──► hot  │
                                                     (base cuts)                 │
                       gtopt_unit_study stats ◄──────────────────────────────────┘
                       unit_study.xlsx + unit_study.md + charts
```

## 1. Run it

```bash
gtopt_unit_study run BASE.json -w STUDY_DIR --solver cplex \
  --kind solar --bus <bus name or uid> --capacity 200 \
  --capex 700000 --fixed-om 12000 --life 25 --wacc 0.07
```

| Option | Meaning |
|---|---|
| `--kind` | `solar`, `wind`, `thermal`, `gas`, `bess` |
| `--bus` | bus name (case-insensitive) or uid |
| `--capacity` / `--energy` | MW / MWh (`--energy` for a BESS) |
| `--gcost`, `--efficiency` | variable cost \$/MWh; BESS one-way efficiency |
| `--profile-from` / `--cf` | solar / wind profile: donor generator, or a constant capacity factor placeholder (default donor: largest unit of the same type at the bus, else in the system) |
| `--capex`, `--energy-capex`, `--fixed-om`, `--life`, `--wacc` | economics of the unit (\$/MW, \$/MWh, \$/MW-yr); not in the LP (the unit is a decided, fixed capacity) |
| `--base-results DIR` | reuse a solved base (skip the base run) |
| `--candidates CSV` | one study per row (see §3) |
| `--hot` | also run SDDP hot-started from the base cuts, as a comparison (warns; §5) |
| `--hot-mode` | `cut_recovery_mode` of the hot run (`keep`, default) |
| `--no-cold` / `--stats-from hot\|cold` | skip the cold run; which run feeds the statistics (default cold) |
| `--set k=v`, `--gtopt-arg A` | passed to every gtopt run |
| `--dry-run` | print the gtopt commands only |

Layout: `STUDY_DIR/base/out`, then per unit `STUDY_DIR/<unit>/{case,cold,hot,report}`
(gtopt logs next to each run as `<run>.log`).  `gtopt_unit_study derive`
writes the derived case only; `gtopt_unit_study stats CASE.json RUN_OUT
--unit NAME [--base-results BASE_OUT] -o DIR` reports an existing run.

Large real-system bases (full PLP cases): solve them on a machine with room for one
large gtopt at a time; the three solves run one after the other.

## 2. The derived case

`gtopt_shared.derive_case` (also usable from Python / the MCP server):

```python
from gtopt_shared.derive_case import UnitSpec, derive_case, add_unit

info = derive_case("base/case.json",
                   UnitSpec(kind="bess", bus="Polpaico220", capacity=100,
                            energy=400, capex=250_000, energy_capex=200_000),
                   "study/bess/case")
info.json_path, info.uid, info.bus_name, info.profile_source
planning2, info = add_unit(planning, case_dir, spec)   # in memory, no files
```

The derived directory symlinks every entry of the base case directory
(inputs, apertures, boundary cuts resolve as in the base), holds the
rewritten planning JSON and a `unit_spec.json` sidecar.  The base
directory is never written.  Solar / wind availability is the donor's
`pmax / capacity` averaged over scenarios, written inline as a
`[stage][block]` `pmax` schedule.

## 3. Candidate lists

A CSV with one candidate per row, e.g. from a BESS siting screen:

```csv
bus_name,power_mw,energy_mwh,capex_per_mw
Polpaico220,100,400,250000
Cardones220,50,,250000
```

Columns (aliases): `bus` (`bus_uid`, `bus_name`), `capacity`
(`power_mw`), `energy` (`energy_mwh`), `type` (default `bess`, or
`--kind`), `name`, `gcost`, `capex` (`capex_per_mw`), `energy_capex`
(`capex_per_mwh`), `fixed_om`, `efficiency`, `life`, `wacc`.  A BESS row
without energy takes `--duration-h` hours.  `run --candidates C.csv`
solves the base once and studies every row against it.

## 4. Statistics

Per scenario (hydrology), and across scenarios as the
probability-weighted mean and P10 / P50 / P90, for the whole horizon
(`total`), by calendar year, by month, by year-month and by block
position within the stage:

| Column | Definition |
|---|---|
| `generation_gwh`, `capacity_factor` | Σ gen·Δ; over capacity·hours |
| `bus_avg_lmp` | time-weighted average of `Bus/balance_dual` at the unit's bus |
| `revenue` / `revenue_disc` | Σ λ·(gen − charge)·Δ, undiscounted / × stage discount factor |
| `capture_price`, `capture_ratio` | Σ λ·gen·Δ / Σ gen·Δ; over `bus_avg_lmp` |
| `margin` | revenue − Σ gcost·gen·Δ |
| `curtailment_gwh`, `curtailment_share` | available − generated (solar / wind) |
| `charge_gwh`, `charge_price`, `spread`, `cycles`, `roundtrip` | BESS: charged energy, its average price, discharge − charge price, discharge / energy, discharge / charge |

`economics`: annualised cost (capex·CRF + fixed O&M), annual margin
(annualised per calendar year), cost recovery = margin / annualised cost,
NPV / IRR / payback at the WACC over the economic life (horizon years use
their own margin, later years the mean), LCOE — per hydrology and mean
(`gtopt_private_eval.finance`).

System impact (base vs with-unit): LB / UB of every run and the deltas,
average LMP at the bus and at its neighbours (one line away), expected
generation by technology (displaced dispatch).  `convergence` and
`convergence_history`: iterations, first iteration within tolerance,
LB / UB / gap, wall time of base, cold and hot runs.
`policy_comparison`: the unit's statistics under the hot and the cold
policy.  `duals`: other unit duals present in the output (reduced cost,
capacity dual).

## 5. Hot start: read this before trusting the hot run

The hot run loads the base cuts (`--hot-start`, i.e. `--recover` with
`recovery_mode = cuts`, `sddp_options.cuts_input_file =
<base>/cuts/sddp_cuts.parquet`).  Those cuts bound the *base* future
cost from below.  A new unit lowers the future cost, so the base cuts
can **overestimate** it in the new system:

* LB > UB (negative gap) that never closes;
* water valued too high, so **prices and the unit's revenue are biased
  upwards**, even though the total cost (UB) is almost right.

On the public demo (`cases/unit_study_demo`, 80 MW solar at b3):

| Run | Iterations | LB | UB | Gap | Bus avg LMP | Capture price |
|---|---|---|---|---|---|---|
| base | 7 | 218.0 M | 218.0 M | 0 | 111.5 | — |
| with unit, cold | 7 | 188.0 M | 188.0 M | 0 | 72.2 | 70.6 |
| with unit, hot | 6 | 216.4 M | 188.2 M | −15 % | 87.9 | 78.1 |

`keep` / `append` / `replace` do not change this (they only decide what
happens to the output cut file).  Use the **cold** run for the
statistics of a new unit, or a valid hot start: cuts from an *envelope*
base that already contains every candidate (a relaxation of each
candidate case).  Details and a proposed gtopt option:
[`docs/methods/sddp.md` §5.9](../methods/sddp.md).  Hot starts from the
base are valid for changes that only make the system more expensive
(more demand, a retirement).

LB > UB is expected here (the cuts come from a different system); gtopt
stops the run by UB stationarity and notes `LB above UB by X%`.  The
opt-in `--set sddp_options.stationary_gap_floor=-0.05` refuses such a
stop.  What matters is the bias of the prices, hence the cold default.

## 6. Tests

`scripts/gtopt_unit_study/tests`: unit tests on synthetic outputs,
the CLI with a fake gtopt, the public demo with the real binary
(`-m integration`, needs `GTOPT_BIN`) and a 5-year PLP case of the
external case data (skipped without `GTOPT_CASES_DIR`).

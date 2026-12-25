# gtopt_node_price — node prices from a solved gtopt case

`gtopt_node_price` post-processes a solved gtopt case into the
quantities that regulated node prices are built from. It also computes
the deterministic price formulas of a PNCP-type node price (Chile:
LGSE arts. 162, 165, 167 and 168; DS 62; DS 88).

## `cmg` — expected nodal marginal cost

```bash
gtopt_node_price cmg CASE/planning.json [--results DIR] \
  [--level block|stage] [--first-month YYYY-MM] -o expected_cmg.parquet
```

`-o, --output FILE` (`.parquet` or `.csv`) is required for `cmg` and
optional for `pbe` (default: print); `gtopt_node_price --version`
prints the version.

gtopt writes `Bus/balance_dual` per scenario, stage and block, already
divided by the probability, the discount factor, the block duration and
`1/scale_objective`. Each value is therefore that scenario's marginal
cost in USD/MWh. In a mean-CVaR run (`risk_measure.csv` present) the
duals also carry the risk weight of their scenario; the command divides
it out first, and stops if a scenario has no weight (its price is not
determined). The command writes one long table (Parquet, or CSV when
the output name ends in `.csv`):

| Column | Unit | Meaning |
|--------|------|---------|
| `bus_uid`, `bus` | | bus |
| `stage`, `year`, `month` | | stage; `year`/`month` from `--first-month` (consecutive monthly stages), else `month` from the stage's `month` field |
| `block`, `block_hours` | h | block uid (`0` at `--level stage`) and its duration (the stage hours at `--level stage`) |
| `cmg_mean` | USD/MWh | `Σ_s p_s λ_s`, with `p_s` the normalised `probability_factor` over all scenarios (every scene of an SDDP simulation, or the monolithic run) |
| `cmg_std` | USD/MWh | `sqrt(Σ_s p_s (λ_s − mean)²)` |
| `energy_mwh` | MWh | expected served demand at the bus (`Demand/load_sol` × hours) |
| `fail_mwh` | MWh | expected unserved demand at the bus (`Demand/fail_sol` × hours) |

At `--level stage` the duals of each scenario are first averaged over
the stage's blocks with the hours as weights. This is the monthly
expected marginal cost that OSE2000 reports as `BarCMgMed` /
`BarCMgSig`, with `BarDemEne` as the energy. The expectation is taken
after that average.

The default results directory is `options.output_directory` (else
`output`) next to the planning file. The reader handles every gtopt
output layout (`gtopt_shared.output_reader`).

## `pbe` — basic energy price

```bash
gtopt_node_price pbe expected_cmg.parquet --start YYYY-MM [--months 48] \
  [--annual-rate 0.10] [--map price_buses.csv] [--group COLUMN] \
  [--factor 1.0] [-o pbe.csv]
```

The input is a `cmg` table with `--first-month`, at block or stage
level. For each price bus the command computes

`PBE = Σ_i Σ_b CMg·E·(1+r)^-(i-1) / Σ_i Σ_b E·(1+r)^-(i-1)`

over the `--months` months from `--start` (`i = 1`), with
`r = (1+annual)^(1/12) − 1`. The result is in the unit of the marginal
costs (USD/MWh). `--map` is a CSV with the columns
`price_bus,cmg_bus,energy_bus`, for when a price bus takes its energy
from a downstream demand bus. Without it, every bus uses its own values.
`--group` adds a key column to the sums. It is meant for prices per
intra-day interval (DS 88 type): add an interval column to the table,
one row per interval. `--factor` multiplies the result, for a uniform
regulatory factor. The outputs `valued_energy` and `energy` are the
discounted sums.

## `peak` — peak power price

```bash
gtopt_node_price peak --ctg CTG [--cse CSE] [--clt CLT] [--years 25 41 48] \
  [--annual-rate 0.10] [--cf CF] [--cfijo CFIJO] --mrt MRT [--fp FP]
```

`[(CTG·FRC_TG + CSE·FRC_SE + CLT·FRC_LT)·CF + Cfijo]·(1+MRT)·(1+FP)`,
in currency/kW/month. The `FRC` are monthly capital recovery factors
over the given lives. The theoretical reserve margin `MRT` is an input.

## `band` — mean basic price and market band

```bash
gtopt_node_price band --energy-price PBE --power-price PBPOT \
  --load-factor LF --market-price PMM \
  [--theoretical-price PMT --energy-part E]
```

The mean basic price is `PMB = PBE + Pbpot / (730 h · LF)`. The band
depends on `d = |PMB/PMM − 1|`: 5 % below 0.30, `2/5·d − 2 %` up to
0.80, and 30 % above (LGSE art. 168; `BandRule` in the Python API sets
other limits). With the theoretical average price and its energy part,
the command also prints the single coefficient on the energy prices
that brings `PMT` to the nearer band limit (`1` inside the band).

The tests check the formulas against the CNE ITD PNCP July 2026:
FRC_TG 0.008785, Pbpot Nogales 220 9.533 US$/kW/month, PMB at
Polpaico 220 23.666 $/kWh, and a band of 0.278.

## Validation

The tests of `cmg` include an oracle case solved with HiGHS, both monolithic and
SDDP. It has 2 buses, 2 stages × 2 blocks, and 2 hydrologies with
probabilities 0.25 / 0.75. The run-of-river output differs by hydrology,
and the marginal unit gives the dual by hand (0, 30 or 50 USD/MWh). The
command's mean, standard deviation and energy match the hand values.

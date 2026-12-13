# BESS siting screen (`gtopt-marginal-units bess-screen`)

Pre-screens the buses of a system for stand-alone batteries (BESS): which
buses have the widest intra-day price shape, how much a price-taker
battery would earn there by daily arbitrage, how robust that is across
days and hydrologies, and what the network around the bus looks like.
The result is a ranked table with a transparent composite score, a
sensitivity check of the weights, an Excel workbook with charts, a
Markdown summary and a candidate list for detailed studies (e.g. adding
the unit to the case and computing its revenues with an SDDP hot start).

It is a screen, not a valuation: the battery is a price taker (it does
not move the prices), has perfect foresight within each day and starts
each day empty.  Use it to pick candidates; value them with the full
model.

## Price sources

Several sources can be combined in one run.  The first `--gtopt-output`
is the *reference*: its buses are ranked, and the other sources are
matched onto them (by a normalised substation name plus voltage, with a
fuzzy fallback; the match is reported per bus).

| Option | Source | Day profiles |
|---|---|---|
| `--gtopt-output [LABEL=]DIR` | a solved gtopt run (`Bus/balance_dual`, `planning.json`) | hourly chronological blocks are cut into 24 h days per stage; PLP-style cases with a `block_hour_map` are put back on the clock (each calendar date gets the prices of the blocks its hours map to; identical dates are merged with a count) |
| `--hourly-prices [LABEL=]FILE` | any hourly long table, parquet or csv: `bus, date, hour (0–23), price[, kv, name]` | one day per date |
| `--cen-cmg [LABEL=]DIR` | CEN (Chile) real marginal costs fetched with `bess-screen fetch-cen` | one day per date |

Every day has a weight = calendar days it represents × scenario
probability, so all averages are expected values per calendar day and
annual figures are × 365.  Prices elided by the gtopt writer (zeros) are
read as zero.

Resolution matters: a PLP-style case with 3–5 hour bands per day only
sees the coarse day/night shape and understates the 2 h value; hourly
sources (a weekly unit-commitment run, real prices) see the full shape.

### CEN real marginal costs (Chile)

```bash
gtopt-marginal-units bess-screen fetch-cen --months 2510,2511,2512 -o cmg_real/
```

downloads, from the public CEN balance platform
[Plabacom](https://plabacom.coordinador.cl/) (menu *Descargas*, energy
balance, *03 Bases de Datos*), only the member
`01 Cmg/cmg<YYMM>_15min_formateado.csv` of each month (by HTTP range
requests) and stores the hourly mean per bar as
`cmg_real_hourly_<YYMM>.parquet`.  The data belong to the CEN: they are
fetched at run time and must not be redistributed; cite the source when
publishing aggregates.

## Metrics (per bus)

| Column | Meaning |
|---|---|
| `mean_price`, `std_price` | weighted mean / standard deviation of hourly prices [$/MWh] |
| `spread_maxmin` | mean daily max − min |
| `spread_k2`, `spread_k4` | mean daily (top-k mean − bottom-k mean), k = 2, 4 |
| `arb_<D>h_usd_mw_yr` | perfect-foresight daily arbitrage value of a 1 MW / D MWh battery, × 365 [$/MW-yr] |
| `arb_<D>h_p10/p50/p90_usd_mw_day` | distribution of the daily value across days (and hydrologies) |
| `arb_<D>h_dry/wet_usd_mw_yr` | value in the most / least expensive third of the scenarios (by system mean price) |
| `arb_<D>h_system_usd_mw_yr` | value at the system reference price (median over buses, hour by hour) |
| `congestion_share_<D>h` | 1 − system value / bus value: the part of the value that comes from the bus's own (congestion) price shape |
| `seasonality_<D>h` | worst month / best month of the daily value |
| `duration_gain` | value of the longest / shortest duration (a high gain favours 4 h) |
| `solar_mean`, `night_mean`, `night_day_ratio`, `solar_depression` | mean price in the solar hours (default 10–16) and the night hours (20–05); depression = 1 − solar mean / mean |
| `zero_price_share`, `negative_price_share` | share of hours at or below `--zero-price` (1 $/MWh) / below zero |
| `n_lines`, `neighbours`, `max_line_binding_share` | adjacent lines and the largest share of hours one of them is at ≥ 98 % of its rating (gtopt sources with `Line/flow_sol`) |
| `bess_mw_at_bus`, `bess_mw_nearby` | battery power already at the bus / at the bus and its neighbours (case batteries plus `--extra-batteries`, a JSON `battery_array` of committed projects) |

### Arbitrage LP

For every bus and day, with prices $p_t$, power $P$, energy
$E = P \cdot D$, round-trip efficiency $\eta$ split evenly
($\eta_c = \eta_d = \sqrt{\eta}$) and at most $n$ cycles a day:

$$
\max \sum_t p_t (d_t - c_t) \quad\text{s.t.}\quad
s_t = s_{t-1} + \eta_c c_t - d_t / \eta_d,\ s_{-1} = 0,\
0 \le c_t, d_t \le P,\ 0 \le s_t \le E,\ \eta_c \textstyle\sum_t c_t \le n E .
$$

The LPs of many profiles are stacked block-diagonally and solved with
HiGHS (`scipy.optimize.linprog`); identical profiles are solved once
(`-j N` solves batches in parallel).

## Composite score

Each metric is turned into its percentile rank among the buses (reversed
for a negative weight: lower is better), multiplied by |weight| and
normalised by Σ|weight|.  Missing metrics count as neutral (0.5).  The
default weights:

| Metric | Weight |
|---|---:|
| `arb_4h_usd_mw_yr` | 0.30 |
| `arb_2h_usd_mw_yr` | 0.10 |
| `arb_4h_p10_usd_mw_day` | 0.10 |
| `spread_k4` | 0.10 |
| `solar_depression` | 0.10 |
| `zero_price_share` | 0.05 |
| `bess_mw_nearby` | −0.10 |
| `congestion_share_4h` | −0.05 |
| `kv` | 0.05 |

Override with `--weights '{"arb_4h_usd_mw_yr": 1}'` (or a JSON file).
With several sources, each source's score is computed on its own buses
and the combined score is their weighted mean (`--source-weight
LABEL=W`, default 1).  The sensitivity table re-ranks with four other
weight sets (`arbitrage_only`, `equal`, `risk_averse`, `no_penalties`)
and reports how often each bus stays in the top N.

## Options

Besides the price sources above:

| Option | Default | Meaning |
|---|---|---|
| `--planning [LABEL=]FILE` | the run's `planning.json` | Case JSON of a `--gtopt-output` (no LABEL: the first one) |
| `--block-hour-map [LABEL=]FILE` | the case's `simulation.block_hour_map` | Hour → block table of a `--gtopt-output` |
| `--source-weight LABEL=W` | `1` | Weight of a source in the combined score (repeatable) |
| `--power-mw P` | `1.0` | Battery power of the arbitrage LP [MW] |
| `--durations LIST` | `2,4` | Battery durations [h], comma separated |
| `--rte F` | `0.88` | Round-trip efficiency |
| `--cycles N` | `1.0` | Full cycles per day |
| `--solar-hours A-B` | `10-16` | Solar hours of `solar_mean` / `solar_depression` |
| `--night-hours A-B` | `20-5` | Night hours of `night_mean` |
| `--zero-price P` | `1.0` | Price [$/MWh] at or below which an hour counts in `zero_price_share` |
| `--min-kv KV` | `0` | Drop buses below this voltage |
| `--exclude-bus REGEX` | `_int_bus$` | Buses not screened (`''` = none) |
| `--weights JSON` | see above | Score weights, a JSON object or a file |
| `--extra-batteries FILE` | — | JSON `battery_array` of committed projects, counted as nearby BESS |
| `--top N` | `10` | Candidates written to `candidates.csv` |
| `--diversify CORR` | off | Skip candidate buses whose intra-day price shape correlates above CORR with one already picked (e.g. 0.98) |
| `--annex N` | `30` | Rows of the annex tables (top N ranking, sensitivity) |
| `-j, --jobs N` | `1` | Parallel arbitrage-LP batches |
| `--no-excel` | off | Do not write `bess_screen.xlsx` |
| `-o, --output DIR` | required | Output directory |
| `-v, --verbose` | — | More logging (repeatable) |

## Outputs (`-o DIR`)

| File | Content |
|---|---|
| `ranking.csv` | all reference buses, ranked, with every metric and the matched columns of the other sources |
| `candidates.csv` | top N in the hand-off format: `bus, bus_uid, bus_name, power_mw, energy_mwh, duration_h, type, name, capex, energy_capex, fixed_om, efficiency, life, wacc, rank, score, rationale` (power from the bus voltage, duration 4 h unless the 4 h / 2 h gain is below 1.5; cost fields left empty for the consumer's defaults) |
| `metrics_<src>.csv`, `monthly_<src>.csv`, `profiles_<src>.csv` | per-source metrics, monthly value, average 24 h profile per bus and of the system |
| `sensitivity.csv`, `top_per_metric.csv`, `agreement.csv`, `bus_map_<src>.csv` | weight sensitivity, top N per metric, agreement between sources (Spearman rank correlation, top-N overlap), bus matching |
| `bess_screen.xlsx` | every table plus charts: daily profile of the top buses vs the system, P10/P50/P90 of the daily 4 h value |
| `bess_screen.md` | method, weights and the main tables |

## Example (public case)

```bash
gtopt cases/ieee_9b/ieee_9b.json -d out_ieee9b
gtopt-marginal-units bess-screen --gtopt-output ieee_9b=out_ieee9b --top 5 -o screen_ieee9b
```

`ieee_9b` is a one-day, 24-block case with a solar profile; its evening
hours reach the demand-failure cost, so the spreads are those of a
scarcity day rather than of a market.  Most buses share one price
profile; `b3` ranks first by a small margin because its price drops to
zero at noon (local solar surplus), an hour a battery can buy.

Several sources in one run, e.g. a scenario-weighted long-term run (hour
bands put back on the clock), an hourly weekly unit-commitment run with a
low weight, and historical prices:

```bash
gtopt-marginal-units bess-screen \
  --gtopt-output lt=<long-term output> --block-hour-map lt=<case>/BlockHourMap/block_hour_map.parquet \
  --gtopt-output week=<weekly UC output> --source-weight week=0.25 \
  --cen-cmg hist=cmg_real/ \
  --extra-batteries committed_bess.json --min-kv 110 --diversify 0.95 -j 8 -o screen
```

`--diversify 0.95` makes the candidate list skip buses whose intra-day
price shape (hourly price minus the daily mean) correlates above 0.95
with a bus already picked, so the list covers distinct price zones
instead of ten neighbours of the best bus.

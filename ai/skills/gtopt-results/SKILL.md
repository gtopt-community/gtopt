---
name: gtopt-results
description: Read and explain gtopt results - objective, costs, LMPs, dispatch, curtailment, emissions and investments - export them to Excel, compare two runs, and compute per-unit marginal revenue, cost recovery, private-investor metrics and UC uplift. Use after a solve, or when the user asks about prices, revenues, costs, charts or Excel.
---

# gtopt results

A solve writes its results to the output directory (`-d <dir>`,
default `output/`): `solution.csv` (status, objective) and one folder
per element class (`Bus/`, `Generator/`, `Demand/`, `Line/`, ...) with
Parquet or CSV files (`--output-format csv` for CSV).

## First look

```bash
cat output/solution.csv                         # status_name, obj_value
gtopt_results_summary output --pretty           # KPI summary (JSON)
gtopt_check_output .                            # checks + LMP, congestion
```

Summarise for the user: objective and cost breakdown, prices (LMPs:
`Bus/balance_dual`), dispatch by unit, unserved load
(`Demand/fail_sol`), curtailment, emissions and investments. One clear
chart per question.

## Excel / CSV

```bash
gtopt_timeseries_export output -o results.xlsx  # Overview + one sheet per table
```

Or read the Parquet files with pandas (installed in the tools venv:
`~/opt/gtopt/share/gtopt/venv/bin/python`).

## Compare two runs

```bash
gtopt_compare_runs base/output new/output --label-a base --label-b new
```

## Unit economics

Marginal revenue of a unit = sum over blocks of LMP x generation x
duration x discount factor, plus capacity, reserve and emission duals
where they apply. The tools compute it from a solved case:

```bash
# revenue at marginal prices vs opex + annualised capex, per project
gtopt_cost_recovery output --planning case.json --per-year
# private investor view (NPV, IRR) under a market model
gtopt_private_eval output --planning case.json --market energy_only
# unit commitment: make-whole / lost-opportunity uplift
gtopt_pricing_uplift output --planning case.json
```

Each has `--json-out` / `--csv-out` and `--help`. State the
assumptions (discount rate, horizon, which duals count, risk weights)
next to the numbers.

## Good practice

- Check `status_name` is `optimal` before reading anything else.
- Prices from a MIP depend on the pricing mode (`--pricing-mode`); say
  which one was used.
- Do not publish results obtained with a commercial solver licence that
  forbids it; open-source solver results can be shared.

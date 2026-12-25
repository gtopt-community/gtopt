# gtopt_private_eval — private-investor evaluation of a plan

`gtopt_private_eval` evaluates the projects selected by a solved gtopt
expansion plan as a private investor would: project cash flows over the
economic life under a market remuneration model, at a private discount
rate.  It reports per project the revenue stack, EBITDA, pre-tax EBIT,
NPV, IRR, payback and LCOE, against the planning annuity gtopt used.

Market models (`--market`, repeatable):

| Model | Remuneration |
|-------|--------------|
| `energy_only` (default) | Energy at the marginal prices |
| `capacity_market` | Energy + capacity payments |
| `reliability_option` | Energy + reliability-option premium, with the strike-price refund |
| `cfd` | Contract for difference |
| `cl` | Chilean scheme (energy at marginal cost, capacity payment for sufficiency, ancillary services) |

The method, the parameters of each model and the results on the
investment cases are in
[Private-investor evaluation](../methods/private-investor-evaluation.md)
(Chilean model:
[private-investor-evaluation-cl](../methods/private-investor-evaluation-cl.md)).

## Installation

```bash
pip install ./scripts
gtopt_private_eval --help
```

No solver is needed for the evaluation: it reads the output
directories.

## Evaluation options

```text
gtopt_private_eval [options] RESULTS_DIR [RESULTS_DIR ...]
```

| Option | Meaning |
|--------|---------|
| `results_dirs ...` | gtopt output directories |
| `--market NAME` | Market model (repeatable; default `energy_only`) |
| `--config FILE` | JSON / YAML parameter file |
| `--set KEY=VALUE` | Override a parameter, e.g. `finance.wacc=0.09` |
| `--planning JSON` | Planning JSON override |
| `--case-dir DIR` | Input directory base |
| `--mef-file CSV` | Marginal emission factors `scenario,stage,block,bus,mef` (CO2 value stream) |
| `--include-unbuilt` | Also evaluate candidates the plan did not build |
| `--existing PATTERN` | Also evaluate existing generators / batteries whose name matches (fnmatch, repeatable) as whole projects |
| `--storage-valuation [TYPE=]MODE` | `cash` (default) or `shadow` valuation of storage; `TYPE` is `lng_terminal`, `reservoir` or `battery` (repeatable) |
| `--json-out FILE` | Write the full report(s) as JSON |
| `--csv-out FILE` | Write per project-year rows as CSV |
| `-q`, `--quiet` | No console report |

## Sub-commands

`capex-trajectory` builds a capex trajectory (local base capex x an
international index; NREL ATB 2024 scenarios by default) and can
rewrite the candidates' costs in a planning JSON:

| Option | Meaning |
|--------|---------|
| `--tech KEY` | Technology key |
| `--scenario NAME` | `conservative` / `moderate` / `advanced` (repeatable) |
| `--base {atb_2024,cl_cne_2026}` | Base capex table |
| `--base-value X` | Override the base $/kW |
| `--years Y ...` | Years to print |
| `--index-json FILE` | User index table |
| `--atb-csv PATH` | Compute the ATB index from an `ATBe.csv` (path or URL) |
| `--planning JSON` | Planning JSON to rewrite |
| `--map NAME=TECH` | Candidate name -> technology (with `--planning`) |
| `--stage-years Y ...` | Year of each stage |
| `-o`, `--output FILE` | Output planning JSON |
| `--json` | Print JSON |

`fuel-trajectory` scales a declared fuel cost by a fuel price index
(IEA WEO, STEPS by default):

| Option | Meaning |
|--------|---------|
| `--fuel {gas,coal,oil}` | Fuel key |
| `--scenario NAME` | Index scenario (repeatable) |
| `--base-year Y` | Year of the declared cost |
| `--years Y ...` | Years to print |
| `--index-json FILE` | User index table |
| `--planning JSON` | Planning JSON to rewrite |
| `--map NAME=FUEL` | Fuel element or generator name -> fuel key |
| `--declared NAME=FUEL,NONFUEL` | Declared fuel and non-fuel cost [$/MWh] of a generator |
| `--stage-years Y ...` | Year of each stage |
| `-o`, `--output FILE` | Output planning JSON |
| `--json` | Print JSON |

`price-taker` writes a gtopt case whose bus price **is** an exogenous
hourly price (one column per scenario), for merchant projects that do
not move the price.  Solve it with gtopt and evaluate it with
`--existing`.  Per bus, a load `L` and a `market` unit of capacity
`2 L` priced at the scenario price keep the bus dual equal to the given
price; each project injects its hourly profile (must-take).

| Option | Meaning |
|--------|---------|
| `--price CSV` | Wide hourly prices: index columns, then one column per scenario; a path or `archive.zip::member` (read in memory, never extracted) |
| `--profile NAME=CSV` | Output per MW installed of project `NAME`, same layout (repeatable) |
| `--capacity NAME=MW` | Project capacity (default 1 MW) |
| `--finance NAME.FIELD=VALUE` | A generator field of the project (`overnight_capcost`, `economic_life`, `wacc`, `fixed_om_cost`, ...) |
| `--sep`, `--index-cols` | CSV separator (default `;`) and leading non-scenario columns (default 4) |
| `--scenarios N` | Keep the first N scenarios |
| `--reduce {month_hour,none}` | One block per (month, hour of day), duration = hours averaged (default), or every hour |
| `--pricing {capture,spot}` | `capture` (default): one bus per project at the generation-weighted price of each cell, so energy and revenue stay exact; `spot`: one bus at the mean price |
| `--price-scale X` | Multiply the prices (e.g. an FX rate to the capex currency) |
| `-o FILE` | Planning JSON to write; `--name`, `--json` (print the revenue check as JSON) |

The command prints, per project, the yearly energy, the capture price
and the revenue error of the reduced case against the hourly data.
Example with the Brazil NE 2025 scenarios of IEEE DataPort hpne-gs66
(200 SDDP (PSR) simulated price scenarios in BRL/MWh, coupled with 1 MW
wind and solar output):

```bash
Z="Dataport files.zip"
gtopt_private_eval price-taker --price "$Z::3. spot_price_2025_psr.csv" \
  --profile "wind=$Z::2. wind_gen_2025_psr.csv" \
  --profile "solar=$Z::1. solar_gen_2025_psr.csv" \
  --finance wind.overnight_capcost=6e6 --finance wind.economic_life=25 \
  --finance wind.wacc=0.10 --finance wind.fixed_om_cost=120000 \
  --finance solar.overnight_capcost=4e6 --finance solar.economic_life=25 \
  --finance solar.wacc=0.10 --finance solar.fixed_om_cost=80000 \
  --name ne_spot_2025 -o ne_spot_2025.json
gtopt ne_spot_2025.json --solver highs --output-directory out
gtopt_private_eval out --planning ne_spot_2025.json \
  --existing wind --existing solar --json-out eval.json
```

Details and results:
[Private-investor evaluation, exogenous price scenarios](../methods/private-investor-evaluation.md#25-exogenous-price-scenarios-price-taker-cases).

## Example

```bash
gtopt case.json --solver highs --output-directory out --write-out all
gtopt_private_eval out --market energy_only --market capacity_market \
  --set finance.wacc=0.08 --csv-out private.csv
```

## See also

- [gtopt_cost_recovery](gtopt_cost_recovery.md) — the planning view
  (cost recovery at the marginal prices).

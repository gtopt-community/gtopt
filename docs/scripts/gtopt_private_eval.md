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

## Example

```bash
gtopt case.json --solver highs --output-directory out --write-out all
gtopt_private_eval out --market energy_only --market capacity_market \
  --set finance.wacc=0.08 --csv-out private.csv
```

## See also

- [gtopt_cost_recovery](gtopt_cost_recovery.md) — the planning view
  (cost recovery at the marginal prices).

# gtopt_cost_recovery — per-project cost recovery of expansion runs

`gtopt_cost_recovery` reads one or more solved gtopt expansion runs and
reports, per expandable project, whether the marginal prices of the
optimal plan pay its costs:

- revenue at the bus prices (`Bus/balance_dual`);
- operating cost at `srmc_sol` or `gcost`;
- annualised capex;
- profit, profit / capex, make-whole uplift and the financing wedge;
- the project's marginal value per unit against its cost per unit;
- the market balance (load payments = generator revenue + battery and
  converter net revenue + congestion rent).

Each generator's margin is split into a variable-cost margin, a
capacity rent and a failure rent.  The theory, the formulas and the
reference cases are in
[Investment economics, section 8](../methods/investment-economics.md#8-the-gtopt_cost_recovery-tool).

## Installation

```bash
pip install ./scripts
gtopt_cost_recovery --help
```

No solver is needed: the tool reads the output directory only.

## Inputs

Each positional argument is a gtopt output directory written with
`--write-out all` (solutions and duals).  The planning JSON is read from
`<results_dir>/planning.json`, which gtopt writes there, unless
`--planning` names another one.  Several directories are reported side
by side.

In an SDDP / cascade run every scene builds its own capacity.  Installed
MW, capex and fixed O&M are then the probability-weighted means over the
scenes, like the revenues.  With existing capacity the margin of the new
part is prorated with these mean MW, an approximation when the scenes
build differently.

## Options

| Option | Meaning |
|--------|---------|
| `results_dirs ...` | gtopt output directories |
| `--planning JSON` | Planning JSON (default `<results_dir>/planning.json`) |
| `--case-dir DIR` | Directory a relative `input_directory` is resolved against |
| `--per-year` | Rescale money to one year (x 8760 / horizon hours) |
| `--include-existing` | Also list the inframarginal rent of non-expandable generators |
| `--price-blocks` | Print the per-block price decomposition λ = set cost + capacity rent (+ failure) |
| `--risk-weights {auto,probability}` | Scenario weights of a risk-averse run (`risk_measure.csv` present): `auto` values money under the risk-adjusted probabilities (zero profit holds), `probability` under the true probabilities (expected profit minus the risk premium) |
| `--json-out FILE` | Write the full report(s) as JSON |
| `--csv-out FILE` | Write the per-project table as CSV |
| `-q`, `--quiet` | No console tables |

## Example

```bash
gtopt case.json --solver highs --output-directory out --write-out all
gtopt_cost_recovery out                    # table per project
gtopt_cost_recovery out_fixed out_relaxed  # side-by-side comparison
gtopt_cost_recovery out --per-year --json-out rec.json --csv-out rec.csv
```

The reference outputs of `cases/invest_screening_1b` are committed, so
`gtopt_cost_recovery cases/invest_screening_1b/golden/lp` runs without a
solver.

## See also

- [gtopt_private_eval](gtopt_private_eval.md) — the same projects from
  a private investor's point of view.
- [gtopt_pricing_uplift](../unit-commitment.md#111-pricing-modes) —
  uplift of unit-commitment pricing modes.

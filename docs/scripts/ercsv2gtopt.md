# ercsv2gtopt — semicolon-CSV energy and reserve dispatch datasets

Options that name one element or a set of elements follow the
[converter options convention](converter-options-convention.md).

`ercsv2gtopt` converts the semicolon-CSV tables of IEEE DataPort
"Data for Multistage Day-Ahead Scheduling of Energy and Reserves"
(DOI 10.21227/79ag-as92) into a gtopt day-ahead joint energy and
reserve dispatch: DC power flow, one system reserve zone with up and
down requirements, unit reserve offers priced at the dataset's
up/down reserve costs.  Cases:
[`cases/er_3b_reserve`](../../cases/er_3b_reserve/README.md) and
[`cases/er_ieee300_reserve`](../../cases/er_ieee300_reserve/README.md).

```bash
pip install ./scripts
ercsv2gtopt "Dataset - 3bus system" -o out/ --reference
```

## Input

One directory per system with `*bus_data.csv`, `*gen_data.csv`,
`*branch_data.csv`, `*demand_data.csv` and optionally
`*simulation_data.csv` (a file prefix such as `ieee300_` is allowed;
macOS `._*` files are skipped; UTF-8 BOM accepted).  Bus_type 3 is the
reference bus.  Loads come from `Active_load`, else from the
simulation table's `d0` (single-load systems).  Units with Max_gen 0
are skipped.  The reserve offer of a unit is min(Max_gen, Ramp_Limit).
`Redispatch_Cost` belongs to the dataset's second stage and is not
used (logged).

## Options

| Option | Default | Meaning |
|--------|---------|---------|
| `-o, --output-dir DIR`, `--name NAME` | `.`, `er_<n>b` | Output directory and case name |
| `--hours T` | simulation `T`, else 24 | Hourly blocks |
| `--reserve-up`, `--reserve-down` | `10%` | Requirement in MW or N % of the hourly demand (the dataset has none) |
| `--reserve-shortage-cost` | `--demand-fail-cost` | Price of unmet reserve [\$/MW·h] |
| `--demand-fail-cost`, `--scale-objective` | 1000 \$/MWh, 1000 | Standard converter flags |
| `--reference` | off | Solves an independent SciPy-HiGHS DC-OPF + reserve LP (`gtopt_shared.dc_reference`) and writes `<name>_reference.csv` (quantity, element, block, value; block 0 = same value every hour) |
| `--author NAME`, `--case-sign-key PATH` | `git config user.name`, unsigned | case credential `gtopt_case.cred.json`: its author, and the minisign secret key that signs it (`gtopt-case keygen`; never commit the key) |
| `--no-case-credential` | off | do not write `gtopt_case.cred.json` |
| `-l, --log-level LEVEL` | `INFO` | logging verbosity |

The stochastic part of the dataset (demand samples S, stages K) is not
converted: the case is the deterministic day at the nominal demand.

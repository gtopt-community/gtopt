# pwxlsx2gtopt — PowerWorld record-dump workbooks

Options that name one element or a set of elements follow the
[converter options convention](converter-options-convention.md).

`pwxlsx2gtopt` converts a PowerWorld record-dump workbook (sheets
"Bus Records", "Line Records", "Gen Records", "Load Records",
"Area Records" and, optionally, the solved "Power Flows" Pout report)
into a gtopt planning.  It was written for the Iberian 217-bus dataset
of IEEE DataPort (DOI 10.21227/jmrt-dh93, network from Zhou & Bialek
2005); cases: [`cases/iberian_217b_pf`](../../cases/iberian_217b_pf/README.md)
and [`cases/iberian_217b`](../../cases/iberian_217b/README.md).

```bash
pip install ./scripts
pwxlsx2gtopt "power system data.xlsx" -o out/   # clean DC-OPF of the records
```

## Operating points

| `--operating-point` | Case |
|---------------------|------|
| `opf` (default) | Economic dispatch of the records: units with their Max MW, cost and set voltage; loads from the records (or GAMS `Pl`/`Ql` with `--gams`); units with negative Gen MW become fixed export demands |
| `powerworld` | The solved Pout base case as fixed injections (generation − load − flows to buses outside the record set) plus a ±50 MW slack unit at the slack bus, whose `reference_theta` is its PowerWorld angle; record lines missing from Pout are dropped (warning). Used to check gtopt's power flow against PowerWorld |

## Options

| Option | Default | Meaning |
|--------|---------|---------|
| `-o DIR`, `--output-dir DIR`, `--name NAME` | `.`, input stem | Output directory and case name |
| `--slack-bus BUS` | largest unit / injection | Reference bus |
| `--gams FILE` | — | GAMS model whose DATA blocks give loads `Pl`/`Ql`, bus shunts (row sums of the Y matrix, above 0.01 p.u.), machine data `H`/`D`/`xd_p`, the fault matrix and the outaged lines; equations are never read |
| `--use-genfactor` | off | Available capacity = Max MW × `genfactor` |
| `--wind-fraction F` | dispatchable | Wind units fixed at F × Max MW |
| `--line-rating MVA` | Lim A | Every line rated MVA (0 = unlimited) |
| `--power-factor PF` | records' Mvar | Reactive loads at power factor PF |
| `--vmin`, `--vmax` | — | Bus voltage band [p.u.] |
| `--flat-vset V` | Set Volt (1.0 at `powerworld`) | Unit voltage set point [p.u.] |
| `--ac-check {report,derate}` | off | Adds `model_options.ac_check` |
| `--scale-objective`, `--demand-fail-cost` | 1000, 1000 \$/MWh | Standard converter flags |
| `--legacy-profile tscopf` | — | The GAMS TSCOPF model's data: genfactor, wind at 0.25, 2,500 MVA lines, power factor 0.95, V in [0.90, 1.05] p.u.; explicit flags win |
| `--reference` | off | Writes `powerworld_buses.csv` (angle [deg]) and `powerworld_flows.csv` (MW) and logs an independent DC power flow vs Pout |
| `--compare DIR` | — | Max angle [deg] and flow [MW] deviation of a gtopt output (`Bus/theta_sol*`, `Line/flow_sol*`) from Pout |
| `--dynamics` | off | Also writes gtopt-dynamics `<name>.net.json`, `<name>.dyn.json` and `<name>.tscopf_reference.json` (needs `--gams`) |
| `--dynamics-dir DIR`, `--dispatch-from DIR`, `--fault-time S` | `-o`, records, 0.1 s | Where the dynamics files go, the gtopt run whose block-1 dispatch they start from, the fault time |
| `--author NAME`, `--case-sign-key PATH` | `git config user.name`, unsigned | case credential `gtopt_case.cred.json`: its author, and the minisign secret key that signs it (`gtopt-case keygen`; never commit the key) |
| `--no-case-credential` | off | do not write `gtopt_case.cred.json` |
| `-l, --log-level LEVEL` | `INFO` | logging verbosity |

## gtopt-dynamics inputs

GENCLS machines (H, D, x'd of the GAMS data, on the 100 MVA base) for
every non-wind unit with machine data; wind units unmodelled (constant
power); fixed exports keep their negative output and leave the COI;
loads from GAMS `Pl`/`Ql` as constant impedance (ZIP pz = qz = 1).
Events: a bolted fault (x = 1e-6 p.u.) at the bus whose Y-matrix
diagonal changes in the fault matrix, cleared after the GAMS clearing
time by tripping every circuit of the outaged pairs (Y vs Y_pf).
The reference JSON holds the paper's criterion (angle to COI, speed
deviation, horizon, time step).

## Python API

`read_workbook`, `read_gams`, `build_case`, `write_case`,
`write_reference`, `dc_power_flow`, `compare_gtopt`, `build_dynamics`,
`read_dispatch` (package `pwxlsx2gtopt`).

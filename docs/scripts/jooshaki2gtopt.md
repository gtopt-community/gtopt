# jooshaki2gtopt

Converts the distribution reliability workbooks of Jooshaki et al.
(IEEE DataPort) into a gtopt planning that values the reliability
indices EENS [MWh/yr], SAIDI [h/(cust·yr)] and SAIFI [int./(cust·yr)]
with `model_options.reliability_mode = "radial_flow"`
([input data §3.43](../input-data.md#343-reliability-zone),
[formulation §5.6 bis](../formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network),
"Reliability indices").

```bash
jooshaki2gtopt "24-Node.xlsx" -o dep_rel_24n.json
gtopt dep_rel_24n.json --solver highs
```

## Layouts

The layout is detected from the sheet names (`--layout` forces it).

| Layout | DataPort | Paper | Sheets |
|--------|----------|-------|--------|
| `tj2p` | tj2p-6t88, qhq1-gp87 | IEEE TSG 11(5), 2020 | `Load Nodes` / `Nodes`, `Branches` ([Branch No.,] From, to, Length, Repair, Switching, Failure rate [1/yr]), optional `DG` (ignored) |
| `79a7` | 79a7-3x76 | IEEE TSG 12(6), 2021 | `Branches` (title row; Branch, Node 1, Node 2, Length, Failure rate, Repair time), `Nodes`, `Candidate Tie Lines` |
| `bphe` | bphe-9e34 | IEEE Access 8, 2020 / 11, 2023 | `Nodes`, `Lines` ("Substation" node, "Tie Line" rows), `Other` ("5 h", "26.7 k$"), `Reward Penalty scheme` |

Substations: the "Substation nodes" note of the `tj2p` node sheet, else
the branch ends that are not in the node table (`--substations`
overrides).  Numbered nodes become buses `n<k>` (uid k); numbered
branches become lines `l<k>` (the `Branch No.` column, else the row).

## Mapping

- node: `Bus` + `Demand` (`lmax` = average load [MW], `customers`);
- substation: `Bus` with `reference_theta` (a radiality root) and a free
  `Generator`;
- section: `Line` with `length` [km], `failure_rate` [1/(km·yr)] (the
  workbook's rate per year / length), `repair_time`, `switching_time`
  [h]; switchable (`--switchable all`, the reconfiguration of the
  papers) or fixed in service (`--switchable none`);
- tie line: left out (`--ties open`, default; phase 1 has no
  back-feeding through ties) or a switchable line without failure rate;
- one stage, one 8760 h block, so the yearly costs of the zone enter the
  objective unscaled; `scale_objective` 1000.
- objective (`--objective`): `weights` = min w·(EENS + SAIDI + SAIFI)
  (`eens_cost` and linear incentive rates = the workbook's weighting
  factors, else 1; `--eens-weight`, `--saidi-weight`, `--saifi-weight`),
  `scheme` = the workbook's five-zone reward–penalty scheme (rates k$ →
  $, EENS valued at the "revenue" row); `auto` picks `scheme` when
  present.

The workbooks have no impedances: lines get `--ohm-per-km` (default
0.3,0.35) at `--kv` (default 20) and a rating of twice the total load
(`--rating-mw`); the buses have no voltage band, so the electrical rows
never bind.

## Options

| Option | Default | Effect |
|--------|---------|--------|
| `-o FILE`, `--output FILE` | stdout | planning JSON |
| `--name NAME` | file name | system name |
| `--layout` | `auto` | `tj2p`, `79a7`, `bphe` |
| `--open-branches NAMES` | — | sections left out (comma list, repeatable) |
| `--substations NAMES` | workbook | root buses |
| `--switchable all\|none` | `all` | sections switchable or fixed |
| `--ties open\|switchable` | `open` | tie lines |
| `--objective auto\|weights\|scheme` | `auto` | see Mapping |
| `--repair-time-per-km H` | workbook | override every repair time [h/km] |
| `--switching-time H` | 0 | switching time of sections without one |
| `--no-switches` | off | no sectionalizing switch: switching time = repair time on every section (Case III of TSG 2021) |
| `--upstream-form` | `feeder_label` | `reliability_upstream_form` |
| `--fmea` | — | print the closed-form indices of the configuration with `--open-branches` open (JSON), no planning |

## Validation: TSG 2020 Table V (24-node network)

The switched-off sections of Table V (1, 3, 5, 8, 11–13, 18–21, 25,
29), evaluated in closed form:

```bash
jooshaki2gtopt "24-Node (1).xlsx" --fmea \
  --open-branches l1,l3,l5,l8,l11,l12,l13,l18,l19,l20,l21,l25,l29
```

| Data | Repair time | EENS [MWh/yr] | SAIDI [h/(cust·yr)] | SAIFI [int./(cust·yr)] |
|------|-------------|---------------|---------------------|------------------------|
| Table V | — | 5.784 | 0.153 | 0.260 |
| qhq1-gp87 `24-Node (1).xlsx` | 0.45 h/km | 5.784 | 0.153 | 0.260 |
| tj2p-6t88 `24-Node.xlsx` | 0.3 h/km | 4.029 | 0.106 | 0.260 |

The 0.45 h/km repair times of qhq1-gp87 reproduce Table V to the
published digits; the 0.3 h/km of tj2p-6t88 do not (SAIFI does not
depend on repair times).  The tier-A case
[`dep_rel_24n`](../../cases/dep_rel_24n/) uses the qhq1-gp87 data.

## Validation: TSG 2021 Table IV, Case III (79a7-3x76)

Case III of the paper has neither sectionalizing switches nor tie
lines: a fault interrupts its whole feeder until the repair.

```bash
jooshaki2gtopt "37 Node Network.xlsx" --fmea --no-switches
```

| Network | SAIDI paper | SAIDI closed form | EENS paper [MWh/yr] | EENS closed form |
|---------|-------------|-------------------|---------------------|------------------|
| 37-node | 3.571 | 3.5713 | 158.828 | 158.828 |
| 85-node | 1.751 | 1.7516 | 48.530 | 48.538 |
| 137-node | 3.196 | 3.1957 | 93.435 | 93.430 |
| 145-node | 0.934 | 0.9337 | 6.737 | 6.737 |
| 230-node | 0.296 | 0.2958 | 36.786 | 36.786 |

(SAIDI in h/(cust·yr).)  The EENS is the base-year value: the 3 %/yr
load growth of the paper only enters its discounted objective.  The
85-node EENS differs by 0.008 MWh/yr (0.02 %), the 137-node one by
0.005 MWh/yr: rounding of the workbook's loads or repair times, the
SAIDI agrees.  The tier-A case
[`dep_rel_37n_case3`](../../cases/dep_rel_37n_case3/) checks gtopt's LP
on the 37-node network.

The 230-node workbook names its node sheet `Load Nodes`, leaves the
branch names empty (read as `l<row>`) and has six substations `s0`–`s5`;
the 85- to 230-node tie sheets name their first column `Tie Line`.

## Not yet converted

Switch placement (sectionalising switches, remote-controlled switches,
breakers, malfunctions: 79a7 and bphe) is not modelled yet; the
converter writes those networks as reconfiguration / fixed-topology
reliability cases only.  DG sheets are ignored (no islanding in the
model).

## References

- M. Jooshaki et al., "Linear Formulations for Topology-Variable-Based
  Distribution System Reliability Assessment Considering Switching
  Interruptions", IEEE TSG 11(5), 2020,
  [doi:10.1109/TSG.2020.2991661](https://doi.org/10.1109/TSG.2020.2991661).
- M. Jooshaki et al., "Reliability-Oriented Electricity Distribution
  System Switch and Tie Line Optimization", IEEE Access 8, 2020,
  [doi:10.1109/ACCESS.2020.3009827](https://doi.org/10.1109/ACCESS.2020.3009827).

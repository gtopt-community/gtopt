# dep_rel_37n_case3 — reliability indices without switches, 37-node network

The 37-node MV network of Jooshaki et al., IEEE TSG 12(6), 2021 (36
load nodes, substation n37, 36 sections; DataPort 79a7-3x76) in the
paper's **Case III**: no sectionalizing switch and no tie line, so a
fault on a section interrupts every customer of its feeder until the
section is repaired.  Fixed radial topology,
`model_options.reliability_mode = "radial_flow"`, EENS valued at the
paper's revenue loss ν = 120 $/MWh.

```bash
jooshaki2gtopt "37 Node Network.xlsx" --name dep_rel_37n_case3 \
  --switchable none --no-switches --objective weights \
  --eens-weight 120 --saidi-weight 0 --saifi-weight 0 \
  -o cases/dep_rel_37n_case3/dep_rel_37n_case3.json
gtopt cases/dep_rel_37n_case3/dep_rel_37n_case3.json --solver highs -d out
```

## Comparison with the paper (TSG 2021, Table IV, Case III)

| Index | Paper | Closed form (`--fmea --no-switches`) | gtopt |
|-------|-------|--------------------------------------|-------|
| SAIDI [h/(cust·yr)] | 3.571 | 3.5713 | see `output/` |
| EENS [MWh/yr] | 158.828 | 158.8277 | see `output/` |
| SAIFI [int./(cust·yr)] | — | 1.8051 | see `output/` |
| Objective [$/yr] | — (35.031 k$ incl. discounting and PRS) | 19 059.32 (120 × EENS) | see `output/` |

The paper's EENS is the base-year value (no 3 %/yr growth applied):
the closed form at the workbook's average loads matches it to the
published digits, as for the four other networks of the dataset
(docs/scripts/jooshaki2gtopt.md).  The paper's objective (35.031 k$)
adds the present value over 15 years of the 3 %/yr load growth and the
reward–penalty scheme, whose parameters are not in this workbook, so
only the indices are compared.  Cases I and II (switch and tie-line
placement) need switch-placement binaries, which gtopt does not model yet.

## Source and licence

- Data: M. Jooshaki et al., reliability data of 37-, 85-, 137-, 145-
  and 230-node networks, IEEE DataPort,
  [doi:10.21227/79a7-3x76](https://doi.org/10.21227/79a7-3x76),
  licence [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  File `37 Node Network.xlsx`, SHA-256
  `14cf17426049ab04009a507df8222bf779c882019c44ed05df5e590a21b4bc95`.
- Paper: M. Jooshaki et al., "An MILP Model for Optimal Placement of
  Sectionalizing Switches and Tie Lines in Distribution Networks With
  Complex Topologies", IEEE TSG 12(6), 4740–4751, 2021,
  [doi:10.1109/TSG.2021.3092405](https://doi.org/10.1109/TSG.2021.3092405).

## Changes made

- Converted with `jooshaki2gtopt` (no values changed): nodes → buses
  with demands (average load, customers); substation n37 → radiality
  root with a free generator; sections → fixed lines with length,
  failure rate per km (= rate per year / length) and repair time.
- Case III of the paper: switching time = repair time on every section
  (`--no-switches`); the five candidate tie lines are left out.
- Added (not in the data): line impedances 0.3 + j0.35 Ω/km at 20 kV,
  ratings of twice the total load, no voltage band (the electrical
  rows never bind).

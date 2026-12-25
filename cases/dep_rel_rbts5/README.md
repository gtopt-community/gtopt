# dep_rel_rbts5 — reward–penalty scheme without switches, RBTS Bus 5

The distribution network at Bus 5 of the Roy Billinton Test System as
laid out by Jooshaki et al. (DataPort bphe-9e34: 17 load nodes, 19
sections, repair time 5 h), with no sectionalizing switch and no tie
line, valued by the workbook's five-zone reward–penalty scheme on SAIDI
and SAIFI (IEEE Access 8, 2020, eqs. (30)–(41)) plus EENS at the
workbook's revenue loss (120 $/MWh).  Fixed radial topology,
`model_options.reliability_mode = "radial_flow"`.

```bash
jooshaki2gtopt RBTS-5.xlsx --name dep_rel_rbts5 --switchable none \
  --no-switches -o cases/dep_rel_rbts5/dep_rel_rbts5.json
gtopt cases/dep_rel_rbts5/dep_rel_rbts5.json --solver highs -d out
```

## Expected values (closed form)

| Quantity | Closed form | gtopt |
|----------|-------------|-------|
| EENS [MWh/yr] | 9.7609 | see `output/` |
| SAIDI [h/(cust·yr)] | 0.87435 (penalty zone 0.5–0.9) | see `output/` |
| SAIFI [int./(cust·yr)] | 0.17487 (dead zone 0.17–0.2) | see `output/` |
| Objective [$/yr] | 120 × 9.7609 + 50 000 × (0.87435 − 0.5) = 19 888.8 | see `output/` |

The paper of this dataset (Jooshaki et al., IEEE Access 11, 2023,
doi:10.1109/ACCESS.2023.3268993, switch malfunctions) could not be
downloaded here, so the published no-switch indices of RBTS-5 are not
compared yet: the case checks gtopt's LP against the closed form and
the scheme.  Switch placement (the paper's subject) is not
modelled yet.

## Source and licence

- Data: M. Jooshaki et al., RBTS-5, 83- and 135-node networks with a
  reward–penalty scheme, IEEE DataPort,
  [doi:10.21227/bphe-9e34](https://doi.org/10.21227/bphe-9e34),
  licence [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  File `RBTS-5.xlsx`, SHA-256
  `b3b8b7b429a4b2a4b758bba0e44a8dc306357238ebdd3209097f77de17691c23`.
  The RBTS: R. N. Allan, R. Billinton, I. Sjarief, L. Goel, K. S. So,
  "A reliability test system for educational purposes — basic
  distribution system data and results", IEEE TPWRS 6(2), 1991,
  [doi:10.1109/59.76730](https://doi.org/10.1109/59.76730).

## Changes made

- Converted with `jooshaki2gtopt` (no values changed): nodes → buses
  with demands (load, customers); the "Substation" node → radiality
  root; sections → fixed lines with length, failure rate per km, repair
  time 5 h (the `Other` sheet); scheme rates k$ → $.
- No switches (`--no-switches`): switching time = repair time; tie
  lines left out.
- Added (not in the data): line impedances 0.3 + j0.35 Ω/km at 20 kV,
  ratings of twice the total load, no voltage band.

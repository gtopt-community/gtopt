# dep_rel_24n — reliability-oriented reconfiguration, 24-node network

The 24-node MV network of Jooshaki et al., IEEE TSG 2020 (20 load
nodes, substations 21–24, 33 sections), solved as a radial
reconfiguration that minimises EENS + SAIDI + SAIFI (weights 1, as in
the paper) with `model_options.reliability_mode = "radial_flow"`.

```bash
jooshaki2gtopt "24-Node (1).xlsx" --name dep_rel_24n -o cases/dep_rel_24n/dep_rel_24n.json
gtopt cases/dep_rel_24n/dep_rel_24n.json --solver highs -d out
```

Expected (TSG 2020 Table V): switched-off sections 1, 3, 5, 8, 11–13,
18–21, 25, 29; EENS 5.784 MWh/yr, SAIDI 0.153 h/(cust·yr), SAIFI 0.260
int./(cust·yr), objective 6.197 $/yr (yearly costs, one 8760 h block).
The closed-form check of that configuration on these data gives the
same three numbers (docs/scripts/jooshaki2gtopt.md):

```bash
jooshaki2gtopt "24-Node (1).xlsx" --fmea \
  --open-branches l1,l3,l5,l8,l11,l12,l13,l18,l19,l20,l21,l25,l29
```

**Repair time.** The 0.45 h/km repair times of this DataPort set
(qhq1-gp87) reproduce Table V; the 0.3 h/km of the otherwise identical
tj2p-6t88 `24-Node.xlsx` give EENS 4.029 MWh/yr and SAIDI 0.106
h/(cust·yr) on the same configuration.

## Source and licence

- Data: M. Jooshaki et al., MV distribution networks with reliability
  data (24, 54, 86 and 136 nodes), IEEE DataPort,
  [doi:10.21227/qhq1-gp87](https://doi.org/10.21227/qhq1-gp87),
  licence [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  File `24-Node (1).xlsx`, SHA-256
  `14920d1f35160a973799d93a38242447f2d849adba4fa7ab54b33c88d1586844`.
- Paper: M. Jooshaki et al., "Linear Formulations for
  Topology-Variable-Based Distribution System Reliability Assessment
  Considering Switching Interruptions", IEEE TSG 11(5), 4032–4043, 2020,
  [doi:10.1109/TSG.2020.2991661](https://doi.org/10.1109/TSG.2020.2991661).

## Changes made

- Converted with `jooshaki2gtopt` (no values changed): nodes → buses
  `n1`–`n24` with demands (average load, customers); substations 21–24
  → radiality roots with free generators; branches → switchable lines
  `l1`–`l33` with length, failure rate per km (= the rate per year /
  length), repair and switching times.
- Added (not in the data): line impedances 0.3 + j0.35 Ω/km at 20 kV,
  line ratings of twice the total load (76.8 MW), no voltage band: the
  electrical rows never bind.  The DG sheet of the data is not used.
- The EENS / SAIDI / SAIFI weights are the workbook's weighting factors
  (1, 1, 1).

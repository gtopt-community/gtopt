# fcqy300_reserve: IEEE 300-bus energy + reserve dispatch with N-1 reserve

Source: J. M. Arroyo et al., "Pricing of Energy and Reserves in
Electricity Markets with Endogenously Defined Reserve Requirements:
300-Bus Case Study Data", IEEE DataPort, DOI
[10.21227/fcqy-6y53](https://doi.org/10.21227/fcqy-6y53), CC BY 4.0
(`300_case_results.xlsx`, SHA-256
`0e23d51d0f4201f4203bb2214ed01cd29644ff59762054dc0fe1ce929fabf96a`).
Paper: L. Ribeiro, A. Street, J. M. Arroyo and R. Moreno, "A
Causation-Based Framework for Pricing and Cost Allocation of Energy and
Reserves in Electricity Markets" (2025),
[arXiv:2505.24159](https://arxiv.org/abs/2505.24159).

Network reactances and transformer taps: MATPOWER 8.1 `data/case300.m`
(BSD-3-Clause, commit `1a828c7af590714499284e36ee9c81273388c594`,
SHA-256 `69a90280e999ef533d94656e0fbc08311f1347c962dd2753ff2005ff5e3f9ac5`).

Region: modified IEEE 300-bus test system (generic US-origin benchmark;
not a model of today's grid), single period.

## How it was made

```bash
sc3002gtopt 300_case_results.xlsx --matpower case300.m --reference \
  --no-case-credential -o cases/fcqy300_reserve
```

Changes made to the data:

- 300 buses, 69 generators and 300 elastic demands (`D_max` = 24,169.45 MW,
  utility `w` = 500 \$/MWh).  Generator offers (`c_g` = 20 / 40 \$/MWh,
  `q_g_up` / `q_g_dn` = 6 / 12 \$/MW, `Rupmax = Rdnmax = 0.5 Pmax`)
  become `Generator` + `ReserveProvision`.
- `flow_dispatch` has 822 rows: two parallel circuits for each of the 411
  physical IEEE-300 branches (the 891 contingencies are 69 generator
  outages + 822 single-circuit outages).  Each arc becomes a `Line` with
  MATPOWER `case300` per-unit `X` and `tap_ratio`, and the workbook's
  `rateA` (100 MW on 405 arcs, 1,000 MW on 5, 500 MW on 1).
- Generator N-1 security is modelled by default with a system
  `ReserveZone` (`contingency_generators` = all 69 units, `urreq_planes =
  [{contingency_coef: 1}]`), so scheduled up-reserve covers the largest
  online unit output.  Demand reserve offers (`Rdupmax`, `Rddnmax`,
  `q_dup`, `q_ddn`) become `ReserveProvision(demand=...)`.
- Line / generator N-1 screening (`--contingency-mode report|preventive`)
  is off by default: branch `1201→120` is series-compensated
  (`X = -0.3697`), which gtopt's LODF screening rejects.  Full corrective
  N-1 redispatch (all 891 contingencies, with demand reserves and without
  the aggregate `ReserveZone`) is available via:

  ```bash
  sc3002gtopt 300_case_results.xlsx --matpower case300.m \
    --contingency-mode corrective --contingency-auto all \
    --reference -o ~/tmp/fcqy300_corr
  gtopt ~/tmp/fcqy300_corr/fcqy300_reserve.json --solver highs
  ```

  (`--contingency-minutes 15` adds the NTSyCS Art. 5-30 immediate STE
  check and ramp-capped recourse, and requires positive reactances.)

## Result (HiGHS) vs published workbook

- gtopt (HiGHS, 0.05 s): optimal, objective **4,098,272.92 \$**,
  served load **17,413.03 MW**.
- Published workbook (Arroyo & Galiana settlement, CPLEX): served load
  **17,991.93 MW**, consumer payment 7,464,201.68 \$, generation revenue
  4,048,997.62 \$, transmission revenue 0 \$; nodal energy prices mean
  absolute difference vs gtopt LMPs = 43.81 \$/MWh (max 837.56 \$/MWh).
- Why they differ: the workbook publishes no modified reactances (only
  `fbus`, `tbus`, `rateA` and flows).  KCL of the published base flows
  closes to 0 MW with `g0 − d0`, but cycle KVL does not match MATPOWER
  `case300` reactances on every branch, so the authors' network
  modifications cannot be recovered from the workbook alone.  The default
  case above also uses the single-bus `ReserveZone` approximation rather
  than the full 891-contingency recourse LP (`--contingency-mode
  corrective --contingency-auto all`, which co-optimizes demand-side
  spinning reserves `r_d^up` / `r_d^dn` natively).
- `fcqy300_reserve_reference.csv` holds the workbook's published base
  dispatch, flows, nodal prices (`precos`) and settlement totals
  (`summary`) for direct comparison.  The original authors do not endorse
  this adaptation.

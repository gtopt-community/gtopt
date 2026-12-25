# sc3002gtopt — 300-bus security-constrained energy + reserve pricing → gtopt

Converts the 300-bus case-study workbook of

> L. Ribeiro, A. Street, J. M. Arroyo and R. Moreno, "A Causation-Based
> Framework for Pricing and Cost Allocation of Energy and Reserves in
> Electricity Markets" (2025), [arXiv:2505.24159](https://arxiv.org/abs/2505.24159).
> Data: J. M. Arroyo et al., "Pricing of Energy and Reserves in
> Electricity Markets with Endogenously Defined Reserve Requirements:
> 300-Bus Case Study Data", IEEE DataPort
> [doi:10.21227/fcqy-6y53](https://doi.org/10.21227/fcqy-6y53), CC BY 4.0.

into a gtopt single-period DC security-constrained energy + reserve
dispatch case, optionally writing the workbook's published dispatch,
nodal prices, duals and settlement totals as a reference CSV.

## Quick start

```bash
sc3002gtopt 300_case_results.xlsx --reference -o ~/tmp/fcqy300/
gtopt ~/tmp/fcqy300/fcqy300_reserve.json --solver highs
```

`python -m sc3002gtopt …` works too (from `scripts/`).

- `--matpower PATH`: MATPOWER `case300.m` supplying the per-unit branch
  reactances `X` and off-nominal transformer taps (the workbook does not
  include reactances).  When omitted, the converter downloads MATPOWER
  8.1 `data/case300.m` from the pinned commit `1a828c7af` (SHA-256
  `69a90280…9ac5`, BSD-3-Clause) into `~/.cache/gtopt/sc300/` (override
  with `$GTOPT_SC300_DIR`; `GTOPT_OFFLINE=1` forbids downloads).
- `--no-reserve`: omit the N-1 generator `ReserveZone` and
  `ReserveProvision`s (plain elastic DC-OPF).
- `--contingency-mode {off,report,preventive,corrective}` (default `off`):
  `report` / `preventive` run gtopt's LODF line-outage screening;
  `corrective` builds per-contingency DC angle copies with redispatch
  bounded by the scheduled generator and demand spinning reserves
  (Arroyo & Galiana 2005; Ribeiro et al. 2025).  Off by default because
  IEEE 300 branch `1201→120` is series-compensated (`X < 0`), which LODF
  screening rejects (`corrective` with `--contingency-minutes 0` supports
  it).
- `--contingency-auto {none,lines,generators,all}` (default `none`):
  automatically add every single-circuit outage, every generator outage,
  or both (`all`: 822 + 69 = 891 contingencies).  In `corrective` mode
  the aggregate `ReserveZone` is omitted so N-1 security comes from the
  explicit contingencies alone.
- `--contingency-minutes TAU` (default `0`): NTSyCS Art. 5-30 recourse
  window in minutes (`15` enforces the immediate `t = 0+` STE check and
  caps recourse by `Commitment` ramps × τ/60; requires positive
  reactances on the monitored topology).
- `--reference`: write `fcqy300_reserve_reference.csv` with the
  published settlement (`summary`), generator/load base dispatch and
  reserves, base line flows, and nodal energy / up / down / security
  prices (`precos`).
- `--name`, `-o`/`--output-dir` (default `.`), `--scale-objective`,
  `-l`/`--log-level`, and the case credential (`--author`,
  `--case-sign-key`, `--no-case-credential`): usual converter options.

## Mapping

| Workbook sheet / MATPOWER | gtopt |
|---------------------------|-------|
| `gen_dispatch` (`bus`, `Pmax`, `c_g`) | `Generator` (`pmin = 0`, `pmax = capacity = Pmax`, `gcost = c_g`) |
| `gen_dispatch` (`Rupmax`, `Rdnmax`, `q_g_up`, `q_g_dn`) | `ReserveProvision` (`urmax`, `drmax`, `urcost`, `drcost`, provision factor 1) |
| `dem_dispatch` (`D_max`, `w`) | `Demand` (`lmax = D_max`, `fcost = w` = 500 \$/MWh) |
| `dem_dispatch` (`Rdupmax`, `Rddnmax`, `q_dup`, `q_ddn`) | `ReserveProvision` with `demand = d<bus>` (`urmax`, `drmax`, `urcost`, `drcost`, provision factor 1) |
| `flow_dispatch` (822 rows) + `case300.m` (`X`, `TAP`) | 822 `Line` arcs: two parallel circuits for each of the 411 physical IEEE-300 branches (`reactance = X`, `tap_ratio = TAP`, `tmax = rateA`, per-unit impedance).  The workbook arcs carry no circuit id, so the MATPOWER parallels of one bus pair are taken in file order: the two such pairs of case300 (9003–9006, 9002–9012) are identical, and a pair whose X / tap differ is logged as a warning |
| 69 generator outages | default: system `ReserveZone` (`contingency_generators` = all 69 units, `urreq_planes = [{contingency_coef: 1}]`, shortage priced at 500 \$/MW); `--contingency-mode corrective`: explicit `Contingency` elements / `contingency_auto` |
| 822 single-line outages | `--contingency-mode report\|preventive\|corrective` adds one `contingency_array` entry per arc (all 822 in `corrective` with `--contingency-minutes 0`) |

## Modelling scope vs the published workbook

- The workbook publishes the full 891-contingency recourse solution
  (69 generator + 822 line outages) with per-contingency network
  re-dispatch (`g_k`, `d_k`, `θ_k`) and **demand-side spinning reserves**
  (`r_d^up`, `r_d^dn` at 50 \$/MW).
- `--contingency-mode corrective --contingency-auto all` now models both
  natively: `ReserveProvision(demand=...)` offers demand up/down reserves
  (bounded by served load and `lmax` headroom) and each contingency
  re-dispatches surviving units within their scheduled reserves under
  post-outage DC nodal balances and `rateA` limits, writing
  `redispatch_*.csv` and `security_prices_*.csv` (`pe`, `ps`).
- The workbook does not publish modified reactances: with MATPOWER
  `case300` reactances and the workbook's `rateA` ratings, gtopt's base
  dispatch and LMPs differ from `precos` (compare against
  `fcqy300_reserve_reference.csv`).  See `cases/fcqy300_reserve/README.md`
  for the numerical comparison.

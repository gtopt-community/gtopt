# ccucpdf2gtopt — CCUC PDF system-data tables (IEEE 118 / RTS 24) → gtopt

Converts the system-data PDFs of

> M. Saltos-Rodríguez, V. H. Hinojosa, J. M. Arroyo,
> G. Gutiérrez-Alcaraz and E. Gil, "Incorporating Transmission Losses in
> Contingency-Constrained Energy and Reserve Scheduling".
> Data: IEEE DataPort
> [doi:10.21227/1pp0-9032](https://doi.org/10.21227/1pp0-9032), CC BY 4.0
> (`118_based_case_data.pdf` and `RTS_based_case_data.pdf`).

into 24-hour unit-commitment + N-1 generator reserve + piecewise-linear
transmission-loss gtopt cases.

## Quick start

```bash
ccucpdf2gtopt 118_based_case_data.pdf -o ~/tmp/ccuc_ieee118/
ccucpdf2gtopt RTS_based_case_data.pdf -o ~/tmp/ccuc_rts/

gtopt ~/tmp/ccuc_rts/ccuc_losses_rts24.json --solver highs --mip-gap 0.01
gtopt ~/tmp/ccuc_ieee118/ccuc_losses_ieee118.json --solver highs --mip-gap 0.02
```

`python -m ccucpdf2gtopt …` works too (from `scripts/`).  Requires
`pdftotext` (poppler-utils) on `PATH`.

### Options

| Option | Default | Meaning |
|--------|---------|---------|
| `--name NAME` | `ccuc_losses_<system>` | case name (`ccuc_losses_ieee118` or `ccuc_losses_rts24`) |
| `-o, --output-dir DIR` | `.` | output directory |
| `--hours T` | `24` | scheduling hours taken from the 24-hour profiles |
| `--losses {piecewise,tangent,none}` | `piecewise` | `piecewise`: PWL secants without binaries (no fictitious losses while the marginal prices are positive); `tangent`: `tangent_signed_flow` secant LP; `none`: lossless DC |
| `--loss-segments K` | `4` | number of PWL loss segments |
| `--no-reserve` | off | omit the N-1 generator `ReserveZone` and `ReserveProvision`s |
| `--reserve-pct PCT` | `0` | additional up/down reserve floor as % of hourly load (on top of N-1 largest unit) |
| `--contingency-mode {off,report,preventive}` | `off` | gtopt LODF N-1 line-outage screening (`contingency_array`) |
| `--relax-uc` | off | relax UC binaries `u, v, w` to `[0, 1]` |
| `--demand-fail-cost COST` | `1000` | unserved-load / reserve-shortage penalty |
| `--scale-objective N` | `1000` | objective scaling |
| `--author NAME`, `--case-sign-key PATH` | `git config user.name`, unsigned | case credential `gtopt_case.cred.json`: its author, and the minisign secret key that signs it (`gtopt-case keygen`; never commit the key) |
| `--no-case-credential` | off | do not write `gtopt_case.cred.json` |
| `-l, --log-level LEVEL` | `INFO` | logging verbosity |

## Extracted tables and mapping

`pdftotext -layout` extracts Tables 1–6, checking unit/bus consistency
across Tables 1–3, bus bounds and positive reactances in Table 4, and
complete 24-hour demand profiles (including the `– – –` empty slot of
load 92 in the IEEE 118 PDF):

| PDF table | gtopt |
|-----------|-------|
| Table 1 (economic: `C^f`, `C^v`, `C^su`, `C^sd`, `C^up`, `C^dn`) | `Generator.gcost = C^v`; `Commitment.noload_cost = C^f`, `startup_cost = C^su`, `shutdown_cost = C^sd`; `ReserveProvision.urcost/drcost` |
| Table 2 (technical: `P_i`, `P̄_i`, `RU_i`, `RD_i`, `SU_i`, `SD_i`, `R_i^up`, `R_i^dn`) | `Generator.pmax = capacity = P̄_i` (`pmin = 0`); `Commitment.pmin`, `ramp_up/down`, `startup_ramp/shutdown_ramp`; `ReserveProvision.urmax/drmax` |
| Table 3 (initial: `P_i^0`, `N_i^0off`, `N_i^0on`, `UT_i`, `DT_i`) | `Commitment.initial_status`, `initial_power`, `initial_hours`, `min_up_time`, `min_down_time`; remaining initial lock-in `max(0, UT − N^0on)` / `max(0, DT − N^0off)` pinned with `fixed_status` |
| Table 4 (`Origin bus`, `Destination bus`, `R_l`, `X_l`, `F_l`) | `Line` (`resistance = R_l`, `reactance = X_l`, `tmax = F_l`, per-unit on 100 MVA / 138 kV) |
| Table 5 + Table 6 (IEEE 118: nodal peak MW × hourly %) | 91 `Demand` profiles `peak_bus × factor_h / 100` |
| Table 5 + Table 6 (RTS 24: system MW × nodal share %) | 17 `Demand` profiles `system_MW_h × share_bus / 100` |
| Generator N-1 contingency | system `ReserveZone` (`contingency_generators` = all units, `urreq_planes = [{contingency_coef: 1}]`) |

## Notes

- The dataset PDFs contain **inputs only** (no published numerical
  solutions).  Reference results in `cases/ccuc_losses_*/README.md` are
  gtopt's own solves (RTS 24: per-solver CPLEX/HiGHS goldens at 1 % gap;
  IEEE 118: CPLEX golden at 1e-4 gap).
- RTS units 27–32 (bus 22, `C^f = C^v = 0.001`) are near-zero-cost
  synchronous-condenser / reserve units of the source data and are kept
  as published.

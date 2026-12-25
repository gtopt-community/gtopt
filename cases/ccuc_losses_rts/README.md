# ccuc_losses_rts: RTS 24-bus lossy UC with N-1 generator reserves

Source: M. Saltos-Rodríguez, V. H. Hinojosa, J. M. Arroyo,
G. Gutiérrez-Alcaraz and E. Gil, "Incorporating Transmission Losses in
Contingency-Constrained Energy and Reserve Scheduling; RTS-Based Case
Data", IEEE DataPort, DOI
[10.21227/1pp0-9032](https://doi.org/10.21227/1pp0-9032), CC BY 4.0
(`RTS_based_case_data.pdf`, SHA-256
`fc2f7b5df987f9684be66867ffcb8b35d559996839292d2fee6178c47be9b6c3`).

Region: IEEE Reliability Test System (RTS-79, 24 buses; generic
reliability test system, not a real operator network), 24 h.

## How it was made

```bash
ccucpdf2gtopt RTS_based_case_data.pdf --no-case-credential \
  -o cases/ccuc_losses_rts
gtopt cases/ccuc_losses_rts/ccuc_losses_rts24.json --solver highs \
  --mip-gap 1e-9 --write-out all
```

Changes made to the data:

- Tables 1–3 (32 units: 26 thermal + 6 near-zero-cost condenser/reserve
  units 27–32 at bus 22) become `Generator` + `Commitment`, including
  initial up/down lock-in (`fixed_status`).
- Table 4 (38 lines) becomes `Line` with per-unit `R` and `X` on 100 MVA
  and ratings `F_l`.
- Tables 5–6 become 17 nodal `Demand` profiles
  `system_MW[h] × share_bus / 100` over 24 hourly blocks.
- Transmission losses use gtopt's piecewise-linear secant model
  (`line_losses_mode = "piecewise"`, `loss_segments = 4`).  It has no
  binaries: the segments fill in order only while the marginal prices are
  positive, as they are in this data, so there are no fictitious losses
  here.  With negative prices there can be.
- Generator N-1 security uses a system `ReserveZone`
  (`contingency_generators` = all 32 units, `urreq_planes =
  [{contingency_coef: 1}]`) and one `ReserveProvision` per unit at its
  offered `C^up` / `C^dn`.  Line N-1 LODF screening is off by default
  (`--contingency-mode report|preventive` enables it).

## Result (per-solver goldens)

The committed JSON sets `solver_options.mip_gap = 1e-9`: the case is
solved to proven optimality (owner decisions 2026-12-16 and -17).  The
e2e goldens compare the objective to 1e-6, and any looser gap lets a
MIP solver stop at a machine-dependent incumbent: at the original 0.01
one release check got 836,326.74 \$ against the 837,951.13 \$ golden,
and even at 1e-4 the CPLEX golden (835,622.63 \$) and the release
gate's CPLEX run (835,621.78 \$) were 1.02e-6 apart.  (`mip_gap = 0`
was ignored by the solver plugins before gtopt 1.5.0.)  Both solvers reach the same optimum:

- `output/` and `output_cplex/` — CPLEX 22.1.1: optimal at
  **835,621.78 \$** (~30 s on 2 threads).
- `output_highs/` — HiGHS 1.16.1: optimal at **835,621.78 \$**
  (~2.2 min on 2 threads; at the old 1 % gap HiGHS stopped at
  836,057.19 \$ and CPLEX at 837,951.13 \$).
- The goldens come from the batch/150-5 release binary run in the ctest
  environment (`GTOPT_TEST_THREADS=2`, `GTOPT_KAPPA_MODE=exact`).
- Objective = energy + no-load + start-up / shut-down + up / down
  reserve offers.
- Units of one bus with identical data (u3/u4, u12-u14, ...) tie: any
  energy split among them is optimal, so `Generator/generation_sol`
  compares each such group as one sum (`integration_test/golden_ties.txt`);
  commitment, reserve and objective goldens stay per unit.
- The dataset PDFs contain inputs only (no published numerical results);
  these goldens are gtopt's own solves.
- The original authors do not endorse this adaptation.

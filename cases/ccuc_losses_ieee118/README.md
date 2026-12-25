# ccuc_losses_ieee118: IEEE 118-bus lossy UC with N-1 generator reserves

Source: M. Saltos-Rodríguez, V. H. Hinojosa, J. M. Arroyo,
G. Gutiérrez-Alcaraz and E. Gil, "Incorporating Transmission Losses in
Contingency-Constrained Energy and Reserve Scheduling; IEEE 118-Bus
System Data", IEEE DataPort, DOI
[10.21227/1pp0-9032](https://doi.org/10.21227/1pp0-9032), CC BY 4.0
(`118_based_case_data.pdf`, SHA-256
`f852b4b187042c6de8f83b26ca7e2a2b48c30c51d183ccfc1cbc2b8946f7a8c4`).

Region: IEEE 118-bus test system (historical American Electric Power
system representation, 54 dispatchable units, 186 branches), 24 h.

## How it was made

```bash
ccucpdf2gtopt 118_based_case_data.pdf --no-case-credential \
  -o cases/ccuc_losses_ieee118
gtopt cases/ccuc_losses_ieee118/ccuc_losses_ieee118.json \
  --solver cplex --write-out all
```

Changes made to the data:

- Tables 1–3 (54 units) become `Generator` + `Commitment`, including
  initial up/down lock-in (`fixed_status`).
- Table 4 (186 branches) becomes `Line` with per-unit `R` and `X` on
  100 MVA and ratings `F_l`.
- Tables 5–6 become 91 nodal `Demand` profiles
  `peak_MW[bus] × factor[h] / 100` over 24 hourly blocks (load 92 has
  no hourly profile in the PDF and is omitted).
- Transmission losses use gtopt's piecewise-linear secant model
  (`line_losses_mode = "piecewise"`, `loss_segments = 4`).  It has no
  binaries: the segments fill in order only while the marginal prices are
  positive, as they are in this data, so there are no fictitious losses
  here.  With negative prices there can be.
- Generator N-1 security uses a system `ReserveZone`
  (`contingency_generators` = all 54 units, `urreq_planes =
  [{contingency_coef: 1}]`) and one `ReserveProvision` per unit at its
  offered `C^up` / `C^dn`.  Line N-1 LODF screening is off by default
  (`--contingency-mode report|preventive` enables it).

## Result

- CPLEX 22.1 (`solver_options.mip_gap = 0.0001` in the JSON), proven
  optimal in ~16–22 s: objective **892,085.28 \$** (892,074.75 \$ with
  `deterministic_parallel = true`; energy + no-load + start-up/shut-down
  + up/down reserve offers).
- HiGHS 1.16.1 finds a 892,132 \$ incumbent quickly but does not close
  the dual bound to 1–2 % within 300 s on the unit-commitment binaries, so the slow-tier check is meant to run with CPLEX.
- Registered as `e2e_ccuc_losses_ieee118_{solve,check}`
  (`GTOPT_SLOW_TESTS=ON`), asserting the objective within 0.1 % plus
  zero-unserved-load and zero-reserve-shortage bounds in `expected.json`.
- The dataset PDFs contain inputs only (no published numerical results);
  this golden is gtopt's own solve.
- The original authors do not endorse this adaptation.

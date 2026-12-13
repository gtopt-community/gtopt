# sddp_aperture_reforward

Tiny SDDP case for `sddp_options.aperture_infeasibility =
"feasibility_cut_reforward"` (PLP `plp-fasedual.f` handling of infeasible
backward openings).

- 3 phases x 1 block (1 h), one reservoir (eini 50 hm³, hard efin 20 hm³,
  no spillway), hydro 30 MW at 1 USD/MWh, thermal 60 MW at 100 USD/MWh,
  demand 40 MW.
- One scene (scenario 1).  Apertures on every phase: scenario 1 (inflow
  10/10/20 m³/s-h) and the dry scenario 2 (inflow 10/10/0), 0.5 each.

The first forward pass runs the hydro flat out (v1 = 30, v2 = 10 hm³).
The dry aperture of phase 3 is then infeasible (10 + 0 - q >= 20).  The
re-forward mode installs the feasibility cut v2 >= 20 on phase 2 at once,
re-runs the forward over phases 2..3 and re-solves the apertures of
phase 3 (now feasible) in the same iteration.  The run log carries the
`aperture infeasibility (PLP fasedual)` counter line.

```bash
gtopt sddp_aperture_reforward.json --output-directory out
```

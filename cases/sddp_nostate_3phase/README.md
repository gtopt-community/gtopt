# sddp_nostate_3phase

SDDP case without state variables: `sddp_hydro_3phase` with the hydro
system removed.

- 3 phases x 24 one-hour blocks, one bus, demand 100 MW.
- `cheap_gen` 25 MW at 5 USD/MWh, `thermal_gen` 500 MW at 50 USD/MWh.
- No reservoir, battery or expansion: no phase passes a state to the next.

With `sddp_options.stateless_mode = auto` (default) gtopt logs
`SDDP: no state variables — the phases are independent; solved once in
simulation mode (training skipped)`, solves each phase once, then
phases 1-2 once more with their constant future cost (5 solves), and
reports LB = UB = 279 000 USD (93 000 USD per phase), gap 0, converged.
`--set sddp_options.stateless_mode=train` restores the iterating run (it
stops by the stationary rule after about 6 iterations, 45 solves).

```bash
gtopt cases/sddp_nostate_3phase/sddp_nostate_3phase.json
```

# ldf_ac_slp — LinDistFlow brought to the AC point (in-process SLP)

`cases/ldf_tiny` with the in-process AC check switched to its
sequential-LP mode:

```json
"model_options": {"ldf_ac_check": "slp", "ldf_slp_iterations": 12,
                  "ldf_q_loss_segments": 16}
```

After the LP solve, gtopt runs an AC power flow (`gtopt::acpf`, radial
sweep; Newton fallback) on every (scenario, stage, block) of the
dispatch, feeds the AC voltage-drop terms `(r² + x²)ℓ`, the series
losses `r·ℓ` / `x·ℓ` and the capacitors' `|V|²` back into the
LinDistFlow rows, and re-solves until `max |V_LDF − V_AC|` and the
objective change are within `ldf_slp_tolerance` /
`ldf_slp_obj_tolerance`.

```bash
gtopt cases/ldf_ac_slp/ldf_ac_slp.json -d out
cat out/ac_check_s0_p0.csv          # iteration history + horizon summary
head out/ac_check_blocks_s0_p0.csv  # per-block AC report
```

`ldf_q_loss_segments` prices the reactive series losses r·Q²/V² in the
LP.  Without it, reactive power has no cost in the LP. The
free reactive sources (g2, pv2, the source) then sit at an arbitrary
optimal vertex, and the vertex sets the AC losses that the SLP feeds
back.  As a result, HiGHS, CPLEX, CLP and MindOpt stopped at four
different AC-consistent fixed points (2069.19, 2071.29, 2067.20 and
2071.47; same first LP objective 2060.37).  With the reactive losses
priced, all four follow the same iterates to the same point
(objective 2067.1733903, equal to 1e-14 relative).

`output/` holds the golden solution (one for every solver), `Bus/vsq_sol` (squared
LinDistFlow voltages after the SLP) and `Bus/vac_sol` (AC voltage
magnitudes) checked by the e2e test.

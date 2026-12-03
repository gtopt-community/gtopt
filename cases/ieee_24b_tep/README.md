# ieee_24b_tep — IEEE 24-bus TEP with new corridors

Transmission expansion on the IEEE RTS 24-bus network of
[`ieee_24b_rts`](../ieee_24b_rts/README.md) with seven **new corridors**
(candidate lines with no installed capacity), the new rights-of-way of
the RTS TEP literature: 1–8, 2–8, 6–7, 13–14, 14–23, 16–23 and 19–23
(x = 0.05 Ω at 10 kV, two 150 MW modules each, 20,000 \$/MW-yr, whole
modules: `integer_expmod`).  To make the network bind, the loads are
scaled to 35 % and the existing line ratings to 30 %; single block of one
hour, DC OPF.

The case sets `model_options.candidate_line_kvl_disjunctive = true`: an
unbuilt candidate carries no flow and does **not** tie the angles of its
end buses.  With the option off (the plain KVL equality) every unbuilt
corridor forces `θ_a = θ_b` and the plan builds corridors only to undo
those ties:

| Variant | LP (continuous) | MIP (whole modules) | Corridors built (MIP) |
|---------|----------------:|--------------------:|-----------------------|
| no candidates | 19,095.79 | 19,095.79 | — |
| plain KVL (`false`) | 16,907.81 | 18,565.92 | 6 (all but 1–8) |
| disjunctive (`true`) | 15,918.51 | 16,514.02 | 2 (14–23, 16–23) |

Same values with `kirchhoff_mode` `node_angle` and `cycle_basis`.  See
[docs/input-data.md](../../docs/input-data.md#candidate-lines-new-corridors)
and the formulation
[§5.6 Candidate-line KVL](../../docs/formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors).

```bash
gtopt ieee_24b_tep.json --solver highs --output-directory out
gtopt ieee_24b_tep.json --solver highs --output-directory out_plain \
  --set model_options.candidate_line_kvl_disjunctive=false
```

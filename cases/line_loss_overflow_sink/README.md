# line_loss_overflow_sink

A KVL triangle where a congested line pushes an idle bus to a negative
price, with all generation costs positive. A lossy line at that bus has
a decoupled loss envelope with 10x headroom. The case pins that the
loss cost of the line (`loss_thermal_cost` = 20 $/MWh, above the
incentive) keeps its loss physical instead of letting the LP burn energy
in it.

| Element | Data |
|---------|------|
| `g2` at `b2` | 50 $/MWh |
| `g3` at `b3` | 10 $/MWh |
| `d2` at `b2` | 300 / 240 MW in blocks 1 / 2 |
| `l12` (b1-b2) | lossless, X/V² = 1e-4, **tmax = 60 MW (binds)** |
| `l23` (b2-b3) | lossless, X/V² = 1e-4, tmax = 1000 MW |
| `l13` (b1-b3) | `tangent_signed_flow`, X/V² = 1e-4, R/V² = 1e-5, K = 6, `loss_envelope` = 100 MW, tmax = 1000 MW, `loss_thermal_cost` = 20 $/MWh |

With equal reactances, an injection at `b1` puts 2/3 of it on `l12` and
an injection at `b3` puts 1/3. With `l12` binding and `g2`, `g3`
marginal, the price at `b1` is 50 − 2·(50 − 10) = **−30 $/MWh**. Every
MW that `l13` declares as loss (half withdrawn at `b1`, half at `b3`)
is then worth (30 − 10)/2 = 10 $/MWh to the LP. A
`tangent_signed_flow` line with a finite `tmax` has no |f| column, chord
or priced overflow tier: its loss is bounded only by R·tmax²/V², so a
`loss_thermal_cost` above that 10 $/MWh is the guard. The default 0.1 is not
enough here.

| | `l13` flow | `l13` loss | R·f²/V² | objective |
|-|-----------|------------|---------|-----------|
| `loss_thermal_cost` = 20 (this case) | 60.02 MW | **0.035 MW** | 0.036 MW | 12 600.70 |
| `loss_thermal_cost` = 0.1 (default) | 65 MW | **10 MW** | 0.042 MW | 12 402.00 |

What the goldens pin:

- `b1` is priced at −29.99 $/MWh in both blocks (`Bus/balance_dual.csv`):
  the true price is visible.
- The `l13` loss sits on its loss rows, 0.035 MW. With the default loss
  cost the LP books R·tmax²/V² = 10 MW, about 240 times the physical loss
  of its 65 MW flow, and shifts 15 MW from `g2` to `g3` to feed it.
- No demand fails.

The goldens were produced by gtopt itself (HiGHS 1.16). See
`docs/formulation/mathematical-formulation.md`, "Loss Thermal Cost" and
"Overflow-Tier Price".

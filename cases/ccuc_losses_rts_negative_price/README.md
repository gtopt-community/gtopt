# ccuc_losses_rts_negative_price: fictitious line losses at negative prices

Built from `cases/ccuc_losses_rts` (IEEE RTS-79, 24 buses, 38 lines,
24 h), whose data come from M. Saltos-Rodríguez, V. H. Hinojosa,
J. M. Arroyo, G. Gutiérrez-Alcaraz and E. Gil, "Incorporating
Transmission Losses in Contingency-Constrained Energy and Reserve
Scheduling; RTS-Based Case Data", IEEE DataPort, DOI
[10.21227/1pp0-9032](https://doi.org/10.21227/1pp0-9032), CC BY 4.0.
The original authors do not endorse this adaptation.

The surplus below is **our assumption**, not part of the dataset: the
case is a small test of how a loss model behaves when nodal prices are
negative.

## How it was made

```bash
python cases/ccuc_losses_rts_negative_price/make_case.py
gtopt cases/ccuc_losses_rts_negative_price/ccuc_losses_rts_negative_price.json \
  --solver highs --write-out all
```

Changes to `ccuc_losses_rts`:

- no unit commitment and no reserves: the case is an LP;
- three 800 MW plants `ren_b18`, `ren_b21`, `ren_b22` offer at
  −20 USD/MWh from 09 to 18 h, so those hours price negative;
- losses use the recommended model: one signed flow per line
  (`line_losses_mode = "tangent_signed_flow"`), 8 centered segments,
  `loss_thermal_cost = 1` USD/MWh.

## Result

HiGHS 1.16.1 and CPLEX 22.1 give the same solution in under 1 s:
**163,436.62 USD**.  `expected.json` checks the objective, the loss of
lines 27 and 31, the price at b18, the dispatch of the surplus plants
and zero unserved load.

The same case with other loss models (`--set model_options.<name>=…`):

| Variant | Cost [USD] | Min price [USD/MWh] | Modelled loss [MWh] | Physical r·f² [MWh] | Excess [MWh] |
|---|---|---|---|---|---|
| `line_losses_mode=none` | 163,834 | −23.2 | 0 | 0 | 0 |
| `piecewise`, 4 secant segments, `loss_thermal_cost=0` | 154,590 | −25.5 | 3,358 | 1,508 | 1,850 |
| `piecewise_direct`, 4 secant segments, `loss_thermal_cost=0` | 154,590 | −25.5 | 3,358 | 1,508 | 1,850 |
| committed case (signed flow, centered, eps 1) | 163,437 | −22.9 | 2,488 | 1,690 | 810 |
| same, `loss_thermal_cost=30` | 223,024 | −23.0 | 1,486 | 1,476 | 27 |

Physical loss is `r·f²` (per unit on 100 MVA) on the solved flows;
excess counts only the blocks where the modelled loss is larger.  The
piecewise models lower the cost by burning surplus in the lines: the
modelled loss is more than twice the physical one.  The signed flow
halves the excess but does not remove it, because the loss variable can
still rise above the curve of its flow.  A loss cost near the negative
price removes it (27 MWh is the secant error itself), at the price of a
higher objective.  Run the study without losses (`--no-line-losses`) to
check the negative prices themselves.

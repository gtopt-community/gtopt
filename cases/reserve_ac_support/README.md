# reserve_ac_support — reactive and fault-level reserve in one zone

Three buses (`b1` thermal `g1`; `b2` a PV plant and the load `d2`; `b3`
the load `d3`, a battery and a synchronous condenser candidate `sc`),
two blocks (4 h peak, 20 h off-peak).  One reserve zone `north` carries
three requirements, entered directly in the input (no AC check):

| Quantity | Requirement | Shortage cost |
|----------|-------------|---------------|
| up reserve (`urreq`) | 20 MW | 500 $/MW·h |
| reactive (`reactive_req`, file `ReserveZone/reactive_req.csv`) | 60 / 40 MVAr per block | 2000 $/MVAr·h |
| fault level (`fault_level_req` + `scr_min` 3 × PV capacity 80 MW) | 560 + 240 MVA | 5000 $/MVA·h |

Provisions to `north`:

- `g1_res` — generator `g1` (`qmax` 40 MVAr, `smax` 130 MVA,
  `xdpp` 0.25: 4 MVA of fault level per MVA online);
- `cap_res` — capacitor candidate `cap` (static reactive only,
  $V_{min}^2 = 0.9025$ MVAr per MVAr installed);
- `sc_res` — condenser `sc` (a `pmax: 0` generator whose expansion is its
  MVA rating: reactive 1 MVAr and fault level 5 MVA per MVA built);
- `bess_res` — battery `bess` through its discharge generator
  (grid-forming: up reserve, 10 MVAr, 50 MVA online at 1.5 MVA/MVA).

The fault level of `g1` (520 MVA) plus the battery (75 MVA) leaves
205 MVA to the condenser (41 MVA built), which then also covers the
reactive requirement left by `g1` and the battery, so the capacitor
bank is not needed.

The up reserve (20 MW) is served by `g1_res` and `bess_res`, whose
`urmax` (30 / 20 MW) is given without `ur_provision_factor`: since 1.5.0
(#1155) a cap alone provides at factor 1.  Before, both directions were
silently unwired, the 20 MW went short at 500 \$/MW·h (240 000 \$ over the
24 h) and the objective was 269 572.63 \$; it is now 29 572.63 \$, with a
zero up-requirement dual.

`output/` (generic) and `output_highs/` hold the golden solution of the
e2e test:

```bash
gtopt cases/reserve_ac_support/reserve_ac_support.json -d out
```

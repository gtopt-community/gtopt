# ac_check_ieee118_calibrate — reactive calibration on IEEE 118

`make_case.py` writes a stressed variant of
[`ac_check_ieee118_tep`](../ac_check_ieee118_tep/README.md): the |V| band is
0.95–1.05 p.u. at the load buses (0.94 at the generator buses, since
case118 holds b76 at vset 0.943).  It adds switched capacitor
candidates (5 MVAr steps, 3000 $/MVAr-yr) at the 54 load buses
without a generator, and three reserve zones by bus number (an
assumption) with a provision per generator.  The zones carry no
reactive field: `ac_check_calibrate_zones = reserve` (the default)
gives each one a calibrated requirement and attaches the banks of its
buses.
`loss_segments` pinned to 4 so the golden does not track the global default.

| Run | passes | blocks with \|V\| breaches | built VAr | objective |
|---|---|---|---|---|
| `ac_check = report` | — | 5 / 6 | — | 1 085 244 248 |
| `ac_check = derate` (30 it.) | not converged | 5 / 6 | — | 1 043 188 854 |
| `ac_check_calibrate = voltage` | 2 (converged) | 2¹ | 14.5 MVAr (stage 1), 38.8 MVAr (stage 2), 2 banks | 1 032 988 358² |

¹ b53 at most 0.0009 p.u. below 0.95, inside the calibration
tolerance (1e-3 p.u.).  HiGHS (`dse.8`) builds one 5 MVAr step less at
b53 in stage 2 (17.95 instead of 22.95 MVAr, objective 1 032 973 358):
the reactive split between units and banks has tied optima, and pass 2
asks for one step more or less depending on the one returned.  Both
plans are inside the tolerance, so HiGHS has its own golden
(`output_highs/`).  With the default `ac_check_blocks = selected` the check and
the calibration solve the 4 representative blocks (2 passes, the same
plan); the e2e golden is that run.

² With `loss_segments = 4` (pinned in the case).  The `report` and
`derate` rows, and the earlier calibration result (12.6 / 23.5 MVAr,
1 085 352 640), were measured with the former `loss_segments = 1`
default.  Derating changes flow limits only and leaves the voltage
breaches.

```bash
python make_case.py
gtopt ac_check_ieee118_calibrate.json --solver highs --output-directory out
```

Known limitation: `ac_check = derate` adjusts only the flow limits
(capacity rows), so it cannot remove |V| breaches; on this case it stops
at the iteration limit (30, gap 10.1 MW) with the same 5 / 6 voltage
blocks.  Reactive support needs the calibration above (or Q / V-aware
rows in the LP).

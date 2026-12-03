# ac_check_garver_calibrate — reactive requirement calibrated from the AC check

The fixed-plan Garver network of
[`ac_check_garver_smax`](../ac_check_garver_smax/README.md) (two stages
× three load blocks, MVA ratings) with reactive candidates:

- switched capacitor banks at b2, b4 and b5 (10 MVAr steps, up to
  200 MVAr, 3000 $/MVAr-yr, AC band 0.95–1.05 p.u.);
- a synchronous condenser `sc_b4` (pmax 0, vset 1.0, ±200 MVAr,
  15000 $/MVA-yr).

The case has no reserve zone and no reactive field, so
`ac_check_calibrate = voltage` adds one system-wide zone `ac_system`
with a provision for every Q source and raises its per-block reactive
requirement from the AC deficits (virtual SVC at the worst bus) until
no |V| breach is left.  `ac_check_shunt_control` switches the bank
steps per block inside the AC check, so off-peak blocks are not
over-voltaged by the peak-block banks.
`loss_segments` pinned to 4 so the golden does not track the global default.

```bash
gtopt ac_check_garver_calibrate.json --solver highs --output-directory out
```

Results (`loss_segments = 4`; every block checked with
`--set model_options.ac_check_blocks=all`, the same plan; the "before"
column was measured with the earlier `loss_segments = 1` default):

| | before (`ac_check_garver_smax`) | after calibration |
|---|---|---|
| AC-feasible blocks | 5 / 6 (block 4 collapses) | 6 / 6 |
| \|V\| range | 0.882 (b4) – 1.05 | 0.950 (b2) – 1.050 |
| blocks with \|V\| breaches | 4 | 0 |
| passes | — | 7 (converged) |
| objective | 200 873 628 | 201 490 447 |

Built at stage 2: 200 MVAr at b2 and b4, 101.5 MVAr at b5, no
condenser (102.9 MVAr, 203 743 374 with `loss_segments = 1`).  (The first port, before the AC check restructure, sized the
collapsing block 4 from a different best Newton iterate — b2 instead of
b5 in pass 3 — and built 200 MVAr at b5 plus 56.7 MVA of the condenser,
204 885 567.)  With the default `ac_check_blocks = selected` the
requirement of the three representative blocks is raised; the e2e
golden is that run.  Each pass and change is listed in
`ac_check_calibration_s0_p0.parquet` (`.csv` with `output_format =
csv`).  The MVA overloads of the base plan remain: this case calibrates reactive support only; combine it with
`ac_check = derate` for flow limits.

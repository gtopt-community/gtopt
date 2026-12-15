# ac_check_rts_gmlc — RTS-GMLC network, hourly, for the AC check

The RTS-GMLC 73-bus system (GridMod consortium, release v0.2.3,
<https://github.com/GridMod/RTS-GMLC/tree/v0.2.3/RTS_Data>) as a
multi-block DC Kirchhoff dispatch whose every block the AC check
(`model_options.ac_check`) can validate.  The data is not
redistributed: `make_case.py` downloads it into
`~/.cache/gtopt/rts_gmlc_ac/` and writes `ac_check_rts_gmlc.json`
(git-ignored).

```bash
python make_case.py --days 7            # 168 blocks (one stage per day)
python make_case.py --days 365 --out rts_365.json   # 8760 blocks
ulimit -c unlimited
gtopt ac_check_rts_gmlc.json                         # ac_check = report, all blocks
gtopt ac_check_rts_gmlc.json --set model_options.ac_check_blocks=selected
```

What the conversion keeps:

- buses with base kV, shunts, the reference bus and their `lat` / `lng`
  position (bus `lat` / `lon`, map metadata for the GUI map view); 120 branches with
  R, X, B (p.u. on 100 MVA, converted to ohm on the from-bus kV), taps,
  `Cont Rating` as both the MW limit and the MVA rating (`smax`);
- thermal, nuclear, hydro and synchronous-condenser units with their
  Q range and V set-point; linear cost = fuel price × average heat rate
  + VOM; no unit commitment (`pmin` 0);
- PV, RTPV, wind and hydro at their day-ahead hourly profiles
  (`type` solar / wind / hydro: the `solar_peak` and net-demand
  selectors of `ac_check_blocks = selected` read them); PV and wind as
  PQ injections;
- per-bus demand = the bus share of its area's `MW Load` × the area's
  day-ahead regional load, Q at the bus MVAr / MW ratio;
- storage and CSP are left out.

The case is the large benchmark of the AC check block pool
(`ac_check_threads`) and the selected-vs-all comparison in
`docs/methods/monolithic.md` §4.6.

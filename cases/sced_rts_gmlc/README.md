# sced_rts_gmlc — RTS-GMLC day: hourly UC + 5-min real-time replay

Integration case of `gtopt_sced` (see [docs/scripts/gtopt_opsim.md](../../docs/scripts/gtopt_opsim.md)).
The RTS-GMLC data (GridMod consortium, release v0.2.3,
<https://github.com/GridMod/RTS-GMLC>; NREL/DOE/Alliance data-use
disclaimer: free use, credit the authors) is **not redistributed**:
`make_case.py` downloads it into a cache and writes the case.

```bash
python make_case.py --cache ~/data/fuentes/rts_gmlc --out-dir OUT   # day 195 = 2020-07-13
ulimit -c unlimited
gtopt OUT/sced_rts_gmlc.json -d OUT/up --set output_format=csv
gtopt_sced sced OUT/sced_rts_gmlc.json --upstream-out OUT/up \
  --interval-minutes 5 --horizon 12 --start-minute 0 --steps 288 \
  --snapshots OUT/snapshots_5min.csv --resample linear --out OUT/sced5
GTOPT_RTS_GMLC_DIR=~/data/fuentes/rts_gmlc pytest scripts/gtopt_sced/tests/test_sced_rts_gmlc.py
```

- `sced_rts_gmlc.json`: the 73-bus network of `cases/ac_check_rts_gmlc`
  (one day, day-ahead hourly profiles), B-θ KVL, no losses, unit
  commitment of the CT / CC / STEAM / NUCLEAR fleet (PMin, ramp MW/min,
  min up/down, cold start cost); steam and nuclear start online at PMin.
- `snapshots_5min.csv`: REAL_TIME 5-min area load spread over the buses
  with the day-ahead shares, and PV / RTPV / wind availability per unit.

No published real-time result exists for RTS-GMLC (only the PLEXOS
day-ahead solution); the test checks self-consistency.

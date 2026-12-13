# vad_atd1_f1 — synthetic área-típica feeder, VAD sizing MIP

One representative feeder (`atd1_f1`) of área típica 1 built by
`opendss2gtopt-atd`
([synthetic área-típica feeders](../../docs/methods/distribution-expansion.md#synthetic-área-típica-feeders-vs-re-908-vad-2020-2024)):
a 12 kV MV feeder with its LV networks, 140 buses, sized from the public
CNE / SEC data of the VAD 2020-2024 process (customers, km of network,
kW, load factor, unit costs; sources and URLs in
`scripts/opendss2gtopt/atd_data.py`).  LinDistFlow, 14 blocks (8
peak-day blocks + 6 typical-day blocks of 364 × their hours, so the
stage is one year), hard demand, NTD bands.  The case is the MIP on the
LP shortlist of the study pipeline (`atd_study.run_feeder`): 156
candidates are left (heavier conductors replacing each section,
transformer upgrade modules, capacitor banks, line regulators), integer
modules, `mip_gap` 1 %.

## How it was built

```bash
opendss2gtopt-atd fetch --data-dir DATA         # public CNE / SEC files
GTOPT_BIN=... opendss2gtopt-atd run --data-dir DATA --work-dir W \
  --solver highs --threads 1 --atd 1 --feeder 1
```

The case is `W/atd1/atd1_f1/mip/case.json` with
`options.output_directory = "output"` and
`solver_options.mip_gap = 0.01`.

## What the e2e test checks (`expected.json`, HiGHS 1.16 goldens)

- objective 2,144,161.54 USD/year within 0.1 % (the MIP gap is 1 %;
  HiGHS builds two upgrades `s1_c240`, `t23_a_c50`, CPLEX none, at
  2,144,701.68 USD/year: a near-tie 0.03 % apart, so the plan itself is
  not asserted);
- substation import (sum of the 14 blocks) within 0.2 %;
- the largest load fully served (hard demand);
- the farthest LV bus `t9_lv2` inside its NTD band in every block.

Solve time: well under a minute with HiGHS (one thread) or CPLEX.

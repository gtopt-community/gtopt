# ac_reactive_garver_rr2009 — reactive planning on a Garver TEP plan

Reproduces the reactive-planning setting of Rahmani & Rashidinejad
(2009), *Test-2* (Garver 6-bus, base topology, plan (2-6), (3-5),
(4-6)×2 = 110 k$ of lines), and the AC-feasibility verdict of Zhang,
Heydt, Vittal and Mittelmann (2012), Table VI, for the same plan
(their DC lossless plan, 110 M$).  `make_case.py` writes both JSON
files and documents the data and the assumptions (r = x/10,
Q = 0.2 P, the paper's Fig. 5 operating point and Q limits).

- `ac_reactive_garver_rr2009.json`: capacitor candidates at b1–b5,
  `ac_check_calibrate = voltage` with `ac_check_calibrate_slack_q`
  (g1 at its 48 MVAr limit counts as a deficit).
- `ac_reactive_garver_rr2009_novar.json`: same plan, no VAr sources,
  AC check report only.

```bash
python make_case.py
gtopt ac_reactive_garver_rr2009.json --solver cplex --output-directory out
gtopt ac_reactive_garver_rr2009_novar.json --solver cplex --output-directory out_novar
```

| | Paper | gtopt |
|---|---|---|
| No VAr (Zhang 2012 Table VI: DC 110 M$ plan) | not AC feasible | Newton converges, V min 0.961 (b5), but g1 needs 71 MVAr > 48: not feasible within the Q limits |
| VAr sized (R&R 2009 Test-2) | 43.7 MVAr (28.1 at b2 + 15.6 at b4), 13 310 $ | 33.0 MVAr at b5, 9 898 $ (one pass) |
| V min with VAr | ≥ 0.95 | 0.973 (b2) |
| AC losses | 13.925 MW | 14.32 MW |
| Zhang 2012 AC plan | 180 M$ of lines, no VAr | 110 M$ of lines + 33 MVAr |

gtopt places all VAr at one bus: it is linear in MVAr with no fixed
cost per site, while the paper's GA has a fixed cost per VAr source.

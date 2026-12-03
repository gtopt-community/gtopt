# ldf_recon33bw — Baran & Wu 33-bus loss-minimum reconfiguration

The 33-bus, 12.66 kV feeder of Baran & Wu (*IEEE Trans. Power
Delivery* 4(2), 1989, doi:10.1109/61.25627) as a gtopt LinDistFlow MIP:
all 37 branches are `switchable`, `model_options.ldf_radiality` keeps
the network a spanning tree rooted at the substation, and the
substation energy is priced at 1000 $/MWh with fixed loads, so the
objective is 1000 × (load + losses) for one 1-hour block.  Losses are
`r(P² + Q²)/V²` at nominal voltage: the P part with the `piecewise` loss
mode, the Q part with `ldf_q_loss_segments` (16 segments each here).

The MIP opens branches 7, 9, 14, 32 and 37, the published loss-minimum
configuration (139.55 kW exact AC losses, 0.9378 p.u. minimum voltage;
global optimum of Jabr, Singh & Pal, *IEEE Trans. Power Syst.* 27(2),
2012, doi:10.1109/TPWRS.2011.2180406).  gtopt reports the LinDistFlow
loss estimate in the objective (supply minus the 3715 kW load), a few
per cent below the exact AC value: LinDistFlow divides by the nominal
voltage instead of the actual one (objective 3851.63 $: 3715 kW load +
136.63 kW LinDistFlow losses).  `output/` is the golden checked by the
e2e test (switch status and objective), written with HiGHS 1.16; CPLEX
22.1 reaches the same objective and switches.

Data: MATPOWER `case33bw` (MATPOWER 8.0, BSD-3-Clause,
<https://github.com/MATPOWER/matpower/blob/8.0/data/case33bw.m>).
Rebuild and score against the exact AC power flow with

```bash
python -m mpdist2gtopt build case33bw -o ldf_recon33bw.json \
  --ac-check off --loss-segments 16 --q-loss-segments 16 --threads 0
GTOPT_BIN=<build>/standalone/gtopt python -m mpdist2gtopt run case33bw \
  --solver highs --work /tmp/recon33
```

See `docs/methods/distribution-expansion.md`, *Literature reproduction*.

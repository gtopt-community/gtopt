# ldf_vad3 — LinDistFlow reconfiguration, replacement and capacitors

A hand-made 12.47 kV, 4-bus feeder (source `s`, buses `a`, `b`, `c`)
whose peak load (4.5 MW, about 2.5 MVAr) cannot be served inside the
0.95–1.05 p.u. band by the existing network.  It exercises the Phase 3
LinDistFlow elements together, as a MIP:

- `l_bc` and `l_ac` are `switchable`; `model_options.ldf_radiality`
  keeps the feeder radial (exactly one of the two ties closes);
- `l_ab_rc` (a heavier conductor) and `l_sa_reg` (a line regulator with
  17 discrete tap positions, `tap_steps = 16`) are replacement
  alternatives (`replaces`) of `l_ab` and `l_sa`;
- `cap_c` is a switched capacitor bank candidate (`capacitor_array`,
  0.3 MVAr steps) at the far bus.

The annual costs are illustrative (not VAD data).  `output/` holds the
golden solution checked by the e2e test:

```bash
gtopt cases/ldf_vad3/ldf_vad3.json -d out
```

# vad_synth31 — VAD sizing LP on a synthetic 31-bus feeder

Small end-to-end case of the VAD (valor agregado de distribución)
sizing study of `opendss2gtopt --study vad`
([distribution expansion](../../docs/methods/distribution-expansion.md#vad-área-típica-demo-ieee-34-and-ieee-123)):
the random radial 12.47 kV feeder of
`opendss2gtopt.feeders.synthetic_feeder_dss(31)` (fully synthetic, no
third-party data), LinDistFlow, 24 hourly blocks of the peak day,
demand grown ×1.5 and hard, NTD band 0.94-1.06 p.u., one 6 % rate,
energy and losses at the PNP, the public unit costs of
`opendss2gtopt/data/vad_params.json`.  Candidates: a parallel circuit
on every section, two line regulators, three switched capacitor banks,
the substation transformer modules and a BESS at the feeder end.  The
modules are continuous (LP).

## How it was built

```bash
python -c "from opendss2gtopt.feeders import synthetic_feeder_dss as s; \
  open('synth31.dss', 'w').write(s(31))"
opendss2gtopt -i synth31.dss -o out --name vad_synth31 \
  --network-model lindistflow --time-mode daily --study vad \
  --serve-all-demand --capacitors 3 --regulators 2
```

then `options.output_directory = "output"`, `output_format = "csv"`.
`scripts/opendss2gtopt/tests/test_vad_synth31_case.py` regenerates the
case and checks that it equals this copy.

## What the e2e test checks (`expected.json`, HiGHS 1.16 goldens)

- objective 21,432.61 USD per peak day (annuities and COyM per day,
  energy and losses at the PNP), rtol 1e-6;
- the six candidates with the largest annual cost: built fraction
  (`Line/expmod_sol`) and their annuity + fixed O&M
  (`Line/capacost_sol`); two candidates the LP leaves unbuilt;
- substation import (`Generator/generation_sol`, sum of the 24 blocks);
- loss-price structure: far bus `n29` over the substation bus
  (`Bus/balance_dual` ratio 1.0084).

HiGHS and CPLEX give the same objective and the same primal plan.  Solve
time: about 4 s (HiGHS, one thread).

# eulv116_ldf — reduced IEEE European LV Test Feeder, phase-decoupled LinDistFlow

The 116-bus reduced model of the IEEE PES European Low Voltage Test
Feeder as a gtopt LinDistFlow case.  It has 115 line sections and 55
single-phase loads at 416 V, fed from 11 kV through a 0.8 MVA Dyn
transformer.  The case has three blocks, at the feeder's reference minutes
1 (00:01), 566 (09:26, on peak) and 1440 (24:00), with the 1-minute load
shapes at those minutes.  `output/` is the HiGHS golden (status, objective,
`Bus/vsq_sol`).

## Data and attribution

- M. A. Khan, B. Hayes, "A Reduced Electrically-Equivalent Model of the
  IEEE European Low Voltage Test Feeder", IEEE DataPort,
  doi:[10.21227/0d2n-j565](https://doi.org/10.21227/0d2n-j565), CC BY 4.0.
  File `Modified_116_LV_CSV.zip`, SHA-256
  `0495462e3c096e1f063bcc9f90f073033c43f9c4ebd3af195b756845747a6b46`.
- The data derive from the IEEE PES European Low Voltage Test Feeder
  (IEEE PES Distribution System Analysis Subcommittee, Test Feeder
  Working Group, <https://cmte.ieee.org/pes-testfeeders/resources/>).
- Changes made: the CSV/xlsx tables were converted by
  `opendss2gtopt.csv_feeder` into an OpenDSS script, then by
  `opendss2gtopt.phase_split` into one decoupled network per phase.  Each
  load gets the shape value at the block's minute.  No original file is
  committed.

## Rebuild

```bash
cd scripts
python -m opendss2gtopt.bench_eulv build -i <dir>/Modified_116_LV_CSV \
  -o ../cases/eulv116_ldf --name eulv116_ldf          # --phase-model per-phase
python -m opendss2gtopt.bench_eulv reference -i <dir>/Modified_116_LV_CSV \
  -o ../cases/eulv116_ldf/reference_opendss.csv       # needs opendssdirect.py
gtopt ../cases/eulv116_ldf/eulv116_ldf.json -d /tmp/eulv --solver highs
python -m opendss2gtopt.bench_eulv compare --reference \
  ../cases/eulv116_ldf/reference_opendss.csv \
  --case ../cases/eulv116_ldf/eulv116_ldf.json --out /tmp/eulv
```

## Validation (HiGHS 1.16.1, gtopt v1.4.0-110-gfaf2fc028e)

The reference is `reference_opendss.csv`.  It holds the OpenDSS
(DSS C-API 0.14.5) unbalanced phase-coordinate power flow of the same
feeder, as the phase-to-neutral voltage of each load's phase.

1. **The adapter reproduces the official model.**  The 906-bus original
   feeder was run two ways in OpenDSS: from the OpenDSS distribution's
   own `LVTestCase` scripts, and from the script that
   `opendss2gtopt.csv_feeder` writes from the CSV tables.  The two agree
   within 5e-8 p.u. at the three minutes.
2. **The reduced model is equivalent to the full feeder**, which is the
   paper's claim.  Load voltages of the 116-bus and the 906-bus OpenDSS
   runs agree within 1.8e-6 p.u. at the three minutes, and within
   1e-5 p.u. over 24 hourly-mean blocks.
3. **gtopt against OpenDSS** (max \|ΔV\| over the 55 loads, p.u.):

   | minute | OpenDSS V range | per-phase LDF | per-phase AC check | balanced LDF |
   |---|---|---|---|---|
   | 1 | 1.0487–1.0497 | 0.0006 | 0.0006 | 0.0004 |
   | 566 | 0.9927–1.0601 | 0.0200 | 0.0199 | 0.0381 |
   | 1440 | 1.0450–1.0489 | 0.0023 | 0.0023 | 0.0021 |

   Over the 24 hourly-mean blocks, the per-phase model's error stays
   within 0.0102 p.u.  The full 906-bus feeder through gtopt gives the
   same errors as the 116-bus case (0.0199 p.u. at minute 566).

### Why the errors differ (model, not gtopt)

- **AC check ≈ LinDistFlow.**  The AC check (`ldf_ac_check = report`)
  is gtopt's AC power flow of the same single-phase network.  It differs
  from the LinDistFlow voltages by at most 1.0e-4 p.u., so the
  linearisation is not the error.
- **The error is the phase coupling.**  The phase-decoupled model drops
  the mutual impedance `Zm = (Z0 − Z1)/3` between the phase conductors,
  and with it the neutral-shift voltage rise on the lightly loaded
  phases.  At the minute-566 peak OpenDSS shows phases up to
  1.0601 p.u., above the 1.05 p.u. source.  The per-phase model uses the
  self impedance `(2 Z1 + Z0)/3`, which is exact for one loaded phase and
  conservative otherwise.  So it is conservative on the loaded phases:
  its minimum voltage is 0.9868 p.u. against 0.9927 p.u. in OpenDSS.
- **The balanced equivalent is optimistic.**  It spreads every
  single-phase load over three phases, so its minimum voltage at minute
  566 is 1.0274 p.u., while the true minimum is 0.9927 p.u.
- **The coupled three-phase LinDistFlow closes the gap.**
  `ldf_phase_model = coupled` adds the mutual
  impedance to the drop rows; see `cases/eulv116_ldf3ph` and
  an internal design note.

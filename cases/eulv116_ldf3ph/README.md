# eulv116_ldf3ph — reduced IEEE European LV Test Feeder, coupled three-phase LinDistFlow

The 116-bus reduced model of the IEEE PES European Low Voltage Test
Feeder (as in `cases/eulv116_ldf`) under gtopt's three-phase
LinDistFlow (`model_options.ldf_phase_model = "coupled"`).  It is the per-phase network of `eulv116_ldf` plus, on
every phase line, its row of the line code's 3×3 impedance matrix
(`Line.ldf_phase`, `ldf_mutual_lines`, `ldf_mutual_resistance`,
`ldf_mutual_reactance`): the mutual impedance `Zm = (Z0 − Z1)/3` that
carries the neutral shift.  Three blocks at the feeder's reference
minutes 1, 566 (on peak) and 1440.  The AC check is off: it is a
per-phase power flow without the mutual terms.

The test is `eulv116_ldf3ph_vs_opendss` (`check_opendss.py`): gtopt's
load-phase voltages against `reference_opendss.csv`, max |ΔV| ≤
2e-3 p.u. at every block.  There is no `output/` golden: the OpenDSS
reference is the check.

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
  `opendss2gtopt.phase_split` (`coupled=True`) into the per-phase
  network with the mutual impedances.  No original file is committed.

## Rebuild

```bash
cd scripts
python -m opendss2gtopt.bench_eulv build -i <dir>/Modified_116_LV_CSV \
  -o ../cases/eulv116_ldf3ph --name eulv116_ldf3ph \
  --phase-model coupled --no-ac-check
python -m opendss2gtopt.bench_eulv reference -i <dir>/Modified_116_LV_CSV \
  -o ../cases/eulv116_ldf3ph/reference_opendss.csv   # needs opendssdirect.py
python ../cases/eulv116_ldf3ph/check_opendss.py --gtopt <build>/standalone/gtopt
```

## Expected accuracy

Max |ΔV| over the 55 load phases against OpenDSS (DSS C-API 0.14.5),
p.u.  The coupled column is the closed-form evaluation of the same
rows on this JSON (radial feeder, fixed loads, series P losses fed
back as gtopt's loss model does), which reproduces the per-phase
column of `eulv116_ldf` (0.0199 vs gtopt's 0.0200):

| minute | OpenDSS V range | per-phase (decoupled) | coupled (expected) |
|---|---|---|---|
| 1 | 1.0487–1.0497 | 0.0006 | 0.0001 |
| 566 | 0.9927–1.0601 | 0.0200 | 0.0007 |
| 1440 | 1.0450–1.0489 | 0.0023 | 0.0004 |

Without the series losses the coupled rows give 0.0015 at minute 566.

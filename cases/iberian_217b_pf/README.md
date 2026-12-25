# iberian_217b_pf: Iberian 217-bus PowerWorld base case (power-flow check)

Source: M. Aghahassani, P. Ledesma, E. D. Castronuovo, F. Arredondo,
"Iberian Peninsula power system data with static and dynamic
constraints", IEEE DataPort, 2022, DOI
[10.21227/jmrt-dh93](https://doi.org/10.21227/jmrt-dh93), CC BY 4.0.
The network is derived from the Bialek European model: Q. Zhou,
J. W. Bialek, "Approximate model of European interconnected system as a
benchmark system to study effects of cross-border trades", IEEE Trans.
Power Syst. 20(2):782-788, 2005, DOI
[10.1109/TPWRS.2005.846178](https://doi.org/10.1109/TPWRS.2005.846178).
Paper of the dataset: IEEE Access 10:70562-70571 (2022), DOI
[10.1109/ACCESS.2022.3187403](https://doi.org/10.1109/ACCESS.2022.3187403).

| File of the dataset | SHA-256 |
|---------------------|---------|
| `Supplementary materials.zip` | `fdfaa59bcef713f61f2293055434289fa50367a0c5c0f73da0ad06c9e5fcf15c` |
| `power system data.xlsx` (in the zip) | `80bb27199e4b95dcfe219458b57a5b6f2c0801fc70ba5d891486a9d90ade45fb` |

Only the derived gtopt planning is stored here, not the workbook.

## How it was made

```bash
pwxlsx2gtopt "power system data.xlsx" --name iberian_217b_pf \
  --operating-point powerworld --reference --ac-check report \
  --no-case-credential -o cases/iberian_217b_pf
gtopt cases/iberian_217b_pf/iberian_217b_pf.json --solver highs
pwxlsx2gtopt "power system data.xlsx" --operating-point powerworld \
  --compare <gtopt output dir>
```

Changes made to the data:

- The solved PowerWorld report (sheet "Power Flows", the 1,494-bus
  European model) gives every record bus its injection: generation −
  load − the flows to buses outside the 216 record buses.  They are
  fixed units / demands (`pf_g<n>`, `pf_d<n>`); bus 199 (largest
  injection) carries a ±50 MW slack unit with `reference_theta` = its
  PowerWorld angle.
- Lines 39-531 and 101-531 are in the line records but not in the
  report (the authors rewired the French ties): they are dropped.
- The workbook has 216 record buses (bus 211 is absent), R = 0 and
  B = 0 on every line, V = 1.0 p.u. at every bus and no reactive data:
  the PowerWorld base case is a lossless DC solution.

## Result (HiGHS)

gtopt reproduces the PowerWorld angles to 0.0058 deg (bus 83) and the
line flows to 0.0194 MW (l144_104_1); the independent DC power flow of
`pwxlsx2gtopt --reference` gives the same deviations.  `powerworld_*.csv`
hold the PowerWorld reference values (angles [deg], flows [MW]).

The AC check (`ac_check: report`) does not converge, and must not: the
base case has 113.7 deg across line 162-151 and 52.8 deg across
205-207, beyond what an AC solution of these reactances can carry
(an independent pandapower Newton converges only up to ~75 % of the
loading, with 140 deg angle spread and V_min 0.846 p.u.).
The AC power-flow golden of the catalog is therefore not possible with
these data; the DC golden is.

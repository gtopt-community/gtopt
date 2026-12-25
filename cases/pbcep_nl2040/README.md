# pbcep_nl2040: stylised Netherlands 2040 expansion with UC and reserves

Source: D. A. Tejada-Arango and G. Morales-España, "Power-Based
Generation Expansion Planning Data", IEEE DataPort, DOI
[10.21227/rekw-2362](https://doi.org/10.21227/rekw-2362), CC BY 4.0
(`PB-CEP_NL-2040-GCA.xlsx`, SHA-256
`3c5b6d4905525dd1bea5f9b1fb5744c6f04d011bad2627d309c1dddca4ea7943`).
Paper: *IEEE Trans. Power Syst.* 35(3):2390–2400, 2020
([arXiv:1902.07779](https://arxiv.org/abs/1902.07779)).

Region: stylised Netherlands target year 2040 (based on ENTSO-E TYNDP
2018), four representative weeks of 168 h.

## How it was made

```bash
pbcep2gtopt PB-CEP_NL-2040-GCA.xlsx --name pbcep_nl2040 \
  -o cases/pbcep_nl2040
```

Changes made to the data:

- Four scenarios (`sc01`..`sc04`, k-medoids week weights 26/52, 7/52,
  9/52, 10/52) × 168 hourly blocks (`DemIG`).  Each scenario is an
  independent cyclic week for storage (`efin = eini = 0`).
- `LightOil_Type1.OMVarCost` is stored as text (`'1.1'`) in the
  workbook; it is parsed as 1.1 \$/MWh.
- The border buses (`BE`, `DE`, `DKw`, `GB`, `NOs`) carry the fixed net
  interchange of `DemIG`.  Its columns are demands: positive hours are
  exports from NL (`exp_<bus>` demands), negative hours are imports
  (`imp_<bus>` generators).  A border whose sign changes has both.  The 2.5 % up/down secondary reserve applies to the Dutch
  load (`d_NL`), evaluated per scenario via `urreq_planes` /
  `drreq_planes` (`demand_coef = 0.025`, `demand_load_factor = 1`).
- Per-scenario Dutch load uses `Demand.capacity` + 3-D `DemandProfile`
  (`Demand.fcost = 0`, `DemandProfile.scost = pENSCost` = 10,000 \$/MWh).
- Wind onshore/offshore and Solar PV (`Pw.*` in p.u.) keep their
  installed capacities (7,400 / 23,433 / 46,000 MW) with free
  curtailment (`pRESCurtCost = 0`); `OtherRES` and `OtherNonRES` are
  firm at `MaxProd × ConstCapFact`.
- CO₂ price = 126 \$/tCO₂; `CHP_Type2` and `CCGT_Type4` are the CCS
  variants (`CO2EmissFact = 5.7 kg/GJ` vs 57 kg/GJ).
  The CO₂ of the no-load heat is priced in `Commitment.noload_cost`.
- `solver_options.mip_gap = 0.01` was added to the converted JSON.

## Result

- Tight-gap CPLEX 22.1 reference (gap 1e-4): **68,439,382.51 \$** per
  representative week (thermal expansion 12.00 M\$, storage expansion
  10.44 M\$, operation + CO₂ 46.00 M\$).
- The committed JSON sets `solver_options.mip_gap = 0.01`; at a 1 % gap
  CPLEX reaches 68,678,486.28 \$ and HiGHS 1.16.1 68,575,791 \$.
- Paper Table VI, stage 1.  The case uses gtopt's energy-based UC, so
  the EB column is the one to compare; PB is the power-based model:

  | \[M\$\] | gtopt | EB | PB |
  |---|---|---|---|
  | Total | 68.44 | 73.18 | 68.14 |
  | Thermal investment | 12.00 | 13.79 | 13.43 |
  | Storage investment | 10.44 | 13.47 | 10.53 |
  | Operation | 46.00 | 45.92 | 44.18 |

- gtopt is 6.5 % below EB.  Two differences are known: one commitment
  status per plant over all its modules, instead of integer unit counts
  (eq. 6), and no 5-min ramp and storage limits on the reserve (eqs.
  24-29).  Their separate effect on this case was not measured, so the
  agreement with the PB total is not a validation.
- The committed JSON predates the per-unit commitment of `pbcep2gtopt`.
  The current converter gives 65.0 M\$ (1 % gap), 11 % below EB; the case
  stays as it is until that gap is explained.
- Until 2026-12-23 the case had the border sign inverted and its minority
  hours clipped, and did not price the no-load CO₂: 101,309,485.67 \$.
  The no-load CO₂ alone gives 101.38 M\$; the border fix gives the rest.

Registered as the slow case `e2e_pbcep_nl2040_{solve,check}`
(`GTOPT_SLOW_TESTS=ON`), which checks the objective within 1.2 % plus
unserved-load (≤ 10 MW) and zero-reserve-shortage bounds in
`expected.json` (no CSV golden is pinned because near-tie expansion
plans vary with the solver and thread determinism).

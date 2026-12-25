# dc_freq_reserve_abilene: islanded AI data-center microgrid frequency reserve

Source: M. S. Taha and Y. A.-R. I. Mohamed (University of Alberta),
"Deliverable Frequency Reserve in Islanded AI Data Center Microgrids",
IEEE Transactions on Smart Grid (2026); reproducibility package, IEEE
DataPort, DOI [10.21227/sfpe-q376](https://doi.org/10.21227/sfpe-q376)
(code MIT License; data CC BY 4.0; see the archive's `CITATION.cff` and
`documentation/reference_and_dataset_provenance.md`).

Region: 25-MW-class islanded AI data-center campus microgrid at
**Abilene, Texas, United States** (32.45 N, -99.73 W), 6-bus 13.8-kV
radial feeder, Wednesday 2025-08-06 (day 2 of the 2025-08-04 ERA5
holdout week, hot-weather mechanical-chiller regime), 24 hourly blocks.

Third-party inputs redistributed inside the source archive and credited
here:

- ERA5 reanalysis via Open-Meteo (CC BY 4.0): *Contains modified
  Copernicus Climate Change Service information* (Hersbach et al.,
  2020, doi:10.1002/qj.3803).
- Measured 8-GPU H100/B200 telemetry (session 1: B200 image-generation
  diffusion), derived by the DataPort authors from A. A. Elsayed,
  A. A. Al-Obaidi and H. E. Z. Farag, *High-resolution AI Data Center
  Training Workloads Dataset*, v1, [doi:10.6084/m9.figshare.31654879.v1][gpu],
  CC BY 4.0.

[gpu]: https://doi.org/10.6084/m9.figshare.31654879.v1

## How it was made

```bash
dcfreq2gtopt DataPort_Deliverable_Frequency_Reserve_AI_DC_Microgrids.zip \
  --name dc_freq_reserve_abilene --site Abilene \
  --week-start 2025-08-04 --day-idx 2 -o cases/dc_freq_reserve_abilene
gtopt cases/dc_freq_reserve_abilene/dc_freq_reserve_abilene.json \
  --solver highs --mip-gap 0.001 --write-out all
```

Changes made to the data:

- The archive's `simulation/` code and `manuscript/` / PDF files are
  **not** redistributed or executed; only `data/*.json` and `data/*.csv`
  are read by `dcfreq2gtopt` (see `docs/scripts/dcfreq2gtopt.md`).
- 4 × 25-MW LM2500 aeroderivative turbines become `Generator` +
  `Commitment` with a 4-segment convex piecewise-linear heat-rate curve
  (`Fuel` natural gas at 4.50 \$/MMBtu), 227.70 \$/h no-load cost and
  1200 \$ start-up cost; commitment-dependent inertia (`H = 3.5 s`) is
  linked through `InertiaZone` / `InertiaProvision`.
- ERA5 wind (35 MW) and solar (40 MW) feed `GeneratorProfile`s; measured
  GPU power shapes the 38-MW elastic training `Demand` (30 % floor,
  65 \$/MWh deferral cost); ambient-temperature two-path cooling COP
  sets the cooling `Demand`.
- 25-MW / 100-MWh grid-forming BESS uses native deliverability
  (`reserve_sustain_hours = 0.25`, 96 %/96 % efficiencies, zero
  self-discharge, 20 \$/MWh discharge degradation).
- Two `ReserveZone`s co-optimise N-1 energy (`C + 5 MW`, gas headroom +
  BESS) and fast frequency response (`rz_fast_ffr`: 9 affine planes in
  `(I_pre, C)` from the swing-equation nadir screen at `f_min = 59.35 Hz`
  plus a 1.5 MW filtered-relay margin, supplied by the BESS and 1.25
  MW/unit 2.5-s gas governor slew credit).  The archive's sub-second
  Radau/EMT dynamics, M/M/1 queue SLA and thermal-buffer ODE are outside
  the hourly scheduling model.

## Result (HiGHS 1.16.1, 0.1 % MIP gap)

- Optimal in ~4.0 s: objective **78,217.70 \$**/day, zero unserved load
  and zero reserve shortage; CPLEX 22.1 (`--mip-gap 0.0001`, ~0.3 s)
  confirms 78,217.70 \$ to 13 significant digits.
- All 4 turbines stay committed at ~18.96 MW each in hour 1; the GFM
  BESS supplies the entire ~20.14 MW fast-FFR requirement.  Without
  `rz_fast_ffr` (`--no-frequency-reserve`), the day costs 74,358.70 \$:
  frequency security adds **+3,859.00 \$/day (+5.2 %)**.
- The original authors do not endorse this adaptation.

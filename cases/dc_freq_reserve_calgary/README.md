# dc_freq_reserve_calgary: islanded AI data-center microgrid frequency reserve

Source: M. S. Taha and Y. A.-R. I. Mohamed (University of Alberta),
"Deliverable Frequency Reserve in Islanded AI Data Center Microgrids",
IEEE Transactions on Smart Grid (2026); reproducibility package, IEEE
DataPort, DOI [10.21227/sfpe-q376](https://doi.org/10.21227/sfpe-q376)
(code MIT License; data CC BY 4.0; see the archive's `CITATION.cff` and
`documentation/reference_and_dataset_provenance.md`).

Region: 25-MW-class islanded AI data-center campus microgrid at
**Calgary, Alberta, Canada** (51.05 N, -114.07 W), 6-bus 13.8-kV radial
feeder, Monday 2025-01-20 (day 0 of the 2025-01-20 ERA5 holdout week,
winter dry-cooler economizer regime), 24 hourly blocks.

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
  --name dc_freq_reserve_calgary --site Calgary \
  --week-start 2025-01-20 --day-idx 0 -o cases/dc_freq_reserve_calgary
gtopt cases/dc_freq_reserve_calgary/dc_freq_reserve_calgary.json \
  --solver highs --mip-gap 0.001 --write-out all
```

Changes made to the data:

- Same model and mapping as `cases/dc_freq_reserve_abilene/README.md`
  (6-bus 13.8-kV DC-Kirchhoff feeder, 4 × 25-MW LM2500 convex PWL UC +
  `InertiaZone`, ERA5 wind/solar `GeneratorProfile`s, GPU-shaped elastic
  training load, 25-MW / 100-MWh GFM BESS with native deliverability,
  N-1 energy + swing-equation FFR `ReserveZone`s).
- Sub-zero ambient temperatures activate the two-path cooling model's
  dry-cooler free-cooling economizer (`COP` ramping from 6.675 at 15 °C
  to 14.0 at ≤ 0 °C) and passive envelope heat loss (`R_env = 20 °C/MW`),
  lowering electrical cooling demand to ~6.5–8.3 MW.
- The archive's code and manuscript/PDF files are neither redistributed
  nor executed.

## Result (HiGHS 1.16.1, 0.1 % MIP gap)

- Optimal in ~4.7 s: objective **81,622.86 \$**/day, zero unserved load
  and zero reserve shortage.
- Exercises the winter economizer branch of the cooling model and
  low-wind / short-daylight ERA5 renewable profiles (2.8 MW average
  wind, 1.9 MW average solar) alongside the frequency-constrained UC MIP.
- The original authors do not endorse this adaptation.

# dcfreq2gtopt — Islanded AI data-center microgrid frequency reserve → gtopt

Converts the reproducibility archive of

> M. S. Taha and Y. A.-R. I. Mohamed, "Deliverable Frequency Reserve in
> Islanded AI Data Center Microgrids", *IEEE Transactions on Smart Grid*
> (2026). Data and code: IEEE DataPort
> [doi:10.21227/sfpe-q376](https://doi.org/10.21227/sfpe-q376)
> (code MIT; data CC BY 4.0).

into a 6-bus 13.8-kV islanded microgrid gtopt case with synchronous unit
commitment, N-1 energy reserve, commitment- and contingency-dependent
fast-frequency-response (FFR) reserve, synchronous inertia and native
grid-forming BESS deliverability.

The reader opens the DataPort `.zip` (or an extracted directory) in
memory and reads **only** `data/*.json` and `data/*.csv`.  It never
extracts the manuscript/supplement PDFs or `manuscript/` sources, and
never executes any code from the archive.

## Quick start

```bash
dcfreq2gtopt DataPort_Deliverable_Frequency_Reserve_AI_DC_Microgrids.zip \
  --site Abilene --week-start 2025-08-04 --day-idx 2 -o ~/tmp/dc_abilene/
dcfreq2gtopt DataPort_Deliverable_Frequency_Reserve_AI_DC_Microgrids.zip \
  --site Calgary --week-start 2025-01-20 --day-idx 0 -o ~/tmp/dc_calgary/

gtopt ~/tmp/dc_abilene/dc_freq_reserve_campus.json --solver highs --mip-gap 0.001
```

`python -m dcfreq2gtopt …` works too (from `scripts/`).  Uses only the
Python standard library plus `gtopt_shared`.

### Options

| Option | Default | Meaning |
|--------|---------|---------|
| `--name NAME` | `dc_freq_reserve_campus` | case name |
| `-o, --output-dir DIR` | `.` | output directory |
| `--site SITE` | `Abilene` | ERA5 site (`Abilene`, Texas, US; `Calgary`, Alberta, CA) |
| `--week-start YYYY-MM-DD` | first of site | UTC week start (2025 holdout or 2026 sequential) |
| `--day-idx N` | `0` | 0-based day within the week |
| `--hours T` | `24` | scheduling hours from that day (1..168) |
| `--profile {conservative,nominal}` | `conservative` | `conservative`: H = 3.5 s, slew = 0.5 MW/s, D = 0.30 pu/Hz, FFR delay = 50 ms; `nominal`: H = 5.0 s, slew = 2.0 MW/s, D = 1.25 pu/Hz, delay = 0 ms |
| `--gpu-session S` | `1` | measured 8-GPU session `1..32`, or `0` for the all-session mean |
| `--no-frequency-reserve` | off | omit the swing-FFR `ReserveZone` (keep N-1 energy reserve only) |
| `--f-min-hz HZ` | `59.35` | post-trip frequency nadir floor [Hz] |
| `--relay-margin-mw MW` | `1.5` | FFR margin above the algebraic swing screen for filtered-relay pickup |
| `--losses {tangent,piecewise,none}` | `tangent` | feeder loss model (`tangent_signed_flow`, binary PWL, or lossless) |
| `--contingency-mode {off,report,preventive}` | `off` | gtopt LODF branch-outage screening |
| `--demand-fail-cost COST` | `5000` | critical-load VOLL and reserve-shortage penalty [$/MWh] |
| `--scale-objective FACTOR` | `1000` | objective scaling |
| `--author NAME`, `--case-sign-key PATH` | `git config user.name`, unsigned | case credential `gtopt_case.cred.json`: its author, and the minisign secret key that signs it (`gtopt-case keygen`; never commit the key) |
| `--no-case-credential` | off | do not write `gtopt_case.cred.json` |
| `-l, --log-level LEVEL` | `INFO` | logging verbosity |

## Source data and mapping

| Archive input / model | gtopt element |
|-----------------------|---------------|
| `network_models.py` 6-bus 13.8-kV radial feeder (R, X on 100 MVA, MVA ratings) | 6 `Bus` + 5 `Line` (`tmax_ab`/`tmax_ba`, DC-Kirchhoff) |
| `system_models.py` 4 × 25-MW LM2500 (`HR_full = 9.20` MMBtu/MWh, 22 % no-load, \$4.50/MMBtu, \$3.50/MWh VOM, 0.12 \$/MW²-h wear, \$1200 start-up, 5 MW min load, 48 MW/h economic ramp) | 4 `Generator` + `Commitment` + `Fuel` (`natural_gas`); convex 4-segment `pmax_segments` / `heat_rate_segments` with exact secant slopes of the part-load fuel curve, `noload_cost = 227.70 $/h`, `noload_fuel = 50.6` MMBtu/h |
| ERA5 `wind_speed_100m` (`era5_weather_loader.py` cubic curve, cut-in 3 m/s, rated 12 m/s, cut-out 25 m/s, availability clip [0.05, 0.95]) | `wind_campus` (35 MW) + `GeneratorProfile` (`scost = 5 $/MWh`) |
| ERA5 `shortwave_radiation` (`clip(GHI/1000 × 0.85, 0, 1)`) | `solar_campus` (40 MW) + `GeneratorProfile` (`scost = 5 $/MWh`) |
| `battery_models.py` 25 MW / 100 MWh GFM LFP BESS (SOC 15–90 MWh, initial/final 55 MWh, η = 0.96/0.96, \$20/MWh discharge degradation, 0.25 h reserve sustain) | `Battery` `gfm_bess` (`reserve_sustain_hours = 0.25`, `annual_standing_loss = 0`) |
| Fixed IT 15 MW + M/M/1 inference 24 MW (4 MW idle floor) | `it_fixed` (forced) + `it_inference` (`lmin = 4`, `fcost = 5000`) on `inference_hall` |
| Elastic DDL training 38 MW × measured 8-GPU power / session p95 (30 % watchdog floor = 11.4 MW, \$65/MWh deferral cost) | `it_training` on `training_hall` |
| `cooling_models.py` two-path steady-state cooling `3.0 + max(0, P_IT + (T_a − 24)/20) / COP(T_a)` (mechanical chiller COP for T_a ≥ 15 °C, dry-cooler economizer up to 14 at T_a ≤ 0 °C) | `liquid_cooling` on `cooling_plant` (`lmin = 3`, `fcost = 5000`) |
| Campus auxiliaries 4 MW | `campus_auxiliary` (forced) on `auxiliaries` |
| Commitment-dependent synchronous inertia `I = Σ H_j S_j u_j` | `InertiaZone` `iz_campus` + 4 `InertiaProvision` (`provision_factor = H_j`) |
| N-1 largest turbine + 5 MW regulating margin, 0.25 h sustain | `ReserveZone` `rz_n1_energy` (`urreq_planes = [{alpha: 5, contingency_coef: 1}]`), gas headroom + BESS |
| `generator_models.py` `analytic_ufls_bess_threshold_mw` (swing-equation nadir screen) | `ReserveZone` `rz_fast_ffr` (`inertia_zone = iz_campus`, `inertia_term = commitment`, 9 affine `urreq_planes` in `(I_pre, C)`) + gas 2.5-s slew credit (`1.25` MW/unit conservative) + BESS (`urmax_response = 25`, `urmax_charge_response = 0`) |

### GPU telemetry aggregation

Each measured session in `gpu_telemetry_h100_b200_windows.csv` has three
12-s windows (starting at 60, 300 and 600 s; 601 samples at 20 ms).
Hour `h` of the day averages the 1.5-s sub-window `h // 3` (75 samples;
the last includes the endpoint) of window `WINDOW_STARTS_S[h % 3]`,
normalises by the session's `session_gpu_power_p95_w`, scales the 38-MW
training base and clips to `[11.4, 46.0]` MW.  `--gpu-session 0` averages
the normalised shapes across all 32 sessions.

### Frequency-reserve planes

`rz_fast_ffr` requires

```text
R_up >= max_k (alpha_k + inertia_coef_k * I_pre + contingency_coef_k * C)
```

where `I_pre = Σ H_j S_j u_j` [MW·s] is the pre-contingency synchronous
inertia and `C = max_j p_j` [MW] is the largest online turbine output.
Since one tripped LM2500 removes `H_j S_j = 87.5` MW·s regardless of its
loading, `I_post = I_pre − 87.5` MW·s, so tangents of the convex
swing-screen surface `R_b(C, I_post)` remain valid when written in
`I_pre`.  Verified over `C ∈ [5, 25]` MW and `n_on ∈ {2, 3, 4}`: the
max-of-planes never under-estimates the exact swing screen and stays
within 5 MW of it everywhere (conservative in the low-trip flat toe).

**Known conservatism: the FFR share of the BESS is held for 0.25 h.**
`Battery.reserve_sustain_hours` is one value per battery and applies to
the sum of its up provisions (`e − (T/ηd)·Σ r_up ≥ emin`), so the BESS's
`gfm_bess_fast_ffr` provision, which only has to last the
`FAST_RESERVE_WINDOW_S = 2.5` s swing window, is backed by the same
15-minute energy as the N-1 replacement reserve.  The extra energy held
is bounded: `Σ r_up ≤ 25` MW (the headroom row), so at most
`25 × 0.25 / 0.96 ≈ 6.5` MWh of the 75 MWh SOC window (15–90 MWh) is set
aside, whichever reserve it backs.  Removing it needs a per-provision
sustain time in gtopt's native BESS rows (not available in 1.5.0); the
converter does not approximate it.
The `swing_ffr_mw` unit tests reproduce the published `exp02` swing
estimates `22.147783` MW (H = 3.5 s, 50 ms) and `19.913493` MW (H = 5 s,
0 ms on the conservative slew/damping plant) to `1e-9` MW.

## Reference cases

| Case | Site / day | HiGHS 1.16.1 (0.1 % gap) | CPLEX 22.1 (1e-4 gap) |
|------|------------|--------------------------|------------------------|
| `cases/dc_freq_reserve_abilene` | Abilene, TX — 2025-08-06 (chiller regime) | **78,217.70 $** (~4.2 s) | 78,217.70 $ (~0.3 s) |
| `cases/dc_freq_reserve_calgary` | Calgary, AB — 2025-01-20 (economizer regime) | **81,622.86 $** (~4.7 s) | — |

Without `rz_fast_ffr` (`--no-frequency-reserve`), the Abilene day solves
to 74,358.70 $: frequency security adds **+$3,859.00/day (+5.2 %)**.

# plp2gtopt — PLP to GTOpt Converter

Converts a **PLP** (*Programación de Largo Plazo*) case directory into the GTOpt
JSON + Parquet
format, enabling legacy PLP hydro-thermal cases to be solved with the GTOpt
solver.

---

## Overview

PLP (*Programación de Largo Plazo*) is a widely used hydro-thermal scheduling
tool in Latin America.  Its input data is stored as a collection of
fixed-format `.dat` text files describing the power system topology, generator
parameters, demand curves, hydrology, and maintenance schedules.

`plp2gtopt` reads all standard PLP data files from a case directory and
produces:

- A **gtopt JSON file** (`<output-dir>/<output-dir-name>.json`) containing
  the complete system definition, simulation parameters, and solver
  options (`input_directory: "."`, results go to `<output-dir>/results`).
- **Parquet (or CSV) time-series files** organised in subdirectories under
  `<output-dir>/` (e.g. `Demand/lmax.parquet`, `Flow/discharge.parquet`).
- Run metadata in the same directory: `plp2gtopt_state.json` (every
  argument, replayable with `--from-state`), a `README.md`,
  `logs/conversion.log`, and solver parameter files under `solvers/`.

The output is ready to be solved directly with the `gtopt` binary, uploaded to
**gtopt\_guisrv** (browser GUI), or submitted to **gtopt\_websrv** (REST API).

### Who needs this tool?

- Engineers migrating existing PLP study cases to GTOpt.
- Teams that maintain PLP-format archives and want to benchmark or cross-validate
  results with GTOpt's LP/MIP solver.
- Automation pipelines that generate PLP `.dat` files and need a gtopt-compatible
  output.

---

## Installation

Install as part of the GTOpt scripts package from the repository root:

```bash
# Standard install (registers plp2gtopt on PATH)
pip install ./scripts

# Editable install with development dependencies
pip install -e "./scripts[dev]"
```

After installation the command is available on `$PATH`:

```bash
plp2gtopt --version
plp2gtopt --help
```

### Dependencies

| Package    | Purpose                        |
|------------|--------------------------------|
| `numpy`    | Numerical array processing     |
| `pandas`   | DataFrame I/O                  |
| `pyarrow`  | Parquet read/write             |

---

## Quick Start

```bash
# Default: reads ./input/, writes ./output/output.json + data files
plp2gtopt

# plp_NAME input -> gtopt_NAME output directory
plp2gtopt plp_case_2y

# Inspect the case (hydrologies, apertures) before converting
plp2gtopt --info plp_case_2y

# Explicit input and output directories
plp2gtopt -i plp_case_dir -o gtopt_case_dir

# Limit conversion to the first 5 stages
plp2gtopt -i input/ -s 5

# Two hydrology scenarios with 60/40 probability split
plp2gtopt -i input/ -y 1,2 -p 0.6,0.4

# Apply a 10% annual discount rate
plp2gtopt -i input/ -d 0.10

# Create a ZIP archive ready for gtopt_guisrv / gtopt_websrv
plp2gtopt -z -i plp_case -o my_case

# Verbose debug output
plp2gtopt -i input/ -l DEBUG
```

---

## CLI Options

`plp2gtopt --help` is the authoritative list.  The tables below group
every flag; defaults marked "gtopt" mean the key is not written and the
GTOpt solver applies its own default.  Most defaults can also be set in
the `[plp2gtopt]` section of `~/.gtopt.conf` (`--init-config` writes it).

### Input / output

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT_DIR` (positional), `-i, --input-dir DIR` | `input` | PLP case directory with the `.dat` files |
| `-o, --output-dir DIR` | `output`, or `gtopt_NAME` for an input `plp_NAME` | Output directory (JSON, data files, logs, state snapshot) |
| `-f, --output-file FILE` | `<output-dir>/<output-dir-name>.json` | Planning JSON path |
| `-F, --output-format FORMAT` | `parquet` | Data-file format: `parquet` or `csv` |
| `-I, --input-format FORMAT` | same as `-F` | `input_format` written to the planning options |
| `-c, --compression ALG` | `zstd` | Codec for the data files |
| `--compression-level N` | codec default | Codec level (e.g. 1–22 for zstd); 0 = codec default |
| `--layout {wide,long}` | `long` | Per-element Parquet layout: tidy `[<index cols>, uid, value]` (`long`) or one column per uid (`wide`, legacy) |
| `-z, --zip` | off | Also write `<output-dir>.zip` (see [ZIP Output](#zip-output--z----zip)) |
| `-E, --excel-output` | off | Write an igtopt Excel workbook instead of JSON + data files |
| `-x, --excel-file FILE` | `<output-file>.xlsx` | Workbook path for `-E` |
| `-n, --name NAME` | output JSON stem | System name in the JSON |
| `--case-version VERSION` | empty | Case version string (`--sys-version` is a deprecated alias) |
| `--write-out SPEC` | `sol,dual,rc:Generator,Line` | `options.write_out`: `sol`, `dual`, `rc`, `extras`, `all`, optionally `rc:Class,...` |
| `--from-state PATH` | — | Replay every argument of a previous run's `plp2gtopt_state.json`; flags given on the command line still win |

### Horizon, scenarios and apertures

| Flag | Default | Description |
|------|---------|-------------|
| `-s, --last-stage N` | all | Last stage to include |
| `-t, --last-time TIME` | all | Include stages up to this accumulated time: hours, or `1y`, `6m`, `1.5y` |
| `-g, --stages-phase SPEC` | from `--method` | Stage → phase map, 1-based: `1:4,5,6,...` (see [scripts guide](../scripts-guide.md#phase-layout---stages-phase)) |
| `-y, --hydrologies SPEC` | `all` | Hydrology selector, 1-based: `all`, `first`, `51`, `51,52,55-60`; indices of `plpidsim.dat` when present, else `plpaflce.dat` columns |
| `--first-scenario` | off | Same as `-y first` |
| `-p, --probability-factors P1[,P2,…]` | equal `1/N` | Scenario probabilities |
| `-a, --apertures SPEC` | `all` | Backward-pass apertures: `all` (from `plpidap2.dat`), `0` (none), `N` (first N), `1-5`, `1,2,3`; `--num-apertures` is a deprecated alias |
| `-A, --aperture-directory DIR` | `<output-dir>/apertures` when needed | Directory for aperture-only hydrology data |
| `--aperture-chunk-mode MODE` | gtopt (`per_scene`) | `per_scene`, `per_aperture` or `chunked` (`sddp_options.aperture_chunk_mode`) |
| `--aperture-chunk-size K` | auto | Apertures per task for `chunked`; as a bare mode selector it is deprecated (`-1` per scene, `1` per aperture) |
| `--inflow-model {ar1}` | off | Fit a per-central AR(1) inflow model on the `plpaflce.dat` ensemble and emit it as `Flow.inflow_model` |
| `--show-simulation` | off | Print the scenario / stage / phase / aperture structure after the conversion |
| `-d, --discount-rate RATE` | `0.0` | Annual discount rate (`0.10` = 10 %) |
| `-m, --management-factor F` | `0.0` | Demand reduction fraction in [0, 1): demand × (1 − F) |

### Planning method and SDDP options

| Flag | Default | Description |
|------|---------|-------------|
| `-M, --method METHOD` | `cascade` | `cascade` (4 levels, full topology at each), `cascade-reduced` (L1/L2 on reduced grids from `gtopt-net`), `sddp` (one phase per stage), `monolithic` (`mono` is a deprecated alias) |
| `--cut-sharing-mode MODE` | `multicut` (SDDP / cascade) | `multicut` (PLP-faithful, one future-cost column per scene), `none`, or `markov` (experimental; needs Markov data this tool does not write) |
| `--forward-sampling-mode MODE` | gtopt (`persistent`) | `persistent` or `resampled` |
| `--integer-cuts-mode MODE` | gtopt (`none`) | `none` or `strengthened` (one extra MIP solve per cut; MIP solver needed) |
| `--boundary-cuts-mode MODE` | `phi_expectation` when cut files exist | How the `plpplaem` / `plpplem` boundary cuts load: `noload`, `separated`, `combined`, `phi_expectation` |
| `--boundary-max-iterations N` | gtopt (0 = all) | Keep only cuts of the last N PLP iterations |
| `--cuts-govern-terminal` / `--no-...` | on | With `combined` cuts, drop the soft `efin` slack of cut-covered reservoirs so the cuts alone value the end volume |
| `--no-boundary-cuts` | off | Write no `boundary_cuts.csv` and no `FutureCost` |
| `--cut-sign-key KEY` | — | Minisign secret key (`gtopt-cuts keygen`): sign the `boundary_cuts.csv` manifest (status `imported`).  Without it the cuts are written `uncertified`, with a warning.  See [Cut auditing](../cut-auditing.md) |
| `--cut-validate TAIL_CASE` | — | Costly opt-in lower-bound check of the boundary cuts: solve the tail planning JSON at sampled reservoir states and refuse invalid cuts; with `--cut-sign-key` the status becomes `validated` |
| `--cut-format {text,parquet}` | `text` | `parquet` also writes `boundary_cuts.parquet` with the manifest and signature embedded and points the `FutureCost` at it |
| `--no-cut-manifest` | off | Do not write the `boundary_cuts.csv` audit manifest |
| `--terminal-volume-policy P` | `clamp` | End-of-horizon `efin` from PLP `VolFin`.  `clamp`: previous behaviour, but an `efin` above the last-stage `emax` is clamped (warning), and CFUE reservoirs without cuts that keep a hard `VolFin` are listed in a warning.  `plp`: PLP's rules — a CFUE reservoir no loaded cut covers gets no `efin` (PLP pins only non-CFUE reservoirs, `volfinem.f`), the `plpmanem` last-stage override applies with or without cuts, plus the clamp; use it for monolithic runs without cuts whose `VolFin` is unreachable (e.g. some CEN PLP cases).  `legacy`: the previous behaviour exactly |
| `--alias-file JSON` | — | `{old_name: new_name}` renames applied to the cut-file header |
| `--min-iterations N` | `3` | Minimum SDDP iterations before any stop test |
| `--convergence-confidence P` | `0.99` | Confidence level of the statistical stop test; `0` disables it |
| `--stationary-tol TOL` | gtopt | Relative gap change that counts as stationary |
| `--stationary-window N` | gtopt (`4`) | Look-back window of the stationary test |
| `--stationary-gap-ceiling G` | gtopt (`0.02`) | A stationary stop is refused while the relative gap is ≥ G; `1.0` disables |
| `--solver-invariant` | off | SDDP / cascade: barrier without crossover in forward and backward solves (reproducible across memory modes, slower) |
| `--cascade-l1-reduce-ratio R` / `--cascade-l2-reduce-ratio R` | `6` / `3` | `cascade-reduced`: K = max(buses // R, min buses) |
| `--cascade-l1-min-buses N` / `--cascade-l2-min-buses N` | `4` / `8` | Floor on K |
| `--cascade-l1-uplift-pct PCT` / `--cascade-l2-uplift-pct PCT` | `3.0` / `3.0` | Per-demand loss uplift on the reduced levels |
| `--cascade-l1-uplift-collision` / `--cascade-l2-uplift-collision` | `replace` | `replace`, `add` or `compound` an existing `lossfactor` |
| `--cascade-l1-aperture-ratio R` / `--cascade-l2-aperture-ratio R` | `4` / `2` | `num_apertures = max(apertures // R, 1)` |
| `--cascade-l1-distance` / `--cascade-l2-distance` | `reactance-shortest-path` / `ptdf` | Clustering metric: `reactance-shortest-path`, `zbus`, `ptdf` |
| `--cascade-disable-l1`, `--cascade-disable-l2` | off | Skip a reduced level |

### Network and line losses

| Flag | Default | Description |
|------|---------|-------------|
| `-b, --use-single-bus` / `--no-use-single-bus` | auto | Single bus when the case has no lines, multi-bus otherwise |
| `-k, --use-kirchhoff` / `--no-use-kirchhoff` | on | DC power-flow (KVL) constraints |
| `--kirchhoff-mode MODE` | `node_angle` | `node_angle` (B–θ, mirrors PLP) or `cycle_basis` (loop flows, no θ) |
| `--scale-theta FACTOR` | gtopt (auto) | Voltage-angle scale written to `model_options.scale_theta` |
| `-L, --use-line-losses` / `--no-use-line-losses` | gtopt (on) | Model line losses |
| `--line-losses-mode MODE` | `tangent_signed_flow` | Loss formulation; `piecewise_direct` replicates PLP but is **not arbitrage-safe** (see [Line losses](#line-losses-plpcnflidat)) |
| `--loss-tangents SPEC` | `8` | Pieces K per lossy line under `tangent_signed_flow`, **total** over the signed range: K = 8 (4 per direction); `double`, `tramos` or an integer K ≥ 2 |
| `--line-losses-pwl SHAPE` | `centered` | `model_options.line_losses_pwl` under `tangent_signed_flow`: `tangent`, `secant` or `centered` (old LP: `--line-losses-pwl tangent --loss-tangents double`) |
| `--single-tramo-segments K` | `8` | Pieces K of a lossy line with PLP `Num.Tramos = 1`, **total** like `--loss-tangents`: K = 8 (4 per direction).  Written as `loss_segments = K` under `tangent_signed_flow` and ⌈K/2⌉ under the per-direction modes (`piecewise`, `bidirectional`, `adaptive`); `1` = PLP's single secant; `piecewise_direct` always keeps 1 |
| `--loss-secant-segments S` | gtopt | Chord segments of the loss upper bracket on \|f\|, **per direction** (`model_options.loss_secant_segments`) |
| `--loss-cost-eps EPS` | gtopt (`0.1`) | $/MWh on the loss columns; `0` disables |
| `--lift-line-caps NAMES` | — | Widen `Line.loss_envelope` of the named lines: `L1:FACTOR,L2` (default factor 2.0) |
| `--line-override SPEC` | — | Replace `plpcnfli.dat` data of a line (repeatable): `NAME:tmax=400,x=14.2` or a CSV with `name` + any of `tmax`, `tmax_ab`, `tmax_ba`, `x`, `r`, `voltage`; see [Network data repairs](#network-data-repairs) |
| `--trafo-rating-repair MODE` | `off` | `raise`: lift the rating of transformers whose `X/V²·tmax` is below `--trafo-xpu-min` (default 0.05 p.u.) to `--trafo-xpu-target / (X/V²)` (default 0.10 p.u.) |
| `--plp-legacy` | off | PLP-parity bundle: `method=sddp`, `line_losses_mode=piecewise_direct`, explicit `use_line_losses=true`, `pasada_mode=flow-turbine`; explicit flags still win |

### Costs, demand and reserves

| Flag | Default | Description |
|------|---------|-------------|
| `--demand-fail-cost COST` | see [Demand](#demand-plpdemdat-plpcoscedat) | Global `model_options.demand_fail_cost`; when unset it is written as `0` and every real demand carries its own `fcost` |
| `--falla-segments {first,all,split}` | `first` | PLP failure tiers (see [Failure tiers](#failure-tiers---falla-segments)) |
| `--reserve-fail-cost COST` | not set | Reserve shortfall penalty, $/MWh |
| `--state-fail-cost COST` | `1000.0` | State-variable violation penalty (`model_options.state_violation_cost`) |
| `--scale-objective FACTOR` | `1000` | Objective scaling factor, written verbatim for every method (PLP's `ScaleObj`; `1` turns it off) |

### Hydro and storage

| Flag | Default | Description |
|------|---------|-------------|
| `--pasada-mode {auto,hydro,flow-turbine,profile}` | `auto` | Run-of-river centrals: per-central (`auto`: solar/wind look-alikes → profile, hydro → flow + turbine), full topology, flow + turbine, or profiles |
| `--tech-detect` / `--no-tech-detect` | on | Detect technology from central names (`_FV` → solar, `_EO` → wind, …) |
| `--tech-overrides SPEC` | — | `name:type` pairs, or a `.json` / `.csv` file |
| `--mance-split {off,auto,xlsm}` | `off` | Move `plpmance.dat` maintenance derates into `Generator.outage_fraction` (`f = 1 − Pmax/Pnom`, `pmax`/`pmin` back at the nominal unit). `auto`: thermal centrals, stage-uniform `Pmax < Pnom`, leading / trailing zero runs (entry / retirement) and all-zero centrals excluded. `xlsm`: the same rule on the centrals listed in the workbook's `Mant.Mayor…` (or `MantCEN`) sheet. Pair with `model_options.outage_reserve_mode` |
| `--mance-xlsm FILE` | — | PLP input workbook for `--mance-split xlsm` |
| `--pmin-clamp {clamp,raw}` (alias `--hydro-pmin`) | `clamp` | PLP has no unit commitment, so a PLP `Pmin` is an always-on `Generator.pmin` on purpose (hydro: minimum downstream / ecological flow; thermal: forced minimum consumption, e.g. inflexible / take-or-pay gas). `clamp` caps it per block at the available `Pmax` (`plpmance` maintenance, entry, retirement; `Pmax = 0` → `0`) for every central type and logs each clamped unit; `raw` writes it unchanged |
| `--thermal-pmin {keep,drop}` | `keep` | `Pmin` of non-hydro (PLP `termica`) centrals: `keep` writes it as PLP does; `drop` (opt-in) omits the positive floor and logs each unit. Hydro `Pmin` is never dropped |
| `--tech-list` | — | List the known technology types and exit |
| `--soft-storage-bounds` / `--no-...` | off | Reservoir `efin` / `emin` soft (slack at `efin_cost`) instead of hard |
| `--spillway-cost-cap COST` | `500.0` | Cap ($/hm³) on the spill-derived `efin_cost` / `soft_emin_cost` (soft bounds only; `0` = no cap); `--vert-cost-cap` is an alias |
| `--soft-emin-cost COST` | `0.0` | Fallback price ($/dam³) for zero-cost `plpminembh.dat` stages; negative ignores the file |
| `--auto-water-fail-cost` / `--no-...` | on | Derive reservoir `efin_cost` / `soft_emin_cost` and `FlowRight.fail_cost` from max(falla cost) + 1 $/MWh |
| `--water-fail-cost $/MWh` | — | Manual anchor for the above (wins over the auto value) |
| `--flow-right-fail-cost COST` | from `plpmat.dat` `CCauFal` | `FlowRight` slack price in $/hm³ |
| `--drop-spillway-waterway` / `--no-...` | off | No `_ver` spill waterway; a junction drain takes the surplus |
| `--vrebemb-as-sink` / `--no-...` | off | `plpvrebemb.dat` centrals spill to a `<name>_ocean` drain without `fmax` / `fcost` |
| `--plp-spill-costs` / `--no-...` | off | Price the spill at `plpvrebemb.dat` `Costo de Rebalse` (fallback `CVert`) for PLP parity |
| `--reservoir-flow-estimate` / `--no-...` | on | Reservoir extraction bounds from the hydraulic topology instead of generic defaults |
| `--disable-discharge-limit-for NAMES` | — | Skip the `plpralco.dat` discharge-limit row of these reservoirs |
| `--soft-min-flows [PATH_OR_NAMES]` / `--no-soft-min-flows` | on (bundled whitelist) | Minimum-flow obligations (generator `pmin` of whitelisted centrals, waterway `fmin`) as soft `FlowRight`s; `--pmin-as-flowright` / `--no-pmin-as-flowright` are deprecated aliases |
| `--embed-reservoir-constraints` / `--no-...` | off | Seepage, discharge-limit and production-factor arrays inside each reservoir |
| `--reservoir-scale-mode {plp,auto}` | `auto` | Reservoir `energy_scale` from gtopt's auto scaling or from PLP `FEscala` |
| `--seepage-fix {adjust,raw}` | `adjust` | `adjust`: a seepage segment whose line is negative at its own start volume `v0` gets `v0` moved up to its zero crossing (slope, constant and every other segment kept), with a WARNING per corrected segment; `raw`: keep the PLP segments |
| `--seepage-mode {max_of_lines,segment_at_start}` | unset (gtopt: `max_of_lines`) | Writes `model_options.seepage_mode`: `max_of_lines` = curve at the end-of-stage volume, no per-stage floor; `segment_at_start` = PLP's segment frozen at the start-of-stage volume |
| `--reservoir-energy-scale SPEC` | — | Per-reservoir `name:value` scale overrides |
| `--auto-reservoir-energy-scale` / `--no-...` | off | Emit reservoir scales from PLP `FEscala` / `Escala` |
| `--battery-energy-scale SPEC` | — | Per-battery `name:value` scale overrides |
| `--auto-battery-energy-scale` / `--no-...` | off | Emit `energy_scale = 0.01` for every battery |
| `--clamp-battery-efficiency` / `--no-...` | on | Clamp battery efficiencies above 1.0 (always warned) |
| `-X, --variable-scales-file FILE` | — | Extra `variable_scales` entries (lowest priority) |
| `--variable-scales-template` | — | Print a `variable_scales` template for the case and exit |

### Expansion transforms (`gtopt_expand`)

| Flag | Default | Description |
|------|---------|-------------|
| `--expand-water-rights` / `--no-...` | off | Laja / Maule irrigation agreements from `plplajam.dat` / `plpmaulen.dat` (rights, user constraints, `laja.pampl` / `maule.pampl`) |
| `--maule-agreements FILE` | — | JSON with the 2025 Maule agreements that run alongside the 1947 Convenio (savings / return account, deficit caps, seasonal upper-portion agreement); needs `--expand-water-rights` |
| `--irrigation-couplings` / `--no-...` | on | Physical couplings of the agreements; `--no-...` restores the uncoupled shape |
| `--pin-agreement-costs` / `--no-...` | on | Keep the agreement costs at their PLP values |
| `--expand-lng` / `--no-...` | on | `LngTerminal`s from `plpcnfgnl.dat` |
| `--ror-as-reservoirs SELECTION` | disabled | Promote run-of-river centrals to daily-cycle reservoirs: `all`, `none` or names |
| `--ror-as-reservoirs-file FILE` | bundled template | CSV `name, vmax_hm3[, enabled, comment]` of eligible centrals |
| `--expand-ror` / `--no-...` | on | Write the `ror_promoted.json` audit file |
| `--pumped-storage FILE` | — | Add a pumped-storage unit from a config JSON (repeatable) |
| `--pumped-storage-template` | — | Print a pumped-storage config template and exit |

### Emissions and PLEXOS overlay

| Flag | Default | Description |
|------|---------|-------------|
| `--no-emissions` | off | Strip emission data (fuel factors, emission zones / sources, `emission_rate`) |
| `--emissions` | — | Deprecated no-op: emission data is always written |
| `--emissions-file PATH` | bundled IPCC 2006 table | Custom emission-factor JSON |
| `--ghg-weights {gwp100,unit}` | `gwp100` | Weights of the synthesised `global_ghg` zone: AR6 GWP-100 (CO2 1, CH4 27.9, N2O 273), so emissions and carbon duals are tCO2-eq; `unit` = mass sum (the earlier behaviour). Also re-weights unit-weight entries of a carried `global_ghg` zone |
| `--emissions-report FILE` | in the output directory | JSON report of the emission fill-in |
| `--only-emissions` | off | Emissions objective (`model_options.objective_mode = "emissions"`) with a priced emission zone |
| `--carbon-price USD_PER_TCO2EQ` | `35.0` | Zone price under `--only-emissions` and of `--carbon-price-schedule constant` |
| `--carbon-price-schedule {off,constant,psc-cl}` | `off` | Price of `global_ghg` in cost and emissions mode: unchanged; `--carbon-price` in every stage; or the Chilean social price of carbon of each stage's year (SNI/CEPAL, 71.1 USD/tCO2e in 2025 to 264.2 in 2050). See [Social costs](../emissions.md#social-costs) |
| `--pollutant-prices {gwp100,epa2023-ratio}` | `gwp100` | CH4/N2O under a carbon price: GWP-100 basket, or one zone per gas at the US EPA 2023 SC-gas/SC-CO2 ratio |
| `--local-pollutants {off,green-tax}` | `off` | MP/NOx/SO2 of every fuel unit at the green-tax rate of its commune (Ley 20.780 art. 8 / Ley 21.210; EMEP/EEA 2023 Tier 1 factors) |
| `--commune-map CSV` | — | `generator,commune` map of `green-tax` (`tools/build_commune_map.py`) |
| `--price-start-year YEAR` | — | Calendar year of the first stage (`psc-cl`, `green-tax`) |
| `--social-costs-file PATH` | bundled Chile tables | Social-price tables |
| `--emissions-ray-mode MODE` | `volume` | Terminal value of the emissions boundary ray under `--only-emissions`: `volume` = every hm³ kept at the horizon end saves `EPF · 0.5 · 0.95 · 277.78` tCO₂-eq (cut `α ≥ Σ value_r (emax_r − v_r)`, the same value as the overlay's `Reservoir.water_value`); `legacy` = the first perpetual-flow form `EPF · 0.5 · 0.95 · 8760 · NPV`, `rhs` 0 |
| `--emissions-discount-rate RATE` | `0.05` | Discount rate of the `legacy` ray |
| `--emissions-horizon-years YEARS` | perpetuity | Horizon of the `legacy` ray |
| `--plexos-overlay PATH` | — | Adopt heat rates, fuels and emission factors from a plexos2gtopt planning (or `latest`) for generators matched by name |
| `--plexos-overlay-mode MODE` | `full` | What the overlay adopts. `full`: heat rates, fuels with their PLEXOS prices and offtake limits, VO&M `gcost`, `lossfactor`, `cogen_mode` (a PLP per-stage `gcost` profile is kept next to the priced fuel, so that fuel cost counts twice; a warning lists those units). `emissions`: only the emission accounting (`heat_rate`, `fuel`, `Fuel.heat_content` / `emission_factors`), PLP costs untouched; unmatched fossil units borrow the heat rate and fuel of a PLEXOS sibling (same name stem and fuel token `DIE`/`IFO`/`GNL`/`GN`/`GLP`/…), else of the median unit of their fuel token; aggregate PLP units without a fuel token (`NEHUENCO_1`, `KELAR`) take the median-CO2 unit of their plant, back-up diesel / fuel oil left out. Use `emissions` for long-term cases |
| `--plexos-overlay-report FILE` | `<output-dir>/plexos_overlay_report.json` | Overlay audit |

### Diagnostics and misc

| Flag | Default | Description |
|------|---------|-------------|
| `--info` | — | Print the case summary (hydrologies, `plpidsim.dat` map, apertures) and exit |
| `--validate` | — | Parse every file and report counts / errors without writing; exit 1 on errors |
| `--check` / `--no-check` | on | Post-conversion `gtopt_check_json` statistics and PLP-vs-GTOpt comparison |
| `--sanity-report PATH` | — | Write the post-conversion data-quality report as JSON (the summary is always logged): line impedance per kV, zero-rated units, profiles outside [0, 1], reservoir floors, rewards vs fail cost, mistyped kV; `python -m gtopt_shared.sanity_report case.json` runs it on an existing case |
| `--source-version X` | detected | PLP variants to assume, `+`-separated (e.g. `CEN65+ESS`); see [Supported source variants](#supported-source-variants) |
| `--operator {auto,none,aemo,amm,cen,coes,eor,xm}` | `auto` | Operator whose conventions apply; logged, does not change the output yet |
| `-l, --log-level LEVEL` | `INFO` | Console verbosity |
| `--log-file FILE` | `<output-dir>/logs/conversion.log` | DEBUG log (`--log` is a deprecated alias) |
| `--no-color` | off | Plain console output |
| `--init-config` | — | Write a `[plp2gtopt]` section with the defaults to `~/.gtopt.conf` |
| `-V, --version` | — | Print the version and exit |

### Importing PLP results (`--results`)

```bash
plp2gtopt -i plp_case -o gtopt_case --results          # PLP output in plp_case/
plp2gtopt -i plp_case -o gtopt_case --results plp_out  # PLP output elsewhere
plp2gtopt -i plp_case -o gtopt_case --results plp_out --results-only
```

| Flag | Default | Description |
|------|---------|-------------|
| `--results [PATH]` | off | Import the PLP results in PATH as a gtopt output directory; without PATH: the input directory |
| `--results-only` | off | With `--results`: skip the conversion and import against the planning JSON already in the output directory |
| `--results-output DIR` | `<output dir>/results_plp` | Where the imported results go (kept apart from `<out>/results`, where a gtopt run of the case writes) |

| PLP file | Columns | gtopt stream |
|----------|---------|--------------|
| `plpcen.csv` | `CenPgen` [MW]; `CenQgen` [m3/s] of hydro centrals | `Generator/generation_sol`; `Turbine/flow_sol` |
| `plpfal.csv` | `CenPgen` per bus [MW] | `Demand/fail_sol` |
| `plpbar.csv` | `CMgBar` [$/MWh]; `DemBarP` - deficit [MW] | `Bus/balance_dual`; `Demand/load_sol` |
| `plplin.csv` | `LinFluP`, `LinPerP` [MW] | `Line/flow_sol`, `Line/loss_sol` |
| `plpemb.csv` | `EmbVini` / `EmbVfin` x `EmbFac` [hm3] | `Reservoir/eini_sol`, `efin_sol`, `energy_sol` |
| | `EmbQver`, `EmbQFil` [m3/s] | spill waterway `<name>_ver*` (else `Junction/drain_sol`), seepage waterway `Waterway/flow_sol` |
| | `EmbPsom2` [$/dam3] x 1000 | `Reservoir/water_value_dual` [$/hm3] |
| `plpess.csv` | `Efin`, `DCar`, `GDes`, `EfPSom` | `Battery/energy_sol`, `finp_sol`, `fout_sol`, `energy_dual` |
| `plpcostop.csv` | `CostoOperActual` [$] | `solution.csv` `obj_value` |

Elements are matched by name, `Bloque` is the block uid, and `Hidro = Sim N`
is the scenario of simulation N's stage-1 hydrology (`plpidsim.dat`, else
hydrology N); `MEDIA` rows are skipped.  PLP volumes are stage values, so the
per-block `Reservoir/energy_sol` is interpolated in time within each stage
(exact at the stage's last block).  The CSV files carry two decimals (water
values two decimals of $/dam3), which bounds the precision of the import.
`gtopt2plp --results` writes the same files from a gtopt run, so
`gtopt2plp --results` -> `plp2gtopt --results` round-trips a solution.

The imported directory is written exactly as a `gtopt` run of the converted
case would write it: one hive partition per (scene, phase)
(`<Class>/<field>.parquet/scene=<S>/phase=<P>/part.parquet`), the long
schema `scenario, stage, block, uid` (`int32`) `value` (`float32`, rounded
to `output_round_decimals`), gtopt's uids, Parquet `zstd` (or the case's
`output_compression`), exact zeros of `_sol` streams dropped and `_dual`
streams dense, plus `solution.csv` (gtopt's header, one row per
(scene, phase)), `solver_status.json` (`"method": "imported"`),
`planning.json` and a `README.md`.  Batteries with a `bus` get the
`<battery>_gen` / `<battery>_dem` streams gtopt synthesises for them.
Readers of gtopt output (`gtopt_results_summary`,
[`gtopt_compare_runs`](gtopt_compare_runs.md), `GtoptResults`) load it
unchanged, so an external run compares against a gtopt run of the same case
with

```bash
gtopt_compare_runs <out>/results_plp <out>/results   # external vs gtopt
```

`solution.csv` reports, per (scene, phase), the probability-weighted cost of
the scene from the phase on (the convention of a phased gtopt run; the whole
horizon in a single-phase case).  Names that match no element of the case
are listed as warnings (console, `solver_status.json`, `README.md`).

---

## Supported source variants

PLP `.dat` files carry no version stamp and PLP has no version history the
parsers key on.  plp2gtopt instead declares the **known variants** its
parsers handle: optional files and alternative layouts a case may combine.
All detected variants are logged and recorded together (e.g.
`CEN65 + ESS + maule-agreement`) in `plp2gtopt_state.json` under
`extra.source_format` (`variants`, `detected_variants`, `warnings`).

| Variant | Distinguishing files / layout | Parser code path | Tested by |
|---------|-------------------------------|------------------|-----------|
| `CEN65` (default) | Core file set `plpblo`, `plpeta`, `plpbar`, `plpcnfli`, `plpcnfce`, `plpdem`, `plpcosce`, `plpmance`, `plpmanli`, `plpaflce`, `plpextrac`, `plpmanem` (detected from `plpcnfce.dat`) | `plp_parser.py` required parsers | every `scripts/cases/plp_*` case |
| `ESS` | `plpess.dat` + optional `plpmaness.dat` (Fortran `genpdess.f`, the "PLP v6.6 Colbun ESS" build); optional `[DCMod] [CenCarga]` columns and 5 or 6 `plpmaness` fields are accepted | `plp_parser.py` (`plpess` first), `ess_parser.py`, `maness_parser.py` | `plp_min_ess`, `plp_bat_4b_24` |
| `BESS` | `plpcenbat.dat` + optional `plpmanbat.dat` (Fortran `genpdbaterias.f`); only read when `plpess.dat` is absent | `plp_parser.py` (`elif cenbat_path`) | `plp_min_battery`, `plp_min_bess` |
| `maule-agreement` | `plpmaulen.dat`, read list-directed like `LeeMaule` (first N tokens per line, Fortran logicals); the older layout without the second embalse flag or the trailing "Penalizadores Convenio" line is accepted (defaults 1500 / 1000).  CEN 2026-10 layout: `VDerElectAnuMin`, 2 extra Armerillo flags, the 4th Economías field "Activas" and 5 trailing savings-agreement blocks (layout inferred from the file: no public PLP reader) are parsed into `MauleParser.config` but not modelled (WARNING); any other trailing block is reported by WARNING with its comment line | `maule_parser.py` | `plp_min_irrigation`, `test_maule.py`, `test_maule_parser_formats.py` |
| `laja-agreement` | `plplajam.dat` | `laja_parser.py` | `plp_min_irrigation`, `test_laja.py` |
| `cenfi-legacy` | `plpcenfi.dat` entries with one `slope constant` line | `cenfi_parser.py` (field count of the line after the reservoir) | `plp_min_cenre` fixture, `test_cenfi_parser.py` |
| `cenfi-segmented` | `plpcenfi.dat` entries with a segment count + `idx volume slope constant` rows (may be mixed with legacy entries) | `cenfi_parser.py` | `test_cenfi_parser.py` |
| `cuts-plpplaem` | Boundary cuts as `plpplaem1.dat` / `plpplaem2.dat` | `planos_parser.find_planos_files` | `test_planos.py` |
| `cuts-plpplem` | Boundary cuts as `plpplem1.dat` / `plpplem2.dat` | `planos_parser.find_planos_files` | `plp_hydro_4b`, `plp_bat_4b_24` |

**Not supported**: the `PLPv6.1_baterias` battery fork of PLP
stores batteries in `plpstrcen.dat` (Fortran `leebesscen.f`).  No parser
reads that file; it is detected as `PLPv6.1-strcen` and reported as an
unsupported variant (warning), and its batteries are not converted.

`--source-version X` replaces the detected set with a `+`-separated list
(e.g. `--source-version CEN65+ESS`); unsupported tags are ignored with a
warning.  `--help` prints the same list ("Supports the known PLP
variants: ..."), generated from `SOURCE_FORMAT` in
`plp2gtopt/source_version.py`.  See
[Supported source versions](../scripts-guide.md#supported-source-versions)
for every converter.

---

### `--legacy-profile cen` (PLP parity)

The default conversion is the clean gtopt formulation.
`--legacy-profile cen` (shared with plexos2gtopt; `--plp-legacy` is a
deprecated alias that logs a warning) applies the PLP-compatibility
toggles, which bring gtopt closer to PLP at the cost of LP quality or
size:

| Toggle | Clean default | `cen` |
|---|---|---|
| `--method` | `sddp` | `sddp` |
| `--line-losses-mode` | `tangent_signed_flow` | `piecewise_direct` (PLP `genpdlin.f`) |
| `--use-line-losses` | unset (gtopt: true) | `true`, written explicitly |
| `--pasada-mode` | `auto` | `flow-turbine` |
| `--soft-storage-bounds` | off | off (PLP's `EmbVMin` / `EmbVFin` are hard) |
| `--seepage-fix` | `adjust` | `raw` (PLP seepage segments, no `v0` correction) |
| `--seepage-mode` | unset (gtopt `max_of_lines`) | `segment_at_start` (PLP segment selection) |
| writer quirks (internal) | off | raw filtration segments (no q(vmin)=0 anchoring), PLP's capped seepage-outlet topology |

An individual flag typed on the command line wins over the profile.  The
log says `--legacy-profile cen: applying ...`; the state snapshot records
`legacy_profile` and `legacy_toggles`.

## PLP Input File Format

`plp2gtopt` reads the following `.dat` files from the input directory.  All
required files must be present; optional files are processed when found.

### Required files

| File | Parser | Description |
|------|--------|-------------|
| `plpblo.dat` | `BlockParser` | Block definitions (time resolution, durations) |
| `plpeta.dat` | `StageParser` | Stage definitions (planning periods) |
| `plpbar.dat` | `BusParser` | Bus (bar) definitions with voltage levels |
| `plpcnfli.dat` | `LineParser` | Transmission line configurations (impedance, capacity) |
| `plpcnfce.dat` | `CentralParser` | Generating central (plant) configurations |
| `plpdem.dat` | `DemandParser` | Demand (load) definitions at each bus |
| `plpcosce.dat` | `CostParser` | Generation cost curves per central |
| `plpmance.dat` | `ManceParser` | Maintenance schedule for generating centrals |
| `plpmanli.dat` | `ManliParser` | Maintenance schedule for transmission lines |
| `mantlin.csv` (optional) | `ManliParser` | CEN line plan by block range: capacity, operative flag, V/R/X (read after `plpmanli.dat`, later rows win) |
| `plpaflce.dat` | `AflceParser` | Inflow (afluent) data for hydro plants |
| `plpextrac.dat` | `ExtracParser` | Water extraction data |
| `plpmanem.dat` | `ManemParser` | Maintenance schedule for energy management |

### Optional storage files (mutually exclusive)

The converter supports two battery/storage representations.  If `plpess.dat`
exists, the ESS path takes priority; otherwise the battery path is used.

| File | Parser | Description |
|------|--------|-------------|
| `plpess.dat` | `EssParser` | Energy Storage System definition (discharge/charge efficiency, energy bounds, DCMod, CenCarga) |
| `plpmaness.dat` | `ManessParser` | Maintenance schedule for ESS (energy + power bounds per block) |
| `plpcenbat.dat` | `BatteryParser` | Battery central definition (alternative to ESS) |
| `plpmanbat.dat` | `ManbatParser` | Maintenance schedule for batteries (energy bounds per block) |

### Battery self-discharge (`annual_standing_loss`)

`plpess.dat` carries `mloss` in **%/month**; PLP (`genpdess.f`) drains the
SoC by `−bd/730 · ln(1 − mloss/100)` per block of `bd` hours.  plp2gtopt
emits the exact gtopt equivalent in the linear p.u./year convention:

    annual_standing_loss = −12 · ln(1 − mloss/100)     (≈ 0.12 · mloss)

| Source | `annual_standing_loss` in `battery_array` |
|--------|----------------------------------|
| `plpess.dat`, `mloss > 0` (DCMod 0/1) | converted value above (e.g. `mloss = 1` → 0.1206) |
| `plpess.dat`, `mloss = 0` (DCMod 0/1) | **omitted** → gtopt default 0.48 p.u./yr (4 %/month) |
| `plpcenbat.dat` (no loss field) | **omitted** → gtopt default 0.48 p.u./yr (4 %/month) |
| `plpess.dat`, DCMod = 2 (regulation tank) | Reservoir, never a Battery (see below) |

PLP writes `mloss = 0` both for "lossless" and "not specified", so a zero is
treated as unspecified and the gtopt lithium default applies.  To reproduce
a lossless PLP run exactly, set
`model_options.battery_annual_standing_loss = 0` in the generated case (or
`--set model_options.battery_annual_standing_loss=0`).

### Co-located storage (plant + battery)

A storage whose charge comes from a co-located plant (a PV / wind farm with
its own battery) is converted to a **standalone** gtopt battery on its own
bus plus one user constraint per battery:

```text
<battery>_charge_source:
  demand('<battery>_dem').load - generator('<plant>').generation <= 0
```

The plant keeps its own grid bus.  It can inject directly to the grid
**and** charge the battery; the charge can never exceed what the plant
produces.  The plant is not curtailed when its MW exceed the battery
charge rating.

- **`plpess.dat`** (ESS model, the reference) — `DCMod = 1` with a
  `CenCarga`.  This is PLP's own ESS row (`genpdess.f`, GenPDEssBloA):
  `ren_cp·P_cp − ren_ess·dc ≥ 0` with RHS 0 (`plp-pdmatld.f`).  The ESS
  charge `dc` is a load at the ESS bus (`genpdess.f`) and the plant injects
  all its output at its own bus.  Per-block `DCMod` from `plpmaness.dat`
  is honoured with a `for(block in {...})` domain (a `plpmaness` row
  without the DCMod field means `DCMod = 1`, as in LeeManEss).  A
  `CenCarga` that is not a central makes the ESS `DCMod = 0`, as in PLP.
  With DC maintenance (legacy multi-element battery) the charge demand is
  `<battery>_chrg`.
- **`plpcenbat.dat`** (battery model) — the first injection central when it
  is a real plant (not the battery itself, another battery or a
  `<battery>_LOAD` grid-charge phantom).  Only the topology is taken from
  PLP (`genpdbaterias.f`: plant output = direct injection + charge, never
  forced through the battery); everything else follows gtopt's battery
  semantics (see deviations below).
- A plant that is missing from `generator_array` drops the coupling with
  a warning.  Standalone batteries (no plant, `DCMod = 0`) charge freely
  from the grid.

Deliberate deviations from PLP:

- `plpcenbat.dat` storages use gtopt's battery model: efficiencies,
  `emin` / `emax` in MWh, `pmax_charge` (= the BAT central pmax) and
  standing loss.  PLP's battery model has no charge-rate limit on the
  injected energy, scales the SoC bound by `edur/24`
  (`genpdbaterias.f` GenPDBatBloFO) and reports `EnIny` in MWh × 3.6; none
  of that is reproduced.
- The charge is drawn at the battery bus.  When the plant sits on another
  bus (a few CEN plpcenbat.dat batteries) the
  charging energy crosses the network; PLP's battery model moves it
  without a network path.
- `Battery.source_generator` (internal bus with the battery charge as the
  plant's only outlet) is no longer emitted: it forced all plant output
  through the battery and curtailed it at `pmax_charge`.

### Regulation tanks (`DCMod = 2` → hydro Reservoir)

When `DCMod = 2` and `CenCarga` references a hydro central (serie, pasada,
or embalse), the ESS entry represents a **regulation tank** (Embalse de
Regulación Diaria — ERD), not a real battery.  These entries typically have
`nc = nd = 1.0` (perfect efficiency — water storage, no electrical losses).

`plp2gtopt` maps DCMod=2 entries to GTOpt **Reservoir** elements instead of
Battery elements:

- The ESS entry is **excluded** from `battery_array`.
- A **Reservoir** is created with:
  - `junction` = the paired hydro generator's central number (its junction UID)
  - `emax` = `capacity` = the ESS `Emax` converted from MWh to a water
    volume: `Emax · Rendi_ESS / Rendi_turbine · 0.0036` hm³ (1 MWh at a
    production factor `pf` MW/(m³/s) is `1/pf` (m³/s)·h = `0.0036/pf`
    hm³; `Rendi_ESS` is usually 1.0 in published PLP data).  PLP keeps the tank as an
    energy store on the ESS central (`genpdess.f` GenPDEssBloA /
    GenPDEssBloFO bound its MWh column by `Emax`), while a gtopt
    Reservoir holds hm³.  plpmaness.dat `Emin` / `Emax` rows get
    the same factor (`Reservoir/ess_emin` / `ess_emax`)
  - `annual_standing_loss` = `−12 · ln(1 − mloss/100)` (`mloss` is %/month; `0`
    when `mloss = 0` — a regulation tank never takes the battery default)
  - `daily_cycle = true`

The paired hydro generator already has a junction with river inflow and a
turbine in the GTOpt hydro topology.  The regulation reservoir attaches to
that junction, and the water balance naturally models charging (storing
water) and discharging (releasing water through the turbine):

```
river_inflow + reservoir_extraction = waterway_out + drain
power = production_factor × waterway_flow
```

The turbine's capacity (`pmax`) enforces the joint capacity constraint
(`P_gen + P_tank ≤ Pmax`), which is the physical meaning of DCMod=2 in PLP.

**Validation**: `plp2gtopt` raises `ValueError` if the paired generator
(`CenCarga`) is not a hydro central type (e.g. if it is `termica`), since
regulation tanks require a hydro junction and turbine, and if the paired
generator has no positive production factor (`Rendi`), which the MWh → hm³
conversion needs.

#### Example

In `plpess.dat`:
```
ANGOSTURA_ERD  1.000 1.000  2.0  800.0  328.1  2  ANGOSTURA
```

ANGOSTURA is a "serie" hydro generator (uid=68, 328.1 MW, Rendi 0.43
MW/(m³/s)) with junction 68 and river inflow.  `plp2gtopt` creates a
Reservoir named `ANGOSTURA_ERD` of 800 · 0.0036 / 0.43 = 6.70 hm³ (the
800 MWh tank, daily_cycle) attached to junction 68.  No Battery is created.

### Field order notes

- In `plpess.dat`, the Fortran READ order is
  `Nombre nd nc mloss Emax DCMax [DCMod] [CenCarga]` where `nd` is the
  discharge efficiency and `nc` is the charge efficiency.  Note that `nd`
  (discharge) comes **before** `nc` (charge), even though some PLP data file
  comments label them in the opposite order.
- `plpmanbat.dat` has 3 fields per data line: `IBind EMin EMax`.
- `plpmaness.dat` has 5–6 fields per data line: `IBind Emin Emax DCMin DCMax [DCMod]`.

---

## Mapping PLP elements → GTOpt

Conversion is one parser per `.dat` file (see
[`scripts/plp2gtopt/`](../../scripts/plp2gtopt/)) feeding a writer
that assembles the GTOpt JSON + Parquet bundle.

### High-level table

| PLP source                       | GTOpt target                                                | Status |
|----------------------------------|-------------------------------------------------------------|:------:|
| `plpblo.dat` (Bloques)           | `simulation.block_array`                                    | ✅      |
| `plpeta.dat` (Etapas)            | `simulation.stage_array`                                    | ✅      |
| `plpidsim.dat` / `plpidape.dat`  | `simulation.scenario_array` + apertures                     | ✅      |
| `plpbar.dat` (Bar / Bus)         | `system.bus_array`                                          | ✅      |
| `plpcnfli.dat` + `plpmanli.dat`  | `system.line_array` + per-stage `tmax_ab/ba.parquet`        | ✅      |
| `mantlin.csv`                    | merged into `Line/tmax_ab`, `tmax_ba`, `active`; per-stage `voltage`/`resistance`/`reactance.parquet` when they change | ✅      |
| `plpcnfce.dat`  ⟶ thermal        | `system.generator_array` (thermal)                          | ✅      |
| `plpcnfce.dat`  ⟶ embalse        | `Reservoir` + `Turbine` + `Junction` + `Waterway`           | ✅      |
| `plpcnfce.dat`  ⟶ serie/pasada   | `Junction` + `Waterway` cascade (RoR & series hydro)        | ✅      |
| `plpcnfce.dat`  ⟶ falla          | demand-curtailment generator (auto-derived)                 | ✅      |
| `plpcosce.dat`                   | generator `gcost` time-series                               | ✅      |
| `plpdem.dat`                     | `system.demand_array` + `Demand/lmax.parquet`               | ✅      |
| `plpmance.dat`                   | per-stage `pmin.parquet` / `pmax.parquet`                   | ✅      |
| `plpcenre.dat`                   | `generator_profile_array` (renewable shapes)                | ✅      |
| `plpcenbat.dat` / `plpess.dat`   | `system.battery_array` (mutually exclusive)                 | ✅      |
| `plpmanbat.dat` / `plpmaness.dat`| `Battery/emin.parquet` + `Battery/emax.parquet`             | ✅      |
| `plpaflce.dat`                   | `Flow/discharge.parquet` (profiles for `--pasada-mode profile`) | ✅      |
| `plpfilemb.dat`                  | `Reservoir.filtration` curves                               | ✅      |
| `plpmanem.dat`                   | per-stage `Reservoir.emin/emax`                             | ✅      |
| `plpvrebemb.dat`                 | `Reservoir.efin_cost` (soft volume slack)                   | ✅      |
| `plpextrac.dat`                  | `Junction.drain` (water extraction)                         | ✅      |
| `plpminembh.dat`                 | per-stage `Reservoir.emin` (minimum stored energy)          | ✅      |
| `plpralco.dat`                   | irrigation overlay (Ralco-specific)                         | ✅      |
| `plpgnl.dat`                     | LNG fuel availability constraint                            | ✅      |
| `plplajam.dat` / `plpmaulen.dat` | Laja / Maule irrigation agreements                          | ✅      |
| `plpmat.dat` / `plpplem*.dat`    | `boundary_cuts.csv` / SDDP cut hot-start                    | ✅      |
| `plpcenpmax.dat` / `plpcenfi.dat`| per-stage capacity / forced outage caps                     | ✅      |
| `plpidap2.dat`                   | second-axis aperture/scenario indexing                      | ✅      |
| `plpmanqeco.dat`                 | ecological minimum flows — not converted (WARNING)           | no      |

### Stages, blocks and scenarios

| GTOpt concept    | PLP source                                                                                              |
|------------------|---------------------------------------------------------------------------------------------------------|
| `block_array`    | `plpblo.dat` — one entry per block, `duration` is the block hour budget                                 |
| `stage_array`    | `plpeta.dat` — one entry per planning period (monthly by default)                                       |
| `scenario_array` | `-y` flag selects hydrologies from `plpaflce.dat`; `plpidsim.dat` maps logical → physical column index  |

When `plpidsim.dat` is absent, `-y` indices are interpreted directly
as columns in `plpaflce.dat`.  Probability weights default to a
uniform split; override with `-p`.

### Bus and network (`plpbar.dat`, `plpcnfli.dat`)

| PLP field                         | GTOpt field            | Notes                                          |
|-----------------------------------|------------------------|------------------------------------------------|
| `IBar` (1-based row)              | `Bus.uid`              | Stable through conversion                      |
| `Nombre` (`'…'`)                  | `Bus.name`             | Quotes stripped                                |
| Voltage                           | (logged, not in JSON)  |                                                |
| `IBarA`/`IBarB` in `plpcnfli.dat` | `Line.bus_a/bus_b`     | Resolved to bus names                          |
| `FFalla`                          | (informational)        | Forced-outage flag                             |
| `Tmax_AB / Tmax_BA`               | `Line.tmax_ab/ba`      | Time-varying via `plpmanli.dat` / `mantlin.csv` |
| `Resist`, `Reactanc`              | `Line.resistance / reactance` | Used when `--use-kirchhoff` is on       |
| `Mod.Perd.` × header `FPerdTram` | `Line.use_line_losses` | `true` only when both are `T`, else `false` (PLP models no loss) |
| `Num.Tramos`                      | `Line.loss_segments`   | See [Line losses](#line-losses-plpcnflidat)    |

#### Network data repairs

PLP and gtopt build the same DC network.  `genpdang.f` writes each AC
line's KVL coefficient as `1 / (X / V²)` (X in Ω, V the line's `Tension`
in kV), gtopt uses `X / V²` too, and plp2gtopt copies X, V and the
ratings unchanged.  So a bad impedance or rating in a PLP base reaches
the Kirchhoff LP as it is.  The transport model (`--no-use-kirchhoff`)
never sees it, because there flows are not tied to angles.

One understated element in parallel with others is enough to cap a whole
load pocket.  Take a 220/110 kV pocket fed by two transformers: a stiff
one (`x = X/V² = 2.6e-4`) rated 114 MW, and a softer one
(`x = 4.1e-4`) rated 800 MW.  KVL splits the flow about 60/40 by
`1/x`, so the stiff element reaches 114 MW when the soft one carries
only ~75 MW.  The pocket then sheds load although the soft transformer
is barely loaded.  The transport model serves the same load without
shedding.

Two opt-in repairs, both off by default (the output is unchanged unless
asked):

- **`--line-override`**: exact values from a better source, such as a
  newer PLP base of the same network or the coordinator's equipment
  registry.  A name that matches no line is an error, and `plpmanli.dat`
  schedules still apply on top.

  ```bash
  plp2gtopt -i plp_case --line-override 'A220->B110:tmax=400'
  plp2gtopt -i plp_case --line-override fixes.csv   # name,tmax,x,...
  ```

- **`--trafo-rating-repair raise`**: a power transformer's short-circuit
  impedance on its own rating, `x_pu = X/V² · max(tmax)`, is at least
  4–12.5 % (IEC 60076-5).  A transformer far below that (default
  `< 0.05` p.u.) carries a rating that is understated for its impedance,
  often the rating of one unit on the equivalent of several.  `raise`
  lifts the rating to `--trafo-xpu-target / (X/V²)` (default 0.10 p.u.).
  It never lowers a rating, never touches X (so the loop-flow split stays
  the same), and skips placeholder ratings (`≥ 9000` MW, `0`).  Only
  elements between buses of different kV count as transformers.

The post-conversion sanity report flags such transformers either way
(`trafo_low_xpu`, with the rating that would give 10 %).  It also lists
lines below the zero-impedance tie threshold and lines more than 50×
off their kV-class median.  In PLP bases those are mostly bus couplers
(`X = 0.1 Ω` between a bus and its `…Aux` / `…A` section) and very short
lines.  gtopt turns them into `θ_a = θ_b` ties, which is the limit PLP's
own stiff row approaches.  They are listed for review and need no
repair.

#### Line losses (`plpcnfli.dat`)

PLP models a line's losses only when the header flag `FPerdTram` and the
line's `Mod.Perd.` are both `T` (`leecnfli.f:213-215` otherwise forces
`LinNFlu = 1`, and `genpdlin.f:105` stamps no loss factor).  `Num.Tramos`
(`LinNFlu`) is the number of equal-width flow tramos **per direction**
(`leecnfli.f:217-218`: `ΔF = F.Max / LinNFlu`): `genpdlin.f` creates
`2·LinNFlu` flow columns per line and block and folds the secant loss slope
`R·(2k−1)·ΔF/V²` of tramo `k` into the bus-balance coefficients — no loss
rows.

plp2gtopt writes `use_line_losses: false` on every line PLP keeps lossless
(gtopt's default is losses on), and a per-line `loss_segments` on every
lossy line, so gtopt's own default never decides.  A lossy line with
`Num.Tramos = 1` is a single secant `R·tmax·|f|/V²` in PLP, which books 2-3×
the AC loss at usual loadings; it gets `--single-tramo-segments` segments
instead (default K = 8 (4 per direction), the same as the other lossy
lines; `1` keeps PLP's secant, and `piecewise_direct` always
keeps 1; see [line-loss accuracy](../methods/line-loss-accuracy.md)).  Under the default `tangent_signed_flow` mode
(one signed flow column, K tangent rows below the quadratic, a chord row
above it, `loss_cost_eps` against loss arbitrage), K follows
`--loss-tangents` and the shape of the loss rows `--line-losses-pwl`.

**Default: `centered` with K = 8 (4 per direction)** on every lossy
line (`model_options.line_losses_pwl =
centered`, per-line `loss_segments = 8`).  K is gtopt's `loss_segments`,
which under `tangent_signed_flow` counts pieces over the whole signed
range `[−F, +F]`: always read it as "total", half of it per flow
direction.  `centered` lowers the secants
by `c·w²/8`, an error of `±c·F²/(8·4²)` per line, with K/2 + 3 loss rows
per line-block; on IEEE 118 / 300 it gives an LMP MAPE of 0.38 % /
1.07 % against the AC-OPF and books `c·f²` (0.92–0.96× the AC loss; see
[tangent_signed_flow PWL shapes](../methods/line-loss-tsf-lower-bound.md)).
Lines with `Num.Tramos = 1` get the same K = 8 (4 per direction) from
`--single-tramo-segments`; under a per-direction mode (`piecewise`,
`bidirectional`, `adaptive`) plp2gtopt writes ⌈K/2⌉ there, since gtopt's
`loss_segments` counts per direction in those modes.  For
`Num.Tramos ≥ 2` those modes keep PLP's `Num.Tramos`, which also counts
per direction.
The previous default, one tangent per PLP tramo per direction and
4 pieces in total on `Num.Tramos = 1` lines, is `--line-losses-pwl
tangent --loss-tangents double --single-tramo-segments 4`.  The tangent table
below applies with `--line-losses-pwl tangent`:

| `--loss-tangents` | K | Loss rows per line-block | Worst loss under-estimate |
|---|---|---|---|
| `tramos` | `Num.Tramos` | K (K − 1 when K is odd: the zero-slope tangent at f = 0 is dropped) + 3 | `R·fmax²/(V²·K²)` |
| `double` (previous default) | `2·Num.Tramos` | 2·Num.Tramos + 3 | `R·fmax²/(4·V²·Num.Tramos²)` (= PLP's secant over-estimate) |
| integer `K` | `K` | as above | `R·fmax²/(V²·K²)` |

The `+ 3` are fixed: two `|f|` rows and the chord upper bound; each lossy
line-block also has 3 columns (flow, loss, `|f|`).  `double`
places one tangent per PLP tramo in each flow direction (PLP's
`Num.Tramos` counts tramos per direction), so its worst-case loss error
equals PLP's secant error; `tramos` halves the tangent rows at 4× that
error (for 3 tramos: 5 loss rows per line-block against 9).  The KVL row of each
line is common to every mode and to PLP.

`--line-losses-mode piecewise_direct` (bundled by `--plp-legacy`) reproduces
PLP's own formulation: `2·Num.Tramos` segment columns, no loss rows, the
smallest LP.  Use it **only** for PLP-replication / LP-diff studies: with no
loss rows, a negative bus price makes the LP send flow both ways on a line
and burn energy as fictitious losses, which also hides negative marginal
costs.  `tangent_signed_flow` keeps a single signed flow, so it cannot do
that, and `loss_cost_eps` blocks the remaining loss inflation as long as it
exceeds half the (negative) price sum of the line's two buses
(`plp2gtopt/tests/test_integration_loss_tangents.py`).

### Centrales (`plpcnfce.dat`) — the heaviest mapping

PLP groups generating units into five categories.  Each maps to a
distinct GTOpt structure:

| PLP central type    | GTOpt structure                                                            |
|---------------------|----------------------------------------------------------------------------|
| **Térmica**         | `Generator` only                                                           |
| **Embalse** (reservoir) | `Reservoir` + `Turbine` + intake `Junction` + spillway `Waterway`     |
| **Serie hidráulica**| Cascaded `Junction` + `Waterway` chain feeding a downstream `Reservoir`    |
| **Pasada pura** (RoR)| `Junction` + `Waterway` + flow-driven `Generator` (no reservoir)          |
| **Falla** (failure) | Inferred — produces a high-cost virtual generator on every bus             |
| **Renovable** (`plpcenre.dat`) | `Generator` + `generator_profile_array` (hourly shape)          |

**Spillway waterway**: every embalse central also gets a synthetic
`_ver` waterway from upstream junction to drain; suppress it with
`--drop-spillway-waterway` for cases that prefer junction-level drain
to absorb spills.

**Pasada classification**: GTOpt has tech-detection that may divert
some "pasada" centrals into the renewable-profile path (solar/wind
look-alikes).  Use `--pasada-mode {hydro,flow-turbine,profile}` to
override; `--legacy-profile cen` (deprecated alias `--plp-legacy`)
forces `flow-turbine` for byte-faithful PLP parity.

**Profile values are per-unit.**  A `GeneratorProfile` is a factor of
the generator `capacity` (PLP `PotMax`), not MW.  PLP bounds a pasada
central's flow by `min(aflce, PMax / Rendi)` and produces `Rendi · q`
MW, so plp2gtopt writes `profile = aflce · Rendi / PotMax` clipped to
`[0, 1]`, with one summary warning for the clipped values.  A central
with `PotMax ≤ 0` gets a zero profile.  The scalar `afluent` path uses
the same rule.

### Demand (`plpdem.dat`, `plpcosce.dat`)

| PLP source                 | GTOpt target                          | Conversion                          |
|----------------------------|---------------------------------------|-------------------------------------|
| `plpdem.dat` MW values     | `Demand.lmax[stage][block]`           | direct (no GWh→MW step needed)      |
| falla centrals (`plpcnfce.dat`, `plpcosce.dat`) | `Demand.fcost` per demand | cheapest tier of the demand's bus (`Demand/fcost` when `plpcosce.dat` has a schedule) |
| further falla tiers        | see `--falla-segments` below          | dropped, native curve, or split      |

#### Failure tiers (`--falla-segments`)

PLP models unserved energy with several *falla* centrals per bus
(`FALLA_<bus>_1..4` in the CEN cases): fictitious generators with
increasing `CosVar` whose `plpmance.dat` `PotMax` is a fixed share of the
bus demand (CEN: 5 % / 5 % / 10 % / 80 %).  gtopt has one `fcost` per
demand, so:

- `--falla-segments first` (default): one demand per bus with
  `fcost` = cheapest tier (its `plpcosce.dat` schedule when present,
  min across tiers).  Higher tiers are dropped.
- `--falla-segments all`: each demand on a bus with two or more tiers
  keeps its single column and gets the native stepwise curve
  `fail_segments` = `[{"fraction": f_1, "cost": c_1}, …, {"cost": c_K}]`
  (`f_k` as below, last tier open) instead of `fcost`.  A tier cost is the
  falla `gcost`, or — when its `plpcosce.dat` schedule varies — the
  per-stage file `Demand/fail_cost_seg<k>`.  gtopt adds one served-load
  column per tier (no rows) and writes `Demand/fail_seg<k>_sol` per tier
  next to the total `Demand/fail_sol`.
- `--falla-segments split`: each demand on a bus with two or more tiers
  becomes one sibling demand per tier, `<demand>_falla<k>` (`k` = 1 for
  the cheapest).  `lmax` (and `emin`) = `f_k` × original, with
  `f_k = ΣPotMax_k / Σ_j ΣPotMax_j` from `plpmance.dat`, normalised so the
  siblings add up exactly to the original demand.  `fcost` = tier cost
  (or its `plpcosce.dat` schedule).  Tier 1 keeps the original uid; tier
  `k` gets `uid + (k-1)·10^d`, with `10^d` above every bus and central
  number.  Curtailment per tier is the `Demand/fail_sol` of each sibling;
  served load at the bus is the sum over `_falla<k>`.  Buses with one
  tier, or whose tiers lack a `plpmance.dat` schedule, are not split.

Both `all` and `split` keep rationing in the standard `Demand` fail
output (no falla generators), so unserved-energy reports need no change.

The naming, uid and fraction helpers live in
`scripts/gtopt_shared/demand_tiers.py` and are shared with
`sddp2gtopt --deficit-segments`, which applies the same split to the PSR
SDDP `Costo Deficit` curve (`<demand>_deficit<k>`).

PLP has no global curtailment cost, so the curtailment price is set per
demand.  A real demand on a bus with falla centrals gets that bus's
tier cost(s); a real demand on a bus without one gets the average
first-tier falla cost of the case (1000 $/MWh when the case has no falla
centrals).  When `--demand-fail-cost` is **not** set, the global
`model_options.demand_fail_cost` is written as `0`, so any demand without
its own `fcost` (e.g. battery-charge and pump-load demands, which are
also pinned to `fcost = 0`) stays freely dispatchable.  An explicit
`--demand-fail-cost` (or `demand_fail_cost` in `~/.gtopt.conf`) only
replaces that global fallback.

### Hydrology (`plpaflce.dat`, `plpfilemb.dat`, `plpvrebemb.dat`)

| PLP source                 | GTOpt target                                     |
|----------------------------|--------------------------------------------------|
| `plpaflce.dat`             | `Flow/discharge.parquet`, m³/s per scenario/stage/block |
| Hydro `Rendi` (MW per m³/s) | `Turbine.production_factor`                     |
| Reservoir `Vmin/Vmax`      | `Reservoir.emin/emax` (hm³)                      |
| Reservoir `Vinic` / `Vfin` | `Reservoir.eini` / `efin`                        |
| `plpfilemb.dat` segments   | `Reservoir.filtration` (volume → loss curve)     |
| `plpvrebemb.dat`           | spillage cost feeding `Reservoir.efin_cost`      |
| `plpminembh.dat`           | per-stage `Reservoir.emin` minimum               |

`--plp-spill-costs` (opt-in, default **off**) additionally prices the
reservoir storage-drain column at the raw `plpvrebemb.dat` `Costo de
Rebalse` (fallback `plpmat.dat` `CVert`), reproducing PLP's `qrb`
objective term `CostoReb·edur/(ScaleObj·FactTasa)` unit-for-unit
($/(m³/s·h), no `--spillway-cost-cap` clamp).  Keep it off outside
PLP-parity studies: pricing physical spill inflates the reservoir
energy-balance duals (marginal water values) wherever spill is active.

#### Seepage segment start volumes (`--seepage-fix`)

PLP and gtopt select the `plpfilemb.dat` segment at the start-of-stage
volume and keep its line for the stage: `q_filt = c_k + s_k·efin`,
`q_filt ≥ 0`.  A segment whose zero crossing `z_k = −c_k/s_k` lies
above its own start volume `v0_k` is negative on `[v0_k, z_k)`: a
stage that starts there must raise the reservoir to `z_k`.  The
break-point does not sit at the level where the fitted line reaches
zero; this is a PLP data artefact, not an operating or
irrigation-agreement rule.

With `--seepage-fix adjust` (default) such a segment keeps its slope
and constant and only its `v0` moves up to `z_k`; every other segment
(slopes, constants, break-points) stays exactly as in PLP, so seepage
is unchanged wherever the PLP segment is valid.  Each corrected segment
logs a WARNING with the reservoir, segment index, original and
corrected `v0`, and the implied floor relative to the segment start.
A segment whose zero crossing lies at or beyond the next break-point is
only warned about.  `--seepage-fix raw` (and `--legacy-profile cen`)
keeps the PLP segments.

On real PLP bases this moves a segment start by under 1 hm³.  It does
**not** remove the per-stage drawdown floors that a curve with several
negative constants implies (each below its own `v0`): with a frozen line, a stage that starts in
segment `k` cannot end below `z_k`, whatever `v0_k` is.  Those floors
belong to the PLP formulation (`seepage_mode = segment_at_start`); gtopt's
default `max_of_lines` evaluates the curve at the end-of-stage volume
(`q ≥ c_k + s_k·efin` for every segment) and has none, while keeping
PLP's seepage values.  `python -m plp2gtopt.seepage_audit
<case.json>` lists the PLP-form floors.

`reservoir_energy_scale` is auto-derived from `emax` so SDDP
state-variable scaling stays well-conditioned; override with
`--reservoir-energy-scale`.

### Storage (`plpess.dat` / `plpcenbat.dat`)

PLP supports two mutually exclusive battery dialects.  See
[Optional storage files](#optional-storage-files-mutually-exclusive)
above for selection rules and the special `DCMod = 2` regulation-tank
case (mapped to `Reservoir`, not `Battery`).

### Soft constraints and slack costs

| PLP feature                          | GTOpt expression                              |
|--------------------------------------|-----------------------------------------------|
| First-tier `falla` cost              | per-demand `Demand.fcost`                     |
| `vrebemb` (spillage cost)            | `Reservoir.efin_cost` per stage               |
| `plpmanem` `emin/emax` per stage     | `Reservoir.soft_emin_cost` slack              |
| `plpminembh` `EmbCostoH` per stage   | `Reservoir.soft_emin` / `soft_emin_cost`      |
| `plpmaness` capacity bands           | per-stage `Battery` `emin/emax/dcmin/dcmax`   |

`--soft-storage-bounds` (default **off**) routes per-reservoir
end-volume slack through the C++ `Reservoir.efin_cost` mechanism
instead of hard constraints.  By default `efin` and the maintenance
`emin` stay hard, as in PLP.

`plpminembh.dat` soft floors use the file's own per-stage cost
(`EmbCostoH`, `leeminembh.f`).  A stage with cost 0 has a free slack in
PLP, so the floor has no effect and plp2gtopt emits nothing for it.
`--soft-emin-cost C` (default 0) is an opt-in fallback price for those
stages; it is not a PLP datum.  A negative value ignores
`plpminembh.dat` altogether.

plp2gtopt adds no hydro penalty that the PLP data does not define.  The
reservoir spillway (storage drain) is free unless `--plp-spill-costs` is
given: a positive cost on the only way out of a full reservoir makes its
water value negative while it spills.

---

## Output Structure

### JSON + Parquet directory layout

A typical conversion produces:

```
my_case/                  ← output directory (-o)
├── my_case.json          ← system / simulation / options config
├── plp2gtopt_state.json        ← every argument (replay: --from-state)
├── README.md                   ← how the case was produced
├── logs/conversion.log         ← DEBUG log of the conversion
├── solvers/                    ← solver parameter files
├── boundary_cuts.csv           ← PLP boundary cuts (when present)
├── Demand/
│   └── lmax.parquet            ← demand time-series
├── Generator/
│   ├── pmin.parquet            ← generator minimum output
│   └── pmax.parquet            ← generator maximum output
├── Flow/
│   └── discharge.parquet       ← hydro inflow data
├── Battery/
│   ├── emin.parquet            ← battery energy lower bounds
│   └── emax.parquet            ← battery energy upper bounds
└── Line/
    ├── tmax_ab.parquet         ← line capacity (direction A→B)
    └── tmax_ba.parquet         ← line capacity (direction B→A)
```

The JSON lives inside the data directory and sets `input_directory: "."`
and `output_directory: "results"`, so `gtopt my_case/my_case.json`
finds its data and writes its results under `my_case/results/`.
With `-f` pointing elsewhere, `input_directory` is the output directory
and results go to `<output-dir>/results`.

---

## ZIP Output (`-z` / `--zip`)

The `-z` flag additionally writes a **ZIP archive** next to the output
directory, `<output-dir>.zip`, bundling the JSON and the whole output
directory:

```bash
plp2gtopt -z -i plp_case -o my_case
# Produces: my_case.zip
```

ZIP layout:

```
my_case.zip
├── my_case.json
└── my_case/              ← every file of the output directory
    ├── my_case.json
    ├── Demand/
    │   └── lmax.parquet
    └── Flow/
        └── discharge.parquet
```

This archive is directly compatible with **gtopt\_guisrv** (upload via the GUI)
and **gtopt\_websrv** (submit via the REST API).

---

## Conversion Statistics

After a successful conversion `plp2gtopt` logs statistics (at INFO level)
similar to the pre-solve statistics printed by the `gtopt` solver:

```
=== System statistics ===
  System name     : plp2gtopt
=== System elements  ===
  Buses           : 2
  Generators      : 3
  Generator profs : 1
  Demands         : 2
  Lines           : 1
  Batteries       : 0
  Converters      : 0
  Junctions       : 2
  Waterways       : 1
  Reservoirs      : 1
  Turbines        : 1
=== Simulation statistics ===
  Blocks          : 8760
  Stages          : 5
  Scenarios       : 2
=== Key options ===
  use_single_bus  : False
  scale_objective : 1000
  demand_fail_cost: 0
  input_directory : .
  annual_discount : 0.1
=== Conversion time ===
  Elapsed         : 1.234s
```

Use `-l DEBUG` to see which individual `.dat` files are being parsed and their
parsing results.

---

## Error Messages

| Situation | Error message |
|-----------|---------------|
| Input directory missing | `Input directory does not exist: 'plp_case/'` |
| Required `.dat` file missing | `Required file not found: …/plpblo.dat` |
| Invalid data format in a `.dat` file | `Invalid data format: …` |
| Mismatched hydrology/probability counts | Number of `-p` values must match `-y` |

---

## Integration with gtopt\_guisrv and gtopt\_websrv

### gtopt\_guisrv (browser GUI)

1. Convert and ZIP:
   ```bash
   plp2gtopt -z -i plp_case -o gtopt_case
   ```
2. Start the GUI: `gtopt_guisrv`  (opens at `http://localhost:5001`)
3. Click **Upload case** and select `gtopt_case.zip`.
4. Edit parameters if needed, then click **Solve**.

### gtopt\_websrv (REST API)

Submit the ZIP directly:

```bash
curl -X POST http://localhost:3000/api/solve \
  -F "file=@gtopt_case.zip"
```

The server runs the GTOpt solver and returns a results ZIP containing the
solution files.

---

## Example: Converting a 2-Year Hydro Case with 2 Scenarios

Suppose you have a PLP case directory `plp_case/` containing 24 monthly
stages (2 years) with hydro plants, thermal generators, and two hydrology
scenarios (dry and wet).

```bash
# Convert with 2 hydrology scenarios, 10% discount rate (Kirchhoff is on by
# default; -k only makes it explicit)
plp2gtopt \
  -i plp_case \
  -o my_case \
  -n my_case \
  -s 24 \
  -y 1,2 \
  -p 0.6,0.4 \
  -d 0.10 \
  -k \
  -z

# This produces:
#   my_case/my_case.json — main planning configuration
#   my_case/                   — Parquet time-series data
#   my_case.zip                — bundled archive

# Solve with gtopt
gtopt my_case/my_case.json

# Or upload the ZIP to the GUI service
gtopt_guisrv  # then upload my_case.zip in the browser
```

The conversion statistics will show the full system inventory — buses, thermal
and hydro generators, demands, lines, junctions, waterways, reservoirs, and
turbines — along with the simulation structure (blocks × stages × scenarios).

---

## Test fixture library

`scripts/cases/` ships a graded set of PLP cases used by the parser
unit tests, the integration suite, and the smoke tests:

| Fixture                       | Purpose                                                              |
|-------------------------------|----------------------------------------------------------------------|
| `plp_dat_ex/`                 | Minimal valid `.dat` collection (one of every required file)         |
| `plp_min_1bus/`               | Single-bus toy case (smoke test for the JSON pipeline)               |
| `plp_min_2bus/`               | Two-bus + one line                                                   |
| `plp_min_hydro/`              | One reservoir, one turbine, AR-1 inflow                              |
| `plp_min_hydro_ms/`           | Multi-stage hydro with maintenance                                   |
| `plp_min_reservoir/`          | Reservoir-only flow path                                             |
| `plp_min_battery/`            | Standalone battery (`plpcenbat.dat`)                                 |
| `plp_min_bess/`               | BESS via `plpess.dat` (DCMod = 0)                                    |
| `plp_min_ess/`                | ESS via `plpess.dat` (DCMod = 0)                                     |
| `plp_min_cenre/`              | Renewable profile generator                                          |
| `plp_min_filemb/`             | Reservoir filtration curves                                          |
| `plp_min_mance/` `_manli/`    | Maintenance schedules for centrals / lines                           |
| `plp_hydro_4b/`               | 4-bus hydro benchmark                                                |
| `plp_bat_4b_24/`              | 4-bus, 24-block battery scheduling                                   |

Each fixture is a self-contained directory of `.dat` files; running
`plp2gtopt -i scripts/cases/<fixture> -o /tmp/gtopt_<fixture>` then
`gtopt --lp-only /tmp/gtopt_<fixture>/gtopt_<fixture>.json` is the
canonical end-to-end smoke test.

The realistic 2-year PLP case (`plp_case_2y`) and its converted GTOpt
counterparts (`my_case`, `my_case_fs`) are not shipped with
GTOpt; the tests that use them look them up under `$GTOPT_CASES_DIR`
and skip when it is unset.

---

## Limitations and known gaps

| Area                          | Status                                                                |
|-------------------------------|-----------------------------------------------------------------------|
| Multi-segment thermal bid     | Cost segments collapsed to a per-stage scalar `gcost`                 |
| Forced-outage stochasticity   | `FFalla` flag honoured for capacity, not for stochastic failure draws |
| AR-P inflow draws             | GTOpt's own SDDP engine generates samples; PLP `plpaflemb.dat` is read but not directly passed through |
| Multi-currency studies        | Single `currency` per planning; PSR-style multi-currency cases collapse to the reference currency |
| Calendar-aware stage hours    | `plpblo.dat` durations honoured; per-month nominal mapping when blocks are missing |

---

## See Also

- [SCRIPTS.md](../scripts-guide.md) — overview of all GTOpt Python scripts
- [PLANNING\_GUIDE.md](../planning-guide.md) — GTOpt planning concepts
  (stages, blocks, scenarios, expansion)
- [INPUT\_DATA.md](../input-data.md) — GTOpt input file format reference
- [sddp2gtopt](sddp2gtopt.md) — sister tool for PSR SDDP cases
- [pp2gtopt](pp2gtopt.md) — convert pandapower networks to GTOpt
- [ts2gtopt](ts2gtopt.md) — project hourly time-series onto GTOpt horizons
- PLP is maintained by the Chilean system operator; its model page,
  documentation and releases are at the
  [CEN][cen-plp-models]. The formats documented here were derived from
  the PLP `lee*.f` readers.

[cen-plp-models]: https://www.coordinador.cl/operacion/documentos/modelacion-del-sen/modelos-para-la-planificacion-y-programacion-de-la-operacion/

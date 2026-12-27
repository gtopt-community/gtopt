# plp2gtopt — PLP to GTOpt Converter

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Converts a **PLP** (*Programación de Largo Plazo*) case directory into the gtopt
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
| `--compress-csv {auto,never,always}` | `auto` | With `-F csv`: tables >= 4 KiB (aperture tables included) as `<name>.csv.zst`; `always` every table, `never` plain (`$GTOPT_COMPRESS_CSV`; [Compressed CSV files](../input-data.md#compressed-csv-files)) |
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

### Snowmelt (deshielo) dependence

PLP marks its snowmelt stages with `FDesh = T` in `plpeta.dat`
(`FDepHidEta`, `leeeta.f`; in the CEN files hydrological months 7..12 =
October..March).  On those stages PLP keeps every simulation on its own
hydrology class:

- the future cost weighs only the simulation's own future-cost column
  (identity transition, `plp-fijasimu.f`, `defprbpd.f`); the other
  stages use uniform weights `1/N`, so the melt class is drawn at the
  winter-to-snowmelt boundary and persists through the melt season;
- the backward openings of the snowmelt-dependent inflows are the
  simulation's own class (`plpidape.dat`) instead of the mixed
  hydrologies of `plpidap2.dat` (pluvial plants, `Hid_Indep = T` in
  `plpcnfce.dat`, keep the mixed openings).

The converter rebuilds the stochasticity instead (owner decision
2026-12-10); there is no plain option for the snowmelt model:

| Mode | Snowmelt (`FDesh = T`) stages |
|---|---|
| default (rebuild) | Nothing is flagged: every backward aperture re-draws every inflow (stagewise independent), from the `plpidap2.dat` set.  A hydrology that the `plpidap2.dat` list of an `FDesh` stage repeats (a repeated block) gives its probability to the full set of PLP hydrologies (the distinct `source_scenario` of `aperture_array`), shared by the `scenario_array` weights when they weigh all of them, else uniformly; the hydrologies listed once keep their own probability. |
| `--legacy-profile cen` (keep) | PLP / CEN parity: `FDesh` → `Stage.dependent_hydrology`, `Hid_Indep` → `Flow.independent_hydrology`, `sddp_options.dependent_hydrology_mode = persistent` (the apertures of a flagged stage re-draw only the rain-fed inflows, the phase prices the scene's own future-cost column, PLP's `FijaVar`).  Repeats are merged, not rebuilt.  `gtopt --set sddp_options.dependent_hydrology_mode=apertures` keeps the aperture rule without the pricing at run time. |

**Scene exchange groups.**  The converter writes `Scene.exchange_group`
(`gtopt_shared.scene_exchange`): scenes of different
hydrologies share the same future when every phase $t \ge 1$ draws the
common apertures, so the default conversion gives one group and
`cut_sharing_mode = one_phi` is valid if you ask for it; the default is
`none` (every scene keeps its own cuts).  Under `--legacy-profile cen`
the deshielo phases keep each scene's own hydrology: every scene is its
own group, the log says why (`phases 20-25: snowmelt (legacy deshielo,
--legacy-profile cen): ... WARNING: an incorrect stochastic model, not
the converter default`), the default there is
`multicut`, and a requested `one_phi` is kept with a warning: its cuts are
then an approximation.  Phases without apertures and per-scene boundary cuts split
the scenes too.  gtopt re-checks the groups against the data at load
time (`sddp_options.exchangeability_check = input`).

**Known limit: `none` with terminal cuts can lose the cuts of the first
iterations.**  When an infeasible aperture is wetter than every feasible
one of its phase, or an aperture solve fails, that phase gives no
optimality cut, because with terminal cuts gtopt knows no lower bound of
the future cost.  If the phase has no older cut, the phases before it of
the same scene get none either, and the log says
`N optimality cut(s) not built: ... still pinned at 0`.  The results stay
valid, but the run needs more iterations, and the loss grows with the
number of hydrologies: in a 2-year case with the network, 24 % of the
cuts of the first iteration with 4 hydrologies and 72 % with 18.  With
`multicut` or `one_phi` the cuts of the other scenes avoid the chain.

In every stage and in both modes, a hydrology listed several times in a
phase (a repeat by hand in `plpidap2.dat`, or a phase that spans several
PLP stages) becomes ONE aperture whose probability is the summed weight
of its copies; distinct hydrologies keep their accumulated probability.
Per stage the probability of hydrology h is (copies of h) / (list
length); a phase covering several stages takes the entry-weighted mean
(Σ n_s · p_s(h) / Σ n_s, n_s = list length of stage s).  Each phase lists
every hydrology once, wettest → driest, and carries the probabilities in
`Phase.aperture_probabilities` (parallel to `Phase.apertures`) when they
are not uniform; uniform lists keep gtopt's default weight
(`probability_factor`) and omit the field.  The rule lives in
`gtopt_shared.aperture_merge`, shared with `gtopt_daily`.  gtopt 1.5.0
ranks the list again itself (`sddp_options.aperture_order = "auto"`, the
default for every case, an index over the list); set `aperture_order =
"given"` by hand to keep plp2gtopt's order.  plp2gtopt does not write the
option, so its output still loads in gtopt 1.4.0.

**Deshielo warning.**  A stage is a deshielo stage when `plpeta.dat`
marks it `FDesh = T` or when a simulation of `plpidape.dat` lists one
hydrology (its own) for every aperture of the stage; the default
rebuilds the repeated `plpidap2.dat` block of every such stage.  Each run
that finds one logs ONE warning: the number of stages and phases, which
stages, and how the repetition shows in each file (`FDesh`, `plpidape`
own hydrology, `plpidap2` repeats such as `25x h101 + 2 distinct`).  The
default says `CORRECTED`: the apertures were rebuilt
stagewise-independent because the repeated per-scene hydrology is wrong.
`--legacy-profile cen` says `KEPT as PLP does ... INCORRECT and only for
comparison with PLP`.  `--log-level DEBUG` adds one line per stage.
Repeats in `plpidap2.dat` outside the deshielo stages are operator
weights: merged and logged at INFO.

`Phase.hydro_dependent` is not written by plp2gtopt: the stage flags
carry the same information per PLP stage.  `gtopt_daily` takes the
snowmelt stages from `Stage.dependent_hydrology` (legacy base) or from
`plpeta.dat` of the input directory recorded in `plp2gtopt_state.json`
(default base).

### Planning method and SDDP options

| Flag | Default | Description |
|------|---------|-------------|
| `-M, --method METHOD` | `cascade` | `cascade` (5 LP levels: warmup, uninodal, transport, full_network_lossless, full_network — the lossless full network converges the Kirchhoff policy before line losses are priced; every level states `model_options.lossless`: `true` on the four relaxation levels, the case's value, default `false`, on `full_network`, since levels inherit `model_options` cumulatively), `cascade-reduced` (L1/L2 on reduced grids from `gtopt-net`), `sddp` (one phase per stage), `monolithic` (`mono` is a deprecated alias) |
| `--cut-sharing-mode MODE` | `none` (SDDP / cascade); `multicut` under `--legacy-profile cen` | `none`: every scene keeps its own cuts, each one the average over the backward apertures (without apertures a warning says the cost is a lower bound). `one_phi`: one future-cost variable per phase, every cut serves every scene (textbook SDDP; only valid when the scenes face the same future). `multicut`: one future-cost variable per scene, priced at its probability, as PLP. Also `exchangeable`, `markov` (experimental; needs Markov data this tool does not write) |
| `--forward-sampling-mode MODE` | gtopt (`persistent`) | `persistent` or `resampled` |
| `--integer-cuts-mode MODE` | gtopt (`none`) | `none` or `strengthened` (one extra MIP solve per cut; MIP solver needed) |
| `--boundary-cuts-mode MODE` | `phi_expectation` when cut files exist | How the `plpplaem` / `plpplem` boundary cuts load: `noload`, `separated`, `combined`, `phi_expectation`, `average` (per PLP iteration, the equal-weight average of the plane cuts on one α) |
| `--boundary-cut-filter FILTER` | not set (gtopt: `none`) | FutureCost `cut_filter`: `dominated` drops the cuts dominated on the terminal-volume box (same optimum, fewer rows) |
| `--boundary-max-iterations N` | gtopt (0 = all) | Keep only cuts of the last N PLP iterations |
| `--cuts-govern-terminal` / `--no-...` | on | With `combined` cuts, drop the soft `efin` slack of cut-covered reservoirs so the cuts alone value the end volume |
| `--no-boundary-cuts` | off | Write no `boundary_cuts.csv` and no `FutureCost` |
| `--cut-sign-key KEY` | — | Minisign secret key (`gtopt-cuts keygen`): sign the `boundary_cuts.csv` manifest (status `imported`).  Without it the cuts are written `uncertified`, with a warning.  See [Cut auditing](../cut-auditing.md) |
| `--cut-validate TAIL_CASE` | — | Costly opt-in lower-bound check of the boundary cuts: solve the tail planning JSON at sampled reservoir states and refuse invalid cuts; with `--cut-sign-key` the status becomes `validated` |
| `--cut-format {text,parquet}` | `text` | `parquet` also writes `boundary_cuts.parquet` with the manifest and signature embedded and points the `FutureCost` at it |
| `--no-cut-manifest` | off | Do not write the `boundary_cuts.csv` audit manifest |
| `--terminal-volume-policy P` | `clamp` | End-of-horizon `efin` from PLP `VolFin`.  `clamp`: previous behaviour, but an `efin` above the last-stage `emax` is clamped (warning), and CFUE reservoirs without cuts that keep a hard `VolFin` are listed in a warning.  `plp`: PLP's rules — a CFUE reservoir no loaded cut covers gets no `efin` (PLP pins only non-CFUE reservoirs, `volfinem.f`), the `plpmanem` last-stage override applies with or without cuts, plus the clamp; use it for monolithic runs without cuts whose `VolFin` is unreachable (e.g. some CEN PLP cases).  `legacy`: the previous behaviour exactly |
| `--alias-file JSON` | — | `{old_name: new_name}` renames applied to the cut-file header |
| `--min-iterations N` | gtopt (`1`) | Minimum SDDP iterations before any stop test |
| `--convergence-confidence P` | gtopt (`0`, off) | Confidence level of the statistical stop test; `0` disables it |
| `--stationary-tol TOL` | gtopt | Relative gap change that counts as stationary |
| `--stationary-window N` | gtopt (`4`) | Look-back window of the stationary test |
| `--solver-invariant` | off | SDDP / cascade: barrier without crossover in forward and backward solves (reproducible across memory modes, slower) |
| `--cascade-l0-hydrology {p0,pNN,legacy}` | `p0` | `cascade` / `cascade-reduced` L0 (fast deterministic Benders: one aperture per phase, `forward_scenes = 1`).  `p0`: the wettest aperture (`head`); `pNN`: the aperture at exceedance probability NN/100 (`aperture_quantile`, `p10` = P10); `legacy`: the pre-1.5 L0 (`head`, every scene).  See [cascade, Fast deterministic L0](../methods/cascade.md#33-fast-deterministic-l0) |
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
| `--loss-thermal-cost EPS` | gtopt (`0.1`) | $/MWh on the loss columns; `0` disables |
| `--lift-line-caps NAME[=FACTOR]` | — | Widen `Line.loss_envelope` of the named lines: `L1=FACTOR,L2` (default factor 2.0; repeatable, globs; `L1:FACTOR` deprecated) |
| `--controllable-pst off\|on\|CSV` | on (`off` under `--legacy-profile cen`) | Mark phase-shifting transformers as controllable (`Line.phase_shift_mode = "controllable"`, angle range from the table); `off` keeps PLP's fixed reactance, and an explicit flag wins over the legacy profile.  `on` (or the bare flag): the bundled cited `plp2gtopt/data/cl_pst.csv` (S/E Cerro Navia 220 kV `CNavia220->CNavia220_Aux_D`, ±18.5° no-load nameplate, CEN Infotécnica); else a CSV with `name, phase_shift_min_deg, phase_shift_max_deg[, reactance][, source]`.  `reactance` [Ω] blank keeps PLP's X (Cerro Navia: PLP's 10 Ω; nameplate 10.9 Ω per unit, about 5.4 Ω for the two units in parallel, noted in the CSV for a sensitivity).  A table row overrides PLP's branch type: `LinDC = F` (fixed X, e.g. plp_5y) and `LinDC = T` (ideal controllable-flow branch without a KVL row, e.g. the CEN Oct-2026 PLP) both become a KVL line with the cited angle range; with `off` / `--legacy-profile cen` each keeps PLP's own mapping |
| `--relocate-centrals default\|none\|CSV` | `default` (`none` under `--legacy-profile cen`) | Move centrals / batteries whose PLP bar is not at their physical site, with a warning per move; see [Central / battery bar relocation](#central--battery-bar-relocation---relocate-centrals) |
| `--relocate-min-confidence high\|medium\|low` | `high` | Lowest table confidence applied; lower rows are only listed in the report |
| `--fix-battery-bus cnfce\|cenbat` | `cnfce` (`cenbat` under `--legacy-profile cen`) | Battery bar when `plpcenbat.dat` `BatBar` and `plpcnfce.dat` `Barra` disagree |
| `--fix-battery-charge on\|off` | `on` (`off` under `--legacy-profile cen`) | Swap crossed `plpcenbat.dat` charge centrals (`BAT_A` charging from `B` and `BAT_B` from `A`) |
| `--line-override SPEC` | — | Replace `plpcnfli.dat` data of a line (repeatable): `NAME:tmax=400,x=14.2` or a CSV with `name` + any of `tmax`, `tmax_ab`, `tmax_ba`, `x`, `r`, `voltage`; see [Network data repairs](#network-data-repairs) |
| `--trafo-rating-repair MODE` | `off` | `raise`: lift the rating of transformers whose `X/V²·tmax` is below `--trafo-xpu-min` (default 0.05 p.u.) to `--trafo-xpu-target / (X/V²)` (default 0.10 p.u.) |
| `--plp-legacy` | off | PLP-parity bundle: `method=sddp`, `line_losses_mode=piecewise_direct`, explicit `use_line_losses=true`, `pasada_mode=flow-turbine`; explicit flags still win |

### Costs, demand and reserves

| Flag | Default | Description |
|------|---------|-------------|
| `--demand-fail-cost COST` | cheapest falla cost | Global `model_options.demand_fail_cost` (the VOLL); unset = the cheapest falla cost of the case, see [Failure tiers](#failure-tiers---falla-segments); required when the case has no falla central |
| `--falla-segments {first,all,split}` | `first` | PLP failure tiers (see [Failure tiers](#failure-tiers---falla-segments)) |
| `--reserve-fail-cost COST` | not set | Reserve shortfall penalty, $/MWh |
| `--scale-objective FACTOR` | `1000` | Objective scaling factor, written verbatim for every method (PLP's `ScaleObj`; `1` turns it off) |

### Hydro and storage

| Flag | Default | Description |
|------|---------|-------------|
| `--pasada-mode {auto,hydro,flow-turbine,profile}` | `auto` | Run-of-river centrals: per-central (`auto`: solar/wind look-alikes → profile, hydro → flow + turbine), full topology, flow + turbine, or profiles.  Deprecated hidden aliases: `--pasada-hydro` = `hydro`, `--no-pasada-hydro` = `profile` |
| `--tech-detect` / `--no-tech-detect` | on | Detect technology from central names (`_FV` → solar, `_EO` → wind, …) |
| `--tech-overrides NAME=TYPE` | — | `NAME=TYPE` pairs (repeatable, globs; `name:type` deprecated), or a `.json` / `.csv` file |
| `--mance-split {off,auto,xlsm}` | `off` | Move `plpmance.dat` maintenance derates into `Generator.outage_fraction` (`f = 1 − Pmax/Pnom`, `pmax`/`pmin` back at the nominal unit). `auto`: thermal centrals, stage-uniform `Pmax < Pnom`, leading / trailing zero runs (entry / retirement) and all-zero centrals excluded. `xlsm`: the same rule on the centrals listed in the workbook's `Mant.Mayor…` (or `MantCEN`) sheet. Pair with `model_options.outage_reserve_mode` |
| `--mance-xlsm FILE` | — | PLP input workbook for `--mance-split xlsm` |
| `--pmin-clamp {clamp,raw}` (alias `--hydro-pmin`) | `clamp` | PLP has no unit commitment, so a PLP `Pmin` is an always-on `Generator.pmin` on purpose (hydro: minimum downstream / ecological flow; thermal: forced minimum consumption, e.g. inflexible / take-or-pay gas). `clamp` caps it per block at the available `Pmax` (`plpmance` maintenance, entry, retirement; `Pmax = 0` → `0`) for every central type and logs each clamped unit; `raw` writes it unchanged |
| `--thermal-pmin {keep,drop}` | `keep` | `Pmin` of non-hydro (PLP `termica`) centrals: `keep` writes it as PLP does; `drop` (opt-in) omits the positive floor and logs each unit. Hydro `Pmin` is never dropped |
| `--tech-list` | — | List the known technology types and exit |
| `--soft-storage-bounds` / `--no-...` | off | Reservoir `efin` / `emin` soft (slack at `efin_cost`) instead of hard |
| `--spillway-cost-cap COST` | `500.0` | Cap (\$/hm³) on the spill-derived `efin_cost` / `soft_emin_cost` (soft bounds only; `0` = no cap; the Costo de Rebalse, \$/(m³/s·h), is converted ÷0.0036 and CVert, \$/dam³, ×1000 before the cap); `--vert-cost-cap` is an alias |
| `--rules-mode {hard_first,legacy}` | `hard_first` | Hydro rules policy, see [Hard-first hydro rules](#hard-first-hydro-rules-rules-mode) |
| `--infeasible-rules {adjust,split}` | `adjust` | A rule no operation meets in some hydrology: clip it to the deliverable level (`adjust`), or keep that level hard and price the remainder at `--rule-split-cost` (`split`) |
| `--pmin-min-flow {on,off}` | `on` | `hard_first`: a hydro `Pmin` that encodes a minimum river flow becomes a hard minimum flow on turbine + spill, see [Hard-first hydro rules](#hard-first-hydro-rules-rules-mode) |
| `--soft-efin {on,off}` | `on` | `hard_first`: a reservoir end-of-horizon target (`efin`) is soft, its shortfall priced at `efin_cost` = VOLL x energy factor (USD/hm³; VOLL = mean cheapest `falla` rung, energy factor = cascade production factor down to the next reservoir).  Only `efin`: `plpmanem` `emin` stays hard (`plpminembh` floors are always soft, see below).  `off` = hard, screened `efin` |
| `--invernada-embalsar {priced,hard}` | `priced` | `hard_first`, Maule 1947 art. 8: `priced` keeps PLP's storing slack of La Invernada (`qhinv`, FlowRight `invernada_embalsar`) open, priced energy-equivalent (boundary-cut water value of the Invernada reservoir, else VOLL x energy factor, USD/(m³/s·h)); `hard` closes it, which has no feasible point when turbine + seepage pass less than the inflow |
| `--eco-flow-mode {cap,hard,soft,volume,reach,drop}` | `cap` | `plpmanqeco.dat` ecological minimum flows (turbine + spill to the same river), default for every central: `cap` = min(QMin, same-stage natural inflow upstream), hard; `hard` = QMin; `soft` = QMin with the shortfall priced at `--eco-flow-fcost`; `volume` = the `cap` floor further reduced when a reference reservoir is low; `reach` = the `cap` floor capped per stage by the water that can physically reach the central (upstream outages); `drop` = ignore the file with a warning (before). See [Ecological minimum flows](#ecological-minimum-flows-plpmanqecodat) |
| `--eco-flow-mode-for CENTRAL=MODE` | — | Per-central override of `--eco-flow-mode` (repeatable, comma pairs, globs; `CENTRAL` = a central of `plpmanqeco.dat`) |
| `--eco-flow-vol-ref CENTRAL=RESERVOIR` | nearest upstream reservoir | `volume`: the reservoir (a name) whose volume relaxes the floor of `CENTRAL` (repeatable, comma pairs, globs) |
| `--eco-flow-vol-threshold FRACTION` | `0.2` | `volume`: fraction of the usable storage above which the full floor applies |
| `--eco-flow-vol-threshold-for CENTRAL=FRACTION` | the global value | Per-central `--eco-flow-vol-threshold` (repeatable, comma pairs, globs) |
| `--eco-flow-fcost COST` | FlowRight fail cost | Shortfall penalty of the ecological minimum, USD/(m³/s·h) (`Waterway.fmin_fcost`): used by `soft`; with `cap` it makes the capped floor soft; ignored by `volume` (warning) |
| `--rule-split-cost COST` | `0.1` | Tie-breaker of `split`: USD/hm³ (volume floors), USD/(m³/s·h) (flows) |
| `--battery-cost-eps EPS` | `0.1` under `hard_first`, unset under `legacy` | `model_options.battery_cost_eps` (USD/MWh); `hard_first` also writes `loss_thermal_cost = 0.1` unless `--loss-thermal-cost` is given |
| `--soft-emin-cost COST` | `0.0` | Fallback price (\$/dam³, as the file's `EmbCostoH`; written ×1000 as \$/hm³) for zero-cost `plpminembh.dat` stages (`--rules-mode legacy`); negative ignores the file |
| `--auto-water-fail-cost` / `--no-...` | on | Derive reservoir `efin_cost` / `soft_emin_cost` and `FlowRight.fail_cost` from max(falla cost) + 1 $/MWh |
| `--water-fail-cost $/MWh` | — | Manual anchor for the above (wins over the auto value) |
| `--flow-right-fail-cost COST` | from `plpmat.dat` `CCauFal` | `FlowRight` slack price in \$/dam³ (unit of `CCauFal`; × 3.6 → \$/(m³/s·h)) |
| `--drop-spillway-waterway` / `--no-...` | off | No `_ver` spill waterway; a junction drain takes the surplus |
| `--vrebemb-as-sink` / `--no-...` | off | `plpvrebemb.dat` centrals spill to a `<name>_ocean` drain without `fmax` / `fcost` |
| `--plp-spill-costs` / `--no-...` | off | Price the spill at `plpvrebemb.dat` `Costo de Rebalse` (fallback `CVert`) for PLP parity |
| `--spill-om-cost USD_PER_HM3` | `0.1` | `model_options.spill_om_cost`: reservoir-gate spill O&M tie-break, added on top of the `--plp-spill-costs` prices (also under `--legacy-profile cen`); `0` writes `0` (off). See [usage](../usage.md#reservoir-spill-om-cost) |
| `--reservoir-flow-estimate` / `--no-...` | on | Reservoir extraction bounds from the hydraulic topology instead of generic defaults |
| `--spill-destination {sink,downstream}` | `sink` (owner decision 2026-12-06) | Where reservoir spill goes: `sink` = leaves the system at cost 0 (no `spill_junction`; `VertMax > 0` reservoirs spill on their drain capped at `VertMax`, no `_ver` arc); `downstream` = legacy PLP `ser_ver` routing (`spill_junction`, CVert-priced `_ver` arc of `VertMax > 0` reservoirs) |
| `--spill-downstream NAMES` | `''` (none) | Reservoirs routed downstream (turbinable) even under `sink`.  Default none: spill leaves the generating chain, so the LP never spills below vmax for profit (owner rule 2026-12-23).  `--legacy-profile cen` selects the pre-2026-12-23 CEN head ponds `PEHUENCHE,PANGUE,PILMAIQUEN,CIPRESES`; repeatable, globs, case-insensitive, `CL_` prefix ignored |
| `--spillway-capacity {source,default,none}` | `source` | `spillway_capacity` written explicitly on every drain: `source` = PLP `VertMax` (finite, > 0), else the cited table `plp2gtopt/data/cl_spillway_capacity.csv` (name, m³/s, source URL, date), else a 6000 m³/s filler (logged with the reservoir names; **not** a legal or physical limit: no law or regulation sets such a cap); `default` = the filler everywhere; `none` = legacy (VertMax only, else the C++ default).  PLP's reservoir rebalse `qrb` has no upper bound (`genpdreb.f`), so PLP gives no spillway capacity |
| `--spill-mode {free,overflow,overflow_mip}` | `free` | `Reservoir.spill_mode` of every drained reservoir; the overflow modes map `plpvrebemb.dat` `VolReb` to `spill_crest` when below `emax` |
| `--spill-profile {auto,uniform,free}` | unset | `model_options.reservoir_spill_profile`: spill over the blocks of a stage (gtopt default `auto`: one flow per non-chronological stage, as PLP) |
| `--storage-cap-margin HM3` | `0.01` with a Laja or Maule agreement, else unset | `model_options.storage_cap_margin`: margin over the volume cap of reservoirs and water rights inside a stage, so that a full storage has one water value; `0` = the exact caps, as PLP |
| `--pehuenche-spill-route {direct,plp}` | `direct` | PEHUENCHE spill target: `direct` = the COLBUN junction (Melado → Maule → Colbún; owner decision 2026-12-06); `plp` = PLP SerVer `CMNTronco`, which could feed the Maule Norte canal plants (BPasoNevado) that real Melado spill never reaches |
| `--cipreses-outlet {river,capped,plp}` | `river` | CIPRESES (Laguna La Invernada) non-turbine release: `river` = a cost-free controlled-release waterway `CIPRESES_outlet` (spillway gate + tunnel valve) to the river at `B_C_Isla` (PLP SerVer), capped at the sourced spillway capacity (400 m³/s, ENDESA 1955), the drain becoming an overflow spillway (spills only when full; owner decision 2026-12-23); the outlet serves the Invernada rights and the Res. 105 / irrigation-deficit rows like the turbine; `capped` = the same outlet capped at the cited capacity of `plp2gtopt/data/cl_outlet_capacity.csv` (errors until a row exists); `plp` = the drain carries the release (parallel to the turbine) |
| `--flow-ramp NAME:KEY=VAL,...` | — | Attach a hydro `flow_ramp` (ramp_up / ramp_down [m³/s per h], daily_band / initial_flow [m³/s], soft, penalty, energy_factor) to the turbine (else waterway) NAME; repeatable.  No PLP file carries a flow ramp |
| `--ralco-net-drawdown` / `--no-ralco-net-drawdown` | on | Emit the `plpralco.dat` limits with `applies_to = net_drawdown` (PLP `qe`: stage-average turbine + spill net of inflows), so spill cannot bypass them; `--no-...` caps only the turbine flow of each block |
| `--disable-discharge-limit-for NAMES` | — | Skip the `plpralco.dat` discharge-limit row of these reservoirs (repeatable, globs) |
| `--cenpmax-form {range,point-slope}` | `range` | How `plpcenpmax.dat` constants are read: `range` = PLP `FPmaxvol` intercept form on `[V_i, V_i+1)`, converted to point-slope production-factor segments (non-concave curves warn); `point-slope` = raw copy (pre-fix, under-states Pmax) |
| `--soft-min-flows [PATH_OR_NAMES]` / `--no-soft-min-flows` | on (bundled whitelist) | Minimum-flow obligations (generator `pmin` of whitelisted centrals, waterway `fmin`) as soft `FlowRight`s (hard again under `--rules-mode hard_first`); `--pmin-as-flowright` / `--no-pmin-as-flowright` are deprecated aliases |
| `--embed-reservoir-constraints` / `--no-...` | off | Seepage, discharge-limit and production-factor arrays inside each reservoir |
| `--reservoir-scale-mode {plp,auto}` | `auto` | Reservoir `energy_scale` from gtopt's auto scaling or from PLP `FEscala` |
| `--coupler-mode {tie,raw}` | `tie` | `tie`: bus couplers / corridor aux-bus ties with a placeholder reactance (`\|X\|/V²` below gtopt's tie floor, or below 1/50 of their kV-class median with `X/R < 3`) are written as gtopt's explicit zero-impedance tie (`reactance: 0`, lossless; ratings, uids and buses kept), so gtopt neither warns about them nor flags them as kV-class outliers; `raw`: PLP reactances verbatim |
| `--pricing-nodes` / `--no-pricing-nodes` | on | CEN pricing-node metadata (no LP effect, [input data §3.0b](../input-data.md#30b-pricing-nodes-optional)): `pricing_node_key` (BARRA_TRANSF) on the buses of `gtopt_shared/data/cen_pricing_nodes.csv`, `pricing_node: false` on its auxiliary / fictitious / collector buses; every other bus stays a pricing node by default.  A case with under half of its buses in the map is left untouched |
| `--pricing-node-map CSV` | — | pricing-node map instead of the bundled one (columns `model_bus`, `pricing_node_key`, `status`; `#` comment lines allowed) |
| `--seepage-anchor {floor,emin}` | `floor` | Volume where the first seepage segment is anchored at `q = 0` (continuity with segment 2 kept): `floor` = the LP's end-of-stage volume floor (`emin` under the `strict_storage_emin = true` plp2gtopt writes, 0 under the lax mode), so the line is never negative where `efin` can go and gtopt reports no hidden volume floor; `emin` = `q(emin) = 0` (before 2026-12-06; `--legacy-profile cen`) |
| `--seepage-fix {adjust,raw}` | `adjust` | `adjust`: a seepage segment whose line is negative at its own start volume `v0` gets `v0` moved up to its zero crossing (slope, constant and every other segment kept), with a WARNING per corrected segment; `raw`: keep the PLP segments |
| `--seepage-auto-scope {on,off,convex_hull}` | `on` (owner decision 2026-12-06) | With `--seepage-mode` unset: `on` scopes `seepage_mode = segment_at_start` via `seepage_mode_reservoirs` to the reservoirs whose seepage curve is not convex, the rest keep `max_of_lines`; `convex_hull` scopes gtopt's `convex_hull` form instead (chord below, curve above; fixed rows, so SDDP cuts built at one trial volume stay valid at another; needs a gtopt with that mode); `off` = `max_of_lines` everywhere plus a WARNING per non-convex curve (see Seepage) |
| `--seepage-hull-reservoirs LIST` | `CIPRESES` | Reservoirs whose seepage stays on gtopt's `convex_hull` form whatever `--seepage-mode` / `--legacy-profile cen` select (`none` = no exception, set by `--legacy-profile cen`). CEN CIPRESES: the PLP segment frozen at the start-of-stage volume limits the volume to 19.75 hm³ when a stage starts below 13 hm³, unless the excess seepage can leave (`--seepage-overflow`) |
| `--seepage-overflow {sink,spill}` | `sink` | Seepage the receiving outlet cannot carry (CIPRESES filtration above Ojos de Agua's 20.1 m3/s): `sink` = a free drain on the seepage junction (the excess leaves the basin); `spill` = a cost-free waterway with the same cap to the reservoir's spill junction (CIPRESES: `B_C_Isla`), so the water stays in the basin |
| `--seepage-mode {max_of_lines,segment_at_start}` | unset (gtopt: `max_of_lines`; non-convex curves scoped to `segment_at_start` by `--seepage-auto-scope on`) | Writes `model_options.seepage_mode`: `max_of_lines` = curve at the end-of-stage volume, no per-stage floor; `segment_at_start` = PLP's segment frozen at the start-of-stage volume.  Unset: see `--seepage-auto-scope` |
| `--cenpmax-mode {off,discharge_limit,production_factor}` | `off` | `plpcenpmax.dat` Pmax(V) curves.  `off` (default): ignored.  In PLP, `plpcenpmax.dat` recovers both the pmax and the efficiency so that the pmax each plant sees is the one `plpmance.dat` defines (all centrals); in gtopt the plant takes the `plpmance.dat` / base pmax directly, so `plpcenpmax.dat` is not needed.  `discharge_limit` (explicit only, not in `--legacy-profile cen`) = flow cap `q <= min(Pmax(V), PotMax) / Rendi` (intercept form, range segments, no cap below the first breakpoint) as one turbine `ReservoirDischargeLimit` per curve, turbine flow cap `PotMax / Rendi`; `production_factor` = legacy: the curve over `PotMax / Rendi` becomes the production factor, min-merged with `plpcenre.dat` |
| `--cenpmax-check` / `--no-cenpmax-check` | off | Optional diagnostic: per central and stage, compares (a) the `plpcenpmax.dat` Pmax(V), (b) pf(V) x qmax (`plpcenre.dat` factor x `PotMax / Rendi`) and (c) the `plpmance.dat` / base pmax at the curve breakpoints, `emin`, `emax` and the initial volume; writes `<output>/cenpmax_check.csv` and, at the end of the conversion, a WARNING (plus a "cenpmax binding" count in the statistics) for every central where (a) is the binding minimum, in MW and % |
| `--reservoir-energy-scale NAME=SCALE` | — | Per-reservoir scale overrides (repeatable, globs; `name:value` deprecated) |
| `--auto-reservoir-energy-scale` / `--no-...` | off | Emit reservoir scales from PLP `FEscala` / `Escala` |
| `--battery-energy-scale NAME=SCALE` | — | Per-battery scale overrides (repeatable, globs; `name:value` deprecated) |
| `--auto-battery-energy-scale` / `--no-...` | off | Emit `energy_scale = 0.01` for every battery |
| `--clamp-battery-efficiency` / `--no-...` | on | Clamp battery efficiencies above 1.0 (always warned) |
| `-X, --variable-scales-file FILE` | — | Extra `variable_scales` entries (lowest priority) |
| `--variable-scales-template` | — | Print a `variable_scales` template for the case and exit |
| `--travel-time-table CSV\|none` (`--no-travel-time-table`) | packaged `gtopt_shared/data/hydro_network/water_travel_times.csv` | Water travel-time fields, see [Hydro data tables](#hydro-data-tables-and-topology-override) |
| `--regulation-ponds-table CSV\|none` | packaged `gtopt_shared/data/hydro_network/regulation_ponds.csv` | `Turbine.regulation_*` pond data, see [Hydro data tables](#hydro-data-tables-and-topology-override) |
| `--regulation-ponds off\|cyclic` | `off` | `cyclic`: `model_options.regulation_ponds = cyclic` and every flow-driven pond pasada converted to a junction plant (real pf) so its pond has an intake; a pond plant without a real pf is an error.  `off`: data fields only, LP unchanged |
| `--regulation-default-hours H` | `4` | Pond assumed for the plants of `--regulation-default-scope` (`assumed_<H>h`); `0` disables |
| `--regulation-default-scope named\|all` | `named` | `named`: only plants with their own named reservoir / estanque and no documented volume (table class `assumed`; plp_2y: NUBLE); `all`: every serie / pasada without a documented pond (earlier rule) |
| `--topology-subtract-min-share S` | `0.95` | `--topology-override` subtracts U's inflow from D's only when D ≥ U in at least this share of the periods (D a total series); otherwise route only |
| `--topology-override default\|CSV` | off | Re-route plants PLP leaves unconnected (changes the network), see [Hydro data tables](#hydro-data-tables-and-topology-override) |

### Expansion transforms (`gtopt_expand`)

| Flag | Default | Description |
|------|---------|-------------|
| `--emin-step stage_end\|every_block` | `stage_end` | A `plpmanem.dat` minimum volume that rises from one stage to the next binds only at the last block of the new stage; the other blocks keep the previous minimum (PLP checks it at the end of the stage).  `every_block`: every block of the new stage (before 2026-12-21) |
| `--expand-water-rights` / `--no-...` | off | Laja / Maule irrigation agreements from `plplajam.dat` / `plpmaulen.dat`, each written as a self-contained pair: `<tag>_water_rights.json` (its rights; a fragment the main JSON names in `system.system_files`) + `<tag>.pampl` (its rules).  The main JSON keeps only the physical system |
| `--cascade-exclude-agreements` / `--no-cascade-exclude-agreements` | on | With a cascade method and agreements: the uninodal levels (`use_single_bus`, inherited; never the last level) get `exclude_files` with the pairs the case emits, so they solve without the agreements; the network levels keep them ([cascade §2.7](../methods/cascade.md#27-leaving-case-files-out-of-a-level)).  `--no-...` keeps the agreements on every level |
| `--maule-agreements FILE` | — | JSON with the 2025 Maule agreements that run alongside the 1947 Convenio (savings / return account, deficit caps, seasonal upper-portion agreement); needs `--expand-water-rights`.  Without it, `maule_savings = model` uses the built-in A25 data (`gtopt_expand/templates/maule_agreements_2025.json`) |
| `--irrigation-option maule_savings_return={hard,soft}` | — | Default `hard`; `irrigation_sign_form = balance_cost` only: the A25 savings return as hard rows plus a penalty-free balance floor (`hard`), or as a target whose shortfall is priced at the irrigation value (`soft`).  Inert under `legacy`.  See [irrigation-agreements.md §7.7](../irrigation-agreements.md) |
| `--maule-savings-agreement {a2025,off}` | — | the 2025-2035 Acuerdo de Ahorro y Devolución JVRM–Pehuenche–Colbún, its own switch.  Unset: the `maule_savings` item decides (agreement: on, plp: off); `--legacy-profile cen` sets `off`; an explicit value always wins.  PLP comparison runs set `off` (PLP has no savings ledger) |
| `--irrigation-sign-form {balance_cost,legacy}` | — (balance_cost under a cascade `--method`, else legacy) | Sign form of the Laja / Maule agreement states and costs.  `balance_cost`: every state a remaining balance with the sign of a reservoir and every objective term a cost: the Laja anticipado counter becomes the remaining allowance (`reset_debit_mode = remaining` on the debited right), unused rights are always forfeitable, the Maule irrigation and Res. 105 rewards become shortfall costs; their constant is written to `<artifact>_sign_form.json`, never to the LP objective, so `sddp_options.alpha_floor_mode = auto` can prove alpha >= 0.  `legacy`: the earlier form, byte for byte.  Also `[plp2gtopt] irrigation_sign_form` |
| `--irrigation-couplings` / `--no-...` | on | Physical couplings of the agreements; `--no-...` restores the uncoupled shape |
| `--pin-agreement-costs` / `--no-...` | on | Keep the agreement costs at their PLP values |
| `--irrigation-model {agreement,plp,legacy}` | `agreement` | Form of every Laja / Maule mechanism whose PLP implementation differs from the agreement text: `agreement` = closest to the texts, `plp` (alias `legacy`) = PLP CEN65; `[plp2gtopt] irrigation_model` in the config; `--legacy-profile cen` selects `plp` |
| `--irrigation-option ITEM=VALUE` | — | Override one item (repeatable, wins over the model); `[plp2gtopt] irrigation_options = ITEM=VALUE[,ITEM=VALUE]`.  Items and values: [irrigation guide §10.6](../irrigation-agreements.md#106-agreement-text-vs-plp-difference-table-and-options) |
| `--expand-lng` / `--no-...` | on | `LngTerminal`s from `plpcnfgnl.dat` |
| `--typical-day-volume {off,auto,last,first_last,none}` | `auto` | Volume of the storages with a state variable inside a monthly stage, whose blocks are one typical day repeated over the month. `off`: the blocks as one long sequence, as PLP (`--legacy-profile cen`); `auto`: the path of the typical day with the volume limits on the first and the last day of a stage of up to 10 days (a PLP week), on the last day of a longer stage, and on the stage ends only (`Reservoir.periodic_bounds = none`) in a reservoir whose plant moves less than 1 % of the useful volume in a day (El Toro, Laguna del Maule); `last`: limits on the last day; `first_last`: limits on the first and the last day (a reservoir that starts the month full can get negative water values); `none`: limits on the stage start and end volumes only, as for blocks that are not chronological. Writes `Stage.period_hours = 24` (stages longer than 24 h; the volume change of the day is scaled by the stage hours / 24), `periodic_storage` and `reservoir_periodic_bounds`; with `auto`, `Reservoir.periodic_bounds` with one name per stage instead of the model option (gtopt has no such rule) |
| `--typical-day-reservoir NAME=MODE` | — | `Reservoir.periodic_bounds` of one reservoir: `auto`, `last`, `first_last` or `none` (repeatable; wins over `--typical-day-volume`). No effect with `--typical-day-volume off` or on `--daily-cycle-reservoirs` |
| `--daily-cycle-reservoirs NAMES\|none` | `PANGUE,PEHUENCHE` | Reservoirs that turbine their usable volume in less than one day: `daily_cycle: true`, no volume state between stages (not a state; the cuts do not carry a coefficient on it), spill to their own river by overflow.  Every stage starts and ends with the PLP initial volume (`eini`, from `plpcnfce.dat`), clipped to the volume limits of the reservoir with a warning; `efin` is not written.  This needs stages whose blocks follow a day: chronological, or typical days (`Stage.period_hours`, which the default `--typical-day-volume auto` writes on every stage longer than one day with more than one block).  With any other stage longer than a day (`--typical-day-volume off`, one block per stage) the option is not applied, an explicit list included: the ponds are reservoirs with a volume state as in PLP (`eini`, `efin`, spill, cut coefficients) and the log has a large warning.  `none` (set by `--legacy-profile cen`) keeps the state of every embalse, as PLP |
| `--ror-as-reservoirs SELECTION` | disabled | Promote run-of-river centrals to daily-cycle reservoirs: `all`, `none` or names |
| `--ror-as-reservoirs-file FILE` | bundled template | CSV `name, vmax_hm3, production_factor[, vmin_hm3, pmax_mw, enabled, description]` of eligible centrals (`vmin_hm3` = the pond's `emin`) |
| `--ror-as-reservoirs-min-mwh X` | `0.5` | Promote only ponds whose OWN energy `E = vmax·1e6·pf/3600 ≥ X` MWh (`pf` = the whitelist factor, gtopt's definition); the cascade energy (`pf_chain` = pf + the PLP efficiency of the generating serie centrals below it, up to the first embalse) is logged next to it, never used for the threshold |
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
case would write it, in the case's `output_partition` layout: one file
per (stream, scene) with one row group per phase and a `phase` column
(`<Class>/<field>.parquet/scene=<S>/part.parquet`, `per_scene`, the
default) or one hive partition per (scene, phase)
(`<Class>/<field>.parquet/scene=<S>/phase=<P>/part.parquet`, `per_phase`), the long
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

## Hydro data tables and topology override

PLP has no water travel times and no regulation ponds for serie / pasada
plants.  The tables in `gtopt_shared/data/hydro_network/` (loaders in
`gtopt_shared.hydro_network`, shared with `plexos2gtopt`, see its page,
"Hydro network tables") are generated from an internal geographic
analysis by `tools/package_hydro_tables.py`
(`--check` verifies they are in sync; `tools/test_package_hydro_tables.py`
runs it):

| Table | Applied | Writes |
|-------|---------|--------|
| `water_travel_times.csv` | every conversion | `travel_time` / `travel_mode` (and `spill_*`) on the matching Waterway, Turbine, Reservoir and FlowRight |
| `regulation_ponds.csv` | every conversion | `Turbine.regulation_volume` [hm³] (+ `regulation_vmin`, `regulation_cycle`, `regulation_energy`), `regulation_source`, or `regulation_hours` |
| `topology_override.csv` | only with `--topology-override` | network re-routing (below) |

The first two are **data only**: gtopt delays water only with
`model_options.use_water_travel_time = true` (off by default: the travel
times are unvalidated, own calculations only; monolithic solves, and
periodic stages under SDDP with `periodic_water_travel = true` as well —
PLP load-duration stages are not periodic, so their links stay
instantaneous under SDDP) and builds a pond
only with `model_options.regulation_ponds = cyclic`, so with the default
options the LP of monolithic and SDDP runs is unchanged.
`--regulation-ponds cyclic` writes that option and converts every
flow-driven PLP pasada that gets a pond (a row with a volume, or a
default-hours plant) into a junction plant, with the same conversion as
`--topology-override` (intake junction, inflow × Rendi / real pf,
`production_factor = real pf`), so the pond has an intake; a pond plant
without a real pf is an error (never skipped).  Plants already in
junction form (serie plants, override conversions, `--ror-as-reservoirs`
promotions) are untouched.  A user CSV
replaces a packaged table (its unmatched rows warn; the packaged table's
only log at debug, since small cases lack most plants); `none` disables
it.  With both tables `none` the output is byte-identical to a converter
without them.

**Regulation ponds.**  The packaged table merges three analysis tables:
the pond inventory `regulation_ponds.csv`, the owner's final values
`regulation_ponds_final.csv` (they win for volumes and classes:
`documented`, `assumed_4h[_conditional]`, `b1_evidence`, `no_pond`) and
`real_production_factors.csv` (cited real production factors, which win
for the pf).  Two more classes come from the CEN-meter validation:
`measured` (a pond the meters show, no document; applied like
`documented`) and `candidate` (pond evidence only: kept in the table,
never applied, no default hours).  `regulation_energy_mwh` is always the
plant's **own** energy `V·1e6·pf/3600` (the definition gtopt and the
`--ror-as-reservoirs` threshold use; MACHICURA 13 hm³ × 0.3393 =
1225.2 MWh, ANTUCO 1.0 × 1.6 = 444.4 MWh), never a cascade value.  A source `vmin` at or above the usable volume is dead
storage below the band (e.g. MACHICURA, 42 hm³): not modelled
(`regulation_vmin` 0), only noted in `regulation_source`.  Canal-fed
plants (the `insert` rows of the topology override, e.g. MARIPOSAS and
LIRCAY on the Colbún Maule Norte canals) are `no_pond`: their regulation
is the upstream reservoir already in PLP, so they get neither a pond nor
the default hours, only the `--topology-override` routing.  A table row
with a volume writes `regulation_volume` and `regulation_source`
(`documented`, plus the row's `regulation_note`).  The volumes are
physical hm³; on a PLP pasada (MW-equivalent flows) volume and vmin are
scaled by `real_production_factor / production_factor` (1 once
`--topology-override` made it physical; skipped with a warning without a
real pf).  The plants of `--regulation-default-scope` get the owner
rule -- by default (`named`) only the rows of class `assumed`: plants
with their own named reservoir / estanque (research table, or an
Infotécnica 13.1.8 name with embalse / lago / laguna / estanque /
tranque) and no documented volume; `all` applies it to every PLP serie /
pasada turbine with `pmax > 0` without a documented pond:
`regulation_hours = H` (`--regulation-default-hours`, default 4 h at
`Qmax = pmax / production_factor`; volume `H × Qmax × 0.0036` hm³, capped
by the row's `usable_volume_hm3`), `regulation_cycle = daily`,
`regulation_source = assumed_<H>h` (plus the row's note, e.g. the
condition of an `assumed_4h_conditional` plant).  A turbine with a scalar `capacity`
gets only the hours (gtopt derives the volume) or only the capped volume;
one without gets both, consistent.  Plants the table marks `b1_evidence`
(documented: no flexibility) or `no_pond` stay without a pond, and a turbine whose
intake junction already holds a Reservoir (embalse, `--ror-as-reservoirs`
pond) is skipped.  gtopt's native pond skips flow-turbine pasadas;
`--ror-as-reservoirs` stays the way to promote those.  The packaged
`--ror-as-reservoirs` whitelist (`gtopt_expand/templates/ror_equivalence.csv`)
is generated by the same tool: every documented or measured pond with a
real pf whose own energy `V·1e6·pf/3600` reaches 0.5 MWh, with its
sources in the description.  A promoted pond is a daily-cycle Reservoir
with `use_state_variable: false` (state belongs to the PLP embalses only)
and a signed extraction column bounded by `fmin = -Qmax`, `fmax = +Qmax`
(`Qmax = PLP pmax / pf` m³/s; charge < 0, discharge > 0); it has no
spillway field, so gtopt builds no pond drain column.

**No duplicated pond or embalse.**  The conversion fails
(`ValueError`) when:

- a regulation-ponds row (with a volume, class or usable volume) or a
  `--ror-as-reservoirs` row names a PLP embalse (the embalse section of
  `plpcnfce.dat`; for plp_2y LMAULE, CIPRESES, PEHUENCHE, COLBUN, ELTORO,
  RAPEL, CANUTILLAR, RALCO, PANGUE, PILMAIQUEN), which is already a state
  Reservoir;
- two ponds resolve to the same intake junction, or two Reservoirs
  (embalse / promotion) share a junction (checked on every conversion,
  tables on or off);
- a pond's intake junction already holds a Reservoir.  The one deliberate
  exception: the plant itself is a `--ror-as-reservoirs` promotion; the
  promotion wins and no `regulation_*` is written (info log);
- a plant named by an **explicit** `--regulation-ponds-table` or an
  explicitly named `--ror-as-reservoirs` entry is absent from
  `plpcnfce.dat`.  The packaged pond table and `--ror-as-reservoirs all`
  apply to every case (small cases lack most plants), so their absent
  plants are only logged (debug / info): explicit input is an error,
  packaged defaults skip.

**Pond data decisions** (documented in the internal pond
analysis, `regulation_ponds_final.csv` / `regulation_ponds.csv`):

- *PEUCHEN / MAMPIL.*  Infotécnica field 13.1.6 gives 456,000 m³ on both
  fichas ([PEUCHEN u62](https://api-infotecnica.coordinador.cl/v1/unidades-generadoras/62/fichas-tecnicas/turbinas-hidraulicas/),
  [MAMPIL u60](https://api-infotecnica.coordinador.cl/v1/unidades-generadoras/60/fichas-tecnicas/turbinas-hidraulicas/)):
  it is the one Las Juntas intake pond of Peuchén, repeated on the Mampil
  ficha.  The IBENER report in the Infotécnica anexos
  ([doc 1353](https://api-infotecnica.coordinador.cl/v1/centrales/164/documentos/1353/))
  gives Las Juntas NMN 896.20 / minimum useful level 891.60 m a.s.l. and
  "Volumen útil de regulación 0,340 Hm3" (the 456,000 m³ is not the
  useful band).  The independent validation (CEN 15-min meters, below)
  supersedes the IBENER figure: the pond is counted once, on PEUCHEN,
  0.456 hm³ (real pf 2.228 MW/(m³/s), 282 MWh own); MAMPIL is `no_pond`
  (pf 1.089): it has
  no pond of its own, its water comes from Peuchén (override
  PEUCHEN → MAMPIL), and the Rucacura counter-reservoir downstream only
  re-delivers the flow.
- *NUBLE* (no meter) keeps the default-hours rule (class `assumed`,
  `--regulation-default-hours` 4 h): `Turbine.regulation_hours` +
  `regulation_volume`, `regulation_cycle = daily`,
  `regulation_source = assumed_4h; conditional: <reason>`.  The other
  three assumed plants were resolved by the validation (below): PULLINQUE
  measured 0.98 hm³, RIO_HUASCO b1, CONVENTO_VIEJO an irrigation dam.  Ñuble cannot be counted twice: master's `NUBLE 0.6` whitelist
  row (disabled, unverified 600,000 m³) is gone, so `--ror-as-reservoirs
  all` does not promote it and naming it is an error (not in the
  whitelist); a user whitelist that promotes it suppresses its
  `regulation_*` (the promotion wins), and any other collision fails.
- *SAN_ANDRES.*  0.04205 hm³ useful (42,050 m³) and vmin 0.03828 hm³
  (total 80,330 m³ − useful) from the SEA evaluation report
  ([ICE](https://seia.sea.gob.cl/archivos/ice_final_sn_andres.pdf)),
  instead of Infotécnica 13.1.6 86,620 m³, which is the total volume;
  pf 4.21 MW/(m³/s) from
  [RCA 227](https://seia.sea.gob.cl/archivos/RCA_N__227_AUMENTO_DE_POTENCIA_CENTRAL_SAN_ANDRES.PDF).
- *RoR whitelist vs master* (master: NUBLE 0.6 disabled, LA_HIGUERA 0.15,
  LA_CONFLUENCIA 1.2, ANGOSTURA 6.4, MACHICURA 12 hm³ pf 0.327 pmax 95):
  now generated, 18 rows, all enabled.  MACHICURA 13 hm³ (usable band,
  Colbún memoria; vmin 0, the 42 hm³ dead storage noted), pf 0.3393,
  pmax 90 (PLP); ANGOSTURA 6.41 hm³ (641 ha × 1 m), description no longer
  names Colbún; LA_HIGUERA / LA_CONFLUENCIA pmax from PLP (160.8 / 162.9);
  NUBLE removed; added ABANICO, ANTUCO, JUNCAL, BLANCO, CHACAYES,
  LOS_MOLLES, QUELTEHUES, ALFALFAL, SAUZAL, PEUCHEN, LICAN, EL_PASO,
  SAN_ANDRES (with `vmin_hm3`), COSAPILLA, each with its pond and pf
  sources in `description`.  Since the validation also LAS_LAJAS 0.30 hm³
  (19 rows), ALFALFAL 0.25 and PEUCHEN 0.456 hm³.
- *Independent validation* (internal validation plan,
  branch docs/hydro-validation ed8daac7c3; CEN 15-minute energy meters,
  Plabacom).  `tools/package_hydro_tables.py` applies its corrections on
  top of the research tables (`MEASURED_*`), source `measured (<range>)`:
  - travel times: Machicura → San Ignacio (`RieSur123SCDZ_ver_34_35`)
    1.75 h (1.5–1.75, was 8); La Confluencia → La Higuera 0.25 h (0–0.25,
    was 2.5); Las Lajas → Las Vertientes 0.75 h (0.5–1, restitution
    3.5 km per the DGA rights, was 2.5); Antuco → Rucúe
    (`CLAJRUCUE_gen_43_44`) 2.5 h (2.25–2.5, was 3.5); Peuchén → Mampil
    1.5 h (confirmed).  Rows of links that exist only after the override
    (`topology = proposed_fix`) apply only with `--topology-override`;
  - topology: ALFALFAL → LAS_LAJAS instead of → MAITENES (Maitenes
    generated 0 MWh in 12 months; RCA/SMA: Las Lajas takes the Alfalfal
    water; legal right UA-1302-810095);
  - ponds: LAS_LAJAS 0.30 hm³ (Alto Maipo EIA contrapunta / cámara de
    carga, measured swing 0.12–0.15 hm³/day), ALFALFAL 0.25 hm³ (measured
    p90 0.22–0.25 vs Infotécnica 0.03), PEUCHEN 0.456 hm³ (meters p90
    0.27–0.45, max 0.58; Innergex "4 h" 0.52; Sentinel-2/DEM 0.31–0.48);
    MACHICURA stays 13 hm³ (Sentinel-2 area 5.24 km² ⇒ ~2.4 m band; PCP
    operating band 7.52 hm³), Polcura (ANTUCO) 1.0 hm³ confirmed.
- *Full validation* (`validation_plan.md` §11, §13, §14, e4392fa8f9:
  protocol steps 0–1 on all 38 chains and 33 ponds, 12 months of CEN
  meters, DGA stations; `SERIES_VERDICTS`, `POND_VERDICTS`,
  `TRAVEL_NOTES`, `OWN_INFLOW_RATIO` in the generator):
  - chains: CHACAYES → COYA not applied (Coya 0 MWh in 12 months and 0 MW
    in SIPUB; PLP kept); LAS_VERTIENTES → EYZAGUIRRE (~12 % taken) and
    LOS_BAJOS → LOS_MORROS (~27 %) are partial offtakes: route only, no
    subtraction (the water beyond the downstream plant's capacity leaves
    at its drain junction; a share split is not modelled); CARILAFQUEN →
    TRUFUL-TRUFUL not applied until checked;
  - travel times: La Confluencia → La Higuera 0 h, Corrales → Piedras
    Negras 0 h (was 0.5), San Andrés → Corrales 0 h, Peuchén → Mampil
    1.375 h (measured); Juncal → Los Quilos ~1.5 h consistent; Pangue →
    Angostura not identifiable (Angostura re-regulates), estimate kept;
  - ponds raised: ABANICO 0.30, LA_HIGUERA 0.24, SAUZAL 0.1 (range
    0.1–0.48, lower bound), LICAN 0.13, SAN_ANDRES 0.08 hm³; new
    RUCATAYO 0.8 hm³ (`measured`, 0.8–1.2, to verify) and PULLINQUE
    0.98 hm³ (`measured`, replaces the assumed 4 h); ISLA ~0.5 hm³
    `candidate` (not applied); COSAPILLA and RIO_HUASCO `b1_evidence`;
    CONVENTO_VIEJO `no_pond` (237 hm³ irrigation dam, releases set by
    irrigation; owner rule: no seasonal storage beyond the 10 PLP
    embalses);
  - pf: PULELFU's 1.0 is a placeholder, about 20 % off (Pulelfu →
    Capullo daily ratio 1.21), flagged in the pond table; no documented
    value yet.  QUELTEHUES and LIRCAY confirmed within 5–10 %.

**`--topology-override default|CSV`** (opt-in).  `default` is the packaged
table (from the `proposed_fix` rows of `topology_review.csv`).  Columns
`kind, plant, downstream, waterway, canal_from, canal_to, subtract_inflow, own_inflow,
apply, plant_pf, downstream_pf, basin, verdict, note`:

- *Units first.*  PLP pasadas mostly carry `Rendi = 1.0` with
  MW-equivalent inflows (physical m³/s × real pf) and are `Turbine.flow`
  flow-turbines.  Every pasada a row touches is converted: junction `<P>`
  (`drain = true`), `Flow.junction = <P>`, discharge × `Rendi / real_pf`,
  `Turbine.junction_a = <P>`, `production_factor = real_pf`, `flow`
  dropped (the energy is unchanged).  The real pf comes from the row
  (`plant_pf` / `downstream_pf`), the regulation-ponds table
  (`real_production_factor`), or the PLP `Rendi` when it is not the 1.0
  placeholder; without one the row is skipped.  Serie / embalse plants
  already have junctions and m³/s.
- *What a pasada series is.*  A PLP pasada inflow is the plant's
  production converted to flow (generation / pf), capped at the plant's
  Qmax, with no spill: it is the water the plant turbines, not the river
  flow.  River water beyond the plant's capacity is not in the data, so
  a converted pasada is a lower bound of its river flow.  The
  subtract rule (below) compares these generation-derived series; that is
  enough to detect a double count (a downstream series that contains the
  upstream one), but it does not recover the uncaptured river flow.
- `series` U → D: U must have no downstream (no `junction_b`, no waterway
  leaving it to another junction; a waterway to the sea is re-routed), else
  the row is skipped as a conflict.  U's turbine discharges into D's intake
  junction; a drain junction of U becomes `drain = false` with a spill
  waterway `<U>_ver_override` U → D (`fmin = 0`, unbounded).  With
  `subtract_inflow = true`, D's inflow becomes `max(D − U_orig, 0)` per
  (scenario, stage, block) in m³/s, `U_orig` being U's series after the
  unit conversion and before any subtraction (chain A → B → C: `B − A`,
  `C − B_orig`).  The SDDP aperture inflows get the same edits.  Only a
  real double count is subtracted: D's PLP series must be a *total* one,
  `D_orig ≥ U_orig` in at least `--topology-subtract-min-share` (0.95) of
  the periods.  Otherwise D's series is already incremental (intermediate
  basin) and the row is routed without subtraction (logged "incremental
  series, routed without subtraction").  Each `inflow_edits` entry of the
  report carries `decision` (`subtract` / `route_only`), `share_d_ge_u`,
  `ratio_p05` / `ratio_median` (D/U over the periods with U > 0),
  `upstream_hm3` / `downstream_hm3` and `clipped_hm3`; `subtract_decisions`
  lists both sets.
- `insert` P on canal W (named, or found by `canal_from` → `canal_to`):
  W ends at `<P>`; P's turbine and spill go to W's original end, so the
  irrigation demand there keeps its water.  Column `own_inflow`: `zero`
  (default) sets P's own inflow to 0 (the canal flow already contains it:
  MARIPOSAS); `keep` keeps P's PLP series and routes the canal on top;
  `monthly_ratio` (LIRCAY, owner decision after the validation §14):
  P's series is its generation / pf and holds the canal water, the canal
  (an LP variable) is routed in, and P's own inflow becomes the PLP
  series × the river-only ratio of the stage month
  (`gtopt_shared/data/hydro_network/own_inflow_ratio.csv`: Dec–Feb 0, Mar 0.16, Apr 0.48,
  May 0.49, Jun 0.46, Jul 0.47, Aug 0.39, Sep 0.30, Oct 0.22, Nov 0.01; DGA stations via CR2;
  about 3.3 m³/s, 104 hm³/yr, an upper bound), apertures too; the removed
  part is reported as `zeroed_hm3`.  `subtract_canal` treats P's series as its
  generation / pf, which already holds the canal water: own =
  max(0, PLP − min(canal, Qmax)) through the subtract rule (share and
  clipped hm³ in the report) -- possible only when the canal flow is data
  (scalar `fmin = fmax`); with an LP-variable canal the row is skipped and
  the PLP status quo kept (canal → drain, own series = gen / pf), logged.
- `review` rows and `apply = false` rows are only listed in the log.  The
  packaged table has no review row left after the 2026-12-08 review (the
  two `apply = false` series rows come from the validation, above)
  (`REVIEW_VERIFIED` / `REVIEW_ADDED_SERIES` in
  `tools/package_hydro_tables.py`):
  - verified PLP chains via an intermediate canal / irrigation junction
    (the OSM walk stopped at the node, not at a plant), kept as in PLP:
    LOS_HIERROS → LOS_HIERROS_2 → PEHUENCHE, MACHICURA → RieSur123SCDZ →
    SAN_IGNACIO, ANTUCO → RIEGZACO → CLAJRUCUE → RUCUE, JUNCAL → CANACO →
    LOS_QUILOS, PANGUE → ANGOSTURA (22 km; the Angostura pond decouples
    them), RUCATAYO → LOS_LAGOS.  The measured Antuco → Rucúe total
    (2.25–2.5 h) sets the CLAJRUCUE → RUCUE leg to 2.1 h (the PLP path
    summed 0.16 + 0.06 + 3.63 h);
  - VOLCAN / QUELTEHUES verified independent (CEN 15-min meters: no
    correlation at any lag, ≤ 0.05), no override;
  - DOS_VALLES → AMPL → AMPL2 is PLP's way of modelling parallel units at
    one site (kept); the last unit gets the missing link DOS_VALLES_AMPL2
    → EL_PASO (10.3 km, like PALACIOS at the same site), turbined and
    spilled, through the subtract-or-route rule.

The edits are applied to `Flow/discharge` (and `apertures/Flow/<name>`)
after the writers ran.  The log and `<output_dir>/topology_override_report.json`
give the rows applied / skipped (with the reason), the pasada conversions
and the expected (probability-weighted) inflow volume of the forward
scenarios [hm³]:
`after = before + conversion − subtracted + clipped − zeroed`, where
`before` is PLP's inflow (MW-equivalent for pasadas) and `conversion` the
change of the converted pasadas to physical m³/s.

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
| `cuts-incomplete` | Only one file of a `plpplaem` / `plpplem` pair: the conversion fails naming the missing companion (it used to drop the cuts silently) | `planos_parser.find_planos_files` | `test_planos.py` |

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
| `--coupler-mode` | `tie` | `raw` (PLP placeholder reactances on couplers / aux-bus ties) |
| `--seepage-anchor` | `floor` | `emin` (first seepage segment anchored at `q(emin) = 0`) |
| `--seepage-fix` | `adjust` | `raw` (PLP seepage segments, no `v0` correction) |
| `--seepage-mode` | unset (gtopt `max_of_lines`) | `segment_at_start` (PLP segment selection) |
| `--seepage-hull-reservoirs` | `CIPRESES` | `none`: CIPRESES seepage on the segment of the stage-start volume, like PLP; `CIPRESES` keeps `convex_hull` |
| `--cipreses-outlet` | `river` | `plp` (La Invernada release through the drain, no bottom outlet) |
| `--irrigation-model` | `agreement` | `plp` (PLP form of every Laja / Maule agreement item) |
| `--expand-water-rights` | off | on (Laja / Maule irrigation agreements from `plplajam.dat` / `plpmaulen.dat`, as PLP runs them; `--no-expand-water-rights` keeps them off) |
| `--cut-sharing-mode` | `none` (every hydrology keeps its own cuts) | `multicut` (one future cost per hydrology, as PLP) |
| snowmelt apertures (internal, no flag) | rebuild (stagewise-independent apertures in the `FDesh` stages) | keep: `Stage.dependent_hydrology`, `Flow.independent_hydrology`, `dependent_hydrology_mode = persistent` (PLP's snowmelt-stage apertures, reproduced for parity; a modelling flaw of the source, see [Snowmelt](#snowmelt-deshielo-dependence) and [SDDP](../methods/sddp.md#dependent-hydrology-stages)) |
| `--controllable-pst` | `on` (cited `cl_pst.csv`) | `off` (the source `plpcnfli.dat`: `LinDC = F` fixed X, `LinDC = T` DC branch) |
| `--rules-mode` | `hard_first` | `legacy` (soft hydro `pmin` / minimum flows priced at the water-value anchor; no screen; no cost ε). `plpminembh` floors are soft in both modes |
| `--production-factor-mode` | unset (gtopt: `iterative`) | `stage_start` (`plpcenre.dat` efficiency at the volume the stage starts with) |
| `--relocate-centrals` | `default` (reviewed `plp_bar_relocation.csv.zst`, `high` rows) | `none` (PLP's bars) |
| `--fix-battery-bus` | `cnfce` | `cenbat` (`plpcenbat.dat` `BatBar`, as `battery_writer` always did) |
| `--fix-battery-charge` | `on` | `off` (crossed charge centrals kept) |
| writer quirks (internal) | off | raw filtration segments (no q(vmin)=0 anchoring), PLP's capped seepage-outlet topology, LNG vent as a gas-side flare (`surplus_mode` flare at a terminal-local `<name>_gas` GasNode, `flare_cost` = `CVer`/0.6 \$/km³, `flare_capacity` = 0.6 × `VMax` km³/h) (clean default: no LNG vent) |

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
| `plpess.dat`, `mloss = 0` (DCMod 0/1) | **omitted** → gtopt default 0.24 p.u./yr (2 %/month) |
| `plpcenbat.dat` (no loss field) | **omitted** → gtopt default 0.24 p.u./yr (2 %/month) |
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
  - `daily_cycle = true`, `use_state_variable = false` (a daily-cyclic
    tank carries no state between phases)
  - `fmin = −Qmax`, `fmax = +Qmax` on the signed extraction column
    (charge < 0, discharge > 0), `Qmax = DCMax · (hm³ per MWh) / 0.0036`
    m³/s, i.e. DCMax [MW] at the paired pf; no spillway field (gtopt
    builds no tank drain column)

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
| `plpminembh.dat`                 | per-stage `Reservoir.soft_emin` / `soft_emin_cost` (soft end-of-stage minimum) | ✅      |
| `plpralco.dat`                   | irrigation overlay (Ralco-specific)                         | ✅      |
| `plpgnl.dat`                     | LNG fuel availability constraint                            | ✅      |
| `plplajam.dat` / `plpmaulen.dat` | Laja / Maule irrigation agreements                          | ✅      |
| `plpmat.dat` / `plpplem*.dat`    | `boundary_cuts.csv` / SDDP cut hot-start                    | ✅      |
| `plpcenpmax.dat` / `plpcenfi.dat`| ignored by default; `--cenpmax-mode discharge_limit`: turbine flow cap (`ReservoirDischargeLimit`) / seepage | ✅      |
| `plpidap2.dat`                   | second-axis aperture/scenario indexing                      | ✅      |
| `plpmanqeco.dat`                 | ecological minimum flows: `<central>_eco` junction + `_eco_min` / `_eco_free` waterways (`--eco-flow-mode`) | ✅      |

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
above it, `loss_thermal_cost` against loss arbitrage), K follows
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
that, and `loss_thermal_cost` blocks the remaining loss inflation as long as it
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

**Source order of `Generator.pmax`.**  (1) The initial pmax is the
`plpcnfce.dat` `PotMax` of the central.  (2) Where `plpmance.dat` has
entries for the central, its per-block `PotMax` trajectory replaces it
(blocks without an entry keep the `plpcnfce.dat` value); the result is
the per-stage / per-block `Generator/pmax` schedule, or the scalar when
`plpmance.dat` never changes it.  (3) `plpcenpmax.dat` is not used: in
PLP it manages the pmax (and recovers the efficiency) so that the pmax
each plant sees follows the `plpmance.dat` trajectory; gtopt takes that
trajectory directly (`--cenpmax-mode off`, the default).

**Capacity covers every block `pmax`.**  `Generator.capacity` is the
`plpcnfce.dat` `PotMax`, raised to the largest `plpmance.dat` block
`PotMax` when that is above it.  The two files are rounded
independently (CEN 2026-10 `ANGAMOS_2`: 234.3 MW nominal vs 234.33 MW
in every maintenance block), and `Generator.pmax > capacity` is a
gtopt input warning.

### Central / battery bar relocation (`--relocate-centrals`)

The CEN PLP central-to-bar audit of the 2026-10 base (Infotécnica
coordinates and connection points, CNE Res. Ex. 689/2026 construction
tables, reactance distances on the `infotec2gtopt`
network) found centrals whose PLP bar is in another area than their
real connection, and `plpcenbat.dat` data defects.  The clean profile
corrects them on the parsed PLP data, before any writer runs, so the
generator, the battery and its charge side all land on the corrected
bar.  Each change is a WARNING; the log ends with a summary (centrals
relocated, MW, per reason) and the run writes
`<output_dir>/plp_bar_relocation_report.json` (moves with their source,
charge swaps, stale rows, rows not in the case, rows below the
confidence).  `--legacy-profile cen` turns all three steps off: PLP's
bars, no report, the case byte-identical to a conversion without this
feature.  This follows the converter rules: model the physical
topology, keep operator quirks under `--legacy-profile`.

Three steps, in this order:

1. **`--fix-battery-bus cnfce`**: where `plpcenbat.dat` `BatBar` and the
   `plpcnfce.dat` `Barra` of the BAT central disagree, the battery takes
   the `plpcnfce.dat` bar.  CEN 2026-10: BAT_ARENA PAlmonte220 →
   Jadresic220_BP1 (220 MW, 530 km away; its `_LOAD` phantom is at
   Jadresic), BAT_LAS_SALINAS_FV Coronel154 → NuevaCentinela220 (200 MW,
   1611 km; its plant is there), BAT_SANTA_MARTA_MAIPO_FV Parral154 →
   Paine154 (9 MW; its plant is there, S/E Isla de Maipo 21 km).
2. **`--fix-battery-charge on`**: two batteries whose charge centrals are
   crossed (`BAT_A` charges from `B`, `BAT_B` from `A`, plants `A` and
   `B` present) get their own plant back, each keeping its charge
   factor.  CEN 2026-10: BAT_PLANCHON_FV / BAT_ISIDORA_SOLAR_FV.  The
   charge coupling `charge <= plant generation` (see
   [Co-located storage](#co-located-storage-plant--battery)) then binds
   the right plant.
3. **`--relocate-centrals`** applies the relocation table: `default` is
   the bundled `plp2gtopt/data/plp_bar_relocation.csv.zst`, a path is a
   user CSV, `none` skips the step.  Columns
   `central,from_bar,to_bar,reason,source,confidence` plus an optional
   `source_format` (`plp` or empty; rows of another format, e.g.
   `plexos`, are ignored).  Rows at or above
   `--relocate-min-confidence` (default `high`) are applied:
   - the central (generator or battery) is not at `from_bar` any more →
     **stale**: ignored with a warning (the table was made for another
     PLP base);
   - already at `to_bar` → no-op (the steps are idempotent);
   - not in the case → listed in the report only;
   - `to_bar` missing from `plpbar.dat` on an applicable row → **error**;
   - a battery moves with its `<battery>_LOAD` phantom and its charge
     plant when they sat on `from_bar`; a plant moves with the batteries
     that charge from it and sat on `from_bar` (co-located storage).

The bundled table (57 rows on the CEN 2026-10 base, MW = `plpcnfce.dat`
`PotMax`):

| Confidence | Rows | MW | Applied by default |
|---|---:|---:|---|
| `high` | 18 | 514.5 | yes |
| `medium` | 21 | 345.9 | no (`--relocate-min-confidence medium`) |
| `low` | 18 | 634.7 | no |

`high` rows: the three battery bars above (`battery_bus_defect`, also
covered by step 1), three battery / charge-plant co-locations
(`battery_charge_colocation`: BAT_MONZA_FV → AMelipilla220, its plant's
bar, CNE: S/E San Sebastián; SOL_DE_VALLE_HERMOSO_FV Ancoa500 →
ASanta110, its battery's bar, CNE: S/E El Totoral; LAS_VIOLETAS_FV
Florida110 → SantaMarta220, its battery's bar, Infotécnica central
2435, Padre Hurtado), and 12 `wrong_area` PMGD / small plants
(66.0 MW).  A `wrong_area` row is `high` only when the Infotécnica unit
match is exact and the name unique, the PLP bar is beyond the distance
threshold of its class (70 km distribution, 60 km 66–154 kV, 100 km
≥ 220 kV), the target bar is within it and at most half as far, and the
target corridor can carry the plant.  Possible homonyms (EL_SAUCE_FV,
BELLAVISTA_FV), CNE-only name matches, targets that are only moderately
closer and targets behind a PLP corridor too small for the plant
(WILLKA_FV / BAT_WILLKA_FV behind the 17–29 MW Arica 66 kV lines) are
`medium`; rows whose PLP bar is within the threshold (network distance
only) are `low`.  Every `high` row cites its Infotécnica URL or the CNE
table, with coordinates and distances, in `source`.

The table is regenerated from the audit with `gtopt-audit location`
(package `gtopt_audit_system`, PLP and PLEXOS; it writes the same
columns) and **reviewed by hand before any row is raised to `high`**.
Committed CSVs of 4 KiB or more are stored zstd-compressed
(`zstd -19 plp_bar_relocation.csv`); `--relocate-centrals` reads a
plain or compressed user file.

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

PLP prices unserved energy with falla centrals: fictitious generators
at each load bus whose `CosVar` (`plpcnfce.dat`, optionally a
`plpcosce.dat` schedule) is the tier cost and whose `plpmance.dat`
`PotMax` is a share of the bus demand.  `model_options.demand_fail_cost`
(the VOLL) is the **cheapest** falla cost of the case, over every falla
central and every stage; it prices every demand without its own `fcost`
and the SDDP elastic slacks.  A demand keeps a per-demand `fcost` only
where its bus prices curtailment differently: a dearer cheapest tier, a
`plpcosce.dat` schedule that varies by stage (`Demand/fcost` file) or,
with `--falla-segments split`, the cost of its tier.  The CEN cases are
uniform (plp_2y: tiers 492.4 / 541.7 / 648.6 / 742.1 USD/MWh on every
bus; plp_23y and PET 2027: one 850 USD/MWh falla per bus), so no demand
carries an `fcost`.  A load on a bus without a falla central gets the
global VOLL, with a warning (PLP has no curtailment there).  A case
without any falla central is refused unless `--demand-fail-cost` (or
`demand_fail_cost` in `~/.gtopt.conf`) gives the VOLL; an explicit value
replaces the falla floor as the global, and the demands whose falla
cost differs from it keep their own `fcost`.  Battery-charge demands
(`System::expand_batteries`) pin their own `fcost`, so the positive
global never forces them to charge.

### Hydrology (`plpaflce.dat`, `plpfilemb.dat`, `plpvrebemb.dat`)

| PLP source                 | GTOpt target                                     |
|----------------------------|--------------------------------------------------|
| `plpaflce.dat`             | `Flow/discharge.parquet`, m³/s per scenario/stage/block |
| Hydro `Rendi` (MW per m³/s) | `Turbine.production_factor`                     |
| Reservoir `Vmin/Vmax`      | `Reservoir.emin/emax` (hm³)                      |
| Reservoir `Vinic` / `Vfin` | `Reservoir.eini` / `efin`                        |
| `plpfilemb.dat` segments   | `Reservoir.filtration` (volume → loss curve)     |
| `plpvrebemb.dat`           | spillage cost feeding `Reservoir.efin_cost`      |
| `plpminembh.dat`           | per-stage `Reservoir.soft_emin` (soft)           |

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
default `convex_hull` (like `max_of_lines`) evaluates the curve at the
end-of-stage volume (`q ≥ c_k + s_k·efin` for every segment) and has
none, while keeping PLP's seepage values.  `python -m plp2gtopt.seepage_audit
<case.json>` lists the PLP-form floors (options: `--tolerance` volume /
flow tolerance of the checks, default `1e-3`; `--filemb FILE` the
`plpfilemb.dat` used with `--history DIR`, a directory of monthly bases
`<YYYY-MM>/plpcnfce_embalses.dat`; exit code 1 on an infeasible
finding).

`max_of_lines` equals the PLP curve only when the curve is convex.  On
a concave curve the upper envelope of the lines forces seepage the
curve does not have: CEN 2026-10 `ELTORO` would seep at least
15.09 m³/s at an empty reservoir (PLP: 0 m³/s) and 116.5 m³/s at
2700 hm³ (PLP: 29.7 m³/s); `CIPRESES` at least 12.10 m³/s.  In dry
stages that is a hidden volume floor.  So when `--seepage-mode` is not
given and `--seepage-auto-scope` is `on` (the default; owner decision of
2026-12-06), plp2gtopt checks every converted curve and, for each reservoir
whose segment slope decreases or whose envelope forces more seepage
than the curve at 0 hm³ or at `emin`, writes
`model_options.seepage_mode = segment_at_start` scoped with
`model_options.seepage_mode_reservoirs` to exactly those reservoirs
(PLP's segment chosen at the start-of-stage volume), with one WARNING
per reservoir naming the reason.  The other reservoirs keep
`max_of_lines`; a convex curve with jumps (CEN `COLBUN`) stays there.
`--seepage-auto-scope off` (also `seepage_auto_scope = off` in the
`[plp2gtopt]` config section) keeps the previous behaviour, gtopt's
`max_of_lines` for every reservoir, and only logs one WARNING per
non-convex curve recommending `--seepage-auto-scope on` or the scoped
`model_options`.  An explicit `--seepage-mode` (either value) and
`--legacy-profile cen` (global `segment_at_start`) take precedence over
both values.  ose2gtopt does the same for its filtration curves.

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
| `plpminembh` `EmbCostoH` per stage   | `Reservoir.soft_emin` / `soft_emin_cost` ($/dam³ × 1000) |
| `plpmaness` capacity bands           | per-stage `Battery` `emin/emax/dcmin/dcmax`   |

`--soft-storage-bounds` (default **off**) routes per-reservoir
end-volume slack through the C++ `Reservoir.efin_cost` mechanism
instead of hard constraints.  By default `efin` and the maintenance
`emin` stay hard, as in PLP.

`plpminembh.dat` is PLP's minimum volume "con holgura" (with slack): one
SOFT row per stage on the stage-end volume, `vf + vmh >= VMinH`, the
slack `vmh` priced at `EmbCostoH` (`leeminembh.f`, `genpdminh.f`,
`genpdcot.f`).  plp2gtopt emits it as `Reservoir.soft_emin` /
`soft_emin_cost`, gtopt's soft end-of-stage row of the same form
(`efin + slack >= soft_emin`, last block), in every `--rules-mode`; it
never becomes a hard floor.  The price is the file's per-stage cost, a
price per dam³ of shortfall (PLP volumes are dam³: `FactTiempoH = 3.6`)
written as $/hm³ (× 1000).  A stage with cost 0 has a free slack in
PLP, so the floor has no effect and plp2gtopt emits nothing for it.
`--soft-emin-cost C` (default 0) is an opt-in fallback price for those
stages; it is not a PLP datum.  A negative value ignores
`plpminembh.dat` altogether.

plp2gtopt adds no hydro penalty that the PLP data does not define.  The
reservoir spillway (storage drain) is free unless `--plp-spill-costs` is
given: a positive cost on the only way out of a full reservoir makes its
water value negative while it spills.

### Hard-first hydro rules (`--rules-mode`)

Owner decision 2026-12-06: gtopt has SDDP feasibility cuts, so a binding
hydro rule is a HARD row and the dry states are handled by the cuts, not
by penalties.  Under `--rules-mode hard_first` (default) the last step of
the conversion screens every hydro floor over the hydrologies of the case
and writes it hard:

| Rule | `legacy` | `hard_first` | PLP (CEN65) |
|------|----------|--------------|-------------|
| hydro `Pmin`, operating minimum | soft, `pmin_fcost` = water-value anchor | hard `pmin` | column bound, hard |
| hydro `Pmin` that encodes a river flow (table below) | soft, `pmin_fcost` | hard `<gen>_min_flow` user constraint: turbine + spill to the same river ≥ `pmin` / production factor (`--pmin-min-flow on`); `off` = hard `pmin` | column bound, hard |
| waterway minimum flow | soft `*_fmin_as_flow_right`, `fcost` | the waterway's own hard `fmin` (`Waterway/fmin_rules`), FlowRight dropped | column bound, hard |
| `plpminembh.dat` floor | `soft_emin` at `EmbCostoH` | `soft_emin` at `EmbCostoH` (stage-end soft row, never hard; stages with `EmbCostoH` = 0 are inert and not emitted) | `vmh` slack at `EmbCostoH` $/dam³, stage end |
| `plpcnfce` vmin + `plpmanem` `emin` (vmin) | hard, unscreened | hard, screened | hard column bound of `vf<u>` every stage (`EmbVMin`, `genpdcot.f:146`) |
| `efin` | hard, unscreened | soft, `efin_cost` = VOLL x energy factor (`--soft-efin on`); `off` = hard, screened | hard (`volfinem.f`) |
| Maule art. 8 storing slack (`invernada_embalsar`) | `CostoEmbalsar` | priced energy-equivalent (`--invernada-embalsar priced`); `hard` = closed | `qhinv` at `CostoEmbalsar` |
| irrigation-diversion `FlowRight` (`fmin = 0`, no target) | inert `fcost` | no `fcost` | — |
| `battery_cost_eps`, `loss_thermal_cost` | unset | 0.1 USD/MWh | — |

vmin (`Reservoir.emin`: the plpcnfce `vmin`, overwritten per stage by
plpmanem) is the PHYSICAL floor and binds in every mode: plp2gtopt writes
`model_options.strict_storage_emin = true`, so `emin` bounds `sini`, every
block and the stage end (until 2026-12-10 plp2gtopt wrote
`false`, which dropped vmin in every stage but the last, and made the
hard_first `emin_rules` floors inert).  A reservoir whose `eini` is below
the first stage's vmin gets `emin_ramp = from_eini` (the floor rises from
`eini` at the deliverable rate).  `efin` (vfin) is the end-of-horizon
TARGET: `efin >= vmin` is an input invariant (a lower `efin` is treated
as vmin), and its soft slack is capped at `efin − vmin`.
`--set model_options.strict_storage_emin=false` restores the old
relaxation.

The screen (`gtopt_shared/rules_screen.py`) is a perfect-operation water
balance at block resolution, per hydrology, from `eini`:

- **volume floors**: the reservoir stores everything it is not forced to
  release (seepage, and the release the downstream flow floors need from
  it when it is their nearest upstream reservoir); every upstream natural
  inflow arrives and the upstream reservoirs hand over their storage
  above `emin`; what does not fit under `emax` spills.  A floor above that
  path in some hydrology is infeasible by construction.
- **flow floors** (hydro `Pmin` / production factor, minimum flows):
  the upstream reservoirs act as one tank that releases what the floor
  needs beyond the natural inflow, never below its `emin`.  The tank
  follows the case topology: the spill of a small upstream reservoir
  counts where its `spill_junction` (or spill waterway) leads downstream,
  and a reservoir that spills to the sink contributes only through its
  turbines and waterways.

Flow floors are screened first (they bind the volume floors through the
forced releases).  Arc capacities and other uses of the water are
ignored, so the screen is optimistic: what it keeps can still bind
jointly with other rules, and those states are what the feasibility cuts
are for.  A rule the screen misses is handled by `--infeasible-rules`:
`adjust` clips it to the deliverable level (hard, no penalty); `split`
keeps the hard row at that level and prices the remainder at
`--rule-split-cost` (volume floors: `emin` = deliverable, `soft_emin` =
rule, `soft_emin_cost`).  Hydro `Pmin`, minimum flows (waterway `fmin`,
`<gen>_min_flow`) and `efin` have no two-level form, so `split` adjusts
them (noted in the report).  Every decision, with the
clipped stages / blocks and the limiting hydrology, is written to
`rules_screen.json` next to the case JSON.  `--soft-storage-bounds` is
an explicit request for soft storage floors and keeps them soft.  The
Laja / Maule agreements (`--expand-water-rights`) are not touched: their
deficits are contractual accounting (`docs/irrigation-agreements.md`).
Spill stays free (`spillway_cost = 0`); `--plp-spill-costs` is the
PLP-parity opt-in.

**Waterway minimum flows.**  The soft transform (`--rules-mode legacy`)
moves a waterway `fmin` to a `FlowRight` at the waterway's downstream
junction.  A `FlowRight` is a consumptive extraction, so forcing it would
take the minimum flow out of the river (the La Mina minimum, 2.2-7.0
m³/s, out of the Maule chain below B_M_Isla).  `hard_first` puts it back
on the waterway as a hard `fmin`, screened at the waterway's upstream
junction, as PLP does.

**Hydro `Pmin` that is a river flow** (`--pmin-min-flow on`, default;
`rules_policy.PMIN_CLASSES`).  Some PLP `Pmin` values encode a minimum
river flow below the plant, not an operating minimum.  Forced through the
turbine they make a spill-full reservoir infeasible for no physical
reason, so they become a hard minimum-flow user constraint
`<gen>_min_flow`: turbine flow + the spill that reaches the same
downstream junction (a spill waterway between the same junctions, or the
reservoir's spillway when its `spill_junction` is that junction) ≥
`pmin` / production factor, right-hand side in
`UserConstraint/pmin_min_flow`; the generator `pmin` is dropped.  Spill
routed elsewhere (another branch, the sink) never counts.  Classes, from
the CEN PLP base (plp_5y, 2025-10):

| Plant | Class | `hard_first` | Evidence (PLP data; the permit / CEN sources are named, not quoted) |
|-------|-------|--------------|--------------|
| PALMUCHO | (b) ecological flow | min flow (turbine + spill to PANGUE) | Ralco ecological flow (environmental permit) turbined at Palmucho: plpmance PotMin 10.18-27.14 MW by month at PotMax 12-32 MW |
| PANGUE | (b) disguised min flow | min flow (turbine + spill to ANGOSTURA) | plpmance PotMin 0-46.13 MW by month at PotMax 225-450 MW: a seasonal flow schedule |
| PILMAIQUEN | (b) disguised min flow | min flow (turbine + spill to RUCATAYO) | plpmance PotMin 0-4.38 MW by month (cnfce 7 MW) |
| MACHICURA | (b) disguised min flow | min flow (turbine + spill to the Maule Sur canal junction) | plpmance PotMin 0-27 MW, 12+ monthly values: irrigation deliveries |
| ABANICO | (b) disguised min flow | min flow (turbine + spill to ANTUCO) | plpmance PotMin 0.69-2.76 MW by month (cnfce 0) |
| ANTUCO | (a) operating minimum | hard `pmin` | cnfce PotMin 20 MW constant, no plpmance entry |
| ANGOSTURA | (a) operating minimum | hard `pmin` | plpmance PotMin 0 or 40 MW (on/off step); no spill waterway |

Every hydro `Pmin` of the output is covered (soft ones from
`--soft-min-flows` and hard ones, the `plpcnfce.dat` value and the
`plpmance.dat` maintenance schedule alike): class (b), a minimum flow,
is converted; class (a), an operating minimum, stays a `pmin`, hard when
the screen shows it deliverable and adjusted otherwise.  The conversion
log and `rules_screen.json` (`hydro_pmin_summary`) list the minimum
flows, the operating minimums kept, the minimum flows left as a `pmin`
(only with `--pmin-min-flow off` or without a scalar production factor;
warned) and the unclassified plants (warned: add them to
`PMIN_CLASSES` with their PLP evidence).  On the CEN plp_5y base the
summary is 5 minimum flows, 2 operating minimums, 0 left, 0
unclassified.  A minimum flow or `Pmin` the screen cannot deliver even
with that water is adjusted (`--infeasible-rules`), never left as a hard
infeasibility.

### Ecological minimum flows (`plpmanqeco.dat`)

CEN ships `plpmanqeco.dat` ("Archivo de Caudales Ecologicos") with the
monthly PLP since October 2026.  For each central it
lists the natural inflows upstream of it and a minimum flow per stage
(m³/s); stages not listed have no minimum.  The October 2026 file has
PALMUCHO (upstream RALCO, 27.1 m³/s), PANGUE (RALCO + PANGUE, 100),
ANGOSTURA (RALCO + PANGUE + ANGOSTURA, 90) and B_LaMina (B_LaMina,
2.23-6.96 by month), 66 stages each.

**What PLP does with it is not public.**  The public CEN65 code
(the published CEN65 source tree) has no reader for the file and no reference to
it, so the PLP semantics cannot be read from code.  What the data shows:

- The file replaces a generation minimum.  In the 2025-10 PLP the same
  minimums were `plpmance.dat` `PotMin` values: B_LaMina `PotMin`
  2.23-6.96 (Rendi 1, the same numbers as the 2026-10 `QMin`), PALMUCHO
  up to 27.14 MW, PANGUE 20/50 MW.  In the 2026-10 PLP these `PotMin`
  are 0 and `plpmanqeco.dat` carries the minimum.  So the minimum applies
  to the central's release (generation flow), not to a reservoir level.
- The file names upstream natural inflows.  They are only needed if the
  minimum depends on them; the plausible form is
  `min(QMin, Σ upstream natural inflow)`, the legal ecological-flow rule
  (the river does not have to carry more than it brings).  PLP itself
  caps the ecological irrigation flow of the Laja agreement this way:
  `CEN65/src/plp-laja1.f:419`,
  `CauRieCCCE = MIN(LajaCPar%CRieCantEcol, CauAflRucue)`, with
  `CauAflRucue` the stage inflow (`QAfluEta`, line 206).

**Assumed** (default, `--eco-flow-mode cap`): per block,
turbine flow + spill to the same downstream junction ≥
`min(QMin_t, Q_t)`, hard, with `Q_t` the stage duration-weighted mean of
the natural inflows named in the file.  The cap is the conservative
choice: never infeasible for lack of natural water.  Spill counts only
where it reaches the river below the central (the convention of the
`<gen>_min_flow` constraints above): a spill waterway between the same
junctions, or the reservoir spillway whose `spill_junction` is that
junction.  B_LaMina is an intake: its generation arc is the river arc
(to B_M_Isla) and its spill goes to the La Mina canal, so only the river
arc counts.

**Mapping.**  A waterway bound cannot hold a minimum on a sum of arcs,
and the `fmin_rule` cap is a scalar, so the release of the central is
routed through a junction in series:

```
central --turbine / gen waterway-->  <central>_eco  --<central>_eco_min  (floor)-->  downstream
        --spill to the same river-->                --<central>_eco_free (rest)-->
```

`<central>_eco_min` has `fmax = QMin_t` (table `Waterway/eco_flow_qmin`,
0 in the stages without a minimum) and `fmin_rule` (axis `inflow`,
identity segment, `aggregate = stage_mean`, `flows` = the upstream
inflows), so its floor is `min(Q_t, QMin_t)`; `<central>_eco_free`
carries the rest, unbounded.  Water, energy and costs are unchanged;
the LP gains one junction balance row and two flow columns per block
and central, and no new constraint type.  Under SDDP the floor is re-evaluated for every aperture and
forward realization (`Waterway.fmin_rule`).

| `--eco-flow-mode` | Floor of `<central>_eco_min` |
|-------------------|------------------------------|
| `cap` (default) | `min(QMin_t, Q_t)`, hard (soft with `--eco-flow-fcost`) |
| `hard` | `QMin_t`, hard (`fmin`) |
| `soft` | `QMin_t`, shortfall priced at `--eco-flow-fcost` (default: the FlowRight fail cost of the case) |
| `volume` | `min(QMin_t, Q_t, B(V))` on a `FlowRight`, see below |
| `reach` | `min(QMin_t, Q_t, R_t)`, `R_t` the water that can physically reach the central, see below |
| `drop` | no floor; the file is ignored with a warning (the former behaviour) |

In `cap` a central whose upstream names have no `Flow` (zero natural
inflow) or whose inflow carries an `inflow_model` falls back to `hard`
with a warning; a central with no turbine or generation waterway in the
output, or with no positive minimum in the case's stages, is dropped
with a warning.  The conversion log has one line per central.

**Volume-dependent floor (`volume`).**  `volume` implies the cap: the
floor is `min(QMin_t, Q_t, B(V))`, never above the `cap` floor, so it can
only relax.  `B(V)` is a `RightBoundRule` with axis `reservoir_volume` on
the reference reservoir:

```
B(V) = Q̂ · clamp((V − Vmin) / (Vthr − Vmin), 0, 1),   Vthr = Vmin + θ (Vmax − Vmin)
```

with `Q̂ = max_t QMin_t`, `Vmin` / `Vmax` the PLP volume limits of the
reservoir and `θ = --eco-flow-vol-threshold` (default 0.2).  Above `Vthr`
the floor is the `cap` floor; below it falls linearly to 0 at `Vmin`.
The `<central>_eco_min` arc becomes a `FlowRight` (`purpose:
environmental`, non-consumptive, `fmax` = QMin table, `fmin_rule` = the
inflow cap, `bound_rule` = `B(V)`) instead of a waterway.  The default
reference reservoir is the largest reservoir among the centrals named
upstream in the file (RALCO for PALMUCHO, PANGUE and ANGOSTURA), else the
nearest reservoir found walking upstream over waterways, turbines and
spillways (LMAULE for B_LaMina); with neither, or without numeric volume
limits, the central falls back to `cap` with a warning.

The default `θ = 0.2` is an **assumption**, not a regulatory value: the
full minimum holds over the upper 80 % of the usable storage, and the
rule only bites in the lowest fifth, i.e. in drought states where a
reservoir operator would ask for a reduction of the ecological flow.  It
is a sensitivity knob; `θ = 0` gives the `cap` floor (constant rule).

`B(V)` is evaluated where gtopt evaluates `RightBoundRule`s: under SDDP
from the stage-start volume of each forward pass and aperture; in a
monolithic solve once, from the case initial volume `eini`, so a
monolithic run cannot see the volume fall within the horizon.

**Reach-aware floor (`reach`).**  The `cap` floor counts the natural
inflow of every central named upstream, but that water reaches the
central only through the arcs the case has.  On the CEN 2026-10 PLP,
RALCO is in maintenance in stages 18-32 (`plpmance.dat` Pmax 0) and its
spill goes to the sink (`--spill-destination sink`), so only the 27.1
m³/s RALCO → PALMUCHO extraction reaches PANGUE; the `cap` floor (up to
100 m³/s) is then infeasible in almost every stage and hydrology of
the outage, and the SDDP forward
pass piles up feasibility cuts on PANGUE.  `reach` caps the floor at
what can reach the central, changing neither the spill nor the
topology:

```
R_t = Σ_c K_c,t + Σ_u q_u,t
```

`u` are the named inflows at the central's own junction or with an
unbounded path to it (a waterway without a numeric `fmax`, a reservoir
spill that leads to it): `q_u,t` is their smallest stage-mean inflow
over every hydrology of `plpaflce.dat`.  `c` are the other named inflows
(a reservoir whose release reaches the central only through turbines
and bounded waterways): `K_c,t` is the capacity of those first arcs in
stage `t`, `min(capacity, Pmax_t / production_factor)` of a turbine with
`Pmax_t` the smallest `plpmance.dat` Pmax of the stage, and the `fmax`
of a waterway.  `R_t` applies only in the stages where `Σ K_c,t` is
below the largest minimum (elsewhere the floor is the `cap` floor), and
never for a central without such a bounded inflow (B_LaMina).  On CEN
2026-10 it lowers PANGUE to 86.2 m³/s in stage 17 and to 27.1-28.3 in
stages 18-32, and ANGOSTURA to 30-63 m³/s in stages 18-32.  Not counted:
the volume-dependent `plpralco.dat` discharge limit and `fmax`
schedules.  In a binding stage the driest-hydrology `q_u,t` keeps the
floor below what wetter hydrologies could carry (an exact form needs a
per-stage offset in `fmin_rule`).

**Per-central modes.**  Every option is per central; the global flag is
only the default.  The per-central forms follow the converter option
convention (`docs/scripts/converter-options-convention.md`,
`gtopt_shared.element_options`): `CENTRAL=VALUE`, repeatable, several
comma-separated pairs per occurrence, `fnmatch` globs (an exact name wins
over a glob; a later pair wins):

```bash
plp2gtopt -i <CEN PLP bundle> -o case --eco-flow-mode cap \
  --eco-flow-mode-for PALMUCHO=volume,B_LaMina=hard \
  --eco-flow-vol-ref PALMUCHO=RALCO --eco-flow-vol-threshold-for PALMUCHO=0.3
```

The same text works in `~/.gtopt.conf` (`eco_flow_mode_for =
PALMUCHO=volume,B_LaMina=hard`, `eco_flow_vol_ref`,
`eco_flow_vol_threshold`, `eco_flow_vol_threshold_for`).  A name or glob
that matches no central of `plpmanqeco.dat` is an error naming the
closest centrals and listing those of the file; an unknown mode or a
fraction outside [0, 1] is an error too.  A `--eco-flow-vol-ref` or
`--eco-flow-vol-threshold-for` for a central that is not in `volume`
mode is ignored with a warning.  `--eco-flow-mode drop` with an override
still reads the file and maps only the overridden centrals.
**Spill goes to a sink by default** (owner decision 2026-12-06: "los
vertimientos fuera de la cuenca con costo cero es el defecto hasta que
haya una razón para que no sea así").  Spilled water cannot be reused
downstream, so the LP gains nothing by spilling below the crest to feed
the next plant past a capped outlet (the Ralco → Pangue → Angostura
bypass of the `plpralco.dat` limit).  Since 2026-12-23 this holds for every
reservoir (owner rule: spill is subtracted from the reservoir but is not
turbinable downstream, so spilling below vmax is never profitable and no
"only at vmax" row or energy-priced spill cost is needed; the spill keeps
only the 0.1 USD/hm³ gate O&M).  The head ponds routed downstream until
then (owner decision 2026-12-06: Pehuenche → CMNTronco, Pangue →
Angostura, Pilmaiquén → Rucatayo, Cipreses → Isla) are routed only under
`--legacy-profile cen` or an explicit `--spill-downstream`.  Ralco
spills to the sink: routed to Pangue it would bypass its discharge cap.
ELTORO (Lago Laja) keeps no spill at all (natural lake, no spillway).
`gtopt_check_output` flags any large reservoir (emax >= 50 hm³) that
spills below its effective vmax (`spill_below_vmax`; fictitious spills and
intra-stage spill pulses are reported separately).
`--spill-destination downstream` restores the PLP routing for all.
Spill is finite: every drain gets an explicit `spillway_capacity`
(`--spillway-capacity`).
Independently, `--spill-mode overflow` makes the drain an uncontrolled
overflow spillway (crest = `VolReb`, else `emax`), and the
`plpralco.dat` limit caps the net drawdown, spill included, as PLP does
(`--no-ralco-net-drawdown`: turbine flow only).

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
  demand_fail_cost: 492.4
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

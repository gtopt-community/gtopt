# sddp2gtopt — PSR SDDP to GTOpt Converter

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Converts a **PSR SDDP** (*Stochastic Dual Dynamic Programming*, by PSR
Inc.) case directory into a GTOpt JSON planning, mirroring the role
[`plp2gtopt`](plp2gtopt.md) plays for PLP cases.

---

## Overview

PSR SDDP is the commercial hydrothermal-dispatch software developed by
PSR Inc. (Rio de Janeiro), used across Latin America (Brazil, Chile,
Peru, Uruguay, Colombia, …) for medium- and long-term operation
studies.  An SDDP study is stored as:

- A flat collection of fixed-format `.dat` files (`sistem.dat`,
  `chidros1.dat`, `ctermis1.dat`, `hinflw.dat`, `htopol.dat`,
  `deme01s1.dat`, …).
- A **typed JSON snapshot** `psrclasses.json` written by the SDDP GUI
  alongside the `.dat` files when a study is saved.

`sddp2gtopt` has **two interchangeable front-ends** (auto-detected from
the input directory), both feeding the same entity IR + writer:

1. **`psrclasses.json`** — the typed JSON snapshot the SDDP GUI saves.
2. **Raw PSR `.dat`** — the flat file collection real PSR SDDP / NCP
   deployments ship (e.g. the Guatemalan AMM weekly/daily cases), which
   have **no** `psrclasses.json`.  Parsed by the modular per-file readers
   in [`dat_parsers.py`](../../scripts/sddp2gtopt/dat_parsers.py)
   (each subclassing the shared
   `gtopt_shared.base_parser.BaseTextParser`) and orchestrated by
   [`dat_loader.py`](../../scripts/sddp2gtopt/dat_loader.py).

Both produce a single-bus GTOpt planning that `gtopt --lp-only` ingests
directly.  See [the `.dat` front-end](#the-dat-front-end-psr-sddp--ncp)
below.

> ⚠️  **Two flavours of "SDDP"**: this tool targets the **PSR Inc.**
> commercial format only, *not* the academic Julia package
> [SDDP.jl](https://sddp.dev) (Oscar Dowson) which uses
> StochOptFormat (`.sof.json`) and a different schema.

### Who needs this tool?

- Engineers migrating PSR SDDP archives to GTOpt.
- Teams running PLP and SDDP in parallel (e.g. CEN-Chile) who want a
  single solver to cross-validate both dialects.
- Automation pipelines that already produce SDDP cases.

---

## Installation

Installs as part of the GTOpt scripts package:

```bash
pip install ./scripts        # registers sddp2gtopt on PATH
sddp2gtopt --version
sddp2gtopt --help
```

No extra dependencies beyond what `plp2gtopt` already requires
(`numpy`, `pandas`, `pyarrow`).

---

## Quick start

```bash
# Show what's in a case (no conversion)
sddp2gtopt --info  /path/to/sddp_case

# Schema sanity check (exit 0 if OK)
sddp2gtopt --validate /path/to/sddp_case

# Convert (default: writes gtopt_<case>/gtopt_<case>.json next to the case;
# an input named sddp_X writes gtopt_X/gtopt_X.json)
sddp2gtopt /path/to/sddp_case

# Explicit output dir
sddp2gtopt -i /path/to/sddp_case -o /path/to/out

# End-to-end smoke test
sddp2gtopt sddp_demo -o gtopt_demo
gtopt --lp-only -s gtopt_demo/gtopt_demo.json
```

---

## CLI options

| Flag                          | Default | Description                                       |
|-------------------------------|---------|---------------------------------------------------|
| `INPUT_DIR` (positional)      | —       | SDDP case dir (alternative to `-i`)               |
| `-i, --input-dir DIR`         | —       | Same as positional, takes precedence              |
| `-o, --output-dir DIR`        | inferred| Output dir, next to the input (`sddp_X` → `gtopt_X`, else `gtopt_<X>`); the JSON is `<dir>/<dir-name>.json` |
| `--hydro-cost $/MWh`          | `0`     | Uniform hydro water-value stand-in (no-storage .dat)|
| `--compress-csv {auto,never,always}` | `auto` | CSV input tables >= 4 KiB as `<name>.csv.zst` ([Compressed CSV files](../input-data.md#compressed-csv-files)) |
| `--import-limit MW`           | —       | `.dat` path: cap aggregate interconnection import (GUA↔MEX ≈ 200); see [Interconnection imports](#interconnection-imports) |
| `--blocks-per-stage K`        | `0`     | `0` = single-stage monolithic; divisor of horizon → daily stages → sddp/cascade |
| `--num-scenarios N`           | all     | Block studies: keep the first N historical series |
| `--method {sddp,monolithic,cascade}` | `sddp` | Block studies: planning method written to the JSON.  `sddp`/`cascade`: one phase per stage, one scene per scenario, apertures; `monolithic`: one phase over the whole horizon (one full-horizon LP per scenario; gtopt solves a multi-phase case phase by phase, myopically) |
| `--additional-years auto\|N` | `auto` | Block studies: buffer years appended to the horizon (`auto` = `NUMERO DE ANOS ADICIONAL`); each repeats the last study year's data, stages named `<label>-buffer`.  The inflow series run on into the next historical years, as PSR's forward series do; the PSR replay (no wrap) stops with an error when the `hinflw` record has no such year |
| `--water-values-from XLSX` | — | Block studies: XM long-term SDDP workbook (sheet `VALOR MARGINAL AGUA`, optional `Evo Embalses`) → one boundary cut on the reservoir end volumes (`boundary_cuts.csv`, `future_cost_array`); see [XM water values](#xm-water-values-as-a-boundary-cut---water-values-from) |
| `--water-values-month YYYY-MM` | horizon end | Month of `--water-values-from` used (default: the month the converted horizon ends, buffer years included) |
| `--water-values-units {usd_mwh,kusd_hm3}` | `usd_mwh` | Reading of the XM values: energy-equivalent USD/MWh (× cumulative production factor × 10⁶/3600 MWh/hm³ per MW/(m³/s)), or the literal `kUSD/hm3` label (× 1000) |
| `--deficit-segments {first,all,split}` | `first` | Block studies: `first` = one demand per bus priced at the first deficit segment; `all` = native `model_options.demand_fail_segments` curve; `split` = one `<demand>_deficit<k>` demand per segment (see [Deficit cost curve](#deficit-cost-curve---deficit-segments)) |
| `--coupler-mode {tie,raw}` | `tie` | Block studies: bus couplers / bus sections with a placeholder reactance (`\|X\|/V²` below gtopt's tie floor, or below 1/50 of their kV-class median with `X/R < 3`) are written as gtopt's explicit zero-impedance tie (`reactance: 0`, lossless; ratings, uids and buses kept); `raw` keeps the source reactance |
| `--legacy-auto-penalty`       | off     | Block studies: old handling of PSR automatic penalties (`Penal: -1`): `vminme` rows dropped, `mntome` rows hard.  Default: priced at the PSR automatic penalty (see [Automatic penalties](#automatic-penalties-penal--1)) |
| `--irrigation-mode {hard,soft}` | `hard` | Block studies: irrigation (`riegme`) and minimum total outflow (`mntome`) as binding rules after a deliverability screen against the water that can reach the plant (`hard`), or priced (`soft`: the `.dat` penalty, else 1.1 × deficit cost × downstream production factors), for comparison.  Independent of `--qmin` |
| `--qmin {soft,hard,off}` | `soft` | Minimum turbined flow (`chidro` `QMin`, PSR `min_turbine`), capped at the turbine capacity and the available power over the production factor.  `soft` (PSR semantics, SDDP Manual sec. 3.3.3): priced floor (`fmin_fcost` = the `.dat` penalty, else 1.1 × deficit cost × accumulated production factor) whatever `--irrigation-mode` is, kept out of the hard deliverability screen; `hard`: binding floor after the cascade-aware deliverability screen; `off`: not modelled (see [Minimum turbined flow](#minimum-turbined-flow---qmin)) |
| `--max-outflow` / `--no-max-outflow` | on | Block studies: model `mxtome` (maximum total outflow) as a soft cap on turbined + spilled flow (see [Maximum total outflow](#maximum-total-outflow-mxtome)) |
| `--spillway` / `--no-spillway` | on | Block studies: every reservoir gets an uncapped overflow `Waterway` `vt_<plant>`, separate from the controlled release, so `mntome`/`mxtome` bind only turbined + gated spill.  `--no-spillway` = PSR eq. 4.5, every spill inside the total outflow (see [Spillways](#spillways---spillway)) |
| `--spillway-capacity {source,default,none}` | `source` | Block studies: spillway `vt_` capacity: published value of the dam (`data/*_spillway_capacity.csv`) else the default; the default for all; or uncapped |
| `--spillway-default-capacity M3S` | `6000` | Block studies: spillway capacity of a reservoir with no published value (flagged in the log) |
| `--spill-pond-below HM3` | `5` | Block studies: below this usable storage `VMax − VMin` a plant is a run-of-river intake pond: its spill stays the river (`s_` to `VAA`), no spillway |
| `--spill-destination {sink,downstream}` | `sink` | Block studies: where reservoir spill goes: `sink` leaves the system (never turbined, withdrawn or counted towards a minimum flow downstream), except for a diversion reservoir whose `VAA` plant is not below its turbine (the spill is that river's only water: it keeps the PSR route); `downstream` reaches the `VAA` plant, for comparison |
| `--spill-cost {none,psr}` | `none` | Block studies: price of spilled water (spillways, PSR spill waterways, junction drains): `none` = free; `psr` = the `sddp.dat` spill penalty on every spill path, for comparison |
| `--spill-om-cost USD_PER_HM3` | `0.1` | `model_options.spill_om_cost` (both front-ends): reservoir-gate spill O&M tie-break, added on top of any `--spill-cost psr` price; `0` writes `0` (off). See [usage](../usage.md#reservoir-spill-om-cost) |
| `--legacy-profile coes` | none | Block studies: replicate the COES PSR SDDP conventions: `--no-spillway` and `--spill-cost psr` (explicit flags win).  Default: the clean gtopt network (spillways to the sink, free spill) |
| `--info`                      | off     | Print case summary and exit                       |
| `--validate`                  | off     | Run schema sanity checks and exit                 |
| `--sanity-report PATH` | not set | Write the post-conversion data-quality report as JSON (the summary is always logged): per-kV `|X|/V²` / `R/V²` distribution and lines below the tie threshold, kV-class impedance outliers, X/R, non-standard / mistyped bus kV, zero-rated units (and those still committed), profiles outside [0, 1], reservoirs without `emin` under an agreement reserve level, water-right rewards above the demand fail cost.  Same report on an existing case: `python -m gtopt_shared.sanity_report case.json` |
| `-l, --log-level LEVEL`       | `INFO`  | `DEBUG` / `INFO` / `WARNING` / `ERROR` / `CRITICAL`|
| `--no-color`                  | off     | Plain console output                              |
| `--operator {auto,none,aemo,amm,cen,coes,eor,xm}` | `auto` | Operator whose conventions apply (detected from the input); logged, does not change the output yet |
| `--source-version X`          | detected| SDDP layout generation (`16`, `17`); see [Supported source versions](#supported-source-versions) |
| `-V, --version`               | —       | Print version and exit                            |

### XM water values as a boundary cut (`--water-values-from`)

PSR input bundles carry no future-cost function, so a block study converted
without buffer years leaves the end storage free and the LP empties the
reservoirs.  XM publishes its long-term SDDP runs as Excel workbooks
(`LP_*.xlsm`); `--water-values-from` reads one month of them (default: the
month the horizon ends) and writes a single cut

```
α ≥ Σ_r wv_r · (V̂_r − V_r)        (installed as an equality, α free)
```

on the end volumes `V_r` [hm³] of the reservoirs XM lists:

- `wv_r` [USD/hm³] = XM water value [USD/MWh] × cumulative production
  factor of the reservoir at the last stage (its turbine plus every plant
  downstream on the turbined-water path) [MW/(m³/s)] × 10⁶/3600.  The sheet
  is labelled `kUSD/hm3`, but its values are of the same order for high- and
  low-head reservoirs and track XM's marginal cost, so they are read as
  energy-equivalent USD/MWh (US$ constant at the start of the simulation);
  `--water-values-units kusd_hm3` takes the label literally.
- `V̂_r` = XM's mean end volume of the month (`Evo Embalses`, fraction of the
  useful volume, mapped onto `vmin`/`emax` of the case), else `eini`.

Reservoirs XM does not list stay out of the cut (logged).  The workbook is
read with openpyxl `data_only` (macros never run).

## Importing PSR SDDP results (`--results`)

```bash
sddp2gtopt -i sddp_case -o gtopt_case --results           # graf CSVs in sddp_case/
sddp2gtopt -i sddp_case -o gtopt_case --results psr_out --results-only
```

| Flag | Default | Description |
|------|---------|-------------|
| `--results [PATH]` | off | Import the PSR SDDP results in PATH as a gtopt output directory; without PATH: the input directory |
| `--results-only` | off | With `--results`: skip the conversion and import against the planning JSON already in the output directory |
| `--results-output DIR` | `<output dir>/results_sddp` | Where the imported results go (kept apart from `<out>/results`, where a gtopt run of the case writes) |

| PSR file | Unit | gtopt stream |
|----------|------|--------------|
| `gerter.csv`, `gergnd.csv`, `gerhid.csv` | GWh | `Generator/generation_sol` [MW] |
| `gerbat.csv` | GWh | `Battery/fout_sol` [MW] |
| `cmgbus.csv` | $/MWh | `Bus/balance_dual` |
| `demxba.csv`, `defbus.csv` | GWh | `Demand/load_sol` (= demand - deficit), `Demand/fail_sol` [MW] |
| `cirflw.csv` | MW | `Line/flow_sol` |
| `qturbi.csv` | m3/s | `Turbine/flow_sol` |
| `qverti.csv` | m3/s | spill waterway `s_<plant>` (else `Junction/drain_sol`) |
| `volfin.csv` | hm3 | `Reservoir/efin_sol`, `eini_sol`, `energy_sol` |
| `valagu.csv` | k$/hm3 | `Reservoir/water_value_dual` [$/hm3] |

Each "graf" CSV holds a short header and a `Stag,Seq.,Blck,<agent>...` row:
`Stag` is the stage, `Seq.` the scenario (series) and `Blck` the block of the
stage; energies become mean MW over the block hours.  Agents are matched by
name with the prefixes sddp2gtopt gives hydro elements (`r_`, `tb_`, `j_`,
`s_`, `d_`) and its `_<code>` line suffix.  PSR volumes are stage values: the
per-block `Reservoir/energy_sol` is interpolated within each stage.  The graf
files hold no operating cost, so `solution.csv` reports the cost estimated as
generation x `gcost` + deficit x fail cost (a warning says so).  Battery state,
charge and duals are not in these files.  `gtopt2sddp --results` writes the
same files from a gtopt run.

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
gtopt_compare_runs <out>/results_sddp <out>/results   # external vs gtopt
```

`solution.csv` reports, per (scene, phase), the probability-weighted cost of
the scene from the phase on (the convention of a phased gtopt run; the whole
horizon in a single-phase case).  Names that match no element of the case
are listed as warnings (console, `solver_status.json`, `README.md`).

---

## Supported source versions

| Version | Supported | Tested | Notes |
|---------|-----------|--------|-------|
| `16` (default) | yes | yes — `tests/data/dat_case` | Fixed-width layouts of SDDP releases before 17 (`dcirc` with or without `$version=`, header-located columns) |
| `17` | yes | yes — `tests/data/sddp_block_case` | Adds the `!Code,` CSV layouts (`dcirc`, `mcirc`, `ccombu`, `gndsite`), per-table unit overrides, binary `blrenw` profiles |

**Detection**: a `.dat` whose first three lines hold a `!Code,` header →
`17`.  Otherwise undetectable (the 17 reader also accepts fixed-width
files; `psrclasses.json` carries no release) and the default applies.  The
resolution is logged by the converter.

`--source-version X` overrides the detected version.  An unknown version
(detected or given) falls back to the closest supported one with a
warning; a supported but untested version is kept with a warning.  The
same list is printed by `--help` (generated from `SOURCE_FORMAT` in
`sddp2gtopt/source_version.py`).  See
[Supported source versions](../scripts-guide.md#supported-source-versions)
for every converter.

---

## PSR SDDP input file format

A vanilla SDDP case directory (e.g. the vendored
[`tests/data/case0/`](../../scripts/sddp2gtopt/tests/data/case0/)) contains
~15 files.  v0 reads only `psrclasses.json`; the rest are listed for
context — they will be parsed by v1+ when present without a JSON
snapshot.

| File              | Format    | Used in v0 | Holds                                                              |
|-------------------|-----------|:----------:|--------------------------------------------------------------------|
| `psrclasses.json` | JSON      |  ✅        | Typed snapshot of every PSR collection (the v0 source of truth)    |
| `sddp.dat`        | text      |    —      | Study control: stages, blocks, deficit cost, discount rate         |
| `sistem.dat`      | text      |    —      | System list (one per area)                                         |
| `chidros1.dat`    | text      |    —      | Hydro plant params (Vmin/Vmax, Qmin/Qmax, FP, head/tail curves)    |
| `ctermis1.dat`    | text      |    —      | Thermal plant params (G/CEsp segments, Comb/fuel index)            |
| `ccombus1.dat`    | text      |    —      | Fuel definitions per system (Custo, EmiCO2, PC)                    |
| `htopol.dat`      | text      |    —      | Hydro topology (turbine → spill → downstream)                      |
| `hparam.dat`      | binary    |    —      | AR-P inflow model coefficients                                     |
| `hinflw.dat`      | text      |    —      | Historical inflow series (year × month × station)                  |
| `deme01s1.dat`    | text      |    —      | Demand profile (block × stage)                                     |
| `mhdadds1.dat`    | text      |    —      | Hydro additional/maintenance data                                  |
| `coral.dat`       | text      |    —      | Solver settings                                                    |
| `estima.dat`      | text      |    —      | Inflow-estimation parameters (AR-P order, year range)              |
| `unimon.dat`      | text      |    —      | Currency / unit conversions                                        |
| `index.dat`       | text      |    —      | Catalog of 325 SDDP output variables (used as parity reference)    |

### What's inside `psrclasses.json`

A flat top-level dictionary `{collection_name: [entity, ...]}`.  Every
entity carries:

- `reference_id` (int) — the canonical cross-reference key.
- `code` (int) — 1-based PSR uid (often shown in SDDP reports).
- `name` (str) — human label.
- `classType` (int) — internal type tag (mostly ignorable).

References between entities (e.g. `PSRThermalPlant.fuels`,
`PSRDemand.system`) are arrays/scalars of `reference_id`.
:class:`sddp2gtopt.psrclasses_loader.PsrClassesLoader` indexes them so
resolution is O(1).

### Collections seen in `case0`

```
PSRStudy                       1
PSRSystem                      1
PSRDemand                      1
PSRDemandSegment               1
PSRFuel                        2
PSRThermalPlant                3
PSRHydroPlant                  1
PSRGaugingStation              2
PSRNetwork                     1   (container — ignored)
PSRNetworkDC                   1   (container — ignored)
PSRElectrificationNetwork      1   (container — ignored)
PSRHydrologicalNetwork         1   (container — ignored)
PSRHydrologicalPlantNetwork    1   (container — ignored)
PSRInterconnectionNetwork      1   (container — ignored)
PSRGasNetwork                  1   (container — ignored)
```

Container collections (the `*Network` family) wrap the actual entities
and currently carry no data we need; v0 ignores them.

---

## Mapping PSR SDDP elements → GTOpt

The conversion is a per-collection transformation.  Each PSR entity
type is parsed by a function in
[`sddp2gtopt/parsers.py`](../../scripts/sddp2gtopt/parsers.py) into a
typed dataclass from
[`sddp2gtopt/entities.py`](../../scripts/sddp2gtopt/entities.py); the
writer in
[`sddp2gtopt/gtopt_writer.py`](../../scripts/sddp2gtopt/gtopt_writer.py)
then assembles the GTOpt JSON.

### High-level table

| PSR collection / field           | GTOpt target                       | v0 status         |
|----------------------------------|------------------------------------|-------------------|
| `PSRStudy`                       | top-level `options` + `simulation` | ✅ full            |
| `PSRSystem`                      | `system.bus_array` (synthesised)   | ✅ single-system   |
| `PSRDemand` + `PSRDemandSegment` | `demand_array`                     | ✅ inline `lmax`   |
| `PSRFuel`                        | absorbed into thermal `gcost`      | ✅                 |
| `PSRThermalPlant`                | `generator_array` (thermal)        | ✅ collapsed bid   |
| `PSRHydroPlant`                  | `generator_array` (hydro)          | ⚠️ flattened       |
| `PSRGaugingStation`              | inflow time-series                 | ⏳ deferred (v2)   |
| `htopol.dat` topology            | reservoir/turbine cascade          | ⏳ deferred (v2)   |
| `ccombus1.dat` / multi-bus       | extra `bus_array` + `line_array`   | ⏳ deferred (v3)   |
| `PSRInterconnection*`            | `line_array`                       | ⏳ deferred (v3)   |
| Multi-system cases               | multiple `system` blocks           | ⏳ deferred (v4)   |

### `PSRStudy` → `options` + `simulation`

| PSR field             | GTOpt target / formula                        |
|-----------------------|-----------------------------------------------|
| `Ano_inicial`         | reference year (logged, not in JSON)          |
| `Etapa_inicial`       | 1-based stage index (logged)                  |
| `Tipo_Etapa`          | sets per-stage hour budget (see below)        |
| `NumeroEtapas`        | length of `simulation.stage_array`            |
| `NumeroBlocosDemanda` | blocks per stage                              |
| `min(DeficitCost)`    | `options.demand_fail_cost`                    |
| `TaxaDesconto`        | `options.annual_discount_rate`                |
| `CurrencyReference`   | preserved on `SystemSpec.currency`            |

**Stage hour budget** (used to compute block durations and convert
demand from GWh → MW):

| `Tipo_Etapa` | Cadence    | Hours / stage |
|:-:           |------------|--------------:|
| 1            | weekly     | 168           |
| 2            | monthly    | 730           |
| 3            | trimester  | 2190          |
| other        | (fallback) | 730           |

These are nominal averages — calendar-aware durations are deferred to
v2 once `mhdadds*.dat` parsing lands.  Block duration is
`stage_hours / num_blocks`.

### `PSRSystem` → bus

v0 collapses each PSR system to a single synthesised bus
named `sys_<code>_bus`.  The bus carries every generator and demand
in that system.  Multi-bus topology (from `ccombus*.dat`) is the v3
deliverable.

| PSR field         | GTOpt target                                                  |
|-------------------|---------------------------------------------------------------|
| `code`            | derives the synthetic bus name (`sys_{code}_bus`)             |
| `name`            | logged, not in JSON                                           |
| `UnM`             | currency tag (logged, not in JSON)                            |

> Multi-system cases are **rejected** with a clear `ValueError`
> rather than silently collapsing all systems to one bus.

### `PSRFuel` → thermal cost component

Fuels are not standalone GTOpt entities; they only serve to compute
each thermal plant's `gcost`.

| PSR field      | Used as                                          |
|----------------|--------------------------------------------------|
| `Custo[0]`     | $/fuel-unit price (the `cost` factor)            |
| `UE`           | Fuel unit (informational, e.g. `MWh`, `m³`)      |
| `EmiCO2`       | logged; emission cost not yet wired in v0        |
| `reference_id` | resolved from `PSRThermalPlant.fuels[]`          |

### `PSRThermalPlant` → `generator_array`

Each thermal plant becomes one entry in `system.generator_array`.

| PSR field       | GTOpt field      | Notes                                                                |
|-----------------|------------------|----------------------------------------------------------------------|
| `name`          | `name`           | Falls back to `thermal_<code>` when blank                            |
| `code`          | `uid` (offset)   | GTOpt uids are sequential within the array, not direct copies        |
| `GerMin[0]`     | `pmin`           |                                                                      |
| `GerMax[0]`     | `pmax`           |                                                                      |
| `PotInst[0]`    | `capacity`       | Same as `pmax` for v0                                                |
| `G(i)`          | segment cap      | Up to 3 piecewise segments (i = 1..3); zero-cap segments dropped     |
| `CEsp(i,1)`     | × fuel cost      | Specific consumption (fuel-unit / MWh)                               |
| `fuels[0]`      | fuel reference   | `PSRFuel.reference_id` to look up the price                          |
| `CTransp[0]`    | (logged)         | Transport cost; not yet added to `gcost`                             |
| `system`        | bus picker       | Picks `sys_<system.code>_bus`                                        |

**Cost computation (single-segment v0)**:

```
gcost = min(over segments) [ CEsp(i,1) × fuels[0].Custo[0] ]
```

Worked example from `case0`:

| Plant     | `G(1)` | `CEsp(1,1)` | Fuel ref → Cost   | gcost ($/MWh) |
|-----------|-------:|------------:|-------------------|--------------:|
| Thermal 1 | 100    | 10.0        | Fuel 1 → 0.8      | **8.0**       |
| Thermal 2 | 100    | 15.0        | Fuel 1 → 0.8      | **12.0**      |
| Thermal 3 | 100    | 12.5        | Fuel 2 → 1.2      | **15.0**      |

> v0 collapses the up-to-3-segment bid curve to its **cheapest**
> segment, which preserves the merit order but loses the convex bid
> shape.  Multi-segment piecewise gcost is a v2 enhancement (writer
> already emits the `g_segments` list — only the writer needs an
> upgrade).

### `PSRHydroPlant` → `generator_array` (flattened)

Hydro plants are modelled as **zero-cost generators** in v0 — full
reservoir + turbine + inflow chains arrive in v2 once we parse
`htopol.dat` and the gauging-station series.

| PSR field    | v0 mapping                | v2+ target                          |
|--------------|---------------------------|--------------------------------------|
| `PotInst[0]` | generator `pmax` & `cap`  | `Turbine.pmax`                       |
| `Vmin[0]`    | (ignored)                 | `Reservoir.vmin`                     |
| `Vmax[0]`    | (ignored)                 | `Reservoir.vmax`                     |
| `Vinic`      | (ignored)                 | `Reservoir.vinic`                    |
| `Qmin[0]`    | (ignored)                 | `Turbine.qmin` / waterway lower band |
| `Qmax[0]`    | (ignored)                 | `Turbine.qmax`                       |
| `FPMed[0]`   | (ignored)                 | `Turbine.conversion_rate`            |
| `station`    | (ignored)                 | inflow series source                 |
| `htopol.dat` | (not parsed)              | `Junction` + `Waterway` cascade      |

The v0 limitation means hydro is "infinite-water" — every block can
dispatch up to `PotInst` MW for free, regardless of physical
availability.  This is acceptable for an LP-build smoke test on
`case0` (1 MWh/block hydro, no reservoir tightness) but unsafe for
real studies.

### `PSRGaugingStation` → inflow series (deferred)

v0 parses the station name + raw `Vazao` series for diagnostics
(`--info` shows the series length), but the inflows are **not wired
into the planning** until the hydro topology lands in v2.

### `PSRDemand` + `PSRDemandSegment` → `demand_array`

Each `PSRDemand` is one entry in `system.demand_array`; the time-series
profile comes from the matching `PSRDemandSegment` (linked via
`demand` reference_id).  v0 emits the profile inline as
`lmax[stage][block]`, no Parquet file.

| PSR source                          | GTOpt field   | Conversion                    |
|-------------------------------------|---------------|-------------------------------|
| `PSRDemand.name`                    | `name`        |                               |
| `PSRDemand.system`                  | `bus`         | bus picked from `PSRSystem`   |
| `PSRDemandSegment.Demanda(1)[s]`    | `lmax[s][b]`  | see formula below             |

**Unit conversion (GWh / stage  →  MW / block)**:

```
mw_block_b = (gwh_stage_s × 1000) / block_hours
```

where `block_hours = stage_hours(Tipo_Etapa) / num_blocks`.  When the
PSR series is **shorter** than `num_stages`, the tail is zero-padded;
**longer** series are truncated.  The same value is replicated across
every block within a stage (per-block load shape from `Duracao(i)`
weights is a v2 enhancement).

Worked example from `case0` (Tipo_Etapa = 2 → 730 h, 1 block):

| Stage | `Demanda(1)` (GWh) | `lmax` (MW)        |
|------:|-------------------:|-------------------:|
| 1     | 8.928              | 8.928 × 1000 / 730 ≈ **12.23** |
| 2     | 8.064              | 8.064 × 1000 / 730 ≈ **11.05** |

---

## Stages, blocks, scenarios

| GTOpt concept    | PSR source                              |
|------------------|-----------------------------------------|
| `stage_array`    | one entry per `NumeroEtapas`            |
| `block_array`    | `NumeroBlocosDemanda` blocks per stage  |
| `scenario_array` | always **1** in v0 (probability = 1)    |

Cases with several scenes (the `.dat` front-end with SDDP / cascade)
get `Scene.exchange_group` from `gtopt_shared.scene_exchange`
, as in `plp2gtopt`.
Multi-scenario stochasticity (forward/backward Monte-Carlo from
`Series_Forward` / `Series_Backward` and the AR-P inflow model in
`hparam.dat`) is the v4 deliverable.  Until then the converted
planning is **deterministic** — single-scenario, expected-value
demand, and (in v2+) deterministic inflows.

---

## Output schema

The converter writes a single JSON file shaped like the small
reference cases under [`cases/c0`](../../cases/c0/system_c0.json) and
[`cases/s1b`](../../cases/s1b/s1b.json):

```json
{
  "options":   { "annual_discount_rate": …, "use_single_bus": true,  … },
  "simulation":{ "block_array": [...], "stage_array": [...], "scenario_array": [...] },
  "system":    { "name": "…", "bus_array": [...], "generator_array": [...], "demand_array": [...] }
}
```

The `psrclasses.json` and NCP `.dat` front-ends write every series inline (no data
files).  The multi-file block-case front-end
([below](#multi-file-psr-sddp-block-cases-demedbf-studies)) writes long
Parquet tables under the output directory, as plp2gtopt does:
`Generator/{pmax,pmin,pmin_fcost,gcost}`, `GeneratorProfile/profile`,
`Demand/lmax`, `Flow/discharge`, `Line/{active,tmax_ab,tmax_ba}`,
`Reservoir/{emax,soft_emin}`, `Waterway/{fmin,fmax}` and
`Turbine/{production_factor,capacity}`.

---

## Test fixture library

`scripts/sddp2gtopt/tests/data/` ships six standalone cases, each
small enough to read by hand:

| Fixture                | Source       | What it covers                                                     |
|------------------------|--------------|--------------------------------------------------------------------|
| `case0/`               | upstream PSR | Real PSR sample (1 system, 3 thermal, 1 hydro, 2 stations)         |
| `case_min/`            | hand-crafted | Smallest valid case (1 thermal, 1 demand, 1 stage, 1 block)        |
| `case_thermal_only/`   | hand-crafted | Thermals only, multi-fuel, 3 stages × 2 blocks                     |
| `case_two_systems/`    | hand-crafted | Two `PSRSystem` — must trigger a clear conversion error            |
| `case_bad_no_study/`   | hand-crafted | Missing `PSRStudy` — must fail `--validate`                        |
| `case_bad_truncated/`  | hand-crafted | Truncated JSON — must surface a parse error                        |

`case0/` is vendored from
[`psrenergy/PSRClassesInterface.jl`](https://github.com/psrenergy/PSRClassesInterface.jl)
under the Mozilla Public License 2.0 (see
`tests/data/LICENSE-PSRClassesInterface`).  The hand-crafted cases use
the same JSON schema PSR SDDP writes natively, so adding a new fixture
only requires authoring a `psrclasses.json` — no PSR install needed.

### Adding a fixture

1. Create `scripts/sddp2gtopt/tests/data/case_<name>/psrclasses.json`
   with at least `PSRStudy` and `PSRSystem`.
2. Add a session-scoped fixture to
   [`tests/conftest.py`](../../scripts/sddp2gtopt/tests/conftest.py)
   that returns the directory.
3. Reference it from any `test_*.py`; the fixture is injected via
   pytest argument names.

---

## The `.dat` front-end (PSR SDDP / NCP)

When the input directory has **no `psrclasses.json`** but does contain a
`sddp.dat`, `sddp2gtopt` switches to the raw-`.dat` front-end.  This is
the format real PSR SDDP / NCP deployments ship — including the
Guatemalan AMM weekly (`NCP`) and daily (`PDD_DIARIO`) cases.

### Files read

| file            | parser class    | → entity / use                                   |
|-----------------|-----------------|--------------------------------------------------|
| `sddp.dat`      | `ControlParser` | `StudySpec` (cadence, stages, deficit, discount) |
| `sistem.dat`    | `SystemParser`  | `SystemSpec` list                                |
| `ccombu*.dat`   | `FuelParser`    | fuel `Custo` ($/MWh) → thermal cost              |
| `ctermi*.dat`   | `ThermalParser` | `ThermalSpec` (`gcost = CEsp × Custo + CVaria`)  |
| `chidro*.dat`   | `HydroParser`   | `HydroSpec` (installed `Pot`)                     |
| `cpde*.dat`     | `DemandParser`  | hourly demand → per-block `lmax`                 |

Each parser subclasses `gtopt_shared.base_parser.BaseTextParser` — the
same shared base `plp2gtopt`'s parsers use.

### Cost model (the key win over the PSS/E network export)

PSR `.dat` carries the economics a PSS/E `.raw` lacks.  Each thermal
unit's GTOpt `gcost` is computed per segment as
`CEsp(i) × fuel.Custo + CVaria`, where `Comb` selects the fuel and
`G(i)` are the segment capacity percentages — so the converted DC
dispatch follows the real PSR merit order.

### Multi-bus network (`dbus.dat` + `dcirc.dat`)

When both `dbus.dat` and `dcirc.dat` are present, the converter emits a
**multi-bus DC OPF** (`use_kirchhoff = true`):

- **buses** from `dbus.dat` (one GTOpt `Bus` per node);
- **generator → bus** routing from the `dbus.dat` plant columns (matched
  by name — 100 % of the Guatemalan thermal+hydro plants map);
- **circuits** from the fixed-width `dcirc.dat` (lines + transformers):
  `RESIS`/`REACT` are **% on the 100 MVA system base**, so
  `x_pu = X/100` (no bus voltage involved); extremes are floored
  (1e-4 p.u., well below the 1e-3 p.u. tie threshold) and capped
  (20 p.u.) to keep the LP well-conditioned;
- **coupler circuits** (bus ties with `x_pu < 1e-3`, i.e. X < 0.1 %,
  written as `model_options.dc_line_reactance_threshold = 1e-3`) use
  gtopt's default `tiny_reactance_mode = "tie"`: a zero-impedance tie
  that forces equal bus angles, with the flow free within `tmax`.  The
  converter no longer pins `"dc"`.  Pass
  `--set model_options.tiny_reactance_mode=dc` to model them as KVL-free
  DC links instead (as ties, a coupler's `tmax` can bind and parallel
  circuits between the same buses carry no flow);
- **bus voltages** (`Bus.voltage`, metadata only) from **`Volt.dat`**
  (name-suffix + neighbour inference fill the generator-terminal buses
  absent from it).  `Volt.dat` rows whose kV is non-standard and copies
  the bus-name suffix (`ESC-692` typed as 692 kV) are corrected to the
  voltage class (692 → 69, 342 → 34.5, 232 → 230, 132 → 13.8) with a
  warning;
- **per-bus demand** from `cpdexbus.dat` (one `Demand` per load node).

Falls back to a single bus when `dbus`/`dcirc` are absent.

### Full hydro topology + water value

When `chidroGU.dat` carries real storage (any plant with `VMax > 0`) the
converter builds the **entire hydraulic network** rather than flattening
hydros to generators:

- a **Junction** per plant (its headwater node).  PSR gives two
  downstream codes: `TAA` receives the turbined water, `VAA` the spilled
  water (blank = out of the system).  The junction is `drain`-enabled
  (spill to sea, PSR `SerVer = 0`) only when `VAA` is blank; otherwise
  an uncapped spill **Waterway** carries the surplus to the `VAA`
  plant's junction, so spilled water stays in the cascade;
- a spillway **Waterway** `vt_<plant>` on every reservoir (see
  [Spillways](#spillways---spillway));
- a **Reservoir** on that junction for every storage plant — `emin`/`emax`
  = `VMin`/`VMax` [hm³], and the **initial volume** from `VInic`: per-unit
  of the useful volume (`VMin + VInic·(VMax − VMin)`) when the header has no
  `tini` column or `tini` = 0, or an *elevation* (metres) interpolated over
  the reservoir's embedded cota–vol curve when `tini` = 1 (the Guatemalan
  AMM files); `use_state_variable` so the end-volume couples to the cut;
- a **Turbine** per plant debiting its junction and crediting the
  junction of the `TAA` plant (a blank `TAA` sends the turbined water to
  sea).  `production_factor = FPMed`, `capacity = QMax`;
- a **Flow** injecting each plant's natural inflow (`inflow.csv`, m³/s).

The hydro generators carry **no fuel cost** — dispatch is governed
physically by the turbines and the water value rides a **single boundary
cut** on the reservoir end-volumes: a `boundary_cuts.csv` whose per-reservoir
column is `−WV` ($/hm³, from `watervcp.csv` × 1000) and `rhs = ΣWV·emax`,
so the marginal cost of releasing stored water from reservoir *r* is `WVᵣ`.
A **negative** PSR water value (stored water is a liability, e.g. a
costly spill) is kept in the cut with its sign; only the soft end target
(`efin` / `efin_cost`, emitted when PSR ships an end volume) requires a
positive water value.

The case writes `scale_objective = 1` + `auto_scale` (the cut rows are
divided by `scale_objective`, so a raw-money objective keeps the water
value undistorted).

When `chidroGU.dat` has **no** storage the legacy generator model still
applies: per-plant `gcost = WV · 3.6 / FPMed` (capped at the deficit
cost) and a run-of-river inflow cap (`pmax = min(Pot, inflow · FPMed)`),
with `--hydro-cost <$/MWh>` as a uniform fallback.

### Method: monolithic by default (sddp/cascade for multi-week)

A one-week NCP dispatch is a **deterministic single-horizon** problem, so
it solves **monolithically** (like the plexos2gtopt cases) — 1 stage ×
N hourly blocks, the boundary cut wired into `monolithic_options`.

`--blocks-per-stage K` (a divisor of the horizon, e.g. `24` = daily)
splits the horizon into ≥ 2 stages and emits the SDDP decomposition layer
(`phase_array` / `scene_array` / `aperture_array`), so the case runs under
the **sddp** method (the cut moves to `sddp_options`) — and `cascade` by
setting `options.method = cascade` (`gtopt --set method=cascade`).  Reservoir
volumes then couple across
stages.  This is intended for genuine **multi-week** horizons; for a
single week it adds the seasonal water value only as a near-constant
terminal term (the high-value reservoirs are small daily-regulation ponds,
the large reservoir has ≈ 0 water value), so monolithic is the right default.

### The LMP cross-check (vs PDD `cmgbuscp.csv`)

The multi-bus **topology + economics are reproduced**: the network builds
and congests, the **interconnection import cap** (`--import-limit 200`,
the EOR GUA↔MEX tie limit) stops the $0 Mexico import fuels (~1.8 GW)
flooding the dispatch, and the system marginal cost lands in a sensible
band. The main modelling difference left is the **seasonal water-value
floor**: a multi-week model keeps hydro priced even off-peak (water saved
now serves later weeks), which a single-week horizon cannot impose unless
the water value prices *every* hydro release.

### Interconnection imports

Import generators (the external market's offer) are shaped by the
market data shipped with the case:

- `PRECIOSMEX.csv`: an hour priced blank or 0 for an import unit (its own
  series or the regional one it inherits) caps the unit at 0 in that
  hour; a unit never offered is left out.  Without `PRECIOSMEX.csv`, an
  import unit whose fuel cost is 0 has no offer and is left out.
- `RESTMEX` schedules (`=` / `>`) fix or floor an import and keep it
  available in their hours.
- `--import-limit MW` is applied after those schedules: the peak MW of
  the fixed-schedule imports is subtracted from the limit and only the
  flexible imports are scaled into the remaining room.  When the fixed
  imports alone exceed the limit, a warning is logged and the flexible
  imports are closed.

### Example

```bash
# Guatemalan AMM daily NCP case (extracted .dat directory)
sddp2gtopt --info  ./ncp_pdd
sddp2gtopt -i ./ncp_pdd -o gtopt_ncp --import-limit 200   # multi-bus + water net
gtopt -s gtopt_ncp/gtopt_ncp.json --set output_directory=out   # monolithic, optimal

# multi-week horizon: daily stages → SDDP (and cascade)
sddp2gtopt -i ./ncp_month -o gtopt_ncp --import-limit 200 --blocks-per-stage 24
gtopt -s gtopt_ncp/gtopt_ncp.json --set output_directory=out --set method=cascade
```

---

## Multi-file PSR SDDP block cases (`deme*`/`dbf*` studies)

Classic PSR SDDP studies — monthly stages, load blocks and historical inflow
series, as published by the Peruvian COES and the Guatemalan AMM — have no
`psrclasses.json`.  When a case directory holds `sddp.dat` **and** a
`deme<nb><sfx>.dat` demand file, `sddp2gtopt` reads it with a separate
front-end (`sddp_dat_parsers.py` → `sddp_case.py` → `sddp_case_writer.py`).
The system suffix (`pe`, `gu`, …) comes from the `ID` column of
`sistem.dat`.  Block-tagged files are looked up by exact name, 3-digit then
2-digit block count (`dbf005pe`, `deme05pe`, `deme09gu`, `blrenw0090`).  No
wildcard is used, because cases often ship several block resolutions side
by side.

```bash
# 56 historical series, SDDP: one phase per monthly stage
sddp2gtopt -i coes_2026/ -o coes_mrfo_2026/
# first 8 series only, single LP
sddp2gtopt -i coes_2026/ -o coes_small/ --num-scenarios 8 --method monolithic
```

### Files read and mapping

| PSR file | gtopt element / field |
|----------|-----------------------|
| `sddp.dat` | stage type/start/count, blocks, number of series, hydro start year, network and losses flags, discount rate (`simulation.annual_discount_rate`), deficit cost (`demand_fail_cost`), spill penalty (only with `--spill-cost psr`) |
| `duvame<nb>.dat` / `durfix<nb>.dat` | block durations per (year, month) / fixed % split |
| `deme<nb><sfx>.dat` + `dbf<nb><sfx>.dat` | `Demand` per bus, MW: class energy (GWh) per block × normalised bus weights (latest `dbf` date ≤ stage) |
| `dbus.dat` (fixed or CSV) + `busconnection.dat` + `volt.dat` | `Bus` (kV); generator → bus via `tg`/`Plnt` or `PlantType`/`PlantCode` |
| `dcirc.dat` / `mcirc.dat` (v2 fixed, legacy, or CSV) | `Line`: R/X % on the 100 MVA base → per-unit (`x_pu = X/100`, no kV involved); rating → `tmax`; dated changes and entry → `active` |
| `ctermi<sfx>.dat` / `mtermi<sfx>.dat` | thermal `Generator`: `pmax` = GerMax × derating (below); `gcost` = CEsp1 × fuel + CVaria; `pmin` = GerMin only when MR = 1; multi-fuel siblings (`NAdF` + codes, User Manual §7.1.3) take the principal's GerMin, ICP/IH, MR and maintenance, and share its units through one `user_constraint` `fuel_<principal>_<stage>` per run of stages: Σ_k (P / pmax_k) g_k ≤ P (P = largest pmax of the stage) |
| `ccombu<sfx>.dat`, `combme<sfx>.dat` | fuel cost; the monthly series overrides the constant |
| `pmtrme`/`pmhime<sfx>.dat` + `USA CRON. MANTENIMIENTO` | derating (User Manual §5.1.3 k–l, §5.3, §7.1.1 d–e): in a period the maintenance schedule covers (flag 1) `pmax` = capacity × schedule availability × (1 − ICP) (thermal ICP = Teif); any other period (blank: operators export a rolling 12-month / 52-week window), or flag 0, capacity × (1 − IH). ICP and IH are never applied together; a year without schedule data never borrows another year's. File- or table-level units/info flags (reduction or absolute, units/%/MW) |
| `rrme<nb><sfx>.dat` | reserve derating of `pmax` (%) |
| `gmme`/`rgme<nb><sfx>.dat` | `<` caps `pmax`; `>`/`=` become a soft `pmin` (`pmin_fcost` = deficit cost) |
| `chidro<sfx>.dat` / `mhidro<sfx>.dat` | hydro `Generator` (`gcost` = variable O&M `Cos.O&M`, $/MWh, per stage with the mods) + `Turbine` (FPMed, QMax), `Reservoir` when VMax > VMin (state variable, `eini` from `VInic`: p.u., or elevation via the Cota/Vol table when `tini` = 1), downstream turbined (`TAA`) and spilled (`VAA`) `Waterway`s; filtration (`Filt1..5` × `Vol1..5`, to the `.faa` plant): `filt_<plant>` `Waterway` + `ReservoirSeepage` (constant curve: slope 0; else one segment per pair of points) |
| `vminme`/`vmxome<sfx>.dat` | soft `Reservoir` minimum (`soft_emin` + penalty; `Penal: -1` = PSR automatic penalty) / `emax` |
| `vespme<sfx>.dat` (weekly `vespse<sfx>.dat`) | flood-control ceiling (volumen de espera): hard `emax = min(VMax, vmxo, vesp)` per stage where `vesp > VMin`; `Penal` ignored (see [Reservoir curves](#reservoir-curves-vesp-vale-car)) |
| `valeme<sfx>.dat` (weekly `valese<sfx>.dat`, any case) | alert volume: second soft floor on the end-of-stage volume (stage-scope `user_constraint` `vale_<plant>_<stage>`); dropped where not above the operating minimum |
| `carime<sfx>.dat` (weekly `carise<sfx>.dat`) + `AVRS` of `sddp.dat` | risk-aversion curve (CAR): one soft stage-scope `user_constraint` `car_<system>_<stage>` on the stored energy |
| `mntome`, `riegme<sfx>.dat` | soft minimum outflow / irrigation withdrawal `Waterway`s (`fmin_fcost`; `mntome` `Penal: -1` = PSR automatic penalty) |
| `chidro<sfx>.dat` `QMin` | minimum turbined flow: `qmin_<plant>` `Waterway` feeding the turbine's own junction, soft by default (`fmin_fcost`), see [Minimum turbined flow](#minimum-turbined-flow---qmin) |
| `mxtome<sfx>.dat` | soft maximum total outflow (turbined + spilled): outlet `Waterway` `out_<plant>` with `fmax` = cap plus a parallel `xs_<plant>` priced at `fcost` = `Penal` |
| `chidro<sfx>.dat` (reservoirs, `VMax − VMin` ≥ `--spill-pond-below`) | spill to the sink: PSR `VAA` dropped; spillway `Waterway` `vt_<plant>` from the reservoir junction with no `junction_b`, `fmax` = spillway capacity (`--spillway-capacity`); free (`--spill-cost psr`: `fcost` = `sddp.dat` spill penalty); `--spill-destination downstream` keeps the `VAA`; so does a diversion reservoir whose `VAA` plant is not reachable through its turbined water (PSR `JORDAO` → `Jordao Fic01`).  Ponds and run-of-river plants keep the river spill `s_<plant>` to `VAA` |
| `mxtbme<sfx>.dat` | turbine flow cap |
| `hinflw.dat` | `Flow` inflows: scenario *s* = historical year `ANO COND. INIC. HIDRO` + *s* − 1, same calendar month, advancing with the study year (buffer years included); a year past the record is an error.  Station = plant `PV`.  Stations of plants that never operate in the horizon flow to the next in-service plant downstream |
| `cgnd<sfx>.dat`, `gndsite<sfx>.dat`, `mgnd<sfx>.dat` | renewable `Generator` (PotIns × FatOpe) |
| `blrenw<nb><sfx>.dat`, `blrenw<nb>[<sfx>]0.dat` (CSV or binary), `gndme<nb><sfx>.dat` | `GeneratorProfile` (scenario × stage × block) |
| `cbattery`/`mbattery<sfx>.dat` | `Battery` |

Each phase carries an explicit `apertures` list.  The scenarios are
ranked by their total inflow in that stage and visited in bit-reversed
rank order, so `--set sddp_options.num_apertures=N` keeps N hydrologies
spread across the dry-to-wet range.  Without this list `num_apertures`
has no effect, and every series becomes an aperture.  gtopt 1.5.0 does
not trust the written order by default: under `sddp_options.aperture_order
= "auto"` (the default for every case) it ranks each list by inflow
energy into its own index; set `aperture_order = "given"` by hand to keep
the converter's order (e.g. the `stratified` prefix).  The converter does
not write the option, so its output still loads in gtopt 1.4.0.

Existence flags (`Tipo`/`Type`/`Existing` = 1) mark *future* elements.  A
future element enters service at the date of its first modification record.
A future element with no modification record never operates.

### Minimum turbined flow (`--qmin`)

`QMin` of `chidro` is a floor on the TURBINED flow (the total outflow
minimum is `mntome`).  PSR SDDP relaxes it with a slack priced "high"
(SDDP Manual de Metodologia sec. 3.3.3), so the default `--qmin soft`
writes it as a priced floor: the `.dat` penalty when given, else the
priority-irrigation default 1.1 × deficit cost × the production factors of
the plant and of the plants downstream of it.  This is independent of
`--irrigation-mode`: under the default `--irrigation-mode hard` only the
irrigation and minimum outflow enter the hard rows and their
deliverability screen; a soft `QMin` counts as 0 there.

`--qmin hard` imposes the floor as a binding rule after the deliverability
screen (cascade-aware: upstream plants first; the closure water is netted
of the upstream irrigation and of the screened floors of upstream plants
whose turbined water leaves towards another river, while a floor turbined
on down the river reaches the plant and only makes the shared storage be
drawn earlier), with
every cut listed in the conversion notes.  `--qmin off` drops it.  The
`.dat` dispatch front-end follows the same modes (soft: priced
`fmin_fcost`, no screen; hard: screened floor).

### Automatic penalties (`Penal: -1`)

In the PSR monthly constraint files a penalty of `-1` (or no `Penal:`
value) means *automatic*, not "no constraint": PSR echoes it as
`Automatico` in `sddp.out`.  The SDDP Methodology Manual (section
"Volúmenes mínimos operativos" and the constraint table "Clasificación de
las restricciones") prices a violated minimum operative storage at

    1.1 × deficit cost [$/MWh] × Σ production coefficients [MWh/hm³]

of the plant and of every plant downstream, so the floor gives way only
when it is physically impossible to meet.  (Source: PSR, *SDDP Manual de
Metodología*, sections 4.3 and 11, as reproduced in ASEP Panamá, Plan
Indicativo de Generación 2019-2033, Tomo II, [Anexo 9][asep-sddp].)

[asep-sddp]: https://asep.gob.pa/wp-content/uploads/electricidad/consultas_publicas/2019/cp_012-2019/tomoII-plan_indicativo_generacion_2019-2033/tomoII-anexo_9-metodologia_modelos_Optgen_SDDP.pdf  sddp2gtopt applies that
formula to automatic rows of `vminme` (`soft_emin_cost`, $/hm³),
`mntome` (`fmin_fcost`) and `mxtome` (`xs_` `fcost`, both $/(m³/s·h) =
`1.1 × deficit × Σ FPMed`).  The deficit cost is the first segment of
`Costo Deficit` (the case's `demand_fail_cost`); Σ FPMed follows the
turbined path (`TAA`), skipping plants out of service in the horizon.  A
plant with no generation downstream takes the largest Σ of the system.
Each automatic row is logged:

```text
INFO hydro Eulalia14 Em: vmin penalty automatic (PSR -1) = 1.1 x 6000 $/MWh x 26.14 MW/(m3/s) = 172518 $/(m3/s.h)
```

`--legacy-auto-penalty` restores the old conversion: automatic `vminme`
rows were dropped and automatic `mntome` rows became hard floors.
Explicit penalties are unchanged in both modes.  `riegme` keeps its own
fallback (deficit cost × 0.0036 when the penalty is 0 or negative).

### Reservoir curves (`vesp`, `vale`, CAR)

Sources: PSR, *SDDP Manual de Usuario* §5.6, §5.7, §11.7, §16.9; *SDDP
Manual de Metodología* §4.11 (ASEP Panamá, [Anexo 9][asep-sddp]).

- **Volumen de espera** (`vesp`): the maximum storage of each stage,
  set to avoid floods downstream.  PSR uses the minimum of `VMax` and
  the table, "equivalent to a physically smaller reservoir": the ceiling
  is hard (`Reservoir.emax`, per stage) and its `Penal` is ignored.  A
  soft minimum above the ceiling is capped at it.
- **Volumen de alerta** (`vale`): a soft floor above the minimum
  operative volume (`vminme`, the reservoir's `soft_emin`).  Automatic
  penalty (`Penal: -1`): 1.1 × the most expensive thermal [USD/MWh] ×
  Σ FPMed of the plant and the plants downstream / 0.0036 [MWh/hm³], in
  USD/hm³, so the alert gives way only to avoid rationing; an explicit
  penalty is k$/hm³.  Reservoirs keep one `soft_emin`, so the alert is a
  stage-scope `user_constraint` `reservoir('r_X').efin >= v` with that
  `penalty`.  Stages where the alert is not above `max(VMin, vminme)`
  get no row; a plant redundant in every stage is logged (INFO) and
  skipped.
- **Curva de aversión al riesgo** (CAR, `cari`, used when `AVRS` ≠ 0):
  per stage, the minimum stored energy in % of the system's maximum
  storable energy (eq. 4.18), on the end-of-stage volumes:

  ```text
  Σ_j ρ_j·efin_j + δ ≥ Σ_j ρ_j·VMin_j + car_t · Σ_j ρ_j·(emax_jt − VMin_j)   [MWh]
  ```

  `ρ_j` = Σ FPMed of reservoir *j* and the plants downstream / 0.0036
  [MWh/hm³]; `emax_jt` the stage ceiling.  `δ` costs 1.1 × the most
  expensive thermal [USD/MWh] (`Penal: -1`, PSR reference penalty) or
  the explicit `Penal` [USD/MWh].  One stage-scope `user_constraint` per
  stage with `car_t > 0`; buffer years repeat the last study year.

### Maximum total outflow (`mxtome`)

`mxtome` limits the total outflow of a plant, turbined plus spilled (PSR
"defluencia total máxima"), softly at its `Penal` [k$/hm³].  The plant
gets an outlet junction `jo_<plant>`: every release (turbine and spill)
leaves the plant junction through it.  The outlet `Waterway`
`out_<plant>` carries the cap as `fmax` (and the `mntome` floor, if
any), and a parallel `xs_<plant>` with `fcost` = `Penal` × 1000 ×
0.0036 $/(m³/s·h) takes the flow above the cap.  Irrigation withdrawals
(`riegme`) are not outflow and stay on the plant junction.  Months
without a cap are left open (99999 m³/s).  A `Penal` of 0 leaves the
row out (logged as `simplified:`), `-1` is automatic (above).
`--no-max-outflow` skips the file, as before.

### Spillways (`--spillway`)

PSR bounds the total outflow `u + s` (turbined + spilled) with the
`mntome` / `mxtome` limits (SDDP Methodology Manual, sec. 4.5, eq. 4.5:
`Δmin ≤ u + s + δ1 − δ2 ≤ Δmax`, both violations priced; reproduced in
ASEP Panama, *Plan Indicativo de Generación 2019-2033*, Tomo II,
Anexo 9).  PSR has no separate spillway: every drop that leaves a plant
counts towards its cap, so a soft cap whose wet-season inflow is several
times the cap is "violated" in every operation (only the penalty level
makes that cheap or dear).

By default reservoir spill never enters the basin.  A *reservoir* is a
plant with usable storage `VMax − VMin` ≥ `--spill-pond-below` (default
5 hm³); smaller storages are run-of-river intake ponds, whose spill is the river
bypassing the intake and keeps PSR's routing (`s_<plant>` to the `VAA`
plant: river continuity for downstream intakes and minimum flows).

- destination `sink` (default): the reservoir's PSR spill target is
  dropped.  Its spill leaves through a spillway `vt_<plant>` from the
  reservoir junction `j_<plant>` with no `junction_b` (the sink); with
  an outlet (`mntome` / `mxtome`) the spillway sits *before* the outlet
  `j → jo`, so the total-outflow caps bind only the controlled release,
  never the overflow (the gated spill behind the outlet drains at `jo`).
  Spilled water can never be turbined, withdrawn or counted towards a
  minimum flow downstream, so the optimiser has no incentive to route a
  release around a cap through the spill.  Downstream minimum flows and
  irrigation must be met by the turbined release;
- destination `downstream`: PSR routing (`s_<plant>` to the `VAA`
  plant), plus with an outlet a `vt_<plant>` to the `VAA` plant (the
  sink when `VAA` is blank), for comparison;
- spillway capacity (`fmax` of `vt_`, `--spillway-capacity`): PSR has
  no spillway-capacity field, so `source` (default) takes the published
  capacity of the dam from `scripts/sddp2gtopt/data/*_spillway_capacity.csv`
  (one row per PSR plant, with the source URL; Peru: Poechos 5500 m³/s
  gated spillway split 40/60 between Poechos1/Poechos2 by volume,
  Gallito Ciego 1630 m³/s) and otherwise `--spillway-default-capacity`
  (6000 m³/s, Chile's legal reference: no Peruvian equivalent found;
  every defaulted reservoir is listed in a warning).  `default` caps
  every spillway at the default, `none` leaves it uncapped.  A reservoir
  without an outlet whose own monthly inflow exceeds turbine plus
  spillway capacity is reported per hydrology with its worst month
  (flood infeasible when full).  The river spill `s_` of ponds and
  run-of-river plants stays uncapped;
- spill paths are free:
  spilled water is never priced by default (`--spill-cost none`, also
  for the river spill `s_<plant>` of ponds and the junction drains);
  `--spill-cost psr` prices every spill path at the `sddp.dat` spill
  penalty, for comparison.  What keeps spill from being a voluntary
  outlet is structural (the sink), not a price.

The LP may use the spillway at any storage level (PSR's
non-controllable-spill MIP, `VNC`, "spill only when full", is not
modelled); wasting water costs its water value, so it only spills when
the water is worth nothing or a cap would cost more.  An overflow-only
spillway (spill only above the crest) needs a reservoir-level spill
mode in gtopt.
`--no-spillway` restores the PSR network (every spill to the `VAA`
plant, inside the total outflow).

### Deficit cost curve (`--deficit-segments`)

`sddp.dat` lists the deficit cost as up to four `% / cost` pairs under
`Costo Deficit` (e.g. Guatemala: `2 314.95  98 1968.44`, i.e. the first
2 % of each demand at 314.95 $/MWh, the rest at 1968.44).  The curve is
study-wide (same for every bus and stage); segments with `% = 0` are
ignored.  gtopt has one `fcost` per demand, so:

- `--deficit-segments first` (default): one demand per bus, priced by
  `model_options.demand_fail_cost` = the cheapest segment cost (the
  VOLL; the first one in every PSR case seen so far).
- `--deficit-segments all`: one demand per bus (as `first`) plus the
  native stepwise curve `model_options.demand_fail_segments` =
  `[{"fraction": pct_1/100, "cost": c_1}, …, {"cost": c_K}]` (last
  segment open).  Every demand inherits it; gtopt adds one served-load
  column per segment (no extra rows) and reports `Demand/fail_sol`
  (total) plus `Demand/fail_seg<k>_sol` per segment.
- `--deficit-segments split`: each demand becomes one sibling per segment,
  `d_<bus>_deficit<k>`, with `lmax` = `pct_k / 100` × original and
  `fcost` = segment cost (none on the cheapest).  The last segment is
  open-ended: it takes whatever the others leave, so the siblings always
  add up to the full demand (a warning is logged when the `%` do not
  sum to 100).  Segment 1
  keeps the original uid; segment `k` gets `uid + (k-1)·10^d`, with
  `10^d` above every demand uid.  `demand_fail_cost` and the soft-`pmin`
  penalty stay at the cheapest segment cost, whose siblings carry no
  `fcost` of their own.  Curtailment per segment is the
  `Demand/fail_sol` of each sibling; served load at a bus is the sum over
  `_deficit<k>`.

With one segment, `all` / `split` change nothing.  The flag applies to block
studies only; the `psrclasses.json` and NCP `.dat` front-ends keep a
single `demand_fail_cost` (a warning is logged).  The split uses the
same helpers as `plp2gtopt --falla-segments`
(`scripts/gtopt_shared/demand_tiers.py`).

```text
$ sddp2gtopt -i gu_case/ -o gu_tiers/ --deficit-segments all
INFO deficit-segments: 2%@314.95, 98%@1968.44
"model_options": {"demand_fail_cost": 314.95,
  "demand_fail_segments": [{"fraction": 0.02, "cost": 314.95}, {"cost": 1968.44}], ...}

$ sddp2gtopt -i gu_case/ -o gu_tiers/ --deficit-segments split
"demand_array": [
  {"uid": 1,  "name": "d_CENTRO220_deficit1", "bus": "CENTRO220", "lmax": "lmax", "fcost": 314.95},
  {"uid": 11, "name": "d_CENTRO220_deficit2", "bus": "CENTRO220", "lmax": "lmax", "fcost": 1968.44},
  ...
]
```

### Simplifications (logged as `simplified:` at conversion)

- Hourly chronology (`hrload`, `hrrenw`, `hrbmap`): not modelled; the
  block representation is used.
- Unit commitment, ramps, min up/down (`opectr`), start-up costs: not
  modelled.
- Hydro production-factor × volume curves, evaporation and
  non-controllable spill: not modelled; FPMed is used.
- Joint reserves (`rsme`/`resger`), gas
  network, sum-of-circuit limits
  (`csumcirc`), emission costs: not modelled.
- Random generator/circuit outages: not modelled; only the deterministic
  maintenance × (1 − ICP) / (1 − IH) derating is applied.
- Multi-segment deficit cost curves: the first segment's cost is used,
  unless `--deficit-segments all|split` (below).
- `volini.dat` (binary, often stale) is ignored; `VInic` is used instead.

## Roadmap and deferred mappings

The following PSR features are **not yet** mapped.  See
[`scripts/sddp2gtopt/DESIGN.md`](../../scripts/sddp2gtopt/DESIGN.md) for the
full phased plan.

| Phase | Deliverable                                                                       |
|------:|-----------------------------------------------------------------------------------|
| ~~v1~~ ✅ | `.dat` fallback for cases without `psrclasses.json` (done)                    |
| ~~v2~~ ✅ | Hydro reservoir + turbine + junction cascade from `chidroGU.dat` (`TAA` / `VAA`) + per-reservoir water-value boundary cut (done) |
| ~~v2~~ ✅ | Inflow from `inflow.csv` injected as `Flow` per plant (done)                  |
| v2    | Multi-segment thermal bid curves (already collected, only the writer changes)    |
| v2    | Per-block demand shape from `Duracao(i)` weights                                 |
| ~~v3~~ ✅ | Multi-bus DC OPF from `dbus.dat` + `dcirc.dat` + `Volt.dat` + `cpdexbus.dat` (done) |
| v3    | Transmission lines from `PSRCircuito` / `PSRTransformador`                       |
| v4    | Multi-system cases with `PSRInterconnection*`                                    |
| v4    | Multi-scenario stochasticity (forward/backward AR-P samples)                     |
| v5    | Round-trip parity vs `index.dat`'s 325-variable output catalog                   |

---

## Cross-references

- [DESIGN.md](../../scripts/sddp2gtopt/DESIGN.md) — phased roadmap.
- [plp2gtopt.md](plp2gtopt.md) — sister tool for the PLP dialect.
- [PSRClassesInterface.jl](https://github.com/psrenergy/PSRClassesInterface.jl)
  — upstream Julia library that sources `case0`.
- [PSR SDDP user manual (v17.2 PDF)](https://www.psr-inc.com/wp-content/uploads/softwares/SddpUsrEng.pdf)
  — authoritative format reference.

# plexos2gtopt — PLEXOS to GTOpt Converter

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Converts a **CEN PCP daily PLEXOS bundle**
(`PLEXOS{YYYYMMDD}.zip` / `DATOS{YYYYMMDD}.zip[.xz]`) into a GTOpt
planning JSON + Parquet schedule tree, so a PLEXOS-modelled power
system can be solved with the GTOpt LP/MIP backend (CPLEX, HiGHS,
CBC, CLP) and compared end-to-end against the PLEXOS reference
solution.

It is the PLEXOS sibling of [`plp2gtopt`](plp2gtopt.md) (PLP Fortran
dialect) and [`sddp2gtopt`](sddp2gtopt.md) (PSR-SDDP dialect), and
reuses GTOpt's native LP element catalogue + AMPL-style
`UserConstraint` framework rather than emitting a parallel modelling
surface.

> **Audience.** This document is the critical-review reference for
> `plexos2gtopt`: it specifies how it works, what files it depends
> on, every GTOpt element it emits, every constraint family, the
> validation passes that confirm the conversion, and how to run the
> converted case (both MIP and LP-relax). See `scripts/plexos2gtopt/DESIGN.md`
> for the original v0 design proposal (most of which is implemented).

---

## 1. What it does, in one paragraph

PLEXOS keeps the model schema in a single MasterDataSet XML
(`DBSEN_PRGDIARIO.xml`, ~36 MB) and ships time-series data in
~50 sibling CSVs (one per object class). `plexos2gtopt` opens the
bundle (zip / zip.xz / extracted directory), walks the XML object
graph (objects, classes, memberships, properties), reads every
per-class CSV at the chosen horizon, builds an in-memory
`PlexosCase` of frozen typed dataclasses (one per converted entity
class), then runs the GTOpt writer which emits:

* a self-contained planning JSON (`<bundle>.json`),
* a per-class Parquet schedule tree (`Generator/pmax.parquet`,
  `Reservoir/inflow.parquet`, …, one column per object),
* per-family modular AMPL files (`uc_<family>.pampl`) for the
  PLEXOS-translated `UserConstraint` rows,
* a `boundary_cuts.csv` carrying the PLEXOS Future-Cost-Function
  hyperplane (FCF terminal value, when present),
* a curated `solvers/cplex.prm` (`MIP Gomory = 2`,
  `MIPGap = 0.01`),
* a sidecar `<bundle>.provenance.json` documenting per-element
  PLEXOS source / units / transforms.

A post-conversion validation pass (`run_post_check`) immediately
diffs the converted JSON against the PLEXOS bundle to confirm every
class, constraint family and global indicator landed where expected
— this is the converter's primary correctness gate.

---

## 2. Quick start

### Install / locate

The script lives at `scripts/plexos2gtopt/`. It is registered as an
entry point in `scripts/pyproject.toml`, so a `pip install -e .` (or
the in-tree alias) exposes `plexos2gtopt` on `PATH`. The same module
can always be run as `python -m plexos2gtopt`.

The converter needs its bundled data files — notably the PLEXOS-HARD
user-constraint list `plexos2gtopt/data/cen_pcp_hard_ucs.txt` and the
`solvers/*.prm` files.  A missing file is a hard error
(`MissingDataFileError`).  Installs made before 2026-11 with a regular
(non-editable) `pip install ./scripts` lacked them and silently turned
~100 CEN user constraints soft; reinstall with
`pip install --force-reinstall --no-deps ./scripts` and reconvert.  The
log line `PLEXOS-HARD UC list: N names loaded from …` confirms the list
was applied.  See [Bundled data files](../scripts-guide.md#bundled-data-files).

### Minimum run

```bash
# Sanity check + summary (no conversion):
plexos2gtopt --info $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/PLEXOS20260422.zip

# Schema-light validation (no conversion):
plexos2gtopt --validate $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/

# Default conversion (writes to gtopt_PLEXOS20260422/ next to the input).
# Auto-discovers RES<DATE>.zip[.xz] sibling for the PLEXOS block layout.
plexos2gtopt $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/PLEXOS20260422.zip \
  -o gtopt_PLEXOS20260422

# Standalone re-comparison: parse the bundle vs an existing JSON.
plexos2gtopt --compare gtopt_PLEXOS20260422/PLEXOS20260422.json \
  $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/PLEXOS20260422.zip

# Solve the resulting case (MIP by default; --solver picks the backend):
gtopt gtopt_PLEXOS20260422/PLEXOS20260422.json --solver cplex
```

### Accepted input shapes

`plexos_loader.locate_bundle` accepts any of:

* A directory already containing `DBSEN_PRGDIARIO.xml` + the per-class
  CSVs (extracted by hand).
* A `DATOS{YYYYMMDD}.zip` archive (the input dataset).
* A `DATOS{YYYYMMDD}.zip.xz` (the on-disk form vendored under
  `$GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/`).
* A `PLEXOS{YYYYMMDD}.zip` outer wrapper (auto-unwrapped to its
  DATOS inner zip).
* A directory containing a single `DATOS*.zip[.xz]` inside (auto-
  located).

The optional `RES{YYYYMMDD}.zip[.xz]` solution archive is **not
required** for the conversion, but `plexos2gtopt` will auto-discover
it next to the input when present and pull two things from it:

1. the exact `t_phase_3` block layout PLEXOS solved over
   (111 variable-duration blocks per CEN PCP week — under
   `--horizon-mode plexos`, the default);
2. a cached zstd CSV mirror of every solution table
   (`<output_dir>/plexos_cache/*.csv.zst`) for downstream
   `compare_with_plexos` (Step-3 cost / energy / SRMC / LMP diffs).

The solution `.accdb` / `.mdb` is extracted once per bundle into a
deterministic cache: `<output_dir>/plexos_cache/res_accdb/<key>/` when
`--output-dir` is given, else `~/tmp/gtopt/plexos_layout/<key>/`
(`<key>` = hash of the bundle's resolved path, size and mtime).  Re-runs
on the same bundle reuse the entry; a changed bundle gets a new one.
The extraction runs in a `.staging-*` dir inside the cache and is
renamed into place only when complete, and every failure removes it.
The `.xz` layer is decompressed there too and dropped once the db is
out.  Nothing is written to `/tmp`: on a tmpfs `/tmp` the old
per-run temp dirs (~270 MB each) filled the user's memory cgroup
. All other scratch dirs of the converter and of
`compare_with_plexos` live under `~/tmp/gtopt/plexos2gtopt/` (mode
0o700) and are removed when the process exits; `GTOPT_KEEP_SCRATCH=1`
keeps them for debugging.
The cache is never pruned automatically: `rm -rf
~/tmp/gtopt/plexos_layout` reclaims it.

### Input reading: encodings, XML hardening, archive bounds

Files from a PLEXOS bundle come from outside the repository, so every
read is explicit about its encoding and bounded:

* **Model XML** (`DBSEN_PRGDIARIO.xml`, …) parses through
  `gtopt_shared.safe_xml`: a prolog holding a `<!DOCTYPE>` is refused
  (`UnsafeXMLError` — no entity expansion, no external entities) and
  expat >= 2.4.1 (whose amplification limits are the second line of
  defence) is required.  A PLEXOS export has no document type
  declaration; a file that does is not a PLEXOS model file.
* **CSV time-series** read as text with an explicit encoding:
  `--csv-encoding CODEC` (default `utf-8`; a UTF-8 BOM is always
  stripped, CRLF / lone-CR line ends accepted) or
  `$GTOPT_CSV_ENCODING`; e.g. `cp1252` or `latin-1` for Excel exports.
  Bytes that are not valid in the encoding fail with an error naming
  the file and the offset, suggesting `iconv -f cp1252 -t utf-8` or
  `--csv-encoding cp1252` — never a silently shifted column.
  (`--csv-delimiter` / `--csv-decimal` / `$GTOPT_CSV_DELIMITER` /
  `$GTOPT_CSV_DECIMAL` pick the `,` / `;` dialect, see
  `gtopt_shared.csv_dialect`.)
* **Archives** (`.zip`, `.zip.xz`, tar) extract through
  `gtopt_shared.safe_archive`: the member count and the total
  uncompressed size are checked before extraction (raise with
  `$GTOPT_MAX_ARCHIVE_MEMBERS`, default 200000, and
  `$GTOPT_MAX_EXTRACT_BYTES`, default 256 GiB), `zipfile` strips
  absolute paths and `..` components, and tar extraction uses the
  `data` filter — a member cannot land outside the destination
  directory.
* **Logs** of `compare_with_plexos` are read as UTF-8 with
  `errors="replace"`: a PLEXOS log in another encoding yields U+FFFD
  characters in the diagnostic text, never a crash.

### Importing PLEXOS results (`--results`)

```bash
plexos2gtopt -i DATOS20260422.zip.xz --results           # RES bundle next to the input
plexos2gtopt -i bundle -o gtopt_case --results Solution.accdb
plexos2gtopt -i plexos_ds -o gtopt_case --results plexos_ds/plexos_solution --results-only
```

| Flag | Default | Description |
|------|---------|-------------|
| `--results [PATH]` | off | Import the PLEXOS results in PATH as a gtopt output directory; without PATH: `--plexos-solution-accdb`, the `RES*.zip[.xz]` next to the input, or `<input>/plexos_solution` |
| `--results-only` | off | With `--results`: skip the conversion and import against the planning JSON already in the output directory |
| `--results-output DIR` | `<output dir>/results_plexos` | Where the imported results go (kept apart from `<out>/results`, where a gtopt run of the case writes) |
| `--compress-csv {auto,never,always}` | `auto` | CSV input tables >= 4 KiB as `<name>.csv.zst`; the boundary-cut CSV keeps its name ([Compressed CSV files](../input-data.md#compressed-csv-files)) |

PATH is a solution `.accdb` (read with `mdb-export`), a `RES*.zip[.xz]`
bundle or a directory of `t_*.csv` solution tables (what
`gtopt2plexos --results` writes).

| PLEXOS property | gtopt stream |
|-----------------|--------------|
| `Generator.Generation` | `Generator/generation_sol` |
| `Node.Price` | `Bus/balance_dual` |
| `Node.Load` - `Node.Unserved Energy`; `Node.Unserved Energy` | `Demand/load_sol`; `Demand/fail_sol` |
| `Line.Flow`, `Line.Loss` | `Line/flow_sol`, `Line/loss_sol` |
| `Storage.End Volume` (`Initial Volume`) | `Reservoir/energy_sol`, `efin_sol`, `eini_sol` |
| `Storage.Shadow Price` | `Reservoir/water_value_dual` |
| `Battery.Energy`, `Generation`, `Load` | `Battery/energy_sol`, `fout_sol`, `finp_sol` |

plexos2gtopt keeps PLEXOS names and units (reservoir volumes stay in the
dataset's unit, e.g. CMD), so values are copied as they are.  PLEXOS period
`p` is the `p`-th block of the case (a different count warns).  A
multi-scenario case reads sample `s` for scenario `s`, else the sample-0
mean (with a warning).  No operating cost is read: `solution.csv` reports
generation x `gcost` + deficit x fail cost (a warning says so).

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
gtopt_compare_runs <out>/results_plexos <out>/results   # external vs gtopt
```

`solution.csv` reports, per (scene, phase), the probability-weighted cost of
the scene from the phase on (the convention of a phased gtopt run; the whole
horizon in a single-phase case).  Names that match no element of the case
are listed as warnings (console, `solver_status.json`, `README.md`).

---

## 3. Input file inventory and what they feed

### 3.1 Master schema (XML)

| File | Role |
|---|---|
| `DBSEN_PRGDIARIO.xml` | The PLEXOS MasterDataSet object graph: `t_class` (96 object classes), `t_object` (~4 500 instances), `t_attribute`, `t_property`, `t_collection`, `t_membership`, `t_data` (per-property numeric values), `t_band`, `t_text`, `t_memo_data`, `t_action`. XML namespace `http://tempuri.org/MasterDataSet.xsd`. |
| `PLEXOS_Param.xml` | Run-parameters wrapper (`Day Beginning`, `Step Count`, `Step Type`, `Horizon`). Used to infer the run horizon length (`*_7d` → 7 days) when no solution layout is available. |

### 3.2 Per-class CSV time-series

Every CSV is in one of two layouts:

* **Long** — `NAME, YEAR, MONTH, DAY, PERIOD, BAND, VALUE`. `PERIOD`
  is 1-based hour-of-day; `BAND` carries piecewise / multi-segment
  records. Read by `plexos_csv.read_long`.
* **Wide** — `YEAR, MONTH, DAY, PERIOD, <obj1>, <obj2>, …`. One
  column per object, one row per hour. Read by `plexos_csv.read_wide`.

Each file feeds at least one GTOpt field; the converter's input ledger
(displayed in the post-check report under "PLEXOS Input Files →
Indicators") makes this auditable in every run:

| CSV | Carries | Drives GTOpt field |
|---|---|---|
| `Gen_Rating.csv` | per-(unit, hour) pmax (MW) + DLR profile | `Generator.pmax` (scalar + per-block) |
| `Gen_UnitsOut.csv` | forced-outage schedule | `Generator.pmax_factor` (derate by units-out) |
| `Gen_FixedLoad.csv` | per-unit must-run / forced output | `Generator.pmin`/`pmax` pinning + soft `pmin_fcost` |
| `Gen_MinStableLevel.csv` | per-unit / per-period Pmin (MW) | `Commitment.pmin` / `Commitment.pmin_profile` (days dropped to zero: `--min-stable-level`) |
| `Gen_HeatRate.csv` | heat rate (multi-band optional) | `Generator.heat_rate` + `heat_rate_segments` |
| `Gen_VOMCharge.csv` | VOM ($/MWh) | folded into `Generator.gcost` |
| `Gen_AuxUse.csv` | station service [MW] per generator; on the CEN PCP no PLEXOS property references it | informational (INFO line); applied only with `--generation-aux-use-file` (see Generator auxiliary use) |
| `Gen_FuelTransportCharge.csv` | fuel transport adder in $/fuel-unit (PLEXOS prices fuel at `price + transport`) | folded into `Generator.gcost` as `transport × heat_rate` |
| `Gen_IniGeneration.csv` | dispatch at `t=0` | `Commitment.initial_power` (trimmed) and `Generator.initial_generation` (raw) |
| `Gen_IniUnits.csv` | units initially online | `Commitment.initial_status` |
| `Gen_IniHoursUp.csv` / `Gen_IniHoursDown.csv` | hours up/down at `t=0` | `Commitment.initial_hours` |
| `Gen_Commit.csv` | commit override (`-1` free / `0` off / `+1` on) | `Commitment.must_run` / `fixed_status` per block |
| `Gen_StartCost.csv` | startup cost ($) | `Commitment.startup_cost` |
| `Gen_ShutDownCost.csv` | shutdown cost ($) | `Commitment.shutdown_cost` |
| `CFdata/CPF/*.csv` (`<gen>_MRU/MRD`) | per-unit ramp curves | `Commitment.ramp_up`/`ramp_down` (+ profile) |
| `Lin_MaxRating.csv` | line forward rating (steady-state) | `Line.tmax_normal_ab` + per-block DLR |
| `Lin_MinRating.csv` | line reverse rating | `Line.tmin_ab` |
| `Lin_Units.csv` | parallel circuits + in-service schedule | `Line.capacity` + `Line.in_service` profile |
| `Nod_Load.csv` | per-bus per-hour load | `Demand.lmax` |
| `BESS_IniValue.csv` | battery initial SOC | `Battery.eini` |
| `Hydro_MaxVolume.csv` | reservoir max volume (hm³) | `Reservoir.emax` (+ optional per-block) |
| `Hydro_MinVolume.csv` | reservoir min volume (hm³) | `Reservoir.emin` (+ optional per-block) |
| `Hydro_InitialVolume.csv` | reservoir initial volume | `Reservoir.eini` / `efin` |
| `Hydro_WaterFlows.csv` | natural inflow + forced flow profile | `Flow.discharge` + `Waterway.forced_flow_profile` |
| `Hydro_EfficiencyIncr.csv` | turbine productibility | `Turbine.production_factor` (`fp_med`) |
| `Hydro_StoWaterValues.csv` | water values + FCF intercept | `BoundaryCutSpec` → `boundary_cuts.csv` |
| `Hydro_AntucoBounds.csv` | hourly RHS of `ANTUCOmin` / `ANTUCOmax` / `ELTOROmax` (MW) | per-block RHS of those UCs (rows aligned by date to the horizon start; `PERIOD` rows step within the day) |
| `Hydro_MaxRampDay.csv` | hydro daily budgets | per-day RHS overlay on `*ramp*` UCs (aligned by date to the horizon start).  Despite the name these rows are daily ENERGY budgets, not flow ramps: `RALCOramp_max_e1/e2` = `Σ_day (gen RALCO_U1 + gen RALCO_U2) [+ reserve terms in e2] ≤ RHS Day` [GWh]; they stay user constraints (`daily_sum`, `constraint_type = energy`).  The budget is the day's inflow plus an allowed net drawdown of the lake, times the efficiency: the same kind of limit as PLP's `plpralco.dat` (`ReservoirDischargeLimit`, `applies_to = net_drawdown`), evaluated beforehand from the expected volume and inflow.  A native hydro ramp is `--flow-ramp` |
| `Res_Requirement.csv` | reserve requirement (MW) | `ReserveZone.urreq` / `drreq` |
| `Res_Timeslice.csv` | reserve day-type / hour mapping | per-day day-type selector for `Res_Requirement` |
| `SSCC_Activation_BESS.csv` | BESS ancillary-services activation % | `ReserveProvision.ur_provision_factor` / `dr_provision_factor` |
| `Fuel_Price.csv` | monthly fuel prices ($/MMBtu) | `Fuel.price` |
| `Fuel_MaxOfftakeWeek.csv` | weekly fuel offtake limits | `Fuel.max_offtake` (soft) |

### 3.3 Solution database (optional — read only when needed)

| File | Used by |
|---|---|
| `<Model> Solution.accdb` (inside `RES<DATE>.zip`) | Block layout (`t_phase_3`, 111 blocks for CEN PCP weekly); plus the cached PLEXOS solution tables for `--use-plexos-commit` / `--use-plexos-gen-cap` / `--use-plexos-efin` curve-fit modes and for the downstream `compare_with_plexos` Step-3 tables. |

The default conversion is strictly **inputs-only**: the solution is
consulted **only** for the block grouping. Setting any of the
`--use-plexos-*` curve-fit flags activates a heavier mdb-export + zstd
pass that mirrors the relevant `.accdb` tables to
`<output_dir>/plexos_cache/`.

---

## 4. Architecture and module map

```
scripts/plexos2gtopt/
├── __main__.py             # python -m plexos2gtopt
├── main.py                 # argparse / CLI dispatch (~900 lines)
├── DESIGN.md               # original v0 design (specification)
├── plexos2gtopt.py         # convert/validate/compare entry points (~550 lines)
├── plexos_loader.py        # bundle locator (zip / zip.xz / outer wrapper)
├── plexos_xml.py           # MasterDataSet XML reader (objects, properties, memberships)
├── plexos_csv.py           # long/wide CSV readers (multi-day, fill-forward)
├── plexos_block_layout.py  # .accdb t_phase_3 reader + cache_plexos_tables
├── entities.py             # 24 frozen dataclasses (one per emitted entity)
├── parsers.py              # ~30 extract_*(...) functions, ~9 300 lines
├── gtopt_writer.py         # build_planning + per-class build_*_array (~3 500 lines)
├── uc_families.py          # the 8-family UC taxonomy (single source of truth)
├── _comparison.py          # post-conversion PLEXOS↔gtopt comparison (~1 500 lines)
├── compare_with_plexos.py  # standalone Step-3 PLEXOS solution diff (cost / MWh / SRMC / LMP)
├── auto_lift_lines.py      # post-conversion radial-cap detection (pandapower / gtopt DC OPF)
├── info_display.py         # --info renderer
├── solvers/                # bundled cplex.prm shipped into every output dir
└── tests/                  # 25 unit/integration test files (≥83% coverage)
```

### High-level pipeline

```
                 ┌──────────────────────────────────────────────────┐
                 │           PLEXOS bundle on disk                  │
                 │  PLEXOS{date}.zip │ DATOS{date}.zip[.xz] │ dir   │
                 └──────────────────────────────────────────────────┘
                                       │
                                       ▼
                       plexos_loader.locate_bundle
                       (auto-unwrap outer / xz / zip;
                        return PlexosBundle root dir)
                                       │
            ┌──────────────────────────┼────────────────────────────┐
            ▼                          ▼                            ▼
  plexos_xml.load_xml         plexos_csv.read_long           plexos_block_layout
  (PlexosDb: t_class /        plexos_csv.read_wide           .load_block_layout_from_accdb
   t_object / t_data /        (per-class CSV → dict[name →   (RES*.zip → .accdb →
   t_membership / t_band)     list[float]])                   111-block t_phase_3 grid)
            │                          │                            │
            └──────────────────────────┴────────────────────────────┘
                                       │
                                       ▼
                          parsers.extract_case(bundle)
                          (~30 extract_*(...) per-class
                           extractors → typed entities
                           in entities.py)
                                       │
                                       ▼
                          gtopt_writer.build_planning(case)
                          (per-class build_*_array → planning dict)
                                       │
                  ┌────────────────────┴──────────────────┐
                  ▼                                       ▼
       write_planning(planning, *.json)       write_user_constraint_pampl
       + Parquet schedule tree                (per-family uc_<fam>.pampl)
       + boundary_cuts.csv                    + write_boundary_cut_csv
       + solvers/cplex.prm                    + write_provenance(*.provenance.json)
                                       │
                                       ▼
                     _comparison.run_post_check(planning, case)
                     (element counts / UC families / global indicators /
                      drop funnel + input-file ledger + JSON validation)
                                       │
                                       ▼
                                Exit code = #CRITICAL findings
```

### Why a multi-file layout (not a single `tools/plexos2gtopt.py`)

PLEXOS input is structurally identical to PSR-SDDP — XML object
database + per-class CSVs — so the `sddp2gtopt` hybrid layout
(entity dataclasses + per-class extractors + per-class writers)
maps naturally. The XML reader alone (objects + properties +
memberships + bands) is ~700 lines; the writer is ~3 500 lines;
the comparison is ~1 500. A single-file converter was rejected in
the design doc as unmaintainable.

The clean split also means PLEXOS schema upgrades (the 96 enabled
classes are a moving target, and `class_id` re-use across releases
is documented) only churn `plexos_xml.py` + the affected
`extract_*`.

---

## 5. Time model

CEN PCP runs in two horizon modes; both are emitted as a single
deterministic stage with a chronological block grid:

| Mode | Selector | Block grid | Used when |
|---|---|---|---|
| `plexos` (default) | `--horizon-mode plexos` | The exact `t_phase_3` variable-duration grouping PLEXOS solved over (111 blocks across 7 days for CEN PCP weekly, `[24, 20, 13, 14, 12, 15, 13]` per day) | A sibling `RES<DATE>.zip[.xz]` (or explicit `--plexos-solution-accdb`) provides the layout |
| `plexos` fallback / `hourly` | `--horizon-mode hourly`, or `plexos` with no solution available | Uniform 1-hour blocks (`24 × n_days`, e.g. 168 for a week) | No solution available — runs the same wall-clock horizon at finer block granularity. `--block-layout` can override either with an inline `{uid:dur,…}` / `d1,d2,…` spec or a CSV `duration` column. |

The simulation block emits one `scenario`, one `scene` (implicit),
one `phase` (implicit), one `stage` with `chronological: True`, and
N blocks of the chosen layout. `chronological: True` is **required**
— `commitment_lp.cpp` early-returns for non-chronological stages,
leaving `status`/`startup`/`shutdown` columns unbuilt and breaking
every UserConstraint that references them.

### Cutting the week short: `--horizon-days N`

`--horizon-mode hourly --horizon-days N` with N below the PLEXOS
horizon (7 for CEN PCP, read from the `Horizon` name) moves the end of
the horizon to the end of day N.  Every end-of-horizon quantity of the
weekly case is re-anchored there by one post-build pass
(`_horizon.py`), reported in the log and in the provenance sidecar
(`horizon`: per-element targets, per-family rules, warnings):

| Item | Default rule | Override |
|---|---|---|
| Reservoir / gas-storage `efin` | PLEXOS Storage `End Volume` at the end of day N (RES bundle); `eini` with a warning when there is no solution or no value | `--horizon-end-targets {plexos,eini,free}` |
| Battery `efin` | PLEXOS Battery `Energy` at the end of day N, soft (`efin_cost`), `daily_cycle: false`, `use_state_variable: true` | same |
| LNG tanks (`lng_terminal_array`, `*_GNL*`, storages feeding fuel-burning units) | left free: their end level is the take-or-pay decision | `--horizon-pin-lng-tanks` |
| FCF boundary cut | dropped with `plexos`/`eini` targets, kept with `free` (then the only terminal value) | `--horizon-boundary-cut {keep,drop}` |
| `fuel_max_offtake` (`Fuel_MaxOfftakeWeek`) | `prorate`: weekly cap × days in the horizon / 7 | `full` (whole weekly budget), `drop` |
| `fuel_min_offtake` (take-or-pay floor) | `prorate`: floor × horizon / window | `drop` |
| `period_rhs` (`RHS Week/Month/Year` stage rows) | `prorate`: RHS × horizon hours / period hours | `drop` (inactive) |
| `day_indexed` (`Gas_MaxOpDay` Day_X budgets) | `keep`: day d keeps its own Day_X cap | `drop` (inactive) |

Families are overridden with `--horizon-constraint-rules
fuel_max_offtake=full,period_rhs=drop`.  Targets are clamped into each
element's `[emin, emax]` at the last block.  Rescaling the FCF cut is
not offered: its slopes are marginal water values and its intercept a
constant, so only keeping or dropping it changes the solution.
Batteries get the soft cycle anchor in every horizon mode (an empty
hourly block layout used to leave them on gtopt's hard daily-cycle
close, infeasible for a battery that self-discharges and cannot
recharge — PCP 2024-12-15, BAT_ALFALFAL_VR2).

#### Battery self-discharge (`--battery-self-discharge`)

The PLEXOS `Self Discharge Rate` (% of the stored energy lost per hour)
maps to `annual_standing_loss = rate / 100 × 8760`, and a shipped rate,
an explicit 0 included, is always kept.  The CEN PCP ships none.  Then:

| Mode | Battery without a PLEXOS rate |
|------|-------------------------------|
| `lithium` (default) | field left unset: gtopt's 2 %/month applies (`model_options.battery_annual_standing_loss`, [references](../input-data.md#battery-self-discharge-default)) |
| `plexos` (`--legacy-profile cen`) | `annual_standing_loss: 0`, the PLEXOS default |

Pumped storage written as a Battery has 0 in both modes.

One exception in `lithium` mode: a battery that a **hard** row holds at a
state of charge the loss does not allow.  CEN's `BAT_ANDES_2A_FV_Export`
(PCP 2026-11-03 and 2026-11-09) asks SoC >= Capacity for hours in which
the battery cannot charge; any self-discharge makes it infeasible.  The
converter follows the highest SoC the battery can reach (full charge in
every block, bounded by `pmax_charge` and the `charge_source` plant) and
compares it with `emin`, a hard `efin` and the hard one-battery rows.  A
floor that fails only because of the loss sets `annual_standing_loss` to
0 in the stages that need it (the PCP week is one stage) and logs a
WARNING with the battery and the hours.  Rows with several terms or a
`for` clause are not read.  The provenance sidecar records every
battery's case under `battery_self_discharge`.

---

## 6. The GTOpt element catalogue: every class plexos2gtopt emits

`plexos2gtopt` does **not** introduce a parallel modelling surface —
every PLEXOS object lands on a gtopt-native LP class. The full set
(observed on the CEN PCP 2026-04-22 weekly bundle):

| GTOpt class | Count on PCP weekly | PLEXOS source | LP role |
|---|---|---|---|
| `Bus` | 247 | `t_class[Node]` (class_id 22) | Power-balance node |
| `Generator` | 1 732 | `t_class[Generator]` (class_id 2) | Thermal (with `fuel`), renewable (Gen_Rating-driven), and hydro turbine (with `Storage` membership) |
| `Fuel` | 221 | `t_class[Fuel]` (class_id 4) + virtual unit-price fuel | `Generator.fuel` reference, drives `cost = HR · (price + transport) + VOM` |
| `Emission` | (when present) | `Fuel.CO2 Production Rate` or `Emission→Fuel` Production Rate | Per-fuel CO₂ factor |
| `Battery` | 36 | `t_class[Battery]` (class_id 7) | Energy storage; GTOpt auto-instantiates `<bat>_gen` discharge + `<bat>_load` charge |
| `Line` | 317 | `t_class[Line]` + Node-from/to memberships | Transmission with PWL losses; soft/hard cap pair (`tmax_normal_ab` / `tmax_ab`) drives the overload band |
| `Demand` | 127 | synthesised one per non-zero column of `Nod_Load.csv` | Hourly load curtailable at `Region.VoLL` ($/MWh) |
| `Reservoir` | 12 | `t_class[Storage]` (class_id 8), after pondage demotion | Hydraulic storage state; carries `emin`/`emax`/`eini`/`efin`/`spillway_cost` |
| `Junction` | 32 | synthesised one per Storage / sink / `<src>_ocean` drain | Hydraulic balance node; carries `drain`/`drain_capacity`/`drain_cost` for terminal cascades |
| `Waterway` | 16 | `t_class[Waterway]` (class_id 9), minus turbine arcs (built into Turbine) and collapsed Vert arcs (onto Junction.drain) | Physical spillage / scheduled bypass / forced-flow arcs |
| `Turbine` | 35 | `Generator` ∩ `Storage` membership | Hydro generator with built-in waterway flow arc (`junction_a`/`junction_b`) + power conversion; tail storage → `junction_b` |
| `Flow` | 16 | natural-inflow rows in `Hydro_WaterFlows.csv` | Per-block discharge injected into a Junction |
| `ReserveZone` | 12 | `t_class[Reserve]` | Up/down reserve product (RS = raise, LW = lower), with `urreq`/`drreq` per block |
| `ReserveProvision` | 393 | Reserve → Generator/Battery memberships | Per-generator eligibility + per-block `ur`/`dn` provision column; SSCC BESS rows are emitted per (battery, `*_BESS` zone) |
| `InertiaZone` / `InertiaProvision` | 3 / 259 | `Inertia_Calculation_e1`, `InertiaNRMin_D` / `_N` (`--reserve-model native`) | `Inertia_SEN` zone (CPF plane inertia; not emitted with `--reserve-inertia-term exogenous`) and the northern inertia minima; one provision per committed unit (`pf = H·S / P_ref`) |
| `Commitment` | 1 578 | `Generator` thermal subset + auto-promoted hydro min/max UCs | Unit-commitment binaries (`status`/`startup`/`shutdown`) with `pmin`/`pmax`/`ramp`/`min_up_time`/`max_starts` |
| `DecisionVariable` | 44 | `t_class[Decision Variable]` (class_id 72) | Free continuous LP column with optional bounds + cost; referenced via `decision_variable("X").value` |
| `Plant` | (when present) | synthesised from multi-fuel-band generator families | Native plant-cap row `Σ generation ≤ pmax` per (stage, block) — replaces the legacy `PlantCap_*` UCs |
| `FlowRight` | (when present) | pinned forced-flow waterways | Soft irrigation / environmental flow envelope on a Junction |
| `UserConstraint` | 3 595 (across 8 families, see §7) | `t_class[Constraint]` + synthesised hydro / plant / FCF rows | Generic AMPL-style LP row binding any combination of LP variables |
| `BoundaryCut` | 1 | `Hydro_StoWaterValues.csv` | End-of-horizon FCF terminal-value cut on reservoir end volumes |

### Concepts that do not have a direct GTOpt match

* PLEXOS **`Region` / `Zone` / `Area`** — folded into informational
  `bus.area` tags; the per-region `Region.VoLL` is collapsed to
  `model_options.demand_fail_cost` when consistent across regions
  (CEN PCP ships 467.19 $/MWh).
* PLEXOS **`Horizon` / `Chronology`** — collapsed to the static block
  layout described in §5.
* PLEXOS **`Variable` / `Definition`** symbolic scenarios — replaced
  by GTOpt's explicit `scenario_array` (single scenario in CEN PCP).
* PLEXOS **wheeling / contract / charge / tariff** classes — skipped
  with a debug log (no current GTOpt equivalent).

### Which commitments keep an integer status (`--uc-relax`)

Every `Commitment` adds one binary status column `u` per block.  Most
PCP commitments carry no unit-commitment decision worth a binary, so
the converter emits them with `relax: true` (`u`, `v`, `w` continuous in
[0, 1]) when either rule holds
(`scripts/plexos2gtopt/_commitment_policy.py`):

1. **PLEXOS Linear Relaxation** — the run Model's effective
   `Generator.Unit Commitment Optimality` is `0`.  PLEXOS itself solves
   those units with a continuous `Units Generating`, so this follows the
   source model.  Rows are resolved like `Include in ST Schedule`: a row
   tagged with an active scenario beats the untagged default, rows tagged
   only with inactive scenarios are ignored (CEN's `SouthLinearUnits`,
   `LinearGTs`, … are not in `PRGdia_Full_Definitivo`).
2. **Cost-free** (`auto` only) — all of: zero energy cost
   (`VO&M + transport + max heat rate × max fuel price ≤ 1e-6` $/MWh), no
   start-up / shut-down / no-load cost or no-load fuel, no Min Up / Down
   Time, no start-count limit, no ramp limit.  This catches zero-cost
   renewables and run-of-river that PLEXOS marks Integer Optimal (`2`) or
   leaves unset, e.g. `ABANICO`, `TALINAY_*`, `VALDIVIA_BL1_EUCA`.  The
   only behaviour it changes is that such a unit may be curtailed into
   (0, Min Stable Level).  For a unit with no cost or dynamics that
   region has no economic consequence.

A `Min Stable Level` or a `Gen_Commit` pin does not block the
relaxation.  The commitment is still emitted, so forced blocks keep
`fixed_status` / `must_run` and every `commitment("uc_X").status`
reference in the PAMPL rows (inertia, reserves) stays valid.
Commitments synthesised from hydro `<plant>min` / `<plant>max`
Constraints are never relaxed.

| `--uc-relax` | Effect |
|---|---|
| `auto` (default) | rules 1 + 2 |
| `plexos` | rule 1 only (strictly PLEXOS's Unit Commitment Optimality) |
| `none` | every commitment integer (the behaviour before 2026-11) |

`--lp-relax` still relaxes every commitment.  The converter logs
`commitment policy (--uc-relax auto): N of M commitment(s) LP-relaxed —
X PLEXOS Linear Relaxation, Y cost-free`.  On the 14 published CEN PCP
weeks only the `relax` flags change; the JSON and PAMPL are otherwise
identical:

| Week | Integer units | Integer `u` columns | Free (unpinned) `u` cells |
|---|---|---|---|
| 2025-10-05 | 1009 → 228 | 169 512 → 38 304 | 47 516 → 35 679 |
| 2025-10-19 | 1001 → 217 | 107 107 → 23 219 | 29 600 → 21 571 |
| 2025-11-09 | 1005 → 216 | 118 590 → 25 488 | 32 707 → 24 050 |
| 2025-11-23 | 996 → 219 | 131 472 → 28 908 | 38 134 → 27 271 |
| 2025-12-07 | 1020 → 235 | 134 640 → 31 020 | 38 483 → 29 315 |
| 2025-12-21 | 1043 → 260 | 137 676 → 34 320 | 42 525 → 32 572 |
| 2026-01-04 | 1026 → 237 | 135 432 → 31 284 | 39 425 → 29 568 |
| 2026-01-18 | 1034 → 249 | 136 488 → 32 868 | 41 195 → 31 356 |
| 2026-02-15 | 1008 → 229 | 133 056 → 30 228 | 38 598 → 28 585 |
| 2026-03-15 | 1066 → 271 | 140 712 → 35 772 | 44 463 → 34 447 |
| 2026-04-07 | 1047 → 247 | 116 217 → 27 417 | 34 268 → 25 738 |
| 2026-04-12 | 1097 → 291 | 120 670 → 32 010 | 39 059 → 30 425 |
| 2026-04-22 | 1100 → 305 | 122 100 → 33 855 | 41 521 → 32 328 |
| 2026-05-17 | 1093 → 290 | 120 230 → 31 900 | 39 009 → 30 411 |
| **Total** | | **1 823 902 → 436 593 (−76 %)** | **546 503 → 413 316 (−24 %)** |

Pinned cells (`Gen_Commit` 0 / 1, e.g. solar at night) are integer
columns with fixed bounds that presolve removes.  The free-cell column
therefore measures the real branching freedom.

### Minimum-technical rule: integer or no commitment (`--uc-trivial`)

`--uc-trivial drop` (default; `scripts/plexos2gtopt/_trivial_commitments.py`)
runs after the `--uc-relax` policy and decides each commitment by its
minimum technical (`Commitment.pmin`):

| Unit | Result |
|---|---|
| has a minimum technical (PLEXOS Min Stable Level, any size; or a machine minimum filled by `--commitment-pmin-table`) | **integer** commitment with that `pmin`: a `relax: true` from rule 1 / 2 above is removed (logged as *made integer*) |
| no minimum, but a cost or dynamics (start-up / shut-down / no-load cost or fuel, min up / down, ramps, start limits, `must_run`) | kept as `--uc-relax` left it |
| no minimum and no cost or dynamics (solar, wind, run-of-river, machine minimum 0 or below `--uc-small-pmin-mw`) | **no commitment**: the unit is declared available |

So the minimum-technical rule overrides the cost-free / PLEXOS-linear
relaxation of `--uc-relax`; `--lp-relax` still relaxes everything (no
promotion).  `--uc-trivial keep` restores the output before this option
byte for byte (only the timestamped manifest / credential / state files
differ).

A unit declared available:

* **PLEXOS pins** (`Gen_Commit`): a forced-OFF block where the emitted
  `pmax` is already 0 (solar nights) is redundant and discarded; on a
  block with capacity it becomes `pmax = 0` there.  Forced-ON pins are
  discarded (no minimum, no cost).
* **`commitment("uc_X").status`** in a user constraint (the inertia rows
  `Inertia_Calculation_e*`, `reserve_units_*_le_status`, ...) becomes the
  per-block availability (1 where `pmax > 0`, else 0), moved to the row's
  per-block `rhs` (written as an `rhs [...]` clause in the `.pampl`);
  `.startup` / `.shutdown` terms are 0.  A row left without variables is
  dropped and logged with whether the constant holds.  Range rows,
  `daily_sum` rows, file-reference `rhs` and non-plain terms cannot be
  rewritten: the commitment is then kept (logged).
* **Reserve provisions** stay on the generator: gtopt gates a provision by
  `u` only when a Commitment exists, and its default cap is `pmax`.
  Offline (cold) provisions need a Commitment and are dropped (logged).
* **Batteries** never carry integer variables: a `Battery` with
  `commitment: true` (PLEXOS Min Charge / Discharge Level → `pmin_charge`
  / `pmin_discharge`) loses the commitment and both minimums (LP only,
  logged with the dropped values); `commitment("uc_<bat>_gen" |
  "uc_<bat>_charge").status` in a user constraint becomes the
  availability.  PCP 2026-11-09: BAT_DEL_DESIERTO (2.32 / 2.71 MW of
  198 MW) and BAT_TOCOPILLA (2.5 / 1.94 MW of 119 MW).
* Not applied under `uc_formulation = power_based`.

Known gap: with `ReserveZone.inertia_term = "commitment"` a generator
without a status column contributes inertia only when forced on, so a
dropped provider loses its share of a native inertia plane row (the PAMPL
inertia rows get the availability constant instead).

#### Machine minimums from Infotécnica (`--commitment-pmin-table`)

PLEXOS gives many inertia / SSCC providers (an inertia or reserve
provision, or a status read by a user constraint) no Min Stable Level.
`--commitment-pmin-table CSV` (`generator,pmin_mw,source,note`) fills
`Commitment.pmin` of those units only, never over a PLEXOS value.  A
machine minimum below `--uc-small-pmin-mw` (default 2 MW, 0 disables)
is treated as 0: the unit stays as the PCP has it and is declared
available.  A forced-ON pin on a block whose `pmax` is below the new
minimum is released.  Every fill and skip is logged.

The table is built by `python -m plexos2gtopt.infotecnica_pmin` from the
CEN Infotécnica public API
(`https://api-infotecnica.coordinador.cl/v1/unidades-generadoras/<id>/fichas-tecnicas/{general,turbinas-hidraulicas}/`):

```bash
python -m plexos2gtopt.infotecnica_pmin --planning case/DATOS20261109.json \
  --cache-dir ~/data/fuentes/cen_infotecnica/api_2026-12-19_unit_pmin \
  -o commitment_pmin.csv            # --offline: cache only; --name-map CSV
```

Source priority per generator:

1. **Documented minimum accepted by the CEN** (MT report, acceptance
   letter): `--commitment-pmin-documented CSV|none` (default the shipped
   `scripts/plexos2gtopt/data/commitment_pmin_documented.csv`, columns
   `unit,pmin_mw,source,url`, units `<GENERATOR> U<n>`, each row citing
   its Infotécnica document URL).  It overrides the table and, under
   `--uc-trivial drop`, applies even without `--commitment-pmin-table`.
2. Infotécnica `11.1.7 Potencia mínima técnica`.
3. Last resort, the turbine estimate: sheet `13.1.9` Qmin × the case's
   turbine production factor, else Pnom (`11.1.36`, else `11.1.4`) ×
   Qmin / Qmax (`13.1.8`); not when Qmin is missing, not a number or
   Qmin ≥ Qmax.  Checked against the documents it failed often
   (PALMUCHO's Qmin is the Ralco ecological flow; a multi-nozzle Pelton
   runs far below its Qmin share), so it is used only without 11.1.7.

Only hydro and thermal units are filled by default
(`--commitment-pmin-technologies hydro,thermal`; `all` restores the fill
of solar / wind / geothermal from 11.1.7).  The technology is the
`Generator.type` written by the converter (PLEXOS category, Fuel
attachment and name, `parsers.primary_energy_of_generator`), not the name
suffix: `thermal[:*]` is `thermal`, `renewable:<x>` is `<x>`.  Units of
other technologies have a minimum only when PLEXOS declares a Min Stable
Level.

"Mínimo técnico acorde a normativa ambiental" is never used.  Per
central: the smallest positive unit minimum.  Names are matched after
normalisation (technology prefixes / suffixes, accents, roman numerals),
by technology when ambiguous; unmatched names are reported.  Requests
carry a generic User-Agent, are ≥ 0.5 s apart and are cached as raw
JSON.

On CEN PCP 2026-11-09 (documented + 11.1.7 table, hydro / thermal):
1102 commitments (271 integer, 831 relaxed) → 317 (316 integer, 1 relaxed
must-run); 785 declared available (773 with no minimum, 12 with a machine
minimum < 2 MW); 25 minimums filled; 46 relaxed commitments made integer.
With `--commitment-pmin-technologies all`: 322 (321 integer).

### Fuel variants: one configuration commitment (`--uc-fuel-variants`)

PLEXOS models the fuel or contract variants of one thermal unit as
separate generators (`NEHUENCO_1_TG_DIE` / `_GNL`, `ATA-TG1A_DIE` /
`_GN_A` / `_GN_B` / `_GN_C`), each with its own commitment, tied by
`*_Uniq` / `ConfTG` rows (Σ status ≤ 1).  `--uc-fuel-variants merge`
(default; `scripts/plexos2gtopt/_fuel_variants.py`, after
`--uc-trivial`) folds each group into ONE configuration commitment
(`Commitment.members`, formulation §5.15 ter): one integer status y, a
continuous share per variant with Σ u_k = y and the variant's own band
pmin_k·u_k ≤ p_k ≤ pmax_k·u_k.  A fuel switch while on is no start-up,
and two variants can never be on together.  `keep` restores the output
before this option byte for byte (only run timestamps / paths in the
metadata files differ).

*Groups.*  Stem = generator name without its fuel suffix (`_DIE`,
`_GLP`, `_GN_A/B/C`, `_GNL`, `_GNL_A/B/C`, `_GNL_INF`, `_CA_GNL`,
`_NOGNL_INF`, `_NOGNL_X`), same bus.  Unit and configuration duplicates
(`KELAR_TG1_DIE` vs `KELAR-TG1+0.5TV_DIE`) have different stems and stay
apart.  Evidence (logged per group): a `plant_array` entry, an
exclusivity row over the group, distinct `Generator.fuel`, else the
distinct fuel suffixes (*naming*).  A generator without suffix
(`LOS_VIENTOS`) joins only with plant or row evidence.

*Left out* (own commitment, reported): a variant whose status is the sum
of other variants of its group (`QUINTERO_1A_CA_GNL`: merged, the
unit could give at most half of its output), `fixed_status` / `must_run` pins,
`noload_fuel` / power-based / trajectories, a relaxed variant in an
integer group, a `.startup` / `.shutdown` reference that cannot be
rewritten (in a `user_constraint_files` file, not a plain `± c * term`
summand of a `lhs op number` row, or members of one configuration with
different coefficients), and groups whose commitment grid (`cycle`,
`commitment_period`, ...) differs.

*Merged values.*  Members keep the variant's commitment name (so every
`commitment("uc_X").status` reference reads u_k), `pmin` and
`noload_cost`.  Start-up cost (`--uc-config-startup`): `member`
(default) gives each member its variant's `startup_cost` under
`startup_cost_mode = "member"`, so a start on fuel k pays c_k; `min`
puts the **minimum** over the variants on the configuration (one start
of the machine, whatever the fuel).  Shut-down cost = the minimum; min
up / down = the **maximum**; ramps and `max_starts` = the least
restrictive (unset if one variant has none); initial state = on if a
variant is on (its hours), else the latest shutdown; `initial_power`
summed.

*Rows.*  A Σ status ≤ 1 row (coefficients 1, no `rhs` schedule, no
`daily_sum`) over one configuration's members is implied by Σ u_k = y ≤
1 and is dropped.  Start / stop references are rewritten:

| Reference | Becomes | Meaning |
|---|---|---|
| `.shutdown` of members of one configuration (equal coefficients) | one `commitment("uc_cfg_X").shutdown` term | a stop of the unit; a fuel switch while on is no stop |
| `.startup` of **all** members of one configuration | one `commitment("uc_cfg_X").startup` term | a start of the unit |
| `.startup` of **some** members | kept on the member | a start in that fuel: the member start s_k = u_k·v (`startup_cost_mode = "member"` is set on that configuration, also under `min`) |

Every other row is kept (`.status` reads the share).  The log lists each
rewritten row as *unit* or *fuel-specific*.

On CEN PCP 2026-11-09 (after `--uc-trivial drop`): 317 commitments
(316 integer) → 225 (224 integer): 53 configurations of 145 variants
(24 plant, 12 exclusivity-row, 17 naming evidence), 39 implied
exclusivity rows dropped, no variant left out.  19 start / stop rows
rewritten (ATA CC1 / CC2 SSCC and noise / maintenance rows, NEHUENCO 2,
MEJILLONES 3, KELAR, TOCOPILLA U16); one is fuel-specific:
`Quintero_priority` (start in contract LNG, `QUINTERO_1A_CA_GNL`,
daily), whose shutdown term reads the unit stop.  No battery commitment
is emitted (the 56 batteries have no minimum).

### Fast-start units (`fast_start`, for `--pricing-mode fast_start`)

PLEXOS has no fast-start flag, so the converter writes
`Commitment.fast_start` only when the data settle it
(`gtopt_writer.plexos_fast_start`), and otherwise leaves it unset so
gtopt's auto rule decides (min up and min down ≤
`fast_start_max_hours`, default 1 h):

| PLEXOS data | Emitted |
|---|---|
| Min Up Time or Min Down Time > 1 h | nothing (auto rule: not fast-start) |
| `Run Up Rate` × 60 ≥ peak `Min Stable Level` | `fast_start: true` (reaches its floor within the start-up hour) |
| `Run Up Rate` × 60 < peak `Min Stable Level` | `fast_start: false` (slow run-up the min up / down rule would miss) |
| no `Run Up Rate` or no `Min Stable Level` | nothing (auto rule) |

The flag only affects pricing under `--pricing-mode fast_start`; the
dispatch is unchanged.

---

## 7. UserConstraint family taxonomy and PAMPL emission

Every PLEXOS `Constraint` object lands on the GTOpt **AMPL-style
`UserConstraint`** primitive, which `gtopt`'s
`include/gtopt/constraint_parser.hpp` parses into a single LP row of
the form `Σ_i c_i · element(name).accessor [op] rhs` per
(stage, block). The accessor catalogue
(`source/{generator,line,battery,reserve_provision,waterway,reservoir,decision_variable,commitment}_lp.cpp`)
exposes:

| Element | Accessors registered by `add_ampl_variable` |
|---|---|
| `generator(N)` | `.generation` |
| `line(N)` | `.flow` (= `flowp − flown`) |
| `battery(N)` | `.charge`, `.discharge`, `.energy` |
| `reserve_provision(N)` | `.up`, `.dn` |
| `waterway(N)` | `.flow` |
| `reservoir(N)` | `.efin` |
| `decision_variable(N)` | `.value` |
| `commitment(N)` | `.status`, `.startup`, `.shutdown` |

`parsers._DIRECT_COEFFS` is the routing table from a PLEXOS property
kind (`Generation Coefficient`, `Flow Coefficient`, …) to the
(`element_class`, `accessor`, `name_template`) tuple GTOpt resolves
at LP-build time. `Fuel.Offtake Coefficient` and
`Reserve.Provision Coefficient` use *expansion* rules — the LHS
expands to a sum over every Generator the Fuel feeds (or the Reserve
covers).

### Family routing (single source of truth: `uc_families.py`)

Every constraint name is routed to exactly one family (first match
wins, default = `operational`):

| Family | Match rule | Typical content |
|---|---|---|
| `config_exclusivity` | name ends in `_Uniq` or contains `ConfTG` | Combined-cycle turbine mutexes (at most one config committed; HARD) |
| `gas_offtake` | starts with `Gas_MaxOp` | Daily gas/GNL fuel-operation caps (soft, day-scoped) |
| `commitment` | ends in `_starting` or `== NorthSecurity` | Unit-commitment scheduling rows |
| `reserve` | matches `CTF`/`CSF`/`CPF`/`RegRange`/`Provision`/`MinUnits`/`MAXCSF`/`SSCC` or starts with `Special` | Ancillary-services / reserve products |
| `security` | starts with `SD_`, contains `Security`, or matches `^\d` | N-1 / contingency security rows (mostly inactive) |
| `comparison` | contains `Comparison` | PLEXOS↔GTOpt validation rows (diagnostic, inactive) |
| `terminal_value` | starts with `FCF` or `alpha` | End-of-horizon future-cost (FCF) rows |
| `operational` | default | Genuine generation/flow floors, ramps, caps |

**Structural reserve family.**  The name rules are a fallback.
With `--plexos-reserve-classification structural` (default) a row is
also put in `reserve` when its PLEXOS coefficient memberships are
reserve modelling (`_reserve_structure.py`): at least one reserve term
(a `Reserve` object's `Provision Coefficient`, or a `... Reserve
Provision Coefficient` / `Reserve Units Coefficient` of a Generator or
Battery) and every other term neutral: `Battery.Energy Coefficient`
(state-of-charge sufficiency of a battery's reserve), a decision
variable, unit counts when the row also counts Reserve Units, or any
term of an auxiliary battery.  A dispatch term of a real element
(`Generation`, `Load`, `Flow`, `Offtake`, a reservoir `End Volume`, unit
counts without Reserve Units) keeps the row in its name family: such
rows only count reserve headroom next to real dispatch (charge-from-plant
rules, shared-connection switches, export caps, security rows).  The
converter's Reserve Units linking rows (`reserve_units_*_le_status` /
`_gate_*`) follow the rows that use their variable and go to `reserve`
when all of them are reserve.  The families matched before `reserve`
(`config_exclusivity`, `gas_offtake`, `commitment`) always win.
`legacy` restores the name-only routing.  The structural family is not
written to the JSON: `gtopt_check_json` counts the `.pampl` rows by file
and an inline row by its name.

**Orphan decision variables.**  After `--pampl-uc-mode` /
`--pampl-uc-only` / `--pampl-uc-off`, a decision variable referenced by
some user constraint before the selection and by none after it is
removed (`--[no-]plexos-prune-orphan-dv`, default on; count logged).  A
variable no row ever referenced is left alone.

**Auxiliary batteries (`--plexos-aux-batteries {drop,keep}`).**  Some
models pair a battery that offers reserve with a fictitious twin at the
same node (sentinel capacity, very large power, 100 % efficiency, free
end), member only of rows `Σ a·r − Gen/Load(twin) = 0` that store the
expected reserve-deployment energy.  A Battery is auxiliary when its
category has the word `AUX` or it has the signature: capacity
≥ 50 000 MWh, at the node of a real battery, member only of rows with a
reserve term.  The name is never used, so generators, lines or companies
with `AUX` in the name are untouched.  `drop` (default) removes the
auxiliary batteries and the constraints whose only element terms are on
them, warns about rows that mix one with a real element (twin term
redirected to the main battery) and fails if a written constraint still
names one.  `keep` (also set by `--legacy-profile cen`) is the old
behaviour: `*_AUX` name filter, the rows kept with the twin term
redirected.  The deployment energy of `--bess-reserve native` is read
from the bundle, so it is the same in both modes.

`gtopt_writer.write_user_constraint_pampl` emits one
`<output_dir>/uc_<family>.pampl` per non-empty family and wires them
into the planning JSON via `system.user_constraint_files = [...]`.
Constraints carrying a per-block `rhs` profile (e.g. PLEXOS
`RHS Day` overrides) stay inline in `system.user_constraint_array`
because GTOpt only consumes per-block RHS via the JSON schedule
field.

### Family counts on CEN PCP weekly 2026-04-22 (after MIP-mode CLI defaults)

The post-conversion comparison classifies the converted UCs by
family (see §10), and is shown here for the canonical PCP weekly:

| Family | GTOpt JSON | PLEXOS source | Δ |
|---|---:|---:|---:|
| `config_exclusivity` | 129 | 129 | 0 |
| `gas_offtake` | 520 | 520 | 0 |
| `commitment` | 17 | 17 | 0 |
| `reserve` | 420 | 420 | 0 |
| `security` | 1 372 | 1 372 | 0 (mostly inactive) |
| `comparison` | 104 | 104 | 0 (inactive) |
| `terminal_value` | 9 | n/a (converter-synthesised) | — |
| `operational` | 1 025 | 1 025 | 0 |

The `terminal_value` family routes constraints named `FCF*` /
`alpha*`; the converter's own future-cost cut is written to
`boundary_cuts.csv`, not as a UserConstraint (see §8). The `--pampl-uc-mode` CLI
flag toggles between
`hard` (PLEXOS-stamped penalty per row, default), `soft` (force a
slack penalty on EVERY row at `--default-uc-penalty`), and `off`
(drop UCs entirely — diagnostic). `--pampl-uc-only` /
`--pampl-uc-off` provide per-family leave-one-out / keep-one-only
controls for isolating which family over-constrains the MIP.

### Endogenous N-1 and the post-contingency rating

`--contingency-mode off|report|preventive` (default `report`) sets
gtopt's own N-1 check; `--plexos-sd-limits keep|replace|keep-cuts`
decides what happens to the operator's `SD_*` security rows (see
`plexos2gtopt/_contingency.py`); `--contingency-file JSON` fills
`system.contingency_array`.

The PCP already carries its contingencies, explicitly (the `SD_*` rows)
or implicitly (the operational line limits), so native N-1 may
**replace** the PCP's security rows but never **add** contingencies or
rows beyond them:

| Mode | `SD_*` rows (default) | Native N-1 |
|------|------------------------|------------|
| `report` (default) | kept | post-solve check only, no rows; without `--contingency-file` every AC branch is checked (`contingency_auto = lines`) |
| `preventive` | `replace` (only the replaced rows; same as `keep-cuts`) | rows only for the (outage, monitored) pairs of the replaced active `SD_*` LODF rows at the monitored line's rating: one contingency per outaged line whose `monitored` list is exactly the lines the PCP checked for that outage |
| `off` | kept | none |

Under `preventive` each native contingency carries
`Contingency.monitored`, the exact list of the lines its replaced `SD_*`
rows monitored, so the native rows cover the PCP's (outage, monitored)
pairs and nothing else; the global `Line.monitored` flags are left
untouched.  The provenance counts them
(`contingency.pcp_restriction.{pcp_pairs,native_pairs,extra_pairs}`;
`extra_pairs` is always 0).  Under `preventive`, `replace` drops only
the active `SD_*` rows whose pairs become native contingencies (as
`keep-cuts`): every other `SD_*` row (operator-limit LODF rows, corridor
cuts, Gx, Gx + BESS, commitment, inactive rows) stays a user constraint,
so the case never loses PCP security
(`contingency.security_rows.{replaced,kept,active_kept,kept_scheduled}`).
A LODF-at-rating row that binds only in some periods (a non-boolean
`active` schedule, or an `rhs` profile with open hours) is never
replaced either: an always-on native contingency would add rows where the
PCP had none, so it stays a user constraint (`kept_scheduled`).  `report`
writes no `monitored` lists: the post-solve check screens every line.  Forcing
`preventive` on a full list (`--contingency-file` or `--set
model_options.contingency_auto=lines`) keeps that list with a WARNING that
it adds N-1 beyond the PCP.

`--contingency-rating` picks the post-contingency line limit:

| Value | Limit | gtopt |
|-------|-------|-------|
| `pcp` (default) | the PCP line limit, as the norm and the operator apply it | `model_options.contingency_rating = normal` |
| `infotecnica-ste` | CEN Infotécnica short-term thermal rating ("1.10 Límite térmico transitorio (carga 50%)", MVA = √3·kV·kA) of `--ste-table` on the lines it lists; the other lines keep their normal limit | `Line.ste_rating_ab/ba`, `contingency_rating = ste` |

The STE table is a CSV with `gtopt_line`, `trans50_summer_mva`,
`trans50_winter_mva` (other columns are provenance).  `--ste-season
min|summer|winter` (default `min`, the lower of the two) picks the
column; several rows of one line keep the tightest section.  Table
lines missing from the case and STE values below a line's normal limit
are reported (warning + `contingency.rating` provenance), never clipped.

### Soft-penalty policy

Two centrally-computed penalties drive every soft surface:

* **`soft_penalty_cost`** (used by `Generator.pmin_fcost` forced
  floors, EL=1 line soft caps, and the soft line-overload band):

  ```
  soft_penalty = min(max(gcost) + 1, min(demand.fcost) - 1)
  ```

  `max(gcost) + 1` makes running a unit STRICTLY cheaper than
  leaving its forced floor unserved, the `min(VoLL) - 1` cap keeps
  the penalty below the cheapest unserved-demand cost so load-
  serving always outranks it. CLI override: `--soft-penalty-cost`.

* **`--water-fail-cost`** (default 10 $/(m³/s·h)): uniform shortfall
  penalty on every soft hydro obligation — soft `FlowRight`s
  (Filt_Laja, Caudal_Eco_*, Riego_*, Ext_*), soft `discharge_*min`
  UC floors, and natural-inflow slack columns. Matches plp2gtopt's
  default so PLEXOS- and PLP-derived JSONs use identical water-
  obligation pricing.

### Native reserve requirements (`--reserve-model native`)

CEN's PCP sizes the primary-frequency reserve (CPF) with linear
regressions written as `Constraint` rows over `Decision Variable`s
(minuta GM-DPRO Nº05-2026, Anexo B).  The default
`--reserve-model native` turns them into gtopt's plane-based
`ReserveZone` requirement (`R ≥ max_k plane_k`, see
[§5.9 of the formulation](../formulation/mathematical-formulation.md#59-reserve-constraints))
instead of emulating them with user constraints:

| PLEXOS (CEN PCP) | gtopt (`--reserve-model native`) |
|---|---|
| `CPF_Up10Calculation_I..XII`, `CPF_Up5Calculation`, `CPF_DownCalculation`: `R + a·G + b·I − c·C ≥ RHS` | one `ReserveZone` per requirement DV (`CPF10s`, `CPF5mUp`, `CPF5mDown`), one plane per row in `urreq_planes` / `drreq_planes`: `demand_coef = −a/1000`, `inertia_coef = −b/1000`, `contingency_coef = c`, `alpha = RHS` + folded constants |
| `Generation_Calculation` (`Σ gen − charge − 1000·Generation_SEN ≥ 0`) | the load term `D`: exogenous (default) or `load_term = endogenous_generation`; the row becomes an inactive stub when nothing else uses `Generation_SEN` |
| `Inertia_Calculation_e1` (`Σ H·S·u − 1000·Inertia_SEN ≥ −854.8`) | the inertia term `I` of the planes; the constant (units without a gtopt commitment) folds into `alpha`.  Commitment (default) and endogenous: `InertiaZone` `Inertia_SEN` + one `InertiaProvision` per unit (`pf·provision_max = H·S`, `provision_max = P_ref` = the commitment's minimum stable level, else `Pmin`, else 1 MW), `inertia_term: "commitment"` / `"endogenous"`.  Exogenous: `inertia_term: "exogenous"`, `system_inertia` = Σ `H·S` of the units PLEXOS forces on (`Gen_Commit = 1`) per hour, no zone.  The row stays (`InertiaGlobalMin_New` still uses the DV) |
| `InertiaNRMin_D` / `InertiaNRMin_N` (`Σ H·S·u [+ c·y] ≥ RHS`, coefficients of `Inertia_Calculation_e2`) | one `InertiaZone` per row: `requirement` = the (timesliced) RHS per hour, `cost` = the row penalty; units share the `InertiaProvision` of the same `H·S` (`inertia_zones` lists every zone) |
| `InertiaCommitGuacolda2` (`Σ u_g − k·y ≥ 0`, `y ∈ [0, U]`) + `c·y` in `InertiaNRMin_D` | `InertiaZone.requirement_credits` `{name: y, generators, units: k·U/c_u, credit: c·U}`, continuous selector (as PLEXOS; `integer` unset); the commit row becomes an inactive stub |
| `*_Comparison` (`k·C − Σ p_g − limited_generation_group ≥ offset`), DV lower bound 300 / 200 MW | one `urcontingencies` / `drcontingencies` candidate per row: plant modes summed, BESS discharge as `<bat>_gen`, charge as `<bat>_dem`, line flows, the constant as `offset`; the shared `limited_generation_group` DV is expanded through `limited_generation_calculation` (Σ PMGD gen − BESS charge); the bound becomes a second plane with `C` fixed at it; the rows themselves stay active (they also cap `C ≤ 400`) |
| `CPF_*MinProvision` (`Σ f_g·r_g + VoRS − R − Slack = 0`, PLEXOS Sense 0 / unset) | `ur_zone_factors` / `dr_zone_factors` = `f_g` on each unit's `ReserveProvision` of that family; an ACTIVE `VoRS` DV's cost → `urcost` / `drcost`, an excluded one (CEN: always) → a HARD zone (see *Reserves are hard* below); the requirement is `>=` with a free excess (clean default); only `--legacy-profile cen` keeps Sense 0 as `requirement_sense: "eq"`, and even then the priced `Slack` is dropped with a warning: the requirement `R` is a column above its planes and absorbs any excess provision, so gtopt builds no surplus column for a plane zone |
| `CPF*_Requirement` cost (10 $/MW) | dropped by default; `--reserve-requirement-cost plexos` (`--legacy-profile cen`) keeps it through the link row `<zone>_RequirementCost`: `R_dv − reserve_zone(Z).up = 0` (see *Requirement and contingency costs* below) |
| `MaxLoad_SEN` cost (1000 \$/MW), `MaxInjection_SEN` cost (0.01 \$/MW) | dropped by default, the bounds stay; `--reserve-contingency-cost plexos` (`--legacy-profile cen`) keeps them on the DV |
| `CSF_*MinProvision`, `CTF_*MinProvision` (`Σ c_g·r_g [+ VoRS] ≥ RHS`) | fixed-requirement zones (`urreq` / `drreq` = RHS profile, cost = penalty / active VoRS cost, else HARD; `>=` by default, Sense 0 → `requirement_sense: "eq"` + the `Slack` cost as `ursurplus_cost` / `drsurplus_cost` only under `--legacy-profile cen`).  A Reserve-level `Provision Coefficient` means the reserve's whole provision, generators **and** every battery provider (`<bat>_gen__<reserve>`).  The extractor's `Reserve` zones the row sums (`CSF_RS`, `CSF_RS_BESS`, …) are retired: one zone per requirement, so the dual is not split between two zones (a retired zone a provision still needs stays with no requirement, floor or cost) |
| Timesliced RHS (`M4-9,H10-17;M1-3,H9-19`, `;` = OR) | per-hour values (the tagged row overrides the base in the hours and date window it covers).  One grammar for the whole converter (`plexos_model.timeslice_matcher`): `M` month, `H` hour, `W` weekday (1 = Sunday), `D` day of month, a bare number continues the previous kind, `!` negates; a calendar tag without a horizon date falls back to the scalar RHS with a warning, never to "every hour" |
| Dated coefficient sets (`Date From` / `Date To`) | per-hour plane schedules (latest `Date From` in force on the day wins, an open-ended `Date From` runs until superseded — the extractor uses the same rule; undated otherwise).  A `±1e30` value (RHS, coefficient or DV bound) is "no value / no limit", never a number |
| `CSF_*_Def` (`Σ r − CSF_*_Requirement`, a definition read by `MAXCSF_*`) | stays a user constraint with the PLEXOS RHS 0 and Sense (unset = `=`): the extractor's requirement-profile RHS and `≥` are replaced |
| `SpecialCPF/CSF/CTFNorth(LW)` | only with `--reserve-north-special`: a zone whose single plane is `alpha` = the dated RHS minus the requirement DVs at their dated `*_Definition` value (the `CPF_North_Tx` flow term dropped); never `flow_coef` |
| Every other row with `Include in ST Schedule ≤ 0` — `*_Definition`, `SpecialCPFTxFlow`, `CPF_North_Tx`, `CPFN_*`, `TxJadresic_Comparison`, `CTFOFF_*` | never converted: they stay inactive provenance stubs (see below) |

**Load term.**  With `--reserve-load-term exogenous` (default) `D` is a
parameter: `--reserve-load-factor` (default 1.05) × the hourly
demand, or `--reserve-system-load CSV` (exactly one finite value > 0
per horizon hour; never padded or tiled; ignored, as is the factor,
with a warning under the endogenous load term).
`--reserve-load-factor auto` estimates the factor from the case
(PLEXOS `Generation_SEN` / demand when the RES bundle is present:
1.0443 on 2026-11-07 day 1; else the monthly table, Σ generator
generation / (node load − BESS charge) per month of the 2024-01 →
2026-11 PCP history).  The median
`(Gen − BESS charge)/demand` over CEN PCP 2024–2026 is 1.025–1.032,
but PLEXOS' `Generation_SEN`/demand reaches 1.044 (2026-11-07) and
1.052 (2026-10-24), so the default errs on the larger side ("más vale
que sobre"): every regression coefficient on `D` is negative, so a
larger `D` gives a slightly *smaller* requirement, and the gap stays a
few MW.  It
moves to the row RHS, so
the requirement no longer credits generation and the bus LMPs stay
energy-only.  `--reserve-load-term endogenous` reproduces PLEXOS'
endogenous `Generation_SEN`: every MWh of demand then earns
`Σ_k a_k·μ_k / 1000` and LMPs go negative in hours where the reserve
binds (or, with the 10 $/MW requirement cost, every hour).

**Requirement and contingency costs.**  The CEN PCP puts an objective
coefficient of 10 $/MW on the CPF requirement variables.  It is not the
cost of a reserve (the provision is priced on its own): it pins `R` to
the planes, and it adds `10 × coefficient` to the price of every plane
term (load, inertia, contingency).  gtopt does not need the pin, because
`ReserveZone/*requirement_sol` and `*contingency_sol` are computed from
the planes and the candidates, so `--reserve-requirement-cost off` is the
default.  A requirement DV that another active row still reads stays tied
to the zone (`<zone>_RequirementLink`, no cost).
`--reserve-contingency-cost` does the same for the largest-contingency
DVs, also `off` by default: the 1000 $/MW of `MaxLoad_SEN` acts as a cap
of 200 MW (its lower bound) on the charge of each monitored battery.
Without it the planes still raise the down requirement with the largest
load, and the upper bound (400 MW) stays.

**Inertia term.**  With `--reserve-inertia-term commitment` (default)
`I = Σ I_c·u_c`: each unit's `H·S` times its commitment status, through
the `Inertia_SEN` provisions (gtopt `inertia_term: "commitment"`).  No
dispatch column enters `I`.  On the CEN PCP 2026-11-07 day 1 (relaxed
commitments, exogenous load term) it leaves 515 negative bus-hours, none
below −0.1 $/MWh.  `--reserve-inertia-term exogenous` makes `I` data:
`system_inertia` per hour = Σ `H·S` of the units PLEXOS forces on
(`Gen_Commit = 1`), the minimum committed inertia.  Every plane carries
`inertia_coef ≤ 0`, so this is the conservative bound: on the CEN PCP
few units are forced on and CPF10s rises by about 310 MW.
`--reserve-inertia-term endogenous` is the PLEXOS-compatible
reconciliation mode: `I = Σ pf·r` over the `Inertia_SEN` provisions,
`r ≤ p`.  The negative LMPs of PLEXOS come from the endogenous *load*
term: its credit `Σ_k demand_coef_k·μ_k` reaches every bus, while the
endogenous inertia term only lowers the requirement (and so `μ`); the
load term therefore stays exogenous by default.

**Plane support.**  The conversion fails when a plane term lacks the
support gtopt requires in strict mode: an `inertia_coef` needs
`system_inertia` or an `inertia_zone`, a `contingency_coef` needs a
candidate in its direction and must be ≥ 0 (a negative one, a data
error, is dropped with a warning before the check), and a `flow_coef`
needs `flow_lines` (never emitted).

**Objective.**  gtopt cancels the valuation of met soft requirements
in the objective constant, so `obj_value` is directly the operating
cost.  The per-zone credit of the coupled terms is written as
`ReserveZone/reserve_credit_sol` (`Σ_k demand_coef_k·lf·μ_k`, zero
with the exogenous load term), `flow_credit_sol` and
`credit_transfer_sol` (credit × energy).

**`Include in ST Schedule = 0` is always respected.**  The extractor
already emits such rows with `active = False`, and the native transform
only reads active rows, so none of them becomes a zone, a plane or a
contingency candidate.  This matters for the northern-corridor family
(`SpecialCPF/CSF/CTFNorth(LW)`, `*_Definition`, `SpecialCPFTxFlow`,
`CPF_North_Tx`): it is disabled in the CEN PCP (no dual in 2024–2026,
dated RHS only for 2023-12-08/09), and its requirement equals the
endogenous southward corridor flow — emitting it would couple dispatch
back into the requirement (north–south spread, possible negative
northern LMPs).  The only exception is the opt-in
`--reserve-north-special` (off by default): it emits the scheduled
requirement — the dated RHS with the corridor flow dropped — as a plain
`alpha` plane; the flow-coupled form (`flow_lines` + `flow_coef`) is
never emitted.

**PLEXOS Sense 0.**  Sense 0, or no Sense, is an equality in PLEXOS
(`*MinProvision` balances, `*_Def` / `*Calculation_e*` definitions,
`_ConfTGA*` plant links).  The native model writes those rows `=` (its
balances become `"eq"` zones: a fixed zone has both a shortage and a
surplus slack, a plane zone's requirement column absorbs the surplus);
`--reserve-model uc` keeps the
legacy `>=`, because there the balances are hard user constraints and
the equalities were infeasible against the per-unit reserve caps.  In
both modes a `*_Def` row keeps its PLEXOS RHS (0), not the
reserve-requirement profile.

**Reserve requirements.**  A PLEXOS `Reserve` with `Include in ST
Schedule = 0` (CEN: `CTF_RS`, `CTF_LW`) drops its static `Min
Provision` and gets no requirement of its own; its `Res_Requirement`
profile is the hourly RHS of the `CTF_*MinProvision` rows.  The
per-unit `Min Regulation / Spinning / Replacement Provision` is
semi-continuous in PLEXOS (a unit provides 0 or at least the minimum)
and is not emitted: gtopt's `provision >= urmin·u` would force every
committed unit into every reserve.

**Reserves are hard; VoRS and Slack are formulation devices.**  CEN
publishes no reserve-shortage cost, and its PLEXOS model treats the
reserve balances as hard.  The slack Decision Variables of the
`*MinProvision` rows are formulation devices, not part of the reserve
model, in two classes:

* **Feasibility / diagnostic switches** — `CPF_RS5m_VoRS`,
  `CPF_RS10s_VoRS`, `CPF_LW_VoRS`, `CPFN_RS_VoRS`, `CPFN_LW_VoRS`
  (`+ VoRS`, 10000 $/MW).  Their `Include in ST Schedule` is `0` by
  default and `-1` only under the scenario `CPF_VoRS_ON`, which the
  solved model `PRGdia_Full_Definitivo` does not include, so they do
  not exist in the ST run (the RES solution reports no value for them).
  The zone is then HARD: no `urcost` / `drcost`, and no global
  `model_options.reserve_shortage_cost` either (gtopt would otherwise
  price every zone without a cost of its own; a zone cost of 0 would
  even make the shortage free).  When a scenario does activate a switch,
  its cost is emitted as an explicitly labelled soft penalty, never as an
  economic reserve-shortage cost.
  `--soft-unpenalised-constraints P` softens every hard zone at `P`
  (zone costs and the global cost), as the opt-in feasibility switch.
* **Surplus slacks** — `CPF5mUp_Slack`, `CPF10s_Slack` (`− Slack`,
  1 $/MW, always active): the priced excess that turns PLEXOS's Sense-0
  equality into `>=`.  An artefact of the PLEXOS formulation: the clean
  default writes the requirement as `>=` with a free excess and drops the
  slack.  `--legacy-profile cen` keeps the equality and the surplus cost
  (`ursurplus_cost` / `drsurplus_cost`) on a fixed zone; on a plane zone
  gtopt builds no surplus column: the requirement column `R` (priced
  10 $/MW through `<zone>_RequirementCost` when it is kept) absorbs the excess, so an
  excess MW costs 10 instead of PLEXOS's 1.

Every Decision Variable's `Include in ST Schedule` is resolved like a
Constraint's: a row tagged with an active scenario wins over the untagged
default, rows tagged only with inactive scenarios are ignored, and a row
whose `Date From` / `Date To` window does not hold the horizon start does
not apply (`GEN_T4_MACHICURA`'s untagged `0` is dated 2022-04-09 only).
An excluded DV is written fixed at 0 with no cost.  The conversion log
lists every slack DV with its class and status (`feasibility switch …
NOT in the ST run: zone HARD`, `surplus slack … active`), and the case
keeps them for provenance.

**One provision per reserve family.**  PLEXOS has one provision variable
per (Reserve, Generator) pair, all under one headroom
`gen + Σ_up r ≤ available capacity` (RES 2025-09-16: no providing unit
exceeds it; ANGOSTURA_U1 provides CSF 45 + CTF 16 MW, RALCO_U1 CPF 73 +
CSF 54 MW in the same hour).  gtopt's `ReserveProvision` has one up
column shared by all its zones, so a unit in several families gets one
provision per family (`provision_<gen>__CPF`, `__CSF`, `__CTF`, family
= the `CPF` / `CSF` / `CTF` token of the zone name), each with
`shared_headroom: true` (one headroom row per generator) and its own
CFdata `MRU` / `MRD` cap.  Without the split the `CTF_UpMinProvision`
equality pins the shared column and starves `CPF5mUp` (2025-09-16 h21:
167 MW short, and through the `Generation_SEN` term the over-generation
earns `0.0134 × shortage cost`, so the evening bus prices sit at −1).
User-constraint references follow: a row whose name names one family
(`COLBUN_U1_CPF_Simmetry`, `BAT_*_ActCSFLW`) takes that family's
column, any other row (`Reserve Units` gates, `CFRS_*`, `Max_Tx_*`) the
sum of the families, i.e. the old column.  BESS provisions are already
one per zone (`provision_<bat>_gen__<ZONE>`); all those of a battery
share one headroom row: through `shared_headroom: true`, or through the
rows of `Battery.reserve_sustain_hours` when it is set.  They keep
their native reserve path.

**PLEXOS reserve rows vs native reserves (`--plexos-reserve-ucs
{auto,drop,keep}`).**  Once the native passes have rebuilt the reserve
requirements as gtopt elements, the PLEXOS rows of the `reserve`
user-constraint family (provision coupling, Reserve Units gates,
state-of-charge and deployment rows, requirement definitions; name or
structural family, §7) only duplicate them.  `auto` (default) drops the
whole family when `--reserve-model native` built something for the case
(new zones, inertia zones or replaced rows); when it built nothing (a
PLEXOS system whose reserves the native converter does not cover) the
rows are kept and a warning gives their count, so the reserves are never
lost.  `drop` / `keep` are explicit; `--reserve-model uc` always keeps
them.  `--pampl-uc-off` composes with the policy (the family filters run
after it); `--pampl-uc-only` naming `reserve` keeps the family under
`auto` and is an error next to an explicit `drop`.

What "drop" removes is `--plexos-reserve-uc-scope {terms,row}`.  With
`terms` (default) only the reserve terms go: the provision and reserve
zone references and the decision variables that only reserve rows use
(Reserve Units counters, requirement variables).  A row that still has
non-reserve content keeps that remainder, e.g. a line limit
`-flow + provisions <= 31.5` keeps `-flow <= 31.5`, a state-of-charge
bound `energy + 0.986 * provision <= 800` keeps `energy <= 800`, a
regulating band keeps its generation bound and a commitment row keeps
its commitment terms.  The row is dropped when nothing real is left:
inactive stubs, equalities that define a reserve-only variable, constant
remainders, remainders that always hold, and remainders that would pin
non-negative columns at 0 (`-discharge - charge + 0.3 * provision = 0`;
warned).  `row` drops the whole row (the behaviour before the `terms`
scope).  The
native passes read the PLEXOS rows before the write stage, so nothing
native depends on an emitted reserve row; the rows the native passes
wrote or rewrote themselves (the `<zone>_RequirementCost` link rows,
rewritten definitions) are native-owned and always kept.  The decision
variables only the dropped rows used are pruned
(`--[no-]plexos-prune-orphan-dv`).  One INFO line gives the rows
dropped and the zones / replaced rows of the native model.

**Provision-off rows (`--plexos-provision-off {native,uc}`).**  A
PLEXOS constraint that only forces reserve provisions to zero (for
example `-1 · Replacement Reserve Provision(G) ≥ 0`: unit `G` may not
offer that reserve) is, after the per-family split, a bound
`r ≤ 0` on non-negative columns.  With `native` (default) it becomes
`urmax = 0` (`drmax = 0` for `.dn`) on those provisions, written as an
explicit per-block zero, and the row ships as an inactive stub naming
the cap.  A row is converted only when the rewrite is exact: active,
hard (no penalty, no directive, so `--soft-unpenalised-constraints`
rows stay user constraints), one row per block, RHS 0, and every
non-zero term a provision term on the same side with the same sign
(zero-coefficient terms of other elements are ignored).  `uc` keeps the
rows as user constraints (old behaviour; same feasible set).

**Contingency units.**  A `*_Comparison` DV in GW (`1000·C ≥ p`) is
scaled once: candidates are in MW (`k_C·C`) and the plane multiplies by
`c/k_C`.  A `±1e30` DV bound is no bound: no floor plane, no
inertia-credit selector.

Every replaced row ships in the PAMPL as an inactive stub whose
description names the replacing zone.  `--reserve-model uc` keeps the
legacy UserConstraint + DecisionVariable emulation.

---

## 8. Hydro topology, terminal value, and the FCF cut

`extract_reservoirs` + `extract_waterways` + `extract_junctions` +
`extract_turbines` together reconstruct PLEXOS's `Storage` /
`Waterway` cascade into GTOpt's three-class topology
(`Junction` + `Reservoir` + `Waterway`/`Turbine`). The key
transformations:

* **Pondage demotion.** PLEXOS encodes every cascade balance point
  as a `Storage` object (B_C_Isla, B_Maule, Post_Antuco, …) even
  when it has no real storage. Reservoirs with every volume / cost /
  penalty field zero and no turbine `main_reservoir` reference are
  demoted to **Junction-only**: 52 → 12 on the CEN PCP weekly bundle.
* **Vert spillway collapse.** Every `Vert_<src>` waterway feeding an
  `<src>_ocean` sink is collapsed onto `Junction.drain` (with the
  source storage's `Max Flow` + `Max Flow Penalty` → `drain_capacity`
  + `drain_cost`). This drops 35+ synthetic waterways and 30+ ocean
  sink junctions on CEN PCP weekly. `--vert-routing cascade` keeps
  the legacy "Vert feeds next cascade junction" routing; default
  `ocean` drains.
* **`Max Flow Penalty` is a violation price.**  PLEXOS charges it on
  flow above `Max Flow`.  With `Max Flow = 0` (every CEN `Vert_*`
  spillway) it is a per-unit spill cost and becomes `fcost` /
  `drain_cost` / `spillway_cost`.  With an unbounded `Max Flow`
  (`Post_Isla`) the penalty never applies in PLEXOS, so no cost is
  emitted: an invented cost on an outflow path can make the upstream
  water value negative.
* **Built-in turbine waterway.** Each `Turbine` carries its own
  flow arc (`junction_a` = reservoir, `junction_b` = tail storage)
  + power conversion (`production_factor = fp_med`), eliminating
  synthetic penstock waterways (+35) and terminal-ocean junctions
  (+4).
* **RoR generators** (hydro `Generator` with NO `Storage` membership,
  ~99 on PCP) are **left as plain `Generator` with per-block `pmax`
  profile** rather than re-built into a water topology — the
  per-block pmax IS the water-driven dispatch envelope.  The opt-in
  `--hydro-network plp-corrected` below projects them onto a water
  network instead.

### Hydro network tables (shared with plp2gtopt)

plexos2gtopt reads the same packaged tables as plp2gtopt
(`gtopt_shared/data/hydro_network/`, module `gtopt_shared.hydro_network`;
see the plp2gtopt page, "Hydro data tables and topology override"),
through the name map `plexos_hydro_map.csv` (PLEXOS Generator / Storage /
Junction / Waterway <-> PLP central <-> table key; rebuilt by
`tools/build_plexos_hydro_map.py` from the PCP object names and the PLP
topology).

| Option | Default | Effect |
|--------|---------|--------|
| `--travel-time-table CSV\|none` | packaged | travel-time fields on the PLEXOS turbines / waterways that carry the same water as the PLP link (data only) |
| `--daily-cycle-reservoirs NAMES\|none` | `PANGUE,PEHUENCHE` | (PLEXOS spills PEHUENCHE to the ocean: it gets a `Vert_PEHUENCHE` arc to COLBUN, as PANGUE has to ANGOSTURA.) Reservoirs that turbine their usable volume in less than one day (same list as plp2gtopt, which keeps the initial volume): `use_state_variable: false`, no `eini` / `efin`, so the level at the end of the PCP week equals its free start.  `daily_cycle: false`: the balance is not scaled to one day.  The sink drain is closed and the spill goes by the PLEXOS `Vert_` arc to the river below; without such an uncapped arc the drain stays, with a warning.  `none` (set by `--legacy-profile cen`) keeps the PLEXOS state and end target |
| `--regulation-ponds-table CSV\|none` | packaged | `Turbine.regulation_*` on the listed plants; none on a turbine whose intake is a PLEXOS Storage (the storage is the pond) |
| `--use-water-travel-time on\|off` | not written (gtopt default: off) | writes only `model_options.use_water_travel_time`; the travel times are unvalidated, own calculations |
| `--flow-ramp NAME:KEY=VAL,...` | — | attaches a hydro `flow_ramp` to the turbine (else waterway) NAME; repeatable |
| `--ralco-budget-spill` / `--no-ralco-budget-spill` | off | adds `pf · spill` of the Ralco lake (its own drain and any `Vert_*` arc) to the `RALCOramp_max_e*` daily energy budgets, so spilling cannot bypass them; `Caudal_Eco_Ralco` is not counted.  The rows are hard: a budget below what the lake is forced to release makes the case infeasible.  PLP counterpart: `plp2gtopt --ralco-net-drawdown` |
| `--plexos-hydro-ucs flow\|plexos` | `flow` | the river rules PLEXOS writes as power of a plant become limits on the water, turbined plus spilled (table below); `plexos` (set by `--legacy-profile cen`) keeps the MW rows |
| `--hydro-network plexos\|plp-corrected` | `plexos` | `plp-corrected`: project the run-of-river generators onto the corrected PLP network (below) |
| `--hydro-map CSV\|none` | packaged | the name map; `none` disables all of the above |
| `--topology-override CSV` | packaged | series / insert rows of the projection |
| `--hydro-derived-subtract total\|share` | `total` | inflow rule at a projected plant |
| `--hydro-subtract-basis day\|block` | `day` | periods of the inflow rule |
| `--topology-subtract-min-share S` | 0.95 | share test (PLEXOS junction inflows; `share` rule) |
| `--regulation-default-hours H`, `--regulation-default-scope` | 4, `named` | default pond of the `assumed` plants |
| `--storage-band network\|plexos` | `network` | band of the PLEXOS storages that are our ponds (projection) |
| `--initial-transit-flow steady\|none` | `steady` | water in transit at t = 0 on the delayed links (data) |

**River rules (`--plexos-hydro-ucs flow`).**  The numbers come from the PLEXOS
row and the production factor of the units; no value is fixed in the converter.

| PLEXOS row | Rule in gtopt | 2026-05-25 |
|------------|---------------|------------|
| `PANGUEcaudal_min_diario` (691 MWh per day) | `PANGUE_caudal_min_diario`: smallest daily mean flow | 39.99 m³/s |
| `ANGOSTURAeco` (38.5 MW, spill at 0.43 MW per m³/s) | `ANGOSTURA_caudal_ecologico`: smallest flow | 89.53 m³/s |
| `MACHICURAmin` (12 MW) | `MACHICURA_caudal_min`: smallest flow | 36.36 m³/s |
| `PANGUEmin` (excluded in the bundles seen) | `PANGUE_caudal_min`: smallest flow | — |
| `RALCOramp_max_e1` / `e2` (4,067 MWh per day) | `RALCO_descenso_diario` / `_reserva`: largest net drawdown in a day | 62.05 m³/s |

The Ralco right-hand side is `24 · pf · (inflow + drawdown − ecological flow)`.
The rule limits the drawdown itself, so a wetter day may turbine more and
spilled water counts.  When PLEXOS holds one value all week, the inflow is that
of the first day.  `gtopt_daily` replaces `RALCO_descenso_diario` by the rule of
the operation order at the volume of the start.
It also adds the spill routes of its own river network to the smallest flows.

A row stays in MW, with the reason in the log and in `hydro_rules` of the
provenance file, when it is not exactly a rule on the water: it has a penalty,
its units have different production factors, its limit changes inside a day, or
another arc with a free flow leaves the lake.

**Default output.**  The travel times and ponds are data: with the
default model options the LP is unchanged (same MPS bytes), and the JSON
differs from a conversion with `--travel-time-table none
--regulation-ponds-table none` only by those added fields (that
conversion is byte-identical to the one before the tables existed).
Toggle them at run time, without reconverting:

```bash
gtopt case.json --set model_options.use_water_travel_time=true
gtopt case.json --set model_options.regulation_ponds=cyclic
```

`--use-water-travel-time on` writes the first option into the JSON
instead; plexos2gtopt never turns it on by itself.

Seepage has no lag: the filtration waterways (`Filt_Inv`, `Filt_Laja`,
any `Filt_*` or map role `filtration`) never get a travel time, for every
reservoir (listed as `seepage_without_lag` in the summary).

A delayed link without a table value gets `initial_transit_flow` under
the steady-channel assumption (an empty channel at t = 0 is unphysical):
the declared first-block generation / production factor of a
run-of-river or projected turbine, 0 on a spill waterway, the fixed or
minimum flow of another waterway.  A storage turbine is left unset (its
flow is a decision; listed in the summary).  `--initial-transit-flow
none` keeps every channel empty.

**Projection (`--hydro-network plp-corrected`).**

* A run-of-river generator becomes a water turbine when its plant is in
  a chain of the network (PLP `ser_hid`, or a `topology_override.csv`
  series row), has a regulation pond, or is fed by a PLEXOS waterway:
  junction `<plant>`, inflow `pmax / real_pf` [m³/s], `Turbine` with the
  real production factor.  The projection changes the water path, not
  the capacity: the declared PLEXOS pmax / availability profile stays the
  cap (clipped at the nameplate) and gives `Turbine.capacity` [m³/s]; a
  plant with `pmax = 0` in every block has no capacity and passes its
  water on.  The inflow is **generation-derived** (the declared program),
  not a natural inflow.
* Chain U -> D: U's turbine and a spill waterway `<U>_ver_override` end
  at D, a projected plant or a PLEXOS junction.  A plant fed by a PLEXOS
  waterway (Cipreses / El Toro filtrations, Ralco ecological flow) is put
  on that waterway with no own inflow.  Insert rows on PLP canals that
  PLEXOS does not model are skipped.
* Inflows: a generation-derived series already holds what the plant
  turbines, so with `total` the water arriving from upstream
  (`max(own, arriving)` of each upstream plant) is always removed,
  clipped at 0; `day` keeps the plant's own daily shape
  (`D · (1 − U_day / D_day)`).  An override row with
  `subtract_inflow = false` (a partial offtake: Eyzaguirre, Los Morros)
  is routed and never subtracted; `apply = false` rows (Chacayes -> Coya,
  contradicted; Carilafquén -> Truful) are not applied.  A PLEXOS junction
  inflow (natural) uses the plp2gtopt share test.  Chains taken from PLP
  that the CEN-meter validation has not confirmed (Ancoa -> Roblería) are
  kept for PLP consistency and flagged `unverified` in the map and the
  report.
* The PLEXOS storages that are our ponds (Machicura, Polcura = Antuco,
  Angostura) stay ONE storage; their band takes the validated pond volume
  (owner decision: the narrower PLEXOS band is a proxy for irrigation
  rules PLEXOS does not model, which gtopt takes from the agreement
  constraints).  Both values are logged; `--storage-band plexos` keeps
  the PLEXOS band for comparison runs.  Never a pond on a PLEXOS embalse,
  never two storages on one junction (both raise).
* `<output_dir>/hydro_network_report.json` lists every projected plant,
  edge, inflow edit, storage band and skipped item.

### End-of-horizon future-cost cut

`Hydro_StoWaterValues.csv` is parsed into a `BoundaryCutSpec`:

* `FCF` row → the cut intercept ($);
* every other row → a reservoir water value ($/GWh).

The cut is written once, as `boundary_cuts.csv` — GTOpt's native cut
file (`scene,rhs,<reservoirs>` rows, coefficients = `-water_value`),
wired via the FutureCost element
(`system.future_cost_array[].cuts_file`), which every method reads.
The monolithic method registers the future-cost column α itself and
binds the cut as `α + Σ_r water_value_r · efin_r >= FCF`, α-rebased at
the reservoirs' terminal targets so the cost-to-go centres on ~0 at the
optimum.

Earlier converter versions also wrote the same hyperplane as an
`alpha_fcf` DecisionVariable plus an `FCF_future_cost` UserConstraint
(`terminal_value` family).  That second encoding double-counted the
cost-to-go and is no longer emitted; any `alpha_fcf` decision variable
carried by a stale case object is filtered out by the writer.

`--water-value-factor RES=F[,RES=F...]` (repeatable; `RES:F` is the
deprecated spelling) multiplies the cut coefficient of the named
reservoirs (unlisted ones keep 1.0): an economic change of the terminal
water value, not a numerical scale.

---

## 9. Loss model — adaptive piecewise-linear

`Line.loss_pwl_layout` and `loss_envelope` are emitted per-line by
`gtopt_writer._apply_dynamic_loss_layout`, driven by a single
budget knob `--loss-error-pct` (default `0.01` = 1%):

* The **cube-root rule** `K_i ∝ L_max,i^(1/3)` (with
  `L_max,i = R · fmax²`) allocates per-line segment count so the
  worst-case system-wide signed mean error stays within the budget.
* Per-line `K_i ∈ [2, --nseg-losses]` (ceiling defaults to 6 in
  adaptive mode, 4 in uniform mode).
* `--loss-pwl-layout dynamic` (default) gives heavy lines `midpoint`
  (negative bias secant chords, accuracy-first) and the rest
  `uniform` (positive-bias secant chords, presolve-eliminable, so
  cheaper to solve). The two bias directions cancel system-wide.
* `--loss-extend-overload` (default OFF) extends each soft-cap
  line's PWL envelope from `[0, tmax_normal]` to
  `[0, headroom × tmax_normal]`. The trade-off (4× worse PWL
  fidelity in the normal band vs. accuracy on a band the LP rarely
  reaches) is documented inline in `main.py` and remains OFF for
  routine runs.

Compared with an all-midpoint layout, the dynamic layout reduces the
number of loss segments, improves LP conditioning and tightens the
gap between the LP-internal and the analytic line losses.

A complementary line-cap policy ships out of the box:

* **EL=2 ("Always enforce")** → plain hard cap at the rating.
* **EL=1 ("Voltage enforce")** → automatic soft-cap pair
  `tmax_normal_* ← rated`, `tmax_* ← 3× rated`,
  `overload_penalty = soft_penalty_cost` ($/MWh). This is the
  `augment_el1_with_soft_caps` step at the end of `build_planning`;
  it's the LP's priced escape valve when PLEXOS itself dispatches a
  line above its stated rating.
* **EL=0 ("Never enforce")** → `--el0-lines enforced` (alias
  `strict`, the clean default) treats EL=0 like EL=2, a hard cap at the
  rating, with lines in `--lift-line-caps` given the soft band:
  congestion then shows as unserved energy at a known bus instead of a
  flow no limit restrains.  `--el0-lines unenforced` (part of
  `--legacy-profile cen`) mirrors PLEXOS, which never enforces an EL=0
  rating. The CEN
  bundles carry no line penalty or overload data (their Line
  properties are only Enforce Limits, Max/Min Flow, Max/Min Rating,
  Reactance, Resistance, Units and Units Out), so there is no soft
  limit to mirror. The cap is 10× the rating, there is no penalty,
  and the loss envelope stays at the rating. gtopt always bounds a
  flow column, so a flow at that cap is a DC-OPF artefact to
  inspect. Only `--no-lift-lines` still pins a line in this mode.
  The mode also covers the EL=1 lines that PLEXOS skips: EL=1 is
  enforced only when the line voltage (the larger node `Voltage` of
  its ends) reaches the Transmission `Constraint Voltage Threshold`
  (160 kV in the CEN PCP). On CEN PCP 2025-06-26 these are
  Capricornio110->LaNegra110, Tocopilla110->S-AA100 and
  Bocamina154->Coronel154. This is why PLEXOS carries 230–259 MW on
  Capricornio's 76 MW rating: the 110 kV line is EL=1 (EL=0 in the
  2021 bundles) below the threshold. Its rating has no scenario
  override; the `Lin_MaxRating.csv` Data File gives 76 MW over the
  static 137 MW Max Rating.
  The other opt-in: `--el0-lines extended`
  frees flow up to the rating, penalises it between the rating and a
  headroom multiple, and hard-caps it at that multiple. The mode
  used is recorded as `el0_lines` in the provenance sidecar.
* **`--lift-line-caps <names>`** (default
  `Capricornio110->LaNegra110`): demote a curated set of radial
  step-down corridors to EL=0 with a wider free band (4× rating)
  and 10× hard cap.
* **`--auto-lift-lines`** runs a DC OPF (pandapower or
  `gtopt --no-mip`) on the first (scenario, block) and patches
  `enforce_level = 0` onto every line whose unlifted-OPF flow
  exceeds rating by ≥ THRESHOLD. Useful when the lift list isn't
  curated for a new bundle.

  After a solve, `plexos2gtopt-line-lifts <case.json> <gtopt output>
  [--lifted FILE|NAMES [--lifted-key KEY]] --suggest` ranks the lines by
  the |reduced cost| of their flow column, reports utilisation, blocks at
  cap and soft-band overload energy, and prints a `--lift-line-caps` value
  (current list + binding candidates above `--min-dual`).

---

## 10. Validation — the post-conversion comparison

`_comparison.run_post_check(planning, case)` runs on every default
conversion (opt out with `--no-check`) and is the converter's
primary correctness gate. It prints four side-by-side tables and
returns the CRITICAL finding count as the exit code so CI can gate
on it.

### Table 1 — Conversion stats (per-class base stats)

Plp2gtopt-style baseline counters: buses, lines, generators (hydro
/ thermal / renewable / total), demands, batteries, fuels,
reservoirs, junctions, waterways, turbines, flows, reserve
zones/provisions, commitments, decision variables, plants, plus
the per-family UC counts.

### Table 2 — Element Comparison (PLEXOS vs GTOpt vs Δ)

For every emitted entity class, the parsed PLEXOS count, the
gtopt-JSON count (read back by
`gtopt_check_json._info.compute_counts` — the single authority — so
gtopt-side numbers stay honest), and the difference. The contract
is **Δ = 0** for every class except where the converter
intentionally drops or synthesises:

* Boundary state variables: PLEXOS water-value rows for non-bundle
  reservoirs (e.g. PILMAIQUEN) are excluded with a "discarded" note;
* Turbines: tied to per-`Storage` hydro generators that pass the
  pmax-positive filter;
* Junctions: pondage-demoted reservoirs + sink/ocean nodes.

### Table 3 — User Constraint families

Per-family table (PLEXOS-side count vs gtopt-emitted vs Δ, plus
inactive count) using the `uc_families.py` taxonomy. Converter-
synthesised families (`terminal_value`) are excluded from the Δ
total because they have no PLEXOS source. The conversion funnel
(`UserConstraintStats`) is also reported:

```
raw → empty_lhs_dropped → base_emitted → hydro_synthesized → plant_cap_synthesized
```

### Table 4 — Global Indicators

PLEXOS vs GTOpt aggregates: installed capacity (hydro / thermal /
renewable), peak/average/total demand, total energy, total water
(hm³), reservoir storage (Σ), initial volume, FCF intercept,
reserve requirement (up/dn), gen-cost statistics (avg/min/max).

### Table 5 — Drop funnel + Input-file ledger

For every raw PLEXOS class the converter drops or demotes
(`Storage` → Reservoir vs Junction, `Generator` with pmax=0,
`Line` with EL=0/1/2 split, …), the funnel shows how many
instances landed in each bucket so the comparison can attribute
every gap to a reason. The input-file ledger lists every CSV the
converter is expected to read with the indicator it drives — a
zero in the linked indicator flags an unread file.

### Table 6 — JSON structural validation

`gtopt_check_json._checks.run_all_checks` runs the GTOpt JSON
validator over the produced planning: schema sanity, dangling-
reference detection, every emitted UC term resolvable through
`add_ampl_variable`, every Junction/Waterway endpoint present,
etc. Findings are split into CRITICAL / WARNING / NOTE; the
process exit code is the CRITICAL count.

### Strict UserConstraint resolution

By default any UC term that references an element name not in the
emitted-name set raises `UnresolvedConstraintReferenceError` with
the **full list** of offending references + closest-match hints —
the converter refuses to ship a JSON with dangling refs (matches
GTOpt's strict JSON parser). `--lax-uc-refs` downgrades this to a
warning + silent per-term drop for diagnostic / iterative parser
work.

A few term families are instead dropped because they are **provably
zero** in PLEXOS (shadow lines with `Lin_Units = 0`, fully-offline
generators, zone-less generator provisions, …).  One of them concerns
battery reserve terms: PLEXOS creates a battery reserve-provision
variable only for each `Reserve → Battery` membership, so a battery
`Raise` / `Lower` / `Regulation Raise` / `Regulation Lower` /
`Reserve Provision Coefficient` term on a battery that is **not a
member of any reserve the term can target** multiplies an
identically-zero quantity.  Such terms are dropped and listed in one
`WARNING` (`N Battery reserve term(s) dropped as identically zero …`,
also counted in the `battery_zero_provision_terms` UC statistic).  A
battery `Reserve Units Coefficient` in the same constraint is dropped
with it (the battery has no units providing that reserve).  The
targeted reserves are:

| Battery coefficient kind | Targeted reserves |
|---|---|
| `Regulation Raise/Lower`, generic `Reserve Provision` | `<CPF\|CSF>_<RS\|LW>_BESS` (type from the constraint name, direction from the kind or name) |
| `Raise` / `Lower` | member reserves of that direction whose PLEXOS `Type` is not Regulation (3/4) |

If the battery **is** a member of a targeted reserve but its
zone-suffixed provision was not emitted, the strict hard-fail above
still applies.  Recent CEN PCP bundles (2026-07 onward) hit this on
`Gx_SSCC_Jadresic`, `SD_*_Kallpa_Taltal`, `*_Gx_Cochrane1_Arenales`,
`SD_*_Gx_BESS_Sol_De_Los_Andes` and the `CSF_*_MIN_BAT_ANDES_4_FV`
rows.  Separately, any `<Class> → Constraint` coefficient kind
present in the bundle that the converter does not map is reported in
a `WARNING` rather than ignored without trace.

---

## 11. End-to-end example: CEN PCP 2026-04-22 weekly

This is the canonical reference bundle. The complete pipeline:

```bash
# 1. Convert (default == PLEXOS-native 111-block layout, MIP commitments,
#              auto soft EL=1 caps, default --loss-pwl-layout dynamic):
plexos2gtopt \
  -i $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/PLEXOS20260422.zip \
  -o gtopt_PLEXOS20260422

# 2. Solve the MIP, write full Parquet output stream:
gtopt gtopt_PLEXOS20260422/PLEXOS20260422.json \
  --solver highs --output-dir gtopt_PLEXOS20260422/output

# 3. Compare against the PLEXOS reference solution
#    (auto-discovers RES{date}.zip[.xz] sibling):
plexos2gtopt --compare gtopt_PLEXOS20260422/PLEXOS20260422.json \
  $GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/PLEXOS20260422.zip
```

### What the converter produces (observed)

The conversion of CEN PCP weekly 2026-04-22 emits (from the post-
conversion comparison and the resulting JSON):

| GTOpt array | Count |
|---|---:|
| `bus_array` | 247 |
| `generator_array` | 1 732 |
| `line_array` | 317 |
| `demand_array` | 127 |
| `battery_array` | 36 |
| `fuel_array` | 221 (incl. virtual unit-price fuel when needed) |
| `reservoir_array` | 12 (52 → 12 after pondage demotion) |
| `junction_array` | 32 |
| `waterway_array` | 16 (51 → 16 after Vert collapse + turbine built-in) |
| `turbine_array` | 35 |
| `flow_array` | 16 |
| `reserve_zone_array` | 12 |
| `reserve_provision_array` | 393 |
| `commitment_array` | 1 578 (thermal + auto-promoted hydro min/max) |
| `decision_variable_array` | 44 (observed before `alpha_fcf` was dropped; see §8) |
| `user_constraint_array` | 6 (per-block-RHS only) |
| `user_constraint_files` | 8 (`uc_<family>.pampl`) |
| `future_cost_array` | 1 (`cuts_file = boundary_cuts.csv`: 1 cut, 8 reservoir slopes) |

### Simulation block

```
block_array : 168 blocks (under --horizon-mode hourly)
              or 111 blocks (default --horizon-mode plexos, t_phase_3 layout)
stage_array : 1 (chronological)
scenario_array : 1
```

### MIP vs LP-relax

| Mode | Variables | Rows | Status | Obj (unscaled) |
|---|---:|---:|---|---:|
| Default LP (Ruiz scaling, default loss layout) | 695 711 | 497 230 | optimal | 23.618 M (scaled obj × `scale_objective` 1000) |
| LP-relax (`--lp-relax`, equilibration=ruiz, K=8 loss, full UC set) | 790 616 | 497 230 | optimal | 22.754 M |
| MIP (default since 2026-05-23, no `--lp-relax`) | ~790 k | ~497 k | optimal | within ~1% MIPGap |

The MIP-vs-LP-relax gap is intentionally small because the same
soft slacks make the LP-relax already feasible; what MIP recovers
is the cycling / startup cost that the LP-relaxed commitment
misses. Empirically, dropping the LP-relax
closed ~7 pp of the PLEXOS-vs-gtopt dispatch-cost gap on CEN PCP,
moving `NUEVA_RENCA-TG+TV_GN_A` from 19 GWh/week (LP) to 33
GWh/week (MIP, vs PLEXOS 40 GWh/week).

### Step-3 (`compare_with_plexos`) comparison surface

`scripts/plexos2gtopt/compare_with_plexos.py` is the heavier
side-by-side comparator (it reads back both the PLEXOS `.accdb`
solution and the GTOpt Parquet output). Its rendered tables
include:

* **Solution totals** — block count, hours covered, consumer
  demand [MWh], BESS charge / discharge / round-trip loss,
  line losses (analytic vs LP-internal vs bus-residual),
  generation [MWh], unserved [MWh], operational \$ broken into
  dispatch + start/shutdown cost.
* **Per-unit SRMC** vs PLEXOS pid-137 (per-unit short-run
  marginal cost weighted by dispatch).
* **Per-bus LMP** vs PLEXOS price.
* **Per-line** flow / loss / utilisation diffs.
* **Per-technology generation** (`_classify_tech` + PLEXOS category map).
* **Reservoir volumes** start / end / per-block.
* **Battery operation** (charge / discharge / round trip).
* **Commitment** comparison (units started / shutdown / on, per unit).
* **UserConstraint drilldown** — per-family penalty totals + per-
  block breakdowns for diagnosing which UCs the LP paid to violate.

A typical PCP weekly run prints all of these as Rich tables; the
single-line summary "PLEXOS objective \$X vs GTOpt \$Y; Δ \$Z (Δ%)"
is the at-a-glance gate.

The per-stream, per-element part sits on the generic run comparison of
[`gtopt_compare_runs`](gtopt_compare_runs.md): the battery and reservoir
water-value tables read the gtopt output through its reader, and
`--run-diff` imports the PLEXOS solution into gtopt's output layout
(the same importer as `plexos2gtopt --results`) and prints the full
`gtopt_compare_runs` report — every stream, top differing elements,
elements found on one side only.  `--run-diff-dir DIR` keeps the
imported run in `DIR/plexos` and writes the CSV tables and
`report.json` to `DIR`.

---

## 12. CLI reference (canonical knobs)

The complete list lives in `scripts/plexos2gtopt/main.py`; the
following groups together the operationally important knobs.

### Conversion mode

```
plexos2gtopt INPUT [-o OUT] [-l LOG_LEVEL]
plexos2gtopt --info  INPUT
plexos2gtopt --validate INPUT
plexos2gtopt --compare GTOPT_JSON INPUT
```

### Clean default vs `--legacy-profile cen`

The default conversion is the clean gtopt formulation; it produces no
artificial negative prices: an exogenous CPF load term
(`--reserve-load-term exogenous`), inertia from commitment
(`--reserve-inertia-term commitment`), the native BESS reserve
(`--bess-reserve native`), enforced line ratings (`--el0-lines
enforced`, unserved energy visible), hard reserves written as `>=`
(VoRS switches and surplus slacks dropped), free renewable curtailment,
and the `loss_thermal_cost` guard.

`--legacy-profile cen` replicates CEN's PLEXOS PCP model, quirks
included.  It is a diagnostic step to explain the operator's published
prices, not a production setting.  It applies:

| Toggle | `cen` value | Effect |
|---|---|---|
| `--reserve-load-term` | `endogenous` | `D = Generation_SEN` as an LP column: every MWh earns `Σ β·μ` (PLEXOS negative LMPs) |
| `--reserve-inertia-term` | `endogenous` | inertia from the dispatch-based provisions (`Inertia_SEN`) |
| `--reserve-requirement-cost` | `plexos` | the 10 $/MW of the CPF `*_Requirement` variables |
| `--reserve-contingency-cost` | `plexos` | the cost of `MaxLoad_SEN` (1000 \$/MW) / `MaxInjection_SEN` (0.01 \$/MW) |
| `--bess-reserve` | `uc` | BESS SSCC rows as PLEXOS user constraints |
| `--el0-lines` | `unenforced` | EL=0 / below-threshold ratings never enforced |
| `cf_comp_equality` (internal) | on | `BAT_*_CF_GEN_COMP` / `CF_LOAD_COMP` with Sense unset read as `=` |
| `reserve_surplus_equality` (internal) | on | Sense-0 reserve balances kept as equalities with the priced `− Slack` surplus |
| `--no-plp-embalses` | on | no PLP `embalses.csv` cross-reference patch |
| `--renewable-floors` | `plexos` | Min Stable Level and Commit=+1 floors kept on solar, wind and run-of-river units |
| `--battery-self-discharge` | `plexos` | batteries without a PLEXOS rate are lossless |
| `--bess-energy-usage` | `file` | expected deployment of the battery reserves (acts only with `--bess-reserve native`) |
| `--fuel-day-limits` | `constraints` | daily fuel caps as user constraints; `Diesel_OffTakeDay` holds 1/24 of the cap in every hour |
| `--reserve-provision-cost` | `ceiling` | provision priced at the RE 636 offer ceiling (what PCP charges a non-offerer) |
| `--reserve-pricing` | `cen` | CEN expected-activation pricing of the provisions (see below) |

`--renewable-floors free` (the clean default) removes the PLEXOS Min
Stable Level (`Commitment.pmin`) and forced-ON (`Gen_Commit` = +1)
periods from solar, wind and run-of-river commitments (hydro with no
turbine on a reservoir with storage).  Forced-OFF periods, the status
column and every other UC datum stay.  CEN ships a Min Stable Level on
renewable units with `Commit = -1` (free) and no Fixed Load, for example
`TAMARICO_FV` at 5.17 MW, clamped to its first positive rating.  Once
pinned on, such a floor forces injection at a negative-price bus.  On
PCP 2025-06-26 the clean default frees 57 floors (36 run-of-river,
8 solar, 13 wind) and 667 forced-ON profiles.  Storage hydro and
units with a start-up, shut-down or no-load cost are untouched, and so
is concentrated solar (`*_CS`, a steam turbine on a heat store).  The
provenance sidecar lists the freed units under `renewable_floors`.

An individual flag typed on the command line wins over the profile
(`--legacy-profile cen --el0-lines enforced` keeps the ratings).  The
log says `--legacy-profile cen: applying ...`, and the provenance
sidecar records `legacy_profile: {profile, toggles}` with the toggles the
profile actually applied.  `--plexos-legacy` is a deprecated alias of
`--legacy-profile cen` (it logs a deprecation warning); plp2gtopt shares
the flag (`--plp-legacy` is its alias).

### Reserve pricing: `--reserve-pricing {availability,cen}`

| Option | Default | Effect |
|---|---|---|
| `--reserve-pricing` | `availability` | How a `ReserveProvision` cost enters the dispatch: `availability` (clean) or `cen` (`--legacy-profile cen`) |
| `--reserve-cen-charge-cost` | `0` | `CC` of the `cen` mode: next-day charging cost of storage providers [USD/MWh] |

The offer term itself comes from `--reserve-provision-cost`
(`physical` / `ceiling` / `zero`) and `--reserve-offers`; the pricing
mode decides what is added to it.

**`availability` (default; the general convention).**  The provision
cost is the unit's availability cost per MW·h held, the same for up
and down reserve and never negative.  No expected-activation term is
added: activated reserve energy has roughly zero mean and is already
part of the demand, settled at the energy price, so charging it again
would count it twice.  The opportunity cost of holding capacity is not
an adder either; the co-optimisation finds it through the headroom
rows, minimum loads and commitment.  This is the capacity-product
convention of PJM, CAISO and MISO regulation and spinning reserves,
of the EU FCR / aFRR capacity markets and of the energy-reserve dispatch
of Arroyo and Galiana.  Planning and SDDP studies, which have no offers
and look for an efficient operation, should use it with the physical
(wear) cost by technology; other converters follow the same convention
([converter options](converter-options-convention.md)).

**`cen` (operator-specific, reproduces CEN PCP).**  The formulation of
CEN minute GM-DPRO Nº05-2026, §6–7
([PDF](https://www.coordinador.cl/wp-content/uploads/2026/06/Minuta_GM-DPRO_No05-2026_Modelacion_y_Asignacion_de_SSCC_CF-ISSCC2026.pdf)),
per MW·h of reserve and per hour:

```text
CP+ = Offer+ + (CPU + CV + CC) · γ+
CP- = (PCO - CV + CC + Offer-) · γ-          (no separate down availability)
```

| Term | Source in the PLEXOS bundle |
|---|---|
| `γ` | `Activation_Factors.csv`, hourly per service (CPF/CSF/CTF, `_RS` up / `_LW` down) [p.u.]; BESS zones: `SSCC_Activation_BESS.csv` [%] ÷ 100; off-line CTF+: 1; a missing CPF factor: 0.5 (minute §7.1), other services: 0 |
| `CV` | the unit's variable cost `gcost + heat_rate · fuel price` [USD/MWh]; for the minute's Table 3 plants (Ralco, Pangue, Angostura, Canutillar, Cipreses, Colbún, El Toro, Antuco, Pehuenche, Rapel) the opportunity cost `CO` of the reference reservoir: `Hydro_StoWaterValues.csv` [USD/CMD] ÷ (24 · production factor of the reference plant, `Hydro_EfficiencyIncr.csv`) |
| `PCO` | Table 2 only: Isla 1.365, Curillinque 1.208, Loma Alta 1.065 × `CO` Cipreses; Rucúe 1.289, Quilleco 1.072, Laja I 1.017 × `CO` El Toro |
| `CPU` | start cost / maximum off-line CTF margin [USD/MW], only on the off-line CTF+ provisions (`--ctf-offline native`) |
| `CC` | `--reserve-cen-charge-cost` on BESS providers (the next-day charging schedule is not in the bundle) |
| `Offer` | the `urcost` / `drcost` already written by `--reserve-provision-cost` / `--reserve-offers` (the published bundle has no `Bid_Price*` offers: use `ceiling`) |

The down cost of a thermal unit is negative (−CV·γ−, an expected fuel
saving): it pays the dispatch to keep the unit above its minimum load at
night.  Such provisions are written with `allow_negative_cost: true`
and a finite `drmax` / `urmax` (the CFdata capability, else the
generator's `pmax`); without a capability bound the negative part is
dropped.  The converter logs a WARNING with the number of provisions and
block costs below zero and the most negative value, and gtopt repeats
it loudly at validation, after the build and at the end of the run.  An off-line provision has no down side.  The per-hour costs
are written as `[[...]]` block schedules; the provenance sidecar records
`reserve_pricing` (CO / PCO values, counts, missing factors).

### Source profile: `--source-profile {auto,cen,none}`

Three ways to convert a bundle:

| Mode | How to ask for it | What you get | Use it for |
|---|---|---|---|
| Clean generic | `--source-profile none` (and the default on a non-CEN bundle) | The clean gtopt formulation with generic PLEXOS semantics; no operator-specific corrections | Any PLEXOS database (AEMO, SEM, test systems), or to see what a CEN bundle gives without the CEN corrections |
| Clean + CEN corrections | Default on a CEN bundle (`auto` detects it), or `--source-profile cen` | The clean formulation plus the corrections that only make sense for CEN PCP bundles (table below) | Studies and production runs on CEN PCP data |
| PLEXOS-faithful | `--legacy-profile cen` (alias `--plexos-legacy`) | CEN's PLEXOS model with its quirks, minimum changes; no CEN corrections | Reconciling with the prices the CEN publishes; diagnostics |

`auto` (the default) resolves in this order: `--legacy-profile` active
-> `none`; `--operator none` / `--operator cen` -> that choice; a
`gtopt2plexos` export (it carries `gtopt2plexos.json`; it uses the CEN
layout but holds a gtopt case) -> `none`; CEN detected on the input ->
`cen`; else `none`.  CEN is detected when the MasterDataSet XML is the
CEN database `DBSEN_PRGDIARIO.xml` (bare, in the input directory or zip,
or implied by the CEN archive names `DATOS<date>.zip[.xz]` /
`PLEXOS<date>.zip`), or when the PLEXOS Model is a `PRGdia_*` model
(`--plexos-model`, or a Model object in a bare XML).  One INFO line
states the outcome and the evidence, e.g. `source profile: cen
(detected: DBSEN_PRGDIARIO.xml in bundle)` or `source profile: none
(overridden by --legacy-profile cen)`, followed by the options the
profile set.

The profile only sets defaults of existing options.  A flag typed on the
command line wins (`--el0-lines enforced` keeps the hard caps under
`cen`), and every correction stays available on its own through its
option.  `--legacy-profile cen` wins over the profile; asking for both
`--source-profile cen` and `--legacy-profile cen` is an error, since one
corrects the operator's model and the other reproduces it.  The
provenance sidecar records `source_profile: {requested, profile, reason,
applied, kept_explicit, line_lifts}`.

| Option | `cen` default | Generic default | Why |
|---|---|---|---|
| `--el0-lines` | `extended` | `enforced` | Lines PLEXOS never enforces (`Enforce Limits` = 0 in the XML) get a soft cap, free up to the rating: the operator expands them outside the model.  Hard caps there produced false negative prices at radial buses.  This XML rule is the primary line correction. |
| `--lift-line-caps` | the shipped CEN line-lift table | the shipped curated list | Secondary, explicit list of the lines PLEXOS runs above their rating (see below). |
| `--line-losses-mode` | `tangent_signed_flow` | `tangent_signed_flow` | Signed-flow losses: one flow column per line and block, no phantom bidirectional flow and no non-physical losses at zero or negative prices.  Pinned so the profile keeps it if the generic default changes.  `--line-losses-mode piecewise` restores the per-direction PWL family of the PCP runs (the `cen` default before 2026-12). |
| `--line-losses-pwl` | `mean_value` | `tangent` | Shape of the signed-flow loss rows: least-squares pieces of `c·f²`, with quadratic nodes (`--line-losses-secant-nodes`, narrow pieces near zero flow): the P2L layout.  On a weekly network UC: aggregate loss error −0.06 %, against +11.5 % with `centered`.  Same rows as `secant`.  Written only under `tangent_signed_flow`. |
| `--plexos-reserve-ucs` | `drop` | `auto` | Drops the PLEXOS reserve user constraints (the `reserve` family, found by `--plexos-reserve-classification structural`) and, with `--plexos-prune-orphan-dv`, the decision variables only they used; gtopt's native reserves carry the requirements.  The native model's own `<zone>_RequirementCost` links stay.  On a CEN bundle `auto` gives the same result; `drop` pins it. |
| `--min-stable-level` | `carry` | `csv` | The PCP drops most minimum outputs of `Gen_MinStableLevel.csv` to 0 / 0.01 MW from day 3 on (762 units in the week of 2026-05-25), so a unit ON at 0.01 MW could offer its whole range as reserve.  `carry`: a unit whose minimum is zero during a whole day keeps the hourly minimums of its last day with one; a day with any minimum of its own stays as it is.  `csv` keeps the file, as the PCP runs it. |
| `--reserve-model` | `native` | `native` | Reserve requirements as hard native `ReserveZone`s (pinned so the profile keeps them if the generic default changes). |
| `--bess-reserve` | `native` | `native` | BESS reserve rows as native `Battery` reserve fields (pinned likewise). |
| `--reserves` | `keep` | `keep` | Set only by a converter version that has the option.  `off` is a diagnostic that removes the reserves; typed with the cen profile it is honoured with a loud warning. |

Under `cen` the PLEXOS reserve rows always go and gtopt's native
reserves always stay: the CPF regressions become `ReserveZone`
requirement planes and the CSF / CTF rows fixed-requirement zones.  An
explicit flag that undoes this (`--reserves off`, `--reserve-model uc`
or `--plexos-reserve-ucs keep`) is honoured with a warning, which the
provenance also records.  A `--pampl-uc-off` list composes with the
reserve drop and is not warned about.

**Line-lift table.**  `scripts/plexos2gtopt/data/cen_line_lifts.json`
lists the lines whose PLEXOS solution flow exceeds the published rating
in CEN PCP bundles.  It is derived only from the PCP model bases (input
database and PLEXOS solution) that the CEN publishes on its Programa de
Operación portal,
<https://programa.coordinador.cl/operacion/pcp/bases-modelo>; the file
lists the source files, the dates it covers and the derivation.  It has
`common` (over-rated on every catalogued day), `union` (on at least one
day) and `per_case` (`{date: [line, ...]}`) lists.  Under `cen` the
converter lifts the list of the bundle date (from `DATOS<date>` /
`PLEXOS<date>`), or `common` when that date has none.
`--plexos-line-lifts-key {case,common,union}` picks the list,
`--plexos-line-lifts FILE` reads another table of the same shape (under
any profile), and `--plexos-line-lifts none` disables it.  An explicit
`--lift-line-caps` wins over the table.

### Horizon

| Flag | Default | Effect |
|---|---|---|
| `--horizon-mode {plexos,hourly}` | `plexos` | `plexos` reproduces the PLEXOS-solved `t_phase_3` 111-block layout (needs `RES<date>.zip`); `hourly` emits `--horizon-days × 24` uniform blocks. |
| `--horizon-days N` (1..7) | inferred from `Horizon` name (`*_7d` → 7) | Number of consecutive days. |
| `--horizon-end-targets {auto,plexos,eini,free}` | `auto` | End-of-day-N storage targets on a cut horizon (`auto` = `plexos` when the RES solution exists, else `eini`).  See §5. |
| `--horizon-boundary-cut {auto,keep,drop}` | `auto` | FCF cut on a cut horizon (`auto`: drop with pinned targets). |
| `--horizon-constraint-rules FAMILY=RULE,...` | prorate / keep | Multi-day families `fuel_max_offtake`, `fuel_min_offtake`, `period_rhs`, `day_indexed`. |
| `--horizon-pin-lng-tanks` | off | Pin LNG tanks too. |
| `--plexos-solution-accdb PATH` | auto-discovered | Override of the .accdb path (block layout + optional table cache). |
| `--block-layout CSV-OR-SPEC` | unset | User-defined layout for `plexos` mode when no .accdb is available. CSV (`duration` column) or inline `{uid:dur,…}` / `d1,d2,…`. |

### General PLEXOS databases (one Model of a multi-model XML)

A general PLEXOS database (for example the public SEM PLEXOS Forecast
Model 2024-2032 of the SEM Committee) holds several Models whose data
rows depend on Scenarios, dates, timeslice patterns (`M04-09`,
`H18-20`, `!H18-19`), Variables and Data Files.  `--plexos-model`
resolves one Model for one horizon (`plexos_model.py`) into a
CEN-style bundle (static XML plus `Nod_Load`, `Gen_Rating`,
`Gen_HeatRate`, `Fuel_Price`, `Gen_StartCost`, `Lin_*Rating`,
`Lin_Units`, `BESS_IniValue` CSVs) before the normal extraction.

| Flag | Default | Effect |
|---|---|---|
| `--plexos-model NAME` | unset | Model to materialise (its Scenarios are the active ones). |
| `--plexos-start-date YYYY-MM-DD` | Horizon `Date From` | First day; the horizon length is `--horizon-days`. |
| `--plexos-sample N` | `1` | Data File column (stochastic sample) used for Variables. |
| `--plexos-data-dir DIR` | input dir | Where the Data File CSVs are searched (repeatable; recursive, case-insensitive, `.xz` accepted). |
| `--plexos-period-rhs {prorate,drop}` | `prorate` | Constraints with an `RHS Week` / `RHS Month` / `RHS Year` budget: one row summing the LHS over the horizon with the RHS pro-rated (`RHS × horizon h / period h`), or not converted. |
| `--plexos-rhs-period-resolution {plexos,legacy}` | `plexos` | Scenario / Data File tags of Constraint `RHS Day` / `Hour` / `Custom` / `Week` / `Month` / `Year` rows: rows tagged only with Scenarios outside the Model are dropped; a Data-File-tagged row takes the constraint's value from the file (`NAME` = constraint), and with no row in the file that RHS is not formulated (as PLEXOS; warning).  `legacy` uses every row's static value. |
| `--plexos-row-resolution {plexos,legacy}` | `plexos` | How `t_data` rows are resolved for static properties, bands, constraint coefficients / Sense / RHS / Penalty Price, `Unit Commitment Optimality`, `Include in ST Schedule` and `Commit` (see [PLEXOS row resolution](#plexos-row-resolution)).  General PLEXOS semantics, the default for every source.  `legacy` reproduces the pre-fix picks (lowest `data_id`, tag-blind coefficients, any tag read as a Scenario). |
| `--plexos-drop-empty-uc` / `--no-plexos-drop-empty-uc` | on | Constraints with no element term left on the LHS (constant stubs such as `0 <= 0`: inactive / no-limit rows, a gas max-op with nothing linked) are not written; gtopt rejects constant rows.  One warning per dropped row (name + reason); a row infeasible as a constant (`0 >= 5`) is reported as an error, its limits unchanged.  The count is in the conversion funnel and `dropped_empty_user_constraints` in the provenance.  `--no-plexos-drop-empty-uc` keeps the old emission. |
| `--pricing-nodes` / `--no-pricing-nodes` | on | CEN pricing-node metadata (no LP effect, [input data §3.0b](../input-data.md#30b-pricing-nodes-optional)): `pricing_node_key` (BARRA_TRANSF) on the buses of `gtopt_shared/data/cen_pricing_nodes.csv`, `pricing_node: false` on its auxiliary / fictitious / collector buses; every other bus stays a pricing node by default.  A case with under half of its buses in the map is left untouched |
| `--pricing-node-map CSV` | — | pricing-node map instead of the bundled one (columns `model_bus`, `pricing_node_key`, `status`; `#` comment lines allowed) |

Conversion rules: active-scenario rows override base rows at the
same hour; among dated rows the latest `Date From` wins; fuel prices
include the emission price times the fuel's production rate;
generator ratings are `Max Capacity` (times `Rating Factor`, capped by
`Rating` / `Outage Rating`) times `Units - Units Out`; a single-node
region's `Fixed Load` is added to the node load; an energy-model
pumped-storage plant (head/tail Storage in GWh plus generators with
`Pump Load`) becomes one Battery; region `DSP Bid Quantity` / `Price`
bands become price-bid generators; banded `Load Point` / `Heat Rate
Incr` become `heat_rate_segments`; batteries are scaled by `Units`
(zero units: dropped).  User constraints without a positive `Penalty
Price` stay hard (PLEXOS semantics; the CEN soft tiers of
[§7](#soft-penalty-policy) are not applied).  Properties that vary in
the horizon but have no schedule are frozen at the start value, and
every property with active data that is not converted is listed in
the log and in `<stem>.plexos_model.json`.

Constraint right-hand sides by period (any PLEXOS database, not only
`--plexos-model`):

| PLEXOS property | gtopt UserConstraint |
|---|---|
| `RHS` / `RHS Hour` | one row per block (`RHS Hour`: hourly blocks; a longer block bounds its average) |
| `RHS Day` | `daily_sum` row per day; generation terms Δt-weighted with the GWh RHS × 1000 (MWh), start/shutdown counts unweighted, `Hours of Operation` / status terms Δt-weighted in hours |
| `RHS Week` / `RHS Month` / `RHS Year` | one `scope: "stage"` row `sum{b in stage} dur[b] * … <op> RHS × horizon h / period h` (exact when the horizon is the period; a pro-rata **approximation** otherwise, flagged in the row `description`); generation / flow / battery terms in MWh (GWh RHS × 1000), status in hours, start/shutdown counts unweighted; `--plexos-period-rhs drop` skips them |

`Hours of Operation Coefficient` maps to `commitment("uc_<gen>").status`
(the hours the unit is on), e.g. the SEM yearly running-hours limits
(`KGT1 ≤ 500 h/year` becomes `Σ_week status·Δt ≤ 500 × 168 / 8760 =
9.59 h` on a one-week case).  PLEXOS labels the period RHS "(000)", but
for hours terms the converter reads it as **plain hours** (a deliberate
deviation: 500 × 1000 running hours a year is physically impossible, so
the SEM data are hours).  Generation / flow / fuel / emission terms keep
the "(000)" scaling.  Emission→Fuel `Production Rate` is read
in kg per fuel unit and written to `Fuel.emission_factors` in t per
fuel unit.

### PLEXOS row resolution

A PLEXOS property can carry several `t_data` rows for one object
(membership): a base value, Scenario-tagged variants, dated overrides,
one row per band.  `--plexos-row-resolution plexos` (default) resolves
them as PLEXOS does, in one place (`PlexosDb.resolve_rows`):

1. **Band**: each band is resolved on its own (`static_property` reads
   band 1).
2. **Scenario tags**: a row tagged only with Scenarios that are not in
   the run Model (the Model's `Scenarios` collection) does not exist.  A
   row tagged with an active Scenario **replaces** the base rows where
   both apply.
3. **Data File / Variable tags** say where the value comes from; they
   never deactivate a row (the RHS-period Data File values are read by
   `--plexos-rhs-period-resolution`).
4. **Dates**: a dated row applies only while the time lies in
   `[Date From, Date To]` (a midnight `Date To` covers that whole day);
   a dated row beats an undated one and the latest `Date From` wins.
   Ties go to the lowest `data_id`.

Static properties are evaluated at the horizon start; when nothing
applies the property default is used (e.g. a ramp limit defined only
under an inactive Scenario).  A dated override covering only part of
the horizon becomes an hourly schedule where gtopt has one (battery
`Capacity` -> `emax`); battery `Max Cycles Day` is one scalar in gtopt,
so a varying value uses its largest daily value (warning).  An
active-Scenario static `Commit` row overrides the `Commit` Data File
series on the hours it applies.  Constraint RHS and coefficients keep
the converter's fallback to an expired / undated row when nothing is in
force at the horizon start.  Each kind of tie or fallback (live rows
that tie, `±1e30` sentinels read as the default, expired-window
fallbacks, properties with no applicable row) is reported in one
warning at the end of the conversion.

### User constraints (PAMPL emission)

| Flag | Default | Effect |
|---|---|---|
| `--uc-emit {pampl,inline}` | `pampl` | Modular `uc_<family>.pampl` files (default) vs inline `user_constraint_array`. |
| `--pampl-uc-mode {hard,soft,off}` | `hard` | Keep PLEXOS penalties (`hard`), force a slack on every row (`soft`), drop UCs entirely (`off`). |
| `--default-uc-penalty F` | unset | Fallback penalty for PLEXOS rows without `Penalty Price`. |
| `--soft-unpenalised-constraints PENALTY` | unset (HARD) | PLEXOS constraints with no `Penalty Price` (absent or `-1`) are HARD, as in PLEXOS. Opt-in: re-soften the rows the old CEN ladder softened (operational floors, mixed line+commitment rows, reserve aggregates, `Gas_MaxOpDay`) at `PENALTY`. Rows with a `Penalty Price` keep it. Recorded in provenance. |
| `--pampl-uc-only FAM1,FAM2,…` | unset | Emit ONLY these families. |
| `--pampl-uc-off FAM1,FAM2,…` | unset | Drop these families (leave-one-out diagnostic). |
| `--lax-uc-refs` | OFF | Downgrade unresolved-ref errors to warnings + silent drop. |
| `--plexos-reserve-classification {structural,legacy}` | `structural` | Reserve family also by PLEXOS coefficient structure (battery reserve rows, Reserve Units linking rows); `legacy` = names only (§7). |
| `--[no-]plexos-prune-orphan-dv` | on | Remove the decision variables only the user constraints dropped by `--pampl-uc-mode/-only/-off` referenced. |
| `--prohibited-zones {all,model,off}` | `all` | PLEXOS Generator `Rough Running Point` / `Rough Running Range` (per band) → `Commitment.prohibited_zones` `{lower: point, upper: point + range}` [MW]; a unit with zones always gets a Commitment.  `all`: every zone whatever its Scenario tag (the zones are physical; the CEN bundles tag them `ForbiddenZonesActivation` / `Escenario_Desactivador`, which `PRGdia_Full_Definitivo` does not always activate); `model`: only the zones the run Model's Scenarios activate, as PLEXOS (`--legacy-profile cen`); `off`: none.  CEN PCP: ANTUCO_U1 60.4 + 19.5 MW, ANTUCO_U2 60.4 + 9.5 MW, PANGUE_U1/U2 21 + 59 MW. |
| `--line-group-limits {flowgate,uc}` | `flowgate` | Hard user constraints on the flows of two or more lines and nothing else (`Σ c·line.flow <= R`). `flowgate`: native [flowgates](../elements/network.md#flowgate-flowgate_array); rows on the same lines with the same coefficients or all signs changed (`X` / `X_neg`) become one element with `min_flow` and `max_flow` [MW], an hourly RHS becomes a schedule; limits that the line ratings already keep are dropped and the "no limit" hours come down to what the lines can carry (unless `--auxiliary-ucs keep`). Same optimum; the provenance file lists them (`native_user_constraints.line_groups_to_flowgates`). `uc`: kept as user constraints. Always kept: soft rows, equalities, rows with a commitment, reserve or generation term, and always-on N-1 rows that `--plexos-sd-limits` may replace |
| `--auxiliary-ucs {eliminate,keep}` | `eliminate` | PLEXOS helper variables and guard rows of the user constraints. `eliminate`: cost-free decision variables used only by hard rows are projected out (`C >= p_u + L`, `L + C <= 400` becomes `p_u + 2 L <= 400`), rows that the ratings and bounds already satisfy are dropped, and the "no limit" hours (10000 / 100000) of an hourly RHS come down to the row's own size. The optimum does not change; the provenance file (`native_user_constraints`) lists every change. `keep`: written as in PLEXOS (set by `--legacy-profile cen`) |
| `--plexos-native-ucs {all,ramps,none}` | `all` | PLEXOS user constraints written as fields of the elements. `all`: also the hard rows that one field states exactly. `status = 0` in every block: the generator gets `pmax` 0 MW and no commitment (`Commitment.fixed_status = 0` when it starts the horizon on); `startup <= 0` in every block: `Commitment.max_starts = 0`; `Σ status <= 1`: `Plant.uniq_mutex` (needs a gtopt with the `Plant` lookup by name, after 1.5.1); `Σ generation <= R` with one value: `Plant.pmax`; `± flow <= R` on one line: `Line.security_limit_*`, or a one-line [flowgate](../elements/network.md#flowgate-flowgate_array) when N-1 checks the line at its normal rating (the flowgate limits the flow without outages only; with `--line-group-limits uc` the row stays); `-status(machine) + Σ status(configurations) = 0`: the machine becomes a commitment without generator (`Commitment.status_sum`), and its fictitious generator (at most 0.01 MW, no cost) goes when no other active row reads its output; `Σ` of statuses, starts and stops that cannot exceed its limit: dropped. The optimum does not change. The provenance file (`native_user_constraints`) lists the rows replaced (`exact_to_native`) and the rows of these shapes that stay, with the reason (`native_shape_kept`). `ramps`: only ramps and battery charge sources, and the caps that never bind go (set by `--legacy-profile cen`). `none`: every row stays a user constraint |
| `--battery-schedules {free,fixed}` | `free` | The operator's fixed battery programs (one battery charge / discharge term with an hourly Data-File RHS, PLEXOS `GEN_BAT_*` / `LOAD_BAT_*`, detected by shape): `free` does not formulate them and lets the optimisation decide the battery; `fixed` keeps them as PLEXOS does (`--legacy-profile cen`). A fixed program charges or discharges whatever the price, and it is written for the lossy battery, so `model_options.lossless` cannot hold it. |
| `--plexos-aux-batteries {drop,keep}` | `drop` | PLEXOS auxiliary batteries (category / signature, never name): `drop` removes them and the rows that only reference them; `keep` = old behaviour (§7). |
| `--plexos-reserve-ucs {auto,drop,keep}` | `auto` | Drop the PLEXOS `reserve` user-constraint family when native reserves were built (`auto`; else kept with a warning). `auto` keeps `UP/DOWNStorageBound_<bat>` of a battery without `reserve_sustain_hours` (`--bess-reserve uc`): nothing replaces them; `--reserve-model uc` keeps them; `--pampl-uc-off` composes; `--pampl-uc-only reserve` keeps them (error with `drop`) (§7). |
| `--plexos-reserve-uc-scope {terms,row}` | `terms` | What the drop removes: `terms` strips only the reserve terms and keeps a row's non-reserve remainder (line limits, generation bands, state-of-charge bounds, commitment rows); `row` drops the whole row (old behaviour) (§7). |
| `--reserves {keep,off}` | `keep` | `off` is a diagnostic: removes the reserve / inertia zones and provisions and the battery reserve fields, strips every reserve term from the user constraints and drops the rows left with no element term (listed in the provenance `reserves`). |
| `--reserves-degenerate {drop,keep}` | `drop` | With `--reserves off`: a row whose reserve-free remainder only pins non-negative columns at 0 (`-discharge - charge + 0.3 * provision = 0` → `discharge + charge = 0`, an idle battery) is dropped with a warning; `keep` = old behaviour. |
| `--plexos-provision-off {native,uc}` | `native` | Rows that only force reserve provisions to 0 become `urmax` / `drmax` = 0 (inactive stubs); `uc` keeps them as user constraints (§7). |
| `--reserve-model {native,uc}` | `native` | CEN CPF requirement regressions (`CPF_*Calculation*` + `*MinProvision`) → `ReserveZone` requirement planes with inertia / contingency / load terms, dated coefficients as schedules; CSF/CTF provision-sum rows → fixed zones.  `uc`: legacy UserConstraint emulation.  See §7 "Native reserve requirements". |
| `--reserve-load-term {exogenous,endogenous}` | `exogenous` | Load term `D` of the native planes: parameter on the RHS (no negative LMPs from reserves) or PLEXOS' endogenous `Generation_SEN` (`load_term = endogenous_generation`). |
| `--reserve-inertia-term {commitment,exogenous,endogenous}` | `commitment` | Inertia term `I` of the native planes: `H·S` times the unit status through the `Inertia_SEN` provisions (`inertia_term = commitment`), the must-run `H·S` per hour as `system_inertia` (data, conservative), or PLEXOS' dispatch-based provisions (`inertia_term = endogenous`, reconciliation only). |
| `--reserve-requirement-cost {off,plexos}` | `off` | Cost of the PLEXOS CPF requirement variables (CEN: 10 $/MW): dropped, or kept through `<zone>_RequirementCost` rows (`--legacy-profile cen`) |
| `--reserve-contingency-cost {off,plexos}` | `off` | Cost of the PLEXOS largest-contingency variables (CEN: `MaxLoad_SEN` 1000 \$/MW, `MaxInjection_SEN` 0.01 \$/MW): dropped with their bounds kept, or kept (`--legacy-profile cen`) |
| `--reserve-load-factor F\|auto` | `1.05` | Exogenous `D = F × Σ demand lmax`.  `auto`: PLEXOS `Generation_SEN` (or Σ Generator `Generation`) / Σ demand over the converted hours when the RES bundle is present, else the monthly table of the PCP history (`_reserve_load.MONTHLY_LOAD_FACTOR`, 1.022–1.046); the factor is logged and stored in the provenance. |
| `--reserve-north-special` | off | Emit the `SpecialCPF/CSF/CTFNorth(LW)` rows (`Include in ST Schedule = 0` in CEN PCP) as zones with the scheduled, dated requirement (`alpha` only; the corridor-flow coupling is never emitted). |
| `--reserve-system-load CSV` | unset | Exogenous `D` per hour from a CSV (`system_load`/`value` [MW] or `generation_sen` [GW], optional `hour`). |
| `--bess-energy-usage {off,file,static}` | `off` | `--bess-reserve native`: expected deployment energy of the battery reserves (PLEXOS `CF_*_COMP`).  `off`: none; a reserve holds energy (`Battery.reserve_sustain_hours`: `e − (T/η_d)·Σ r_up >= emin`, `e + T·η_c·Σ r_dn <= emax`) and moves neither the state of charge nor the bus balance.  `file` (`--legacy-profile cen`; needs `--bess-reserve native`): the hourly values of `ReserveUsageTxCompensation.csv`; `static`: the `t_data` placeholder (0.3 CSF, 0 CPF/CTF).  Both only for comparison with PLEXOS; see [the formulation](../formulation/mathematical-formulation.md) for why it is off |
| `--battery-self-discharge {lithium,plexos}` | `lithium` | Self-discharge of a battery without a PLEXOS `Self Discharge Rate`: gtopt's 2 %/month, or the PLEXOS default 0 (`--legacy-profile cen`); see [Battery self-discharge](#battery-self-discharge---battery-self-discharge) |
| `--bess-reserve {uc,native}` | `native` | CEN "BESS SSCC Constraints" (`UP/DOWNStorageBound_<bat>`, `<bat>_CF_{GEN,LOAD}_COMP` + `<bat>_AUX`). `uc`: legacy UserConstraint mapping: the storage-bound rows limit the reserve by the stored energy, each product with its own coefficient. `native`: set `Battery.reserve_sustain_hours` (recovered from the storage-bound coefficients), make those four rows inactive provenance stubs, keep `CSF_*_MIN_BAT_*`, and count BESS SSCC provisions at gross value.  It also maps the `Reserve → Battery` `Max Response` / `Max Charge Response` (the row in force at the horizon start — dated sets and timesliced scalar rows resolved per hour — or the `CFdata\…\*_MRU/MRD.csv` data file read from the bundle, aligned by `YEAR,MONTH,DAY,PERIOD` and used only when it covers every horizon hour; a path with a drive, root or `..` is never read; `1e30` = no cap, per hour the physical range Pd + Pc) to `{ur,dr}max_response` / `{ur,dr}max_charge_response` (then `urmax`/`drmax` = Pd + Pc), the `Provision Coefficient` of the reserves on `<bat>_CF_LOAD_COMP` / `_CF_GEN_COMP` (0.3 CSF, 0 CPF/CTF) — only with `--bess-energy-usage file\|static` — to each provision's `ur_energy_usage` (`_CF_LOAD_COMP`, raise) / `dr_energy_usage` (`_CF_GEN_COMP`, lower); only positive values are emitted (the split discharge / charge columns are reported under `ReserveProvision/reserve_{up,dn}_{discharge,charge}_sol`), and a dated battery `Capacity` to `emax` (scalar, or a per-block schedule); the `<bat>_AUX` battery is not emitted. The native rows never put reserve energy in a bus balance, so they cannot pin a negative CMg. |
| `--bess-simultaneous-mode {ignore,commitment,envelope}` | `ignore` | PLEXOS Battery property `Simultaneous Charge and Discharge` (boolean: -1 = yes, 0 = no; CEN PCP: 0 on every real battery, -1 on the dropped `*_AUX` buffers). `ignore` keeps the historical behaviour: not mapped, so under negative prices the LP battery may charge and discharge in the same block and burn energy through its losses. `commitment` sets `Battery.commitment` and `exclusive_charge_discharge` on each battery with 0 (exact, two binaries per block). `envelope` turns on `model_options.battery_energy_envelope` (LP single-period facets, global: applies to every battery; needs a gtopt with `battery_energy_envelope`). Batteries out of service all horizon and the 2024 hydro-emulated BESS are not tagged. The `*_Uniq` constraints of the CEN model are thermal / combined-cycle configuration rows and are not involved. |

### Soft-penalty policy

| Flag | Default | Effect |
|---|---|---|
| `--soft-penalty-cost F` | computed `min(max(gcost)+1, min(VoLL)−1)` | Override the shared penalty for forced-floor `pmin_fcost` + soft line overload + EL=1 soft cap. |
| `--water-fail-cost F` | 10 | Per-flow penalty $/(m³/s·h) on soft FlowRights / `discharge_*min` floors / Flow slack columns. |
| `--spill-fcost F` | PLEXOS `Max Flow Penalty` | Override per-flow spill cost on every `Vert_*` waterway. |
| `--spill-fcost-scale F` | 1.0 | Multiplicative scale on the `Vert_*` `Max Flow Penalty`. |
| `--spill-om-cost USD_PER_HM3` | 0.1 | `model_options.spill_om_cost`: reservoir-gate spill O&M tie-break, added on top of the `Vert_*` spill cost; `0` writes `0` (off). Also on the AEMO ISP builders (`python -m plexos2gtopt.aemo_isp` / `.aemo_isp_expansion`). See [usage](../usage.md#reservoir-spill-om-cost). |

### Hydro topology + FCF

| Flag | Default | Effect |
|---|---|---|
| `--vert-routing {ocean,cascade}` | `ocean` | Vert_* spillway destinations. |
| `--reservoir-spillway [{basic,strict}]` | unset (bare flag = `basic`) | `basic`: set `Reservoir.spillway_cost = 0`. `strict`: also disable every duplicate spillway path. |
| `--soft-storage-bounds` / `--no-soft-storage-bounds` | OFF (hard) | Make reservoir `efin` / `emin` soft (slack priced at `efin_cost`) instead of hard `vol_end >= efin`. |
| `--emin-eod-day1` / `--no-emin-eod-day1` | OFF | Hard hour-24 emin clamp (operational floor from `Hydro_MinVolume.csv`). Default OFF — disabling brings PLEXOS-vs-GTOpt water-value duals in line. |
| `--battery-efin-pin` / `--no-battery-efin-pin` | ON | Pin every battery's end-of-horizon SoC to its initial SoC. |
| `--water-value-factor RES=F[,RES=F…]` | unset (1.0) | Multiply the boundary-cut water value of the named reservoirs (see §8). |
| `--hydro-min-mode {soft,hard}` | `soft` | Single-plant hydro min / max / ramp UserConstraints (`ANTUCOmin`, `COLBUNmax`, …): soft at the $10/MWh tier, or hard (debug only: without commit-gated rows most weekly cases become infeasible). |
| `--hydro-min-gate {none,commit}` | `none` | Per-plant hydro floors `<PLANT>min` (Σ unit generation ≥ m; no PLEXOS penalty, so hard in either `--hydro-min-mode`): `commit` writes one row per committed unit, `Σ gen ≥ m · u_k` with `u_k` the unit's `Commitment.status` (never `Generator.pmin`), so the floor holds while a unit is on and vanishes when all are off; a per-block RHS uses the big-M form. |
| `--eco-flow-mode {plexos,hard,cap,volume,reach}` | `plexos` | Ecological / minimum river flows (`Caudal_Eco_*` arcs, soft `Min Flow` arcs such as `B_Maule`, `<PLANT>eco` MW rows), mirroring `plp2gtopt --eco-flow-mode`: `hard` drops the slack; `cap` is the hard floor `min(Q_eco, Q)` with `Q` the same-stage upstream natural inflow (`Waterway.fmin_rule`, axis `inflow`); `volume` also caps it by the upstream reservoir volume at the start, `B(V_ini)`; `reach` also caps it by the water that can reach the arc. `--eco-flow-vol-threshold`, `--eco-flow-source PLP_DIR` (`plpmanqeco.dat` floors), `--eco-flow-source-stage N`. |
| `--irrigation-source PLP_DIR` | off | The Laja and Maule irrigation agreements from the PLP case of the same date, built by the plp2gtopt machinery (`gtopt_expand` `LajaAgreement` / `MauleAgreement`: VolumeRight, FlowRight, RightBoundRule, `laja.pampl` / `maule.pampl`) and translated to the PLEXOS network through `plexos2gtopt/data/plexos_irrigation_map.csv`. The translation adds explicit offtakes (RieSur123SCDZ and RieCMNB at `Post_Machicura`, RIEGZACO, RieTucapel, RieSaltos → LAJA_I, …) whose demand is the agreement constraints. Multi-term references go through accounting carriers (`plp_ref_*`, `irrigation_refs.pampl`), and reservoir volumes are rescaled from hm³ to the reservoir unit of the case. `soft_Riego_*` is replaced. Related: `--irrigation-source-stage`, `--irrigation-map`, `--irrigation-model`, `--rules-mode`, `--infeasible-rules`, `--rule-split-cost`, `--maule-agreements`, `--[no-]irrigation-couplings`, `--[no-]pin-agreement-costs` (as in plp2gtopt). |
| `--irrigation-topology {physical,plexos}` | `physical` | Where the offtakes of `--irrigation-source` hang. `physical`: the true Maule topology, not the PLEXOS approximation. The nodes and arcs the PCP network lacks are added from `plexos2gtopt/data/plexos_irrigation_topology.csv`: `Armerillo` (Bocatoma Armerillo, intermediate inflow split off `inflow_COLBUN`), `BPasoNevado`, `BCanelon` (Canalon), `BPretilCol` (Pretil El Colorado), `Rio_Melado` / `C_Melado`, `Chiburgo_toma`, `Post_SanIgnacio`. The PLEXOS elements are rewired to them: `Vert_B_Maule` and the Melado spill go to Armerillo, Pehuenche discharges to BCanelon, and the San Ignacio turbine and the river drain go below San Ignacio. CMNA takes at Armerillo, CMNB and Maitenes at the Pretil (the cota-425 rule closes only the direct Colbun intake), and MolinosOtros below San Ignacio. San Clemente, Chiburgo and San Ignacio turbine the irrigation water when the PCP has their generators online. A missing generator is reported, never invented. The Colbun filtration (`soft_Filt_Colb`) feeds the San Clemente intake, as in PLP. The PCP Melado inflow is net of the Canal El Melado intake, so it and the Los Hierros water enter at `Rio_Melado`. A PCP with no Melado inflow at all is gap-filled from the PLP stage mean (`inflow_Rio_Melado`, labelled). The cota threshold stays the PLP Vol425: the agreement's 422.3 m needs a Colbun cota-volume curve, and the PLP inputs have none. `soft_Riego_B_Maule` and `soft_Riego_SANIGNACIO` are also replaced. `plexos`: every offtake on an existing PLEXOS junction (the earlier mapping, byte-identical). `--irrigation-topology-file CSV` overrides the table. |
| `--no-reservoir-flow-estimate` | estimate ON | Disable the topology-driven reservoir extraction-flow estimate (`fmin` / `fmax`). |
| `--plp-embalses PATH` / `--no-plp-embalses` | auto-detect `embalses.csv[.xz]` next to the bundle | Synthesise reservoirs a water-value slope references but the XML omits, from the PLP reservoir table, so the boundary cut keeps their term.  Off under `--plexos-legacy`. |
| `--cut-sign-key KEY` | unset | Minisign secret key (`gtopt-cuts keygen`): sign the `boundary_cuts.csv` manifest (status `imported`); without it the cuts are written `uncertified`, with a warning.  See [Cut auditing](../cut-auditing.md). |
| `--cut-validate TAIL_CASE` | unset | Costly opt-in lower-bound check of the boundary cuts on a tail planning JSON; with `--cut-sign-key` the status becomes `validated`. |
| `--cut-format {text,parquet}` | `text` | `parquet` also writes `boundary_cuts.parquet` with the manifest and signature embedded and points the `FutureCost` at it. |
| `--no-cut-manifest` | off | Do not write the `boundary_cuts.csv` audit manifest. |

### Inflexible LNG tanks and 2024 hydro-emulated BESS

CEN PCP bundles from 2024 model two things with PLEXOS hydro objects.
The converter detects both from the model structure, not from object
names.

**Inflexible LNG (GNL inflexible) cargo.** This is a `Storage` whose
`Head Storage` generators all have a `Fuel` membership (for example
`ENGIE_MEJILLONES_GNL_INF`). The tank starts at the
`Hydro_InitialVolume.csv` value. Its volume unit is fuel/24. Each unit
drains the tank by `HeatRate · Generation / 24` per hour.
`Hydro_MaxVolume.csv` drops to 0 at the cargo
deadline. The only other way out is the `Vert_<tank>` spill, priced at
7200 \$ per fuel unit. Memberless `*_GNL_INF` storages (2025+ bundles)
are not tanks and are still dropped.

| Flag | Default | Effect |
|---|---|---|
Both modes emit the tank as a gtopt Reservoir:

* `eini` is the cargo, and the per-block `emax` comes from
  `Hydro_MaxVolume.csv`, keeping the drop to 0 at the deadline (the next
  ship's arrival).
* `flow_conversion_rate = 1/24`, so the volume unit is fuel/24.
* Each unit drains the tank through one Turbine with
  `production_factor = 1/HeatRate`.
* The reservoir is a state variable (gtopt default
  `use_state_variable = true`), so under SDDP its level carries over
  between phases. Its `Reservoir/water_value_dual` is the gas opportunity
  cost in \$ per volume unit (divide by 24 for \$ per fuel unit).

| Flag | Default | Effect |
|---|---|---|
| `--lng-inflexible-mode {storage,offtake}` | `storage` | `storage` follows PLEXOS: the spill costs 7200 \$ per fuel unit (`spillway_cost`, the `Vert_*` penalty; with `flow_conversion_rate = 1/24`, 1 flow·h is 1 fuel unit), and the units pay the fuel price. `offtake` treats the cargo as take-or-pay, so the gas is a sunk cost. The tank fuel's price is set to 0, which leaves the units with VOM + transport only in `gcost`. If the fuel also feeds units outside the tank, its price is kept and a warning is logged. If a negative fuel Transport Charge would make a tank unit's variable cost (VOM + transport·HR) negative, it is clamped to 0, and an INFO line is logged. The other gas bands (`_A`/`_B`, the manageable gas) are ordinary fuels and keep their price. The spill is free (`spillway_cost = 0`), and no holding cost (`ecost`) is applied. Gas left at a deadline that falls inside the horizon is lost at zero cost, and the tank gets no terminal value. A tank whose deadline lies after the horizon gets a terminal value instead (see the next row). |
| `--lng-inflexible-value {bundle,cuts,diesel}` | `bundle` | Sets that terminal value g, in \$ per volume unit (`offtake` only). It becomes the tank's own future-cost variable (see **Gas future value** below), not a slope in the hydro cut. `bundle`: the bundle's own price for the tank fuel × 24. This price is the opportunity cost from the CEN weekly LNG simulation (e.g. `Gas_Mejillones_INF` 231.0035 → 5544.08). `cuts`: the tank's column in `--lng-inflexible-cuts` (a medium-term boundary-cuts file); if the column is missing, it falls back to `bundle`. `diesel`: `--lng-inflexible-diesel-cost` (default: the median SRMC `HR·price + VOM` of the bundle's online diesel units) / the lowest HR among the tank's units × 24. |
| `--lng-inflexible-cuts CSV` | unset | A `scene,rhs,<state>…` file, read for `--lng-inflexible-value cuts`. Only the first cut row is used. |
| `--lng-inflexible-diesel-cost USD_PER_MWH` | median diesel SRMC | Reference diesel cost for `--lng-inflexible-value diesel`. |

In both modes, a tank that starts empty sets its units to `pmax = 0`.

**PLEXOS-semantics switches.**
Each switch defaults to the PLEXOS meaning of the data and keeps the
historical conversion reachable.  They are general PLEXOS semantics,
not specific to one operator.

| Flag | Default | Effect |
|---|---|---|
| `--plexos-fuel-caps-from-res` / `--no-plexos-fuel-caps-from-res` | on | When a RES (PLEXOS solution) is present, read ONLY the `FueMaxOffDay_*` / `FueMaxOffWeek_*` fuel-cap RHS values from it (the `t_data_0` rows of those caps, streamed); nothing else of the solution enters the case unless a `--use-plexos-*` flag asks for it. Without a RES the weekly caps come from `Fuel_MaxOfftakeWeek.csv`, there are no daily caps, and an INFO line says so. `--no-…` ignores the RES caps. |
| `--plexos-fuel-day-caps {daily,legacy}` | `daily` | How those solution fuel caps are converted. The per-period RHS is a rate (fuel units per hour), so every budget is `Σ dur_p · RHS_p` over the solution periods. A Day cap becomes one soft `daily_sum` energy user constraint per calendar day (`Σ heat_rate · gen · Δt ≤ cap_d`, the RHS on each day's ending block); a Week cap becomes the fuel's `max_offtake`. A fuel with both keeps both. `legacy`: one horizon budget, the tighter of Day / Week by per-hour rate, with the plain `Σ RHS_p` (correct only on 1 h periods). |
| `--fuel-day-limits {native,constraints}` | `native` | How the daily fuel caps (`Gas_MaxOpDay<X>_<owner>`, the Day caps above, and the fuel rows with a PLEXOS `RHS Day` such as `Diesel_OffTakeDay`) are written. `native`: `Fuel.max_offtake_day` of the fuel, or a `FuelGroup` (`fuel_group_array`) for a row over several fuels, as a rate per day (a window of `h` hours with cap `C` gets `C × 24 / h`), with `offtake_day_start_hour = 6` for the gas days and `max_offtake_day_cost` when the row is soft. An `RHS Day` row becomes one cap per calendar day, as PLEXOS applies it. A row stays a user constraint when it is not a weighted sum of the whole burn of its fuels, when it does not follow the days of the horizon, or when the stage is not chronological; an INFO line gives the reason. With `--pampl-uc-mode soft` or `off` all rows stay as before. `constraints` (also `--legacy-profile cen`): user constraints; an `RHS Day` row then holds 1/24 of the cap in every hour, which is tighter than PLEXOS. |
| `--plexos-hard-flow-penalty {hard,legacy}` | `hard` | A Waterway `Max Flow Penalty` of -1 means "no penalty: the Max Flow is a hard limit". A `Vert_<reservoir>` spillway with penalty -1 and Max Flow 0 forbids spilling that reservoir (`spillway_capacity = 0`); a positive hard Max Flow becomes the reservoir's `spillway_capacity`; a collapsed or emitted spill arc gets the same cap. An unset Max Flow (the 1e30 default) is unbounded. `legacy`: -1 is ignored (free, unbounded spill). |
| `--plexos-never-drain NAMES` | none | Comma-separated reservoirs whose spill is disabled outright, on top of the data-driven rule above (replaces the former built-in name list). |
| `--plexos-profile-pad {fill,error,legacy}` | `fill` | A time series shorter than the horizon (e.g. `--horizon-days 8` on 168 h data, or a block past the end of the series). `fill`: the last day (or the last value) is carried forward, with one warning per shape. `error`: the conversion stops. `legacy`: zeros, which silently turn a `≤ RHS` into `≤ 0`. Averaging real data into blocks is unchanged. |
| `--plexos-startup-ramp {duration,legacy}` | `duration` | `Commitment.startup_ramp` is the MW reachable in the start-up block and gtopt applies it as is (unlike `ramp_up`, which gtopt multiplies by the block duration). `Run Up Rate` is MW/min, so a block of `d` hours gets `Run Up Rate × 60 × d` (a per-block schedule on non-hourly layouts). `legacy`: `Run Up Rate × 60` everywhere. |
| `--plexos-zero-uc-shutoff {cause,shape}` | `cause` | Constraints whose surviving LHS is one battery or generator term `= 0`. `cause`: disabled only for a real cause — excluded from the ST schedule, or absent from the PLEXOS solution (read from the solution cache or the `.accdb`); otherwise kept active, with a warning naming the constraint. `shape`: disabled by shape alone (legacy), with a warning per row. |
| `--plexos-max-starts {all,first}` | `all` | Generator `Max Starts {Day,Week,Hour,…}`. `all`: the first populated scope stays on `Commitment.max_starts`; every other populated Day / Week / horizon scope adds a start-count user constraint (`daily_sum` for Day, one stage row otherwise). `first`: only the first scope (legacy). |
| `--plexos-zero-values {explicit,legacy}` | `explicit` | An explicit 0 in `Hydro_InitialVolume.csv` is data (empty reservoir). `legacy`: read as absent, falling back to the static Initial Volume. |

Other fixes in the same pass: soft user-constraint slack names are
deduplicated on the JSON path as on the PAMPL path (`X+` / `X-` no longer
share `slack_X_`); `uc_audit` warns about and disambiguates constraint
names that sanitise to the same identifier; `read_long` / `read_wide`
warn with a count when rows of another `BAND` are ignored; a timeslice
range that wraps midnight (`H22-6`) now matches 22–24 and 1–6;
`extract_case(sense_zero_op=…)` defaults to `=` like the CLI with the
native reserve model; `compare_with_plexos --fail-on-gap REL` exits 3
when the objective gap exceeds `REL` (a fraction).

**Gas bands as tanks (`--gas-bands-as-tanks {off,horizon,period}`).**
By default, each CEN gas band (`Gas_<company>_<band>`) is a priced Fuel
with a `max_offtake` budget taken from `Fuel_MaxOfftakeWeek.csv` (TJ ×
1000, pro-rated by the days of each gas week inside the horizon).

With the option, each capped band with gas type becomes a Reservoir
`gastank_<fuel>`:

* Its units drain it through Turbines with `production_factor = 1/HR`.
  The volume unit is fuel/24, the same convention as the LNG tanks.
* The units pay no fuel price, so `gcost` = VOM + transport, clamped at
  ≥ 0.
* The leftover is valued at the band price × 24 per volume unit, through
  the tank's own future-cost variable (see **Gas future value** below).
* A soft cap (`max_offtake_cost`) becomes a purchase Flow priced at
  `price + max_offtake_cost`.
* If the price varies over time, the units keep the residual
  `p_t − p_ref`, where `p_ref` is the last price and is also the terminal
  value. This keeps the cost exact.

`horizon` uses a single allotment. With `--gas-usable full` its LP equals
the Fuel model: `(p+c)·x + p·(V − T)` with `T = V + x − u` gives
`p·u + c·x`. This was checked on 2026-05-25, where the objectives agree
to within 6e-6 k\$.

`period` follows the CSV's gas weeks (Thursday→Wednesday, taken from the
row dates). The first week's share is `eini`. Each later week arrives as
an inflow at its start. Every band, INF or manageable, must be empty and
ready for the next allotment, so `emax = 0` on the block that ends each
sub-period inside the horizon, and the remainder is lost at zero cost.
The terminal value applies only when the band's last sub-period runs
past the horizon:

* a manageable band is valued at its price;
* an INF band, in `offtake` mode, follows `--lng-inflexible-value`.

A band whose last sub-period ends inside the horizon gets no terminal
value.

`--gas-refill {instant,ramp:<hours>}` sets the shape of that inflow. The
default is `instant` (the whole allotment in the first hour), because
the bundles give only volumes. `ramp:<hours>` spreads it at a constant
unloading rate. `emax` is only a cap: volume enters only through the
allotments.

Some bands stay priced Fuels:

* bands whose units burn several fuels;
* bands with a fuel-price override;
* bands whose units have a piecewise or time-varying heat rate;
* bands with no online unit.

A band drawn by a modelled 2024 LNG Storage keeps that Storage instead,
and the band's cap is dropped so it is not counted twice.

**Gas future value (`--gas-usable {capacity,full}`).** The PCP is
solved as a single monolithic LP. Each gas tank whose gas outlives the
horizon (an LNG tank in `offtake` mode with its deadline beyond the
horizon, or a band tank) gets its own shortage variable. This
variable is separate from the hydro boundary cut, which keeps only the
water values:

```
gas_short_<tank> + k · reservoir("<tank>").efin >= k · V_usable,
    for(block in {<last block>});      gas_short_<tank> >= 0
```

`k` is the energy factor of the tank [MWh per volume unit], `24 / HR` of
its best unit. `gas_short_<tank>` is a DecisionVariable in MWh with cost
`g / k` [$/MWh] and `cost_type = "energy"`: it carries the probability and discount of
the dispatch costs, with no duration. Its future cost is therefore
`g · max(0, V_usable − T)`, where `T` is the tank volume at the end of the horizon. The value of `g`
is:

* a manageable band: its price × 24;
* an INF band or LNG tank: `--lng-inflexible-value`.

The shortage is in MWh, like the LP scale of the tank volume (about
1 MWh per LP unit), and `g` stands only in the objective.

Each tank needs its own variable. With a single shared `α`, a set of cuts
gives the maximum of the cuts, not their sum. A slope merged into the
hydro cut would also value every leftover unit, with no saturation.

`V_usable` is the leftover that can still be burnt after the horizon:

* `capacity` (default): `min(emax at the horizon end, Σ unit pmax·HR/24
  × hours from the horizon end to the deadline / gas-week end)`. Gas the
  units cannot burn in time is worth 0. If the deadline is unknown, emax
  is used.
  The configurations of one combined cycle (a PLEXOS `*_Uniq` group)
  count once, by the one that burns most.
* `full`: emax, with no saturation, so every leftover unit is worth `g`.

In both modes `V_usable` is at most the last allotment that arrives
inside the horizon (the cargo, for an LNG tank): earlier allotments are
lost at their deadline, so that is all the gas the tank can hold at the
end. A larger target would charge for gas the tank never receives, a
constant that does not change the dispatch but makes a relative MIP gap
look smaller than it is.

A tank emptied inside the horizon gets no variable. The CEN GNL storages
carry no end target (`End Effects Method = 1`, no End Volume / Target,
`Hydro_MinVolume` = 0), so no `efin` is set.

**PLEXOS `Reserve Units`.** A Generator or Battery `Reserve Units
Coefficient` counts the units that are *providing* reserve. That number
is at most the units generating, and it can be 0 while a unit is on. It
is therefore not the commitment status. The converter creates an
integer (binary) `reserve_units_<owner>[_<dir>]` DecisionVariable in
[0, 1] per block (`"integer": true`), with two hard rows:

* `r ≤ commitment status`;
* `provision.<dir> ≤ cap · r`, where `cap` is the provision's peak
  max response in that direction, or else the owner's pmax.

The owner is the generator, or `<bat>_gen` for a battery. The direction
comes from the first of these that applies:

1. the same owner's provision terms in the row;
2. the constraint name (`LW`/`Down`/`Lower` → dn, `RS`/`_Up`/`Raise`
   → up);
3. otherwise both directions.

A unit with no usable reserve provision has `r ≡ 0` (a fixed,
continuous column). PLEXOS treats Reserve Units as an integer, and so
does gtopt: `r` is a binary column. Under `--lp-relax` the converter
also emits `"relax": true` on these variables, so they are relaxed
together with the commitments; a continuous phase (`--no-mip`) relaxes
them as well.

**Hydro-emulated BESS (2024).** Each battery is built from these
PLEXOS objects:

* a storage `BAT_X` holding the stored MWh;
* a discharge generator `BAT_X` (Head Storage `BAT_X`);
* a charge generator `BAT_X_LOAD`, which draws from the co-located
  plant's zero-volume pondage `X` (inflow = the plant's `Gen_Rating`)
  into `BAT_X`;
* the loss rows `BAT_X_GenLosses` (`a·gen − Loss_BAT_X_GEN = 0`) and
  `BAT_X_LoadLosses` (`b·gen − Loss_BAT_X_LOAD = 0`).

The converter turns each such group that has an online unit into a
gtopt Battery:

* `output_efficiency = 1/(1/eff_G + a)` and
  `input_efficiency = 1/(1 + b·eff_L)`. COYA gives 0.970 / 0.980, which
  matches both the PLEXOS solution and the 2025+ `Battery` data
  (97 / 98 %).
* `eini` comes from `BESS_IniValue.csv` (in MWh).
* `max_cycles_day` comes from the charge unit's `Max Starts Day`.
* A hard row `battery(BAT_X).charge − generator(X).generation <= 0` is
  added, the same as PLEXOS 2025+ `CRCA_<bat>`.

Other constraint rows that reference the BESS generators are rewritten:

* The loss rows are absorbed into the efficiencies and logged at INFO.
* `Generation(BAT_X)` becomes `battery(BAT_X).discharge`.
* `Generation(BAT_X_LOAD)` becomes
  `eff_L · input_efficiency · battery(BAT_X).charge`.
* Rows with a commitment term on these generators (`*_Uniq`) have no
  Battery equivalent. They are dropped with a WARNING.

The pondage `X` is removed and the plant `X` becomes a plain generator.

Groups whose units are offline for the whole horizon (`BAT_ARICA`,
`BAT_NUEVA_IMPERIAL`, `BAT_ALFALFAL_VR1` on 2024-12-15) keep the legacy
hydro emulation. Only their loss rows are skipped, with an INFO log.
Those rows reduce to `0 = 0`, and they name loss waterways that are
never emitted. A non-standard online group is left unchanged, so the
strict unresolved-reference check still reports it.

### Loss model

| Flag | Default | Effect |
|---|---|---|
| `--loss-pwl-layout {dynamic,uniform,midpoint,tangent,equal_error}` | `dynamic` | Per-line PWL layout (see §9). |
| `--loss-error-pct F` | 0.01 (1 %) | Target absolute system-loss-error budget as a fraction of Σ Lmax,i. |
| `--nseg-losses N` | 10 | Segment-count ceiling of the adaptive rule (rounded up to an even K), or the count for every line with `--loss-error-pct 0`. |
| `--loss-extend-overload` | ON | Extend each soft-cap line's PWL envelope across the soft-headroom band (default since the Coffrin loss mode). |
| `--loss-tangent-lines NAME,…` | unset | Per-line escape hatch to force `tangent` layout. |
| `--nseg-tangent` / `--nseg-uniform` | 6 / 4 | Per-layout segment counts. |
| `--loss-thermal-cost EPS` | not set (GTOpt: `0.1`) | $/MWh on line-loss columns (`model_options.loss_thermal_cost`); emitted only when passed, `0` disables. |
| `--line-losses-mode MODE` | `tangent_signed_flow` | Written to `model_options.line_losses_mode` (`adaptive`, `piecewise`, `bidirectional`, `piecewise_direct`, `tangent_signed_flow`, …).  The `--help` text of this shared flag says "not set", but `plexos2gtopt` passes `tangent_signed_flow`. |
| `--line-losses-pwl {tangent,secant,centered,mean_value}` | `mean_value` | Written to `model_options.line_losses_pwl`, the PWL shape of the `tangent_signed_flow` loss rows: `tangent` (outer approximation, underestimates `c·f²` by up to `c·(F/K)²`), `secant` (`m = ⌈K/2⌉` secants per direction, overestimates by up to `c·F²/(4m²)`), `centered` (the secants lowered by `c·w²/8`: error `±c·F²/(8m²)`, zero mean, exact at 0) or `mean_value` (lowered by `c·w²/6`: least-squares pieces).  Emitted only when the mode is `tangent_signed_flow`; the provenance `plexos_loss_model` record carries it as `gtopt_line_losses_pwl`. |
| `--line-losses-secant-nodes {uniform,quadratic}` | `quadratic` with `mean_value`, else not set | Written to `model_options.line_losses_secant_nodes`: breakpoints of the secant-family pieces.  `mean_value` + `quadratic` is P2L. |
| `--loss-secant-segments S` | unset | L-secant chord segments of the `tangent_signed_flow` upper bracket (`model_options.loss_secant_segments`); also the SOS2 λ-form resolution. |
| `--loss-sos2-lines NAME,…` | unset | Lines that get the L-secant chord plus SOS2 fill-order enforcement (`loss_use_sos2 = true`); only effective under `tangent_signed_flow`. |
| `--loss-sos2-auto {off,heavy,all-lossy}` | `off` | Auto-pick SOS2 lines: top quartile by peak loss `R·envelope²` (`heavy`) or every lossy line (`all-lossy`, MIP-heavy).  Union with `--loss-sos2-lines`. |

### Line cap policy

| Flag | Default | Effect |
|---|---|---|
| `--el0-lines {unenforced,enforced,strict,extended}` | `enforced` | Lines PLEXOS does not enforce (EL=0, EL=1 below the voltage threshold): `enforced`/`strict` hard cap at the rating (`--lift-line-caps` lifts the known exceptions); `unenforced` (`--legacy-profile cen`) not enforced, mirroring PLEXOS (10× rating cap, no penalty); `extended` soft headroom band. |
| `--lift-line-caps NAMES` | built-in list of ~35 CEN PCP lines (`DEFAULT_LIFT_LINE_CAPS_PLEXOS`, `gtopt_shared/cli_flags.py`) | Demote to EL=0 with wider free band (4×) + 10× hard cap. Empty string activates a global soft-EL=1 mode. |
| `--no-lift-lines NAMES` | `PMontt220->Chiloe110` | Lines never lifted, even when they are EL=0 or auto-detected. |
| `--auto-lift-lines [THR]` | unset | After write, run DC OPF and patch `enforce_level = 0` on lines whose unlifted flow exceeds THR × rating. |
| `--auto-lift-engine {pandapower,gtopt}` | `pandapower` | OPF engine for the auto-lift detector. |

### Network (voltage angles)

| Flag | Default | Effect |
|---|---|---|
| `--scale-theta FACTOR` | unset | Voltage-angle scale factor: the LP angle is FACTOR × θ (1 = radians, 1000 = milliradians). Unset ⇒ nothing is emitted and gtopt's C++ auto-scaling picks 1/(3·median(X/V²)); an explicit value is written to `model_options.scale_theta`. |
| `--use-single-bus` | OFF | Collapse the network to one bus (copperplate). |

### N-1 security (endogenous contingencies)

| Flag | Default | Effect |
|---|---|---|
| `--contingency-mode {off,report,preventive}` | `report` | gtopt endogenous N-1 (`model_options.contingency_mode`): `report` = post-contingency check only, `preventive` = lazy N-1 rows, `off` = neither.  Monolithic LP only. |
| `--plexos-sd-limits {keep,replace}` | `replace` when `--contingency-mode` is not `off`, else `keep` | PLEXOS `SD_*` N-1 security user constraints (the `security` family): keep them, or drop them so the endogenous N-1 replaces them. |
| `--contingency-file JSON` | — | Contingency list for `system.contingency_array` (a JSON list or an object with `contingency_array`); without it, `--plexos-sd-limits replace` writes an empty array. |

### Commitment mode

| Flag | Default | Effect |
|---|---|---|
| `--lp-relax` | OFF (since 2026-05-23) | Emit `Commitment.relax = true` on every commitment, LP-relaxing the binaries. Default is MIP. |
| `--uc-relax {auto,plexos,none}` | `auto` | Per-commitment LP relaxation: PLEXOS Linear-Relaxation units (`plexos`) plus cost-free units (`auto`); `none` keeps every commitment integer. See §6 *Which commitments keep an integer status*. |
| `--uc-fuel-variants {merge,keep}` | `merge` | One configuration commitment per thermal unit for its fuel / contract variants (one integer status, a share per variant); `keep` = one commitment per variant. See §6 *Fuel variants*. |
| `--uc-config-startup {member,min}` | `member` | Start-up cost of a merged configuration: `member` = each variant's own cost on its member start (`startup_cost_mode = "member"`); `min` = the minimum over the variants, one per start. |
| `--uc-cycle {none,stage}` | `none` | `stage`: cyclic unit commitment over each stage (typical day / week): commitments get `cycle = "stage"` and no initial state. |
| `--long-transition {on,off,no_uc}` | unset | With `--uc-cycle stage`: declare `long_transition` on every unit whose minimum up / down time exceeds the typical period (the list is printed); without it GTOpt rejects the case and lists those units. |
| `--cogen-must-run NAME,…` | unset | Tag these generators `cogen_mode = must_run` (the tag only; `pmin` / `pmax` are not changed).  Detected CEN cogen units default to `dispatched`. |

### Curve-fit / debug

| Flag | Effect |
|---|---|
| `--use-plexos-commit` | Per-period pmax overlay = PLEXOS `Units Generating`. |
| `--use-plexos-gen-cap` | Per-period pmax hard-cap = PLEXOS `Generation` (hydro turbines only). |
| `--use-plexos-efin` | Reservoir.efin = PLEXOS End Volume. |
| `--no-check` | Skip the post-conversion comparison + JSON validation. |
| `--sanity-report PATH` | Write the post-conversion data-quality report as JSON (the summary is always logged): per-kV `|X|/V²` / `R/V²` distribution and lines below the tie threshold, kV-class impedance outliers, X/R, non-standard / mistyped bus kV, zero-rated units (and those still committed), profiles outside [0, 1], reservoirs without `emin` under an agreement reserve level, water-right rewards above the demand fail cost.  Same report on an existing case: `python -m gtopt_shared.sanity_report case.json` (skipped by `--no-check`). |

### Storage and generation data

| Flag | Default | Effect |
|---|---|---|
| `--drop-batteries` | OFF | Exclude every PLEXOS `Battery`-class object: empty `battery_array`, no battery reserve provisions, battery UC terms dropped as zero contributions. |
| `--default-storage-loss` | OFF | Write a synthetic evaporation / seepage loss (3 %/yr) on reservoirs PLEXOS leaves unset.  Batteries: `--battery-self-discharge`. |
| `--generation-aux-use {auto,on,off}` | `auto` | Generator auxiliary use (PLEXOS `Aux Fixed` / `Aux Base` [MW], `Aux Incr` [%], from the XML property data).  `auto` follows the Region `Load Metering Point`: applied only when every Region is `Sent Out`.  Applied = approximate `Generator.lossfactor` (see Generator auxiliary use). |
| `--generation-aux-use-file CSV` | none | Explicit `Name,Value` station service [MW] per generator (e.g. the unbound `Gen_AuxUse.csv`); replaces the XML values, applied unless `--generation-aux-use off`. |
| `--generation-aux-rating {gross,net}` | `gross` | Rating basis of the applied aux: `gross` (PLEXOS) → `lossfactor = aux / rating`; `net` (CEN `Gen_Rating`) → `aux / (rating + aux)`, pmax raised to gross. |
| `--plexos-legacy` | OFF | Emit PLEXOS-faithful formulations used only for PLEXOS comparison (today: `BAT_*_CF_GEN_COMP` / `CF_LOAD_COMP` as `=` instead of `<=`); also disables the `--plp-embalses` patch. |

### Generator auxiliary use

PLEXOS models station service with three Generator properties (PLEXOS
help `Generator.AuxFixed` / `AuxBase` / `AuxIncr`; XML `t_property`
115 / 116 / 117):

| Property | Units | Meaning |
|---|---|---|
| `Aux Fixed` | MW | fixed auxiliary use per installed unit |
| `Aux Base` | MW | auxiliary use per unit committed (× units on) |
| `Aux Incr` | % | auxiliary use per unit of generation |

The Region property `Load Metering Point` (1521, default 0) says whether
they change the dispatch.  PLEXOS help, `Region.LoadMeteringPoint`:
"Generator Terminal (value = 0) Generation is measured at the generator
terminal i.e. gross output.  Auxiliary loads are accounted for in the
price of generation but do not affect the quantity.  Sent Out (value =
1) Generation is measured at the station gate i.e. net of Auxiliary Use.
Auxiliary loads are discounted off the gross generation before loads are
balanced at the node."

The converter reads the values only from the XML property data (the
`t_data` row, or the CSV of the `Data File` the row is tagged with).
On the CEN PCP the 610 `Aux Base` rows are all 0, both Regions are at
Generator Terminal, `Gen_Rating` is the net effective capacity and
`Gen_AuxUse.csv` is referenced by no Data File: it is reported in one
INFO line (count, total MW, aux share of gross `aux / (rating + aux)`)
and never applied, unless passed with `--generation-aux-use-file`.

gtopt has no auxiliary-use field.  When the aux applies
(`--generation-aux-use on`, `auto` with every Region `Sent Out`, or an
explicit file) it becomes an approximate `Generator.lossfactor` (gross
dispatched and costed, `(1 − lossfactor) ×` generation injected) with a
WARNING, since lossfactor is a loss factor:

- `Aux Incr` → `pct / 100`;
- `Aux Fixed`, `Aux Base` (taken with every unit on) → `aux / rating`
  on a gross rating (`--generation-aux-rating gross`, PLEXOS default
  semantics), or `aux / (rating + aux)` on a net rating (`net`), where
  `pmax` is raised to `rating / (1 − lossfactor)` so the net limit stays
  the rating.  Example: COCHRANE_1 30.06 MW on 246.1 MW net → 10.9 %.

A full-load aux above 20 % of gross generation is warned as implausible.

### Emissions

Per-fuel CO₂ / CH₄ / N₂O factors, the `EmissionZone` and the emission
sources are always written (the default factor file is the bundled
`gtopt_shared/data/emissions/cen_chile.json`).

| Flag | Default | Effect |
|---|---|---|
| `--emissions` | — | Deprecated no-op (emission data are always written). |
| `--no-emissions` | OFF | Strip emission-only fields (`Fuel.emission_factors`, `EmissionZone`, `EmissionSource`, `Generator.emission_rate`); keeps `Fuel.heat_content`. |
| `--only-emissions` | OFF | Emissions objective: `model_options.objective_mode = "emissions"` and the zone `price` set to `--carbon-price`. |
| `--carbon-price USD_PER_TCO2EQ` | 35.0 | Zone price under `--only-emissions` and of `--carbon-price-schedule constant`. |
| `--carbon-price-schedule {off,constant,psc-cl}` | `off` | Price of `global_ghg` in cost and emissions mode: unchanged; `--carbon-price` in every stage; or the Chilean social price of carbon of each stage's year (SNI/CEPAL, 71.1 USD/tCO2e in 2025 to 264.2 in 2050). See [Social costs](../emissions.md#social-costs) |
| `--pollutant-prices {gwp100,epa2023-ratio}` | `gwp100` | CH4/N2O under a carbon price: GWP-100 basket, or one zone per gas at the US EPA 2023 SC-gas/SC-CO2 ratio |
| `--local-pollutants {off,green-tax}` | `off` | MP/NOx/SO2 of every fuel unit at the green-tax rate of its commune (Ley 20.780 art. 8 / Ley 21.210; EMEP/EEA 2023 Tier 1 factors) |
| `--commune-map CSV` | — | `generator,commune` map of `green-tax` (`tools/build_commune_map.py`) |
| `--price-start-year YEAR` | — | Calendar year of the first stage (`psc-cl`, `green-tax`) |
| `--social-costs-file PATH` | bundled Chile tables | Social-price tables |
| `--emissions-file PATH` | bundled file (above) | Custom emission-factor JSON. |
| `--ghg-weights {gwp100,unit}` | `gwp100` | Weights of the synthesised `global_ghg` zone: AR6 GWP-100 (CO2 1, CH4 27.9, N2O 273), so emissions and carbon duals are tCO2-eq; `unit` = mass sum (the earlier behaviour). Also re-weights unit-weight entries of a carried `global_ghg` zone |
| `--emissions-report FILE` | `<output-dir>/plexos_emissions_report.json` | JSON report of the factor fill-in. |
| `--emissions-ray-mode MODE`, `--emissions-discount-rate RATE` / `--emissions-horizon-years Y` | `volume`, 0.05 / perpetuity | Shared with `plp2gtopt`, which writes the synthetic emissions ray that replaces the cost FCF under `--only-emissions` (see its page); `plexos2gtopt` accepts and ignores them. |
| `--emission-import-buses BUS,…` | unset | Generators on these buses are import proxies: their emissions go to a separate `<zone>_imports` zone (tracking only). |

### Run control and provenance

| Flag | Default | Effect |
|---|---|---|
| `-i, --input-bundle PATH` | — | Alias of the positional bundle path. |
| `--from-state PATH` | unset | Reload every option from a previous run's `plexos2gtopt_state.json` (written to every output directory); explicit flags on the command line override it. |
| `--write-out SPEC` | `all` | Passed to `options.write_out` (`sol`, `dual`, `rc`, `extras`, `all`, optionally `rc:Generator,Line`). |
| `--source-version X` (alias `--plexos-version`) | detected from the XML (`10.000` when absent) | PLEXOS version to assume: `8.100`, `9.000`, `10.000`.  `--help` lists the per-version differences. |
| `--operator {auto,none,aemo,amm,cen,coes,eor,xm}` | `auto` | Operator whose conventions apply; logged, does not yet change the output. |
| `-l, --log-level LEVEL` / `--no-color` / `-V, --version` | `INFO` | Logging and version. |

### `plexos2gtopt-line-lifts`

After a solve, `plexos2gtopt-line-lifts CASE_JSON OUTPUT_DIR` ranks the
binding lines of the case by the reduced cost of their flow column, to
choose `--lift-line-caps`:

| Flag | Default | Effect |
|---|---|---|
| `--lifted LIST` | unset | Lift list in use: comma list, text file or JSON file. |
| `--lifted-key KEY` | unset | Dotted key into a JSON `--lifted` file. |
| `--at F` | 0.999 | A block is "at cap" when abs(flow) ≥ F × rating. |
| `--top N` | 25 | Rows printed. |
| `--suggest` | OFF | Print a `--lift-line-caps` value: the current list plus new candidates above `--min-dual`. |
| `--min-dual D` | 1.0 | $/MWh threshold for `--suggest`. |
| `--json FILE` | unset | Write the full table. |

### `compare_with_plexos` options

`python -m plexos2gtopt.compare_with_plexos` (§11, Step 3):

| Flag | Default | Description |
|------|---------|-------------|
| `--fail-on-gap REL` | — | Exit 3 when \|gtopt − PLEXOS\| / \|PLEXOS\| objective exceeds REL (a fraction, e.g. 0.02 = 2%), or when either objective is missing. Default: always exit 0 after a report. |
| `--gtopt-case GTOPT_CASE` | — | gtopt case directory (contains output/solution.csv). Legacy layout — prefer --gtopt-output + --gtopt-bundle. |
| `--gtopt-output GTOPT_OUTPUT` | — | gtopt OUTPUT directory (contains solution.csv at its root alongside per-class Parquet subdirs Battery/, Generator/, ...). Combine with --gtopt-bundle to point at the PLEXOS-source JSON without an output/ symlink dance. |
| `--gtopt-bundle GTOPT_BUNDLE` | — | gtopt BUNDLE directory (the dir plexos2gtopt emitted; contains the PLEXOS-source JSON, e.g. PCP_<date>.json). Required for Steps 3-10 when --gtopt-output is used. |
| `--date DATE` | — | PCP date as YYYYMMDD; auto-resolves --plexos-res-zip from the `cen2gtopt` PCP archive cache (auto-extracts the nested RES<date>.zip from PLEXOS<date>.zip when needed) and caches it under `<archive>/_unpacked/PCP_RES_<date>/`. |
| `--plexos-log PLEXOS_LOG` | — | path to a PLEXOS solver log file (Log.txt) |
| `--plexos-res-zip PLEXOS_RES_ZIP` | — | path to a CEN PCP RES bundle (RES*.zip or RES*.zip.xz); the scout extracts the nested log automatically. Prefer --date for the canonical one-liner. |
| `--cache-dir CACHE_DIR` | — | directory for the PLEXOS-extract cache (JSON). Default: $XDG_CACHE_HOME/gtopt/plexos_compare (~/.cache/gtopt/plexos_compare). One JSON file per (RES zip, size, mtime, schema version); subsequent runs against the same bundle skip every mdb-export round-trip and the temporary accdb extraction. |
| `--no-cache` | off | ignore any cached PLEXOS extract and force a full re-extraction. Use after editing a compute_plexos_* function in this module without bumping _PLEXOS_CACHE_VERSION. |
| `--uc-penalty UC_PENALTY` | `10000.0` | per-unit slack penalty applied by gtopt to soft user constraints (must match the `--default-uc-penalty` passed to plexos2gtopt; default: 10000) |
| `--top-uc TOP_UC` | `15` | number of top-offending user constraints to list (default: 15) |
| `--run-diff` | off | also import the PLEXOS solution into gtopt's output layout (plexos2gtopt --results) and print the generic run-vs-run comparison of gtopt_compare_runs (every stream, per element) |
| `--run-diff-dir DIR` | — | keep the imported PLEXOS output in DIR/plexos and write the run-diff CSV tables + report.json to DIR (implies --run-diff) |
| `--no-uc-drilldown` | off | skip the Step-2 user-constraint penalty breakdown |
| `--width WIDTH` | `180` | console / Rich table width (default: 180). CEN PCP line names (e.g. 'Colbun220->PNegro220') and thermal-variant unit names (e.g. 'KELAR-TG1+TG2+TV_GNL_E') push past the default 80-120 terminal width; widening to 180+ keeps the leftmost name column from ellipsis-truncating. |

### `uc_audit` options

`python -m plexos2gtopt.uc_audit` checks the emitted user constraints
against the PLEXOS solution tables:

| Flag | Default | Description |
|------|---------|-------------|
| `--plexos-cache PLEXOS_CACHE` | required | cached PLEXOS sol tables (t_object.csv, t_membership.csv, t_key.csv, t_data_0.csv) — usually the bundle's accdb_cache_dir |
| `--gtopt-dir GTOPT_DIR` | required | converter output dir containing uc_*.pampl + planning JSON |
| `--gtopt-json GTOPT_JSON` | — | explicit path to the planning JSON (defaults to the first `*.json` in `--gtopt-dir` that is NOT a `*.provenance.json`) |
| `--gtopt-lp GTOPT_LP` | — | explicit path to the gtopt .lp enabling the B11 native-RHS check (defaults to the first `*.lp` in `--gtopt-dir`; the check is skipped gracefully when no .lp is available) |
| `--plexos-input-dir PLEXOS_INPUT_DIR` | — | raw PLEXOS input dir (containing Lin_MaxRating.csv, Gen_Rating.csv, ...) enabling the B12 parameter-bounds check; skipped when omitted |
| `--plexos-xml PLEXOS_XML` | — | PLEXOS model XML (DBSEN_PRGDIARIO.xml) enabling the B17 reserve-VoRS read — B17 then quotes the actual shortage-penalty INPUT instead of only inferring softness from the Shortage output; skipped when omitted |
| `--hard-list HARD_LIST` | bundled `cen_pcp_hard_ucs.txt` | PLEXOS-HARD audit list |
| `--output OUTPUT` | — | write the full audit JSON to this path (omit for stdout summary only) |
| `--strict` | off | exit non-zero if B2 (RHS), B5 (hard-soft), or a B17 HIGH (hard-in-gtopt-but-soft-in-PLEXOS reserve) flag is present |

---

## 13. Output layout

```
gtopt_PLEXOS20260422/
├── PLEXOS20260422.json              # planning JSON (options + simulation + system)
├── PLEXOS20260422.provenance.json   # per-element source / units / transforms
├── boundary_cuts.csv                # FCF terminal cut (scene, rhs, <reservoirs>)
├── uc_commitment.pampl              # one per non-empty UC family
├── uc_comparison.pampl
├── uc_config_exclusivity.pampl
├── uc_gas_offtake.pampl
├── uc_operational.pampl
├── uc_reserve.pampl
├── uc_security.pampl
├── uc_terminal_value.pampl
├── solvers/
│   └── cplex.prm                    # curated MIPGap=0.01, Gomory=2, …
├── plexos_cache/                    # mdb-exported .accdb tables (only when --use-plexos-* is set)
│   └── *.csv.zst
├── Generator/                       # Parquet schedule tree (one column per object)
│   ├── pmax.parquet
│   ├── pmin.parquet
│   ├── gcost.parquet
│   └── …
├── Demand/lmax.parquet
├── Line/{tmax_ab,tmin_ab,in_service,…}.parquet
├── Reservoir/{inflow,emin,emax,…}.parquet
├── Reserve*/, Battery/, Waterway/, Junction/, Turbine/, Flow/, …
```

The whole tree is gtopt-native: `gtopt <case>.json` (with the
solver of your choice) runs directly on it. The `provenance.json`
sidecar documents the conversion mapping for every emitted entity
class, so a reader can answer "where does `Generator.gcost` for unit
X come from?" without re-reading the converter source.

---

## 14. Limitations + known divergences

* **Single scenario, single stage.** CEN PCP is by design one
  operating week; multi-scenario / multi-stage stitching is left to
  upstream tooling (the GTOpt SDDP / cascade solvers stitch the
  per-week planning files themselves).
* **Round-trip is one-way.** GTOpt → PLEXOS export is not supported
  (out of scope).
* **Wheeling / contract / charge / tariff** classes are skipped.
* **Multi-band cost.** PLEXOS's `t_band` piecewise costs are
  collapsed to the first band for the common case; quadratic /
  multi-segment forms (e.g. 118-Bus benchmark) are honoured via
  `pmax_segments` + `heat_rate_segments` + virtual unit-price fuel.
* **Region.Load vs Node.Load.** The PLEXOS comparison uses `Node.Load`
  (the LP's actual demand at each bus); `Region.Load` also folds in
  battery charging and losses, so it is not comparable with gtopt's
  consumer demand.
* **FCF obj_constant.** The FCF intercept is added to the gtopt
  objective post-solve as a constant (it does not enter the LP), so
  it must not be used to explain differences in the operational
  cost.

---

## 15. AEMO ISP dispatch window (prototype)

`python -m plexos2gtopt.aemo_isp` builds an hourly gtopt **dispatch**
case for a short window of one scenario of AEMO's Integrated System Plan
(ISP) PLEXOS model (the capacity-outlook "DLT" database, one XML per
scenario, with half-hourly traces shipped as separate archives).  It
reuses the MasterDataSet reader (`plexos_xml`) but not the CEN PCP
extractors: the ISP database keeps its time series in `Data File`
objects (`Traces\<kind>\<file>.csv`) and scopes most properties with
seasonal timeslices and dated rows.

```bash
python -m plexos2gtopt.aemo_isp "2026 ISP Step Change Model.xml" \
  -t "<extracted>/2026 ISP Solar traces" -t "<extracted>/2026 ISP Wind traces" \
  -t "<extracted>" -t "<extracted>/2026 ISP Timeslice traces" \
  -s 2027-01-18 -d 7 -o case -n isp2026_sc_2027w03
```

Besides `<name>.json`, the Parquet schedules and `<name>.stats.json`, it
writes `<name>.provenance.json`: the AEMO source it was built from (ISP
page and copyright terms from `gtopt_operators/aemo/sources.toml`, the
scenario XML name and sha256, the trace files read), the converter
revision and arguments (paths reduced to basenames) and the window.  It
cites the source only; the ISP model and traces are not redistributable.

| ISP / PLEXOS | gtopt |
|---|---|
| `Node` (sub-region) | `Bus` |
| `Node.Load` → demand trace (MW, half-hourly → hourly mean) | `Demand.lmax` |
| `Generator` with `Units > 0` on the start day | `Generator`, `pmax = Units × Rating(trace / timeslice) or Max Capacity × (1 − Aux Incr)`, `gcost = VO&M` + `fuel` with `heat_rate = Heat Rate / (1 − Aux Incr)` (legacy: `gcost = Heat Rate × Fuel.Price + VO&M`) |
| `Battery` with `Units > 0` | `Battery` (`Capacity`, `Max Power`, SoC limits, efficiencies; SoC 50 % at both ends) |
| `Line` Max/Min Flow (timesliced, dated) | `Line.tmax_ab` / `tmax_ba`, transport model, lossless |
| `Storage` (1000 m³), `Waterway`, `Head/Tail Storage`, `Efficiency Incr`, `Natural Inflow` (m³/s) | `Reservoir` (hm³, `flow_conversion_rate = 0.0036`, `Max Spill` → `spillway_capacity`), `Junction`, `Waterway`, `Turbine`, `Flow` |
| `Pump Load` (MW) × `Pump Units`, `Pump Efficiency` (%) on a hydro generator with a `Tail Storage` | tail → head `Waterway` + `Pump` (`pump_factor = Efficiency Incr`, `efficiency = Pump Efficiency`) + a flexible `Demand` (`capacity` = pump MW, `fcost = 0`) |
| `Max Energy Day` (DSP), `Max Energy Year` (hydro without storage) | daily `UserConstraint` (`daily_sum`) |
| `Mark-up` ($/MWh; rooftop PV −1) | added to `gcost` |
| `Min Load` (MW, timesliced; Tas hydro) | per-block `pmin`, capped at `pmax` |
| `Min Capacity Factor Year` (%, coal / gas) | yearly energy floor: not enforced by default; `--long-periods prorate` adds a window-sum `generation ≥ CF × Units × Max Capacity × (1 − Aux Incr) × hours` (capped at Σ `pmax`) |
| `Outage Factor` (bands 2–3), `Maintenance Rate` (new entrants), `Min Capacity Factor` (0) | not modelled (no outages in a deterministic week) |

### Hydro levels and the end-of-week value

The XML stores volumes in 1000 m³ (converted ÷ 1000 to hm³), flows in
m³/s and `Efficiency Incr` in MW/(m³/s), so every reservoir carries
`flow_conversion_rate = 0.0036` hm³/(m³/s·h).

PLEXOS uses `Initial Volume` only at the model horizon start (2026-07-01
in the 2026 ISP); a later week's level is a simulation result the XML
does not carry.  The week-start volume `eini` is therefore:

1. `Initial Volume` when the window starts on the horizon start;
2. otherwise a live `Target Week` (the level the previous week had to
   end at: 0 for the irrigation dams Blowering, Dartmouth, Eildon and
   Hume, which PLEXOS empties every week) or `Target`;
3. otherwise `Initial Volume` as the modeller's representative level
   when it is above `Min Volume`;
4. otherwise (an "empty" placeholder: Koombooloomba, Kuranda) the
   middle of `[Min Volume, Max Volume]`.

The end of the week is constrained only where the source data say so:

| PLEXOS | gtopt |
|---|---|
| `Target Week` | hard `efin` = the target |
| `End Effects Method` = 2 (Recycle) | hard `efin = eini` (PLEXOS recycles over the `Balance Period`, a day in the 2026 ISP; only the week end is closed) |
| `End Effects Method` 1 (Free) / 0 (Auto) / unset | hard `efin = eini`, no price (`--hydro-end hold`, the default); no `efin` with `--hydro-end free` |

A one-week case has **no future value of water**: no reservoir carries
an end-of-week price.  By default the end volume may not fall below the
start volume, so the week cannot spend stored water as free energy
(with `--hydro-end free` the Free storages, Hydro TAS among them, drain
to `emin`).  Water is coupled between stages by the state variable, and
its future value should come from SDDP cuts; only the last stage needs
a terminal condition.

`--hydro-water-value V` (opt-in, $/MWh; overrides `--hydro-end` for
those reservoirs) gives every reservoir without a source-data target
a soft `efin = eini` with the shortfall priced at
`efin_cost = V × MWh per hm³`, where the MWh per hm³ is the largest sum
of turbine production factors along a path down the cascade × 10⁶ /
3600 (parallel units are alternatives, a series cascade adds up); ponds
with no turbine below count one 1 MW/(m³/s) unit.
`<name>.stats.json` → `hydro_level_rule` / `hydro_end_rule` count the
rule used per reservoir.  `--legacy` keeps the old behaviour (Initial
Volume clamped into the band, `efin = eini` with `efin_cost = 10⁴`, no
pumping, no explicit conversion rate).

Value selection per day: band-1 rows inside their date window; rows
tagged with an active `Timeslice` override untagged rows; the latest
`date_from` wins and a `Data File` reference wins over a plain number.
Timeslices come from `M1`..`M12` names, month patterns on `Include`
(`M4-10`) and the `timeslice_RefYear5000.csv` state-change file.

### Constraints, purchasers, hydrogen, emissions, gas offtake

By default the converter also translates the PLEXOS `Constraint` objects
that apply to a fixed fleet over one week.  The module is
`aemo_isp_constraints.py`; the hydrogen design is in
`scripts/plexos2gtopt/AEMO_ISP_H2.md`.

| PLEXOS | gtopt |
|---|---|
| REZ export / import limit on the REZ's own injections | REZ bus + radial line (`tmax_ab` = export, `tmax_ba` = import) |
| other operational / operational + capacity constraint, `RHS` | per-block `UserConstraint` (capacity terms folded into the RHS) |
| `RHS Day` (e.g. gas-zone daily offtake, TJ) | `daily_sum` `UserConstraint`, GJ: the fuel's units as `Heat Rate / (1 − Aux Incr) × generation` |
| `RHS Month` (period ≤ 1 month) | window-sum `UserConstraint`, RHS pro-rated by hours |
| `RHS Year` / `Custom` (period > 1 month) | not enforced by default; `--long-periods prorate` enforces the pro-rated share |
| flexible `Purchaser` (electrolyser) | `CarrierConverter` → `HydrogenNode` |
| H2 consumption constraint (monthly GWh_e) | `HydrogenDemand` `min/max_energy` (MWh_LHV) |
| fixed-load `Purchaser` | `Demand` (fixed `lmax`) |
| `Emission` budgets + generator / fuel `Production Rate` | `EmissionZone` (tracking; pro-rated cap with `--long-periods prorate`) + `EmissionSource` |

Sense −1 / 0 / 1 → `<=` / `=` / `>=`.  A Penalty Price of −1 or none
means hard; a positive one becomes a soft `penalty`.

Skipped, with the reason counted in `<name>.stats.json` →
`constraint_groups`:

- capacity / build conditions;
- disabled constraints (`Include in LT Plan` = 0);
- constraints with no coefficients;
- constraints whose terms are all absent from the case;
- budgets that do not overlap the window;
- constraints whose RHS Data File trace is missing.

**Approximations** (also listed in `stats.json` → `approximations`):

- Period RHS are pro-rated to the window.
- Period values are taken as GWh (TJ for fuel), and period penalties
  as $/GWh.
- PLEXOS `Heat Rate` is per gross MWh while gtopt dispatches sent-out
  MWh.  Fuel cost (`heat_rate × price`), gas-zone offtake and emission
  rates all use `Heat Rate / (1 − Aux Incr)` per sent-out MWh
  (`--legacy` keeps the old unadjusted `gcost`).
- Targets over more than one month (annual policy targets such as the
  SA renewable target, multi-year emission budgets) are not enforced by
  default.  A uniform weekly share of a seasonal target forced load
  shedding in the July and October weeks.
- The electrolyser efficiency comes from the IASR workbook.

#### Network augmentations of a development path (`--odp-augmentations`)

REZ and flow-path augmentations are PLEXOS generators in a `Network
Augmentation …` category with `Units` 0 and `Max Capacity` 1 MW; the
long-term plan builds them (`Max Units Built`, dated).  A REZ export
limit carries them as `−1 × Installed Capacity`, so with the XML
`Units` the limit stays at its pre-augmentation RHS.  For example,
`ExportLimit_N7_Tumut` is 0 MW until the HumeLink REZ augmentation is
built, and it cannot be built before 2027-07-01.

`--odp-augmentations <outlook.xlsx>` reads a published ISP outlook
workbook (e.g. `2026 ISP - Step Change - Core.xlsx`; user-supplied,
never copied into a repository) and adds the MW built in the
`--odp-cdp` path (default `CDP4`, the optimal development path) by the
week's financial year:

1. **Timings sheet**: an augmentation whose option name (the object
   name without the `<REZ>_` prefix and the ` Augmentation` suffix) is
   a `Line` of the CDP is built in full (`Max Units Built × Max
   Capacity`) from 1 July of the financial year before `StartFYE`.
2. **REZ Generation Capacity sheet**: any other augmentation that is
   buildable on the start day and appears in a REZ export limit gets
   the smallest build that lets the REZ's installed generation in the
   CDP for that financial year (electrolysers excluded) export at full
   output: `max(0, G_REZ − min_t(RHS − folded capacity))`.  Builds are
   filled in name order and each is capped at its `Max Units Built`.
   The workbook does not publish per-object augmentation MW, so this is
   the minimal build consistent with the ODP fleet, not the PLEXOS
   build itself.

The same per-object MW applies in every constraint that uses the
object, including import and group limits.  `stats.json` lists
`odp_augmentations` (object, rule, FY, MW) and `odp_unmatched` (DNSP
and group-REZ objects, objects not buildable yet, objects with no
timing that appear only in import or group limits), all of which keep
the XML `Units`.  Shared-upgrade caps (e.g. N6 + N7 HumeLink ≤ 2200
MW) are build conditions and are not checked.

`--legacy` (or the individual `--no-isp-constraints`, `--no-purchasers`,
`--no-emissions`, `--no-fuel-offtake`, `--no-rez-buses` flags)
reproduces the earlier output.  `--h2-model demand` models
electrolysers as curtailable demands with window-sum constraints.

Not converted: capacity expansion (`Max Units Built`, `Build Cost`,
`WACC`), retirements beyond the start-day `Units`, line losses and
marginal loss factors, outages and reserves (`--legacy` also drops
pumping).

Other options: `-t, --trace-root DIR` (repeatable; the XML's folder is
searched first), `-s, --start YYYY-MM-DD`, `-d, --days N`,
`-o, --output-dir`, `-n, --name` (JSON stem), `--no-hydro` (hydro
generators without water balance), `--no-batteries`,
`--demand-fail-cost`, `--electrolyser-kwh-per-kg` (required when the
case has hydrogen targets; take it from the AEMO IASR workbook, which is
not redistributed) and `-l, --log-level`.

**Missing traces.**  A Data File trace the model references but that is
not under any trace root (or a yearly trace without the element's
column) is an error by default: the conversion fails and lists every
missing file, instead of silently writing 0 MW demand / capacity /
inflow.  `--missing-traces zero` restores the
old zero-fill on purpose (a WARNING per trace; `stats.json` and the
provenance list them under `missing_traces` / `missing_trace_columns`).

### 15.1 AEMO ISP expansion case (monthly stages, prototype)

`python -m plexos2gtopt.aemo_isp_expansion` builds a multi-year
generation, storage and network expansion case on top of the dispatch
converter: one stage group per month of the FYs `--first-fy ..
--first-fy + --years − 1`, plus `--fill-years` unreported FYs (default
1) that damp the end effects.  `--phases year` writes one SDDP phase per
FY; installed capacity and reservoir volumes are the state variables.
The `stats.json` records the exact `command` and `converter_revision`.

```bash
python -m plexos2gtopt.aemo_isp_expansion "2026 ISP Step Change Model.xml" \
    -t <traces> --first-fy 2028 --years 3 --rep-days 2 \
    --capacity-penalty 1e7 -o cases/fy28 -n fy28
```

| Flag | Default | Effect |
|---|---|---|
| `xml` | — | ISP PLEXOS XML (positional) |
| `-t, --trace-root DIR` | XML folder | Trace search root (repeatable) |
| `--missing-traces {error,zero}` | `error` | A referenced trace that is absent fails the conversion; `zero` zero-fills it (listed in `stats.json`) |
| `-o, --output-dir DIR` / `-n, --name NAME` | required / `isp_exp_fy<FY>_<N>y` | Output directory and case name |
| `--first-fy Y` | 2028 | First FY (ending year: 2028 = 2027-28) |
| `--years N` | 3 | Reported FYs |
| `--fill-years N` | 1 | Unreported FYs appended to damp end effects |
| `--phases {none,month,year}` | `none` | SDDP phase layout |
| `--rep-days {1,2}` | 1 | Representative days per month |
| `--rep-kind {netload,weekday}` | `netload` | Split of `--rep-days 2` |
| `--cycle-group` | OFF | Representative days of a month form one weighted storage cycle |
| `--week-sampler SPEC` | unset (representative days) | One typical week per month: `uniform:H[:point]`, `peak_ramp:K`, `chebyshev:N[:gauss\|lobatto][:key=value]`, `chrono:D` |
| `--day-sampler SPEC` | unset (24 hourly blocks) | Chebyshev nodes on each representative day: `chebyshev:N[:key=value]` or `chebyshev:auto[:tol=T][:metric=rms\|ramp]` (provisional) |
| `--week-start DAY:HOUR` | `wed:12` | Start of the typical-week window (not used by `chrono:D`) |
| `--commitment-breaks H1,H2,...` | — | Daily commitment grid (cell boundaries in hours of the day; `study` = `3.5,7.5,10.5,14.5,17.5,23.5`) → `model_options.commitment_breaks`, every stage gets `start_hour` = its window's clock hour (the `--week-start` hour; days: 0). See [typical-week-sampling §4c](../methods/typical-week-sampling.md) |
| `--commitment-breaks-file CSV` | — | Per-month daily grids (rows `month,breaks`) → `Stage.commitment_breaks` per month; months missing from the file use `--commitment-breaks` |
| `--week-rule {peak,energy}` | `peak` | Which real week is the typical week |
| `--ramp-refine {off,on,30m,15m}` | `off` | Sunrise / sunset refinement (below) |
| `--ramp-refine-width H` | 1 | Half width [h] of each refinement window |
| `--point-storage-integration RULE` | `cc` | Storage rule on point stages: `cc` (`clenshaw_curtis`), `lg4_pos`, `lg4`, `lg6_pos`, `lg6`, `trapezoid`, `block`, or `none` (GTOpt's per-type defaults) |
| `--discount-rate R` | the model's LT Plan Discount Rate | Annual discount rate |
| `--capacity-year-fleet {mean,end,tightest}` | `mean` | Yearly value of the existing fleet in the capacity constraints |
| `--capacity-penalty F` | unset (hard) | Slack cost of the yearly capacity constraints (recommended with `--phases month\|year`) |
| `--candidate-prefix P` | all candidates | Keep candidates whose category starts with P (repeatable) |
| `--battery-state-hours H` | `inf` (all cyclic) | Batteries with energy / discharge power ≥ H hours (PHES, long-duration BESS) are state storages (`daily_cycle: false`, `use_state_variable: true`, raw `eini`) carried across stages and phases; shorter ones keep `daily_cycle`. `0` = all state |
| `--periodic-storage` | OFF | Write `model_options.periodic_storage`: on periodic stages (typical weeks, `--rep-day-periodic` days) state storages run one real cycle and move by n × the cycle change, cyclic ones start each period free (experimental) |
| `--rep-day-periodic` | OFF | Hourly representative days get `period_hours = 24` (periodic typical days: real 1 h steps for ramps, min up / down and storages; blocks unchanged; experimental) |
| `--no-hydro` / `--no-batteries` / `--no-isp-constraints` | OFF | Drop hydro balance / batteries / PLEXOS Constraint objects |
| `--demand-fail-cost F` | dispatch converter default | Unserved-energy cost |

`chrono:D` is the chronological reference: hourly blocks over the first
D days of every month.  `--day-sampler` replaces the 24 hourly blocks of
each representative day by Chebyshev nodes on a periodic 24 h window
(the day closes its storage cycle); `chebyshev:auto` picks the order
from the wind and solar traces among 4, 6, 8, 12, 16, 24, 32 and 48.

**Time representation** (`stats.json` → `period`, `blocks_per_stage`):

| Option | Stages per month | Blocks | Storage cycle |
|---|---|---|---|
| `--rep-days 1` | 1 (month-mean day) | 24, duration = days | daily (`daily_cycle`) |
| `--rep-days 2` | 2: high / low net-load days | 24 each | daily |
| `--rep-days 2 --rep-kind weekday` | 2: weekdays / weekend | 24 each | daily |
| `... --cycle-group` | as above | 24 each | one weighted cycle per month (`Stage.cycle_group`, weights = days per typical week) |
| `--week-sampler uniform:1` / `uniform:2` | 1 typical week | 168 / 84 | weekly (`period_hours` 168) |
| `--week-sampler uniform:H:point` | 1 typical week | 168 / H | weekly, point-sampled (power-based: node powers at the cell centres) |
| `--week-sampler peak_ramp:K` | 1 typical week | 7·(12 + K) | weekly |
| `--week-sampler chebyshev:N[:gauss\|lobatto][:k=v]` | 1 typical week | N (Gauss; periodic Lobatto, default: node N ≡ node 0 dropped) | weekly, point-sampled (`Stage.sampling = "point"`) |

A typical week is one real week of the month (`--week-rule peak`: the
week holding the month's net-load peak; `energy`: the highest net
energy), read from the **half-hourly** traces.  Every week sampler
starts its window at `--week-start` (default `wed:12`: Wednesday
12:00 → next Wednesday 12:00, a week centred on the weekend, so the
low-load weekend that drives storage cycling and curtailment sits in
the middle of the window, away from the cyclic closure; `mon:0` gives
calendar weeks).  The same window is used by every sampler, so their
results are directly comparable.  Its block durations are
the real durations × days in month / 7, so energy, costs and capex are
month totals while storages, ramps and minimum up / down times run on
the real week (`Stage.period_hours = 168`, formulation §5.7).

**Storage integration on point stages.**  Whenever a stage is
point-sampled (Chebyshev weeks / days, `uniform:H:point`), the converter
writes `battery_storage_integration = reservoir_storage_integration =
"cc"` into `model_options`: batteries and reservoirs integrate with the
Clenshaw–Curtis rule, `e_k = e_{k−1} + w_k f_k` with the node's CC
weight (one node per row, positive weights, the weekly cycle closes
exactly on the quadrature that also integrates energy and cost).
`--point-storage-integration lg4_pos` (or `trapezoid`) selects a banded
rule with levels AT the nodes and envelope rows bounding the level
between them (slower to solve than `cc`; see
[Typical-Week Sampling §7a](../methods/typical-week-sampling.md)).
`none` writes nothing and leaves GTOpt's per-type defaults.  The rule
lives in `gtopt_shared.point_sampling` and is shared with
`tcheby2gtopt`.
Block-sampled weeks keep the block recursion; override with
`--set model_options.battery_storage_integration=...`.

`uniform:H:point` is the hourly (H-hourly) week of `uniform:H` emitted
as a point stage — the power-based formulation of Morales-España et
al. (instantaneous powers at the nodes, energy = quadrature of the node
powers in every balance).  Node values are the cell means; only the
storage integration and the ramp rows differ from `uniform:H`.

**Sunrise / sunset refinement.**  `--ramp-refine 30m|15m|on` (default
`off`) adds resolution within ± `--ramp-refine-width` h (default 1) of
the steepest daily net-load fall and rise, detected from the data.
Block samplers (`uniform:H`, `peak_ramp:K`, `uniform:H:point`) split the
base blocks of each window into 30 / 15 min blocks (cell means of an
energy-conserving PCHIP of the cumulative energy; exact data at 30 min
on the half-hourly traces) and tag every block with
`Block.commitment_cell` = its base block, so commitment binaries stay
on the base grid.  A Chebyshev (Lobatto) week of order N keeps its
nodes and adds the nested order-2N nodes inside the windows (positive
weights: the 2N Clenshaw–Curtis weights with each dropped node's weight
split linearly between its neighbours); see
[Typical-Week Sampling](../methods/typical-week-sampling.md) §4b–4c.

`peak_ramp:K` splits each day into 2 h slots and uses 1 h blocks in the
slot of the daily net-load peak and the K − 1 slots with the steepest
net-load change (solar ramps).

**Chebyshev week (provisional).**  The window is centred on the weekend
(`--week-start`, default Wednesday 12:00 → Wednesday 12:00).  The nodes are Chebyshev–Gauss
($t_k = \tfrac T2(1-\cos\frac{\pi(2k-1)}{2N})$, k = 1..N) or
Chebyshev–Gauss–Lobatto ($t_k = \tfrac T2(1-\cos\frac{\pi k}{N})$,
k = 0..N; default), and block durations are the matching Fejér /
Clenshaw–Curtis weights (sum exactly T = 168 h; `durations=voronoi`
uses cells between node midpoints).

**Node values.**  The standard coefficient computation (`values=fct`,
default) is the fast Chebyshev transform followed by truncation:

1. Sample the exact antiderivative $F(x) = \int_{-1}^x f$ of the
   half-hourly step function (piecewise linear and continuous) at
   $M_f + 1$ Chebyshev–Lobatto points, with $M_f$ = `fct_points`,
   default 4096.
2. Get the coefficients of $F$ by DCT-I in $O(M_f\log M_f)$, then
   differentiate in coefficient space (`chebder`) to get those of $f$.
3. Truncate at the node set's degree.

Sampling $F$ rather than $f$ keeps $F(1) - F(-1)$ (the energy) and avoids
aliasing the jumps; `values=fct_point` samples $f$ directly, for
comparison.  The coefficients converge to the continuous projection as
$M_f$ grows.  At N = 64 the maximum coefficient difference is
1.4e-4 / 3.6e-5 / 5.8e-6 / 3.1e-6 for $M_f$ = 512 / 1024 / 2048 / 4096.

The equivalent continuous projection, computed without a transform, is
`values=lsw` (also `proj`).  It is the cell least-squares generalized
inverse $c = G^+y$ over the half-hourly interval means $y$, with
$G^+ = \Gamma^{-1}A_\theta^\top W$.  Here $W = \mathrm{diag}(\Delta\theta_j)$
is the Chebyshev measure of each data cell ($\theta = \arccos x$), and
$\Gamma = \mathrm{diag}(\pi, \pi/2, \dots)$ is the exact Chebyshev Gram
matrix: the weighted-norm generalized inverse for the step-function
data.  It needs no linear solve and is stable for any N, and the
operator is cached per (N, nodes, window).

After truncation, $c$ is rescaled multiplicatively so that $`\int p\,dt`$
equals the trace energy; the factor is 1 ± 1e-3.  When the data have
both signs, an additive change of $c_0$ is used instead.  Nodes take
$p(t_k)$.  With `bound_mode=clip_rescale` (default), node values
outside the window's data range (the Gibbs overshoot at solar sunrise /
sunset, up to about 0.19 of the peak on FY28) are clipped, and the
energy is restored on the headroom.  `bound_mode=report` keeps them.

Discrete normal equations do not work here.  $(A^\top WA)^{-1}A^\top W$
(`values=lswd`) has cond $A^\top WA$ = 7e3 / 1e10 / 1e18 at
N = 64 / 96 / 128, because equispaced cells are too wide in θ near the
window ends to resolve high modes.  The plain fit (`values=lsu`, W = I)
is worse.  Other options (`chebyshev:N:key=value`):

- `solar_night=mask|off`.  A polynomial fit leaks small values into
  the night (Gibbs), about 1 % of the weekly solar energy at N = 64 on
  a synthetic week.  With `mask` (default), every node whose quadrature
  cell has zero data is set to exactly 0.  The energy is then restored
  by a multiplicative rescale over the daylight nodes only, and those
  nodes are clipped into [0, max].  So the sun never shines at night
  and the weekly energy stays exact.
- `solar_basis=plain|clearsky`.  `clearsky` factors a trace with zero
  periods as $`y = S\,k`$.  $S$ is the window's daily envelope, the
  maximum over the days of each half-hour, which is exactly 0 at night.
  Only the clearness $k$ is fitted; night values of $k$ are linearly
  interpolated, since they are multiplied by 0.  The node value is
  $`S(t_k)\,\hat k(t_k)`$, followed by the same daylight energy
  restoration.  The sunrise and sunset kinks stay in $S$ and are not
  fitted.

  On FY28 utility solar, clearsky does **not** beat the default (plain
  fit + night mask), whichever envelope is used:
  - the window's 7-day maximum: RMS .108 vs .090 at N = 64, .048 vs
    .039 at N = 168;
  - the maximum over all 26 RefYear5000 years within ±7 days, smoothed
    over ±1 day (close to a cloud-free envelope): RMS .101 vs .090 at
    N = 64, .044 vs .039 at N = 168.  It is better in only 6–24 % of
    the trace-windows, and its convergence slope (−0.73) is no better
    than plain's (−0.77).

  The variability that matters is the clouds inside $k$, not the
  sunrise and sunset kinks.  The option is kept for experiments but is
  not recommended.
- Hourly reconstruction of solar output uses
  `week_reconstruct.masked_reconstruction_matrix`:
  $`R_m = \mathrm{diag}(\text{day})\,R\,C`$ is exactly 0 at night, and
  each node column keeps its energy on the daylight cells.  Prices
  consistent with it are the adjoint of $R_m$ restricted to the
  daylight nodes (`rebuild_price_adjoint(..., operator=R_m,
  active=day)`), for which the revenue identity is exact.
- `chebyshev:auto[:tol=T][:metric=rms|ramp]` (T default 0.03) picks the
  order from the wind and solar traces, which are the hard ones; demand
  and inflows are smooth.  A pre-pass reads every month's window and
  finds the smallest N in {32, 48, 64, 96, 128, 168, 224, 336} that
  meets the tolerance:
  - `rms` (default): the capacity-weighted RMS of (fit − data) relative
    to installed capacity, i.e. in capacity-factor units, is ≤ T;
  - `ramp`: the energy-weighted hourly-ramp error is ≤ T.

  Candidates are screened with the coefficient-tail estimate
  $\sqrt{\sum_{k>n}c_k^2/2}$ and checked on the samples.  The case uses
  the maximum N over the months, because the builder needs the same
  block count in every stage; per-month N is in
  `stats.chebyshev_auto_orders`.  The selection is
  `week_sampler.choose_order`.
- `values=wcell`: the data mean over each node's quadrature cell.  The
  cells of length $w_k$ partition the window, so the energy is exact
  and the values stay within bounds.
- `values=proj` is the continuous orthogonal Chebyshev projection of
  the half-hourly step function,
  $`c_k = \tfrac{2}{\pi}\int_0^\pi f(\cos\theta)\cos k\theta\,d\theta`$.
  It is integrated exactly per data cell with no linear solve, so it is
  stable for any N.  The truncation is then corrected by the minimal
  change in the Chebyshev-weighted norm that restores
  $`\int p\,dx = \int f\,dx`$; the correction is about 1e-6 relative.
  The node values are $p(t_k)$.  They show mild Gibbs overshoot near
  sharp features (solar sunrise / sunset), and `bound_mode=clip_rescale`
  removes it while keeping the energy.
- `values=ls` is the energy-constrained least-squares projection of the
  half-hourly interval means onto the Chebyshev polynomials of the
  node set's degree, with node values evaluated from it.  It keeps the
  window energy exactly, but fitting a degree-N polynomial to equispaced
  data is only stable for N up to about 2√(samples).  On 336
  half-hours the condition number is 1e2 at N = 64, 1e5 at N = 96 and
  1e15 at N = 168, and the node values near the window ends blow up.
  `values=interp|mean` uses interpolation or Voronoi cell means instead.
- `periodic=C0|C1` adds p(start) = p(end), and with C1 also p′.
- `odd_terms=none|K` keeps no odd coefficient (a symmetric week) or the
  first K.
- `bound_mode=clip_rescale|bounded|report` handles node values outside
  the bounds (default: the window's data range).  `clip_rescale`
  (default) clips them and restores the energy on the headroom,
  `bounded` refits with the bounds as constraints (`ls` only), and
  `report` leaves the values unchanged.

**Relation to the reference implementation.**  The method follows the
reference Chebyshev scheduling code of the method's paper (`ChebyLib`
and `ChebyInOutLP`).  Its points
are the Chebyshev–Lobatto extremes $x_i = \cos(\pi i/(n-1))$ mapped to
the stage window.  Lobatto is the default here too; Gauss nodes are
kept only for comparison.

The paper's LP variables are Chebyshev **coefficients** $c$, $m$ of
them with $m \le n$ samples.  Bounds hold at the sample points,
$c_{\min} \le A c \le c_{\max}$ with $A_{ij} = T_j(x_i)$, and
commitment rows are $c_{\min}u \le Ac \le c_{\max}u$.  Costs use
trapezoid weights $t$ on the points (`add_trap_cost`, $q = t^\top A$).
Ramps use the 3-point non-uniform difference with first-order ends
(`diffd_op`), which is gtopt's `ramp_formula = central2`.  Reservoir
dynamics are collocated with the spectral derivative,
$D v - q = 0$ with $`D = A\,\mathrm{diff}\,A^{-1}`$.  Bus and other row
duals are divided by each point's trapezoid weight
(`get_row_duals_dt`).

gtopt's block formulation is the same model when $m = n$.  The block
values are the point values $u = Ac$, and $A$ (the Lobatto
Vandermonde) is invertible.  So bounds become column bounds on $u$, and
costs become $`\sum_k w_k\,\mathrm{cost}\cdot u_k`$ with a per-block weight
$w_k$, the block duration.  gtopt divides duals by $w_k$ in the same
way.  Differences from the paper:

- The default weights are Clenshaw–Curtis (`durations=quadrature`).
  They are exact on the node polynomial, all positive on Lobatto
  points, and still diagonal.  The paper's trapezoid weights are
  `durations=trapezoid`.
- Storage uses the sparse recursion
  $`e_{k+1} = e_k + \text{flow}_k\,w_k`$.  The end-of-week total is
  then the exact quadrature of the flow, and intermediate levels are a
  first-order approximation.
  - The level $e_k$ refers to the block END
    $\tau_k = \sum_{j\le k} w_k$, not to the node $t_k$.  Each node
    lies inside its block $[\tau_{k-1}, \tau_k]$, but they can differ
    by 2.1 / 1.4 / 0.8 h at N = 64 / 96 / 168.
  - Taken at $\tau_k$, the level matches $\int_0^{\tau_k} f$ to about
    0.1–0.8 % of weekly throughput.  Taken at $t_k$, the error is
    1.4–6 %.
  - The reconstruction (`rebuild_level`) and the bound checks place
    levels at $\tau_k$.
  - The dense $S = VJV^{-1}$ (`cumulative_integration_matrix`) is exact
    at the nodes.  The paper's collocated spectral
  derivative, or the cumulative integration $V J V^{-1}$, is dense;
  it is a deferred option.
- The case $m < n$ (fewer coefficients than points, i.e. bounds
  enforced at more points than unknowns) needs coefficient columns,
  with dense rows $A_i c$, in gtopt.  It is a design note and is not
  implemented.

Trace data: the paper samples the hourly series at the points
(`get_t_values`).  Schedules go through `get_energy_coeffs`, an L1 fit
$\min \sum|Ac - y| + e_t$ with $Ac \ge 0$ and the trapezoid energy
$t^\top Ac - e_t = t^\top y$ ($e_t \ge 0$).  With $m = n$ that is
interpolation of the point samples.  It is available as `values=l1`,
solved with HiGHS:
- `l1_oversample=K` uses K·(N+1) sample points (the paper's demand
  variant uses 2);
- `l1_y=point|cell` takes the value at each point or the mean over its
  cell.

**Hourly reconstruction** (`plexos2gtopt.week_reconstruct`).  Node
solutions $u_k$ (generation, flows) become the interpolating polynomial
$g = \sum_j c_j T_j$ with $u = Vc$ and $V_{kj} = T_j(x_k)$.  Its hourly
or half-hourly cell means integrate to $\sum_k u_k w_k$ exactly,
because the LP weights are the interpolatory quadrature of the node
set.  The written duals are in \$/MWh (gtopt divides by
probability × discount × block duration), so the raw block duals are
$\lambda_k = p_k w_k$.

The price polynomial $p = \sum_j a_j T_j$ lives in the same N-dimensional
space and solves $G a = V^\top\lambda$, where
$`G_{ij} = \int T_iT_j\,dt`$ (closed form).  Then
$`\int p\,g\,dt = \lambda^\top u`$ exactly for every $g$ of the space:
revenues, congestion rents and total cost (Σ marginal value × quantity)
are preserved.  $V$ and $G$ are well conditioned: cond V ≈ 1.5 and
cond G ≈ 80–215 for N = 64–168.

Hourly prices are evaluations of $p$, and their discrete hourly revenue
sum differs from the exact integral only by the midpoint-rule
residual.  Alternatives are the hourly-grid adjoint $R^\top D p = \lambda$
(exact for the hourly sum; needs cells ≥ nodes) and naive interpolation
of the node prices (leaves a revenue gap).  Storage levels are
interpolated, and bound violations between nodes are reported.

The hourly means of energy-like quantities are identical to the paper's
`cheby2hour.py`, $`E = Z\,\tfrac{T}{2}\,B\,I\,A^{-1}`$ (tested to
1e-10).  The paper's `cheby_interpol.py` maps every output, duals
included, to hours by piecewise-linear interpolation of the node
values.  For energy-like quantities that does not keep the energy, and
for prices it is not dual-consistent.  It is available as
`method="linear"` for comparison.

The node, weight, value and ramp (`ramp_formula = central2`) definitions
follow the description of the method's reference paper and will be
matched to its equations once available.

**Storage and reservoirs.**  Batteries (existing and candidates) keep
`daily_cycle`: the period (day or week) cycle is closed even though
PLEXOS uses End Effects "Free".  Free would let a representative period
borrow energy from a non-consecutive one.  Reservoir volumes are a
state coupled across all stages with a free terminal volume at the
horizon end (no `efin`).  Storages with End Effects = Recycle or a
`Target Week` cycle within each period.  Hydro topology is the union
over the months, so units commissioned later (Snowy 2.0) keep their
water coupling.

**Expansion.**  Generation candidates expand in MW.  Storage
candidates expand power and energy together (`energy_power_ratio`).
ODP network augmentations remain decision variables; the
`--odp-augmentations` fixing applies to the dispatch converter only.

## 16. Related references

* `scripts/plexos2gtopt/DESIGN.md` — the original v0 design (CSV
  inventory, entity mapping, time model). Most P0/P1/P2/P3 items
  are implemented; the doc here is the operational truth.
* `docs/scripts/plp2gtopt.md` — sibling PLP converter; shares the
  proactive-tests + per-class writer architecture + `_comparison`
  contract.
* `docs/scripts/sddp2gtopt.md` — sibling PSR-SDDP converter; the
  PLEXOS layout was modelled after it (XML + per-class CSV).
* `docs/formulation/mathematical-formulation.md` — GTOpt LP/MIP
  formulation; the canonical reference for what every emitted
  element does at LP-build time.
* `include/gtopt/constraint_parser.hpp` — the AMPL-style
  expression parser that consumes `UserConstraint.expression`.
* `include/gtopt/{generator,line,battery,reservoir,turbine,waterway,reserve_provision,decision_variable,commitment}.hpp`
  + matching `_lp.cpp` — the GTOpt LP class catalogue (types,
  accessors registered via `add_ampl_variable`, schedule fields).
* `$GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/` — the
  canonical reference
  bundle the converter is exercised against in every release.

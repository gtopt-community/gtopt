# opendss2gtopt / gtopt2opendss

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Convert [OpenDSS](https://opendss.epri.com/) distribution circuits to
gtopt plannings, and write gtopt cases (with their solved dispatch) back
as OpenDSS scripts so an AC power flow validates gtopt's result.

- [What it does](#what-it-does)
- [Element mapping](#element-mapping)
- [Expansion studies](#expansion-studies)
- [Balanced equivalent](#balanced-equivalent)
- [gtopt2opendss and AC validation](#gtopt2opendss-and-ac-validation)
- [Validation results](#validation-results)
- [Test feeders](#test-feeders)
- [Limitations](#limitations)

## What it does

`opendss2gtopt` reads an OpenDSS master script with its own parser (no
OpenDSS engine is needed): `!` / `//` / `/* */` comments, `~` / `more`
continuations, `Redirect` / `Compile` (paths relative to the including
file, case-insensitive fallback), `New` / `Edit` with named and
positional properties, `like=`, `Class.name.prop=value` assignments,
`Set` options and in-line RPN values such as `XHL=(8 1000 /)`.  The
phase-coordinate circuit is reduced to gtopt's balanced single-phase
equivalent and written as a planning JSON plus a side-car
`<name>_phases.json` with the per-phase data (phase/node lists, phase
impedance and capacitance matrices, per-phase loads, transformer
windings, the OpenDSS elements merged into each branch).

```bash
opendss2gtopt --info IEEE13Nodeckt.dss                 # summary
opendss2gtopt IEEE13Nodeckt.dss -o ieee13              # DC OPF case
opendss2gtopt IEEE13Nodeckt.dss -o ieee13 \
    --network-model lindistflow --time-mode daily      # distribution case
```

| Option | Default | Effect |
|--------|---------|--------|
| `-i`, `--input` / positional | — | OpenDSS master `.dss` script |
| `-o`, `--output-dir` | circuit name | output directory |
| `--name` | circuit name | planning name |
| `--network-model` | `dc` | `lindistflow` adds bus voltage limits, reactive power, taps, capacitor banks and line charging (see the formulation's distribution section) |
| `--scaling` | `phase-count` | n-phase branch impedance: `phase-count` = 3/n × Z1, `pos-seq` = Z1 |
| `--time-mode` | `snapshot` | `daily` = 24 hourly blocks from the elements' `daily` (else `yearly`) LoadShapes |
| `--line-rating` | `norm` | branch limit from `normamps`, `emergamps` or `none`; a line without `normamps` gets OpenDSS's default, 400 A, with a warning: use `none` to reproduce a power flow |
| `--fixed-taps` | off | keep regulator taps fixed (no tap variables) |
| `--vmin` / `--vmax` | circuit `normvminpu`/`normvmaxpu`, else 0.95 / 1.05 | bus voltage limits [pu] |
| `--import-cost` | 50 | substation energy price [$/MWh] |
| `--export-sink` | off | add the `source_export` sink at the slack bus, so surplus DER can leave the feeder; implied by `--export-cap` > 0 or `--export-price` |
| `--export-cap` | feeder-head rating | reverse-flow (export) cap of the substation [MW]; 0 = no export |
| `--export-price` | `--import-cost` | value of an exported MWh [$/MWh]; 0 = worthless surplus (the losses then curtail it), < 0 = reverse-flow penalty |
| `--der-cost` | 0 | generator / PV energy cost [$/MWh] |
| `--demand-fail-cost` | unset | unserved-energy penalty [$/MWh]; unset, gtopt's default (1000) applies |
| `--loss-segments` | 16 with `lindistflow` | piecewise segments of the quadratic line losses (one segment, gtopt's default, is the secant at the full rating and overstates the losses of long rural feeders several-fold) |
| `--tie-switches` | `drop` | normally-open lines (`enabled=no`, or opened by an `Open Line.X` command): `drop` them, keep them as `switchable` ties (lindistflow; rated at the feeder-head rating), or convert them `closed` (in service; they may close loops) |
| `--ldf-loop-rows` | unset | lindistflow: write `model_options.ldf_loop_rows` (`off` / `auto`); unset on a meshed network, the converter warns that the loop flow split is undetermined |
| `--no-line-charging` | off | drop the line shunt capacitance |
| `--no-source-impedance` | off | slack directly on the source bus |
| `--reduce-series` | off | merge series line sections through buses with nothing attached (exact series impedance; fewer LinDistFlow buses) |
| `--study` | `none` | `vad` = VAD sizing study, `hosting` = PV hosting capacity ([expansion studies](#expansion-studies)) |
| `--growth` | 1.5 | `vad`: demand growth of the dimensioning year |
| `--vad-time` | `peak` | `vad`: peak day (USD/day), `typical` days of the dimensioning year (USD/yr) or `multiyear` (one stage per year and typical day, discounted; `--years`, `--growth-rate`) |
| `--typical-days CSV` | built-in | `vad`: `name,weight,load,flatten,pv` of the typical days |
| `--mip` | off | integer expansion modules |
| `--bess-usd-kwh` | 400 | `vad`: BESS overnight cost (assumption) |
| `--hosting-buses` | feeder end | `hosting`: PV candidate buses |
| `--line-candidates` | `parallel` | `vad`: a parallel circuit per section, or `replace`: a heavier conductor (impedance x0.5, rating x2; an assumption) that replaces the section (`Line.replaces`) |
| `--conductors R:Z:C[,...]` | `2:0.5:1` | vad, with `--line-candidates replace`: one alternative per entry (rating, impedance and cost factors on the default conductor cost per km), mutually exclusive per section (gtopt keeps Σα ≤ 1); the first keeps the `<line>_rc` name, the others `<line>_rc2`, ... |
| `--regulators K` | 0 | `vad`: line-regulator alternatives (+/-10 % tap, NREL unit cost) on K sections of the path to the feeder end |
| `--discrete-taps` | off | `vad`: the regulator candidates take 33 discrete tap positions (`Line.tap_steps = 32`) |
| `--capacitors K` | 0 | `vad`: switched capacitor banks (0.3 MVAr modules, NREL unit cost) at the K buses farthest from the source |
| `--serve-all-demand` | off | `vad`: hard demand (`Demand.forced`): the plan serves the whole load instead of shedding at CFLD; the case is infeasible when the candidates cannot hold the voltage band |
| `--shortlist-from DIR` | — | LP pre-screening: keep only the candidates the LP solution in `DIR` builds to at least `--shortlist-threshold` (0.05) of their size, plus line candidates within `--shortlist-hops` (1) sections of them; run it before the MIP |
| `--shortlist-keep-reactive` | off | pre-screening: keep every capacitor and regulator candidate whatever its LP fraction.  The LP relaxation of the replacement / candidate drop rows (big-M) can hold the voltage band with fractional builds and no reactive support, so a shortlist from LP fractions alone can be infeasible as a MIP even with all its candidates built.  From Python, `expansion.feasible_shortlist` checks the shortlist with every candidate built (`build_all_candidates`, an integer point of the MIP) and widens it hop by hop, up to the full set, until it is feasible |

## Element mapping

| OpenDSS | gtopt | Notes |
|---------|-------|-------|
| `Circuit` / `Vsource` | slack bus (`reference_voltage` = `pu`, `reference_theta` = 0) + `source` import Generator (`pmin` = 0) + with `--export-sink` the `source_export` Demand (`type` = `export`, `lmax` = `--export-cap`, `sink_price` = `--export-price`) | Thevenin impedance from `R1`/`X1` or `MVAsc3`/`x1r1` as a `source_impedance` line from `<bus>_src` |
| `Line` + `LineCode` | `Line` (`resistance`/`reactance` Ω at `voltage` kV) | sequence data, `rmatrix`/`xmatrix`/`cmatrix`, `kron=y`, units conversion between line and code; rating `√3·kV·normamps` |
| `Line` + `LineGeometry` + `WireData` | `Line` | modified Carson impedances and potential coefficients (Kersting ch. 4-5) with Kron reduction of the neutrals |
| `Line switch=y` | `Line type=switch` | the OpenDSS 1 mΩ switch model, no rating |
| line `C1`/`cmatrix` | Bus `shunt_q` (lindistflow) | half of `ω·C1·V²` at each end |
| `Transformer` (2 winding) | `Line type=transformer` | `%R` + `XHL` on the winding-1 kVA base, ohm referred to `bus_b`; `tap_ratio = tap₁/tap₂`; rating `normhkVA` |
| `Transformer` (3 winding) | three lines to a star bus | star impedances from `XHL`/`XHT`/`XLT` |
| single-phase units between the same buses (`bank=`) | one equivalent line | parallel impedance, summed rating |
| `RegControl` | `tap_ratio_min`/`tap_ratio_max` on the regulator line | taps optimised by gtopt (continuous, exact) under lindistflow |
| `Load` | `Demand` (`lmax`, `power_factor`) | kW + kvar / pf / kVA (last one set wins, as in OpenDSS), LoadShape profile |
| `Generator` | `Generator` | fixed pf, or `qmin`/`qmax` from `minkvar`/`maxkvar` for model 3 |
| `PVSystem` | `Generator type=pv` | `Pmpp × irradiance × %Pmpp`, `kvarMax`, daily profile |
| `Storage` | `Battery` | kWh, kW (`%Charge`/`%Discharge`), efficiencies, `%reserve`, `%stored` |
| `Capacitor` | Bus `shunt_q` (lindistflow) | rating at 1 pu of the bus base; switched banks at their present state |
| `LoadShape` | per-block `lmax` / `generator_profile` | in-line `mult`/`pmult` arrays |
| Fuse, Relay, Recloser, SwtControl, InvControl, monitors, meters | — | ignored (control loops are replaced by optimisation) |

The substation imports through the `source` Generator and, with
`--export-sink`, exports through the `source_export` Demand.  Without
it (the default) the feeder only imports and surplus DER is curtailed.
A gtopt Generator cannot absorb
power (a negative `pmin` is clamped to 0, with a warning), so reverse
flow needs its own sink: surplus DER leaves the feeder at
`--export-price` instead of being curtailed.  The sink (`sink_price`)
has no failure variable, so unused export headroom never shows as
unserved energy.

## Bus coordinates (map metadata)

`--buscoords-crs CRS` writes the WGS84 `lat` / `lon` of each bus from
the OpenDSS bus-coordinate file (the script's `BusCoords <file>`
command, or `--buscoords FILE`).  OpenDSS does not record the
reference system of those coordinates, so it must be stated:

| CRS | Meaning |
|-----|---------|
| `none` (default) | no positions written (the IEEE test feeders use an abstract drawing plane) |
| `lonlat` | `x` = longitude, `y` = latitude [deg, WGS84] |
| `latlon` | `x` = latitude, `y` = longitude |
| `utm:<zone><N\|S>` | UTM easting / northing [m] on WGS84, e.g. `utm:19S` for central Chile |

A pair outside the WGS84 range (e.g. a drawing-plane coordinate read as
`lonlat`) is an error.  The ideal source bus behind the source
impedance takes the source bus position.  Positions are pure metadata
for the GUI map view and the KMZ / GeoJSON exports
([input data §3.0](../input-data.md#30-geographic-metadata-optional)):
the LP is identical with or without them.

## Expansion studies

`--study vad` turns the LinDistFlow case (24 hourly blocks of the peak
day) into the sizing core of a Chilean VAD study: demand grown by
`--growth`, the NTD voltage band (±6 %) on every bus, a parallel-circuit
candidate on every line section (reconductoring / new circuit), the
substation transformer upgrade in modules, and a BESS non-wires
alternative at the feeder end.  Capex is annualised at one rate, the regulated
VAD rate (6 %, LGSE art. 182 bis) set as the social
`simulation.annual_discount_rate` with no per-candidate `wacc`, over the
asset lives of the VAD bases; COyM is a fixed O&M
share, energy and losses are priced at the PNP and unserved energy at
the long-duration outage cost (`opendss2gtopt/data/vad_params.json`,
public sources with URLs).  `--study hosting` adds zero-cost PV
candidates; the LP builds PV until a voltage or thermal limit binds.
`--mip` makes every module integer.  See
[distribution expansion](../methods/distribution-expansion.md).

`opendss2gtopt-vad-cascade PEAK.json -o case.json` turns a peak-day VAD
case into a multi-year one: `--years` (5) × typical days (a peak and a
normal day, `--blocks-per-day` 12), demand growing `--growth-rate`
(3 %) per year, each year discounted at the case's rate.  `--method
monolithic` writes one phase; `sddp` and `cascade` one phase per year
(installed capacity is the state between years).  `--cascade` picks the
levels: `lossless-mip` (LinDistFlow LP without losses → MIP, default),
`lp-mip`, `transport-mip`, `three` (transport LP → lossless LP → MIP) or
`reduced-mip` (a lossless LP on the trunk only, laterals with less than
`--keep-fraction` of the feeder load merged into their trunk bus, written
to `case_reduced.json`).  Every level states `model_options.lossless`:
`true` on the lossless LP levels, the case's value (`false` unless the
case is lossless) on `ldf_lp` and `mip`.  Cuts are inherited forever; every coarser
level is a relaxation of the next (see
[multi-year VAD](../methods/distribution-expansion.md#multi-year-vad-sddp-and-the-cascade)).

### Study drivers

The package installs further console scripts that build and run the
distribution studies and literature benchmarks of
[distribution expansion](../methods/distribution-expansion.md).  Each
prints its full option list with `--help`; the named section of that
page explains the study.

| Command | Purpose | Section |
|---------|---------|---------|
| `opendss2gtopt-vad-cascade` | Multi-year (phase = year) VAD case for monolithic, SDDP or cascade runs, from a peak-day `--study vad` case (above) | Multi-year VAD: SDDP and the cascade |
| `opendss2gtopt-vad-days` | Representative days matching the duration curves (Poncelet et al. 2017), peak day forced: `SERIES.csv -n DAYS -o OUT [--bins N] [--no-force-peak]` | Decomposed VAD study |
| `opendss2gtopt-vad-decomp` | Decomposed VAD study: feeders, substation, monolithic reference, two-pass and Benders (`FEEDERS... -w WORKDIR`; feeder specs `ieee123`, `ieee34`, `synth251@2` or a `.dss` path) | Decomposed VAD study |
| `opendss2gtopt-vad-stochastic` | Two-stage stochastic VAD on the LMP scenarios of a gtopt transmission run (mean-price and stochastic cases, VSS, EVPI): `VAD.json TRANSMISSION_OUT -o OUT` | Stochastic VAD: transmission prices and climate |
| `opendss2gtopt-atd` | Synthetic área-típica feeders, VAD study and comparison with the regulator's published VAD 2020-2024 results; sub-commands `fetch`, `params`, `build`, `run`, `compare`, `bench`, `design`, `stack`.  The public CNE / SEC files are downloaded at run time into `--data-dir` (never committed) | Synthetic área-típica feeders vs RE 908 |
| `opendss2gtopt-bench-itdep` | Integrated T&D expansion benchmark, 36-node system (Muñoz-Delgado et al. 2021); data downloaded at run time | Benchmark: integrated T&D expansion |
| `opendss2gtopt-bench-dep` | Multistage distribution expansion (DEP) validation cases from the DataPort 81n1-zp95 workbooks (Jooshaki et al., TPWRS 2022; 24-, 54-, 86-, 138-node systems), paper's network problem without the reliability terms: `WORKBOOK -o DIR`, then `--summarize OUT` | Study driver options below |
| `opendss2gtopt-bench-tsodso` | Coordinated T&D expansion benchmark (Moradi-Sepahvand et al.); data downloaded at run time | Benchmark: coordinated T&D expansion |
| `opendss2gtopt-td-decomp` | Benders decomposition of a mixed DC / LinDistFlow planning (one subproblem per transmission head) against the monolithic solve: `CASE.json [--gtopt BIN]` | [T&D decomposition](#td-decomposition-opendss2gtopt-td-decomp) below |

#### Study driver options

Defaults are those of the code; `--help` prints the same list.

`opendss2gtopt-vad-cascade`:

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT` (positional) | required | peak-day VAD planning JSON |
| `-o, --output OUTPUT` | required | output JSON |
| `--years YEARS` | `5` | Years (phases) |
| `--growth-rate GROWTH_RATE` | `0.03` | Yearly demand growth |
| `--blocks-per-day BLOCKS_PER_DAY` | `12` | Blocks per representative day |
| `--method {monolithic,sddp,cascade}` | `cascade` | monolithic writes one phase; sddp / cascade one phase per year |
| `--cascade {lp-mip,lossless-mip,transport-mip,three,reduced-mip}` | `lossless-mip` | Cascade level preset |
| `--max-iterations MAX_ITERATIONS` | `60` | SDDP / cascade iteration limit |
| `--keep-fraction KEEP_FRACTION` | `0.05` | reduced presets: keep buses with at least this share of the feeder load downstream (default: 0.05) |

`opendss2gtopt-vad-days`:

| Flag | Default | Description |
|------|---------|-------------|
| `SERIES` (positional) | required | CSV, one hourly column per class |
| `-n, --days DAYS` | `6` | days to select |
| `-o, --output OUTPUT` | required | Output file |
| `--bins BINS` | `40` | duration-curve levels |
| `--no-force-peak` | off | Do not force the peak day into the selection |

`opendss2gtopt-vad-decomp`:

| Flag | Default | Description |
|------|---------|-------------|
| `FEEDERS` (positional) | — | feeder specs `name[@seed][:shape]`: `ieee123`, `ieee34`, `synth251@2`, or a `.dss` path; shapes: `flat`, `residential`, `commercial`, `rural` |
| `-w, --workdir WORKDIR` | required | Work directory (cases and results) |
| `--gtopt GTOPT` | — | gtopt binary (default: GTOPT_BIN or PATH) |
| `--solver SOLVER` | `highs` | gtopt solver plugin |
| `--threads THREADS` | `1` | Solver threads |
| `--jobs JOBS` | `1` | feeder solves in parallel |
| `--lp-algorithm LP_ALGORITHM` | — | LP algorithm passed to gtopt (`-a`); default: the solver default |
| `--methods METHODS` | `monolithic,two-pass,benders` | Comma list of `monolithic`, `two-pass`, `benders` |
| `--mip` | off | integer candidates (MIP) |
| `--mip-gap MIP_GAP` | `0.001` | Relative MIP gap |
| `--tol TOL` | `0.001` | Benders relative gap |
| `--max-iter MAX_ITER` | `30` | Benders iteration limit |
| `--trust TRUST` | `0.1` | initial Benders box half-width (share of the head import) |
| `--price-iters PRICE_ITERS` | `0` | extra two-pass rounds at the upstream MV price |
| `--growth GROWTH` | `1.6` | Dimensioning demand growth |
| `--band BAND` | `0.06` | Voltage band: bus voltages within 1 ± band p.u. |
| `--head-pu HEAD_PU` | `1.03` | OLTC set point |
| `--mv-kv MV_KV` | `13.2` | common MV level (0 = keep each feeder's own kV) |
| `--sub-capacity SUB_CAPACITY` | `16.0` | existing MVA |
| `--sub-module SUB_MODULE` | `16.0` | module MVA |
| `--sub-modules SUB_MODULES` | `3` | Number of substation expansion modules |
| `--energy-price ENERGY_PRICE` | — | Energy price at HV [USD/MWh] (default: the regulated node price of the VAD parameters) |
| `--time-mode {peak,typical,multiyear}` | `peak` | peak day (USD/day), typical days (USD/yr) or multiyear (PV) |
| `--years YEARS` | `4` | multiyear horizon |
| `--growth-rate GROWTH_RATE` | — | multiyear yearly growth (default: growth^(1/years)-1) |
| `--typical-days TYPICAL_DAYS` | — | CSV name,weight,load,flatten,pv (weights sum to 365) |
| `--class-shapes CLASS_SHAPES` | — | CSV class,h1..h24 of customer-class load shapes |
| `--network NETWORK` | — | whole network to split: an OpenDSS .dss, a gtopt planning .json (already prepared) or 'mesh-example'; the radial subtrees become the subproblems, the (meshed) rest the upstream |
| `--network-shape NETWORK_SHAPE` | `residential` | class load shape of an OpenDSS --network |
| `--split-at SPLIT_AT` | — | comma-separated head buses of the decomposed subtrees |
| `--split-kv SPLIT_KV` | `1.0` | without --split-at: decompose every topmost radial subtree at or below this kV (default 1.0 = the LV feeders) |
| `--upstream UPSTREAM` | — | stand-alone upstream network (.json / .dss) the feeders attach to (needs --attach) |
| `--attach ATTACH` | — | feeder attachment buses tag=bus,... (with --upstream) |
| `--upstream-model {kirchhoff,lindistflow}` | — | upstream network model (default: lindistflow for the substation, kirchhoff for --network / --upstream) |
| `--fix-head-voltage` | off | lindistflow upstream: hold the attachment buses at --head-pu (always on for the default substation) |
| `--write-only` | off | write the monolithic and feeder cases, do not solve |
| `--json JSON` | — | results JSON |
| `--signed-head` | off | the head may export (P < 0): an export sink at `head_src`, a signed head adjustment in the Benders master, fixed export injections upstream |
| `--cut-form {accumulator,compact}` | `accumulator` | Benders cut rows: a per-block running sum, or one stage-scope row per cut with per-block coefficient profiles (single-stage cases) |

`opendss2gtopt-vad-stochastic`:

| Flag | Default | Description |
|------|---------|-------------|
| `VAD` (positional) | required | VAD planning JSON (e.g. a monolithic case) |
| `TRANSMISSION` (positional) | required | gtopt output dir of the transmission run |
| `--transmission-planning TRANSMISSION_PLANNING` | — | Planning JSON of the transmission run (stage / block calendar), when the output directory does not carry it |
| `--map MAP` | — | vad_generator,transmission_bus CSV |
| `--bus BUS` | — | transmission bus of every import generator |
| `--mode {auto,index,hour,rank,mean}` | `auto` | Time alignment of VAD and transmission blocks: `index`, `hour`, `rank`, `mean`, or `auto` |
| `--year-offset YEAR_OFFSET` | `0` | VAD year y takes the transmission hours of year y + offset |
| `--scenarios SCENARIOS` | — | k-medoids reduction: one K or a comma list (sensitivity) |
| `--export-cap EXPORT_CAP` | `0.0` | MW sold back at the LMP |
| `--climate CLIMATE` | — | realisation file (vad_scenarios) |
| `--manifest MANIFEST` | — | gtopt_weather weather_manifest.json (or build dir): the weather scenarios, linked to the price scenarios by uid |
| `--climate-rules CLIMATE_RULES` | — | JSON: manifest scenario (uid, name, weather year, default) -> multipliers |
| `--stochasticity STOCHASTICITY` | `joint` | comma list of price, climate, joint (one VSS/EVPI each) |
| `--risk {expected,cvar}` | `expected` | Objective: expected cost or CVaR |
| `--cvar-alpha CVAR_ALPHA` | — | CVaR confidence level (`--risk cvar`) |
| `--cvar-weight CVAR_WEIGHT` | — | CVaR weight in the objective (`--risk cvar`) |
| `-o, --output OUTPUT` | required | Output directory |
| `--write-only` | off | Write the cases, do not solve |
| `--no-ws` | off | skip the wait-and-see solves |
| `--gtopt GTOPT` | — | gtopt binary (default: $GTOPT_BIN, else this install's gtopt) |
| `--solver SOLVER` | `highs` | gtopt solver plugin |
| `--threads THREADS` | `1` | Solver threads |
| `--lp` | off | relax the integer expansion |

`opendss2gtopt-atd`:

| Flag | Default | Description |
|------|---------|-------------|
| `COMMAND` (positional) | required | design: base design (no solve) vs RE 908 by level; stack: VAD cost stack, losses and 2020-24 / 2024-28 tables from <work-dir>/comparison.json |
| `--bench-dir BENCH_DIR` | — | download dir of the SMART-DS / PNNL taxonomy benchmark files (default: <work-dir>/bench) |
| `--data-dir DATA_DIR` | per-user data folder | Public CNE / SEC files: a mirror (`cne/vad`, `sec/inventario_vnr`) or a flat dir written by `fetch` (default: `$GTOPT_VAD_DATA`, else a per-user data folder) |
| `--work-dir WORK_DIR` | `vad_atd` | case / result directory |
| `--atd ATD ...` | `1,2,3,4,5,6,7,8,9,10,11,12` | ATD (área típica) numbers to process |
| `--gtopt GTOPT` | — | gtopt binary (default: $GTOPT_BIN, else this install's gtopt) |
| `--solver SOLVER` | `cplex` | gtopt solver plugin |
| `--runner-prefix RUNNER_PREFIX` | — | command prefix of every gtopt run, e.g. 'runq --' for a shared solve queue (default: $GTOPT_RUNNER_PREFIX) |
| `--threads THREADS` | `4` | Solver threads |
| `--k K` | `3` | representative feeders per ATD |
| `--growth GROWTH` | `1.3` | dimensioning demand growth |
| `--calibration {sec,modelo}` | `sec` | Demand calibration source: SEC inventory or empresa modelo |
| `--mip-gap MIP_GAP` | `0.01` | Relative MIP gap |
| `--tx-sizing {peak,data}` | `peak` | MV/LV transformers sized to the design peak, or at least the ATD's average installed kVA |
| `--unit-costs {sec,modelo}` | `sec` | civil / equipment / SD unit costs from the reference company's SEC inventory or from the empresa modelo (consultant report, Cuadro 3-9) |
| `--mt-3ph-share MT_3PH_SHARE` | — | three-phase share of the MT km (default: SEC network lengths) |
| `--stack-year STACK_YEAR` | `2020` | RE 908 year of the 'stack' tables |
| `--no-typical-day` | off | peak day only |
| `--no-ac` | off | skip the OpenDSS AC check |
| `--feeder FEEDER ...` | — | run only these (1-based) |

`opendss2gtopt-bench-itdep`:

| Flag | Default | Description |
|------|---------|-------------|
| `-o, --output OUTPUT` | required | Output directory (writes `itdep36.json`) |
| `--data DATA` | — | folder of the 36-node workbook |
| `--data-file DATA_FILE` | — | use this workbook as is, without the SHA-256 check of the published file (modified or synthetic data) |
| `--dg` | off | existing + candidate DG |
| `--dg-q {zero,box}` | `zero` | reactive range of the wind DG: unity power factor (zero, a restriction of the paper's \|Q\| <= mu x S) or \|Q\| <= S (box, a relaxation) |
| `--conditions CONDITIONS` | — | keep the K longest operating conditions per season (reduced) |
| `--growth-scenarios GROWTH_SCENARIOS` | — | comma list of long-term scenarios to keep (default all: 1,2,3) |
| `--no-budget` | off | Drop the annual investment budget constraint |
| `--no-radiality` | off | Drop the radiality constraint (`ldf_radiality`) |
| `--name NAME` | `itdep36` | Case name |
| `--summarize SUMMARIZE` | — | gtopt output dir of the written case |
| `--budget BUDGET` | 36-node system's | annual investment budget [\$] |
| `--no-reference` | off | summary without Table II of the 36-node system (e.g. for the 334-node workbook) |

`opendss2gtopt-bench-dep`:

| Flag | Default | Description |
|------|---------|-------------|
| `WORKBOOK` | required | DataPort 81n1-zp95 input workbook |
| `-o, --output OUTPUT` | required | Output directory (writes `<name>.json`) |
| `--name NAME` | `dep` | Case name |
| `--system {24,54,86,138}` | — | paper system of the workbook: reference values of `--summarize` and, for 54, the existing branches of Fig. 2 |
| `--existing IDS` | — | comma list of existing branch ids |
| `--replaceable IDS` | — | comma list of replaceable existing branch ids (`all` = every existing branch) |
| `--vband VMIN,VMAX` | `0.95,1.05` | voltage band [p.u.] (the workbooks give none) |
| `--alternatives K` | all | keep the first K conductor / transformer options |
| `--load-unit {auto,MW,kW}` | `auto` | unit of the peak loads; `auto` = kW when the largest peak exceeds 100 |
| `--no-radiality` | off | Drop the radiality constraint (`ldf_radiality`) |
| `--no-switch-emulation` | off | do not let built or replaced switchable sections be opened |
| `--summarize OUT` | — | print the cost split and the plan of a gtopt run of the written case (vs the paper with `--system`) |

`opendss2gtopt-bench-tsodso`:

| Flag | Default | Description |
|------|---------|-------------|
| `-o, --output OUTPUT` | required | Output directory |
| `--data DATA` | — | unpacked archive dir (default: download into OUTPUT/data) |
| `--variant {reduced,bes}` | `reduced` | Benchmark variant: reduced system or with battery storage (`bes`) |
| `--candidate-kvl {builtin,line-commitment}` | `builtin` | voltage law of unbuilt candidate circuits: gtopt's candidate_line_kvl_disjunctive (default) or the LineCommitment workaround |
| `--coordinated` | off | T&D study: transmission + 4 feeders, decomposed |
| `--feeder-model {lindistflow,dc}` | `lindistflow` | Network model of the feeders: LinDistFlow, or DC power flow like the transmission |
| `--gtopt GTOPT` | — | solve with this gtopt binary |
| `--solver SOLVER` | `highs` | gtopt solver plugin |
| `--threads THREADS` | `2` | Solver threads |
| `--jobs JOBS` | `4` | Parallel solves |
| `--methods METHODS` | `two-pass,benders` | Comma list of `two-pass`, `benders` |
| `--max-iter MAX_ITER` | `20` | Benders iteration limit |
| `--lp` | off | LP relaxation study |
| `--signed-head` | off | `--coordinated`: feeders may export to transmission (substation window [−4, 4] MW instead of [0, 4] MW) |
| `--paper-ops` | off | add the paper's ramp limits, flexible-ramp reserve, wind curtailment cap and BES mode exclusivity (uncoordinated case) |
| `--summarize SUMMARIZE` | — | gtopt output dir of the written case: print the totals |

`opendss2gtopt-td-decomp`:

| Flag | Default | Description |
|------|---------|-------------|
| `CASE` (positional) | required | mixed DC / LinDistFlow planning JSON |
| `-o, --output OUTPUT` | `td_out` | output directory (`td_result.json`, `work/` with every solve) |
| `--gtopt GTOPT` | `$GTOPT_BIN` | gtopt binary of a build tree |
| `--solver SOLVER` | — | gtopt solver plugin |
| `--threads THREADS` | `1` | solver threads per solve |
| `--jobs JOBS` | `1` | parallel subproblem solves |
| `--mip-gap MIP_GAP` | `1e-09` | relative MIP gap |
| `--methods METHODS` | `monolithic,decomposed` | comma list of `monolithic`, `decomposed` |
| `--lp` | off | relax every integer column |
| `--unsigned-head` | off | head flow is an import only (P ≥ 0); default signed |
| `--group-by {head,component}` | `head` | one subproblem per transmission head bus, or per connected distribution component |
| `--d-invest {sub,master}` | `sub` | distribution investments in the subproblems, or as master columns pinned in the subproblems |
| `--scenario-blocks N` | — | blocks per scenario group: one α per (subproblem, group) (needs `--d-invest master`) |
| `--cut-form {compact,accumulator}` | `compact` | one stage-scope row per cut, or a per-block running sum |
| `--integer-cuts {lp,strengthened}` | `lp` | cuts of integer subproblems: LP relaxation, or strengthened with the MIP intercept of the priced subproblem |
| `--no-final-mip` | off | stop at the LP-cut bound |
| `--lagrangian` | off | report the Lagrangian dual bound at the incumbent's head prices |
| `--no-trust` | off | no box trust region |
| `--trust-frac F` | `0.5` | initial box half-width (share of the head flow range) |
| `--max-iter N` | `60` | iteration limit |
| `--tol TOL` | `1e-06` | relative LB / UB gap |
| `--spill-cost`, `--deficit-cost` | `demand_fail_cost` | subproblem recourse prices [USD/MWh] |
| `--budget-penalty P` | `1000` | elastic budget share in a subproblem [USD per USD over] |
| `--no-price-cuts` | off | no priced cut at the master head prices per iteration |
| `--no-radiality` | off | drop `ldf_radiality` (LP comparison) |

### T&D decomposition (`opendss2gtopt-td-decomp`)

The tool splits a mixed planning (`network_model` DC on the
transmission buses, `lindistflow` below `ldf_voltage_max`) at the
boundary branches and solves it by Benders:

- **Master**: the DC buses, transmission lines and their candidates,
  everything connected at a DC bus, the signed head flow
  `P = import − export` of every boundary bus, and one value-function
  column α per subproblem (`--scenario-blocks`: per subproblem and
  scenario group).
- **Subproblems**: the distribution components, grouped by the
  transmission bus they hang from (`--group-by head`).  Each gets a copy
  of its head bus as root, the head flow pinned at the master value, and
  a deficit generator / spill sink as complete recourse.  The cut slope
  of block `t` is `−λ_t · w_t` (`λ` the head bus `balance_dual` in
  USD/MWh, `w_t` = duration × probability × discount); it holds for
  imports and exports alike.
- **Coupling rows**: a user constraint over both zones (e.g. a common
  investment budget) becomes a master column per subproblem; the
  subproblem holds its share as an elastic row (`--budget-penalty`).
  With `--d-invest master` the distribution candidates themselves are
  master columns (integer when `integer_expmod`), pinned in the
  subproblems through raw rows; the subproblems are then LPs and the
  loop is exact for integer plans.  Radiality adds, in the master, the
  spanning-forest edge count and a reach row per bus only candidates
  connect; a plan that still fails the check gets a no-good cut.
- **Bounds**: the master gives the lower bound; the upper bound is the
  better of the trial point (master transmission cost + subproblem
  values) and the price-directed point (the master with its head flows
  fixed at the priced subproblems' responses).  A box trust region
  stabilises the trial; after a null step the next trial is the free
  master point.  Priced subproblems at the master head prices add a
  Lagrangian cut per iteration.
- **Integer subproblems** (`--d-invest sub`): LP-relaxation cuts, then
  each subproblem solved as a MIP at the final master point, its plan
  fixed and the head flows re-optimised; the result reports the LP-cut
  bound and the gap.

Outputs are written at `output_precision = full`: a cut slope at a
recourse price (deficit / spill) turns the float32 rounding of the head
flows into a visible cut error.  `td_result.json` holds both objectives,
the LB / UB history, the plans, the master size and the wall time and
peak RSS of every solve.

## Balanced equivalent

gtopt's distribution model is single-phase-equivalent: one bus voltage,
total three-phase P and Q per branch.  A branch with `n` phases gets the
positive-sequence impedance `Z1 = mean(Zii) − mean(Zij)` (OpenDSS's
`MakePosSeq` rule).  With the default `phase-count` scaling `Z1` is
multiplied by `3/n`: a single-phase lateral carrying `P` then has the
per-unit voltage drop of its loaded phase (`2·R₁₁·P/V_ph² =
2·(3R₁₁)·P/V_LL²`).  Bus base voltages are propagated from the source
through lines and transformer windings (single-phase wye windings are
line-to-neutral) and snapped to `Set voltagebases`.

## gtopt2opendss and AC validation

`gtopt2opendss` writes a balanced three-phase OpenDSS image of a gtopt
case: the slack bus is the `Vsource`; a line with equal bus kV and no tap
is a `Line` (`r1 = r0`, `x1 = x0`, no charging); a transformer, a tapped
line or a kV change is a two-winding wye-wye `Transformer` whose per-unit
impedance reproduces the line's ohms at `bus_b` (`taps = [1, 1/tap]`);
demands are constant-PQ loads, generators fixed generators, capacitors
and bus shunts `Capacitor`s; `Set ControlMode=OFF`.  With `--results`
the solved `load`, `generation`, `qgen`, capacitor `reactive`, line
`tap` and expanded capacity of `--block` are used.  `--solve` runs the
AC power flow with [`opendssdirect.py`](https://pypi.org/project/opendssdirect.py/)
(install the `opendss` extra: `pip install "./scripts[opendss]"`) and,
for a LinDistFlow run, prints gtopt's voltage error against OpenDSS.

```bash
gtopt2opendss ieee13/ieee13.json -o ieee13.dss
gtopt2opendss ieee13/ieee13.json -r ieee13/out --block 1 --solve
```

A built replacement alternative (`replaces`) takes the place of its
line in the image, and a `capacitor_array` bank enters with its solved
steps.  `--tighten OUT.json` (with `--results` and `--solve`) writes the
planning with `vmin_pu` raised, at every bus where the AC voltage is
below LinDistFlow's, by that gap (plus `--tighten-extra`): re-solving
gtopt with `OUT.json` removes the far-end optimism of the lossless
voltage drop (see [Distribution expansion](../methods/distribution-expansion.md)).

### Sequential LP against OpenDSS (`gtopt2opendss slp`)

`gtopt2opendss slp CASE.json -w WORKDIR` runs the sequential LP with
OpenDSS as the AC oracle: solve gtopt, AC power flow of every block
(`--blocks all|peak|1,5,12`; unsolved blocks reuse the nearest-load
solved block scaled by the load ratio²), write the AC terms LinDistFlow
neglects into the case (`Line.ldf_drop_offset` = ±|z|²ℓ/V²,
`Line.ldf_ploss_*` / `ldf_qloss_*` = rℓ / xℓ at the receiving end,
`Capacitor.ldf_vsq` = |V_AC|²) and re-solve, until max \|V_LDF − V_AC\|
< `--tol-v` (1e-4 p.u.) and the objective moves less than `--tol-obj`.
A MIP is solved once; its plan is then fixed (built candidates become
existing lines, unbuilt ones are dropped; `--operational relax` also
relaxes switches / discrete taps / capacitor steps) and the loop runs on
the LP (`--resolve-mip` re-solves the MIP instead).  `--loss-mode ac`
(default) books the AC loss as a constant and turns the PWL loss model
off; `model` keeps the PWL and books only the difference.  `--damping`
under-relaxes the AC terms.  Writes `slp_report.json` (per iteration:
objective, max / mean \|ΔV\|, worst bus, time, whether the plan
changed) and `-o` the corrected case.  Exit 0 converged, 2 not
converged.

| `gtopt2opendss` option | Meaning |
|------------------------|---------|
| `-o`, `--output FILE` | output `.dss` (default `<planning stem>.dss`) |
| `-r`, `--results DIR`, `-b`, `--block N` | solved dispatch and the 1-based block to export (default 1) |
| `--frequency HZ` | base frequency (default 60) |
| `--solve` | AC power flow with `opendssdirect.py` |
| `--tighten OUT.json` | with `--solve` and `--results`: raise `vmin_pu` by the LinDistFlow-minus-AC voltage gap where AC is lower (`--tighten-extra` adds a margin; `--tighten-vmax` also lowers `vmax_pu` where AC is higher) |
| `-l`, `--log-level`, `--no-color`, `-V`, `--version` | logging and version |

| `gtopt2opendss slp` option | Meaning |
|----------------------------|---------|
| `-w`, `--workdir DIR` | directory of the runs |
| `--gtopt BIN`, `--solver NAME`, `--mip-gap X`, `--gtopt-arg ARG` | gtopt binary and arguments |
| `--max-iter N`, `--tol-v X`, `--tol-obj X`, `--damping X` | loop control (8, 1e-4, 1e-4, 1) |
| `--blocks {all,peak,LIST}` | AC-checked blocks |
| `--loss-mode {ac,model}` | AC losses replace the loss PWL, or book the difference |
| `--no-q-loss`, `--no-drop-offset`, `--no-capacitor-vsq` | drop one AC correction term |
| `--resolve-mip`, `--operational {relax,keep}` | MIP handling (above) |
| `-o FILE`, `--report FILE` | corrected case and iteration report |

```bash
gtopt2opendss slp ieee13/ieee13.json -w /tmp/slp13 --solver cplex \
    --blocks peak --max-iter 8 -o ieee13_ac.json
```

The same loop runs inside gtopt, with the in-process AC power flow as
the oracle, under `model_options.ldf_ac_check = "slp"`
([§5.6 bis](../formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network));
the OpenDSS path is its external reference.

## Validation results

Balanced equivalent against the original phase-coordinate OpenDSS
solution (regulator taps set to the bank average of the original
solution; `opendss2gtopt/tests/test_ac_feeders.py`):

| Feeder | max \|ΔV\| [pu] | mean \|ΔV\| [pu] | losses original → equivalent [kW] |
|--------|-------------|--------------|-----------------------------|
| hand-made `tiny_feeder.dss` | 0.0045 | 0.0011 | 18.9 → 17.3 |
| IEEE 4-bus Y-Y balanced | 0.0001 | 0.0000 | 569.2 → 567.7 |
| IEEE 13-bus | 0.0295 | 0.0045 | 112.4 → 99.7 |
| IEEE 34-bus (Mod 1) | 0.0103 | 0.0017 | 273.5 → 277.5 |
| IEEE 123-bus | 0.0189 | 0.0035 | 96.0 → 89.7 |

The balanced 4-bus case validates the impedance and transformer
modelling (0.01 % voltage error, 0.3 % loss error); on the unbalanced
feeders the residual is the unbalance itself (worst on single-phase
laterals: 611 on the 13-bus, 85/59 on the 123-bus), plus the original's
constant-impedance / constant-current load models that the equivalent
keeps constant-PQ.

## CSV feeders (IEEE European LV layout)

Some public feeders ship as tables, not as a `.dss` script.  This
includes the IEEE PES European Low Voltage Test Feeder (906 buses) and
its 116-bus reduced model (IEEE DataPort
[0d2n-j565](https://doi.org/10.21227/0d2n-j565)).  When the input is a
directory holding a `Lines.csv` / `Lines.xlsx`, `opendss2gtopt` reads
these files with `opendss2gtopt.csv_feeder`:

- `LineCodes`, `Lines`, `Loads` and `LoadShapes`, plus `Source`,
  `Transformer`, `Buscoords` and the per-shape profile CSVs in
  `Load Profiles/` or `Load_Profiles/`.
- Any table may be `.csv` or `.xlsx`; rows starting with `#` are
  comments.

The tables are written as an OpenDSS script and parsed like any other
input.  The same text runs in OpenDSS, so OpenDSS gives the reference
power flow.  Mapping:

- `ISC3` / `ISC1` [A] become `MVAsc3` / `MVAsc1` = √3·kV·I/1000.
- The transformer's `% resistance` is the total `%LoadLoss`.
- A load on bus `34` with `phases = B` goes to node `34.2`.
- `useactual` kW shapes are normalised to their peak, with
  `kW` = the peak.

On the 906-bus feeder, the generated script reproduces the OpenDSS
distribution's own `LVTestCase` within 5e-8 p.u.

```bash
opendss2gtopt European_LV_CSV/ -o eulv --network-model lindistflow \
  --phase-model per-phase
```

## Per-phase (decoupled) model

`--phase-model per-phase` (`opendss2gtopt.phase_split`) replaces the
balanced equivalent with **one network per phase** for every bus below
the source voltage:

- buses `<bus>_a`, `<bus>_b`, `<bus>_c`;
- one branch per phase conductor;
- each single-phase load on its own phase.

A phase branch carries `3·Z` at the line-to-line base, so gtopt's
squared voltage of `<bus>_a` is the phase-A phase-to-neutral voltage in
p.u.  `Z` is chosen with `--phase-impedance`:

- `self` (default) uses `(2 Z1 + Z0)/3`.  It is exact when the current
  returns through the neutral, i.e. one loaded phase.
- `pos-seq` uses `Z1`, which is exact for balanced currents.

Transformers use `3·Z1` per phase.  Three-phase loads and DER are
shared equally over their phases.  The MV side stays balanced.

Not modelled by `per-phase`: the mutual coupling `Zm = (Z0 − Z1)/3`.
The decoupled model therefore misses the neutral-shift rise on lightly
loaded phases.

### Coupled three-phase model (`--phase-model coupled`)

`--phase-model coupled` writes the same per-phase network plus, on each
phase line of a line with a phase matrix, its row of `Z_abc`:
`ldf_phase` and, per other phase conductor, `ldf_mutual_lines`,
`ldf_mutual_resistance` / `ldf_mutual_reactance` (`3·Z_φψ` at the
line-to-line base, like the self term).  It sets
`model_options.ldf_phase_model = "coupled"`, gtopt's three-phase
LinDistFlow (Gan & Low, PSCC 2014; Arnold et al., PES GM 2016;
[design](../design/three-phase-lindistflow.md)).  It needs
`--phase-impedance self` (the default) and is incompatible with
`--reduce-series`.  Transformers and switches stay uncoupled.

### Validation: European LV feeder (`opendss2gtopt.bench_eulv`)

`bench_eulv` has three subcommands:

- `build` writes the case at chosen minutes (`--minutes 1,566,1440`)
  or in averaged windows (`--block-minutes 60`).
- `reference` runs OpenDSS (needs the optional `opendssdirect.py`).
- `compare` reads gtopt's `vsq_sol` / `vac_sol`, or compares two
  references.

Max \|ΔV\| against OpenDSS, in p.u. over the 55 load phases.  Minute 566
is the peak; OpenDSS's range there is 0.9927–1.0601 p.u.:

| model | min 1 | min 566 | min 1440 | 24 hourly means |
|---|---|---|---|---|
| balanced equivalent | 0.0004 | 0.0381 | 0.0021 | — |
| per-phase (`self`) | 0.0006 | 0.0200 | 0.0023 | 0.0102 |
| coupled (expected, closed form of the same rows) | 0.0001 | 0.0007 | 0.0004 | — |

- **Reduced model.**  The 116-bus reduced model matches the 906-bus
  feeder within 1.8e-6 p.u. in OpenDSS, and gives the same gtopt errors.
- **AC check.**  gtopt's own AC check is within 1e-4 p.u. of the
  per-phase LinDistFlow voltages.  The residual error of `per-phase` is
  therefore the missing phase coupling, which `coupled` restores.
- **Undervoltage.**  At the peak, the per-phase model's minimum voltage
  is 0.9868 p.u. (conservative); OpenDSS gives 0.9927 p.u.  The balanced
  model's 1.0274 p.u. would miss the low voltage.

Cases: `cases/eulv116_ldf` (per-phase, tier-A e2e) and
`cases/eulv116_ldf3ph` (coupled, checked against OpenDSS at 2e-3 p.u.).
The IEEE 13-node feeder under `coupled` is tested against OpenDSS in
`opendss2gtopt/tests/test_ldf3ph_ieee13.py` (0.025 p.u. band; closed
form 0.012–0.021 p.u. against 0.071 p.u. decoupled).

## TSO–DSO flexibility region (`opendss2gtopt.bench_flex`)

`bench_flex` computes the P–Q flexibility region at the substation
(TSO→DSO).  Its inputs are:

- the 24 h load / PV `.mat` profiles of IEEE DataPort
  [bphb-a466](https://doi.org/10.21227/bphb-a466);
- the Baran & Wu feeders from MATPOWER `case33bw` / `case69` (through
  `mpdist2gtopt.matpower`).

The 44-bus network of the dataset is not public; only its profiles
load (`info`).

The region is convex, so the LP recovers it by **support points**.  For
each of N directions θ, gtopt maximises `cos θ·P + sin θ·Q`, with the
PV units free to curtail and to supply Q inside `P² + Q² ≤ S²`.  The
hull of the optimal exchanges approximates the region from inside.
gtopt prices only active power, so the interface Q uses two
fixed-power-factor pricing units (`Q = ±1000 P`) at the slack.  The
series losses are priced (`loss_thermal_cost` = 30 $/MWh) so that a
direction that pays for import cannot use phantom losses.  Without
that price, the first run reported 13.2 MW of "import" into a 3 MW
feeder.

```bash
python -m opendss2gtopt.bench_flex sweep --mat 'Input Data.mat' \
  --buses 33 --directions 16 --gtopt $GTOPT_BIN -o /tmp/flex33
```

Results with 16 directions:

| network | hour | P [MW] | Q [MVAr] | area [MW·MVAr] |
|---|---|---|---|---|
| 33-bus | 15 | −4.24 … 2.71 | −5.28 … 7.87 | 54.7 |
| 69-bus | 14 | −3.99 … 2.94 | −5.39 … 9.07 | 78.5 |

At night the P range is a single point (only fixed load).  The Q range
there comes from the inverters' full rating at P = 0, an assumption;
`--no-pv-q` removes it.  Case: `cases/flex33bw` (the max-export
direction, tier-A e2e).

## Test feeders

The IEEE feeders are not committed (their redistribution terms are not
stated).  `opendss2gtopt.feeders.feeder_path("ieee13")` reads them from
`$GTOPT_OPENDSS_FEEDERS` (a directory laid out like OpenDSS's
`Distrib/IEEETestCases`) or downloads them once into
`~/.cache/gtopt/opendss-feeders` from the
[DSS-Extensions mirror](https://github.com/dss-extensions/electricdss-tst);
`GTOPT_OFFLINE=1` forbids the download and the AC tests skip.
`opendss2gtopt/tests/data/tiny_feeder.dss` is a hand-made feeder written
for these tests.

## Limitations

- Balanced single-phase equivalent, per-phase decoupled networks
  (`--phase-model per-phase`), or the coupled three-phase LinDistFlow
  (`--phase-model coupled`, balanced-voltage approximation: the phase
  voltages are taken 120° apart).  Delta loads are shared over their
  phases as wye loads.
- Load models other than constant PQ (models 2-8, ZIP, CVR) are written
  as constant PQ; voltage-dependent behaviour is not represented.
- Control loops (RegControl bands and LDC, CapControl settings, InvControl
  volt-var / volt-watt) are replaced by gtopt's optimal taps, capacitor
  steps and reactive dispatch; time delays and deadbands are dropped.
- File-based LoadShapes (`mult=(file=...)`, `csvfile`), series
  capacitors, transformers with more than three windings and AutoTrans
  are not converted (a warning is logged).
- Line charging and the slack's Thevenin impedance are kept; transformer
  no-load losses and magnetising branches are not.

# leap2gtopt — LEAP energy models to a gtopt energy balance

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`leap2gtopt` converts a [LEAP](https://leap.sei.org) (Low Emissions
Analysis Platform, SEI) energy model into a gtopt multi-carrier,
long-term case: final-energy demand per sector × carrier over the
model years, the electricity carrier at **level 1** (one national
node, one block per time slice), natural gas and hydrogen on their
native gtopt nodes, and the LEAP transformation processes as
generators / converters where gtopt has the element.  It also reads
the solved case back as a national energy balance and compares it
with LEAP's own results and with external statistics.

Elastic demand and fuel substitution are later steps; this converter
reproduces LEAP's exogenous demand (D0) and lets gtopt serve it.

## Usage

`leap2gtopt --version` prints the version.

```bash
leap2gtopt convert EXPORT.xlsx [MORE.xlsx | DIR ...] -o CASE_DIR \
  [--scenario NAME] [--list-scenarios] [--scenario-parent CHILD=PARENT] \
  [--years 2024-2044] [--base-year 2017] \
  [--slices leap|annual|SLICES.xlsx] [--load-shape SHAPE.json] \
  [--electricity-level 1] [--sheets "All Data" ...] \
  [--fuel-map FUELS.json] [--activity-links LINKS.json] [--no-auto-links] \
  [--default-energy-unit GJ] [--name NAME] [--discount-rate 0.06] \
  [--demand-fail-cost 1000] [--backstop-cost 200] [--gas-gj-per-km3 37.3] \
  [--no-expansion] [--compress-csv {auto,never,always}]
leap2gtopt balance CASE_DIR [--output-dir DIR] [--reference REF.csv] [--out BAL.csv]
leap2gtopt inspect AREA.leap | EXPORT.xlsx ...
leap2gtopt fetch-freedonia [--out DIR] [--pdf FILE] [--run] [--gtopt-bin GTOPT]
```

`convert` writes, in `CASE_DIR`:

| File | Content |
|------|---------|
| `<name>.json` + `input/<Class>/<field>.parquet` | the gtopt planning (Parquet long form `scenario, stage, block, uid, value`) |
| `d0.parquet` | final energy [TJ] per year × sector × fuel × route |
| `final_energy.parquet` | the same per LEAP branch × region (`DEMAND_COLUMNS`) |
| `leap2gtopt_manifest.json` | element → sector / fuel / unit factor, pending carriers, backstops |
| `leap2gtopt_issues.json` | everything the converter could not map, grouped by kind |
| `leap_check.csv` | D0 vs LEAP's own results export, when one is among the inputs (`leap_check.csv.zst` when >= 4 KiB, `--compress-csv auto`; [Compressed CSV files](../input-data.md#compressed-csv-files)) |

Then run gtopt in `CASE_DIR` and `leap2gtopt balance CASE_DIR`
(writes `balance.csv`: `year, carrier, flow, item, value_tj, source`
with flows `TFC`, `UNMET`, `TRANS_IN`, `TRANS_OUT`, `SUPPLY`;
`source` is `lp` for flows gtopt solved and `d0` for carriers that
pass through unsolved).  `--reference` takes a CSV
`year, carrier, value_tj` (e.g. a national energy balance) and writes
the relative differences.

## LEAP data formats and the input route

| Route | Status |
|-------|--------|
| (a) read the `.leap` area directly | **not possible**: see below; `inspect` reports what is inside and `convert` stops with export instructions |
| (b) LEAP's Excel exports | **chosen** |
| (c) the LEAP COM API (`LEAP.LEAPApplication`) | Windows only, needs a licensed LEAP running; not used, but a user with LEAP can produce (b) with it |

**The `.leap` area file** is a ZIP archive.  Every member is
AES-256 encrypted (ZIP method 99, general-purpose flag bit 1) with a
key held by the LEAP program.  Inside are NexusDB tables (`*.nx1`,
including the `$SQL$*` system tables, plus `nxtrans.cfg`), binary
results caches (`Results-S<n>R<n>.bin`), backups
(`_Backup/*.zip_Safe`) and `AreaSettings.ini`.  The converter
does not decrypt it, and it does not reimplement the NexusDB format.

**Exports read by the converter** (`.xlsx`, `.xlsm` or `.csv`; give
files or directories, read recursively):

1. *Analysis → Export to Excel* ("All Data").  Row 1 reads
   `Area: <name> Ver: 2`, and the header row has the columns
   `BranchID, VariableID, ScenarioID, RegionID, Branch Path, Variable,
   Scenario, Region, Scale, Units, Per...`, followed by either
   - `Expression` and `Level 1..N`, or
   - `Method` and one column per year.

   `Scale` + `Units` + `Per...` combine into one unit
   (`Thousand` + `Tonne`, `GJ` / `Tonne`).  Scenario 1 is
   *Current Accounts*.  The export has no scenario inheritance, so add
   it with a `Scenario, Parent` table (any sheet) or with
   `--scenario-parent CHILD=PARENT`.
2. Sector workbooks with a "Datos LEAP" import sheet (the layout used
   by national planning studies).  The columns are
   `Rama, Rama 1..N, Combustible, Nombre, Unidades, Escenario, Región,
   <years>`.  The variable names are in Spanish, `Ambos` = all
   scenarios, and regions are numbered or `CL`.
3. A long table `Branch, Variable, Scenario, Region, Units, Year,
   Value` (CSV).
4. *Results* view exports.  Four title lines (`variable`,
   `Scenario: X, <filters>`, `Branch: path`, `Units: ...`), then a
   header row of `<dimension>, <years>`.  These are not inputs: they
   feed `leap_check.csv`.
5. Optional `Slice, Hours` (or `Fraction` in %) and `Scenario,
   Parent` tables.

Header detection is by column name (English or Spanish), not by
position.  Workbooks whose cells are formulas saved without cached
values read as empty.  The reader warns about them; recalculate and
save the workbook, e.g. `soffice --headless --convert-to xlsx
--outdir OUT FILE.xlsx`, into a separate directory.

**Expressions.**  The supported subset is:
- numbers, `%`, `+ - * / ^` and parentheses;
- `Interp` / `Data`, with an optional trailing growth rate after the
  last point;
- `Step`;
- `Growth(r)`;
- `GrowthAs(Branch, elasticity)`;
- branch references such as `Key\GDP[unit]` and `Branch:Variable`;
- `Remainder(100)` among sibling shares.

`Interp` / `Step` whose first year is after the base year start from
the base-year value: `Interp(2040, 45)` runs from Current Accounts to
45 in 2040.  `,` and `;` are both accepted as separators.  An expression outside
the subset, for example `LinForecast` or `YearlyShape`, drops that
record and is reported.  The base year uses Current Accounts.  A
scenario expression applies from the year after the base year, and
values hold flat after their last year.

## Mapping

| LEAP | gtopt |
|------|-------|
| years | one stage per year (`--years` selects) |
| time slices | blocks `<year>_<slice>` (duration = slice hours); `--slices annual` = one 8760 h block |
| scenario (+ parents) | one case per conversion (`--scenario`; default Current Accounts only) |
| demand tree, electricity | one `Demand` per sector on bus `ELEC` (`lmax` per block = MWh × load share / hours; `--load-shape` gives the per-slice share, default proportional to hours) |
| demand tree, natural gas | one `GasDemand` per sector on `GAS` (km³/h, `--gas-gj-per-km3`) |
| demand tree, hydrogen | `HydrogenDemand` when a LEAP process makes hydrogen; otherwise pending |
| demand tree, other fuels | **pending** carriers: kept in `d0.parquet` and passed through in the balance (`source = d0`) |
| electricity-generation processes | `Generator` (exogenous capacity per stage, VOM + feedstock cost as `gcost`, `CapacityProfile` for availability < 100 %, capital cost / lifetime → expansion unless `--no-expansion`); gas feedstock → `GasTurbine` (heat rate from efficiency) |
| electricity → hydrogen processes | `CarrierConverter` |
| resources (import / indigenous cost) | `GasSupply` cost for gas; fuel cost in the generator `gcost` for pending fuels |
| no process for a carrier | a backstop (`--backstop-cost` $/MWh), listed in the manifest |

**Demand walk.**  The converter evaluates each branch per region and
year, the way LEAP does:
- activity levels multiply down the tree: absolute at the top,
  % below.  Compound units cancel as in LEAP: `Million Person` above
  `Passenger-km/Person` gives million passenger-km;
- a branch with no activity of its own takes it from a Key Assumption
  named after it, for example `Industria\Cemento` from
  `Producción Cemento`, or `Casa\...\PRE2000` from `CASA_PRE2000`.
  The key must sit at or above the branch's level, and the link is
  skipped when the subtree states its own absolute activity.
  `--activity-links` overrides these links, and `--no-auto-links`
  turns them off;
- the method is the first intensity found going down the tree:
  - `Total Energy`;
  - final energy intensity × fuel shares;
  - useful energy intensity × shares ÷ the efficiency at the leaf.

  The most specific scenario in the inheritance chain wins;
- the fuel is the leaf name or the `Combustible` column, resolved
  through `data/fuels.json`, which holds English and Spanish names,
  common LEAP / BNE codes and technology aliases.  `--fuel-map`
  extends it.

Units come from `data/energy_units.json`: J … EJ, Wh … TWh,
cal … Tcal, toe / ktoe / Mtoe, BOE, Btu / MMBtu, therm and tce, with
the scale words *thousand / million / billion / miles / millones /
miles de millones* and `x 10^n`.  Activity units are matched by their
base (`ton`, `m2`, `clp`, …).  A mismatch between an activity unit
and an intensity denominator is reported, and that branch is skipped.

## Validation

1. The tests: a synthetic two-sector × three-fuel area (electricity,
   natural gas, diesel), written in all four layouts with hand-computed
   final energy, must convert to identical D0.  It is also solved with
   gtopt, and served TFC must equal D0 with no unserved energy:
   electricity generation = TFC, and gas supply = TFC + power-plant
   input.
2. `leap_check.csv` checks D0 against LEAP's own results export, by
   branch, fuel or region.
3. `balance --reference` checks it against a national energy balance
   (BNE) or a planning study, per carrier.

### Real-data end-to-end cases (outside the repository)

`leap2gtopt/tests/test_external_cases.py` runs real LEAP cases kept
outside the repository.  Set `LEAP2GTOPT_CASES_DIR` to the case
directories (`os.pathsep` separated); without it the test is skipped,
as with `GTOPT_CASES_DIR`.
- **Case format:** each case directory holds a `case.json` (inputs,
  scenario, years, fuel map, tolerances) and an `expected.csv` (`kind`,
  `item`, `year`, `value`, with optional per-row `sector`, `abs_tol`
  and `rel_tol`).
- **Kinds:**
  - `fuel` and `branch`: final energy, by fuel or under a demand
    branch;
  - `leap_check`: a row of the comparison with LEAP's own results
    export.
- **Markers:** the cases carry `integration`; the medium-size cases
  also carry `slow`.
- **Solve check:** with `GTOPT_BIN` set, the case is also solved.
  Served final consumption must then equal D0, with no unserved
  energy.

### External validation cases (SEI LEAP Training Exercises)

The reference cases come from SEI's *LEAP Training Exercises*
(Freedonia, September 2020 edition,
<https://cdn.leap.sei.org/documents/LEAPTrainingExerciseEnglish2020.pdf>).
The SEI material carries no redistribution licence, so gtopt links it
instead of embedding it.  `leap2gtopt fetch-freedonia` downloads the PDF
from SEI, checks its pinned SHA-256, reads the numbers from it, and
writes both case directories:

```bash
leap2gtopt fetch-freedonia                 # into $LEAP2GTOPT_CASES_DIR,
                                           #   else ~/data/fuentes/leap_models
leap2gtopt fetch-freedonia --out DIR --run # + pytest test_external_cases.py
leap2gtopt fetch-freedonia --pdf FILE      # an already downloaded copy
```

It writes `<out>/sei_training_exercises_2020/` (the PDF plus a
`SOURCES.txt`) and `<out>/freedonia_ex1/` and `<out>/freedonia_ex2/`
(`inputs.csv`, `scenarios.csv`, `fuel_map.json`, `expected.csv`,
`case.json` and a `SOURCES.txt` with the URL, the SHA-256, the date and
the licence note).  `--run` runs the e2e test on them, with `GTOPT_BIN`
(or `--gtopt-bin`) for the solve check.  Keep the generated files local.
They are SEI data.

- **Inputs** come from the PDF text (`pdftotext -layout`, poppler-utils).
  Each value is found by the sentence that states it, on a fixed page.
- **Expected results** come from the answer tables.  The PDF stores
  them as LEAP screenshots, not text.  `leap2gtopt.pdf_tables` extracts
  the images (`pdfimages`) and reads their digits by template matching
  on the table font, with no OCR engine.  Each table is checked against
  its structure: header years, row count, label indentation (tree
  depth), column alignment, and parent rows equal to the sum of their
  children.
- **What the repository holds** (`leap2gtopt/freedonia.py`): the LEAP
  tree, which page and sentence or table feeds each row, the worked-out
  formulas of the exercises (passenger-km from vehicle-km and load
  factors, the useful-energy shares of commerce), and the fitted heating
  values.  It holds no SEI numbers.
- **Failure:** if the PDF changes (another SHA-256) or a value cannot
  be read, the tool stops with an error that names the page and the
  sentence or table.  It never falls back to stored data.

The cases pass within the tutorial's own 1 % tolerance:

| Case | Content | Published results checked |
|------|---------|---------------------------|
| `freedonia_ex1` (small) | Exercise 1.3, households 2010–2040, Current Accounts + Baseline: `Growth`, `Interp` from the base year, `Remainder`, saturations, physical units (kg, litres, m³) | 124 values: by fuel and by branch, 2010/2020/2030/2040 (pp. 15, 19) |
| `freedonia_ex2` (medium) | Exercises 1.3 + 2: industry (`Step`, aggregate intensity with fuel shares), transport (`GrowthAs(Key\Income, 1.1)`, passenger-km and tonne-km unit cancellation), commerce (useful-energy analysis with efficiencies) | 74 values: industry and transport 2010/2040, commerce 2010–2040 (pp. 36, 39, 41) |

The exercise does not print LEAP's default fuel heating values.  The
transcriptions fit one heating value per fuel entered in physical
units on a single published column, and every other published number
is checked against them.  `--fuel-map` accepts these as
`{"Natural Gas": {"fuel": "natural_gas", "physical": {"m3": 0.034}}}`.
The fitted values are gtopt's own calibration, not SEI data.  They live
in `freedonia.py`, together with their rationale.

## Gaps

| Gap | Effect |
|-----|--------|
| gtopt has no generic fuel node (diesel, gasoline, LPG, kerosene, coal, biomass, …) on master | these carriers stay *pending*: in the balance but not optimised |
| no thermal / heat demand element | `heat` is pending |
| `CarrierConverter` does not take gas or the liquid / solid fuels as input | non-electric processes other than gas-fired generation are skipped (reported) |
| multi-output processes (refineries, CHP) | skipped (reported) |
| hydrogen supply other than converters | hydrogen demand without a LEAP H₂ process stays pending |
| renewable per-slice profiles from LEAP (`Maximum Availability` per slice, `YearlyShape`) | the annual availability is used |
| elastic demand, substitution | later step |
| expression subset | `LinForecast`, `YearlyShape`, `Exp`, `If` … drop the record (reported); references to sibling branches by bare name (`Coal * 0.9`) are not resolved |
| LEAP transport stock-turnover analysis (sales, stock, mileage, fuel economy) | not converted: only activity × intensity branches |
| LEAP default fuel heating values | not shipped (IPCC defaults are used); give the area's own values with `--fuel-map` |
| encrypted `.leap` | an export from LEAP is needed |
| units missing in an export (empty `Unidades`) | the branch is skipped unless `--default-energy-unit` applies |

## What to export from LEAP

From LEAP, with the area open:
1. Run *Analysis → Export to Excel* with every branch, every variable,
   all scenarios and all regions.  Use the year-column layout, or the
   expression layout when the area relies on `Interp` / `Growth`.
2. Copy the scenario list with its parents into a two-column sheet
   `Scenario, Parent`.
3. Copy the time slices into `Slice, Hours`.
4. Optionally, export the *Results* view of Final Energy Demand by
   branch (or fuel) for each scenario, to feed `leap_check.csv`.

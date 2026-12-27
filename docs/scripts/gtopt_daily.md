# gtopt_daily — one consistent short/medium-term case per day (CEN)

`gtopt-daily` turns the Chilean operator's (CEN) published programming
inputs of day D into **one** gtopt case that holds both the short-term
unit-commitment week and the medium-term horizon in one phase
structure: an hourly unit-commitment week (MIP), a reduced-resolution
week 2 plus a bridge to the month end (LP), then one phase per month
(LP).  The medium-term future-cost function crosses each phase boundary
as Benders cuts instead of one scalar water value per reservoir.

Default layout `--layout splice`:

| Phase | Span | Stages x blocks | Integrality | Uncertainty |
|-------|------|-----------------|-------------|-------------|
| 0 | D .. D+6 | 1 stage x 168 hourly blocks, chronological (`--phase0-stages day`: 7 daily stages x 24) | MIP (unit commitment) | deterministic (scenario mean) |
| 1 | D+7 .. month end | stage A: week 2, 24 hour-of-day blocks of 7 h (`--week2-blocks typical_day`; `chunks` / `hourly` selectable; `workday_holiday` = two typical-day stages, see below); stage B: bridge D+14 .. month end, PLP hour bands over its days (absent when D+14 is a 1st; any length) | LP | base apertures (opens the PLP hydrologies) |
| 2 .. | one per calendar month to the base end | 1 stage, base load blocks = the PLP stages | LP | base apertures |

Stages of different length inside one phase are fine.  A month is one
stage on PLP's five hour bands (0-3, 3-6, 6-11, 11-20, 20-24 h).  It is
**not** a PLP stage in general: the monthly CEN PLP has four stages of 7
to 9 days per month for its first 23 months (May 2026 to March 2028 in
the 2026-05 run) and one stage per month only after that, so each of
those months joins its four PLP stages.  Its data (inflows, demand,
maintenance, rights) are their hour-weighted means, and its per-stage
values are those of the last of them; the bridge does the same over the
days it covers.  Example, D = 2026-11-03: phase 0 = Nov 3-9; phase 1 =
week Nov 10-16 + bridge Nov 17-30 (14 days); phase 2 = December, ...

### One phase per stage, one block grid (`--layout months`)

The bands of PLP copied onto more blocks are false detail: June solar
is as high at 19 h as at 13 h and the demand is flat from 11 to 20 h.
`--layout months` changes both the phases and the shapes:

| Phase | Span | Blocks |
|-------|------|--------|
| 0 | PCP week, D .. D+6 | 168 hourly; `coarsen` puts it on the blocks of the other phases |
| 1 – 3 | weeks of the first month, D+7 .. D+27 (`--month-weeks 4`, the PCP week included) | `--month-blocks` |
| 4 | elastic week, 4 to 10 days (`--elastic-days`), up to a month end; more weeks come first while it is farther, none when the weeks end on a 1st | `--month-blocks` |
| 5 .. | one calendar month each | `--month-blocks` |

**Irrigation agreements.**  A base converted with `plp2gtopt
--expand-water-rights` brings the Laja and Maule agreements.  The build
rewrites the PLP stage numbers their PAMPL files name to the new stages,
cuts a week that crosses a month on the 1st (`--split-weeks`: the ledgers
reset with the calendar month of the stage) and, with `--plp-results`,
opens every ledger at its PLP balance of the daily date (linear inside the
PLP stage; the start must lie in the known weeks of that PLP).  The PCP
week itself is one stage: when it crosses a month its ledgers reset at the
next stage.

**Forced flows of the PCP.**  With PCP inflows the build also takes the
releases the operator imposes and PLP does not have
(`data/pcp_forced_flows.csv`): the ecological flow of Ralco as the minimum
of its waterway in every stage, and in the PCP week the irrigation water
of Rucue (by-passes the turbines) and Colbun (a consumptive `FlowRight`).
They are hard; the report section `pcp_forced_flows` lists them.  The
Colbun irrigation is not added when the base case carries the Maule
agreement (`maule_resolucion_105` and the withdrawals `retiro_CMNA`,
`retiro_CMNB` and `retiro_Maitenes` deliver in the PCP week): it is the
same water (25 May 2026: 15.16 m³/s in the PCP, 15.14 m³/s in the
withdrawals), and it would leave Colbun twice.

**Joining the PCP inflow with the hydrologies.**  The hydro network is
the PLP one over the whole horizon.  The PCP week takes the PCP inflows
(`data/pcp_inflow_map.csv` sums and splits the reaches the two models name
differently); the next `--known-inflow-weeks` keep their mean level in
every hydrology, with one aperture, as PLP does in its first month.  Then
each PLP hydrology is conditioned on that level: with `ln q = m + s z`
over the hydrologies of a stage, `z` becomes
`a z0 + sqrt(1 - a^2) z`, the conditional law of an AR(1), where `z0` is
the standardised PCP inflow (inside the range of the hydrologies) and `a`
falls with the distance in days at the weekly correlation of that river in
the PLP hydrologies.  The Brazilian planning chain conditions its PAR(p)
scenarios on the recent inflows in the same spirit [Maceira, Hydropower
Scheduling Workshop, 2015].  Scenarios and apertures are rewritten alike;
the report section `inflow_condition` lists the persistence, `z0` and `a`
of every river.

Each phase has ONE stage, a typical day: a block holds the same clock
hours of every day of the stage.  A week that crosses into the next
month takes the data of both, hour-weighted.

`--month-blocks` selects the blocks; the stages are the same in the
three options:

| `--month-blocks` | Blocks of every stage | Shapes |
|------------------|-----------------------|--------|
| `pet` (default) | 12 contiguous blocks, 4 in the solar hours, 4 from sunset to the end of the evening peak and 4 in the rest of the night, after those of CEN's transmission expansion proposal (PET 2027); the cuts change with the calendar month | hourly |
| `sscc_cne` | the SSCC + CNE grids below: 12 blocks, then 9 | hourly |
| `plp` | the 5 load blocks of the PLP base | PLP's own values, for comparison |

Grids of `sscc_cne`:

| Grid | Default | Blocks (start hours) | Where |
|------|---------|----------------------|-------|
| `--month-grid` | `sscc_cne12` | 0, 2, 3, 7, 8, 10, 13, 16, 18, 19, 22, 23 | the three first phases and the months before the tail |
| `--month-tail-grid` | `sscc_cne` | 23, 2, 7, 8, 10, 16, 18, 19, 22 | the months from month `--month-tail-after` (23) of the PLP base on; `none` = no tail |

The 23 months count from the first month of the base, which is where the
CEN PLP itself turns monthly; the report (`month_tail`) gives both dates
and a note when they differ; `--month-tail-after 0` puts the 9 blocks in
every stage, weeks included.  `sscc_cne` wraps midnight: those stages
start at 23 h (`Stage.start_hour = 23`) and their first block is 23-02 h
of the same dates.  No stage is periodic: the batteries close their day
in every stage (gtopt scales a `daily_cycle` storage by 24 h / stage
hours) and the reservoirs run over the whole stage, as in `splice`.
`coarsen` puts the PCP week on the blocks of the case and refuses others.

PET blocks.  The PLP bases of the PET have 8 blocks per month, each a set
of similar hours spread over the day and over the kinds of day, on which
a battery cannot be cycled.  `pet` keeps their structure on contiguous
hours, in three periods of 4 blocks (`--pet-blocks`):

- solar hours, from sunrise to sunset: the hours with more than 10 % of
  the solar peak of the month.  They match the day half of the PET blocks
  (their blocks 1 to 4) within 1 h in every month; 1.3 % of the solar
  energy or less falls outside.  The start and end of the plateau (above
  90 % of the peak) are always cuts: morning ramp, plateau and afternoon
  ramp stay apart;
- evening peak, from sunset to the first hour after the evening maximum of
  the demand with less than 95 % of it.  That is 23 or 24 h, as the
  evening block of the PET and block C of the CNE tenders (18-23 h).  With
  a late sunset the period is extended to one hour per block;
- the rest of the night up to sunrise.  Midnight is one of its cuts (it is
  the end of the peak in the other months): every stage starts at 0 h like
  its dates and no block wraps, so the battery cycle of a stage is its
  calendar day.

The other cuts are the hours where the most frequent PET block of the
month changes (a tie stays with the block of the hour before, else the
lowest number).  With too many, the neighbours whose join changes solar,
wind and net demand least (squared deviation from the block means) are
joined; with too few, the cut that takes most of that deviation away is
added.  Start hours, June 2026 to May 2027:

| Month | Solar hours | Evening peak | End of the peak | Night |
|-------|-------------|--------------|-----------------|-------|
| 2026-06 | 8, 9, 10, 15 | 18, 19, 21, 22 | 23 | 23, 0, 1, 6 |
| 2026-07 | 8, 9, 11, 15 | 18, 19, 21, 22 | 23 | 23, 0, 2, 6 |
| 2026-08 | 7, 8, 10, 15 | 18, 19, 21, 22 | 23 | 23, 0, 1, 6 |
| 2026-09 | 8, 9, 10, 16 | 19, 20, 22, 23 | 24 | 0, 2, 6, 7 |
| 2026-10 | 7, 10, 17, 19 | 20, 21, 22, 23 | 24 (extended) | 0, 1, 2, 6 |
| 2026-11 | 7, 8, 10, 17 | 20, 21, 22, 23 | 24 (extended) | 0, 1, 2, 6 |
| 2026-12 | 7, 9, 10, 17 | 20, 21, 22, 23 | 24 (extended) | 0, 1, 2, 6 |
| 2027-01 | 7, 8, 10, 17 | 20, 21, 22, 23 | 24 (extended) | 0, 2, 5, 6 |
| 2027-02 | 8, 9, 11, 17 | 20, 21, 22, 23 | 24 (extended) | 0, 2, 6, 7 |
| 2027-03 | 8, 11, 17, 19 | 20, 21, 22, 23 | 24 (extended) | 0, 2, 6, 7 |
| 2027-04 | 7, 8, 10, 16 | 18, 19, 20, 22 | 24 | 0, 1, 2, 6 |
| 2027-05 | 7, 8, 10, 15 | 18, 19, 21, 22 | 23 | 23, 0, 2, 6 |

A block runs from its start hour to the next one.  The cuts of some months
move in later years (`gtopt_daily/data/pet_cuts.csv`, April 2026 to
December 2031, PET scenario E01).  A week or a bridge takes the cuts of the
month that holds most of its days; a month outside the table takes the
same calendar month of the nearest year.  The hour map of the PET is not
shipped; `--pet-cuts CSV` takes another table, made with:

```bash
python -m gtopt_daily.pet_cuts --hour-map indhor.csv.zst \
    --profiles daily_out/daily_build_report.json --workbook IPLP.xlsm \
    --last-year 2031 -o cuts_dir
```

Working day and holiday (`--month-days workday_holiday`, with
`--phase0-stages day`).  The PCP week, the filler week, the bridge and the
first `--day-type-months` (12) calendar months take two typical days: a
working day and a holiday (Saturday, Sunday and the Chilean public
holidays) of `--day-type-blocks` (8 and 5) contiguous blocks; the later
months keep the one typical day.  The bridge is included because it lies
between the weeks and the months.  The cuts come from the PET blocks of
the days of each type, joined or split as above on the demand of that day
type, without the three periods; start hours, June 2026 to May 2027:

| Month | Working day | Holiday |
|-------|-------------|---------|
| 2026-06 | 0, 1, 6, 8, 9, 18, 19, 23 | 0, 8, 11, 14, 17 |
| 2026-07 | 0, 1, 2, 6, 8, 9, 18, 23 | 0, 8, 11, 17, 18 |
| 2026-08 | 0, 1, 6, 7, 8, 9, 18, 23 | 0, 8, 10, 13, 18 |
| 2026-09 | 0, 2, 6, 7, 9, 16, 19, 20 | 0, 7, 10, 15, 19 |
| 2026-10 | 0, 6, 7, 9, 11, 17, 19, 20 | 0, 7, 9, 15, 19 |
| 2026-11 | 0, 2, 6, 8, 10, 18, 20, 23 | 0, 6, 9, 12, 20 |
| 2026-12 | 0, 2, 6, 7, 9, 12, 20, 23 | 0, 6, 10, 20, 21 |
| 2027-01 | 0, 2, 6, 8, 9, 12, 20, 23 | 0, 6, 10, 20, 21 |
| 2027-02 | 0, 2, 7, 8, 9, 12, 20, 23 | 0, 7, 10, 13, 20 |
| 2027-03 | 0, 2, 6, 7, 9, 12, 19, 23 | 0, 7, 10, 19, 20 |
| 2027-04 | 0, 1, 7, 8, 9, 17, 18, 19 | 0, 7, 10, 15, 18 |
| 2027-05 | 0, 2, 6, 7, 8, 9, 18, 23 | 0, 8, 11, 17, 18 |

The two days are two stages of the phase, played in that order, with
`period_hours = 24`, one `cycle_group` per phase and `cycle_weight` = the
days of the type.  As in `--week2-blocks workday_holiday`, a battery does
not close each day: what a working day gains or loses, times the number
of working days, is returned on the holidays (the weighted changes add to
zero).  Demand has the shape and level of its day type, and PLP's band
energies hold for the two stages together; solar and wind have PLP's
energy of the dates.  A span with days of one type has one stage.

Hourly shapes (`--month-shapes hourly`; `plp` = the bands as they are).
The energy of every unit and stage is PLP's:

| Schedule | Kept from PLP | Shape inside the day |
|----------|---------------|----------------------|
| solar | energy of the day | clear-sky output for the sun of every date on the local clock (daylight saving included), half single-axis tracker, half fixed 20°, mean of two sites (22.8° S and 33.45° S); 0 at night; clipped at `capacity`, the excess moved to the other daylight hours |
| wind | energy of each band | smoothest circular profile with those band means, in [0, `capacity`] |
| demand | energy of each band | CEN's own hourly profile per bar, month and day type, from the `IPLP*.xlsm` workbook next to the PLP files; else the hour-of-day load of the PCP week; else smoothed |

The bands cannot constrain solar (the 11-20 h band mixes noon and
night), but they are real information for the demand: averaged on the
bands, the workbook profiles give `plpdem.dat` back within its rounding
(0.005 MW) on 136 of the 137 bars of the 2026-05 run.  Against the block
profiles of the PET 2027 fleet (June 2026 to March 2027) the solar shape
misplaces 1.4 to 5.6 % of the energy between the PET blocks (8.8 % in
December), the PLP bands 6 to 29 %.  Against CEN operation data it puts 2.8 % of the daily energy in the wrong 2-hour block
for the PCP week of 2026-05-25, and 2 to 4 % for the metered small plants
from October to April (4 to 7 % from May to August, when the metered
plants, mostly fixed, have a narrower day).  A unit whose PLP energy does
not fit under its capacity in daylight loses the rest; the report lists
it (`month_shapes.solar.energy_above_capacity_lost_mwh`).

Per-stage values: storage bounds are those of the last PLP stage of the
new stage (its end); the others (costs, line status) are hour-weighted
means.

### Working-day / holiday week (`--week2-blocks workday_holiday`)

Week 2 becomes two consecutive stages of phase 1, circular typical days
played in this order:

| Stage | Days | Blocks (default grid) | Duration |
|-------|------|-----------------------|----------|
| `week_workday_<D+7>` | the 5 working days (Monday-Friday) | 12, `--workday-grid sscc_cne12`: 00-02, 02-03, 03-07, 07-08, 08-10, 10-13, 13-16, 16-18, 18-19, 19-22, 22-23, 23-24 | 120 h |
| `week_holiday_<D+7>` | the 2 holidays (Saturday, Sunday) | 9, `--holiday-grid sscc_cne`: 23-02, 02-07, 07-08, 08-10, 10-16, 16-18, 18-19, 19-22, 22-23 | 48 h |

Block k holds every hour of the days of that type whose clock hour lies
in cell k (the holiday cell 23-02 takes 23:00, 00:00 and 01:00 of each
holiday), so a block lasts `days x cell` hours and its data are the
hour-weighted means of those hours; the two stages tile the week, so
the week energy is kept.  The week may start on any weekday.

The type of each day (`--day-types`):

* `demand` (default): deduced from the hourly demand.  Each day is its
  24-h profile of the total `Demand.lmax` (MW, clock hours) divided by
  the mean hourly demand of the week, so the vector carries the shape
  and the energy of the day; two-means on the 7 vectors, seeded with the
  highest-energy day (working days) and the lowest-energy day
  (holidays), ties to the earlier day / to the working days, so the
  result is deterministic.  The cluster with the lower mean daily energy
  is the holiday type.  The weights are the day counts (6 / 1, 4 / 3 ...
  are possible).  Fallback to `calendar` (reason in the report) when the
  days have no hourly demand (a PLP base has block means only: `build`
  usually falls back; `coarsen` reads the hourly PCP week), when every
  day falls in one cluster or when the energy gap between the clusters
  is below 3 %.
* `calendar`: Monday to Friday unless a Chilean public holiday
  (`gtopt_shared/data/cl_holidays.csv.zst`, 2024-2035, derived from the
  laws and cross-checked against the python-holidays package) or an
  extra `--holiday YYYY-MM-DD`; `--no-holidays` drops the Chilean list.

Both are always computed: the days where they disagree (interferiados,
holiday eves, a holiday missing from the list) are listed in the report
(`day_types.disagreements`: date, weekday, holiday name, daily energy,
distance to each cluster).  Both stages carry:

| `Stage` field | Working day | Holiday | Effect in gtopt |
|---------------|-------------|---------|-----------------|
| `period_hours` | 24 | 24 | one circular day; real time step of a block = `duration · 24 / stage duration` = its cell length |
| `start_hour` | (0) | 23 | clock hour of the first block (daily commitment grid) |
| `cycle_group` | one id per week | same | weighted storage cycle of the `daily_cycle` storages |
| `cycle_weight` | 5 | 2 | days of the type |

The `daily_cycle` storages (the batteries: gtopt's default, and the PCP
batteries of the daily case) run one day per stage; gtopt chains them
`eini_holiday = eini_workday + 5·Δ_workday` (`cycle_chain`), bounds the
last repetition and closes the week `5·Δ_workday + 2·Δ_holiday = 0`
(`cycle_close`), so a battery may charge on the weekend and discharge
on weekdays.  The state storages (reservoirs) pass from one stage to the
next as usual.  The case sets `model_options.periodic_storage = true`
(a value already in the base / PCP options is kept and noted): the
storages of the typical days run ONE day on real time steps and a state
storage ends at `s + n·Δ` (`cycle_scale`).  The option acts only on
periodic stages (`period_hours`, `periodic` or `sampling = "point"`); the
builder stops if a stage other than the two typical days is periodic.
The PCP days, the bridge and the months are not.

The stages are not chronological unless `--chronological-weeks` (the
SDDP phases build no commitment); then a `commitment_breaks` grid of
the stage (or `model_options.commitment_breaks`) must fall on block
breaks, else the build stops.  A weekday holiday (calendar types)
counts as a holiday: a week with one gives 4 / 3 days.  The legacy layout keeps its
chronological stochastic weeks.

`gtopt_daily.day_types` is ready for a later monthly typical-day mode;
that mode would need hourly demand for the month (the PLP base has block
means only: a CEN hourly demand forecast or history), the day types per
month (`classify_days` on the month's days) and per-type load blocks
of the month stage.

`--layout legacy` keeps the original layout: phases 1 and 2 one week
each (24 chronological 7-hour blocks), a bridge phase to the end of the
month (next month if fewer than `--min-bridge-days` remain), then months.

It is the gtopt counterpart of the operator's daily chain (PLP SDDP →
one scalar water value per reservoir → PLEXOS weekly UC with another
hydro model): the same topology, hydro model, agreements and costs on
both resolutions, and the full future-cost function across the week
boundary instead of scalar water values.

```text
gtopt-daily fetch --date D             # inputs of day D (see Sources)
plp2gtopt  -i <IPLP dir> -o plp_case -y 1,17,36,52 -a all -M sddp
plexos2gtopt -i DATOS<D>.zip.xz -o pcp_hourly --horizon-mode hourly \
    --horizon-days 7 --no-check --no-battery-efin-pin \
    --bess-simultaneous-mode commitment --hydro-network plp-corrected \
    --gas-bands-as-tanks period --lng-inflexible-mode offtake
gtopt-daily build --date D --plp-case plp_case --pcp-case pcp_hourly \
    --base pcp -o daily_D
gtopt-daily run daily_D -- -- --solver cplex  # PLP LP cascade, then MIP
# or in two stages (run_gtopt --stage, see scripts-guide.md):
gtopt-daily run daily_D --stage sddp -- -- --solver cplex  # cuts only
gtopt-daily run daily_D --stage mip -- -- --solver cplex   # week MIP, repeatable
# or the week UC with one hydrology and the UC defaults (see below):
gtopt-daily uc daily_D --sddp-results daily_D/results --run
gtopt-daily compare --daily-case daily_D --daily-results daily_D/results \
    --pcp-case pcp_week --pcp-results pcp_week/results \
    --pcp-solution "<RES dir>/Model PRGdia_Full_Definitivo Solution.accdb"
```

### Week blocks for the SDDP (`gtopt-daily coarsen`)

The week MIP needs 168 hourly blocks; the SDDP iterations do not.
`coarsen` writes a second case with a few blocks in the week and leaves
the hourly case as it is:

```text
gtopt-daily coarsen daily_D -o sddp_D          # typical day, 12 blocks of 2 h
gtopt-daily coarsen daily_D -o sddp_D --week-mode days \
    --week-blocks 0,6,8,13,18,23               # 7 days x 6 blocks
```

`--week-mode days` and `workday_holiday` need a case built with
`--phase0-stages day` (one stage per day); the default one-stage week
coarsens with `typical_day`.

| Option | Default | Meaning |
|--------|---------|---------|
| `--week-mode` | `typical_day` | `typical_day`: the week is one stage and each block joins the same hours of the 7 days; `days`: 7 daily stages with chronological blocks; `workday_holiday`: a working-day and a holiday typical day, as week 2 above |
| `--week-blocks` | `2h`; `--month-grid` of a `--layout months` case | `<p>h`, a named grid (`cne`, `cne5`, `sscc_cne12`) or the start hours of the blocks (from 0) |
| `--workday-grid` / `--holiday-grid` | `sscc_cne12` / `sscc_cne` | `workday_holiday`: grids of the two typical days (a grid whose first break is above 0 wraps midnight and starts the day at its last break) |
| `--day-types {demand,calendar}` | `demand` | `workday_holiday`: day type from the hourly demand (calendar fallback) or the calendar |
| `--no-holidays`, `--holiday YYYY-MM-DD` | Chilean list | calendar day types: drop the Chilean holidays / add a date (repeatable) |
| `-n, --name` | `<name>_blocks` | case name |
| `--force` | off | overwrite the output directory |

Week 2 (24 hour-of-day blocks) is joined on the same hours; the months
keep their PLP blocks.  Rates are averaged by duration.  In
`typical_day` mode the daily energy budgets become one weekly budget
with the sum of the daily limits, so the limit of each single day is not
enforced.  Hourly ramp rows and daily rows that count start-ups or
shut-downs (a crew limit) are switched off: blocks that join several days
have no hourly change to bound; the hourly week MIP keeps them.
`coarsen_report.json` lists the changes (`ramp_rows_off`,
`start_rows_off`).

In `workday_holiday` mode the days are typed as in week 2 above
(`--day-types demand` reads the hourly PCP demand of the week; the dates
come from the block-hour map or the `uc_day_<YYYYMMDD>` stage names), and
the case gets `model_options.periodic_storage = true` (kept when set).  A daily budget
becomes two budgets, `<name>_workday` (sum of the working-day limits)
and `<name>_holiday`, each active on its stage (a stage row cannot span
both stages); a gas-day row counts for the day holding most of its
hours.  End-of-stage values (bounds, `cycle_close`) of the holiday
stage are those of the week's last day.  The `cycle_group` id is one
not used by the case.

## Sources

| Data | Where | Format | Access | Terms |
|------|-------|--------|--------|-------|
| PCP (daily PLEXOS UC base and solution) | Programa de Operación portal, <https://programa.coordinador.cl/operacion/pcp/bases-modelo> (API `administracion.api.coordinador.cl/programa-operacion/bucket-s3/s3/listFiles`, pre-signed S3 links) | `PLEXOS<D>.zip` or `DATOS<D>.zip` (PLEXOS XML + CSV inputs, incl. `Hydro_StoWaterValues.csv` = the operator's per-reservoir water values) and `RES<D>.zip` (solution `.accdb`) | needs the portal browse key in `$GTOPT_CEN_PORTAL_KEY`; the bucket serves Chilean IP addresses only | public CEN publication, no open licence; CEN keeps the rights; link, do not redistribute |
| PLP in force on D (weekly / daily runs) | same portal, category PLP (`IPLP*.zip` inputs, `OPLP*.zip` results) | PLP `.dat`/`.csv` | portal key | as above |
| PLP monthly programme | <https://www.coordinador.cl/operacion/documentos/estudios-de-la-programacion-de-la-operacion/programacion-mensual/> (one page per year) | `PLP<YYYYMM>_mensual.zip` = `IPLP.zip` (inputs) + `OPLP.zip` (results incl. `plpplaem.csv` = PLP cuts of every stage, `plpemb.csv` = reservoir trajectories and water values) | public, no key | as above |
| Unit / topology parameters | Infotécnica API (`infotecnica.api.coordinador.cl`) | JSON | `$CEN_INFOTECNICA_KEY` | as above |

`gtopt-daily fetch --date D` writes under `--root` (default
`~/data/fuentes/cen`):

```text
pcp/<D>/DATOS<d>.zip, RES<d>.zip          portal (or --pcp-from local copy)
plp_portal/<D>/IPLP...zip                 portal, PLP in force on D
plp/<YYYY-MM>/PLP<YYYYMM>_mensual.zip     public monthly bundle
daily/<D>/SOURCES.txt, manifest.json      URL, sha256, size, date, terms
```

Without `$GTOPT_CEN_PORTAL_KEY` the portal step stops with a message
naming the variable (the key is never stored by gtopt); the public
monthly PLP is still fetched.  Downloads land in a fresh private
temporary directory and are moved in place when complete; nothing
downloaded is executed, and extraction goes through
`gtopt_shared.safe_archive`.

## What the builder does

`gtopt-daily build` reads a `plp2gtopt` output directory (the **base**)
and, optionally, a `plexos2gtopt --horizon-mode hourly --horizon-days 7`
output directory (the **PCP week**) of the same day.

1. **Calendar.**  The base hourly grid comes from its
   `simulation.block_hour_map`.  Hour h of the base belongs to a base
   stage and to the k-th block of that stage (its *position*).
2. **Layout** (`gtopt_daily.calendar`).  Phase 0 starts at 00:00 of D.
   Bridge and month blocks group hours by base block position, which
   reproduces the PLP blocks exactly where the PLP stages are calendar
   months.  The horizon ends at the base end (snapped to a month end;
   the base boundary FCF is kept), or after `--horizon-months` (the
   boundary FCF is then dropped and the report says so).
3. **Resampling** (`gtopt_daily.resample`), for every base Parquet file
   (long layout), apertures included:
   - block-indexed values: hour-weighted mean over the hours of the new
     block (exact for hourly blocks); integer values rounded;
   - stage-indexed values (e.g. reservoir bounds): the base stage that
     holds the new stage's last hour;
   - phase 0 is made **deterministic**: scenario-indexed values (inflows)
     become the probability-weighted scenario mean in every scenario, so
     every scene solves the same week.
4. **PCP overlay on phase 0** (`gtopt_daily.pcp_overlay`):

   | Item | Default rule | Option |
   |------|--------------|--------|
   | unit commitment | PCP `Commitment` of every mapped generator; scalars copied, per-block schedules to `Commitment/<field>.parquet` (phase-0 rows); enforced only on chronological stages | `--no-commitments` |
   | availability | phase-0 `pmax` of mapped generators = PCP hourly `pmax` (renewable forecasts, outages) | `--phase0-pmax plp` |
   | load | base demands scaled hour by hour to the PCP system load (keeps the base spatial split) | `--phase0-demand plp` |
   | inflows | PCP hourly inflows on the base flow of the same river (`gtopt_daily/data/pcp_inflow_map.csv` where PLP and the PCP name a reach differently); run-of-river plants keep the PLP energy, bounded by the PCP `pmax` | `--phase0-inflows plp` (base scenario mean) |
   | initial states | reservoir `eini` = PCP `eini` x base/PCP `flow_conversion_rate` (PCP volumes are m3/s-days, base hm3), clamped into the base bounds; battery `eini` from PCP | `--no-initial-states` |

   Apertures and snowmelt.  A later phase is a snowmelt phase when the
   base stage holding its last hour is a PLP `FDesh = T` stage (flag
   from the base `Phase.hydro_dependent`, else the base
   `Stage.dependent_hydrology` (plp2gtopt `--legacy-profile cen`), else
   `plpeta.dat` of the PLP input
   directory recorded in `plp2gtopt_state.json`; a warning when none is
   found).  In every phase and in both modes, a source hydrology listed
   several times in `Phase.apertures` becomes ONE aperture whose
   probability is the summed weight of its copies (count / total with
   uniform factors); the phase probabilities sum to 1.  A rewritten
   phase lists one aperture per hydrology (its first `aperture_array`
   entry) and carries the probabilities in `Phase.aperture_probabilities`
   (written only when they are not gtopt's default weight); a list
   without repeats is copied unchanged, with the base
   `aperture_probabilities` when the base has them (plp2gtopt merges its
   own repeats the same way, `gtopt_shared.aperture_merge`).

   | Mode | Snowmelt phases |
   |------|-----------------|
   | default (rebuild) | no `Phase.hydro_dependent`: the apertures re-draw every inflow (stagewise independent).  A repeated block (e.g. 25 copies of one hydrology) is replaced by every PLP hydrology (the distinct `source_scenario` of `aperture_array`), sharing the block's probability by the base scenario weights (uniform when the `scenario_array` does not weigh them all); hydrologies listed once keep their own probability (summed when also in the rebuilt set); the list is sorted wettest -> driest by the phase's inflow (`gtopt_shared.aperture_order`). |
   | `--legacy-profile cen` (keep) | PLP parity: `Phase.hydro_dependent: true` (the backward repeats each scene's own hydrology, except `Flow.independent_hydrology`), repeats merged but not rebuilt. |

   Phase 0 (the PCP week) has no apertures and is never flagged in
   either mode: every scene solves the same week with the snowmelt
   fixed.  Only phase 0 takes the scenario mean; later phases keep the
   per-scenario PLP inflows.  The build report lists the per-phase
   composition and the merged / rebuilt probabilities under `snowmelt`.

   When the base has `FDesh` stages (deshielo), the build logs ONE
   warning, also written to the report notes (`WARNING: snowmelt:
   deshielo ...`) and to `snowmelt.deshielo_warning`: the stages, the
   snowmelt phases, the repeated base apertures (`25x h1 + 2 distinct`),
   and `CORRECTED` (default, rebuilt stagewise-independent) or
   `KEPT as PLP does ... INCORRECT` (`--legacy-profile cen`, comparison
   only).  One debug line per snowmelt phase.

   The builder writes `Scene.exchange_group` (one group with the default
   snowmelt rebuild; one group per scene under `--legacy-profile cen`,
   with the reason in the notes and `exchange_groups` in the build
   report; `gtopt_shared.scene_exchange`, #1006).

   Costs, topology, hydro cascade, agreements and line limits stay the
   base ones over the whole horizon (one data set).
5. **Name mapping** (`gtopt_daily.names`): exact name, then alias
   (built-in `L_Maule -> LMAULE`, plus `--aliases file.json`), then a
   normalised key (case, `_ - . blank` removed; ambiguous keys are never
   guessed).  Every unmatched element and every conflict (generator at
   another bus, initial volumes, maximum volumes, load totals) goes to
   `daily_build_report.json` with the rule applied.
6. **Solve plan**: `method = cascade`.  Step 1 is the standard PLP
   cascade, the levels `plp2gtopt -M cascade` writes, every phase LP
   (`continuous_phases = "all"`): `warmup` (single bus, 1 aperture),
   `uninodal` (single bus, 4 apertures), `transport` (network without
   Kirchhoff or losses, 8 apertures), `full_network_lossless`
   (full network, losses off, Kirchhoff as in the case, every aperture) and `full_network` (the base
   model with line losses, every aperture), each inheriting the cuts of
   the previous ones.  The four relaxation levels set
   `model_options.lossless = true` (no line, battery, storage, pump or
   converter losses; seepage stays); `full_network` and `L1_week1_mip`
   state the case's value (default `false`), so the relaxations'
   setting never carries into them (levels inherit `model_options`
   cumulatively).  Every LP level sets
   `model_options.skip_commitment = true`: SDDP without unit commitment
   (no u/v/w columns or commitment rows, not even `Commitment.pmin` as a
   floor; thermal units dispatch in [`Generator.pmin`, pmax]).
   Step 2 is week 1 as a monolithic MIP with unit commitment and the
   converged cuts as boundary (`--stage mip`).  The level `L1_week1_mip`
   (`continuous_phases = "1:"`, inherits every cut with
   `inherit_cuts_missing_key = skip_cut`) is written with
   `active = false`: the cascade never runs it as an SDDP level, it is
   the model-options source of the MIP stage.  `gtopt-daily run`
   (`--stage all`, the default) runs `--stage sddp` and then
   `--stage mip`; each can also run alone.  `--sddp-levels single` keeps
   the older layout with one LP level `L0_lp`.  `--cascade-l0-hydrology`
   picks the hydrology of the `plp` warm-up level as plp2gtopt does
   (`p0` default, `pNN`, `legacy`).  `--method sddp` writes a
   plain SDDP (`continuous_phases = "1:"`, `skip_commitment = true`)
   instead.

   **Relaxed UC in the SDDP (`--sddp-uc relaxed`).**  The default
   `--sddp-uc skip` is the layout above (SDDP without UC).  `relaxed`
   keeps the PCP week's commitments in the SDDP phase LPs as their LP
   relaxation (`skip_commitment = false`, u, v, w in [0, 1] through
   `continuous_phases = "all"`): `Commitment.pmin` · u and the start-up
   costs enter the water values, still without integer variables.  It
   needs the PCP commitments (do not pass `--no-commitments`; the build
   report warns when there are none).  With `--method sddp` it writes
   `continuous_phases = "all"`, `skip_commitment = false`.

   **Iterations.**  By default no level gets an iteration cap: each
   level stops on gtopt's convergence criteria (`convergence_mode`,
   default `gap_stationary`), with gtopt's own `max_iterations` default
   (100) as the safety cap.  The base's global
   `sddp_options.max_iterations` (the PLP `PDMaxIte`) is dropped so it
   cannot cap a level either.  `--lp-iterations N` / `--mip-iterations N`
   write a fixed `max_iterations` on every LP level (or the plain SDDP)
   / on `L1_week1_mip`, the earlier behaviour (it used 30 and 3).  The build
   report notes which rule each level uses.
7. **Boundary cuts**: the base `future_cost_array` is kept with the
   certified cut splice (`cut_splice = auto`, see
   [cut auditing](../cut-auditing.md)) and an explicit identity
   `cut_scale = 1`.  The daily case keeps the base present-value origin
   (stage discount factors are copied from the base) and ends at the
   base horizon end, so the base cuts fit as written; no PV offset is
   applied.

7b. **Minimum generation vs availability** (`gtopt_daily.pmin_check`,
   always on).  Two different fields:
   `Generator.pmin` is the unconditional bound of the generation column
   (`p >= pmin`, which with `p <= pmax * u` forces the unit ON), and
   `Commitment.pmin` is the conditional floor `p >= pmin * u`.  With
   `P = min(Generator.pmax, Generator.capacity)`:
   Units are classified by `Generator.type` from the source (plp2gtopt
   maps the PLP central types embalse / serie / pasada to `hydro_*`),
   never by name:
   - THERMAL (non-hydro) with a commitment: the PLP minimum is read from
     `Generator.pmin` and written to `Commitment.pmin` for every stage
     (in phase 0 the PCP `Commitment.pmin` wins when set);
     `Generator.pmin` is removed.  Otherwise every committed unit would
     be a hidden must-run;
   - THERMAL without a commitment: `Generator.pmin` is dropped
     (continuous relaxation, no floor);
   - HYDRO: `Generator.pmin` is kept (PLP uses it for the minimum
     downstream flow through the turbine), clamped per phase-0 block to
     `P`, and to 0 in blocks where the PCP fixes the unit off
     (`hydro_pmin_fixed_off`; the flow then has to leave by spill);
   - no type: kept and listed (`generator_pmin_unclassified`);
   - `Commitment.pmin` (scalar or schedule) is clamped to `P` hour by
     hour in phase 0; a unit forced on (`must_run` or
     `Commitment.fixed_status = 1`) while `P = 0` is released there
     (`fixed_status = 0`); `Commitment.initial_power` is clamped to
     `[0, P(hour 1)]` and kept ramp-feasible;
   - reservoir / battery `eini` is clamped into the stage-1
     `[emin, emax]`.

   Typical phase-0 conflicts these rules resolve: a PLP `Generator.pmin`
   on a unit the PCP has at `pmax` 0; a `Commitment.pmin` above
   `Generator.capacity` on a must-run unit; a `Generator.pmin` forcing a
   unit on while its `Commitment.fixed_status` is 0; an initial volume
   above `emax` that cannot be drained in one hour.  Every change, with
   the field read and the field written, and every `Generator.pmin > P`
   row left in the horizon, is listed in `daily_build_report.json`
   (`pmin_check`).

7c. **Storage over the PCP week** (`--phase0-cycle-close`, default
   `week`).  The PCP is ONE week with no end-of-day condition.  The days
   of phase 0 are stages of one phase, and gtopt batteries close every
   stage with `efin == eini` by default.  Batteries and small storage are
   cyclic (no state into the PLP phases), so the builder writes
   `Battery.cycle_close = ["none"] * 6 + ["le"]`: the state
   of charge carries day to day and the week closes with
   `efin_week <= eini_week` (feasible for a battery that cannot charge or
   starts full); the PLP phases keep the daily close.  Reservoirs carry
   their state, except the cyclic ones (`--daily-cycle-reservoirs`,
   default PANGUE and PEHUENCHE), which close the week as the batteries do
   but from a given volume: the week, and every stage after it, starts and
   ends with the initial volume of the case.  That is the PCP one when the
   PCP case has it (`plexos2gtopt` writes none for these two by default),
   else the PLP one of the base; a base converted without it leaves the
   level free, with a warning.  When a bridge or a month takes the PLP load
   blocks of a base without typical days (`plp2gtopt --typical-day-volume
   off`), the two keep a volume state in the whole horizon, as in PLP, and
   the log has a large warning; the typical-day grids of `--layout months`
   always follow a day.  `none` / `le` apply one value to every PCP day, `equal`
   restores the daily close.  Batteries whose daily close could not hold
   are listed in `pmin_check.battery_close_conflicts`;
   `--battery-no-loss-when-unchargeable` is a provisional stop-gap for
   gtopt builds without per-stage `cycle_close`.  With `equal`, a PCP
   battery that lost its explicit zero loss keeps 0 in the PCP days it
   cannot charge, so the daily close stays feasible.

## PCP network base (`--base pcp`)

`--base plp` (the default) keeps the PLP network and fleet in every
phase and overlays the PCP week on phase 0.  `--base pcp` uses the PCP
electrical model in **all** phases and the PLP only for the hydrology,
the calendar, the scenarios and the boundary FCF:

| Item | Source |
|------|--------|
| buses, lines, PCP-only generators, batteries, reserves, inertia, fuels, emissions, PCP user constraints, PCP model options (losses, Kirchhoff, `demand_fail_cost`) | PCP (`plexos2gtopt` case) |
| reservoirs, junctions, waterways, turbines, flows, irrigation rights, PLP hydro generators and their constraints, boundary FCF | PLP base |
| hydro units of the PCP (`ANGOSTURA_U1`, ...) | `--hydro-units units` (default): the PCP units stay as they are (bus, commitments, reserve / inertia provisions, contingencies, every PCP constraint); the PLP turbine of their plant (`--hydro-map`, the `plexos_hydro_map.csv` of `gtopt_shared`; otherwise the `_U<n>` suffix) is split into one turbine per unit on the same junctions, `capacity` x share (a turbine on a waterway gets one parallel waterway per unit, `fmin` / `fmax` x share; volume-dependent production factors are copied), share = unit / plant mean PCP `pmax`; the PLP plant generator is replaced by the units, whose later-phase `pmax` is the PLP plant's x share (`plp_turbines_split_by_unit`).  `--hydro-units absorb`: the units are merged into the PLP generator (moved to the bus of the first unit, phase-0 `pmax` = sum of the units, provisions merged per plant); their commitments and the constraints that need them are dropped (`constraints_disabled_hydro_unit_uc`) |
| phase-0 schedules | PCP hourly values; `--phase0-demand plp` and `--phase0-pmax plp` put the PLP demand and the PLP `pmax` of the mapped units there |
| later phases | PLP values of the mapped element (`Generator.pmax/gcost/pmin`, `Line.tmax`, `Battery.pmax_charge` / `pmax_discharge` from the date the PLP has the battery in service; until then the power of the PCP week stays), else the PCP hour-of-day mean profile |
| late PLP service dates | A listed generator the PLP keeps at 0 MW in every stage takes its largest power of the PCP week (Taltal on diesel, Teno Gas).  A renewable plant with power in the PCP week keeps running until its PLP date (always on).  `--service-dates FILE` (CSV `class,name,date,source`; class `battery` or `generator`): from the date on, a battery has its full PLP power and a generator the PLP values of the same calendar month of its first year in full service.  A date never delays an element nor changes the PCP week; the filled stages are in `pcp_base.service_dates` of the build report.  A battery that charges only from its own plant needs a row for the plant too |
| demand, later phases | PLP demand of each bus goes to the PCP bus of its PLP bus and is split over that bus's PCP demands by phase-0 energy.  A PLP bus with no PCP counterpart, or whose PCP bus has no demand, sends its demand to the nearest PCP bus with demand (fewest lines, PCP network first, then PLP network; `plp_demand_relocated_to_nearest_pcp_bus`); only demand with no such bus is spread pro rata (`plp_demand_unmapped_mwh_by_bus`).  PCP demands on buses without PLP demand get only that spread.  The PLP total energy is kept in every phase |
| PCP status schedules (`Line.in_service`, `active`) | later blocks: the PLP value, else in service (a PCP-week outage is weekly); always 0/1 |
| PCP `Commitment.fixed_status` / `pmin` schedules | PCP week values; every later block has a row: `fixed_status = -1` (no pin, `u` free; an absent row would read as 0 = pinned off), `pmin = 0` |
| PLP user constraints | kept when every element they name survives; the co-located charge-source rows of PLP batteries (`demand('<bat>_dem').load - generator('<src>').generation <= 0`) name the battery's synthetic elements and are kept with it, active from week 2 on only (`active_stages`): in the PCP week the operator's own rules govern, and its schedules may charge a co-located BESS from the grid |
| PLP-only elements commissioned after the week | kept with their PLP commissioning schedule (`plp_only_*_added_future`); PLP-only buses they need are added |
| PCP user constraints | phase 0 only (`active_stages`; PAMPL files get `for(stage in 1..7)`) |
| PCP references to PLEXOS hydro elements (`waterway("Vert_ANGOSTURA").flow`, storages, junctions) | re-expressed on the PLP hydro model with `plexos_hydro_map.csv`: same-name element kept; `travel_key` `waterway:X` -> `waterway("X").flow`; a spill with no PLP waterway -> `junction("<plant>").drain` when that junction drains; storage / junction -> the plant's PLP reservoir / junction.  A reference with no PLP counterpart makes the constraint inactive (`pcp_hydro_refs_unresolved`) |
| base inline per-stage / `[stage][block]` schedules (e.g. irrigation `FlowRight.fmax`) | resampled onto the new stages and blocks like the schedule files (`inline_resampled`) |

Every PCP generator keeps its PCP bus.  PCP batteries carry no state
out of the week (`Battery.cycle_close`, see above).

### Gas / LNG tanks and fuel costs

The PCP case is one stage of 168 h; the daily case has the same week
(one stage by default, one stage per day with `--phase0-stages day`)
and then the PLP months, so three things are adapted (`gtopt_daily.fuels`):

| Item | PCP week | Later stages |
|------|----------|--------------|
| gas / LNG tanks (reservoirs whose turbines all feed fuel-burning units: `--gas-bands-as-tanks`, inflexible cargoes) | kept, with their cargoes, room bounds and future value | a free `<tank>_after_week` supply: the PLP cost and availability of the units rule |
| `Fuel.price` | PCP | 0: the PLP `gcost` is the whole variable cost; a unit without a PLP counterpart gets `gcost` + price x heat rate |
| `Fuel.max_offtake` / `min_offtake` | the weekly budget on the week stage (`--phase0-stages day`: split by the hours of each day) | `max_offtake` above what the units can burn, `min_offtake` 0 |

A tank unit without a PLP cost stops the build: its gas would be free
after the week.

### Pure LP case (`--no-commitments`)

The SDDP levels carry no unit commitment.  Rows on the status of the units
take their image on the dispatch where there is one: a mutex
`sum c_i*u_i <= n` becomes `sum c_i*P_i/Pmax_i <= n` (alternative
configurations of one combined cycle), a cold (offline) reserve provision
becomes a headroom provision.  The other status rows are inactive and the
inertia zones are dropped (`constraints_disabled_hydro_unit_uc`,
`inertia_zones_dropped` in the report); convert the PCP with
`--reserve-inertia-term exogenous`.  `contingency_mode` is `off` in every
SDDP / cascade case (gtopt builds the N-1 rows on `method = monolithic`
only): set it again on the monolithic PCP week with `-- --set
model_options.contingency_mode=<mode>`; `gtopt-daily uc` and `run_gtopt
--stage mip` warn when the case has contingencies and the mode is off.

### Initial reservoir volumes

The PCP `eini` is converted with the ratio of the `flow_conversion_rate`
(PCP m3/s-day to base hm3).  A base reservoir with `emin = 0` whose
`emax` equals the PCP band (`emax - emin`, within 5 %) holds the
**useful** volume (e.g. ANGOSTURA: 6.41 hm3 of a ~112 hm3 reservoir); its
initial volume is `eini_total - offset`, the offset being the total
volume at the band floor.  `--volume-offsets CSV` (columns
`reservoir,vmin_total[,source]`, operator / Infotecnica data) gives it;
`--volume-frame plexos-band` takes the PLEXOS `emin` instead (comparison
only); without an offset the base `eini` is kept and a warning is
written.  `--volume-frame total` always uses the total volume.  An
`eini` outside the base bounds is clamped **and** reported
(`initial_states.conflicts`), never silently.

### Commitment grid (`--uc-grid`)

The 168 dispatch blocks of the PCP week stay hourly; `--uc-grid` makes
the commitment decisions coarser by setting `Stage.commitment_breaks`
per PCP day.  Items `<grid>:<n>d` in day order, the last may be
`<grid>:rest`; `<grid>` is `<p>h` (cells of *p* hours, *p* divides 24;
`1h` = one commitment per block) or a named grid:

| Name | Cells | `commitment_breaks` written |
|------|-------|-----------------------------|
| `cne` | CNE supply-tender blocks A 23-08, B 08-18, C 18-23 | `[0, 8, 18, 23]` |
| `cne5` | A1 23-03, A2 03-08, B1 08-13, B2 13-18, C 18-23 | `[0, 3, 8, 13, 18, 23]` |
| `sscc_cne` | SSCC + CNE: 23-02, 02-07, 07-08, 08-10, 10-16, 16-18, 18-19, 19-22, 22-23 | `[2, 7, 8, 10, 16, 18, 19, 22, 23]` (wrapping form; cut at 00:00 on a day stage) |
| `sscc_cne12` | `sscc_cne` split at 00 plus the `cne5` breaks 03 and 13 (12 cells) | `[0, 2, 3, 7, 8, 10, 13, 16, 18, 19, 22, 23]` |

The CNE blocks are those of the bases of the Licitacion de Suministro
2023/01, 2025/01 and 2026/01 (Comision Nacional de Energia,
<https://www.cne.cl>).  The block that wraps midnight is split at 00:00:
with `--phase0-stages day` a PCP day is one stage, and gtopt joins the
two pieces of a wrapping cell only on cyclic stages, so between two days
the status always carries a start / stop transition (one more status per
unit and day); the default one-stage week joins them (`--uc-grid-midnight
merge`, see below).

Example: `--uc-grid 1h:2d,2h:1d,cne5:rest`.  Min up / down times stay in
hours (gtopt counts the real cell hours).  A unit whose PCP
`fixed_status` changes inside a cell (e.g. a solar unit at sunrise)
keeps one commitment per block (`Commitment.commitment_grid = "block"`,
which ranks above the stage grid); the list is in
`uc_grid.units_kept_per_block` of the report.  Needs a gtopt with
`Stage.commitment_breaks`.

With `--phase0-stages week` (the default, phase 0 = one stage) the grid
changes from day to day inside one stage, so it is written as
`Block.commitment_cell` labels on the 168 hourly blocks (consecutive blocks with the same label
share the status; `Stage.commitment_breaks` stays unset, and a
`model_options.commitment_breaks` is rejected because it would override
the labels).  No stage boundary cuts the week at midnight any more:
`--uc-grid-midnight merge` (default) joins the cell that ends a day with
the one that starts the next when both days use the same grid and
midnight is not one of its breaks, e.g. `sscc_cne` 23-02 is one cell
(one status per unit saved at every midnight of the coarse part:
`1h:3d,sscc_cne:rest` = 109 cells instead of 112); `split` keeps the
cells of the day layout.  A unit kept per block gets a 1 h
`commitment_period` (the block labels apply to every unit without its
own period, `commitment_grid = "block"` included).

### Phase 0 as one stage (`--phase0-stages week`)

Default `week` (owner decision 2026-12-20): ONE `uc_week_<D>` stage
with the 168 hourly blocks of phase 0.  `day` (still selectable): one
`uc_day_<date>` stage of 24 hourly blocks per day, same block uids,
durations and data; every later stage is the same in both layouts.
`week` is the default because the day layout split the PCP weekly fuel
budget (`Fuel.max_offtake`) into seven equal daily budgets, so a unit
could not shift fuel between days as the PCP allows.
The PCP week is one monolithic UC MIP whose stages are not cyclic, so
the day partition only adds stage boundaries; with one stage the
per-stage quantities keep the PCP (one-stage, weekly) meaning:

* `Fuel.max_offtake` / `min_offtake` (`--base pcp`): the weekly PCP
  budget on the one stage, instead of `budget x 24 / 168` per day (a
  day layout cannot move fuel between days);
* `Commitment.max_starts` with scope `week` / `horizon`: one row for the
  week instead of one per day stage;
* `Battery.cycle_close = week` is the stage's own `["equal"]` close;
* PCP constraints `for(stage in 1..1)`, `active_stages` of one entry for
  phase 0, `Commitment.members` schedules one 168-value row;
* `daily_sum` rows (`RHS Day`) still flush every 24 h inside the stage
  and `max_cycles_day` keeps its per-day windows (both by real hours).

Stage-indexed tables take the base value of the stage holding the last
hour of the week (as the day layout does per day): identical as long as
the week lies in one base stage.  `gtopt-daily coarsen` takes a
one-stage week in `typical_day` mode only.

## Weekly UC MIP from the SDDP cuts (`gtopt-daily uc`)

Step 2 of the daily case in one command: from the built case and the
finished SDDP cascade (step 1, cuts saved as text with
`integrity_options.cut_text_output`) it writes the weekly unit
commitment MIP and, with `--run`, solves it.

```text
gtopt-daily uc daily_D --sddp-results daily_D/results
gtopt-daily uc daily_D --sddp-results daily_D/results --uc-hydrology 67 \
    --uc-losses both --run          # solve lossy, then lossless
gtopt-daily uc daily_D --sddp-results daily_D/results \
    --uc-losses both --uc-seed-lossless --run   # lossless, then seeded lossy
```

It writes `uc_<tag>.json` (default tag `week`) next to the case JSON
and `uc_<tag>/` with `boundary_cuts.csv` (+ manifest), `gtopt_args.txt`
(one argument per line), `uc_info.json` (what each step did, the cut
file and its SHA-256, the gtopt command of each loss variant) and, for
CPLEX, `cplex.prm` (the case prm without its iterative-LP pins).
`--run` runs gtopt from the case directory for each loss variant into
`uc_<tag>/results_<lossy|lossless>/`, the log in
`uc_<tag>/log_<variant>.txt`, with `GTOPT_TEST_THREADS` (gtopt's core
cap) set to `--uc-threads` unless already set.  Arguments after `--` go
to gtopt unchanged (e.g. `-- --set solver_options.log_level=1`).

The steps:

1. **Week sub-case** (`run_gtopt._stage.make_mip_case`, the same code
   as `run_gtopt --stage mip`): phase 0 only (one stage of 168 hourly
   blocks with `build --phase0-stages week`, the UC cells merged across
   midnight with `--uc-grid-midnight merge`), monolithic, phase 0
   integer, the model options of the MIP level `L1_week1_mip`,
   `skip_commitment = false`, `efin` / `efin_cost` dropped, the solver
   options of the SDDP forward pass.
2. **Cuts.**  The SDDP text cuts: `cuts/sddp_cuts.csv` of
   `--sddp-results` (a `run_gtopt --stage sddp` output, then guarded by
   its stage manifest: same case, unchanged file; `--force` overrides),
   else `cuts/<level>/sddp_cuts.csv` of the last cascade level that has
   one (a cascade run straight through gtopt), or `--level NAME`, or
   `--uc-cuts FILE`.  The cuts of phase 0 become the
   `stage_boundary` FutureCost (`gtopt-cuts transform --role boundary`).
3. **One hydrology** (`--uc-hydrology N`, the PLP hydrology number;
   default the last of the case, e.g. 67 of the 18 PLP hydrologies
   50-67: the most recent year, closest to the PCP data): that scenario
   alone, probability 1, in its own scene.  Phase 0 is
   deterministic (the builder writes the scenario mean of the phase-0
   inflows into every scenario), so every hydrology gives the same
   week; the option only names the scenario the run reports.
4. **Boundary mode.**  `FutureCost.mode = combined` (every scene's cuts
   on the one scene) with `cut_filter = dominated` (gtopt merges the
   round-off duplicates and drops the dominated cuts at load); gtopt also
   drops round-off coefficients at load
   (`lp_matrix_options.cut_coeff_raw_rel_eps`).  No hand cleaning.
   `cut_scale` comes from the cut manifest: none for cuts at unit
   probability (gtopt since cut schema v5); `1/p` for an older file whose
   rows carry the source scene probability `p` (18 for 18 equiprobable
   scenes, the factor the automatic splice applies); `--uc-cut-scale`
   overrides.
5. **Free batteries** (`--uc-battery-schedules free`): user constraints
   that pin one battery's charge or discharge to a constant
   (`1 * battery("B").discharge = 12.5`, the operator's fixed programs
   when the PCP case was converted with `--battery-schedules fixed`) are
   deactivated.
6. **No battery / line binaries** (`--uc-storage-integers off`): battery
   `commitment`, `exclusive_charge_discharge`, `mode_binary`, line
   `switchable` and `model_options.battery_mode_binary` set to false.
7. **Solver defaults** of the validated daily UC (2026-12-20, CEN week),
   written to the case options and repeated as `--set` arguments in
   `gtopt_args.txt`.  The final fixed-integer LP keeps barrier with
   crossover; only the MIP-start relaxation runs without crossover.
8. **Lossless seed** (`--uc-seed-lossless`, default off): the MIP start
   of the lossy run takes the commitment statuses of the lossless
   solution as its seed (`monolithic_options.mip_start.seed_solution_file`
   = `uc_<tag>/seed_from_lossless.csv`, CSV `commitment_uid,block_uid,u`;
   the domain rules then repair transitions and run lengths, and the LP
   relaxation still runs, so its bound is kept).  With `--uc-losses both`
   the lossless run goes first and the seed is written from
   `results_lossless/Commitment/status_sol` before the lossy run; with
   `--uc-losses lossy` it comes from an existing
   `uc_<tag>/results_lossless`, or from `--uc-seed PATH` (a seed CSV in
   either gtopt form, `commitment_uid,block_uid,u` and/or
   `generator_uid,block_uid,u`, or another lossless results directory);
   no lossless solution is an error.  One row per commitment period of
   each integer commitment, keyed by the commitment uid of `status_sol`
   and the period's first block (a `Block.commitment_cell` period holds
   the blocks of its cell), status rounded at 0.5.  Every integer
   commitment is seeded: plain ones, configuration commitments
   (`Commitment.members`: their integer status y; the continuous member
   shares are left to the solver), battery modes and demand targets;
   only relaxed ones (`relax = true`) are not.  `uc_info.json` records
   the seed file, the commitments seeded (`units_seeded`,
   `commitments_seeded`) and not seeded (with the reason), the status
   uids left out (member shares, relaxed) and the rows.

`gtopt-daily run --stage mip` (`run_gtopt --stage mip`) still runs the
week with every scene, the separated boundary and the case's solver
options.  The hand path is also reachable with `--uc-boundary-mode
separated --uc-cut-filter none --uc-cut-scale X --uc-battery-schedules
keep --uc-storage-integers keep`.

## Comparison with the operator chain

The operator baseline is the published PCP week itself: `plexos2gtopt`
on `DATOS<D>.zip` (PLEXOS block layout, PCP hydro model) loads the
operator's per-reservoir water values from `Hydro_StoWaterValues.csv` as
one linear boundary cut (`boundary_cuts.csv`; see
[plexos2gtopt](plexos2gtopt.md)).  `gtopt-daily compare` reads both
solved runs and reports, per reservoir: start and end-of-week volume
(hm3), the operator's scalar water value and the consistent model's
marginal water value (gradient of the active end-of-week cuts at its own
end state), plus the week operating cost of both runs and both end
states evaluated on the consistent model's end-of-week FCF.
`--pcp-solution` adds the end-of-week volumes of the published PLEXOS
solution (RES `.accdb`, `End Volume` of the storages, last period),
converted to hm3.

## Emissions and the carbon price

`gtopt-daily build` adds emission accounting from the PCP fuels
(`gtopt_daily.emissions`; `--no-emissions` turns it off).  The PLP base
has no fuels.  For every PCP thermal unit mapped onto a base generator,
the builder writes one `EmissionSource` per pollutant with

    rate [t/MWh] = heat_rate [fuel unit/MWh] x heat_content [GJ/fuel unit]
                   x combustion factor [t/GJ]

into a system-wide `global_ghg` zone (CO2, CH4, N2O at GWP-100, the
weights of the PCP zone).  The sources apply over the whole horizon, so
a price acts the same way on the week-1 UC and on the medium-term
phases, and the water values see it.

`--emission-price USD_PER_TCO2E` sets the zone `price` (Chile's social
price of carbon, MDSF: 35 USD/tCO2e).  Without it, emissions are only
reported and the dispatch is unchanged.  With `--base pcp` the emissions
come from the PCP fuels: the price goes on the PCP zone, and
`--no-emissions` removes the zone and the fuel factors.  The two options
exclude each other.

`model_options.spill_om_cost` (the reservoir-gate spill O&M tie-break,
[usage](../usage.md#reservoir-spill-om-cost)) is kept from the base case;
a base without it gets the converter default `0.1`, and
`--spill-om-cost USD_PER_HM3` replaces either (`0` = off).

The social prices of [emissions.md, Social costs](../emissions.md#social-costs)
are available through the same flags as `plp2gtopt` / `plexos2gtopt`, all
off by default:

| Flag | Effect on the daily case |
|------|--------------------------|
| `--carbon-price-schedule {off,constant,psc-cl}` | `psc-cl`: the official Chilean social price of the stage's calendar year (MDSF/SNI; 78.8 USD/tCO2e in 2026); `constant`: `--emission-price` (default 35) |
| `--pollutant-prices {gwp100,epa2023-ratio}` | CH4 / N2O at GWP-100 (default) or at the EPA 2023 ratios |
| `--local-pollutants {off,green-tax}` | MP / NOx / SO2 per commune, `0.1 x CCA x CSCpc x population` (needs `--commune-map`) |
| `--commune-map CSV` | `generator,commune`; `tools/build_commune_map.py --all-generators` builds it from CEN Infotécnica for the PLP base names |
| `--price-start-year YEAR` | calendar year of the first stage (default: the year of `--date`) |
| `--social-costs-file PATH` | other social-price tables |

The base generators carry no fuel, so the green-tax sources take the
fuel and the scalar heat rate of the mapped PCP unit (the first by name
when several units map onto one generator); the fuel is not added to
the case, so the GHG accounting above is not duplicated.  The report
has a `social_costs` section (prices per year, zones, unmapped units).

**No double counting.**  The CEN variable costs used by PLP and the PCP
carry no carbon component:

- the PCP PLEXOS database (`DBSEN_PRGDIARIO.xml`) has the `Emission`
  class disabled and no emission objects; the unit cost is
  `Fuel_Price x heat rate + Gen_VOMCharge` (e.g. ANGAMOS_1: coal at
  139.7 USD/t x 0.372 t/MWh + 4.12 USD/MWh VOM, about 56 USD/MWh);
- Ley 20.780 art. 8, as amended by Ley 21.210, keeps the green tax out
  of the marginal-cost dispatch.  Units whose cost plus tax exceeds the
  marginal cost are compensated ex post in the CEN *balance de impuesto
  a las emisiones* (see
  [private-investor-evaluation-cl](../methods/private-investor-evaluation-cl.md),
  reference C14).

The price is therefore added on top of the costs as they are.

## Command-line options

`gtopt-daily [-l LEVEL] {fetch,build,run,uc,coarsen,compare} ...`;
`-l, --log-level` sets the logging verbosity.

### `fetch`

Exit code 0 only when every input was fetched; 1 with a `PROBLEM:` line per
missing one (what was fetched stays).

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | Programme day D |
| `--root DIR` | per-user CEN data folder (see `--help`) | Data root the inputs are stored under |
| `--pcp-from FILE [FILE ...]` | — | Import local PCP bundle files (`DATOS` / `RES`) instead of downloading them from the portal |
| `--plp-month YYYYMM` | PLP in force on D | Force the public monthly PLP of that month |
| `--no-portal` | off | Skip the key-protected portal (public sources only) |

### `build`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | Programme day D |
| `--plp-case DIR` | required | `plp2gtopt` output directory (the base) |
| `--pcp-case DIR` | — | `plexos2gtopt --horizon-mode hourly --horizon-days 7` output directory (phase-0 overlay).  It must start on D (read from its provenance sidecar) |
| `-o, --output-dir DIR` | required | Output directory |
| `-n, --name NAME` | `daily_<D>` | Case name |
| `--force` | off | Overwrite the output directory; refused when it is or contains an input |
| `--layout {splice,legacy,months}` | `splice` | Phase layout (see above) |
| `--month-blocks {pet,sscc_cne,plp}` | `pet` | `months` layout: block source of every stage |
| `--pet-cuts CSV` | packaged | `--month-blocks pet`: table `year,month,starts` (start hours, separated by spaces) |
| `--pet-blocks SOLAR,PEAK,NIGHT` | `4,4,4` | `--month-blocks pet`: blocks of each period of the packaged PET cuts |
| `--month-weeks N` | `4` | `months` layout: weekly stages at the start, the PCP week included |
| `--elastic-days MIN,MAX` | `4,10` | `months` layout: days of the last week, which ends on a month boundary; `none` = one stage of any length (with `--month-weeks 2`: the filler week and bridge of the first version) |
| `--first-month-phase {weeks,one}` | `weeks` | `months` layout: one phase per week after the PCP week, or a single phase with those weeks and the elastic week as stages |
| `--split-weeks` / `--no-split-weeks` | on | `months` layout: a week that crosses a month is two stages of its phase, cut on the 1st |
| `--plp-results OPLP.zip\|DIR` | none | Published results of the PLP base: the irrigation ledgers start from their balance on `--date` |
| `--weekly-months N` | `0` | `months` layout: months after the elastic week split in four weekly stages (days 1, 8, 16, 24) inside their phase; 5 = the weekly periods of the operation code (art. 2-33).  The phase knows the inflows of its whole month |
| `--known-inflow-weeks N` | `1` | `months` layout, PCP inflows: weeks after the PCP week at its mean inflow in every hydrology |
| `--inflow-condition {ar1,none}` | `ar1` | `months` layout, PCP inflows: later hydrologies start from the PCP inflow, which fades at the persistence of each river; `none` = PLP as it is |
| `--month-days {one,workday_holiday}` | `one` | `months` layout: one typical day per phase, or a working day and a holiday first |
| `--day-type-months M` | `12` | `--month-days workday_holiday`: calendar months with two typical days |
| `--day-type-blocks WORKDAY,HOLIDAY` | `8,5` | `--month-days workday_holiday`: blocks of each |
| `--month-grid SPEC` | `sscc_cne12` | `months` layout: block grid of the weeks, the bridge and the months before the tail: `<p>h`, a named grid or the start hours |
| `--month-tail-grid SPEC` | `sscc_cne` | `months` layout: grid of the later months, `none` = no tail |
| `--month-tail-after M` | `23` | Months of the PLP base, from its first one, before the tail grid; `0` = the tail grid everywhere |
| `--month-shapes {hourly,plp}` | `hourly` | `months` layout: true hour-of-day shapes, or the PLP bands |
| `--week2-blocks {typical_day,chunks,hourly,workday_holiday}` | `typical_day` | Blocks of the week-2 stage (splice layout): 24 hour-of-day blocks, `--week-blocks` chronological chunks, 168 hourly blocks, or a working-day and a holiday typical day |
| `--workday-grid SPEC` / `--holiday-grid SPEC` | `sscc_cne12` / `sscc_cne` | `workday_holiday`: blocks of the two typical days (named grid, `<p>h` or start hours) |
| `--day-types {demand,calendar}` | `demand` | `workday_holiday`: day types from the hourly demand (calendar when the base has none) or the calendar |
| `--no-holidays`, `--holiday YYYY-MM-DD` | Chilean list | calendar day types: drop the Chilean public holidays / add a date (repeatable) |
| `--phase0-days N` | `7` | Days of phase 0 (hourly blocks).  Below the length of the PCP: its first `24 N` hours; with `--base pcp` the weekly fuel budgets are prorated and the constraints on later hours dropped (`pcp_week_clipped` in the report).  A PCP shorter than that is an error |
| `--phase0-stages {week,day}` | `week` | Stages of phase 0: ONE stage for the week, or one per day (see "Phase 0 as one stage") |
| `--uc-grid-midnight {merge,split}` | `merge` | `--phase0-stages week`: join the cells of the same grid across midnight, or cut them at midnight |
| `--stochastic-weeks N` | `2` | Legacy layout: number of one-week phases after phase 0 |
| `--week-blocks N` | `24` | Blocks of a week stage in chunks (must divide 168) |
| `--min-bridge-days N` | `7` | Legacy layout: shortest bridge phase; fewer days left in the month extend it to the next month |
| `--horizon-months N` | to the base end | Months after D (the default keeps the base boundary FCF) |
| `--chronological-weeks` | off | Mark the week stages chronological, so their commitment constraints are built (they are built on chronological stages only) |
| `--phase0-demand {pcp-shape,plp}` | `pcp-shape` | Phase-0 load: base demands scaled hour by hour to the PCP system load, or the base demands |
| `--phase0-inflows {pcp,plp}` | `pcp` | Phase-0 inflows: PCP or base scenario mean |
| `--phase0-pmax {pcp,plp}` | `pcp` | Phase-0 `pmax` of mapped generators: PCP hourly `pmax` or the base |
| `--no-commitments` | off | Do not copy the PCP `Commitment`s |
| `--no-initial-states` | off | Keep the base initial reservoir / battery volumes |
| `--method {cascade,sddp}` | `cascade` | Solution method written to the case |
| `--lp-iterations N` | — | Fixed `max_iterations` of every LP level (or the plain SDDP); unset, each level stops on gtopt's convergence criteria |
| `--mip-iterations N` | — | Fixed `max_iterations` of the MIP level (L1); unset, it stops on gtopt's convergence criteria |
| `--aliases FILE` | — | JSON `{class: {pcp name: plp name}}` extra name aliases |
| `--no-emissions` | off | No emission sources (default: accounting from the PCP fuels) |
| `--emission-price USD_PER_TCO2E` | — | Carbon price of the `global_ghg` zone; also the price of `--carbon-price-schedule constant` (default 35) |
| `--phase0-cycle-close {week,none,le,equal}` | `week` | `Battery.cycle_close` on the PCP-week stages (see 7c above) |
| `--daily-cycle-reservoirs NAMES\|none` | `PANGUE,PEHUENCHE` | Reservoirs without a volume state between stages, whatever the base has: circular over the PCP week (`cycle_close`), daily cycle after it, each cycle from the initial volume of the case back to it.  With load blocks that are not a typical day they keep the volume state (large warning).  `none` (set by `--legacy-profile cen`) keeps the base |
| `--cascade-exclude-agreements` / `--no-cascade-exclude-agreements` | on | The uninodal cascade levels (`warmup`, `uninodal`) solve without the irrigation agreements (`exclude_files`); the network levels keep them |
| `--maule-daily-electric` / `--no-maule-daily-electric` | on | PCP week: the electric extraction of the Maule stays under 30 m³/s of daily mean (1947 agreement, art. 4), one row per day over the extractions of the monthly counter. PLP has no days inside a stage; off under `--legacy-profile cen` |
| `--daily-drawdown` / `--no-daily-drawdown` | on | PCP week: the net drawdown of Ralco, spill included, stays under its maximum of each day (operation order B-06: 25 cm per day below 710 m; 60 cm above, with 2.8 m in 7 days), taken from the `plpralco.dat` limit at the volume of the week start. Off (and `--legacy-profile cen`) = only the mean of the stage, as PLP |
| `--instructions {cen,historial,OPERATOR,none,FILE}` | `cen` | AMPL input file with the daily operating instructions of the Coordinador (daily report, section 3.4) that PLP and PLEXOS do not have. `cen` = the shipped `gtopt_daily/data/instrucciones_cen.tampl`: 40 m³/s below Pangue in every hour; load pick-up of Pangue (180 MW/h May to December, 50 MW/h January to April) and of Antuco (82 MW/h, 110 MW/h from 19:00 to 22:00); no increase of the flow and no reserve of Angostura from 09:00 to 21:00, December to March; and the hydro orders of 2025 and 2026 (levels of Pangue and Colbún, flows of Pangue, constant generation of Antuco in the irrigation season, plants without CPF, CSF or CTF, maximum power of Rapel in a flood), each one in its days only. The end of the file lists the orders that are not written, with the reason. Every instruction carries its description, source, date, the days in force (`desde`, `hasta`), an optional season of the year (`temporada='12-01..03-31'`) and `activa`; outside of its days it is written as a comment. `historial` = `instrucciones_cen_historial.tampl`, the expired hydro orders of 2020 to 2025, kept to copy when a similar order comes out; `instrucciones_cen_historial.csv` lists every order found since 2020, of all the plants (plant, first and last report, order numbers, topics, limits, the instruction that writes it or the closest one). Copy the file, edit it for the day and pass the copy; the build writes `<name>.pampl` in the case with all the units of each plant and the hours of the week. The limits are also options (`--set ampl.instrucciones_cen.antuco_subida=70`). The same file serves the three kinds of stage: `cronologica` (real hours, the PCP week: every limit in every hour), `tipica` (a typical day or week that repeats, blocks in order) and `bloques` (plain load blocks). Where a block joins hours a limit is exact, an approximation on the mean of the block, or not applied (a pick-up in plain load blocks, a window shorter than the blocks, a rule on the level at the start after the first phase); every instruction says it in `bloques` and `tipica`, and the build report in `forms`. `horas(etapas='cronologica')` or `horas(etapas=('tipica', 'bloques'))` writes a row for some kinds only, and `horas(disponible='RALCO')` only while that plant has power. `gtopt-daily coarsen` writes the limits again for its blocks, from the copy of the file in the case. The rules that PLEXOS has as user constraints on starts (Nueva Ventanas, Campiche, Nueva Renca, Guacolda), on synchronous units in service and on the 500 kV lines to Ancoa are instructions too: `fila_pcp('ROW')` takes the units and their weights from the PCP row and `fila_pcp('ROW', 'startup')` its starts alone; the limit holds in the PCP week, and the PCP row becomes inactive (`replaces` in the build report) when the instruction is in force all the week. `none` under `--legacy-profile cen`.  Either-or rules and lower technical minimums: [Orders with a variable or a new minimum](#orders-with-a-variable-or-a-new-minimum).  Other operators: [Orders of other operators](#orders-of-other-operators) |
| `--instructions-stages {all,week}` | `all` | Stages with the instructions in force: `all`, or `week` for the first phase alone |
| `--boundary-cuts-mode MODE` | the base's | `FutureCost.mode` of the base boundary cuts (`average`, `phi_expectation`, ...).  With `run_gtopt --stage mip --mip-boundary-mode case` the UC week's imported SDDP cuts use the same mode |
| `--boundary-cut-filter FILTER` | the base's | `FutureCost.cut_filter` of the base boundary cuts (`dominated`: drop the cuts dominated on the reservoir box).  `run_gtopt --stage mip --mip-cut-filter case` applies it to the UC week's cuts too |
| `--open-line NAME` | none | Take a line out of service in every stage (repeatable).  For a negative CMg made by the angle coupling of parallel corridors: run the case without losses first, and open the parallel path only if the negative CMg stays |
| `--battery-self-discharge {lithium,pcp}` | `lithium` | `--base pcp`: self-discharge of the PCP batteries.  `lithium` removes the explicit `annual_standing_loss: 0` of PCP cases converted before plexos2gtopt `--battery-self-discharge` existed, so gtopt's 2 %/month applies; pumped storage, positive rates and zeros the PLEXOS data ship are kept.  A battery that a hard PCP row holds at a SoC the loss does not allow has 0 in those PCP-week stages only (WARNING).  `pcp` (`--legacy-profile cen`): the values of the PCP case.  Counts in the notes, detail in `daily_build_report.json` (`battery_self_discharge`) |
| `--bess-energy-usage {off,pcp}` | `off` | `--base pcp`: `off` drops the expected-deployment coefficients of the battery reserves that an older PCP case carries (`ur/dr_energy_usage`, `reserve_energy_usage_*`) and reports how many; the reserve still holds its energy (`reserve_sustain_hours`).  `pcp` (`--legacy-profile cen`) keeps them |
| `--battery-no-loss-when-unchargeable` | off | Zero the standing loss of a battery in stages where it cannot charge |
| `--carbon-price-schedule`, `--pollutant-prices`, `--local-pollutants`, `--commune-map`, `--price-start-year`, `--social-costs-file` | — | See [Emissions and the carbon price](#emissions-and-the-carbon-price) |

#### Orders with a variable or a new minimum

Some orders of the Coordinador are either-or rules ("one unit takes load at a
time", "no AGC below 35 MW") or give a unit a technical minimum below the one
of the PCP.  They use two statements of gtopt 1.6
([user constraints](../user-constraints.md)), in the same file:

```ampl
var rapel_u3_agc binary "Rapel U3: gives the service";
let {{ minimo_tecnico('RAPEL_U3') }} := rapel_minimo;
```

- They are written in the PCP week alone, where units start and stop.  A case
  with `--no-commitments` gets no variable, no `let` and no row from them.
  In the cascade, the LP levels relax the variable (`continuous_phases`) and
  leave out the rows that name a commitment (`skip_commitment`).
- A row with a `var` must use `horas_uc()`.  If one of the rows of a variable
  cannot be written, none is, and the variable goes too.
- `let` changes `Commitment.pmin`, the minimum of a unit that runs, never
  `Generator.pmin`, which would force it to run.  A `let` has no hours: it
  changes the whole case.  In the blocks where the instruction is not in force
  the build adds a row with the old minimum.
- The `let` is not written, with the reason in the report, when the case
  already has that minimum or a lower one, when the unit has no commitment,
  when `Generator.pmin` is higher, or when the unit is one fuel of a
  configuration commitment.
- A higher minimum is a constraint:
  `potencia_baja('U') - mw * estado('U') >= 0`.
- The report has the changed fields in `lets` and the variables in `vars`.

| Name | Meaning |
|------|---------|
| `horas_uc(...)` | `horas(...)` in the PCP week alone; nothing in a case without commitments |
| `horas(fuera='PLANT')` | only while that plant has no power |
| `horas(por_hora=True)` | only blocks of one hour that follow a block of one hour |
| `estado_previo('UNIT')`, `detencion('UNIT')` | units on one hour before, and units that stop |
| `potencia_baja('UNIT', 'CSF')`, `potencia_alta(...)` | power with its down (up) reserve in use [MW]; no service = all of them |
| `potencia_max('UNIT')`, `reserva_max('UNIT', 'CSF')` | largest power and largest reserve in the week [MW]: the bounds of the either-or rows |
| `minimo_tecnico('UNIT')` | target of a `let` |
| `'QUINTERO_1A_G*'` | a machine with one generator for every fuel: those with power in the week |

El Toro U1 has two orders without a number in MW.  They are off
(`activa=False`): write the technical minimum and the margin, and turn them on.

#### Orders of other operators

The same kind of file holds the orders of four more operators, read from their
public documents of 2022 to 2026 (a sample, not every day):

| `--instructions` | Operator | Source | In force / expired (`_historial`) |
|------------------|----------|--------|-----------------------------------|
| `amm` | AMM, Guatemala | daily and weekly dispatch programmes | 8 / 20 |
| `coes` | COES, Peru | annex 5 of the daily programme | 12 / 37 |
| `cammesa` | CAMMESA, Argentina | comments of the weekly programme | 7 / 16 |
| `ons` | ONS and ANA, Brazil | basin reports with the FSARH forms | 20 / 9 |

`gtopt-daily build` works on Chilean cases; for another country copy the file,
write the names of the plants of the case and call
`gtopt_daily.instructions.add_instructions`.  A plant is the junction of its
turbines, a generator, or the common part of the names of its units (`CHX` for
`CHX-H1`, `CHX-H2`; its power only, not its flow).  An order on a plant that
the case does not have is left out, with the reason in the report.

They use these names too:

| Name | Meaning |
|------|---------|
| `caudal(...)` of a lake without turbines | flow of the waterways that leave it (its gates) and its spill |
| `caudal_previo`, `volumen_previo` | the same value one hour before; with `horas(primera=False)`, which leaves out the first hour of the case |
| `energia_diaria('PLANT')` | energy of the day [MWh]; with `dias()` |
| `estado('PLANT')`, `partida('PLANT')` | units on, and units that start; they need a `Commitment` (a unit without power in the week counts as off), so not in plain load blocks |
| `reserva(..., sentido='subida')` | only the up (`subida`) or down (`bajada`) reserve; services `RRR`, `RRO`, `RRa` (AMM), `RPF`, `RSF` (COES), `R5M`, `R10`, `R20` (CAMMESA) |
| `reserva_sistema('R5M')`, `demanda()` | reserve of all the units and demand served [MW] |
| `volumen_util('LAKE', 15)` | volume [hm3] with 15 % of the useful volume |
| `horas(dia='sábado')` | only on these days of the week (a name or a list) |

Minimum up and down times, start limits by day or week and forbidden zones
are fields of `Commitment`, not instructions.

### `uc`

`gtopt-daily uc CASE --sddp-results DIR [--uc-hydrology N] [options]
[-- gtopt args]`; see [Weekly UC MIP from the SDDP
cuts](#weekly-uc-mip-from-the-sddp-cuts-gtopt-daily-uc).

| Flag | Default | Description |
|------|---------|-------------|
| `CASE` | required | Case directory or planning JSON |
| `--sddp-results DIR` | required | Output directory of the SDDP cascade |
| `--uc-hydrology N` | last hydrology of the case | PLP hydrology number (the scenario's `hydrology`, not its uid) of the one hydrology; the last of the PLP set (e.g. 67 of 50-67) is the most recent year, closest to the PCP data |
| `--tag TAG` | `week` | Writes `uc_<tag>.json` and `uc_<tag>/` |
| `--level NAME` | last level with cuts | Cuts of this cascade level |
| `--uc-cuts FILE` | from `--sddp-results` | SDDP text cut file |
| `--force` | off | Use cuts whose stage manifest names another case |
| `--uc-losses {lossy,lossless,both}` | `lossy` | Line losses of the week; `both` = two runs (lossy first; lossless first with `--uc-seed-lossless`) |
| `--uc-seed-lossless` / `--no-uc-seed-lossless` | off | Seed the lossy MIP start with the lossless commitment statuses (`uc_<tag>/seed_from_lossless.csv`, step 8) |
| `--uc-seed PATH` | `uc_<tag>/results_lossless` | Seed of the lossy run: a seed CSV (`commitment_uid,block_uid,u` and/or `generator_uid,block_uid,u`) or a lossless results directory (implies `--uc-seed-lossless`; not with `both`) |
| `--uc-boundary-mode MODE` | `combined` | `FutureCost.mode` of the SDDP cuts |
| `--uc-cut-filter {none,dominated}` | `dominated` | `FutureCost.cut_filter` |
| `--uc-cut-scale X` | from the cut manifest | `FutureCost.cut_scale` (none at unit probability, `1/p` for probability-folded files) |
| `--uc-battery-schedules {free,keep}` | `free` | Deactivate the fixed battery programs |
| `--uc-storage-integers {off,keep}` | `off` | No battery commitment / mode binaries, no switchable lines |
| `--uc-solver NAME` | `cplex` | `--solver` of gtopt |
| `--uc-threads N` | `18` | `solver_options.threads`, and `GTOPT_TEST_THREADS` of `--run` |
| `--uc-algorithm ALGO` | `barrier` | `solver_options.algorithm` (also the final fixed-integer LP) |
| `--uc-mip-lp-algorithm ALGO` | `barrier` | `solver_options.mip_lp_algorithm` |
| `--uc-mip-gap X` | `0.01` | `solver_options.mip_gap` (1 %) |
| `--uc-optimal-eps X` | `1e-6` | `solver_options.optimal_eps` |
| `--uc-feasible-eps X` | `1e-6` | `solver_options.feasible_eps` |
| `--uc-relax-crossover MODE` | `none` | `monolithic_options.mip_start.relax.solver_options.crossover` |
| `--uc-polish-crossover MODE` | `none` | `solver_options.mip_polish_crossover`: crossover of the final cold fixed-integer LP; `''` leaves it unset (barrier + crossover). On the 168 h lossy week: 67 s instead of 424 s, same objective and bus marginal costs |
| `--uc-polish-vertex` / `--no-uc-polish-vertex` | off | `monolithic_options.mip_start.dive.polish_vertex` |
| `--uc-mip-start` / `--no-uc-mip-start` | on | MIP-start pipeline (`--mip-start`, `mip_start.enabled`) |
| `--run` | off | Solve the UC week now |
| `--gtopt BIN` | `GTOPT_BIN` / this install | gtopt binary of `--run` |

### `compare`

| Flag | Default | Description |
|------|---------|-------------|
| `--daily-case DIR` | required | Daily case directory |
| `--daily-results DIR` | required | Its results |
| `--pcp-case DIR` | required | The PCP week case (`plexos2gtopt`) |
| `--pcp-results DIR` | required | Its results |
| `--pcp-solution FILE` | — | Published PCP solution `.accdb` (RES bundle) for the PLEXOS end volumes |
| `-o, --output FILE` | stdout | Write the JSON report here |

## Tests

- unit: `gtopt_daily/tests/test_calendar.py` (stage structure),
  `test_names.py` (name mapping), `test_builder.py` (resampling, state
  initialisation, overlay rules) on a synthetic base / week
  (`tests/synth.py`);
- small e2e: `test_e2e.py` builds the synthetic case and solves it with
  the compiled gtopt (HiGHS), `GTOPT_BIN` required; it also runs the
  cascade, then `gtopt-daily uc` (lossy and lossless) on its cuts;
- UC step: `test_uc_week.py` (week sub-case, one hydrology, battery
  programs, battery / line binaries, cut scale, solver arguments, CLI,
  `--run` with a stand-in gtopt);
- instructions: `test_instructions.py` and `test_instructions_uc.py` (text
  written), `test_instructions_e2e.py`, `test_instructions_pcp_e2e.py`,
  `test_instructions_uc_e2e.py` and `test_instructions_operators_e2e.py`
  (every instruction solved without and with it, `GTOPT_BIN` required);
- large integration: `test_integration_cen.py` builds the 2026-11-03 day
  from `$GTOPT_CASES_DIR` (PCP) and the downloaded monthly PLP
  (`$GTOPT_DAILY_PLP_DIR`), skipped without them.

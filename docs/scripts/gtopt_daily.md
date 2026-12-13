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
| 0 | D .. D+6 | 7 daily stages x 24 hourly blocks, chronological | MIP (unit commitment) | deterministic (scenario mean) |
| 1 | D+7 .. month end | stage A: week 2, 24 hour-of-day blocks of 7 h (`--week2-blocks typical_day`; `chunks` / `hourly` selectable); stage B: bridge D+14 .. month end, PLP hour bands over its days (absent when D+14 is a 1st; any length) | LP | base apertures (opens the PLP hydrologies) |
| 2 .. | one per calendar month to the base end | 1 stage, base load blocks = the PLP stages | LP | base apertures |

Stages of different length inside one phase are fine; the months are
exactly the PLP stages, so irrigation agreements, maintenance and the
PLP cuts align.  Bridge data (inflows, demand, maintenance, rights) are
hour-weighted means of the PLP month it overlaps, i.e. prorated by the
days covered.  Example, D = 2026-11-03: phase 0 = Nov 3-9; phase 1 =
week Nov 10-16 + bridge Nov 17-30 (14 days); phase 2 = December, ...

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
    --horizon-days 7 --no-check --plexos-legacy --no-battery-efin-pin \
    --line-losses-mode piecewise
gtopt-daily build --date D --plp-case plp_case --pcp-case pcp_hourly \
    -o daily_D
gtopt-daily run daily_D -- -- --solver cplex  # PLP LP cascade, then MIP
# or in two stages (run_gtopt --stage, see scripts-guide.md):
gtopt-daily run daily_D --stage sddp -- -- --solver cplex  # cuts only
gtopt-daily run daily_D --stage mip -- -- --solver cplex   # week MIP, repeatable
gtopt-daily compare --daily-case daily_D --daily-results daily_D/results \
    --pcp-case pcp_week --pcp-results pcp_week/results \
    --pcp-solution "<RES dir>/Model PRGdia_Full_Definitivo Solution.accdb"
```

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
   | inflows | base scenario mean (the base hydro model) | `--phase0-inflows pcp` |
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
   report; `gtopt_shared.scene_exchange`).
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
   Kirchhoff or losses, 8 apertures) and `full_network` (the base model,
   every aperture), each inheriting the cuts of the previous ones.
   Step 2 is the level `L1_week1_mip` (`continuous_phases = "1:"`,
   inherits every cut with `inherit_cuts_missing_key = skip_cut`): week 1
   as a MIP with the converged cuts.  `--sddp-levels single` keeps the
   older layout with one LP level `L0_lp`.  `--method sddp` writes a
   plain SDDP with phase 0 integer instead.  The two steps can also run
   separately with `gtopt-daily run --stage sddp` and `--stage mip`.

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
   their state.  `none` / `le` apply one value to every PCP day, `equal`
   restores the daily close.  Batteries whose daily close could not hold
   are listed in `pmin_check.battery_close_conflicts`;
   `--battery-no-loss-when-unchargeable` is a provisional stop-gap for
   gtopt builds without per-stage `cycle_close`.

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
| phase-0 schedules | PCP hourly values |
| later phases | PLP values of the mapped element (`Generator.pmax/gcost/pmin`, `Line.tmax`, `Battery.pmax`), else the PCP hour-of-day mean profile |
| demand, later phases | PLP demand of each bus goes to the PCP bus of its PLP bus and is split over that bus's PCP demands by phase-0 energy.  A PLP bus with no PCP counterpart, or whose PCP bus has no demand, sends its demand to the nearest PCP bus with demand (fewest lines, PCP network first, then PLP network; `plp_demand_relocated_to_nearest_pcp_bus`); only demand with no such bus is spread pro rata (`plp_demand_unmapped_mwh_by_bus`).  PCP demands on buses without PLP demand get only that spread.  The PLP total energy is kept in every phase |
| PCP status schedules (`Line.in_service`, `active`) | later blocks: the PLP value, else in service (a PCP-week outage is weekly); always 0/1 |
| PCP `Commitment.fixed_status` / `pmin` schedules | PCP week only; later blocks have no row (free) |
| PLP user constraints | kept when every element they name survives; the co-located charge-source rows of PLP batteries (`demand('<bat>_dem').load - generator('<src>').generation <= 0`) name the battery's synthetic elements and are kept with it, active from week 2 on only (`active_stages`): in the PCP week the operator's own rules govern, and its schedules may charge a co-located BESS from the grid |
| PLP-only elements commissioned after the week | kept with their PLP commissioning schedule (`plp_only_*_added_future`); PLP-only buses they need are added |
| PCP user constraints | phase 0 only (`active_stages`; PAMPL files get `for(stage in 1..7)`) |
| PCP references to PLEXOS hydro elements (`waterway("Vert_ANGOSTURA").flow`, storages, junctions) | re-expressed on the PLP hydro model with `plexos_hydro_map.csv`: same-name element kept; `travel_key` `waterway:X` -> `waterway("X").flow`; a spill with no PLP waterway -> `junction("<plant>").drain` when that junction drains; storage / junction -> the plant's PLP reservoir / junction.  A reference with no PLP counterpart makes the constraint inactive (`pcp_hydro_refs_unresolved`) |
| base inline per-stage / `[stage][block]` schedules (e.g. irrigation `FlowRight.fmax`) | resampled onto the new stages and blocks like the schedule files (`inline_resampled`) |

Every PCP generator keeps its PCP bus.  PCP batteries carry no state
out of the week (`Battery.cycle_close`, see above).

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

The CNE blocks are those of the bases of the Licitacion de Suministro
2023/01, 2025/01 and 2026/01 (Comision Nacional de Energia,
<https://www.cne.cl>).  The block that wraps midnight is split at 00:00:
a PCP day is one stage, and gtopt joins the two pieces of a wrapping cell
only on cyclic stages, so between two days the status always carries a
start / stop transition (one more status per unit and day).

Example: `--uc-grid 1h:2d,2h:1d,cne5:rest`.  Min up / down times stay in
hours (gtopt counts the real cell hours).  A unit whose PCP
`fixed_status` changes inside a cell (e.g. a solar unit at sunrise)
keeps one commitment per block (`Commitment.commitment_grid = "block"`,
which ranks above the stage grid); the list is in
`uc_grid.units_kept_per_block` of the report.  Needs a gtopt with
`Stage.commitment_breaks`.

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
reported and the dispatch is unchanged.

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

`gtopt-daily [-l LEVEL] {fetch,build,compare} ...`; `-l, --log-level`
sets the logging verbosity.

### `fetch`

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
| `--pcp-case DIR` | — | `plexos2gtopt --horizon-mode hourly --horizon-days 7` output directory (phase-0 overlay) |
| `-o, --output-dir DIR` | required | Output directory |
| `-n, --name NAME` | `daily_<D>` | Case name |
| `--force` | off | Overwrite the output directory |
| `--layout {splice,legacy}` | `splice` | Phase layout (see above) |
| `--week2-blocks {typical_day,chunks,hourly}` | `typical_day` | Blocks of the week-2 stage (splice layout): 24 hour-of-day blocks, `--week-blocks` chronological chunks, or 168 hourly blocks |
| `--phase0-days N` | `7` | Days of phase 0 (daily stages of 24 hourly blocks) |
| `--stochastic-weeks N` | `2` | Legacy layout: number of one-week phases after phase 0 |
| `--week-blocks N` | `24` | Blocks of a week stage in chunks (must divide 168) |
| `--min-bridge-days N` | `7` | Legacy layout: shortest bridge phase; fewer days left in the month extend it to the next month |
| `--horizon-months N` | to the base end | Months after D (the default keeps the base boundary FCF) |
| `--chronological-weeks` | off | Mark the week stages chronological, so their commitment constraints are built (they are built on chronological stages only) |
| `--phase0-demand {pcp-shape,plp}` | `pcp-shape` | Phase-0 load: base demands scaled hour by hour to the PCP system load, or the base demands |
| `--phase0-inflows {plp,pcp}` | `plp` | Phase-0 inflows: base scenario mean or PCP |
| `--phase0-pmax {pcp,plp}` | `pcp` | Phase-0 `pmax` of mapped generators: PCP hourly `pmax` or the base |
| `--no-commitments` | off | Do not copy the PCP `Commitment`s |
| `--no-initial-states` | off | Keep the base initial reservoir / battery volumes |
| `--method {cascade,sddp}` | `cascade` | Solution method written to the case |
| `--lp-iterations N` | `30` | Iterations of the LP cascade level |
| `--mip-iterations N` | `3` | Iterations of the MIP cascade level |
| `--aliases FILE` | — | JSON `{class: {pcp name: plp name}}` extra name aliases |
| `--no-emissions` | off | No emission sources (default: accounting from the PCP fuels) |
| `--emission-price USD_PER_TCO2E` | — | Carbon price of the `global_ghg` zone; also the price of `--carbon-price-schedule constant` (default 35) |
| `--phase0-cycle-close {week,none,le,equal}` | `week` | `Battery.cycle_close` on the PCP-week stages (see 7c above) |
| `--battery-no-loss-when-unchargeable` | off | Zero the standing loss of a battery in stages where it cannot charge |
| `--carbon-price-schedule`, `--pollutant-prices`, `--local-pollutants`, `--commune-map`, `--price-start-year`, `--social-costs-file` | — | See [Emissions and the carbon price](#emissions-and-the-carbon-price) |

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
  the compiled gtopt (HiGHS), `GTOPT_BIN` required;
- large integration: `test_integration_cen.py` builds the 2026-11-03 day
  from `$GTOPT_CASES_DIR` (PCP) and the downloaded monthly PLP
  (`$GTOPT_DAILY_PLP_DIR`), skipped without them.

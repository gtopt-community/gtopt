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
gtopt daily_D/daily_D.json --solver cplex     # LP cascade level, then MIP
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

   Costs, topology, hydro cascade, agreements and line limits stay the
   base ones over the whole horizon (one data set).
5. **Name mapping** (`gtopt_daily.names`): exact name, then alias
   (built-in `L_Maule -> LMAULE`, plus `--aliases file.json`), then a
   normalised key (case, `_ - . blank` removed; ambiguous keys are never
   guessed).  Every unmatched element and every conflict (generator at
   another bus, initial volumes, maximum volumes, load totals) goes to
   `daily_build_report.json` with the rule applied.
6. **Solve plan**: `method = cascade`, level `L0_lp` (every phase LP,
   `continuous_phases = "all"`, `--lp-iterations`) and level
   `L1_week1_mip` (`continuous_phases = "1:"`, inherits every cut with
   `inherit_cuts_missing_key = skip_cut`, `--mip-iterations`): step 1
   (everything relaxed, SDDP converges the future-cost function at every
   phase boundary) and step 2 (week 1 as a MIP with the converged cuts).
   `--method sddp` writes a plain SDDP
   with phase 0 integer instead.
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

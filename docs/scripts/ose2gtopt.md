# ose2gtopt — CNE OSE2000 databases to a gtopt SDDP case

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`ose2gtopt` converts an **OSE2000** database into a gtopt planning.
OSE2000 is the multi-bus, monthly hydrothermal model that the Chilean
energy commission (CNE) uses in the node-price process (*precio de
nudo*). CNE publishes the input and output tables of each process as
CSV files. The converter writes:

- a gtopt JSON planning with Parquet schedules: one phase per month,
  one scene per simulated hydrology (`method: sddp`), or one LP
  (`--method monolithic`);
- `ose2gtopt_report.json`, with the element counts and every input
  that was dropped or approximated;
- (`reference` subcommand) the published expected marginal cost per
  bar, month and block (`BarSisCMgEta*.csv`) as one Parquet table, so
  that gtopt's bus duals can be compared with OSE2000's.

## Usage

```bash
ose2gtopt info    BASE [--case NAME|N] [--variant ope|opt]
ose2gtopt convert BASE -o CASE_DIR [--case NAME|N] [--variant ope|opt] \
  [--method sddp|monolithic] [--last-stage YYYY-MM] [--simulations N] \
  [--max-iterations 30] [--no-kirchhoff] [--no-line-losses] \
  [--irrigation-fail-cost 5000] [--min-volume-cost 0] [--no-filtration] \
  [--raw-filtration] [--cap-unlimited-lines] [--default-line-rating MW] \
  [--unlimited-line-loss-envelope] \
  [--no-irrigation-agreements [LIST]] \
  [--drop-planned] [--bess-profiles] [--bess-round-trip-efficiency P] \
  [--reduce-network plp --plp PLP_DIR [--plp-bus-aliases CSV] \
  [--plp-line-ratings corridor|plp]] [--reduce-network ose [--keep-bars CSV]] \
  [--reduce-equivalent corridor|kron [--kron-threshold R] [--kron-resistance direct|complex|dcloss|scaled] [--equivalent-limits sum|ptdf] [--corridor-capacity share|sum] [--equivalent-loss-envelope inherit|proxy [--equivalent-loss-margin M]] [--equivalent-loss-overflow-cost C|gtopt]] \
  [--reduce-losses none|fold [--fold-loss-scale K]] [--merge-aux-sections] \
  [--keep-limited-lines auto|CSV [--limited-lines-threshold F] [--limited-lines-margin M]] \
  [--legacy-profile ose2000] [--scale-objective 1000] [--spill-om-cost 0.1] \
  [--falla-segments first|all] [--name NAME]
ose2gtopt reference Sal/BarSisCMgEta.csv [Sal/BarSisCMgEtaBlo-Blo01.csv ...] \
  -o reference.parquet
```

`--spill-om-cost USD_PER_HM3` (default `0.1`; `0` writes `0`, off) is
written as `model_options.spill_om_cost`, the reservoir-gate spill O&M
tie-break; see [usage](../usage.md#reservoir-spill-om-cost).

`--falla-segments first|all` (default `first`, as `plp2gtopt
--falla-segments` and `sddp2gtopt --deficit-segments`) chooses how the
failure units (`CenFalPar`: % of demand and cost per unit, e.g. 5 % /
5 % / 10 % / 80 % in the CNE databases) reach each demand:

- `first` (default): one segment covering 100 % of the demand at the
  cost of the **first** unit, `fail_segments = [{"fraction": 1.0,
  "cost": c_1}]`: all unserved energy is priced at the first failure
  tier, the usual OSE2000 / PLP practice.  "First" is the first tier in
  source order (lowest `CenITra`), as tier 1 of plp2gtopt.  In the CNE
  databases the units are listed by increasing cost, so the first is
  also the cheapest (2006 SIC base: 332.752 USD/MWh); a database whose
  first unit is not the cheapest gets a warning and still uses the
  first one.
- `all`: the full stepwise curve, one `fail_segments` entry per unit
  (`[{"fraction": 0.05, "cost": c_1}, …, {"cost": c_K}]`, last segment
  open when the percentages add up to 100 %).  This was the only
  behaviour before 1.4.0.

`model_options.demand_fail_cost` (the VOLL of the elastic slacks) is the
cheapest unit in both modes.  The two modes give the same solution while
the curtailment of a demand stays within its first unit's share; beyond
it `all` prices the deeper tiers higher.

`-o, --output` is the case directory of `convert`, the CSV file of
`binding-lines` and the Parquet file of `reference` (required in each);
`ose2gtopt --version` prints the version.

Then solve the case with gtopt:

```bash
cd CASE_DIR && ulimit -c unlimited && gtopt CASE_NAME.json
```

## Database layouts

The converter reads both layouts that CNE has published:

| Layout | How it is recognised | Case selection |
|--------|----------------------|----------------|
| case map (recent processes) | `OseCasDat.csv`: one row per case; each column names the file of one logical table (Windows paths, `*` = none) | `--case` takes a name or a number; the default is the last case |
| SEN case map (2018 onwards, e.g. PNCP 2024-1) | `OseCasDat.csv` whose network tables point to `Sal\<case>\sisrdc\…`, plus `Dat/SIC`, `Dat/SING`, `Dat/SIX` | As for the case map. A network table whose case files are all missing is assembled from `Dat/{SIC,SING,SIX}` (below) |
| flat (older processes, e.g. 2006) | `Bar/`, `Lin/`, `Cen/`, `Dem/`, `Emb/`, `Afl/` folders with `…Ope.csv` / `…Opt.csv` file variants | `--variant ope` (the full network; the default) or `opt` |

Files that a case names but that are not in the database are reported
in `ose2gtopt_report.json`. This happens, for example, for the
`Sal\…` output files of the network-reduction cases, which CNE does not
publish. `info` lists the cases, the files found for each table and the
missing files.

**SEN layout.** Since the SIC and SING merged, the case map points the
network tables (bars, lines, thermal and hydro units, demand) to the
outputs of OSE2000's network-reduction run (`Sal\<case>\sisrdc\…`),
which the published bases do not include. When every file of such a
table is missing, the converter assembles the table from the
full-network sources `Dat/SIC/…`, `Dat/SING/…` and `Dat/SIX/…` (bars
`Bar/BarDatPar*`, lines `Lin/LinDatParOpe*`, thermal, run-of-river,
reservoir and series units, industrial and vegetative demand), with one
WARNING per table. An element listed in more than one subsystem file is
kept once: the first one, in SIC, SING, SIX order. Each such element is
reported, and the report counts `tables_assembled` and
`duplicate_elements`. The result is the full `Ope` network, not the
reduced network that OSE2000 optimised on, so prices can differ where
the reduction merged bars. Other missing tables are left out.

## What is converted

| OSE2000 | gtopt |
|---------|-------|
| time frame: start date and years (`FecDatOpe` or `EtaIni` + `CalNOpt` + `CalNRel`); stage = calendar month; hydrological year from April | `stage_array` (with `month` and a discount factor `(1+TasDesOpt)^(-h/8760)`), one phase per stage |
| blocks (`EtaBloDatMen`: share of the month hours per block, by month and year) | `block_array` |
| simulations (`CalNSim`) and hydrology sequences (`SecSimHidMen`) | `scenario_array` (equal probability), one scene per scenario |
| bars (`BarFOpe`), reference bar of the system | `bus_array`, `reference_theta` |
| lines: R, X [Ω] with `LinVolt`, limits A→B / B→A, N-1 limits (`LinFN-1`), losses (`LinFPer`, `LinNTra` segments), maintenance | `line_array` (`tmax_ab/ba` and `active` schedules when they vary) |
| `LinFMax` [system, trunk]: limit every line or only the trunk ones | lines without a limit get no `tmax` |
| industrial demand (GWh per bar and month) + vegetative demand (system GWh × bar share) with block factors | `demand_array.lmax` [MW] per block |
| failure units (`CenFalPar`: % of demand and cost per segment) | `fail_segments` of each demand: one segment at the first unit's cost (`--falla-segments first`, default) or the full curve (`all`); `demand_fail_cost` = the cheapest segment cost |
| thermal units: CV = (`CosVar` + `CosTrp`) · `RenTer` + `CosOpe`; pmax = `PotMax` · `DisEne`; fuel-price and power profiles (`CenTerEta`, per year, month or week); maintenance windows (`CenTerMan`) | `generator_array` with `pmax`, `pmin`, `gcost` schedules (weekly values averaged over the month) |
| reservoirs: level limits, level → volume curve (`Cot2Vol`, polynomial or piecewise, with its scaling), initial level, spill and filtration targets | `reservoir_array` [hm³], `spill_junction`; `Vol2Fil` pieces → `reservoir_seepage_array` |
| reservoir and series plants: `TurRen` [MW/(m³/s)], turbine and spill targets (`ConQGen`, `ConQVer`; `NoCon` = leaves the system) | `turbine_array` + `generator_array`, `junction_array`, `waterway_array` |
| virtual units: intakes (`BocCap`) and irrigation (`RieDem`/`RieBal`) with monthly min/max flows (`CenVirEta`) | `waterway_array` with `fmin`/`fmax`; a minimum flow is soft at `--irrigation-fail-cost` |
| run-of-river units: flow × `TurRen`, monthly energy (`DatEne`, GWh), or a per-block profile (solar and wind series) | generator `pmax`, or a junction with an inflow, a turbine and a spill; regulated units (`CenFReg`) get a daily pondage without state |
| inflow series (`Afl*`: weekly or monthly, `DatCau` / `DatEne`), index tables (`DatInd`) that remap the hydrology record | `flow_array` discharge per scenario; the stage value is the mean of its four weeks |

N-1 limits: a line with `LinFN-1` = T (and the global `LinFN-1` flag
on) is limited by `LinPotN-1`, as in OSE2000 (`--n1-limits ose`, the
default). `--n1-limits normal` gives those lines their normal rating
`LinPotMax` instead, one WARNING with the count; use it to measure what
the N-1 limits cost. In the PNCP 2024-1 full network (Jan-Feb 2024),
lifting only the `Alto Jahuel Aux 500->Alto Jahuel 500` coupler from its
1663 MW N-1 limit to 3606 MW lowers the energy cost by about 7 M USD.

Line losses follow the global `model_options.use_line_losses` that the
converter writes (`true`, or `false` with `--no-line-losses`). A line
carries its own `use_line_losses` only where it differs from that value
(`false` on a line with resistance but no OSE2000 losses), so
`--set model_options.use_line_losses=false` or
`--set model_options.line_losses_mode=none` turns every loss off.

Dates such as `MesOct-2008`, `SemNov02-2010` and the recurring form
`SemOct01-*` are handled as OSE2000 does. A window with one recurring
and one dated end (`SemOct01-*` … `SemOct04-2007`) repeats its month
and week range each year up to (or from) the dated year.

## Minimum levels and filtration

By default the minimum levels (`EmbCotMin`, constant or per stage) are
hard volume bounds. OSE2000 filtration (`Vol2Fil`) is a forced outflow
that stays positive at low volume (Laja: 15.3 m³/s at the bottom of the
curve). A dry hydrology then cannot both filter and hold the minimum,
and SDDP has to recover through elastic feasibility cuts. The 2006 base
needs thousands of them in its first iteration. With
`--min-volume-cost C` (in $/hm³), the minimum levels become a soft
minimum volume (`soft_emin`, `soft_emin_cost = C`) above a hard bound of
zero, so the reservoir can go below its operating minimum at that cost.

gtopt writes filtration as `seepage_mode = convex_hull` by default: the
convex hull of the curve over the volume range (for a convex curve the
segment lines below and the chord above); `max_of_lines` (one
`q >= c_k + s_k·V` row per segment, every line at every volume) stays
available. The default conversion is **clean**. Each correction is logged
as one WARNING that names the reservoir.

## OSE2000 artefacts and the clean default

| Artefact | What OSE2000 does | Clean default | Why |
|---|---|---|---|
| Filtration positive at an empty reservoir (Lago Laja: 15.3 m³/s at 0 hm³, 17.6 m³/s at its 420 hm³ minimum) | Extrapolates the `Vol2Fil` line below the minimum level | Below the minimum volume `vmin`, the secant through the origin `q = q(vmin)/vmin · V`. The curve above `vmin` is unchanged. That reservoir gets `seepage_mode = segment_at_start` through `model_options.seepage_mode_reservoirs` (segment chosen at the start-of-stage volume, as in PLP), because its curve is no longer convex; the other reservoirs keep `max_of_lines` | An empty lake does not filter. A dry hydrology that meets the minimum level otherwise has no feasible stage |
| Downward jump at a breakpoint (Laguna Invernada: −7.54 m³/s at 97.994 hm³) | The segment after the jump starts below the previous one | That segment and the later ones are dropped; the previous segment is extended | Filtration does not fall when the volume rises. Under `max_of_lines` gtopt already ignored the lower segment inside the volume range |
| Hard minimum levels (`EmbCotMin`) | Hard bounds | Unchanged: hard, as in OSE2000. `--min-volume-cost C` makes them soft explicitly | Owner decision: the minimum levels are operating rules |
| Lines without an enforced limit (`LinFMax` = F) | Unlimited flow, losses computed | gtopt's unlimited line: no `tmax`, `line_losses_mode = none` (lossless: ONE free signed flow column per block, no loss columns or rows). The reactance stays, so KVL holds on it. `--unlimited-line-loss-envelope` (on under `--legacy-profile ose2000`) keeps OSE2000's losses instead: `loss_envelope` = rating (`LinPotMax`), the loss above it priced at 0.1 USD/MWh (see below). `--cap-unlimited-lines` makes the rating a hard flow limit instead (with losses). A line with no rating at all is unlimited and lossless in every mode; one WARNING lists those lines, and `--default-line-rating MW` gives them a rating. The report counts `lines_limited` / `lines_unlimited` / `lines_capped` | Owner decisions: OSE2000 has no limit on these lines, and hard caps at the stale subtransmission ratings shed load (2006 base: 37.5 TWh per hydrology) (2026-12-05); "a line without a limit is a line without a limit, without losses, with one flow variable" (2026-12-10). In the PLP mix, `--line-limits-from-plp` (planned) takes PLP's limits |

`--legacy-profile ose2000` keeps the data as published (`--raw-filtration`:
the curves as they are, `max_of_lines`; `--bess-profiles`: the BESS as
OSE2000's fixed dispatch profiles; `--unlimited-line-loss-envelope`: the
unlimited lines keep their losses).

**Loss above the rating of unlimited lines (`--unlimited-line-loss-envelope`).**
gtopt prices the loss of a line above its `loss_envelope` (flow above
`LinPotMax`) through an unbounded overflow column at the line's
`loss_overflow_cost`, whose gtopt default is the `demand_fail_cost`.
OSE2000 lets that flow through with no penalty, so with this option
`ose2gtopt` writes `loss_overflow_cost` = 0.1 USD/MWh
(`gtopt_shared.loss_overflow.LOSS_OVERFLOW_EPS`, the size of
`loss_thermal_cost`) on those lines: a small guard against fictitious loss
under negative bus prices, not a price on a genuine overload. At gtopt's
default, in `pncp_sic2006_2m` 15 lines ran above their rating (Araña 066
-> Rapel 066 at up to 54.6 MW on 15 MW), about 4.6 GWh of overflow loss
was charged at 332.752 USD/MWh (1.54 M USD of 34.34 M USD), the objective
moved with the VOLL although no demand went unserved, and the LMP of
Araña 066 rose by about 13 USD/MWh. Beyond the envelope the loss is
linear (the slope at the rating), so it is understated on heavy
overloads. The default (lossless unlimited lines) has no overflow tier.
Explicit flags override a profile's toggles.

`--no-filtration` leaves the curves out altogether. Use it as a
convergence reference only.

## Planned elements

OSE2000 marks the plan of works as elements with `FOpe = F` and an entry
date (`FecOpeIni`, e.g. `MesOct-2024`). The converter keeps them and
follows their dates:

- buses and batteries get an `active` schedule (0 before the entry month,
  1 from it); lines get their `active` schedule as for any dated line;
- thermal and run-of-river units have `pmax` = 0 before their entry week.

gtopt skips lines, generators and demands on an inactive bus in that
stage. An element that is not in operation anywhere in the horizon is
left out with a WARNING. One WARNING counts the planned elements per
kind, and the report has `planned_<kind>` counts. `--drop-planned`
leaves them all out instead (counted as `planned_<kind>_dropped`).
Elements with `FOpe = F` and no date are never converted.

## Batteries (BESS)

OSE2000 bases since 2023 describe each battery twice:

- an optimisable storage: a plant in `CenEmbParAcu.csv` (`CenPotMax`
  discharge and `CenPotMin` < 0 charge [MW]) with its energy store in
  `EmbDatAcu.csv` (`EmbGenCnx` = the plant; `EmbEneMax`, `EmbEneMin`,
  `EmbEneIni` [GWh]);
- a fixed dispatch profile: a run-of-river twin in `CenPasParAcu.csv`
  (`CenFAcu = T`) with a per-block, per-hydrology series in `AflAcu`
  (negative = charging).

The published cases run the profiles (`SisEmbAcu = *`). By default the
converter reads `CenEmbParAcu` and `EmbDatAcu` from `Dat/<subsystem>/`
(whatever the case map says) and writes one gtopt `Battery` per plant:
`pmax_discharge`, `pmax_charge`, `emax` = `capacity`, `emin`, `eini`
[MWh], at the plant's bus. It keeps gtopt's daily-cycle default (one
`efin = eini` close per stage). OSE2000 gives no efficiency, so the round
trip is `--bess-round-trip-efficiency` (default 1, split as its square
root between charge and discharge). Commissioning follows the plant and
storage dates. A battery must be active in one contiguous period
(commission once, retire once); otherwise the conversion stops with an
error. The twins are left out, with one WARNING.
`--bess-profiles` (part of `--legacy-profile ose2000`) keeps the
OSE2000 profiles and writes no battery.

## Irrigation agreements

In standalone mode the Laja and Maule agreements exist only through the
OSE2000 virtual units (intakes `BocCap`, demands `RieDem`, balances
`RieBal`). A unit belongs to agreement *x* when its owner (`CenEmp`) is
`Riego X`. An irrigation demand or balance with another owner belongs to
the agreement of the balance it feeds. The units are used as given, and
one WARNING says that the agreement state (accounts, initial volumes)
cannot be initialised from OSE2000 data. The PLP mix (`--plp`) takes the
agreements and their state from PLP.

`--no-irrigation-agreements [LIST]` drops agreements (comma list such
as `laja,maule`; no value or `all` = every one). Their virtual units lose
their delivery minimums (`fmin` = 0), while their waterways stay, so the
water is still routed and accounted for physically. One WARNING lists
the dropped agreements. A name that is not in the case is reported.

## Network reduction (`--reduce-network plp`)

OSE2000 optimises on a reduced network, but CNE does not publish the
reduction outputs (`Sal\<case>\sisrdc\…`). `--reduce-network plp --plp
PLP_DIR` reduces the full `Ope` network to the size of the matching CEN
PLP case instead (for PNCP 2024-1: PLP 2024-01, 237 bars and 331 lines),
so that every PLP line keeps a corridor. The full network stays the
default.

**Recommended setting for reduced CNE runs** (the defaults stay
unchanged):

```bash
ose2gtopt convert <base> -o <case> --reduce-network plp --plp <PLP_DIR> \
  --flowgates iterate --flowgate-injections [--flowgate-solver cplex]
```

The reduction drops the lines inside a group, and with them the OSE2000
N-1 limits of station couplers and short lines that bind in the full
network. `--flowgates iterate` gives back the ones that bind under the
reduced dispatch, as user constraints on the reduced line flows, with
no full-network solve (see "Limits of lines inside a group" below). On
PNCP 2024-1 Jan-Feb 2024 with PLP 2024-01 (HiGHS, full network 93.79 M
USD), the CMg MAE at the kept buses went from 6.89 USD/MWh (no
flowgates) to 2.29 USD/MWh after 2 reduced solves, the same as gating
the binding lines of a full-network solve. Each round is one gtopt
solve of the reduced case: for a long SDDP case, find the line set on a
sub-case (fewer hydrologies, `--max-iterations 1`) and pass the
report's `flowgate_iteration.lines` as `--flowgates FILE` (a CSV
with a `line` column).

1. **Bus match.** Each PLP bar (`plpbar.dat`) is matched to an OSE2000
   bar:
   - first the alias table: the bundled
     `scripts/ose2gtopt/data/plp_bus_aliases.csv`, then
     `--plp-bus-aliases CSV`, with columns `plp_bus,ose_bus`; an empty
     `ose_bus` means no counterpart;
   - then the folded name with the voltage (`AltoNorte110` =
     `Alto Norte 110`);
   - then an in-order abbreviation at the same voltage. Each PLP token
     must be a word, a word prefix or a known abbreviation (`Nva` =
     Nueva, `Sta` = Santa, `Fco` = Francisco), so `PAzucar220` matches
     `Pan de Azucar 220`. A PLP suffix (`Tuniche154_II`) is tried first.
     Auxiliary bars match auxiliary bars.
   - If several bars of one station differ only by a section word
     (`Coronel A 066` / `Coronel B 066`), they all join one kept bus.
   - Other ties are broken by graph distance to the OSE2000 bars of the
     PLP bar's neighbours.

   What stays ambiguous or unmatched is reported, never guessed.
2. **Kept buses.** The matched bars are kept. Every other bar joins the
   kept bar nearest in series reactance (per unit, `X·100/V²`). Bars of
   an island without a kept bar stay as they are.
3. **PLP lines.** A PLP line whose two kept bars have no OSE2000 line
   between their groups gets the shortest OSE2000 path between them. Its
   inner bars join the nearer end, split at half the path reactance.
   This is skipped when the path runs through a third kept bar, or
   through a bar joined to one by a jumper (`X ≤ 1e-4` p.u.). Such a
   line is a genuine topology difference: OSE2000 sections the line at
   another PLP station.
4. **Equivalent lines.** Lines inside a group vanish. The lines between
   two groups become one equivalent with the parallel reactance and the
   loss-preserving resistance of `gtopt_reduce_network`; a line without
   reactance gives a separate DC equivalent.
   - Its limit per stage and block, direction by direction, follows
     `--corridor-capacity`:
     - `share` (default): the groups are copper plates, so the operating
       AC members split the corridor flow by susceptance. The limit is the
       flow at which the first member binds, `min_l F_l x_l / x_eq`
       (`gtopt_reduce_network.share_capacity`). An unlimited member never
       binds; the equivalent is unlimited only when every operating
       member is.
     - `sum`: the sum of its members' limits, each times its operation;
       unlimited when a member is unlimited (`LinFMax = F`). It is
       optimistic: the old rule, kept for comparison.
     - A DC equivalent always sums its members.
   - It operates when any member operates.
   - It has losses when a member has them; when unlimited, its
     `loss_envelope` is the sum of the members' ratings and its loss
     above it is priced at `--equivalent-loss-overflow-cost` (below). An
     unlimited equivalent with an unrated or lossless unlimited member
     (the default for `LinFMax = F` lines) stays lossless and is counted.
   - `--plp-line-ratings plp` uses the summed PLP limits of the PLP
     lines of a corridor instead of the OSE2000 limits.
5. **Elements.** Generators, demands, batteries and any other element
   with a `bus` move to the kept bar of their bar. A kept bus operates
   when any of its bars does. The reference angle moves with its bar.

`reduce_plp_report.json` (written next to the case) gives:

- the bus and line counts before and after;
- the match method of every PLP bar;
- the unmatched PLP bars, and OSE2000 bars shared by several PLP bars;
- every PLP line as `represented`, `internal` (both ends on one kept
  bus), `unmatched` (an end without an OSE2000 bar) or `no_corridor`
  (with the kept bars its OSE2000 path runs through);
- the paths pinned in step 3.

`busmap.csv` / `linemap.csv` map every original bus and line (uids) to
the reduced case, in the `gtopt_reduce_network` format.

PNCP 2024-1 with PLP 2024-01 reduces 2081 buses and 3782 lines to 230
buses and 386 lines; the reduction itself takes about 5 s. Of the 330
operational PLP lines:

- 287 are represented;
- 26 have an end with no OSE2000 bar. These are new substations in PLP
  that are not in the 2024-1 base (Illapa, Frontera, Ana Maria, Tineo,
  Los Notros, Nueva Centinela), plus `Malloa154`, which is ambiguous
  between `Malloa PreAS 154` and `Malloa PosAS 154`;
- 17 have no corridor because OSE2000 routes them through another PLP
  station.

Every bundled alias is confirmed (by the owner or by CEN Infotécnica)
and the table gives its source. `Ancoa500auxS` = `Ancoa Aux S 500` is an
example: by name it would match `Ancoa Aux 500` (the Alto Jahuel side),
but its lines to Charrua 500 and Entre Rios 500 end at the S section.

## Cascade (`--method cascade`)

`--method cascade` writes a multi-level SDDP
([cascade method](../methods/cascade.md)) over network fidelities.  The
main case stays the full network; the reduced levels are written next to
it as `CascadeLevel.system_file`s:

| Level | Name | System | Model | Next level inherits its cuts |
|-------|------|--------|-------|------------------------------|
| L0 | `uninodal` | full | single bus, `lossless`, 1 `head` aperture | for good (`-1`): relaxation |
| L1 | `reduced_transport` | `<name>.L1.json`: PLP-size, corridor equivalents (summed limits), no flowgates | no Kirchhoff, no losses, `lossless` | for good (`-1`): exact relaxation |
| L2 | `reduced_flowgates` | `<name>.L2.json`: the `--reduce-network plp` options (Kron, `--flowgates FILE`, `--flowgate-injections`) | Kirchhoff, losses as the case | with forgetting after `--cascade-forget N` (default 5): not a relaxation |
| L3 | `full_network` | full | Kirchhoff, losses as the case | final level and simulation |

- Every level states `model_options.lossless` (levels inherit
  `model_options` cumulatively): `true` on L0 / L1, the case's value
  (`false` unless the case is lossless) on L2 / L3.
- `--cascade-levels L0,L1,L2,L3` picks a subset (e.g. `L0,L1,L2` without
  the full network).  L1 / L2 need `--reduce-network plp --plp DIR`.
- `--cascade-iterations L0=20,L2=10` sets per-level caps.  Default: L0
  and L3 `--max-iterations`, L1 and L2 half of it; the global budget is
  their sum.  Every level stops at `convergence_tol` 0.01 or its
  stationarity tolerance (0.05 / 0.04 / 0.03 / 0.02).
- Apertures: L1 `scenarios // 4`, L2 `scenarios // 2` (`stride`), L3 all;
  `aperture_chunk_mode` stays the default `per_scene`.
- A schedule a reduced level changed is written under its own stem
  (`Line/L2_tmax_ab.parquet`) and only that level's elements use it.
  The per-level reports go to `L1/` and `L2/` (`reduce_plp_report.json`,
  `busmap.csv`, `linemap.csv`).
- `--flowgates iterate` is refused with `--method cascade` (it solves the
  case once per round): run it on a short sub-case and pass the lines as
  `--flowgates FILE`.
- `--cascade-forget -1` keeps L2's cuts at L3 too.  It is not exact: L3
  may then show a lower bound above its upper bound.

## Network reduction like OSE2000 (`--reduce-network ose`)

The published bases contain the configuration of OSE2000's reduction,
though not its outputs. `--reduce-network ose` rebuilds the reduced bar
set from that configuration:

- In a zone (`BarSis`) that the case's `SisEleRdc` table marks for the
  reduction (`SisRdcFOpe = T`), every bar is kept when
  `SisRdcFAct = F` and merged when `SisRdcFAct = T`.
- In any other zone, a bar is kept when `BarFRdc = T` or when it is a
  national-transmission bar (`BarTip = TxT`).
- The bars of `--keep-bars CSV` are kept too. The CSV has a `bar`
  column, or else its first column is used; use it, for example, for
  the bars that CNE publishes prices for.

A merged bar follows its `BarRdcAso` chain to the first kept bar. If
the chain ends or loops without reaching one, the bar joins the kept
bar nearest in reactance. The equivalent lines, element moves and
schedules are the same as for `--reduce-network plp`.
`reduce_ose_report.json` counts the kept bars by rule and the merged
bars by route. `busmap.csv` / `linemap.csv` map the original buses and
lines.

PNCP 2024-1 (the `PNCP Ope Manual` case) reduces 2081 buses and 3782
lines to 912 buses and 1308 lines; 878 of those buses are among the 915
bars that CNE's `02-Calcula` workbook publishes marginal costs for. With
those 915 bars in `--keep-bars` the result is 949 buses and 1350 lines,
covering all 915. The rule is inferred from the published flags and
results, not from OSE2000's source. OSE2000 also computes equivalent
line parameters, which are not published; gtopt's corridor equivalents
stand in for them.

## Kron equivalents (`--reduce-equivalent kron`, the default)

Both reductions build their equivalent lines by Kron (Ward) reduction:
the merged buses are eliminated from the DC susceptance matrix,
`B_red = B_KK - B_KM B_MM^-1 B_MK`.

`--reduce-equivalent corridor` keeps the simpler construction: it puts
the lines cut between two groups in parallel and gives zero impedance
to every line inside a group. A long path therefore loses the reactance
of the segments that fall inside a group, which changes how flow splits
between parallel paths. On PNCP 2024-1 truncated to 2024-02, compared
with a full-network solve, `kron` gives a median corridor-flow error of
13.7 MW against 17.9 MW for `corridor`, and a CMg p95 error of
30.9 USD/MWh against 33.0 USD/MWh.

- **PTDF.** The PTDF between kept buses equals the full network's for
  injections at kept buses, exactly when `--kron-threshold 0`.
- **Branches.** Every off-diagonal entry of `B_red` is a branch of
  reactance `1/|B_red[i,j]|` p.u.
  - A fill-in (no line joins its two groups) weaker than `R` times the
    smaller self-susceptance of its two buses is dropped
    (`--kron-threshold R`, default 0.01).
  - The threshold never drops a corridor of the network, the bus pair of
    a PLP line (`plp` mode), or a fill-in that is the only path between
    two parts of an island (`weak_corridors`, `forced_branches`,
    `weak_bridges` in the report).
  - The report lists the dropped branches and their share of the total
    susceptance (`dropped_susceptance_share`).
- **Corridors and fill-ins.** A branch between two groups that have
  lines between them keeps the corridor's limits, losses and schedules.
  A branch without such lines (a fill-in) is unlimited and always
  active, and lossless unless `--kron-resistance complex|dcloss`.
- **Weak fill-ins (`--kron-fill-in-max-x X`, default off).** Fill-ins
  (no line behind them) with a Kron reactance above X p.u. (100 MVA)
  are dropped, largest first, except PLP pairs and bridges (a drop that
  would split an island). This narrows gtopt's `X/V^2` range but is an
  approximation: a weak fill-in can carry a large share of the
  injections at a weakly connected kept bus (a bus with three weak
  branches sends 1/3 of its injection over each). The report gives the
  dropped |B| share (`kron.capped_susceptance_share`), the largest PTDF
  of a dropped fill-in (`ptdf_max_dropped`) and the largest PTDF change
  of a remaining branch (`ptdf_max_change`).
- **Resistance (`--kron-resistance`).** The Kron reactance of a
  corridor includes the series path through merged buses; its
  resistance depends on the mode.
  - `direct` (default) keeps the parallel resistance of the corridor's
    member lines. The series resistance inside groups is lost, so the
    R/X of a stretched corridor falls. Fill-ins stay lossless.
  - `scaled` multiplies the corridor resistance by `X_kron / X_direct`,
    keeping the members' R/X. Fill-ins stay lossless.
  - `complex` Kron-reduces the complex admittance `1/(R + jX)` and gives
    every corridor and fill-in `R = Re(1/-Y_red[i,j])`. A negative
    `Re(Z)` is set to 0 and counted (`kron.negative_resistance`). A
    fill-in with losses at one of its buses gets losses, with that
    corridor's segments and largest rating as its envelope.
  - `dcloss` keeps gtopt's DC loss form `sum_l (R_l/X_l^2) dtheta^2`
    exactly for injections at kept buses: with `T = [I; theta_m]` (the
    merged angles follow the kept ones), `G_red = T^T G T` and each
    branch gets `R = -G_red[i,j] * X_kron^2`. A negative `g` is set to
    0 and counted, which overstates the losses of that branch. Fill-ins
    get losses as in `complex`. With R << X the two modes nearly agree.
  - On PNCP 2024-1 truncated to 2024-02, line losses are 606 GWh full,
    367 GWh `direct`, 467 GWh `scaled`, 561 GWh `complex` and `dcloss`.
    At the full case's kept-bus angles, `dcloss` reproduces the physical
    marginal losses of the southern hydro feeders (Ralco -> Polpaico
    12.97 % vs 12.93 %), but the loss PWL the equivalents inherit
    (summed envelope, members' segments) prices them at 15.7 %. No mode
    lowers the CMg error yet, so `direct` stays the default.
- **Loss envelope (`--equivalent-loss-envelope`).** A lossy equivalent
  (a corridor of several lines, or a Kron fill-in) inherits the PWL
  envelope of its members (summed limits) or adjacent corridors, usually
  far above the flows it carries, so its secant segments overstate the
  losses at the operating point.
  - `inherit` (default) keeps that envelope.
  - `proxy` sets `loss_envelope` = `--equivalent-loss-margin` M (default
    1.5) times the largest |flow| of the proportional dispatch on the
    reduced network (every generator at the same share of `pmax`),
    never above the inherited envelope. Single-member lines keep their
    own envelope. Flow above the envelope stays allowed up to `tmax`;
    gtopt prices its loss there as the overflow tier (below).
  - The proportional dispatch ignores hydro scheduling, so it undershoots
    some corridors (PNCP 2024-1, `--reduce-network plp`: 82 of 206 sized
    equivalents exceed their envelope, up to 9x). Before 1.4.0 the
    overflow price was the VOLL, so the envelope acted as a priced soft
    limit.
  - PNCP 2024-1 truncated to 2024-02, `--kron-resistance dcloss`, vs the
    full network (93.79 M USD, LP losses 606 GWh of which about 405 GWh
    physical): `inherit` 80.80 M USD, CMg MAE 6.95 USD/MWh, losses
    561 GWh; `proxy` 81.47 M USD, MAE 4.54 USD/MWh (p95 19.5 vs 37.2),
    losses about 374 GWh, with the overflow price doing part of the work;
    `proxy` with `--equivalent-loss-overflow-cost 0.1` 75.72 M USD, MAE
    6.75 USD/MWh, losses about 386 GWh (close to the full network's physical
    losses; the 1.4.0 default). `inherit` stays the default.
- **Overflow price of the equivalents (`--equivalent-loss-overflow-cost
  C|gtopt`).** Every lossy equivalent whose flow may pass its
  `loss_envelope` (an unlimited corridor: summed envelope; a Kron
  fill-in: the largest adjacent envelope; a `proxy`-sized envelope) gets
  `loss_overflow_cost` = C, default 0.1 USD/MWh
  (`gtopt_shared.loss_overflow.LOSS_OVERFLOW_EPS`, the size of
  `loss_thermal_cost`). Its loss above the envelope is physical loss of a
  real flow, not a limit violation, so it must not be priced at the VOLL
  (gtopt's default, which made the objective move with
  `demand_fail_cost` and raised the LMPs across the equivalent). `gtopt`
  leaves the field unset: gtopt's default, the behaviour before 1.4.0.
  The report counts the priced lines (`equivalents.loss_overflow`). The
  L1 level of `--method cascade` uses the same value.
- **Injections.** An element at a merged bus moves to the kept bus with
  its largest participation factor, `P = -B_KM B_MM^-1`. A demand no
  other element refers to is split over every kept bus that holds at
  least 5 % of it, with `lmax`/`lmin` scaled.
- **Limits.**
  - `--equivalent-limits sum` (default) applies the corridor rule of
    `--corridor-capacity` (the susceptance share by default, which agrees
    with `ptdf` on pure parallels; `sum` adds the member limits).
  - `ptdf` uses the corridor flow at which the first member reaches its
    limit; each member's share comes from the full network's PTDF.
  - Lines inside a group stay unmonitored in both modes, unless
    `--coupler-limits` or `--flowgates` carries them (below).
- **Station couplers between kept buses (`--merge-station-couplers`,
  default off).** A coupler (X <= 1e-4 pu) whose two ends are both kept
  stays a reduced line of about 1e-5 pu next to equivalents of up to
  1000 pu, which widens gtopt's `X/V^2` range (its unit-consistency
  check reports it as an error). With the option the two buses become
  one (a non-Aux name is the target; chains of couplers merge into one
  station), except a limited coupler that can bind: its proxy flow
  reaches `--limited-lines-threshold` of its limit, or a `--flowgates`
  FILE names it. The report lists the merges (`station_couplers`).
- **Limits of lines inside a group.** A binding N-1 coupler or line
  inside a group disappears with the reduction. Its flow is still exact
  for injections at kept buses: `f_l = sum_c alpha_c f_c` over the
  reduced lines `c` (from `a_c` to `b_c`), with
  `alpha_c = PTDF_full[l, a_c] - PTDF_full[l, b_c]`; the only error
  comes from the injections moved from merged buses.
  - `--coupler-limits` (default off): a limited station coupler
    (X <= 1e-4 pu) that follows one corridor (`|alpha_c|` >=
    `--coupler-share` 0.95 and the other corridors' `sum |alpha|` <=
    1 - share) caps that corridor at `tmax_l / |alpha_c|` per block, in
    the matching direction, never above its own limit. A coupler out of
    service leaves the corridor open. The report lists the applied
    couplers and the ones not in series (`coupler_limits`).
  - `--flowgates auto|iterate|FILE` (default none): each flagged limited line
    inside a group (couplers included, except those `--coupler-limits`
    applied) becomes two user constraints on the reduced line flows,
    `sum_c alpha_c line(c).flow <= tmax_ab` and
    `-sum_c alpha_c line(c).flow <= tmax_ba`, with the right-hand side
    per block in `UserConstraint/rhs.parquet` (1e5 MW while the line is
    out of service). `auto` flags the lines whose proxy flow reaches
    `--limited-lines-threshold` of their limit (with
    `--limited-lines-margin`); a FILE lists line names or uids (e.g.
    `ose2gtopt binding-lines` of a full solve). Terms with
    `|alpha| < --flowgate-prune` (1e-4) are dropped; the report gives the
    largest dropped sum (`flowgates.pruned_max`).
  - `--flowgate-injections` (default off) adds a term per injection the
    reduction moved from a merged bus `m` to a kept bus `k`
    (`generator.generation` +, `demand.load` -, `battery.discharge` +,
    `battery.charge` -), coefficient `PTDF[l, m] - PTDF[l, k]`. The
    flowgate is then exact for every injection in the lossless DC model.
    Without it, a line whose flow is set by local injections inside its
    group (e.g. a generator feeding a radial tap) is reconstructed badly.
    Batteries with an `active` schedule are left out
    (`flowgates.skipped_batteries`): gtopt does not resolve a battery
    reference in a stage where the battery is out of service.
  - `--flowgates iterate` needs no full-network solve. It solves the
    reduced case with gtopt (`--gtopt PATH`, else `$GTOPT_BIN` / this
    install; `--flowgate-solver NAME`), reconstructs the flow of every
    limited line inside a group from the reduced line flows plus the
    moved injections (the terms above, always included in the check),
    and adds flowgates for the lines whose flow exceeds the limit by more
    than `--flowgate-tolerance` (0.01) of it in some block. It repeats
    until no line is violated, a solve fails, or after
    `--flowgate-max-rounds` (6) solves; the case on disk is the one last
    solved (`results/` included, logs `flowgate_round<k>.log`).
    `--flowgate-seed auto|FILE` gives flowgates before the first solve.
    The report has one entry per round (`flowgate_iteration.rounds`:
    violated lines, largest excess in MW, lines added) and the final set.
- **Topology.** `B` holds every AC line, whatever its `active`
  schedule. An AC island without a kept bus (reached only over DC
  links) gets one of its buses promoted to kept.

## Reduction options shared by `plp` and `ose`

**Inactive lines.** Lines that never operate in the horizon are
removed before the grouping: lines whose `active` schedule is 0 in every
stage, such as retired or replaced configurations. They take no part in
the matching, grouping, path pinning or equivalents. The linemap lists
them as `never-active`, and the report gives their count
(`equivalents.inactive_lines`). On PNCP 2024-1 truncated to 2024-02,
564 of 3364 lines never operate.

**Bus sections (`--merge-aux-sections`).** A kept auxiliary bar (for
example `Ancoa Aux S 500`) joins the group of its main bar (`Ancoa 500`)
when station jumpers (X <= 1e-4 p.u.) connect the two, i.e. when they
are sections of one substation. Forced pairs and
`--plp-line-ratings plp` limits follow the merge. The report lists the
merged sections (`equivalents.aux_sections`).

**Folded losses (`--reduce-losses fold`).** The equivalents drop the
lines inside each group, and with them their losses. `fold` estimates
those losses per stage and block and adds them at the kept bus as a
loss demand named `losses <bus>`:

- a DC power flow of the full network, in which every demand draws its
  `lmax` and every generator injects its `pmax` (else `capacity`) times
  one factor that balances its island (proportional dispatch);
- each line with losses inside a group contributes `R_pu f^2 / 100` MW
  while it operates;
- `--fold-loss-scale K` multiplies the estimate.

Proportional dispatch spreads generation more evenly than an optimal
dispatch does, so the estimate is low. On PNCP 2024-1 truncated to
2024-02 it gives about 0.46 of the losses a full-network solve puts
inside the groups. Calibrate `K` against one full-network solve. The
folded losses are energy only: they do not change marginal loss factors.

**Limited lines (`--keep-limited-lines auto|CSV`, EXPERIMENTAL).**
Validated on one small case only (PNCP 2024-1 truncated to 2024-02),
where it improves on the plain Kron equivalent only marginally. The
equivalents
drop the lines inside a group, and with them any congestion on those
lines. `--keep-limited-lines` keeps both ends of every limited line
inside a group that can bind, so the line becomes a monitored corridor.
Station couplers (X <= 1e-4 p.u.) are never candidates.

- `auto` flags a line when its flow, in the full-network DC flow of a
  proportional dispatch (the one `--reduce-losses fold` uses) times
  `--limited-lines-margin M` (default 1), reaches
  `--limited-lines-threshold F` (default 0.8) of its limit in some block
  where the line operates.
- A CSV lists line names (`line` column) or uids (`uid` column). Use it
  for the binding lines of a full-network calibration solve:

  ```bash
  ose2gtopt binding-lines <solved case dir> [--results DIR] [--threshold 0.99] -o binding.csv
  ose2gtopt convert ... --reduce-network plp --plp DIR --keep-limited-lines binding.csv
  ```

  `binding-lines` writes the lines whose flow reached the threshold of
  their limit, with their binding hours.

The report lists the flagged lines and the added buses
(`equivalents.limited_lines`). In `ose` mode the added bars count as
`kept_by.limited_line`.

## Approximations

These are listed again in the report of each conversion:

- weekly data (maintenance, profiles, inflows) become monthly means;
- irrigation agreements (Laja, Maule) only appear through the virtual
  units' monthly flow bounds, not as rule curves;
- evaporation is not modelled;
- the network is the `Ope` (full) network. OSE2000 optimises its
  future-cost function on a reduced network and simulates on the full
  one; gtopt runs SDDP on the full network directly, or on the PLP-size
  reduction of `--reduce-network plp` or the OSE2000-like reduction of
  `--reduce-network ose`;
- elements with `FOpe = F` and no entry date are left out (planned
  elements with a date are converted, see below).

## Validation

`scripts/ose2gtopt/tests/data/mini_ose` is a small synthetic database
in the flat layout. It has three bars, three thermal units, a reservoir
with a series plant, an intake and an irrigation demand, run-of-river
and solar units, and two hydrologies. The tests check each conversion
rule on it. The integration test converts it and solves it with
`GTOPT_BIN`.

The 2006 SIC base (181 bars, 138 monthly stages, 48 hydrologies)
converts in about one minute. The published expected marginal costs
(`Sal/BarSisCMgEta.csv`, US$/MWh) are the reference for the full SDDP
run.

## See also

- CNE node-price process: <https://www.cne.cl/tarificacion/electrica/precio-nudo-corto-plazo/>
- [plp2gtopt](plp2gtopt.md): the CEN PLP model, which is closely related

# infotec2gtopt — SEN AC network from CEN Infotécnica

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`infotec2gtopt` reads the public REST API of the CEN technical registry
([Infotécnica](https://infotecnica.coordinador.cl/),
`https://api-infotecnica.coordinador.cl/v1`, no login) and builds the
Chilean SEN AC network as a gtopt planning JSON.  It can then build AC
operating points for **every** (scenario, stage, block) of a solved gtopt
dispatch and run an independent pandapower AC power flow on each of them.

The tool is opt-in and stands alone: no other converter depends on it.

> **Data ownership.**  Every value the tool fetches belongs to the
> Coordinador Eléctrico Nacional (CEN).  The repository holds no CEN data.
> The cache and every output stay on your machine.  The tests use only an
> invented synthetic network.

## Commands

```bash
# 1. Fill the local cache with all element lists and technical sheets.
#    The run is resumable, sends about 4 requests/s and takes about an
#    hour on a first run.
infotec2gtopt fetch                       # cache: ~/.cache/gtopt/infotec2gtopt
infotec2gtopt fetch --refresh lists       # pick up new installations

# 2. Build the network offline from the cache.
infotec2gtopt build --offline -o net/ \
  --match-case case/planning.json         # name mapping to a PLP/PLEXOS case

# 3. Build one operating point per block from a solved gtopt case.
infotec2gtopt oppoint --network net/ --case case/planning.json \
  --results case/output --start-date 2026-01-01 -o op/

# 4. Run a pandapower AC power flow on every block, with distributed slack.
infotec2gtopt acflow --network net/ --oppoint op/ [--slack-weights pmax]
```

Switched reactor and capacitor banks (`--shunt-mode switched`) are
switched whole before the Q limits (`--bank-mode discrete`, the
default): every block starts with the banks out; at a bus below 0.95
p.u. a reactor goes out or a capacitor in, above 1.05 p.u. the reverse
(`--bank-band`), one bank per bus and round, until nothing changes (a
bank switched twice stays put).  The voltages it reads are those with
every unit held at its Q clipped to its limits: with unlimited Q a
1 MVA unit absorbing 400 MVAr keeps its bus at 1 p.u. and hides the
need for a reactor.  Each round of the Q-limit loop holds only the
units past their limit by at least half the largest breach.  `--bank-mode continuous` keeps the old
model (each bank a reactive unit regulating within [0, q]).  A
converged flow with an energised bus below 0.5 p.u. is the spurious
low-voltage solution of Newton-Raphson and counts as failed (the next
start is tried); under `--tap-mode oltc` every block starts from the
central taps.

`--virtual-svc N` gives a block that fails everything up to N virtual
SVCs (unlimited Q at 1 p.u.), each at the lowest-|V| bus of 100 kV or
more in the flow at the largest load scaling that still converges
(bisection on loads and dispatch); their Q, in `ac_virtual_svc.parquet`,
is the block's reactive deficit (a calibration input for a zonal
voltage-support requirement).

`acflow --svc-mode band --virtual-svc N` also measures the static
reactive requirement of every converged block: up to N virtual SVCs,
each at the bus of 100 kV or more (not held by a unit or the slack)
farthest outside the NTSyCS Art. 5-19 Estado Normal band (0.97-1.03 p.u.
at 500 kV, 0.95-1.05 at 200-500 kV, 0.93-1.07 below), holding it at the
band edge with the units left at the Q their limits gave them.  Their
Q (positive injected, negative absorbed; `kind = band` in
`ac_virtual_svc.parquet`, totals `band_svc_inj_mvar` /
`band_svc_abs_mvar` in `ac_blocks.parquet`) is comparable with the
"Requerimiento para Operacion Normal" of the CEN Estudio de Control de
Tension y Requerimientos de Potencia Reactiva.  The default
`--svc-mode collapse` places them only in blocks that fail.

Defects the voltage-stability check found and the fixes, each counted
in the quality / oppoint report:

- `transformer_z_base_implausible` (`build --no-fix-z-base` keeps the
  sheet's base): a sheet impedance base that makes the impedance on the
  rating exceed 100 % (34 kVA for a 42 MVA unit, a kVA / MVA slip) is
  replaced by the rating.
- `small_transformer_loop_opened` (`build --open-small-loops-mva`, 1 MVA;
  0 keeps them): a transformer below that rating that closes a loop is
  opened.
- Generic substation names (`build --generic-site-names`, default
  `TAP,TAP OFF`; empty restores the prefix match): two registry
  substations are called just `TAP OFF`, and every `TAP OFF QUILPUE` /
  `TAP OFF ALTO HOSPICIO` line end matched them as a prefix, so one bus
  joined 17 circuits from Iquique to Valparaiso and Illapel 110 kV.  Such
  a name now matches only exactly (or followed by a bay code), and a
  line-name end `TAP OFF <X>` also finds the tap `TAP <X>`.
- `relocated_pockets` (`oppoint --no-relocate-pockets` moves single buses
  only; `--radial-factor 0` disables both): a pocket of buses hanging on
  one branch (a bridge) rated below its peak net |P| / 1.5 has its
  injections moved to the bridge's other end.  The report has one row
  per pocket (bridge, rating, `from` -> `to` bus, buses, peak MW of
  generation, load and net injection moved) and the log one line each.
  A plant behind a station-service transformer because its tap is named
  by no host circuit is better repaired with a `tie` override (see the
  template).
- acflow tries a continuation start (`ramp`: loads and dispatch from
  30 % with warm starts) when the cold starts fail; cold Newton-Raphson
  misses peak blocks the network carries.

PV units turn PQ at their Q limits (an outer loop holds a unit past a
limit at that Q and reruns, and a unit with less than 1 MVAr of Q range is
PQ from the start; pandapower's own `enforce_q_lims` aborts
the process on this network with numba) and
the hits are counted per block (`q_limit_hits`);
`--no-enforce-q-lims` keeps them PV and reports the breaches instead
(diagnosis).  Units of a cluster of buses tied by near-zero-impedance
lines (< 2e-3 p.u.) share one voltage set point: two set points across
a bus coupler otherwise drive GVAr between them.

A power flow that does not converge is retried from a DC start and then
from a flat start.  If all three fail, a DC power flow screens the
transformers: each one loaded beyond `--open-weak-loops` (200 %) whose
two sides stay connected without it is opened, and Newton-Raphson runs
once more.  Such a transformer is a small unit meshing two voltage
levels, often a normally-open backup in reality.  The opened names are
kept per block (`opened`), and the next block starts from the full
network.  `--open-weak-loops 0` turns this off.

`--blocks 1-24` limits `oppoint` and `acflow` to some block uids for quick
runs.  Without it, every block of every scenario is processed.

## Option reference

`infotec2gtopt [-v] fetch|build|oppoint|acflow ...`; each sub-command
prints the details with `--help`.  `-v, --verbose` (before the
sub-command) enables verbose logs; `-o, --output DIR` (required) is
the output directory of `build` and `oppoint`.

| Sub-command | Options |
|-------------|---------|
| `fetch` (and `build`) | `--cache-dir` (default `~/.cache/gtopt/infotec2gtopt`), `--api`, `--pause S` (default 0.25), `--retries`, `--backoff`, `--offline` (cache only), `--refresh {none,lists,all}`, `--max-fichas N` (quick runs), `--lists` (subset of the element lists) |
| `build` | `-o DIR`, `--as-of DATE` (drop later elements), `--rejected` / `--unreviewed {use,skip,fallback}`, `--missing {typical,drop}`, `--season {summer,winter,min}`, `--bus-merge-tol`, `--min-leg-x-pct`, `--no-merge-switchyards`, `--overrides`, `--no-join-islands`, `--island-min-score`, `--no-level-transformers`, `--open-small-loops-mva`, `--no-fix-z-base`, `--no-tap-name-substation`, `--no-single-phase-banks`, `--keep-spare-shunts`, `--keep-mv-shunts-at-hv`, `--generic-site-names`, `--shunt-mode {fixed,switched}`, `--line-reactors {elements,ficha}`, `--phase-shift {none,vector-group}`, `--qmin-ratio`, `--q-defaults {ntsycs,legacy}`, `--implausible {typical,keep}`, `--slack UNIT`, `--vlimits LO,HI`, `--ac-fields {extras,gtopt}`, `--match-case JSON` |
| `oppoint` | `--network DIR`, `--case JSON`, `--results DIR`, `-o DIR`, `--mapping CSV`, `--demand-weights CSV` (columns `bus,block,mw`: measured withdrawals that spread the demand of each case bus over its nearest measured buses), `--overrides`, `--ac-fields {extras,gtopt}`, `--fuzzy-min-score`, `--radial-factor`, `--no-relocate-pockets`, `--start-date`, `--load-pf`, `--load-pf-class`, `--vset-class`, `--slack`, `--blocks` |
| `acflow` | `--network DIR`, `--oppoint DIR`, `--slack-weights {headroom,pmax}`, `--bank-mode {discrete,continuous}`, `--bank-band LO,HI`, `--svc-mode {collapse,band,targets}`, `--svc-targets 'BUS=vm;...'`, `--virtual-svc N`, `--open-lines 'NAME;...'`, `--no-enforce-q-lims`, `--tap-mode {central,oltc}`, `--oltc-band`, `--open-weak-loops PCT`, `--blocks`, `--export-pp DIR` |

`acflow --svc-mode` places virtual SVCs: `collapse` (default) only in a
block that fails; `band` also in every converged block, at the buses
outside the NTSyCS normal-state voltage band (their Q is the static
requirement); `targets` only at the `--svc-targets` control buses, held
at the given |V|.  `--open-lines` takes lines or transformers out of
service in every block (an operating-measure scenario).
`--export-pp DIR` writes the pandapower nets.

## How the network is built

| Element | Source | Model |
|---------|--------|-------|
| Bus | barras + substations | one bus per (substation, voltage level). Levels within 7 % merge (66/69 kV, 13.2/13.8 kV; `--bus-merge-tol`). |
| Line | tramos + `secciones-tramos/extended` | series sections aggregated (R, X and B summed). Ends are resolved from the paño or tap text. |
| 2-winding transformer | `transformadores-2d` | Z % at the central tap on its MVA base, split into R and X by the copper losses or a typical X/R. Off-nominal ratio t = (kV_AT/kV_BT)/(V_a/V_b). |
| 3-winding transformer | `transformadores-3d` | star equivalent z1 = (z12 + z31 − z23)/2 on a fictitious star bus, with pair impedances converted to the AT base. |
| Units | `unidades-generadoras` | pmax = gross Pmax; Q limits from Smax and the power factor (see below). PMGD units are skipped. |
| Shunts | reactors, capacitor banks | `Bus.shunt_q` (+ injects); `--shunt-mode switched` leaves switched banks out of `shunt_q`. |
| SVC / synchronous condensers | CER, condensadores síncronos | `pmax = 0` generators with Q limits. |

Line charging B is split half to each end and lumped into `Bus.shunt_q`,
because gtopt has no branch-susceptance field.  The `ac_extras.json`
sidecar keeps the true π-model data (b_us per branch, lengths, dates,
technical minimum) so that the AC export can rebuild it exactly.

**Thermal limits.**  `tmax = √3 · kV · I_th`, using the summer limit
(`--season summer|winter|min`).

**Phase shift.**  The default `--phase-shift none` writes no shift.  That
is exact when the clock numbers cancel around every loop, and it is robust
to errors in the sheets.  `--phase-shift vector-group` writes k·30° from
the vector group.  The quality report checks the loop consistency either
way.

**Topology repairs.**  Each repair is logged in the quality report.
- A line end is taken from the line name when its paño is missing, or
  when the paño's name states another voltage.
- A line whose two ends land on one bus takes its ends from its name
  (`line_self_loop_fixed_by_name`).
- A circuit whose sections all carry the bays of the whole circuit is
  split where a section name ends at a tap (`EST. N°86 - TAP OFF
  ENLACE`, `TAP OFF ENLACE - EST. N°382` → ATACAMA - TAP OFF ENLACE -
  MIRAJE; `line_split_at_tap`).  A one-section line named after a tap
  whose bays bypass it takes the tap at its place in the name
  (`line_tap_from_name`).  Only name parts that say `TAP` count.
- A section with no length keeps the topology as 1 km of typical
  values (`line_section_length_assumed`).
- A plant's HV switchyard that only transformers reach is merged into
  the same-named substation that has the lines (`CENTRAL RAPEL 230` →
  `RAPEL 220`).  `--no-merge-switchyards` turns this off.
- A shunt or SVC whose sheet gives the equipment's highest voltage
  (Um 123, 245 kV) goes to the site bus at most 15 % below it, not to
  a new unconnected bus (`device_kv_rated_mapped`).
- 3-winding star legs get at least `--min-leg-x-pct` (0.5 %) reactance.
  The star equivalent often gives a near-zero middle leg, and such a leg
  with an off-nominal ratio makes Newton-Raphson diverge on the real
  network.

**Islands.**  After the build, in this order:
1. The overrides file (`build --overrides FILE`) is applied: `merge`
   (bus a goes into bus b) and `tie` (a short line a - b, with r_ohm /
   x_ohm / rate_mva or 1 km of typical values).  Bus names are the
   network's `SITE kV` names.
2. A bus of a small island (with units, or ≥ 66 kV) is merged into the
   main-island bus of the same voltage whose substation name matches.
   The score is 1.0 for the same core name (owner, `CENTRAL`, `TAP
   OFF`, `S/E` dropped; a structure named `EST. N°129A (TAP MISTRAL)`
   is `MISTRAL`), 0.92 when the words of one name are a run of the
   other's (two words or 7+ letters: `LOS VIENTOS` in `VALLE DE LOS
   VIENTOS`, but not `TALCA` in `TALCAHUANO`), 0.9 for a trailing roman
   numeral or a one-word name cut short (`PETROQUIM`), else 0.8 × the
   difflib ratio.  A join needs `--island-min-score` (0.85) and a unique
   best candidate.  Joins go to `island_joins.csv` with their scores;
   `--no-join-islands` turns this off.
3. An island that is one voltage level of a substation whose other
   level is in the main island gets one typical transformer (rating
   1.25 × the island's Pmax, at least 30 MVA; flagged `typical`).
   `--no-level-transformers` turns this off.
4. `islands_left.csv` lists every other island that holds units, with
   its likely cause (`level_not_linked`, `line_lost` when a lost line
   names it, `no_line_in_registry`) and its two best-named main-island
   candidates, ready to copy into the overrides file.

`infotec2gtopt/templates/overrides.csv` is a template with synthetic
examples of every action.  Keep the real file outside the repository
(it holds network names).

**Commissioning.**  Every element has a commissioning date.  `build
--as-of` drops elements commissioned later.  `oppoint` switches elements
in service per stage date.  The API exposes no normally-open switching
state, so every element is assumed closed, and the report says so.

### Certification status

Every value carries its CEN certification status (Validado, En uso,
Sin Revisar, Rechazado).  `--rejected` and `--unreviewed` choose what to
do with each value: `use` it, `skip` it (treat it as missing) or
`fallback` (use the typical value).  The defaults are rejected = fallback
and unreviewed = use.  Missing required values get the typical value of
their voltage class (`--missing typical`).  Values outside the
plausibility range of their class are replaced by typical values unless
`--implausible keep`.  Every substitution is counted in the quality report.

## Outputs

| File | Content |
|------|---------|
| `network.json` | gtopt planning (bus, line, generator arrays) |
| `ac_extras.json` | AC data gtopt has no field for (see below) |
| `mapping.csv` | Infotécnica bus/unit ↔ case name (`match_name`, editable, `share` for splitting aggregate buses) |
| `quality.json`, `quality.md` | counts, field coverage by source, rejected/fallback values, islands, lost lines (`line_problems`), R/X/B plausibility per voltage class |
| `islands_left.csv` | islands with units outside the main island: cause and best candidates |
| `island_joins.csv` | islands joined by name, with the score |
| `op/units.parquet` | per block and unit: P, pmax, vset, PV flag, slack flag |
| `op/injections.parquet` | per block and bus: p_gen, p_load, q_load, p_unmatched, p, q |
| `op/blocks.parquet` | per block: gtopt DC losses and load that could not be placed |
| `op/network_stage_<uid>.json` | one static network per distinct in-service state |
| `op/ac_blocks.parquet` | per block: converged, iterations, V min/max, buses above 1.1 p.u. (MV < 66 kV and HV) and below 0.9, overloads (MVA), Q-limit violations, AC vs DC losses, redistributed MW, transformers opened |
| `op/ac_redispatch.parquet` | per block and unit: MW moved by the distributed slack, beyond pmin/pmax flags |
| `op/ac_summary.json` | aggregate counts, worst blocks, time per block |

**Name matching.**  Matching in `build` is deterministic, with no fuzzy
scores (`oppoint` adds a scored fallback, below).
- Buses match by normalised equality first (`Colbun220` = `COLBUN 220`).
  Then each word of an abbreviated PLP name must be a prefix of the
  site word in the same place, and the voltages must agree
  (`AJahuel220` = `ALTO JAHUEL 220`, `NvaPAzucar220` = `NUEVA PAN DE
  AZUCAR 220`).  Only unique matches are kept.
- Units match on plant keys with technology words, unit suffixes and fuel
  or configuration variants stripped.  `HE COLBUN U1` matches `COLBUN`,
  and `CC NEHUENCO II TG` matches `NEHUENCO_2-TG+TV_GNL_C`.
- `oppoint` rejects a match when the gtopt generator dispatches more than
  1.5 × the units' Pmax, or when the technologies differ.  The generator
  is then placed at its mapped bus instead.

Unmatched names are listed in the report.  Fix them by editing
`mapping.csv` and passing it back with `oppoint --mapping`, or with
`map_bus` / `map_unit` rows in the overrides file (gtopt name a →
Infotécnica name b, optional share), which `build` writes into the
mapping.

**Placing a dispatch.**
- gtopt internal buses that no line touches and whose own injections
  cancel in every block are left out.  These are the buses of
  DC-coupled storage, where PV charges the battery on one bus.
- A case bus with no Infotécnica name is placed at the buses of the
  same voltage in the substations of its matched units.
- Else by name score (as for islands) against the main-island buses of
  the same voltage (7 %): the best score if at least
  `--fuzzy-min-score` (0.9), a substation before a `TAP` / `CENTRAL`
  bus, and ties split evenly (`TO_Oeste220` → `TAP OESTE 220` and `TAP
  OFF OESTE 220`, half each).  Each placement is in the report
  (`fuzzy_buses`) with its score.
- Else at a placed neighbour through a case line (`via_line_buses`): the
  internal bus of a PLP battery or a level missing from the registry.
- A `drop` row of the overrides file (`oppoint --overrides`) leaves a
  case bus out.
- What still cannot be placed is reported per block (`unplaced`).
- A bus whose branches together are rated below its peak |P| / 1.5 (a
  load mapped behind a station-service transformer) has its injections
  moved to the branch's other end (`relocated_radial`); a plant mapped to a station-service bus moves the same way.

**gtopt AC fields.**  `build --ac-fields gtopt` writes the optional AC
fields of gtopt's AC transmission model: `Line.shunt_q` (line
charging) and `Line.smax`, `Generator.smax` / `vmin_pu` / `vmax_pu`,
and switched shunts as `capacitor_array` banks (negative `q_step` for a
reactor, switching band 0.97-1.03).  `oppoint --ac-fields gtopt` adds
`ac_fields/fields.json` (`Generator.vset` per case generator by the
cluster set-point rule) and `ac_fields/Demand/qload.parquet` (lmax ·
tan(acos pf) per stage and block).  The default (`extras`) keeps the
lumped form that any gtopt reads.

## Approximations

These are deliberate and documented assumptions, not data:

- **Load Q** comes from a power factor of 0.98 inductive by default
  (`--load-pf`, or per voltage class with `--load-pf-class`).
- **Generator Q limits** (`--q-defaults ntsycs`, the default), first
  rule that applies, each counted in the quality report as
  `unit_q_<rule>`:
  - `sheet_pf`: Smax·sin(acos pf) with a sheet power factor below 1;
  - `smax`: √(Smax² − Pmax²) when the sheet has Smax but no usable pf
    (a pf of 1 is a nameplate, not a Q capability);
  - `ntsycs_synchronous`: the NTSyCS minimum for synchronous units
    (Art. 3-7, nominal lagging pf 0.92): Pmax·tan(acos 0.92);
  - `ntsycs_inverter`: wind, PV and BESS deliver and absorb at least the
    NTSyCS Art. 3-9 Q (pf 0.95 at 95 % of Pnom: ±0.312·Pmax).  It is
    also the floor when the sheet gives less, so an inverter unit is
    never 0–0.  BESS are not named in Art. 3-9; the same rule applies.

  qmin = −0.5·qmax for synchronous units (`--qmin-ratio`) and −qmax for
  inverter units.  No capability curve is used.  `--q-defaults legacy`
  keeps Smax·sin(acos pf) with pf from the sheet or 0.9 (0.95 inverter).
  Source: NTSyCS, CNE, September 2020
  (<https://www.cne.cl/wp-content/uploads/2020/09/NTSyCS-Sept20.pdf>).
- **Voltage set points:** 1.02 / 1.01 / 1.00 p.u. for ≥ 345 / ≥ 154 /
  lower kV (`--vset-class`).
- **Taps** are at the central position.  `acflow --tap-mode oltc`
  regulates the LV voltage of every on-load tap changer inside
  `--oltc-band` (0.98-1.02), widened to 1.2 tap steps where one step
  is larger than the band (a narrower band makes the tap hunt).
- **Bus sections:** the public API does not link paños to bus sections,
  so each substation voltage level is a single bus.
- **Series capacitors** are counted but not modelled.
- **Aggregate case buses** (PLP/PLEXOS) are split over Infotécnica buses
  by `share` (default: equal shares, or pmax shares for units).
- **Distributed slack:** the AC − DC loss gap and any mismatch are shared
  by the committed units in proportion to their headroom (or pmax).

`acflow` builds its own pandapower net instead of reusing `gtopt2pp`.
`gtopt2pp` targets DC OPF: it folds the tap into X and carries no
resistance, charging or Q data.

## gtopt fields that do not exist yet

The converter has these data, but gtopt has no input field for them, so
they go to `ac_extras.json`: branch charging (`Line.shunt_susceptance`),
discrete tap steps and the tap side, MVA rating, generator voltage set
point, Smax and terminal voltage limits, per-block demand Q, switched
shunts and series capacitors.

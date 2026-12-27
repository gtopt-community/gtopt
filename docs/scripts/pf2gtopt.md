# pf2gtopt — DIgSILENT PowerFactory (DGS) to gtopt Converter

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Converts a **DIgSILENT PowerFactory** study case, exported as **DGS**
(the PowerFactory ASCII interchange format), into a single-snapshot
gtopt planning plus a dynamic-model side-car for gtopt-stability.

---

## Overview

PowerFactory projects (`.pfd`) are **encrypted**: no tool other than
PowerFactory can read them.  The interchange route is the DGS export,
a `;`-separated text file with one `$$<Class>;<columns>` section per
PowerFactory class (`ElmTerm`, `ElmLne`, `TypLne`, `ElmSym`, ...).
`pf2gtopt` reads DGS **versions 5.0, 6.0 and 7.0** (tested: 5.0 and
7.0) and writes, into the output directory (default `gtopt_<stem>`
next to the input):

| File | Content |
|------|---------|
| `<name>.json` | gtopt planning: one stage / block / scenario DC OPF |
| `<name>.dyn.json` | dynamic side-car (gtopt-stability schema v2) keyed by gtopt uids |
| `<name>.net.json` | gtopt-stability network case (same uids, p.u. on 100 MVA) |
| `pf2gtopt_report.md` | mapping report: per-class counts, collapse statistics, approximations, unmapped dynamic models |
| `pf2gtopt_classes.csv` | one row per (class, outcome, reason) |
| `pf2gtopt_skipped.csv` | every element not converted, with the reason |
| `pf2gtopt_bus_map.csv` | PowerFactory terminal → gtopt bus (node-breaker collapse map) |
| `pf2gtopt_element_map.csv` | PowerFactory element → gtopt array and uid |

```bash
pf2gtopt --info case.dgs                       # summary of the export
pf2gtopt --validate case.dgs                   # light sanity check
pf2gtopt case.dgs -o gtopt_case                # convert (clean DC OPF)
pf2gtopt case.dgs --legacy-profile powerfactory --ac-check report
                                               # replicate the PF load flow
gtopt gtopt_case/case.json --solver highs      # solve
```

---

## Exporting a DGS file from PowerFactory

Activate the study case, then either use the GUI (**File → Export →
DGS Format...**, ASCII, the whole active grid, "Export calculation
parameters" on) or the `ComDgsexp` command from the PowerFactory Python
API:

```python
import powerfactory as pf

app = pf.GetApplication()
app.ActivateProject("MyProject")
exp = app.GetFromStudyCase("ComDgsexp")
exp.SetAttribute("iopt_cfg", 0)          # export all classes
exp.SetAttribute("iopt_exp", 0)          # ASCII (.dgs), not a database
exp.SetAttribute("f_name", r"C:\export\case.dgs")
exp.Execute()
```

Notes:

- Export **all** objects of the active grids (types and graphics may be
  included; graphics are ignored).  Type objects (`TypLne`, `TypTr2`,
  `TypTr3`, `TypSym`, `TypTow`, ...) are needed for the impedances.
- For the dynamic side-car, include the composite models (`ElmComp`),
  their frames and the DSL models (`ElmDsl`) with their block
  definitions (`BlkDef`).  Exporting the DSL parameter names
  (`parameterNames`, PowerFactory 2022+) avoids the ambiguity described
  in [Dynamic models](#dynamic-models).
- `.dgs.xz` / `.gz` / `.zst` compressed files are read directly.
- The XML flavour of DGS is **not** supported (no sample was available);
  use the ASCII export.

---

## Reading the DGS file

- Every line is parsed with Python's `csv` module (`;` delimiter, `"`
  quoting), so quoted names holding `;` are safe.
- Encoding: UTF-8 (with or without BOM), then cp1252, then Latin-1
  (always decodes).  A decimal comma (`0,8`) is accepted in numbers.
- `OP = D` rows (deleted objects of an incremental export) are dropped;
  out-of-service objects (`outserv = 1`) are reported, not converted.
- Vectors `attr:SIZEROW`, `attr:k` and matrices `attr:r:c` are read by
  name; the `Matrix` and `General` sections are data tables and are not
  indexed as objects (their row numbers collide with object IDs).

---

## Static network

### Node-breaker collapse

PowerFactory models substations at node-breaker level: terminals
(`ElmTerm`) joined by couplers (`ElmCoup`), elements attached through
cubicles (`StaCubic`) with switches (`StaSwitch`).  `pf2gtopt` merges
the terminals joined by **closed, in-service couplers** (union-find)
into one gtopt `Bus`; an element whose cubicle switch is open is
reported as switched out.  The bus takes the name of its busbar
(`iUsage = 0`) with the most cubicles; duplicate names get the
substation as prefix.  DC terminals (`systype = 1`) and out-of-service
terminals are dropped.  Islands without any source are dropped too
(their load is reported); `--keep-dead-islands` keeps them.

### Element mapping

| PowerFactory | gtopt | Notes |
|--------------|-------|-------|
| `ElmTerm` (group) | `Bus` | `voltage` [kV], `vmin_pu`/`vmax_pu`, `lat`/`lon` (terminal or substation GPS), zone / area / grid in `description` |
| `ElmLne` + `TypLne` | `Line` (`type: line`) | `rline`/`xline` [Ω/km], `bline` [µS/km] or `cline` [µF/km]·2πf, × `dline`; `nlnum` parallel circuits; rating √3·U·`sline` (`InomAir` for overhead lines) × `fline` |
| `ElmLne` with `c:R1/c:X1/c:B1` | `Line` | PowerFactory's calculated per-circuit totals win |
| `ElmLne` + `TypTow` / `ElmTow` | `Line` | positive-sequence self terms `R_c1/X_c1/B_c1:k:k` of circuit k; mutual coupling ignored (reported) |
| `ElmLne` + `ElmLnesec` | `Line` | sections summed; rating = weakest section |
| `ElmTr2` + `TypTr2` | `Line` (`type: transformer`) | `uktr`, `pcutr` (or `uktrr`); impedance referred to the LV side, ratio at the HV side (MATPOWER convention); taps as the complex ratio 1 + n·`dutap`/100·e^(j·`phitr`) |
| `ElmTr3` + `TypTr3` | 3 × `Line` + star `Bus` | uk pairs HV-MV / MV-LV / LV-HV on the lower rating of each pair |
| `ElmZpu`, `ElmSind`, `ElmScap` | `Line` (`impedance`, `series_reactor`, `series_capacitor`) | |
| `ElmSym` | `Generator` | `pgini`, `Pmax_uc`, `Pmin_uc`, `cQ_min/max` per machine × `ngnum`; `q_min/max` in p.u. of `sgn`·`ngnum`; `vset` = `usetp` for voltage control |
| `ElmGenstat`, `ElmPvsys` | `Generator` | type from `cCategory` (wind, solar, battery, ...) |
| `ElmXnet` | `Generator` (`external_grid`) | `--xnet-pmax`, `--xnet-cost`; `bustp = SL` is the reference |
| `ElmAsm` | `Generator` (fixed) or `Demand` (motor) | |
| `ElmSvs` | `Generator` with P = 0 | Q range and set-point for the AC check |
| `ElmLod`, `ElmLodlv`, `ElmLodmv` | `Demand` | input modes PQ / PC / IC / SC / SP, `scale0`; negative loads → zero-cost `inj_` generators (curtailable in the OPF) |
| `ElmShnt` | `Bus.shunt_q` | steps × rating, scaled by (U_bus/U_shunt)² |
| `ElmVsc`, `ElmRec`, `ElmHvdc`, DC lines | — | HVDC / power electronics: reported as skipped |

The transformer vector-group phase shift (`nt2ag`·30°) is **ignored by
default** (the DC OPF is the same in a radial or shift-consistent
network); `--vector-group-shift` applies it.  Every approximation is
counted in the report.

### Reference machine

One reference bus per island: the PowerFactory flags (`ip_ctrl` on a
machine, `bustp = SL` on an external grid), else the largest unit of the
island; `--reference-unit NAME` (repeatable, name or DGS ID) overrides.

**Known limitation**: the reference-machine flag is only there when the
export definition carries it.  Many DGS files have no `ip_ctrl` column
(and no `ElmXnet`): the converter then has no way to know PowerFactory's
slack and picks the **largest unit** of each island (counted under
"reference machine chosen as the largest unit" in the report).  That
choice also fixes the operating point, because the slack's `pgini` is a
placeholder that PowerFactory's load flow overwrites: a slack exported
at `pgini = 0` stays at 0 MW while the largest unit absorbs its power.
When the case documentation names the slack, pass it explicitly.  The
VeraGrid `IEEE_39.dgs` is such a file: DIgSILENT's "39 Bus New England
System" report (§2.1.2) gives `G 02` (Bus 31, 0.982 p.u., 0°) as the
slack, the export has no `ip_ctrl`, and without `--reference-unit "G 02"`
the converter makes `G 01` (1000 MW, Bus 39) the slack and leaves `G 02`
at 0 MW.

```bash
pf2gtopt IEEE_39.dgs --legacy-profile powerfactory --reference-unit "G 02"
```

### Dispatch modes

- `--dispatch opf` (default): a DC OPF with the uniform `--gcost`
  (DGS has no costs), losses off unless `--line-losses-mode` is given.
  Line ratings: the MVA rating is `smax`; the MW flow limit `tmax_ab` /
  `tmax_ba` = `--rating-pf` × the MVA rating (default 1).
- `--dispatch fixed`: the PowerFactory operating point.  Every unit but
  the reference machine is pinned at its load-flow dispatch (`pgini`,
  negative ones become fixed `chg_` demands), thermal ratings are
  omitted, and the reference machine absorbs the losses: its range is
  widened and an `absorb_<unit>` demand with `sink_price = 0` takes any
  surplus (gtopt clamps a negative `pmin` to 0).  With `--ac-check
  report` gtopt then runs its Newton AC load flow on that dispatch.

`--legacy-profile powerfactory` turns on fixed dispatch, vector-group
shifts, dead islands and `--no-ac-q-limits`; explicit flags win.

### Automatic tap changers (`--oltc-adjust`)

The export holds the stored tap positions; PowerFactory's load flow
moves the automatic on-load tap changers.  `--oltc-adjust` (off by
default) does the same around an AC Newton of the converted network:

- automatic = `ntrcn` = 1 ("automatic tap changing").  `i_auto` /
  `i_auto_hl` are the **autotransformer** flags, not controllers;
- controlled bus: `t2ldc` 0 HV / 1 LV, `t3ldc` 0 HV / 1 MV / 2 LV; the
  3-winding tap is `ictrlside` when that winding has a tap changer, else
  the only winding with one (two candidates: not adjusted, counted);
- every round moves each tap whose controlled bus is outside
  [`usp_low`, `usp_up`] (else `usetp` ± half a step) one step, within
  the type's range; a tap that reverses is frozen; a round whose load
  flow fails is undone;
- in-phase taps only (phase-shifting taps are counted, not moved).

The planning and `<name>.net.json` get the moved ratios (the planning
line `description` names the move); `pf2gtopt_oltc.csv` lists every
automatic tap changer (controlled bus, band, voltage and position
before / after, status `in_band` / `at_limit` / `frozen` /
`out_of_band`).

### Reactive output and data checks

A unit that holds no voltage (a PQ unit: no `constv` control, so no
`vset`) keeps its load-flow reactive output: `qmin = qmax = qgini`
(× `ngnum`), which the AC check (Q = 0 clamped to the range) and
LinDistFlow read as a fixed Q.  `--no-pq-fixed-q` writes the capability
range instead (Q = 0 when the range holds it, the behaviour before).
Remote voltage control is not exported: the DGS exports seen so far
carry no controlled-bus pointer, so a `constv` unit holds its own
terminal at `usetp`.

Two checks report data without changing it (warnings):

- **radial overloads**: the DGS has no load-flow flows, but a radial
  branch (peeled leaf by leaf) carries the balance behind it (unit
  `pgini` minus load, losses neglected); \|P\| above 1.5 × its rating
  is reported (\|P\| is a lower bound of the MVA flow);
- **name / type rating**: a transformer whose type rating (× parallel
  units) is more than 1.5 × off the MVA in its name (`TR ... 5.5MVA`
  rated 60.5 MVA by its type).

---

## Dynamic models

`<name>.dyn.json` is the gtopt-stability side-car, **schema version 2**
(the contract is gtopt-stability's `docs/dyn-json.md`; the Python mirror
is `gtopt_shared/dyn_schema.py`).  One array per model, flat PSS/E
parameters (lower case, PSS/E CON order), each record keyed by the gtopt
`generator` uid; the stability parser is strict, so the names below are
exact.  `<name>.net.json` is the matching stability network case
(`NetworkCase`: buses, pi branches in p.u. on 100 MVA with the planning's
taps and shifts, units at the PowerFactory dispatch, P/Q loads) with the
same uids.  Every uid of it exists in the planning, in the same array:
a negative load is the planning's `inj_*` generator here too (`pgen` =
−P, `qgen` = −Q).  `pgen` is PowerFactory's `pgini`, the fallback of a
standalone stability run (the integrated path takes P from gtopt's
dispatch through operating points); the case records it as one
`pgen_fallback` repair.

**One network for gtopt and gtopt-stability.**  The network repairs
run on the extracted network **before** either output is written
(`pf2gtopt/repairs.py`), so the planning and `<name>.net.json` hold the
same buses, lines, impedances and reference: a dropped island is absent
from both, a floored branch has the same x in both (ohm at its kV in
the planning), the slack is the planning's `reference_theta` bus.
Each repair is an explicit option and is listed in
`pf2gtopt_stab_repairs.csv`, in the report ("Stability network
repairs"), in the side-car `network_repair_array` (`element`, `uid`,
`name`, `kind`, `detail`) and, for kept elements, in the planning
element's `description` (`repair z_floor: ...`).  Every planning line
carries `voltage` [kV], so its `resistance` / `reactance` are ohm.  A
line without a kV of its own takes the nominal kV of its from-bus (the
to-bus when the from-bus has none), with one warning that lists those
lines; it is an error when its two buses carry different kV (a
transformer exported as a line) or when neither the line nor its buses
have a kV (never a silent per-unit line).  The planning declares
`model_options.line_impedance_units = "ohm_kv"` so gtopt's coherence
checks know the convention; `--declare-impedance-units` forces it.  Repairs run only when the stability case is written (not with
`--no-dynamics` or `--single-bus`).

| Option | Default | Repair (`kind`) |
|---|---|---|
| `--stab-island main\|all` | `main` | gtopt-stability simulates one synchronous island with one slack: `main` keeps the energised island with the most buses and drops the rest from the planning too (`outside_island` for every bus, branch, unit, demand left out).  One reference per island in both outputs: `reference_demoted` for the others, `reference_added` (bus of the largest unit) for an island without one.  The default because a multi-island export is not usable otherwise. |
| `--stab-z-min PU` | `1e-4` | `z_floor`: \|z\| < PU (system base) → x = PU (PSS/E zero-impedance threshold; bus ties, zero legs of 3-winding star equivalents); `0` disables it (the load flow then fails on a zero-impedance branch). |
| `--stab-z-min-tap PU` | `1e-3` | `z_floor` for a branch with a ratio or shift (a ratio across a 1e-4 p.u. leg stalls Newton). |
| `--fix-suspect-units` | off | Apply the proposed conversion of suspect machine data (an `ra` that reads as ohms, see "Suspect units"); default: flag only. |
| `--missing-impedance tie` | `skip` | `missing_impedance_tie`: a line without impedance data becomes a tie (explicit fallback only; prefer Infotécnica parameters). |

```json
{
  "version": 2,
  "source": {"format": "PowerFactory DGS", "version": "7.0", "file": "case.dgs"},
  "planning": "case.json",
  "network": "case.net.json",
  "options": {"unmodeled_generator": "constant_power"},
  "genrou_array": [
    {"uid": 1, "name": "G1", "generator": 1, "td0p": 6.0, "td0pp": 0.036,
     "tq0p": 1.236, "tq0pp": 0.11, "h": 3.5, "d": 0.0, "xd": 1.8, "xq": 1.7,
     "xdp": 0.3, "xqp": 0.55, "xdpp": 0.25, "xl": 0.15, "s10": 0.1,
     "s12": 0.4, "mbase": 500.0, "ra": 0.003}
  ],
  "sexs_array": [
    {"uid": 1, "name": "AVR G1", "generator": 1, "ta_tb": 0.1, "tb": 0.05,
     "k": 200.0, "te": 0.05, "emin": 0.0, "emax": 4.0}
  ],
  "provenance_array": [
    {"array": "sexs_array", "uid": 1, "block": "avr_SEXS", "frame": "Gen_Frame"}
  ],
  "unmapped_array": [
    {"block": "gov_GOV", "frame": "Gen_Frame_wPSS",
     "reason": "custom / non-standard DSL model", "count": 139, "units": ["..."]}
  ]
}
```

- `options.unmodeled_generator` (`--unmodeled-generator`, default
  `constant_power`): how gtopt-stability treats units without a machine
  model (static generators, machines with incomplete data): a fixed
  injection, or `error`.
  The report states how many generators of the stability case have no
  machine model, their MW and share of the scheduled generation.  With
  `constant_power` above 20 % it warns (log and report): those units
  give no voltage support in the simulation and the operating point may
  be statically unstable (CEN SEN, 65 %: a real eigenvalue +1.28 /s);
  use `constant_current` until inverter models exist for them.
  gtopt-stability's `validate_case` emits the same warning
  (`share.unmodeled_constant_power`).
- Machines whose type lacks a required parameter (H, x'd, ...) are not
  written: they appear in `unmapped_array` as `TypSym (<model>)` with
  the missing names.
- `--machine-data CSV` supplies machine parameters the export lacks
  (columns `name` = ElmSym name, `source` = citation, side-car parameter
  names, optional `model`); `--machine-data-mode fill` (default) uses
  them only where the DGS has no value, `override` lets them win.  Every
  value taken is listed in the record's `provenance_array` entry
  (`fallback_params`, `fallback_source`): never mixed in silently.
- `python -m pf2gtopt.inertia --cache-dir <infotec2gtopt cache> --dyn
  <name>.dyn.json -o h.csv` writes such a CSV with `h` for the machines
  the side-car reports without H, from the cached Infotécnica unit
  sheets (`infotec2gtopt fetch`): (1) `infotecnica_h`, the sheet's H of
  the turbine-generator set; (2) `infotecnica_j`, hydro units only, the
  generator rotor's H = Jω²/(2S) from J, rated speed and MVA (turbine
  left out; values outside 1-6 s flagged); (3) `typical`, Kundur Table
  3.2 mid-range (hydraulic 3.0 s, thermal 2-pole 4.0 s; a thermal unit
  only when Infotécnica gives its technology).  Each row's `source`
  names the class and the API URL.  Engines and thermal units without
  an Infotécnica match get no row.  CEN_dgs_v2: of 134 machines without
  H, 89 from Infotécnica H, 1 from J, 30 typical, 14 left.

### Synchronous machines (`TypSym`)

PowerFactory stores the short-circuit time constants; the open-circuit
ones follow Kundur §4.2: T'd0 = T'd·xd/x'd, T''d0 = T''d·x'd/x''d,
T'q0 = T'q·xq/x'q, T''q0 = T''q·x'q/x''q (salient pole: T''q0 =
T''q·xq/x''q).  H = `tag`/2 on the machine rating, D = `dpu`,
`mbase` = `sgn`·`ngnum`.  Model: `genrou` with a q-axis transient
circuit (`tqs > 0`), `gensal` otherwise, `gencls` without transient
data (then x'd is taken from the saturated subtransient `xdsss`, noted
in `provenance_array`).  Saturation `sg10`/`sg12` when `satur = 1`.
PSS/E GENROU / GENSAL use x''d on both axes: a different `xqss` is
noted, not written.

**Suspect units.**  An armature resistance `rstr` above 0.05 p.u. or not
below x''d is implausible (typical 0.001-0.01; a large `ra` gives the
machine negative damping).  It is flagged, never changed: a
`provenance_array` note, a `suspect_unit` row in
`pf2gtopt_stab_repairs.csv` and the report section "Suspect machine
data".  When the value reads as ohms at the machine's rated `ugn` and
`sgn` (ra / (U²/S) plausible), the note proposes it, e.g. CEN HP PMG
MC3: "ra = 0.411 p.u. > 0.05 and >= xdpp = 0.208: looks like ohms
(0.02692 p.u. at 6.3 kV, 2.6 MVA)".  `--fix-suspect-units` (off by
default) applies the proposed conversion and records it in the same
places.

### Controllers (`ElmDsl`)

A controller is mapped only when its block definition name (the
`avr_` / `gov_` / `pcu_` / `pss_` prefix removed) is one of the standard
models below **and** every required parameter is found by name:

| Kind | Models |
|------|--------|
| exciter | `ieeet1` (incl. `IEEET1S`, saturation as E1/SE1/E2/SE2 or A/B), `sexs`, `esst1a`, `esst4b` |
| governor | `tgov1`, `hygov`, `ieeeg1` |
| pss | `ieeest`, `pss1a`, `pss2a` |

Parameter names come from the exported `parameterNames`, else from the
block definition `sParams`.  When the block also has limiting
parameters (`sLowLimPar` / `sUpLimPar`) and no names were exported,
their position in the `params` vector is not documented by DIgSILENT:
such controllers are reported unmapped unless `--dsl-limit-order
low-up` accepts the order `sParams`, lower limits, upper limits.  The
machine is found through the composite model (`ElmComp.pelm`, one
machine per frame).  Nothing is guessed: custom DSL models, missing or
miscounted parameters and controllers without a converted machine are
listed in `unmapped_models` and in the report (block, frame, count,
units, reason).

Converter controllers of a static generator (`ElmGenstat` /
`ElmPvsys`) whose block name is a WECC REGC_A or REEC_B (`REGC_A`,
`REGCA1`, `REGCAU1`, `REEC_B`, `REECB1`, ...) are not written to the
side-car (an incomplete record would be rejected by the strict
stability parser).  Their named parameters, even an incomplete set, go
to `<name>.ibr_dsl.json`; `pf2gtopt.controllers --ibr` builds the
REGCA1 / REECB1 records from them and fills only the missing
parameters with the typical set.  Accepted spellings: the PSS/E name
(any case), PSLF `Vtmax` / `Qmin` / `accel` of REGC_A as `volim` /
`iolim` / `khv` (`Accel` stays PSS/E `accel`), and `Iqhl` / `Iqll` as
`iqh1` / `iql1`; `mbase` always comes from the generator capacity.

SEXS: the side-car field is `ta_tb` = TA/TB (the PSS/E CON); a block
with a plain `Ta` is converted to `Ta/Tb` and noted in the provenance.
`avr_IEEET1S` saturation `A`, `B` (SE = A·e^(B·Efd)) is written as
`sat_a`, `sat_b`.

### Typical controllers and converter models (`pf2gtopt.controllers`)

Exports without controllers (the CEN DGS exports carry no `ElmDsl`,
and nothing for the static generators) are completed by a separate,
opt-in step on the written side-car:

```bash
python -m pf2gtopt.controllers --dyn X.dyn.json --planning X.json \
  --library <gtopt-stability>/lib/plant_types/sen_typical.json \
  [--census census.csv] [--ibr] [--ibr-typical wecc|legacy] \
  [--ibr-dsl X.ibr_dsl.json] -o X.ctl.dyn.json --coverage coverage
```

- Every machine record gets the exciter and governor of the library
  plant type `<prefix>hydro` (planning type `hydro`) or
  `<prefix>thermal` (any other machine); roles the side-car already has
  are kept.
- `--census`: the governor droop of the CEN Infotécnica sheet
  (`droop_pct` of the `cen_controles` census, matched by `dgs_name`,
  accepted between 1 and 20 %) replaces the typical `r` / `r_perm`.  It
  is the only census value used: the annex transcriptions rarely give a
  complete standard parameter set, and none is guessed.
- `--ibr`: `solar` / `wind` / `battery` generators get REGCA1 + REECB1 of
  `<prefix>ibr_pv|wind|bess`, `mbase` = the generator capacity, raised
  to |P|/0.95 and |Q|/qmax when the load-flow point needs it (noted).
  Real data first: the unit's own REGC_A / REEC_B `ElmDsl` parameters
  (`--ibr-dsl`, default `<name>.ibr_dsl.json` next to `--dyn` when it
  exists) win; the typical set fills the rest.  The coverage
  `converter` is then `dsl` (all from the DGS), `dsl+typical` or
  `typical`.
- `--ibr-typical wecc` (default) overlays the published typical set
  below on the library plant type; `--ibr-typical legacy` keeps the
  library values (see "Typical converter parameters").
- Every added record has a `provenance_array` entry: `fallback_params`
  = the library values, `fallback_source` = `typical: <reference>`, and
  the sheet droop in `notes`.  `--coverage` writes `<stem>.csv` (per
  generator: machine, exciter, governor, PSS, converter origin) and
  `<stem>.md` (MW by group, role and origin: source / Infotécnica /
  typical / none).
- `--turbine-rating CSV` (`name, p_max_mw, source`; written by
  `python -m pf2gtopt.inertia ... --turbine-out CSV` from the
  Infotécnica maximum gross power, concept 311): the governor upper
  limit (TGOV1 `vmax`, HYGOV `gmax`) becomes rating / mbase where the
  turbine is larger than the generator rating (noted in provenance).
- Charging units (P < 0) get no REGCA1 / REECB1 (REEC_B limits the
  active current to [0, Ipmax]); they stay to the side-car's
  `unmodeled_generator` policy, with a warning and a coverage note.
- With `--ibr`, `<stem>.md` lists the inverter-based units by converter
  origin and every unit that runs on typical parameters (all or some);
  the stdout summary carries `ibr_typical` and `ibr_converter_origin`.

#### Typical converter parameters (`--ibr-typical`)

`wecc` (default) is a published set, not a tuned one
(`scripts/pf2gtopt/ibr_typical.py`).  Each parameter takes the
"Typical Value" of EPRI 3002027129 [E] Table 4-2 (REGC_*, p. 4-8) or
Table 4-4 (REEC_*, p. 4-20); where EPRI gives none ("OEM") the WECC
2019 guideline [W19] typical point value (Table 10, p. 61: `kqv`).
REEC_B is a simplified REEC_A with the same parameter names (WECC REMTF
white paper, June 2019, p. 2 [WP]), so the REEC_* values apply 1:1.
The PSLF names `vtmax` / `qmin` / `accel` of the EPRI REGC table are the
PSS/E `Volim` / `Iolim` / `Khv` (WECC REMTF PV specification 2012,
Table 3, p. 8 [W12]).

| Model | Parameter | `wecc` | `legacy` | Source |
|-------|-----------|-------:|---------:|--------|
| REGCA1 | lvplsw | 0 | 0 | [E] T4-2 |
| REGCA1 | tg | 0.02 | 0.02 | [E] T4-2 |
| REGCA1 | rrpwr | 10 | 10 | [E] T4-2 |
| REGCA1 | brkpt | 0.9 | 0.9 | [E] T4-2 |
| REGCA1 | zerox | 0.4 | 0.5 | [E] T4-2 |
| REGCA1 | lvpl1 | 1.22 | 1.22 | [E] T4-2 |
| REGCA1 | volim | 1.2 | 2.0 | [E] T4-2 `vtmax`, [W12] |
| REGCA1 | lvpnt1 | 0.8 | 0.3 | [E] T4-2 |
| REGCA1 | lvpnt0 | 0.4 | 0.2 | [E] T4-2 |
| REGCA1 | iolim | -1.3 | -1.3 | [E] T4-2 `qmin`, [W12] |
| REGCA1 | tfltr | 0.02 | 0.02 | [E] T4-2 |
| REGCA1 | khv | 0.7 | 0.7 | [E] T4-2 `accel`, [W12] |
| REGCA1 | iqrmax / iqrmin | 999 / -999 | 999 / -999 | [E] T4-2 |
| REECB1 | vdip | 0.9 | -99 | [E] T4-4 |
| REECB1 | vup | 1.1 | 99 | [E] T4-4 |
| REECB1 | trv | 0.02 | 0.02 | [E] T4-4 |
| REECB1 | kqv | 2.0 | 0 | [W19] T10 (EPRI: OEM, 0-5) |
| REECB1 | iqh1 / iql1 | 1 / -1 | 1.5 / -1.5 | [E] T4-4 |
| REECB1 | vref0 | 0 | 0 | [E] T4-4 |
| REECB1 | tp | 0.02 | 0.05 | [E] T4-4 |
| REECB1 | vmax / vmin | 1.1 / 0.9 | 1.1 / 0.9 | [E] T4-4 |
| REECB1 | tiq | 0.02 | 0.02 | [E] T4-4 |
| REECB1 | dpmax / dpmin | 999 / -999 | 99 / -99 | [E] T4-4 |
| REECB1 | pmax / pmin | 1 / 0 | 1 / 0 | [E] T4-4 (battery keeps the library `pmin`) |
| REECB1 | tpord | 0.02 | 0.04 | [E] T4-4 |

No published point value, so the library value stays (listed in the
provenance `fallback_source`): the flags `pfflag`, `vflag`, `qflag`,
`pqflag` (control strategy, OEM), `dbd1` / `dbd2` (OEM; ranges
[-0.15, 0] / [0, 0.15] in [E], [-0.10, 0] / [0, 0.10] in [W19]), `qmax`
/ `qmin` (OEM; used with `vflag` = 1 only), the PI gains `kqp`, `kqi`,
`kvp`, `kvi` (OEM) and `imax` (OEM; ranges [1, 1.2] in [E], [1.0, 1.7]
in [W19]).  LVPL stays off: [E] gives `lvplsw` typical 0.

`legacy` = the `sen_typical.json` values unchanged: the voltage-dip
logic is disabled (`vdip` -99, `vup` 99), there is no reactive current
injection (`kqv` 0) and `iqh1` / `iql1` = ±1.5 lie outside the published
range [-1.1, 1.1] ([W19] Table 10).  Every PV plant then behaves as a
constant-P / constant-Q current sink whose reactive absorption grows as
1/V in a dip.  It stays reachable only to reproduce earlier runs.

- [E] EPRI 3002027129, *Model User Guide for Generic Renewable Energy
  System Models*, Technical Update, Oct. 2023,
  <https://restservice.epri.com/publicdownload/000000003002027129/0/Product>.
- [W19] WECC, *Solar Photovoltaic Power Plant Modeling and Validation
  Guideline*, Dec. 2019,
  <https://www.wecc.org/sites/default/files/documents/meeting/2024/Solar%20PV%20Plant%20Modeling%20and%20Validation%20Guidline.pdf>.
- [WP] WECC REMTF, *White Paper on Converting REEC_B to REEC_A for Solar
  PV Generators*, June 2019,
  <https://www.wecc.org/sites/default/files/documents/meeting/2024/WECC_White_Paper_Converting%20REEC_B%20to%20REEC_A.pdf>.
- [W12] WECC REMTF, *Generic Solar Photovoltaic System Dynamic
  Simulation Model Specification*, Sept. 2012,
  <https://www.wecc.org/sites/default/files/documents/meeting/2024/WECC-Solar-PV-Dynamic-Model-Specification-September-2012.pdf>.

### Static load models (`--load-models`)

Each demand of `<name>.net.json` gets a static load model from its
`ElmLod` type (`TypLod`).  PowerFactory's general load gives
P = P0 (aP v^kpu0 + bP v^kpu1 + (1 − aP − bP) v^kpu), and Q the same
with aQ, bQ, kqu0, kqu1, kqu:

| TypLod terms (equal exponents merged) | Record | Kind |
|---|---|---|
| one term per side | `exp_load` (`np`, `nq`) | exact |
| several, exponents in {0, 1, 2} | `zip_load` | exact |
| several, other exponents | `exp_load`, exponent of equal dP/dV at 1 p.u. | approximated (note) |
| no `TypLod` | typical `zip_load`: P constant current, Q constant impedance (IEEE Task Force on Load Representation, 1993) | typical (`fallback_params`) |

The DGS export has no frequency dependence: none is set.  The CEN Feb-2026
export: 808 demands (9105.6 MW), all exact `exp_load` from three types
(1.3/3, 0.18/0.6, 0/0).  `--load-models off` writes no record:
gtopt-stability then uses constant impedance for every demand.

---

## Validation

| Case | Source | Result |
|------|--------|--------|
| WSCC 9-bus (`nine_bus_avr_pss.dgs`) | VeraGrid DGS test export | fixed dispatch + AC check reproduces the textbook load flow (Anderson & Fouad): max \|ΔV\| 4.7e-5 p.u., max \|Δθ\| 0.0005° (`--dispatch fixed`; with `--vector-group-shift` the generator buses carry the YNd5 150° group angle, as PowerFactory reports it) |
| IEEE 39-bus (`IEEE_39.dgs`, DIgSILENT example) | VeraGrid repository | 46/46 branches equal MATPOWER `case39` (psse2gtopt fixture) to 1e-4 p.u. except three DIgSILENT data differences (transformer 20-34 reactance doubled, line 25-26 charging, 11-12 / 13-12 taps on the other winding); AC check vs pandapower Newton on the same data: max \|ΔV\| 2.4e-4 p.u., max \|Δθ\| 0.001°, losses 46.25 MW in both |
| CEN Chile (`CEN_dgs_v2.dgs`, DGS 7.0, PF 25) | Coordinador Eléctrico Nacional data via VeraGrid | 3,952 buses, 4,311 lines, 340 units, 947 loads in ~2 s; DC OPF and the load-flow replica solve optimal; the AC check does not converge on the full national export (also not with pandapower): open item |

---

## Limits

- Encrypted `.pfd` projects cannot be read; export DGS (ASCII).
- XML DGS is not supported.
- HVDC (VSC, LCC, DC lines, DC terminals) is reported, not converted;
  cases with active HVDC links (e.g. GB reduced) therefore do not match
  the PowerFactory load flow.
- Lines on a `TypGeo` geometry (tower coupling `ElmTow` with conductor
  types `TypCon`) carry no exported impedance matrix: pf2gtopt computes
  the positive sequence per circuit with the modified Carson equations
  and potential coefficients (Kersting, *Distribution System Modeling
  and Analysis*, ch. 4-5; `pf2gtopt/carson.py`, tested against Kersting
  Example 4.1): bundles, earth wires (Kron reduction), sag (2/3), earth
  resistivity 100 Ω·m (not in the export; reported as an approximation).
  Tower mutual coupling between circuits is ignored.  A line typed
  `TypGeo` without a tower coupling has no conductor data: skipped, or
  a tie with `--missing-impedance tie` (both reported).
- `--line-data CSV` gives per-km data for lines the export has no
  impedance for (`name` = ElmLne name or ID, `r_ohm_km`, `x_ohm_km`,
  `b_us_km`, optional `i_ka`, `source`); the DGS length applies, each
  line is a `line_data` repair with the row's citation, and it wins over
  `--missing-impedance`.  `python -m pf2gtopt.line_data CASE.dgs
  --cache-dir <infotec2gtopt cache> -o lines.csv` proposes rows from the
  Infotécnica line sections (same kV within 7 %, same circuit, name word
  overlap >= 0.5; `match` column with score and length ratio for
  review).  CEN_dgs_v2: 9 of the 74 untyped lines matched (66-220 kV
  transmission lines); the rest are plant collectors, cable yards and
  short cables that Infotécnica does not list.  With them the main
  island grows by 36 buses and the Newton load flow still converges.
- Load voltage dependence, characteristics (`ChaRef` / `ChaVec`), study
  case variations and operation scenarios are not applied: the export
  must hold the wanted operating point.
- Only the standard controller models above are mapped.

---

## Provenance and licences

`pf2gtopt` is a clean-room implementation.  The DGS layout was studied
in VeraGrid's DGS reader (`VeraGridEngine/IO/dgs`, MPL-2.0,
<https://github.com/SanPen/VeraGrid>) and in pandapower's PowerFactory
converter (BSD-3-Clause, <https://github.com/e2nIEE/pandapower>, the
per-machine scaling by `ngnum` and the `TypSym` field meanings); no code
was copied.  The shipped test fixture `scripts/pf2gtopt/tests/data/
synthetic.dgs` is generated by `dgs_builder.py` (project licence).  The
VeraGrid DGS exports (MPL-2.0) used by the validation tests stay outside
the repository; point `PF2GTOPT_DGS_DIR` at them to run those tests.

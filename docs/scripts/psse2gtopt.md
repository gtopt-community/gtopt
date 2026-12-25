# psse2gtopt — PSS®E RAW to GTOpt Converter

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

Converts a **PSS®E** (Siemens *Power System Simulator for
Engineering*) `.raw` power-flow file into a single-snapshot
**multi-bus DC OPF** GTOpt JSON planning, mirroring the role
[`plp2gtopt`](plp2gtopt.md) and [`sddp2gtopt`](sddp2gtopt.md) play for
the PLP and PSR SDDP dialects.

---

## Overview

PSS®E is the de-facto transmission-planning and power-flow tool used by
utilities and system operators worldwide.  A PSS/E study exports its
network as a `.raw` file: a fixed-order, comma-separated text file
describing buses, loads, generators, branches and transformers.

`psse2gtopt` reads the **RAW format, revisions 30 to 36,** and
emits a gtopt planning that `gtopt --lp-only` ingests directly:

- every in-service bus → a GTOpt `Bus` (referenced as `b<number>`);
- branches and transformers → `Line` entries carrying the per-unit
  reactance (three-winding transformers expand to a synthetic star bus
  plus three lines);
- generators → `Generator` entries (PSS/E has no costs, so a single
  configurable `--gcost` is applied);
- loads → `Demand` entries with the total active power
  `PL + IP·VM + YP·VM²` as inline `lmax` (negative loads → fixed
  injections).

`use_kirchhoff = true` makes this a proper DC OPF; GTOpt auto-pins one
reference bus per electrical island, so no slack handling is required.

**Format scope**: rev 32/33 use the classic positional reader; rev 30
and 31 (bus shunts in the bus record in rev 30, switched shunts without
`ADJM, STAT`), rev 34 and 35 (a leading `@!IC,...` header, the
system-wide `GENERAL` / `RATING` block, system switching devices, `NREG`
in the generator record, 12 ratings per branch) go through the header-driven AC reader
`psse2gtopt.ac_raw`, which reads the field positions from the `@!`
column headers when present.  Revisions before 30 are refused: their
record layouts differ.  RAWX (JSON) is not read.

### Who needs this tool?

- Engineers with a PSS/E network model who want to run a DC OPF /
  curtailment study in GTOpt.
- Teams cross-validating a PSS/E grid against GTOpt's network LP.
- Anyone delivered a planning study as PSS/E `.raw` snapshots (e.g. the
  Guatemalan *Programación de Largo Plazo* AMM database) rather than as
  an optimisation case.

---

## Installation

Installs as part of the GTOpt scripts package:

```bash
pip install ./scripts        # registers psse2gtopt on PATH
psse2gtopt --version
psse2gtopt --help
```

No dependencies beyond what the other converters already require.

---

## Quick start

```bash
# Show what's in a case (no conversion)
psse2gtopt --info case.raw

# A directory of snapshots: list resolves to the first .raw, or pick one
psse2gtopt --info ./PSS\(R\)Ev33 --raw PAESEPMED

# Schema sanity check (exit 0 if OK)
psse2gtopt --validate case.raw

# Convert (default: writes gtopt_<stem>/gtopt_<stem>.json next to the
# .raw, or inside the input directory)
psse2gtopt case.raw

# Explicit output dir + uniform generation cost
psse2gtopt -i case.raw -o gtopt_case --gcost 25

# End-to-end smoke test
psse2gtopt -i case.raw -o gtopt_case
gtopt --lp-only -s gtopt_case/gtopt_case.json
```

---

## CLI options

| Flag                          | Default  | Description                                                   |
|-------------------------------|----------|---------------------------------------------------------------|
| `INPUT` (positional)          | —        | `.raw` file or a directory of snapshots (alternative to `-i`) |
| `-i, --input PATH`            | —        | Same as positional, takes precedence                          |
| `--raw SUBSTR`                | —        | When the input is a directory, substring selecting one `.raw` |
| `-o, --output-dir DIR`        | inferred | Output dir (`gtopt_<raw-stem>` next to the input file, or inside the input directory); the JSON is `<dir>/<dir-name>.json` |
| `--name NAME`                 | raw stem | Planning / system name                                        |
| `--gcost $/MWh`               | `10`     | Base generation cost (uniform, or rank-0 cost with `--ldm`)   |
| `--gcost-step $/MWh`          | `1`      | Per-merit-rank cost increment when `--ldm` is given           |
| `--rating-set A\|B\|C`        | `A`      | Line/transformer rating: A=normal, B/C=emergency (fallback→A) |
| `--nomenclatura PATH`         | —        | Nomenclatura `.xls/.xlsx` for human-readable bus names        |
| `--ldm PATH`                  | —        | LDM (Lista de Mérito) `.xlsx` → rank-based merit-order gcost   |
| `--gen-costs CSV`             | —        | Per-unit cost overlay (`bus,id[,pmax],mw1,cost1,…`), see below |
| `--line-limits CSV`           | —        | Per-branch rating overlay (`from,to,ckt,tmax`), see below      |
| `--demand-fail-cost $/MWh`    | unset    | Unserved-energy penalty; unset, gtopt's default (1000)       |
| `--scale-objective N`         | `1000`   | Objective scaling divisor for numerics                        |
| `--single-bus`                | off      | Copper-plate single-bus planning (no lines)                   |
| `--info`                      | off      | Print case summary and exit                                   |
| `--validate`                  | off      | Run schema sanity checks and exit (0 = ok)                    |
| `--sanity-report PATH` | not set | Write the post-conversion data-quality report as JSON (the summary is always logged): per-kV `|X|/V²` / `R/V²` distribution and lines below the tie threshold, kV-class impedance outliers, X/R, non-standard / mistyped bus kV, zero-rated units (and those still committed), profiles outside [0, 1], reservoirs without `emin` under an agreement reserve level, water-right rewards above the demand fail cost.  Same report on an existing case: `python -m gtopt_shared.sanity_report case.json` |
| `-l, --log-level LEVEL`       | `INFO`   | `DEBUG` / `INFO` / `WARNING` / `ERROR` / `CRITICAL`           |
| `--no-color`                  | off      | Disable coloured output                                       |
| `--operator ID`               | `auto`   | System operator whose conventions apply: `auto` (detect from the input), `none` (generic), or `aemo` / `amm` / `cen` / `coes` / `eor` / `xm`.  The choice is logged; it does not change the output today (operator rules are being moved out of the converters) |
| `--stab`                      | off      | Also write the gtopt-stability AC network case `<name>.net.json` (see [gtopt-stability outputs](#gtopt-stability-outputs)) |
| `--dyr FILE`                  | —        | PSS/E `.dyr` dynamic data: also write the side-car `<name>.dyn.json` (implies `--stab`) |
| `--unmodeled-generator P`     | `constant_power` | Side-car `options.unmodeled_generator` (`constant_power`, `error`, ...) |
| `--stab-island main\|all`     | `main`   | Data repair (planning too): keep the energised island with the most buses (`main`) or every bus |
| `--stab-z-min PU`             | `1e-4`   | Data repair: branches with `|z|` below PU get `x = PU` (0 disables) |
| `--stab-z-min-tap PU`         | `1e-3`   | As `--stab-z-min` for branches with a ratio or shift |
| `--declare-impedance-units`   | off      | Write `model_options.line_impedance_units = "pu"` (on once gtopt accepts the key) |
| `--source-version X`          | detected | RAW revision to assume (`32` to `35`); see [Supported source versions](#supported-source-versions) |
| `-V, --version`               | —        | Print version and exit                                        |

---

## Supported source versions

| Revision | Supported | Tested | Notes |
|----------|-----------|--------|-------|
| `32` | yes | yes — `tests/data/ieee14.raw` | Classic comma-separated RAW |
| `33` (default) | yes | yes — `tests/data/ieee39.raw`, `synthetic.raw` | Classic comma-separated RAW |
| `34` | yes | yes — `tests/data/synth7_v34.raw` | System-wide block, switching devices; AC reader |
| `35` | yes | yes — `tests/data/synth7_v35.raw` | `@!` column headers; AC reader |
| `<= 31` | no | — | Parsed with a warning; treated as `32` |

**Detection**: the `REV` field of the case-identification line (after a
leading `@!` header line, if any).  The resolution is logged by the
converter.

`--source-version X` overrides the detected version.  An unknown version
(detected or given) falls back to the closest supported one with a
warning; a supported but untested version is kept with a warning.  The
same list is printed by `--help` (generated from `SOURCE_FORMAT` in
`psse2gtopt/raw_parser.py`).  See
[Supported source versions](../scripts-guide.md#supported-source-versions)
for every converter.

---

## PSS/E RAW input file format

A classic RAW file is a fixed sequence of sections, each terminated by a
line whose first token is the single character `0` (usually
`0 / END OF … DATA, BEGIN … DATA`).  The converter reads them
positionally rather than trusting the (optional, sometimes mojibake)
comments:

```
case-id line, title 1, title 2
BUS … 0 /
LOAD … 0 /
FIXED SHUNT … 0 /
GENERATOR … 0 /
BRANCH … 0 /
TRANSFORMER … 0 /     (4 lines / 2-winding, 5 lines / 3-winding)
AREA … (and the remaining sections, which are skipped)
```

Files are read as Latin-1 (PSS/E writes Windows-1252 / Latin-1 text).

### Record fields used (0-based indices, validated against
[`grg-pssedata`](https://github.com/lanl-ansi/grg-pssedata),
[MATPOWER](https://matpower.org) and
[PowerFlowData.jl](https://github.com/nickrobinson251/PowerFlowData.jl))

| Record       | Fields read                                                          |
|--------------|---------------------------------------------------------------------|
| Case-id      | `SBASE` (1), `REV` (2), `BASFRQ` (5)                                 |
| BUS          | `I` (0), `NAME` (1), `BASKV` (2), `IDE` (3), `AREA` (4), `ZONE` (5), `VM` (7) |
| LOAD         | `I` (0), `ID` (1), `STATUS` (2), `PL` (5), `QL` (6), `IP` (7), `YP` (9) |
| GENERATOR    | `I` (0), `ID` (1), `STAT` (14), `PT`→pmax (16), `PB`→pmin (17)       |
| BRANCH       | `I` (0), `J` (1), `CKT` (2), `X` (4), `RATEA` (6), `ST` (13)         |
| TRANSFORMER L1 | `I` (0), `J` (1), `K` (2), `CKT` (3), `CZ` (5), `NAME` (10), `STAT` (11) |
| TRANSFORMER L2 (2-wdg) | `X1-2` (1), `SBASE1-2` (2)                                  |
| TRANSFORMER L2 (3-wdg) | `X1-2` (1), `X2-3` (4), `X3-1` (7) + SBASE columns          |
| Winding line | `RATA` (3)                                                           |

> **rev 32 vs 33**: rev-33 bus records add `NVHI/NVLO/EVHI/EVLO` and the
> transformer L1 adds `VECGRP`; both are *trailing* fields the converter
> doesn't read, so a single reader handles rev 32 and rev 33.

### IDE (bus type) codes

`1` = PQ / load, `2` = PV / generator, `3` = swing / slack,
`4` = isolated (**dropped**, along with any load / generator / line that
references it).

---

## Mapping PSS/E elements → GTOpt

### Case-id → `options` + `simulation`

A `.raw` is a single power-flow snapshot, so the planning has **one
stage, one block (1 h), one scenario**.  `options.model_options` is set
to `use_single_bus = false`, `use_kirchhoff = true`,
`demand_fail_cost`, `scale_objective`.

### Buses → `bus_array`

Each non-isolated bus becomes `{uid: <number>, name: "b<number>"}`.
Lines, generators and demands reference buses by this name.

### Generators → `generator_array`

Each in-service generator with `PT > 0` becomes a `Generator` with
`pmax = PT`, `pmin = clamp(PB, 0, PT)`, `capacity = PT` and a **uniform
`gcost`** (PSS/E carries no cost data).  Out-of-service machines and
synchronous condensers (`PT = 0`) are dropped.

### Loads → `demand_array`

A PSS/E load is a ZIP load: constant power `PL`, constant current `IP`
and constant admittance `YP` (both in MW at 1 p.u. voltage).  Its active
power is evaluated at the solved bus voltage `VM` of the snapshot,
`P = PL + IP·VM + YP·VM²` — the MW PSS/E reports for the case (cases
such as the reduced WECC 240-bus model hold all their load in `IP`).

Each in-service load with `P > 0` becomes a `Demand` with
`lmax = [[P]]` (MW).  A load with `P < 0` (HVDC terminals or external
equivalents are often modelled this way) becomes a fixed zero-cost
generator `inj<bus>_<id>` with `pmin = pmax = −P`, so the snapshot's
power balance is preserved.  Out-of-service and zero loads are dropped.

### Branches + transformers → `line_array`

| Source                | GTOpt line                                                                 |
|-----------------------|----------------------------------------------------------------------------|
| Branch                | `reactance = X` (p.u.), `tmax_ab = tmax_ba = RATEA` (MW, 0 → large cap)     |
| 2-winding transformer | `reactance = X1-2` resolved to system base via `CZ`, `tmax = RATA1`         |
| 3-winding transformer | synthetic **star bus** + 3 lines with `Z1 = ½(X12+X31−X23)` etc.            |

The per-unit reactance is passed straight through (no `voltage` on the
line), so flows come out in MW and the flow-split among parallel paths
is exact.  Zero / near-zero reactances are floored to ±1e-5 to keep the
DC flow equation `f = (θ_a − θ_b)/X` well-posed.

**`CZ` impedance code**: `1` → already on the system base (used as-is);
`2` → on the winding MVA base, scaled by `SBASE_system / SBASE_winding`;
`3` → load-loss form (rare; logged and used as-is).

---

## Auxiliary AMM data (`--nomenclatura`, `--ldm`)

A PSS/E `.raw` has cryptic bus names and no economic data.  Two
spreadsheets shipped with the Guatemalan AMM package fill part of the
gap; both are optional:

- **`--nomenclatura Nomenclatura.xls`** — a `code → description` table.
  The converter expands each bus-name prefix (`AGU-230` →
  `Aguacapa-230`), keeping the voltage/unit suffix and disambiguating
  collisions by bus number.  Names are ASCII-folded so they stay valid
  LP labels / JSON references.

- **`--ldm "LDM <month> <year>.xlsx"`** — the *Lista de Mérito*
  (merit-order dispatch list).  The unit *order* is the only economic
  signal in the package, so a matched generator gets
  `--gcost + rank·--gcost-step`, making the DC OPF dispatch follow the
  real merit order; unmatched generators are placed after the whole
  list.

> **Match transparency**: the LDM lists ~120 plant codes while the RAW
> transmission model has fewer generator buses (small plants aggregate),
> so the match is partial — the converter **logs how many generators
> matched** (e.g. `matched 56 of 115`).  Unmatched units keep the
> fallback cost; inspect the log before trusting the merit ranking.

## Cost and rating overlays (`--gen-costs`, `--line-limits`)

Many PSS/E cases ship without economic data or branch ratings, while a
companion data set of the same network (e.g. a production-cost model)
has them.  Two plain CSV overlays bring them into the conversion:

- **`--gen-costs costs.csv`** — one row per generator keyed by PSS/E bus
  number and machine ID:

  ```csv
  bus,id,pmax,mw1,cost1,mw2,cost2,mw3,cost3
  1032,G,,352.94,54.64,705.88,56.81,1050,71.27
  1032,S,520,638,0,,,,
  ```

  `pmax` (optional; blank keeps `PT`) overrides the unit's maximum
  output, and `pmax ≤ 0` drops the unit.  `mwK`/`costK` is a piecewise
  marginal cost: segment *K* runs from the previous cumulative breakpoint
  (0 for the first) to `mwK` MW at `costK` $/MWh; the last segment is
  stretched or clipped to `pmax`.  A multi-segment unit becomes one
  generator per segment on the same bus (`g<bus>_<id>`,
  `g<bus>_<id>_s2`, …), which is exact for a convex (non-decreasing)
  curve.  Units not listed keep `--gcost`.
- **`--line-limits limits.csv`** — one row per branch or two-winding
  transformer, keyed by `from`, `to` (either orientation) and `ckt`;
  `tmax` [MW] replaces the RAW rating, blank or `≤ 0` = unlimited.

Extra columns are ignored, so an overlay may carry annotations (e.g. a
source type column).

## Limitations

- **No costs / merit order** — PSS/E RAW has no economic data, so the
  uniform `gcost` makes the OPF a feasibility / curtailment study, not an
  economic dispatch.  Edit the generated `generator_array` to add real
  costs if needed.
- **DC only** — reactive power, voltage magnitudes, tap ratios and phase
  shifters are ignored (standard DC-OPF assumptions).
- **Single snapshot** — one operating point per `.raw`.  Convert each
  snapshot (MIN / MED / MAX, season, …) separately.
- **RAWX** (the JSON form of v35) is not read; export as RAW.
- **HVDC, FACTS, GNE and induction machines** are not converted; the
  stability outputs list them as `not_modeled` repairs.

## gtopt-stability outputs

`--stab` (or `--dyr FILE`) writes, next to the planning:

| File | Content |
|------|---------|
| `<name>.net.json` | AC network case of gtopt-stability, keyed by the planning's uids: buses (uid = PSS/E number, 3-winding stars at `9000000 + k`), pi branches (`tap` / `shift` at `bus_a`, MATPOWER convention), generators at the RAW dispatch (`v_set` = solved VM on PV / slack buses), loads as P / Q at the solved VM (ZIP), shunts |
| `<name>.dyn.json` | Schema v2 side-car (`docs/dyn-json.md` of gtopt-stability): one array per model, PSS/E CON order, `mbase` / `ra` / GENCLS `xdp` from the RAW generator record (REGCA1, WECC REGC_A, goes to `regca_array` with `mbase` only; CSVGN1, the static var compensator, to `csvgn1_array` with the reactor `mbase`); a GENCLS with H = 0 gets `infinite_inertia: true` (PSS/E's EMF of infinite inertia behind ZSORCE, not gtopt-stability's fixed terminal voltage); REECA1 / REECB1 to `reeca_array` / `reecb_array` and REPCA1 to `repca_array` (see below); GGOV1 (33 CONs, or 34 with DELT) to `ggov1_array`; models outside the schema, orphans and refused records in `unmapped_array` with the reason |
| `<name>.stab_repairs.csv` | Every data repair, one row per element (also the side-car `network_repair_array`) |

Conversions follow PSS/E: transformer ratio `t1/t2` (CW 1/2/3), shift
`ANG1`, impedance `z·t2²` on the system base (CZ 1/2/3), magnetising
admittance (CM 1/2; CM 2 at `NOMV1`) at the winding-1 bus, 3-winding
units as a star `Z1 = ½(Z12 + Z31 − Z23)` (`STAT` 2 / 3 / 4 leaves only
winding 2 / 3 / 1 out), a negative branch `J` as the metered-end mark,
switched shunts at `BINIT`.  The check of a
conversion is the bus mismatch at the RAW's solved voltages
(`psse2gtopt.stab_case.mismatch`): below 2 MVA on ACTIVSg2000 (rev 34,
2000 buses), WECC 179 and IEEE 118; at 1e-5 MVA on the solved
`synth7` fixtures.

Repairs (never silent): `outside_island` (`--stab-island main`),
`reference_demoted`, `z_floor` (`--stab-z-min*`), `not_in_planning`
(an element the DC planning leaves out, e.g. a zero-P load),
`not_modeled` (HVDC / FACTS sections, a generator's step-up transformer
`RT, XT`).

**WECC renewables and GGOV1 in the side-car.**  Each controller is
linked to the device it drives on the same unit (bus, id); one without
it is an orphan in `unmapped_array` (an exciter / governor / PSS without
a machine model or on a REGCA1, a PSS without an exciter, a REECA1 /
REECB1 without a REGCA1, a second REEC on one converter, a REPCA1
without a REEC).  Changes made to
a mapped record are notes of its `provenance_array` entry and log
warnings, never silent:

- REECA1 / REECB1: the first ICON (remote bus of the voltage control)
  has no gtopt-stability counterpart: a remote bus is a warning and the
  terminal voltage is used.  PFLAG = 1 is written as 0 (no drive-train
  model, speed 1 p.u.), Thld / Thld2 / Iqfrz > 0 are kept with a warning
  (not modelled).  VDL1 / VDL2 points zero-padded after the last used
  one are moved past it, flat (exact: the table holds its last value).
  Flags outside 0 / 1 are refused.
- REPCA1: `reec` = the REEC of its unit; ICON regulated bus -> `busr`
  (0 = the unit's bus), measured branch from / to / ckt -> `line` (a
  branch or 2-winding transformer) measured at its from bus
  (`line_end`); `vref` = 0 (solved at initialisation, as PSS/E).
  Without a branch PSS/E measures the unit's own output: mapped exactly
  when the unit bus is radial (one line, the unit its only injection),
  refused otherwise (gtopt-stability always measures a line).
- GGOV1: `teng` > 0 and `dm` < 0 are refused (not modelled by
  gtopt-stability); a limiting `rup` / `rdown` (|value| < 99) is a
  warning; without DELT gtopt-stability's 0.005 s applies.

`python -m psse2gtopt.dyr SIDE.dyn.json NET.net.json -o OUT.dyr` writes a
side-car back as dyr; `dyr -> json -> dyr` is a fixed point after the
first canonical write.

**One network for gtopt and gtopt-stability.**  The stability case's
repairs reach the planning too (`psse2gtopt.stab_case.apply_to_planning`,
before the planning is written): elements outside the simulated island
are dropped from both (planning elements left on a dropped bus as
well, each an `outside_island` repair), a floored branch gets the same
`x` (`r = 0`), the stability slack is the planning's `reference_theta`
bus and a demoted reference loses it; each change is in the element's
`description`.  `--declare-impedance-units` writes
`model_options.line_impedance_units = "pu"` (psse2gtopt lines are per
unit on the system base; off by default until the gtopt parser accepts
the key).

---

## Cross-references

- [scripts-guide.md](../scripts-guide.md#psse2gtopt) — short reference.
- [plp2gtopt.md](plp2gtopt.md) / [sddp2gtopt.md](sddp2gtopt.md) — sister
  converters.
- [`grg-pssedata`](https://github.com/lanl-ansi/grg-pssedata) — the
  reference PSS/E v33 field definitions used to validate the parser.
- [MATPOWER `psse_convert_xfmr`](https://matpower.org) — the
  CZ-conversion and 3-winding star-equivalent maths.

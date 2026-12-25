# Converter options for one element or a set of elements

This page fixes one syntax for every converter option that applies to ONE
element or to a SELECTED SET of elements (plants, reservoirs, lines,
buses, ...), and lists the options every converter has today.  The shared
implementation is `scripts/gtopt_shared/element_options.py`.

## 1. The convention

**Subset option** (`--foo NAMES`):

- Element names separated by commas.  The flag is repeatable, and its
  occurrences add up: `--foo A,B --foo C` is the same as `--foo A,B,C`.
- The first explicit occurrence replaces a built-in default list.
- `--foo ''` empties the list.
- Spaces around names are dropped.

**Per-element value** (`--foo NAME=VALUE`):

- The flag is repeatable.  One occurrence may hold several
  comma-separated pairs: `--foo A=1,B=2`.
- When the same name appears twice, the later pair wins.
- The separator is `=`, split at the last `=`.
- When the option also has a global value, the plain flag sets that
  value: `--foo-mode cap`.  The per-element form is the same name plus
  `-for` (`--foo-mode-for NAME=VALUE`).  It overrides the global value
  for the named elements.
- When the option has no global value, the option itself takes the
  pairs (`--reservoir-energy-scale RAPEL=500`).

**Globs**:

- A token that contains `*`, `?` or `[...]` is a pattern
  (`fnmatch.fnmatchcase`) matched against the element names.
- For each element, the value comes from:
  1. an exact name, which wins over any pattern;
  2. otherwise the matching pattern given last;
  3. otherwise the global default.
- Converters that cannot expand patterns say so in their option help
  (plexos2gtopt, section 3).

**Matching**:

- By element name: exact match, case-sensitive.
- An option that matches in another way documents the exception in its
  help.  For example, `--spill-downstream` ignores case and a `CL_`
  prefix.

**Unknown names**:

- A name or pattern that matches nothing is an ERROR.  The message lists
  the closest valid names:
  `--plant-pmin: no gas-linked generator matches 'NUEVA_RENKA' (closest: NUEVA_RENCA)`.
- Some options ignored such names silently before this change.  For
  those options the message is a WARNING, so existing runs keep running.
  `--strict-names` makes it an error for every option.
- Options that already rejected unknown names still do.
- Each option documents what it matches against: element name, PLP
  central name, PLEXOS object name, bus number, and so on.

**Old spellings**:

- `NAME:VALUE` is accepted, with a deprecation warning, on the options
  that used it.
- An option that took one comma string still takes it.
- No existing command line breaks.

**Config and state files**:

- A converter that reads defaults from `~/.gtopt.conf` (plp2gtopt) or
  replays a state snapshot (`--from-state`: plp2gtopt, plexos2gtopt,
  pp2gtopt) takes the same text.
- A subset is written as `foo = A,B`; per-element values as
  `foo_for = A=1,B=2`.
- An explicit command-line flag replaces the configured default; it is
  not merged with it.

**Selection files**: options that read a CSV or JSON file of names stay
as they are.  The option is the file path, and its columns are
documented with the option.

### Shared helper (`gtopt_shared.element_options`)

| Name | Use |
|------|-----|
| `ElementListAction` | `action=` of a subset option; stores a list (`as_text=True`: one comma string) |
| `ElementValueAction` | `action=` of a `NAME=VALUE` option; `value_type`, `value_choices`, `legacy_colon`, `bare_value` |
| `add_strict_names_argument(parser)` | registers `--strict-names` |
| `on_unknown_policy(args_or_options)` | returns `"error"` under `--strict-names`, else `"warn"` |
| `resolve_names(tokens, names, ...)` | checks a subset against the case's element names and expands patterns |
| `resolve_values(spec, names, default=...)` | resolves per-element values: exact name, then pattern, then default |
| `parse_name_values(text, type, ...)` | parses `NAME=VALUE` text (from a config file, a state file or an old list value) |
| `closest_names`, `UnknownElementError` | suggestions for unknown names, and the error they raise |

**Reserve pricing.**  Reserve provision costs follow the availability
convention by default (cost per MW·h held, up and down, ≥ 0, no
expected-activation term); operator formulations such as the CEN PCP
activation pricing stay behind `--reserve-pricing cen` /
`--legacy-profile cen` (see
[plexos2gtopt](plexos2gtopt.md#reserve-pricing---reserve-pricing-availabilitycen)).

## 2. Syntax for the plpmanqeco ecological flows (feat/plp-manqeco)

Branch feat/plp-manqeco has `--eco-flow-mode
cap|hard|soft|volume|drop` and `--eco-flow-fcost`; its per-central
options follow this convention (as implemented):

```text
--eco-flow-mode MODE                        global mode, default of every central (default cap)
--eco-flow-mode-for CENTRAL=MODE            per-central mode, repeatable, comma pairs, globs:
                                            --eco-flow-mode-for PALMUCHO=volume,PANGUE=hard
--eco-flow-vol-ref CENTRAL=RESERVOIR        volume mode: reference reservoir (a reservoir NAME)
--eco-flow-vol-threshold FRACTION           volume mode: global threshold, fraction of the
                                            usable storage in [0, 1] (default 0.2)
--eco-flow-vol-threshold-for CENTRAL=FRACTION   per-central threshold (the --foo / --foo-for rule)
```

Implementation on that branch:

- `ECO_FLOW_MODES = ("cap", "hard", "soft", "volume", "drop")`.
- Register the per-central options with `ElementValueAction`:

  ```python
  parser.add_argument(
      "--eco-flow-mode-for", dest="eco_flow_mode_for",
      action=ElementValueAction, value_choices=ECO_FLOW_MODES,
      metavar="CENTRAL=MODE", default=conf.get("eco_flow_mode_for"))
  parser.add_argument(
      "--eco-flow-vol-ref", dest="eco_flow_vol_ref",
      action=ElementValueAction,
      metavar="CENTRAL=RESERVOIR", default=conf.get("eco_flow_vol_ref"))
  parser.add_argument(
      "--eco-flow-vol-threshold", dest="eco_flow_vol_threshold",
      type=float, metavar="FRACTION",
      default=conf.get("eco_flow_vol_threshold"))
  parser.add_argument(
      "--eco-flow-vol-threshold-for", dest="eco_flow_vol_threshold_for",
      action=ElementValueAction, value_type=float,
      metavar="CENTRAL=FRACTION",
      default=conf.get("eco_flow_vol_threshold_for"))
  ```

- `EcoFlowWriter` resolves each per-central option once against the
  plpmanqeco.dat central names (`entries`), not against every central,
  with `resolve_values(..., kind="plpmanqeco central",
  on_unknown="error")`; the error also lists the centrals of the file.
- `on_unknown="error"`: these options are new, so there is no silent
  behaviour to keep.
- `volume` without `--eco-flow-vol-ref` is NOT an error: the reference
  reservoir defaults to the largest reservoir among the upstream
  centrals named in the file, else the nearest reservoir walking
  upstream (waterways, turbines, spillways); a central with neither
  falls back to `cap` with a warning.  A vol-ref naming no reservoir
  warns and uses that default.
- `--eco-flow-vol-ref` or `--eco-flow-vol-threshold-for` given for a
  central whose mode is not `volume` gets a WARNING.
- Config keys: `eco_flow_mode_for = PALMUCHO=volume,PANGUE=hard`,
  `eco_flow_vol_ref = PALMUCHO=RALCO`, `eco_flow_vol_threshold = 0.2`,
  `eco_flow_vol_threshold_for = PALMUCHO=0.3`.
- Do not use `NAME:VALUE` or a separate `--eco-flow-centrals` list.

## 3. What was migrated (branch chore/converter-element-options)

| Converter | Option | Before | Now |
|-----------|--------|--------|-----|
| plp2gtopt | `--spill-downstream` | one comma string; unknown names silent | repeatable, patterns; unknown names WARN (never for the built-in default list) |
| plp2gtopt | `--disable-discharge-limit-for` | one comma string; silent | repeatable, patterns; WARN |
| plp2gtopt | `--reservoir-energy-scale` | `NAME:V` comma string; silent | `NAME=V`, repeatable, patterns; `NAME:V` deprecated; WARN |
| plp2gtopt | `--battery-energy-scale` | same | same |
| plp2gtopt | `--tech-overrides` | `name:type` string or file; silent | `NAME=TYPE`, repeatable, patterns, or a file; `name:type` deprecated; WARN |
| plp2gtopt | `--lift-line-caps` (shared, plp dialect) | `L:F` / `L`; silent | `L=F` / `L`, repeatable, patterns; `L:F` deprecated; WARN |
| plp2gtopt | `--strict-names` | — | new |
| plexos2gtopt | `--plexos-never-drain`, `--cogen-must-run`, `--loss-tangent-lines`, `--loss-sos2-lines`, `--lift-line-caps`, `--no-lift-lines` | one comma string; silent | repeatable; unknown names WARN after conversion, except the shipped default lists |
| plexos2gtopt | `--emission-import-buses` | one comma string; error | repeatable; still an error |
| plexos2gtopt | `--water-value-factor` | `RES:F` comma string; unknown reservoir silent | `RES=F`, repeatable; `RES:F` deprecated; WARN |
| plexos2gtopt | `--strict-names` | — | new |
| gasnet2gtopt | `--plant-pmin GEN=BAR` | repeatable; a missing `=` gave a traceback; silent | `ElementValueAction` (comma pairs, patterns, argparse error on a bad pair); WARN; `--strict-names` |
| tcheby2gtopt | `--commitment-period NAME=H` | repeatable; a missing `=` gave a traceback; silent | same as gasnet |
| almeida2gtopt | — | — | global options only (no per-element option yet) |

plexos2gtopt checks the names once, on the finished planning
(`plexos2gtopt/element_names.py`), because its extractors look the names
up deep in the bundle parsing.  It does not expand patterns: a pattern
there is reported as an unknown name.

## 4. Behaviour changes that need the owner's OK

All of these are WARNING-only by default.  None stops a run unless
`--strict-names` is given.

1. plp2gtopt `--spill-downstream`, `--disable-discharge-limit-for`,
   `--tech-overrides`, `--lift-line-caps`, `--reservoir-energy-scale`,
   `--battery-energy-scale`: a name that matches nothing used to be
   silent and now logs a WARNING.
2. plexos2gtopt `--plexos-never-drain`, `--cogen-must-run`,
   `--loss-tangent-lines`, `--loss-sos2-lines`, `--lift-line-caps`,
   `--no-lift-lines` (non-default values only), `--water-value-factor`:
   same change.
3. gasnet2gtopt `--plant-pmin` and tcheby2gtopt `--commitment-period`:
   same change.  A pair without `=` is now an argparse usage error
   instead of a Python traceback.
4. All migrated subset options are repeatable.  A second occurrence now
   adds to the first.  Before, the last occurrence replaced the earlier
   ones.
5. The deprecated `NAME:VALUE` spelling logs a WARNING each time it is
   parsed.
6. Proposed, not done: make unknown names an error by default
   (`--strict-names` on), one release after the warnings ship.

## 5. Inventory

The tables list the options as they were on `75d615c714`.  The Status
column compares each option with section 1:

- **mig**: migrated on this branch.
- **ok**: already follows the convention.
- **diff**: differs; the reason follows.
- **file**: the option is the path of a CSV or JSON selection file
  (allowed by the convention).

Abbreviations:

- Separators: `,` comma list, `;` semicolon list, `rep` repeatable flag,
  `n*` `nargs="*"` (space-separated).
- Unknown names: `err` error, `warn` warning, `sil` silently ignored.
- `cs` case-sensitive, `ci` case-insensitive.

### plp2gtopt (`scripts/plp2gtopt/_parsers.py`)

| Option | Line | Syntax | Unknown | Matches | Status |
|--------|------|--------|---------|---------|--------|
| `--spill-downstream` | 1673 | `,` cs→ci, `CL_` dropped | sil | central | mig |
| `--disable-discharge-limit-for` | 1752 | `,` cs | sil | reservoir central | mig |
| `--reservoir-energy-scale` | 1978 | `,` `NAME:V` | sil | reservoir | mig |
| `--battery-energy-scale` | 2004 | `,` `NAME:V` | sil | battery | mig |
| `--tech-overrides` | 2309 | `,` `name:type`, or file | sil | central | mig |
| `--lift-line-caps` (shared, `cli_flags.py:852`) | 1491 | `,` `L[:F]` | sil | line | mig |
| `--soft-min-flows` / `--pmin-as-flowright` | 1800 | `,` names or a CSV path | sil | central | diff (one value is either a path or names; kept) |
| `--ror-as-reservoirs` | 2172 | `,` plus `all`/`none` | err | central in the whitelist CSV | ok |
| `--ror-as-reservoirs-file` | 2185 | CSV `name,vmax_hm3` | err | central | file |
| `--line-override` | 1514 | rep `NAME:field=value[,...]` or CSV | err | line | diff (structured value; kept) |
| `--controllable-pst` | 1493 | `off`/`on`/CSV | — | line | file |
| `--irrigation-option` | 2501 | rep `ITEM=VALUE`, config | err | agreement item | ok (not an element) |
| `--eco-flow-mode-for` etc. | branch | see section 2 | err | plpmanqeco central | new, section 2 |

### plexos2gtopt (`scripts/plexos2gtopt/main.py`)

| Option | Line | Syntax | Unknown | Matches | Status |
|--------|------|--------|---------|---------|--------|
| `--plexos-never-drain` | 286 | `,` cs | sil | Storage | mig |
| `--emission-import-buses` | 558 | `,` cs | err | bus | mig |
| `--cogen-must-run` | 808 | `,` cs, `all` | sil | Generator | mig |
| `--pampl-uc-only` / `--pampl-uc-off` | 867 / 879 | `,` | sil | UC family | diff (family names, not elements) |
| `--loss-tangent-lines` | 1273 | `,` | sil | Line | mig |
| `--loss-sos2-lines` | 1309 | `,` | sil | Line | mig |
| `--lift-line-caps` (shared) | `cli_flags.py:894` | `,`, curated default | sil | Line | mig |
| `--no-lift-lines` (shared) | `cli_flags.py:969` | `,`, default Chacao | sil | Line | mig |
| `--plexos-line-lifts` | `_source_profile.py:222` | JSON table | sil | Line | file |
| `--water-value-factor` | 1486 | `,` `RES:F` | sil | Storage | mig |
| `--contingency-file` | 938 | JSON | not checked | contingency | file |
| `--lng-inflexible-cuts` | 742 | CSV columns | warn | LNG tank | file |
| `line_lift_report --lifted` | `line_lift_report.py:170` | `,`, text or JSON | sil | Line | diff (report tool) |
| `aemo_isp_expansion --candidate-prefix` | 2100 | rep, prefix | sil | category | diff (prefix, not name) |
| `uc_audit --hard-list` | 3171 | text file | reported | Constraint | file |
| shared `--commune-map` | `cli_flags.py:382` | CSV | sil | Generator | file |
| shared `--emissions-file` `generator_overrides` | `cli_flags.py:196` | JSON | sil | Generator | file |

### cen2gtopt

| Option | Location | Syntax | Unknown | Matches | Status |
|--------|----------|--------|---------|---------|--------|
| `--bus` / `--unit` | `main.py:64-65` | — | never read (dead) | — | diff (dead options; remove) |
| `--buses` | `marginal_period.py:437` | `,` ints, `all`, `default10`, `@file` | sil | bus_id | diff (ids are dropped silently) |
| `--buses-name-regex` / `--name-regex` | `marginal_period.py:445`, `buses.py:386` | regex, ci | empty, no message | bus name | diff (regex, not glob) |
| `--name` / `--central` / `--tech` | `heat_rate.py:822-824` | regex, ci, accent-folded | empty, no message | unit | diff (regex) |
| `--name-map` | `heat_rate.py:846` | CSV with `*` | sil | unit → generator | file |
| `--pcs FUEL=KCAL` | `heat_rate.py:857` | rep `=`; key lowercased | row status | fuel | ok (not an element) |
| `--bar-transfs` | `prepopulate_cache.py:214` | `,` | warn | bar_transf | ok |
| `--ref-bus` | `pcp_solution.py:669` | single name | sil | Node | diff |
| `buses show REF` | `buses.py:395` | id, exact, substring | message, exit 1 | bus | ok |

### pp2gtopt, psse2gtopt, pf2gtopt, sddp2gtopt

| Option | Location | Syntax | Unknown | Matches | Status |
|--------|----------|--------|---------|---------|--------|
| pp `--profiles` | `pp2gtopt/main.py:391` | column headers `kind[@by]:ref` | warn; error if none match | pandapower element | file |
| pp `--profiles-spec` | `main.py:403` | JSON/YAML | warn | same | file |
| psse `--gen-costs` | `psse2gtopt/main.py:131` | CSV (bus, id) | sil | machine | file |
| psse `--line-limits` | `main.py:138` | CSV (from, to, ckt) | sil | branch | file |
| psse `--ldm` | `main.py:125` | XLSX, ci | INFO count | bus name | file |
| pf `--reference-unit` | `pf2gtopt/main.py:172` | rep, cs | warn | unit or DGS id | ok (no suggestions yet) |
| pf `--line-data` | `main.py:215` | CSV | sil | ElmLne | file |
| pf `--machine-data` | `main.py:273` | CSV | sil | ElmSym | file |
| sddp2gtopt | — | none | — | — | — |

### Other converters

| Converter | Option | Location | Syntax | Unknown | Status |
|-----------|--------|----------|--------|---------|--------|
| gasnet2gtopt | `--plant-pmin GEN=BAR` | `__main__.py:73` | rep `=` | sil | mig |
| tcheby2gtopt | `--commitment-period NAME=H` | `main.py:77` | rep `=` | sil | mig |
| gridrecon2gtopt | `--substations` | `__main__.py:69` | n* cs | sil | diff |
| leap2gtopt | `--sheets` | `main.py:120` | n* cs | sil | diff (sheet titles) |
| leap2gtopt | `--fuel-map`, `--activity-links` | `main.py:123,126` | JSON | err / sil | file |
| osemosys2gtopt | `--electric-fuel` | `__main__.py:74` | rep cs, replaces default | sil | diff (no comma lists, no warning) |
| infotec2gtopt | `--lists` | `cli.py:276` | `,` not stripped | KeyError | diff |
| infotec2gtopt | `--overrides` | `cli.py:312,400` | CSV | event / sil | file |
| infotec2gtopt | `--slack` | `cli.py:381,431` | single, normalised substring | falls back silently | diff |
| infotec2gtopt | `--generic-site-names` | `cli.py:362` | `,` normalised | — | ok |
| infotec2gtopt | `--match-case`, `--mapping` | `cli.py:392,399` | JSON / CSV | reported | file |
| infotec2gtopt | `--svc-targets BUS=vm;...` | `cli.py:456` | `;` `=` | sil | diff (`;` separator) |
| infotec2gtopt | `--open-lines` | `cli.py:462` | `;` | warn | diff (`;` separator) |
| dlr2gtopt | `--circuit`, `--way-id`, `--section-id`, `--search` | `__main__.py:1104-1124` | single / rep id | empty | diff (source ids, not case elements) |
| dlr2gtopt | `--voltage-regex`, `--name-regex` | `__main__.py:1126` | Overpass regex | empty | diff (passed to Overpass) |
| dlr2gtopt | `--critical`, `--midspan-ground` | `__main__.py:1159-1393` | JSON / CSV | sil | file |
| dlr2gtopt | `--line-uid` | `__main__.py:1292,1483` | single int | not checked | diff |
| opendss2gtopt | `--hosting-buses` | `main.py:347` | `,` not stripped | not checked | diff |
| opendss2gtopt | `--shortlist-from` | `main.py:297` | results dir | — | file |
| opendss2gtopt | `vad_decomp_run --split-at` | `vad_decomp_run.py:1089` | `,` not stripped | err | diff (no strip) |
| opendss2gtopt | `vad_decomp_run --attach tag=bus,...` | `vad_decomp_run.py:1108` | `,` `=` | err | ok |
| opendss2gtopt | `vad_stochastic --map`, `--bus` | `vad_stochastic.py:887,890` | CSV / single | KeyError | file |
| opendss2gtopt | `atd_study --feeder` | `atd_study.py:1187` | n* int | sil | diff |
| ose2gtopt | `--no-irrigation-agreements [LIST]` | `main.py:235` | `,` folded | warn | ok |
| ose2gtopt | `--keep-bars`, `--plp-bus-aliases`, `--flowgates`, `--flowgate-seed`, `--keep-limited-lines` | `main.py:274-491` | CSV | warn / err / report | file |
| re2gtopt | `--names` | `__main__.py:954` | `;` normalised | sil | diff (`;` separator) |
| re2gtopt | `--types`, `--regions` | `__main__.py:951-952` | `,` | sil | diff |
| re2gtopt | `--name-map` | `__main__.py:976` | CSV | printed | file |
| rtsgmlc2gtopt | `--pollutants` | `__main__.py:113` | `,` | sil | diff |
| mpdist2gtopt | `--open` | `main.py:100` | `,` ints | err | ok (branch index) |

These converters have no element options: ts2gtopt, nrel2gtopt,
sienna2gtopt, cucdata2gtopt, igtopt, cvs2parquet, gtopt2pp, gtopt2plp,
gtopt2sddp, gtopt2plexos, gtopt2opendss.  Time, scenario and region
selectors (`--years`, `--scenario`, `--hours`, `--blocks`, ...) are not
element options and are out of scope.

### Summary

- The tables have 76 rows in 18 converters; a row may group options that
  behave the same.  Not counted: sddp2gtopt, which has none, and the new
  eco-flow options.
- 16 rows are migrated on this branch (`mig`).
- 10 already follow the convention or do not name elements (`ok`).
- 24 take a selection file (`file`).
- 26 still differ (`diff`).
- So 42 of the 76 rows were inconsistent before this branch: the 16
  migrated plus the 26 left.
- The common reasons for `diff`:
  - unknown names are ignored silently;
  - `nargs="*"` or `;` separators instead of a repeatable comma list;
  - comma lists that are not stripped;
  - regex or substring matching where the convention uses globs.
- Next candidates, in order:
  1. osemosys `--electric-fuel`;
  2. gridrecon `--substations`;
  3. infotec `--lists`, `--open-lines`, `--svc-targets` (keep `;` as a
     deprecated separator);
  4. opendss `--hosting-buses`, `--split-at`;
  5. re2gtopt `--names`, `--types`, `--regions`;
  6. rtsgmlc `--pollutants`;
  7. remove the dead cen2gtopt `--bus` / `--unit`.

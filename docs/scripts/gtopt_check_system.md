# gtopt_check_system — System-Definition Input Check

Audits the system definition of a gtopt case (buses, lines, generators,
batteries) against the CEN Infotécnica technical data and other
independent sources.  The case can come from any converter (`plp2gtopt`,
`plexos2gtopt`, hand-written JSON): the checker reads only the gtopt
planning JSON and its input tables, never the PLP or PLEXOS files.

Every difference gets a **verdict**, because Infotécnica can be wrong
too:

| Verdict | Meaning |
|---------|---------|
| `case_wrong` | The case disagrees with Infotécnica and with at least one more independent source, or only the case value fails physical plausibility |
| `infotecnica_suspect` | Infotécnica disagrees with the case and another source, or only the Infotécnica value fails plausibility.  Candidates to report to the CEN, never corrections |
| `unresolved` | No second source and no plausibility decision |

Confidence `high` needs two independent sources against the case
(Infotécnica plus one more); `medium` is Infotécnica plus plausibility
or geography.  A source equal to the case within 0.5 % is treated as a
copy of the same model (e.g. the PLP and PLEXOS reductions of the CEN
share their equivalents) and is not counted.

---

## Usage

```bash
gtopt_check_system all case.json --network NET -o report/
gtopt_check_system lines case.json --network NET --peer other_case.json
gtopt_check_system units case.json --network NET --infotec-cache CACHE \
    --turbines TURBINES --cne cne.xlsx
gtopt_check_system location case.json --network NET \
    --substations API --centrals centrales.json --verified verified.csv
gtopt_check_system topology case.json
```

`gtopt-check-system` is the same command.  `NET` is an
`infotec2gtopt build` directory (`network.json`, `ac_extras.json`,
`mapping.csv`); `CACHE` is its Infotécnica cache (`--cache-dir`), used
offline for the unit net capacity, the BESS sheets and the series
capacitors.

| Option | Default | Meaning |
|--------|---------|---------|
| `--network DIR` | required (not for `topology`) | `infotec2gtopt build` output (the reference) |
| `--infotec-cache DIR` | — | Infotécnica cache of the build (net capacity, BESS, series capacitors); read offline |
| `--turbines DIR` | — | Hydro turbine sheets `u<id>.json` (turbine Pnom and Qmax, for the production factor) |
| `--substations DIR` | — | Infotécnica API dump with `subestaciones.json` + `subestaciones/<id>.json` (UTM coordinates) |
| `--centrals FILE` | — | Infotécnica `centrales/extended` list (coordinates of the plants) |
| `--cne FILE` | — | CNE "declaración en construcción" workbook (PMGD, P.Generación, BESS sheets) |
| `--verified FILE` | — | Verified connections CSV (`bess`/`element`, `real_connection`, `kv`, `region`, `sources`) |
| `--anchors FILE` | packaged | Manual case bar → reference bus table (`bar,bus_names,note`; empty `bus_names` = no counterpart) |
| `--peer FILE` | — | Another gtopt case of the same system (e.g. the PLEXOS case when auditing the PLP one), used as an independent source |
| `--results DIR[=LABEL]` | — | Existing run output (repeatable): line congestion share and generator energy share.  No solve is run |
| `--x-tol`, `--r-tol`, `--cap-tol` | 0.35, 0.40, 0.10 | Line tolerances (relative, log-symmetric) |
| `--pmax-tol`, `--pmin-tol`, `--pf-tol`, `--bat-tol` | 0.10, 0.20, 0.15, 0.10 | Unit tolerances |
| `--gate-km`, `--neighbour-km` | 150, 60 | Location: geographic gate of the expected bar; bars closer than this are neighbours |
| `--fail-on` | `none` | Exit 2 when a row is `case_wrong`, or (`any`) has any verdict |
| `-o DIR` | `gtopt_check_system_<case>` | Report directory |

### Exit codes

| Code | Meaning |
|------|---------|
| 0 | The check ran (differences are findings, not failures) |
| 1 | An input cannot be read |
| 2 | `--fail-on` matched |

### Report files

| File | Content |
|------|---------|
| `lines.csv`, `units.csv`, `location.csv` | One row per case element (plus `InfotecnicaCentral` rows for plants missing from the case) |
| `corrections_parameters.csv` | `element_class,element,uid,field,from_value,to_value,unit,reason,source,confidence,source_format` — only `case_wrong` rows |
| `corrections_relocation.csv` | `central,from_bar,to_bar,reason,source,confidence,source_format` — the relocation columns plus the source format |
| `infotecnica_suspect.csv` | The differences where Infotécnica is the suspect |
| `summary.md`, `report.json` | Counts per class and verdict |
| `topology.json` | `topology` / `all`: the electrical and hydro topology reports |
| `deviations.csv` | Every compared value: `audit,element,field,class_key,case_value,ref_value,dev_rel,dev_abs,unit,direction,row_class,verdict,benign` |
| `warnings.csv` | The deviations above their threshold, with `level` (`WARNING` / `INFO`) |

`source_format` is `plp`, `plexos` or `gtopt`, taken from the case
metadata only (`system.version`, the converter state file next to the
JSON, element descriptions).

---

## Method

### Lines

Each case bar is anchored to reference buses (infotec2gtopt name match,
then the packaged manual table, then alias bars such as `X220_BP2`).
A case line A–B is compared with the **two-terminal equivalent** of the
reference corridor between the buses of A and those of B that crosses
no other case bar: complex nodal solve for R + jX (series, parallel and
meshed corridors alike), DC unit-transfer flows for the capacity
(first element to reach its rating), the same with the nominal
(transformer ONAN) ratings and with N-1 (each element carrying at least
5 % of the transfer removed in turn), and the flow-weighted line
length.  Case lines between the same bars form a parallel group.

Impedances are compared in p.u. on 100 MVA (the gtopt rule: Ω on the
line `voltage` when given, else p.u. on `ac_check_base_mva` with
`line_impedance_units = "pu"`, else V = 1).  The case capacity
(`tmax`, `tmax_normal`) is accepted when it matches any of the
forced/summer, nominal or N-1 corridor ratings.

Classes `OK`, `DIFF_X`, `DIFF_R`, `DIFF_CAP` (several may apply),
`NO_MATCH` (`TOPOLOGY_DIFF`: the reference path crosses another case
bar; `REFERENCE_ISLAND`; same reference bus).  Flags: `FACTOR_3`,
`FACTOR_SQRT3`, `KV_BASE(a/b)`, `PER_KM_WITHOUT_LENGTH`, `R0_LOSSY`,
`XR_ANOMALY`, `ASYMMETRIC_RATING`, `CAP_FACTOR_SQRT3`, `SOFT_CAP`
(penalised band, not compared), `SERIES_COMPENSATION` (the reference
build omits series capacitors: the X verdict becomes `unresolved`).

### Units

Generators are matched to Infotécnica plants (manual aliases, the
infotec2gtopt unit keys, normalised names; ties broken by the PMGD
prefix or Pmax within 20 %).  Generators of one plant form a group,
compared on its largest member (`GROUPED` for the others): fuel /
configuration variants count once, units `U1`, `U2` add up.

* **Pmax**: the largest value must not exceed the gross maximum
  (`PMAX_OVER_NOMINAL`); the nameplate (`capacity`) must not be below
  the net capacity (`NAMEPLATE_UNDER_NET`).  A `pmax` schedule below
  the nameplate is availability (`DERATED`, not a difference).
* **Auxiliary consumption** (station service): gtopt injects
  `(1 - lossfactor) x generation`, so the case net capacity is
  `pmax x (1 - lossfactor)`.  It is compared with the Infotécnica gross
  (11.1.4) and net effective capacity (11.1.6, i.e. gross minus the
  consumos propios of 11.1.5).  `case_definition` records which one the
  case uses (`net`, `gross`, `net_twice`, `below_net`, `neither`); a
  case nearer the gross (`AUX_NOT_DEDUCTED`) or deducting the
  auxiliaries twice — a net pmax plus a lossfactor
  (`AUX_DOUBLE_COUNTED`) — is `DIFF_AUX`, never `DIFF_PMAX`.
  `summary.md` adds the auxiliary share by technology (coal, gas,
  diesel, biomass, hydro, solar, wind) as a plausibility check.
* **Pmin**: `Commitment.pmin` (else `Generator.pmin`) vs the
  technical minimum; `PMIN_GT_PMAX`; `PMIN_MISSING` only when the case
  has unit commitment.
* **Production factor**: `Turbine.production_factor` vs turbine P/Q;
  a factor of 1 is the PLP flow-in-MW convention (`PF_UNIT_CONVENTION`).
* **Batteries**: power and energy vs the Infotécnica BESS of the site
  (or the CNE table), E/P and efficiency plausibility.
* Plants of at least 1 MW without a case generator:
  `MISSING_IN_CASE`.

### Location

Port of the audit: where the unit is connected (verified
table, CNE table for future solar / wind / BESS, Infotécnica plant,
the BESS record or the co-located PV plant), the expected case bar
(the nearest anchored bar along the reference network within the
geographic gate), and the class `OK`, `NEIGHBOUR`, `WRONG_AREA`,
`NOT_DETERMINED`.  `DISTANCE_SUSPECT` flags a unit farther from its
case bar than 70 km (distribution), 60 km (66–154 kV) or 100 km
(≥ 220 kV).

### Plausibility ranges

| Quantity | Range |
|----------|-------|
| Line X per km | 0.08–0.6 Ω/km |
| Line X/R | ≥ 300 kV 8–40, ≥ 180 kV 3–20, ≥ 90 kV 1.5–12, else 0.5–8 |
| Transformer z on its rating | 0.03–0.30 p.u. |
| Hydro production factor | 9.81e-3 · H · η, H 2–1300 m, η 0.80–0.95 |
| Battery | E/P 0.25–12 h, one-way efficiency 0.75–1 |

### Tolerances

The line X and R tolerances are the p95 of the relative error of the
matched elements that agree within 50 % (the #1031 rule), measured on
the CEN PLP 2026-10 base: X 0.35, R 0.40.  Capacities are published
discrete ratings, so their tolerance (10 %) is a rounding margin, not a
calibrated spread.

### Deviations and warnings

Every compared value gets a relative deviation `(case - ref) / ref` and
an absolute one (Ω on the line kV, MW, MWh, MW/(m³/s), p.u., km), in
`deviations.csv`.  A value warns only when **both** exceed the field
threshold, so a small element is never flagged on a percentage alone.
Each warning is one log line (element, field, case value, Infotécnica
value, deviation, class, verdict) and one row of `warnings.csv`.
`--fail-on` is independent of the warnings.

The fields where one direction is legitimate are asymmetric:

* `pmax`: a case value below the net is usually a declared or derated
  limit; above is physically odd.
* `bat_p`, `bat_e`: above the nameplate is suspicious, below is not.
* `cap`: above the physical rating is suspicious, below may be an
  operating limit.

For these a tight over-side threshold gives `WARNING`.  The under side
logs `INFO` between the tight and the loose threshold, and `WARNING`
beyond the loose one.

| field | compared | over / both rel | under rel | abs | options |
|---|---|---|---|---|---|
| `x` | line/transformer X | 0.25 | 0.25 | 2.5 Ω | `--warn-x-rel`, `--warn-x-abs` |
| `r` | line/transformer R (lossless case lines skipped) | 0.40 | 0.40 | 0.3 Ω | `--warn-r-rel`, `--warn-r-abs` |
| `cap` | capacity (`SOFT_CAP` skipped) | 0.10 | 0.25 | 20 MW | `--warn-cap-over-rel`, `--warn-cap-under-rel`, `--warn-cap-abs` |
| `pmax` | nameplate x (1 - lossfactor) vs net (else gross; gross for DIFF_AUX) | 0.04 | 0.50 | 2 MW | `--warn-pmax-over-rel`, `--warn-pmax-under-rel`, `--warn-pmax-abs` |
| `pmin` | Commitment/Generator pmin vs technical minimum | 1.0 | 1.0 | 20 MW | `--warn-pmin-rel`, `--warn-pmin-abs` |
| `pf` | production factor vs turbine P/Q | 0.15 | 0.15 | 0.1 MW/(m³/s) | `--warn-pf-rel`, `--warn-pf-abs` |
| `bat_p`, `bat_e` | battery power / energy | 0.05 | 0.25 | 1 MW / 4 MWh | `--warn-bat-p-over-rel`, ... |
| `bat_eff` | battery efficiency | - | - | 0.1 p.u. | `--warn-bat-eff-abs` |
| `dist` | unit to case bar | - | - | 75 km | `--warn-dist-abs` |

**Calibration.**  The benign rows are those of class `OK` or `DIFF_AUX`
in the CEN PLP 2026-10 and PCP 2026-11-09 cases.  The rule is:

* relative threshold: p95 of |relative| deviation, rounded up to
  1 / 1.5 / 2 / 2.5 / 3 / 4 / 5 / 7.5 × 10^k;
* absolute floor: p75 of |absolute| deviation (p95 for fields with an
  absolute deviation only).

`gtopt_check_system calibrate REPORT_DIR... [--by-class]` reproduces the
tables and prints the suggested thresholds.

Departures from the rule:

* `pmax` over 0.04: the p95 (0.037) rounded up, as the rule says.  It
  stays tight.
* `pmax` under 0.50: the p90.  The p95 (0.67) is set by renewable
  availability profiles.
* `cap` under 0.25: an operating limit is legitimate.
* Batteries: an engineering default, because there are fewer than 20
  benign rows.

Quantile tables (|deviation|, benign rows):

| field | class | side | n | rel p50 | rel p75 | rel p90 | rel p95 | rel p99 | abs p50 | abs p75 | abs p90 | abs p95 | abs p99 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| x | all | both | 140 | 0.06 | 0.137 | 0.192 | 0.223 | 1 | 0.479 | 2.17 | 5.63 | 9.82 | 46.9 ohm |
| r | all | both | 128 | 0.0729 | 0.148 | 0.264 | 0.314 | 0.344 | 0.1 | 0.281 | 0.645 | 1.51 | 1.86 ohm |
| cap | all | over | 30 | 0.006 | 0.043 | 0.068 | 0.088 | 0.088 | 1.63 | 12 | 25.9 | 44.5 | 44.5 MW |
| cap | all | under | 34 | 0.026 | 0.045 | 0.062 | 0.077 | 0.082 | 12.1 | 23.8 | 44.9 | 97.9 | 139 MW |
| pmax | all | over | 256 | 0.00376 | 0.00908 | 0.0214 | 0.0367 | 0.066 | 0.027 | 0.061 | 0.574 | 1.41 | 13.2 MW |
| pmax | all | under | 953 | 0.0828 | 0.21 | 0.465 | 0.665 | 0.926 | 0.48 | 2.29 | 12 | 25.9 | 83.3 MW |
| pmin | all | both | 35 | 0.5 | 0.667 | 0.87 | 0.9 | 0.902 | 3.81 | 18.9 | 69.2 | 100 | 112 MW |
| pf | all | both | 19 | 0.0407 | 0.0862 | 0.094 | 0.145 | 0.145 | 0.0483 | 0.0982 | 0.383 | 0.823 | 0.823 MW/(m3/s) |
| bat_p | all | over | 4 | 0.087 | 0.087 | 0.087 | 0.087 | 0.087 | 0.2 | 0.2 | 0.2 | 0.2 | 0.2 MW |
| bat_p | all | under | 9 | 0.0861 | 1 | 1 | 1 | 1 | 9 | 17.1 | 17.6 | 17.6 | 17.6 MW |
| bat_e | all | over | 7 | 0.0062 | 0.087 | 0.087 | 0.087 | 0.087 | 0.037 | 0.4 | 0.4 | 0.4 | 0.4 MWh |
| bat_e | all | under | 11 | 0.0469 | 0.0721 | 0.0861 | 0.0861 | 0.0861 | 6.4 | 85.5 | 88.1 | 88.1 | 88.1 MWh |
| bat_eff | all | both | 10 | - | - | - | - | - | 0 | 0.03 | 0.08 | 0.08 | 0.08 p.u. |
| dist | all | both | 2065 | - | - | - | - | - | 5.5 | 17.5 | 46.6 | 60.6 | 76.8 km |

Reactance by voltage class and Pmax by technology:

| field | class | side | n | rel p50 | rel p75 | rel p90 | rel p95 | rel p99 | abs p50 | abs p75 | abs p90 | abs p95 | abs p99 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| x | 110 | both | 20 | 0.0576 | 0.175 | 0.202 | 0.219 | 0.219 | 0.171 | 0.624 | 0.956 | 0.957 | 0.957 ohm |
| x | 154 | both | 17 | 0.0731 | 0.085 | 0.184 | 0.184 | 0.184 | 0.247 | 0.529 | 2.34 | 2.34 | 2.34 ohm |
| x | 220 | both | 74 | 0.0457 | 0.11 | 0.158 | 0.238 | 0.34 | 0.479 | 1.86 | 3.62 | 4.96 | 9.82 ohm |
| x | 500 | both | 6 | 0.14 | 0.192 | 0.192 | 0.192 | 0.192 | 0.75 | 0.85 | 0.85 | 0.85 | 0.85 ohm |
| x | <=66 | both | 4 | 0.0156 | 0.0803 | 0.0803 | 0.0803 | 0.0803 | 0.353 | 0.83 | 0.83 | 0.83 | 0.83 ohm |
| x | transformer | both | 19 | 0.141 | 0.198 | 1 | 1 | 1 | 5.89 | 10.1 | 46.9 | 105 | 105 ohm |
| pmax | biomass | over | 3 | 0.026 | 0.0526 | 0.0526 | 0.0526 | 0.0526 | 0.39 | 0.909 | 0.909 | 0.909 | 0.909 MW |
| pmax | biomass | under | 9 | 0.0231 | 0.0357 | 0.676 | 0.676 | 0.676 | 0.5 | 2.23 | 29.7 | 29.7 | 29.7 MW |
| pmax | coal | over | 1 | 0.00285 | 0.00285 | 0.00285 | 0.00285 | 0.00285 | 0.45 | 0.45 | 0.45 | 0.45 | 0.45 MW |
| pmax | coal | under | 5 | 0.0613 | 0.07 | 0.0953 | 0.0953 | 0.0953 | 23.4 | 35.5 | 43.1 | 43.1 | 43.1 MW |
| pmax | diesel | over | 6 | 0.00671 | 0.00671 | 0.0073 | 0.0073 | 0.0073 | 0.09 | 0.43 | 0.782 | 0.782 | 0.782 MW |
| pmax | diesel | under | 37 | 0.036 | 0.0854 | 0.646 | 0.671 | 0.991 | 0.655 | 7.91 | 14.3 | 38.7 | 134 MW |
| pmax | gas | over | 0 | - | - | - | - | - | - | - | - | - | - MW |
| pmax | gas | under | 12 | 0.0491 | 0.081 | 0.0812 | 0.313 | 0.313 | 9.21 | 31.5 | 32.2 | 222 | 222 MW |
| pmax | geo | over | 1 | 0.0169 | 0.0169 | 0.0169 | 0.0169 | 0.0169 | 1.41 | 1.41 | 1.41 | 1.41 | 1.41 MW |
| pmax | geo | under | 1 | 0.774 | 0.774 | 0.774 | 0.774 | 0.774 | 64.7 | 64.7 | 64.7 | 64.7 | 64.7 MW |
| pmax | hydro | over | 52 | 0.00467 | 0.00993 | 0.0183 | 0.0232 | 0.0526 | 0.03 | 0.054 | 0.44 | 4.62 | 16.8 MW |
| pmax | hydro | under | 176 | 0.224 | 0.506 | 0.737 | 0.809 | 0.983 | 1.54 | 5.8 | 16.9 | 34.9 | 86 MW |
| pmax | solar | over | 166 | 0.00368 | 0.0084 | 0.0228 | 0.039 | 0.209 | 0.02 | 0.05 | 0.35 | 1.25 | 11.1 MW |
| pmax | solar | under | 642 | 0.0767 | 0.164 | 0.306 | 0.471 | 0.771 | 0.34 | 0.84 | 3.85 | 9.36 | 41.2 MW |
| pmax | wind | over | 27 | 0.00223 | 0.0066 | 0.01 | 0.0101 | 0.0376 | 0.08 | 0.6 | 0.891 | 1.18 | 13.2 MW |
| pmax | wind | under | 71 | 0.13 | 0.268 | 0.419 | 0.677 | 0.98 | 6.65 | 20.2 | 48.4 | 83.3 | 165 MW |

**Pmax above the gross.**  The verdict side follows the same asymmetry.
A pmax above the gross by more than `--pmax-over-tol` (default 0.03),
with no explanation, counts as physically implausible
(`case_plausible = False`), so it ranks as the likelier `case_wrong`.
This holds only within ×2 of the gross; beyond that a wrong reference
record is the likelier cause (unit, per-machine record, homonym), and
the row stays `unresolved` unless a source decides it.
The explanations are:

* a per-machine Infotécnica record;
* configuration variants counted once;
* station service: a case between net and gross is `DIFF_AUX`.

`--pmax-tol` (default 0.10) stays the loose under-net tolerance.  An
Infotécnica net below half the gross is not a station-service deduction
(PMGD sheets such as 0.8 MW net of 9 MW): it is ignored and flagged
`INFOTEC_NET_IMPLAUSIBLE`.

### Topology

`topology` runs `gtopt_check_topology` on the case and, when installed,
the hydro hygiene checks of `gtopt-net hydro-check`
(`gtopt_reduce_network._hydro_check`); both are imported, not copied.

---

## Sources

* CEN Infotécnica: <https://infotecnica.coordinador.cl/> (API
  `https://api-infotecnica.coordinador.cl/v1`), through `infotec2gtopt`.
* CNE, declaración en construcción (monthly tables):
  <https://www.cne.cl/tarificacion/electrica/declaracion-en-construccion/>.

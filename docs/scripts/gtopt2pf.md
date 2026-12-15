# gtopt2pf — gtopt network to DIgSILENT PowerFactory (DGS)

Writes the electrical network of a gtopt case (buses, lines,
transformers, generators, batteries, loads, shunts) as a
**PowerFactory DGS** file (Data Generation Standard, ASCII, version 7.0
by default, also 6.0 and 5.0) for PowerFactory's *DGS import*.
Optionally the dispatch of one solved block becomes the load-flow
operating point, so a PowerFactory load flow starts from gtopt's
optimum.

The file follows the layout of PowerFactory's own DGS export (one
`ElmNet`, `ElmTerm` per bus, one `StaCubic` per element side) and is
read back by the `pf2gtopt` importer (branch `ready/pf2gtopt-dyn-schema`).

---

## Usage

```bash
gtopt2pf case.json                              # -> case.dgs
gtopt2pf cases/ieee_14b/ieee_14b.json -o ieee14.dgs --default-kv 138
gtopt2pf case.json -o case.dgs --output-dir case/output --block 1,1,5
gtopt2pf case.json -o case.dgs --dgs-version 5 --report case_pf.json
```

| Option | Effect |
|--------|--------|
| `-o, --output FILE` | DGS file (default `<case stem>.dgs` next to the case) |
| `--output-dir DIR` | gtopt output directory of the solved case: generator set-points (`Generator/generation_sol`), served load (`Demand/load_sol`) and DC-link flows (`Line/flow_sol`) of `--block` become the operating point |
| `--block S,T,B` | Scenario, stage and block UIDs (or only a block UID) of the exported operating point; scheduled fields (`pmax`, `lmax`, `tmax_ab`, ...) are read at that block.  Default: first scenario / block |
| `--dgs-version V` | `7` (default, PowerFactory 2021+), `6` or `5` (`ID` column, no `OP`) |
| `--default-kv KV` | Nominal voltage of buses without `voltage` and without a kV level in their name (default 110) |
| `--base-mva S` | System base of per-unit impedances (default 100) |
| `--frequency HZ` | Nominal frequency (`ElmNet.frnom`, `TypLne.frnom`; default 50) |
| `--dc-link-mode` | `genstat` (default) or `skip` for lines without reactance |
| `--skip-gen-type T` | Generator `type` not exported, repeatable (default `falla`, the unserved-energy units of PLP cases) |
| `--encoding ENC` | `utf-8-sig` (default, as PowerFactory 2024) or `cp1252` |
| `--report FILE` | JSON report: counts per class, skipped elements, approximations |

In PowerFactory: *File → Import → DGS Format*, select the file, import
into a new project (or a new grid of an existing one), then run the
load flow.

## Element mapping

| gtopt | PowerFactory | Values |
|-------|--------------|--------|
| network | `ElmNet` | `loc_name` = `system.name`, `frnom` |
| `Bus` | `ElmTerm` | `uknom` [kV], `vmin` / `vmax` [p.u.], `GPSlat` / `GPSlon` |
| `Bus.shunt_q` | `ElmShnt` | > 0 capacitor (`shtype` 2, `qcapn`), < 0 reactor (`shtype` 1, `qrean`) [MVAr at `ushnm` = bus kV] |
| `Line` (AC) | `ElmLne` + `TypLne` | `dline` = 1 km: `rline`, `xline` [Ω/km], `bline` [µS/km] are the totals; `sline` [kA] = rating / (√3 kV); `uline` = bus kV |
| `Line` transformer | `ElmTr2` + `TypTr2` | `strn` [MVA], `utrn_h` / `utrn_l` = bus kV, `uktr` [%], `pcutr` [kW], vector group YNyn0, one-step tap at HV (`dutap` [%], `phitr` [°]) |
| `Line` with `reactance = 0` and no resistance | `ElmCoup` | closed breaker |
| `Line` without `reactance` (DC link) | 2 × `ElmGenstat` (`cCategory` HVDC) | −flow at `bus_a`, +flow at `bus_b`, `Pmin_uc` / `Pmax_uc` = ±rating, Q = 0 |
| `Generator` (thermal, hydro, ...) | `ElmSym` + `TypSym` | `Pmin_uc` / `Pmax_uc`, `pgini` [MW]; `TypSym.sgn` = `smax` or `pmax / cosn` (0.85), `ugn` = bus kV |
| `Generator` solar / wind / battery | `ElmGenstat` | `cCategory` Photovoltaic / Wind / Storage, `cosn` 0.95 |
| `Battery` with `bus` | `ElmGenstat` (Storage) | `Pmin_uc` = −`pmax_charge`, `Pmax_uc` = `pmax_discharge` (or `power_capacity`) |
| `Demand` | `ElmLod` | `mode_inp` PQ, `plini` [MW], `qlini` [MVAr] from `qload` or `power_factor` |

Every element carries `for_name = gtopt:<Class>:<uid>` (the foreign
name), so PowerFactory results map back to the gtopt case.  Generator
reactive limits `qmin` / `qmax` go to `q_min` / `q_max` [p.u. of
`sgn`]; `vset` sets `av_mode = constv` and `usetp`, else `constq`.
The reference machine (`ip_ctrl = 1`) is the largest synchronous unit
at a bus with `reference_theta`, else the largest synchronous unit.
Elements with `active` false at the exported stage get `outserv = 1`.

Generator class: a `type` containing `solar` / `pv` / `fotov`, `wind` /
`eolic`, or `bat` / `bess` / `storage`, and every generator referenced
by a `converter_array` entry, is static; the rest synchronous, with
`cCategory` Hydro, Coal, Gas, Oil, Nuclear, Geothermal, Biogas or
Others from the `type`.

## Units

gtopt's DC power flow uses `X / V²` with `V` = `Line.voltage`
([formulation §5.6](../formulation/mathematical-formulation.md)):

* `voltage` given: `resistance` / `reactance` in Ω at `voltage` kV;
* `voltage` omitted: per unit on the system base (`--base-mva`, 100).

Both are converted to the per-unit impedance `z = Z · S_base / V²` and
written in Ω at the bus voltage `U`: `Z_PF = z · U² / S_base`.  The
PowerFactory network is therefore the same per-unit network as the
gtopt case, whatever kV the buses get.  `Line.shunt_q` (MVAr at nominal
voltage) is `B = Q / U²`.

A bus voltage comes from `Bus.voltage`, else from a SEN kV level in the
bus name (`Salar110` → 110 kV, `gtopt_shared.bus_kv`), else from
`--default-kv` (with a warning).  The IEEE cases in `cases/` carry no
bus voltages: pass the literature level (`--default-kv 138` for IEEE 14
gives line 1-2 `xline` = 0.05917 · 138² / 100 = 11.268 Ω/km).

Transformer: `z_pu` on the rating `strn` (`smax`, else the larger
`tmax`, else the system base): `uktr = |z| · strn / S_base · 100`,
`pcutr = ur% · 10 · strn` kW.  gtopt's tap (`tap_ratio` t,
`phase_shift_deg` φ) sits at `bus_a` with the impedance toward `bus_b`
(MATPOWER).  PowerFactory's tap is written on the HV winding with one
step: `dutap · e^{j·phitr} = 100 (t·e^{jφ} − 1)`.  When `bus_a` is the
LV side, the HV-side tap is `1/t ∠ −φ` and the impedance `Z · t²`.

## Operating point

With `--output-dir`, generators take their `generation_sol` value of
the block (a generator without a row is at 0 MW: gtopt writes sparse
streams), loads the served `load_sol` (curtailed load is not in the
load flow), DC links their `flow_sol`.  Without a solution, generators
share the load in proportion to `pmax` and storage starts at 0 MW (a
starting point, not an optimum).  gtopt's DC dispatch is lossless:
PowerFactory's reference machine picks up the AC losses.

## Validation

* Literature: the unit tests reproduce PowerFactory's own WSCC 9-bus
  export (VeraGrid fixture, DGS 7.0: line 4-5 `rline` 5.29, `xline`
  44.965 Ω/km, `bline` 332.7 µS/km at 230 kV; T1 `uktr` 14.4 % on
  250 MVA from x = 0.0576 p.u.) and IEEE 14 line 1-2 at 138 kV.
* Round trip (`gtopt2pf/tests/test_roundtrip.py`): `ieee_14b`,
  `ieee_24b_rts` (taps, swapped transformers), `ldf_tiny` (Ω / kV
  data, 12.47 / 4.16 kV transformer, battery, shunts) and an HVDC case
  are exported, parsed back with an independent DGS reader, and every
  branch's per-unit R, X, tap and rating matches the source to 1e-9.
  The same file read by `pf2gtopt` (test skipped until that importer
  is merged) gives the source impedances, taps and ratings.
* **Not verified here**: an import into PowerFactory itself (no
  licence in CI).  Points to check on the first real import: the DGS
  import accepts the files without warnings; the `cCategory` strings;
  the reactive-limit mode (`q_min` / `q_max` p.u.); the phase-shift
  sign of `phitr`; and the load flow matches gtopt's DC angles on a
  lossless (R = 0) case.

## Limitations (v1)

* DC links are a PQ-injection approximation (two static generators);
  no `ElmVsc` / `ElmHvdc` with DC terminals.
* Three-winding transformers do not exist in gtopt (they are star
  equivalents of three `Line` transformers) and are written as such.
* No zero-sequence, short-circuit or dynamic data: `TypSym` only has
  `sgn`, `ugn`, `cosn` (PowerFactory defaults for the reactances); the
  `dyn.json` side-car of gtopt-stability is not mapped yet.
* One `TypLne` / `TypTr2` / `TypSym` per element (no type library
  deduplication); lines are 1 km long with total impedances.
* Hydro, gas, reservoirs and the other non-electrical elements are not
  exported; neither are costs (PowerFactory's OPF cost data).

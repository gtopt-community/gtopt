# gilda2gtopt

Convert a [gilda-opts](https://github.com/marcelomatus/gilda-opts) home-energy
case JSON to a gtopt planning JSON, for the minimal HEMS subset agreed in
issue #1050 (phase 1, the "none"-gap rows). This is the converter used by the
berry/aarch64 build verification (issue #1075) to run a household case on the
Raspberry Pi.  Full documentation: `docs/scripts/gilda2gtopt.md`.

## Usage

```sh
gilda2gtopt gilda2gtopt/cases/gilda_min.json -o /path/to/out
# writes /path/to/out/gilda_min.json, then:
gtopt /path/to/out/gilda_min.json --solver highs
```

`--drop-unsupported-costs` converts a case whose grid has a `power_tariff`
(or whose battery has an `efin_price`) by dropping that cost term with a
warning; without it the converter refuses the case.

## Mapping (one scenario, one stage; blocks = gilda `blocks` / `block_durations`)

| gilda | gtopt |
|---|---|
| `blocks` `discount` | multiplies every per-block cost |
| `buses` | `system.bus_array` |
| `demands` (`load_sched`, `cfail_sched`) | `Demand` with `lmax`; `forced: true` when every `cfail <= 0` (gilda default -1), else per-block `fcost` and `lmin = load` in the blocks with `cfail <= 0` |
| `grids` buy (`energy_buy_price_sched`, `withdrawn_profile_sched`, emission fields) | `Generator` `<name>_grid_buy`, `gcost` = buy + `emission_cost * emission_factor`, per-block `pmax = capacity * withdrawn_profile` |
| `grids` sell (`energy_sell_price_sched`, `injection_profile_sched`) | sink `Demand` `<name>_grid_sell` (`sink_price` = sell price, `lmax = capacity * injection_profile`, 0 where the price is not positive — blocks with no sell column in gilda) |
| `local_sources` (`generation_profile_sched`) | `Generator` `<name>_pv` (`gcost 0`, `pmax = capacity`) + `GeneratorProfile` with the per-block profile |
| `besss` | `Battery`: `emax = capacity * emax_profile`, `emin = capacity * emin_profile`, `eini`/`efin`, `pmax_charge/pmax_discharge = max_flow_in/max_flow_out`, `input/output_efficiency`, `discharge_cost`, `annual_standing_loss: 0` (gtopt's 0.48 p.u./year default has no gilda equivalent) |

Units are carried over numerically (gilda kW/kWh prices and flows become
gtopt MW/MWh), so reported objectives are directly comparable to gilda's.

## Known gaps (`GildaUnsupported`)

| gilda element | Missing in gtopt |
|---|---|
| `tssas` | TSSA (time-shiftable smart appliance: on/off integer schedule) |
| `cesas` | CESA (controllable energy storage appliance) |
| `electric_cars` | EV (electric car: trip consumption, availability) |
| `srtss`, `thermal_units` | SRTS single-room thermal model + thermal unit |
| `lines` | home-internal lines |
| `grids[].power_tariff` (with a positive `power_factor_sched`) | peak-withdrawal demand charge: needs a capacity column `>= pfact * withdrawal` (issue #1050); `--drop-unsupported-costs` drops it |
| `besss[].efin_price` | terminal stored-energy value (gtopt `efin_cost` only prices a shortfall); `--drop-unsupported-costs` drops it |

## The gilda-opts example cases

`cases/gilda_opts/` holds the 11 example cases of gilda-opts (commit
1d2a6ba, EPL-1.0, licence text in `cases/gilda_opts/LICENSE-gilda-opts`).
"gilda-opts" is the objective gilda-opts itself reports (gilda-opts +
GLPK through pyomo); "gtopt" is the HiGHS solve of the converted case.

Converted, objective parity (gilda-opts = scipy mirror = gtopt):

| Case | Conversion | gilda-opts | gtopt |
|---|---|---|---|
| `tssa` (no TSSA despite its name: one grid, no load) | as shipped | 0 | 0 |
| `demand_grid` | `--drop-unsupported-costs` (power_tariff 5000) | 15130 with the tariff, 130 without | 130 |
| `demand_grid_local_source` | `--drop-unsupported-costs` (power_tariff 5000) | 14894 with the tariff, -106 without | -106 |
| `full_day` minus TSSA/CESA/EV | `--drop-unsupported-costs` (tariff does not bind) | 105.85 | 105.85 |
| `fullweek` minus TSSA/CESA/EV | `--drop-unsupported-costs` (tariff does not bind) | 323.018081812 | 323.018081812 |
| `demand_grid_tssa_bess` minus TSSA | `--drop-unsupported-costs` (power_tariff 5000) | 27673.5 with the tariff, 173.5 without | 173.5 |
| `cases/gilda_min.json` (synthetic, all subset elements) | as shipped | -117.325 | -117.325 |

Rejected as shipped (`GildaUnsupported` names the elements):

| Case | Missing elements | gilda-opts objective (for reference) |
|---|---|---|
| `demand_grid_tssa` | TSSA (+ power_tariff) | 16415 |
| `demand_grid_tssa_2` | TSSA (+ power_tariff) | 30238 |
| `demand_grid_tssa_3` | TSSA (+ power_tariff) | 23573.33 (`intvar_type 0`) |
| `demand_grid_tssa_bess` | TSSA (+ power_tariff) | 27691.5 |
| `full_day` | TSSA, CESA, EV | 1977.22 |
| `fullweek` | TSSA, CESA, EV (+ power_tariff) | 4651.20 |
| `srts_grid` | SRTS, thermal unit | 14445.33 |
| `srts_grid_pc` | SRTS, thermal unit | 14104.61 |

The SRTS / thermal-unit model of gilda-opts is not trusted as a reference
(it may never have worked as intended); those two cases only check that
the converter rejects them, with no parity attempt.

## Tests

```sh
pytest gilda2gtopt/tests -q
```

`tests/_reference.py` rebuilds the gilda-opts LP (including the
`power_tariff` peak column and `efin_price`) and solves it with scipy HiGHS;
the tests check it against the gilda-opts objectives above and, when a
compiled gtopt is available (`GTOPT_BIN`, else the in-tree build), check
the gtopt objective of every converted case against it within 1e-6.

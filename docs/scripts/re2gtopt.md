# re2gtopt — wind and PV profiles on the DLR typical year

`re2gtopt` turns hourly weather into per-plant wind and PV output and
writes it as gtopt `GeneratorProfile` schedules (per unit of the plant's
Pmax).  It works on the same historical hours that
[`dlr2gtopt`](dlr2gtopt.md) picks for the dynamic line ratings, so a
block that is a windy, cool hour for a line is the same hour for the
wind farms and PV plants next to it.

The profile is the plant's **potential** output (weather, equipment
losses, availability, output cap).  It is not reduced by curtailment:
curtailment is what gtopt decides in its dispatch.  When the model is
fitted to observed output, curtailed hours are treated as censored
observations.

The package README,
[`scripts/re2gtopt/README.md`](../../scripts/re2gtopt/README.md), has
the full model description (wind and PV model defaults, calibration,
validation on observed plants, data sources and literature).

## Installation

```bash
pip install "./scripts[re]"     # adds pvlib and windpowerlib
re2gtopt --help
```

Downloads (CEN Infotécnica, CEN workbooks, Explorador Eólico /
Explorador Solar, Open-Meteo) are cached (default
`~/.cache/gtopt/re2gtopt`) with at least 3 s between requests.  No
downloaded data is stored in the repository.

## Pipeline

| Sub-command | Input → output |
|-------------|----------------|
| `inventory` | CEN Infotécnica → `plants.csv` (coordinates, Pmax, equipment) |
| `history` | Weather at each plant (Explorador Eólico / Explorador Solar / Open-Meteo ERA5) → `weather.parquet` |
| `model` | Weather → hourly capacity factor per plant + sizing / Pmax check |
| `fetch-cen` | CEN hourly generation, curtailment and forecasts → `observed.parquet` |
| `calibrate` | Model vs observed (curtailment-aware) → calibrated CF |
| `typical` | CF history → 8760 h on the DLR typical-year source hours |
| `to-blocks` | 8760 h → blocks (same hour → block map as dlr2gtopt) |
| `repeat` | Blocks → `GeneratorProfile` over the horizon (+ JSON snippet) |
| `validate` | Model vs observed metrics; CF vs DLR rating correlation |

## Main options

Every sub-command takes `-o`, `--output`; `-v` (before the
sub-command) enables verbose logs.  Run `re2gtopt <sub-command> --help`
for the full list.

| Sub-command | Main options |
|-------------|--------------|
| `inventory` | `--types`, `--regions`, `--bbox lat0,lat1,lon0,lon1`, `--names "A;B"`, `--min-mw`, `--equipment-source {cen,generic}`, `--keep-rejected`, `--cache-dir`, `--pause` |
| `fetch-cen` | `--plants` (required), `--generation`, `--curtailment`, `--forecast`, `--name-map`, `--utc-offset` |
| `history` | `--plants`, `--years` (required), `--weather-source {explorador,explorador-solar,open-meteo}`, `--wind-source {explorador,era5}`, `--shear {power,log,fitted,ratio,none}`, `--hub-height`, `--interp {nearest,bilinear}`, `--timezone`, `--dst {off,on}`, `--utc-offset`, `--climatology {off,calendar,month-hour}`, `--open-meteo-model`, `--api-key`, `--base-url` |
| `model` | `--plants`, `--weather` (required); wind: `--turbine`, `--cut-in`, `--cut-out`, `--cutout-mode`, `--smoothing`, `--density`, `--wake-loss`, `--availability`, `--wind-cap`; PV: `--tracking {single-axis,fixed}`, `--tilt`, `--azimuth`, `--decomposition`, `--transposition`, `--temperature-model`, `--dc-ac-ratio`, `--inverter-efficiency`, `--pv-cap`, `--capacity-basis {ac,dc}` |
| `calibrate` | `--plants`, `--model` (required), `--observed`, `--prices`, `--calibration {auto,none,scalar,curve,quantile-map}`, `--censoring {filter,mask,unconstrained,envelope,naive}`, `--calibration-target {observed,forecast,both}`, `--cv` |
| `typical` | `--cf`, `--dlr-typical` (required), `--case {mean,p50,pNN,quantile:<q>}`, `--energy-preserve`, `--energy-scope {monthly,annual}`, `--energy-target {history,observed}`, `--p-method {empirical,normal}`, `--years`, `--format {parquet,csv}` |
| `to-blocks` | `--block-map`, `--planning`, `--hour-bands`, `--block-hours`, `--block-stat`, `--dlr-blocks`, `--cf-history`, `--plants`, `--stages`, `--first-month`, `--scenarios`, `--format` |
| `repeat` | `--plants`, `--stages`, `--first-month`, `--first-stage`, `--stage-months`, `--first-block`, `--prefix`, `--scenarios`, `--format` |
| `validate` | `--plants`, `--cf` (required), `--compare name=cf_history`, `--observed`, `--rating` |

The time options (`--timezone auto` from the plant coordinates,
`--dst off` = fixed standard time, `--utc-offset`) match dlr2gtopt, so
both tools build the same month / hour calendar.

## Outputs

`repeat` writes `GeneratorProfile/re_profile.parquet` in the long layout
gtopt reads (`scenario, stage, block, uid, value`) and
`re_profile_generator_profiles.json`, whose `generator_profile_array`
entries (`uid`, `name`, `generator`, `profile: "re_profile"`) are merged
into the system.

## Example

```bash
re2gtopt inventory --names "PLANT A;PLANT B" -o plants.csv
re2gtopt history --plants plants.csv --years 1998-2017 -o weather.parquet
re2gtopt model --plants plants.csv --weather weather.parquet -o run/
re2gtopt typical --cf run/cf_model.parquet --plants plants.csv \
    --dlr-typical dlr/typical_mean.parquet -o typ/
re2gtopt to-blocks typ/re_typical_mean.parquet --plants plants.csv \
    --planning planning.json --block-map block_map.csv -o tpl/
re2gtopt repeat tpl/re_profile_blocks.parquet --plants plants.csv \
    --stages 240 -o case/input/
```

## See also

- [dlr2gtopt](dlr2gtopt.md) — dynamic line ratings and the typical year.
- [gtopt_weather](gtopt_weather.md) — weather scenarios for
  transmission and distribution studies.

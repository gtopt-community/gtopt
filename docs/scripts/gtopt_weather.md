# gtopt_weather: consistent weather scenarios for transmission and distribution

`gtopt_weather` builds one set of **weather scenarios**, each a historical
weather year with an optional warming shift and a probability. Both study
levels read the same set:

- **Transmission:** utility PV profiles, temperature for the demand, and
  hydrology years.
- **Distribution (VAD):** rooftop and PMGD PV, temperature-driven heating
  and cooling demand, and the ambient temperature and wind for derated
  ratings.

Every location uses the same hours of the same weather year. That keeps the
spatial and cross-variable correlation of a year (a cloudy, cold winter in
Santiago and Temuco, a clear one in the Atacama) by construction. A
`weather_manifest.json` records the choices, and every tool checks it.

```text
locations.csv ─┐
weather years ─┼─ build ─> hourly/weather_hourly.parquet
(or planning   │           GeneratorProfile/weather_pv.parquet       (pv_plant, pmgd)
 + hydrology)  │           GeneratorProfile/weather_rooftop.parquet  (rooftop)
               │           Weather/temperature.parquet               (all)
               │           Weather/temperature_max.parquet           (feeder, line_segment)
               │           Weather/wind_speed.parquet                (feeder, line_segment)
               │           Weather/hdh.parquet, Weather/cdh.parquet  (demand_zone, feeder)
               │           weather_manifest.json, bias_correction.json
another build ─┴─ build --from-manifest  (same scenarios, other points)
check   T/ D/ [--planning case.json] [--outputs]
validate --holdout 2014-2016             (bias correction vs Explorador Solar)
```

## Sources

| Source | What | Period | Grid | Terms |
|--------|------|--------|------|-------|
| [Explorador Solar](https://solar.minenergia.cl) (Ministerio de Energía, DGF U. de Chile, GIZ) | GHI, DNI, DHI (GOES-East satellite, CLIRAD-SW clear sky, MODIS snow, topographic shading), 2 m temperature, wind speed (5.5 m) | **2004–2016**, hourly (`DHC_E`) | 1 km, downscaled to 90 m | Public, open-access and open-use tool of the Ministerio de Energía (no licence text). Cite the tool and Molina, Falvey & Rondanelli (2017), [doi:10.1038/s41598-017-13761-x](https://doi.org/10.1038/s41598-017-13761-x). Each hourly download carries a **download-profile declaration** (no account): `--explorador-solar-profile`, chosen by the user. |
| [Open-Meteo archive](https://open-meteo.com/en/docs/historical-weather-api), ERA5 | `shortwave_radiation`, `direct_normal_irradiance`, `diffuse_radiation` (preceding-hour means), `temperature_2m`, `wind_speed_10m/100m` | 1940 to present (5-day delay); ERA5-Land 0.1° from 1950; IFS 9 km from 2017 | 0.25° | Data CC BY 4.0 ("Weather data by Open-Meteo.com"; ERA5 itself has been CC BY 4.0 at Copernicus since 2 July 2025). **The free API is non-commercial only** ([terms](https://open-meteo.com/en/terms)): 600/min, 5 000/h, 10 000/day. Commercial use needs a subscription (`--api-key`) or an own server (`--base-url`; the server is AGPLv3). |

Validation of the Explorador Solar (Molina et al. 2017, 67 high-quality
stations): hourly GHI mean percentage error +0.7 %, RMSE 21 %; daily RMSE
10 %. DNI and DHI were checked at one station only. ERA5 GHI is biased high
under clouds and degrades on coasts and in mountains ([Urraca et al.
2018](https://doi.org/10.1016/j.solener.2018.02.059)). ERA5 2 m temperature
has a cold bias at high elevation north of 35° S ([Torrez-Rodriguez et al.
2023](https://doi.org/10.1007/s00382-023-06730-w)).

**Recommendation.** Use ERA5 for its length and the Explorador Solar for its
local accuracy:

- **Radiation, every region:** ERA5 quantile-mapped onto the Explorador
  Solar.
  - **Atacama:** the correction is small. ERA5 is already within 1 % of the
    capacity factor.
  - **Central valley, south, and the coastal fog (camanchaca) belt:** the
    correction matters. ERA5 overestimates winter GHI.
- **Temperature, every region:** the same correction. It removes ERA5's
  cold night and winter tails in the valleys (−4 °C at the Santiago point,
  −7 °C at the Temuco point).
- **Wind for ratings:** ERA5 at 10 m, uncorrected. The Explorador wind is at
  5.5 m and has no direction.

The correction is fitted on 2004–2016 and applied to every ERA5 year. A
weather year is therefore available for every hydrology year from 1940.

## Locations

CSV or JSON. The columns are `name, lat, lon, role`, plus the optional
`uid` (default: the row number), `element` (the gtopt generator, demand or
line; default `name`) and the PV overrides `tracking, tilt, azimuth,
dc_ac_ratio, soiling`.

| role | PV defaults | outputs |
|------|-------------|---------|
| `pv_plant` | single-axis, ILR 1.3 | PV CF, T |
| `pmgd` | fixed 20°, ILR 1.25 | PV CF, T |
| `rooftop` | fixed 20°, ILR 1.1, soiling 5 %, DC loss 10 % | PV CF, T |
| `demand_zone` | – | T, HDH, CDH |
| `feeder` | – | T, T max, wind, HDH, CDH |
| `line_segment` | – | T, T max, wind |

## Scenarios and hydrology years

Give the scenarios in one of these ways:

- `--weather-years 1991-2020`: one scenario per year, equal probability.
- `--scenarios s.csv`: columns `uid, hydrology_year | weather_year [,
  probability, name]`.
- `--planning case.json --first-hydrology-year 1960`: the case's
  `scenario_array`, which keeps the case's uids and probabilities. The
  hydrology year is `first + hydrology`, the 0-based PLP index that
  `plp2gtopt` stores.
- `--from-manifest T/`: the scenarios of another build. A VAD build uses
  this to take the transmission set.

The weather year is the hydrology's own calendar year whenever the weather
record covers it (`--record`, default 1940 to last year). Outside the
record, `--hydrology-policy` decides: `same-year` or `cyclic` wraps around,
`nearest` clamps, and `error` stops.

`--warming` takes `none`, `delta:<°C>` or `linear:<°C per
decade>@<base year>[+<°C>]`. `--warming-monthly month,delta_c.csv` adds a
month table, for example a CMIP6 delta from the [Open-Meteo climate
API](https://open-meteo.com/en/docs/climate-api) (daily, 1950–2050,
already bias-corrected to ERA5-Land) or from ARClim.

The temperature schedules get the warming of each stage's calendar year
(`--start-year`, monthly stages). The hourly table and the PV model use the
warming of `--start-year`.

## Bias correction (`qm-month-hour/1`)

The ERA5 hours are paired with the Explorador Solar on the overlap years.
For every calendar month × local hour (UTC−4; pooled over `h ±
--hour-window`), 51 empirical quantiles define the mapping
`x' = F_ref⁻¹(F_raw(x))`:

- **Temperature** is additive. Outside the fitted range, the end offset is
  carried.
- **GHI** is multiplicative. Zero stays zero.
- **DNI and DHI** are scaled by the GHI ratio, which keeps ERA5's diffuse
  fraction.

The day-to-day and year-to-year sequence stays ERA5's. `validate --holdout`
refits without the hold-out years and compares raw ERA5, corrected ERA5 and
the Explorador Solar per month.

`--source explorador-solar` uses the Explorador series alone, with no
mixing. This is only possible for weather years 2004–2016.

## PV model

`--pv-model auto` picks `pvlib` when it is installed: `re2gtopt`'s plant
model, with Perez transposition, backtracking and Faiman cell temperature.
Otherwise it picks `simple`, a documented model with no dependencies:

- Spencer sun position.
- Erbs decomposition when the source has no DNI or DHI.
- Isotropic plane of array, fixed or ideal single-axis without
  backtracking.
- Faiman cell temperature and PVWatts DC.
- Inverter clipping at 1 p.u. AC.

The output is per-unit of AC capacity: potential generation, not dispatch.

## Block schedules

The block schedules use the gtopt long layout `scenario, stage, block, uid,
value`, where `scenario` is the manifest uid and `uid` is the location uid.
Each block value is the mean of the block's hours in the scenario's local
8760 h year (29 February dropped). `temperature_max` takes the maximum
instead. HDH and CDH are the mean degree-hours per hour, with bases
`--hdh-base 15` and `--cdh-base 22`.

The layouts come from `dlr2gtopt`:

- `--layout month-bands:1-7,8-18,19-24`
- `chronological:<hours>`
- `block-map:<PLP block_hour_map.csv>`, with `--planning` for the stage of
  each block.

`weather_pv_generator_profiles.json` holds the `generator_profile_array`
entries.

## Consistency

`manifest_id` is the SHA-256 of the scenarios (uid, weather and hydrology
year, probability, warming), the sources, the bias-correction method and
version, and the calendar. It does not cover the locations. Two builds with
the same id are on the same realisations.

```bash
gtopt_weather check T/ D/ --outputs          # same id, files untouched
gtopt_weather check T/ --planning case.json  # case scenarios / probabilities
```

## Option reference

`gtopt_weather [-v] build|check|validate ...`; `-v`, `--verbose`
before the sub-command enables verbose logs.

`build` (`-o, --output DIR` required):

| Group | Options |
|-------|---------|
| Locations | `--locations FILE` (CSV / JSON of `name, lat, lon, role[, uid, element, PV overrides]`) |
| Scenarios | `--weather-years`, `--scenarios CSV`, `--planning JSON`, `--first-hydrology-year`, `--record FIRST-LAST`, `--hydrology-policy {same-year,cyclic,nearest,error}`, `--warming`, `--warming-monthly CSV`, `--from-manifest DIR` |
| Sources | `--source {era5-bc,era5,explorador-solar}` (default `era5-bc`), `--era5-model {era5,era5_land,era5_seamless}`, `--overlap-years` (bias-correction fit years, default 2004-2016), `--explorador-solar-profile` (required by the site, no default), `--explorador-solar-profile-other TEXT`, `--api-key`, `--base-url`, `--utc-offset H` (fixed local calendar offset, default -4), `--quantiles`, `--hour-window`, `--cache-dir DIR`, `--pause S`, `--pv-model {auto,simple,pvlib}` |
| Output | `--layout`, `--first-month`, `--stages`, `--start-year`, `--hdh-base`, `--cdh-base`, `--format {parquet,csv}`, `--keep-raw` (also write the uncorrected temperature and GHI) |

`check DIR [DIR ...] [--planning JSON] [--outputs]` compares manifests
(above).  `validate --locations FILE --holdout YEARS -o DIR` takes the
same source options as `build`.

## Raw downloads

The download root is `$GTOPT_WEATHER_DIR`. Without it, the tool uses
`~/data/fuentes/clima` when that directory exists, else
`~/.cache/gtopt/weather`. The root has one subdirectory per source:

- `explorador_solar/`: one CSV per point.
- `open_meteo/`: one JSON per point set and year.
- `arclim/`

Each subdirectory has a `SOURCES.txt` with the URL, the retrieval date and
the terms. Requests are spaced 3 s apart (`--pause`), with retry and backoff
on HTTP 429.

A 13-year fit at 3 points costs 13 ERA5 requests and 3 Explorador downloads.
Each of them happens only once.

**No downloaded raw data is committed.** Case-preparation scripts fetch
it from the source. Derived profiles may be published with the references
below. The `weather_manifest.json` written with every build carries the
same attribution in `sources.*.attribution`.

### References and attribution

- **Explorador Solar**: Ministerio de Energía de Chile and Departamento de
  Geofísica, Universidad de Chile, <https://solar.minenergia.cl>. Molina,
  A., Falvey, M., Rondanelli, R. (2017). "A solar radiation database for
  Chile". *Scientific Reports* 7, 14823.
  [doi:10.1038/s41598-017-13761-x](https://doi.org/10.1038/s41598-017-13761-x).
  A public, open-access and open-use tool; no licence text is published.
- **Open-Meteo / ERA5**: "Weather data by Open-Meteo.com" (CC BY 4.0),
  <https://open-meteo.com>. Zippenfenig, P. (2023). *Open-Meteo.com
  Weather API*. Zenodo.
  [doi:10.5281/zenodo.7970649](https://doi.org/10.5281/zenodo.7970649).
  Contains modified Copernicus Climate Change Service information: Hersbach,
  H. et al. (2020). "The ERA5 global reanalysis". *Q. J. R. Meteorol. Soc.*
  146, 1999–2049.
  [doi:10.1002/qj.3803](https://doi.org/10.1002/qj.3803). The free API is
  used for non-commercial work only.

### Removal on request

If a data owner asks for data derived from its source to be withdrawn,
the derived profiles and cases built from them are removed from the
published repositories and releases, and the source is disabled or
flagged in the tool. Contact: open an issue in the gtopt repository.

## Open questions

- The temperature and wind source behind the Explorador Solar series (a
  WRF run?) is undocumented.
- Open-Meteo's free endpoint excludes commercial use, including
  "undisclosed research at commercial entities". If a study becomes
  commercial, use a subscription, an own server, or ERA5 from the
  Copernicus CDS (account and CC BY terms).
- `simple` PV has no backtracking. Use `pvlib` for plant studies.

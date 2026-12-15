# Per-span wildfire risk of transmission lines → PSPS `status_cost`

`gtopt-wildfire` (Python package `scripts/gtopt_wildfire`, prototype)
computes a per-span, **date- and weather-dependent** wildfire-ignition
risk for transmission lines and turns it into the input of gtopt's
public safety power shut-off (PSPS) model,
`LineCommitment.status_cost` ([network elements](../elements/network.md)).
The structural part of the risk is a static map (updated yearly); the
weather part is a LIVE forecast, so every output records the source,
the forecast issue and the download time.

## 1. Model

For span `s` (two consecutive towers) and day `d`:

```
R[s, d] = w(c_s) · g(D[s, d]) · L_s
```

| Symbol | Meaning | Default |
|--------|---------|---------|
| `c_s` | structural risk class of the span (CONAF 2024 map, §2.1) | aggregated by `max` |
| `w(c)` | weight of class `c` (0 Nulo … 4 Muy alto) | `{0:0, 1:1, 2:2, 3:4, 4:8}` |
| `D[s, d]` | fire-weather danger of the day at the span (§2.2) | first source with data |
| `g(D)` | weather multiplier of the danger level | see below |
| `L_s` | span length [km] | great-circle |

The class weights double per class, as the weights `ρ ∈ {0, 1, 2, 4}`
of Rhodes, Ntaimo & Roald [1] for their fire-risk levels, with one more
level for CONAF's "Muy alto".

`g` maps the Canadian Fire Weather Index (FWI) to the EFFIS danger
classes [5] and each class to a multiplier:

| EFFIS class | FWI | `g` (default) |
|-------------|-----|---------------|
| low | < 5.2 | 0 |
| moderate | 5.2 – 11.2 | 0.25 |
| high | 11.2 – 21.3 | 0.5 |
| very high | 21.3 – 38.0 | 1 |
| extreme | 38.0 – 50.0 | 2 |
| very extreme | ≥ 50.0 | 3 |

For the DMC source the danger is the number of "30-30-30" thresholds
exceeded at the nearest station (temperature > 30 °C, relative humidity
< 30 %, wind > 30 km/h) and `g = (0, 0.5, 1, 3)` for 0 … 3 thresholds.
Both tables are options (`--fwi-multipliers`, `--dmc-multipliers`); the
defaults are a starting point, not a calibration.

Span class (`--span-agg`), from samples every `--step-m` metres (50 m;
the CONAF cells are 10 m) along the span, both towers included:

- `max` (default): the worst class anywhere on the span — one ignition
  point is enough for a fire;
- `mean`: the rounded mean class;
- `weighted`: the mean of the class *weights* along the span
  (length-weighted, since samples are equally spaced).

Line risk (`--line-agg`): `sum` (default; total exposure, grows with
length), `max` (the worst span) or `mean`, the three per-line
aggregation metrics compared by Piansky et al. [2].

gtopt input: `status_cost[l, b] = K · R[l, d(b)]` [\$/h while the line
stays closed], `d(b)` = the day block `b` starts in (blocks are
consecutive hours from local midnight of the first day, `--block-hours`
or a `--blocks` CSV). `K` [\$/h per unit of risk] is required
(`-K`). gtopt adds `status_cost · duration · u_l` to the objective, so
a line is opened where its risk price exceeds the value of the load it
keeps served (`demand_fail_cost`), as in [1] with `status_cost =
α/(1−α) · R_l`. The LP of `LineCommitment` is a MIP and runs on the
monolithic method only ([network elements](../elements/network.md)).

Days without danger data (`--missing`): `hold` (default; the last known
day, the first known day before it; a warning names the days), `zero`,
or `error`.

## 2. Data sources

### 2.1 Structural risk: CONAF 2024

Corporación Nacional Forestal (CONAF), *Análisis Nacional de Amenaza y
Riesgo por Incendios Forestales* (December 2024 update),
<https://www.conaf.cl/incendios/analisis-nacional-de-riesgo-de-incendios-forestales/>.
Official public data of the Chilean State, published per region as a
GeoTIFF (10 m cells, EPSG:32719 = WGS 84 / UTM 19S, `uint8` classes
0 Nulo, 1 Bajo, 2 Medio, 3 Alto, 4 Muy alto, no-data 15) and as a
polygon shapefile. The threat component includes the power network as
an ignition source and the historical fire frequency; the vulnerability
component includes critical infrastructure and the wildland–urban
interface. Cite the CONAF page; gtopt does not redistribute the files —
download them from the page and pass the files or their directory with
`--raster` (repeat; a point takes the first raster with data, so a line
crossing regions gets each region's map).

Route points (WGS84) are transformed explicitly to the raster CRS with
pyproj and read with rasterio windowed reads (tiled GeoTIFF; a regional
raster is never loaded whole). The shapefile edition is not read: the
raster carries the same classes.

### 2.2 Fire-weather danger (LIVE)

`--danger-source` lists the sources in priority order (default
`gwis,openmeteo-fwi`): for each span and day the first source with data
wins, so a short-range source can be refined by a longer one.

| Source | Product | Horizon | Account |
|--------|---------|---------|---------|
| `dmc` | Dirección Meteorológica de Chile, *mapa de riesgo de incendios*: forecast Tmax, RHmin and max wind at ~110 stations (WRF-DMC, runs 08:00 and 20:00 local) | today, tomorrow | none |
| `gwis` | GWIS / Copernicus EMS fire danger forecast: FWI from ECMWF forecasts, WMS layer `ecmwf.fwi`, fetched with `GetMap` as a float32 GeoTIFF | ~9 days | none |
| `openmeteo-fwi` | FWI computed here (Van Wagner 1987 [3], day-length factors of [4]) from Open-Meteo hourly forecasts (2 m temperature, RH, 10 m wind, precipitation), spun up over `--om-spinup-days` (30) | up to 16 days | none |

- **DMC**: <https://climatologia.meteochile.gob.cl/application/diarioc/mapaRiesgoIncendiosHoy>
  and `…Manana`. The page embeds one GeoJSON layer (`var capa`) per
  variable; the parser requires all three (temperature, humidity, wind)
  and merges them by station. A span takes the nearest station within
  `--dmc-max-km` (40 km). Cite DMC.
- **GWIS**: <https://gwis.jrc.ec.europa.eu/applications/data-and-services>,
  WMS endpoint `https://maps.effis.emergency.copernicus.eu/gwis`. A span
  takes the cell under its midpoint; a zero cell (sea / no data) takes
  the nearest non-zero cell within two cells. A day whose tile is all
  zero is outside the forecast. The service does not publish the
  forecast issue time: the cache key and the provenance record use the
  download date (UTC). Attribution: © European Union, Copernicus
  Emergency Management Service (GWIS). The historical FWI reanalysis
  (CEMS, on the Early Warning Data Store) needs an account and is not
  used.
- **Open-Meteo**: <https://open-meteo.com>, data CC BY 4.0 ("Weather
  data by Open-Meteo.com"); the free API is for non-commercial use.
  Midpoints are snapped to `--om-snap` (0.1°) so neighbouring spans
  share one request point. FWI inputs are the values at local standard
  noon (`--noon-utc`, 16 = noon at UTC−4) and the 24 h precipitation
  ending then. The implementation reproduces the test table of Van
  Wagner & Pickett (1985) to 0.1.

Live downloads are cached under `<--cache-root>/<source>/cache/` keyed
by product and forecast issue (DMC run, GWIS download date, Open-Meteo
6-hour slot), with a `.meta.json` per entry (URL, issue, fetch time).
`--offline` reuses the latest cached issue and never touches the
network. Only network requests carry a timeout.

### 2.3 Routes

- a dlr2gtopt towers CSV (`--towers`, repeat): CEN Infotécnica
  structure lists, OpenStreetMap or a manual trace (see
  [dlr2gtopt](../scripts/dlr2gtopt.md));
- a gtopt planning JSON (`--planning`): `Line.waypoints` between the
  `Bus.lat` / `Bus.lon` of `bus_a` and `bus_b`; a line with bus
  positions and no waypoints is the straight segment; a line with
  neither is skipped with a warning.

## 3. Usage

```bash
pip install "./scripts[wildfire]"     # rasterio + pyproj

gtopt-wildfire run \
  --towers towers_l1.csv --towers towers_l2.csv \
  --raster conaf_riesgo_2024/raster/ \
  --danger-source dmc,gwis,openmeteo-fwi --days 8 \
  -K 1000 --block-hours 1 -o out/
```

or step by step: `structural` (spans + classes CSV) → `danger` (danger
JSON) → `risk` (tables, GeoJSON, risk JSON) → `emit`.

Outputs (prefix `--prefix`, default `wildfire`):

| File | Content |
|------|---------|
| `<p>_structural.csv` | span geometry, class, weight, share of samples without data |
| `<p>_danger.json` | every source's daily danger per span + provenance |
| `<p>_span_risk.csv` | long table: span, date, class, source, danger, `g`, risk |
| `<p>_line_risk.csv`, `<p>_risk.json` | daily line risk (+ metadata, provenance) |
| `<p>_spans.geojson` | span LineStrings with `line, span, class, danger, risk` of `--map-date` and the full `danger_by_date` / `risk_by_date` (GUI map) |
| `LineCommitment/<p>_status_cost.{parquet,csv}` | long schedule `scenario,stage,block,uid,value` |
| `<p>_line_commitment.json` | `line_commitment_array` entries referencing it |
| `<p>_status_cost.meta.json` | `K`, days, blocks, sources, issue and fetch times |

LineCommitment uids start at `--uid-base` (1), one per line in name
order; `--gtopt-line RISK_LINE=GTOPT_LINE` maps a risk line name to the
gtopt `Line` it commits.

## 4. Limitations

- Prototype: no vegetation moisture, conductor clearance, line age or
  outage history; the ignition probability is a relative index, not a
  calibrated probability. `K`, `w` and `g` need calibration against
  fire / outage statistics before an operational use.
- The DMC 30-30-30 count and the FWI classes are on different scales;
  mixing them through the priority list is a modelling choice.
- GWIS publishes no forecast issue time; the download date stands in.
- Danger is per day; diurnal variation within the day is not modelled.
- Station / grid danger is taken at the span midpoint.

## References

1. N. Rhodes, L. Ntaimo, L. Roald, "Balancing wildfire risk and power
   outages through optimized power shut-offs", *IEEE Trans. Power
   Systems* 36(4), 2021.
2. R. Piansky et al., arXiv:2409.20511, 2024 (per-line wildfire risk
   metrics: sum, max, mean of span risk).
3. C. E. Van Wagner, *Development and structure of the Canadian Forest
   Fire Weather Index System*, Canadian Forestry Service, Forestry
   Technical Report 35, 1987; C. E. Van Wagner, T. L. Pickett,
   *Equations and FORTRAN program for the Canadian Forest Fire Weather
   Index System*, Forestry Technical Report 33, 1985.
4. X. Wang, K. R. Anderson, R. D. Suddaby, *Updated source code for
   calculating fire danger indices in the Canadian Forest Fire Weather
   Index System*, Information Report NOR-X-424, Canadian Forest
   Service, 2015.
5. European Forest Fire Information System (EFFIS), fire danger
   forecast classes, <https://forest-fire.emergency.copernicus.eu/>.
6. CONAF, *Análisis Nacional de Amenaza y Riesgo por Incendios
   Forestales*, December 2024.

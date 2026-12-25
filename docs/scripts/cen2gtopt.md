# cen2gtopt — CEN (Chile) operation data tools

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

The `cen2gtopt` package installs a family of commands that read the
public data of the Coordinador Eléctrico Nacional (CEN): the SIP API
(real-operation dispatch, demand and marginal costs), the programming
portal (PCP / PID PLEXOS bundles) and the declared specific-consumption
curves.  Downloads go to a cache under `~/.cache/gtopt/cen2gtopt`; the
data belong to the CEN and are fetched at run time, never
redistributed.  `gtopt-fetch cen` ([scripts
guide](../scripts-guide.md#gtopt-fetch))
is the registry-based downloader that supersedes `cen2gtopt-pcp-archive`.

This page lists every option of every command, with the defaults of
the code; `<command> [<sub-command>] --help` prints the same list.
The heat-rate workflow is described in the package README
(`scripts/cen2gtopt/README.md`).

## cen2gtopt

Fetch CEN real-operation data (SIP API, or CSV) into a canonical operation feed
for `gtopt-marginal-units`.

| Flag | Default | Description |
|------|---------|-------------|
| `--start START` | required | Start date (YYYY-MM-DD). |
| `--end END` | required | End date (YYYY-MM-DD). |
| `--out OUT` | required | Output canonical-feed parquet directory. |
| `--bus BUS` | — | Comma- or file-list of bus filters. |
| `--unit UNIT` | — | Comma- or file-list of unit filters. |
| `--source {sip,csv,auto}` | `auto` | Data source: sip (live fetch), csv (--manifest-only only), auto (sip if an API key is set, else csv). |
| `--api-key API_KEY` | — | SIP API key; falls back to $CEN_USER_KEY. |
| `--cache CACHE` | — | On-disk cache directory. |
| `--no-cache` | off | Bypass cache and refetch. |
| `--include {dispatch,demand,lmp,lmp_online,flows,emissions,regimes,fuel_costs}` | — | Which datasets to fetch (repeatable). Default: dispatch + demand + lmp. Maps to SIP endpoints as: lmp → costo-marginal-real; lmp_online → costo-marginal-online; dispatch → generacion-real; demand → demanda-neta; regimes → instrucciones-operacionales-cmg + limitaciones-transmision + programas-mantenimiento-mayor; fuel_costs → costo-combustible. (repeatable) |
| `--source-tz SOURCE_TZ` | `Chile/Continental` | Source timezone (default Chile/Continental). |
| `--manifest-only` | off | Write only manifest.json, no data (smoke test). |
| `--topology TOPOLOGY` | — | Topology JSON (CEN-format or gtopt planning JSON). |
| `--source-version X` | — | CEN SIP API version to assume instead of the one detected in the input (unknown versions fall back to the closest known one, with a warning). Supported: 4 (tested: 4; default 4). |
| `--ca-bundle PATH` | — | PEM CA bundle (or c_rehash directory) used to verify HTTPS servers instead of certifi's; overrides $GTOPT_CA_BUNDLE |
| `-v, --verbose` | `0` | More logging (repeatable) |
| `-q, --quiet` | off | Warnings only |

## cen2gtopt-marginal-period

Run the marginal-unit / marginal-emission pipeline over a date range and bus
selection into a Parquet dataset (one partition per day; finished days are
skipped unless `--force`).

| Flag | Default | Description |
|------|---------|-------------|
| `--start-date START_DATE` | — | YYYY-MM-DD (inclusive) |
| `--end-date END_DATE` | — | YYYY-MM-DD (inclusive) |
| `--year YEAR` | — | Process whole calendar year |
| `--month MONTH` | — | YYYY-MM — process whole month |
| `--last-n-days LAST_N_DAYS` | — | Process the last N completed days (today excluded) |
| `--buses BUSES` | `all` | 'all' (default — every bus in the catalogue), 'default10' (the v3 REF_BUSES subset, fast), comma-separated bus_id list ('2061,2050,1234'), or '@file.txt' with one bus_id per line |
| `--buses-name-regex BUSES_NAME_REGEX` | — | Filter buses by regex on barra_info (case-insensitive). AND with other selectors. |
| `--buses-region {north,north-centre,centre,south-centre,south,unknown}` | — | Filter buses by inferred region. |
| `--min-voltage MIN_VOLTAGE` | — | Drop buses with voltage_kv below this threshold (common values: 110, 154, 220, 500). |
| `--catalogue CATALOGUE` | — | Bus-catalogue path (default: ~/.cache/gtopt/cen2gtopt/known_buses.parquet) |
| `--list-buses` | off | Print the resolved bus selection and exit. |
| `--refresh-buses {cache,api}` | — | Refresh the catalogue before resolving selection. 'cache' is fast; 'api' is slow (~10-30 min) and requires --refresh-date. |
| `--refresh-date REFRESH_DATE` | — | Date for --refresh-buses=api (YYYY-MM-DD). |
| `--i-know-this-is-big` | off | Bypass safety prompt for runs estimated to exceed 100 000 cell-fetches. |
| `--cmg-source {real,online,best_real}` | `best_real` | CMG source policy (default: best_real) |
| `--output OUTPUT` | required | Output dataset root directory |
| `--workers WORKERS` | `6` | Process-pool size (default: min(6, ncpu)) |
| `--force` | off | Re-process days even if their parquet exists |
| `--dry-run` | off | Print plan and exit (no fetch, no write) |
| `--max-failures MAX_FAILURES` | `20` | Abort if more than N days fail (default: 20) |
| `-v, --verbose` | off | Verbose logging (DEBUG level). |
| `-q, --quiet` | off | Suppress all output below WARNING. |
| `-V, --version` | — | show program's version number and exit |
| `--upstream-basis {none,ar-pipeline,mixed,us-lng}` | `none` | Upstream-emission basis to add to combustion (TTW). 'none' = Scope-1 audit only; 'ar-pipeline' = Argentina pipeline gas; 'us-lng' = US Henry-Hub LNG; 'mixed' = 50/50 SEN-typical. |

## cen2gtopt-buses

Chilean SEN bus catalogue and operational islands.

| Flag | Default | Description |
|------|---------|-------------|
| `--catalogue CATALOGUE` | `~/.cache/gtopt/cen2gtopt/known_buses.parquet` | Catalogue path (default: ~/.cache/gtopt/cen2gtopt/known_buses.parquet) |
| `-v, --verbose` | off | Verbose logging (DEBUG level). |
| `-q, --quiet` | off | Suppress all output below WARNING. |
| `-V, --version` | — | show program's version number and exit |

### `cen2gtopt-buses list`

| Flag | Default | Description |
|------|---------|-------------|
| `--name-regex NAME_REGEX` | — | Regex on barra_info (case-insens.) |
| `--region {north,north-centre,centre,south-centre,south,unknown}` | — | Only buses of this inferred region |
| `--min-voltage MIN_VOLTAGE` | — | Drop buses below this voltage [kV] |

### `cen2gtopt-buses show`

| Flag | Default | Description |
|------|---------|-------------|
| `REF` (positional) | required | bus_id, bar_transf, or substring of name |

### `cen2gtopt-buses categorize`

| Flag | Default | Description |
|------|---------|-------------|

### `cen2gtopt-buses refresh`

| Flag | Default | Description |
|------|---------|-------------|
| `--from-cache` | off | Discover from already-cached cmg_real parquets |
| `--from-api` | off | Discover via paginated cmg_real API call (slow) |
| `--date DATE` | — | YYYY-MM-DD (required for --from-api) |

### `cen2gtopt-buses islands`

| Flag | Default | Description |
|------|---------|-------------|
| `--dataset DATASET` | required | Path to the parquet dataset root |
| `--date DATE` | — | YYYY-MM-DD |
| `--quarter QUARTER` | — | Quarter index 0..95 (default: 72 = 18:00) |
| `--aggregate` | off | Period-wide statistics instead of a snapshot |

## cen2gtopt-cache

Pre-warm or inspect the on-disk CEN download cache.

### `cen2gtopt-cache fetch`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--endpoints ENDPOINTS ...` | — | Subset of: cmg_real, cmg_online, cmg_programado_pcp, cmg_programado_pid, generacion_real, generacion_programada_pcp, generacion_programada_pid, demanda_neta, demanda_programada_pcp, demanda_programada_pid, demanda_real_estimada, embalse_real, embalse_real_findLast, embalse_prog_pcp, embalse_prog_pid, flujo_programado_pcp, flujo_programado_pid, lineas_transmision, limitaciones, centrales, unidades_generadoras, capacidad_instalada, potencia_act_react, instrucciones_cmg, instrucciones_sscc, sscc_prog_pcp, sscc_prog_pid, pronostico_pasada, pronostico_erv, pronostico_demanda_corto, pronostico_demanda_mediano, transferencia_nacional, transferencia_zonal, mantenimiento_mayor, energia_no_suministrada, indicador_cpf, indicador_csf, indicador_ct, punto_control, solicitudes |
| `--no-cache` | off | Bypass the parquet cache (re-fetch and overwrite) |

### `cen2gtopt-cache list`

| Flag | Default | Description |
|------|---------|-------------|

### `cen2gtopt-cache clear`

| Flag | Default | Description |
|------|---------|-------------|
| `--service SERVICE` | — | Limit to a single service (e.g. sip) |
| `--endpoint ENDPOINT` | — | Endpoint short name (e.g. unidades_generadoras) |

### `cen2gtopt-cache daily-update`

| Flag | Default | Description |
|------|---------|-------------|
| `--tier {minimal,validation,full}` | `minimal` | Endpoint tier (default: minimal). minimal=cmg+gen+instr, validation=+PCP oracle, full=+topology+reserves |
| `--lookback LOOKBACK` | `7` | Days back to re-fetch settled feeds (default 7). |
| `--today TODAY` | — | Override 'today' (YYYY-MM-DD) for back-fill runs. |
| `--force` | off | Bypass cache freshness; re-fetch everything. |
| `--dry-run` | off | Show plan without fetching. |
| `--skip-weekly` | off | Skip the weekly catalogue refresh (unidades_generadoras, centrales). |
| `--skip-scvic` | off | Skip the SCVIC monthly cv-rpt refresh. |
| `--include-pcp` | off | ALSO download PLEXOS{date}.zip (PCP day-ahead bundle, ~33 MB/day). Default OFF: PID supersedes PCP for any given operating day (it is the intra-day re-solve and contains the same input schema plus post-dispatch updates). Set this only for back-tests that explicitly need the day-ahead pre-dispatch state. |
| `--include-pid` | on | Download every PID_{date}_{period}.zip (intra-day re-solve, ~38 MB each, multiple per day). Default ON. Use --pid-period to restrict to one period. |
| `--no-include-pid` | off | Disable PID download (e.g. for an offline-only run). |
| `--pid-period PP` | — | When --include-pid is set, only fetch the PID re-solve for this period (1-24). Default: all periods. |

## cen2gtopt-pcp-archive

List and download the files of the CEN programming portal (PCP / PID / PMP /
PLP bundles; needs `$GTOPT_CEN_PORTAL_KEY`).  Deprecated in favour of
`gtopt-fetch cen`.

| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | Debug logging |
| `-q, --quiet` | off | Warnings only |
| `-V, --version` | — | show program's version number and exit |

### `cen2gtopt-pcp-archive list`

| Flag | Default | Description |
|------|---------|-------------|
| `--pattern PATTERN` | — | Regex on file name (case-insensitive). |
| `--category {PCP,PID,PMP,PLP,IM,IA,EC,RE}` | — | Only files of this portal category |
| `--since SINCE` | — | YYYY-MM-DD (inclusive) |
| `--until UNTIL` | — | YYYY-MM-DD (inclusive) |
| `--limit LIMIT` | `30` | Max rows to print (0 = no limit; default 30). |
| `--refresh` | off | Bypass the 6 h index cache. |

### `cen2gtopt-pcp-archive info`

| Flag | Default | Description |
|------|---------|-------------|
| `NAME` (positional) | required | File name (or substring). |

### `cen2gtopt-pcp-archive download`

| Flag | Default | Description |
|------|---------|-------------|
| `--name NAME` | — | Exact file name. |
| `--pattern PATTERN` | — | Regex on file name. |
| `--category {PCP,PID,PMP,PLP,IM,IA,EC,RE}` | — | Only files of this portal category |
| `--since SINCE` | — | YYYY-MM-DD (inclusive) |
| `--until UNTIL` | — | YYYY-MM-DD (inclusive) |
| `--output OUTPUT` | `~/.cache/gtopt/cen2gtopt/pcp_archive` | Download root (default: ~/.cache/gtopt/cen2gtopt/pcp_archive) |
| `--force` | off | Overwrite existing files. |
| `--refresh` | off | Bypass the 6 h index cache. |

### `cen2gtopt-pcp-archive refresh`

| Flag | Default | Description |
|------|---------|-------------|

### `cen2gtopt-pcp-archive pcp-day`

| Flag | Default | Description |
|------|---------|-------------|
| `DATE` (positional) | required | YYYY-MM-DD |
| `--dest DEST` | required | Target directory. |
| `--output OUTPUT` | `~/.cache/gtopt/cen2gtopt/pcp_archive` | Download cache root (default: ~/.cache/gtopt/cen2gtopt/pcp_archive) |
| `--refresh` | off | Bypass the index cache. |

### `cen2gtopt-pcp-archive plp-in-force`

| Flag | Default | Description |
|------|---------|-------------|
| `DATE` (positional) | required | YYYY-MM-DD |
| `--name NAME` | — | Force an exact file name (IPLP_20260401.zip). |
| `--dry-run` | off | Only print the selected name. |
| `--extract EXTRACT` | — | Copy the PLP input files into this directory. |
| `--output OUTPUT` | `~/.cache/gtopt/cen2gtopt/pcp_archive` | Download cache root (default: ~/.cache/gtopt/cen2gtopt/pcp_archive) |
| `--refresh` | off | Bypass the index cache. |

## cen2gtopt-pcp-inputs

Read CEN PCP LP-input CSV bundles: summary, merit order, per-unit emission
factor, loss factors.

| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | Debug logging |
| `-q, --quiet` | off | Warnings only |
| `-V, --version` | — | show program's version number and exit |

### `cen2gtopt-pcp-inputs summary`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | auto = prefer PID, fall back to PCP (default). |
| `--period PERIOD` | — | PID re-solve period (1..24); ignored for PCP. |

### `cen2gtopt-pcp-inputs merit`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | auto = prefer PID, fall back to PCP (default). |
| `--period PERIOD` | — | PID re-solve period (1..24); ignored for PCP. |
| `--limit LIMIT` | `30` | Max rows (default 30) |

### `cen2gtopt-pcp-inputs epsilon`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | auto = prefer PID, fall back to PCP (default). |
| `--period PERIOD` | — | PID re-solve period (1..24); ignored for PCP. |
| `--limit LIMIT` | `30` | Max rows |

### `cen2gtopt-pcp-inputs loss-factors`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | auto = prefer PID, fall back to PCP (default). |
| `--period PERIOD` | — | PID re-solve period (1..24); ignored for PCP. |
| `--limit LIMIT` | `30` | Max rows |

## cen2gtopt-pcp-solution

Read CEN PLEXOS `.accdb` solution files (needs `mdbtools`).

| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | Debug logging |
| `-q, --quiet` | off | Warnings only |
| `-V, --version` | — | show program's version number and exit |

### `cen2gtopt-pcp-solution tables`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | `auto` = prefer PID, fall back to PCP |
| `--period PERIOD` | — | PID re-solve period (1..24) |

### `cen2gtopt-pcp-solution dump`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | `auto` = prefer PID, fall back to PCP |
| `--period PERIOD` | — | PID re-solve period (1..24) |
| `--table TABLE` | required | Table of the solution database to dump |
| `--output OUTPUT` | — | Write CSV instead of head-printing |
| `--head HEAD` | `20` | Rows printed when no `--output` is given |

### `cen2gtopt-pcp-solution lmp`

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | YYYY-MM-DD |
| `--source {auto,pcp,pid}` | `auto` | `auto` = prefer PID, fall back to PCP |
| `--period PERIOD` | — | PID re-solve period (1..24) |
| `--output OUTPUT` | — | Write parquet |

### `cen2gtopt-pcp-solution summary`

| Flag | Default | Description |
|------|---------|-------------|
| `--res RES` | — | RES<date>.zip[.xz] bundle |
| `--date DATE` | — | YYYY-MM-DD (resolve the PCP solution instead) |
| `--output OUTPUT` | required | Directory for the two files |
| `--ref-bus REF_BUS` | `Polpaico220` | Reference bus name |
| `--tmpdir TMPDIR` | — | Scratch directory for the .accdb |
| `--compress-csv {auto,never,always}` | — | Store written CSV tables as .csv.zst: 'auto' (default) for tables of >= 4096 bytes raw, 'always' for every table, 'never' keeps plain .csv. gtopt reads .csv.zst where x.csv is named. Default from $GTOPT_COMPRESS_CSV, else auto. |

## cen2gtopt-heat-rate

CEN declared specific-consumption curves → Generator heat-rate segments (needs
`pdftotext`); also reachable as `cen2gtopt heat-rate`.

| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | Debug logging |
| `--compress-csv {auto,never,always}` | — | Store written CSV tables as .csv.zst: 'auto' (default) for tables of >= 4096 bytes raw, 'always' for every table, 'never' keeps plain .csv. gtopt reads .csv.zst where x.csv is named. Default from $GTOPT_COMPRESS_CSV, else auto. |

### `cen2gtopt-heat-rate fetch`

| Flag | Default | Description |
|------|---------|-------------|
| `--cache CACHE` | required | Cache directory |
| `--name NAME` | — | Regex on the unit name (nombre) |
| `--central CENTRAL` | — | Regex on the plant name (central_nombre) |
| `--tech TECH` | `^Termoel\|^Cogeneraci` | Regex on tipo_tecnologia_nombre ('' = all; default thermal) |
| `--pause PAUSE` | `2.0` | Seconds between requests (>= 2) |
| `--max-doc-mb MAX_DOC_MB` | `25.0` | Skip larger annexes |

### `cen2gtopt-heat-rate parse`

| Flag | Default | Description |
|------|---------|-------------|
| `--cache CACHE` | required | Cache directory |
| `--manifest MANIFEST` | — | Default: <cache>/fetch_manifest.json |
| `--out OUT` | required | Output directory |

### `cen2gtopt-heat-rate emit`

| Flag | Default | Description |
|------|---------|-------------|
| `--out OUT` | required | Output directory |
| `--points POINTS` | — | Default: <out>/cen_points.csv |
| `--name-map NAME_MAP` | — | CSV cen_unit,configuration,fuel,generator (configuration/fuel may be *) |
| `--heat-unit HEAT_UNIT` | `Mcal` | Mcal (= kcal/kWh, default), GJ, MMBtu, or a fuel unit (m3, kg, ...) with --pcs |
| `--pcs FUEL=KCAL` | — | Higher heating value per heat unit, e.g. gas=9300 for m3 (repeatable) (repeatable) |
| `--no-load {commitment,origin}` | `commitment` | commitment: intercept -> Commitment.noload_fuel (exact); origin: curve through (0,0) for units without Commitment |

### `cen2gtopt-heat-rate apply`

| Flag | Default | Description |
|------|---------|-------------|
| `--patch PATCH` | required | Heat-rate patch written by `emit` |
| `--case CASE` | required | Planning JSON |
| `--output OUTPUT` | required | Output planning JSON |
| `--strict-convex` | off | Skip curves whose declared points are not convex |
## Developer modules (`python -m`, not installed as commands)

### `python -m cen2gtopt.prepopulate_cache`

Pre-populates the cached real marginal costs of many CEN buses: the
node names of the PLEXOS PCP model XML are turned into candidate
`bar_transf` strings and fetched through the cache, then the bus
catalogue is updated.

| Flag | Default | Description |
|------|---------|-------------|
| `--date DATE` | required | Day to fetch (YYYY-MM-DD) |
| `--xml PATH` | auto-discovered in the PCP archive cache | PLEXOS model XML (`DBSEN_PRGDIARIO.xml`) giving the node names |
| `--max-workers N` | `4` | Parallel fetch threads (gentle on the CEN rate limiter) |
| `--delay-ms MS` | `500` | Delay between submissions |
| `--limit N` | — | Cap the candidates (smoke testing) |
| `--bar-transfs LIST` | — | Comma-separated explicit `bar_transf` list instead of the XML nodes |
| `-v, --verbose` | off | INFO logging |

### `python -m cen2gtopt.pcp_validate`

Back-tests the marginal-emission pipeline against the CEN PCP
solution: `--date DATE` or `--start-date` / `--end-date`;
`--source {auto,pcp,pid}` (default `auto` = prefer PID) chooses the LP
inputs and `--period N` the PID re-solve period (1..24); `--output DIR`
writes `validation_<date>.parquet` per day.

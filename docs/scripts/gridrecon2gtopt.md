# gridrecon2gtopt — distribution networks reconstructed from public data

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`gridrecon2gtopt` builds a gtopt case of a real distribution system
whose network data are not published, from the public layers that are:

- the distribution transformers of the SEC distribution-asset pilot
  (SEC / Ministerio de Energía, piloto Esri Chile): kVA, pole
  coordinates and feeder id; customer counts per transformer
  (aggregates of the connection layer, never customer rows);
- the regulated sales per comuna (CNE `EyP2020.csv` or the Energía
  Abierta regulated billing) for the load calibration;
- the daily gross generation per technology of the CNE Sistemas
  Medianos (representative blocks of the year);
- OpenStreetMap roads and streets (© OpenStreetMap contributors, ODbL)
  as the routes of the feeders;
- published subtransmission lines and plants, given in the study config.

The first application is the Sistema Mediano de Aysén,
[`cases/aysen_sea`](../../cases/aysen_sea/README.md): its README lists
the sources, every assumption and the validation against the published
figures.

## Installation

```bash
pip install ./scripts
gridrecon2gtopt --help
```

## Method

1. Transformers → feeders (feeder id of the SEC layer).  A feeder that
   runs along a subtransmission line is split by nearest tap
   (`feeder_split`); the line is cut into sections of `taps_km`.
2. One radial tree per feeder: a Steiner tree over the road graph that
   joins the transformers, rooted at the feeder head
   (`topology.build_feeder_tree`).
3. Conductor sizing by downstream kVA, with an optional trunk rule
   (`electrical.size_tree`).
4. Loads: the comuna sales of each `sales_groups` entry spread over the
   group's transformers, low voltage by customers and high voltage by
   the kVA of the dedicated transformers; the peak is the annual energy
   over the equivalent hours of the block shape (`build.calibrate`).
5. Plants on their substation (`bus`, `near_substation`) or on the
   nearest transformer (`near`), with block availability profiles.
   Optional storage: `hydro_reservoirs` (a lake with its natural
   inflow, a turbine on a plant, a priced spillway) and `batteries`
   (gtopt Battery fields; `"status": "planned"` ones only with
   `--include-planned`).  Both are cyclic by default: each stage ends
   at its start level (`use_state_variable = false`).
6. The gtopt case in one of three network variants (`--variant`):

| Variant | Transmission (substations, subtransmission lines, plants) | Feeders |
|---------|------------------------------------------------------------|---------|
| `mixed` | DC zone (`Bus.network_model = "dc"`, `ldf_voltage_max`) | LinDistFlow, one area per feeding substation behind its boundary transformer `hd_<sub>` |
| `ldf` | LinDistFlow | LinDistFlow |
| `dc_equiv` | DC with line losses, AC check of every block | one equivalent load per feeding substation |

With `"system_ac_check": true` in the config, the `mixed` variant also
runs the whole-system AC check (`ac_check = "report"`,
`ac_check_lindistflow = "system"`) and `dc_equiv` uses
the same unit voltage control (`ac_check_pv_dispatched`,
`ac_check_q_limits_retry`).  A plant's `vset` [p.u.] reaches its
generator: a PV unit of the AC checks, holding that voltage within its
reactive range.

## Sub-commands

| Sub-command | What it does |
|-------------|--------------|
| `build --config CFG [--data-root DIR] -o DIR [--variant V] [--parquet] [--name N] [--blocks-csv CSV] [--include-planned] [--no-geo] [--spill-om-cost C] [--compress-csv M]` | Reconstruct and write the case (`--parquet`: per-block schedules as Parquet) plus `transformers.csv`, `feeders.csv`, `segments.csv` (each `.csv.zst` when >= 4 KiB, `--compress-csv auto`; [Compressed CSV files](../input-data.md#compressed-csv-files)), `calibration.json`.  The build is reproducible: the same inputs give the same files.  Buses (substations, transformers, street junctions, regulators) and plants get their WGS84 `lat` / `lon` from the source layers, for the GUI map view; `--no-geo` (or `"geo": false` in the config) leaves them out — the LP is the same either way.  `--data-root DIR` overrides the config's `data_root`, the directory the config's data paths are relative to.  `model_options.spill_om_cost` (reservoir-gate spill O&M tie-break, on top of each reservoir's `spillway_cost`): `--spill-om-cost C`, else the config's `"spill_om_cost"`, else `0.1`; `0` = off ([usage](../usage.md#reservoir-spill-om-cost)) |
| `blocks --hourly CSV -o OUT [-k K] [--method kmeans\|chrono] [--period year\|month] [--columns ...] [--features ...] [--extremes ...]` | Representative blocks of an hourly series (a `time` column and one column per series).  `kmeans` (default): `K` unordered clusters plus the peak and minimum hours.  `chrono`: `K` consecutive segments (Ward merging of adjacent hours, Pineda and Morales 2018) with the peak and minimum hours as one-hour blocks at their place in time, so a storage level carries from block to block; `start` is the first hour of each block.  `--period month`: each month its own `K` blocks and extremes, one gtopt stage per month (`stage` column) |
| `validate --case-dir DIR --results OUT [-o FILE] [--energy] [--substations ...]` | Per-block / per-feeder voltages and losses, or (`--energy`) the annual energy, generation per unit and technology, losses and mean bus prices |
| `inventory PARQUET [--company-id N] -o CSV` | SEC VNR installation inventory per comuna (km of conductor, transformers) of the company with SEC id N (default `24`) |
| `lv --transformers T --empalmes E -o CSV` | Per-transformer aggregates of the connection layer (customers, contracted kW) |

`-o, --out` is the output directory of `build` and the CSV file of the
other sub-commands (optional for `validate`); `-v, --verbose` (before
the sub-command) logs at INFO level instead of WARNING.

## Config

The study config is a JSON file; see `build.StudyConfig` for every
field and `cases/aysen_sea/source/sea.json` for a complete example.
Data paths are relative to `data_root`; `blocks_csv` and `plants_json`
to the config file.  A `stage` column in `blocks_csv` (consecutive runs,
e.g. the output of `blocks --period month`) gives one gtopt stage per
value; without it every block is in one stage (the default).

# gridrecon2gtopt — distribution networks reconstructed from public data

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
6. The gtopt case in one of three network variants (`--variant`):

| Variant | Transmission (substations, subtransmission lines, plants) | Feeders |
|---------|------------------------------------------------------------|---------|
| `mixed` | DC zone (`Bus.network_model = "dc"`, `ldf_voltage_max`) | LinDistFlow, one area per feeding substation behind its boundary transformer `hd_<sub>` |
| `ldf` | LinDistFlow | LinDistFlow |
| `dc_equiv` | DC with line losses, AC check of every block | one equivalent load per feeding substation |

## Sub-commands

| Sub-command | What it does |
|-------------|--------------|
| `build --config CFG -o DIR [--variant V] [--parquet] [--name N]` | Reconstruct and write the case (`--parquet`: per-block schedules as Parquet) plus `transformers.csv`, `feeders.csv`, `segments.csv`, `calibration.json` |
| `validate --case-dir DIR --results OUT [--energy] [--substations ...]` | Per-block / per-feeder voltages and losses, or (`--energy`) the annual energy, generation per unit and technology, losses and mean bus prices |
| `inventory PARQUET` | SEC VNR installation inventory per comuna (km of conductor, transformers) |
| `lv --transformers T --empalmes E` | Per-transformer aggregates of the connection layer (customers, contracted kW) |

## Config

The study config is a JSON file; see `build.StudyConfig` for every
field and `cases/aysen_sea/source/sea.json` for a complete example.
Data paths are relative to `data_root`; `blocks_csv` and `plants_json`
to the config file.

# aysen_sea — Sistema Mediano de Aysén reconstructed from public data

The Sistema Mediano de Aysén (SEA, Edelaysén, Chile) as one year of
operation (2024, 22 representative blocks): the 33 / 23 kV backbone,
every plant of the system, and 12 distribution feeders (2 891 buses)
rebuilt from public data with
[`gridrecon2gtopt`](../../docs/scripts/gridrecon2gtopt.md).  No network
model of the feeders is published: the routes, conductors and loads
are a **reconstruction**, checked against the published system totals
(see [Validation](#validation)).  The case shows how gtopt couples a
DC transmission zone with LinDistFlow distribution feeders, and how the
three network models compare on the same system.

## The system

- **Backbone** (DC zone in the mixed model): Tehuelche, Divisadero and
  Baguales (23 kV, Coyhaique), Lago Atravesado (two 23 kV circuits to
  Tehuelche), Alto Baguales (wind), the 96 km Aysén – Baguales 33 kV
  line with the San Víctor tap, Chacabuco, Villa Ortega, Mañihuales,
  Ñireguao and El Gato (33 kV), and the 33/23 kV transformers at
  Baguales and Aysén.  The 33 kV lines that carry rural feeders are cut
  into 10 km sections whose taps feed them.  23 backbone buses.
- **Plants** (CNE capacity and technology): Tehuelche diesel (11.3 MW)
  and its provisional units (6.4 MW), Chacabuco diesel (9.7 MW), Aysén
  hydro (6.6 MW) and diesel (2.8 MW), Lago Atravesado hydro (10.5 MW),
  San Víctor hydro (3 MW), Mañihuales diesel (1.6 MW), Alto Baguales 2
  wind (1.8 MW); embedded in the feeders: Monreal hydro (3 MW), El
  Blanco solar (3 MW), Puerto Ibáñez diesel (0.4 MW).  Diesel cost =
  litres per MWh of 2024 (CNE fuel workbook) × 1 USD/l + 12 USD/MWh.
  No import: Tehuelche is the reference bus, so diesel serves what
  hydro, wind and solar cannot.
- **Feeders**: 801, 802, 821 and 806 (Puerto Aysén), 804, 805, 809,
  826, 827, 828 (Coyhaique), 815 (Mañihuales), 829 (Villa Ortega –
  Ñireguao – El Gato).  806, 815 and 829 run along 33 kV lines and are
  split by their nearest tap.  1 743 loaded distribution transformers.
- **Blocks**: 20 k-means clusters of the 8 784 hours of 2024 plus the
  peak and the minimum hour; per block a demand factor and the wind,
  solar and hydro availability.

## Network variants

| File | Variant | Transmission | Feeders | Size |
|------|---------|--------------|---------|------|
| `aysen_sea.json` | **mixed** (main) | DC (`Bus.network_model = "dc"`, `ldf_voltage_max = 23`) | LinDistFlow, one area per feeding substation behind its boundary transformer `hd_<sub>` | 2 891 buses |
| `ldf/aysen_sea_ldf.json` | all LinDistFlow | LinDistFlow | LinDistFlow | 2 891 buses |
| `dc_equiv/aysen_sea_dc.json` | DC equivalent | DC with losses, `ac_check = "report"` on every block | one equivalent load per feeding substation | 23 buses |

**The mixed model.**  Every bus is at the 23 kV case base (33 kV
impedances are referred to it), so the zone is set per bus: the
backbone buses carry `network_model = "dc"` and `ldf_voltage_max = 23`
leaves the unmarked feeder buses in the LinDistFlow zone (the per-bus
`network_model` acts only when `ldf_voltage_max` is set).  Each feeding
substation `<sub>` gets a medium-voltage bus `<sub>_mv`; the branch
`hd_<sub>` between them is the boundary (the HV/MV transformer, at the
LP's `w = 1` p.u. on the DC end; reactive exchange in the power-factor
band, `ldf_boundary_q = "pf_band"`).  No transformer impedance or tap
range is published: `hd_<sub>` is 0.01 + j0.05 Ω with an on-load tap
range of 0.95 – 1.05 (assumed).  Each `<sub>` carries
`reference_voltage = 1`, which gives the LinDistFlow AC check one
reference per area.

**Switching variants.**  The three files are complete cases; regenerate
them, or another variant, with

```bash
gridrecon2gtopt build --config source/sea.json --data-root <data> \
    --variant {mixed,ldf,dc_equiv} --parquet --name <name> -o <dir>
```

(`<data>` holds the public layers listed under [Sources](#sources)).
Within a case, `--set model_options.ldf_ac_check=slp` turns the AC
report into the sequential-LP correction of LinDistFlow.

## How to run

```bash
cd cases/aysen_sea
gtopt aysen_sea.json --output-directory results --write-out all
cd ldf && gtopt aysen_sea_ldf.json --output-directory results --write-out all
cd ../dc_equiv && gtopt aysen_sea_dc.json --output-directory results --write-out all
gridrecon2gtopt validate --case-dir . --results results --energy \
    --substations Tehuelche Divisadero Baguales Aysen Chacabuco
```

Expected with HiGHS 1.16 (one LP each; single-thread simplex on one
core of a 2026 server):

| Variant | Objective [USD] | LP size | Solve time |
|---------|-----------------|---------|-----------:|
| mixed | 17 239 949 | 1.42 M cols, 0.95 M rows | about 4 min |
| all LinDistFlow | 17 239 946 | 1.42 M cols, 0.95 M rows | about 4 min |
| DC equivalent | 16 384 031 | 11 k cols, 3 k rows | 0.8 s |

`output/` holds the HiGHS objective and dispatch of the mixed case,
`dc_equiv/output/` the objective, dispatch, bus prices and flows of the
DC equivalent.  The DC equivalent is an end-to-end test of the suite;
the mixed case is one with `GTOPT_SLOW_TESTS=ON`.

## Validation

Published 2024 figures (CNE): gross generation 181.26 GWh, regulated
sales 161.41 GWh (so losses + plant auxiliaries 19.85 GWh, 10.95 % of
gross; Edelaysén reports distribution losses of 9.8 %), the gross peak
derived from the daily generation 33.3 MW.  The model serves exactly
the sales (the calibration), so losses and auxiliaries are what the
generation adds to it.

| Item | Published 2024 | mixed | all LinDistFlow | DC equivalent |
|------|---------------:|------:|----------------:|--------------:|
| Energy served [GWh] (= regulated sales) | 161.41 | 161.41 | 161.41 | 161.41 |
| Gross generation [GWh] | 181.26 | 170.38 (−6.0 %) | 170.38 (−6.0 %) | 167.27 (−7.7 %) |
| Peak generation [MW] (peak block) | 33.3 | 31.5 (−5.4 %) | 31.5 (−5.4 %) | 31.0 (−7.0 %) |
| Hydro [GWh] | 94.31 | 94.30 | 94.30 | 94.30 |
| Diesel [GWh] | 75.80 (gross) / 67.94 (fuel) | 65.06 | 65.06 | 61.96 |
| Wind [GWh] | 6.54 | 6.41 (−2.0 %) | 6.41 | 6.41 |
| Solar [GWh] | 4.61 | 4.61 | 4.61 | 4.61 |
| Losses in the LP [GWh] | — | 8.97 (5.3 %) | 8.97 (5.3 %) | 5.86 (3.5 %) |
| Losses, AC check [GWh] | 19.85 losses + auxiliaries (10.95 %); losses 9.8 % | 3.36 feeders only + 12.16 backbone (DC check) = 15.5 (9.1 %) | 17.16 (10.1 %) | 12.16 backbone only |
| AC voltage band [p.u.] | — | 0.915 – 1.076 (feeders) | 0.791 – 1.077 | 0.718 – 1.068 (backbone) |
| Tehuelche diesel [GWh] | 41.85 (fuel) | 36.94 (−12 %) | 36.94 | 36.74 |
| Chacabuco diesel [GWh] | 25.29 (fuel) | 19.76 (−22 %) | 19.76 | 19.39 |
| Aysén Térmico diesel [GWh] | 0.65 (fuel) | 5.19 | 5.19 | 4.99 |
| Mañihuales diesel [GWh] | 0.10 (fuel) | 0.90 | 0.90 | 0.84 |
| Puerto Ibáñez diesel [GWh] | 0.04 (fuel) | 2.27 | 2.27 | 0.00 |
| Curtailed load [GWh] | 0 | 0 | 0 | 0 |

Error notes:

**Main known limitations.**  The per-plant diesel error comes from the
2017 published line impedances, which imply 15 – 27 % marginal losses
on the Chacabuco – Aysén and Villa Ortega – Mañihuales lines, and the
assumed conductors of feeder 804 are probably too weak (Puerto Ibáñez
runs to hold its far-end voltage).  Details below.

- **Energy and mix.**  Hydro is calibrated (its daily energy is the
  availability), wind and solar follow the published daily energy
  (wind −2 %: on some days the published energy is more than the
  hourly shape can carry within 1.8 MW).  Diesel is the residual, so its error is the error
  of demand + losses.  The two CNE workbooks disagree on diesel
  (75.80 GWh gross generation, 67.94 GWh in the fuel workbook): the
  model's 65.1 GWh is −4 % from the fuel workbook, −14 % from the gross
  figure.
- **Losses.**  The gross figure also holds plant auxiliaries, which the
  model does not have.  The LP's own losses (5.3 %) are about half the
  AC losses: the piecewise loss model of the long 33 kV lines at 0.8 –
  0.9 p.u. underestimates them.  The AC checks give 9.1 – 10.1 %,
  consistent with the 9.8 % distribution losses Edelaysén reports.
- **Peak.**  The peak block is one hour of the AMEBA 2020 hourly
  shape scaled to the 2024 daily energy, and the published 33.3 MW is
  itself derived from daily energy: a −5 % gap is within the
  uncertainty of both.
- **Per-plant diesel.**  The model runs Aysén Térmico, Mañihuales and
  (in the LinDistFlow variants) Puerto Ibáñez far more than reality,
  and Chacabuco and Tehuelche less.  The published impedances of the
  Chacabuco – Aysén (15 Ω at 33 kV) and Villa Ortega – Mañihuales lines
  give marginal losses of 15 – 27 % at full load, which make the local
  units cheaper than the remote ones; the real system either has lower
  impedances (newer conductors than the 2017 table) or dispatches on
  other criteria (unit commitment, reserves, voltage support).  Puerto
  Ibáñez runs in the LinDistFlow variants to hold the voltage at the
  end of feeder 804 (130 km): the assumed conductors and regulator of
  804 are weaker than the real ones.
- **Prices.**  The duration-weighted mean bus price is 248 – 317
  USD/MWh: Lago Atravesado (hydro) 248, Tehuelche 264, Coyhaique
  (Divisadero) 285, Mañihuales / Villa Ortega 317 — the loss factors of
  the radial 33 kV lines on top of the Tehuelche diesel cost.

## Comparison of the variants

The backbone is radial (the Lago Atravesado double circuit is a pair of
equal parallel lines), so its flows follow from the injections and the
three variants differ only in losses and voltages:

| | mixed | all LinDistFlow | DC equivalent |
|-|-------|-----------------|---------------|
| Dispatch | — | same as mixed (objective +0.0 %) | −3.1 GWh diesel: no feeder losses |
| LP losses | 8.97 GWh (feeders 3.05 + backbone 5.92) | 8.97 GWh | 5.86 GWh (backbone only) |
| Substation prices | Tehuelche 263.8, Divisadero 284.9, Aysén 263.4 USD/MWh | identical | within 0.4 USD/MWh |
| Voltages in the LP | feeders only (`w`); backbone has none | every bus | none |
| AC check | each feeder area, from its substation at 1 p.u.: 22/22 blocks, 0.915 – 1.076 | whole system: 21/22 blocks, 0.79 – 1.08, slack Q beyond its range in 11 blocks | backbone: 21/22 blocks, 0.72 – 1.07, band violated in 20 blocks |
| LP size | 1.42 M columns, 0.95 M rows | 1.42 M columns, 0.95 M rows | 11 k columns, 3 k rows |

In the all-LinDistFlow variant the backbone voltage band (0.90 – 1.10)
is an LP constraint, yet it never binds, so the dispatch equals the
mixed one; its AC check shows why the band is not enough: LinDistFlow
neglects the series-loss term, which at the far ends of the 33 kV lines
(Chacabuco, El Gato) is worth 0.1 – 0.2 p.u.  The DC-equivalent AC
check, without the feeders' reactive support and without unit voltage
set points, shows the El Gato end of the 133 km radial line falling to
0.72 p.u.: the real system holds it with voltage control that is not
published.

## AC validation: what is and is not checked

The mixed model has a known gap: no AC check covers its DC backbone yet.

- **mixed** (`ldf_ac_check`): the LinDistFlow AC check runs on the
  LinDistFlow zone only — every feeder area, each from its feeding
  substation held at 1 p.u. (the `reference_voltage` of `<sub>`).
  The DC zone (backbone lines, plant buses) is **not** AC-checked:
  `ac_check` is skipped under `network_model = "lindistflow"`
  ("ac_check is for the DC network model"), and without a reference
  voltage in each LinDistFlow area the LinDistFlow check finds no
  reference and checks 0 blocks.  The backbone AC losses and voltages
  come from the DC-equivalent variant instead.
- **all LinDistFlow** (`ldf_ac_check`): one AC power flow of the whole
  system (2 891 buses, every line) per block; no island is skipped.
- **DC equivalent** (`ac_check = "report"`, `ac_check_blocks = "all"`):
  the backbone with the feeders as loads, one island, every block.

## Assumptions

Every item below is a modelling choice, not published data:

1. **Feeder routes** — Steiner trees over the OpenStreetMap road graph
   joining the transformers of each feeder (SEC feeder id); real
   routes cross fields, follow other roads or are underground.
2. **Conductors** — sized by downstream kVA (design factor 0.6) from a
   catalogue of the sizes that dominate the SEC VNR inventory of
   Edelaysén; trunks of feeders above 500 kVA are Al 120 mm² for the
   first 8 km.
3. **Loads** — the 2024 regulated sales of Coihaique + Río Ibáñez
   (feeders 804, 805, 809, 826–829) and of Aisén (801, 802, 806, 815,
   821), spread over the transformers: low-voltage energy by customers,
   high-voltage energy by the kVA of the dedicated transformers; one
   block shape for all loads (the AMEBA 2020 hourly demand scaled to
   the CNE 2024 daily generation); power factor 0.95 (assumed).
4. **Backbone** — topology and ratings of the CNE SSMM 2022-26 AMEBA
   model; impedances of the CNE SSMM 2018-22 line table (per unit on an
   inferred 100 MVA base); Baguales – Divisadero 23 kV (8 km) as Cu 2/0;
   33/23 kV transformers 6.5 MVA, z = 0.8 % + j7 %; the San Víctor
   9.5 km spur and the Farellones branch are not modelled; bus
   locations of Divisadero and Ñireguao from OpenStreetMap features
   assumed to be them.
5. **Regulator on 804** — the 130 km Balmaceda feeder gets a step
   regulator (±10 %) at 35 km on its trunk; its existence and setting
   are not published.
6. **Boundary transformers** `hd_<sub>`: 0.01 + j0.05 Ω, taps 0.95 – 1.05.
7. **Plants** — hydro availability = the CNE daily hydro energy over the
   installed hydro capacity, flat within the day (the real dispatch,
   used as availability: it calibrates rather than predicts hydro);
   wind and solar = the AMEBA hourly shapes scaled to the CNE daily
   energy; diesel at 1 USD/l; reactive range ±0.5 × pmax; no unit
   commitment, no voltage set points.
8. **Not modelled** — the separate systems of General Carrera and
   Palena, low-voltage networks, plant auxiliaries.

## Sources

- **SEC / Ministerio de Energía, piloto Esri Chile** — distribution
  transformers (`TRANSFORMADOR_DISTRIBUIDORA`: kVA, pole coordinates,
  feeder) and per-transformer customer counts (aggregates of the
  `Empalme` layer; no customer rows are in this case):
  <https://experience.arcgis.com/experience/4a78489b911f438ca443b978e4a35e7a/>,
  <https://services6.arcgis.com/n6f6pwEWjiuZeR3f/arcgis/rest/services/TRANSFORMADOR_DISTRIBUIDORA/FeatureServer/0>.
- **CNE, Sistemas Medianos** — tariff studies of SM Aysén (AMEBA
  model of the 2022-26 study, line tables of the 2018-22 study):
  <https://www.cne.cl/tarificacion/electrica/tarificacion-sistemas-medianos/>;
  daily gross generation
  <https://www.cne.cl/wp-content/uploads/2025/03/Generacion_Bruta_SSMM.xlsx>;
  fuel use
  <https://www.cne.cl/wp-content/uploads/2026/08/Consumos-de-Combustibles-SSMM.xlsx>.
- **CNE, Energía Abierta** — installed capacity and regulated billing
  per comuna: <https://energiaabierta.cl/categorias-estadistica/electricidad/>.
- **Ministerio de Energía / SMA IDE** — plant and SEA line layers:
  <https://ideserver.sma.gob.cl/arcgis/rest/services/IDE/Energia/MapServer>.
- **OpenStreetMap** — roads, places and substations,
  © OpenStreetMap contributors, <https://www.openstreetmap.org/copyright>.

`source/` holds the config and the derived inputs (block table, plant
list, published figures); `derived/` the per-transformer, per-feeder
and per-segment tables the build wrote (no customer-level data).

## Licence

The feeder routes, and so the bus and line arrays of the LinDistFlow
variants, are derived from OpenStreetMap data, © OpenStreetMap
contributors.  This case is therefore a derived database made
available under the [Open Database License (ODbL 1.0)](https://opendatacommons.org/licenses/odbl/1-0/):
you may use, share and adapt it, attributing OpenStreetMap and the
Chilean public sources above, and a database you derive from it must
be shared under the ODbL as well.  The SEC, CNE and Ministerio de
Energía data are public data of the Chilean state, used with
attribution.

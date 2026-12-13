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
| `aysen_sea.json.zst` | **mixed** (main) | DC (`Bus.network_model = "dc"`, `ldf_voltage_max = 23`) | LinDistFlow, one area per feeding substation behind its boundary transformer `hd_<sub>` | 2 891 buses |
| `ldf/aysen_sea_ldf.json.zst` | all LinDistFlow | LinDistFlow | LinDistFlow | 2 891 buses |
| `dc_equiv/aysen_sea_dc.json` | DC equivalent | DC with losses, `ac_check = "report"` on every block | one equivalent load per feeding substation | 23 buses |

The mixed variant also runs the whole-system AC check of 
(`ac_check = "report"`, `ac_check_lindistflow = "system"`): one AC power
flow of backbone and feeders together per checked block (see
[AC validation](#ac-validation-what-is-and-is-not-checked)).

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
The mixed and all-LinDistFlow planning files are larger than 1 MiB, so
they are committed zstd-compressed (`*.json.zst`, level 19; the
committed-JSON rule of docs/input-data.md, "Compressed JSON files").
`gridrecon2gtopt build` writes a plain `<name>.json`; before committing
a regenerated case run `python3 tools/check_committed_json.py --fix`
(or `zstd -19 --rm <name>.json`).  gtopt and the Python tools read the
`.json.zst` directly; `zstd -dc aysen_sea.json.zst | less` shows it.

The build is reproducible: the same inputs give byte-identical files on
every run (before, the routes between co-located
transformers followed Python's per-process string hash).  The committed
files are the output of that build (`--compress-csv auto`, the default:
`derived/` tables >= 4 KiB as `.csv.zst`), with WGS84 `lat` / `lon` on
the buses for the GUI map view.
Within a case, `--set model_options.ldf_ac_check=slp` turns the AC
report into the sequential-LP correction of LinDistFlow.

## How to run

```bash
cd cases/aysen_sea
gtopt aysen_sea.json.zst --output-directory results --write-out all
cd ldf && gtopt aysen_sea_ldf.json.zst --output-directory results --write-out all
cd ../dc_equiv && gtopt aysen_sea_dc.json --output-directory results --write-out all
gridrecon2gtopt validate --case-dir . --results results --energy \
    --substations Tehuelche Divisadero Baguales Aysen Chacabuco
```

The mixed run includes the whole-system AC check on the three selected
blocks (about 2 s after the LP); `--set model_options.ac_check_blocks=all`
checks every block (5 s), `--set
model_options.ac_check_voltage_control=false` gives the reference
without unit voltage control, and `--set
model_options.ac_check_validator=opf --set
model_options.ac_opf_solver=ipopt` solves each checked block as an
AC-OPF instead (Ipopt plugin, `setup_sandbox.sh --with-ipopt`).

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
| Losses, AC check [GWh] | 19.85 losses + auxiliaries (10.95 %); losses 9.8 % | whole system: 11.35 (6.7 %); feeders alone 3.35 | 17.54 (10.3 %) | 7.35 backbone only |
| AC voltage band [p.u.] | — | 0.797 – 1.102 (whole system) | 0.801 – 1.077 | 0.853 – 1.038 (backbone) |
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
  model does not have.  The LP's own losses (5.3 %) are below the AC
  losses: the piecewise loss model of the long 33 kV lines at 0.8 –
  0.9 p.u. underestimates them.  The AC checks give 6.7 % with the
  units holding their voltage set points (whole system, mixed) and
  10.3 % with the units at the LP's reactive dispatch (all
  LinDistFlow), around the 9.8 % distribution losses Edelaysén reports;
  how much the units hold the voltage up decides the losses.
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
| AC check | whole system, units at their set points: 22/22 blocks, 0.80 – 1.10; each feeder area from its substation at 1 p.u. (`ldf_ac_check`): 22/22, 0.912 – 1.076 | whole system, units at their LP Q: 22/22 blocks, 0.80 – 1.08, slack Q beyond its range in 11 blocks | backbone, units at their set points: 22/22 blocks, 0.85 – 1.04 (without voltage control 21/22, 0.72 – 1.07) |
| LP size | 1.42 M columns, 0.95 M rows | 1.42 M columns, 0.95 M rows | 11 k columns, 3 k rows |

In the all-LinDistFlow variant the backbone voltage band (0.90 – 1.10)
is an LP constraint, yet it never binds, so the dispatch equals the
mixed one; its AC check shows why the band is not enough: LinDistFlow
neglects the series-loss term, which at the far ends of the 33 kV lines
(Chacabuco, El Gato) is worth 0.1 – 0.2 p.u.  Without unit voltage
control the El Gato end of the 133 km radial line falls to 0.72 p.u. in
the DC-equivalent check and has no AC solution in 8 of the 22 blocks of
the whole-system check; with the plants holding 1.03 p.u. (assumption 7)
it stays at 0.85 – 1.00 p.u.

## AC validation: what is and is not checked

- **mixed** (`ac_check`, `ac_check_lindistflow = "system"`,
  ): one AC power flow of the whole system per block —
  backbone and feeders together (the 2 855 buses of the slack's
  island), the slack at Tehuelche
  (`reference_theta`).  The DC zone takes its injections from the LP
  dispatch, a feeder bus its P and Q from the LP's LinDistFlow balances,
  the boundary transformers `hd_<sub>` their solved taps; Newton starts
  from the LP's LinDistFlow magnitudes.  The plants with `vset` are PV
  buses when dispatched (`ac_check_pv_dispatched`), with PV → PQ
  switching at their reactive limits.  Default: the three selected
  blocks (net peak b21, solar peak b1, night b22); `--set
  model_options.ac_check_blocks=all` checks every block.
  `ldf_ac_check` still checks each feeder area from its substation at
  1 p.u.
- **all LinDistFlow** (`ldf_ac_check`): one AC power flow of the whole
  system (2 891 buses, every line) per block, the units at their LP Q.
- **DC equivalent** (`ac_check = "report"`, `ac_check_blocks = "all"`):
  the backbone with the feeders as loads, one island, every block, the
  same unit voltage control as the mixed check.

**Whole-system AC check of the mixed model, every block** (HiGHS LP;
`ac_check_blocks = all`; LP losses as the AC check reports them, MW in
the block; El Gato = the 33 kV bus, feeder 829 end = `tx4501572410`, the
lowest voltage of the system; "released" = PV units held at a Q limit):

| Block | Conv. | V min – max [p.u.] | Slack Q [MVAr] | AC / LP losses [MW] | El Gato [p.u.] | 829 end [p.u.] | Released | El Gato without PV [p.u.] |
|------:|:-----:|-------------------:|---------------:|--------------------:|---------------:|---------------:|----------|--------------------------:|
| 1 (solar peak) | yes | 0.816 – 1.039 | 5.88 | 1.49 / 1.25 | 0.868 | 0.816 | Mañihuales qmax | no solution |
| 3 | yes | 0.809 – 1.101 | 8.76 | 1.50 / 1.35 | 0.860 | 0.809 | Mañihuales qmax; slack above qmax | no solution |
| 6 | yes | 0.811 – 1.101 | 9.23 | 1.60 / 1.38 | 0.861 | 0.811 | Mañihuales qmax; slack above qmax | no solution |
| 9 | yes | 0.853 – 1.102 | 8.29 | 1.38 / 1.25 | 0.904 | 0.853 | Mañihuales qmax, San Víctor qmin | 0.776 |
| 12 | yes | 0.854 – 1.030 | 4.47 | 0.98 / 0.74 | 0.904 | 0.854 | Mañihuales qmax | 0.765 |
| 15 | yes | 0.852 – 1.059 | — | 1.33 / 0.98 | 0.902 | 0.852 | Mañihuales qmax, San Víctor qmin | 0.828 |
| 18 | yes | 0.882 – 1.045 | 6.12 | 0.95 / 0.61 | 0.933 | 0.882 | Mañihuales qmax | 0.834 |
| 20 | yes | 0.872 – 1.030 | 4.24 | 0.67 / 0.46 | 0.921 | 0.872 | slack above qmax | 0.844 |
| 21 (net peak) | yes | 0.797 – 1.072 | 6.72 | 2.16 / 1.84 | 0.851 | 0.797 | Mañihuales and San Víctor qmax | no solution |
| 22 (night) | yes | 0.912 – 1.032 | — | 0.47 / 0.04 | 1.003 | 0.954 | — | 0.994 |
| all 22 | 22/22 | 0.797 – 1.102 | 4.2 – 9.9 | 11.35 / 8.97 GWh | 0.851 – 1.003 | 0.797 – 0.954 | 21 blocks | 14/22 solved, 0.747 – 0.994 |

Every block converges once the PV units that cannot hold their bus are
released at a Q limit: Mañihuales (end of the resistive Villa Ortega –
Mañihuales line, 43.6 + j12.2 Ω on the 23 kV base) in 19 blocks, San
Víctor in 9.  With both magnitudes fixed, such a line delivers at most
V₁V₂/|Z| − V₂²R/|Z|² whatever reactive power the units inject (about
0.5 MW for Baguales – Villa Ortega at 1.03 p.u.), so before the release
(`ac_check_q_limits_retry`, on in this mode) Newton found no solution
in 19 of the 22 blocks.  The Tehuelche slack needs more reactive power
than its units' ±8.8 MVAr in 13 blocks; in blocks 15, 17 and 22 the
Tehuelche units are not dispatched, so the slack bus is held at its
`reference_voltage` (1 p.u.) and its Q is not reported (—).  Without voltage control
(`--set model_options.ac_check_voltage_control=false`: every unit PQ at
Q = 0 in the DC zone) the feeders' reactive demand comes from Tehuelche
over the 33 kV lines and 8 blocks (b1 – b7, b21) have no AC solution
(Newton collapses below 0.7 p.u.); the 14 that solve have El Gato at
0.75 – 0.99 p.u.  The voltage band 0.90 – 1.10 is breached at the far
ends of feeders 829 and 804 in every block: the published backbone
impedances and the assumed feeder conductors are the weak points named
under [Validation](#validation), not the AC check.

**AC-OPF (Ipopt) on the selected blocks** (`ac_check_validator = opf`,
`ac_opf_solver = ipopt`, 21 s per block): all three blocks solve with
every bus inside its band, which the power flow at the LP dispatch
does not achieve: the OPF re-dispatches reactive power (the wind, solar
and embedded units absorb at their lower limits, Mañihuales and San
Víctor supply at their upper ones) and raises voltages up to the
1.10 p.u. limit (Mañihuales in b21).  The end of feeder 829 sits at its 0.925 p.u. limit in b1 and
b21, El Gato at 0.98 p.u.  AC losses: b1 1.37 MW, b21 3.42 MW, b22
0.37 MW (power flow 1.49 / 2.16 / 0.47 MW, LP 1.25 / 1.84 / 0.04 MW):
holding the far ends up at the net peak costs losses.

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
   commitment.  **Voltage set points** (AC checks only; the LP has no
   backbone voltages): the transmission-connected hydro and diesel
   plants — Tehuelche (both), Lago Atravesado, Aysén hydro and diesel,
   Chacabuco, San Víctor and Mañihuales — hold 1.03 p.u. at their bus
   (`Generator.vset`) when dispatched, within ±0.5 × pmax; no set point
   is published, 1.03 p.u. is a usual value for a radial 23 / 33 kV
   system fed from its plants.  Wind (Alto Baguales), solar (El Blanco)
   and the embedded plants (Monreal, Puerto Ibáñez) are PQ units.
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
and per-segment tables the build wrote (no customer-level data;
`transformers.csv.zst` and `segments.csv.zst` are zstd-compressed, see
[docs/input-data.md](../../docs/input-data.md#compressed-csv-files)).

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

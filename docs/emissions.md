# Emissions and marginal emissions

GTOpt computes the emissions of the system inside the optimization model
— **CO₂ and other greenhouse gases (global pollutants) as well as local
pollutants such as NOₓ, SO₂ or particulate matter** — and can price or
cap them. After the solve it attributes **marginal emissions** to every
bus and hour: how many tonnes one extra MWh of demand at that bus and
time would cause, and from that the emission impact of storage.

## In the model

Emissions are modelled with four elements:

| Element | Role |
|---|---|
| `Emission` | Registry of pollutants: `co2`, `ch4`, `n2o`, `nox`, `so2`, `pm10`, … |
| `EmissionSource` | Links a generator to a zone and a pollutant, with its combustion `rate` and optional `upstream_rate` (well-to-tank) in t/MWh, or `fuel_rate` / `upstream_fuel_rate` in t per fuel unit applied to the fuel burn. Can also be derived from `Fuel.emission_factors[]` × heat rate (piecewise and per-block heat rates and the committed no-load burn `Commitment.noload_fuel` included) |
| `EmissionZone` | Scope of a balance: **system-wide or regional**. Lists the pollutants it covers with a `weight`, and optionally a `cap` (hard, or soft with `cap_cost`) and a per-tonne `price`. `buses` restricts the fuel-derived sources to generators on those buses |
| `Generator.emission_captures[]` | Capture (CCS) per pollutant, with capture rate and cost |

**Global and local pollutants.** A zone covering the whole system with
CO₂, CH₄ and N₂O weighted by their GWP-100 (1, 27.9, 273) accounts for
**greenhouse gases in tCO₂-equivalent**; its `price` is a carbon tax and
its `cap` a carbon budget. **Local pollutants** use their own zones with
the buses or plants of an airshed or region — e.g. a NOₓ or SO₂ cap for
a saturated zone, or a per-tonne price reflecting local damage — and are
accounted in tonnes of that pollutant (weight 1). Both kinds can be
active at the same time, and a generator can feed several zones.

| What you get | Where |
|---|---|
| Emissions per source, pollutant and block | `EmissionSource/emissions_sol`, `combustion_sol` |
| **Endogenous price of a cap** (carbon price or local-pollutant shadow price) | dual of the zone cap row |
| Cost of emissions in the objective | zone `price` × emissions; capture costs |
| Cap-and-trade | `AllowancePool`: allowance pools coupled to emission zones |
| Minimum-emission dispatch | `--set model_options.objective_mode=emissions`: minimizes emissions instead of cost; the storage duals (`Reservoir/water_value_dual`, `Battery/energy_dual`) then give the **carbon opportunity cost** of stored water and energy (`gtopt_emission_dual`, below) |
| Multi-stage (annual) cap | `EmissionZone.cap_window`: cumulative-emissions state, SDDP cuts on it |

**Imports.** Interconnector import proxies (e.g. the SEM `GB Single Gen
Bid` / `France Bid` units on the `BETTA` / `France` buses) burn fuel in
the model but their CO₂ is emitted outside the market.  Scope the
market zone to the home buses (`"buses": ["SEM"]`) and add a twin zone
with no cap or price scoped to the import buses: the market total then
excludes imports while their tonnes stay visible in the twin's sources.
`plexos2gtopt --emission-import-buses BETTA,France` does this
automatically (`<zone>_imports`).

Example of a system CO₂-eq zone with a carbon tax plus a regional NOₓ
cap:

```json
"emission_array": [
  {"uid": 1, "name": "co2"}, {"uid": 2, "name": "ch4"},
  {"uid": 3, "name": "n2o"}, {"uid": 4, "name": "nox"}
],
"emission_zone_array": [
  {"uid": 1, "name": "ghg",
   "emissions": [{"emission": "co2", "weight": 1.0},
                 {"emission": "ch4", "weight": 27.9},
                 {"emission": "n2o", "weight": 273.0}],
   "price": 50.0},
  {"uid": 2, "name": "nox_north",
   "emissions": [{"emission": "nox", "weight": 1.0}],
   "cap": 120.0, "cap_cost": 20000.0}
],
"emission_source_array": [
  {"uid": 1, "generator": "coal1", "zone": "ghg", "emission": "co2", "rate": 0.95},
  {"uid": 2, "generator": "coal1", "zone": "nox_north", "emission": "nox", "rate": 0.0021}
]
```

**Heat-rate plausibility check.**  The converters' emission pass
(`--emissions`, `gtopt_shared.emissions.apply_emission_defaults`) warns
about every generator whose thermal heat rate `heat_rate x heat_content`
falls outside 3.6-50 GJ/MWh (100 % to 7.2 % efficiency; biomass
cogeneration charges the steam fuel to the MWh and reaches ~40) and lists it
under `implausible_heat_rates` in the emissions report.  The value is
kept: a units error in the source data has no defensible correction,
and the fuel emissions scale with it.  Inline scalar and list heat
rates are checked; file schedules and piecewise segments are not.

## Multi-stage caps (`cap_window`)

A zone `cap` is a budget per stage by default.  With `cap_window` it is
a budget per **window** of stages — `"annual"`, `"monthly"`,
`"horizon"` or an integer stage count — so emissions can move between
the stages of a window:

```json
{"uid": 1, "name": "co2_budget", "emission": "co2",
 "cap": 50000000.0, "cap_window": "annual"}
```

The zone then carries the running total of the window's emissions,
`EmissionZone/cumulative_sol` [t] per block (`efin_sol` at each stage
end), which restarts at 0 at the first stage of every window; the cap
row (`EmissionZone/cap_dual`, the carbon price of the budget) is at the
window's last stage, soft with `cap_cost`.  The running total is a
stock on the common storage base (`StorageLP`, as the `AllowancePool`
bank), so under SDDP an annual budget spanning several phases gets
Benders cuts on the remaining budget, like a reservoir.  Years and months follow the stage
`month` when every stage has one, else the stage durations (8760 h per
year).  For cap-and-trade with banking across windows use an
`AllowancePool` instead (the two are exclusive on one zone).

## Social costs

The converters (`plp2gtopt`, `plexos2gtopt`) can price emissions at
**social values** instead of leaving the zone unpriced (cost mode) or
at a constant 35 USD/tCO₂e (`--only-emissions`).  The three options are
independent, all off by default, and apply in cost **and** emissions
mode; the tables and sources are in
`scripts/gtopt_shared/data/social_costs/chile.json`.

| Option | Values | Effect |
|---|---|---|
| `--carbon-price-schedule` | `off` (default), `constant`, `psc-cl` | Price of the `global_ghg` zone: unchanged; `--carbon-price` (35 USD/tCO₂e) in every stage; or, per stage, the official Chilean social price of carbon of the stage's calendar year |
| `--pollutant-prices` | `gwp100` (default), `epa2023-ratio` | One tCO₂e price on the GWP-100 basket (the SNI method), or one zone per gas with CH₄ and N₂O at the carbon price × the US EPA SC-gas / SC-CO₂ ratio of the year |
| `--local-pollutants` | `off` (default), `green-tax` | MP, NOₓ and SO₂ of every fuel unit priced at the green-tax rate of its commune |
| `--price-start-year YEAR` | — | Calendar year of the first stage (needed by `psc-cl` and `green-tax`) |
| `--commune-map CSV` | — | `generator,commune` map of `green-tax` (`tools/build_commune_map.py` builds it from the CEN Infotécnica plant list) |
| `--social-costs-file PATH` | bundled Chile file | Other tables, same schema |

A stage's calendar year follows the stage `month` (a new year starts
when the month goes back), else the stage durations (8760 h per year),
counted from `--price-start-year`.  `tools/run_emissions_lt.py social`
writes the same variants from an already converted case.

### Carbon: the Chilean social price of carbon

The *precio social del carbono* (PSC) of the Ministerio de Desarrollo
Social y Familia (Sistema Nacional de Inversiones, SNI) is the official
carbon value for public-investment appraisal in Chile.  The SNI
*Precios Sociales Vigentes 2025* sets it at **70,540 CLP/tCO₂e =
71.1 USD/tCO₂e for 2025** (dollar of 30 Dec 2024) and adopts the linear
path of CEPAL (2024), Cuadro 23: `PSC(year) = 7.72 · (year − 2019) +
24.778` USD/tCO₂e in real terms, from 32.5 (2020) to 264.2 (2050).
`psc-cl` uses the table below; years before 2020 take the 2020 value and
years after 2050 the 2050 value.  The SNI applies the PSC per tCO₂e,
so CH₄ and N₂O enter through their GWP-100 weights (`gwp100`); no
Chilean social cost of CH₄ or N₂O exists.

| Year | USD/tCO₂e | Year | USD/tCO₂e | Year | USD/tCO₂e |
|---:|---:|---:|---:|---:|---:|
| 2020 | 32.5 | 2031 | 117.4 | 2042 | 202.4 |
| 2021 | 40.2 | 2032 | 125.2 | 2043 | 210.1 |
| 2022 | 47.9 | 2033 | 132.9 | 2044 | 217.8 |
| 2023 | 55.7 | 2034 | 140.6 | 2045 | 225.5 |
| 2024 | 63.4 | 2035 | 148.3 | 2046 | 233.3 |
| 2025 | 71.1 | 2036 | 156.0 | 2047 | 241.0 |
| 2026 | 78.8 | 2037 | 163.8 | 2048 | 248.7 |
| 2027 | 86.6 | 2038 | 171.5 | 2049 | 256.4 |
| 2028 | 94.3 | 2039 | 179.2 | 2050 | 264.2 |
| 2029 | 102.0 | 2040 | 186.9 | | |
| 2030 | 109.7 | 2041 | 194.7 | | |

The constant 35 USD/tCO₂e of `--only-emissions` (`--carbon-price`) stays
the default and is what `--carbon-price-schedule constant` applies.

### CH₄ and N₂O: US EPA ratios (`epa2023-ratio`)

As an alternative to GWP-100, each gas gets the carbon price times its
social-cost ratio to CO₂ from US EPA (2023), Table ES.1 (2020 USD per
tonne, near-term discount rate 2.0 %), interpolated linearly between
the decades and flat outside 2020–2080.  `global_ghg` keeps the
emissions for reporting with price 0; the zones `ghg_social_co2`,
`ghg_social_ch4` and `ghg_social_n2o` carry the prices and
`ghg_social_co2` is the reference zone of the emissions objective.

| Year | SC-CO₂ | SC-CH₄ | SC-N₂O | CH₄ / CO₂ | N₂O / CO₂ |
|---:|---:|---:|---:|---:|---:|
| 2020 | 190 | 1,600 | 54,000 | 8.4 | 284 |
| 2030 | 230 | 2,400 | 66,000 | 10.4 | 287 |
| 2040 | 270 | 3,300 | 79,000 | 12.2 | 293 |
| 2050 | 310 | 4,200 | 93,000 | 13.5 | 300 |
| 2060 | 350 | 5,100 | 110,000 | 14.6 | 314 |
| 2070 | 380 | 5,900 | 120,000 | 15.5 | 316 |
| 2080 | 410 | 6,800 | 130,000 | 16.6 | 317 |

### Local pollutants: the green tax per commune (`green-tax`)

Chile's green tax on fixed sources (Ley 20.780 art. 8, as amended by
Ley 21.210, 2020; SII Circular N° 49 of 2020, section 2.5) taxes each
tonne of MP, NOₓ and SO₂ emitted in commune *j* at
`0.1 · T_ij`, with `T_ij = CCA_ij · CSCpc_i · Pob_j` [USD/t]:

| Term | Value |
|---|---|
| `CSCpc_i`, social cost of pollution per inhabitant | MP 0.9, SO₂ 0.01, NOₓ 0.025 USD |
| `Pob_j` | Population of the commune in the year, official INE projection (base Censo 2017, communes 2002–2035; nearest year outside) |
| `CCA_ij`, air-quality coefficient | 1.2 if the commune is in a zone declared **saturated** for the pollutant, 1.1 if **latent**, else 1; a zone covering part of a commune covers all of it, saturated prevails |

For example, a commune of 100,000 inhabitants outside any declared zone
gives 9,000 USD/t of MP, 250 USD/t of NOₓ and 100 USD/t of SO₂.  The
law's 5 USD/t CO₂ tax is not used: the PSC prices CO₂.

`green-tax` adds one zone `local_<pollutant>_<commune>` per (pollutant,
commune) with weight 1 and the per-stage rate as `price`, and one
explicit `EmissionSource` per (unit, pollutant): `rate` = heat rate ×
`Fuel.heat_content` × factor for a scalar heat rate, else `fuel_rate` =
`heat_content` × factor on the fuel burn (as the fuel-derived sources).
Units without a commune in the map, or whose fuel has no factor, stay
unpriced and are listed in `social_costs_report.json`.

The declared zones (MMA, `ppda.mma.gob.cl` and the declaring decrees)
are in the data file per pollutant: MP saturated in Tocopilla, Calama,
Andacollo, Concón–Quintero–Puchuncaví (DS 10/2015), the province of
Quillota with Catemu, Panquehue and Llaillay, the Región Metropolitana
(DS 131/1996, DS 67/2014; NO₂ latent, so NOₓ 1.1), the Valle Central of
O'Higgins (DS 7/2009, DS 42/2017), the Valle Central of Curicó
(DS 53/2015), Talca and Maule, the Valle Central of Maule (DS 7/2021;
commune list provisional), Chillán and Chillán Viejo (DS 36/2013),
Los Ángeles (DS 11/2015), Concepción Metropolitano (DS 15/2015),
Temuco and Padre Las Casas, Valdivia (DS 17/2014), Osorno
(DS 27/2012) and Coyhaique (DS 15/2016); MP latent in Huasco
(DS 40/2012); SO₂ latent in Catemu.

Emission factors: EMEP/EEA air pollutant emission inventory guidebook
2023, chapter 1.A.1, Tier 1 factors of 1.A.1.a public electricity and
heat production [g/GJ of fuel input, NCV]; MP = TSP (the tax is on
total particulate matter).  They are uncontrolled averages: units with
abatement under the DS 13/2011 emission standard emit less, so the
local cost is an upper estimate for those units.

| EMEP/EEA Tier 1 group (table) | Fuels | NOₓ | SO₂ | MP (TSP) |
|---|---|---:|---:|---:|
| Hard coal (3-2) | bituminous, sub-bituminous, anthracite, coking coal | 209 | 820 | 11.4 |
| Brown coal (3-3) | lignite | 247 | 1,680 | 11.7 |
| Natural gas (3-4) | natural gas, LNG, LPG | 89 | 0.281 | 0.14 |
| Heavy fuel oil (3-6) | fuel oil, crude oil, petroleum coke | 142 | 495 | 35.4 |
| Gas oil (3-7) | diesel, kerosene, naphtha | 65 | 46.5 | 6.5 |
| Solid biomass (3-8) | biomass | 81 | 10.8 | 172 |
| Biogas (3-9) | biogas | 198 | 10.8 | — |

### Emissions mode with social prices

In `objective_mode = "emissions"` each zone weighs `price_z /
price_ref` per stage, with the reference zone in
`model_options.emission_slack_zone` (set to `global_ghg`, or
`ghg_social_co2` with `epa2023-ratio`, whenever extra zones are added).
The objective is then tonnes of CO₂e plus local pollutants converted to
CO₂e at their relative social price.  A time-varying PSC does not change
how CO₂e is weighted across stages (the reference weight is 1 in every
stage); it changes the relative weight of the local pollutants and,
with `epa2023-ratio`, of CH₄ and N₂O.  The other objective terms stay
in the tCO₂e the converter stamped (converted at `--carbon-price`).

### References

- Ministerio de Desarrollo Social y Familia, Subsecretaría de Evaluación
  Social, *Precios Sociales Vigentes 2025*, Sistema Nacional de
  Inversiones, 2025.
  <https://sni.gob.cl/wp-content/uploads/Precios_Sociales_2025.pdf>
- Pica, Cid, Ferrer, Valdés, Peralta, Contreras, Henríquez,
  *Estimación del precio social del carbono para la evaluación de la
  inversión pública en Chile*, Documentos de Proyectos LC/TS.2024/110,
  CEPAL, 2024.
  <https://www.cepal.org/es/publicaciones/80999-estimacion-precio-social-carbono-la-evaluacion-la-inversion-publica-chile>
- US EPA, *Report on the Social Cost of Greenhouse Gases: Estimates
  Incorporating Recent Scientific Advances*, December 2023.
  <https://www.epa.gov/system/files/documents/2023-12/epa_scghg_2023_report_final.pdf>
- Servicio de Impuestos Internos, Circular N° 49, 20 July 2020
  (impuesto verde, Ley 20.780 art. 8 / Ley 21.210).
  <https://www.sii.cl/normativa_legislacion/circulares/2020/circu49.pdf>
- INE, *Estimaciones y proyecciones de la población de Chile, comunas
  2002–2035* (base Censo 2017).
  <https://www.ine.gob.cl/docs/default-source/proyecciones-de-poblacion/cuadros-estadisticos/base-2017/estimaciones-y-proyecciones-2002-2035-comunas.xlsx>
- Ministerio del Medio Ambiente, planes de prevención y
  descontaminación atmosférica. <https://ppda.mma.gob.cl/>
- EMEP/EEA air pollutant emission inventory guidebook 2023, 1.A.1
  Energy industries.
  <https://www.eea.europa.eu/publications/emep-eea-guidebook-2023/part-b-sectoral-guidance-chapters/1-energy/1-a-combustion/1-a-1-energy-industries-2023>

## Minimum-emission dispatch and the carbon value of storage

With `--set model_options.objective_mode=emissions` the LP minimizes
emissions instead of cost.  The dispatch costs of the generators are
dropped, and so are the money costs of buying or converting a carrier
(`GasSupply.cost`, `CarrierProcess.vcost` of an import or a plant,
`CarrierConverter.ocost`, LNG cargo / spot prices): the fuel emits where
it is burnt, at its `EmissionSource`.  Each zone's tonne is weighted
by its `price` relative to the **reference zone** (`model_options.emission_slack_zone`: the only zone
by default).  All other objective terms — unserved demand, penalties,
start-up costs, storage terminal values, boundary cuts — are read as
tCO₂-eq of that zone; the converters' `--only-emissions` option writes
them in that unit (e.g. 4.286 tCO₂-eq per MWh unserved).  The objective
and **every dual are then in tCO₂-eq**, and the dispatch does not depend
on the carbon price; multiply by the reference zone's `price` for money.
`emission_slack_zone = "none"` keeps the earlier objective (each zone at
its absolute `price`).

In that run the bus balance dual is the LP's own marginal emission
factor of the bus (tCO₂-eq/MWh).  Where renewable energy is curtailed or
spilled at the margin (cells with a negative cost-mode LMP) the next MWh
of load is served by that surplus, so this dual is 0 there.  This is a
property of the emissions LP, not a post-processing rule: tools that
assign emission factors to cost-mode LMPs (`gtopt_marginal_units`)
choose their own treatment of negative-LMP cells by option (default
`walk_up`: the factor of the next / backfill unit; `zero`: 0).

By LP duality the storage duals of that run are the **carbon value of
stored water and energy**: the emissions avoided, now or later, by one
more unit in storage, with cascades, battery cycling and caps included.
`gtopt_emission_dual` runs the emissions solve and writes them:

```bash
gtopt case.json -d out_cost                     # cost run (optional)
gtopt_emission_dual case.json --out em_dual/ --cost-output out_cost
```

| File | Value | Unit |
|---|---|---|
| `em_dual/Reservoir/emission_value_dual.parquet` | `Reservoir/water_value_dual` of the emissions run | tCO₂-eq/hm³ |
| `em_dual/Battery/emission_value_dual.parquet` | `Battery/energy_dual` of the emissions run | tCO₂-eq/MWh |
| `em_dual/LngTerminal/emission_value_dual.parquet` | `LngTerminal/energy_dual` of the emissions run | tCO₂-eq/m³_LNG |
| `em_dual/GasNode/emission_value_dual.parquet` | `GasNode/balance_dual` of the emissions run | tCO₂-eq/km³ |

Each table has the usual `scenario, stage, block, uid, value` columns
plus `unit`, `objective_mode` and, with `--cost-output`, the cost-mode
dual of the same cell as `cost_value`.  `--emissions-output DIR` reuses
an existing emissions-objective run.

### LNG tank-fed plants

The cost objective only reports the emissions nobody pays for, such as
the LNG flare (CO₂ + 29.8 × CH₄ slip: 1.47134 tCO₂-eq/m³_LNG by
default) and the regasification (vaporizer fuel and terminal fugitive
methane, 0.0022207 tCO₂-eq/m³_LNG by default).  The emissions objective
counts them.  A plant fed from an
`LngTerminal` pays no fuel price, but it emits
`link heat_rate × combustion_co2_factor`.  The default factor is
1.268 tCO₂/m³_LNG, so a 0.3 m³/MWh CCGT emits 0.3804 tCO₂/MWh
([gas.md](elements/gas.md#lng-terminal-lng_terminal_array)).

A `GasTurbine` fed from a `GasNode` likewise emits
`heat_rate × GasNode.combustion_co2_factor` when its generator has no
emission data of its own.  The default 2.113 tCO₂/km³ is IPCC
56.1 tCO₂/TJ, which is on the **net (lower) calorific value**, × the
LHV 37.67 GJ/km³ of the gas (the LNG 22.6 GJ/m³_LNG over 0.6 km³ per
m³_LNG; 1.268 = 0.6 × 2.113).  For a gas quoted on HHV, LHV ≈ 0.9 HHV.
A 0.2 km³/MWh turbine emits 0.4226 tCO₂/MWh.

The own rate of a tank-fed plant is not its **marginal** emission rate.
The extra MWh draws `hr/(1 − α)` m³ from the tank, where α is the
regasifier own use, and that gas had an alternative fate.
`gtopt_marginal_units.lng.tank_fed_rate` gives the consequential rate

```math
e^{\text{cons}} = e^{\text{own}} + \frac{h}{1-\alpha}\,\bigl(e^{\text{regas}} - \lambda\bigr)
```

λ [tCO₂-eq/m³_LNG] is the emission value of one more m³ in the tank.
It is the tank dual of the emissions run (`gtopt_emission_dual`) when
that run operates the tank as the cost run does; otherwise it is the
finite difference of the cost-dispatched emissions in the tank level.
λ takes these values:

- the flare CO₂-eq when the gas would be flared;
- 0 when it would only reduce a purchase;
- the displaced emissions when it would be burnt later;
- for a rerouted cargo, 0 at the national boundary (gtopt's inventory)
  and its combustion abroad, 1.268 tCO₂/m³, at the global boundary.

LNG economics cases (`scripts/gtopt_lng_econ`): CCGT at 0.3 m³/MWh,
coal 0.95 tCO₂/MWh, diesel 0.75 tCO₂/MWh, week stages.  The cost
dispatch gives these LMEFs, as the scipy finite difference of the
accounted emissions (`gtopt_marginal_units/tests/test_lng_lmef.py`):

| Case | Margin | LMEF [tCO₂-eq/MWh] | λ [tCO₂-eq/m³_LNG] |
|---|---|---|---|
| balanced, spot cargo marginal | CCGT on bought LNG | +0.3804 | 0 |
| gas kept for its terminal value | coal (weeks 1, 3) / CCGT (week 2) | +0.95 / +0.3804 | 0 |
| hard take-or-pay, solar curtailed | solar | 0 | +1.268 |
| surplus flared (98 % destruction) | CCGT burning gas otherwise flared | −0.0610 (CO₂ only +0.0132) | +1.4713 |
| surplus flared (91 %, Plant et al. 2022) | same | −0.2989 | +2.2642 |
| surplus rerouted, national boundary | CCGT | +0.3804 | 0 |
| surplus rerouted, global boundary | CCGT | 0 | +1.268 |
| one cargo saved for a diesel week | coal / diesel / coal | +0.95 / +0.75 / +0.95 | −1.232 |

In the flare case the LMEF is negative.  The extra MWh burns
0.3 m³ that would otherwise be flared, and flaring the gas emits more
CO₂-eq than burning it, because of the methane slip.  In the multi-stage
case the margin is intertemporal.  One more MWh of gas now costs one
MWh of diesel later: `tank_fed_rate(0.3804, 0.3, −1.232) = 0.75`.  The
regasifier adds `h/(1 − α)·e_regas` per MWh; with α = 1.5 % burnt at
1.268 tCO₂/m³ that is +0.0058 tCO₂/MWh.  State the boundary
(national / global) with every figure for rerouted gas.

`gtopt_marginal_units` applies this rate to every tank-fed plant
(`LngTerminal.generators`) in the zone and sensitivity attributions.
By default λ comes from the cost run's tank value
`LngTerminal/energy_dual` [USD/m³] and the outlet it matches: −flare
cost → flare CO₂-eq, −reroute cost → 0 or 1.268 tCO₂/m³
(`--lng-reroute-boundary national|global`), a purchase cost → 0, the
cost gap to a unit `m` over `h` → `(e_own − e_m)/h`.  A value that
matches no outlet leaves the plant at its own rate (warning).
`--lng-emission-value DIR` takes λ = −the tank value of an
emissions-objective run instead (`gtopt_emission_dual` output).
`--lng-regas-own-use` and `--lng-regas-rate` give α and `e_regas`.  On
the flare cell the bus LMEF is −0.0610 tCO₂-eq/MWh, not the plant's
+0.3804 tCO₂/MWh.

## Marginal emissions per bus and hour

`gtopt-marginal-units` reads a solved case and identifies, for every bus
and block, the **marginal unit(s)** that set the price, using the LP
duals, line saturation and the network zones (buses connected by
unsaturated lines share the same marginal unit). From that it derives:

- the **marginal emission factor** ε_b per bus and block (tCO₂-eq/MWh),
  i.e. the marginal operating emission rate (MOER) of extra demand there,
  computed from the CO₂-eq rates of the emission sources;
- the **price recipe** of each bus price (which units and lines set it);
- a **merit ladder** of the units just above and below the marginal one,
  for "what if this unit were out" sensitivity;
- optionally, prices with a carbon adder (`--carbon-price`, USD/tCO₂).

```bash
gtopt case.json --set output_directory=out
gtopt-marginal-units --planning case.json --output out \
  --out marginal/ --report marginal/report.md
```

Main outputs, as a Parquet dataset in `--out`:

| File | Contents |
|---|---|
| `bus_emission_intensity_recipe.parquet` | ε_b per bus and block, and the units it comes from |
| `bus_price_recipe.parquet` | Price per bus and block and its marginal units/lines |
| `merit_ladder.parquet` | ±K units around the marginal one (`--merit-ladder-depth`) |

The dataset can be re-read from Python, including recomputing ε_b or the
prices under a different emission or cost catalogue without re-solving:

```python
from gtopt_marginal_units.consumer import MarginalUnitDataset

ds = MarginalUnitDataset("marginal/")
eps = ds.bus_emission_intensity()                 # t/MWh per bus and block
alt = ds.recompute_emission({101: 0.35, 102: 0.0})  # other factors (t/MWh) per unit uid
lmp = ds.bus_lmp_and_emission(carbon_price=50)    # price + carbon adder
```

Use cases: emission factors for hourly carbon accounting (Scope 2
market-based / 24×7 matching), siting of new demand or storage where it
avoids most emissions, and carbon-price sensitivity of nodal prices.

`run_gtopt` runs this on the final output of a run:
`run_gtopt case --postproc all` (or `--market cl`) writes the marginal
units, the emissions per unit / block / stage with the average
intensity, and the marginal emission factor per bus and block to
`<output>/postproc/` (see
[run_gtopt](scripts-guide.md#market-conventions-and-final-analyses---market---postproc)).

Run `gtopt-marginal-units --help` for all options (tolerances, zone mode,
single-bus mode, report size). Zones: `--zone-mode congestion|physical|both`.

Negative bus prices are kept by default and written as they are (they
come from KVL coupling or penalties in soft constraints); the recipe
column `negative_lmp_kind` (`no_marginal` / `storage_marginal`) labels
those cells so they can be filtered. `--clamp-negative-lmp` sets them to
0 instead. This default changed in 1.3.0: up to 1.2.0 the tool always
clamped negative LMPs to 0; pass `--clamp-negative-lmp` to reproduce the
1.2.0 output. The emission
factor of a negative-LMP cell is set by `--neg-lmp-emissions`, separately
from the clamp. With `walk_up` (the default) the normal attribution
applies: a storage marginal walks up to the next (backfill) thermal and
takes its emission factor. With `zero` a negative LMP is read as surplus
(spilled) renewable energy at the margin, so its emission factor is 0
(direct, consequential and effective). The emission recipe then records
`emission_zero_reason = neg_lmp_renewable_spill`.

### Sensitivity LME (`sensitivity`)

The zone rule above is exact only for radial congestion. A binding line
inside a meshed network does not split it, so a bus with a KVL-driven
negative LMP gets the zone unit's rate even though the right value can be
large, small or negative. The third mode, `--neg-lmp-emissions
sensitivity`, computes the participation-factor LME (Ruiz & Rudkevich;
Lindberg, Lesieutre & Roald; PJM). With the binding lines $`K`$ (from
`Line/flow_cost`) and the marginal units $`M`$ (between their bounds, reduced
cost ≈ 0), +1 MWh at bus $`i`$ is served by $`\alpha_i`$, the solution of

```math
\begin{bmatrix} \mathbf 1^\top \\ \mathrm{PTDF}_{K,b(M)} \end{bmatrix}
\alpha_i =
\begin{bmatrix} 1 \\ \mathrm{PTDF}_{K,i} \end{bmatrix},
\qquad
\mathrm{LME}_i = \sum_{m \in M} \alpha_{im} e^{\ast}_m
```

on the whole connected network (binding lines kept as constraints).
$`e^{\ast}_m`$ is the unit's own rate; a storage marginal uses its walk-up rate.
The weights sum to 1 but can be negative, and the LME keeps its sign:
in the three-bus example of the note ($`\mathrm{LMP}_3 = -10`$,
$`\alpha_3 = (+2, -1)`$) $`\mathrm{LME}_3 = +1.6`$ t/MWh with coal at bus 1
and gas at bus 2, and $`-1.0`$ t/MWh with biomass and coal. The check
$`\sum_m \alpha_{im} c^{\ast}_m = \mathrm{LMP}_i`$ (bus dual, tolerance
`max(tol_price, tol_price·|LMP|)`) must hold. If it fails, or the system is
inconsistent, ill-conditioned or degenerate with a non-unique LME, the row
keeps the `walk_up` value and records `lme_status = fallback` and
`lme_fallback_reason`. A bus whose dual sits at its demand-fail cost adds a
rationing unit (uid `-bus`, rate 0).

`--lme-method {zone,sensitivity}` (default `zone`) selects the same method
for every bus, not only the negative ones; `--neg-lmp-emissions zero`
still wins on negative cells, and `--clamp-negative-lmp` and rationing
buses keep their rules. New emission-recipe columns: `lme_method`,
`lme_status` (`exact`, `degenerate_unique`, `fallback`),
`lme_fallback_reason` and `lme_t_per_mwh` (signed). When the method is
used, `marginal_weights` holds the signed $`\alpha_i`$ on both the price
and the emission row, and `effective_emission_intensity_t_per_mwh` is the
LME. The PTDF is built once per topology and the solve is cached per
(binding set, marginal set), so the cost is small at moderate sizes; the
method stays opt-in (default `walk_up` / `zone`) while it is validated.
It needs `--write-out sol,dual,rc` output and assumes lossless DC flows
with the line reactances of the case. Background: Ruiz & Rudkevich,
"Analysis of marginal carbon intensities in constrained power networks",
HICSS 2010
([doi:10.1109/HICSS.2010.59](https://doi.org/10.1109/HICSS.2010.59));
Lindberg, Lesieutre & Roald, "Using geographic load shifting to reduce
carbon emissions", Electric Power Systems Research, 2022
([doi:10.1016/j.epsr.2022.108586](https://doi.org/10.1016/j.epsr.2022.108586)).

## Emission impact of storage (marginal-emissions method)

The emission impact of a storage unit can be measured with the
marginal-emissions approach of the Verra draft methodology **CN0157,
*Methodology for Grid-Connected Energy Storage Systems*** (REsurety et
al., public consultation February–April 2025; development archived by
Verra in January 2026) [1]. The operation of the storage in each interval
*i* is valued at the marginal emission rate (MER) of its location:

```math
PE = -\sum_i A_i \, E_i
```

where $A_i$ is the net dispatch of the storage (MWh, positive when
discharging, negative when charging) and $E_i$ the MER at its bus
(tCO₂/MWh). $PE < 0$ means the storage reduces system emissions: it
charges when the marginal unit is clean and discharges when it is
carbon-intensive. Because of round-trip losses, a storage that ignores
emissions can also *increase* them.

The reduction attributable to emission-aware operation compares two
dispatches of the same storage:

$$BE = -\sum_i A^{\text{base}}_i E_i, \qquad ER = BE - PE$$

where $A^{\text{base}}$ is the revenue-maximizing dispatch (carbon price
0). CN0157 additionally applies a discount factor based on forecast
error, which is out of scope here.

All the inputs come from a GTOpt run:

| Term | GTOpt source |
|---|---|
| $E_i$, MER per bus and block | `gtopt-marginal-units` (`bus_emission_intensity_recipe.parquet`, t/MWh). It meets the CN0157 method criteria: any fuel can be marginal, including renewables (MER 0 under curtailment), and transmission constraints are accounted for through the congestion zones |
| $A_i$, storage dispatch | Grid-side discharge minus charge per block: the battery's converter generator and demand, or `Battery/fout_sol` − `Battery/finp_sol` for a standalone battery |
| $A^{\text{base}}_i$ | Run without carbon price (zone `price` 0) |
| Emission-aware dispatch | Run with a carbon price (zone `price` > 0), or with `objective_mode = emissions` for the minimum-emission bound |
| Interval | Block (hourly or sub-hourly, as in the case) |

`gtopt-marginal-units storage-impact` does the whole computation:

```bash
gtopt case_base.json --set output_directory=base   # carbon price 0
gtopt case_co2.json  --set output_directory=co2    # with carbon price
gtopt-marginal-units --planning case_base.json --output base --out mer
gtopt-marginal-units storage-impact \
  --project-output co2 --baseline-output base --mer mer \
  --csv impact.csv --json impact.json
```

It prints, per storage unit, the energy charged and discharged, the
average MER while charging and discharging, and PE, BE and ER in tCO₂-eq
(probability-weighted over scenarios); `--csv` writes the per-block
table. Use the MER of the baseline (or of the actual grid) run: it is the
grid signal the storage responds to.

The same product, summed over a year, gives the **contribution of each
storage unit to the CO₂ reduction of the system**, and comparing cases
with and without the storage gives the system-level effect, including
the reduction of renewable curtailment.

[1] Verra, *CN0157 Methodology for Grid-Connected Energy Storage
Systems*, draft for public consultation, 26 February 2025.
<https://verra.org/methodologies/methodology-for-grid-connected-energy-storage-systems/>

# thermal_fuels_heat — household heat nodes with thermal-use fuels

Synthetic verification case for the thermal-use fuels of the
[design note](../../docs/design/thermal-fuels.md): firewood (leña),
pellets, LPG and kerosene at diesel-level detail, an aggregate
useful-heat demand per region with a TIMES-style elastic curve, and
aggregate end-use devices (`carrier_converter`) competing at least
cost.  The topology is southern-Chile-like; every number is either
sourced in `make_case.py` / the design note or is a stated assumption.
It is not calibrated to a real system.

Regenerate: `python3 make_case.py > thermal_fuels_heat.json`.
Run: `gtopt thermal_fuels_heat.json --solver highs`.

## Model

- 12 monthly stages of 2027, one block per month (duration = hours of
  the month).
- Electric: 3 buses (`b_temuco`, `b_valdivia`, `b_coyhaique`); one line
  Temuco–Valdivia (130 MW); the Aysén bus is isolated.  Loads swing
  ±15 % (winter peak) and are elastic through `fail_segments`
  (5 % at 150 USD/MWh, 5 % at 300 USD/MWh, rest at 1000 USD/MWh).
- Per region (`araucania`, `los_rios`, `aysen`): one `thermal_node`
  `heat_<r>` with a `thermal_demand` (residential space heating,
  degree-day profile, `fail_cost` 500 USD/MWh_th, elastic: P0 =
  70 USD/MWh_th, E = −0.55, 2 down steps over 20 %, 1 up step of 10 %);
  firewood and pellet nodes (priced `firewood_supply` with a monthly
  volume cap), kerosene and LPG nodes (priced retail supply, no cap);
  six devices: wood stove (η 0.50), pellet stove (0.85), kerosene and
  LPG heaters (0.80), an air-source heat pump from the bus (monthly
  COP, Staffell regression, sink 45 °C) and a resistive heater, both
  with a 60 USD/MWh_e distribution charge.

## Hand check: device cost per useful MWh

Fuel price / (η · NCV), in USD/MWh_th:

| Region | wood stove | pellet stove | kerosene heater | LPG heater |
|--------|-----------:|-------------:|----------------:|-----------:|
| araucania | 65.14 | 71.87 | 133.18 | 147.46 |
| los_rios | 59.71 | 74.44 | 134.45 | 148.41 |
| aysen | 75.99 | 82.14 | 145.87 | 161.73 |

Heat pump: (LMP + 60) / COP, COP 2.85–3.88 by month and region.

## Results (HiGHS 1.16.1)

Objective 287 201 305.71 USD (`output/solution.csv`).

Heat price (`ThermalNode/balance_dual`, USD/MWh_th) and the device at
the margin:

| Month | araucania | los_rios | aysen |
|-------|----------:|---------:|------:|
| Jan | 0 (no load) | 0 (no load) | 19.05 heat pump |
| Mar | 29.96 heat pump + up step | 30.24 heat pump + up step | 20.27 heat pump |
| Apr | 65.14 wood stove | 59.71 wood stove | 75.99 wood stove |
| May | 71.87 pellet stove | 59.71 wood stove | 76.84 down step 1 |
| Jun | 110.00 resistive | 59.71 wood stove | 106.93 heat pump on diesel |
| Jul | 133.18 kerosene heater | 64.06 heat pump (firewood exhausted) | 108.85 heat pump on diesel |

- Merit order: heat pump ((LMP + 60) / COP, 19–30 USD/MWh_th on a
  cheap bus) < wood stove < pellet stove < elastic down steps (76.8 and
  94.1 USD/MWh_th) < resistive heater (110) < kerosene heater (133–146)
  < LPG heater (147–162, never dispatched).  Firewood and pellet volume
  caps bind in winter (firewood node duals rise above the supply
  price, e.g. Araucanía firewood 245.36 USD/t in July).
- Kerosene runs only in Araucanía in July (2 080.6 m³ in the year);
  LPG never runs.
- Heat pumps and resistive heaters raise the electric load from
  1.4 MW in January to 69.6 MW in July (368.1 GWh in the year, ≈ 10 %
  of the 3 693.8 GWh of electricity).  The Temuco–Valdivia line binds
  from April to October and the Valdivia price rises from 50 to
  128.7–146.4 USD/MWh: it is then set by the heat value through the
  heat pump (heat price × COP − 60).
- Elastic heat demand: 126.6 GWh_th of net price response (down steps
  in the cold months, the 10 % up step, priced 63.9 USD/MWh_th, whenever
  heat is cheaper than that); no heat `fail`.

Energy balance (`python -m gtopt_energy_balance thermal_fuels_heat.json
--by-node`): max relative |STATDIFF| = 6.5e-9; useful heat served
2 274.3 GWh_th = useful heat from devices (USEFULDIFF 0.015 MWh_th, the
rounding of the CSV values); household final consumption 580 973.8 t of
firewood and pellets, 2 080.6 m³ of kerosene and 368.1 GWh of
electricity.

Goldens: every CSV under `output/` (HiGHS run, compared by the
`e2e_thermal_fuels_heat_*` CTest entries); the pytest
`scripts/gtopt_energy_balance/tests/test_thermal_fuels_heat_case.py`
checks the merit order, the heat-pump winter load and the balance on
them.

# lng_econ_surplus_terminal — LNG long with a terminal value at the replacement price

Group **A price formation** of the LNG economics matrix
([docs/methods/lng-economics.md](../../docs/methods/lng-economics.md)).
Synthetic data with realistic magnitudes (LNG 10 USD/MMBtu = 214 USD/m³, CCGT
0.3 m³/MWh ≈ 6.4 MMBtu/MWh).

## Data

- time: 3 stages, block durations 168, 168, 168 h
- load b1: 300, 600, 300 MW; VOLL 1 000 USD/MWh
- `ccgt` (bus b1): 400 MW, 3.00 USD/MWh
- `coal` (bus b1): 300 MW, 40.00 USD/MWh
- `diesel` (bus b1): 300 MW, 200.00 USD/MWh
- `solar` (bus b1): 100 MW, 0.00 USD/MWh
- LNG terminal `gnl`: emax 60 000 m³; eini 50 000 m³; delivery [0, 0, 0] m³
  (arrival); surplus_mode hard; efin 50 000 m³ at 214.0 USD/m³; links ccgt 0.3
  m³/MWh

## Hand solution

Same tank (50 000 m³), now with a terminal value: ``efin`` 50 000 m³
soft at ``efin_cost`` 214 USD/m³ (each m³ below the start level must be
replaced at the cargo price).  The gas is now worth 214 USD/m³, so the
CCGT costs 67.2 USD/MWh: above coal (40), below diesel (200).

* weeks 1, 3: coal 200 MW, CCGT 0, LMP 40 USD/MWh (gas **kept**);
* week 2: coal 300, CCGT 200 MW, LMP 67.2 USD/MWh = VOM + HR × price;
* tank value 214 USD/m³ every week; shortfall 10 080 m³ priced
  2 157 120 USD;
* objective 1 344 000 · 2 + 2 016 000 + 100 800 + 2 157 120 =
  6 961 920 USD.

**Which terminal value.**  The historical cargo price is the wrong
anchor: the literature values the stock at its forward / replacement
cost or its net-back (or carries it with boundary cuts or a decreasing
piecewise value).  Variants:

* ``_forward8`` — forward 8 USD/MMBtu = 171.2 USD/m³: CCGT 3 + 0.3 ·
  171.2 = 54.36 USD/MWh, still above coal: same dispatch, week-2 LMP
  54.36 USD/MWh (not 67.2), tank value 171.2 USD/m³, objective
  6 530 496 USD.  The price follows the forward, not the sunk cargo.
* ``_forward5`` — forward 5 USD/MMBtu = 107 USD/m³, below the
  coal-parity value (40 − 3) / 0.3 = 123.33 USD/m³ = 5.76 USD/MMBtu:
  the CCGT (35.1 USD/MWh) now runs before coal every week (200, 400,
  200 MW), LMP 35.1 / 40 / 35.1 USD/MWh, tank value 107 USD/m³,
  objective 5 389 440 USD.  The merit order flips at the forward
  coal-parity price.

## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)

Objective 6 961 920.00 USD.

| block | h | LMP b1 [USD/MWh] | ccgt [MW] | coal [MW] | diesel [MW] | solar [MW] | gnl vol [m³] | gnl value [USD/m³] |
|---|---|---|---|---|---|---|---|---|
| 1 | 168 | 40.0000 | 0.000 | 200.000 | 0.000 | 100.000 | 50 000.0 | 214.0000 |
| 2 | 168 | 67.2000 | 200.000 | 300.000 | 0.000 | 100.000 | 39 920.0 | 214.0000 |
| 3 | 168 | 40.0000 | 0.000 | 200.000 | 0.000 | 100.000 | 39 920.0 | 214.0000 |

- `gnl` chain: power revenue 2 257 920.00 USD + gas sales 0.00 USD + resale
  net-back 0.00 USD − VOM 100 800.00 USD − flare 0.00 USD − cargo 0.00 USD =
  rent 2 157 120.00 USD

Plausibility (`gtopt_lng_econ.checks`): all rules hold; LMP floor 0.0000
USD/MWh.

## Marginal price and marginal emissions

LMEF = accounted emissions of one more MWh at the bus (finite difference of the
scipy cost dispatch, emissions not priced, the optimum nearest the base one);
the dual rule is what `gtopt_marginal_units` computes from the LMPs, the
dispatch and the tank value (`python -m gtopt_lng_econ marginal --cell <name>
--outdir output` on a gtopt run; — = no marginal unit or a tank value that
matches no outlet).  λ = emissions of one more m³ of LNG in the tank at the
stage's first block.  Factors: combustion 1.268 tCO2/m³, flare 1.47134 tCO2e/m³
(98 %; 91 %: 2.26423), regas 0.00222 tCO2e/m³ (fugitive methane), coal 0.95 and
diesel 0.75 tCO2/MWh, GWP100 29.8.

| block | bus | LMP [USD/MWh] | marginal unit | LMEF [tCO2e/MWh] | LMEF dual rule [tCO2e/MWh] | λ gnl [tCO2e/m³] |
|---|---|---|---|---|---|---|
| 1 | b1 | 40.0000 | coal | +0.9500 | +0.9500 | +0.0000 |
| 2 | b1 | 67.2000 | ccgt | +0.3811 | +0.3811 | +0.0000 |
| 3 | b1 | 40.0000 | coal | +0.9500 | +0.9500 | +0.0000 |

- b1: one more MWh comes from `coal` and emits +0.9500 tCO2e/MWh: `coal`'s rate
  (block 1 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.3811 tCO2e/MWh: the tank-fed
  CCGT's own combustion + regas, its gas replaces a purchase, stays in stock or
  leaves the system (block 2 and alike).
- stage 1, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.
- stage 2, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.
- stage 3, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.

## Files and run

- `lng_econ_surplus_terminal.json`: monolithic (e2e input).
- `lng_econ_surplus_terminal_sddp.json`: SDDP, one phase per stage.
- `lng_econ_surplus_terminal_forward8.json`: variant `forward8`.
- `lng_econ_surplus_terminal_forward5.json`: variant `forward5`.

```bash
ulimit -c unlimited
gtopt lng_econ_surplus_terminal.json --solver highs
python -m gtopt_lng_econ check lng_econ_surplus_terminal output
```

The JSON files and this README are generated by `python -m gtopt_lng_econ write
cases/`.

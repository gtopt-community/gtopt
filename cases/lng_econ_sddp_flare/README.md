# lng_econ_sddp_flare — SDDP, flare: flared in the week before each ship

Group **S SDDP multi-stage** of the LNG economics matrix
([docs/methods/lng-economics.md](../../docs/methods/lng-economics.md)).
Synthetic data with realistic magnitudes (LNG 10 USD/MMBtu = 214 USD/m³, CCGT
0.3 m³/MWh ≈ 6.4 MMBtu/MWh).

## Data

- time: 6 stages, block durations 168, 168, 168, 168, 168, 168 h
- load b1: 300, 300, 300, 300, 300, 300 MW; VOLL 1 000 USD/MWh
- `ccgt` (bus b1): 400 MW, 3.00 USD/MWh
- `coal` (bus b1): 300 MW, 40.00 USD/MWh
- `solar` (bus b1): 150 MW, 0.00 USD/MWh
- LNG terminal `gnl`: emax 40 000 m³; eini 35 000 m³; delivery [0, 0, 25000, 0,
  25000, 0] m³ (arrival); surplus_mode flare; delivery_cost 214.00 USD/m³;
  boil-off 0.365 p.u./year; links ccgt 0.3 m³/MWh

## Hand solution

Six weekly phases, two ships of 25 000 m³ (weeks 3 and 5) into a
40 000 m³ tank that starts at 35 000 m³; boil-off 0.1 %/day.  Load
300 MW, solar 150 MW, CCGT 400 MW (net load 150 MW = 7 560 m³/week).
Before each ship the tank must be at 15 000 m³: weeks 1–2 must remove
4 880 m³ more than the net load burns, weeks 3–4 9 880 m³ more.

``flare``: flaring (1.1 USD/m³) beats burning against solar.  The
boil-off is handled at the same 1.1 USD/m³ (``boil_off_handling_cost``
default), so letting a m³ boil off or flaring it costs the same: the
flare timing before each ship is **degenerate** (the reference flares
84.10 m³/h in week 2; the free-BOG LP flared 26.46 and 56.84 m³/h in
the week before each ship).  Unique: tank values −1.1 USD/m³ before
the ships, LMP 3 − 0.33 = 2.67 USD/MWh, ≈ 3 after; objective
11 170 200.48 USD.

## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)

Objective 11 170 200.48 USD.

| block | h | LMP b1 [USD/MWh] | ccgt [MW] | coal [MW] | solar [MW] | gnl vol [m³] | gnl value [USD/m³] | gnl flare [m³/h] |
|---|---|---|---|---|---|---|---|---|
| 1 | 168 | 2.6700 | 150.000 | 0.000 | 150.000 | 27 195.0 | -1.1000 | 0.0000 |
| 2 | 168 | 2.6700 | 150.000 | 0.000 | 150.000 | 5 316.2 | -1.1000 | 84.0975 |
| 3 | 168 | 2.6700 | 150.000 | 0.000 | 150.000 | 22 719.0 | -1.1000 | 0.0000 |
| 4 | 168 | 2.6700 | 150.000 | 0.000 | 150.000 | 15 000.0 | -1.1000 | 0.0000 |
| 5 | 168 | 2.9977 | 150.000 | 0.000 | 150.000 | 32 335.0 | -0.0077 | 0.0000 |
| 6 | 168 | 3.0000 | 150.000 | 0.000 | 150.000 | 24 548.7 | 0.0000 | 0.0000 |

- `gnl` room dual per stage: —, —, 0.0000, —, -1.0847, — USD/m³
- `gnl` chain: power revenue 420 277.79 USD + gas sales 0.00 USD + resale
  net-back 0.00 USD − VOM 453 600.00 USD − flare 15 541.23 USD − cargo 10 700
  000.00 USD = rent -10 748 863.44 USD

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

| block | bus | LMP [USD/MWh] | marginal unit | LMEF [tCO2e/MWh] | LMEF dual rule [tCO2e/MWh] | LMEF flare 91 % [tCO2e/MWh] | λ gnl [tCO2e/m³] |
|---|---|---|---|---|---|---|---|
| 1 | b1 | 2.6700 | ccgt | -0.0579 | -0.0610 | -0.2941 | +1.4736 |
| 2 | b1 | 2.6700 | ccgt | -0.0610 | -0.0610 | -0.2989 | +1.4736 |
| 3 | b1 | 2.6700 | ccgt | -0.0641 | -0.0610 | -0.3037 | +1.4736 |
| 4 | b1 | 2.6700 | ccgt | -0.0673 | -0.0610 | -0.3085 | +1.4736 |
| 5 | b1 | 2.9977 | ccgt | +0.3811 | — | +0.3811 | +0.0000 |
| 6 | b1 | 3.0000 | ccgt | +0.3811 | +0.3811 | +0.3811 | +0.0000 |

- b1: one more MWh comes from `ccgt` and emits -0.0579 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 1 and alike).
- b1: one more MWh comes from `ccgt` and emits -0.0610 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 2 and alike).
- b1: one more MWh comes from `ccgt` and emits -0.0641 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 3 and alike).
- b1: one more MWh comes from `ccgt` and emits -0.0673 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 4 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.3811 tCO2e/MWh: the tank-fed
  CCGT's own combustion + regas, its gas replaces a purchase, stays in stock or
  leaves the system (block 5 and alike).
- stage 1, `gnl`: one more m³ is flared (98 % destruction).
- stage 2, `gnl`: one more m³ is flared (98 % destruction).
- stage 3, `gnl`: one more m³ is flared (98 % destruction).
- stage 4, `gnl`: one more m³ is flared (98 % destruction).
- stage 5, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.
- stage 6, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.

## Files and run

- `lng_econ_sddp_flare.json`: monolithic (e2e input).
- `lng_econ_sddp_flare_sddp.json`: SDDP, one phase per stage.
- `lng_econ_sddp_flare_stoch_sddp.json`: SDDP, 2 equiprobable scenes (solar
  availability), forward/backward behaviour only.

```bash
ulimit -c unlimited
gtopt lng_econ_sddp_flare.json --solver highs
python -m gtopt_lng_econ check lng_econ_sddp_flare output
```

The JSON files and this README are generated by `python -m gtopt_lng_econ write
cases/`.

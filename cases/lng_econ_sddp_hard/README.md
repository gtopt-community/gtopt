# lng_econ_sddp_hard — SDDP, hard: gas use rises before each ship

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
  25000, 0] m³ (arrival); surplus_mode hard; delivery_cost 214.00 USD/m³;
  boil-off 0.365 p.u./year; links ccgt 0.3 m³/MWh

## Hand solution

Six weekly phases, two ships of 25 000 m³ (weeks 3 and 5) into a
40 000 m³ tank that starts at 35 000 m³; boil-off 0.1 %/day.  Load
300 MW, solar 150 MW, CCGT 400 MW (net load 150 MW = 7 560 m³/week).
Before each ship the tank must be at 15 000 m³: weeks 1–2 must remove
4 880 m³ more than the net load burns, weeks 3–4 9 880 m³ more.

``hard``: the extra gas is burnt, displacing solar: CCGT 150, 238.19,
189.74, 300, 150, 150 MW — **the burn rises before each arrival**
(boil-off pushes it to the last week before the ship).  Tank values
−9.94, −10, −10, −10.06 USD/m³ before the ships, ≈ 0 after; LMP within
±0.019 USD/MWh of 0 in weeks 1–4 (boil-off), ≈ 3 in weeks 5–6;
objective 11 294 865.53 USD (BOG handled at 1.1 USD/m³: +1 192.44 USD,
same trajectory).  SDDP must learn the negative tank value through
the cuts on the tank state: the week-2 cut slope ≈ −10 USD/m³.

## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)

Objective 11 294 865.53 USD.

| block | h | LMP b1 [USD/MWh] | ccgt [MW] | coal [MW] | solar [MW] | gnl vol [m³] | gnl value [USD/m³] |
|---|---|---|---|---|---|---|---|
| 1 | 168 | 0.0187 | 150.000 | 0.000 | 150.000 | 27 195.0 | -9.9377 |
| 2 | 168 | 0.0000 | 238.187 | 0.000 | 61.813 | 15 000.0 | -10.0000 |
| 3 | 168 | 0.0000 | 189.736 | 0.000 | 110.264 | 30 332.3 | -10.0000 |
| 4 | 168 | -0.0188 | 300.000 | 0.000 | 0.000 | 15 000.0 | -10.0627 |
| 5 | 168 | 2.9977 | 150.000 | 0.000 | 150.000 | 32 335.0 | -0.0077 |
| 6 | 168 | 3.0000 | 150.000 | 0.000 | 150.000 | 24 548.7 | 0.0000 |

- `gnl` room dual per stage: —, —, -0.0623, —, -10.0474, — USD/m³
- `gnl` chain: power revenue 150 664.16 USD + gas sales 0.00 USD + resale
  net-back 0.00 USD − VOM 593 673.09 USD − flare 0.00 USD − cargo 10 700 000.00
  USD = rent -11 143 008.93 USD

Plausibility (`gtopt_lng_econ.checks`): all rules hold; LMP floor -0.1291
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
| 1 | b1 | 0.0187 | ccgt | +0.0027 | — | +1.2613 |
| 2 | b1 | 0.0000 | solar | +0.0000 | +0.0000 | +1.2702 |
| 3 | b1 | 0.0000 | solar | +0.0000 | +0.0000 | +1.2702 |
| 4 | b1 | -0.0188 | ccgt | -0.0027 | — | +1.2792 |
| 5 | b1 | 2.9977 | ccgt | +0.3811 | — | +0.0000 |
| 6 | b1 | 3.0000 | ccgt | +0.3811 | +0.3811 | +0.0000 |

- b1: one more MWh comes from `ccgt` and emits +0.0027 tCO2e/MWh: a mix (several
  units or a boil-off-shifted tank value) (block 1 and alike).
- b1: one more MWh comes from `solar` and emits +0.0000 tCO2e/MWh: zero, free
  energy (curtailed renewables, a forced burn) or VOLL (block 2 and alike).
- b1: one more MWh comes from `ccgt` and emits -0.0027 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 4 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.3811 tCO2e/MWh: the tank-fed
  CCGT's own combustion + regas, its gas replaces a purchase, stays in stock or
  leaves the system (block 5 and alike).
- stage 1, `gnl`: one more m³ is mixed (boil-off holding or chained tanks).
- stage 2, `gnl`: one more m³ is burnt against free energy (forced burn).
- stage 3, `gnl`: one more m³ is burnt against free energy (forced burn).
- stage 4, `gnl`: one more m³ is mixed (boil-off holding or chained tanks).
- stage 5, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.
- stage 6, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.

## Files and run

- `lng_econ_sddp_hard.json`: monolithic (e2e input).
- `lng_econ_sddp_hard_sddp.json`: SDDP, one phase per stage.
- `lng_econ_sddp_hard_stoch_sddp.json`: SDDP, 2 equiprobable scenes (solar
  availability), forward/backward behaviour only.
- `lng_econ_sddp_hard_nobog.json`: variant `nobog`.
- `lng_econ_sddp_hard_infeasible.json`: variant `infeasible`.

```bash
ulimit -c unlimited
gtopt lng_econ_sddp_hard.json --solver highs
python -m gtopt_lng_econ check lng_econ_sddp_hard output
```

The JSON files and this README are generated by `python -m gtopt_lng_econ write
cases/`.

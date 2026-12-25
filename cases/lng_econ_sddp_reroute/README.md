# lng_econ_sddp_reroute — SDDP, reroute: both cargoes sold at the net-back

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
  25000, 0] m³ (arrival); surplus_mode reroute; delivery_cost 214.00 USD/m³;
  boil-off 0.365 p.u./year; links ccgt 0.3 m³/MWh

## Hand solution

Six weekly phases, two ships of 25 000 m³ (weeks 3 and 5) into a
40 000 m³ tank that starts at 35 000 m³; boil-off 0.1 %/day.  Load
300 MW, solar 150 MW, CCGT 400 MW (net load 150 MW = 7 560 m³/week).
Before each ship the tank must be at 15 000 m³: weeks 1–2 must remove
4 880 m³ more than the net load burns, weeks 3–4 9 880 m³ more.

``reroute`` with the net-back contract (197.95 USD/m³): the stock in
the tank is worth at most the coal parity (40 − 3) / 0.3 =
123.33 USD/m³, less than the net-back, so **both cargoes are sold
whole**; the 35 000 m³ in the tank feed the CCGT at net load until they
run out in week 5, coal takes over.  Tank values 119.9 … 123.3 USD/m³
(boil-off discounted), LMP 39.0 … 40.0 USD/MWh, no negative price;
objective 2 618 754.24 USD (reference LP; BOG handled at
1.1 USD/m³).

## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)

Objective 2 618 754.24 USD.

| block | h | LMP b1 [USD/MWh] | ccgt [MW] | coal [MW] | solar [MW] | gnl vol [m³] | gnl value [USD/m³] |
|---|---|---|---|---|---|---|---|
| 1 | 168 | 38.9657 | 150.000 | 0.000 | 150.000 | 27 195.0 | 119.8856 |
| 2 | 168 | 39.2215 | 150.000 | 0.000 | 150.000 | 19 444.6 | 120.7385 |
| 3 | 168 | 39.4792 | 150.000 | 0.000 | 150.000 | 11 748.5 | 121.5974 |
| 4 | 168 | 39.7387 | 150.000 | 0.000 | 150.000 | 4 106.3 | 122.4623 |
| 5 | 168 | 40.0000 | 80.904 | 69.096 | 150.000 | 0.0 | 123.3333 |
| 6 | 168 | 40.0000 | 0.000 | 150.000 | 150.000 | 0.0 | 123.3333 |

- `gnl` released share per stage: 0.0000, 0.0000, 1.0000, 0.0000, 1.0000, 0.0000
  p.u.
- `gnl` chain: power revenue 4 510 281.08 USD + gas sales 0.00 USD + resale
  net-back 9 897 500.00 USD − VOM 343 175.39 USD − flare 0.00 USD − cargo 10 700
  000.00 USD = rent 3 364 605.69 USD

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

| block | bus | LMP [USD/MWh] | marginal unit | LMEF [tCO2e/MWh] | LMEF dual rule [tCO2e/MWh] | LMEF global [tCO2e/MWh] | λ gnl [tCO2e/m³] |
|---|---|---|---|---|---|---|---|
| 1 | b1 | 38.9657 | ccgt | +0.9342 | — | +0.9342 | -1.8439 |
| 2 | b1 | 39.2215 | ccgt | +0.9381 | — | +0.9381 | -1.8569 |
| 3 | b1 | 39.4792 | ccgt | +0.9421 | — | +0.9421 | -1.8700 |
| 4 | b1 | 39.7387 | ccgt | +0.9460 | — | +0.9460 | -1.8832 |
| 5 | b1 | 40.0000 | coal | +0.9500 | +0.9500 | +0.9500 | -1.8964 |
| 6 | b1 | 40.0000 | coal | +0.9500 | +0.9500 | +0.9500 | -1.8964 |

- b1: one more MWh comes from `ccgt` and emits +0.9342 tCO2e/MWh: a mix (several
  units or a boil-off-shifted tank value) (block 1 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.9381 tCO2e/MWh: a mix (several
  units or a boil-off-shifted tank value) (block 2 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.9421 tCO2e/MWh: a mix (several
  units or a boil-off-shifted tank value) (block 3 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.9460 tCO2e/MWh: a mix (several
  units or a boil-off-shifted tank value) (block 4 and alike).
- b1: one more MWh comes from `coal` and emits +0.9500 tCO2e/MWh: `coal`'s rate
  (block 5 and alike).
- stage 1, `gnl`: one more m³ is mixed (boil-off holding or chained tanks) (λ
  global -1.8439 tCO2e/m³).
- stage 2, `gnl`: one more m³ is mixed (boil-off holding or chained tanks) (λ
  global -1.8569 tCO2e/m³).
- stage 3, `gnl`: one more m³ is mixed (boil-off holding or chained tanks) (λ
  global -1.8700 tCO2e/m³).
- stage 4, `gnl`: one more m³ is mixed (boil-off holding or chained tanks) (λ
  global -1.8832 tCO2e/m³).
- stage 5, `gnl`: one more m³ is burnt in `ccgt`, displacing `coal` (λ global
  -1.8964 tCO2e/m³).
- stage 6, `gnl`: one more m³ is burnt in `ccgt`, displacing `coal` (λ global
  -1.8964 tCO2e/m³).

## Files and run

- `lng_econ_sddp_reroute.json`: monolithic (e2e input).
- `lng_econ_sddp_reroute_sddp.json`: SDDP, one phase per stage.
- `lng_econ_sddp_reroute_stoch_sddp.json`: SDDP, 2 equiprobable scenes (solar
  availability), forward/backward behaviour only.

```bash
ulimit -c unlimited
gtopt lng_econ_sddp_reroute.json --solver highs
python -m gtopt_lng_econ check lng_econ_sddp_reroute output
```

The JSON files and this README are generated by `python -m gtopt_lng_econ write
cases/`.

# lng_econ_loss_flare — Room pressure on a lossy 2-bus network: flare

Group **L lossy network** of the LNG economics matrix
([docs/methods/lng-economics.md](../../docs/methods/lng-economics.md)).
Synthetic data with realistic magnitudes (LNG 10 USD/MMBtu = 214 USD/m³, CCGT
0.3 m³/MWh ≈ 6.4 MMBtu/MWh).

## Data

- time: 3 stages, block durations 168, 168, 168 h
- load b1: 300, 300, 300 MW; VOLL 1 000 USD/MWh
- `ccgt` (bus lng): 400 MW, 0.00 USD/MWh
- `coal` (bus b1): 300 MW, 40.00 USD/MWh
- LNG terminal `gnl`: emax 40 000 m³; eini 35 000 m³; delivery [0, 25000, 0] m³
  (arrival); surplus_mode flare; delivery_cost 214.00 USD/m³; links ccgt 0.3
  m³/MWh
- line `l1` lng–b1: 220.0 kV, R 5.0 Ω, X 40.0 Ω, 400 MW
- line `l2` lng–b1: 220.0 kV, R 5.0 Ω, X 40.0 Ω, 400 MW
- loss options: `{"line_losses_mode": "adaptive", "loss_thermal_cost": 1.0}`

## Hand solution

The CCGT (VOM 0 in the worst-case variants, 3 in ``_vom3``) at bus
``lng`` serves the 300 MW load at ``b1`` over two parallel 220 kV lines
(5 Ω, 40 Ω, 400 MW).  Room pressure in week 1 (flare at
1.1 USD/m³): the tank value is −1.1 USD/m³ and the CCGT, the
marginal unit, prices at 0 + 0.3 · (−1.1) = -0.33 USD/MWh
(lossless reference).  With losses, each extra MWh of loss burns 0.3 m³
the room needs out anyway, worth 0.330 USD/MWh: **phantom losses
pay when the loss thermal cost is below 0.330 USD/MWh** (``_eps01``,
0.1 USD/MWh) and not with ε = 1 USD/MWh (main file).  With a realistic
VOM of 3 USD/MWh (``_vom3``) the LMP stays at 3 − 0.330 > 0 and no
loss can pay.  Assertion on every lossy run: line loss ≤ the physical
R f² / V² (PWL tolerance) and no bidirectional flow.

## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)

Objective 5 355 368.00 USD.

| block | h | LMP b1 [USD/MWh] | LMP lng [USD/MWh] | ccgt [MW] | coal [MW] | gnl vol [m³] | gnl value [USD/m³] | gnl flare [m³/h] |
|---|---|---|---|---|---|---|---|---|
| 1 | 168 | -0.3300 | -0.3300 | 300.000 | 0.000 | 15 000.0 | -1.1000 | 29.0476 |
| 2 | 168 | 0.0000 | 0.0000 | 300.000 | 0.000 | 24 880.0 | 0.0000 | 0.0000 |
| 3 | 168 | 0.0000 | 0.0000 | 300.000 | 0.000 | 9 760.0 | 0.0000 | 0.0000 |

- `gnl` room dual per stage: —, -1.1000, — USD/m³
- `gnl` chain: power revenue -16 632.00 USD + gas sales 0.00 USD + resale
  net-back 0.00 USD − VOM 0.00 USD − flare 5 368.00 USD − cargo 5 350 000.00 USD
  = rent -5 372 000.00 USD

Plausibility (`gtopt_lng_econ.checks`): all rules hold; LMP floor -0.3300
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
| 1 | b1 | -0.3300 | ccgt | -0.0610 | -0.0610 | -0.2989 | +1.4736 |
| 2 | b1 | 0.0000 | ccgt | +0.3811 | +0.3811 | +0.3811 | +0.0000 |
| 3 | b1 | 0.0000 | ccgt | +0.3811 | +0.3811 | +0.3811 | +0.0000 |
| 1 | lng | -0.3300 | ccgt | -0.0610 | -0.0610 | -0.2989 | +1.4736 |
| 2 | lng | 0.0000 | ccgt | +0.3811 | +0.3811 | +0.3811 | +0.0000 |
| 3 | lng | 0.0000 | ccgt | +0.3811 | +0.3811 | +0.3811 | +0.0000 |

- b1: one more MWh comes from `ccgt` and emits -0.0610 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 1 and alike).
- b1: one more MWh comes from `ccgt` and emits +0.3811 tCO2e/MWh: the tank-fed
  CCGT's own combustion + regas, its gas replaces a purchase, stays in stock or
  leaves the system (block 2 and alike).
- lng: one more MWh comes from `ccgt` and emits -0.0610 tCO2e/MWh: negative, the
  tank-fed plant burns gas the terminal would otherwise flare (the flare emits
  more CO2e per m³ than the plant) (block 1 and alike).
- lng: one more MWh comes from `ccgt` and emits +0.3811 tCO2e/MWh: the tank-fed
  CCGT's own combustion + regas, its gas replaces a purchase, stays in stock or
  leaves the system (block 2 and alike).
- stage 1, `gnl`: one more m³ is flared (98 % destruction).
- stage 2, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.
- stage 3, `gnl`: one more m³ is replaces a purchase, leaves the system or stays
  in the tank.

## Files and run

- `lng_econ_loss_flare.json`: monolithic (e2e input).
- `lng_econ_loss_flare_sddp.json`: SDDP, one phase per stage.
- `lng_econ_loss_flare_eps01.json`: variant `eps01`.
- `lng_econ_loss_flare_tsf_eps1.json`: variant `tsf_eps1`.
- `lng_econ_loss_flare_tsf_eps01.json`: variant `tsf_eps01`.
- `lng_econ_loss_flare_vom3.json`: variant `vom3`.

```bash
ulimit -c unlimited
gtopt lng_econ_loss_flare.json --solver highs
python -m gtopt_lng_econ check lng_econ_loss_flare output
```

The JSON files and this README are generated by `python -m gtopt_lng_econ write
cases/`.

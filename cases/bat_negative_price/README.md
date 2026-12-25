# bat_negative_price — simultaneous charge + discharge at a negative price

One bus, one 4 h block.  A subsidised generator
(`gcost = −10 $/MWh`, 1000 MW) serves a 50 MW load, so the bus price is
−10 \$/MWh and every extra MWh produced earns 10 \$: the battery is the
only sink.  Battery: `pmax_charge = pmax_discharge = P = 10 MW`,
`emin = 0`, `emax = E = 20 MWh`, `eini = 0`, `η_in = η_out = 0.9`,
no self-discharge.

This is the regime of Prat, Lusby & Pinson (2025), arXiv:2508.12999,
Corollary 2: the store is shorter than the block in both directions
(`E/(η_in·P) = 2.22 h < 4 h`, `η_out·E/P = 1.8 h < 4 h`), so with a
negative price the LP relaxation of charge/discharge exclusivity is
inexact.  With `a = η_in·Δ = 3.6`, `b = Δ/η_out = 4.444`:

| Variant | `p_c` [MW] | `p_d` [MW] | objective [$] | burned [MWh] |
|---------|-----------|-----------|---------------|--------------|
| default LP (power envelope) | `(E + bP)/(a + b)` = 8.0110 | `(aP − E)/(a + b)` = 1.9890 | `−10·4·(50 + 6.0221)` = −2240.88 | `p_d·(1/η_out − η_in)·Δ` = 1.6796 |
| `energy_envelope/` (`battery_energy_envelope = true`) | `E/a` = 5.5556 | 0 | `−10·4·55.5556` = −2222.22 | 0 |
| `mip/` (`Battery.commitment = true`) | 5.5556 | 0 | −2222.22 | 0 |
| `mode_binary/` (`Battery.mode_binary = true`) | 5.5556 | 0 | −2222.22 | 0 |

The default run logs a warning from the post-solve check
(`model_options.battery_simultaneity_check`) and writes
`Battery/simultaneous_sol.csv` (overlap 1.9890 MW) and
`Battery/simultaneous_loss_sol.csv` (1.6796 MWh).  In the envelope
variant the facet `e_0 − Δ·p_d/η_out ≥ 0` (empty start) forces `p_d = 0`;
it reaches the exclusive (MIP) optimum without binaries.

```bash
gtopt cases/bat_negative_price/bat_negative_price.json -d out_lp
gtopt cases/bat_negative_price/energy_envelope/bat_negative_price_env.json -d out_env
gtopt cases/bat_negative_price/mip/bat_negative_price_mip.json -d out_mip
gtopt cases/bat_negative_price/mode_binary/bat_negative_price_mode.json -d out_mode
```

`mode_binary/` reaches the same exclusive optimum with ONE integer per
block (`p_d ≤ P·z`, `p_c ≤ P·(1 − z)`) instead of the two mode binaries
and the `u_c + u_d ≤ 1` row of `commitment`; one binary is enough
because the battery has no minimum charge / discharge level.  The fixed
mode is `z = 0`, and the post-MIP fixed-integer LP reports a nonzero
`Converter/mode_discharge_dual`: the rent of burning energy that the
mode blocks.

The MIP variants need a MIP-capable solver (HiGHS, CPLEX, CBC).

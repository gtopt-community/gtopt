# bat_single_flow — single-flow battery vs the split model

One bus, 24 hourly blocks, one battery, the two values of
`model_options.battery_flow_mode`:

- `split` (default): separate charge `c` and discharge `d` columns, SoC
  equality `e_{t+1} = e_t + η_c·c − d/η_d`.
- `single`: one signed column `p` (+ = discharge) in the bus balance and
  two SoC rows `e_{t+1} ≤ e_t − p/η_d`, `e_{t+1} ≤ e_t − η_c·p`.  Exact
  while spilling energy never pays (non-negative prices; Al Taha & Bitar,
  arXiv 2403.14010).

An unlimited generator sets the bus price (its `gcost`); a 50 MW load.
Battery: `P = 10 MW` both ways, `E = 20 MWh`, `η_c = η_d = 0.9`, no
self-discharge.

## Positive prices (`./`, `split/`)

Prices: 10 $/MWh in hours 1–4, 30 in hours 5–20, 80 in hours 21–24;
`eini = 0`.  The battery buys `20/0.9 = 22.22 MWh` at 10 $/MWh, holds it,
and sells `18 MWh` at 80 $/MWh (re-cycling at 30 loses the round trip).
Both modes reach the same optimum:

    obj = 50·Σ price − 18·80 + (20/0.9)·10 = 40782.2222 $

## Three negative-price blocks (`negative/`, `negative_split/`)

Prices: −10 $/MWh in hours 1–3, 30 in hours 4–20, 80 in hours 21–24;
`eini = 20` (full).

| Mode | hours 1–3 | spill [MWh] | objective [$] |
|------|-----------|-------------|---------------|
| `single` | `p = −10 MW`: the charge row allows `e ≤ 20 + 9`, the store holds 20 | 9 per block (`Battery/spill_sol`) | `40000 − 3·100 − 1440 = 38260` |
| `split` | simultaneous `c = 10/1.81 = 5.5249`, `d = 0.81·c = 4.4751` (power envelope) | 0 — burns `d·(1/η_d − η_c) = 0.9448 MWh` per block instead (`Battery/simultaneous_*`) | `40000 − 3·10·(c − d) − 1440 = 38528.5083` |

The `single` run logs the post-solve spill warning (count, worst block,
bus LMP −10 $/MWh); with `model_options.battery_spill_check = "error"` it
fails instead.

```bash
gtopt cases/bat_single_flow/bat_single_flow.json -d out_single
gtopt cases/bat_single_flow/split/bat_single_flow_split.json -d out_split
gtopt cases/bat_single_flow/negative/bat_single_flow_neg.json -d out_neg
gtopt cases/bat_single_flow/negative_split/bat_single_flow_neg_split.json -d out_neg_split
```

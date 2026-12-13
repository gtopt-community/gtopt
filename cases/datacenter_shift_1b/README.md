# datacenter_shift_1b — data center load shifting on one bus

A GenX-style flexible-demand toy for the `DataCenter` element: one bus,
one day of 24 one-hour blocks.

- `public`: 80 MW flat public load.
- `solar`: free, bell-shaped (peak 250 MW at noon).
- `gas`: unlimited, 40 \$/MWh at hour 0 rising by 1 \$/MWh per hour.
- `dc`: one 100 MW GPU cohort (`tokens_per_mwh` 1 Gtok/MWh), a token
  market of 100 Gtok/h at 30 \$/Gtok (worth 30 \$/MWh, below every gas
  hour), `firm_share` 0.5, `utilization` 0.75, `curtail_budget` 0, daily
  window: the data center must serve at least 0.75 × 2400 = 1800 MWh in
  the day and never less than 50 MW in an hour.

Expected optimum (analytic, matched by the golden): the data center
(worth 30 \$/MWh) never buys gas for its own tokens, so

- hours 9–15 take the free solar surplus above the public load, up to
  100 MW (693.55 MWh);
- the other hours sit at the 50 MW firm floor (hours 8 and 16 too:
  their 45 MW surplus is below the floor);
- the rest of the 1800 MWh daily window comes from the cheapest gas:
  100 MW in hours 0–4 and 56.45 MW in hour 5.

Duals: the daily budget row prices at 15 \$/MWh (gas in hour 5 at
45 \$/MWh minus the token value 30 \$/MWh), the token balance at
30 \$/Gtok; tokens sold 75 Gtok/h × 24 h = 1800 Gtok.  Objective
50 420.75 \$ (gas cost minus 54 000 \$ of token revenue).

```bash
gtopt cases/datacenter_shift_1b/datacenter_shift_1b.json
```

Golden output in `output/` (HiGHS 1.16.1).  Element reference:
[docs/elements/demand.md](../../docs/elements/demand.md#data-center-datacenter_array).

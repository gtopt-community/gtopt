# `rm_4b_days` — two auction days with a different book per day

The `rm_4b_hard` system and book (see `../rm_4b_hard/README.md`) over 48
one-hour blocks (two days, the same load and solar profile each day),
`hard_priority`, settlement on.  The book is **per day**
(`day` on offers and capacities, `reserve_market_options.offer_time_scope`
default true):

- **day 0** (hours 0–23): the `rm_4b_hard` book (coal R+/R-, ccgt R+,
  bess R+/R-/RS+; the ccgt evening offer 6 > θ 5 is removed);
- **day 1** (hours 24–47): only `bess` (R+ at 1.5/2.0/2.5, R- 0.5,
  RS+ 1.0/1.5/2.0 per night/day/evening) and `coal` (R- at 2.0) bid; the
  day-1 capacity row caps bess R+ at 10 MW (it replaces the unscoped
  20 MW row on day 1).  `coal` R+ and `ccgt` do not bid on day 1.

Hand checks (doctest `ReserveMarket day scope: rm_4b_days case`):

- `ReserveMarket/sscc_offer_audit.csv` has 18 day-0 rows and 12 day-1
  rows (no row of an offer on the other day); the only removed offer is
  ccgt R+ evening on day 0;
- `sscc_public_summary.csv` reports day 1 R+ offered 10 MW (bess alone);
- on day 1 (blocks 25–48) no award goes to `c_ccgt` or to `c_coal` R+,
  and the bess R+ award is at most 10 MW per hour.

Goldens (`output/`) and the `add_e2e_case`
registration follow once a validated run produces them.

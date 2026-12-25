# `rm_4b_days` — two auction days with a different book per day

The `rm_4b_hard` system and book (see `../rm_4b_hard/README.md`) over 48
one-hour blocks in one chronological stage (two days, the same load and
solar profile each day), `hard_priority`, settlement on.  The book is
**per day** (`day` on offers and capacities,
`reserve_market_options.offer_time_scope` default true):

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

The stage is chronological so that the start-up costs count (#1159;
see "Chronological stage" in `../rm_4b_hard/README.md`): two ccgt
starts (2 × 500 \$) and one ocgt start (100 \$) raise the objective
from 119 255.15 \$ to **120 355.15 \$** (HiGHS 1.16.1-dse.3).  CPLEX
22.1.1 reports optimal at 120 355.20 \$ (0.05 \$, 4e-7 relative, inside
the MIP gap tolerance) on another vertex: two day-0 clearing prices of
the second service (`R-`, ReserveMarket uid 2) differ, block 15: 0.25
vs 0.75 \$/MW and block 21: 0.25 vs 0.50 \$/MW, and the total payment
is 4 173.67 vs 4 176.17 \$.  Each solver repeats its own solution.

Goldens (`output/`) and the `add_e2e_case`
registration follow once a validated run produces them.

# `rm_4b_*` — a reserve-market day on a synthetic 4-bus system

Four e2e cases share one synthetic system and offer book (no operator
data).  They differ only in `options.reserve_market_options`:

| Case | `clearing_rule` | `settlement` |
|------|-----------------|--------------|
| `rm_4b_hard` | `hard_priority` (default) | on (default) |
| `rm_4b_hard_nosettle` | `hard_priority` | off |
| `rm_4b_cap` | `cap_penalty` | on |
| `rm_4b_cap_nosettle` | `cap_penalty` | off |

## System

Four buses in a ring (DC Kirchhoff, 250 MW lines), 24 one-hour blocks
in one **chronological** stage (`"chronological": true`), load
60–195 MW split between `b3` and `b4`:

- `coal` (b1, 120 MW, 20 \$/MWh), `ccgt` (b2, 100 MW, 35 \$/MWh, committed:
  pmin 40, no-load 200 \$/h, start-up 500 \$), `ocgt` (b3, 80 MW, 60 \$/MWh,
  committed: pmin 15), `solar` (b4, 80 MW daily profile);
- `bess` (b3, 40 MW / 120 MWh, η 0.95, 60 MWh at start and end, reserve
  sustain 1 h, so its reserve is bounded by its state of charge).  The
  cases set `model_options.battery_commitment_synthetic = true`: the
  battery keeps the LP-relaxed status `uc_bess_gen` (Commitment uid 3 in
  the goldens) that the `hard_priority` cut uses for its offer.  Battery
  commitment is opt-in since 1.4.0; without the option the
  battery's deliverable offer enters the cut as a constant;
- zone `sys` (up 40 MW, down 20 MW) with every unit, and a local zone
  `south` (up 15 MW) with `ocgt` and `bess`: their provisions count in
  both zones from one reserve variable per direction.

## Book (`rules: "generic"`)

Three offer blocks (night 0–8, day 8–20, evening 20–24) and three
services: `R+` (sys, up), `R-` (sys, down, γ 0.5) and `RS+` (south, up).
Bidders: `coal` (R+, R-), `ccgt` (R+) and `bess` (R+, R-, RS+).  `ocgt`
and `solar` do not bid.  Caps θ: coal 4, ccgt 5, ocgt 8, bess 3.  With
four groups RSI3 is 0 in every block, so every bidder is pivotal and
capped at θ: the ccgt evening offer (6 > 5) is removed and audited
(`ReserveMarket/sscc_offer_audit.csv`, `sscc_public_summary.csv`).
`solar` has no technology in the book: under `cap_penalty` it is
penalised at the largest θ of the service (8), with a warning.

## Expected difference between the two rules

Both rules give bidders priority; the caps, the audit and the settlement
are the same.

- `hard_priority`: the bidders' share is a hard cut with one binary per
  (service, hour); non-bidders cost ε.  Objective **53 523.87 \$**:
  energy and commitment are almost the case without a market.
- `cap_penalty`: no cut; non-bidders (ocgt, solar) cost their cap θ in
  the objective, a phantom cost they are never paid.  Objective
  **56 517.86 \$** (+2 994 \$): the dispatch moves to avoid the phantom
  cost (coal 2 194.6 vs 2 172.6 MWh, ccgt 221.5 vs 243.0 MWh).

The settlement (on in `rm_4b_hard`, `rm_4b_cap`) keeps energy,
commitment and state of charge, maximises the bidder MW up to the
requirement and then minimises Σ price × MW: `award_sol`, `payment_sol`,
`bidder_mw_sol`, `clearing_price_sol`, `payment_total_sol`.  Without it
(`*_nosettle`) the stage-1 awards (`stage1_award_sol`) and the audit are
written; the objective is the same.

## Chronological stage

The stage is chronological because the case prices commitment
transitions: the `ccgt` start-up (500 \$) and the `ocgt` start-up
(100 \$) are inter-block terms, which gtopt only builds on a
chronological stage.  Up to 1.4.0 the stage was not chronological, so
the start-up costs were silently dropped (#1159 now warns about
startup_cost on a non-chronological stage).  With the flag the ccgt
start at hour 18 costs its 500 \$: both objectives rise by exactly
500 \$ (53 023.87 → 53 523.87 \$, 56 017.86 → 56 517.86 \$).  The
thermal commitment, the requirements, the clearing prices and the bus
and requirement duals are those of the non-chronological stage.

## Goldens

`output/` holds the HiGHS solution and `output_cplex/` the CPLEX one
(batch/150-5 release binary f57f82e14b, HiGHS 1.16.1-dse.3, CPLEX
22.1.1, run in the ctest environment: `GTOPT_TEST_THREADS=2`,
`GTOPT_KAPPA_MODE=exact`, `deterministic_parallel`; `GTOPT_SOLVER=cplex`
compares against `output_cplex/` strictly).  They pin `solution.csv`,
the market outputs, generation and commitment status.

The four cases set `solver_options.mip_gap = 1e-9`: they are solved to
proven optimality (2026-12-17).  At the solvers' default 1e-4 gap CPLEX
stopped `rm_4b_hard*` at an incumbent 0.165 \$ (3e-6) above the optimum
on the 2 threads ctest gives each test (`GTOPT_TEST_THREADS`), while the
old goldens, produced without that cap, held the optimum: the release
gate failed `compare_solution` and the sealed check.  With the tight gap
every thread count reaches 53 523.87 \$.

The day is degenerate: both solvers reach the same objective (to
1e-11), the same daily energy per unit, thermal commitment,
requirements, bidder MW over the day, clearing prices, offer audit and
total payment, but split the energy and the reserve awards differently
over the hours (up to 20 MW of generation and 5 MW of award in one
hour; the per-offer payments follow the awards), and the LP-relaxed
battery status `uc_bess_gen` (uid 3) differs between them.  Each solver
gives the same split on every run.  The cases are generated by a small
script (system and book above); edit them only together.

# corrective_demand_option_c — corrective N-1 with an interruptible Option C load

Hand-checked case for `contingency_mode = "corrective"` with a demand
reserve offer on a load built with the Option C failure substitution
(`model_options.demand_fail_rhs_shift = true`: the load column carries
`served − lmax`).  Every number is chosen for a hand check.

## Data

- Two buses joined by two identical lines `la`, `lb` (x = 1, normal
  100 MW, STE 130 MW); `la` trips (`out_la`).
- `g1` at b1 (10 \$/MWh, 200 MW) with a down offer (≤ 50 MW, 1 \$/MW);
  `g2` at b2 (60 \$/MWh, 100 MW) with an up offer (≤ 50 MW, 2 \$/MW) and
  a 40 MW/h ramp (relaxed Commitment); `d2` at b2, 120 MW, curtailment
  1000 \$/MWh, interruptible (up offer ≤ 50 MW, 5 \$/MW).
- NTSyCS window `contingency_corrective_minutes = 15`: immediate flows
  within STE, then the recourse brings `lb` within its normal rating.

## Hand solution

Base: `g1 = 120`, `g2 = 0`, `d2` fully served (curtailing costs 1000),
60 MW on each line.  When `la` trips, `lb` carries 120 MW at once
(≤ 130 STE).  After 15 minutes `lb` must be ≤ 100: b1 has only `g1`, so
`g1` must drop 20 MW (`r_dn(g1) = 20`), and b2 must cover those 20 MW:
`g2` ramps at most 40 · 15/60 = 10 MW (`r_up(g2) = 10`) and the
interruptible load gives the other 10 MW (`r_up(d2) = 10`).  Moving base
energy from `g1` to `g2` costs 50 \$/MW to save 6 \$/MW of reserve, so it
does not pay.

Objective: 120 · 10 + 20 · 1 + 10 · 2 + 10 · 5 = **1290**.

Prices (marginal load at each bus):

- base KCL duals `pi0 = 11` at both buses: one more MW in the base
  balance is 10 \$ of `g1` plus 1 \$ more of its down offer (the post-
  outage flow of `lb` equals `g1` after its redispatch);
- security prices `ps`: b1 −1 (a load there lowers the `g1` drop),
  b2 +5 (one more MW to cover after the outage comes from `d2`);
- energy prices `pe = pi0 + ps`: b1 **10**, b2 **16**.

Redispatch in `out_la`: `g1` 120 → 100, `g2` 0 → 10, `d2` 120 → 110.

Before the served-load fix the post-outage KCL used the Option C column
`served − lmax` as the load (a phantom 120 MW injection) and the demand
offer was capped at `served − lmax = 0`: the case was infeasible.

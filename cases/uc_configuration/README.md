# `uc_configuration` — one unit, two fuels, one commitment

A one-bus, 24-hour chronological day with a configuration commitment
(`Commitment.members`): the combined cycle `CC1` is modelled, as PLEXOS
does, by two generators — `CC1_DIE` (diesel, 120 USD/MWh, 300 MW) and
`CC1_GNL` (LNG, 62 USD/MWh, 350 MW) — but they share ONE integer status:

| Element | Role |
|---------|------|
| `uc_COAL` | single-generator commitment, on all day (min up/down 24 h) |
| `uc_CC1` | configuration: members `uc_CC1_DIE` (pmin 150 MW, no-load 300 USD/h) and `uc_CC1_GNL` (pmin 180 MW, no-load 200 USD/h); start-up 9000 USD, min up 6 h, min down 4 h, ramps 150 MW/h |
| `uc_GT1` | single-generator peaker commitment |

LNG is short in hours 9–12 (the spot cargo costs 150 USD/MWh), so the
unit burns diesel there **while staying on**: the configuration status
y is 1 from hour 6 to the end of the day, the member shares move from
`uc_CC1_GNL` to `uc_CC1_DIE` and back, and there is exactly ONE start-up
(hour 6) and no shutdown.  With one commitment per fuel variant, the
same switch would be a diesel start plus an LNG shutdown.

The member status elements are created by the expansion of the
configuration (uids after the largest input uid: `uc_CC1_DIE` = 4,
`uc_CC1_GNL` = 5); `uc_CC1` (uid 2) carries the status, start-up and
shutdown of the unit and the aggregate output Σ p_k
(`Commitment/generation_sol`).

The golden `output/` pins the objective (`solution.csv`), the statuses
of all commitments and members (`Commitment/status_sol`), the start-ups
/ shutdowns and the aggregate.  Registered as the
`e2e_uc_configuration_*` integration tests; goldens from HiGHS.

# uc_cross_stage_tiers

Start-up tiers across a stage boundary (`model_options.commitment_cross_stage`,
#1214).

One bus, two chronological stages of hourly blocks (6 h + 3 h).  `g1`
(1 \$/MWh, 300 \$/h no-load) is committed at the start (`initial_status = 1`);
`g2` costs 10 \$/MWh.  The load is 80 MW, then 20 MW in the last three hours
of stage 1, then 80 MW again in stage 2.  Staying on through the dip costs
3 · 120 = 360 \$; a restart after 3 h offline is a **hot** start
(`hot_start_time = 4`: 100 \$), so `g1` shuts down at hour 4 and restarts at
the first hour of stage 2.

The golden is the one-stage optimum (the same 9 hours as one stage):
objective 2980 = 6 · 80 · 1 + 6 · 300 + 3 · 20 · 10 + 100.  Before the fix
the start tiers looked back inside the stage only and priced the first-hour
start of stage 2 from `initial_status` (on): cold, 1000 \$, and `g1` stayed
on (objective 3240).

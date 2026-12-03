# cycle_close_1b — unchargeable battery close

One bus, two 24 h stages of four 6 h blocks.  Battery `BAT` starts the
horizon with `eini = 50` MWh, keeps the default daily cycle (no state
variable: every stage closes on itself) and the default standing loss
(`model_options.battery_annual_standing_loss` = 0.48 p.u./year), but
cannot charge in stage 1 (`pmax_charge = 0` on its four blocks).

- `cycle_close_1b.json` — default `equal` close: `efin == eini` cannot
  hold in stage 1 (the energy can only decay).  The default
  `sanity_options.bound_check = strict` names the battery and the stage
  and exits with code 2 before any LP is built.  With
  `--set model_options.auto_relax_unchargeable_close=true` the stage 1
  close becomes `efin <= eini` and the case solves.
- `cycle_close_1b_le.json` — same case with
  `Battery.cycle_close = ["le", "equal"]`: solves.

Registered in `integration_test/CMakeLists.txt` as `cli_cycle_close_1b_*`.

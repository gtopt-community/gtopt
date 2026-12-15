# Maule savings and return (2025–2035) and the DOH–Enel seasonal agreement — design

Status: design + implementation.

This note maps two agreements onto gtopt primitives. Both agreements
operate **alongside** the existing 1947 Convenio + DGA Res. 105 model
(`docs/irrigation-agreements.md` §7, `scripts/gtopt_expand/templates/
maule.tson` / `maule.tampl`). Neither replaces it. Both new mechanisms
are opt-in data: with no agreement file, the generated case is
byte-identical to what it was before.

## 1. Sources

The agreement texts are the source of truth. PLP is a reference only.

| Id | Document | Where |
|----|----------|-------|
| **A25** | Acuerdo para la Optimización de la Distribución de las Aguas entre Colbún S.A., Empresa Eléctrica Pehuenche S.A. y la Junta de Vigilancia del Río Maule – Primera Sección (signed 2025-08-29, in force 2025-09-01 → 2035-08-31, renews automatically) | CEN: <https://www.coordinador.cl/wp-content/uploads/2026/01/Convenio_Acuerdo_Ahorro_y_Devolucion_JVRM_-_Pehuenche_-_Colbun_2025-2035.pdf>; copy at [`sources/2025-08-29_Acuerdo_Ahorro_Devolucion_JVRM_Pehuenche_Colbun_2025-2035.pdf`](../sources/2025-08-29_Acuerdo_Ahorro_Devolucion_JVRM_Pehuenche_Colbun_2025-2035.pdf) |
| **DOH-E** | Acuerdo de Operación Porción Superior Laguna del Maule 2024-2025, Dirección de Obras Hidráulicas (MOP) – Enel Generación Chile, approved by the JVRM 1ª Sección (signed 2025-12-29, in force 2025-04-30 → 2026-03-31), sent to the CEN with letter OP 030-26 | [`sources/2025-12-29_Acuerdo_Operacion_Porcion_Superior_Laguna_Maule_2024-2025.pdf`](../sources/2025-12-29_Acuerdo_Operacion_Porcion_Superior_Laguna_Maule_2024-2025.pdf) |
| A20 | Acuerdo de Ahorro y Devolución 2020–2025 (same parties; replaced by A25) | [`sources/2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf`](../sources/2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf) (context only) |
| F15 / R2769 | Flexibilización del Convenio de 1947 (2015-12-29, DOH–Endesa, never approved) and Res. Exta. DGOP 2769 (2016-08-04) that voids it | context only |
| B16 | Bilateral agreements 2016–2017 (Pehuenche–Canal Melado, Colbún–Canal Maule, Colbún–Canal Melado + addenda, Colbún–Maule Sur Sector B) | context only |
| R105 | Resolución DGA N° 105/1983 | [`sources/1983_Res_DGA_105.pdf`](../sources/1983_Res_DGA_105.pdf) |
| CS13920 | Corte Suprema, Rol 13.920-2019 (Fisco con Endesa), art. 8 economías | [`sources/2021-03-15_CS_Rol_13920-2019_Fisco_con_Endesa_Economias_Art8.pdf`](../sources/2021-03-15_CS_Rol_13920-2019_Fisco_con_Endesa_Economias_Art8.pdf) (context) |

The CEN page that lists the Maule agreements:
<https://www.coordinador.cl/operacion/documentos/modelacion-del-sen/convenios-de-riego/convenios-rio-maule>.

**Context-only documents and why they are not modelled.**

- F15 gave Endesa an "economía" in Laguna del Maule of 0.82 (intermediate
  portion) or 1.0 (upper portion) per hm³ it supplied from Laguna La
  Invernada. R2769 voided it in 2016, with one 81.6 hm³ settlement that
  had to be used during 2016. Nothing of it is in force. It matters here
  only as the precedent that DOH-E rules out in writing: Invernada water
  is **not** an economía in Laguna del Maule (§3.7).
- B16: each bilateral agreement expired on its own terms between
  March 2017 and March 2018. A25 (like A20) only says "sin perjuicio de
  otros acuerdos que Colbún y Pehuenche puedan haber suscrito …", which
  protects any agreement that still exists. It does not revive the old
  ones, and none was renewed. **They are not modelled.** Their structure
  (savings stage Oct–Dec, return Jan–Mar, ×0.98, spills deducted, small
  caps of 10–40 hm³, returns ≤ 10 % of the right) is the template that
  A20/A25 generalised.
- A20 → A25 differences: the cap rises from 230 to **250 hm³**. The
  order of the deductions changes: A20 deducts the spills and then
  applies ×0.98; A25 applies ×0.98 to the daily savings and then deducts
  the spills. A25 adds the ±5 hm³ deviation accounting, the
  "abnormal surge" exception, and the CMNB coordination clause. The
  Pehuenche factors, the deficit caps and the 422.3 m rule are
  unchanged. gtopt follows A25: ×0.98 on each stage's deposit (the
  stage stands for its days; `rain_day_fraction` removes the rainy
  ones), then the spill deduction, with `max_volume` = 250. A 2020–2025
  season would need `max_volume: 230`, and its season-total ×0.98 is not
  reproduced.
- Supreme Court ruling Rol 13.920-2019: it limits the 1947 Convenio
  art. 8 economías to the **upper portion** of Laguna del Maule.
  That gate belongs to the 1947 model
  (`maule_vol_compensacion_elec`) and is tracked as an open gap, not here. The
  agreements modelled here agree with it: DOH-E applies to the upper
  portion and rules out Invernada water as an economía (DOS d), and the
  savings account never feeds an economías ledger.

## 2. What the existing model already carries

The pieces of the 1947/R105 model that the new mechanisms touch
(`maule.tson` / `maule.tampl`):

| Element | Meaning | Used by |
|---------|---------|---------|
| `maule_resolucion_105` (qa105) | Res. 105 irrigation delivery, rewarded `ValorRiego105`, `fmax` = `QRiego105` by month | the savings deposit, the return, the deficit caps |
| `maule_armerillo_105` (UC, stage scope) | `qa105 ≤ qarmr`, the Armerillo flow (hoya + Invernada + Laguna del Maule − electric rights) | **modified when the savings are on** (§3.3) |
| `dist_*` (UC) | each district `retiro + deficit = PRet · qa105`, anchored to its physical offtake | gives the physical effect of the savings for free |
| `maule_gasto_normal_*`, `maule_gasto_ordinario_*`, `maule_compensacion_elec` | 1947 Laguna del Maule rights (normal/ordinary regimes, Enel's compensation/economías) | DOH-E ordinary-generation ledger; complement of the Pehuenche account |
| `maule_vol_compensacion_elec` | Enel's 1947 economías/compensation ledger | must **not** receive Invernada water (§3.7) |
| `maule_cota_425` | PLP's Colbún cota-425 extraction rule (`IExtr425`/`Vol425`) | not the A25 422.3 m rule; kept as is (§5) |

The physical side needs no change. When irrigators save (qa105 below
the right), the district offtakes draw less and the water stays in the
river and ends up in Colbún. When the savings are returned, qa105 rises
above the Armerillo flow and the extra water is drawn from Colbún. The
agreements change only the **rights**: how far qa105 may move away from
Armerillo, and when.

## 3. Clause → model mapping

Notation: s = savings deposit rate (m³/s), r = return rate (m³/s),
curve_m = Res. 105 monthly maximum as A25 quotes it (Sep 60, Oct 140,
Nov 180, Dec 200, Jan 200, Feb 180, Mar 120, Apr 80 m³/s), λ = 0.0036
hm³ per (m³/s·h), S(x) = Σ_b dur_b · x_b (stage sum, as the existing
Armerillo row uses).

### 3.1 Savings account (A25 §4.a "Periodo de Ahorro")

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| Saving period 1 Sep – 30 Nov, extendable to 31 Dec | FlowRight `maule_ahorro_deposito` (s), `fmax = curve_m` only in that season's saving months, 0 elsewhere | `seasons.<y>.saving_months` (default `sep, oct, nov`) | month granularity: a stage saves if its calendar month is listed |
| Irrigators take ≤ 60/140/180/200 m³/s or ≤ the Armerillo availability; the saving is the cut relative to that right | UC `maule_ahorro_deposito_curva`: `qa105 + s ≤ curve_m` (block); Armerillo row gets `+ S(s)` on the left (§3.3), so `qa105 + s ≤ min(curve_m, Armerillo)` | `res105_curve` (default A25 values) | Armerillo availability = the existing `qarmr` expression, not the DGA "reconstitución" |
| Daily accounting × 0.98 (evaporation and seepage) | UC `maule_ahorro_saldo_deposito`: `volume_right('maule_vol_ahorro').saving = 0.98·(1 − rain_m)·s` | `loss_factor` (0.98) | — |
| Rainy days (> 10 mm/day, mean of Talca, Linares, San Javier) are not saving days | the same factor `(1 − rain_m)` | `rain_day_fraction.<month>` (default 0) | the share of rainy days per month is an input. Daily rain is not in the model |
| Colbún spills deducted, once for all agreements | FlowRight `maule_ahorro_descuento_vertimiento` (d) drains the account; UC `maule_ahorro_descuento`: `d + e = reservoir('COLBUN').drain` (an equality, so the account is never debited more than the spill) in the saving months; FlowRight `maule_ahorro_vertimiento_no_descontado` (e) priced at `spill_slack_cost` | `spill_deduction` (on), `spill_slack_cost` (default `valor_riego_res105`, else 1000) | **LP cannot express d = min(spill, balance)**: e is a priced slack used only when the account is empty. See §4.2 |
| Volumen de Ahorro Final ≤ the volume agreed before 31 Aug, never above 250 hm³ | VolumeRight `maule_vol_ahorro`: `emax` = that season's `volume`, clipped to `max_volume` (250) | `seasons.<y>.volume`, `max_volume` | the LP decides how much to save within the cap (the agreement fixes a plan; the LP optimises it) |
| The plan agreed before 31 Aug (the volume the parties intend to save) | stage-scope UC `maule_ahorro_plan_s<stage>`: `volume_right('maule_vol_ahorro').efin ≥ target_volume` at the last stage of a contiguous saving window, with `penalty plan_penalty` | `seasons.<y>.target_volume` (unset = no plan row), `plan_penalty` (default `costo_riego_ns_maule / 0.0036` $/hm³) | soft; without it the LP saves only when saving pays (§4.2) |
| Colbún guarantees ≥ 50 hm³ of room for the savings | UC `maule_ahorro_cupo_colbun`: `reservoir('COLBUN').volume − volume_right('maule_vol_ahorro').energy ≤ Vmax_Colbún − min(50, volume)` in the saving months | `room_guarantee` (50), `colbun_vmax` (default: the case's Colbún `emax`) | hard; Colbún can always spill, so it never makes the LP infeasible |
| Consigna fixed ≥ 1 week; acta within 5 working days | not modelled | — | operational |

### 3.2 Return (A25 §4.a "Periodo de Devolución")

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| Return 1 Jan – 31 Mar; may end 30 Apr or start 1 Dec | FlowRight `maule_ahorro_devolucion` (r), `fmax > 0` only in that season's return months | `seasons.<y>.return_months` (default `jan`–`apr`: usable up to 30 Apr) | a month cannot be both a saving and a return month (validated) |
| Return ≤ a yearly % of the Res. 105 maximum, agreed with the volume | `fmax = return_pct · curve_m` | `seasons.<y>.return_pct` | — |
| Total delivery (incl. the excess over Armerillo) ≤ the Res. 105 curve | qa105's own `fmax` (`QRiego105`) plus UC `maule_ahorro_devolucion_curva`: `qa105 ≤ curve_m` in the return months | — | — |
| Returned against the volume stored in Colbún | UC `maule_ahorro_saldo_retiro`: `volume_right('maule_vol_ahorro').extraction = r + d`; the account cannot go below 0 | — | gravitational vs redistributed delivery is not distinguished |
| No saving during the return (except an abnormal surge) | the deposit `fmax` is 0 in the return months | — | the surge exception is not modelled |
| ±5 hm³ deviations after the return | not modelled | — | operational |
| Positive balance expires at 30 Apr (no carry-over) | `maule_vol_ahorro`: `reset_month = expiry_month` (default `may`), `reset_value = 0` | `expiry_month` | exact at monthly resolution |

### 3.2a Who decides the use: exogenous trajectories (design decision)

The stored savings are a **right of the irrigators (JVRM) in Colbún**,
modelled as the VolumeRight `maule_vol_ahorro`, not as reservoir volume
the optimiser manages. The JVRM decides when to draw it and tells the
parties (A25 §5–6: the return plan ≥ 20 business days ahead with a
weekly breakdown, deviations with ≥ 10 days' notice). No objective
function stands behind that decision. If the LP chose the timing, it
would spend the savings where they are worth most to the power system,
which is not how they are used. Hence:

| Switch | Values | Effect |
|--------|--------|--------|
| `return_mode` | **`exogenous`** (default) / `optimised` | exogenous: `maule_ahorro_devolucion` is soft-fixed (`target = fmax = schedule`). The shortfall `fcost` falls with time (`shortfall_penalty` × 0.0036 × remaining return stages; default 10⁷ $/hm³ per step), so when the balance is short the LP takes what is there in calendar order and cannot shift withdrawals for power-system value. The shortfall is the visible gap `target − flow` in the FlowRight output. optimised: the previous behaviour, `fmax = return_pct · curve` and the LP chooses |
| `return_profile` | **`level`** (default: one constant q = available balance / usable window, see below) / `res105_pct` (`return_pct` × curve each return month) / `uniform` (the season's planned volume at a constant rate per month, by hours) / `front_loaded` (monthly weights n, n−1, …, 1) / `schedule` | presets of the withdrawal trajectory. The planned volume is `target_volume`, else `volume` |
| `return_projections` + `projection_unit` | `{YYYY-MM: value}`; `hm3` (default) or `m3s` (× calendar-month hours × 0.0036) | the JVRM's manual projections for some months (partial); see the precedence below |
| `return_schedule` + `schedule_unit` | `{month: value}`; `hm3` (default, split by hours within the month) or `m3s` | a user schedule (`return_profile: schedule`), per season or for the whole block |
| `savings_accumulation` | **`max_allowed`** (default) / `user_schedule` (`deposit_schedule`) / `none` / `optimised` (the LP chooses within the caps, optional `target_volume` plan row: the earlier behaviour) | how much the irrigators save, see below. The legacy `accumulation_mode: optimised \| exogenous` is still honoured when `savings_accumulation` is not given |

**Default accumulation: the conservative electrical planning
assumption (`max_allowed`).** For future seasons the irrigators are
assumed to save the most the agreement allows, i.e. the savings take
the most water away from generation when it is saved:

- each saving month at its cap (the Res. 105 curve, 60 / 140 / 180 /
  200 m³/s in Sep / Oct / Nov / Dec), in calendar order, until the
  credited volume (×0.98 per day, rainy days excluded where modelled)
  reaches the season cap (250 hm³, or the season `volume`);
- spills are deducted (§4.2) and, below 800 hm³ on 1 Sep, the deficit
  cap bounds delivery **plus** saving (`qa105 + s ≤ cap` in the saving
  months);
- soft-fixed (`target = fmax`, time-ordered shortfall cost), so a
  saving the immediate right cannot cover is reported, not forced.

Saving is a **transfer between rights, not extra water**: `s` is
taken out of the irrigators' immediate right (`qa105 + s ≤ curve` and
the Armerillo allowance, so `s ≤` the right available in that period),
the account gains 0.98 · s · duration (the 2 % is delivered to no
one), and `s` has no junction: the water simply stays in Colbún. The
return gives it back as the constant-rate physical release (§3.2c).
Over a season, deliveries to the irrigators = immediate rights − 2 % of
the saving − what is forfeited at 30 Apr (e2e `TestWorstCaseTransfer`).
Reported deposit actuals replace the assumed ones and the rest of the
saving window is re-filled at the caps up to the season cap. The
return then levels the resulting balance (below).

**Near-term state (`savings_near_term`).** `assumed` (default): the
worst case above everywhere. `reported`: the current season uses a
`savings_state` block — `as_of` (`YYYY-MM[-DD]`, the balance at the
start of that month), `accumulated`, `remaining`, `expected_use`
(`{YYYY-MM or weekly YYYY-MM-DD: value}`, `unit` `hm3` or `m3s`; weekly
entries are summed into their month, one constant flow per month):
`remaining` becomes the account's stage-start balance, `accumulated`
counts against the 250 hm³ cap of a saving window still open, and the
expected use becomes the return projections; months it does not cover
are filled at a constant flow. Later seasons always use the worst
case. Cheap checks: `remaining ≥ 0` and `≤ accumulated` (errors),
`accumulated` / `remaining` over the cap and an expected use over the
remaining balance are truncated with a warning, entries outside the
current season are ignored with a warning.

**Same pattern as the other Maule rights.** The 1947 / Res. 105
buckets load their operation-time state from the CEN base
(`maule_agreement.py`: `v_gasto_elec_men_ini`, `v_gasto_riego_ini`, …
used so far → remaining = cap − used → the VolumeRight `eini`), reset
with `reset_month` / `reset_value`, and price unmet demand with
`fail_cost`. The savings reuse exactly that: the VolumeRight
`maule_vol_ahorro` takes `eini` = the reported balance
(`v_ahorro_colbun_ini` from the CEN base, or `savings_state.remaining`
when `savings_near_term = reported`), the 30 Apr forfeit is
`reset_month = may` with `reset_value = 0`, and the next saving window
starts the next season's bucket from 0. The only difference: the
savings flows are exogenous (fixed / soft-fixed bounds on the deposit
and return FlowRights: worst-case accumulation, constant-flow return,
actuals and projections), not optimised.

**Default `level` and the precedence of the inputs.** Per run, the
return of each month is set by, in this order:

1. **actuals** (§3.2b): fixed;
2. **manual projections** (`return_projections`, partial, hm³ or m³/s):
   taken at one constant rate in their month; if they add up to more
   than the remaining balance they are truncated by whole months in
   calendar order (warning `return projections exceed the remaining
   balance … truncated in [...]`, also in `cap_reports`);
3. **constant fill**: q = (remaining balance − projected volume) /
   (hours of the window months without a projection), the same in every
   block and stage. The window runs from the start of the return period
   (1 Jan, or 1 Dec when `return_months` starts there) to 30 Apr. Months
   after the horizon count at their calendar hours, so a horizon that
   ends in March still levels the balance over January–April.

q is capped month by month by `return_pct` × the Res. 105 curve. If the
cap binds in a month, that month takes the cap and the rest is
re-levelled over the other months (water-filling), with a warning (`the
return cap binds in stages [...] — re-levelled`) and an entry in
`cap_reports`. Everything is recomputed at each run from the inputs
of that run; nothing is carried in state.

Every schedule is clipped to the agreement caps (return ≤ `return_pct` ·
curve, deposit ≤ curve), with a warning. The account cannot go below 0,
and any balance left in May is forfeited (`reset_month`), whatever the
schedule asked. With `savings_accumulation: optimised` and an
exogenous return, the LP may save more than `target_volume`, up to the
season `volume`, to meet the withdrawal schedule. Set `volume` to the
volume agreed for the year (A25: fixed from the CEN August snow-route
report), or use an exogenous accumulation (the default).

### 3.2c The release is physical, at one constant rate per month

Using the savings in a month means discharging V_m from Colbún at a
constant flow that guarantees the water is released (owner rule).

| Switch | Values | Effect |
|--------|--------|--------|
| `return_release` | **`physical`** (default) / `accounting` | physical: `maule_ahorro_devolucion` has `junction_a` = Colbún's junction (`colbun_junction`, injected by plp2gtopt from the reservoir) and `flow_mode: stage_uniform`. One column per stage is subtracted from every block of Colbún's balance, so the water leaves the reservoir at one rate in every block, and the optimiser cannot reshape it within the stage. accounting: the previous right-only form; r raises the Armerillo allowance of qa105 and moves no water by itself |

- q_m = V_m / (hours of the month). V_m comes from the profile, the user
  schedule or the actuals. Every profile builds volumes per calendar
  month and spreads them by hours, so stages that split a month (weekly
  stages, a partial first or last month) all get the same q_m. A
  `truncate` adjustment works on whole months: the month where the
  balance runs out gets one reduced constant rate.
- The account is debited by the same flow (`maule_ahorro_saldo_retiro`),
  i.e. by V_m.
- Bounds: `target = fmax = q_m`, plus the time-ordered shortfall cost
  (§3.2a). If Colbún cannot release q_m (volume, emin, or competing
  outflows), the LP stays feasible and releases what it can at one
  constant rate. The shortfall `target − qeh` is reported in the
  FlowRight output (`qeh_sol` against the input target, or `qeh_sn_sol`
  when the slack column is kept) and is priced in the objective. It is
  never silent.
- In physical mode r is not added to the Armerillo row. The water goes
  from Colbún straight to the irrigators, so qa105 + r is capped by the
  Res. 105 curve in the return months (`maule_ahorro_devolucion_curva`).
  The Pehuenche split (share × r) and the Laguna del Maule complement
  are unchanged.
- C++: `stage_uniform` FlowRights now register their stage column as the
  per-block PAMPL `flow` attribute (`source/flow_right_lp.cpp`). Without
  this, PAMPL rows cannot reference a constant-rate right; this is the
  only C++ change.

### 3.2b Reported actuals and rolling runs

Each monthly run updates the trajectory with what has been used.

| Input | Meaning |
|-------|---------|
| `initial_balance`, `initial_balance_date` (`YYYY-MM`, default: stage 1) | account balance at the start of that month |
| `actual_deposits` `{YYYY-MM: hm³}` | credit to the account (after ×0.98), as the parties' daily accounting reports it |
| `actual_withdrawals` `{YYYY-MM: hm³}` | withdrawals |
| `plan_adjust` | **`rescale`** (default) / `truncate` |

- Actuals dated **before stage 1** are folded into the stage-1 balance:
  balance + deposits − withdrawals, zeroed when May passes.
- Actuals **inside the horizon** fix those stages: `fmin = fmax` = the
  actual rate (split by hours inside the month), with no shortfall
  cost. This holds in either `return_mode`.
- **After the last actual**, with the default `level` profile the rest
  of the window is **re-levelled**: q = (balance the actuals leave −
  projections) / remaining unprojected hours to 30 Apr (logged at info
  level, `plan_adjustments` mode `relevel`). With the other profiles,
  the plan of the same return window applies, and if the balance left by
  the actuals is smaller than the planned withdrawals, the plan is
  rescaled proportionally or truncated in calendar order. The change is logged (planned vs available hm³,
  stages, rates before) and listed in the context's `plan_adjustments`.
  If a saving stage before the last actual has no reported deposit (the
  LP chooses it), the balance is not known in advance. The plan is then
  left as is, and the time-ordered shortfall handles it in the LP.

Sources of actual state. None of A25 §5–6 reporting is published: the
JVRM sends the plans to Colbún and Pehuenche, and the daily accounting
is kept by the parties at the DGA station "Vertedero Embalse Colbún".
The practical public source is the **CEN monthly PLP base**:
`plpmaulen.dat` (2026-10 format) carries `v_ahorro_colbun_ini`, the
saved volume at the start of the run. plp2gtopt maps it to
`initial_balance` at stage 1 and records
`initial_balance_source: "CEN plpmaulen.dat v_ahorro_colbun_ini
(reported, stage 1)"` (the CEN's number, not an agreement term). A file
value always wins. **Hook for a later source:** DGA station flows
(Vertedero Embalse Colbún) can be aggregated monthly into
`actual_deposits` / `actual_withdrawals` by a case-preparation script;
the model needs no change.

### 3.2d Seepage share of the savings (`savings_seepage`)

Do the savings stored in Colbún lose their share of the reservoir's
seepage? **A25 answers it:** §4.2, point 2: "El Volumen de Ahorro
acopiado diariamente será multiplicado por un factor de 0,98 para
reflejar las pérdidas por evaporación e infiltración" (A20 said
"evaporación y filtraciones"). The 0.98 on each day's saving already
*is* the agreed allowance for infiltration, so debiting seepage again
would count the losses twice.

| Switch | Values | Effect |
|--------|--------|--------|
| `savings_seepage` | **`none`** (default, per A25 §4.2) / `proportional` | none: the balance only moves with deposits, returns, the spill deduction and the 30 Apr forfeit. proportional (opt-in, e.g. to study a reading without the 0.98 or a renegotiation): the savings bear their share of Colbún's LP seepage |
| `seepage_reference_volume` | hm³; default the Colbún `eini` | V_ref of the share |
| `seepage_ref`, `seepage_segments` | filled by plp2gtopt from Colbún's ReservoirSeepage (`plpfilemb.dat`) | the seepage element the rows read and its curve (for the plan) |

Formulation (proportional). The share of seepage that belongs to the
savings is q_filt × S / V, with S the savings balance and V Colbún's
volume, both LP variables: the product is bilinear. To stay linear
the share is taken at the **stage start, as a parameter**:

    debit_t + unpaid_t = σ_t · seepage('<Colbún>').flow,   σ_t = Ŝ_t / V_ref

- `seepage(...).flow` is the LP's own seepage (the ReservoirSeepage
  row), so the debit follows the dispatch.
- Ŝ_t is the planned balance at the start of stage t, walked by the
  converter: initial balance, actual or planned deposits (an optimised
  saving window spreads `target_volume` by hours), the return
  trajectory and the earlier expected debits; 0 after the 30 Apr
  forfeit, so expired stages get no row. Stage 1 uses the reported
  balance and the Colbún eini, so it is exact; later stages are
  re-anchored by the next monthly run.
- FlowRight `maule_ahorro_filtracion` (the debit) joins
  `maule_ahorro_saldo_retiro`, so the account is debited. Its output
  (`FlowRight/flow_sol`) **is the seepage debited per stage and block**;
  the converter also logs the expected total and keeps the per-stage
  plan (`share`, `expected_debit_hm3`) in the context.
- `maule_ahorro_filtracion_no_debitada` (priced above every return
  shortfall) absorbs a planned share that the live balance cannot pay,
  so the account never goes negative and an unpaid share is reported,
  not hidden.
- The level q and the re-levelling after actuals are computed **net of
  the debit**: the fixed point T = balance − debit(level(T)), so the
  constant return empties the account exactly at 30 Apr (December's
  debit between the saving and the return window is also deducted).
  `rescale` / `truncate` compare the plan with the balance net of the
  debit the plan leaves.

Alternative considered: debit = k · S_t^live with k = q_filt(V_ref) /
V_ref (the average seepage per stored hm³ from the curve). It is also
linear and self-limiting, but it does not read the LP's seepage, so it
does not follow the dispatch; it was not chosen.

### 3.3 Coupling with the Res. 105 Armerillo row

With the savings on, the existing row becomes

```
S(qa105) + S(s) ≤ S(qarmr) + S(r) − S(q_lm)
```

`s` is the cut below the right (saving months), `r` the water drawn from
the account (return months), and `q_lm` the Laguna del Maule complement
of the Pehuenche account (§3.4), which A25 §4.c says "no formarán parte
de la reconstitución de Armerillo". With the option off, the row is
unchanged.

### 3.4 "Volumen Pehuenche" (A25 §4.c)

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| Parallel account for the savings of Canal Melado (12.65 %) and Canal Maule Norte ramal alto (10.97 %) | VolumeRight `maule_vol_ahorro_pehuenche`; UC `maule_ahorro_peh_deposito`: `saving = f_m · (1 − rain_m)(1 − pspill_m) · share · s` | `pehuenche.shares` | the canals save pro rata to the general cut (the `dist_*` rows already split qa105 pro rata). The canals' own surplus pooling is not modelled |
| Seasonal factors Sep–Dec 0.7, Jan–Feb 1.0 | the coefficient `f_m` of the deposit and of the compensation rows | `pehuenche.factors` | — |
| Mar–Apr: 1.0 while Colbún ≥ 422.3 m, 1.6 below | two compensation columns. `maule_ahorro_peh_compensacion` (factor `f_m`) carries a `bound_rule` on COLBUN that closes it in `low_level_months` when the stage-start volume is below `V(422.3 m)`. `maule_ahorro_peh_compensacion_cota_baja` (factor 1.6) is open only in those months | `pehuenche.low_level_factor` (1.6), `colbun_level.volume_422_3` | the level is read at the stage start (the existing bound-rule semantics), not continuously |
| Factor 0 while Pehuenche spills (48 h before to 24 h after) | `(1 − pspill_m)` on the deposit and on the compensation | `pehuenche.spill_fraction.<month>` (default 0) | an input share of the month, not endogenous |
| Compensation limited by the savings in Colbún **and** in the Volumen Pehuenche; Σ factor·volume ≥ 0 by 30 Apr | `maule_vol_ahorro_pehuenche ≥ 0` in every block (stricter than "by 30 Apr", and what "limitadas a que existan volúmenes … disponibles" requires); UC `maule_ahorro_peh_reparto`: `c + c_low + q_lm = share · r` | — | — |
| When the Volumen Pehuenche is used up and Colbún still holds savings, the JVRM releases Laguna del Maule water for Melado/CMNA, outside the Armerillo reconstitution | FlowRight `maule_ahorro_peh_complemento_lmaule` (q_lm); UC `maule_ahorro_peh_complemento`: `q_lm ≤ qmnr + qmor` (it is Laguna del Maule irrigation water, charged to the 1947 irrigation ledgers); `− S(q_lm)` in the Armerillo row | `pehuenche.complement_from_lmaule` (on) | — |
| No carry-over after 30 Apr | `reset_month = expiry_month`, `reset_value = 0` | — | — |
| Melado canal capacity 19 m³/s | not added (the district share of qa105 is far below it at the A25 curve) | — | — |

### 3.5 Deficit caps (A25 §4.b)

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| If Laguna del Maule holds < 800 hm³ on 1 Sep and the river is in deficit, the maximum consigna is Oct 100, Nov 130, Dec 170, Jan 170, Feb 150, Mar 100, Apr 60 m³/s, whatever the source | VolumeRight `maule_vol_lmaule_1sep` (a 1 Sep snapshot) with `reset_month = september` and a `bound_rule` on LMAULE that provisions 100 if V ≥ 800 and 0 otherwise. It has no extraction and no saving, so the value holds until the next September (an SDDP state). UC `maule_ahorro_tope_deficit_<m>`: `qa105 ≤ cap_m + (curve_m − cap_m)/100 · volume_right('maule_vol_lmaule_1sep').energy` | `deficit_caps.trigger_volume`, `deficit_caps.caps` | the snapshot reads the stage-start LMAULE volume of the September stage (exact on monthly stages starting 1 Sep). Step provision, so no binary is needed. **No new C++** |
| "Deficit" = natural river flow below the Res. 105 rights | the UC is emitted only in deficit stages: `deficit_caps.stages = "auto"` compares the scenario-mean natural Armerillo flow (hoya + Invernada + Laguna del Maule inflows, injected by plp2gtopt) with curve_m; `"always"` emits it in every cap month | `deficit_caps.stages` | scenario-mean classification, the same approximation the existing Invernada and Laja qdefm rules use. Falls back to `"always"` (with a warning) when the series is missing |
| ≥ 800 hm³ and deficit: the Convenio Riego-Endesa maxima apply | already modelled by the 1947 rights | — | — |
| No deficit: Res. 105 maxima | qa105 `fmax` | — | — |
| Initial condition when the horizon starts after 1 Sep | `eini` of the snapshot = 100 or 0 from `deficit_caps.lmaule_volume_1sep` (default: the case's LMAULE `eini`) | — | — |

### 3.6 Colbún level ≥ 422.3 m by 1 Oct, without the savings (A25 §6)

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| Colbún reports a trajectory to reach ≥ 422.3 m.s.n.m. by 1 Oct, if hydrology allows; the savings stored in Colbún are not counted | UC `maule_ahorro_cota_colbun_1oct` (stage scope): `reservoir('COLBUN').efin − volume_right('maule_vol_ahorro').efin ≥ V(422.3)` on the last September stage. **Hard** (no penalty) under `rules_mode = hard_first` (the default; owner decision 2026-12-10); priced (soft) only under `rules_mode = legacy` | `colbun_level.volume_422_3` [hm³] (required, from the DGA/Colbún elevation–volume curve), `colbun_level.penalty` (legacy only; default `costo_riego_ns_maule / 0.0036` $/hm³, ≈ 277,778 USD/hm³ at 1000 USD/(m³/s·h)) | the clause says "siempre que la condición hidrológica así lo permita"; the owner made the rule hard anyway: in dry states the SDDP feasibility cuts and the elastic filter carry it, as for the other hard_first rules. The `hard_first` report (`maule_rules_screen.json`) logs it as `maule_colbun_422_3` / action `hard`. The trajectory itself is not modelled, only its end point |
| Best efforts to delay falling below 422.3 m | not modelled | — | — |

**Reachability check (2026-12-10).**  Before making the row hard we
checked whether any hydrology can make the level physically
unreachable.  Method: an upper bound on Colbún's end-of-September volume
net of the savings, `min(emax, V0 + I − seepage) − S`, per hydrology and
season.  `V0` is the case `eini` for the first season (case start to
September) and, for later seasons, Colbún on 1 April at `emax`
(1504.4 hm³) or, as a stress test, at `emin` (381.6 hm³).  `I` is the
natural inflow April–September of the whole basin that reaches Colbún
(LMAULE, CIPRESES, B_LaMina, B_M_Isla, B_Maule, CMNTronco, Rio_Melado
through Pehuenche, COLBUN; `plpaflce.dat`).  Seepage follows the Colbún
filtration curve (≈ 3 m³/s at 915 hm³, ≈ 10 m³/s at 1500 hm³).  `S` is
the largest September deposit, 0.98 × 60 m³/s × 720 h × 0.0036 ≈
152 hm³.  `V(422.3 m)` = 915.0 hm³ (`VolColbLim`); 979.46 hm³ (the
`Vol425` "423" label) was also checked.  Upstream storage was not
counted (conservative).

| PLP case | Hydrologies × seasons | Min. Apr–Sep inflow | Worst `V − S` at end Sep | Below 915 hm³ |
|----------|-----------------------|---------------------|--------------------------|---------------|
| plp_2y   | 68 × 3                | 914 hm³             | 1352 hm³                 | 0             |
| plp_5y   | 65 × 4                | 1043 hm³            | 1352 hm³                 | 0             |
| plp_23y  | 28 × 23               | 1934 hm³            | 1401 hm³                 | 0             |

First season of plp_2y from `eini` = 778.2 hm³ in May: at least
1504 hm³ (seepage only) and 1122 hm³ even if the Res. 105 maxima (Apr 80,
May–Aug 40, Sep 60 m³/s) were mandatory, +207 hm³ above 915 hm³.  The
level is reachable in 100 % of the (hydrology, season) pairs of the
three cases, so the hard row is exact there.  Only the stress test
(Colbún at `emin` on 1 April and Res. 105 mandatory) falls short: plp_2y
in 5 pairs (−44 to −271 hm³) and plp_5y in 4 (−44 to −223 hm³).  Those
pairs depend on the 1 April state, which earlier stages control.  The
SDDP feasibility cuts carry them back to January–March, and the elastic
filter handles the forward pass meanwhile.  On the three CEN cases no
relaxation fires.

**Safety net: relaxation to the hydrological bound (2026-12-10).**  The
row stays hard wherever the level is physically reachable, so the SDDP
feasibility cuts make earlier stages keep the water.  Only where the
hydrology makes V(422.3 m) impossible for ANY decision is the row
relaxed, per (scenario, end-of-September stage), to

`RHS_{s,y} = min(V(422.3), UB_{s,y} − D_y)`

with no penalty (a price would distort the level).  The bound uses only
data the operator does not control, never the Colbún volume the model
chooses (`gtopt_expand/colbun_reach.py`):

* `UB` is a forward recursion from the case `eini` over the horizon with
  the scenario's hydrology:
  `W_{t+1} = min(emax_t + U, W_t + I_t − seepage − M_t)`,
  `W_0 = eini + U_0`, Colbún ≤ `min(emax_t, W_t)`.  `I_t` is the natural
  inflow of the basin that reaches Colbún (`colbun_level.basin_inflows`,
  default the eight `plpaflce.dat` series above), `emax_t` Colbún's
  per-stage maximum (`plpmanem.dat` over the reservoir `emax`), seepage
  Colbún's ReservoirSeepage curve read at the lowest volume of each of 4
  sub-steps per stage (never over-counted), `M_t` the mandatory releases:
  the hard-fixed physical savings return only (Res. 105 stays out under
  `hard_first`, as it is not a forced release).  `U` / `U_0` are the
  usable storage (room above `emin` / water above `emin` at the start)
  of the upstream reservoirs, default Laguna del Maule, La Invernada and
  Melado (`colbun_level.upstream_reservoirs`, `[]` = plain Colbún
  recursion): water they hold or catch can still reach Colbún, so
  leaving them out would relax a reachable row.
* `D_y` is the savings balance provably held at the end of September:
  the credit (× 0.98) of the hard-fixed deposits of that saving window
  (152.4 hm³ for a full September at 60 m³/s).  Deposits the LP may skip
  (`savings_accumulation = optimised`, or a schedule above the §4.b
  deficit caps) count 0, as does the initial balance.
* `UB − D` is rounded down to 0.001 hm³.

Emission: when `UB − D ≥ V(422.3)` for every pair the output is the
single row above, byte-identical to the hard row of 8ee8e21fd3.
Otherwise the end-of-September stages where every scenario reaches the
level keep that row, and the others get rows scoped
`for(scenario in {…}, stage in {…})` (`maule_ahorro_cota_colbun_1oct_<k>`,
one per distinct RHS and scenario set; the reachable scenarios keep
V(422.3)).  Each relaxed pair is logged in `maule_rules_screen.json` as
`maule_colbun_422_3` / action `relaxed` with `scenario`, `hydrology`,
`stage`, `year`, `ub`, `deduction` and `rhs` [hm³].

Data: plp2gtopt injects `colbun_reach` into the Maule configuration
(`scenarios`, `hydrologies`, per-scenario stage-mean basin `inflow`
[m³/s], per-stage `emax`, `upstream_capacity` / `upstream_initial`
[hm³]); `colbun_eini`, `colbun_vmax` and `colbun_seepage_segments` were
already there.  Missing data never relaxes the rule: an absent basin
inflow, a non-scalar upstream `emax`/`eini`, no Colbún `eini`, a short
inflow table or a stage without duration keep the single hard row (with
a warning).  `colbun_level.reachability = off` disables the net;
`rules_mode = legacy` keeps the priced form unchanged.  In the SDDP
backward pass the apertures of other hydrologies see the RHS of the
forward scenario; a dry aperture that cannot meet it is handled by the
elastic filter, as for any hard row.

### 3.7 DOH–Enel upper-portion seasonal agreement (DOH-E)

DOH-E is a **seasonal** agreement. Each season is one data record, so the
next seasons can be entered without code changes.

| Clause | gtopt primitive | Data | Approximation |
|--------|-----------------|------|---------------|
| DOS a): Enel may extract an ordinary generation volume of 120 hm³ from Laguna del Maule, Apr–Dec 2025 | VolumeRight `maule_doh_enel_gen_ordinaria` (remaining-rights ledger, `forfeit`, provisioned at `gen_from`); UC `maule_doh_enel_gen_ordinaria_cargo`: `extraction = Σ charged rights` restricted to the window stages | `seasons[].gen_ordinary_volume`, `gen_from`, `gen_to` (`YYYY-MM`), `charged_rights` (default `maule_gasto_normal_elec`, `maule_gasto_ordinario_elec`) | adds a cap on top of the 1947 electric ledgers (monthly, annual). Enel's economías (`maule_compensacion_elec`) are not charged by default |
| DOS b)–d): Enel supplies a special mixed-use (irrigation + generation) volume of 45 hm³, 15 hm³ in Feb + 30 hm³ in Mar 2026, from Laguna La Invernada, charged to its generation availability | UC `maule_doh_enel_uso_mixto_<stage>` (stage scope, soft): `S(0.0036 · invernada release) ≥ vol_stage`; a month's volume is split over its stages by stage hours | `seasons[].mixed_use` (`{"YYYY-MM": hm³}`), `mixed_use_flow`, `mixed_use_penalty` | the release is the Invernada generation flow (`anchor_gen_ref_invernada`), so it is turbined: "con cargo a sus disponibilidades de generación". It reaches Armerillo through the existing row, so irrigation can use it |
| DOS d): Invernada water is in no case counted as economías in the upper portion of Laguna del Maule | **structural**: no Invernada flow enters any Laguna del Maule ledger (`maule_vol_compensacion_elec`, the electric ledgers) nor the savings account. The tests assert it (§6) | — | exact |
| DOS d): no compensation when the contribution is water that must be released because it exceeds the capacity (forced spill) | the requirement counts only the turbined release, never the Invernada spill | — | exact |
| DOS e): season 2024-25 closed; season 2025-26 runs 1 Dec 2025 – 30 Nov 2026 | season records carry their own windows | — | — |
| TRES (monitoring at "Descarga Central Los Cóndores"), SEIS/SIETE (approval) | not modelled | — | administrative |
| CINCO: the 1947 Convenio is not modified | every existing 1947 row is kept | — | — |

## 4. Interactions and invariants

### 4.1 With the 1947 Convenio / Res. 105 accounts

- The savings account is a **separate** ledger. It does not touch the
  1947 Laguna del Maule ledgers (monthly/annual electric, seasonal
  irrigation, ordinary reserve, compensation).
- The only shared row is the Armerillo row (§3.3). Res. 105 qa105 stays
  the single delivery variable, so the districts still receive their
  shares (`dist_*`) and the physical offtakes follow automatically.
- The Pehuenche complement `q_lm` is Laguna del Maule irrigation water.
  It is bounded by the 1947 irrigation rights, so it is charged to the
  seasonal irrigation ledger and respects the 581 hm³ regime gate. It
  is removed from the Armerillo availability.
- The Invernada mixed-use volume is turbined water. It raises the
  Armerillo flow, as any Invernada release does, but it is **not** an
  economía: it never reaches `maule_vol_compensacion_elec` or any other
  Laguna del Maule ledger, and it is not a saving.
- The 422.3 m target subtracts the savings balance from the Colbún
  volume. Saved water cannot be used to meet Colbún's level obligation.

### 4.2 Known modelling limits

- **Spill deduction.** The agreement deducts Colbún spills from the
  savings. "Deduct up to what is in the account" is d = min(spill,
  balance), which is not convex. gtopt forces d ≥ spill − e, with e a
  priced slack (`spill_slack_cost`). With the default price equal to the
  Res. 105 reward, the LP deducts while the account holds water and uses
  e only when it is empty. In that case it pays a cost for a spill it
  could not deduct. The 50 hm³ room rule means Colbún can only be full
  while the account holds ≥ 50 hm³, so the empty-account case is rare.
  `spill_deduction: false` drops the deduction entirely.
- **State-dependent factors** (Pehuenche 1.6 below 422.3 m, the 800 hm³
  switch) read the stage-start volume. On monthly stages this is the
  agreement's "1 Sep" exactly. On weekly stages the 1.6 factor switches
  at the first stage that starts below the level.
- With `return_mode: optimised` / `savings_accumulation: optimised`
  the LP **optimises** the saved volume and the return within the
  season's caps (the defaults are exogenous, §3.2a). The agreement fixes them in a plan before 31 Aug; the
  season's `volume` and `return_pct` carry that plan as upper limits.
  Under PLP's flat valuation (one `ValorRiego105` for every Res. 105
  m³/s, spring or summer) a cut in spring and an equal return in summer
  are worth the same, so the LP rarely saves on its own. The optional
  `target_volume` row (penalised, scope stage) imposes the planned
  saving; `plan_penalty` sets how hard. With a seasonal water value
  (SDDP cuts) the LP can save without the plan row.
- **Spill = reservoir drain.** The deduction reads
  `reservoir('COLBUN').drain` (PAMPL has no `.spill` attribute on
  reservoirs). In a case where that drain also carries non-spill
  releases (the `plp_min_irrigation` fixture routes an irrigation canal
  through it) the deduction over-charges the account; use
  `spill_deduction: false` there. plp2gtopt disables it with a warning
  when Colbún has no spill column at all.
- Rain days, Pehuenche spill windows, weekly-fixed consignas and the
  ±5 hm³ deviations are inputs or not modelled (tables above).

### 4.3 Invariants checked by the tests

1. Savings mass balance per stage:
   `V_t = V_{t−1} + λ·S(0.98(1−rain)·s) − λ·S(r + d)`.
2. No carry-over: the balance is 0 in every May stage (and later
   stages up to the next September), whatever was saved.
3. Caps: `V ≤ volume_y ≤ 250`; `r ≤ pct·curve_m`;
   `qa105 + s ≤ curve_m`; `qa105 ≤ curve_m` in the return months.
4. Return only in return months, deposit only in saving months.
5. Pehuenche balance ≥ 0 and expires with the main account.
6. Deficit caps bind only when the 1 Sep snapshot says < 800 hm³.
7. The Invernada mixed-use volume leaves every Laguna del Maule ledger
   and the savings account unchanged.
8. The DOH-E ordinary generation from Laguna del Maule over Apr–Dec is
   ≤ 120 hm³.
9. Switching the options off yields the same LP as before.
10. Exogenous use: the schedule is honoured exactly when the balance
    allows; when short, withdrawals are full in calendar order until the
    balance is exhausted; changing costs (`ValorRiego105` 300 / 1100 /
    5000) leaves the withdrawals unchanged.
11. Actuals: fixed in their stages, folded into the stage-1 balance
    before it, and the plan after them rescaled or truncated to the
    remaining balance.
12. Physical release: one constant flow in every block of the month,
    released volume = V_m, unchanged under cost perturbations; an
    impossible release leaves a reported shortfall, not an infeasible LP.
13. Level default: one q over the window to 30 Apr (April after the
    horizon included); a binding cap re-levels the rest and is
    reported; actuals > projections > constant fill, projections over
    the balance truncated and reported.
14. Seepage: `none` leaves the balance as before; `proportional` debits
    σ_t × the LP seepage, the account never goes negative, and the
    constant return is levelled net of the debit (empty at 30 Apr).
15. Worst-case accumulation: the default fills each saving month at its
    cap until 250 hm³ (credited); s never exceeds the immediate right
    (where it falls short, qa105 = 0); credit = 0.98 s; deliveries =
    rights − 2 % − forfeit; actual deposits override and re-fill.
16. Near-term: `reported` honours the state and the plan for the
    current season and the worst case after it; `assumed` ignores the
    table; validation errors and warnings fire.

## 5. What PLP does not model (and other discrepancies)

| Item | PLP (`plpmaulen.dat`, `genpdmaule.f`) | Agreement | gtopt |
|------|---------------------------------------|-----------|-------|
| Savings/return account (A20/A25) | absent: no column, row or input | §4.a | `maule_vol_ahorro` |
| Volumen Pehuenche | absent | §4.c | `maule_vol_ahorro_pehuenche` |
| Deficit caps under 800 hm³ | absent. The CEN `plpmaulen.dat` encodes reduced consignas as manual `QRiego105Anual` years (the fixture's manual year has Nov 160, Dec 140, Jan 130, Feb 110, Mar 80 m³/s against the curve's 180/200/200/180/120). That is a fixed plan, not the state-dependent rule | §4.b | `maule_ahorro_tope_deficit_*` |
| Colbún level | PLP's "Cota 425" rule: the `IExtr425`-th Colbún extraction closes below `Vol425` (1047.9 hm³). It does not appear in A20/A25 | 422.3 m by 1 Oct, net of the savings (§6); 422.3 m also gates CMNB delivery and the 1.6 factor | `maule_cota_425` kept (PLP fidelity); the 422.3 m target is added separately |
| DOH-E 120 hm³ / 45 hm³ | absent | DOS a)–d) | `maule_doh_enel_*` |
| Invernada credit as economía | removed from gtopt earlier (phantom `econ_invernada`). PLP has no such ledger either | forbidden by DOH-E DOS d); F15 credit voided by R2769 | asserted by tests |
| "30 % water toll" for the savings in Pehuenche | stated in `maule_agreement_research.md` / `resolucion_105_and_updates.md` from press sources | **not in A20 or A25**. The text uses seasonal factors (0.7 / 1.0 / 1.6), which make the effective toll 30 % only for Sep–Dec savings returned Jan–Feb | factors as written |

### 5.1 CEN 2026-10 `plpmaulen.dat` savings blocks (the 2026-10 parser)

The 2026-10 CEN base appends five blocks for the savings agreement;
`MauleParser` reads them into its config. plp2gtopt uses them only as
**defaults** of the agreements file, never over a value written there,
and only where the field means what A25 says:

| PLP field (2026-10 fixture value) | gtopt | Note |
|-----------------------------------|-------|------|
| `v_ahorro_colbun_ini` (0) | `savings_2025.initial_balance` | mapped |
| `v_umbral_septiembre` (800 hm³) | `deficit_caps.trigger_volume` | mapped; equals A25 §4.b |
| `mod_devolucion_ahorro` (0 Apr–Nov, 100 Dec–Mar) | default season `return_months` = months with a value > 0, **extended to April** → Dec–Apr | mapped; A25 allows a return from Dec/Jan until 30 Apr, PLP stops in March (logged) |
| `acuerdo_optim_activo` (T) | — | the agreements stay opt-in via `--maule-agreements` |
| `factor_devolucion_max` (1.2) | **not applied**, warning | conflicts with A25: total delivery ≤ the Res. 105 curve and return ≤ `return_pct`·curve |
| `pct_riego_bajo_umbral` (Apr..Mar: 30 20 20 20 20 30 50 65 85 85 75 50 %) | **not applied**, warning | A25 §4.b caps are absolute (Oct 100 = 71 % of 140, Nov 72 %, Dec–Jan 85 %, Feb 83 %, Mar 83 %, Apr 75 %). PLP's Oct 50 %, Nov 65 %, Feb 75 %, Mar 50 %, Apr 30 % are lower than the text |
| `valor_riego_ahorro` (550) | not used | gtopt has no separate value for saved water; the account's value comes from qa105 and the future cost |
| `pct_perdida_retiro` (district losses) | district `loss_percentage` (1947/R105 model) | not the savings ×0.98 |

## 6. Options and data

Everything is off unless a Maule agreements file is given. There are
no C++ options. The switches live in the Stage-2 data
(`maule.json` / the agreements file), so they travel with the case.

| Switch | Where | Default |
|--------|-------|---------|
| `--maule-agreements FILE` | `plp2gtopt` (with `--expand-water-rights`) and `gtopt_expand maule` | off. The JSON is merged into the canonical Maule config as `agreements` |
| `agreements.savings_2025.enabled` | file | `false` when the block is missing |
| `savings_2025.spill_deduction`, `.deficit_caps.enabled`, `.colbun_level.enabled`, `.pehuenche.enabled` | file | `true` when `savings_2025.enabled`, except `colbun_level`, which needs `volume_422_3` |
| `agreements.doh_enel_upper_portion.enabled` | file | `false` when the block is missing |
| `savings_2025.return_mode` / `.return_profile` / `.return_schedule` / `.schedule_unit` | file (or per season) | `exogenous` / `level` / — / `hm3` (§3.2a) |
| `savings_2025.return_projections` / `.projection_unit` | file | none / `hm3` (§3.2a precedence) |
| `savings_2025.return_release` | file | `physical` (§3.2c) |
| `savings_2025.savings_seepage` / `.seepage_reference_volume` | file | `none` (A25 §4.2: the 0.98 covers infiltration) / Colbún `eini` (§3.2d) |
| `savings_2025.savings_accumulation` / `.deposit_schedule` | file | `max_allowed` (conservative electrical assumption) / — (§3.2a); legacy `.accumulation_mode` (`optimised` / `exogenous` + `.deposit_profile`) still honoured when `savings_accumulation` is absent |
| `savings_2025.savings_near_term` / `.savings_state` | file | `assumed` / — (§3.2a near-term state) |
| `savings_2025.shortfall_penalty` | file | 10⁷ $/hm³ per remaining stage |
| `savings_2025.initial_balance` / `.initial_balance_date` / `.actual_deposits` / `.actual_withdrawals` / `.plan_adjust` | file; `initial_balance` also from the CEN base (§3.2b) | 0 / stage 1 / none / none / `rescale` |

File format (all volumes hm³, flows m³/s, months by English name, dates
`YYYY-MM`):

```json
{
  "first_stage_year": 2026,
  "savings_2025": {
    "enabled": true,
    "res105_curve": {"sep": 60, "oct": 140, "nov": 180, "dec": 200,
                     "jan": 200, "feb": 180, "mar": 120, "apr": 80},
    "loss_factor": 0.98,
    "rain_day_fraction": {},
    "max_volume": 250,
    "room_guarantee": 50,
    "expiry_month": "may",
    "initial_balance": 0.0,
    "initial_balance_date": "2025-09",
    "actual_deposits": {"2025-10": 49.0},
    "actual_withdrawals": {"2026-01": 25.0},
    "plan_adjust": "rescale",
    "return_mode": "exogenous",
    "return_profile": "level",
    "return_projections": {"2026-02": 12.0},
    "projection_unit": "hm3",
    "return_release": "physical",
    "savings_seepage": "none",
    "savings_accumulation": "max_allowed",
    "savings_near_term": "reported",
    "savings_state": {"as_of": "2026-02-01", "accumulated": 80.0,
                      "remaining": 30.0, "unit": "hm3",
                      "expected_use": {"2026-02-02": 3.0,
                                       "2026-02-09": 3.0}},
    "seasons": {
      "default": {"volume": 250, "return_pct": 0.10,
                  "target_volume": 60,
                  "saving_months": ["sep", "oct", "nov"],
                  "return_months": ["jan", "feb", "mar", "apr"]},
      "2026": {"volume": 150, "return_pct": 0.08}
    },
    "plan_penalty": 1.0e7,
    "spill_deduction": true,
    "spill_slack_cost": 1100,
    "deficit_caps": {"enabled": true, "trigger_volume": 800,
                     "caps": {"oct": 100, "nov": 130, "dec": 170,
                              "jan": 170, "feb": 150, "mar": 100,
                              "apr": 60},
                     "stages": "auto"},
    "colbun_level": {"enabled": true, "volume_422_3": 870.0,
                     "month": "sep"},
    "pehuenche": {"enabled": true,
                  "shares": {"melado": 0.1265, "cmna": 0.1097},
                  "factors": {"sep": 0.7, "oct": 0.7, "nov": 0.7,
                              "dec": 0.7, "jan": 1.0, "feb": 1.0,
                              "mar": 1.0, "apr": 1.0},
                  "low_level_factor": 1.6,
                  "low_level_months": ["mar", "apr"],
                  "complement_from_lmaule": true}
  },
  "doh_enel_upper_portion": {
    "enabled": true,
    "seasons": [
      {"name": "2024-2025",
       "gen_ordinary_volume": 120, "gen_from": "2025-04",
       "gen_to": "2025-12",
       "mixed_use": {"2026-02": 15, "2026-03": 30}}
    ]
  }
}
```

A savings season key is the calendar year of its 1 September; a stage in
Jan–Aug belongs to the season that started the previous September.
`first_stage_year` is the calendar year of stage 1. Years advance when
the stage month wraps. It is required whenever a season other than
`default` or any DOH-E record is given. `volume_422_3` has no default:
the elevation–volume curve of Colbún is an input (the DGA published a
new curve for Laguna del Maule in 2026, and Colbún's curve should come
from the same kind of source).

## 7. Why (almost) no new C++

| Need | Existing primitive |
|------|--------------------|
| Seasonal account with deposit/withdrawal windows and an expiry | VolumeRight `saving_rate` / FlowRight `fmax` schedules, `reset_month` + `reset_value = 0` |
| State switch evaluated once a year (800 hm³ on 1 Sep) | VolumeRight `reset_month` + `bound_rule` provision (as the 1947 ordinary-reserve ledgers do every January); the step function makes the provision a 0/100 flag that a linear UC reads |
| Level-dependent factor (1.6 below 422.3 m) | two columns, one gated by a FlowRight `bound_rule` on COLBUN |
| End-of-September target net of the savings | stage-scope UC on `reservoir().efin` and `volume_right().efin`: hard under `hard_first`, with a `penalty` under `legacy` |
| Per-stage volumes (DOH-E) | stage-scope UC with `for(stage = s)` and a `penalty` |

One C++ change: a `stage_uniform` FlowRight is now visible to PAMPL as
`flow` (§3.2c); before, such a right could not appear in a user
constraint. The only residual gap is the exact spill deduction (§4.2). It is
non-convex and would need a binary, so it stays an approximation.

## 8. Tests (three tiers)

| Tier | What | Where |
|------|------|-------|
| C++ unit | one small JSON LP per mechanism: deposit + ×0.98 + cap; return ≤ pct·curve + Armerillo coupling; May reset (no carry-over); spill deduction and its slack; 50 hm³ room; 1 Sep snapshot → deficit cap on/off around 800 (799.9 / 800 / 800.1); Pehuenche factors and the 1.6 gate around V(422.3); 422.3 m target net of the savings; DOH-E 120 hm³ ledger; mixed-use requirement counts turbine flow only and leaves the compensation ledger untouched | `test/source/test_irrigation_maule_savings.cpp` |
| Python unit | schedule building (seasons, years, windows, overlap validation, hours split), entity/PAMPL rendering, option-off byte identity, level / projections / cap re-levelling, actuals, seepage share and the net-of-seepage level | `scripts/gtopt_expand/tests/test_maule_savings.py` |
| e2e (small) | `plp_min_irrigation` + agreements file → plp2gtopt → gtopt: per mechanism (savings deposit/return/reset; Pehuenche account; deficit caps; mixed use not an economía; 120 hm³ limit; exogenous and physical return; actuals; seepage none vs proportional on a Colbún plpfilemb.dat) with the invariants of §4.3 | `scripts/plp2gtopt/tests/test_irrigation_maule_savings_e2e.py` (`-m integration`) |
| integration | the CEN PLP 2-year case (not distributed) with the agreements, monolithic first stages | run log of the savings model |

# Irrigation Agreements — Modeling Guide

GTOpt models Chilean irrigation agreements (Convenios de Riego) through
three generic, data-driven entity types — **FlowRight**, **VolumeRight**,
and **UserConstraint** — that form a **rights-domain layer** parallel to
the physical hydro topology.  This document describes the legal context,
the LP formulation, the entity mapping, and the PLP-to-gtopt comparison.

---

## Table of Contents

1. [Legal and Historical Context](#1-legal-and-historical-context)
2. [Architecture Overview](#2-architecture-overview)
3. [FlowRight — Flow-Based Water Rights](#3-flowright--flow-based-water-rights)
4. [VolumeRight — Volume-Based Water Rights](#4-volumeright--volume-based-water-rights)
5. [UserConstraint and PAMPL Files](#5-userconstraint-and-pampl-files)
   - [Run-time options](#54-run-time-options-amplmoduleparam)
6. [Laja Agreement (Convenio del Laja)](#6-laja-agreement-convenio-del-laja)
7. [Maule Agreement (Convenio del Maule)](#7-maule-agreement-convenio-del-maule)
   - [Hard-first rules (--rules-mode)](#76-hard-first-rules---rules-mode)
   - [Sign form (--irrigation-sign-form)](#77-sign-form---irrigation-sign-form)
   - [Deliveries limited by the available water](#78-deliveries-limited-by-the-available-water)
8. [PLP-to-gtopt Name Mapping](#8-plp-to-gtopt-name-mapping)
9. [PLP vs GTOpt LP Comparison](#9-plp-vs-gtopt-lp-comparison)
   - [LP Variable Naming Conventions](#90-lp-variable-naming-conventions)
   - [Coefficient Scaling](#90b-coefficient-scaling)
   - [Reservoir Balance Comparison](#97-reservoir-balance-comparison-stage-1-block-1-dur7h)
   - [Objective Coefficient Comparison](#98-objective-coefficient-comparison-laja-march)
   - [Volume Right Bounds Comparison](#99-volume-right-bounds-comparison-march)
10. [Known Simplifications and Gaps](#10-known-simplifications-and-gaps)
    - [Agreement text vs PLP: difference table and options](#106-agreement-text-vs-plp-difference-table-and-options)
    - [Averaging periods and kinds of stage](#107-averaging-periods-and-kinds-of-stage)
11. [Configuration and Usage](#11-configuration-and-usage)
12. [See Also](#12-see-also)

---

## 1. Legal and Historical Context

### 1.1 Overview

Chile's major hydroelectric systems share water with agricultural
irrigation under legally binding agreements signed decades before the
modern electricity market.  These agreements constrain how much water a
hydro operator can turbine, divert, or store, depending on reservoir
volume, season, and accumulated rights usage.

The agreement texts (public acts), their updates and the analysis
behind the model are collected in
[`irrigation/README.md`](irrigation/README.md).

gtopt currently models two agreements:

| Feature | Laja Agreement | Maule Agreement |
|---------|----------------|-----------------|
| Year signed | 1958 (updated 2017) | 1947 (updated 1983) |
| Parties | DOH + ENDESA (now Enel) | DOH + ENDESA/Colbun |
| Primary reservoir | Laguna del Laja (~6,000 hm³) | Lago Maule + Colbun + Invernada |
| Regulation horizon | Multi-annual (unique in Chile) | Annual / seasonal |
| Irrigation area | ~117,000 ha (Biobio region) | ~90,000+ ha (Maule region) |
| Hydroelectric capacity | ~1,150 MW (El Toro + 4 cascade) | ~800 MW (Colbun + Machicura) |
| Key mechanism | 4-zone piecewise-linear rights | 3-zone proportional allocation |

### 1.2 Laja Agreement — Legal Background

The Convenio del Laja governs the allocation of water from Laguna del
Laja between hydroelectric generation (El Toro, 450 MW) and irrigation
of approximately 117,000 hectares in the Biobio region.

The reservoir volume is divided into **4 zones**, each with different
allocation factors for three rights categories:

- **Derechos de Riego** (irrigation rights) — priority water for
  agriculture, active primarily Sep–Mar
- **Derechos Eléctricos** (electrical rights) — water available for
  hydroelectric generation year-round
- **Derechos Mixtos** (mixed rights) — shared allocation with
  season-dependent usage

The total rights for each category are computed as a piecewise-linear
function of reservoir volume:

```
Rights(V) = Base + Σᵢ [ Factorᵢ × min(Vᵢ, Widthᵢ) ]
```

At the start of each irrigation season (December 1, per Article 1 of
the 2017 Acuerdo; PLP `INICIOTEMP`), volume rights are
**re-provisioned** based on current reservoir volume.  A fourth category,
**Gasto Anticipado** (anticipated discharge), allows early extraction of
future irrigation rights during September–November; its counter resets
at the start of that window (PLP `INICIOANTIC`, September).

Three **economy accumulators** (ENDESA, Reserve, Alto Polcura) track
unused rights that carry forward across years.

### 1.3 Maule Agreement — Legal Background

The Convenio del Maule governs water allocation from the Laguna del
Maule / Colbun system between ENDESA/Colbun (electric generation) and
irrigators (~90,000+ ha in the Maule region).

The **Laguna del Maule** volume is divided into **3 operational
zones** (PLP's `IVMUTIL` state tracks `vol(LMAULE)`,
`genpdmaule.f:326-329` — the 1947 convenio predates Colbun; Colbun's
volume only drives the separate cota-425 extraction rule):

1. **Reserva Extraordinaria** (bottom, 0–129 hm³): No extraction rights
   for either party — PLP enforces it as a hard floor on the lake
   volume (`vmutil ≥ VReservaExtraord`, `genpdmaule.f:930-931`), not by
   closing the rights
2. **Reserva Ordinaria** (middle, 129–581 hm³): Proportional allocation
   — typically 20% electric / 80% irrigation
3. **Zona Normal** (top, above 581 hm³): Full extraction rights for both
   parties

Additional elements include:

- **Resolución 105** (DGA, 1983): Mandatory minimum ecological flow at
  the Melado river junction point, year-round
- **La Invernada**: Auxiliary reservoir with winter storage/bypass
  decisions and an economy accumulator
- **Bocatoma Cañelón**: Physical intake point with associated costs
- **Districts**: Proportional allocation of irrigation flow among
  withdrawal districts (7+ districts with fixed percentage shares)

---

## 2. Architecture Overview

### 2.1 Design Principle

Rights entities are **not part of the physical hydro topology**.  They
create their own LP variables and constraints, and couple to physical
elements (reservoirs, junctions) through explicit references:

```
  ┌─────────────────────────────────────────────────────────┐
  │              PHYSICAL DOMAIN (hydro topology)            │
  │   Reservoir ──► Waterway ──► Turbine ──► Generator      │
  │      │ volume                                            │
  └──────┼──────────────────────────────────────────────────┘
         │ volume drives bound_rule
         ▼
  ┌─────────────────────────────────────────────────────────┐
  │              RIGHTS DOMAIN (water rights accounting)     │
  │                                                          │
  │   FlowRight ────► UserConstraint (flow partition)        │
  │       │                                                  │
  │       ▼                                                  │
  │   VolumeRight (accumulated extraction, state variable)   │
  │       │                                                  │
  │       ▼                                                  │
  │   bound_rule (volume-dependent dynamic bounds)           │
  └─────────────────────────────────────────────────────────┘
```

### 2.2 Entity Summary

| GTOpt Entity | Purpose | PLP Equivalent |
|---|---|---|
| **FlowRight** | Flow-based right (m³/s) per block | IQ* variables (IQDR, IQDE, IQMNE, etc.) |
| **VolumeRight** | Volume-based right (hm³) across stages | IV* variables (IVDRF, IVDEF, VMGEMF, etc.) |
| **UserConstraint** | Proportional allocation, identities | Percentage splits, flow partitions |
| **RightBoundRule** | Volume-dependent dynamic bounds | PLP `FijaLaja`/`FijaMaule` bound modification |
| **OperationTable** | Values set between stages from the state and the inflows (§3.6) | What `FijaLajaM`/`FijaMaule` compute before each solve |

---

## 3. FlowRight — Flow-Based Water Rights

### 3.1 Concept

A FlowRight represents a consumptive flow entitlement at a point in the
hydro network.  It creates LP flow variables per block with two operating
modes:

- **Fixed mode** (default): `lowb = uppb = discharge` — the flow is
  fixed to the required extraction rate
- **Variable mode**: When `fmax > 0` and `discharge = 0`, bounds are
  `[0, fmax]` — the optimizer decides the flow

### 3.2 Key Fields

| Field | Type | Description |
|-------|------|-------------|
| `target` | OptTBRealFieldSched | Soft kink [m³/s]: below it `fcost` applies, above it `uvalue` (legacy alias `discharge`) |
| `fmin` | OptTBRealFieldSched | Hard lower bound on the served flow [m³/s] (default 0) |
| `fmax` | OptTBRealFieldSched | Hard upper bound [m³/s].  Default: `target` when set, else `fmin` |
| `junction_a` | OptSingleId | Source junction: consumptive withdrawal point |
| `direction` | OptInt (+1/-1) | Sign in UserConstraint flow balance |
| `flow_mode` | OptName | `per_block` (default), `stage_average` (kink and costs on the stage-average flow `qeh`, PLP "H" variables), `stage_uniform` (one flow per stage).  The legacy `use_average: true` maps to `stage_average` |
| `fcost` | OptTBRealFieldSched | Penalty for flow below `target` [$/m³/s·h].  When unset, the global `hydro_spill_cost` (alias `hydro_fail_cost`) applies only to blocks with `target > 0` |
| `uvalue` | OptTBRealFieldSched | Value of flow above `target` [$/m³/s·h] (formerly `use_value`; JSON no longer accepts that key, PAMPL still resolves it).  When unset, the global `hydro_use_value` applies only to a right that withdraws water (`junction_a` set) or to blocks with `target > 0` |
| `bound_rule` | Optional | Volume- or month-dependent dynamic bound on flow (`axis`: `reservoir_volume` or `stage_month`) |
| `fmin_table` / `fmax_table` | OptName | Operation-table output (`table.output`) that sets the bound of the stage [m³/s]; not together with a rule, `fcost` or `uvalue` (§3.6) |
| `junction_b` | OptSingleId | Return point: carry mode (`consumptive: false`) and/or the opt-in bypass |
| `consumptive` | OptBool | `false` returns the served flow to `junction_b` |
| `use_bypass` | OptBool | Opt-in pass-through arc `junction_a → junction_b` (`bypass_sol`) |
| `bypass_cost` / `bypass_fmax` | OptReal | Bypass cost [$/m³/s·h] and capacity [m³/s] |

### 3.3 LP Variables and Constraints

**Per block `b`:**

| Variable | Bounds | Objective | Condition |
|----------|--------|-----------|-----------|
| `frt_flow` | [lowb, uppb] | `-uvalue / scale_obj` | Always |
| `frt_fail` | [0, ∞) | `+fcost / scale_obj` | If `fcost > 0` |

**Deficit coupling** (when `fcost > 0` and `target > 0`):

```
flow + fail >= target
```

This ensures the fail variable absorbs under-delivery when the flow is
constrained by junction balance or bound rules.  Without this constraint,
the fail variable would remain zero (dead variable).

**Stage-average variable** (when `flow_mode = stage_average`):

```
qeh = Σ_b [ flow(b) × dur(b) / dur_stage ]
```

This mirrors PLP's "H"-suffix variables (IQDRH, IQDEH, etc.) that
compute duration-weighted stage averages.

### 3.4 Junction Coupling

When `junction_a` is set, the flow is subtracted from the junction
balance row (consumptive withdrawal):

```
junction_balance_row[flow_col] = -1.0
```

A `junction_b` alone opens no extra water path.  The pass-through
`bypass` column (−1 at `junction_a`, +1 at `junction_b`, bounded by
`bypass_fmax`) is built only on explicit opt-in (`use_bypass: true`,
or `bypass_cost` / `bypass_fmax` set) and is written as
`FlowRight/bypass_sol`, so junction balances close from the output.

### 3.5 Bound Rule (Volume-Dependent Bounds)

The optional `bound_rule` defines a piecewise-linear function mapping
reservoir volume to maximum allowed flow:

```json
{
  "bound_rule": {
    "reservoir": "ELTORO",
    "segments": [
      {"volume": 0,    "slope": 0.00, "constant": 570},
      {"volume": 1200, "slope": 0.40, "constant": 90},
      {"volume": 1900, "slope": 0.25, "constant": 375}
    ],
    "cap": 5000
  }
}
```

During `update_lp()`, the bound is re-evaluated and the flow column
bounds are updated accordingly.  A `target` is owed only up to the cap:
the effective target `min(target, cap)`, its shortfall and its excess
are recomputed from the input `target` with every new cap.  FlowRight and VolumeRight evaluate the
rule at the **stage-start** volume (the predecessor's solved `efin`, or
the propagated `eini` bound) — the volume PLP's zone tests read
(`VarMaulePrev(IVMUTIL)`, `genpdmaule.f:757`; `VolIni`,
`genpdlajam.f:575`).  An unsolved predecessor state is never read as an
empty reservoir: `StateVariable` carries an explicit "solved" flag.

Because the bound is a (possibly step) function of the state that the
Benders cuts never see, SDDP / cascade runs with these rules can show a
negative gap (LB > UB).  gtopt warns once at validation; see
[SDDP §8.1](methods/sddp.md#81-hydrothermal-coordination-with-non-convex-irrigation-rules)
for the option that silences it and the linear-envelope remedy.

### 3.6 Operation Tables (`operation_table_array`)

A bound rule reads one state and gives one bound.  The agreements need
more: a class of the stage that depends on the inflow and on the volume, a
balance set in January, a value of the previous stage.  An **operation
table** computes such values, in order, at the start of each (scenario,
stage), as PLP does in `FijaMaule` / `FijaLajaM`:

| Part | Content |
|------|---------|
| `params`, `per_stage` | Numbers of the agreement, constant or one per stage |
| `inputs` | Reservoir volume, seepage at that volume, inflow of the stage, balance of a right, an output or a solved flow of the previous stage |
| `outputs` | Named expressions; a table reads the outputs of the tables before it |

The rest of the model takes an output by its name:

| Used by | Field | Effect |
|---------|-------|--------|
| FlowRight | `fmin_table`, `fmax_table` | Bounds of the stage [m³/s] |
| VolumeRight | `start_set_if`, `start_set`, `start_add` | Balance at the stage start [hm³] |
| UserConstraint | `operation_table('table').output` | Right-hand side |

The tables of an agreement travel in its own file, next to its rights
(`laja_water_rights.json`, `maule_water_rights.json`).  They add no
variable or row, and the cuts treat their values as constants, like a
bound rule.  Fields, sources and expressions:
[input data §3.46](input-data.md#346-operation-table).

---

## 4. VolumeRight — Volume-Based Water Rights

### 4.1 Concept

A VolumeRight models accumulated volume entitlements (hm³) from
reservoirs.  It acts as a "dummy reservoir" (StorageLP pattern) for
rights accounting, tracking cumulative extraction across stages with
SDDP state-variable coupling.

### 4.2 Key Fields

| Field | Type | Description |
|-------|------|-------------|
| `reservoir` | OptSingleId | Physical source reservoir |
| `right_reservoir` | OptSingleId | Parent VolumeRight (hierarchical) |
| `emin` / `emax` | OptTRealFieldSched | Volume bounds [hm³] |
| `eini` | OptReal | Initial accumulated volume [hm³] |
| `demand` | OptTRealFieldSched | Required delivery per stage [hm³] |
| `fmax` | OptTBRealFieldSched | Maximum extraction rate [m³/s] |
| `fail_cost` | OptReal | Penalty for unmet volume demand [$/hm³] |
| `reset_month` | Optional | Month when rights are re-provisioned |
| `reset_at_start` | OptBool | Re-provision also when the horizon starts in `reset_month` (unset: only without an `eini`) |
| `reset_monthly` | OptBool | Re-provision at every new calendar month |
| `reset_value` | OptReal | Explicit provision at reset [hm³] (e.g. 0 for an up-counter) |
| `reset_debit_right` / `reset_credit_right` | OptSingleId | Right debited from / credited to the provision at reset |
| `reset_debit_mode` | Optional | `spent` (default: debit = up-counter g, `eini + g = provision`) or `remaining` (debit = allowance a = A − g, A = debit `emax`, `eini − a = provision − A`; reservoir sign in SDDP cuts) |
| `bound_rule` | Optional | Volume-dependent dynamic bound |
| `start_set_if` / `start_set` | OptName | Operation-table outputs: when `start_set_if` is not 0 the stage starts at `start_set` [hm³] and the incoming balance is dropped (zero cut slope).  Replaces the `reset_*` fields and the rule |
| `start_add` | OptName | Operation-table output: volume added to the stage-start balance [hm³] |
| `start_set_volume` / `start_set_slope` | OptName | Reservoir whose stage-start volume `start_set` follows, and the operation-table output d(`start_set`)/d(volume) [hm³/hm³]; give both or neither. Same stage solution, but the SDDP cuts see that more water in the lake grants a larger right |
| `saving_rate` | OptTBRealFieldSched | Economy deposit rate [m³/s] |
| `forfeit` | OptBool | Free disposal of unused rights (default false) |
| `flow_conversion_rate` | OptReal | m³/s·h → hm³ (default 0.0036) |

### 4.3 LP Formulation

**Storage balance per block:**

```
vol(b) = vol(b-1) + fcr × dur(b) × saving(b) / escale
                   - fcr × dur(b) × extraction(b) / escale
```

Where `fcr = 0.0036 hm³/(m³/s·h)` is the flow conversion rate.

**Free disposal (`forfeit: true`):** a zero-cost `forfeit(b) >= 0`
column enters the balance with the extraction's coefficient, so unused
rights can be dropped — the rights analogue of a free spillway.  Without
it a depletion ledger sitting at its cap (`eini = emax`, right unused)
is a degenerate vertex: the cap and the zero-extraction bound both bind
and the solver may return any balance dual in `[-c, 0]`; a cap below the
incoming volume (`emax < eini`) even forces costly use, with a unique
negative dual.  An SDDP cut then carries the negative slope upstream
(2-year national case: 100 % of the cut coefficients on
`maule_vol_gasto_riego_temp` were negative).  With disposal the state value is provably `>= 0`; it
is primal-neutral because dropping a permission never helps.  The Laja
and Maule templates set it on every depletion ledger, never on
up-counters (`reset_value`, the anticipado) or economies (`saving_rate`),
where disposal would erase a debt.  "Primal-neutral" holds only while no
row FORCES the use of the right: in the Laja partition the El Toro
generation equals the sum of the rights, so a full lake needs the rights
that an earlier stage dropped, and the January forward solve became
infeasible.  `unused_rights = keep` (the `plp` model) emits
`forfeit: false`, as in PLP.

**Demand constraint per stage** (if `demand > 0`):

```
Σ_b [ fcr × dur(b) × extraction(b) ] + fail >= demand / escale
```

**Reset at `reset_month`:**
When the stage month matches `reset_month`, the VolumeRight is
re-provisioned.  With a `bound_rule`, the new initial volume is computed
from the piecewise-linear function evaluated at the physical reservoir's
current volume.  Without a bound rule, the volume resets to `emax`.

The first stage of the horizon keeps the `eini` of the case even when it
falls in `reset_month`: that value already is the state of that date (PLP
resets only for `IEta > 1`).  `reset_at_start = true`, or
`--irrigation-option first_stage_reset=provision` for every seasonal
ledger of an agreement, re-provisions there too.  The accounts of the 2025
Colbún savings agreement and its 1 September snapshot always do: they are
events of a date, not PLP ledgers.

### 4.4 Coupling

- **Physical reservoir**: Extraction subtracted from reservoir energy
  balance (consumptive outflow)
- **Parent VolumeRight**: When `right_reservoir` is set, extraction
  couples to the parent's energy balance (hierarchical rights)
- **SDDP state variable**: Volume carried across phases via state
  variable linking (backward cuts capture irrigation opportunity cost)

---

## 5. UserConstraint and PAMPL Files

### 5.1 Role in Irrigation Agreements

UserConstraints express the inter-right relationships that cannot be
captured by individual FlowRight or VolumeRight entities:

- **Flow partitions**: Total turbine flow = sum of extraction rights
- **Percentage allocations**: Ordinary reserve split (20% electric / 80%
  irrigation)
- **District proportional allocation**: Each district receives a fixed
  percentage of total irrigation flow
- **Balance equations**: La Invernada inflow/outflow balance

A row may also read a value set between stages, as
`operation_table('table').output` in its right-hand side (§3.6).  The
agreement files do not need it: their tables act through the bounds and
the stage-start balances of the rights.

### 5.2 PAMPL File Format

**Warning: user constraints can break the LP.**  A user row can bring
numerical problems (coefficients of very different size, mixed units),
singularity or degeneracy (rows that repeat or depend on the built-in
balances) and infeasibility.  Before adding one:

1. write it in physical units and let gtopt scale the columns;
2. prefer an inequality, and never restate a balance the model has;
3. make it soft with a `penalty` in the range of the other costs;
4. test on a small case and check the `LP_QUALITY` lines and kappa.

See
[User constraints in LP numerics](methods/lp-numerics.md#68-user-constraints)
for the reasons and a real incident.

Constraints are defined in `.pampl` files (pseudo-AMPL) with
parameterized Jinja2 templates:

```pampl
# Flow partition: total generation = sum of extractions
constraint laja_particion_derechos "Flow partition":
  flow_right('laja_q_turbinado').flow
    = flow_right('laja_der_riego').flow
    + flow_right('laja_der_electrico').flow
    + flow_right('laja_der_mixto').flow
    + flow_right('laja_gasto_anticipado').flow;

# Parameters
param vol_muerto = 0;
param irr_base = 570;
param irr_factor_1 = 0.00;
```

### 5.3 Multi-File Support

The `user_constraint_files` (plural) field in `System` supports loading
multiple PAMPL files independently:

```json
{
  "system": {
    "user_constraint_files": [
      "laja.pampl",
      "maule.pampl"
    ]
  }
}
```

Each file is parsed separately with auto-incremented UIDs to avoid
collisions.  This keeps each agreement self-contained.

`plp2gtopt --expand-water-rights` writes each agreement as a
**self-contained pair**: `<tag>_water_rights.json` holds every element of
the agreement (its `flow_right_array`, `volume_right_array`,
`operation_table_array`, …, and
`user_constraint_files: ["<tag>.pampl"]`), `<tag>.pampl` its rules, and
the main case JSON names the fragments in `system.system_files`.  The
main JSON keeps only the physical system: references go from the
agreement files to it, never the reverse, so dropping a pair leaves a
complete case.  The cascade uses that to run its warm-up levels without
the agreements (`exclude_files`, see
[Cascade §2.7](methods/cascade.md#27-leaving-case-files-out-of-a-level)).

See [User Constraints — Syntax Reference](user-constraints.md) for the
complete constraint expression syntax.

### 5.4 Run-time options (`ampl.<module>.<param>`)

A PAMPL file may declare a module and expose numbers as run-time options
(`param p >= 0, default v;`), set by `options.ampl`, `--set
ampl.<module>.<param>=v` or a cascade level's `ampl` map (precedence:
default < case JSON < CLI < level).  Syntax, checks and the folded-param
rule: [User Constraints — Run-time options](user-constraints.md#run-time-options-module-and-default-params).

What `gtopt_expand` emits today (first step):

- Under `irrigation_sign_form = balance_cost` (the cascade form)
  `laja.pampl` starts with `module conv_laja;` and `maule.pampl` (also
  the Machicura variant, which includes it, and the 2025 savings rows
  appended to it) with `module conv_maule;`.  Their params are then
  stored as `conv_laja.<param>` / `conv_maule.<param>`.  `legacy` output
  is byte-identical (no module line).
- With the operation tables, `maule.pampl` declares three options:
  `cuenta_vertimiento` (default 0) counts the emergency spill of the lakes
  in the delivery and Armerillo flows, as PLP does, and `descuenta_elec` (default: the plpmaulen
  flag) takes the electric extractions off the Armerillo flow.
  `margen_piso` (hm³, default 0.01) raises the 129 hm³ floor of Laguna del
  Maule a little.  At the floor the water and the unused ordinary rights
  reach zero together, so the scarcity value has two valid duals (water
  or rights) and the solver picks one; the margin makes the water value
  unique.  `--set ampl.conv_maule.margen_piso=0` returns to the exact floor.
- No other agreement number is an option yet.  The params of these files are
  documentation only: no row references one by name.  The numbers reach
  the rows as literals rendered by Jinja (e.g. `pct_elec_reserva / 100`
  in the IVMDOEF rows), and the agreement costs and caps are FlowRight /
  VolumeRight JSON fields, which cannot reference a param.  Turning a
  literal into a `default` param changes the rendered text of every
  case, so it is done item by item (candidates: `pct_elec_reserva`,
  `pct_riego_reserva`, `v_reserva_extraord`, `vol_max`).  A `default`
  param that no row reads would be an option that changes nothing, so
  none is declared until a row uses it.
- The savings-return switch of the design (`param retorno_duro binary`
  plus a row `flow >= retorno_duro * ret_target`) is **not** emitted.
  The current hard / soft return (`maule_savings_return`, above) is two
  structures: hard is `fmin = fmax` plus the balance-floor rows
  `maule_ahorro_resguardo_devolucion_k`, with no penalised column; soft
  is a `target` with a priced shortfall and no floor.  The switch form
  needs the soft JSON in both cases, so the hard default would carry
  the priced shortfall column (a penalty the hard form avoids, and the
  house rule is hard first, no added penalty).  The converter also
  derives other rows from the hard decision (the fixed physical return
  that feeds the 422.3 m reachability rows of A25 §6 and the balance floor),
  so a run-time flip to soft would leave them computed for the hard
  case.  It stays a conversion-time option.  When a hard row can make a
  hydrology infeasible, the preferred relaxation is the ecological-flow
  form (a bound capped by the natural inflow, FlowRight `fmin_rule`
  axis `inflow`), a penalty only when that cannot express it.

TODO (later phases): a `tighten up|down` attribute on an option so a
level override that relaxes the model warns that inherited cuts may not
be valid lower bounds; the effective `ampl` map in the cut-file metadata;
symbolic `penalty` / `slack_max` (resolved at LP build, so a level may
set them); `"ampl:<module>.<param>"` references in JSON scalar fields.

---

## 6. Laja Agreement (Convenio del Laja)

### 6.1 Entity Diagram

```
                     Laguna del Laja (~6,000 hm³)
                              |
                     [tunnel / waterway]
                              |
                              v
                      El Toro (450 MW)
                              |
                 +────────────v─────────────+
                 |    UserConstraint         |
                 | laja_particion_derechos   |
                 |    qgt = qdr+qde+qdm+qga |
                 +──┬───┬───┬───┬───────────+
                    |   |   |   |
        +-----------+   |   |   +----------+
        |               |   |              |
        v               v   v              v
  laja_der_riego  laja_der_  laja_der_  laja_gasto_
    (irrigation)  electrico    mixto    anticipado
     (qdr)          (qde)     (qdm)      (qga)
        |               |   |              |
        v               v   v              v
  [VolumeRight]   [VolumeRight]      [VolumeRight]
  laja_vol_       laja_vol_          laja_vol_
  der_riego       der_electrico      der_mixto
   (IVDRF)          (IVDEF)           (IVDMF)
```

### 6.2 FlowRight Entities

| Name | Purpose | Direction | Use Average | Costs |
|------|---------|-----------|-------------|-------|
| `laja_q_turbinado` | Total turbine flow | +1 (supply) | Yes | — |
| `laja_der_riego` | Irrigation rights | -1 (demand) | Yes | usage: `-cost_irr_uso` (uvalue) |
| `laja_der_electrico` | Electrical rights | -1 (demand) | Yes | usage: `-cost_elec_uso` (uvalue; PLP CQVar(IQDE)) |
| `laja_der_mixto` | Mixed rights | -1 (demand) | Yes | usage: `-cost_mixed_uso` (uvalue) |
| `laja_gasto_anticipado` | Anticipated discharge | -1 (demand) | Yes | usage: `-cost_antic_uso` (uvalue) |
| `{district}_{category}` | District withdrawal | -1 (demand) | No | fail: `cost_irr_ns × cost_factor × monthly` |

> PLP has **no** non-served costs on the main rights flows — its only
> deficit penalties are the per-retiro slacks (`CRiegoNSEta ×
> FRiegoCost`).  The rights flows instead carry positive *usage* costs
> (`CQVar(IQDR..IQGA)`, `genpdlajam.f:163-165`), which GTOpt expresses
> as negative `uvalue` on a target-0 kink.

### 6.3 VolumeRight Entities

| Name | Purpose | Reset | Bound Rule | Economy |
|------|---------|-------|------------|---------|
| `laja_vol_der_riego` | Irrigation volume | December (debits anticipado) | 4-zone piecewise + mixed transfer | No |
| `laja_vol_der_electrico` | Electrical volume | December | 4-zone piecewise | No |
| `laja_vol_der_mixto` | Mixed volume | December | Per-zone step (30 → 0) | No |
| `laja_vol_gasto_anticipado` | Anticipated up-counter | September (to 0) | None (fills via saving = qga) | No |

> **December debit** (PLP `genpdlajam.f:234-239`): the riego december
> provision row is `eini + vgaf = Rights(V)` — anticipated Sep–Nov
> spending reduces the season's provision.  **Mixed transfer**
> (`genpdlajam.f:647-649`): above the lower cushion the 30 hm³ mixed
> base moves to irrigation (`DerRiego += 30×(1−FMixto)`), making the
> emitted rights match the 2017 Acuerdo's Tabla 1 exactly.
| `laja_vol_econ_endesa` | ENDESA economy | None | None | Yes (saving) |
| `laja_vol_econ_reserva` | Reserve economy | None | None | Yes (saving) |
| `laja_vol_econ_polcura` | Alto Polcura economy | None | None | Yes (saving) |

### 6.4 Volume Zone Formula

```
  Rights
  (m³/s)
  5000 ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ cap
       │                                        ╱
  1125 │ · · · · · · · · · · · · · · · · · · ·╱ (V=3000)
       │                                    ╱
       │                             slope=0.25
       │                           ╱
   638 │ · · · · · · · · · · · ·╱
       │                slope=0.40
   570 │▓▓▓▓▓▓▓▓▓▓▓▓▓▓╱
       │  slope=0.00 ╱
       └────────────┼───────┼────────┼──────────── V (hm³)
       0          1200    1370     1900          5582
              Zone 1  │Zone 2│ Zone 3 │   Zone 4
```

### 6.5 Operation Table

With `operation_tables = tables` (default of both models)
the zone formula and the December reset are in one table, `laja_eltoro`,
instead of the bound rules and `reset_month` of §6.3:

| Output | Unit | Used by |
|--------|------|---------|
| `derechos_set` | 0 / 1 | `start_set_if` of the three rights below |
| `der_riego` | hm³ | `laja_vol_der_riego.start_set`, less the water taken in advance (`reset_debit_right`) |
| `der_electrico` | hm³ | `laja_vol_der_electrico.start_set` |
| `der_mixto` | hm³ | `laja_vol_der_mixto.start_set` |
| `q_defm` | m³/s | `laja_qdefm`: `fmin_table` and `fmax_table` |

### 6.6 UserConstraints

| Name | Expression |
|------|-----------|
| `laja_particion_derechos` | `flow_right('laja_q_turbinado').flow = flow_right('laja_der_riego').flow + flow_right('laja_der_electrico').flow + flow_right('laja_der_mixto').flow + flow_right('laja_gasto_anticipado').flow` |

---

## 7. Maule Agreement (Convenio del Maule)

### 7.1 Entity Diagram

```
  Laguna del Maule          Rio Maule tributaries
       |                           |
       v                           v
  +---------+  +----------+  +----------+  +-----------+
  | Cipreses |  |Invernada |  | Melado   |  |  Colbun   |
  +---------+  +----------+  +----------+  +-----------+
       |            |              |              |
       v            v              v              v
  maule_gasto    invernada    maule_gasto    maule_
  _normal_elec   _embalsar    _ordinario_   resolucion
    (IQMNE)      (IQHINV)    elec (IQMOE)  _105 (IQR105)
       |            |              |              |
       v            v              v              v
  [VolumeRight]  [VolumeRight]  [VolumeRight]  [fixed]
  monthly/annual  economy       reserve
```

### 7.2 FlowRight Entities

| Name | Purpose | Direction | Use Average | Costs |
|------|---------|-----------|-------------|-------|
| `maule_gasto_normal_elec` | Normal electric | -1 | Yes | fail: `penalizador_1` |
| `maule_gasto_normal_riego` | Normal irrigation | -1 | Yes | fail: `costo_riego_ns`, value: `valor_riego` |
| `maule_gasto_ordinario_elec` | Ordinary reserve electric | -1 | Yes | — |
| `maule_gasto_ordinario_riego` | Ordinary reserve irrigation | -1 | Yes | value: `valor_riego` |
| `maule_compensacion_elec` | ENDESA compensation | -1 | Yes | — |
| `maule_resolucion_105` | Minimum ecological flow | -1 | No | fail: `costo_riego_ns_res105` |
| `invernada_deficit` | Invernada deficit flow | +1 | No | — |
| `invernada_sin_deficit` | Invernada no-deficit flow | +1 | No | — |
| `invernada_caudal_natural` | Invernada natural inflow | +1 | No | — |
| `invernada_embalsar` | Invernada storage | -1 | No | value: `costo_embalsar` |
| `invernada_no_embalsar` | Invernada bypass | -1 | No | value: `costo_no_embalsar` |
| `maule_bocatoma_canelon` | Cañelón intake | -1 | No | value: `costo_canelon` |
| `retiro_*` (per district) | District withdrawal | -1 | No | — |

### 7.3 VolumeRight Entities

| Name | Purpose | Reset | Reservoir |
|------|---------|-------|-----------|
| `maule_vol_gasto_elec_mensual` | Monthly electric accumulator | January | Colbun |
| `maule_vol_gasto_elec_anual` | Annual electric accumulator | June | Colbun |
| `maule_vol_gasto_riego_temp` | Seasonal irrigation accumulator | June | Colbun |
| `maule_vol_compensacion_elec` | ENDESA compensation volume | None | Colbun |
| `maule_vol_reserva_ord_elec` | Extraordinary reserve electric | None | Colbun |
| `maule_vol_reserva_ord_riego` | Extraordinary reserve irrigation | None | Colbun |
| `invernada_vol_econ` | La Invernada winter economy | None | Invernada |

### 7.4 Operation Tables

With `operation_tables = tables` (default of both models)
five small tables replace the bound rules and the resets of the rights
they set.  They are evaluated in this order:

| Table | Reads | Sets |
|-------|-------|------|
| `maule_regimen` | Laguna del Maule volume, its own regime in the previous stage | Normal or ordinary regime (caps of the normal, ordinary and compensation flows); ordinary-reserve balances on entering the reserve and every January; start of the irrigation season |
| `maule_riego` | Inflows, Invernada seepage, reserve balance | `q_def` (`QDefRiego`) and the inflow that accrues reserve rights, `q_reserva` |
| `maule_compensacion` | Compensation and annual electric balances, lake spill of the previous stage | January provision less the spill; at the cap the balance is set |
| `maule_invernada` | Inflows, seepage, solved flows of the previous stage | Deficit class (which release is open) and the economies |
| `maule_colbun_425` | Colbún volume | Extraction cap below cota 425 (only when the case has that rule) |

### 7.5 UserConstraints

| Name | Expression | Purpose |
|------|-----------|---------|
| `invernada_balance` | `deficit + sin_deficit + caudal_natural = embalsar + no_embalsar` | Invernada flow balance |
| `maule_pct_ordinario_elec` | `elec_ord <= pct% × (elec_ord + irr_ord)` | Electric share cap in ordinary zone |
| `maule_pct_ordinario_riego` | `irr_ord <= pct% × (elec_ord + irr_ord)` | Irrigation share cap in ordinary zone |
| `dist_retiro_*` | `district.flow {<= or =} pct% × normal_irrigation` | Per-district proportional allocation |

### 7.6 2025 agreements (opt-in, alongside the 1947 Convenio + Res. 105)

Two later agreements run on top of §7.1–7.4 without replacing it, and
only when `plp2gtopt --expand-water-rights --maule-agreements FILE` (or
`gtopt_expand maule` with an `agreements` block) is given; without the
file the Maule output is byte-identical.  Full clause → primitive
mapping, options and PLP discrepancies:
[maule_savings_2025_design.md](irrigation/analysis/maule_savings_2025_design.md).

- **Colbún–Pehuenche–JVRM savings / return 2025–2035**
  ([source](irrigation/sources/2025-08-29_Acuerdo_Ahorro_Devolucion_JVRM_Pehuenche_Colbun_2025-2035.pdf)):
  FlowRights `maule_ahorro_deposito` / `maule_ahorro_devolucion` coupled
  into the `maule_armerillo_105` row, VolumeRight `maule_vol_ahorro`
  (×0.98, cap ≤ 250 hm³, zeroed in May: no carry-over), Volumen
  Pehuenche `maule_vol_ahorro_pehuenche` (factors 0.7 / 1.0 / 1.6 with a
  COLBUN bound_rule gate at V(422.3 m)), 1 Sep snapshot
  `maule_vol_lmaule_1sep` feeding the deficit caps, Colbún ≥ 422.3 m
  net of the savings, optional planned saving `target_volume`.
  The savings are the irrigators' right: the LP does not time their
  use.  Accumulation defaults to the conservative electrical planning
  assumption (`savings_accumulation: max_allowed`: each saving month at
  its cap until 250 hm³ credited, taken out of the irrigators'
  immediate right, the water staying in Colbún); `savings_near_term:
  reported` loads the current season's reported state and JVRM plan
  (`savings_state`).  By default the return is exogenous (`return_mode: exogenous`),
  physical (`return_release: physical`: a forced discharge from Colbún
  at one constant rate per stage) and levelled (`return_profile:
  level`: q = available balance / window to 30 Apr, capped month by
  month by `return_pct` × the Res. 105 curve).  Reported actuals are
  fixed, manual `return_projections` come next, the constant fill takes
  the rest; the shortfall is priced and reported, never silent.
  `savings_seepage` defaults to `none`: A25 §4.2's ×0.98 already covers
  "evaporación e infiltración"; `proportional` (opt-in) debits the
  savings' stage-start share of Colbún's LP seepage.
- **DOH–Enel upper-portion seasonal agreement**
  ([source](irrigation/sources/2025-12-29_Acuerdo_Operacion_Porcion_Superior_Laguna_Maule_2024-2025.pdf)):
  ledger `maule_doh_enel_gen_ordinaria` (120 hm³ Apr–Dec charged with the
  Laguna del Maule electric rights) and the stage-scope mixed-use rows
  `maule_doh_enel_uso_mixto_s<stage>` on the La Invernada release (never
  an economía: no ledger reads it).

Everything is VolumeRight / FlowRight / bound_rule / UserConstraint
(PAMPL).  The one C++ change: a `stage_uniform` FlowRight is visible to
PAMPL as `flow` (the constant-rate physical return).

### 7.6 Hard-first rules (--rules-mode)

Owner decision 2026-12-06.  An agreement obligation is a **hard** LP row
(`fmin`, a constraint without `penalty`) when the agreement text makes
it binding **and** a screen proves it deliverable in every state the
LP can reach; the rest stays accounting (a priced target whose deficit
column is still reported).  PLP's steering costs, which are not terms of
any agreement, are dropped.

| Option | Values | Effect |
|--------|--------|--------|
| `rules_mode` | `hard_first` (default), `legacy` | `legacy` = the output before 2026-12-06, byte for byte |
| `infeasible_rules` | `adjust` (default), `split` | a binding rule not provable in full: `adjust` hardens the deliverable part and keeps the agreement's deficit cost on the remainder; `split` prices the remainder at `rule_split_cost` |
| `rule_split_cost` | `0.1` | tie-breaker [$/(m³/s·h)] of `split` and of non-provable Maule trajectories |

CLI: `gtopt_expand laja|maule --rules-mode / --infeasible-rules /
--rule-split-cost`; `plp2gtopt` forwards its own options of the same
name to both expansions.  Every decision is logged, one record per rule
(kind, element, action, clause / numbers), in
`<laja|maule>_rules_screen.json` next to the PAMPL file (not written
under `legacy`).

| # | Item | Clause / evidence | `hard_first` | `legacy` |
|---|------|-------------------|--------------|----------|
| 1 | Laja district deficits (2o_reg, emergencia, saltos) | 2017 Acuerdo: the riego rights at the lowest lake state are 570 + 30 hm³ (irrigation + mixed cushion); PLP attribution cap `qdrh + qdmh + qgah <= qdefm` | per season (seasons start at the rights re-provision, `mes_inicio_riego`; the running first season has `ini_irr + ini_mixed`): if the most the season can charge (the LP's own attribution cap, netted by the tributaries + filtration with hoya-intermedia data, else GROSS with the primary included) fits under that right, `fmin = target` in the riego usage months; otherwise the categories share the right in priority order emergencia → 2o_reg → saltos and `fmin = target × share` (`adjust`: CRiegoNS deficit cost kept on the remainder; `split`: remainder at `rule_split_cost`) | deficit accounting only |
| 1 | Laja 1o_reg | served by the natural flow (tributaries + filtration), not a lake right | deficit accounting (not hardened) | same |
| 2 | Laja CQVar(IQDE) 1150 (`cost_elec_uso`) | `plplajam.dat` steering cost; no cost in the agreement text | dropped (no `uvalue` on `laja_der_electrico`) | kept |
| 2 | Laja CQVar(IQDM) 0.1 / CQVar(IQGA) 1.0 | PLP steering between the mixed / anticipado rights | kept (tie-breakers, they only order the rights) | kept |
| 3 | Maule deficits: QDRAH 1000, Res. 105 1000, ValorRiego | the deficit compensation of the 1947 Convenio / DGA Res. 105 | unchanged | unchanged |
| 4 | Savings plan row (`maule_ahorro_plan`) | A25 §4.a: the planned saving is a ceiling (the account's `emax`), not an obligation | row dropped | penalty row |
| 4 | Exogenous deposit / return schedules | A25 §4.a, §5: the return plan notified to the generators binds them; the deposits are the agreed saving | `fmin = fmax = schedule` when the deposits fit the §4.b deficit caps of the saving stages (so the balance the return draws is fixed); otherwise target + `rule_split_cost`.  The 1e7 $/hm³ time-ordered shortfall step is dropped in both cases | target + 1e7 shortfall step |
| 4 | Colbún ≥ 422.3 m by 1 Oct, net of the savings | A25 §6; the clause adds "siempre que la condición hidrológica así lo permita", but the owner made the rule hard (2026-12-10): the SDDP feasibility cuts and the elastic filter carry the dry states | hard row (no penalty; logged as `maule_colbun_422_3` / `hard`); relaxed to the hydrological upper bound only in the (scenario, end-of-September) pairs no decision can reach (logged `relaxed`; design §3.6) | priced target (`colbun_level.penalty`, default `costo_riego_ns_maule / 0.0036` $/hm³) |
| 4 | DOH–Enel mixed-use volumes from La Invernada | DOS b–d: Enel supplies the volume | hard row; a stage volume above what the release capacity (`mixed_use_fmax` or `qmax_invernada` × hours) can pass is clipped (logged) | penalty row |
| 4 | Spill deduction / seepage slacks, ordinary-generation ledger | accounting of the account balance | unchanged | unchanged |
| 5 | La Invernada CostoEmbalsar 1500 / CostoNoEmbalsar 1000 | `plpmaulen.dat` steering costs, not 1947 terms | dropped; under `invernada_rule = always` the art. 8 rule they priced is hard instead: `invernada_embalsar` closed (`fmax = max(0, inflow − filtration − qmax)` over the deficit stages: what the release capacity cannot pass stays storable) | kept, `fmax = qmax` |

Scope of the screens: they work on the agreement's own data (rights,
demands, stage calendar, release capacities).  Physical water at the
district junctions and reservoir storage are not screened here: that is
`plp2gtopt`'s rules policy (`rules_screen.json`).  A hard row that
reaches SDDP must be feasible from every incoming state; the Laja
screen therefore charges the season's maximum, not the expected
delivery, so no spending order of the ledger can starve a hard row.
Without hoya-intermedia data (the LP's gross fallback cap) the primary
alone usually exceeds the right and nothing is hardened.

### 7.7 Sign form (--irrigation-sign-form)

Owner decision 2026-12-23.  `irrigation_sign_form = balance_cost`
writes every agreement state as a **remaining balance**, with the sign
of a reservoir in the SDDP cuts (stored `val >= 0` in
`alpha + sum val * x >= rhs`: more state, lower or equal future cost),
and every objective term as a **cost** (>= 0).  Two things need it:
dropping the agreement files at the early cascade levels is a pure
relaxation, with valid cuts, only in this form; and
`sddp_options.alpha_floor_mode = auto` clamps alpha at 0 only when every
later-phase objective term is >= 0.  `legacy` is the earlier output,
byte for byte.

| Option | Values | Default |
|--------|--------|---------|
| `irrigation_sign_form` | `balance_cost`, `legacy` | `balance_cost` when `method` is a cascade (`cascade`, `cascade-reduced`), else `legacy`; an explicit value wins |

CLI: `plp2gtopt --irrigation-sign-form` (its `--method` picks the
default); `gtopt_expand laja|maule --irrigation-sign-form / --method`.

| State / term | `legacy` | `balance_cost` |
|--------------|----------|----------------|
| `laja_vol_gasto_anticipado` (PLP IVGAF) | up-counter `g`: `eini = GasAnticIni`, `saving = qga`, reset to 0 in September; December debit `eini_riego + g_in = P` | remaining allowance `a = A - g`, `A = max_anticipated`: `eini = A - GasAnticIni`, `extraction = qga`, `fmax = qmax_anticipated`, reset to `A` (`reset_value`), `forfeit: true`; December debit `eini_riego - a_in = P - A` (`laja_vol_der_riego.reset_debit_mode = remaining`) |
| Depletion ledgers (Laja riego / eléctrico / mixto, Maule monthly / annual electric, riego season, compensation) | `forfeit` only under `unused_rights = forfeit` | `forfeit: true` always (primal-neutral; without it the cap vertex gives wrong-sign state duals) |
| `invernada_vol_econ` with `ecost > 0` | `forfeit: true` | same, and checked: an `ecost > 0` without `forfeit` is an error |
| R1 Maule irrigation reward `+v` on qmnr / qmor, account qdrah priced `c` | `c*qdrah - v*qter` | row `qter + u = qdrah` (`maule_riego_no_cargado` = u, priced `c`; qdrah unpriced); `v <= c`: `(c - v)` cost on qmnr / qmor, no constant; `v > c` (cen.rar: 1100 > 1000): carrier `maule_riego_entregado`, `target = fmax = D` (the art. 2 curve `PRiegoMaule x GastoRiegoMax`, an explicit `qter <= D`), shortfall cost `v - c`, constant `(v - c) * sum dur * D`.  MACHICURA variant (no qdrah row): the carrier carries the whole `v` |
| R2 Res. 105 reward `+v105` on qa105 | `uvalue = v105` | `target = D105 = QRiego105` (= `fmax`), `fcost = v105`, constant `v105 * sum dur * D105`; the Melado deficit stays at `c105 + v105`: the rewrite is an exact constant shift, so lowering it would reopen the profit on undelivered water |
| Global `model_options.hydro_use_value` | applies | refused by `plp2gtopt` (it rewards every FlowRight with a `junction_a`) |

The target of `maule_resolucion_105` is `QRiego105` less the mandatory
part (`fmin`) of the 2025 saving `s` or physical return `r`: the rows
`qa105 + s <= curve` and `qa105 + r <= curve` already take that water
out of the delivery, so it is not a shortfall.  A saving or return that
the model chooses (`target`, no `fmin`) leaves the target as it is.

Every rewrite is exact: the LP optimum is unchanged, the objective moves
by the constants.  The constants are **never** in the LP objective;
`<laja|maule>_sign_form.json` (next to the PAMPL file) lists them per
term and stage (USD, undiscounted, per scenario) with the total
`objective_constant_usd`, to add back when gtopt's objective is compared
with PLP's.  The converter checks the invariants after the build (no
positive `uvalue`, no negative `fcost`, no up-counter, `forfeit` with
every holding cost, constants >= 0).

2025 savings balance `maule_vol_ahorro`: the A25 §6 1 Oct row reads
Colbún's own water, "without the volumes stored for irrigation"
(`V_colbun - S >= V(422.3 m)`).  Written with the state `S.efin` more
balance tightens it, so the balance is non-monotone.  Under
`balance_cost` the row uses the balance increment of the
end-of-September stage instead,

    V_colbun.efin - 0.0036 * sum_b dur_b * (saving_b - extraction_b) >= V(422.3 m)

which is exact when the balance entering that stage is provably 0: the
stage opens its saving window (Periodo de Ahorro from 1 Sep; with
monthly stages the September stage) and the balance was forfeited at
the expiry month since the previous window (or the horizon starts with
no balance).  Where the entering balance is not provably 0 (e.g.
weekly September stages, or a horizon that starts in a saving window
with a balance) the earlier row is kept and logged: the known
exception.

The balance `S` is an asset of the irrigators (the water they may
withdraw), so under `balance_cost` it may enter only rows that it
relaxes.  The legacy rows that S tightens, and their replacements:

| Legacy row | Why it is non-monotone | `balance_cost` |
|------------|------------------------|----------------|
| forced deposit, `S <= 250` | a high trial S is infeasible | `forfeit: true`: free disposal at the cap (§4.a 4°, "se ajustará a dicho valor") |
| hard return `fmin = fmax` (hard-first) | a low trial S (after a spill deduction) is infeasible; the elastic slack values S at ~1e7 USD/hm³ | `maule_savings_return` (below) |
| room `V_colbun - S <= vmax - 50` | an upper bound on V met only through the priced undeducted spill: wrong-sign Colbún cuts | dropped (S is inside V, so vmax bounds it physically; a deposit that does not fit spills and is deducted, §4.a 3°); recorded in the rules screen |

The return obligation is the irrigation item `maule_savings_return`
(`--irrigation-option maule_savings_return=hard|soft`; balance_cost
only, inert under `legacy`):

- `hard` (default): the return stays hard (`fmin = fmax` = the return
  plan) and a penalty-free floor keeps it feasible,
  `S.efin(t) >= max(0, R_rem(t) - D_rem(t))` (rows
  `maule_ahorro_resguardo_devolucion_k`): the return still due after
  stage t, less the deposits still to come, up to the next expiry.
  The hard return implies this floor.  Written locally, it binds in the
  stage of the spill deduction, so a deduction cannot drain the
  balance that a later return needs: that spill goes to the existing
  undeducted-spill slack.  More S relaxes the floor, so it is monotone.
- `soft`: the return is the plan as a target, its shortfall priced at
  the irrigation value (`spill_slack_cost`, the undeducted-spill price:
  a hm³ short and a hm³ not deducted cost the same).  There is no
  floor; this adds one penalised column.

The default is `hard`.  A25 §4.a (Periodo de Devolución) makes the
return an obligation of Colbún: the Junta informs the return plan 20
business days ahead, and "si por cualquier motivo la JVRM no hiciere
uso … hasta el 30 de abril … Colbún no estará obligado a devolver".
So Colbún is obliged until 30 April.  Binding rules are hard, and
penalties are minimised: `hard` adds no penalised column.

Dry-hydrology review of the hard rows (balance_cost, hard_first),
2026-12-23:

| Row | Can a dry hydrology make it infeasible? |
|-----|-----------------------------------------|
| Laja partition / anchors / ledgers / attribution caps, district anchors | no: equalities with free categories, depletion with optional extraction, upper caps |
| Maule anchors, ledgers, rights accrual (forfeit), Invernada economia, Res. 105 shares, `qa105 <= qarmr`, deficit caps, Cota 425 | no: equalities with free columns or upper caps |
| `maule_regimen_normal` fmin | no: capped by its LMAULE volume `bound_rule` |
| `maule_deficit_cubierto` | no: qdrah is a charge; the uncharged `u` closes `maule_riego_cargado` |
| `invernada_nivel` | no: it passes the net natural inflow (min(req, Q) by construction) |
| savings deposit, curves, balance floor, Pehuenche deposit | no: ledger flows, upper caps; the floor only limits the spill deduction |
| `maule_reserva_extraordinaria`, savings return, Pehuenche split, 1 Oct Colbún row | only through the state (lake, Colbún, Pehuenche volume, stage-start Colbún): handled by the SDDP feasibility cuts |

The hard deliveries (`maule_res105_entrega`, `laja_entrega_*`) are the
smaller of the right and the water available, so a dry hydrology lowers
them (§7.8).

In the other rows the hydrology enters through the state only.  A trial
state too low for a later requirement is cut off by the feasibility
cuts, which are valid and convex.  A `reservoir_volume` rule on a
lower bound is not used in these rows: `min(req, f(V))` on a `>=` row is not
convex in V, and a rule evaluated as data from the trial volume hides
its V term from the cut, so the cut overestimates the cost below the
trial volume.  Inflow-axis rules (data per aperture) are the only
allowed cap.  The single inflow-only case is the 1 Oct row of the
first year, read against the case `eini` (the per-scenario reach
rhs).  Under apertures it needs an inflow-axis rhs rule on user rows.

The remaining rows are the deposit (`S.saving = 0.98 s`), the return
and the debits (`S.extraction = r + d + f`), the spill split `d + e =
spill` with `e` priced, the plan (`S.efin >= plan`, soft) and the 1 Oct
row (stage flows, with no state).  Each one is relaxed by more S, and
the rows on V are of reservoir type, so `d(alpha)/dS <= 0`.  At the
optimum nothing changes: on `plp_min_irrigation` (monolithic, HiGHS)
the objective is the same as with the legacy rows.  A complement
`r = cap - S` does not help: it is an exact change of variable (same
objective), and it flips the sign of every slope.  The expiry resets
(`reset_value: 0`) of `maule_vol_ahorro` (now with `forfeit`) and
`maule_vol_ahorro_pehuenche` are forfeitures, not up-counters.

`plp2gtopt` keeps the canonical `laja.json` / `maule.json` in PLP's
terms (used amounts); the inversions (`eini = cap - used`) are made by
`gtopt_expand` when it renders the entities.

### 7.8 Deliveries limited by the available water

The prices of an undelivered m³ are modelling costs, not real ones, and
they enter the water values of the lakes.  With `offtake_requirement =
available` (irrigation item, default of the `agreement` model) the
irrigation deliveries have **no price**.  Each one is a hard row on the
stage average:

    delivery >= min(right of the period, water available for it)

The right side is computed at the start of the stage by an operation
table (§3.6), written after the ones that replicate PLP:

| Table | Outputs | Rows |
|-------|---------|------|
| `maule_exigible` | `q_res105` (Res. 105 delivery), `q_exceso` (see below), `q_convenio` (only where the 1947 curve is above the Res. 105 one) | `maule_res105_entrega`, `maule_armerillo_entrega`, `maule_convenio_entrega` |
| `laja_exigible` | one `entrega_<n>` per offtake and category | `laja_entrega_<district>_<category>` |

**Maule.**  Water available [m³/s]:

1. What passes Armerillo in any case: the basin inflow of the stage, plus
   the inflow of La Invernada (up to its tunnel) in a deficit stage, which
   1947 art. 8 makes it release.
2. What the lake adds to complete the irrigation, up to the larger of the
   Res. 105 curve and the 1947 table (art. 2), less item 1
   (`maule_lake_supply`, see below): the smallest of the remaining right of
   the irrigators (season account and, in the reserve portion, their 80 %),
   the volume above the extraordinary reserve, and the outlet capacity.
3. In the reserve portion, `maule_shortage_spread = season` reduces the
   curve so that the right lasts to the end of the season, with PLP's own
   factor (`friego_corr`, `genpdmaule.f:612-640`).  `none` serves in full
   until the right ends.
4. The Melado offtake takes its own river first; the other districts share
   what it leaves, with the shares of the agreement.
5. The agreed saving of 2025 and its caps on the deficit are taken off.

**How far the lake completes (`maule_lake_supply`).**  In the CEN
data the Res. 105 curve is above the 1947 table in February (180 against
160 m³/s), March (120 against 110) and April (80 against 60).  `res105` (default) lets the lake complete the larger of the two
in the irrigation season; `convenio_1947` stops at the 1947 table.  The option
exists because the sources do not settle it:

| Source | What it says |
|--------|--------------|
| 1947 agreement, art. 2 and 3 | The Irrigation Department completes the river up to a monthly table (50 % of 200 m³/s in October ... 30 % in April), September to May |
| Res. DGA 105 of 1983, art. 3 | If the river has less than its curve, the rights are what the river has at Armerillo; it does not name the lake |
| 2025-2035 savings agreement, 4.b | The deficit is a natural flow below the Res. 105 rights, whatever supplies it (Colbún or Laguna del Maule); its maximum flows are lower than the Res. 105 curve, or those of the 1947 agreement with more than 800 hm³ in the lake |
| PLP (`genpdmaule.f`) | The deficit account uses the 1947 table (633-634), but the irrigation release of the lake has no upper bound in the season (819-831) and the delivery is rewarded up to the Res. 105 curve (526) |

Out of the season (a 0 in the 1947 table) the lake gives nothing for
irrigation in both forms, as PLP.

**Water kept in La Invernada (`maule_undelivered`).**  The 1947
agreement (art. 8) makes La Invernada pass its inflow on in a deficit; it
does not make it keep water for the irrigation.  Without more, a dry year may
move that water to Colbún in autumn, and the summer delivery is then the
smaller water that is left.  The hard delivery of each stage is the same in
every mode:

| Value | What it adds |
|-------|--------------|
| `none` (default) | nothing but the tie-break (below) |
| `price` | 140 000 USD/hm³ for the Res. 105 flow not delivered, or `maule_undelivered_price_usd_hm3`.  A price only moves water when it is above the value of that water for generation |
| `reserve` | a hard rule (below), and the tie-break |
| `data` (`plp` model) | the `plpmaulen.dat` price: 1000 USD/(m³/s·h), about 278 000 USD/hm³ |

The tie-break is 1 USD/hm³ on the Res. 105 flow not delivered, ten times
the spill cost of the converters (0.1 USD/hm³).  It never buys water: when
two plans cost the same, the one that irrigates is chosen, and water is
delivered before it is spilled.  `maule_undelivered_price_usd_hm3=0` removes
it.  Laja needs none: its deliveries are equalities, `delivery =
min(right, water available)`, so there is nothing to choose.

A price is a modelling cost: read it apart from the generation cost
(`water_right_penalties` of `gtopt_results_summary`).

`reserve` is not in any agreement.  Before each stage:

1. `riego_futuro` [hm³] is the stock with which the irrigation does not run
   short until the end of the season (of the next one, out of the season):
   curve less basin inflow and less the inflow of both lakes, month by month
   from the end.  It covers the driest hydrology of `plpaflce.dat`, simulated or
   not.  `maule_reserve_coverage` lowers the share: with 0.8 the reserve of
   the 1x1 dry case is 0 until July and hardly helps.
2. What Laguna del Maule can give (the smaller of the remaining right and
   the volume above the extraordinary reserve) is taken off.  The rest, up to
   its capacity, is the reserve of La Invernada: 0 with a high lake.
3. La Invernada releases at most what tops the reserve
   (`invernada_reserva_riego`), and always what art. 8 and the irrigation of
   the stage ask for.
4. In a deficit stage the water it keeps is part of the water available for
   the irrigation, after the lake.

No stage is asked for more water than it has, as an ecological flow limited
by the river.  The first dry months are served in full, not spread.

**Laja.**  The inflow of the basin, the seepage, and from the lake the
smallest of the remaining right, the volume above the floor, the capacity
of El Toro and the net need (`q_defm`).  A shortage falls on the last
category first: Saltos, second irrigators, emergency, first irrigators.
Inside a category every district keeps its share.  Two details keep the
row feasible from any volume:

* the floor is the volume that the later minimum volumes of the lake need
  after inflow and seepage, in the driest hydrology of the case;
* the seepage is the one at the lowest volume the stage can end with, since
  the LP seeps by the volume at the end of the stage.

**A plant out of service.**  When Colbún is out, the offtakes that only
Colbún feeds receive nothing in that stage; the others keep their share.

**Water released by the plants.**  Res. 105 also gives the irrigators the
water that passes Armerillo because a plant released it, up to their
curve.  That flow `q` is a decision, and "delivery >= min(curve, q)" is not
linear.  The row `maule_armerillo_entrega` asks for the part that is:

    s * delivery + q_exceso >= q
    q_exceso = m + max(q_max - m - s * curve, (1 - s) * q_max - m, 0)

`q_max` is the largest flow the stage can have (basin inflow, what both
lakes hold above their floors, tunnel, outlet, seepage), `m` what the Melado
offtake takes from its river and `s` the share of the other districts.  The
row is never above the right, so it cuts off no valid operation.  It is
exact where even `q_max` is below the curve (a dry irrigation season); with
more water it is weaker, and the rest is left to the model.  The electric
extractions leave the flow when `DescGastoElecArmr` says so, as in the upper
row.  Spill is not counted.

**Cuts.**  The right side is a constant of the stage.  Its part that
depends on the state (volume, ledger, seepage) grows with the state and is
not in the cuts, as in PLP (`FijaMaule`, `FijaLajaM`).  For that reason the
requirement must be deliverable from every state: a feasibility cut that
comes from it would be wrong at another state.

**When the priced form stays.**  Without the operation tables, the basin
inflows, the seepage curve or the generation flows, and under
`irrigation_sign_form = legacy` (the default outside the cascade methods),
the deliveries keep their price; the converter warns in the first case.  A
monolithic run has one table evaluation for all its stages, so it is not a
case for the hard form.

| Item | `agreement` | `plp` |
|------|-------------|-------|
| `offtake_requirement` | `available` | `priced` |
| `maule_lake_supply` | `res105` | `res105` |
| `maule_shortage_spread` | `none` | `none` |
| `maule_undelivered` | `none` | `data` |
| `maule_shortage_price` | `once` | `twice` |
| `maule_canelon_cost` | `none` | `plp` |

`maule_shortage_price` acts on the priced form.  PLP charges one shortage
twice: on the Res. 105 delivery and on the 1947 irrigation account
(`genpdmaule.f:523-526`).  A 1947 deficit `u` means that the river, La
Invernada and the lake together give less than the 1947 curve `C`, so the
flow at Armerillo is at least `D - C + u` short of the Res. 105 curve `D`.
Where `C <= D` the Res. 105 shortage already holds `u`; `once` charges only
that one, and adds the part above it in the stages with `C > D`.

**How a shortage is shared between months.**  The 1947 text gives the
curve (art. 2), the part of the deficit served by portion of the lake and
the season limit (art. 3) and the 20 % of ENDESA (art. 5).  It does not
say how the irrigators spread a shortage between months; the season spread
follows the factor that PLP has and that the CEN data leave off.

---

## 8. PLP-to-gtopt Name Mapping

### 8.1 Laja Agreement

| PLP Variable | PLP Name | GTOpt FlowRight | GTOpt VolumeRight |
|---|---|---|---|
| IQGT | Gasto Turbinado | `laja_q_turbinado` | — |
| IQDR | Derecho de Riego | `laja_der_riego` | `laja_vol_der_riego` |
| IQDE | Derecho Eléctrico | `laja_der_electrico` | `laja_vol_der_electrico` |
| IQDM | Derecho Mixto | `laja_der_mixto` | `laja_vol_der_mixto` |
| IQGA | Gasto Anticipado | `laja_gasto_anticipado` | `laja_vol_gasto_anticipado` |
| IVESF | Economía ENDESA | — | `laja_vol_econ_endesa` |
| IVERF | Economía Reserva | — | `laja_vol_econ_reserva` |
| IVAPF | Economía Polcura | — | `laja_vol_econ_polcura` |
| — | Partición Derechos | — | UserConstraint: `laja_particion_derechos` |

### 8.2 Maule Agreement

| PLP Variable | PLP Name | GTOpt FlowRight | GTOpt VolumeRight |
|---|---|---|---|
| IQMNE | Gasto Normal Eléctrico | `maule_gasto_normal_elec` | `maule_vol_gasto_elec_mensual` |
| IQMNR | Gasto Normal Riego | `maule_gasto_normal_riego` | `maule_vol_gasto_riego_temp` |
| IQMOE | Gasto Ordinario Eléctrico | `maule_gasto_ordinario_elec` | `maule_vol_reserva_ord_elec` |
| IQMOR | Gasto Ordinario Riego | `maule_gasto_ordinario_riego` | `maule_vol_reserva_ord_riego` |
| IQMCE | Compensación Eléctrica | `maule_compensacion_elec` | `maule_vol_compensacion_elec` |
| IQR105 | Resolución 105 | `maule_resolucion_105` | — |
| — | Gasto Eléctrico Anual | — | `maule_vol_gasto_elec_anual` |
| IQHINV | Embalsar (Invernada) | `invernada_embalsar` | — |
| IQHNEIN | No Embalsar (Invernada) | `invernada_no_embalsar` | — |
| IQHSDI | Sin Déficit (Invernada) | `invernada_sin_deficit` | — |
| IQHCNI | Caudal Natural (Invernada) | `invernada_caudal_natural` | — |
| — | Bocatoma Cañelón | `maule_bocatoma_canelon` | — |
| IVMDEIF | Economía Invernada | — | `invernada_vol_econ` |

### 8.3 Maule UserConstraints

| PLP Origin | GTOpt Name |
|---|---|
| `genpdmaulen.f` balance | `invernada_balance` |
| `genpdmaulen.f` % ordinario eléctrico | `maule_pct_ordinario_elec` |
| `genpdmaulen.f` % ordinario riego | `maule_pct_ordinario_riego` |
| `genpdmaulen.f` district allocation | `dist_retiro_*` (per district) |

---

## 9. PLP vs GTOpt LP Comparison

### 9.0 LP Variable Naming Conventions

#### PLP LP Names (from Fortran `genpdlajam.f` / `genpdmaule.f`)

PLP constructs column names with a **prefix** (`l_` for Laja, `m_` for
Maule) + **base name** + optional **block suffix**:

- **Block-level**: `l_qdr_1`, `l_qdr_2`, ..., `m_qmne_1`, `m_qmne_2`, ...
- **Stage-level**: `l_vdrf`, `l_qdrh`, `m_vmgemf`, `m_qmneh`

Constraint rows use generic indices (`c1`, `c2`, ...) — not named.

| Prefix | Laja Block Vars | Laja Stage Vars |
|--------|----------------|-----------------|
| `l_qdr_j` | Irrigation rights flow (IQDR) | `l_qdrh` (hourly avg) |
| `l_qde_j` | Electric rights flow (IQDE) | `l_qdeh` (hourly avg) |
| `l_qdm_j` | Mixed rights flow (IQDM) | `l_qdmh` (hourly avg) |
| `l_qga_j` | Anticipated flow (IQGA) | `l_qgah` (hourly avg) |
| `l_qriK_j` | Retiro K flow | `l_qrihK` / `l_qrdhK` / `l_qrhrK` |
| — | — | `l_vdrf`/`l_vdef`/`l_vdmf`/`l_vgaf` (volume spent) |
| — | — | `l_qgth` (turbined avg), `l_qlaja` (total) |

| Prefix | Maule Block Vars | Maule Stage Vars |
|--------|-----------------|------------------|
| `m_qmne_j` | Normal electric (IQMNE) | `m_qmneh` (hourly avg) |
| `m_qmnr_j` | Normal irrigation (IQMNR) | `m_qmnrh` (hourly avg) |
| `m_qmoe_j` | Ordinary electric (IQMOE) | `m_qmoeh` (hourly avg) |
| `m_qmor_j` | Ordinary irrigation (IQMOR) | `m_qmorh` (hourly avg) |
| `m_qmce_j` | Compensation (IQMCE) | `m_qmceh` (hourly avg) |
| `m_qmei_j` | Winter savings (IQMEI) | `m_qmeih` (hourly avg) |
| `m_qidn_j` | Invernada deficit (IQIDN) | `m_qidnh` (hourly avg) |
| `m_qisd_j` | Invernada no-deficit (IQISD) | `m_qisdh` (hourly avg) |
| `m_qter_j` | Delivered to irrigation (IQTER) | `m_qterh` (hourly avg) |
| — | — | `m_vmgemf`..`m_vmdeif` (volume accumulators) |
| — | — | `m_qr105`/`m_qa105` (Res 105), `m_qhinv`/`m_qhnein` |

#### GTOpt LP Names (with `--lp-file` or `--lp-debug`)

GTOpt uses structured names with entity-type prefix and UID suffix:

```
{entity_prefix}_{uid}_{scenario}_{stage}_{block}
```

| Prefix | Entity | Example |
|--------|--------|---------|
| `frt_flow_` | FlowRight per-block flow | `frt_flow_2001_51_1_1` |
| `frt_fail_` | FlowRight deficit variable | `frt_fail_2001_51_1_1` |
| `frt_qeh_` | FlowRight stage-average | `frt_qeh_2001_51_1` |
| `vrt_vol_` | VolumeRight end volume | `vrt_vol_2005_51_1_1` |
| `vrt_extraction_` | VolumeRight extraction rate | `vrt_extraction_2005_51_1_1` |
| `vrt_sini_` | VolumeRight initial state | `vrt_sini_2005_51_1` |
| `vrt_saving_` | VolumeRight economy deposit | `vrt_saving_2009_51_1_1` |
| `rsv_volumen_` | Reservoir end volume | `rsv_volumen_37_51_1_1` |
| `rsv_extraction_` | Reservoir total extraction | `rsv_extraction_37_51_1_1` |

PAMPL constraints use their defined name with suffixes:
`laja_particion_derechos_s51_t1_b1`

### 9.0b Coefficient Scaling

Both systems convert flow (m³/s) to volume using duration, but with
different unit scaling:

| Factor | PLP | GTOpt |
|--------|-----|-------|
| Flow → volume coefficient | `dur_hours × 3.6` (units: 1000 m³) | `dur_hours × 3.6e-3 × flow_scale / energy_scale` (units: scaled hm³) |
| Objective scaling | None (raw $/hm³) | Divided by `scale_objective` (default 1e7) |
| Volume storage units | 1000 m³ | hm³ / `energy_scale` |

**Per-reservoir `variable_scales`** in GTOpt provide numerical
conditioning without changing the mathematical formulation:

| Reservoir | energy_scale | flow_scale | Purpose |
|-----------|-------------|------------|---------|
| CIPRESES (6) | 100 | 0.1 | Small reservoir (~175 hm³) |
| COLBUN (28) | 1000 | 1.0 | Medium reservoir (~1500 hm³) |
| EL TORO (37) | 10000 | 10.0 | Large reservoir (~5586 hm³) |

The `rsv_extraction` and `rsv_drain` variables use the reservoir's
`flow_scale`, while `vrt_extraction` variables use native m³/s
(`flow_scale=1`). This creates apparent coefficient ratios in the
reservoir balance:

```
rsv_extraction coefficient = dur_hr × 3.6e-3 × flow_scale / energy_scale
vrt_extraction coeff = dur_hr × 3.6e-3 × 1.0      / energy_scale
ratio = 1 / flow_scale
```

| Reservoir | fext coeff (b1, 7h) | extraction coeff | Ratio | Explanation |
|-----------|-------------------|-----------------|-------|-------------|
| CIPRESES (6) | 2.52e-05 | 2.52e-04 | **10×** | 1/0.1 = 10 |
| COLBUN (28) | 2.52e-05 | 2.52e-05 | **1×** | 1/1.0 = 1 |
| EL TORO (37) | 2.52e-05 | 2.52e-06 | **0.1×** | 1/10.0 = 0.1 |

These ratios are **correct numerical conditioning**, not anomalies.
PLP uses uniform coefficients (`dur × 3.6`) because all flows are in
native m³/s without per-reservoir scaling.

**Verified for block 1 (duration = 7 hours):**
- PLP: `25.2 = 7 × 3.6` (uniform for all flow terms)
- GTOpt CIPRESES: `2.52e-05 = 7 × 3.6e-3 × 0.1 / 100`
- GTOpt COLBUN: `2.52e-05 = 7 × 3.6e-3 × 1.0 / 1000`
- GTOpt EL TORO: `2.52e-05 = 7 × 3.6e-3 × 10.0 / 10000`

### 9.0c Filtration Coefficient Verification

**PLP** (CIPRESES rsv 6): `qf6 = 12.103 + 1.9689e-05 × vf6`
(where vf6 in 1000 m³, so slope per hm³ = 0.019689)

**GTOpt**: `wwy_flow_134 = 12.103 + 0.9845 × (eini + vf_last)`
(in scaled units, energy_scale=100, so slope per hm³ =
2 × 0.9845 / 100 = 0.019689)

**Exact match** — GTOpt uses average of initial and final volume; the
coefficients are algebraically equivalent.

### 9.1 Laja — Column (Variable) Comparison

| PLP Index | PLP LP Name | Unit | GTOpt LP Column | Status |
|---|---|---|---|---|
| IQGT (per block) | `l_qgt_j` | m³/s | `frt_flow_{laja_q_turbinado}` | **Match** |
| IQDR (per block) | `l_qdr_j` | m³/s | `frt_flow_{laja_der_riego}` | **Match** |
| IQDE (per block) | `l_qde_j` | m³/s | `frt_flow_{laja_der_electrico}` | **Match** |
| IQDM (per block) | `l_qdm_j` | m³/s | `frt_flow_{laja_der_mixto}` | **Match** |
| IQGA (per block) | `l_qga_j` | m³/s | `frt_flow_{laja_gasto_anticipado}` | **Match** |
| IQRI (per district) | `l_qriK_j` | m³/s | `frt_flow_{district_category}` | **Match** |
| IQDRH | `l_qdrh` | m³/s | `frt_qeh_{laja_der_riego}` | **Match** |
| IQDEH | `l_qdeh` | m³/s | `frt_qeh_{laja_der_electrico}` | **Match** |
| IQDMH | `l_qdmh` | m³/s | `frt_qeh_{laja_der_mixto}` | **Match** |
| IQGAH | `l_qgah` | m³/s | `frt_qeh_{laja_gasto_anticipado}` | **Match** |
| IQGTH | `l_qgth` | m³/s | `frt_qeh_{laja_q_turbinado}` | **Match** |
| IVDRF | `l_vdrf` | hm³ | `vrt_vol_{laja_vol_der_riego}` | **Match** |
| IVDEF | `l_vdef` | hm³ | `vrt_vol_{laja_vol_der_electrico}` | **Match** |
| IVDMF | `l_vdmf` | hm³ | `vrt_vol_{laja_vol_der_mixto}` | **Match** |
| IVGAF | `l_vgaf` | hm³ | `vrt_vol_{laja_vol_gasto_anticipado}` | **Match** |
| IVESF | `l_vesf` | hm³ | `vrt_vol_{laja_vol_econ_endesa}` | **Match** |
| IVERF | `l_verf` | hm³ | `vrt_vol_{laja_vol_econ_reserva}` | **Match** |
| IVAPF | `l_vapf` | hm³ | `vrt_vol_{laja_vol_econ_polcura}` | **Match** |
| IVESN (saving) | `l_vesn` | hm³ | `vrt_saving_{laja_vol_econ_endesa}` | **Match** |
| IVERN (saving) | `l_vern` | hm³ | `vrt_saving_{laja_vol_econ_reserva}` | **Match** |
| IVAPN (saving) | `l_vapn` | hm³ | `vrt_saving_{laja_vol_econ_polcura}` | **Match** |
| — (extraction) | — | m³/s | `vrt_extraction_{laja_vol_econ_endesa}` | **Match** |
| — (extraction) | — | m³/s | `vrt_extraction_{laja_vol_econ_reserva}` | **Match** |
| — (extraction) | — | m³/s | `vrt_extraction_{laja_vol_econ_polcura}` | **Match** |
| IQRS/IQPR/IQNR/IQER/IQSR | `l_qrs`/`l_qpr`/`l_qnr`/`l_qer`/`l_qsr` | m³/s | — | **Not modeled** ¹ |
| IQLAJA | `l_qlaja` | m³/s | — | **Not modeled** ² |
| IQDEFM | `l_qdefm` | m³/s | carriers `laja_qdefm` − `laja_qfilt` | **Match** (scenario-mean hoya inflow) ⁴ |
| IQHI | `l_qhi` | m³/s | — | **Not modeled** ³ |

**Notes:**
1. PLP decomposes irrigation rights into sub-categories (primary 80%,
   new 20%, emergency, saltos) via a separate balance node.  In GTOpt,
   districts withdraw directly — the allocation is preserved through
   fixed discharge schedules.
2. Total Laja discharge is implicitly satisfied by the reservoir balance
   in the hydro model.
3. Minimum turbine flow and intermediate basin flow are handled by the
   hydro model, not the rights module.
4. `qdefm = max(C − QFilt(V₀), 0)` with
   `C = min(QP − QHoya, QFiltHist) + QN + QS + QE`.  `laja_qdefm` is
   fixed at `max(C, 0)` per stage; `laja_qfilt` is fixed at
   `min(C, QFilt(V₀))` through a `bound_rule` on the lake's seepage
   curve, i.e. the filtration is evaluated numerically at the
   stage-initial volume.  `QHoya` is the per-stage mean over the forward
   scenarios (FlowRight schedules carry no scenario axis).

### 9.2 Laja — Row (Constraint) Comparison

| PLP Constraint | Equation | GTOpt Equivalent | Status |
|---|---|---|---|
| Flow partition (per block) | `qgt = qdr + qde + qdm + qga` | UserConstraint `laja_particion_derechos` | **Match** |
| Hourly accumulation (×5) | `qeh = Σ dur_ratio × flow` | FlowRight `use_average=True` | **Match** |
| Volume accumulation (×4) | `IVDRF = prev - dt × IQDRH` | VolumeRight balance | **Match** |
| Economy balances (×3) | `IVESF = prev + saving - extraction` | VolumeRight balance (with saving) | **Match** |
| Max daily rights (×4) | `fmax × usage_factor` | FlowRight `fmax` schedule | **Match** |
| Deficit coupling | `flow + fail >= discharge` | FlowRight demand row | **Match** |
| Supply partition | `IQRS = IQPR + IQNR + IQER + IQSR` | — | **Not modeled** ¹ |
| Total discharge identity | `IQLAJA = IQGTH - filtration` | — | **Not modeled** ² |
| Withdrawal cap (stage average) | `qdrh + qdmh + qgah ≤ qdefm` | UserConstraint `laja_retiro_maximo` (`scope stage`, `Σ_b dur_b ×`) | **Match** |

### 9.3 Maule — Column (Variable) Comparison

| PLP Index | PLP LP Name | Unit | GTOpt LP Column | Status |
|---|---|---|---|---|
| IQMNE (per block) | `m_qmne_j` | m³/s | `frt_flow_{maule_gasto_normal_elec}` | **Match** |
| IQMNR (per block) | `m_qmnr_j` | m³/s | `frt_flow_{maule_gasto_normal_riego}` | **Match** |
| IQMOE (per block) | `m_qmoe_j` | m³/s | `frt_flow_{maule_gasto_ordinario_elec}` | **Match** |
| IQMOR (per block) | `m_qmor_j` | m³/s | `frt_flow_{maule_gasto_ordinario_riego}` | **Match** |
| IQMCE (per block) | `m_qmce_j` | m³/s | `frt_flow_{maule_compensacion_elec}` | **Match** |
| IQCANELON | `m_qcan_j` | m³/s | `frt_flow_{maule_bocatoma_canelon}` | **Match** |
| IQIDN | `m_qidn_j` | m³/s | `frt_flow_{invernada_deficit}` | **Match** |
| IQISD | `m_qisd_j` | m³/s | `frt_flow_{invernada_sin_deficit}` | **Match** |
| IQRI (per district) | `m_qriK_j` | m³/s | `frt_flow_{retiro_*}` | **Match** |
| IQR105 | `m_qr105` | m³/s | `frt_flow_{maule_resolucion_105}` | **Match** |
| IQNINV | `m_qninv` | m³/s | `frt_flow_{invernada_caudal_natural}` | **Match** |
| IQHINV | `m_qhinv` | m³/s | `frt_flow_{invernada_embalsar}` | **Match** |
| IQHNEIN | `m_qhnein` | m³/s | `frt_flow_{invernada_no_embalsar}` | **Match** |
| IVMGEMF | `m_vmgemf` | hm³ | `vrt_vol_{maule_vol_gasto_elec_mensual}` | **Match** |
| IVMGEAF | `m_vmgeaf` | hm³ | `vrt_vol_{maule_vol_gasto_elec_anual}` | **Match** |
| IVMGRTF | `m_vmgrtf` | hm³ | `vrt_vol_{maule_vol_gasto_riego_temp}` | **Match** |
| IVMDOEF | `m_vmdoef` | hm³ | `vrt_vol_{maule_vol_reserva_ord_elec}` | **Match** |
| IVMDORF | `m_vmdorf` | hm³ | `vrt_vol_{maule_vol_reserva_ord_riego}` | **Match** |
| IVMDCEF | `m_vmdcef` | hm³ | `vrt_vol_{maule_vol_compensacion_elec}` | **Match** |
| IVMDEIF | `m_vmdeif` | hm³ | `vrt_vol_{invernada_vol_econ}` | **Match** |
| IQMEI (extraordinary) | `m_qmei_j` | m³/s | — | **Not modeled** ⁴ |
| IQTER (total irrigation) | `m_qter_j` | m³/s | — | **Not modeled** ⁵ |
| VMGOEF/VMGORF (ordinary) | `m_vmgoef`/`m_vmgorf` | hm³ | — | **Not modeled** ⁶ |
| VMUTIL/VMREB (auxiliary) | `m_vmutil`/`m_vmreb` | hm³ | — | **Not modeled** ⁷ |

**Notes:**
4. Extraordinary zone block-level flow (IQMEI) is not explicitly modeled.
   Only active when reservoir is in the extraordinary zone (rare).
5. Total irrigation delivery is implicit (sum of district flows).
6. PLP tracks ordinary reserve extraction as state variables; GTOpt
   enforces the percentage constraint per-block (tighter enforcement).
7. Auxiliary volume accounting variables handled by `bound_rule`.

### 9.4 Maule — Row (Constraint) Comparison

| PLP Constraint | Equation | GTOpt Equivalent | Status |
|---|---|---|---|
| Invernada balance | `deficit + no_deficit + natural = storage + bypass` | UserConstraint `invernada_balance` | **Match** |
| % ordinary electric | `elec_ord <= pct × total_ord` | UserConstraint `maule_pct_ordinario_elec` | **Match** |
| % ordinary irrigation | `irr_ord <= pct × total_ord` | UserConstraint `maule_pct_ordinario_riego` | **Match** |
| District allocation (×N) | `district = pct × total_irrigation` | UserConstraint `dist_retiro_*` | **Match** |
| Volume balances (×7) | `vol = prev + dt × flow` | VolumeRight balance rows | **Match** |
| Hourly accumulation (×10+) | `qeh = Σ dur_ratio × flow` | FlowRight `use_average` | **Match** |
| Res 105 minimum | `flow = ecological_requirement` | FlowRight `discharge` | **Match** |
| Per-central flow partition | `central_flow = Σ rights_flows` | — | **Not modeled** ⁸ |
| Delivery constraint | delivery equation | — | **Not modeled** ⁵ |
| Armerillo balance | flow reconstruction | — | **Not modeled** ⁹ |

**Notes:**
8. PLP partitions each central's turbine flow into rights categories.
   GTOpt uses aggregated FlowRights across all centrals — the
   optimization allocates extraction optimally anyway.
9. Armerillo flow reconstruction is an accounting identity for
   reporting, not an optimization constraint.

### 9.5 Coverage Summary

| Category | PLP Vars | GTOpt Vars | Coverage |
|---|---|---|---|
| Laja block flows | 4 types | 4 FlowRights | 100% |
| Laja stage accumulators | 4 rights + 3 economy | 4 + 3 VolumeRights | 100% |
| Laja hourly accumulators | 5 | 5 (FlowRight averaging) | 100% |
| Laja supply partition | 5 | 0 | 0% — modeled differently |
| Laja districts | N × NBlk | N × NBlk | 100% |
| Maule block flows | 9 types | 7 FlowRights | 78% |
| Maule stage accumulators | 9 state vars | 7 VolumeRights | 78% |
| Maule Invernada | 6 flows | 5 FlowRights | 83% |
| Maule districts | N × NBlk | N × NBlk | 100% |

### 9.6 Key Structural Differences

1. **Physical anchoring (2026-07)**: like PLP, the rights partition is
   anchored to the physical generation arc — `laja_anclaje_turbinado`
   ties `laja_q_turbinado` to the El Toro gen waterway, and
   `maule_anclaje_particion` / `invernada_anclaje` tie the Maule and
   Invernada partitions to their centrals' gen waterways
   (constraints emitted by `gtopt_expand` when `plp2gtopt` resolves
   the arc names; PLP: `genpdlajam.f:70-76`, `genpdmaule.f:75-103`).
   **Deliberate deviation**: PLP includes the vertimiento column
   (`qv`) in the Maule partition; GTOpt anchors to the generation arc
   ONLY, so spilled water can never be charged to — or rewarded
   through — a rights category (charging spills would let the LP
   monetise them, producing unphysical spills contrary to the
   agreements' intent).  Ledger depletion is enforced by the
   `*_ledger_*` linkage constraints
   (`volume_right(X).extraction = flow_right(x).flow`), and the
   ledger VolumeRights carry no `reservoir` coupling (pure
   accounting; the physical water leaves through the anchored arc).

2. **Irrigation supply decomposition (Laja)**: PLP has an explicit
   80%/20% split between primary and new irrigators.  GTOpt districts
   have fixed demand schedules that implicitly enforce the same split.

3. **Ordinary reserve accumulation (Maule)**: PLP tracks accumulated
   ordinary reserve extraction as state variables.  GTOpt enforces the
   percentage constraint per-block (tighter, no temporal smoothing).

4. **Dynamic min turbine bounds**: PLP computes minimum generation
   bounds from irrigation demand and economics.  GTOpt relies on
   demand satisfaction penalties (fail_cost) to incentivize generation.

### 9.7 Reservoir Balance Comparison (Stage 1, Block 1, dur=7h)

The reservoir balance is where irrigation variables couple to the
physical hydro model.  Coefficient matching was verified on freshly
generated LP files (April 2026).

#### CIPRESES (rsv 6, energy_scale=100, flow_scale=0.1)

**PLP:**
```
c238: 25.2 qg6_1 + 25.2 qv6_1 - 25.2 qaf6_1 + 25.2 qe6_1 + 25.2 qf6 = 861.84
```
All flow terms: `25.2 = 7 × 3.6` (uniform).

**GTOpt:**
```
rsv_volumen_6: +2.52e-05 rsv_extraction_6 + 2.52e-05 rsv_drain_6
               + 0.000252 vrt_extraction_1012 - rsv_sini_6 + rsv_volumen_6 = 0
```
- `rsv_extraction` coeff: `7 × 3.6e-3 × 0.1 / 100 = 2.52e-05` ✓
- `vrt_extraction` coeff: `7 × 3.6e-3 × 1.0 / 100 = 2.52e-04`
  (10× fext — because `1/flow_scale = 1/0.1 = 10`) ✓

#### EL TORO (rsv 37, energy_scale=10000, flow_scale=10)

**PLP:**
```
c241: 25.2 qg37_1 + 25.2 qv37_1 - 25.2 qaf37_1 + 25.2 qe37_1 = 1400.544
```

**GTOpt:**
```
rsv_volumen_37: +2.52e-05 rsv_extraction_37 + 2.52e-05 rsv_drain_37
                + 2.52e-06 vrt_extraction_2005 (laja_vol_irr)
                + 2.52e-06 vrt_extraction_2006 (laja_vol_elec)
                + 2.52e-06 vrt_extraction_2007 (laja_vol_mixed)
                + 2.52e-06 vrt_extraction_2008 (laja_vol_anticipated)
                + 2.52e-06 vrt_extraction_2009 (laja_vol_econ_endesa)
                + 2.52e-06 vrt_extraction_2010 (laja_vol_econ_reserve)
                + 2.52e-06 vrt_extraction_2011 (laja_vol_econ_polcura)
                - rsv_sini_37 + rsv_volumen_37 = 0
```
- `rsv_extraction` coeff: `7 × 3.6e-3 × 10 / 10000 = 2.52e-05` ✓
- `vrt_extraction` coeff: `7 × 3.6e-3 × 1.0 / 10000 = 2.52e-06`
  (0.1× fext — because `1/flow_scale = 1/10 = 0.1`) ✓

#### COLBUN (rsv 28, energy_scale=1000, flow_scale=1)

**PLP:**
```
c240: 25.2 qg28_1 + 25.2 qv28_1 - 25.2 qv25_1 - 25.2 qaf28_1
      + 25.2 qe28_1 + 25.2 qx28@1_1 + 25.2 qx28@2_1 + 25.2 qf28 = 1726.2
```
PLP uses 2 aggregate extraction vars: `qx28@1` (0–24 m³/s),
`qx28@2` (0–50 m³/s).

**GTOpt:**
```
rsv_volumen_28: +2.52e-05 rsv_extraction_28 + 2.52e-05 rsv_drain_28
                + 2.52e-05 vrt_extraction_1006 (maule_vol_elec_mensual)
                + 2.52e-05 vrt_extraction_1007 (maule_vol_elec_anual)
                + 2.52e-05 vrt_extraction_1008 (maule_vol_riego_temp)
                + 2.52e-05 vrt_extraction_1009 (maule_vol_compensacion)
                + 2.52e-05 vrt_extraction_1010 (maule_vol_rext_elec)
                + 2.52e-05 vrt_extraction_1011 (maule_vol_rext_riego)
                - rsv_sini_28 + rsv_volumen_28 = 0
```
- All coefficients: `7 × 3.6e-3 × 1.0 / 1000 = 2.52e-05` (uniform) ✓
- PLP's 2 aggregate vars → GTOpt's 6 granular vars (finer tracking)

### 9.8 Objective Coefficient Comparison (Laja, March)

> **Revised 2026-07**: the original table here validated a parser
> column-shift (an invented `cost_elec_ns` fail cost and mis-assigned
> usage values).  The corrected mapping, per `leelajam.f:202-207` and
> annex 13.2 of the CEN informe, is:

| PLP coefficient | PLP variable | GTOpt encoding |
|---|---|---|
| `+CRiegoNS × FactMen × FRiegoCost_k` | retiro deficit `l_qrhrK` | district `fcost` schedule |
| `+CQVar(IQDR) × FactMen` (0.0) | `l_qdr` flow | `uvalue = -cost_irr_uso × monthly` |
| `+CQVar(IQDE) × FactMen` (1150) | `l_qde` flow | `uvalue = -cost_elec_uso × monthly` |
| `+CQVar(IQDM) × FactMen` (0.1) | `l_qdm` flow | `uvalue = -cost_mixed_uso × monthly` |
| `+CQVar(IQGA) × FactMen` (1.0) | `l_qga` flow | `uvalue = -cost_antic_uso × monthly` |

There are no `frt_fail` columns on the main rights flows; deficits are
penalized only at the district withdrawals.

### 9.9 Volume Right Bounds Comparison (March)

| VolumeRight | PAMPL param | Bound (hm³) | Match |
|---|---|---|---|
| `laja_vol_der_riego` | `max_irr=5000` | ≤ 5000 | ✓ |
| `laja_vol_der_electrico` | `max_elec=1200` | ≤ 1200 | ✓ |
| `laja_vol_der_mixto` | `max_mixed=30` | ≤ 30 | ✓ |
| `laja_vol_gasto_anticipado` | `max_anticipated=5000` | ≤ 5000 | ✓ |
| `maule_vol_gasto_elec_mensual` | `gasto_elec_men_max=25` | ≤ 25 | ✓ |
| `maule_vol_reserva_ord_elec` | `v_der_elect_anu_max=250` | ≤ 250 | ✓ |
| `maule_vol_reserva_ord_riego` | `v_der_riego_temp_max=800` | ≤ 800 | ✓ |
| `maule_vol_compensacion_elec` | `v_comp_elec_max=350` | ≤ 350 | ✓ |

---

## 10. Known Simplifications and Gaps

### 10.1 Economy Reset/Cap Rules (Laja)

The economies exist only in the historical 1958 mode
(`convenio_mode: "1958"`); the 2017 Acuerdo in force drops them
(cl. 8), as PLP's `genpdlajam.f` does.

| Economy | PLP Behavior | gtopt Behavior | Impact |
|---------|-------------|----------------|--------|
| ENDESA (IVESF) | Caps new provisions on reservoir overflow | Simple accumulator (no cap) | Minor — overflow is rare |
| Reserve (IVERF) | Resets to zero when exiting lower cushion | Cancelled above the lower cushion (`laja_reserve_economy = cancel`, default; `carry` = plain accumulator) | Equivalent to PLP and 1958 cl. 6 |
| Alto Polcura (IVAPF) | No reset | No reset | None — equivalent |

### 10.2 PLP-fidelity revision (2026-11)

The deep review of the agreements against PLP (`genpdmaule.f`,
`genpdlajam.f`, `FijaMaule`) produced these changes.  The guiding rules:
as few penalties as possible, no negative water values, hard identities
instead of soft equalities, spillage stays free.

**Maule**

- **La Invernada** — the IQRNIN/IQNINV level rule is emitted only when
  `RelaxInvern = F` (`invernada_nivel`: deficit + embalsar + seepage =
  inflow + no_embalsar + holgura).  IQNINV is substituted into IQRNIN
  (PLP gives `qninv` a `−inf` lower bound, which a FlowRight cannot carry
  since `fmin ≥ 0`).  The dead `econ_invernada` ledger (no saving or
  extraction link) was removed; since 2026-12 the art. 8 economias are
  modelled for real (`invernada_economy`, §10.6), and the level rule is
  emitted whatever `RelaxInvern` says unless `invernada_rule =
  plp_flags`.  CIPRESES is no longer taxed by the agreement.
  The deficit / no-deficit split of the Invernada release
  (`invernada_deficit` / `invernada_sin_deficit`, PLP qidn / qisd) is
  gated per stage by PLP's `FInvernDesemb` classification
  (`genpdmaule.f:896-911`) in every case: `RelaxInvern` only turns
  IQNINV into `≤`, it never removes the gate.  Before 2026-12 the
  converter left both rights at `qmax` under `invernada_rule =
  plp_flags` with `RelaxInvern = T`, so the LP chose the split.  The
  flow terms of the classification are the per-stage means of the
  hydrologies (a FlowRight `fmax` has no scenario axis); without the
  hoya-intermedia series the gate cannot be classified and both rights
  stay open, with a warning.
- **Ordinary reserve** — `maule_reserva_ordinaria_{elec,riego}` are
  VolumeRights provisioned with `20 % / 80 % · (V_util − 129)` (January
  reset via `bound_rule`, initial value from `FijaMaule`) and accrued with
  `saving ≤ p · inflow(LMAULE)`.  The 2026-11 form let the ledgers also
  accrue in the normal regime (capped by `emax = p · 452`) and
  provisioned 0 every January in that regime; since 2026-12 the default
  (`maule_reserve_ledger = reserve_start`, §10.6) holds the full-reserve
  provision `p · 452` in the normal regime and accrues the inflow share
  only in the ordinary regime (1947 art. 3b/5b); `accrue` keeps the
  2026-11 form.
- **Remaining-rights ledgers** — the electric/irrigation annual and
  seasonal counters are emitted as *remaining* ledgers
  (`remaining = cap − used`, depleted by the extraction) instead of PLP's
  up-counters (`used ≤ cap`).  Both are primal-equivalent, but the
  up-counter's state dual is negative when binding and an SDDP cut on it
  propagates a NEGATIVE water value (`test_irrigation_maule_ledger.cpp`).
- **Res. 105 / districts** — `qa105 ≤ min(qarmr, QRiego105)`
  (`maule_armerillo_105`), each district `retiro + deficit = pct · qa105`
  (`dist_*`).  Melado is an equality with a deficit priced at
  `CostoRiegoNS105 + ValorRiego105`, not a `≤`.  PLP prices qa105 at
  `−ValorRiego105` (`genpdmaule.f:526`) and the shortfall at
  `+CostoRiegoNS105` (`:536`); with 1100 > 1000 every unit booked as
  shortfall was a net profit of 100 (2-year national case: ≈ −2.1 G\$ of phantom
  reward in the objective).  Adding the reward to the shortfall price
  leaves `ValorRiego105 · delivered − CostoRiegoNS105 · shortfall`.
  `validate_planning` now rejects any
  FlowRight with `uvalue > 0` that has neither `junction_a` nor a
  UserConstraint reference (a rewarded flow with no physical tie).
- **Manual years** — `pct_riego_manual` / `caudal_res105_manual` are read
  for all `NYear` rows and applied by calendar year when stage metadata
  carries a year.
- **Cota 425** — the `IExtr425`-th COLBUN extraction is capped through the
  `maule_cota_425` carrier (`bound_rule` on COLBUN: `ExtrMax` above
  `Vol425`, else 0) and the `maule_cota_425_anclaje` row.
- **Canelón** — `maule_bocatoma_canelon` (target 0, `uvalue =
  −CostoCanelon`) carries `fmax` = the BCanelon generation arc's fmax
  (PLP prices an otherwise unbounded column, `genpdmaule.f:186-202`).
  It had no `fmax`, and `fmax` defaulted to the zero target, so the
  anchor row pinned the BCanelon generation to 0.  The C++ default is
  also fixed (see §3.2).
- **Extraordinary reserve** — `maule_reserva_extraordinaria` is a hard
  floor `vol(LMAULE) ≥ VEmbalseUtilMin + VReservaExtraord` on every
  block volume (PLP `IVMUTIL` row + `LowMaule(IVMUTIL)`,
  `genpdmaule.f:324-326 / 930-931`).  PLP's regime test is binary
  (normal at `V_util ≥ 581`, ordinary otherwise) and does not close the
  ordinary rights below 129 hm³; without the floor the lake was drained
  to 0 through them (2-year national case: 14 % of the cells).  The
  zone thresholds of the `bound_rule`s are shifted by `VEmbalseUtilMin`, since PLP compares
  the useful volume `vol − VEmbalseUtilMin` (`genpdmaule.f:1172`).
- **ENDESA compensation** — `maule_compensacion_elec` carries the same
  581 hm³ regime gate as `maule_gasto_normal_elec`: PLP opens `IQMCEH`
  only in the normal regime (`genpdmaule.f:818 / 827`).  Above the gate
  PLP leaves it unbounded (ledger-capped); gtopt keeps
  `fmax = GastoElecDiaMax`.

**Laja**

- `laja_retiro_maximo` caps the irrigation-side charge at PLP's
  NUMERIC `qdefm` only.  The former `+ seepage(V)` term made the lake's
  water value negative when the cap was binding
  (`test_irrigation_laja_cap.cpp`).
- The filtration inside `qdefm` follows the lake volume: it is the
  seepage curve evaluated at the stage-initial volume (carrier
  `laja_qfilt` with a `bound_rule`), not the historical filtration
  `QFiltHist`.  The static form subtracted `QFiltHist` (47 m³/s on the
  CEN data) while a half-empty lake filters 20–25 m³/s, so it
  understated `qdefm` by ~25 m³/s in Dec–Mar and pushed El Toro onto the
  costly electric rights.  The static form remains the fallback when the
  lake has no seepage curve.
- The cap row is a STAGE-AVERAGE row (`scope stage`, duration-weighted
  sums), like PLP's `qdrh/qdmh/qgah`: riego charging may concentrate in
  the peak blocks as long as its stage mean respects `qdefm`.
- The netted primary targets and the cap share one hoya-intermedia
  series (the forward-scenario mean); the targets previously used the
  first scenario only.
- The Tucapel district (`RieTucapel`) has no diversion central: it is a
  sink node fed by the Canal Laja spill and the El Diuto turbine, and
  its categories withdraw consumptively at that junction — the same
  node accounting PLP uses for a retiro without injection.  Its 1st-
  registry demand is the netted `min(QP, QHoya + QFiltHist)`, which does
  not depend on the lake filtration.
- The agreement costs are pinned to PLP (`plplajam.dat`) by default;
  `--no-pin-agreement-costs` lets the water-value resolver override them.
- The economies (ENDESA, reserve, Alto Polcura) are emitted only under
  the 1958 agreement (`convenio_1958`).
- Manual withdrawals are applied to the targets and to `qdefm`.
- Forced flows (`NumCaudalToro`) and `ini_econ` under the 2017 agreement
  are NOT modelled; the converter logs a WARNING when the data carries
  them.

**C++ primitives**

- The global `hydro_spill_cost` / `hydro_use_value` fallbacks are
  scoped.  The spill (fail) cost prices an unmet requirement and only
  applies to blocks with `target > 0`: on a target-0 right it activated
  the fcost-only kink substitution, whose cap `min(fmax, target) = 0`
  pinned the Maule rights partition — and, through the anchor row, the
  physical Maule turbine — to zero.  The use value only applies to a
  right with `junction_a` or to blocks with `target > 0`: on a target-0
  accounting-only right it paid for flow with no water behind it.  Explicit
  per-element `fcost` / `uvalue` are
  unchanged.

- `VolumeRight.bound_rule` yields a volume [hm³]; it is now converted to
  a rate cap `V / (0.0036 · stage_hours)` before bounding the extraction
  column (it was applied as a rate, off by the stage length).
- `initial_rule_bound` reads the reservoir volume of the predecessor
  phase (`efin` StateVariable) instead of the case `eini` for every
  phase.
- `update_lp` no longer skips the bound write when the rule value is
  unchanged: under `low_memory` the LP is rebuilt from the flat snapshot
  and the cached "current bound" was stale.
- The FlowRight / VolumeRight `update_lp` gate reads the stage-start
  volume instead of `(vini + vfin) / 2`.  The average used the stage's
  own previous `vfin`, and when the LP held no optimal solution (an LP
  reconstructed under `memory_saving`) it averaged against the case
  `eini`: with an empty lake the gate saw `(0 + 683) / 2` and opened the
  ordinary regime.  (The discharge-limit and production-factor rules
  still use the average.)
- `StateVariable::has_col_sol()` / `solved_col_sol_physical()`
  distinguish "not solved yet" from a solved 0.  The build-time volume
  used to treat any `efin ≤ 0` as unset (a drained reservoir read as the
  case `eini`), and the update-time helpers read an unsolved
  StateVariable as 0.

### 10.3 Penalty inventory

With the `agreement` model and the hard form (§7.8) only these terms are
left on the agreements.  Costs of flow rights are in USD/(m³/s·h).

| Term | Value | Why it stays |
|------|-------|--------------|
| `laja_der_mixto`, `laja_gasto_anticipado` | 0.1, 1 | Order of the Laja rights (PLP `CQVar`); below any energy value |
| Savings of 2025: Colbún spill not deducted from the balance | `spill_slack_cost`: the Res. 105 value of the case, 1000 without one | Only with the savings agreement: a spill that would take the balance a later return needs (§7.7).  A hard row is infeasible there.  Value not reviewed |
| Savings of 2025: planned saving volume | `plan_penalty`: the Maule shortage cost / 0.0036, in USD/hm³ | Only when the user gives a plan; the volume depends on the hydrology.  Value not reviewed |
| Reservoir `soft_emin` COLBUN, RAPEL | 10,000 USD/hm³ | PLP `plpminembh.dat`; not an agreement |

The priced form (`offtake_requirement = priced`, and always the `plp`
model) has these:

| Penalty / reward | Value | Source |
|------------------|-------|--------|
| Maule `deficit_riego` (qdrah) | −`CostoRiegoNS` uvalue | PLP `genpdmaule.f` (+1000) |
| Maule district deficits (qrhh) | −(`CostoRiegoNS105` + qa105 reward) uvalue | PLP +1000, plus the qa105 reward so a shortfall never earns it |
| Maule `resolucion_105` (qa105) reward | `min(ValorRiego105, CostoRiegoNS105)` (`maule_reward_mode = deficit_capped`); `ValorRiego105` under `plp` | PLP (−1100) |
| Maule `gasto_{normal,ordinario}_riego` (qmnr / qmor) reward | `min(ValorRiegoMaule, CostoRiegoNSMaule)` (`deficit_capped`); `ValorRiegoMaule` under `plp` | PLP qter (−1100) |
| Invernada `embalsar` / `no_embalsar` | 1500 / 1000 | PLP qhinv / qhnein; only when `RelaxInvern = F` (not on the 2-year national case) |
| Maule Canelon | `costo_canelon` | PLP; only with an anchored Canelon central |
| Laja deficits (`fail_cost`) | 1100 × district factor (RIEGZACO 1.5, Tucapel 1.0, Saltos 0.2) × monthly NS factor, pinned | PLP `plplajam.dat` |
| Laja usage costs (uvalue) | electric 1150 × FactMen, mixed 0.1, anticipado 1.0 (riego 0) | PLP `CQVar` |
| Reservoir `soft_emin` COLBUN, RAPEL | 10 $/dam³ | PLP `plpminembh.dat` |
| Hydro `pmin_fcost` | water-value anchor (≈215 $/MWh on a 2-year national case) | gtopt `--soft-min-flows`, NOT PLP (PLP pmin is hard); `--no-soft-min-flows` restores the hard floor |

Spillage carries no cost.

The Res. 105 (`qa105`) and Maule riego rewards keep PLP's role, at most
the cost of the account they are charged to (`maule_reward_mode`, M17
in §10.6): `qa105` is bounded by the physical Armerillo flow, so it is a
valuation of real water, not a phantom flow.  On a 2-year national
case it is about −2.3 G\$, which dominates the raw SDDP upper bound.  SDDP therefore also
reports the UB net of all water-right rewards (`agreement_rewards`,
`upper_bound_net` in `solver_status.json` and the per-iteration log; see
[SDDP](methods/sddp.md)).

### 10.4 Data Coverage

- **Laja**: 43/51 config keys used (84%)
- **Maule**: 31/55 config keys used (56%)

Unused keys are primarily: hydro model concerns, multi-year overrides,
auto-modulation logic, PLP-specific flags, and accumulated volume caps.

### 10.5 Test ladder

The agreements are tested bottom-up; every expected value is computed
by hand from the CEN `plplajam.dat` / `plpmaulen.dat` and cites the PLP
routine it encodes.

| Level | What | Where |
|-------|------|-------|
| L0 | Zone rules: Laja cushions 1200/170/530/3682 with half-open boundaries (1199.999 / 1200 / 1200.001), the +30 mixed transfer, DerElectMax cap; Maule 581 gate (580.999 / 581 / 581.001); empty rule → 0 + validation warning | `test/source/test_irrigation_rule_ladder.cpp`, `test_validate_planning.cpp` |
| L1 | VolumeRight: hm³ rule → rate (168 h / 730 h), reset provision clamped to `[0, emax]`, provision from the stage-start volume, `update_lp` after a reload; FlowRight fmax/target/uvalue semantics | `test_volume_right_isolation.cpp` (Tier 1.4–1.8), `test_flow_right*.cpp` |
| L2 | Ledgers: remaining rights (`eini = cap − used`), extraction ≤ remaining, dual ≥ 0; anticipado up-counter + December debit | `test_irrigation_maule_ledger.cpp`, `test_irrigation_reset_cross_phase.cpp` |
| L3 | One user constraint at a time: Laja partition / cap without seepage; Maule partition, ordinary reserve, Invernada, Res. 105 split, Cota 425, manual years | `test_irrigation_laja_cap.cpp`, `test_irrigation_invernada_boundary.cpp`, `gtopt_expand/tests/test_laja_plp_fidelity.py`, `test_maule_plp_fidelity.py` |
| L4–L5 | End-to-end PLP → plp2gtopt → gtopt on `scripts/cases/plp_min_irrigation` (12 months × 2 hydrologies): Laja-only, Maule-only and both, strict PAMPL (every constraint assembled; a dangling reference aborts), monolithic and SDDP layouts | `scripts/plp2gtopt/tests/test_irrigation_e2e.py` (`-m integration`, ~20 s) |
| 2025 agreements | Savings / return, Volumen Pehuenche, deficit snapshot (799.9 / 800 / 800.1), 422.3 m target, DOH–Enel ledger and mixed use: C++ per mechanism; Python rendering + validation; e2e invariants (mass balance, windows, caps, level return to 30 Apr, exogenous schedule and cost-inert withdrawals, actuals, seepage none / proportional, Pehuenche ≥ 0, 120 hm³) | `test_irrigation_maule_savings.cpp`, `gtopt_expand/tests/test_maule_savings.py`, `plp2gtopt/tests/test_irrigation_maule_savings_e2e.py` |
| SDDP | Stop/sentinel mid-forward is not an infeasibility; hot start loads N > 0 cuts and warns when it ends cold | `test_sddp_forward_stop.cpp`, `test_sddp_hot_start_load.cpp` |

Global invariant checked by the e2e suite: no negative reservoir water
value and no negative ledger dual.

### 10.6 Agreement text vs PLP: difference table and options

The agreement TEXTS are the source of truth; PLP (CEN65
`genpdlajam.f`, `genpdlaja.f`, `genpdmaule.f` / `FijaMaule`) is a
reference that may err or be incomplete.  Every mechanism whose PLP form
differs from the text is selectable:

* `irrigation_model`: `agreement` (default, the form closest to the
  texts) or `plp` (alias `legacy`, the PLP form).  Set it with
  `plp2gtopt --irrigation-model`, `[plp2gtopt] irrigation_model`,
  `gtopt_expand laja|maule --irrigation-model`, or the key in
  `laja.json` / `maule.json`.  `plp2gtopt --legacy-profile cen`
  selects `plp`.
* `irrigation_options`: per-item overrides `{item: value}`
  (`--irrigation-option ITEM=VALUE`, repeatable; `[plp2gtopt]
  irrigation_options = ITEM=VALUE[,ITEM=VALUE]`).  They win over the
  model.

The resolver is `scripts/gtopt_expand/irrigation_model.py`.  Tests:
`gtopt_expand/tests/test_irrigation_model.py` (every item, both
values), `plp2gtopt/tests/test_irrigation_model_cli.py` (flags, config,
legacy profile) and `plp2gtopt/tests/test_irrigation_model_e2e.py`
(both models converted and solved on `scripts/cases/plp_min_irrigation`).

**Laja**

| # | Mechanism | Agreement text | PLP | gtopt before 2026-12 | Closer to the text | Option: values (`agreement` / `plp`) |
|---|---|---|---|---|---|---|
| L1 | Reserve economies (IVERF), 1958 mode | Cl. 6: cancelled when the lake rises above the lower cushion | `FijaLaja`: RHS 0 outside the cushion (`genpdlaja.f:912-917`) | Plain accumulator | PLP (= text) | `laja_reserve_economy`: `cancel` / `cancel`; `carry` = before |
| L2 | ENDESA economies vs spill (IVESF), 1958 mode | Cl. 7: the spill is charged to the economies pro rata | Lagged numeric debit through IVRBES (`genpdlaja.f:893-908`) | None | PLP | Known difference of the `plp` model, not planned (see below): the 1958 economías are not in force |
| L3 | Economy generation and use gates, 1958 mode | Cl. 6-7 | IVESN / IVERN rules, use gated per cushion | Unlinked accumulators | PLP | None: the 1958 regime is historical (2017 cl. 8 drops the economies) |
| L4 | Economies under the 2017 Acuerdo | None (cl. 8) | None (`genpdlajam.f`) | None | Equal | — |
| L5 | Forced El Toro flows (`NumCaudalToro`) | Not agreement terms (operational data) | First N stages: the stage average of El Toro fixed at `CaudalToro` with free blocks, riego cap row dropped (`genpdlajam.f:290`, `:761-780`) | Dropped with a warning | gtopt | `laja_forced_flows`: `ignore` / `apply` (stage-average equality `laja_toro_forzado_prom`, blocks free, as PLP) |
| L6 | Filtration in `qdefm` | 1958 cl. 3: complete 47 m³/s including seepage | Seepage at the stage-start volume | Same (`laja_qfilt`) | Equal | — |
| L7 | Saltos del Laja 7 m³/s (scarcity decree) | 2017 Acuerdo | Absent | Absent | Both deviate | Gap (needs decree data) |
| L8 | District (retiro) deficit | Delivery obligation | One slack per retiro on the stage average, delivery free over the blocks (`genpdlajam.f:302-303`, cost `:356`) | As PLP (default since 1.5.1); `per_block` measures them in each block | PLP | `laja_district_deficit`: `per_block` / `stage_average` |
| L8b | District delivery over the blocks | None | Free per block (`genpdlajam.f`); in the Maule PLP has one flow per stage (M14) | Free per block | Equal | `laja_delivery_shape`: `per_block` / `stage_uniform` (one flow per stage) |
| L9 | Unused rights | Rights end with the season | Ledger rows are equalities (`genpdlajam.f:229-252`): a right is lost only at its December reset | Free disposal at any stage (`forfeit`) | PLP | `unused_rights` (Laja and Maule): `forfeit` / `keep` |
| L10 | Hoya-intermedia inflow in `qdefm` | 1958 cl. 3: the lake makes up what the tributaries do not deliver | `GetQsLajaM` nets the primary demand by the hoya inflow of each simulation (`genpdlajam.f:403-473`) | Inflow of each scenario and aperture, as PLP | Equal (owner 2026-12-24) | `laja_qdefm_inflow`: `hydrology` / `mean` (one series: the mean of the hydrologies) (inflow rule on the hoya Flows) |
| L11 | First irrigators' demand per hydrology | 1958 cl. 3: the first irrigators are served from the tributaries and the filtration first | `GetQsLajaM` re-sets `QPRiego = min(QP, QFiltHist + QHoya)` per simulation (`genpdlajam.f:448-467`); the retiro deficit `qrhr` is booked against it (`:302-309`) | Demand of each scenario and aperture, as PLP | Equal (owner 2026-12-24) | `laja_primary_target`: `mean` (fixed `1o_reg` target netted by the mean hoya inflow) / `hydrology` (`laja_qpr` inflow-rule carrier; `1o_reg` + `1o_reg_deficit` >= share x `laja_qpr`, stage average, deficit priced as the target's `fcost`) |
| L12 | Irrigation districts (retiros) of `plplajam.dat` | 1958 cl. 3 / 2017 Acuerdo: every canal is served (first and new irrigators, emergency, Saltos del Laja) | The reader drops every retiro whose injection central is blank (`IF (NumCen.eq.0 .or. NumIny.eq.0) CYCLE`, `leelajam.f:290`), although the LP builder supports `ICenInyRiego = 0` (`genpdlajam.f:111`): a PLP reader bug.  In the CEN data RIEGZACO and RieTucapel are dropped and only RieSaltos is modelled, so PLP's `qdr` is a pure economic choice under the `qdefm` cap | All three districts | gtopt | `laja_districts`: `all` / `plp` (`plp` drops the blank-injection districts; `all` warns that PLP drops them) |
| L13 | Mixed right outside the season | 2017 Acuerdo Art. 1 b: the mixed volume not used by irrigation by the end of the season (1 May, or 20 May) may go to generation until 30 Nov | `qdmh` inside `qdrh + qdmh + qgah <= qdefm` in every stage (`genpdlajam.f:289-296`): with `qdefm` = 0 in May-Aug it is never used for generation | May-Nov stages: `laja_der_mixto` leaves the cap (`laja_retiro_maximo*_mixto_libre` rows) | gtopt | `laja_mixed_generation`: `until_november` / `riego_cap` |
| L14 | Electric-right usage cost (`CQVar(IQDE)`) | No agreement prices the electric volumes; 2017 Acuerdo Art. 3 c: no restriction on extraction rates or months | `+CQVar(IQDE) × FactMen` on `qde` (`genpdlajam.f:163-165`): 1150 USD/(m³/s·h) × 1.5 = 1725 USD/(m³/s·h) = 479 167 USD/hm³ in Dec–Jan in the CEN data (steering) | Kept under `rules_mode = legacy` | Text (no cost) | `laja_electric_cost`: `none` / `plp`; `laja_electric_cost_usd_hm3 = X` sets an explicit uniform cost (USD/hm³, every month) |
| L15 | Undelivered irrigation | Rights by order; no price | A price per district, month and category (`CRiegoNS`) | As PLP | Text | `offtake_requirement`: `available` (hard, up to the available water, §7.8) / `priced` |

**Maule**

| # | Mechanism | Agreement text | PLP | gtopt before 2026-12 | Closer to the text | Option: values (`agreement` / `plp`) |
|---|---|---|---|---|---|---|
| M1 | Ordinary-reserve rights | Art. 3b / 5b: 20 / 80 % of the reserve when it starts plus 20 / 80 % of the inflows since; the reserve share once per calendar year | `FijaMaule`: 0 in the normal regime; on entering the reserve `p·(V_util − 129)` at the first ordinary stage; accrual `p·QAflMaule` only in the ordinary regime; January re-provision | Accrual `≤ p·inflow` in every regime, capped at `p·452`; January provision 0 in the normal regime | PLP | `maule_reserve_ledger`: `reserve_start` / `reserve_start`; `accrue` = before.  `reserve_start` holds `p·452` in the normal regime (free refill, no inflow accrual) and accrues `p·inflow` in the ordinary regime.  The operation tables of the `plp` model use PLP's own entry value `p·(V_util − 129)` |
| M2 | La Invernada release rule | Art. 8: in a deficit season ENDESA releases at least the weekly inflow | `IQRNIN` only when `RelaxInvern = F` (T on the 2-year national case); `NoDesembInv` closes releases above the inflow in the ordinary regime | Followed `RelaxInvern`; `NoDesembInv` only warned | Agreement form (new) | `invernada_rule`: `always` / `plp_flags` |
| M3 | La Invernada economias | Art. 8: releases above the inflow that save deficit water are ENDESA's economias, outside the 250 / 350 hm³ counts; Supreme Court 2021: usable only in the upper portion | IVMDEIF / IQMEI in the partition; flags `EconInvernUsoEnReserva`, `AcumAnual`, `Costo`, `Activas` | None (2026-11 removed a dead ledger) | PLP (with the flags the ruling demands) | `invernada_economy`: `upper_portion` / `plp_flags`; `none` = before |
| M4 | Spill castigo (art. 9) | Economias reduced by the Laguna del Maule spill "por falta de espacio", cancelled when the spill reaches them | Spill subtracted from the COMPENSATION, lagged (`FijaMaule`, "restamos el rebalse") | None | gtopt (for the compensation) | `plp` model: PLP's form, through the operation tables; `agreement`: none, the text's form is not an LP row (see below) |
| M5 | Res. 105 shortfall price | Delivery obligation | `+CostoRiegoNS105` (`genpdmaule.f:536`): with `ValorRiego105` = 1100 > 1000 every unit booked as shortfall earns 100 | `CostoRiegoNS105 + ValorRiego105` | gtopt | `res105_shortfall`: `net` / `plp` |
| M6 | Rights flow caps | Art. 2: irrigation ≤ monthly curve × seasonal maximum; art. 4: ENDESA ≤ 30 m³/s daily | `IQMNRH` / `IQMORH` DINFTY in season, `IQMCEH` DINFTY in the normal regime | Curve × `GastoRiegoMax`; compensation ≤ `GastoElecDiaMax` | gtopt | `maule_flow_caps`: `agreement` / `plp` (1e4 m³/s, capped by the anchored turbine; the 30 m³/s of ENDESA bound the stage average, `maule_tope_elec_*_prom`, and in the PCP week of `gtopt_daily` each day too, `maule_tope_elec_diario`; the ordinary rights stay open below the extraordinary boundary) |
| M7 | Partition anchor | The rights are extractions; spilled water serves no entitlement | `qg + qv` (`genpdmaule.f:75-103`) | Generation only | gtopt | `anchor_spill`: `generation` / `generation_spill` |
| M8 | 2025 savings / return (Colbún–Pehuenche–JVRM) and DOH–Enel seasonal agreement | Acuerdo 2025-2035; Acuerdo DOH–Enel 2024-2025 | No ledger; only the Colbún minimum trajectory of `plpminembh.dat` (soft `emin`) stands in for the savings | Full model: `--maule-agreements FILE`, else the built-in A25 data (savings, return, §4.b caps with the Convenio Riego–Endesa curve above 800 hm³, Volumen Pehuenche, §6 Colbún ≥ 422.3 m.s.n.m. on 1 Oct net of the savings = 956.44 hm³, hard under `hard_first`, from the Colbún cubic `elevation_volume_curve` of the CEN IPLP workbook (add-in `Vol_COLBUN`, 9 cached points within 0.0004 hm³; note plpmaulen's "Cota 425" 979.46 hm³ is V(423 m))) | gtopt | `maule_savings`: `model` / `none`; own switch `--maule-savings-agreement a2025\|off` (cen profile: off; explicit wins) |
| M9 | CIPRESES generation | Not taxed | Costs only on storing in deficit stages | Fixed 2026-11 | Equal | — |
| M10 | Rights counters | — | Up-counters (`used ≤ cap`) | Remaining-rights ledgers | Equal primal | — (the up-counter dual is ≤ 0: negative water values) |
| M11 | Extraordinary reserve | Art. 6 | `IVMUTIL` lower bound | Hard floor | Equal | — |
| M12 | Winter supplementary quota | Art. 5d | Absent | Absent | Both deviate | Gap |
| M13 | Zone thresholds (extraordinary top, upper / intermediate boundary) | Art. 1: fixed volumes 170 / 500 / 900 hm³ of the original design; art. 2: the ordinary reserve shrinks 4 hm³ per m³/s of undeveloped irrigation | `VReservaExtraord` / `VReservaOrdinaria` from `plpmaulen.dat` (170 / 460 → 630 hm³ in 2026-10; 129 / 452 → 581 before) | Same data | Equal (data) | `maule_zone_thresholds`: `curve2025` / `plp` (r3: upper boundary 670 hm³, extraordinary from the data); `design1947` (170 / 500 → 670); numeric overrides `maule_extraordinary_hm3`, `maule_ordinary_hm3`, `maule_upper_min_hm3` (table below) |
| M14 | Res. 105 flow over the blocks | Minimum flow | One stage variable (`genpdmaule.f`) | Free per block | PLP | `res105_shape`: `per_block` / `stage_uniform` (Laja: `laja_delivery_shape`).  An intake without a slack that follows its river (Melado) stays per block |
| M16 | Res. 105 offtake deficit | Shares of the Res. 105 delivery | Slack only on HolgRiego offtakes (CEN data: Melado); with COLBUN out in March, Sur123SCDZ gets no water and every share falls to 0 | No priced deficit: exact shares, and Melado limited by its own river and canal | gtopt (owner 2026-12-24) | `maule_offtake_slack`: `plp` / `all` (every offtake) / `none` (agreement; no priced deficit: exact shares, and an offtake fed only by its own river, Melado, takes the least of its share of `QRiego105`, its canal, 19 m³/s, and the river inflow of the hydrology, like the ecological flows; with COLBUN out of service in a stage with `QRiego105` > 0 the converter warns: Sur 123 gets no water and the exact shares cancel the whole delivery, so move the maintenance from March to April, or split it by unit; `agreement_requirements=error` makes it critical: the conversion stops and writes no case) / `sur123scdz` (also Sur123SCDZ, priced like Melado; not enough with COLBUN out, MolinosOtros is fed behind it) |
| M15 | Inflow behind the irrigation deficit (`QDefRiego`) | Demand net of the basin inflow | Inflow of the simulated hydrology and of each aperture (`GetQsMaule`, `genpdmaule.f:597-634`) | Inflow of each scenario and aperture, as PLP; the mean asked the same water in dry and wet years | Equal (owner 2026-12-24) | `maule_deficit_inflow`: `mean` / `hydrology` (inflow rule on the carrier floor) |
| M17 | Maule irrigation reward vs its account | Irrigation is served up to its need | Served irrigation `qter` rewarded at `ValorRiegoMaule` (1100), every unit charged to `qdrah` at `CostoRiegoNSMaule` (1000) (`qter <= qdrah`, `QDefRiego − qinv <= qdrah`, `genpdmaule.f:404-416`, costs `:523-525`): any release, needed or not, earns 100 \$/(m³/s·h) ≈ 27.8 k\$/hm³.  On the CEN 3-year case gtopt drained the 179 hm³ ordinary-reserve irrigation account in April with a deficit of ~0 and spilled 43 m³/s at Los Cóndores | Same as PLP | gtopt | `maule_reward_mode`: `deficit_capped` / `plp`.  `deficit_capped` caps each reward at its account cost (`ValorRiegoMaule ≤ CostoRiegoNSMaule`, `ValorRiego105 ≤ CostoRiegoNS105`).  Inside the deficit `D = max(QDefRiego − qinv, 0)` `qdrah` is held at `D` anyway, so a served unit earns the reward; above `D` each unit raises `qdrah` by the same amount and nets ≤ 0, so a release beyond the need earns nothing and the water keeps its future value.  No new row or column, and it holds without the `QDefRiego` data |
| M18 | Monthly 25 m³/s ENDESA counter | Art. 4: every electric extraction ≤ 25 m³/s monthly mean (also the compensation of art. 5c and the economias of art. 8) | `IVMGEMF` counts `qmne + qmoe` only (`genpdmaule.f:268-272`) | Also `qmce` (+ `qmei` when the economias are emitted) | gtopt | `maule_monthly_electric`: `all_electric` / `plp` |
| M19 | Armerillo water of the Res. 105 delivery | Res. 105 is the river's flow distribution: all the water that reaches Armerillo | `qarmr = qhi + qinverh + qmauleh`, both lakes' generation + vertimiento + seepage (`genpdmaule.f:135-142, 386-400, 419-425`) | Spill arcs of both lakes included (fixed 2026-12; before: generation + seepage only) | Equal | — |
| M20 | Irrigation-labelled lake release vs the deficit | Art. 2/3: the lake only completes the river's irrigation deficit | `qterh <= qdrah`, `QDefRiego <= qdrah + qinvh` (`genpdmaule.f:404-416`): `qdrah` bounded below only, so under a reward capped at the account cost lake water beyond the deficit can be booked as irrigation (net 0) and escape ENDESA's 250 hm³ / 20 % / 25 m³/s limits (CEN 3-year case, agreement model: 117 hm³ of April ordinary riego vs a ~18 hm³ deficit) | `qdrah <= QDefRiego` (`maule_deficit_tope`); `maule_irrigation_cap_inflow` picks the QDefRiego: `mean` (one pinned series; infeasible in dry hydrologies when the deficit floor is per hydrology) or `hydrology` (default; per scenario / aperture carriers pinned by `fmin_rule` = `fmax_rule`, FlowRight `fmax_rule`, PLP GetQsMaule) | gtopt | `maule_irrigation_cap`: `deficit` / `none`; `maule_irrigation_cap_inflow`: `hydrology` / `mean` |
| M21 | La Invernada art. 8 feasibility | Art. 8: in a deficit season La Invernada releases at least its natural inflow | `RelaxInvern = T` switches IQNINV off; CostoEmbalsar 1500 / CostoNoEmbalsar 1000 USD/(m³/s·h) steer it | rule always on; spill passes the inflow on (counts as release); storing slack priced VOLL × energy factor of the Invernada chain (elastic convention, not the water value, which would make storing break-even); releasing more is free | gtopt | `invernada_relaxation`: `elastic` / `plp` |
| M22 | Rows of the ordinary and extraordinary reserve | Not defined | One row per stage: final volume >= 129 hm³, use and accrual of the whole stage, accrual = 20 / 80 % of the inflow (`genpdmaule.f:300-329`) | As PLP, with the floor only in the stage that closes a month (`month_end`, default since 1.5.1; the same with monthly stages); `per_block` holds them on the typical day of the month, which multiplies the water value | PLP | `maule_reserve_rows`: `per_block` / `stage_end` / `month_end` |
| M23 | Reserve right granted from the lake, in the cuts | — | The January grant (0.8 / 0.2 × (V − 129 hm³), `genpdmaule.f:977-987`) is a constant of the stage: the cut leaves out its slope with V | With operation tables the grant keeps its slope; `operation_tables = rules` still has the gap | gtopt | `grant_volume_slope`: `cut` / `none` |
| M24 | Electric 20 % of the reserve on re-entry | Art. 5b: counted once per calendar year | Granted again on every entry (`genpdmaule.f:802-810`) | Once per calendar year (operation tables) | Text | `maule_reserve_electric`: `once_a_year` / `each_entry` |
| M25 | Undelivered Res. 105 / 1947 irrigation | The lake completes the curve while the rights and the reserve allow it; no price | A price on the Res. 105 delivery and again on the 1947 account | As PLP | Text | `offtake_requirement`: `available` / `priced`; `maule_shortage_price`: `once` / `twice` (§7.8) |
| M26 | A shortage over the months of a season | Not defined | `friego_corr` (`genpdmaule.f:612-640`), off in the CEN data | None | Open | `maule_shortage_spread`: `season` / `none` |
| M27 | Canelón intake | Not an agreement term | `CostoCanelon` 10 USD/(m³/s·h) | As PLP | Text | `maule_canelon_cost`: `none` / `plp` |
| M28 | Months with the Res. 105 curve above the 1947 table | The 1947 table (art. 2); Res. 105 does not name the lake | The lake may complete the Res. 105 curve in the season (`genpdmaule.f:526, 819-831`) | As PLP | Open | `maule_lake_supply`: `res105` / `convenio_1947` (§7.8) |

What PLP lacks of the 2025 savings model (M8): the savings account
itself (Sep–Nov saving × 0.98, rainy days, Colbún spill deduction,
250 hm³ cap, 50 hm³ room), the return window and its yearly share of the
Res. 105 curve, the expiry on 30 April, the Volumen Pehuenche account
(§4.c), the deficit caps under 800 hm³ on 1 September (§4.b), the
422.3 m Colbún level net of the savings (§6), and the DOH–Enel ordinary
and mixed-use volumes.  The `plp` value drops the whole block; the
converted `plpminembh.dat` Colbún minimum stays.

The new rows keep the 2026-11 rules: no new penalty (the economia and
the reserve refill are hard identities, the regime gates are fixed
carriers read at the stage-start volume, so no row holds a reservoir
volume column), and spillage stays free.  The `plp` model reintroduces
only what PLP prices.

**Laguna del Maule zone thresholds (M13).**  The 1947 Convenio
defines the three portions as fixed volumes of the original design;
the 1998 ENDESA operating manual (MOL-4.8, published by the JVRM as
its 2013 manual) ties them to elevations on the 1998 capacity curve;
PLP reads them as hm³ from `plpmaulen.dat`.  No text says which form
prevails when the capacity curve changes, so both models keep the
data by default (`plp`).

| Threshold | Text definition | PLP value (`plpmaulen.dat` 2026-10) | New-curve value (source) | Confidence |
|---|---|---|---|---|
| Top of the extraordinary reserve (lower portion) | 1947 art. 1: 170 hm³ (art. 6: used only by agreement).  1998 manual: 2 152.14–2 156.17 m a.s.l. | `VReservaExtraord` 170 (129 before 2026-10) | not published: the volume at 2 156.17 m on the 2026 DGA curve is unknown | high for 170 hm³ as a volume; none for the elevation |
| Ordinary reserve (intermediate portion), size | 1947 art. 1: 500 hm³; art. 2: −4 hm³ per m³/s of irrigation not developed below 200 m³/s, at least 340.  1998 manual: 460 hm³, 2 156.17–2 165.77 m | `VReservaOrdinaria` 460 (452 before) | 500, derived: 670 − 170 if the lower portion stays 170 | medium: 460 means 190 m³/s developed, while PLP's `GastoRiegoMax` is 200 (which would give 500) |
| Upper / intermediate boundary | 1947 art. 1: 170 + 500 = 670 hm³ at full development.  1998 manual: 630 hm³ (170 + 460) at 2 165.77 m | 630 (581 before) | 670 hm³: JVRM Memoria Anual 2025-2026 (the lake at 670 hm³ on 31 Mar 2026 "coincides with" the boundary; the DGA adopted a new capacity curve in January 2026, total about 1 500 hm³ against 1 420 in 1998) | low: one statement in a private users' association report.  The DOH–Enel 2024-25 agreement and the DOH 2026 projection give no number |
| Upper portion, size | 1947 art. 1: 900 hm³ (1 570 hm³ design).  1998 manual: 790 hm³ | implied (total − boundary) | about 830 hm³ (≈ 1 500 − 670) | low |

Two readings give 670 hm³.  One is the 1947 volumes at full
irrigation development (170 + 500, `design1947`): sourced from the
public 1947 text, but it assumes that the art. 2 reduction no longer
applies, which no source confirms.  The other is the 1998 elevation
2 165.77 m on the 2026 curve (`curve2025`): its only source is the JVRM
Memoria, which is cited and never redistributed.  Since the only
source for 670 under the new curve is that report, 670 is an explicit
opt-in and the default stays on the PLP data.

**r3 (owner, 2026-12-22): `curve2025` is the agreement default.**  The
post-2012 document wins over the PLP data where it defines a zone.  It
defines only the upper / intermediate boundary (670 hm³ on 31 Mar 2026
"coincide con el límite de las porciones superior e intermedia",
JVRM Memoria 2025-26 p. 67-68); it defines no lower boundary, so the
extraordinary reserve follows PLP (`VReservaExtraord`, 129 hm³ in the
CEN data).  `--irrigation-model plp` (and `--legacy-profile cen`) keep
`plp`.

* `maule_zone_thresholds = plp` (plp model): `VReservaExtraord` /
  `VReservaOrdinaria` as read.
* `design1947`: 170 / 500 hm³ (upper boundary 670), whatever the data.
* `curve2025`: extraordinary top from the data, upper boundary
  670 hm³ (ordinary = 670 − extraordinary).
* Numeric overrides, which win over the mode:
  `maule_extraordinary_hm3 = X` replaces the extraordinary top (the
  ordinary size of the base is kept, except under `curve2025`, whose
  upper boundary is fixed); `maule_upper_min_hm3 = X` replaces the
  upper boundary; `maule_ordinary_hm3 = X` sets the upper boundary to
  extraordinary + X.  Upper and ordinary together must agree.

The values are on PLP's useful-volume axis (above `VEmbalseUtilMin`,
which is 0 in every CEN case, so they equal the lake volume the JVRM
reports).  They move every zone element: the extraordinary floor
(`maule_reserva_extraordinaria`), the regime gate, the ordinary-reserve
ledgers (the `p · ordinary` provisions and their bound rules) and the
Invernada economía gate.  Examples:
`plp2gtopt --irrigation-option maule_zone_thresholds=curve2025`,
`[plp2gtopt] irrigation_options = maule_upper_min_hm3=670`, or
`"irrigation_options": {"maule_upper_min_hm3": 670}` in `maule.json`.

**What the `plp` model sets between stages.**  PLP computes several
values outside the LP from the previous stage.  The operation tables
([input data §3.46](input-data.md#346-operation-table)) do the same
(`operation_tables = tables`, the default of both models):

* **Maule regime and ordinary-reserve rights (M1)**: from the volume at
  the stage start, with `p · (V_util − VReservaExtraord)` on entering
  the reserve and every January.
* **Compensation**: the January provision less the Laguna del Maule spill
  of the previous stage (M4).  At `VCompElecMax` the balance is set, so
  the cuts have no slope on it (PLP `CompElecMaxed`).
* **La Invernada economias (M3)**: the release above the net inflow of the
  previous deficit stage; lost in January unless `AcumAnual`.
* **Laja rights**: set in December from the volume; the irrigation right
  starts less the water taken in advance, whose slope stays in the cuts.
* **`QDefRiego`, the Invernada deficit class, `QDefLajaM` and cota 425**:
  from the inflow of each hydrology and the stage-start volumes.

PLP also counts the overflow of both lakes in the flow they deliver
(`qmauleh`, `qinverh`: the Armerillo and delivery rows, never the split of
the rights nor the Invernada deficit release).  The
spillway of La Invernada is for emergencies and is not operated as a
release, so no gtopt model counts it.  To compare with PLP:
`--set ampl.conv_maule.cuenta_vertimiento=1` (no new conversion).
Convert with `--plp-spill-costs` too: PLP prices that overflow (5000 USD
per m3/s and hour at LMAULE).  Without the price a counted spill pays off
through the Res. 105 delivery, and the lake spills below its maximum.

**Known difference of the `plp` model (not planned).**  The Laja cl. 7
spill debit (L2) is not in force: the 2017 Acuerdo cl. 8 dropped the 1958
economías, and CEN's PLP runs the 2017 model (`genpdlajam.f`).

**Why the art. 9 castigo is not an LP row in the `agreement` model.**
The text gives `e⁺ = max(e + saving − use − spill, 0)`: the spill
reduces the economías and cancels them when it reaches them.  That
`max` is not convex.  As a hard identity (`extraction = use + spill`
on the economía ledger, whose balance is ≥ 0) the row forbids any
spill larger than the balance.  The balance is 0 most of the time, so
a forced spill from a full lake would make the stage infeasible.  With
a free slack (`extraction + c = use + spill`, `0 ≤ c ≤ spill`) the LP
sets `c = spill` and the castigo never binds: the convex hull of the
two branches is the ledger without castigo.  The exact form needs a
binary per stage (a MIP in every SDDP stage, which breaks cut
validity) or the lagged update above.  No option item was added.

Also found (fixed 2026-12, M17): `maule_gasto_normal_riego` /
`maule_gasto_ordinario_riego` earned `ValorRiegoMaule` (1100) while
`maule_deficit_riego` costs `CostoRiegoNSMaule` (1000) through
`maule_riego_cargado`; the converter's sanity check reported it as a
phantom reward.  It is a PLP problem, not a text-vs-PLP difference, so
the default now caps the reward (`maule_reward_mode`).

### 10.7 Averaging periods and kinds of stage

The agreements speak of days, weeks, months, seasons and years.  They never
speak of blocks.  A case can have three kinds of stage, whatever the method
that solves them (names of [user constraints, section 6](user-constraints.md)):

- `chronological`: the real hours one after another (the PCP week);
- `typical_period`: a typical day or week that repeats, with its blocks in
  order and its end linked to its start.  It rebuilds an approximate
  chronology, so ramps between blocks have a meaning;
- `load_blocks`: plain load blocks, in no order.

| Period | Rule | `chronological` (hourly week) | `typical_period` | `load_blocks` |
|---|---|---|---|---|
| Daily mean | Maule, 1947 art. 4: ENDESA ≤ 30 m³/s | Exact: one row per day, `maule_tope_elec_diario` (`gtopt_daily --maule-daily-electric`) | Exact for the typical day: the mean of the stage is the mean of the day | Approximate: mean of the stage; one day can pass it |
| Weekly mean | Maule, 1947 art. 8: La Invernada releases at least its weekly inflow in a deficit season (`invernada_nivel`) | Exact in a stage of one week | Exact for a typical week; else mean of the stage | Exact in a stage of one week; approximate in a month |
| Monthly mean | Maule, 1947 art. 4: ENDESA ≤ 25 m³/s (`maule_vol_gasto_elec_mensual`) | Volume account: the week draws on what is left of the month | The same account | The same account |
| Monthly value | Need of the Laja irrigators (`laja_retiro_maximo`); Res. 105 curve and district shares | Mean of the week, with the value of its month | Mean of the stage | Mean of the stage |
| Month end | Floor of the extraordinary reserve of the Laguna del Maule, 129 hm³ (`maule_reserve_rows = month_end`) | Only when the month ends in the stage | The same | The same |
| Season | Laja rights (December), anticipated use and Maule irrigation (September) | Volume account carried between stages | The same account | The same account |
| Year | Maule electric 250 hm³, reserve rights (January) | Volume account carried between stages | The same account | The same account |

What follows from it:

- **Accounts are the same in every kind.**  They are state variables.  An
  hourly week inside a month does not have to meet the month: it leaves the
  rest of the account to the next stage, whose value comes from the cuts.
- **Only the means shorter than the stage differ.**  In the CEN data these
  are the 30 m³/s of a day and the weekly inflow of La Invernada.
- **Deliveries over the blocks** (`laja_delivery_shape`, `res105_shape`):
  `per_block` lets the flow change every hour of the hourly week;
  `stage_uniform` gives one flow for the whole week, or for the whole month.
- **Values at the start of the stage** (zones of the lakes, seepage by volume
  segment, grant of rights) are updated once per stage: every week in weekly
  stages, every month in monthly ones.
- **A week that crosses the 1st of a month** is one stage: it takes the month
  of its first day, and the accounts of the new month open in the next stage.
- **The block version of the week** (`gtopt-daily coarsen`) turns the daily
  row into one weekly budget, the sum of the daily limits.
- **Uninodal levels of the cascade** solve without the agreements in every
  kind of stage.

In a PAMPL file the kind of stage is a domain, so a rule can have one text for
each (from gtopt 1.6):

```text
constraint daily: sum{b in day} dur[b] * q <= 24 * 30, for(stage in chronological);
constraint mean:  sum{b in stage} dur[b] * (q - 30) <= 0, for(stage in typical_period);
```

---

## 11. Configuration and Usage

Irrigation cases reach GTOpt through a three-stage pipeline:

```text
Stage 1 ── PLP .dat files ─────────────▶ canonical JSON
           (plplajam.dat, plpmaulen.dat)  (laja.json, maule.json)
           tool: plp2gtopt

Stage 2 ── canonical JSON ─────────────▶ gtopt entities + PAMPL
           (laja.json, maule.json)        (flow_right_array, volume_right_array,
                                           laja.pampl, maule.pampl)
           tool: gtopt_expand

Stage 3 ── gtopt entities + system ────▶ LP/MIP solution
           (system.json + *.pampl)        (results/*.parquet)
           tool: gtopt
```

Stages 1 and 2 are decoupled so that hand-authored ``laja.json`` /
``maule.json`` can be fed straight into Stage 2, bypassing PLP entirely.
The canonical JSON schema is documented in the module docstrings of
``scripts/gtopt_expand/laja_agreement.py`` and
``scripts/gtopt_expand/maule_agreement.py``.

### 11.1 Stage 1 — PLP-to-gtopt Conversion

```bash
# Convert PLP case including irrigation agreements
plp2gtopt -i /path/to/plp_case -o /path/to/gtopt_case

# With first scenario only (faster)
plp2gtopt -i /path/to/plp_case -o /path/to/gtopt_case --first-scenario
```

The converter automatically detects `plplajam.dat` and `plpmaulen.dat`
in the input directory, writes canonical `laja.json` / `maule.json`
artifacts, and (for backward compatibility) also emits the Stage-2
entity and PAMPL files directly.

`--irrigation-model {agreement,plp}` (default `agreement`; `legacy` =
`plp`; `--legacy-profile cen` selects `plp`) and the repeatable
`--irrigation-option ITEM=VALUE` choose the form of every mechanism
where PLP and the agreement texts differ (§10.6).  They are stamped
into `laja.json` / `maule.json` as `irrigation_model` /
`irrigation_options`; `gtopt_expand laja|maule` takes the same flags.

### 11.2 Stage 2 — `gtopt_expand` CLI

The `gtopt_expand` package (`scripts/gtopt_expand/`) is the
canonical Stage-2 transform.  It consumes a canonical JSON agreement
description and emits the corresponding GTOpt entity arrays plus the
companion PAMPL file.

```bash
# Laja: laja.json → laja_entities.json + laja.pampl
gtopt_expand laja \
    --input  cases/my_case/laja.json \
    --output cases/my_case/irrigation/

# Maule with explicit per-stage metadata (calendar months)
gtopt_expand maule \
    --input  cases/my_case/maule.json \
    --output cases/my_case/irrigation/ \
    --stages cases/my_case/stages.json

# Show the package version
gtopt_expand --version
```

Flags:

| Flag | Default | Description |
|------|---------|-------------|
| `--input PATH` (alias `--in`) | — | Path to `laja.json` or `maule.json`. |
| `--output DIR` (alias `--out`) | — | Directory where entities JSON and `.pampl` are written. |
| `--stages PATH` | `None` | Optional JSON file with per-stage `{number, month}` dicts (or `{"stages": [...]}` wrapper). When omitted, monthly arrays stay in raw hydro-year (Laja) or calendar (Maule) form — convenient for cases that don't need per-stage materialization. |
| `--last-stage N` | `-1` (all) | Truncate the stage list to the first `N` stages. |
| `--blocks-per-stage N` | `1` | Replicate each per-stage value across `N` blocks for block-level schedules. |
| `--version` | — | Print package version and exit. |

**Outputs:**

- `<artifact>_entities.json` — contains `flow_right_array` and
  `volume_right_array` (and, when constraints are inline,
  `user_constraint_array`).
- `<artifact>.pampl` — AMPL constraint definitions and parameters,
  referenced from the entities file via `user_constraint_file`
  (both singular and plural `user_constraint_files` are accepted
  by the C++ `System` parser).

**Exit codes:**

| Code | Meaning |
|------|---------|
| `0` | Success. Writes a one-line `wrote <path>` summary to stderr. |
| `2` | Input/validation/IO error (missing file, malformed JSON, schema key missing, template failure). A one-line `ERROR: ...` is written to stderr. |

**`--stages` file format:** a plain list, or an object with a `stages`
key, of per-stage dicts. Each dict must contain at least `number` (1-based
stage index) and `month` (1 = January .. 12 = December, calendar months):

```json
[
  {"number": 1, "month": 4},
  {"number": 2, "month": 5},
  {"number": 3, "month": 6}
]
```

The Laja agreement translates calendar months back to hydrological-year
indices (April = 0 .. March = 11) internally, so the `--stages` file
should always use **calendar** months regardless of agreement.

### 11.3 Output Files

The full pipeline produces:
- `system.json` — the physical system; `system_files` names the agreement
  files
- `laja_water_rights.json`, `maule_water_rights.json` — the rights
  (`flow_right_array`, `volume_right_array`), the operation tables
  (`operation_table_array`) and the PAMPL file of each agreement
- `laja.pampl` — Laja constraint definitions and parameters
- `maule.pampl` — Maule constraint definitions and parameters

gtopt writes the table values of each stage to
`OperationTable/<output>_sol` (one column per table uid).

### 11.4 Running with LP Debug

To inspect the irrigation LP structure:

```bash
gtopt /path/to/case --lp-debug \
  -s lp_debug_options.json
```

(`--lp-debug` automatically enables all four LP naming fields, so the
generated `.lp` files carry full column and row names without any extra
flag.)

Where `lp_debug_options.json` contains:

```json
{
  "options": {
    "lp_debug": true,
    "lp_compression": "uncompressed"
  }
}
```

This writes `.lp` files to `results/logs/` where irrigation variables
and constraints can be inspected.

---

## 12. See Also

### Agreement Template Specifications

- **[Laja Agreement Template](../scripts/gtopt_expand/templates/laja.md)** —
  Complete specification of the Laja irrigation agreement: basin topology
  (Mermaid diagrams), piecewise-linear volume zone model (LaTeX formulas),
  FlowRight/VolumeRight/UserConstraint entity definitions (`laja.tson`),
  the operation table, and AMPL constraint parameters (`laja.tampl`)
- **[Maule Agreement Template](../scripts/gtopt_expand/templates/maule.md)** —
  Complete specification of the Maule irrigation agreement: three-zone
  reservoir operation, Armerillo control point, La Invernada winter
  storage, Resolution 105 ecological flow, 7 irrigation districts,
  entity definitions (`maule.tson`), operation tables and constraints
  (`maule.tampl`)

### Agreement Texts and Analysis

- **[Irrigation sources and analysis](irrigation/README.md)** — index of
  the agreement PDFs (title, issuer, date, official URL) in
  [`irrigation/sources/`](irrigation/sources/), and the clause-to-model
  analyses in [`irrigation/analysis/`](irrigation/analysis/)

### Reference Documentation

- **[User Constraints — Syntax Reference](user-constraints.md)** —
  Complete constraint expression syntax and PAMPL format
- **[Input Data Reference](input-data.md)** — JSON schema for
  FlowRight, VolumeRight, and UserConstraint fields
- **[Mathematical Formulation](formulation/mathematical-formulation.md)**
  — LP/MIP formulation including water rights
- **[PLP Implementation Analysis](irrigation/analysis/plp_implementation.md)**
  — Detailed Fortran source analysis
- **[PLP vs gtopt LP Comparison](lp-comparison.md)** — Full LP
  comparison covering generators, demands, lines, hydro, batteries,
  and SDDP structure (non-irrigation elements)
- **[LP Column & Row Audit](irrigation/analysis/lp_column_row_audit.md)**
  — Exhaustive PLP vs gtopt variable/constraint comparison

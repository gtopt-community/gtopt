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
6. [Laja Agreement (Convenio del Laja)](#6-laja-agreement-convenio-del-laja)
7. [Maule Agreement (Convenio del Maule)](#7-maule-agreement-convenio-del-maule)
   - [Hard-first rules (--rules-mode)](#76-hard-first-rules---rules-mode)
8. [PLP-to-gtopt Name Mapping](#8-plp-to-gtopt-name-mapping)
9. [PLP vs GTOpt LP Comparison](#9-plp-vs-gtopt-lp-comparison)
   - [LP Variable Naming Conventions](#90-lp-variable-naming-conventions)
   - [Coefficient Scaling](#90b-coefficient-scaling)
   - [Reservoir Balance Comparison](#97-reservoir-balance-comparison-stage-1-block-1-dur7h)
   - [Objective Coefficient Comparison](#98-objective-coefficient-comparison-laja-march)
   - [Volume Right Bounds Comparison](#99-volume-right-bounds-comparison-march)
10. [Known Simplifications and Gaps](#10-known-simplifications-and-gaps)
    - [Agreement text vs PLP: difference table and options](#106-agreement-text-vs-plp-difference-table-and-options)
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
bounds are updated accordingly.  FlowRight and VolumeRight evaluate the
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
| `reset_monthly` | OptBool | Re-provision at every new calendar month |
| `reset_value` | OptReal | Explicit provision at reset [hm³] (e.g. 0 for an up-counter) |
| `reset_debit_right` / `reset_credit_right` | OptSingleId | Right debited from / credited to the provision at reset |
| `bound_rule` | Optional | Volume-dependent dynamic bound |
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
where disposal would erase a debt.

**Demand constraint per stage** (if `demand > 0`):

```
Σ_b [ fcr × dur(b) × extraction(b) ] + fail >= demand / escale
```

**Reset at `reset_month`:**
When the stage month matches `reset_month`, the VolumeRight is
re-provisioned.  With a `bound_rule`, the new initial volume is computed
from the piecewise-linear function evaluated at the physical reservoir's
current volume.  Without a bound rule, the volume resets to `emax`.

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

See [User Constraints — Syntax Reference](user-constraints.md) for the
complete constraint expression syntax.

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

### 6.5 UserConstraints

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

### 7.4 UserConstraints

| Name | Expression | Purpose |
|------|-----------|---------|
| `invernada_balance` | `deficit + sin_deficit + caudal_natural = embalsar + no_embalsar` | Invernada flow balance |
| `maule_pct_ordinario_elec` | `elec_ord <= pct% × (elec_ord + irr_ord)` | Electric share cap in ordinary zone |
| `maule_pct_ordinario_riego` | `irr_ord <= pct% × (elec_ord + irr_ord)` | Irrigation share cap in ordinary zone |
| `dist_retiro_*` | `district.flow {<= or =} pct% × normal_irrigation` | Per-district proportional allocation |

### 7.5 2025 agreements (opt-in, alongside the 1947 Convenio + Res. 105)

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

### 10.3 Penalty inventory (after the revision)

| Penalty / reward | Value | Source |
|------------------|-------|--------|
| Maule `deficit_riego` (qdrah) | −`CostoRiegoNS` uvalue | PLP `genpdmaule.f` (+1000) |
| Maule district deficits (qrhh) | −(`CostoRiegoNS105` + `ValorRiego105`) uvalue | PLP +1000, plus the qa105 reward so a shortfall never earns it |
| Maule `resolucion_105` (qa105) reward | `valor_riego_res105` | PLP (−1100) |
| Invernada `embalsar` / `no_embalsar` | 1500 / 1000 | PLP qhinv / qhnein; only when `RelaxInvern = F` (not on the 2-year national case) |
| Maule Canelon | `costo_canelon` | PLP; only with an anchored Canelon central |
| Laja deficits (`fail_cost`) | 1100 × district factor (RIEGZACO 1.5, Tucapel 1.0, Saltos 0.2) × monthly NS factor, pinned | PLP `plplajam.dat` |
| Laja usage costs (uvalue) | electric 1150 × FactMen, mixed 0.1, anticipado 1.0 (riego 0) | PLP `CQVar` |
| Reservoir `soft_emin` COLBUN, RAPEL | 10 $/dam³ | PLP `plpminembh.dat` |
| Hydro `pmin_fcost` | water-value anchor (≈215 $/MWh on a 2-year national case) | gtopt `--soft-min-flows`, NOT PLP (PLP pmin is hard); `--no-soft-min-flows` restores the hard floor |

Spillage carries no cost.

The Res. 105 (`qa105`) and Maule riego rewards are kept as PLP prices
them: `qa105` is bounded by the physical Armerillo flow, so it is a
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
| L5 | Forced El Toro flows (`NumCaudalToro`) | Not agreement terms (operational data) | First N stages: El Toro capped at `CaudalToro`, riego cap row dropped (`genpdlajam.f:290`, `:761`) | Dropped with a warning | gtopt | `laja_forced_flows`: `ignore` / `apply` (block cap; it implies PLP's stage-average cap) |
| L6 | Filtration in `qdefm` | 1958 cl. 3: complete 47 m³/s including seepage | Seepage at the stage-start volume | Same (`laja_qfilt`) | Equal | — |
| L7 | Saltos del Laja 7 m³/s (scarcity decree) | 2017 Acuerdo | Absent | Absent | Both deviate | Gap (needs decree data) |

**Maule**

| # | Mechanism | Agreement text | PLP | gtopt before 2026-12 | Closer to the text | Option: values (`agreement` / `plp`) |
|---|---|---|---|---|---|---|
| M1 | Ordinary-reserve rights | Art. 3b / 5b: 20 / 80 % of the reserve when it starts plus 20 / 80 % of the inflows since; the reserve share once per calendar year | `FijaMaule`: 0 in the normal regime; on entering the reserve `p·(V_util − 129)` at the first ordinary stage; accrual `p·QAflMaule` only in the ordinary regime; January re-provision | Accrual `≤ p·inflow` in every regime, capped at `p·452`; January provision 0 in the normal regime | PLP | `maule_reserve_ledger`: `reserve_start` / `reserve_start`; `accrue` = before.  `reserve_start` holds `p·452` in the normal regime (free refill, no inflow accrual) and accrues `p·inflow` in the ordinary regime.  PLP's entry provision differs only by the drawdown of the crossing stage (`p·(V_util − 129)` instead of `p·452`); a known difference of the `plp` model, not planned (see below) |
| M2 | La Invernada release rule | Art. 8: in a deficit season ENDESA releases at least the weekly inflow | `IQRNIN` only when `RelaxInvern = F` (T on the 2-year national case); `NoDesembInv` closes releases above the inflow in the ordinary regime | Followed `RelaxInvern`; `NoDesembInv` only warned | Agreement form (new) | `invernada_rule`: `always` / `plp_flags` |
| M3 | La Invernada economias | Art. 8: releases above the inflow that save deficit water are ENDESA's economias, outside the 250 / 350 hm³ counts; Supreme Court 2021: usable only in the upper portion | IVMDEIF / IQMEI in the partition; flags `EconInvernUsoEnReserva`, `AcumAnual`, `Costo`, `Activas` | None (2026-11 removed a dead ledger) | PLP (with the flags the ruling demands) | `invernada_economy`: `upper_portion` / `plp_flags`; `none` = before |
| M4 | Spill castigo (art. 9) | Economias reduced by the Laguna del Maule spill "por falta de espacio", cancelled when the spill reaches them | Spill subtracted from the COMPENSATION, lagged (`FijaMaule`, "restamos el rebalse") | None | gtopt (for the compensation) | None in either model: PLP's form is a known difference of the `plp` model, not planned; the text's form is not an LP row (see below) |
| M5 | Res. 105 shortfall price | Delivery obligation | `+CostoRiegoNS105` (`genpdmaule.f:536`): with `ValorRiego105` = 1100 > 1000 every unit booked as shortfall earns 100 | `CostoRiegoNS105 + ValorRiego105` | gtopt | `res105_shortfall`: `net` / `plp` |
| M6 | Rights flow caps | Art. 2: irrigation ≤ monthly curve × seasonal maximum; art. 4: ENDESA ≤ 30 m³/s daily | `IQMNRH` / `IQMORH` DINFTY in season, `IQMCEH` DINFTY in the normal regime | Curve × `GastoRiegoMax`; compensation ≤ `GastoElecDiaMax` | gtopt | `maule_flow_caps`: `agreement` / `plp` (1e4 m³/s, capped by the anchored turbine) |
| M7 | Partition anchor | The rights are extractions; spilled water serves no entitlement | `qg + qv` (`genpdmaule.f:75-103`) | Generation only | gtopt | `anchor_spill`: `generation` / `generation_spill` |
| M8 | 2025 savings / return (Colbún–Pehuenche–JVRM) and DOH–Enel seasonal agreement | Acuerdo 2025-2035; Acuerdo DOH–Enel 2024-2025 | No ledger; only the Colbún minimum trajectory of `plpminembh.dat` (soft `emin`) stands in for the savings | Full model (`--maule-agreements`) | gtopt | `maule_savings`: `model` / `none` |
| M9 | CIPRESES generation | Not taxed | Costs only on storing in deficit stages | Fixed 2026-11 | Equal | — |
| M10 | Rights counters | — | Up-counters (`used ≤ cap`) | Remaining-rights ledgers | Equal primal | — (the up-counter dual is ≤ 0: negative water values) |
| M11 | Extraordinary reserve | Art. 6 | `IVMUTIL` lower bound | Hard floor | Equal | — |
| M12 | Winter supplementary quota | Art. 5d | Absent | Absent | Both deviate | Gap |
| M13 | Zone thresholds (extraordinary top, upper / intermediate boundary) | Art. 1: fixed volumes 170 / 500 / 900 hm³ of the original design; art. 2: the ordinary reserve shrinks 4 hm³ per m³/s of undeveloped irrigation | `VReservaExtraord` / `VReservaOrdinaria` from `plpmaulen.dat` (170 / 460 → 630 hm³ in 2026-10; 129 / 452 → 581 before) | Same data | Equal (data) | `maule_zone_thresholds`: `plp` / `plp`; `design1947` (170 / 500 → 670), `curve2025` (upper boundary 670 hm³, opt-in); numeric overrides `maule_extraordinary_hm3`, `maule_ordinary_hm3`, `maule_upper_min_hm3` (table below) |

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

* `maule_zone_thresholds = plp` (both models): `VReservaExtraord` /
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

**Known differences of the `plp` model (not planned).**  Three PLP
mechanisms are numeric per-stage updates computed outside the LP from
the previous stage's solution (as `reset_credit_right` does for the
compensation).  SDDP cuts do not see such updates.  gtopt does not
implement them and has no plan to:

* **Laja cl. 7 spill debit (L2)**: not in force.  The 2017 Acuerdo
  cl. 8 dropped the 1958 economías, and CEN's PLP runs the 2017 model
  (`genpdlajam.f`).
* **Maule art. 9 spill debit (M4)**: it needs a spill "por falta de
  espacio" from a lake at about 670–830 hm³ of about 1 500 hm³, with
  the DOH 2026-35 projections flat or falling.  PLP also applies it to
  the compensation, not to the economías the text names.
* **Exact ordinary-reserve entry provision (M1)**: it differs from
  `reserve_start` only by the drawdown within the crossing stage
  (`p · (V_util − VReservaExtraord)` instead of `p · VReservaOrdinaria`).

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

Also found: `maule_gasto_normal_riego` / `maule_gasto_ordinario_riego`
earn `ValorRiegoMaule` (1100) while `maule_deficit_riego` costs
`CostoRiegoNSMaule` (1000) through `maule_riego_cargado`; the
converter's sanity check reports it as a phantom reward.  Neither
model changes it (it is not a text-vs-PLP difference); it is listed
for review.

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
- `system.json` — contains `flow_right_array`, `volume_right_array`, and
  `user_constraint_files` pointing to the PAMPL files
- `laja.pampl` — Laja constraint definitions and parameters
- `maule.pampl` — Maule constraint definitions and parameters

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
  and AMPL constraint parameters (`laja.tampl`)
- **[Maule Agreement Template](../scripts/gtopt_expand/templates/maule.md)** —
  Complete specification of the Maule irrigation agreement: three-zone
  reservoir operation, Armerillo control point, La Invernada winter
  storage, Resolution 105 ecological flow, 7 irrigation districts,
  entity definitions (`maule.tson`) and constraints (`maule.tampl`)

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

# Seepage and Colchones (Volume Zones) in Irrigation Agreements

## Overview

This document details how seepage (filtration) interacts with the volume zone
system and how generation/irrigation rights are defined for each reservoir in
the Laja and Maule irrigation agreements.

---

## 1. Seepage (Filtration) in Irrigation Agreements

### 1.1 Laja: Fixed Average Model

**Parameter:** `CauFiltLaja = 47.0 m3/s` (from `plplajam.dat`)

**Formula:**
```
VolFiltLaja = MIN(VoluLaja + VolAflLaja, CauFiltLaja * Cau2Vol(IEtapa))
```

Where:
- `VoluLaja`: Current reservoir useful volume [hm3]
- `VolAflLaja`: Total inflow in the stage [hm3]
- `CauFiltLaja`: Historical average filtration rate [m3/s]
- `Cau2Vol(IEtapa)`: Flow-to-volume conversion for stage duration

The MIN ensures seepage cannot exceed either the available water or the
maximum seepage capacity for the stage.

**Effect on rights:** Filtration is subtracted from available water BEFORE
computing extraction limits. It represents uncontrollable water loss that
reduces availability for both irrigation and generation rights.

**Network node:** `FiltLaja` — explicit filtration node in PLP network.

### 1.2 Maule: Piecewise-Linear Volume-Dependent Model

The Maule system uses volume-dependent seepage defined in `plpfilemb.dat`.
Three reservoirs have seepage curves:

#### ELTORO (Laguna del Laja in Maule context)

**Average filtration:** 30.80 m3/s

| Segment | Volume Threshold (hm3) | Slope (m3/s/hm3) | Constant (m3/s) |
|---------|----------------------|-------------------|-----------------|
| 1 | 0.0 | 0.058532 | 0.0 |
| 2 | 280.0 | 0.005520 | 14.843218 |
| 3 | 2700.0 | 0.007149 | 10.444110 |

**Downstream outlet:** `'ABANICO'` (generation plant)

**Examples:**
- V = 100 hm3: Seepage = 0.058532 x 100 = 5.85 m3/s
- V = 1000 hm3: Seepage = 14.843 + 0.00552 x 1000 = 20.36 m3/s
- V = 5000 hm3: Seepage = 10.444 + 0.00715 x 5000 = 46.19 m3/s

#### CIPRESES (La Invernada)

**Average filtration:** 14.20 m3/s

| Segment | Volume Threshold (hm3) | Slope (m3/s/hm3) | Constant (m3/s) |
|---------|----------------------|-------------------|-----------------|
| 1 | 0.0 | 0.000000 | 0.0 |
| 2 | 4.716 | 1.337199 | -6.306230 |
| 3 | 13.0 | 0.037851 | 10.584810 |
| 4 | 98.0 | 0.074571 | 6.986530 |

**Downstream outlet:** `'FILT_CIPRESES'`

#### COLBUN

**Average filtration:** 6.10 m3/s

| Segment | Volume Threshold (hm3) | Slope (m3/s/hm3) | Constant (m3/s) |
|---------|----------------------|-------------------|-----------------|
| 1 | 0.0 | 0.0000 | 0.0 |
| 2 | 381.6 | 0.0000 | 0.0 |
| 3 | 660.0 | 0.0118 | -7.7963 |

**Downstream outlet:** `'SAN_CLEMENTE'`

Colbun only has significant seepage above 660 hm3.

### 1.3 Seepage Formula (gtopt `ReservoirSeepage`)

The segment is selected at the **start-of-stage** volume (largest
breakpoint ≤ vini, PLP `FFiltracionesi`) and the row of the stage is
anchored on the **end-of-stage** volume, as in the PLP implementation of
the 2019 Laja update (report §12.2, `qf = m_k · vf + n_k`):
```
q_filt = constant_k + slope_k * efin        (k selected at vini)
```

In the LP matrix (one row per block, `q_filt` is the seepage waterway
flow, bounded by its `fmin` = 0 and `fmax`):
```
q_filt - slope_k * efin = constant_k
```

Because `q_filt >= fmin`, the row also bounds the volume while segment
`k` is active: `efin >= (fmin - constant_k) / slope_k`.  See section 7
for what that implies for the current data.

### 1.4 Seepage-Rights Interaction

| Aspect | Laja | Maule |
|--------|------|-------|
| Model type | Fixed average | Piecewise-linear, volume-dependent |
| Formula | MIN(available, CauFilt * duration) | constant + slope * V |
| Average rate | 47.0 m3/s | 30.8 / 14.2 / 6.1 m3/s per reservoir |
| Volume-dependent? | No | Yes (positive slope) |
| Rights effect | Reduces available water pre-rights calc | Reduces volume, may trigger zone transition |
| Network integration | `FiltLaja` node | `FILT_CIPRESES`, `ABANICO`, `SAN_CLEMENTE` |

**Key insight:** Seepage reduces reservoir volume, which can trigger transitions
between volume zones, further reducing extraction rights. This creates a
compounding effect: more seepage -> lower volume -> lower zone -> fewer rights.

---

## 2. Laja Colchones (Volume Zones)

### 2.1 Zone Structure

**Source:** `plplajam.dat` — 4 volume zones

```
                     VolMax = 5,582 hm3
    ─────────────────────────────────────
    │  Zone 4 (3,682 hm3)               │  1,900 - 5,582 hm3
    ├── 1,900 hm3 ──────────────────────┤
    │  Zone 3 (530 hm3)                 │  1,370 - 1,900 hm3
    ├── 1,370 hm3 ──────────────────────┤
    │  Zone 2 (170 hm3)                 │  1,200 - 1,370 hm3
    ├── 1,200 hm3 ──────────────────────┤
    │  Zone 1 (1,200 hm3)               │  0 - 1,200 hm3
    ├── VolMuerto = 0 hm3 ─────────────┤
    ─────────────────────────────────────
```

### 2.2 Rights by Zone

Rights are computed as: `Rights = Base + sum(Factor_i * V_zone_i)`

where `V_zone_i` is the volume within each zone (clamped to zone width).

#### Irrigation Rights (Derechos de Riego)

| Parameter | Zone 1 | Zone 2 | Zone 3 | Zone 4 |
|-----------|--------|--------|--------|--------|
| Width (hm3) | 1,200 | 170 | 530 | 3,682 |
| Factor | 0.00 | 0.40 | 0.40 | 0.25 |
| **Base:** 570 m3/s | **Max:** 5,000 m3/s |

**Example at V = 3,000 hm3 (in Zone 4):**
```
Irrigation = 570 + 0.00*1200 + 0.40*170 + 0.40*530 + 0.25*(3000-1900)
           = 570 + 0 + 68 + 212 + 275
           = 1,125 m3/s
```

#### Electrical Rights (Derechos Electricos)

| Parameter | Zone 1 | Zone 2 | Zone 3 | Zone 4 |
|-----------|--------|--------|--------|--------|
| Width (hm3) | 1,200 | 170 | 530 | 3,682 |
| Factor | 0.05 | 0.05 | 0.40 | 0.65 |
| **Base:** 0 m3/s | **Max:** 1,200 m3/s |

**Example at V = 3,000 hm3:**
```
Electric = 0 + 0.05*1200 + 0.05*170 + 0.40*530 + 0.65*(3000-1900)
         = 60 + 8.5 + 212 + 715
         = 995.5 m3/s
```

#### Mixed Rights (Derechos Mixtos)

| Parameter | Zone 1 | Zone 2 | Zone 3 | Zone 4 |
|-----------|--------|--------|--------|--------|
| Width (hm3) | 1,200 | 170 | 530 | 3,682 |
| Factor | 1.00 | 0.00 | 0.00 | 0.00 |
| **Base:** 30 m3/s | **Max:** 30 m3/s |

Mixed rights are capped at 30 m3/s and only depend on Zone 1. At any
volume > 0, the factor saturates at the maximum.

#### Anticipated Discharge (Gasto Anticipado)

- **Base:** 0 m3/s, **Max:** 5,000 m3/s
- Available **only** during winter months (June-August in hydrological year)
- No volume-dependent factors

### 2.3 Monthly Usage Factors

Rights are further modulated by monthly factors (April-March hydrological year):

| Category | Apr | May | Jun | Jul | Aug | Sep | Oct | Nov | Dec | Jan | Feb | Mar |
|----------|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|
| Irrigation max factor | 1.00 | 0.00 | 0.00 | 0.00 | 0.00 | 0.00 | 0.00 | 0.00 | 1.00 | 1.00 | 1.00 | 1.00 |
| Electrical max factor | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 |
| Mixed max factor | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 |
| Anticipated max factor | 0.00 | 0.00 | 0.00 | 0.00 | 0.00 | 1.00 | 1.00 | 1.00 | 0.00 | 0.00 | 0.00 | 0.00 |

### 2.4 Cost Parameters

| Category | Non-Served Cost | Usage Cost |
|----------|----------------|------------|
| Irrigation | 1,100.0 $/m3/s | 0.0 |
| Electrical | 1,150.0 $/m3/s | 0.1 $/m3/s |
| Mixed | 1.0 $/m3/s | -- |

**Monthly modulation of irrigation non-served cost:**
```
Apr: 1.0, May: 0.0, Jun-Aug: 0.0, Sep: 0.1, Oct: 0.2, Nov: 0.5,
Dec-Jan: 1.5, Feb: 1.2, Mar: 1.0
```

### 2.5 Special Rules

**Lower volume zone (VolUtil <= VolUtilColInf):**
- Economics-based generation disabled (`qgesh = 0`)
- Annual rights reduced from 570 to 47 m3/s
- No new economy accumulation allowed

**50cm Rebalse Rule (above VolAcumA50cmReb):**
- Unrestricted spillage permitted
- Accounting capped at 47 m3/s for annual rights
- `qg50` variable freed from upper bound

### 2.6 Withdrawal Points

| Point | Name | 1oReg % | 2oReg % | Emerg % | Saltos % | Cost Factor |
|-------|------|---------|---------|---------|----------|-------------|
| 1 | RIEGZACO (Zanartu-Collao) | 37.2% | 0% | 37.2% | 0% | 1.500 |
| 2 | RieTucapel | 62.8% | 100% | 62.8% | 0% | 1.000 |
| 3 | RieSaltos (Waterfall) | 0% | 0% | 0% | 100% | 0.200 |

**RieSaltos** injects water back to `'LAJA_I'` (downstream river).

### 2.7 Default Irrigation Demands (m3/s)

4 demand curves: 1oRegantes (90.0), 2oRegantes (53.0), Emergencias (0.0),
Saltos (7.0).

Seasonal variation curves:

| Month | 1oReg | 2oReg | Emerg | Saltos |
|-------|-------|-------|-------|--------|
| Apr | 1.00 | 0.20 | 0.20 | 0.00 |
| May-Aug | 0.00 | 0.00 | 0.00 | 0.00 |
| Sep | 1.00 | 0.30 | 0.30 | 0.00 |
| Oct | 1.00 | 0.65 | 0.65 | 0.00 |
| Nov | 1.00 | 0.85 | 0.85 | 0.00 |
| Dec-Jan | 1.00 | 1.00 | 1.00 | 0.50-1.00 |
| Feb | 1.00 | 0.80 | 0.80 | 1.00 |
| Mar | 1.00 | 0.50 | 0.50 | 0.00 |

---

## 3. Maule Colchones (Three-Zone System)

### 3.1 Zone Structure

**Source:** `plpmaulen.dat` — 3-zone system for Lago Maule

```
                          VolMax
    ─────────────────────────────────────
    │  Normal Zone                       │  > 581,000 x10^3 m3
    ├── VResOrd + VResExt = 581,000 ────┤
    │  Ordinary Reserve (452,000)        │  129,000 - 581,000 x10^3 m3
    ├── VReservaExtraord = 129,000 ─────┤
    │  Extraordinary Reserve (129,000)   │  0 - 129,000 x10^3 m3
    ├── VEmbalseUtilMin = 0 ────────────┤
    ─────────────────────────────────────
```

**Volume thresholds (10^3 m3):**
- `VEmbalseUtilMin`: 0
- `VReservaExtraord`: 129,000 (129 hm3)
- `VReservaOrdinaria`: 452,000 (452 hm3)

### 3.2 Rights by Zone

#### Normal Zone (above 581,000 x10^3 m3)

| Parameter | Value |
|-----------|-------|
| GastoElecDiaMax (daily max electric) | 30 m3/s |
| GastoElecMenMax (monthly max electric) | 25 m3/s |
| VDerElectAnuMax (annual max electric volume) | 250,000 x10^3 m3 (250 hm3) |
| Gasto Riego Maximo (max irrigation flow) | 200 m3/s |
| VDerRiegoTempMax (seasonal max irrigation volume) | 800,000 x10^3 m3 (800 hm3) |
| VCompElecMax (max compensation volume) | 350,000 x10^3 m3 (350 hm3) |

#### Ordinary Reserve (129,000 - 581,000 x10^3 m3)

The 20/80 split applies:
- **20%** of incoming rights allocated to ENDESA (electric)
- **80%** of incoming rights allocated to irrigators

Monthly electric modulation in reserve:
```
100% all months (no additional restriction)
```

#### Extraordinary Reserve (0 - 129,000 x10^3 m3)

Minimal flows, restricted reallocation.

### 3.3 Monthly Irrigation Percentages

| Month | Apr | May | Jun | Jul | Aug | Sep | Oct | Nov | Dec | Jan | Feb | Mar |
|-------|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|
| Standard % | 30 | 20 | 0 | 0 | 0 | 30 | 70 | 90 | 100 | 100 | 80 | 55 |
| Manual % | 30 | 20 | 0 | 0 | 0 | 30 | 70 | 90 | 100 | 65 | 60 | 50 |

### 3.4 Cumulative Volume Targets

Accumulated irrigation rights volume remaining to end season (10^3 m3):

| Month | Apr | May | Jun-Aug | Sep | Oct | Nov | Dec | Jan | Feb | Mar |
|-------|-----|-----|---------|-----|-----|-----|-----|-----|-----|-----|
| Volume | 262,656 | 107,136 | 0 | 3,012,768 | 2,857,248 | 2,482,272 | 2,015,712 | 1,480,032 | 944,352 | 557,280 |
| Days | 61 | 31 | 0 | 273 | 243 | 212 | 182 | 151 | 120 | 92 |

### 3.5 Resolucion 105 Minimum Flows (m3/s)

| Month | Apr | May | Jun | Jul | Aug | Sep | Oct | Nov | Dec | Jan | Feb | Mar |
|-------|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|-----|
| Standard | 80 | 40 | 40 | 40 | 40 | 60 | 140 | 180 | 200 | 200 | 180 | 120 |
| Manual | 60 | 40 | 40 | 40 | 40 | 60 | 140 | 180 | 200 | 130 | 120 | 100 |

### 3.6 Armerillo Balance

Flag: "Descuenta caudales de derechos electricos del balance en Armerillo" = **T**

When TRUE: electrical rights flows are subtracted from the Armerillo balance,
leaving only irrigation-available water to satisfy downstream demands.

### 3.7 Withdrawal Points (7 districts)

| District | % | Slack |
|----------|-----|-------|
| RieCMNA | 12.66 | N |
| RieCMNB | 14.70 | N |
| RieMaitenes | 10.49 | N |
| RieMauleSur | 11.97 | N |
| RieMelado | 12.65 | N |
| RieSur123SCDZ | 34.27 | **Y** |
| RieMolinosOtros | 3.26 | N |

### 3.8 Bocatoma Canelon

Infrastructure intake: `BCanelon`, cost 10 $/m3/s.

### 3.9 Colbun Parameters

- **Cota Disponibilidad 425:** Volume = 1,047,900 x10^3 m3 (1,047.9 hm3)
- **Extraction Index at Cota 425:** 2

### 3.10 Cost Parameters

| Parameter | Conv Maule | Res 105 |
|-----------|-----------|---------|
| Valor Riego Servido | 1,100 | 1,100 |
| Costo Riego No Servido | 1,000 | 1,000 |
| Penalizadores Convenio | 1,500 / 1,000 | -- |
| Caudal Maule Minimo para embalsar | 250 m3/s | -- |

---

## 4. La Invernada (Winter Storage)

### 4.1 Operating Logic

The Invernada reservoir has conditional storage/discharge rules:

**When irrigation deficit > available inflow (Disembankment required):**
- `IQIDNH = Infinity` — must discharge
- `IQISDH = 0` — cannot store

**When deficit < inflow (Storage permitted):**
- `IQIDNH = 0` — no forced discharge
- `IQISDH = Infinity` — can store freely

### 4.2 Balance Equation

```
m_qidn_j + m_qisd_j + m_qninv_j - m_qhein_j - m_qhnein_j = QAflInvern
```

### 4.3 Economy Parameters

- **Initial economy volume:** 0.0 x10^3 m3
- **Uso en Reserva Ordinaria:** F (not used in ordinary reserve)
- **Son acumulables:** F (economies are not cumulative)
- **Costo Almacenamiento:** 0.1 $/m3

---

## 5. State Variables Summary

### Laja

| Variable | Description | Type |
|----------|-------------|------|
| IVDRF | Irrigation rights remaining volume | Volume (10^3 m3) |
| IVDEF | Electrical rights remaining volume | Volume |
| IVDMF | Mixed rights remaining volume | Volume |
| IVGAF | Anticipated discharge accumulated volume | Volume |
| IVESF | ENDESA economy final volume | Volume |
| IVERF | Reserve economy final volume | Volume |
| IVAPF | Alto Polcura economy final volume | Volume |

### Maule

| Variable | Description | Type |
|----------|-------------|------|
| IVMGEMF | Monthly electric rights accumulated | Volume |
| IVMGEAF | Annual electric rights accumulated | Volume |
| IVMGRTF | Seasonal irrigation rights accumulated | Volume |
| VolEcoInv | Invernada storage economy | Volume |
| VolCompEND | ENDESA compensation allocation | Volume |
| FPasoPorResOrd | Has passed through ordinary reserve | Boolean |
| FVieneDePorSup | Coming from upper portion | Boolean |
| FVieneDeResOrd | Coming from ordinary reserve | Boolean |

---

## 7. Seepage-Line Audit: Hidden vmin / vmax

### 7.1 The check

The seepage row `q_filt = constant_k + slope_k · efin` together with the
flow bounds `q_filt ∈ [fmin, fmax]` (`fmin = 0`) restricts the volume
while segment `k` is active:

```
slope_k > 0:   (fmin − constant_k)/slope_k  ≤  efin  ≤  (fmax − constant_k)/slope_k
```

A negative `constant_k` is a **hidden floor** `−constant_k/slope_k`; a
finite `fmax` a hidden ceiling.  Since the segment is selected at the
start-of-stage volume and frozen for the stage, the floor of an upper
segment is a **per-stage drawdown limit**: a stage that starts in
segment `k` cannot end below that segment's zero crossing, even when it
is far above `emin`.

gtopt checks this by default (`options.sanity_options.seepage_check`,
`off | warn | strict`, default `warn`; `seepage_tolerance`, default
1e-3):

- at validation, the segment structure: strictly increasing
  breakpoints, continuity at the breakpoints (|jump| > tolerance m³/s),
  `slope >= 0`;
- at LP build (`ReservoirSeepageLP::add_to_lp`), for every segment that
  can be selected inside `[emin, emax]` (or the scalar / per-stage line)
  against the stage's resolved efin and flow bounds: hidden vmin
  (implied floor > `emin`), hidden vmax (implied ceiling < `emax`),
  first breakpoint above `emin`, negative slope — warnings, logged once
  per element; **no feasible volume** (implied band outside
  `[emin, emax]`) — input error (exit code 2).  `strict` makes every
  finding an error; `off` restores the previous behaviour.
- after a run, `gtopt_check_output` (`seepage_floor`) lists the
  (scenario, stage) cells where `efin` sits at the implied floor with a
  nonzero seepage-row dual (`ReservoirSeepage/seepage_dual`), i.e. where
  the hidden floor actually binds.

`python -m plp2gtopt.seepage_audit <plp_dir | case.json> ...` runs the
same audit on PLP sources (`plpfilemb.dat` + `plpcnfce*.dat`) or a
gtopt planning JSON, and `--filemb F --history DIR` reports, for every
monthly base, the segment selected at the initial volume and its floor.

### 7.2 Data audited

| Source | `plpfilemb.dat` version |
|--------|-------------------------|
| CEN PLP 2025-10, 2026-10 (`~/data/fuentes/cen/plp/`) | 3 / 3 / 4 segments (CIPRESES / ELTORO / COLBUN) |
| the CEN PLP 2- and 5-year cases (not distributed; source and `plp2gtopt` case JSON) | same as 2026-10 |
| the CEN PLP 23-year case and the 2027 planning bases (source and case JSON) | 2019 version: 4 / 3 / 3 segments |
| CEN monthly history 2019-02 … 2026-10 (`plp_hist/`, 91 bases) | no `plpfilemb.dat`; `plpcnfce_embalses.dat` (vini, vmin, vmax), `plplajam.dat` |

Volumes in hm³ (`plpcnfce` value × Escala / 10⁶).  Laguna del Maule
(`LMAULE`) has no seepage line.

### 7.3 Findings per reservoir

**ELTORO (Laguna del Laja) — no hidden vmin or vmax.**  All constants
are ≥ 0, `q(0) = 0` (emin = 0), and the lines are continuous at 400 and
2700 hm³ (2026-10; 280 / 2700 hm³ in the 2019 version) to 10⁻⁶ m³/s.
`q(vmax = 5585.9 hm³) = 50.4 m³/s` (mean 30.8 m³/s).  The Laja
agreement does not define a filtration line: the 2017 agreement as
implemented in PLP (2019 report, §6.6) uses the **historical
filtration 47.0 m³/s** only to define the deficit flow at Abanico
(`plplajam.dat`; 47.0 in all 84 monthly bases that carry the file).
The volume line is a PLP modelling construct (report §12.2: fitted,
adjusted to cross zero at the minimum volume over the last 5 % of the
volume).  Nothing to correct.

**CIPRESES (La Invernada) — no hidden vmin, but PLP 2025-10/2026-10
no longer crosses zero at vmin.**  The 2019 version (the 23-year case)
has a zero segment below 4.716 hm³ and a second segment
`q = −6.306 + 1.337·V` whose floor is exactly vmin = 4.716 hm³ —
silent, as intended by the 2019 update.  The 2025-10 / 2026-10 file
(also the 2-year case, the 5-year case) drops that segment: `q(vmin) = 2.189 + 0.1613 ·
4.716 = 2.95 m³/s`, i.e. the reservoir keeps losing 2.95 m³/s at its
floor — the situation the 2019 report identified as a source of
infeasibilities.  `plp2gtopt` re-anchors the first segment through
`(vmin, 0)` and the 70 hm³ joint (`slope 0.2065, constant −0.974`), so
its implied floor equals emin and the check is silent.  Recorded as a
PLP data finding (not a hidden vmin).

**COLBUN — hidden per-stage floors far above emin (finding).**
emin = 381.6 hm³, emax = 1553.2 hm³.

| Data | Segment (selected for vini in) | Line [m³/s] | Implied floor [hm³] |
|------|--------------------------------|-------------|---------------------|
| 2025-10, 2026-10, the 2-year case, the 5-year case | 1: [660.6, 750) | −1.8682 + 0.0040614·V | **460.0** |
| | 2: [750, 979.5) | −7.6051 + 0.011517·V | **660.3** |
| | 3: ≥ 979.5 | −7.9241 + 0.011895·V | **666.2** |
| the 23-year case | 2: ≥ 660 | −7.7963 + 0.0118·V | **660.7** (above its own breakpoint) |

The 2026-10 curve is also **discontinuous**: +0.815 m³/s at 660.6 hm³
(segment 0 is identically 0, segment 1 starts at 0.815), −0.145 m³/s
at 750 hm³ and +0.051 m³/s at 979.5 hm³; the 2019 curve jumps by
−0.0083 m³/s at 660 hm³, where its line is negative at its own
breakpoint (a stage starting in [660, 660.7) hm³ must *raise* Colbún).

History exposure (2026-10 curve against the initial volume of the 91
monthly bases): Colbún starts in segment 3 in 52 bases (floor
666.2 hm³), segment 2 in 22 (660.3), segment 1 in 5 (460.0) and below
660.6 hm³ (no floor) in 12.  So in 79 of 91 bases the first stage
cannot take Colbún below ~460–666 hm³ although emin is 381.6 hm³;
draining from above 750 hm³ to emin needs at least three stages
(→ 666 → 460 → 381.6).  With weekly stages the floor rarely binds
(Colbún cannot move ~300 hm³ in a week); with monthly stages it can
(~130 m³/s net).  No agreement text we hold gives Colbún a filtration
line (the 2016 Colbún–Canal Maule / Melado agreements regulate
deliveries), so these floors come only from the PLP linearisation:
`q_filt ≥ 0` with negative intercepts.  **They must not be copied as
if they were an operating rule.**

### 7.4 Recommendations

1. Keep the check on (`warn`): every Colbún-based case logs the three
   hidden floors once; `seepage_floor` in `gtopt_check_output` shows
   whether they bind in a run.
2. `plp2gtopt --seepage-fix adjust` (default; section 7.5) corrects
   the `v0` of segments that are negative at their own start; `raw`
   and `--legacy-profile cen` keep the PLP segments.  The per-stage
   drawdown floors of the 2026-10 Colbún curve stay (section 7.5).
3. Report the CIPRESES zero-crossing regression and the Colbún jumps to
   the CEN as PLP data findings.

### 7.5 Implemented fix: `plp2gtopt --seepage-fix adjust`

Design decision: keep the PLP segments.  Only the start volume `v0` of a
segment that is negative at its own start is corrected: such a segment
keeps its slope and constant and its `v0` moves up to its zero
crossing `z_k = −c_k/s_k` (the level at which the line reaches zero).
All other segments (slopes, constants, break-points) are untouched, so
seepage equals PLP's wherever the PLP segment is valid.  Each corrected
segment logs a WARNING (reservoir, segment, `v0` original → corrected,
implied floor relative to the segment start before → after).  `raw` and
`--legacy-profile cen` keep the PLP segments verbatim.

Audit (`python -m plp2gtopt.seepage_audit`) after conversion:

| Base | COLBUN `raw` | COLBUN `adjust` |
|------|--------------|-----------------|
| 2026-10, the 2-year case, the 5-year case | floors 460.0 / 660.3 / 666.2 hm³; jumps +0.815 / −0.145 / +0.051 m³/s at 660.6 / 750 / 979.5 hm³ | unchanged (every zero crossing lies below its `v0`: nothing to correct) |
| the 23-year case | segment from 660 hm³, negative on [660, 660.70); floor 660.70 hm³; jump −0.0083 m³/s at 660 | `v0` 660 → 660.70 hm³; jump gone (both sides 0); floor 660.70 hm³ stays |

Seepage at 700 / 1059 hm³ equals PLP in both families (2026-10: 0.975
/ 4.673 m³/s; 2019: 0.464 / 4.700 m³/s).  ELTORO and CIPRESES are not
changed.

Limitation: with the line frozen at the start-of-stage segment, a stage
that starts in segment `k` cannot end below `z_k`, wherever `v0_k`
sits.  Moving `v0` cannot remove the 460 / 660.3 / 666.2 hm³ per-stage
drawdown floors of the 2026-10 curve, and with the PLP slopes and
constants kept no line can be ≥ 0 down to emin = 381.6 hm³.  Removing
them while keeping PLP's values needs an LP change, e.g. evaluating the
curve at `efin` as `q_filt ≥ c_k + s_k·efin` for every segment plus
`q_filt ≥ 0` (exact for Colbún's near-convex curve while water has
value), rather than a change to the segments.

---

### 7.6 Max of lines in the LP (`seepage_mode = max_of_lines`)

The v0 fix cannot remove the 2026-10 Colbún floors (the constants are
negative over the whole segment), so the LP now evaluates the curve at
the end-of-stage volume as the upper envelope of its lines: one row
`q ≥ c_k + s_k·efin` per segment and block, `q ≥ fmin`, and one chord
row `q ≤` chord of the envelope over the efin bounds.  The chord row is
needed because the seepage outlet feeds downstream plants: without it
the first runs pushed 577 m³/s (2026-10) and 1556 m³/s (the 23-year case)
through Colbún's seepage as a bypass.  The rows are fixed, so SDDP cuts
stay valid (`update_lp` does nothing for them).  The PLP form stays
reachable as `seepage_mode = segment_at_start` (and under
`--legacy-profile cen`).

Colbún values (2026-10 curve): q(700) = 0.97473 and q(1059) = 4.67294
m³/s in both modes, as in PLP; the envelope has no volume floor (the
old form imposed 460 / 660.3 / 666.2 hm³ against emin 381.6 hm³).

Small runs (2 stages, monolithic, CPLEX), Colbún end-of-stage volume:

| Base | segment_at_start | max_of_lines |
|------|------------------|--------------|
| 2026-10 | 1068.7 / 1189.0 hm³, q = curve | 1000.5 / 1243.6 hm³; st1 q 6.80 vs curve 3.98 (chord slack) |
| the 5-year case | 888.5 / 892.0 hm³, q = curve | 899.2 hm³ (st2 infeasible, see below) |
| the 23-year case | 857.7 / 820.3 hm³, q = curve | 660.7 / 672.6 hm³; st1 q 4.48 vs curve 0 |
| the 2027 planning base | 660.7 / 660.7 hm³ = floor, dual 0.146 (binding) | 422.9 / 166.2 hm³ (no floor) |
| the 2-year case | st2 infeasible | 312.6 hm³; st2 infeasible |

The second phase of the 2-year case (both modes) and the 5-year case (max_of_lines) is
primal infeasible from the state the myopic first phase leaves; it
happens under the PLP form too, so it is a truncation artefact of these
2-stage runs, not of the seepage form.  `seepage_floor` reports no
binding floor under `max_of_lines`; it does report CIPRESES (and in the
first runs ELTORO) stages where q sits above the envelope, i.e. where
the water is worth more downstream.

## 6. Data File Locations

| File | Content |
|------|---------|
| `plplajam.dat.xz` of the CEN PLP 23-year case (not distributed) | Laja agreement parameters |
| `plpmaulen.dat.xz` of the CEN PLP 23-year case (not distributed) | Maule agreement parameters |
| `plpfilemb.dat.xz` of the CEN PLP 23-year case (not distributed) | Seepage curves (ELTORO, CIPRESES, COLBUN) |
| [`plp_implementation.md`](plp_implementation.md) | Full PLP documentation |
| [`right_junctions_analysis.md`](right_junctions_analysis.md) | Right junction catalog |

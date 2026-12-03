# 2026 — DOH: Proyección de volumen embalse Laguna del Maule 2026-35

Source:
[`2026-02-05_DOH_Proyeccion_Volumen_Laguna_del_Maule.pdf`](../sources/2026-02-05_DOH_Proyeccion_Volumen_Laguna_del_Maule.pdf)
(DOH-MOP, División de Riego, Departamento de Proyectos de Riego;
technical note published by the JVRM). Text-layer PDF.

## 1. Parties, validity, status

- Technical note of the DOH for the DOH–Enel–JVRM Mesa Técnica on a
  new Laguna del Maule operating model (started January 2026).
- Not an agreement; no obligations. Status: **context**.

## 2. Content

- Quarterly (JJA, SON, DJF, MAM) Ridge regression of the
  *naturalised* volume change dV_nat = dV_obs + irrigation + Endesa
  extractions, with predictors snow depth (ERA5), its lag, ONI and
  lagged dV; CMIP6 CESM2 SSP2-4.5 and SSP5-8.5 projections for
  2026-35 (40 quarters).
- Projected natural inflow: median about 61–63 hm3 per quarter
  (about 250 hm3/yr).
- Demand scenarios 100–350 hm3/yr total, split **70 % irrigation /
  30 % generation**, with historical quarterly weights.
- Result: about **250 hm3/yr** keeps the lake near equilibrium (in
  the upper portion even with ±RMSE); 300–350 hm3/yr drive it
  towards zero before 2035. 500 hm3 is used as an operating
  reference level.

## 3. Clause → gtopt model element → test

No clause. The note is relevant as data: the 1947 quotas (≤ 800 hm3
irrigation per season + 250 hm3/yr generation) exceed the mean
inflow it estimates, so the zone rules, not the quotas, bind in
long-horizon runs.

## 4. Delta against PLP

None (no PLP counterpart). PLP and gtopt take inflows from the
hydrology scenarios, not from this regression.

## 5. Gaps

None. If the Mesa Técnica produces a new operating rule (e.g. an
annual total extraction cap), it will be a new document to analyse.

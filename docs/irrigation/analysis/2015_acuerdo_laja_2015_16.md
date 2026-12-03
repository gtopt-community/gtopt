# 2015 — Acuerdo de Operación y Recuperación del Lago Laja 2015-16

Source:
[`2015-12-09_Acuerdo_Operacion_Recuperacion_Lago_Laja.pdf`](../sources/2015-12-09_Acuerdo_Operacion_Recuperacion_Lago_Laja.pdf)
(via CEN; OCR).

## 1. Parties, validity, status

- DOH-MOP and ENDESA, 2015-12-09, ad referendum (cl. 9).
- In force 2015-12-01 to 2016-11-30 (cl. 8), with carry-over of the
  c.9 / c.10 balances to the next agreement. A one-season operating
  mode of the 1958 Convenio, explicitly not a precedent and not an
  amendment (cl. 6). Irrigation season = 1 Oct – 30 Apr (cl. 7).
- Status: **expired**; superseded by the 2016-17 agreement and then
  by the 2017 Acuerdo.

## 2. Obligations

- **Fixed volume** 2015-12-01 → 2016-11-30, seepage excluded:
  **700 hm3** = 300 irrigation + 300 generation + 100 ENDESA free
  disposal (irrigators may claim it in Feb–Apr with DOH approval).
- **Variable volume** for generation, ≤ 200 hm3 in 4 quotas measured
  on 31 Mar, 31 May, 31 Jul and 30 Sep 2016: V_i = lake volume minus
  the volume on the same date of 2015 (capped at 200); moving volume
  Vv_i = V_i × i / 4; quota C_i = Vv_i − Σ previous quotas, with
  0 ≤ C_i ≤ 50; first measurement needs V_1 ≥ 100. A negative
  difference is carried to the next quota, and after C4 to next
  year's volume.
- Irrigation volume unused at 30 Apr 2016 passes to ENDESA (c.7).
- No other limit on generation: no rate or month restriction (c.8).
- DOH may extract Sep–Nov 2016 on account of season 2016-17 (d).
- CDEC-SIC security extraction ≤ 2 hm3 (≤ 5 hm3 extraordinarily,
  the excess deducted from next season's generation volume) (e).
- Unused volumes are **not economías** (cl. 3).
- Target: lake recovery of 200 hm3 per year (c.10).

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Fixed seasonal budgets 300 / 300 / 100 | VolumeRights with a fixed `emax` at reset | `reset_cross_phase` (pattern) |
| Variable quotas on year-on-year recovery | — (needs the volume 12 months earlier) | n/a (expired) |
| Unused irrigation → ENDESA after 30 Apr | `laja_vol_der_mixto` (same idea) | `rule_ladder` mixed |
| Advances Sep–Nov | `laja_vol_gasto_anticipado` | `anchoring` 9.4 |
| No economías | economy VRs off | MISSING (open gap) |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- The CEN65 PLP has two Laja modules: `genpdlaja.f` (1958 Convenio,
  `FijaLaja`, economías) and `genpdlajam.f` (2017 Acuerdo,
  `FijaLajaM`). Neither implements a one-season fixed budget nor the
  recovery-indexed variable quota; during 2013-17 the CEN entered
  such seasons as data (initial volumes of the rights in
  `plplajam.dat` / `plplaja.dat`), per the CEN 2019 report
  ([2019_cen_laja_plp.md](2019_cen_laja_plp.md)).
- gtopt: the Laja template expresses the same budgets through the
  VolumeRight initial volumes (`laja.tson`).

## 5. Gaps

None open: the agreement expired and the 2017 Acuerdo removed both
the fixed-budget regime and the economías. The year-on-year
recovery quota is the only construct with no gtopt primitive (it
needs the state 12 months back); not needed unless a future
agreement reuses it.

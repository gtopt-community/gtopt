# 2016 — Acuerdo Pehuenche–Asociación Canal El Melado (drought)

Source:
[`2016-09-15_Acuerdo_Pehuenche_Canal_Melado.pdf`](../sources/2016-09-15_Acuerdo_Pehuenche_Canal_Melado.pdf)
(via CEN; OCR).

## 1. Parties, validity, status

- Empresa Eléctrica Pehuenche S.A. and Asociación Canal El Melado,
  2016-09-15.
- In force 2016-10-01 to 2017-03-31, both inclusive (cl. 5); free of
  charge, no precedent (cl. 3, 7). Complementary to the Colbún–Canal
  Melado convenio of the same season
  ([2016_colbun_canal_melado.md](2016_colbun_canal_melado.md)).
- Status: **expired** (superseded in purpose by the 2020-25 and
  2025-35 Ahorro y Devolución agreements).

## 2. Obligations

- **Savings stage** (1 Oct – 31 Dec 2016): Canal Melado reduces its
  intake below its Res. DGA 105 prorrata (**12.65 %**) of the monthly
  maximum or of the Armerillo availability, whichever is lower; the
  water saved flows on to the Melado reservoir.
- **Compensation stage** (1 Jan – 31 Mar 2017): the canal may take
  more than its prorrata, up to the Res. 105 maximum (Jan 200,
  Feb 180, Mar 120 m3/s) × 12.65 %; the daily compensation flow is
  at most **10 %** of that monthly maximum × 12.65 %.
- Canal capacity 19 m3/s (counts only if proven when enlarged).
- **Seasonally weighted balance**: saved (−) and extra (+) volumes
  are multiplied by Oct 0.5, Nov 0.5, Dec 0.7, Jan 1.0, Feb 1.0,
  Mar 1.3; the weighted sum must be ≤ 0 by 2017-03-31.
- Factor 0 while Pehuenche spills at the Pehuenche dam, from 48 h
  before to 24 h after; no savings on rain days at Armerillo
  (DGA 07321002-K).
- Positive balance expires on 2017-03-31.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| 12.65 % prorrata of Res. 105 | `dist_retiro_*` share of `maule_resolucion_105` | `maule_agreement` |
| Savings → Melado reservoir | — (no savings ledger) | MISSING |
| Weighted balance ≤ 0 by 31 Mar | — | MISSING |
| 10 % daily compensation cap | — | MISSING |
| Spill / rain suspension | — (daily rule) | n/a (stage model) |

The savings ledger is the same construct as the "Volumen Pehuenche"
account of the 2025-35 agreement (§4.c, factors 0.7 / 1.0 / 1.6):
a resettable VolumeRight filled by the savings and drained by the
compensation, with a monthly weight on the extraction coefficient
and an `expires` reset at the end of March.

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- `genpdmaule.f` `GenPDMauleEtaA` builds the per-district delivery
  rows (`IQRIHF`, coefficient `-PRetRiego` on `IQA105`); `LeeMaule`
  reads `PRetRiego` and the yearly `QRiego105Anual` table. A shifted
  delivery (less in Oct–Dec, more in Jan–Mar) can only be entered as
  a manual `QRiego105Anual` year; there is no savings ledger, no
  weighting and no Melado-reservoir account.
- gtopt has the same expressiveness today (district shares only).

## 5. Gaps

1. Seasonally weighted savings / compensation ledger on the Melado
   reservoir: not modelled in PLP or gtopt. The current instance of
   the construct is the 2025-35 "Volumen Pehuenche" account, tracked
   in the savings model; this 2016 agreement is a second test case for it.

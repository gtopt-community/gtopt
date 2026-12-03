# 2013 — Ord. DGA Maule N° 681 (Armerillo reconstituted flow)

Source:
[`2013-06-28_Ord_DGA_Maule_681_Caudal_Armerillo.pdf`](../sources/2013-06-28_Ord_DGA_Maule_681_Caudal_Armerillo.pdf)
(copy published by the JVRM,
<https://jvriomaule.cl/wp-content/uploads/2025/02/ordinario_dga_n681_de_2013.pdf>;
retrieved 2026-11-29).

## 1. Parties, validity, status

- DGA Región del Maule to DGA División de Hidrología, 2013-06-28,
  agreed with Colbún, Endesa, consumptive users and the JVRM.
- In force from 2013-05-01; revisable only by a reasoned request to
  DGA Maule. Status: **in force** (no later change found).

## 2. Obligations

- The Maule flow reconstituted at Armerillo (the "availability" of
  Res. DGA 105) is computed with the December 2012 method
  (Ord. DGA Maule 1659/2012), using **daily means without the
  7-day moving average** (the moving average biased summer
  availability upwards).

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Daily availability | stage-average `maule_armerillo_105` | n/a |

The planning model uses stage (week/month) averages, so the daily
vs moving-average choice only matters for input data preparation.

## 4. Delta against PLP

PLP (`genpdmaule.f` IQARMR row) uses stage-average flows, same as
gtopt. No delta in the model.

## 5. Gaps

None for the LP. Document in the data-preparation notes.

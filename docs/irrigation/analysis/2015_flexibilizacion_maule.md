# 2015 — Flexibilización de la operación, Convenio Laguna del Maule

Source: [`2015-12-29_Flexibilizacion_Convenio_Laguna_Maule.pdf`](../sources/2015-12-29_Flexibilizacion_Convenio_Laguna_Maule.pdf)
(scanned; OCR).

## 1. Parties, validity, status

- DOH (R. Fuentealba Sanhueza) and ENDESA (H. Espejo Paluz,
  F. La Fuente Vila), 2015-12-29; ad referéndum (needed approval).
- Transitory, until 2018-08-01.
- Status: **terminated / historical**. Never approved: ended by the
  "Término de Convenio" of 2016-07-29, approved by Res. Exta. DGOP
  2769 (see [2016_res_dgop_2769_termino.md](2016_res_dgop_2769_termino.md)).

## 2. Obligations

- Cl. 1–3: DOH with JVRM fix seasonal irrigation needs from the
  CDEC/DGA snowmelt forecast; review on 1 January; weekly irrigation
  calendar at Armerillo; deficit supply <= DOH's yearly quota in
  Laguna del Maule and <= the 1947 seasonal curve.
- Cl. 4 — **substitution**: ENDESA may supply deficit flows from La
  Invernada instead of Laguna del Maule; the volume becomes an
  economía credited to ENDESA in Laguna del Maule, charged to DOH's
  rights: factor **0.82** if the lake is in the intermediate portion
  (the remaining 18 % stays in the lake until 1 January, then is
  split per 1947), factor **1.0** in the upper portion. Spills from
  La Invernada are deducted. Withdrawals <= 25 m3/s monthly mean and
  <= 30 m3/s daily mean.
- Cl. 5 — in the ordinary reserve, on 1 January the reserve splits
  80 % irrigation / 20 % generation; in the upper portion the
  economías are ENDESA's and outside the 250/350 hm3 counts.
- Cl. 6 — the 0.82 factor comes from 6 MW per m3/s of the whole
  Maule cascade vs 2.2 MW between Laguna del Maule and Bocatoma
  Pehuenche.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Cl. 4 substitution, 0.82 / 1.0 | — | n/a (terminated) |
| Cl. 5 80/20 on 1 Jan | ordinary-reserve VolumeRights | `maule_ledger` |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

PLP has no 0.82 factor. `genpdmaule.f` `FijaMaule` assigns the
ordinary-reserve percentages at the start of the calendar year
(`TipoEtaDE == INICIOANO`, "asignamos los porcentages ... del
volumen total de la reserva"), which matches cl. 5 and the 1947
art. 5b.

## 5. Gaps

None to model (terminated). Kept as history: it is the first act
that credits Invernada substitution with a factor, the idea the
Supreme Court later limited to the upper portion.

# 2016 — Convenio Colbún–Asociación Canal Maule (+ Addendum N° 1)

Sources:
[`2016-09-23_Convenio_Colbun_Canal_Maule.pdf`](../sources/2016-09-23_Convenio_Colbun_Canal_Maule.pdf)
and
[`2016-12-29_Addendum1_Colbun_Canal_Maule.pdf`](../sources/2016-12-29_Addendum1_Colbun_Canal_Maule.pdf)
(Colbún letter GMC 321/2016 to the CDEC-SIC enclosing the addendum of
2016-12-28). Via CEN; OCR.

## 1. Parties, validity, status

- Colbún S.A. and Asociación Canal Maule (Maule Norte system: Maule
  Norte Alto and Bajo, including the Palto, Maitenes and Quillayes
  canals), 2016-09-23.
- In force 2016-10-01 to 2017-03-31 (cl. 10), subject to JVRM
  approval, a no-objection letter from Pehuenche and board
  ratification before 2016-10-31 (cl. 7). Free of charge.
- Status: **expired**.

## 2. Obligations

- **Etapa 1** (1 Oct – 31 Dec 2016): the Association takes less than
  its Res. 105 rights (Oct 38.03, Nov 48.89, Dec 54.32 m3/s, or the
  Armerillo availability if lower) and lets the water flow to the
  Colbún reservoir. Planning guide: not taking 4.08 m3/s in October,
  8.15 in November, 0 in December (cl. 3.1).
- **VT-Bruto** = Σ daily (right − intake); excess intakes are
  subtracted; rain days at Armerillo are excluded (Addendum: only
  days above **3 mm/day**).
- **VT-Neto** = VT-Bruto − Colbún spills (DGA 07321008-9) − **2 %**
  evaporation / seepage; capped at **35 hm3**.
- **Etapa 2** (1 Jan – 31 Mar 2017): compensation only when the
  Armerillo availability is below the Res. 105 curve (Jan 54.32,
  Feb 48.89, Mar 32.59 m3/s); daily compensation ≤ **10 %** of the
  monthly maximum right (Addendum ii; the original text took the
  minimum of the maximum and the availability); the total delivery
  never exceeds the Res. 105 curve.
- Unreturned VT-Neto expires on 2017-03-31.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Res. 105 rights of the canal | district share of `maule_resolucion_105` | `maule_agreement` |
| Savings stored in Colbún, cap 35 hm3 | — | MISSING |
| −2 % and −spill on the savings | — | MISSING |
| Return ≤ 10 % right, total ≤ curve | — | MISSING |
| Expiry 31 Mar | — | MISSING |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- PLP (`genpdmaule.f` `GenPDMauleEtaA`, `LeeMaule`) has no savings
  stored in Colbún. The Colbún volume only drives the cota-425 gate
  (`FijaMaule`, `VolColbunPrev .GE. ParMaule%Vol425`); gtopt mirrors
  it as `maule_cota_425` / `maule_cota_425_anclaje`.
- Same delta in gtopt: no savings ledger.

## 5. Gaps

1. Savings stored in Colbún with cap, loss factor, spill deduction,
   return cap and expiry: the 2025-35 agreement uses the same
   structure (250 hm3, 0.98); tracked in the savings model. This convenio is a
   historical test case (35 hm3, 0.98, 10 %).

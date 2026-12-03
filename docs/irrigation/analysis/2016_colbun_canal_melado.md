# 2016 — Convenio Colbún–Asociación Canal Melado (+ Addendum N° 1)

Sources:
[`2016-09-28_Convenio_Colbun_Canal_Melado.pdf`](../sources/2016-09-28_Convenio_Colbun_Canal_Melado.pdf)
and
[`2016-10-24_Addendum1_Colbun_Canal_Melado.pdf`](../sources/2016-10-24_Addendum1_Colbun_Canal_Melado.pdf)
(Colbún letter GMC 258/2016 to the CDEC-SIC). Via CEN; OCR.

## 1. Parties, validity, status

- Colbún S.A. and Asociación Canal Melado, 2016-09-28; requires
  prior approval by Pehuenche.
- In force 2016-10-01 to 2017-04-30. Free of charge.
- Status: **expired**.

## 2. Obligations

- **Etapa 1** (1 Oct – 31 Dec 2016): intake below the Res. 105 rights
  (Oct 17.71, Nov 22.76, Dec 25.29 m3/s, or availability if lower);
  planning guide 2.5–7.7 m3/s not taken in October, 4–7 m3/s in
  November and December.
- **VT-Neto** = VT-Bruto − consumptive uses between the Melado
  intake and Colbún − Colbún spills − 2 %; capped at 10.12 hm3,
  raised to **16 hm3** by Addendum N° 1 (2016-10-24).
- **Etapa 2** (1 Jan – 30 Apr 2017): compensation only when the
  availability is below the curve (Jan 25.29, Feb 22.76, Mar 15.18,
  Apr 10.12 m3/s); daily compensation ≤ 10 % of the right; total
  delivery ≤ Res. 105 curve; unreturned volume expires 2017-04-30.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Res. 105 rights (Melado 12.65 %) | district share of `maule_resolucion_105` | `maule_agreement` |
| Savings in Colbún, cap 16 hm3 | — | MISSING |
| Deduct intermediate consumptive uses | — | MISSING |
| Return window to 30 April | — | MISSING |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

As for the Canal Maule convenio: no savings account in
`genpdmaule.f`; only the `QRiego105Anual` manual year can shift the
deliveries. Note that the Res. 105 monthly values implied here
(Melado share of 200 m3/s × 12.65 % = 25.3 m3/s) match the
`PRetRiego` share in `plpmaulen.dat`
([plp_parameters_2026-10.md](plp_parameters_2026-10.md)).

## 5. Gaps

1. Same savings construct as the savings model; the return window may extend to
   30 April (the 2025-35 agreement also allows up to 30 April), so
   the ledger reset month must be a parameter, not fixed to March.

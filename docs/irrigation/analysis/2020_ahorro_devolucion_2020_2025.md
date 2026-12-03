# 2020 — Acuerdo Ahorro y Devolución JVRM–Pehuenche–Colbún 2020-2025

Source: [`2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf`](../sources/2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf)
(Anexo GM 195-2020; scanned, OCR).

## 1. Parties, validity, status

- Junta de Vigilancia del Río Maule, Colbún S.A., Empresa Eléctrica
  Pehuenche S.A.; signed 2020-10-13, informed to CEN in GM 195-2020.
- Seasons 2020/21 to 2024/25.
- Status: **expired / historical**; renewed for ten seasons by the
  2025-2035 agreement (modelled in the savings model).

## 2. Obligations

- §4.a **Saving period** 1 Sep – 30 Nov (to 31 Dec if hydrology
  allows): the JVRM lowers its intake below the Res. DGA 105 monthly
  values (Sep 60, Oct 140, Nov 180, Dec 200 m3/s) or below the
  Armerillo availability; the difference is stored in Colbún.
  Days with > 10 mm/day mean rain (Talca, Linares, San Javier) are
  not saving days; Colbún spills are deducted once; the stored
  volume × **0.98** (evaporation, seepage) is the final saving,
  capped by a volume agreed before 31 August, **<= 230 hm3**;
  Colbún guarantees **>= 50 hm3** of room. Weekly fixed consigna.
- §4.a **Return period** 1 Jan – 31 Mar (to 30 Apr by agreement; may
  start 1 Dec): intake between the Res. 105 maximum (Dec 200, Jan
  200, Feb 180, Mar 120, Apr 80) and the availability; return flow
  <= a yearly percentage of the Res. 105 monthly value and the total
  never above the Res. 105 curve; weekly fixed. Positive balance
  **expires** on 30 April.
- §4.b **Drought rule**: if Laguna del Maule < **800 hm3 on
  1 September** and the river is below Res. 105, maximum consignas
  are Oct 100, Nov 130, Dec 170, Jan 170, Feb 150, Mar 100,
  Apr 60 m3/s; above 800 hm3 the 1947 curve applies.
- §4.c **Melado and Maule Norte ramal alto**: parallel "Volumen
  Pehuenche" ledger (shares 12.65 % and 10.97 % of Res. 105), signed
  seasonal factors (Sep–Dec 0.7; Jan–Feb 1.0; Mar–Apr 1.0, or 1.6
  while Colbún < 422.3 m a.s.l.; 0 while Pehuenche spills ± 48/24 h);
  the weighted sum must be >= 0 by 30 April.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Saving / return ledger | savings model (2025-35 VolumeRight) | savings model |
| 0.98 loss, 230 hm3 cap | savings model | the savings model |
| 800 hm3 drought rule | savings model | the savings model |
| Volumen Pehuenche | savings model | the savings model |

## 4. Diff 2020-25 → 2025-35

Compared clause by clause on the OCR text of both agreements:

| Item | 2020-25 | 2025-35 |
|---|---|---|
| Validity | 5 seasons, 2020/21–2024/25 | 10 seasons, from 2025/26 |
| Max saving | 230 hm3 | **250 hm3** |
| 0.98 factor | on the stored total | **on each day's saving** |
| Colbún room | >= 50 hm3 | >= 50 hm3 |
| Rain day | > 10 mm/day | > 10 mm/day |
| 800 hm3 rule | same consignas | same consignas |
| Melado / CMNA | 12.65 % / 10.97 % | 12.65 % / 10.97 % |
| Factors 0.7/1.0/1.6 | same, 422.3 m a.s.l. | same |

The 2025-35 text keeps the structure; the modelling in the savings model covers
the predecessor if run with the 2020-25 parameters (230 hm3,
end-of-period 0.98).

## 5. Delta against PLP (code: PLP CEN65 Fortran)

Not in PLP: no routine in `genpdmaule.f` or `plp-maule*.f` accounts
for a saving stored in Colbún. PLP only has the Colbún cota-425 rule
(`genpdmaule.f` `FijaMaule`, "Cota 425 de colbun").

## 6. Gaps

Covered by the savings model (do not duplicate). The savings model should keep the 2020-25
parameter set reachable (cap and daily vs total 0.98) for
historical runs.

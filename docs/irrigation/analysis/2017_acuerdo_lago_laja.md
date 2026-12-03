# 2017 — Acuerdo de Operación y Recuperación del Lago Laja

Source: [`2017-11_Acuerdo_Lago_Laja.pdf`](../sources/2017-11_Acuerdo_Lago_Laja.pdf)
(scanned; OCR).

## 1. Parties, validity, status

- MOP / DOH, Enel Generación Chile and the irrigators' boards.
- Transitory regime until season 2020-21 inclusive, or earlier if
  the lake exceeds 1 370 hm3; then the **permanent regime**.
- Status: **in force** (permanent regime). Implemented in PLP in
  2019 (CEN "Actualización Convenio Laja en PLP").

## 2. Obligations

- Zones ("colchones") measured on the volume at the end of
  **30 November**; irrigation season 1 December – 1 May.
- **Lower cushion** (first 1 200 hm3 above dead volume): <= 600 hm3
  per season for irrigation (570 hm3 for the season + emergency
  volume for first irrigators), plus 5 % for generation.
- **Transition cushion** (next 170 hm3): irrigation
  600 + 40 % × (V30nov − 1 200) hm3; generation
  60 + 5 % × (V30nov − 1 200) hm3.
- Upper cushions: further piecewise shares per the agreement
  tables (not re-derived in this note; see
  [laja_agreement_research.md](laja_agreement_research.md)).
- First irrigators: complete 90 m3/s at Laja en Tucapel per the
  seasonal curve, or 47 m3/s including seepage (Table 1).
- **Saltos del Laja**: under a scarcity decree (Código de Aguas
  art. 314), 7 m3/s minimum before the falls, charged to the
  irrigation volume, only to complete 7 m3/s, for about 2.5 months.
- Cl. 8 — the 1958 economías are **not** considered any more.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Zones on V(30 Nov) | rights `bound_rule` + | `rule_ladder` L0 |
| | `reset_month_rights` | `reset_cross_phase` |
| 600 hm3 + 40 % / 5 % | `laja_vol_der_riego`, `_electrico` | `rule_ladder` L0 |
| Mixed transfer > 1 200 | `laja_vol_der_mixto` | `rule_ladder` L0 mixed |
| Anticipado | `laja_vol_gasto_anticipado` | `anchoring` 9.4 |
| 90 / 47 m3/s first reg. | districts, `laja_qfilt`, cap | `laja_cap` |
| Saltos 7 m3/s (decree) | — | MISSING |
| Cl. 8 no economías | economy VRs only if `convenio_1958` | MISSING (guard) |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- `genpdlajam.f` `GenPDLajaMBloA`: partition
  `qgt = qdr + qde + qdm + qga` on El Toro; `FijaLajaM` sets the
  rights from the zone formula; `LeeLajaM` (`leelajam.f`) reads
  `plplajam.dat`. gtopt mirrors these in `laja.tampl`
  (`laja_particion_derechos`, ledgers, `laja_retiro_maximo`).
- The rights snapshot date: PLP and gtopt re-provision at the
  irrigation-start month read from data (`mes_inicio_riego`); the
  text fixes 30 November / 1 December. Data must say December.
- PLP has no Saltos del Laja scarcity-decree minimum.

## 5. Gaps

1. Saltos del Laja 7 m3/s minimum under a scarcity decree, charged
   to the irrigation volume (time-limited) — not modelled.
2. No test asserts that the economy VolumeRights are absent in the
   2017 regime (cl. 8).
3. Rights re-provision date is data-driven; add a check that the
   2017 regime uses December (30 Nov snapshot).

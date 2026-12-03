# 2019 — CEN: Actualización Convenio del Lago Laja en el modelo PLP

Source:
[`2019-08_Actualizacion_Convenio_Laja_PLP.pdf`](../sources/2019-08_Actualizacion_Convenio_Laja_PLP.pdf)
— final report (Dec 2018) of the Centro de Energía, U. de Chile, for
the CEN; published 2019-08. Text-layer PDF.

## 1. Parties, validity, status

- Consultant report for the CEN; not an agreement. It formulates the
  2017 Acuerdo (permanent regime only) and documents the PLP input
  file `plplajam.dat` and the routines `leelajam.f` / `genpdlajam.f`.
- Status: **historical / implementation reference**. The PLP code is
  the final documentation of the implementation; this report is
  secondary.

## 2. Content (what it decides)

- Only the **permanent regime** is implemented: the lake passed
  1 370 hm3 on 2018-10-24, ending the transitory regime (§2).
- Cushions 1 200 / 170 / 530 / 3 682 hm3 (the text says 532 once).
- Table 1 (hm3, V = volume on 30 Nov):
  - lower: generation 0.05 V + (30 − Vmixto), irrigation
    570 + Vmixto (30 hm3 mixed: irrigation until April, then
    generation);
  - transition: 60 + 0.05 (V − 1200) / 600 + 0.40 (V − 1200);
  - intermediate: 68.5 + 0.40 (V − 1370) / 668 + 0.40 (V − 1370);
  - upper: 280.5 + 0.65 (V − 1900) / 880 + 0.25 (V − 1900);
  - generation capped at 1 200 hm3 (reached at 3 320 hm3).
  The rules are continuous at every breakpoint.
- Users: first irrigators 90 m3/s (37.2 % Zañartu-Collao, 62.8 %
  Tucapel) + emergency 10 m3/s; second irrigators 53 m3/s at Tucapel,
  secured at any lake level; Saltos del Laja 7 m3/s (retiro
  `RieSaltos`, re-injected at `LAJA_I`).
- Seasonal curves (hydrological year Apr–Mar), forced El Toro flows,
  manual withdrawals per stage, monthly use factors θR / θG, costs.

## 3. Clause → gtopt model element → test

| Report item | gtopt element | Test |
|---|---|---|
| Table 1 piecewise rights | `laja_vol_der_*` `bound_rule` | `rule_ladder` L0 |
| Reset on 30 Nov (month 9 hydro) | `reset_month_rights` | `reset_cross_phase` |
| ec. 3 partition qgt = qdr + qde + qdm + qga | `laja_particion_derechos` | `laja_agreement` |
| ec. 4 forced El Toro flow | `forced_flow` param (`laja.tampl`) | `anchoring` |
| ec. 5 basin irrigation balance | `laja_retiro_maximo` | `laja_cap` |
| ec. 6 / 7 monthly use factors | `irr_usage` / `elec_usage` params | `laja_agreement` |
| ec. 2 district shares 0.372 / 0.628 | `dist_anclaje_*` | `anchoring` |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- ec. 7 in the report bounds irrigation with V_G (generation);
  `genpdlajam.f` `GenPDLajaMEtaA` uses the irrigation ledger
  (`IVDRF` with `IQDRH`), so the code is right and the report has a
  typo.
- The transitory regime (V_G,k−1 + 0.1 ΔV) is described in §5.5 but
  not used by `FijaLajaM`; it expired with season 2020-21.
- The Saltos del Laja demand is unconditional in the report and the
  code; the 2017 text gates it on a scarcity decree.
- The emergency 10 m3/s demand is read but set to 0 in every CEN run
  (the Laja deltas).

## 5. Gaps

No new gap; the deltas are tracked with the Laja deltas and as an open gap.

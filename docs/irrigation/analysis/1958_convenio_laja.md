# 1958 — Convenio Lago Laja (Dirección de Riego–ENDESA)

Source: [`1958_Convenio_Laja_Transcripcion.pdf`](../sources/1958_Convenio_Laja_Transcripcion.pdf)
(transcription published by CEN).

## 1. Parties, validity, status

- Dirección de Riego (today DOH) and ENDESA (today Enel).
- Status: **superseded in its operating rules** by the 2017 Acuerdo
  (permanent regime), which keeps the 1958 Convenio as the base
  contract but drops its economías (2017 cl. 8). Historical
  reference; gtopt keeps it behind `convenio_mode = "1958"`.

## 2. Obligations

- Cl. 3 — ENDESA keeps 90 m3/s at Tucapel for the first irrigators;
  if seepage falls, completes 47 m3/s at the Abanico intake while
  Tucapel < 90 m3/s.
- Cl. 4 — new irrigation (second irrigators) up to 65 m3/s from the
  lake with a monthly curve (Sep 30, Oct 65, Nov 85, Dec 100,
  Jan 100, Feb 80, Mar 50, Apr 20 %); valid while useful volume
  > 1 000 hm3; below it, 20 % cut (max 52 m3/s).
- Cl. 5 — electric extraction limits including seepage: 57 m3/s
  annual mean, 67 monthly, 85 daily (85 may be exceeded within
  0.5 m of the spill level).
- Cl. 6 — lower reserve cushion 500 hm3, only to complete 47 m3/s
  at Abanico; ENDESA economías in it are cancelled when the lake
  rises above the cushion.
- Cl. 7 — both parties may save (economías) from their yearly
  volumes; savings count against the 500 / 1 000 hm3 thresholds;
  at spill level all spill is charged to the economías pro rata.

## 3. Clause → gtopt model element → test

Templates: `scripts/gtopt_expand/templates/laja.tampl|tson`.

| Clause | gtopt element | Test |
|---|---|---|
| Cl. 3/4 demands | districts `demand_1o_reg`, `_2o_reg` | `laja_agreement` |
| Cl. 4 1 000 hm3 cut | `bound_rule` zones | `rule_ladder` L0 Laja |
| Cl. 5 limits | `qmax_elec`, `max_elec` | `rule_ladder` L0 elec |
| Cl. 6 cushion econ. | `laja_vol_econ_reserva` (1958) | `laja_agreement` 10.2 |
| Cl. 7 economías | `laja_vol_econ_endesa`, `_polcura` | `laja_agreement` 10.2 |
| Cl. 7 spill charge | — | MISSING |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

The 1958 economy accumulators are in the legacy Laja module
(`genpdlaja.f` `GenPDLajaEtaA` / `FijaLaja`, IVESF/IVERF/IVAPF;
`plp-laja2.f`). The 2019 module that implements the 2017 Acuerdo
(`genpdlajam.f`, `GenPDLajaMBloA`) partitions the El Toro flow into
riego / eléctrico / mixto / anticipado only, with no economías.

## 5. Gaps

1. Cl. 7 spill charged to the economías is not modelled (the
   template notes the missing overflow cap). Only relevant for
   `convenio_mode = "1958"` historical runs; low priority.

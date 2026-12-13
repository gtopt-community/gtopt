# 1947 — Convenio Laguna del Maule (Dirección de Riego–ENDESA)

Source: [`1947-09-02_Convenio_Laguna_del_Maule.pdf`](../sources/1947-09-02_Convenio_Laguna_del_Maule.pdf)
(scanned; read via OCR). Approved by DS MOP 3.341 of 1947-11-11.

## 1. Parties, validity, status

- Parties: Dirección de Riego (today DOH-MOP) and ENDESA (today Enel
  Generación Chile).
- Signed 1947-09-02; no expiry.
- Status: **in force**. It is the base contract that every later Maule
  act refers to. Art. 8 was interpreted by the Supreme Court in 2021
  (see [2021_cs_rol_13920_2019.md](2021_cs_rol_13920_2019.md)).

## 2. Obligations

- **Art. 1 — three portions of Laguna del Maule** (>= 1 570 hm3):
  upper 900 hm3 (normal use), intermediate 500 hm3 (ordinary
  reserve, restricted use), lower 170 hm3 (extraordinary reserve).
- **Art. 2 — irrigation regulation**: seasonal maximum 160 m3/s
  (expandable to 200 m3/s), season September–May, monthly curve in %
  of the seasonal maximum (Oct 50, Nov 91, Dec 100, Jan 100, Feb 80,
  Mar 55, Apr 30, ...). The ordinary reserve shrinks 4 hm3 per m3/s
  of undeveloped irrigation below 200 m3/s, down to 340 hm3; the
  reduction goes to the upper portion.
- **Art. 3 — deficit supply**: (a) upper portion: deficit flows in
  full; (b) intermediate: only while deliveries <= 80 % of the
  ordinary reserve + 80 % of inflows since the reserve started;
  (c) at most 800 hm3 per irrigation season from any source.
- **Art. 4 — ENDESA**: may turbine the irrigation deficit flows, plus
  a special quota of 250 hm3 per calendar year; unused quota
  accumulates up to 350 hm3 (compensation). Electric extractions
  <= 25 m3/s monthly mean and <= 30 m3/s daily mean.
- **Art. 5** — (a) upper portion: free use within art. 4;
  (b) ordinary reserve: deficit flows + 20 % of the reserve + 20 %
  of inflows since the reserve started; the 20 % of the reserve
  counts at most once per calendar year; (c) compensation volumes
  only in the upper portion; (d) winter supplementary quota
  <= 50 hm3 and <= 50 % of the ordinary-reserve remnant, with DOH
  authorisation, if snow guarantees >= 500 hm3 of melt inflow.
- **Art. 6** — extraordinary reserve: only by agreement of the
  parties case by case.
- **Art. 7** — ENDESA may build La Invernada (100–200 hm3).
- **Art. 8** — in deficit seasons (or when the Maule natural flow
  without the lake is < 250 m3/s) ENDESA must release from La
  Invernada at least its weekly inflow; extra releases that save
  deficit water in Laguna del Maule are ENDESA's **economías**,
  used before its own quota and outside the 250/350 hm3 counts.
- **Art. 9** — the economías are reduced by the volume spilled from
  Laguna del Maule for lack of room, and cancelled when the spill
  reaches them.

## 3. Clause → gtopt model element → test

Templates: `scripts/gtopt_expand/templates/maule.tampl|tson`.

| Clause | gtopt element | Test |
|---|---|---|
| Art. 1 zones | `bound_rule` on Maule VolumeRights; | `test_irrigation_` |
| | `maule_reserva_extraordinaria` | `rule_ladder` L0 581 |
| Art. 2 curve | `pct_riego_mensual` (data) | MISSING (curve) |
| Art. 3b 80 % | `maule_vol_reserva_ord_riego` + | `maule_ledger` |
| | `maule_ledger_reserva_riego_derechos` | |
| Art. 3c 800 hm3 | `maule_vol_gasto_riego_temp` | `maule_ledger` |
| Art. 4 250/350 | `maule_vol_gasto_elec_anual`, | `maule_inherited_` |
| | `maule_vol_compensacion_elec` | `review` R4 |
| Art. 4 25/30 m3/s | `gasto_elec_men_max`, `_dia_max` | `bounds` (generic) |
| Art. 5b 20 % | `maule_vol_reserva_ord_elec` | `maule_ledger` |
| Art. 5c comp. | compensation closed below 581 | R4 |
| Art. 5d winter | — | MISSING |
| Art. 6 | volume floor (hard) | `maule_agreement` 9.1 |
| Art. 8 release | `invernada_nivel` (IQRNIN) | `invernada_boundary` |
| Art. 8 economías | — (IQMEI not modelled) | MISSING |
| Art. 9 castigo | — (not an LP row; §10.6 M4) | n/a |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- Zones, ordinary-reserve rights and Invernada rule:
  `genpdmaule.f` `GenPDMauleEtaA` (rows IVMDOEF/IVMDORF, IQRNIN) and
  `FijaMaule` (regime test, reserve assignment on 1 January).
- **Economías (art. 8)**: PLP models them (`IQMEI`, `IVMDEIF`;
  `genpdmaule.f` `GenPDMauleEtaA` "Volumen economias invernada").
  `FijaMaule` closes their use outside the normal regime unless
  `EconInvernUsoEnReserva` is set, i.e. PLP can be configured
  against the 2021 ruling. Yearly forfeit if `EconInvernAcumAnual`
  is false. gtopt does not model them at all.
- **Art. 9**: PLP subtracts the Laguna del Maule spill (`IVMREB`)
  from the **compensation** volume (`FijaMaule`, "restamos el
  rebalse a las compensaciones"), not from the economías as the
  text says. gtopt applies neither.
- **Art. 5d** winter supplementary quota: absent in PLP and gtopt.
- **Art. 2 / 3** seasonal curve and the 80 % rule are data in
  `plpmaulen.dat` (`LeeMaule` in `genpdmaule.f`); gtopt reads the
  same data through `plp2gtopt`.

## 5. Gaps

1. Invernada economías (art. 8) missing; when added they must be
   usable only in the upper portion (2021 ruling).
2. Art. 9 spill castigo applies to the economías; PLP applies it to
   the compensation instead.  Neither form is modelled: the text's
   `max(e − spill, 0)` is not an LP row and PLP's lagged debit is a
   known difference of the `plp` model, not planned
   ([irrigation-agreements.md §10.6](../../irrigation-agreements.md#106-agreement-text-vs-plp-difference-table-and-options)).
3. Art. 5d winter supplementary quota missing (PLP too).
4. No clause-level test of the art. 2 monthly curve.

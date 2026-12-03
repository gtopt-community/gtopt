# 2013 — "Manual Laguna del Maule, Convenio de 1947" (JVRM site)

Source: not redistributed (document published by the Junta de
Vigilancia del Río Maule, a private users' association), read at
<https://jvriomaule.cl/wp-content/uploads/2025/02/manual_laguna_del_maule.pdf>
(retrieved 2026-11-29).

## 1. Parties, validity, status

- The file is ENDESA's local operating manual **MOL-4.8 "Laguna del
  Maule"** (Centrales del Maule, March 1998, rev. 0), with a summary
  of the 1947 Convenio; the JVRM lists it as its 2013 manual.
- Status: **historical / context**. It is an operator's summary;
  the 1947 text ([1947_convenio_laguna_maule.md](1947_convenio_laguna_maule.md))
  prevails.

## 2. Content

- Physical data: two intake gates, each ≤ **79.5 m3/s** at maximum
  level; regulation volume 1 420.38 hm3 between 2 150.14 and
  2 180.29 m a.s.l.; mean monthly inflow 33.7 hm3.
- Portions as operated in 1998: upper **790 hm3** (above 2 165.77 m),
  intermediate **460 hm3** (2 156.17–2 165.77 m), lower **170 hm3**
  (2 152.14–2 156.17 m); total 1 420 hm3. The 1947 text gives
  900 / 500 / 170 hm3 on a 1 570 hm3 design; 460 follows the
  Art. 2 note (−4 hm3 per m3/s of undeveloped irrigation).
- Summary of 1947 Arts. 1–18, including: seasonal curve
  Sep 20 – Oct 50 – Nov 91 – Dec 100 – Jan 100 – Feb 80 – Mar 55 –
  Apr 30 – May 10 % of 200 m3/s; ≤ 800 hm3 per season for
  irrigation; ENDESA 250 hm3 per calendar year, accumulable to
  350 hm3 (upper portion only); generation ≤ 25 m3/s monthly mean
  and ≤ 30 m3/s daily mean; 80 % / 20 % rule in the intermediate
  portion; art. 5d supplementary quota ≤ 50 hm3; art. 8 economías.

## 3. Clause → gtopt model element → test

| Item | gtopt element | Test |
|---|---|---|
| Portions 790 / 460 / 170 | `maule_reserva_extraordinaria`, zone gates | `maule_agreement` |
| 25 / 30 m3/s generation caps | `gasto_elec_men_max`, `gasto_elec_dia_max` | `maule_agreement` |
| Seasonal curve | `maule.tson` monthly factors | MISSING (open gap) |
| Gate capacity 2 × 79.5 m3/s | reservoir outlet capacity (data) | n/a |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- `genpdmaule.f` `LeeMaule` reads the ordinary reserve (460 in
  2026-10), the extraordinary reserve and `GastoElecMenMax` /
  `GastoElecDiaMax` = 25 / 30: consistent with the manual
  ([plp_parameters_2026-10.md](plp_parameters_2026-10.md)).
- Portion thresholds are in hm3 on the 1998 capacity curve; see the
  2026 capacity-curve update in
  [2026_jvrm_memoria_2025_26.md](2026_jvrm_memoria_2025_26.md).

## 5. Gaps

No new gap beyond the capacity-curve item of the 2026 memoria.

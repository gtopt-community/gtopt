# 2016 — Acuerdos Lago Laja 2016-17 (DOH–Enel, 15 Dec; basin, 27 Dec)

Sources:
[`2016-12-15_Acuerdo_Op_Lago_Laja_FV.pdf`](../sources/2016-12-15_Acuerdo_Op_Lago_Laja_FV.pdf)
(DOH–Enel operating agreement, final version) and
[`2016-12-27_Acuerdo_Cuenca_Laja_Dic_2016.pdf`](../sources/2016-12-27_Acuerdo_Cuenca_Laja_Dic_2016.pdf)
(basin agreement, signed 2016-12-26). Via CEN; OCR, the 27 Dec table
read from the scan.

## 1. Parties, validity, status

- 15 Dec: DOH-MOP and Enel Generación Chile, ad referendum.
- 26/27 Dec: the State (MOP, Agriculture, Energy, Gobernación del
  Biobío) and the Mesa de Agua del Sistema Laja (Canal Laja Sur,
  JV río Diguillín, Canal Zañartu, Comité Agua para el Laja), Enel
  and DOH; it adopts the demand table and refers the emergency
  volumes to the DOH–Enel convenio of the same date.
- In force 2016-12-01 to 2017-11-30. Season 2016-17 hydrology:
  97 % exceedance. Status: **expired** (2017 Acuerdo).

## 2. Obligations

- **Fixed volume 680 hm3** (seepage excluded): 610 irrigation + 70
  generation, after deducting the 2015-16 over-extractions (20 hm3
  irrigation; 94 hm3 generation under c.9 of 2015).
- Demand table (annex, and 27 Dec PRIMERO), hm3: Laja-Diguillín
  project 130, old irrigators 470, **Saltos del Laja 10** (7 m3/s),
  energy security (Enel free) 70; total **680**.
- No variable volume this season.
- **Rain rule**: during the irrigation demand up to 30 Apr 2017, the
  first rain of > 50 mm in 48 h stays as lake savings; later ones
  that reduce irrigation demand may be used for generation, up to
  50 % of the demand reduction.
- No rate, level or month limit on generation.
- DOH advances Sep–Nov 2017 count in season 2017-18; next season's
  volumes are computed on the lake level without these advances.
- CEN security extraction ≤ 15 hm3, returned next season if not
  justified.
- Emergency volumes: new irrigators 20 hm3, old irrigators 5 hm3,
  with DOH approval.
- Unused volumes are not economías (TERCERO).

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| 610 / 70 seasonal budgets | `laja_vol_der_riego`, `laja_vol_der_electrico` initial volumes | `reset_cross_phase` |
| Saltos del Laja 10 hm3 | Saltos district (`RieSaltos` → `LAJA_I`) | `laja_cap` |
| Emergency 20 + 5 hm3 | — (first-irrigator emergency flow in 2017) | Laja deltas |
| CEN extra ≤ 15 hm3, returned | — | Laja deltas (2017 TERCERO f) |
| Rain-saving rule | — | n/a (expired, daily rule) |
| Advances Sep–Nov | `laja_vol_gasto_anticipado` | `anchoring` 9.4 |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- No PLP routine for a fixed-budget season (see
  [2015_acuerdo_laja_2015_16.md](2015_acuerdo_laja_2015_16.md));
  CEN entered it as data.
- The Saltos del Laja 7 m3/s appear here as an unconditional
  seasonal demand charged to the irrigation volume; the CEN 2019
  implementation (`genpdlajam.f`, retiro `RieSaltos`, seasonal curve
  Dec 0.5, Jan–Feb 1.0) follows this reading, while the 2017 Acuerdo
  makes the 7 m3/s conditional on a scarcity decree.

## 5. Gaps

No new gap. The Saltos del Laja condition (unconditional here,
decree-gated in 2017) is tracked as an open gap; the emergency and CEN
extra volumes in the Laja deltas.

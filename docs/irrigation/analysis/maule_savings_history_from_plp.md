# Maule savings and accounts history from the CEN PLP bases

Input for the savings model.  Status:
**draft**, the tables are regenerated from
[`data/maule_plp_history.csv`](data/maule_plp_history.csv) as more
run months are extracted.

Ground rule: the agreement texts are the truth.  Every number below is
a value **reported** by the CEN in its monthly PLP input, not an
agreement value and not a measured one.

## 1. Answer in brief

- **No direct field.**  No `plpmaule*.dat` from 2019-02 to 2026-09
  has a savings or a compensation-volume field for Colbún.  The first
  is `Volumen inicial ahorrado en Colbun` in the 2026-10 run, and it
  is **0** (October is inside the saving period: the field is not
  filled with the state).  The yearly savings therefore **cannot be
  read** from `plpmaulen.dat`.
- **Indirect signal, from 2020-21.**  The CEN carries Colbún's request
  "minimum-level trajectory + level equivalent of the irrigators'
  savings" (letters DE05973-24, DE08471-26; see
  [cen_letters_2020_2026.md](cen_letters_2020_2026.md)) in
  `plpminembh.dat`.  Between December and March the baseline of that
  trajectory is the 425 m a.s.l. volume (`Volumen Cota Disponibilidad
  425` in `plpmaulen.dat`, 1 047.9 hm³ in every run to 2026-09), so
  the **excess of the stage-1 Colbún minimum over that volume** is a
  proxy of the savings stored at the start of the run month.  The
  monthly change of the proxy is the monthly use.
- **Caps.**  The proxy stays below 230 hm³ in 2020-21 and in 2022-23
  and below 250 hm³ in 2025-26, but reaches **232.7 hm³ on
  1 Dec 2021**, above the 2020-25 cap (section 5).
- The proxy is **not** the agreement's Volumen de Ahorro Final: it is
  what Colbún asked the CEN to protect, before the 0.98 factor, the
  spill deduction and the acta of the first five working days of the
  return period.  It also contains anything else Colbún adds to its
  minimum (the 2019-20 season shows 165 hm³, above the 91 hm³ of the
  2016-17 convenios then in force).

## 2. Method

1. Run list: [`../sources/maule_plp_history_runs.csv`](../sources/maule_plp_history_runs.csv),
   94 run months 2019-01..2026-10.  URLs from the yearly pages of the
   CEN "Programación Mensual" index; the months the index does not
   list (its pagination is broken) were found by probing the upload
   pattern `uploads/<run+k>/PLP<YYYYMM>[01]_mensual[-1].zip`,
   k = 0..3.  **Not found: 2019-01, 2020-01.**
2. Extraction: [`../sources/get_cen_plp_history.py`](../sources/get_cen_plp_history.py)
   reads the zip central directory with HTTP range requests and
   streams only the inner `IPLP*.zip` (60-70 MB of 0.6-0.9 GB),
   keeping `plpmaule[n].dat`, `plplaja[m].dat`, `plpminembh.dat` and
   the reservoir block of `plpcnfce.dat`.  Local copies:
   `~/data/fuentes/cen/plp_hist/<YYYY-MM>/`, one `SOURCES.txt` line
   per file.
3. Parsing: `plp2gtopt.maule_parser` for the line formats, a keyword
   reader (CEN65 `plp-maule0.f`) for the 2019 format.  All volumes in
   hm³.  `--no-fetch --csv` rebuilds the CSV.
4. Use = change of a balance between consecutive run months.  Each
   run month's state is the state at the run start (day 1 to 6 of the
   month).  Owner rule for the savings model: a month's use is released at a
   **constant flow over the whole month**; each use is also given as
   that flow, `hm³ × 10⁶ / (days × 86 400)` m³/s.

## 3. Format eras and field map

| Era | Runs | Reader | Account fields |
|---|---|---|---|
| keyword `plpmaule.dat` | 2019-02..2019-08 | `plp-maule0.f` | `VolResMauEND`, `VolResMauRie` (residual rights), `VolCompEND`, `VolEcoInv`, `VolDisResOrd*`, `VolResCuoExt` |
| line `plpmaulen.dat` | 2019-09..2026-09 | `genpdmaule.f` `LeeMaule` | `VGastoElecMenIni`, `VGastoElecAnuIni`, `VGastoRiegoIni`, `VGastoRExt*Ini`, `VDerRExt*Ini`, `VCompElecIni`, `VEconInverIni` |
| line, 2026 | 2026-10 | inferred (parser docstring) | as above + `VDerElectAnuMin`, `Volumen inicial ahorrado en Colbun`, return modulation |

Not in any `plpmaule*.dat`: the Laguna del Maule volume (taken from
`plpcnfce.dat`, `Volumen Inicial × Escala`), the Colbún savings, the
Pehuenche ("Volumen Pehuenche") ledger of §4.c.

## 4. Savings proxy per season

Excess = Colbún minimum at stage 1 − V(425 m).  Δ > 0 is a release
(return), Δ < 0 an accumulation (saving); the flow is the constant
flow over the run month.  Outside December–March the excess mixes the
filling ramp of the trajectory and is not a saving.

<!-- table: proxy.py on data/maule_plp_history.csv -->
| Run | Colbún vmin stage 1 | V(425 m) | Excess | Δ to next run (+ = released) | m3/s |
|---|--:|--:|--:|--:|--:|
| 2019-09 | 765.9 | 1047.9 | -282.0 | 0.0 | 0.0 |
| 2019-10 | 977.9 | 1047.9 | -70.0 | -73.6 | -27.5 |
| 2019-11 | 1121.5 | 1047.9 | 73.6 | -80.1 | -30.9 |
| 2019-12 | 1201.6 | 1047.9 | 153.7 |  |  |
| 2020-02 | 1213.3 | 1047.9 | 165.4 | 101.6 | 40.6 |
| 2020-03 | 1111.6 | 1047.9 | 63.7 |  |  |
| 2020-09 | 843.3 | 1047.9 | -204.6 | 0.0 | 0.0 |
| 2020-10 | 1022.9 | 1047.9 | -25.0 | -1.9 | -0.7 |
| 2020-11 | 1049.8 | 1047.9 | 1.9 | -98.8 | -38.1 |
| 2020-12 | 1148.6 | 1047.9 | 100.7 | -91.6 | -34.2 |
| 2021-01 | 1240.2 | 1047.9 | 192.3 | 55.9 | 20.9 |
| 2021-02 | 1184.3 | 1047.9 | 136.4 | 50.5 | 20.9 |
| 2021-03 | 1133.8 | 1047.9 | 85.9 | 85.9 | 32.1 |
| 2021-04 | 415.3 | 1047.9 | -632.6 |  |  |
| 2021-09 | 892.7 | 1047.9 | -155.2 | 0.0 | 0.0 |
| 2021-10 | 1046.8 | 1047.9 | -1.1 | -108.7 | -40.6 |
| 2021-11 | 1156.6 | 1047.9 | 108.7 | -124.0 | -47.8 |
| 2021-12 | 1280.6 | 1047.9 | 232.7 | 79.8 | 29.8 |
| 2022-01 | 1200.9 | 1047.9 | 153.0 | 84.0 | 31.3 |
| 2022-02 | 1116.9 | 1047.9 | 69.0 | 53.0 | 21.9 |
| 2022-03 | 1064.0 | 1047.9 | 16.1 | 16.1 | 6.0 |
| 2022-04 | 385.0 | 1047.9 | -662.9 | 0.0 | 0.0 |
| 2022-09 | 974.3 | 1047.9 | -73.6 | 0.0 | 0.0 |
| 2022-10 | 1047.6 | 1047.9 | -0.3 | -158.5 | -59.2 |
| 2022-11 | 1206.4 | 1047.9 | 158.5 | -61.3 | -23.6 |
| 2022-12 | 1267.6 | 1047.9 | 219.7 | 90.7 | 33.8 |
| 2023-01 | 1177.0 | 1047.9 | 129.1 | 128.9 | 48.1 |
| 2023-02 | 1048.1 | 1047.9 | 0.2 | 0.0 | 0.0 |
| 2023-03 | 1048.1 | 1047.9 | 0.2 | 0.2 | 0.1 |
| 2023-04 | 414.7 | 1047.9 | -633.2 |  |  |
| 2023-11 | 1021.7 | 1047.9 | -26.2 | -0.2 | -0.1 |
| 2023-12 | 1048.1 | 1047.9 | 0.2 | 0.1 | 0.1 |
| 2024-01 | 1047.9 | 1047.9 | 0.0 | -66.1 | -24.7 |
| 2024-02 | 1114.1 | 1047.9 | 66.2 | 26.7 | 10.6 |
| 2024-03 | 1087.4 | 1047.9 | 39.5 | 28.5 | 10.6 |
| 2024-04 | 1058.9 | 1047.9 | 11.0 |  |  |
| 2024-09 | 839.2 | 1047.9 | -208.7 | -33.5 | -12.9 |
| 2024-10 | 1081.4 | 1047.9 | 33.5 | -74.4 | -27.8 |
| 2024-11 | 1155.9 | 1047.9 | 108.0 |  |  |
| 2025-01 | 1209.9 | 1047.9 | 162.0 | 68.5 | 25.6 |
| 2025-02 | 1141.5 | 1047.9 | 93.6 | 93.5 | 38.7 |
| 2025-03 | 1047.9 | 1047.9 | 0.0 |  |  |
| 2026-01 | 1241.4 | 1047.9 | 193.5 | 80.5 | 30.0 |
| 2026-02 | 1160.9 | 1047.9 | 113.0 | 113.0 | 46.7 |
| 2026-03 | 915.0 | 1047.9 | -132.9 |  |  |
| 2026-09 | 839.2 | 1047.9 | -208.7 | -21.1 | -8.1 |
| 2026-10 | 1000.5 | 979.5 | 21.1 |  |  |

Seasons, from the proxy (hm³ at the run start):

| Season | Agreement | Peak proxy | Date | Cap | Reported |
|---|---|--:|---|--:|---|
| 2019-20 | 2016-17 convenios (35+16+40 hm³) | 165.4 | 1 Feb 2020 | 91 | — |
| 2020-21 | 2020-25 | 192.3 | 1 Jan 2021 | 230 | — |
| 2021-22 | 2020-25 | **232.7** | 1 Dec 2021 | 230 | — |
| 2022-23 | 2020-25 | 219.7 | 1 Dec 2022 | 230 | — |
| 2023-24 | 2020-25 | 66.2 | 1 Feb 2024 | 230 | — |
| 2024-25 | 2020-25 | 162.0 | 1 Jan 2025 | 230 | 230 on 30 Nov 2024 (DE05973-24) |
| 2025-26 | 2025-35 | 193.5 | 1 Jan 2026 | 250 | 245 on 31 Dec 2025 (JVRM memoria) |

## 5. Anomalies and silent fields

1. **Savings never in `plpmaulen.dat`** before 2026-10, and 0 there
   (silent, not an error of the file: the field did not exist).
2. **2021-22 proxy 232.7 hm³ > 230 hm³** cap on 1 Dec 2021: either
   the request included more than the savings, or the cap was
   exceeded before the 0.98 factor (the cap applies to the final
   volume).  Possible data error or out-of-agreement operation.
3. **2023-24: proxy 0 on 1 Nov 2023, 1 Dec 2023 and 1 Jan 2024,
   then 66.2 hm³ on 1 Feb 2024** —
   the stored volume grows inside the return window (no savings are
   allowed in the return period, 2020-25 §4.a).  Out of window.
4. **Proxy below the reported value**: 162.0 hm³ on 1 Jan 2025
   against 230 hm³ fixed on 30 Nov 2024 (a 68 hm³ December return
   would explain it, December return is allowed); 193.5 hm³ on
   1 Jan 2026 against 245 hm³ on 31 Dec 2025 (52 hm³ not carried).
   The proxy is not a reliable level, only a trend.
5. **2026-03: Colbún minimum = 915.0 hm³**, the 422.3 m volume
   (`VolColbLim` of the 2019 keyword file), not the 425 m one: the
   baseline itself changes; the 113 hm³ "release" in February 2026
   is partly a baseline change.
6. **Compensation `VCompElecIni` frozen at 10.589 hm³** from 2019-02
   (keyword `VolCompEND`) to 2024-02, then 0 from 2025-01: never
   updated as a state in five years.
7. **Electric annual spend `VGastoElecAnuIni` decreases** inside a
   year (2021-04 49.3 → 2021-08 6.3 hm³) and resets in different
   months (June 2020, September 2022, July 2023, January 2025): a
   cumulative counter cannot decrease; the reset month of the 1947
   calendar year is January (`genpdmaule.f` `ENEROHID`).
8. **Irrigation season spend `VGastoRiegoIni`** stays at exactly 62
   in 2021-10..12 and is exactly 300 in 2024-01: placeholder values,
   not a state.
9. **`VEconInverIni` (Invernada economías) is 0 in every run.**
10. Missing runs: 2019-01, 2020-01; runs without a stage-1 Colbún
    minimum (April–June) give no proxy.

## 6. Recommendation for the savings model

1. The actual state for the savings ledger must come from the
   **actas** of the agreement (Volumen de Ahorro Final, first five
   working days of the return period) or from Colbún's reports to the
   CEN, not from `plpmaulen.dat`, which is silent until 2026-10 and
   then reports 0.
2. Where no acta is available, use the proxy of section 4 as an
   *upper* estimate, labelled "reported by CEN (Colbún minimum)",
   with the 425 m volume of the same run as baseline.
3. The savings-model input should be one value per run start:
   `savings_initial_hm3` plus its source (`acta`, `cen_letter`,
   `plp_proxy`), and the monthly use as a constant flow over the
   month (owner rule).  The 2026-10 field `Volumen inicial ahorrado en
   Colbun` maps to `savings_initial_hm3` from the first run whose
   value is not 0.
4. Validate a run's savings state against the caps of the agreement
   in force (230 hm³ to 2024-25, 250 hm³ from 2025-26) and against
   the 30 April forfeit (state must be 0 in any run from May to
   August).

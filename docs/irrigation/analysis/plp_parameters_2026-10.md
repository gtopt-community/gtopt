# Agreement parameters in the CEN's recent PLP runs (2026-10)

The agreement texts are the source of truth.  PLP is a
reference.  For PLP, the code is the field map and defines the semantics:
the PLP CEN65 Fortran (revision of 2026-11-16), mainly `LeeMaule` in
`genpdmaule.f` and `leelajam.f`.  The CEN manual is a secondary source
(*Actualización Convenio Laja en PLP*, 2019).

## 1. Runs compared

| Tag | Run | Source |
|---|---|---|
| 2026-10 | Programación Mensual Oct 2026 (`IPLP20261006`), 66 stages, from Oct | [PLP202610_mensual.zip](https://www.coordinador.cl/wp-content/uploads/2026/11/PLP202610_mensual.zip) |
| 2025-10 | Programación Mensual Oct 2025, 120 stages, from Oct | [PLP202510_mensual.zip](https://www.coordinador.cl/wp-content/uploads/2025/11/PLP202510_mensual.zip) |
| old | the CEN PLP 2-, 5- and 23-year cases and a 2027 planning base (not distributed) | older CEN bases |

Index of the runs:
<https://www.coordinador.cl/operacion/documentos/estudios-de-la-programacion-de-la-operacion/programacion-mensual/>.
The script `../sources/get_cen_plp_run.sh YYYY-MM` downloads a run and
extracts its agreement files.  The agreement files of the 2026-10 run are
committed unchanged in `../sources/plp_2026-10/`.  Each archive holds
`IPLP.zip` (inputs) and `OPLP.zip` (results).

Changes between runs:

- `plpralco.dat` and `plpfilemb.dat` are identical in 2025-10, 2026-10,
  the 2-year case and the 5-year case.  In the 23-year case, `plpfilemb.dat` has a 4-segment
  CIPRESES curve.  Neither file comes from an irrigation agreement.
  Ralco is an RCA drawdown limit; the other is seepage.
- `plplajam.dat` keeps the same format in every run; only 3 values
  change.
- `plpmaulen.dat` changes format in 2026-10: 3 lines are widened and 5
  blocks are added (section 3).

The month vectors below follow PLP order: hydrological month 1 = April,
so the vector runs Apr..Mar.  Volumes in the files are in dam³
(10³ m³); this document gives them in hm³.

## 2. Maule: `plpmaulen.dat`

Legend: **=** matches the text; **≠** differs; **n/t** the text gives
no value for it (a modelling or penalty parameter); **der** derived from
other values.

| Parameter (PLP name, reader line) | 2026-10 | 2025-10 | old cases | Agreement clause | Status |
|---|---|---|---|---|---|
| VReservaExtraord (`genpdmaule.f:1548`) | **170** | 129 | 129 | 1947 Art. 1: lower portion 170 hm³, use only by agreement (Art. 6) | 2026-10 =; earlier ≠ |
| VReservaOrdinaria (1552) | **460** | 452 | 452 | 1947 Art. 1–2: 500 hm³, minus 4 hm³ per m³/s of undeveloped irrigation, at least 340 | consistent with the rule (460 ↔ 190 m³/s developed) |
| Upper-portion threshold (computed) | 630 | 581 | 581 | 1947 Art. 1: 170 + 500 | follows from the rows above |
| VDerRiegoTempMax (1556) | 800 | 800 | 800 | 1947 Art. 3c: at most 800 hm³ per season | = |
| VDerElecAnuMax (1560) | **120** (+ new 2nd value 90) | 250 | 250 | 1947 Art. 4: 250 hm³ per calendar year; DOH–Enel 2024-25 §DOS a: 120 hm³ Apr–Dec 2025 | 2026-10 follows DOH–Enel, ≠ 1947 |
| VCompElecMax (1564) | **120** | 350 | 350 | 1947 Art. 4: carry-over up to 350 hm³ | 2026-10 ≠ (not in DOH–Enel either) |
| GastoElecMenMax / DiaMax (1622/1626) | 25 / 30 | 25 / 30 | 25 / 30 | 1947 Art. 4: monthly mean 25, daily mean 30 m³/s | = |
| PGastoElecDiaMaxMenRes (1630) | 100 Apr–Aug, 0 Sep–Mar | 100 Apr–Oct | 100 Apr–Oct (23y: all 100) | none (1947 Art. 5b gives only the 20 % volume) | n/t |
| DescGastoElecArmr (1636) | T (+ 2 new flags T T) | T | T | none | n/t |
| GastoRiegoMax (1641) | 200 | 200 | 200 | 1947 Art. 1–2: 200 m³/s seasonal maximum | = |
| GastoMauleMin, RelaxInvern, NoDesembInv (1655) | 250 T F | 250 T F | 250 T F | 1947 Art. 8: 250 m³/s, Invernada must release | 250 =; the flags are n/t |
| ValorRiego Maule / 105 (1664) | 500 / 500 | 1100 / 1100 | 1100 / 1100 | none | n/t (penalty) |
| CostoRiegoNS Maule / 105 (1668) | 600 / 400 | 1000 / 1000 | 1000 / 1000 | none | n/t; reward 500 > cost 400 on Res. 105 |
| PRiegoMaule (1672) | 30 10 0 0 0 20 50 90 100 100 80 **30** | 40 20 0 0 0 30 70 90 100 100 80 40 | 2y/5y as 2025-10; 23y …80 55 | 1947 Art. 2: Sep 20, Oct 50, Nov 91, Dec–Jan 100, Feb 80, Mar 55, Apr 30, May 10 % | 2026-10 = except Mar 30 (text 55), Nov 90 (91); 2025-10 ≠ in Apr/May/Sep/Oct/Mar |
| PRiegoMauleAnual, manual years (1685) | 1 year = base | = base | 2y: …70 65 63 47; 23y: …100 65 60 50 | none (operator forecast) | n/t |
| AnoModQRiegoRes, FactCauFut, AutModRes105 | 0, 1.0, F | same | same | none | n/t |
| VolMaxDerRiegoAcum (12) | 209.1 53.6 … | 314.5 107.1 … | 2y/5y as 2025-10 | – | der (PRiego × 200 m³/s × days) |
| PorcQNIDE / PorcQNIDR (1713/1718) | 20 / 80 | 20 / 80 | 20 / 80 | 1947 Art. 5b: 20 % / Art. 3b: 80 % of reserve + inflows | = |
| QRiego105 (1723) | 80 40 40 40 40 60 140 180 200 200 180 120 | same | same | Res. DGA 105/1983, 3°: Sep 60 … Aug 40 | = |
| QRiego105Anual, manual years | = base | = base | 2y: …160 140 130 110 80; 23y: 60 … 200 130 120 100 | Res. 105 is a maximum, capped by river availability | n/t (operator forecast) |
| District shares PRetRiego (7 districts) | 12.66 14.7 10.49 11.97 12.65 34.27 3.26 | same | same | 2025-35 §4.c: Melado 12.65 %, CMN ramal alto 10.97 % | Melado =; 10.97 % does not match any district (check the mapping) |
| Slack per district (HolgRiego) | only RieMelado T | same | same | none | n/t |
| BCanelon cost | 10 | 10 | 10 | none | n/t |
| Vol425 (index 2) | **979.46** (label "425 (423)") | 1047.9 | 1047.9 | 2025-35 §4.c/§5: Colbún ≥ 422.3 m.s.n.m. (by 1 Oct, deliveries) | ≠ (the text says 422.3 m; the file label says 423) |
| Econ. Invernada: in reserve, cumulative, cost (1793) | F F 0.1 (+ new 4th field "Activas" = F) | F F 0.1 | F F 0.1 | 1947 Art. 8–9: economías; Supreme Court 2021: upper portion only; DOH–Enel: the 45 hm³ do not count | consistent (inactive) |
| CostoEmbalsar / NoEmbalsar (1800) | 1500 / 1000 | same | same | none | n/t |
| **new** Loss % per district | 0 6.8 0.48 0 0 6.65 100 | – | – | 2025-35 §4.a 2°: 0.98 factor on *savings*, not on deliveries | n/t; 100 % for RieMolinosOtros looks suspect |
| **new** Optimisation agreement active, Sep-1 threshold | T, 800 | – | – | 2025-35 §4.b: deficit caps when Laguna del Maule < 800 hm³ on 1 Sep | = |
| **new** % below threshold (Maule + Res. 105) | 30 20 20 20 20 30 50 65 85 85 75 50 | – | – | §4.b: Oct 100, Nov 130, Dec 170, Jan 170, Feb 150, Mar 100, Apr 60 m³/s | = (× 200 m³/s); May–Sep not in the text |
| **new** Initial savings in Colbún, value of served savings, max return factor | 0, 550, 1.2 | – | – | §4.a: Final Savings Volume ≤ 250 hm³ (and ≤ the volume agreed by 31 Aug); return ≤ a yearly % of the Res. 105 curve and never above it | 1.2 > 1 contradicts "never above the curve" unless it scales something else; the 250 hm³ cap does not appear |
| **new** Monthly return modulation | 0 … 0, 100 Dec–Mar | – | – | §4.a: return 1 Jan–31 Mar; may start 1 Dec; may run to 30 Apr; no carry-over after 30 Apr | Dec–Mar; Apr = 0 |

Agreement clauses with no PLP parameter (2026-10):

- Savings window Sep–Dec with monthly caps 60/140/180/200 m³/s
  (2025-35 §4.a; these equal the Res. 105 values).
- The 0.98 loss factor.
- Rain-day exclusion and Colbún spill deduction.
- The 50 hm³ room guaranteed in Colbún.
- The "Volumen Pehuenche" account (§4.c: factors 0.7 / 1.0 / 1.6).
- Deviations of ±5 hm³.
- The 1947 Art. 5 winter supplementary quota (≤ 50 hm³ and ≤ 50 % of the
  remaining ordinary reserve, with a snow condition).

### 2.1 Is the 2025-2035 savings agreement in PLP?

In the **input file, yes, partly**: the 2026-10 run is the first with the
5 new blocks above.  The 2025-10 run (October 2025, after signature on
2025-08-29) does not have them yet.  The run encodes:

- the 800 hm³ / 1 Sep deficit switch and its monthly curve, which match
  the text exactly;
- an initial saved volume in Colbún (0);
- a reward of 550 for irrigation served from savings;
- a return window of Dec–Mar with a factor of 1.2.

In the **PLP code, no**.  The `LeeMaule` routine stops after
`CostoEmbalsar, CostoNoEmbalsar` (`genpdmaule.f:1799-1806`, read with
`IOSTAT`), and no routine of the PLP Fortran mentions savings or the
threshold.  On the 2026-10 file, the public code therefore gives a
pre-2025 model:

- list-directed `READ` keeps the first value of `120000 90000`
  (line 1560), of `T T T` (1636) and of the 4-field economías line
  (1793);
- the 5 trailing blocks are never read.

The CEN must run a newer, unpublished build.  Its semantics (the return
factor 1.2, the "Activas" flag, the loss percentages, the second
electric limit 90 hm³) cannot be checked against code.  The cap of
250 hm³, the Sep–Dec window and the Pehuenche account have no input
field at all.

### 2.2 Is the DOH–Enel 2024-25 agreement in PLP?

**The 120 hm³ is in; the 45 hm³ is not.**

- 2026-10 sets VDerElectAnuMax = 120 hm³, the volume in OP 030-26 §DOS a.
  It also cuts VCompElecMax from 350 to 120 and adds a new "minimum"
  of 90 hm³.  Neither of these appears in the DOH–Enel text or in the
  1947 Convenio.
- The DOH–Enel agreement ran from 2025-04-30 to 2026-03-31, and the
  120 hm³ applied to Apr–Dec 2025.  The run still uses 120 for a
  horizon that starts in October 2026.  This points either to a later
  agreement (2025-26 season, 2025-12-01 → 2026-11-30, not in the corpus)
  or to a carry-over decided by the CEN.
- The 45 hm³ mixed-use volume from La Invernada (15 hm³ in Feb + 30 hm³
  in Mar 2026) has no field.  It was over before the run's horizon.
- The rule that Invernada water does not count as economías is
  consistent with economías being inactive (F F 0.1 F).

## 3. Laja: `plplajam.dat`

Agreement: Acuerdo Lago Laja 2017 (permanent regime, clause PRIMERO).
Reader: `leelajam.f`.  The format and almost every value are the same in
all runs.

| Parameter (reader line) | 2026-10 | 2025-10 | old | Clause (2017 Acuerdo) | Status |
|---|---|---|---|---|---|
| VolMaxLaja (152) | 5582 | = | = | PRIMERO: 1200+170+530+3682 | = |
| Cushion volumes (164) | 1200 170 530 3682 | = | = | PRIMERO: lower 1200, transition 170, intermediate 530, upper 3682 | = (the CEN 2019 manual writes 532 once) |
| Irrigation base + factors (171) | 570; 0 .40 .40 .25 | = | = | PRIMERO a/d/f/g: 570 (+30 mixed), 40 %, 40 %, 25 % | = |
| Electric base + factors (176) | 0; .05 .05 .40 .65 | = | = | PRIMERO c/d/f/g: 5 %, 5 %, 40 %, 65 % | = |
| Mixed base + factors (181) | 30; 1 0 0 0 | = | = | PRIMERO a.2/b: 30 hm³ mixed; 1/5 of the 5 % | = (simplified) |
| Max rights (186) | 5000 1200 30 5000 | = | = | PRIMERO: generation ≤ 1200 hm³ per season | 1200 =; the others are "large" |
| Season / advance start (194) | Dec (9), Sep (6) | = | = | PRIMERO d (1 Dec–1 May); TERCERO d (Sep–Nov counts toward the next season) | = |
| Costs (203) | 1100 0 1150 0.1 1 | = | = | none | n/t |
| Monthly cost factor, electric | **1.1** 0 … 1.5 1.5 1.2 1.1 | 0.0 0 … | 2y 1.1; 23y …0.1 0.2 0.5… | none | n/t (Apr changed) |
| Monthly max use, irrigation (233) | 1 0 0 0 0 0 0 **1** 1 1 1 1 | Nov = 0 | 2y Nov = 1 | PRIMERO: season 1 Dec–1 May; Nov only as an advance (TERCERO d) | 2026-10 ≠ (November enabled) |
| Max use, advance | Sep–Nov = 1 | = | = | TERCERO d | = |
| Initial rights (247) | 234 0 0 0 | 474 29 0 0 | 2y 234 145; 23y 266 67 | state at the run date | n/t |
| Districts: ZaCo / Tucapel / Saltos | 0.372 / 0.628 / Saltos 1.0, injection LAJA_I | = | = | CEN 2019 manual: 37.2 % / 62.8 % of first irrigators; SEXTO: Saltos | = |
| QFiltHist (307) | 47 m³/s | = | = | "excluded filtrations" (no value in the text) | n/t; `plpfilemb` ELTORO mean is 30.8 |
| Default demands (310): 1st, 2nd, emergency, Saltos | 90 53 **0** 7 | = | = | 1958 Art. 3: 90; 2017: 53 for 2nd irrigators; CUARTO: emergency ≤ 10 m³/s; SEXTO: Saltos 7 m³/s for 2.5 months | 90/53/7 =; **emergency 0 ≠ 10** |
| Seasonal curves (314-323) | as in CEN 2019 Tabla 8 | = | = | Anexo 2 (Saltos: Dec 0.5, Jan–Feb 1 = 2.5 months) | = |
| Dead volume, manual withdrawals, forced El Toro | 0, 0, 0 | = | 23-year and 2027 bases: 1 forced stage, 43.6 | none | n/t |

Agreement clauses with no PLP parameter:

- The CEN's extraordinary extra volume, ≤ 5 hm³ per year, returned in
  the next season (TERCERO f).
- The transition regime (SEGUNDO, ended 2021, so it is correctly
  absent).
- OCTAVO: the 1958 economías are not considered.  PLP has no economy
  inputs, which is consistent.

## 4. gtopt

**Parsers.**

- `scripts/plp2gtopt/maule_parser.py` **fails on the 2026-10 run**:
  `ValueError: could not convert string to float: '120000 90000'` at
  `v_der_elect_anu_max`, so all of `plp2gtopt` stops.
- With the 3 widened lines reduced to the old format and the new blocks
  removed, the rest of the base converts (`-y 1`, rc 0).
- Fixing the crash alone is not enough.  The parser reads whole lines
  where the Fortran reads list-directed:
  - `descuenta_elec_armerillo` compares the whole line with `T`, so
    `T   T   T` gives **False**;
  - the 4th economías field is dropped;
  - the 5 new blocks are dropped with no warning.
- `laja_parser.py` and `ralco_parser.py` parse both runs.

**Fields parsed but never used downstream**: `ano_mod_auto`,
`dias_acum_temp`, `econ_inver_acumulables`, `econ_inver_uso_reserva`,
`factor_caudales_futuros` and `mod_auto_res105`.  The Laja parser reads
every field that `leelajam.f` reads.

**Templates.**

- `gtopt_expand/templates/maule.tampl/.tson` take the reserves, the
  electric caps and the Res. 105 curve from the parsed file.  The 2026-10
  values (170 / 460 / 120 / 120) would flow in once the file parses.
- The templates have no savings account, no 800 hm³ switch and no
  Pehuenche account.  This is the savings model, under way.
- `laja.tampl` still emits 3 economy VolumeRights (lines 330–362), but
  OCTAVO of the 2017 Acuerdo removes economías.
- The Laja emergency volume (CUARTO) is driven by `demand_emergencia`,
  which is 0 in every CEN run, so it is never active.

**Other.**

- `IPLP.zip` also holds `plpmanqeco.dat` (ecological flows, including
  `B_LaMina` in the Maule basin).  The public PLP code has no reader for
  it, `plp2gtopt` has none either, and the conversion does not report it.
  It is not an agreement file.
- `plpmance.dat` (54 MB) sets LMAULE `PotMax` = 0 in 9 stages.  This
  was not analysed and the file is not committed.

## 5. Findings

Follow-ups: the 2026-10 parser, the Maule deltas, the Laja deltas.

1. **P0 — the converter cannot read the current CEN base.** The Maule
   format changed in Oct 2026.  The parser must follow the list-directed
   Fortran semantics and read (or warn on) the new blocks.
2. **The 2025-2035 savings agreement is partly in the CEN input but not
   in the public PLP code.**  The 800 hm³ deficit curve matches the
   text.  The return factor 1.2 is unexplained.  The 250 hm³ cap, the
   Sep–Dec window and the Pehuenche account are missing.  gtopt should
   model these from the text (the savings model), not from the file.
3. **The DOH–Enel 120 hm³ is used past the agreement's term.**  The
   carry-over cap of 350 → 120 and the new 90 hm³ minimum have no
   textual basis in the corpus.
4. **The Maule lower reserve changes from 129 to 170 hm³ (the 1947
   text).**  The ordinary reserve changes from 452 to 460 hm³.  The
   upper-portion threshold moves from 581 to 630 hm³.
5. **The Maule monthly irrigation %** in 2026-10 has March at 30 % where
   the 1947 text gives 55 %.  The 2025-10 vector differs in 5 months.
6. **Colbún target level**: the file says 425 (423) and 979.46 hm³; the
   agreement says 422.3 m.
7. **Laja:**
   - the emergency volume (≤ 10 m³/s) is disabled in every run;
   - November irrigation use is enabled in 2026-10, against PRIMERO and
     TERCERO d;
   - gtopt emits economy rights that OCTAVO abolishes.

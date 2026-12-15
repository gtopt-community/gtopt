# Irrigation agreements — corpus analysis

One analysis per public act of the Maule and Laja irrigation
agreements, clause by clause against the gtopt model
(`scripts/gtopt_expand/templates/maule*.tampl|tson`, `laja.tampl|tson`)
and the irrigation tests (`test/source/test_irrigation_*.cpp`).

Ground rules: the agreement texts are the source of truth. PLP is a
reference; its behaviour is documented by its code
(the PLP CEN65 Fortran, cited as `file` `routine`), CEN manuals are
secondary. PDFs live in [`../sources/`](../sources/). Tracked in the
project's issue tracker (label `track:irrigation`).

## Corpus index

Status: **F** in force, **S** superseded / expired, **H** historical
or context only, **T** terminated. "—" = not analysed yet. "Cited":
document of the JVRM (a private users' association), analysed but
not redistributed; its URL is in [`../README.md`](../README.md).

### Maule

| Date | Document | Status | Analysis |
|---|---|---|---|
| 1947-09-02 | Convenio Laguna del Maule (DR–ENDESA) | F | [1947][r1947] |
| 1952-09-18 | DS MOP 2066/2649, JVRM and canal roll | F | [1952][r1952] |
| 1983-04-19 | Res. DGA 105 (Colbún–Machicura) | F | [1983][r1983] |
| 2013 | JVRM manual (ENDESA MOL-4.8, 1998), cited | H | [2013m][r2013m] |
| 2013-06-28 | Ord. DGA Maule 681 (Armerillo flow) | F | [2013][r2013] |
| 2014-02-28 | Acuerdo JVRM–ENDESA (Los Cóndores) | H | [2014][r2014] |
| 2015-12-29 | Flexibilización Convenio 1947 | T | [2015][r2015] |
| 2016-08-04 | Res. Exta. DGOP 2769 (término) | F | [2016][r2016] |
| 2016-09-15 | Acuerdo Pehuenche–Canal Melado | S | [2016pm][r2016pm] |
| 2016-09-23 | Colbún–Canal Maule (+ Add. 1) | S | [2016cm][r2016cm] |
| 2016-09-28 | Colbún–Canal Melado (+ Add. 1) | S | [2016cme][r2016cme] |
| 2017-09-14 | Convenio Maule Sur Sector B | S | [2017sb][r2017sb] |
| 2020-10-13 | Ahorro y Devolución 2020-2025 | S | [2020][r2020] |
| 2021-03-15 | Corte Suprema Rol 13.920-2019 | F | [2021][r2021] |
| 2025-08-29 | Ahorro y Devolución 2025-2035 | F | savings model |
| 2025-12-29 | DOH–Enel upper portion 2024-25 | S | savings model |
| 2026-02-05 | DOH, Laguna del Maule projection | H | [2026d][r2026d] |
| 2026-06-30 | JVRM Memoria 2025-26, cited | H | [2026m][r2026m] |
| 2020–2026 | CEN letters (DE08039-20, DE04236-24, DE05973-24, DE08471-26) | F | [cartas][rcartas] |

### Laja

| Date | Document | Status | Analysis |
|---|---|---|---|
| 1958 | Convenio Lago Laja (transcription) | S | [1958][r1958] |
| 2015-12-09 | Acuerdo operación y recuperación | S | [2015][r2015l] |
| 2016-12-15 | Acuerdo operación Lago Laja (FV) | S | [2016][r2016l] |
| 2016-12-27 | Acuerdo de la Cuenca del Laja, Dic 2016 | S | [2016][r2016l] |
| 2017-11 | Acuerdo de Operación y Recuperación | F | [2017][r2017] |
| 2019-08 | CEN, Actualización Convenio Laja PLP | H | [2019][r2019] |

Searched and **not found** (2026-11-29): yearly Laja agreements
after 2017 (the 2017 Acuerdo is permanent; CEN lists none later);
any DOH–Enel or JVRM agreement for 2025-26 or later (the JVRM 2025-26
memoria reports a DOH–Enel–JVRM Mesa Técnica on a new Laguna del
Maule operating model since January 2026, no signed act yet); new
DGA/DOH resolutions on Maule or Laja after 2016; public versions of
other convenios answering the CEN request DE04236-24 (the two public
answers report none). The 2014 Los Cóndores protocols are still
missing (gap 7).

## Chronology

**Maule.** 1947 Convenio: three portions of Laguna del Maule,
irrigation deficit supply, ENDESA quota 250 hm3/yr (350 hm3
accumulable), Invernada economías → 1952 the JVRM is recognised
(108 506 shares) → 1983 Res. DGA 105: Colbún–Machicura right with
the monthly downstream-rights table (60–200 m3/s) → 2013 DGA fixes
the Armerillo availability method → 2014 JVRM–ENDESA framework →
2015 flexibilización (Invernada substitution, factor 0.82) →
2016 ended by Res. DGOP 2769 → 2016-17 bilateral optimisation
agreements of Colbún / Pehuenche with the Melado, Maule and Maule Sur
canals (savings stored in Colbún / Melado / Machicura, caps 16–40
hm3, −2 %, return ≤ 10 % of the right, expiry at season end) →
2020-21 Enel water stored in Colbún for irrigation (36 hm3) and the
Colbún minimum-level trajectory to 422.3 m by 1 Oct → 2020-25
"ahorro y devolución" JVRM–Pehuenche–Colbún (230 hm3 stored on
30 Nov 2024) → 2021 Supreme Court: economías only in the upper
portion → 2024-25 DOH–Enel operating agreement for the upper portion
→ 2025-35 renewal of ahorro y devolución (245 hm3 stored on
31 Dec 2025) → January 2026 new DGA capacity curve of Laguna del
Maule; Mesa Técnica DOH–Enel–JVRM on a new operating model, with the
DOH projection (≈ 250 hm3/yr sustainable) → 2026-27 Colbún asks the
CEN for conveyance losses, the level trajectory plus savings and a
25 m3/s summer cap on Laguna del Maule releases.

**Laja.** 1958 Convenio: first irrigators 90 m3/s at Tucapel,
47 m3/s seepage, 500 hm3 cushion, economías → 2015-16 yearly
agreement: fixed 700 hm3 (300 / 300 / 100) plus a variable quota
indexed to the year-on-year lake recovery → 2016-17 (97 % exceedance
year): fixed 680 hm3 (610 irrigation incl. Saltos del Laja 10 hm3,
70 generation), emergency 20 + 5 hm3 → 2017 Acuerdo:
cushions on the 30 November volume, 600 hm3 + 40 % / 5 % rules,
Saltos del Laja minimum, economías abolished → 2019 CEN implements
it in PLP (`genpdlajam.f`).

## Gaps found

Each real gap has an issue.

1. Maule: Invernada economías (1947 art. 8) are not modelled; when
   added they must be usable only in the upper portion (Supreme
   Court 2021). PLP: `genpdmaule.f` `FijaMaule`,
   `EconInvernUsoEnReserva`.
2. Maule: art. 9 spill castigo must reduce the economías; PLP
   subtracts the spill from the compensation volume instead.  Not
   modelled in either form (not an LP row; PLP's lagged debit is a
   known difference of the `plp` model): irrigation guide §10.6.
3. Maule: art. 5d winter supplementary quota (<= 50 hm3) missing in
   PLP and gtopt.
4. Laja: Saltos del Laja 7 m3/s minimum under a scarcity decree
   (2017) missing in PLP and gtopt.
5. Tests: no isolated test of the IQA105 availability row, of the
   1947 art. 2 seasonal curve, or of the absence of economy rights
   in the 2017 Laja regime.
6. Docs: `maule.tampl` calls Res. 105 an ecological flow; it is a
   downstream-rights table.
7. Corpus: the DOH–ENDESA Los Cóndores protocols (2013-10-17,
   2014-02-28) are referenced but not available.
8. Ahorro 2020-25 parameters (230 hm3, 0.98 on the total) should stay
   reachable in the savings model (comment there).
9. Maule: zone thresholds and volume data after the 2026 DGA
   capacity curve of Laguna del Maule (JVRM memoria 2025-26: upper
   boundary at 670 hm3 vs 630 in PLP).
10. Maule: conveyance losses on the irrigation deliveries (Colbún
    GO 197/2026; PLP 2026-10 percentages not read by the code).
11. Maule: Colbún monthly minimum-level trajectory raised by the
    stored savings (Colbún letters 2020, 2026); PLP and gtopt have a
    single cota-425 threshold.
12. Savings construct (the savings model) must cover the 2016-17 variants: storage
    in Melado / Machicura, seasonal weights, configurable return
    window (to 30 April) and forfeiture to the generator (comment on
    the savings model).

[r1947]: 1947_convenio_laguna_maule.md
[r1983]: 1983_res_dga_105.md
[r2013]: 2013_ord_dga_681_armerillo.md
[r2014]: 2014_acuerdo_jvrm_endesa.md
[r2015]: 2015_flexibilizacion_maule.md
[r2016]: 2016_res_dgop_2769_termino.md
[r2020]: 2020_ahorro_devolucion_2020_2025.md
[r2021]: 2021_cs_rol_13920_2019.md
[r1952]: 1952_ds_mop_2066_2649_jvrm.md
[r2013m]: 2013_jvrm_manual_laguna_maule.md
[r2016pm]: 2016_pehuenche_canal_melado.md
[r2016cm]: 2016_colbun_canal_maule.md
[r2016cme]: 2016_colbun_canal_melado.md
[r2017sb]: 2017_maule_sur_sector_b.md
[r2026d]: 2026_doh_proyeccion_laguna_maule.md
[r2026m]: 2026_jvrm_memoria_2025_26.md
[rcartas]: cen_letters_2020_2026.md
[r2015l]: 2015_acuerdo_laja_2015_16.md
[r2016l]: 2016_acuerdo_laja_2016_17.md
[r2019]: 2019_cen_laja_plp.md
[r1958]: 1958_convenio_laja.md
[r2017]: 2017_acuerdo_lago_laja.md

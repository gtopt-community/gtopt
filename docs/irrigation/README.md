# Irrigation Agreements — Sources and Analysis

This tree holds the texts of the Chilean irrigation agreements (convenios
de riego) that gtopt models, and the analysis that maps their clauses to
the model.  The user guide is
[`../irrigation-agreements.md`](../irrigation-agreements.md); the
agreement templates that generate the model are
[`laja.md`](../../scripts/gtopt_expand/templates/laja.md) and
[`maule.md`](../../scripts/gtopt_expand/templates/maule.md).

| Directory | Content |
|-----------|---------|
| [`sources/`](sources/) | Agreement texts and other public acts (PDF) |
| [`analysis/`](analysis/) | Clause-to-model analyses, PLP comparison, research notes |

The corpus and its per-document analyses are tracked in the project's
issue tracker (label `track:irrigation`); per-document analyses
are added as `analysis/<YYYY>_<slug>.md`.

## Sources

All documents below are public acts or official documents: agreements
between the Dirección de Obras Hidráulicas (DOH-MOP), the generators and
the irrigators' associations, supreme decrees, DGA / DGOP resolutions, a
Supreme Court judgment, and documents that the Coordinador Eléctrico
Nacional (CEN), the Comisión Nacional de Riego (CNR), the DOH and the
Cámara de Diputados publish.  Some copies come from the website of the
Junta de Vigilancia del Río Maule (JVRM), which republishes them; the
JVRM's own documents are cited below, not redistributed.  The copies here are
unaltered downloads of the official URLs (retrieved 2026-11-29 unless
noted); the URL is the reference.

### Maule

| File | Title | Issuer | Date | Official URL |
|------|-------|--------|------|--------------|
| [`1947-09-02_Convenio_Laguna_del_Maule.pdf`](sources/1947-09-02_Convenio_Laguna_del_Maule.pdf) | Convenio Laguna del Maule (physical convenio) | Dirección de Riego / ENDESA (via CEN) | 1947-09-02 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/Convenio-Laguna-del-Maule-Convenio-Fisico.pdf) |
| [`1952-09-18_DS_MOP_2066_2649_JVRM.pdf`](sources/1952-09-18_DS_MOP_2066_2649_JVRM.pdf) | DS MOP N° 2066 and N° 2649 of 1952: recognition of the Junta de Vigilancia del Río Maule, canal roll (108 506 shares) | MOP (copy published by the JVRM) | 1952-09-18 | [jvriomaule.cl](https://jvriomaule.cl/wp-content/uploads/2025/02/decreto_supremo_mop_2066_y_2649_de_1952.pdf) |
| [`1983_Res_DGA_105.pdf`](sources/1983_Res_DGA_105.pdf) | Resolución DGA N° 105 | DGA (via CEN) | 1983 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/Resolucion-D.G.A-N%C2%B0-105.pdf) |
| [`2013-06-28_Ord_DGA_Maule_681_Caudal_Armerillo.pdf`](sources/2013-06-28_Ord_DGA_Maule_681_Caudal_Armerillo.pdf) | Ord. DGA Maule N° 681: reconstituted Maule flow at Armerillo, daily means without moving average (from 2013-05-01) | DGA Región del Maule (copy published by the JVRM) | 2013-06-28 | [jvriomaule.cl](https://jvriomaule.cl/wp-content/uploads/2025/02/ordinario_dga_n681_de_2013.pdf) |
| [`2014-02-28_Acuerdo_JVRM_Endesa_Optimizacion_Cuenca_Maule.pdf`](sources/2014-02-28_Acuerdo_JVRM_Endesa_Optimizacion_Cuenca_Maule.pdf) | Acuerdo para la optimización del uso de las aguas de la cuenca del río Maule (CH Los Cóndores) | JVRM / ENDESA (published by the JVRM) | 2014-02-28 | [jvriomaule.cl](https://jvriomaule.cl/wp-content/uploads/2025/02/acuerdo_jvrm_endesa_2014.pdf) |
| [`2015-12-29_Flexibilizacion_Convenio_Laguna_Maule.pdf`](sources/2015-12-29_Flexibilizacion_Convenio_Laguna_Maule.pdf) | Flexibilización Convenio Laguna del Maule | DOH / Endesa (via CEN) | 2015-12-29 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2015-12-29-Flexibilizacion-Convenio-de-la-Laguna-del-Maule.pdf) |
| [`2016-08-04_Res_Exta_DGOP_2769.pdf`](sources/2016-08-04_Res_Exta_DGOP_2769.pdf) | Término Convenio de Operación, Res. Exta. DGOP N° 2769 | DGOP-MOP (via CEN) | 2016-08-04 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-08-04-Termino-de-convenio-de-Operacion-Res.-Exta.-DGOP-N%C2%B0-2769.pdf) |
| [`2016-09-15_Acuerdo_Pehuenche_Canal_Melado.pdf`](sources/2016-09-15_Acuerdo_Pehuenche_Canal_Melado.pdf) | Acuerdo optimización distribución de aguas Pehuenche – Canal Melado | Pehuenche / Asoc. Canal Melado (via CEN) | 2016-09-15 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-09-15-Acuerdo-para-la-optimizacion-de-la-distribucion-de-aguas-Pehuenche-y-Canal-El-Melado.pdf) |
| [`2016-09-23_Convenio_Colbun_Canal_Maule.pdf`](sources/2016-09-23_Convenio_Colbun_Canal_Maule.pdf) | Convenio optimización uso del agua Colbún – Asoc. Canal Maule | Colbún / Asoc. Canal Maule (via CEN) | 2016-09-23 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-09-23-Convenio-Optimizacion-uso-del-agua-Colbun-y-Asoc.-Canal-Maule.pdf) |
| [`2016-09-28_Convenio_Colbun_Canal_Melado.pdf`](sources/2016-09-28_Convenio_Colbun_Canal_Melado.pdf) | Convenio optimización uso del agua Colbún – Asoc. Canal Melado | Colbún / Asoc. Canal Melado (via CEN) | 2016-09-28 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-09-28-Convenio-Optimizacion-uso-del-agua-Colbun-y-Asoc.-Canal-Melado.pdf) |
| [`2016-10-24_Addendum1_Colbun_Canal_Melado.pdf`](sources/2016-10-24_Addendum1_Colbun_Canal_Melado.pdf) | Addendum N° 1, Convenio Colbún – Canal Melado | Colbún / Asoc. Canal Melado (via CEN) | 2016-10-24 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-10-24-Convenio-Optimizacion-uso-del-agua-Colbun-y-Asoc.-Canal-Melado-Addendum-N%C2%B0-1.pdf) |
| [`2016-12-29_Addendum1_Colbun_Canal_Maule.pdf`](sources/2016-12-29_Addendum1_Colbun_Canal_Maule.pdf) | Addendum N° 1, Convenio Colbún – Canal Maule | Colbún / Asoc. Canal Maule (via CEN) | 2016-12-29 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-12-29-Addendum-N%C2%B0-1-al-Convenio-Optimizacion-del-Uso-de-agua-con-Asociacion-Canal-Maule.pdf) |
| [`2017-09-14_Convenio_Maule_Sur_Sector_B.pdf`](sources/2017-09-14_Convenio_Maule_Sur_Sector_B.pdf) | Convenio optimización y uso eficiente de recursos hídricos, Maule Sur Sector B | (via CEN) | 2017-09-14 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/14-09-2017-Convenio-de-optimizacion-y-uso-eficiente-de-recursos-hidricos-Maule-Sur-Sector-B.pdf) |
| [`2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf`](sources/2020-10-13_Acuerdo_Ahorro_Devolucion_2020-2025.pdf) | Acuerdo de Ahorro y Devolución 2020-2025 (Anexo GM N° 195-2020) | JVRM / Pehuenche / Colbún (via CEN) | 2020-10-13 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2023/12/2020-10-22-Anexo_GM_N_195-2020_2020_10_13_Acuerdo_Ahorro_y_Devolucion_JVRM_-_Pehuenche_-_Colbun_2020-2025_firmado.pdf) |
| [`2021-03-15_CS_Rol_13920-2019_Fisco_con_Endesa_Economias_Art8.pdf`](sources/2021-03-15_CS_Rol_13920-2019_Fisco_con_Endesa_Economias_Art8.pdf) | Sentencia Corte Suprema Rol 13.920-2019, Fisco de Chile con ENDESA (art. 8 economías only in the upper portion) | Corte Suprema, Tercera Sala | 2021-03-15 | [juris.pjud.cl](https://juris.pjud.cl/busqueda/pagina_detalle_sentencia/?k=SndHOEtTZ252WGlDN3U0OG9WRlRvdz09) |
| [`2025-08-29_Acuerdo_Ahorro_Devolucion_JVRM_Pehuenche_Colbun_2025-2035.pdf`](sources/2025-08-29_Acuerdo_Ahorro_Devolucion_JVRM_Pehuenche_Colbun_2025-2035.pdf) | Acuerdo de Ahorro y Devolución 2025-2035 | JVRM / Pehuenche / Colbún (via CEN) | 2025-08-29 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2026/01/Convenio_Acuerdo_Ahorro_y_Devolucion_JVRM_-_Pehuenche_-_Colbun_2025-2035.pdf) |
| [`2025-12-29_Acuerdo_Operacion_Porcion_Superior_Laguna_Maule_2024-2025.pdf`](sources/2025-12-29_Acuerdo_Operacion_Porcion_Superior_Laguna_Maule_2024-2025.pdf) | Acuerdo de Operación Porción Superior Laguna del Maule 2024-2025 (approved by the JVRM; in force 2025-04-30 to 2026-03-31) | DOH-MOP / Enel Generación Chile (annex of CEN letter OP 030-26) | 2025-12-29 | [cartas.coordinador.cl](https://cartas.coordinador.cl/download_anexos/6998a6a93563574a3a13c218/0) |
| [`2026-02-05_DOH_Proyeccion_Volumen_Laguna_del_Maule.pdf`](sources/2026-02-05_DOH_Proyeccion_Volumen_Laguna_del_Maule.pdf) | Proyección de volumen embalse Laguna del Maule 2026-2035 (technical note) | DOH-MOP, Depto. Proyectos de Riego (published by the JVRM) | 2026-02-05 | [jvriomaule.cl](https://jvriomaule.cl/wp-content/uploads/2026/06/Proyeccin-de-Volumen-Embalse-Laguna-del-Maule.pdf) |
| [`2023-05-09_Acta_CEI14_Comision_Investigadora_Maule.pdf`](sources/2023-05-09_Acta_CEI14_Comision_Investigadora_Maule.pdf) | Acta, 4th session, Comisión Especial Investigadora on the 1947 ENDESA irrigation convenio (CEI 14) | Cámara de Diputados | 2023-05-09 | [camara.cl](https://camara.cl/verDoc.aspx?prmID=277624&prmTipo=DOCUMENTO_COMISION) |

### Laja

| File | Title | Issuer | Date | Official URL |
|------|-------|--------|------|--------------|
| [`1958_Convenio_Laja_Transcripcion.pdf`](sources/1958_Convenio_Laja_Transcripcion.pdf) | Convenio Lago Laja 1958 (transcription) | Dirección de Riego / ENDESA (via CEN) | 1958 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/CONVENIO-LAJA-1958-Transcripcion.pdf) |
| [`2015-12-09_Acuerdo_Operacion_Recuperacion_Lago_Laja.pdf`](sources/2015-12-09_Acuerdo_Operacion_Recuperacion_Lago_Laja.pdf) | Acuerdo de Operación y Recuperación del Lago Laja (season 2015-16) | MOP / Endesa / irrigators (via CEN) | 2015-12-09 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2015-12-09-Acuerdo-de-operacion-y-recuperacion-del-Lago-Laja.pdf) |
| [`2016-12-15_Acuerdo_Op_Lago_Laja_FV.pdf`](sources/2016-12-15_Acuerdo_Op_Lago_Laja_FV.pdf) | Acuerdo de Operación Lago Laja (final version 2016-12-15) | MOP / Enel / irrigators (via CEN) | 2016-12-15 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-12-27-Acuerdo_Op_Lago_Laja_FV_15-12-2016_RS.pdf) |
| [`2016-12-27_Acuerdo_Cuenca_Laja_Dic_2016.pdf`](sources/2016-12-27_Acuerdo_Cuenca_Laja_Dic_2016.pdf) | Acuerdo de la Cuenca del Laja (December 2016) | MOP / Enel / irrigators (via CEN) | 2016-12-27 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/2016-12-27-Acuerdo_de_la_Cuenca_Laja_Dic_2016.pdf) |
| [`2017-11_Acuerdo_Lago_Laja.pdf`](sources/2017-11_Acuerdo_Lago_Laja.pdf) | Acuerdo de Operación y Recuperación del Lago Laja | MOP / Enel Generación / irrigators (via CEN) | 2017-11 | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2018/12/Acuerdo_Lago_Laja_2017.pdf) |
| [`2019-08_Actualizacion_Convenio_Laja_PLP.pdf`](sources/2019-08_Actualizacion_Convenio_Laja_PLP.pdf) | Actualización Convenio del Lago Laja e Implementación en Modelo PLP (final report, Dec 2018) | Centro de Energía, U. de Chile, for the CEN | 2019-08-19 (published) | [coordinador.cl](https://www.coordinador.cl/wp-content/uploads/2019/08/Actualizaci%C3%B3n-Convenio-Laja-en-PLP.pdf) |

### General

| File | Title | Issuer | Date | Official URL |
|------|-------|--------|------|--------------|
| [`CNR_Centrales_Hidroelectricas_Obras_Riego.pdf`](sources/CNR_Centrales_Hidroelectricas_Obras_Riego.pdf) | Centrales hidroeléctricas asociadas a obras de riego | Comisión Nacional de Riego | — | [cnr.gob.cl](https://www.cnr.gob.cl/wp-content/uploads/2021/11/RGO5124-Centrales-Hidroele%CC%81ctricas-asociadas-a-obras-de-riego..pdf) |

### Cited, not redistributed

The Junta de Vigilancia del Río Maule is a private users' association,
not a public body; its own manuals and reports are not public acts and
are cited here only, read at its website:

- JVRM, *Manual Laguna del Maule, Convenio de 1947*, 2013.
  <https://jvriomaule.cl/wp-content/uploads/2025/02/manual_laguna_del_maule.pdf>
  (analysis: [`2013_jvrm_manual_laguna_maule.md`](analysis/2013_jvrm_manual_laguna_maule.md))
- JVRM, *Memoria Anual 2025-2026*, 2026-06-30.
  <https://jvriomaule.cl/wp-content/uploads/2026/10/MEMORIA-ANUAL-2025-2026.pdf>
  (analysis: [`2026_jvrm_memoria_2025_26.md`](analysis/2026_jvrm_memoria_2025_26.md))

CEN letters on the irrigation agreements are read at
<https://cartas.coordinador.cl> (analysis:
[`cen_letters_2020_2026.md`](analysis/cen_letters_2020_2026.md)).

Third-party academic works are copyrighted by their authors; they are
cited here and read at the official repository:

- P. F. Rojas Garrote, *Tradeoffs entre hidroelectricidad y riego en un
  sistema eléctrico hidrotérmico multi-cuenca*, M.Sc. thesis,
  Universidad de Chile, 2018.
  <https://repositorio.uchile.cl/handle/2250/165722>
- R. A. Valenzuela Viveros, *Modelo de Coordinación Hidrotérmica PLP:
  diseño de aplicaciones para futura implementación en Laboratorio de
  Simulación del Departamento de Ingeniería Eléctrica*, thesis,
  Universidad de La Frontera, 2018.
  <https://bibliotecadigital.ufro.cl/v2/files/original/21f5b30217264574f736a2c93517725b71f74b6a.pdf>

## How the sources map to the model

| Source | Model element |
|--------|---------------|
| 1958 Laja convenio, 2017 Acuerdo Lago Laja, 2019 CEN report (Tabla 1, annexes 13.2/13.3) | `laja.tson` / `laja.tampl`: 4-zone piecewise-linear VolumeRights (irrigation, electric, mixed, anticipated), FlowRight partition at the Laja outlet, economy accumulators |
| 1947 Maule convenio, 2015 flexibilización, DGOP 2769 | `maule.tson` / `maule.tampl`: 3-zone Laguna del Maule rights (reserva extraordinaria / ordinaria / normal), electric and irrigation VolumeRights |
| Res. DGA 105 (1983) | Melado ecological-flow FlowRight (fixed discharge, deficit priced) |
| 2016-2017 bilateral agreements, Ahorro y Devolución 2020-2025 / 2025-2035, Acuerdo Porción Superior 2024-2025 | Savings / return accounting on the Maule system (La Invernada economy, district shares); clause-level mapping in the per-document analyses |

The primitives are documented in
[`../irrigation-agreements.md`](../irrigation-agreements.md)
(FlowRight, VolumeRight, UserConstraint / PAMPL).

## Analysis

| File | Content |
|------|---------|
| [`analysis/README.md`](analysis/README.md) | Per-document corpus analyses: index, chronology, gaps |
| [`plp_parameters_2026-10.md`](analysis/plp_parameters_2026-10.md) | Agreement parameters in the CEN PLP runs of 2026-10 vs the texts |
| [`maule_agreement_research.md`](analysis/maule_agreement_research.md) | History and legal context of the Maule agreements |
| [`laja_agreement_research.md`](analysis/laja_agreement_research.md) | History and legal context of the Laja agreements |
| [`resolucion_105_and_updates.md`](analysis/resolucion_105_and_updates.md) | Res. DGA 105 (1983) and its later updates |
| [`academic_and_presentations.md`](analysis/academic_and_presentations.md) | Academic references and presentations |
| [`plp_implementation.md`](analysis/plp_implementation.md) | How PLP implements the Laja and Maule agreements |
| [`gtopt_vs_plp_comparison.md`](analysis/gtopt_vs_plp_comparison.md) | Clause-by-clause gtopt vs PLP comparison |
| [`lp_column_row_audit.md`](analysis/lp_column_row_audit.md) | PLP vs gtopt LP column / row audit |
| [`right_junctions_analysis.md`](analysis/right_junctions_analysis.md) | Right junctions, flow partitions and districts |
| [`seepage_and_colchones_analysis.md`](analysis/seepage_and_colchones_analysis.md) | Seepage curves and volume zones (colchones) |
| [`test_plan.md`](analysis/test_plan.md) | Bottom-up test ladder for the agreements |
| [`state_of_the_art/`](analysis/state_of_the_art/) | Literature survey: water rights in LP / SDDP hydrothermal planning |

The analyses are dated working notes; where they disagree with the code
or with the user guide, the code and the guide are authoritative.

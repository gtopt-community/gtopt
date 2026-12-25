# CEN reservoir elevation-volume (cota-volumen) reference

`cen_cota_volumen.json` holds the elevation-volume functions that CEN uses in
its monthly PLP input workbooks (IPLP), for the nine reservoirs of the PLP
model. It is reference data for the irrigation agreement templates in this
directory (Maule: LMAULE, CIPRESES, COLBUN; Laja: ELTORO) and for converting
cota rules (for example "Colbún cota 423/425") to volumes. No expander reads
it yet.

Units: cota in m.s.n.m., volume in hm³.

## Source

The IPLP workbooks call the CEN add-in `FUNCCDEC_CDEC.xla` (`Vol_COLBUN`,
`vol_eltoro`, `Vol_RAPEL`, `vol_cipreses`, `Vol_CANUTILLAR`, `Vol_LMAULE`,
`Vol_RALCO`, `Vol_PEHUENCHE`, `vol_pangue`), which is not public. The
functions were rebuilt from the values cached in 31 public monthly PLP cases,
2019-06 to 2026-11. Each case's URL on coordinador.cl is listed under
`sources` in the JSON. The points come from:

- `Centrales!S:V` → `W:Z`;
- `MantEMB` cotas → MantEMB volumes by etapa;
- `MantEMBh` → `plpminembh.dat`;
- `plpmaulen.dat`.

The reservoir capacities were cross-checked against the DGA bulletin of
2026-03-16.

## Forms

| Reservoir | Form | Range [m.s.n.m.] | max \|res\| [hm³] |
|---|---|---|---|
| COLBUN, RAPEL, RALCO | cubic | 397–437, 97–105, 692–725 | ≤ 0.0004 |
| PEHUENCHE, PANGUE, CIPRESES | quadratic | 640.8–648.6, 501–510, 1280.3–1318.6 | < 1e-5 |
| LMAULE | degree-5 polynomial | 2156.9–2180.9 | < 1e-5 |
| CANUTILLAR | piecewise linear, knots 220/230/240/243 | 222–243 | 5e-5 |
| ELTORO | piecewise linear, 1-m knots | 1312.1–1368 | 5e-5 |

How to evaluate:

- `polynomial`: `V = Σ coefficients[k] · (cota − h_ref_msnm)^k`.
- `piecewise_linear`: interpolate `table` linearly.

The same function fits every case month, so CEN has not changed a curve since
2019. Read the per-reservoir `notes` before use:

- ELTORO knots that have no observation within 1 m are interpolated.
- At the minimum cotas of LMAULE, CIPRESES and ELTORO the add-in returns 0 hm³
  (a clip).
- For LMAULE, CEN uses the curve from before the DOH 2022 survey.

The full point set (`puntos.csv`), the extraction scripts and a stdlib
evaluator are kept with the CEN source data (`cen/cota_volumen/`), outside
this repository.

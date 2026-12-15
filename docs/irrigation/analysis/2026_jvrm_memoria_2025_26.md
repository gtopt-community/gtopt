# 2026 — JVRM, Memoria Anual 2025-2026

Source: not redistributed (annual report of the Junta de Vigilancia
del Río Maule, a private users' association), read at
<https://jvriomaule.cl/wp-content/uploads/2026/10/MEMORIA-ANUAL-2025-2026.pdf>
(retrieved 2026-11-29).

## 1. Parties, validity, status

- Annual report of the JVRM, 2026-06-30. Not an agreement.
- Status: **context**; operational facts for season 2025-26.

## 2. Content relevant to the model

- The Ahorro y Devolución convenio JVRM–Colbún–Pehuenche operated
  2020/21–2024/25 and was renewed for ten seasons; 2025/26 is the
  first season of the 2025-35 agreement.
- Savings stored in Colbún by self-restriction from 1 Sep 2025
  reached **245 hm3** on 31 Dec 2025 (cap 250 hm3) and were used in
  February and March 2026.
- Laguna del Maule: 829 hm3 on 1 Dec 2025 (upper portion);
  extractions Dec 2025 – 18 Mar 2026: irrigation 174.2 hm3,
  generation 6.3 hm3; 670 hm3 on 31 Mar 2026, which the report says
  coincides with the **upper / intermediate boundary**.
- In early January 2026 the DGA adopted a **new capacity curve** of
  Laguna del Maule from an updated topo-bathymetry; the report gives
  the total as about 1 500 hm3 (1 420 hm3 in the 1998 manual).
- La Invernada (Enel, ≤ 160 hm3) must pass its inflow while the
  river is in deficit (1947 Art. 8), verified by a constant level.
- Mesa Técnica DOH–Enel–JVRM on a new operating model of the lake,
  from January 2026 (recharge estimated at 240–250 hm3/yr; see
  [2026_doh_proyeccion_laguna_maule.md](2026_doh_proyeccion_laguna_maule.md)).

## 3. Clause → gtopt model element → test

| Fact | gtopt element | Test |
|---|---|---|
| Savings in Colbún ≤ 250 hm3 | — | savings model |
| Upper / intermediate boundary at 670 hm3 | irrigation option `maule_zone_thresholds=curve2025` or `maule_upper_min_hm3=670` (opt-in; default: the PLP data) | `test_irrigation_model.py::TestMauleZoneThresholds`, `test_irrigation_model_e2e.py::TestZoneThresholds` |
| New DGA capacity curve | Laguna del Maule volume–level table (data) | MISSING (open gap) |
| Invernada pass-through in deficit | `maule.tampl` Invernada rows | `invernada_boundary` |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- `genpdmaule.f` `LeeMaule` reads the reserves in hm3 (extraordinary
  170, ordinary 460 in 2026-10), which puts the upper boundary at
  630 hm3; the JVRM report places it at 670 hm3 under the new curve.
  The 1947 portions are fixed volumes of the original design (and
  the 1998 manual ties them to elevations), so when the capacity
  curve changes, either the hm3 thresholds or the elevations must
  be re-derived. Neither PLP nor gtopt records which one is
  authoritative.

## 5. Gaps

1. Laguna del Maule zone thresholds after the 2026 DGA capacity
   curve: selectable (`maule_zone_thresholds = plp | design1947 |
   curve2025` and per-threshold overrides; threshold table in
   [irrigation-agreements.md §10.6](../../irrigation-agreements.md#106-agreement-text-vs-plp-difference-table-and-options)).
   The default stays on the PLP data: this report is the only source
   of 670 hm3 under the new curve.
2. The new volume–elevation table itself: still an open gap (not
   published).

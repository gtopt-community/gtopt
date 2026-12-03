# 2017 — Convenio Colbún–Asociación Canales Maule Sur, Sector B

Source:
[`2017-09-14_Convenio_Maule_Sur_Sector_B.pdf`](../sources/2017-09-14_Convenio_Maule_Sur_Sector_B.pdf)
— Colbún letter GMC 329/2017 to the CEN summarising the convenio of
2017-09-12 (the convenio itself is confidential between the parties;
only the summary is public).

## 1. Parties, validity, status

- Colbún S.A. and Sociedad Asociación Canales Maule Sur Ltda.
  (deliveries administered on the Sur 1 restitution canal, plus the
  Melozal canal).
- In force 2017-09-15 to 2018-03-31. Status: **expired**.

## 2. Obligations

- **Etapa 1** (15 Sep – 31 Dec 2017) savings; **Etapa 2** (1 Jan –
  31 Mar 2018) return; the switch date may move by mutual agreement.
- Savings may be stored in **Colbún or Machicura**, or generated at
  **San Ignacio** if it has spare capacity.
- VT = Σ daily (V_rights − V_consumed); rights = nominal
  10.48 m3/s (Association) + 6 m3/s (Melozal) = 16.48 m3/s,
  modulated by Res. DGA 105.
- No savings are counted while CEN economic dispatch prevents Colbún
  from using them; volumes saved during spills (Colbún, the ODT or
  anywhere on the Colbún–Machicura–San Ignacio chain) are deducted;
  rain days above 3 mm/day excluded; −2 % evaporation / seepage.
- VT-Neto capped at **40 hm3**; return ≤ 10 % of the right unless
  agreed; total ≤ Res. 105 curve; unreturned volume becomes Colbún's
  free water at the end.

## 3. Clause → gtopt model element → test

| Clause | gtopt element | Test |
|---|---|---|
| Rights 16.48 m3/s × Res. 105 | `retiro_*` district FlowRights (PLP `RieSur123SCDZ`, `RieMauleSur`) | `maule_agreement` |
| Savings in Colbún / Machicura, cap 40 hm3 | — | MISSING |
| "Not counted if dispatch prevents use" | — | n/a (not an LP rule) |
| Unreturned → Colbún free water | — | MISSING |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- No savings account in `genpdmaule.f`. Machicura and San Ignacio
  appear in PLP only as hydro plants of the Colbún chain.
- The "not counted under dispatch" clause is circular in a dispatch
  model (the savings depend on the dispatch that uses them); a
  planning model can only treat the saving as a decision bounded by
  the right.

## 5. Gaps

1. Same savings construct as the savings model, with two extra features: storage
   in Machicura as well as Colbún, and forfeiture of the unreturned
   balance to the generator (instead of plain expiry). Recorded on
   the savings model.

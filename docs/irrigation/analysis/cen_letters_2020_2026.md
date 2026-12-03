# CEN letters on the irrigation agreements, 2020-2026

Sources: CEN correspondence register <https://cartas.coordinador.cl>
(search by correlativo; retrieved 2026-11-29). Letters are cited, not
redistributed. The register reuses a correlativo for unrelated
letters (DE05973-24 also numbers a CEN reply to the SEC on supply
interruptions, not analysed here).

## 1. Letters, parties, status

| Correlativo | Date | From → to | Subject | Status |
|---|---|---|---|---|
| DE08039-20 | 2020-11-27 | Colbún (GM 212/2020) → CEN | Acuerdo operacional Laguna del Maule 2020-21 a favor de riego | expired |
| DE04236-24 | 2024-08-20 | CEN → hydro owners | Convenios de riego y acuerdos operativos (request) | standing request |
| DE05436-24, DE05437-24 | 2024-09-26 | Innergex, Aela → CEN | Answers to DE04236-24 | context |
| DE05973-24 | 2024-10-14 | Colbún (GO 183/2024) → CEN | Savings stored in Colbún, season 2024 | expired |
| DE08471-26 | 2026-10-07 | Colbún (GO 197/2026) → CEN | Measures for the 2026-27 irrigation season, Colbún | in force |

## 2. Obligations and facts

- **DE08039-20.** Under an operating agreement of 2020-05-14, Colbún
  stored **36 hm3** released by Enel from Laguna del Maule, to
  complement irrigation in Jan–Mar 2021. Colbún gives a
  minimum-level trajectory to reach **422.3 m a.s.l. by 1 Oct**
  (397.00 on 30 Jun, 408.39 on 31 Jul, 416.96 on 31 Aug, 423.50 on
  30 Sep, 424.00 on 31 Oct, 425.00 from 30 Nov to 31 Mar). Below
  422.3 m the restitutions to Canal Maule Norte ramal bajo depend
  only on the instantaneous river flow, which Pehuenche delivers.
- **DE04236-24.** The CEN asks all hydro owners for the irrigation
  convenios and operating agreements that limit the primary resource
  or the plants' operation, with a public version for its website
  (Res. Exta. 641/2016 Min. Energía art. 10). The two public answers
  (Innergex: Guayacán; Aela: Mampil, Peuchén, Licán) report no formal
  convenios, only informal ramping practice.
- **DE05973-24.** Under the 2020-25 Ahorro y Devolución agreement,
  the JVRM fixes the savings stored in Colbún for season 2024 at
  **230 hm3 on 30 Nov 2024**; Colbún asks the CEN to use it in
  planning, as with the volumes it reports by e-mail.
- **DE08471-26.** For season 2026-27 Colbún asks the CEN to model:
  1. the same Colbún **minimum-level trajectory** (397.00 m on
     30 Jun 2026 to 425.00 m from 30 Nov 2026 to 31 Mar 2027),
     **plus the level equivalent of the irrigators' savings**, which
     are for irrigation only (2025-35 agreement, numeral 6);
  2. **conveyance losses** on the PLP irrigation deliveries:
     RieSur123SCDZ 4.56 m3/s (Sur 1 3.50, San Clemente + Duao Zapata
     1.06), RieMauleSur 0, RieMaitenes 0.1, RieMolinosOtros 10.0
     m3/s; RieCMNB 2.0 m3/s only while it is fed from the Canalón;
     no estimate for RieCMNA and RieMelado;
  3. a **25 m3/s** cap on Laguna del Maule extractions in summer:
     above it the water spills past Los Cóndores, against the
     agreement's aim of avoiding spills upstream of the
     Maule–Pehuenche intake; the PLP of 2026-09-29 allowed more
     between 8 Jan and 28 Feb 2027;
  4. an updated single-line diagram of the Maule basin.

## 3. Clause → gtopt model element → test

| Item | gtopt element | Test |
|---|---|---|
| Savings stored in Colbún (36, 230 hm3) | — | savings model |
| Colbún min-level trajectory | Colbún `vmin` schedule (data) | MISSING (open gap) |
| + level of the savings | — | MISSING (open gap) |
| 422.3 m gate for CMNB deliveries | `maule_cota_425` (one threshold) | `maule_agreement` |
| Conveyance losses per district | — | MISSING (open gap) |
| Laguna del Maule ≤ 25 m3/s (summer) | topology: Los Cóndores capacity + spill path | n/a |

## 4. Delta against PLP (code: PLP CEN65 Fortran)

- Cota gate: `genpdmaule.f` `FijaMaule` opens the Colbún extraction
  only if `VolColbunPrev .GE. ParMaule%Vol425`, one volume for the
  whole year; the letters give a monthly trajectory, and the 2025
  text 422.3 m (the Maule deltas item 5 covers the threshold value only).
- Losses: the CEN65 code has no loss term on the irrigation
  deliveries (`GenPDMauleEtaA`, rows `IQRIHF`); the 2026-10 input
  file adds a per-district loss percentage (0 6.8 0.48 0 0 6.65 100)
  that the public code does not read
  ([plp_parameters_2026-10.md](plp_parameters_2026-10.md)). The
  letter gives m3/s, not %, so the 100 % on RieMolinosOtros is
  probably 10 m3/s converted against a nominal flow.
- 25 m3/s: 1947 Art. 4 caps only the generation extractions (25
  monthly, 30 daily); the request concerns irrigation releases.
  Neither model needs a new rule if Los Cóndores and its spill are in
  the topology; it is a data check.

## 5. Gaps

1. Conveyance losses on the Maule irrigation deliveries (fixed
   m3/s or percentage per district): an open gap.
2. Colbún minimum-level trajectory (monthly), raised by the level
   equivalent of the stored savings: an open gap (the savings themselves
   stay in the savings model).
3. The CEN's DE04236-24 request should produce public versions of
   any other convenios; none were found beyond the two answers above
   (search 2026-11-29).

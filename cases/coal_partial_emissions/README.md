# coal_partial_emissions — coal grade with a partial emission table

Hand-checked case for the per-pollutant emission factors of a coal burn:
the grade `low_s` declares only SO₂, the link's `fuel` (`coal_fuel`)
declares CO₂.  Each pollutant takes the grade's factor when the grade
lists it, else the link fuel's.  Every number is chosen for a hand
check.

## Data

- One 1-h block, 30 MW load (`lmin = lmax`).
- `coal_unit` (40 MW, VOM 2 \$/MWh) burns the yard's `low_s` coal
  (20 GJ/t, rail supply 40 \$/t) at 10 GJ/MWh = 0.5 t/MWh.
  Factors: SO₂ 0.02 t/t (grade), CO₂ 2.0 t/t (link fuel) → 1 tCO₂/MWh
  and 0.01 tSO₂/MWh.
- `gas_unit` (40 MW, 60 \$/MWh, no emissions).
- `co2_zone`: hard cap 20 t per stage, price 10 \$/t; `so2_zone`: price
  100 \$/t.

## Hand solution

Coal cost per MWh: 2 + 0.5 · 40 + 1 · 10 + 0.01 · 100 = 33 \$/MWh, gas
60 \$/MWh: coal first, up to the CO₂ cap of 20 t → `coal_unit` 20 MW,
`gas_unit` 10 MW.

- Coal unit: 20 · 2 = 40 (VOM) + 10 t · 40 = 400 (coal) + 20 tCO₂ · 10
  = 200 + 0.2 tSO₂ · 100 = 20 → 660.
- Gas unit: 10 · 60 = 600.
- Objective **1260**; emissions 20 tCO₂ and 0.2 tSO₂; the cap is worth
  60 − 33 = 27 \$/tCO₂; system price 60 \$/MWh.

Before the per-pollutant fix the grade's SO₂-only table replaced the
link fuel's, so the burn emitted no CO₂: the cap never bound and
`coal_unit` served 30 MW (objective 690).

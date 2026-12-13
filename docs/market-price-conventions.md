# Market price conventions

Markets differ in how they compute and publish the nodal marginal cost
(CMg, LMP) of a dispatch.  gtopt implements a few of these choices; a
**market preset** names the combination one market uses, so a case can
say "price like market X":

```bash
gtopt case.json --price-convention pjm        # or model_options.price_convention
run_gtopt case --market cl                    # + CMg reporting, final analyses
```

A preset only selects settings that already exist.  An explicit setting
always wins over the preset (`--pricing-mode`,
`model_options.pricing_mode`, run_gtopt `--cmg-level` / `--postproc`).
Conventions that gtopt does not implement are listed under
[Not supported](#not-supported); no preset pretends to cover them.

## What gtopt implements

| Dimension | Options | Where |
|---|---|---|
| Pricing of a MIP (unit commitment) | `fixed` (restricted / IP pricing, default), `relaxed` (LP relaxation, ~convex hull), `fast_start` (fast-start commitment relaxed to [0, 1]); fast-start = `Commitment.fast_start`, else min up and min down ≤ `fast_start_max_hours` (1 h) | `model_options.pricing_mode`, CLI `--pricing-mode` ([UC §11.1](unit-commitment.md#111-pricing-modes)); record in `pricing.csv` |
| Network | nodal prices (`use_kirchhoff`), or one system price (`use_single_bus`) | `model_options`; the single bus also changes the dispatch, so no preset uses it |
| Losses in the price | the bus dual includes the marginal losses of the loss model (`line_losses_mode`) | [line losses](formulation/mathematical-formulation.md) |
| Reported CMg | the bus balance dual `Bus/balance_dual` [USD/MWh], already divided by probability, discount and block duration; or the same price with the **marginal unit** that sets it (`gtopt_marginal_units`, recipe invariant: unit cost = bus dual) | output; run_gtopt `postproc/cmg*.parquet` |
| Negative prices | reported as they are; `gtopt_marginal_units --clamp-negative-lmp` floors them at 0 only on request (no market preset does) | [emissions](emissions.md#marginal-emissions-per-bus-and-hour) |
| Time aggregation | per block (case resolution) or the hour-weighted stage mean, expectation over scenarios | `gtopt_node_price cmg --level`, run_gtopt `--cmg-level` |
| Carbon adder | price + carbon price × marginal emission factor | `gtopt_marginal_units --carbon-price` |
| Uplift | make-whole + lost opportunity per pricing mode | `gtopt_pricing_uplift` |

## Presets

| Preset | `pricing_mode` | CMg reported as | run_gtopt analyses | Source |
|---|---|---|---|---|
| `default` | `fixed` (or the configured default) | bus dual | `cmg`, `emissions` | — |
| `cl` (`chile`) | `fixed` | bus dual **with the marginal unit** | + `marginal` | CNE, Norma Técnica de Coordinación y Operación, cap. 2 [1] |
| `pe` (`peru`) | `fixed` | bus dual (OPF of the real dispatch) | `cmg`, `emissions` | COES PR-07, Res. Osinergmin 244-2021-OS/CD [2] |
| `bo` (`bolivia`) | `fixed` | bus dual | `cmg`, `emissions` | DS 26094, Reglamento de Precios y Tarifas [3] |
| `pjm` | `fast_start` | bus dual | `cmg`, `emissions` | PJM fast-start pricing, live 1 Sept 2021 [4] |
| `nyiso` | `fast_start` | bus dual | `cmg`, `emissions` | NYISO fast-start pricing, effective 15 Dec 2020 (FERC ER20-659-001) [5] |
| `ercot` | `fixed` | bus dual | `cmg`, `emissions` | ERCOT Nodal Protocols §6 (SCED) [6] |

Why each mapping:

- **cl.**  Art. 2-3 defines the CMg of each bar as the cost of one more
  unit of energy, with rationing and transmission limits; Art. 2-5
  requires the operator to identify, for each calculation period, the
  unit(s) setting it; Art. 2-10 takes the dispatched unit in economic
  order with the highest variable cost; Art. 2-12 to 2-15 exclude units
  out of economic order, at technical minimum by instruction, at
  non-electric minimum levels or serving ancillary services.  A unit at
  its minimum does not set the price in the `fixed` pricing LP either
  (it sits at its bound); hence `fixed` plus the marginal-unit report.
- **pe.**  PR-07 computes the short-run marginal costs of the real
  dispatch at the transfer bars with an optimal power flow; units not
  synchronised, below their minimum or unable to move are held at fixed
  power (num. 8.1.2): restricted pricing, the bus dual of the OPF.
- **bo.**  The short-run marginal cost of energy per hour, the node
  price being the basic price times the node's marginal-loss factor:
  restricted pricing; gtopt's nodal duals carry the marginal losses of
  its loss model.
- **pjm / nyiso.**  Fast-start units' commitment costs set prices
  through a separate pricing run that relaxes their commitment, PJM
  with fast-start = start-up plus notification ≤ 1 h and minimum run
  ≤ 1 h: `fast_start` with the 1 h auto rule (set
  `Commitment.fast_start` per unit where the market list differs).
- **ercot.**  SCED is an LP over the units the market participants
  committed: restricted pricing.

## Not supported

Listed so no preset is mistaken for a full reproduction:

- **aemo** — regional reference prices with intra-regional marginal
  loss factors (gtopt prices every bus); no preset.
- **sem** — single-zone ex-ante market and imbalance pricing with
  flagging / tagging of non-marginal units; no preset.
- **LMP decomposition** into energy, congestion and loss components
  (PJM, NYISO, ERCOT, MISO publish it) — only the AC-OPF reports it
  ([AC-OPF](methods/ac-opf.md)), not the DC LP.
- **Reference bus / distributed slack** choice for the energy component.
- **Price caps, floors and scarcity adders** (ERCOT ORDC / reliability
  adders, AEMO market price cap and floor) — gtopt never clips a price.
- **PJM start-up cost amortisation** over the minimum run time, and
  fast-start rules on start-up / notification time (gtopt classifies by
  min up / down time).
- **Sub-block calculation periods** (CEN 15 min averaged by minutes,
  COES 30 min): gtopt reports per block.
- **Chilean penalty factors** (reference-bar price × factor) and the
  operator's exclusion lists: gtopt prices each bus directly.

[1] CNE, Norma Técnica de Coordinación y Operación del SEN, Cap. 2,
<https://www.cne.cl/wp-content/uploads/2021/08/NT-de-Coordinacion-y-Operacion-del-SEN.pdf>.
[2] Osinergmin, Res. 244-2021-OS/CD (PR-07 "Determinación de los Costos
Marginales de Corto Plazo"),
<https://busquedas.elperuano.pe/dispositivo/NL/2022719-1>.
[3] DS 26094, Reglamento de Precios y Tarifas (Bolivia),
<https://www.lexivox.org/norms/BO-RE-DS26094.html>.
[4] PJM Inside Lines, "Fast-Start Pricing Implemented Sept. 1",
<https://insidelines.pjm.com/?p=171736>; FERC order EL18-34 / ER19-2722.
[5] FERC, Order accepting NYISO fast-start effective date, ER20-659-001,
<https://nyisoviewer.etariff.biz/ViewerDocLibrary/FercOrders/20210129%20Ordr%20Accpt%20Fst%20Strt%20Eff%20Dte%20ER20-659-001_27000.pdf>.
[6] ERCOT Nodal Protocols,
<https://www.ercot.com/mktrules/nprotocols/current>.

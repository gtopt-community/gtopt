# Private-Investor Evaluation — the Chilean Market Model (`cl`)

How a generation or storage project in Chile's *Sistema Eléctrico
Nacional* (SEN) is actually paid, how `gtopt_private_eval --market cl`
reproduces it from a solved gtopt plan, and what the investment cases
give.  The generic method (pre-tax EBIT cash flow, other market models,
interface) is in
[private-investor-evaluation.md](private-investor-evaluation.md).

Data rule: regulator / operator values appear here only as a few cited
reference parameters with their source (link, not embed); nothing is
downloaded into the repository.  Values were checked on 2026-11-27
(supply contracts and tax: 2026-12-01); items marked *(unverified)*
come from secondary sources.

## 1. The revenue streams of a Chilean project

| Stream | Legal source | CEN process | Who pays → who receives | In `cl` |
|---|---|---|---|---|
| Energy | LGSE art. 72-3 | *balance de transferencias económicas* (monthly) [C9] | net position at the hourly *costo marginal* of the bus | `energy` = Σ CMg·(iny − ret)·h |
| Sufficiency capacity | DS 62/2006 + DS 42/2020 + DS 70/2023; NT de Transferencias de Potencia [C1–C4] | *cálculo de potencia de suficiencia* (preliminary, definitive), *balance de potencia* [C10] | retailers for their clients' peak demand → generators by definitive sufficiency | `sufficiency` |
| Ancillary services (SSCC) | LGSE art. 72-7; DS 113; DS 32/2025 [C11–C13] | *Informe de SSCC*, auctions, SSCC remuneration balance | providers paid at awarded / cost value; cost paid by withdrawals for final customers | `sscc` (assumption) or `reserves` (case duals) |
| Green tax | Ley 20.780 art. 8, Ley 21.210 [C14] | *balance de impuesto a las emisiones* | emitter pays the tax; compensation to units with cost + tax ≥ CMg, paid pro rata by withdrawals for final customers | `green_tax` (cost), CO2 sensitivity |
| Transmission | Ley 20.936 [C15] | *pagos de transmisión* | *cargo único* paid by final customers; transitional injection toll only for pre-2016 contracts | `transmission_injection` (0 for new projects); lines: regulated VATT |
| Overcosts, SSCC and green-tax compensation pro rata | DS 125/2017 as amended by DS 32/2025 [C13] | inside the transfer balance | paid by withdrawals that supply final customers → units dispatched out of merit | `withdrawal_charges` on the PPA share |
| Unavailability compensations | LGSE art. 72-20 | *compensaciones por indisponibilidad* | owner of the failed installation reimburses (ENS × 15 × tariff; cap 5 % of revenue) | not modelled (event-driven) |
| CEN budget | LGSE art. 212-11/13 | *cargo por servicio público* | final customers only (REX 722/2025: 0.855 CLP/kWh) [C16] | not a generator cost |
| CEN payment guarantee | DS 125 art. 156–162 as replaced by DS 32/2025; NT de Coordinación y Operación art. 3-64…3-69 [C31, C32] | annual *cálculo de garantías* [C33] | companies with contracts (withdrawals for final customers) post ≥ 3 months of their balance deficit | `cen_payment_guarantee` = amount × fee |
| Supply-contract bonds | bases of the *licitaciones de suministro* [C35] | — | the bidder / supplier posts *seriedad* and *fiel cumplimiento* bonds | `supply_contract_bond` on the PPA share |
| Supply contracts (PPA / *licitación*) | LGSE; bases of the *licitaciones* [C35, C46] | contract billing + *balance de transferencias* [C9] | customer pays the contract price for its withdrawals; the supplier buys them at CMg in the balance | `contract_energy`, `contract_withdrawals_cmg`, `contract_capacity*` (§1.8; off by default) |
| Insurance, warranties | private | — | owner | `insurance`, `warranty` (generic §1.2) |

A **new merchant generator or battery** therefore receives energy at
CMg, sufficiency and SSCC, pays its own green tax when above the
threshold, and pays no transmission toll and no final-customer charge;
the pro-rata charges apply only to the volume it withdraws to supply
final customers under a PPA (`ppa_withdrawal_share`).  Battery charging
for arbitrage carries none of the final-customer charges (DS 125 art.
93 as amended by DS 32/2025: only withdrawals *to sell to distributors
or free customers* carry them — our reading; no explicit exemption text
was found).

### 1.1 Energy at costo marginal

The CEN values each company's hourly injections and withdrawals at the
bus marginal cost; the net position settles monthly in the *balance de
transferencias económicas* [C9].  Storage injections and withdrawals
also settle at CMg (DS 125 art. 100).  In gtopt the bus balance dual is
the CMg, so

$$R_{\text{energy}} = \sum_t \mathrm{CMg}_{b,t}\ (\mathrm{iny}_t - \mathrm{ret}_t)\ h_t .$$

Units dispatched out of merit (minimum technical, security) receive
their uncovered cost $(c - \mathrm{CMg})\cdot E$ (*sobrecostos*); gtopt's
LP has no out-of-merit dispatch, so this stream is 0 here.

**No scarcity rent.**  The CMg is the variable cost of the most
expensive unit dispatched; Chile pays capacity through the sufficiency
payment, not through the energy price, and expansion studies plan with
enough capacity that no scenario has unserved energy (the failure cost
— the CNE *costo de falla*, the VOLL of Chilean studies — then only
prices hypothetical deficits).  A least-cost LP still prices its peak
blocks above the peaker's cost (peak-load pricing: the rent equals the
peaker's annuity) even without unserved energy.  `cl` therefore caps
the price at the highest generator cost of the case (`scarcity_cap:
"case"`, or a number) and reports the removed rent as
`scarcity_excluded`; a case with unserved energy is flagged in the
report.  `scarcity_cap: "dispatched"` caps each period at the cost of
the most expensive unit *running* in it (× 1 + `scarcity_cap_margin`
for nodal loss factors) — on a large case the highest cost of any unit
(an emergency diesel that never runs) caps nothing.  The failure cost of the Chile cases is the CNE *costo de falla
de larga duración* of the SEN, 0–5 % depth: **795.11 US\$/MWh**
(short-duration: 13.73 US\$/kWh) [C36].

**Declared variable cost.**  The CMg is set by the variable costs that
the generators **declare** to the CEN (fuel and non-fuel components),
not by market fuel prices.  `cl` therefore takes each thermal unit's
variable cost as its declared cost.  In the demo cases the case's
`gcost` stands in for that declared cost.  Because the declared cost
sets the price, fuel is not a separate low-risk stream: with
`finance.stream_rates`, `cl` nets fuel, VOM and green tax with the
energy revenue, so the risky stream is the margin
(CMg − declared cost) × dispatch.  Fixed O&M (2 % of capex), insurance
and warranty are discounted with the capital, at the project WACC.  See
[private investor evaluation §2.3](private-investor-evaluation.md#23-stream-specific-discount-rates).

**Part-load specific consumption.**  The declared CEN (consumo
específico) is one value per unit, operating configuration and fuel:
the CNE annex *Determinación de Consumos Específicos* measures at least
7 load points (art. 27a) but the Coordinador then establishes one CEN
per operating mode (art. 25), and the CEN PCP PLEXOS bundles and the
PLP files carry only that scalar (`Heat Rate`, `CosVar`).  The measured
curves exist only as PDF test reports / CEN letters referenced by the
Infotécnica field 11.1.41; Infotécnica also lists, for steam units only,
operator datasheet values at potencia máxima and mínima (13.2.1, mixed
units and certification).  So the `cl` default is flat: a declared curve
(`pmax_segments` / `heat_rate_segments` with `Commitment.noload_fuel`)
is used — in the dispatch and in the cash variable cost at the
dispatched point — only when the case provides one; the CEN's split of
a plant into configurations (e.g. TG, TG+TV, duct firing "FA") is the
declared multi-level information available today.

**Projected declared costs.**  The declared cost is
$\mathrm{CV} = \mathrm{CEN}\cdot\mathrm{CC} + \mathrm{CVNC}$
(specific consumption × declared fuel cost + non-fuel variable cost).
It is re-declared whenever an input changes (NT de Costos Variables,
art. 2-52, 2-18) [C38], and the CEN publishes the fuel cost and the
CVNC of each unit separately (art. 2-5) [C38], [C39].  Over the project
life `cl` uses **only** declared base × the IEA WEO 2026 fuel-price
index (STEPS by default), applied to the fuel component CEN·CC.  It
never uses heat rate × an estimated market fuel price, and it raises an
error when a fuel-burning project has no declared cost (or case cost),
or has an estimate instead.  When the declared cost is not split, the
index applies to the whole cost and the report flags it.  The CNE uses
the same method for its short-term node price: CEN-declared costs ×
fuel modulation factors, 2026 = 1, for coal, LNG and Brent [C40].  Its
factors can be passed as a user index for a cross-check.  The CMg of the
solved case is scaled in hours set by a fuel-burning unit; this is an
approximation, and the consistent option is to rerun gtopt with the
projected costs.  Method, table and results:
[private investor evaluation §1.5](private-investor-evaluation.md#15-fuel-cost-trajectories).

### 1.2 Pago por potencia de suficiencia

**Regulation in force.**  DS 62/2006 (*Reglamento de transferencias de
potencia entre empresas generadoras*) with its amendments remains the
governing rule — the latest node-price decree, DS 4T/2026 (DO
24-Apr-2026), cites it "y sus modificaciones posteriores" [C5].  DS
42/2020 rewrote arts. 1–4 (preliminary balance paid in 12 monthly
instalments, definitive by end of March; *estado de reserva
estratégica*) [C2]; DS 70/2023 (DO 5-Jun-2024) implements the storage
law Ley 21.505 [C3].  The full "nuevo reglamento de potencia" (DS
3/2022) was withdrawn from Contraloría and never published [C17].

**Demand side.**  *Demanda de punta* = mean of the **52 highest hourly
loads** of the year (measured on withdrawals since 2022); a client's
*demanda de punta equivalente* uses its 52 highest readings in the
*período de control de punta* — **18:00–22:00, April–September,
working days** (DS 4T/2026 §3.3); DS 70 makes the CNE review that
period at least every 4 years (first study Sept-2026, LOLP based)
[C4, C5, C18].

**Supply side.**  Each unit's *potencia inicial* (Pini) → *potencia de
suficiencia preliminar* (forced-outage rate, 5-year window) →
*definitiva*; sufficiency is defined as 1 − LOLP at peak demand [C4]:

| Technology | Pini (NT de Transferencias de Potencia, DS 70) |
|---|---|
| Thermal | Pmax × lowest annual fuel-availability factor of the last 5 years (+ backup fuel share) |
| Hydro | mean of the 2 driest hydrological years; regulating energy at the top of the load-duration curve |
| Wind, solar PV | Pmax × min(lowest annual capacity factor of the last 5 years, mean CF in the 52 peak hours) |
| Storage (permanent, DS 70 art. 37) | system peak − peak of the net load after a daily peak-shaving optimisation, both on the 52 peak hours |
| Storage (transitory, 10 years from 1-Jul-2024) | Pmax × % by duration: <1 h 0, 1 h 36 %, 2 h 65 %, 3 h 85 %, 4 h 98 %, ≥5 h 100 % (linear in between) |

**The pie.**  The definitive sufficiency of all units is scaled to the
peak demand, so the money is *peak demand × capacity price*,
distributed in proportion to sufficiency:

$$
P^{\text{suf}}_{\text{def},i} = P^{\text{suf}}_{\text{pre},i}\cdot
\frac{D_{\text{punta}}}{\sum_j P^{\text{suf}}_{\text{pre},j}}, \qquad
R_{\text{suf},i} = P^{\text{suf}}_{\text{def},i}\cdot P_{\text{nudo,pot}}
\cdot 12 .
$$

Retailers pay for their clients' peak demand at the node's
*precio de nudo de corto plazo de la potencia* (basic price × power
loss factors) [C5, C10].  *(The exact DS 62 article of the pro-rating
could not be opened in the consolidated text.)*

**The price: the peak unit.**  The *precio básico de la potencia* is the
monthly annuity of the development cost of the **peak unit** — an
open-cycle gas turbine, 70 MW at Nogales 220 kV in the latest study
[C6]:

$$
P_{\text{bpot}} = \bigl[(C_{TG}\ FRC_{TG} + C_{SE}\ FRC_{SE} + C_{LT}\ FRC_{LT})\ CF +
C_{\text{fijo}}\bigr]\ (1 + MRT)\ (1 + FP)
$$

| Parameter (CNE RE 803/2025, base Jan-2024) | Value |
|---|---|
| Turbine $C_{TG}$ / substation $C_{SE}$ / line $C_{LT}$ | 649.06 / 78.52 / 14.08 US\$/kW |
| Lives at the legal 10 % rate (LGSE art. 165) | 25 / 41 / 48 years |
| $FRC$ (monthly CRF) | 0.008785 / 0.008138 / 0.008057 |
| Financial cost factor $CF$ | 1.048809 |
| Fixed cost $C_{\text{fijo}}$ | 1.171 US\$/kW-month |
| Theoretical reserve margin $MRT$ | 10 % |
| Loss factor $FP$ | 0.44 % (Centro-Norte) |
| **Result** | **8.77 US\$/kW-month** |

`gtopt_private_eval` reproduces the 8.77 (`capacity_price_mode:
peak_unit`; the $FRC$ are $\mathrm{CRF}$ at the monthly equivalent of
10 % over the life in months).  The default price is the latest
*Informe Técnico Definitivo* of the short-term node price (jul-2026):
**9,231.51 CLP/kW-month at 897.64 CLP/USD = 10.28 US\$/kW-month =
123.4 US\$/kW-yr** [C7].  Node prices of DS 4T/2026: 8,360–8,930
CLP/kW-month [C5].

**In `cl`.**  $`P^{\text{suf}}_{\text{pre}}`$ = new MW × factor
(`sufficiency_factors` per technology; storage: the DS 70 transitory
table by duration × `storage_availability`); the pie factor
$`k = D_{\text{punta}}/\sum P^{\text{suf}}_{\text{pre}}`$ is computed **from the
solved case** (`prorate: case`: peak of served + unserved load over all
units of the case, existing and new) and capped at 1 (`prorate_cap`;
the unit is not paid above its preliminary sufficiency — an
assumption), or given (`prorate: 0.8`), or off (`none`).  The default
factors are the CEN 2025 definitive calculation per technology
(capacity-weighted *Pini*/Pmax × median *Psuf pre*/*Pini*) [C41]:
coal 0.78, CCGT 0.76, OCGT 0.82, diesel 0.92, hydro 0.60, wind 0.24,
PV 0.26, other thermal 0.80.  PV and wind are **not** ~0: their
initial capacity is min(lowest annual plant factor of the last 5
years, mean plant factor in the 52 highest hours of the *annual* load
curve) [C10, C41] — the evening *período de control de punta* bills
the clients, not the generators' sufficiency.

**From the case (`sufficiency_method: case`).**  On a real case (many
units, several hydrologies, monthly stages) the factors and the peak
come from the solved case instead of the tables:

* *demanda de punta* = mean load of the **52 highest hours of the
  year** (`peak_hours: 52`; `peak_window: {}` = whole year, the CEN
  rule [C41]), per scenario, probability-weighted; each chronological
  hour of `simulation.block_hour_map` takes its block's load (no map:
  the highest-load blocks, by duration).  `peak_window` can restrict
  the hours, e.g. to the clients' control period (`months: [4..9]`,
  `hours: [19..22]`, `working_days: true`);
* hydro (`hydro_technologies`): mean output in those hours in the
  `dry_hydrologies` (2) scenarios with the least hydro energy — the
  case's scenarios play the hydrologies of the NT (*"the 2 driest
  years"*);
* PV and wind (`profile_technologies`): min(lowest annual capacity
  factor over the scenarios, mean capacity factor in the peak hours),
  from the availability profile (the dispatch when there is none).
  A case whose blocks cannot resolve the peak hours — all of them fall
  in fewer than `min_peak_blocks` (3) distinct blocks, as with
  load-duration blocks, where the 52 hours are one evening block —
  uses the annual factor alone (`renewable_peak_rule: auto`; `min`
  forces the CEN rule, `annual` the annual factor); `details` report
  `peak_blocks` and `peak_resolved`;
* thermal: the table; storage: the DS 70 table;
* every unit enters the pie with the MW it has in service,
  time-weighted over the horizon (`pmax` schedule ∧ `capacity`; a unit
  in service half the year counts half, as the CEN sub-periods do);
  every battery of the case is in the pie, existing or built (an
  inline or file `pmax_discharge` schedule sets its entry); unbuilt
  candidates are not;
  `sufficiency_exclude` (fnmatch) drops duplicated fuel modes of one
  plant (PLP `*_DIE` units);
  `unit_sufficiency_factors` ({fnmatch: factor}) gives named units
  their own factor (e.g. the plant's CEN value), in both methods.

The technology of a unit is the project mapping, else the element's
`type` field (`technology_types`: `solar` → `solar_pv`, `hydro_ror` →
`hydro`, …, as `plp2gtopt` writes it), else name hints (`_FV`, `_EO`,
…).  The report's `details` give per project the factor, the
preliminary and definitive MW, the pie factor and the peak demand.

Caveats: the storage factor is the 10-year transitory rule (to 2034);
the permanent peak-shaving method gives less to long fleets of
batteries.  A representative year repeated over the life ignores the
fall of the factor as storage saturates the peak.

### 1.3 Ancillary services (SSCC)

Since Ley 20.936 the CEN procures SSCC through auctions when there is
competition and direct instruction otherwise; for 2026 CPF−, CSF± and
CTF± are auctioned (co-optimised with energy), CPF+ moves to auctions,
voltage control stays instructed [C11, C12].  Awards are paid at the
offer (wear cost, capped by CNE maximum values RE 668/2025);
instructed service at opportunity + wear cost.  Mean filtered bids
(CEN UMC 2025a): CPF− 1.1, CSF+ / CTF+ 2.9, CSF− 2.6, CTF− 1.9
US\$/MW-h of reserve [C19].  Side payments (opportunity cost,
re-dispatch) are ≈ 79 % of the frequency-control cost, and the total
SSCC cost ≈ 3.70 US\$/MWh of energy (Oct-2024–Oct-2025, *via press*)
[C11].

**In `cl`.**  If the gtopt case co-optimises reserves
(`reserve_zone_array` / `reserve_provision_array`), the revenue is
Σ h·Σ_z (|μ_up,z|·up + |μ_dn,z|·dn) at the zone requirement duals,
with `up` / `dn` the provisions the LP dispatched
(`ReserveProvision/uprovision_sol`, `dprovision_sol`), never the
nameplate or `urmax`.  For gas units fed from an `LngTerminal` with
`reserve_sustain_hours`, those provisions are already gas-backed: up
reserve needs gas in the tank for the sustain hours (and send-out
headroom), down reserve needs the unit to be generating
(r_dn ≤ P − Pmin), so an empty tank earns no SSCC.  A battery can also
offer down reserve by charging (room below `emax`).
Otherwise an assumption: new MW × `share` × `price` × 8760 — default
BESS 20 %, OCGT / CCGT / hydro 10 %, at 2.9 US\$/MW-h (CSF+ mean bid).
This is small (0.4 M\$/yr for the 84-MW battery); the market
(≈ 50 % of CSF from batteries in Sep-2026, *unverified*) is shallow.

### 1.4 Green tax and CO2

*Impuesto verde*: 5 US\$/tCO2 (Ley 20.780 art. 8) on facilities
emitting ≥ 25,000 tCO2/yr or ≥ 100 t PM/yr (Ley 21.210, from 2023)
[C14].  The tax is **not in the marginal cost**: units whose cost
including the tax is at or above the CMg receive a compensation
max(0, cost + tax − mean CMg) × energy, paid pro rata by the withdrawals
for final customers; 2025: 704.7 million CLP, 0.79 % of the sector's
tax [C20].  A 2024 surcharge to 10 US\$/t was rejected by the Senate
(Jun-2025) [C21].

**In `cl`.**  `green_tax` = own t/yr × 5 US\$/t when own emissions
exceed 25 kt/yr.  The CO2 arbitrage (generic §1.3) is *not* a cash
stream in Chile today (the tax is outside the CMg) and is reported as a
sensitivity at 0 / 5 / 25 / 50 / 100 US\$/t passed through to the
price (the green tax cost is then dropped to avoid double counting).

### 1.5 Transmission

The *cargo único* (national, zonal, dedicated used by regulated users,
SSCC infrastructure) is paid by final customers — REX 312/2026,
national segment 4.119 CLP/kWh [C15b].  Generators keep a transitional
injection toll only for supply contracts signed before Ley 20.936,
scaled by the law's yearly factor (2026 50.93 %, 2030 33.80 %, 2034 0)
[C15]; new injections are exempt (letter C), so the default is 0
(`injection_toll_usd_mwh` with the factor table for old contracts).
Dedicated lines used by a generator are bilateral contracts (not
modelled).

Transmission **lines** are regulated: VATT = AVI + COMA (+ AEIR), AVI
the annuity of the investment value at the art. 118 rate — **7.00 %
after tax for 2024–2027** (CAPM 5.93 % below the 7 % floor) [C8].  With
the AEIR returning the income tax, a line earns pre-tax about
$7\ \%/(1-0.27) = 9.59\ \%$; `cl` uses that (`regulated_tax_gross_up`).

### 1.6 Guarantees

**CEN payment guarantee (*garantías para participar en el Mercado de
Corto Plazo*).**  To protect the payment chain of the monthly balances,
the CEN requires a guarantee from every company that takes part in the
short-term market with contracts.  DS 32/2025 (DO 17-Jun-2026) replaced
DS 125 art. 156–157 [C31]: companies must "caucionar, al menos, tres
meses de facturación de los balances de transferencias de energía y
potencia".  The amount (art. 157) is the sum of

1. the 3 months of largest coincident deficit between the company's
   generation valued at CMg at its injection bus and its expected
   withdrawals for its supply contracts (incl. physical purchase
   contracts between generators), and
2. the 3 months of largest deficit between its definitive sufficiency
   valued at the short-term node price and its expected peak
   withdrawals for those contracts,

in the hydrology (wet / mean / dry; NT: 20 / 50 / 90 % exceedance) with
the largest deficit for the company.  So **the driver is the balance,
not the MW**: MWh and MW of the company's *net short position* (contract
withdrawals − own generation, valued at CMg / node price); a merchant
plant or a battery doing arbitrage, with no withdrawals for final
customers, posts nothing; a supplier short of its own generation posts
in proportion to the deficit.

* Instruments (art. 156): demand deposit certificates, *boletas
  bancarias de garantía a la vista*, deposits < 360 days, or a standby
  letter of credit from a bank rated A or better; the NT asks for an
  irrevocable first-demand instrument issued in Chile, in CLP, by an
  institution supervised by the CMF [C32].
* Timing (NT art. 3-67): data from companies by 1 Aug; preliminary
  calculation 1 Sep; definitive 1 Oct; guarantees delivered by 30 Nov,
  valid for the next year.  Updated (art. 159) on relevant changes —
  failures, maintenance, topology, new contracts (before supply starts).
* Non-compliance: the CEN executes the guarantee; an unpaid balance
  remains owed (art. 160); a company whose guarantee was executed
  cannot keep participating and its free clients are disconnected once
  the guarantee is exhausted, regulated clients go to the art. 135
  quinquies procedure (art. 161–162); CEN internal procedure on the
  payment chain (definitive version 10-Jun-2026) [C33].
* Size: 52 of the 84 companies supplying final customers posted
  ≈ US\$700 million for 2023 (US\$481 million for 2022); the largest
  were Enel (CLP 267,511 million), Colbún and Engie — the companies
  with most contracts; a net-long generator (AES Andes) posted none
  [C37].  The per-company calculation is published yearly by the CEN
  [C33] (*Cálculo Anual Garantías*, preliminary / definitive versions;
  the files sit in SharePoint folders linked from that page and are not
  downloaded by the tool).  Because the amount depends on the contract
  position, a \$/MW-installed average is not a meaningful default; the
  per-company amounts serve only as a cross-check of the order of
  magnitude.

**In `cl`** (`cen_guarantee`): a baseload contract of
`ppa_withdrawal_share` × the project's yearly energy (or `contract_mw`
MW) at the project's bus; monthly energy deficit = Σ CMg·(q − net)·h /
12, capacity deficit = (q − definitive sufficiency) × node price; amount
= the `months` (3) largest monthly energy deficits⁺ of the scenario
(hydrology) with the largest total + `months` × capacity⁺, when the
case's stages are calendar months (`stage_array[].month`, or the
block-hour map; `cen_guarantee.monthly: auto`); otherwise (or with
`monthly: off`) `months` × `peak_month_factor` (1.0, an assumption) ×
(mean monthly energy deficit⁺ + capacity⁺); or a given `amount_usd`;
yearly cost = amount × `fee_pct`
(1 %/yr, an assumption: one Chilean bank sheet quotes an issuance fee
up to 1 %, min UF 3 [C34]).  Default share 0 → no guarantee.

**Supply-contract bonds** (CNE *Bases de Licitación de Suministro
2025/01*, RE 221/2025 [C35]): *seriedad de la oferta* UF 100 per GWh
offered (until the award) and *fiel cumplimiento* UF 600 per GWh of the
last contract year, held ≥ 51 months from the start of supply.  `cl`
charges the fee on the second for the PPA share (`supply_contract_bond`,
UF 600/GWh × 44 US\$/UF (assumption) × 1 %/yr for 51 months).

**Transmission and connection** (not modelled as a default cost):
transmission tenders ask for a bid bond of 2.5 % of the reference VI,
milestone bonds of 2 %, an execution bond of 8 % and an operation bond
of 3 % of the VI for 15 months after COD, plus civil-liability
insurance of 1 % of VI (Res. Ex. CNE 518/2017 bases; current bases may
differ); the draft DS 37 (Ley 21.721) asks generation / storage
projects proposing transmission works for a 5 % guarantee.  Use the
generic `guarantee_pct_capex` / `guarantee_fee_pct` lines for them.

### 1.7 Insurance

Operational insurance is a separate EBIT line (generic §1.2).  Chilean
references: the CNE peak-unit study counts insurance at **0.3 % of total
capex per year** inside the fixed cost [C6]; the zonal transmission
valuation study uses all-risk 0.175 % on substations, 0.26 % on
buildings, 0.14 % civil liability (lines excluded from the all-risk
policy).  The CNE ICTGA fixed O&M (1–3 % of capex) does not itemise
insurance [C23]; the tool keeps them as separate lines (risk of a small
double count, flagged).

### 1.8 Supply contracts (PPA / *licitación*)

A Chilean generator sells most of its energy under contracts: regulated
supply contracts awarded in the CNE *licitaciones de suministro* to the
distributors, or bilateral PPAs with free customers.  The contract and
the CEN balance are two separate cash flows [C9, C35, C46]:

1. **The contract** — the customer pays the supplier the contract price
   for its *withdrawals*.  A regulated contract bills the energy the
   distributor actually consumes ("el total de la energía … que se
   deberá facturar … será igual a los valores efectivamente demandados",
   bases 2025/01 §3.7 a) at the awarded price, and capacity at the
   *precio de nudo de la potencia* of the offer point (DS 1T/2025:
   8.5554 US\$/kW-month at Alto Jahuel 220 kV), indexed by US CPI
   (§3.7 b, Anexo 9 B) [C35].  The 2025/01 tender was awarded at
   **64.499 US\$/MWh** for 2027–2030, indexed 70 % Henry Hub and 30 %
   US CPI [C45].
2. **The transfer balance** — the CEN assigns those withdrawals to the
   supplier and values them at the hourly CMg of the withdrawal bus;
   the supplier's own injections are valued at the CMg of its bus.  It
   is paid its net position (injections − contract withdrawals) at CMg
   [C9]; the capacity balance likewise charges the customers' peak
   demand at the node price and pays the supplier's definitive
   sufficiency [C10].

So the generator's energy result is

$$
\underbrace{\sum_t \mathrm{CMg}_t\ g_t\ h_t}_{\texttt{energy}} +
\underbrace{p_E(y) \sum_t w_t\ h_t}_{\texttt{contract\_energy}} -
\underbrace{\sum_t \mathrm{CMg}_t\ w_t\ h_t}_
  {\texttt{contract\_withdrawals\_cmg}},
$$

the first term already in `energy`: the contract hedges the volume
$w$ (the generator earns $p_E - \mathrm{CMg}$ on it) and leaves the
generation−withdrawal difference at CMg.  With a capacity price
$p_P$, `contract_capacity` $= p_P(y)\ D_c \cdot 12 \cdot 1000$ and
`contract_capacity_withdrawals`
$= -P_{\text{nudo,pot}}\ D_c \cdot 12 \cdot 1000$ — zero net for a
regulated contract (`"node"`: the node price both ways); the
`sufficiency` line stays the generator's own.

**In `cl`** (`supply_contract`, default off; `enabled: true`):

| Key | Meaning | Default |
|---|---|---|
| `energy_price_usd_mwh` | contract energy price $p_E$ | 64.499 (2025/01 award [C45]) |
| `capacity_price_usd_kw_month` | `null` (energy-only PPA), a number, or `"node"` (the `cl` capacity price) | `null` |
| `profile` | withdrawal shape: `load` (the case's load: a distributor's customers), `flat` (baseload), `generation` (pay-as-produced) | `load` |
| `share` / `volume_mwh_year` / `contract_mw` | contracted volume: share × the project's energy (default `ppa_withdrawal_share`), an annual MWh, or a mean MW | share |
| `contract_peak_mw` | peak withdrawal $D_c$ for the capacity balance; else $q$ (flat), $q\ D_{\text{peak}}/\bar L$ (load), share × definitive sufficiency (generation) | derived |
| `years` | contract term; after it the project is merchant | life |
| `indexation_pct` | yearly escalator of $p_E$, $p_P$: $p(y) = p\ (1+g)^{y-1}$ | 0 |

The withdrawals are $w_t = q\ L_t/\bar L$ (`load`; $q$ = volume /
hours, $\bar L$ the mean load of the case), $q$ (`flat`) or
$(\text{volume}/E)\ g_t$ (`generation`).  The CMg of the withdrawals is
capped like the energy (§1.1, `scarcity_cap`), and with the fuel
trajectory (§1.5 of the generic page) it follows the same yearly scaling
as `energy`.  The volume is fixed once per project, over all
hydrologies: in a dry scenario the supplier buys more at CMg (the risk
measure of the generic page §2.4 sees it).

*Indexation.*  The evaluation is in real terms (constant USD, real
WACC).  US-CPI indexation keeps a price constant in real USD, so its
`indexation_pct` is 0; a Henry Hub share moves the price with the gas
market (a real drift, positive or negative — use the IEA scenario of
§1.5 of the generic page for a consistent number).  In a nominal model
set the nominal escalator and a nominal WACC together.

With `supply_contract` on, the contracted volume also drives the
final-customer charges (`withdrawal_charges` = rate × volume), the
supply-contract bond and the CEN payment guarantee (its monthly energy
deficit uses the profile $w_t$ instead of a baseload $q$); with it off
those keep the `ppa_withdrawal_share` × energy of §1.6.  The contract
lines are in the `contract` stream (contract prices) and the `energy` /
`capacity` streams (the purchases at CMg / node price) of the
stream-specific discounting.

Worked numbers on `invest_cl_bat_1b` (50 % of the battery's
99.2 GWh/yr discharge contracted at 64.499 \$/MWh, load profile,
capacity at the node price): `contract_energy` 3.20 M\$/yr,
`contract_withdrawals_cmg` −2.42 M\$/yr in year 1 (load-weighted CMg
48.8 \$/MWh), capacity ±1.13 M\$/yr, `withdrawal_charges` 0.18 M\$/yr,
bond fee 0.01 M\$/yr; NPV 41.70 → 49.78 M\$, IRR 17.9 → 19.5 % (the
purchase CMg falls with the STEPS gas price while the contract price
stays):

```bash
cd scripts
python -m gtopt_private_eval ../cases/invest_cl_bat_1b/golden/lp \
  --market cl --config gtopt_private_eval/configs/invest_bat.json \
  --set markets.cl.supply_contract.enabled=true \
  --set markets.cl.ppa_withdrawal_share=0.5 \
  --set 'markets.cl.supply_contract.capacity_price_usd_kw_month="node"'
```

### 1.9 Corporate tax and debt

The pre-tax headline compares directly with the planning annuities.
The optional after-tax view (generic page §1.6) uses the Chilean
defaults: 27 % *impuesto de primera categoría* [C22], tax lives of the
SII table (generation equipment 10 y, lines 20 y) [C43], *depreciación
acelerada* = a third of the normal life (LIR art. 31 N°5) and losses
carried forward without a time limit (LIR art. 31 N°3) [C44].  Debt,
DSCR and equity IRR: generic page §1.7; worked example on the battery:
generic page §3.3.

## 2. Reference values

| Parameter | Value | Source |
|---|---|---|
| Capacity price (default) | 10.28 US\$/kW-month (9,231.51 CLP) | [C7] ITD PNCP jul-2026 |
| Capacity price (peak unit, base Jan-2024) | 8.77 US\$/kW-month | [C6] CNE RE 803/2025 |
| Peak demand definition | mean of 52 highest hourly loads | [C4] NT §1-5.6 |
| Storage sufficiency (transitory) | 1 h 36 %, 2 h 65 %, 3 h 85 %, 4 h 98 %, ≥5 h 100 % | [C3] DS 70/2023 |
| SSCC price | 1.1–2.9 US\$/MW-h | [C19] CEN UMC 2025a |
| SSCC + overcost pro rata | ≈ 3.70 US\$/MWh (2.76 overcost) | [C11] (press) |
| Green tax | 5 US\$/tCO2, threshold 25 kt/yr | [C14] |
| Transmission rate | 7.00 % after tax (2024–27) | [C8] CNE Res. 462/2024 |
| CNE discount rate | 10 % real | LGSE art. 165, [C6] |
| Corporate tax (only to gross up the VATT rate) | 27 % | [C22] SII |
| Fixed O&M | 1–2 % of capex/yr (OCGT 2–3 %) | [C23] CNE ICTGA 2026 |
| Costo de falla (failure cost, VOLL of the Chile cases) | 795.11 US\$/MWh (long duration, 0–5 %); 13.73 US\$/kWh (short duration) | [C36] CNE Res. Ex. 432/2026 |
| CEN payment guarantee | ≥ 3 months of energy + capacity balance deficit (contract position) | [C31] DS 32/2025 art. 156–157 |
| Supply-contract performance bond | UF 600 / GWh, ≥ 51 months | [C35] |
| Guarantee fee | 1 %/yr (assumption) | [C34] |
| Insurance | 0.3 % of capex/yr (peak unit) | [C6] |
| Emission rates | CCGT 0.39, OCGT 0.56, diesel 0.78, coal 0.95 t/MWh | IPCC 2006 × CNE heat rates (derived) |
| SEN mean emission factor | 0.16–0.32 tCO2/MWh (monthly, 2024–25) | [C24] CEN |

### 2.1 Capex: CNE, SEIA, NREL ATB

Local base (CNE *Informe de Costos de Tecnologías de Generación y
Almacenamiento*, May 2026) [C23] against NREL ATB 2024 (Moderate 2025,
2022 USD) [G14] and the declared investment of a sample of recent SEIA
filings:

| Technology | CNE 2026 US\$/kW | ATB 2024 US\$/kW | SEIA declared US\$/kW (min / median / max) | Range used |
|---|--:|--:|--:|--:|
| Solar PV | 732 | 1,323 | — (no recent PV-only filing) | 732–1,323 |
| PV + BESS | 1,404 | — | 823 / 1,150 / 1,234 (per MWac / MWp) | — |
| Wind | 1,433 | 1,380 | 1,477 / 1,820 / 2,326 | 1,380–2,326 |
| BESS 4 h | 722 (≈ 180 \$/kWh) | 1,551 (388 \$/kWh) | 563 / 670 / 1,120 (108 / 156 / 280 \$/kWh) | 563–1,551 |
| CCGT | 1,144 | 1,213 | — | 1,144–1,213 |
| OCGT | 860 (peak study: unit 545–790) | 1,084 | — | 545–1,084 |
| Pumped hydro | — | — | 1,750–2,000 | — |
| Hydro (run-of-river) | — | — | 2,720 | — |
| CSP | — | — | 5,300–8,200 (pre-2021 filings) | — |
| 220 kV double circuit | — | — | 0.8–1.4 MUS\$/km | — |

SEIA sample (declared *monto de inversión*; the SEIA project pages did
not load for automated reading, so the values come from SEA resolution
PDFs [SEA], the CNE peak-unit study's SEIA table, or press citing the
filing [news]):

| Project | Tech | MW / MWh | MUS\$ | US\$/kW (US\$/kWh) | Status | Source |
|---|---|---|--:|--:|---|---|
| BESS Las Cañas | BESS | 400 / 1,600 | 300 | 750 (188) | RCA favourable 21-Nov-2025 | [SEA](https://firma.sea.gob.cl/publicaciones/2025/12/03/1764789106_2166940923) |
| Beltrán BESS | BESS | 150 / 837 | 90 | 600 (108) | rejected 19-Jan-2026 | [SEA](https://firma.sea.gob.cl/publicaciones/2026/01/30/1769800404_2167718881) |
| BESS Imilac | BESS | 360 / 1,800 | 270 | 750 (150) | filed Dec-2025 | [news](https://www.reporteminero.cl/noticia/noticias/2025/12/free-power-group-bess-imilac-360mw-1800mwh-antofagasta) |
| BESS Quidora | BESS | 160 / 640 | 100 | 625 (156) | filed Dec-2025 | [news](https://www.reporteminero.cl/noticia/noticias/2025/12/bess-quidora-cardones-almacenamiento-energia-atacama) |
| BESS Los Ñisñiles | BESS | 90 / 360 | 64.1 | 712 (178) | admitted Jan-2026 | [news](https://www.reporteminero.cl/noticia/energias-limpias/2026/01/grupotec-bess-los-nisniles-seia-ovalle-coquimbo) |
| Águila Mora | BESS | 300 / 1,200 | 336 | 1,120 (280) | DIA admitted | [news](https://www.portalminero.com/proyecto-aguila-mora-antuko-impulsa-sistema-de-almacenamiento-energetico-por-us-336-millones-en-el-norte-de-chile) |
| Arica BESS | BESS | 350 / 1,409 | 220 | 629 (156) | DIA filed | [news](https://www.latercera.com/pulso/noticia/firma-chilena-ingresa-a-evaluacion-ambiental-proyecto-de-almacenamiento-de-energia-por-us220-millones-en-region-de-arica/) |
| PF Elena 2 | PV + BESS | 467.5 MWp + 3,010 MWh | 577 | 1,234 | approved 30-Oct-2026 | [news](https://www.reporteminero.cl/noticia/noticias/2026/02/parque-fotovoltaico-elena-2-ingresa-al-seia-con-inversion-estimada-en-us577-millones) |
| Copao Diego de Almagro | PV + BESS | 351 MWac + 250 MWh | 289 | 823 | DIA Nov-2025 | [news](https://www.reporteminero.cl/noticia/noticias/2025/11/copao-energia-dia-parque-fotovoltaico-bess-diego-de-almagro-2025) |
| Trumao | Wind | 320 | 700 | 2,188 | filed Dec-2025 | [news](https://www.portalminero.com/wpd-ingresa-al-seia-proyecto-eolico-de-320-mw-en-los-lagos-con-inversion-de-us700-millones) |
| Las Fresias | Wind | 309.6 | 500 | 1,615 | filed Apr-2025 | [news](https://www.portalminero.com/firma-alemana-ingresa-a-evaluacion-ambiental-proyecto-eolico-de-us500-millones-en-la-region-de-nuble) |
| El Rancho | Wind | 216 | 319 | 1,477 | filed Jul-2025 | [news](https://www.portalminero.com/frv-impulsa-millonario-parque-eolico-en-los-rios-30-turbinas-y-mas-de-200-mw-entran-a-evaluacion-ambiental) |
| Bombeo Paposo | Pumped hydro | 800 | 1,400 | 1,750 | review ended Aug-2024 | [news](https://www.portalminero.com/index.php/colbun-ingresa-al-seia-el-proyecto-central-de-bombeo-paposo) |
| CH San Carlos | Hydro | 154.4 | 420 | 2,720 | filed Nov-2026 | [news](https://www.reporteminero.cl/noticia/noticias/2026/11/central-hidroelectrica-san-carlos-ingresa-seia-inversion-420-millones) |
| LT 2x220 Los Héroes–Parinacota | Line, 22 km | — | 30 | 1.4 MUS\$/km | DIA Oct-2026 | [news](https://www.reporteminero.cl/noticia/noticias/2026/10/enorchile-ingresa-evaluacion-proyecto-interconexion-electrica-chile-peru-los-heroes-parinacota) |

Aggregates (Ministerio de Energía, *Reporte de proyectos*, Jan-2026,
from SEA data): standalone BESS approved 973 US\$/kW, 182 US\$/kWh; in
evaluation 1,079 US\$/kW, 215 US\$/kWh [C25].  Caveats: SEIA amounts
are unaudited declared estimates; scope varies (connection line,
substation, land included or not); MWp vs MWac is often ambiguous; a
filing is not a build decision.

The `capex_range` of every technology (`defaults.py`) spans
min(SEIA, CNE, ATB) to max(SEIA, CNE, ATB) and drives the
`npv_vs_capex` sensitivity; the CNE values are the base of the capex
trajectories (`capex-trajectory --base cl_cne_2026`).

## 3. Results: the Chile cases

Two cases plan the Chilean way — failure cost at the CNE *costo de
falla* (795.11 US\$/MWh) and no unserved energy in any block:
[`cases/invest_cl_screening_1b`](../../cases/invest_cl_screening_1b/)
(the screening case with an 80-h peak, because the LP builds a peaker
only if the peak lasts more than annuity / (costo de falla − peaker
cost) = 74 h) and [`cases/invest_cl_bat_1b`](../../cases/invest_cl_bat_1b/)
(the battery case; its prices never exceed 90 \$/MWh).  The cost data
are the illustrative ones of the original cases, at 8 %, fixed O&M 2 %,
insurance and warranty per generic §1.2, fuel at the base-year cost
(generic §1.5 gives the fuel trajectories).

```bash
gtopt_private_eval cases/invest_cl_screening_1b/golden/lp --market cl \
  --config scripts/gtopt_private_eval/configs/invest_screening.json \
  --set finance.fuel_trajectory.enabled=false
```

### 3.1 Does the sufficiency payment pay the investment?

Year-1, M\$/yr.  *Missing money* = private annuity + fixed costs
(O&M, insurance, warranty, green tax) − energy margin at the Chilean
CMg (no scarcity rent) − SSCC; *cover* = sufficiency / missing money
(> 1 over-pays, < 1 under-pays).

| Case | Project | Annuity | Fixed costs | Energy margin (CMg) | Scarcity rent removed | Missing money | Sufficiency | Cover | NPV M\$ / IRR |
|---|---|--:|--:|--:|--:|--:|--:|--:|--:|
| screening LP | base 550 MW | 146.6 | 58.1 | 118.6 | 28.0 | 86.2 | 52.9 | 0.61 | −374.1 / 5.5 % |
| | mid 150 MW | 15.5 | 4.4 | 7.8 | 7.6 | 11.6 | 14.1 | 1.21 | 26.0 / 9.8 % |
| | **peak 300 MW** | 15.3 | 3.7 | **0.0** | **15.3** | 18.2 | 30.4 | 1.67 | 119.2 / 17.6 % |
| screening MIP | base 600 MW | 159.9 | 62.1 | 60.3 | 32.9 | 161.7 | 57.7 | 0.36 | −1,169.9 / −0.4 % |
| | mid 200 MW | 20.6 | 5.5 | 6.2 | 11.0 | 19.4 | 18.8 | 0.97 | −6.9 / 7.6 % |
| | peak 200 MW | 10.2 | 2.3 | 0.0 | 11.0 | 12.0 | 20.2 | 1.69 | 81.0 / 17.7 % |
| battery LP | 84 MW / 289 MWh | 7.7 | 1.9 | 7.7 | 0 | 1.5 | 7.9 | 5.3 | 55.2 / 20.0 % |
| battery MIP | 100 MW / 300 MWh | 8.2 | 2.0 | 4.9 | 0 | 4.8 | 8.7 | 1.8 | 33.3 / 15.2 % |

* **The peaker** earns exactly nothing on energy at the Chilean CMg:
  it is marginal whenever it runs.  The LP's peak-block rent
  (795.11 and 730.40 \$/MWh in the two peak blocks) is 15.3 M\$/yr =
  its annuity (50,926 \$/MW-yr × 300 MW): this is the **endogenous
  capacity value** of the plan, **4.24 US\$/kW-month** of peaker
  capacity (5.17 per MW of sufficiency at factor 0.82).  The
  administered price is **10.28 US\$/kW-month** (8.77 from the CNE
  peak-unit study): sufficiency pays the case's peaker 1.7 × its
  missing money.  The gap is the price of the reference unit — the
  case's peaker costs 500 \$/kW at 8 % over 20 years, the CNE peak unit
  742 \$/kW (turbine + substation + line) at 10 % with 10 % reserve
  margin and fixed costs.  With a peaker costing what CNE assumes, the
  sufficiency payment would roughly cover it (by design of the
  peak-unit price).
* **Mid-merit** units are about paid (1.0–1.2); **base load**
  (here an expensive coal-like unit, 3 M\$/MW, paying 20 M\$/yr of
  green tax) is under-paid (0.4–0.6): it depended on the inframarginal
  scarcity rent that Chile does not pay.  Under the planner's prices it
  broke even; under Chilean rules it would not be built.
* **The battery** never sees scarcity prices in its case; its energy
  margin pays its annuity (the LP optimum) and sufficiency (DS 70
  factor 0.91 at 3.44 h, pie factor 0.85) is a windfall of 5× its small missing
  money (fixed O&M + insurance + warranty).

### 3.2 The battery stack

`invest_cl_bat_1b` LP, year 1: energy 7.73 (captured price 88.9
\$/MWh), sufficiency 7.94 (84 MW × 0.91 × pie 0.85 × 123.4
\$/kW-yr), SSCC 0.43; fixed O&M −1.32, insurance −0.26, warranty
−0.33: **EBITDA 14.18**, depreciation 4.41, **EBIT 9.77** (margin
61 %); NPV **55.2 M\$, IRR 20.0 %, payback 4.7 years**; sufficiency is
49 % of revenue.  Without
sufficiency: NPV −12.8 / IRR 4.7 %.

The variants below were computed with the earlier table factors (PV
0.02, so a pie factor of 1.0 in this case); with the CEN 2025 factors
(§1.2) sufficiency is 15 % lower and each NPV ≈ 12 M\$ lower.

| Variant | NPV M\$ | IRR |
|---|--:|--:|
| CNE capex 180 \$/kWh, no separate power cost | 84.9 | 30.2 % |
| SEIA high 280 \$/kWh | 48.8 | 16.9 % |
| ATB 2024 high (1,551 \$/kW) | −7.9 | — |
| Capacity price from the peak unit (8.77 \$/kW-month) | 55.5 | 20.1 % |
| Pie factor 0.7 | 43.5 | 17.7 % |
| WACC 10 % (CNE legal rate) | 52.3 | 22.4 % |
| COD 2030, ATB Moderate trajectory | 78.3 | 26.9 % |
| ATB scenario 2030: conservative / moderate / advanced | 79.3 / 77.6 / 80.9 | |
| CO2 passed through at 5 / 25 / 50 / 100 \$/t | 69.9 / 80.5 / 93.7 / 120.2 | |
| 50 MW baseload contract (CEN guarantee 3.1 M\$, fee 0.03 M\$/yr) | 66.9 | 22.4 % |

Guarantees are small for these projects: with a 100 MW baseload
contract the peaker posts a CEN guarantee of 2.7 M\$ (fee 0.03
M\$/yr); a contract equal to its own energy needs ≈ 0 (it is not short);
the supply-contract bond on a contract of all its energy costs 0.02
M\$/yr for 51 months.

### 3.3 Comparison with published Chilean evaluations

| Study | Scope | Revenue split / result | This tool (battery case) |
|---|---|---|---|
| Fitch Ratings via Funds Society, Apr-2025 [C26] | Chilean BESS project finance | 40–50 % of revenue from capacity payments | 49 % sufficiency |
| Systep, *Reporte Sector Eléctrico* Oct-2024 [C27] *(unverified snippet)* | generic BESS | capacity ≈ 33 % of revenue | — |
| Americas Market Intelligence, Apr-2024 [C28] | standalone BESS, pre-DS 70 | ≈ 15 % capacity / 85 % arbitrage; capacity ≈ 90 \$/kW-yr | 123 \$/kW-yr × 0.91 × 0.85 |
| Saavedra et al., ISES SWC 2025 [C29] | energy only, BESS 100 MW / 400 MWh at 300 \$/kWh, 8 %, 25 y, 2023 CMg at 8 nodes | IRR 12.4–13.2 % north (spreads 125–132 \$/MWh), 8.8 % centre, 0.4 % Puerto Montt | energy + SSCC IRR 4.7 % (spread ≈ 90 \$/MWh, 15 y life) |
| Aurora Energy Research, Apr-2025 / Jul-2026 [C30] | Chilean BESS | 5-h batteries get full capacity payment to 2034; SSCC up to 11 % of revenue; IRR ±5 pp by scenario | SSCC 2.4 % |

The tool's revenue split is in line with the project-finance view
(capacity is the bankable half); its energy-only IRR is lower than
Saavedra et al.'s because the demo case's spread (solar at 0 → gas at
90) is narrower than the 2023 northern spreads and its life is 15
years.

## 4. Planning view vs Chilean market: why they diverge

1. **Capacity is paid differently.**  The planner pays peak capacity
   through scarcity prices (peak-load pricing, even with no unserved
   energy); Chile pays it through the administered sufficiency payment
   and does not pay the scarcity rent.  The `cl` model removes the rent
   and adds the payment: peakers and storage gain (cover 1.7–5), base
   load that lived on inframarginal scarcity rents loses (cover
   0.4–0.6).  The demo's old "capacity paid twice" (VOLL prices *plus*
   sufficiency) is gone.
2. **Administered vs endogenous capacity price.**  The plan values a
   peaker MW at its annuity (4.24 US\$/kW-month in the case); CNE pays
   10.28.  The payment is right on average only if the reference peak
   unit's cost is the system's marginal capacity cost.
3. **Insurance, warranties, green tax, SSCC, guarantees and pro-rata
   charges** are not in the LP; fixed O&M is only when the case sets
   `fixed_om_cost` on its candidates (the Chile cases above do not).
4. **Rates.**  CNE uses 10 % real for the peak unit; transmission is
   paid at 7 % after tax; private developers use their own WACC.
5. **Lumpiness** (MIP) shows up as missing money in both views.

**Recommendations.**  (a) Keep the sufficiency payment *out* of the
expansion LP (it is meant to pay the investment; in the LP it would pay
twice) and check it *ex post* with this tool, project by project.
(b) Plan Chilean cases with the CNE costo de falla as failure cost and
enough candidate capacity for zero unserved energy in every scenario.
(c) Charge fixed O&M in the LP (`fixed_om_cost`, battery
`power_fixed_om_cost`); the tool then reads it from the case instead of
adding its 2 % (generic
[§1.2](private-investor-evaluation.md#12-fixed-costs-om-insurance-warranties-guarantees)).  (d) Keep the transitory DS 70 storage table in mind:
it expires in 2034, so long-life batteries should be evaluated with a
falling factor after year 10.  (e) For contracted projects, set
`ppa_withdrawal_share` / `contract_mw` to price the CEN guarantee and
the supply bonds.

## References

* [C1] DS 62/2006, *Reglamento de transferencias de potencia entre
  empresas generadoras* — cited in force in [C5].
* [C2] DS 42/2020, Ministerio de Energía (DO 26-Dec-2020).
  <https://www.bcn.cl/leychile/navegar?idNorma=1153949>
* [C3] DS 70/2023, Ministerio de Energía (DO 5-Jun-2024), storage
  (Ley 21.505). <https://energia.gob.cl/sites/default/files/dec_70_2023.pdf>
* [C4] CNE, *Norma Técnica de Transferencias de Potencia* (RE 54/2016),
  Jan-2016. <https://www.cne.cl/wp-content/uploads/2015/06/NT62_Ene16.pdf>
* [C5] DS 4T/2026, node prices (DO 24-Apr-2026).
  <https://www.diariooficial.interior.gob.cl/publicaciones/2026/04/24/44433/01/2797040.pdf>
* [C6] CNE, *Informe Técnico Preliminar de Costos de la Unidad de
  Punta*, RE 574 (16-Sep-2025); definitive RE 803/2025 (22-Dec-2025).
  <https://www.cne.cl/wp-content/uploads/2025/09/Rex.-CNE.N°574_ITP-Unidad-de-Punta_16-09-2025-3.pdf>
* [C7] CNE, *Informe Técnico Definitivo, Precio de Nudo de Corto Plazo
  julio 2026*, RE 397 (3-Aug-2026).
  <https://www.cne.cl/wp-content/uploads/2026/08/Resolucion-Exenta-397-2026.pdf>;
  quoted in the ITD Precio Estabilizado nov-2026,
  <https://www.cne.cl/wp-content/uploads/2026/11/ITD-Precio-Estabilizado-y-Precio-Basico-nov26.pdf>
* [C8] CNE Res. Ex. 462, *tasa de descuento art. 118 LGSE 2024–2027*
  (30-Aug-2024).
  <https://www.cne.cl/wp-content/uploads/2024/08/Res-462-Aprueba-Informe-Tasa-Art.-118-LGSE-VxTx-2024-2027.pdf>
* [C9] CEN, *Transferencias económicas*.
  <https://www.coordinador.cl/mercados/documentos/transferencias-economicas>
* [C10] CEN, *Potencia de suficiencia* (preliminary / definitive
  calculations, monthly and annual balances).
  <https://www.coordinador.cl/mercados/documentos/potencia-de-suficiencia/calculo-definitivo-de-potencia-de-suficiencia>,
  <https://www.coordinador.cl/mercados/documentos/potencia-de-suficiencia/balances-mensuales-de-potencia-de-suficiencia>
* [C11] CNE, *Informe regulatorio SSCC*, May-2025.
  <https://www.cne.cl/wp-content/uploads/2025/05/Informe-regulatorio-SSCC.pdf>
* [C12] CEN, *Informe de Servicios Complementarios 2026* (30-Jun-2025).
  <https://www.coordinador.cl/wp-content/uploads/2025/06/2025.06.30-Informe_SSCC_2026.pdf>
* [C13] DS 32/2025, amends DS 125/2017 (DO 17-Jun-2026).
  <https://energia.gob.cl/sites/default/files/dec_32_2025publicado.pdf>
* [C14] Ley 20.780, art. 8 (green tax), as amended by Ley 21.210.
  <https://www.bcn.cl/leychile/navegar?idNorma=1067194>
* [C15] Ley 20.936 (transmission), art. 25 transitorio.
  <https://www.bcn.cl/leychile/navegar?idNorma=1092695>;
  [C15b] CNE REX 312/2026, *cargo único*.
  <https://www.cne.cl/wp-content/uploads/2026/06/REX-312-2026-1.pdf>
* [C16] CNE REX 722/2025, *cargo por servicio público 2026*.
  <https://www.cne.cl/archivos_bajar/REX%20722-2025.PDF>
* [C17] Ministerio de Energía, draft *Reglamento de Potencia* (not
  published). <https://energia.gob.cl/sites/default/files/nuevo_reglamento_de_potencia.pdf>
* [C18] CNE, *ITP Metodología para la determinación del período de
  control de punta en el SEN*, Sept-2026.
  <https://www.cne.cl/wp-content/uploads/2026/09/ITP-Metodologia-para-la-determinacion-del-periodo-de-control-de-punta-en-el-SEN.pdf>
* [C19] CEN, *Informe semestral UMC 2025a* (Nov-2025).
  <https://www.coordinador.cl/wp-content/uploads/2025/11/INFORME-SEMESTRAL-UMC-2025a.pdf>
* [C20] Reporte Minero, green-tax compensations 2025 (27-May-2026).
  <https://www.reporteminero.cl/noticia/noticias/2026/05/compensaciones-impuesto-verde-generadoras-2025-coordinador>
* [C21] Diario Financiero, Senate Hacienda committee rejects the green
  tax surcharge (2025).
  <https://www.df.cl/empresas/energia/subsidio-electrico-comision-de-hacienda-del-senado-rechaza-sobretasa-de>
* [C22] SII, corporate income tax rate (25-Mar-2026).
  <https://www.sii.cl/preguntas_frecuentes/declaracion_renta/001_140_8809.htm>
* [C23] CNE, *Informe de Costos de Tecnologías de Generación y
  Almacenamiento* (May-2026).
  <https://www.cne.cl/wp-content/uploads/2026/06/ICTGA-2026.pdf>
* [C24] CEN, *Reporte Energético SEN*, Dec-2025.
  <https://www.coordinador.cl/wp-content/uploads/2025/12/CEN_Reporte_Energetico_SEN_Dic25_v2.pdf>
* [C25] Ministerio de Energía, *Reporte de proyectos*, Jan-2026.
  <https://energia.gob.cl/sites/default/files/documentos/reporte_de_proyectos_-_enero_2026.pdf>
* [C26] Funds Society, Fitch on Chilean BESS (10-Apr-2025).
  <https://www.fundssociety.com/es/?p=269413>
* [C27] Systep, *Reporte Sector Eléctrico* Oct-2024.
  <https://systep.cl/wp-content/uploads/102024_Systep_Reporte_Sector_Electrico.pdf>
* [C28] Americas Market Intelligence, *Energy storage in Chile*
  (25-Apr-2024). <https://americasmi.com/insights/energy-storage-in-chile/>
* [C29] Saavedra, Moraga, Moraga, Herrera, ISES Solar World Congress
  2025, [doi:10.18086/swc.2025.09.23](https://doi.org/10.18086/swc.2025.09.23).
* [C30] Aurora Energy Research via ESS News (3-Apr-2025)
  <https://www.ess-news.com/2025/04/03/battery-returns-vary-throughout-chile-solar-colocation-can-double-revenues-aurora-finds/>
  and Energía Estratégica (Jul-2026)
  <https://www.energiaestrategica.com/es/notes/aurora-lanza-su-primer-reporte-de-energia-flexible-para-chile-y-senala-que-la-tir-de-las-baterias-puede-variar-5-en-funcion-del-escenario>
* [C31] DS 32/2025, Ministerio de Energía, amends DS 125/2017
  (*Reglamento de la Coordinación y Operación*), art. 156–162 (DO
  17-Jun-2026).
  <https://www.diariooficial.interior.gob.cl/publicaciones/2026/06/17/44477/01/2825797.pdf>
  (same text as [C13]).
* [C32] CNE, *Norma Técnica de Coordinación y Operación del SEN*,
  Título 3-8 *Garantías*, art. 3-64…3-69.
  <https://www.cne.cl/wp-content/uploads/2021/08/NT-de-Coordinacion-y-Operacion-del-SEN.pdf>
* [C33] CEN, *Garantías* (annual calculations by year; internal
  procedure *Cumplimiento de la Cadena de Pagos en el MCP*, definitive
  version 10-Jun-2026).
  <https://www.coordinador.cl/mercados/documentos/garantias/>,
  <https://www.coordinador.cl/mercados/documentos/garantias/procedimiento>
* [C34] Banco Internacional, tariff sheet *Garantías estatales y otros
  servicios* §2.1 (boleta de garantía: fee up to 1 %, min UF 3).
  <https://www.internacional.cl/files/TarifasProductos/Otros/GARANTIAS_ESTATALES_Y_OTROS_SERVICIOS_4.0.pdf>
* [C35] CNE RE 221/2025, *Bases definitivas Licitación de Suministro
  2025/01*, §3.7 (contract billing: energy actually consumed, capacity
  at the node price), §4.4.6, §8.3 and Anexo 9 (indexation).
  <https://www.cne.cl/wp-content/uploads/2025/04/RE-N221_Aprueba-Bases-Definitivas-2025-01.pdf>
* [C36] CNE Res. Ex. 432/2026, *costo de falla de corta y larga
  duración* SEN (DO 21-Aug-2026).
  <https://www.diariooficial.interior.gob.cl/publicaciones/2026/08/21/44530/01/2857667.pdf>
* [C37] La Tercera, "Generadoras eléctricas constituyen garantías por
  casi US\$ 700 millones para 2023" (2023).
  <https://www.latercera.com/pulso-pm/noticia/generadoras-electricas-constituyen-garantias-por-casi-us-700-millones-para-2023-un-45-mas-que-el-ano-anterior/CBTTB3GV2JFFVFNTZG5ZN2ENK4/>
* [C38] CNE, *Norma Técnica de Coordinación y Operación, Capítulo sobre
  la Declaración de Costos Variables*, approved by RE CNE 259/2023
  (DO 27-Jun-2023), art. 2-5, 2-18, 2-52.
  <https://www.cne.cl/wp-content/uploads/2023/06/Norma-Tecnica-de-Coordinacion-y-Operacion-Capitulo-sobre-la-Declaracion-de-Costos-Variables-2.pdf>
* [C39] Coordinador Eléctrico Nacional, *Costos variables de
  generación* (declared variable costs, fuel costs and CVNC per unit).
  <https://www.coordinador.cl/costos-variables/>
* [C40] CNE, REX 804/2025, *Informe Técnico Preliminar de Precio de
  Nudo de Corto Plazo* (Dec 2025), §1.2.1–1.2.2, tables 5–8 (declared
  variable costs from the CEN; fuel modulation factors 2026–2042).
  <https://www.cne.cl/archivos_bajar/REX%20804-2025.PDF>
* [C41] CEN, *Cálculo Definitivo de Potencia de Suficiencia 2025*,
  v2.2 (Aug-2026): `PSuficiencia_def25_v2.2.xlsx` (sheets Parametros,
  Factores, Resultados) and *Informe PSUF 2025 Definitivo* (cap. VII,
  Tablas 10 and 13).
  <https://www.coordinador.cl/wp-content/uploads/2026/08/PSUF_def25_v2.7z>
* [C42] CNE Res. Ex. 59/2026, *Informe Técnico Definitivo, Precio de
  Nudo de Corto Plazo enero 2026*, Tablas 5, 7 and 9 (LNG units, price
  projection, weekly LNG availability per terminal).
  <https://www.cne.cl/archivos_bajar/REX%2059-2026.PDF>; terminal
  capacities: <https://www.gnlquintero.com/terminal/tanques-de-almacenamiento/>,
  <https://www.gnlm.cl/regasificacion/>; LNG ship counts: CNE /
  Energía Abierta,
  <https://energiaabierta.cl/datasets-estadistica/numero-de-barcos-de-gnl-recibidos/>;
  spot share: GIIGNL annual reports,
  <https://giignl-documents.s3.fr-par.scw.cloud/public/ar-2025-annual-report.pdf>.
* [C43] SII Res. Ex. 43/2002, *Nueva tabla de vida útil de los bienes
  físicos del activo inmovilizado* (in force 1-Jan-2003): E.1 *empresas
  eléctricas* — generation equipment 10 y (accelerated 3), transmission
  lines and cables 20 (6), dams 50 (16), tunnels and penstocks 20 (6).
  <https://www.sii.cl/documentos/resoluciones/2002/reso43.htm>
* [C44] DL 824, *Ley sobre Impuesto a la Renta*, art. 31 N°3 (tax
  losses) and N°5 (accelerated depreciation: a third of the normal
  life). <https://www.bcn.cl/leychile/navegar?idNorma=6368>
* [C45] CNE, "CNE adjudica Licitación de Suministro 2025/01 …"
  (11-Dec-2025): 64.499 US\$/MWh, indexed 70 % Henry Hub / 30 % CPI,
  3,360 GWh/yr from 2027 for four years.
  <https://www.cne.cl/prensa/prensa-2025/12-diciembre-2025/cne-adjudica-licitacion-de-suministro-2025-01-con-alta-participacion-y-oferta-economicamente-mas-conveniente/>
* [C46] DFL 4/2006, *Ley General de Servicios Eléctricos* (LGSE).
  <https://www.bcn.cl/leychile/navegar?idNorma=258171>

# Distribution expansion planning with gtopt

This page collects what real distribution expansion planning (DEP)
studies include, how gtopt represents each element with the LinDistFlow
network model, and the Chilean *Valor Agregado de Distribución* (VAD)
exercise built on the IEEE test feeders.

- [Distribution expansion planning: what studies include](#distribution-expansion-planning-what-studies-include)
- [VAD: the Chilean distribution tariff study](#vad-the-chilean-distribution-tariff-study)
- [The VAD área-típica demo](#the-vad-área-típica-demo)

Model: [§5.6 bis LinDistFlow](../formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network).
Converters: [opendss2gtopt / gtopt2opendss](../scripts/opendss2gtopt.md).
References are numbered separately in each of the two research
sections.

## Distribution expansion planning: what studies include

This section surveys what real distribution network expansion planning
(DEP) studies contain. Academic models, one regulator model-company study
(Chile), one incentive regulator (Great Britain), US laboratory and
industry methods, and one US state planning framework (California) are
compared. The aim is to decide which elements a LinDistFlow-based
LP/MIP planning tool must model with investment capability. Statements
marked "(not verified)" could not be checked against a primary source
during this survey.

### Academic DEP formulations

Georgilakis and Hatziargyriou [1] review power distribution planning
(PDP). They define its goal as meeting demand growth "in the most
economical, reliable, and safe manner possible", and they classify
models and methods for the move from passive networks to networks with
distributed energy resources. Note: the review appeared in *Electric
Power Systems Research* 121 (2015), not in IET GTD. Only the abstract and
bibliographic data were checked; the full text was not accessed.

The Castilla-La Mancha group (Muñoz-Delgado, Contreras, Arroyo) defines
the reference MILP formulation:

- [2] (TPWRS 2015) plans the distribution network and DG jointly over
  several stages. Network options are alternative conductors for
  replacing or adding feeders and transformer options at substations. DG
  options are conventional and wind units. The objective is the net
  present value of costs, with piecewise-linear losses. Radiality
  constraints are adapted so that DG units are not isolated.
- [3] (TPWRS 2016) adds uncertainty and reliability.
- [4] (TPWRS 2018) writes reliability assessment explicitly in terms of
  the investment variables. Abstracts of [3]-[4] were blocked by IEEE
  Xplore, so their details are summarised from the open-access follow-up
  paper [5].
- [5] (Jooshaki et al., TPWRS 2022, CC BY, co-authored by the same
  group) is a fully documented example of a current DEP MILP. It
  includes:
  - investment options for each feeder section (construction or
    replacement, with capacity, impedance and cost per option);
  - transformer options for each substation, and the expansion or new
    construction of substations;
  - feeder sections that can be switched in normal operation, plus
    radiality constraints;
  - voltage bounds and load-duration blocks;
  - SAIDI and SAIFI benchmarks with regulatory incentive rates, and
    EENS valued as lost revenue.
- Energy storage and demand response (DR) were added in [6] (Asensio et
  al., IEEE TSG 2018): a joint stochastic expansion of the network and of
  renewables. The three TPWRS papers [2]-[4] do not include storage,
  judging from their titles and keywords (not verified in full text).
- A recent review [7] covers more than 50 active-distribution planning
  papers since 2014. Active network management in those papers includes
  dynamic thermal rating, reactive power control and coordinated voltage
  control. The review finds that the cost of implementing active network
  management is often left out.

### Regulator and utility practice

**Chile: VAD and the model company (*empresa modelo*).** The Value Added
of Distribution (*Valor Agregado de Distribución*, VAD) is computed for
each typical area (*área típica*) from a model company. The consultant
designs this company to be efficient and "economically adapted to
demand" over a 15-year planning horizon, with the quality required by the
NTDx distribution technical standard (*Norma Técnica de Distribución*)
[8].

- **Standard design modules** with unit costs [8, §2.f]:
  - 1 km of medium-voltage (MV) or low-voltage (LV) network by conductor
    type and number of phases (overhead, underground or aquatic);
  - MV/LV distribution transformers (T/D);
  - capacitor banks, with and without automatic regulation;
  - voltage regulators;
  - protection and switching devices.
- **Sizing method** [8, §5.2]:
  - Conductor capacity and replacement timing are chosen "from a set of
    discrete, technically feasible alternatives". The comparison counts
    investment, removal, O&M, residual value and loss costs.
  - Distribution transformers are sized by least total present cost,
    including their effect on quality of supply.
  - Feeders are sized at minimum total cost. Their operating topology is
    the one that minimises losses.
  - Existing primary substations are taken as given references
    (location, voltage and base-year capacity).
  - The design also includes:
    - reactive compensation;
    - substations with on-load or off-load tap changers;
    - transfers of load between feeders, with the reinforcement each
      transfer needs;
    - efficient placement of reclosers and sectionalising devices;
    - remote-controlled ties, backup generation, covered conductors and
      undergrounding, considered as options to meet quality standards.
- **Storage and generation** are considered only "to meet quality of
  service standards efficiently" [8, §1].
- **Outputs** [8]: annuitised replacement value (*Valor Nuevo de
  Reemplazo*, VNR) of adapted installations, standard O&M and
  administration costs, and expansion factors for average energy and
  power losses.
- **Ley 21.194** (2019) [9] made these changes:
  - a single cost study commissioned by the National Energy Commission
    (*Comisión Nacional de Energía*, CNE), which replaced the old
    weighting of company and CNE studies;
  - an after-tax discount rate set every four years, bounded between 6 %
    and 8 %;
  - an exclusive line of business for distribution companies.
- **Current process.** The 2024-2028 preliminary technical report is
  [10].

**Great Britain: RIIO-ED2 (Ofgem).**

- **Definition.** Load-related expenditure (LRE) is "investment ... that
  responds to increases in demand to upgrade the capacity of network,
  for example to connect LCTs or new generation" [11, §3.6]. LCTs are
  low-carbon technologies such as electric vehicles and heat pumps.
- **Size.** Ex ante LRE allowances are £2.64 bn.
- **Volume drivers.** Allowances also move with volume drivers:
  - secondary reinforcement, in MVA of pole- and ground-mounted
    transformers and km of LV/HV cable or overhead line;
  - flexibility, counted as deferred secondary reinforcement (MVA or
    km).
- **Flexibility before reinforcement.** Flexibility may be procured only
  where it is economically advantageous, through transparent and
  competitive procurement (licence condition SLC 31E) [11]. The
  deferral-value formula accounts for the length of the deferral and for
  NPV. The commonly used label "flexibility first" is industry usage; it
  was not found in the Ofgem documents cited here.
- **Reliability.** Reliability is incentivised through the Interruptions
  Incentive Scheme, which sets targets for customer interruptions and
  customer minutes lost (CI/CML) [12].
- **Losses.** RIIO-ED1 had a Losses Discretionary Reward. RIIO-ED2
  dropped it because of measurement difficulties [11, §3.124].
- **Unit-rate review.** Ofgem reviewed the LRE volume-driver unit rates
  in 2026 [13].

**US laboratories and industry (EPRI, NREL, LBNL).**

- **EPRI hosting capacity [14].** EPRI's streamlined hosting-capacity
  method, implemented in DRIVE, checks four groups of limits:
  - thermal (transformer, conductor, service and secondary);
  - voltage and power quality (voltage change, regulator and tap
    impacts);
  - protection (reach, sympathetic tripping, reverse power);
  - reliability and safety (islanding).
- **NREL feeder upgrade costs [15].** NREL's feeder-level study of the
  cost of hosting PV used upgrades in this order:
  1. change regulator and load tap changer (LTC) set points;
  2. add capacitors or regulators;
  3. reconductor.
  It found reconductoring the costly last resort (about $258/ft in one
  case) and counted line-loss cost in integration cost.
- **Current planning practice [16].** NREL's interview-based survey of
  utility capacity planning covers load and DER forecasting,
  constraint criteria, solution types and decision structures.
- **Non-wires alternatives (NWAs) [17]-[18].** NWA practice is
  summarised in [17]. [18] values the deferral from behind-the-meter
  batteries with a least-cost expansion model whose candidate upgrades
  are reconductoring, transformer upgrades and voltage regulators. The
  median deferral value is about 7 $/kW-yr under the best tariff and 0
  under unrestricted time-of-use (TOU) rates.

**California: Distribution Resources Plans (DRP) and the Distribution
Investment Deferral Framework (DIDF).**

- **Annual reports.** Decision D.18-02-004 [19] requires two reports
  each year:
  - a Grid Needs Assessment (GNA): per substation or circuit, the
    service needed (capacity, reactive power, voltage, reliability,
    resiliency), the date the need must be met, the equipment rating and
    the forecast deficiency over 5 years;
  - a Distribution Deferral Opportunity Report (DDOR): planned
    investments, each flagged "deferrable by DERs, Y/N".
- **Candidate deferrals.** Each DDOR candidate deferral lists:
  - the magnitude of the need in MW or kVA;
  - the season, days and duration of the expected exceedances;
  - the estimated range of the locational net benefits analysis (LNBA);
  - the unit cost of the traditional mitigation.
- **Planning data.** Planning assumptions include demand and DER growth
  and the Integration Capacity Analysis (ICA) hosting-capacity values.
- **Services DERs can provide.** DERs are solicited for four
  distribution services: capacity, voltage support, reliability
  (back-tie) and resiliency (microgrid) [19]. Context is on the CPUC
  distribution planning page [20].

### Comparison of candidate types

Cell values are yes, partial or no.

| Candidate | Literature [1]-[7] | Chile VAD [8] | RIIO-ED [11]-[13] | EPRI/NREL HC & NWA [14]-[18] | CPUC DRP/DIDF [19] |
|---|---|---|---|---|---|
| Feeder reinforcement, reconductoring | yes: replacement options per section, conductor types and costs [2],[5] | yes: per-km modules by conductor; "optimal conductor section" | yes: km of LV/HV cable and overhead line with unit rates | yes: last-resort upgrade [15],[18] | yes: planned investments with traditional unit cost |
| New feeders | yes: new sections or routes [2],[5] | yes: efficient design of model feeders | yes: km additions | partial: not central to HC | partial: under capacity needs (not verified) |
| Substation transformers, new substations | yes: transformer options, new or expanded substations [5] | partial: T/D sized optimally; primary substations given | yes: secondary MVA driver; primary £k/MVA | partial: LTC and transformer upgrades [15],[18] | yes: substation capacity needs |
| Voltage regulators, OLTC | partial: voltage bounds only, no regulator investment [5] | yes: regulator modules; on-load tap changers | partial: not a volume driver (not verified) | yes: set points, new regulators, LTC [14],[15] | partial: "voltage support" service |
| Capacitor banks, var devices | partial: reactive control in ANM [7] | yes: capacitor banks, reactive compensation | partial: not a driver (not verified) | yes: capacitors; inverter power factor | partial: "reactive power" need |
| DER/PV hosting capacity | yes: DG investment decisions [2]-[6] | partial: net-billing and PMGD data collected | yes: LRE includes new generation and LCTs | yes: core HC method [14] | yes: ICA values in planning |
| BESS as NWA | partial: [6] only; not in [2]-[5] | partial: only for quality standards | partial: via procured flexibility | yes: [17],[18] | yes: DER solicitations for deferral |
| Demand response, flexible load | yes: [6],[7] | no | yes: secondary-flex driver; SLC 31E | yes: NWA [17] | yes: DER incl. DR |
| Switches, reconfiguration, radiality | yes: radiality; switchable sections [2],[5] | yes: protection and sectionalising; load transfers | partial: IIS-driven automation (not verified) | no | partial: back-tie reliability service |
| Reliability (SAIDI, ENS, CI) cost | yes: SAIDI/SAIFI incentives; EENS [3]-[5] | yes: NTDx standards; failure rates; options | yes: IIS (CI/CML) | partial: HC reliability/safety | partial: reliability and resiliency needs |
| Losses valuation | yes: piecewise-linear losses in NPV [2] | yes: losses in sizing; loss factors | partial: ED1 reward, dropped in ED2 | partial: line-loss cost [15] | no (not verified) |

Abbreviations in the table:

- T/D: MV/LV distribution transformer.
- LTC / OLTC: (on-)load tap changer.
- PMGD: small distributed generators in Chile (*pequeños medios de
  generación distribuida*).
- HC: hosting capacity.
- ANM: active network management.
- ICA: Integration Capacity Analysis.
- EENS: expected energy not served.
- IIS: Interruptions Incentive Scheme.
- CI/CML: customer interruptions / customer minutes lost.

### Cost data sources

**NREL distribution upgrade unit-cost database.** NREL's 2019
Distribution System Upgrade Unit Cost Database (Horowitz) [21] collects
unit costs from utilities, developers, vendors and reports. Its
equipment types include reconductoring, regulators, capacitors,
transformers and inverter-related items (categories not verified). NREL
warns that the data are inputs to feeder-specific engineering studies,
not grounds for direct cost-effectiveness comparisons.

- The NREL data portal was moved to data.nlr.gov after the laboratory
  was renamed (National Laboratory of the Rockies).
- OSTI marks the 2019 version as superseded (22 Oct 2026) by a "2026
  Distribution Asset and Cost Database" at
  <https://data.nlr.gov/submissions/339> (page returned HTTP 503; not
  verified).

**Ofgem RIIO-ED2 median unit rates.** The RIIO-ED2 Final Determinations
[11] publish median unit rates (2020/21 prices; price base not
verified):

| Item | Rate |
|---|---|
| Pole-mounted transformer (PMT) | £89.5k/MVA |
| Ground-mounted transformer (GMT) | £63.3k/MVA |
| LV cable | £141.3k/km |
| LV overhead line | £49.8k/km |
| HV cable | £127.3k/km |
| HV overhead line | £39.6k/km |

These rates were reviewed in 2026 [13].

**Chile.** The VAD bases [8] require the consultant to build unit costs
and the standard modules listed above. The results are published with
each CNE technical report [10]. A separate VNR valuation of real
installations exists in Chilean law (not verified).

**EPRI.** Public EPRI reports [14] give methods rather than cost tables.
EPRI's cost guidance on NWAs is member-restricted (not verified).

### What gtopt models

With `model_options.network_model = "lindistflow"` (formulation
[§5.6 bis](../formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network))
every candidate type of the table maps to an existing gtopt element and
its expansion fields (`capacity`, `expcap`, `expmod`, `capmax`,
`annual_capcost` or `overnight_capcost` + `economic_life` (+ `wacc`,
not used in VAD cases; see the single-rate rule below),
`fixed_om_cost`, `integer_expmod`):

| Candidate | gtopt representation | LinDistFlow coupling | Status |
|---|---|---|---|
| New feeder sections, parallel circuits | candidate `Line` (capacity 0) in parallel with the existing section | disjunctive voltage-drop rows `\|drop\| ≤ M(1 − C/C_max)` plus hull rows `\|z\| ≤ M·C/C_max`, M from the voltage bounds; MVA polygon on the capacity column | yes (LP relaxed / MIP with `integer_expmod`) |
| Reconductoring (impedance change) | candidate `Line` with `replaces` (`opendss2gtopt --line-candidates replace`) | built: the old section's drop rows relax and its polygon shrinks to zero; alternatives of one section are exclusive | yes |
| Substation transformer upgrade | expansion modules on the transformer `Line` | MVA polygon bounded by the capacity column | yes |
| Voltage regulator / OLTC | `tap_ratio_min`/`tap_ratio_max` on the transformer line; a new regulator is a `replaces` alternative with a tap range (`--regulators K`) | exact continuous tap (`y = w_a/t²`), or `tap_steps` discrete positions (one binary each) | yes |
| Capacitor banks | Bus `shunt_q` (fixed, `B·\|V\|²`) or a `capacitor_array` bank (`--capacitors K`) | reactive balance; bank steps `n·q_step·vmin²` (never above the physical support) | yes: fixed, switched (integer steps) and investment |
| Inverter var support | Generator `qmin`/`qmax` or `power_factor` | reactive balance | operation yes; not tied to the expanded capacity |
| DER / PV hosting capacity | candidate `Generator` with zero cost and a profile | voltage band + MVA polygon bind the build | yes (`opendss2gtopt --study hosting`) |
| BESS non-wires alternative | candidate `Battery` (energy expansion, fixed power) | active balance (unity pf) | yes; reactive output of the BESS: no |
| Demand response | `Demand` with `fail_segments` / elastic demand | active and reactive balance | yes (no dedicated DR candidate) |
| Switches, reconfiguration, radiality | `Line.switchable` (binary status per stage) and `model_options.ldf_radiality` | open: drop relaxed, polygon at zero; spanning-forest rows (single-commodity flow) | yes |
| Reliability (EENS/SAIDI/SAIFI) | `model_options.reliability_mode = "radial_flow"`, Line `failure_rate`/`length`/`repair_time`/`switching_time`, Demand `customers`, one `ReliabilityZone` (EENS cost, linear or five-zone incentive) | linear FMEA of the radial topology (Jooshaki et al. TSG 2020): fictitious load/customer flows on the spanning-tree parent binaries; no back-feeding through tie lines yet | yes (radial networks; switch placement later) |
| Losses valuation | active-power loss modes of `use_line_losses` at the energy price | not in the voltage/Q rows | yes (P losses only) |

### Numerics: per-area power base

Feeder columns are 1e-3..1e1 MW against 1e2..1e3 MW in transmission, and
the voltage-drop coefficients `kr = 2r/V²`, `kx = 2x/V²` [1/MW] sit far
from 1.  `model_options.power_scale_mode = "area"` (default `off`) gives
each LinDistFlow area (connected set of zone buses) the column scale
`s_a = 1/median(|kr| + |kx|)`, rounded to a power of two and clamped to
[1e-4, 1e3], on its power columns (line P/Q flows, segments and losses,
generation, load, battery flows; a boundary transformer takes
`max(s_a, 1)`), through per-element `variable_scales`.  Scalar bound
sentinels of the area (e.g. an import source `pmax = ±1e4`) are clamped
to 100× the area load + finite generation.  Only columns are scaled, so
the LP is an exact change of variable: objective, LMPs (bus-balance
duals in $/MWh) and outputs (MW) are unchanged.

Measured (HiGHS, exact kappa, default equilibration; matrix range =
log10 max/min |A| of the LP sent to the solver):

| Case | off: range / kappa | area: range / kappa | Note |
|---|---|---|---|
| 3 MW feeder behind a 100 MW bus (unit test) | 3.19 | 2.24 | s_a = 128 |
| IEEE 123 (`opendss2gtopt`, s_a = 64) | 6.36 / 2.3e3 | 8.17 / 4.7e3 | min entry = line-charging `shunt_q·w` (4e-7) in the Q balance, which the Q-column scale pushes down by s_a; without those entries 5.40 → 4.22 |
| `cases/ldf_tiny` | 4.49 / 4.2e2 | 6.29 / 1.0e4 | same shunt effect; loss-link floor unchanged (4.31) |
| `cases/ldf_vad3` (MIP) | 2.11 | 2.07 | |

So the mode fixes the drop-row spread, but on converter feeders the
tiny line-charging shunts then set the range; drop or merge them
(source impedance / shunt entries) before turning it on.  It
relies on row equilibration (default) to balance the feeder rows:
with `equilibration_method = none` the range grows.

### Survey references

[1] P. S. Georgilakis and N. D. Hatziargyriou, "A review of power
distribution planning in the modern power systems era: Models, methods
and future research," *Electric Power Systems Research*, vol. 121,
pp. 89-100, 2015. doi:10.1016/j.epsr.2014.12.010,
<https://doi.org/10.1016/j.epsr.2014.12.010>

[2] G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, "Joint expansion
planning of distributed generation and distribution networks," *IEEE
Trans. Power Syst.*, vol. 30, no. 5, pp. 2579-2590, 2015.
<https://doi.org/10.1109/TPWRS.2014.2364960>

[3] G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, "Multistage generation
and network expansion planning in distribution systems considering
uncertainty and reliability," *IEEE Trans. Power Syst.*, vol. 31, no. 5,
pp. 3715-3728, 2016. <https://doi.org/10.1109/TPWRS.2015.2503604>

[4] G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, "Distribution network
expansion planning with an explicit formulation for reliability
assessment," *IEEE Trans. Power Syst.*, vol. 33, no. 3, pp. 2583-2596,
2018. <https://doi.org/10.1109/TPWRS.2017.2764331>

[5] M. Jooshaki et al., "An enhanced MILP model for multistage
reliability-constrained distribution network expansion planning," *IEEE
Trans. Power Syst.*, vol. 37, no. 1, pp. 118-131, 2022 (CC BY).
<https://doi.org/10.1109/TPWRS.2021.3098065>; open copy:
<https://acris.aalto.fi/ws/portalfiles/portal/78143418/ELEC_Jooshaki_etal_An_Enhanced_MILP_Model_IEEE_TPWRS_2021.pdf>

[6] M. Asensio, P. Meneses de Quevedo, G. Muñoz-Delgado, J. Contreras,
"Joint distribution network and renewable energy expansion planning
considering demand response and energy storage - Part I: Stochastic
programming model," *IEEE Trans. Smart Grid*, vol. 9, no. 2,
pp. 655-666, 2018. <https://doi.org/10.1109/TSG.2016.2560339>
(Part II: <https://doi.org/10.1109/TSG.2016.2560341>)

[7] I. Laamanen, S. Repo, T. Stetz, "Active network management
integration in expansion planning of active distribution networks: A
comprehensive review," *IEEE Access*, 2026 (CC BY).
<https://doi.org/10.1109/ACCESS.2025.3650636>

[8] CNE, Res. Exenta N° 221 (2023), *Bases Técnicas Definitivas del
Estudio de Costos de Componentes del VAD, cuadrienio 2024-2028*.
<https://www.cne.cl/wp-content/uploads/2023/05/RE-CNE-N°-221-Aprueba-BT-Definitivas-VAD-24-28.pdf>

[9] Ley N° 21.194 (Dec. 21, 2019), "Rebaja la rentabilidad de las
empresas de distribución y perfecciona el proceso tarifario de
distribución eléctrica."
<https://www.cne.cl/wp-content/uploads/2020/01/LEY-21194_21-DIC-2019-1Ley-corta-Distribución.pdf>

[10] CNE, VAD 2024-2028 process page and Res. Exenta N° 58 (2026),
*Informe Técnico Preliminar v2*.
<https://www.cne.cl/tarificacion/electrica/valor-agregado-de-distribucion/vad-2024-2028/>,
<https://www.cne.cl/wp-content/uploads/2026/01/RE-CNE-N58-2026-Aprueba-ITPv2-VAD-24-28.pdf>

[11] Ofgem, *RIIO-ED2 Final Determinations - Core Methodology Document*,
Nov. 2022.
<https://www.ofgem.gov.uk/sites/default/files/2022-11/RIIO-ED2%20Final%20Determinations%20Core%20Methodology.pdf>

[12] Ofgem, *RIIO-ED2 Final Determinations - Overview Document*, Nov.
2022.
<https://www.ofgem.gov.uk/sites/default/files/2022-11/RIIO-ED2%20Final%20Determinations%20Overview%20document.pdf>

[13] Ofgem, *Review of RIIO-ED2 Load Related Expenditure volume drivers
- decision*, Jun. 2026.
<https://www.ofgem.gov.uk/sites/default/files/2026-06/LRE-VD-review-consultation-decision.pdf>

[14] EPRI, *Integration of Hosting Capacity Analysis into Distribution
Planning Tools*, Product 3002005793, Jan. 2016.
<https://restservice.epri.com/publicdownload/000000003002005793/0/Product>

[15] K. Horowitz, F. Ding, B. Mather, B. Palmintier, *The Cost of
Distribution System Upgrades to Accommodate Increasing Penetrations of
Distributed Photovoltaic Systems on Real Feeders in the United States*,
NREL/TP-6A20-70710, 2018. <https://doi.org/10.2172/1432760>

[16] J. Keen, J. Giraldez, E. Cook, A. Eiden et al., *Distribution
Capacity Expansion Planning: Current Practice, Opportunities, and
Decision Support*, NREL/TP-6A40-83892, 2022.
<https://doi.org/10.2172/1898008>

[17] LBNL/NARUC, *Non-Wires Alternatives: Best Practices* (slides,
2023).
<https://eta-publications.lbl.gov/sites/default/files/2023_naruc_bode_nwa_best_practices_final.pdf>

[18] L. Rodriguez-Garcia, G. Barbose, S. Forrester, M. Blonsky, M. Heleno,
"Estimating the impact of tariff-driven behind-the-meter storage
operation on distribution grid investments," *Energy Reports*, vol. 16,
2026. <https://doi.org/10.1016/j.egyr.2026.109531>

[19] CPUC, Decision 18-02-004 (R.14-08-013), *Distribution Investment
Deferral Framework*, Feb. 2018.
<https://docs.cpuc.ca.gov/PublishedDocs/Published/G000/M209/K858/209858586.PDF>

[20] CPUC, *Distribution Planning* (DRP/IDER/DIDF overview page).
<https://www.cpuc.ca.gov/industries-and-topics/electrical-energy/infrastructure/distribution-planning>

[21] K. Horowitz, *2019 Distribution System Upgrade Unit Cost Database*,
NREL, 2019. doi:10.7799/1491263, <https://doi.org/10.7799/1491263>
(OSTI record: <https://www.osti.gov/biblio/1491263>)

## VAD: the Chilean distribution tariff study

The *Valor Agregado de Distribución* (VAD) is the regulated remuneration
of Chilean distribution companies. Every four years the Comisión Nacional
de Energía (CNE) computes it from a cost study of an *empresa modelo*: a
hypothetical company, built from scratch, that serves the real customers
of a reference company at minimum efficient cost. This section summarises
the legal frame, the 2024-2028 process and its key parameters, and maps
them to the feeder-level LinDistFlow expansion model in gtopt. Every
number cites a public source; items marked *(not verified)* could not be
confirmed in a primary document.

### Legal frame

- **Components (LGSE art. 182).** The VAD rests on model companies and
  includes (i) fixed costs of administration, billing and customer
  service, independent of consumption; (ii) average distribution
  losses of power and energy; and (iii) standard costs of investment,
  maintenance and operation per unit of power supplied. Annual
  investment cost uses the *valor nuevo de reemplazo* (VNR) of
  facilities adapted to demand, their useful life, and the discount
  rate of art. 182 bis [4].
- **Discount rate (art. 182 bis, added by Ley 21.194 of 2019).** The CNE
  computes the rate every four years. It is applied **after taxes**, as
  risk-free rate + market risk premium x systematic risk (CAPM), and
  must lie **between 6 % and 8 %**. Before the reform it was a fixed
  10 % real per year [1]. For 2024-2028 the CNE's consultant estimated
  5.56 % (beta 0.507, MRP 6.86 %, Rf 2.08 %) [5], below the floor, so
  the bases fix **6.00 % after taxes** [3], [4]. The 2020-2024 process
  also landed on the floor (5.15 % computed, 6.00 % applied) [5].
- **Empresa modelo (art. 183, as rewritten by Ley 21.194).** Efficiency
  must respect the real company's constraints: customer location and
  demand, the technical norms (security and quality), the street layout
  and physical obstacles, the penetration speed of new technologies,
  regulatory changes in quality standards, and vegetation [1].
- **Áreas típicas (art. 225 m).** Areas where the cost of service and
  the customer density per km of network are similar; an area may
  include one or more companies [1]. For 2024-2028 the CNE fixed 12
  áreas típicas (ATD), each with one reference company (ATD 1 Enel
  Distribución, 2 CGE, 3 Chilquinta, 4 SAESA, 5 Frontel, ... 12
  Coelcha) [4], [14].
- **Process (art. 183 bis).** Citizen-participation registry, bases
  técnicas preliminares / corregidas / definitivas (with discrepancies
  to the Panel de Expertos), a cost study tendered by the CNE and
  supervised by a committee of companies, Ministry and CNE (at most 8
  months), a CNE *informe técnico preliminar* within 3 months,
  observations, corrected report, Panel discrepancies (the Panel can
  only pick final values per cost category), then the *informe técnico
  definitivo* and tariff formulas sent to the Ministry, which issues
  the decree [1].

### The 2024-2028 process

| Step | Document | Ref |
|------|----------|-----|
| Áreas típicas | RE 499 (30-06-2022), rectified by RE 589 | [2], [14] |
| Bases técnicas definitivas | RE 221 (29-05-2023) | [3] |
| Discount-rate study | ATAINVER, *Informe Final*, 30-08-2022 | [5] |
| Cost-study committee | RE 535 (07-11-2023) | [2] |
| Consultant final report | v3 delivered 22-07-2025 | [4] |
| Informe técnico preliminar | RE 626 (10-10-2025), annulled | [2] |
| Informe técnico preliminar v2 | RE 58 (30-01-2026) | [4], [15] |
| Informe técnico definitivo, decree | not found on the CNE page | [2] |

Key study settings from the bases: base year 2022; planning horizon
2023-2037 (15 years); tariff horizon 2024-2028; discount rate 6.00 %
after taxes [3]. The network is designed "from zero" minimising total
cost over the 15-year horizon, in two stages: first an efficient base
network, then the extra investment needed to meet the quality norm
(NTD) [4]. Losses are valued at the energy and power price at the entry
of the distribution system from the *Decreto de Precios de Nudo
Promedio* in force at 31-12 of the base year, without the art. 157
adjustments [3].

### What the model company optimises

In planning-model terms the empresa modelo network is the solution of

    min  sum_t  [ aVNR_t + COyM_t + C_loss_t ]
    s.t. serve the projected demand of every customer,
         voltage regulation and quality limits of the NTD,
         technical norms (RPTD pliegos), standard design modules,

where `aVNR_t` is the annuity of the VNR (capital recovery factor at the
6 % rate over each asset group's life), `COyM_t` the efficient
operation, maintenance and administration cost, and `C_loss_t` the
technical losses valued at node prices [3], [4]. Design choices the
consultant must evaluate include conductor section, pole spans,
reactive compensation, on-load or off-load tap changers, transpositions,
feeder transfers, backup generation, protected or underground network,
and the number and location of distribution transformers and of
protection and switching devices [3]. Standard design modules include
1 km of MV/LV network by capacity and conductor, distribution
transformers with their LV network, capacitor banks with or without
automatic control, voltage regulators, and protection and switching
devices [3].

**Quality enters as a constraint, not as an ENS cost.** The ITP sizes
the additional investment needed to meet the NTD and explicitly does
not add the art. 16 B compensations to the model company's costs [4].
Those compensations (twice the energy not supplied, valued at the
*costo de racionamiento*) are paid by the real company for
unauthorised interruptions [13].

### Key parameters

| Parameter | Value | Ref |
|-----------|-------|-----|
| Discount rate | 6.00 % real, after taxes (law band 6-8 %) | [1], [3] |
| Life: bare / insulated conductor | 40 years | [3] |
| Life: protected conductor | 35 years | [3] |
| Life: electromechanical equipment (transformers, capacitors, regulators) | 30 years | [3] |
| Life: poles and structures, civil works | 50 years | [3] |
| Life: digital protections, meters | 15 years | [3] |
| Life: control and telecontrol | 10 years | [3] |
| Life: land, easements, intangibles, working capital | perpetual | [3] |
| MV voltage regulation, high/medium density | +/-6 % | [6] |
| MV voltage regulation, low/very low/extremely low density | +/-8 % | [6] |
| LV voltage regulation, high/medium / lower densities | +/-7.5 % / +/-10 % | [6] |
| SAIDI limit from 2026 (h/yr), density A/M/B/MB/EB | 5 / 7 / 9 / 11 / 14 | [6] |
| SAIFI limit from 2026 (1/yr), density A/M/B/MB/EB | 3.5 / 4.5 / 5.5 / 6.5 / 7 | [6] |
| Average node price (PNP), SEN, 1st half 2027 (ITP) | 97.888 USD/MWh | [9] |
| PNP power, Enel Distribución | 12.31 USD/kW-month | [9] |
| Short-run node price, Quillota 220 kV (DS 16T/2026) | 52.970 USD/MWh, 9.95 USD/kW-month | [9] |
| Short-duration outage cost (CFCD), SEN, Aug-2026 | 13.73 USD/kWh | [7] |
| Long-duration outage cost (CFLD), SEN, depth 0-5 % | 795.11 USD/MWh | [7] |

Results of the ITP v2 [4] give useful scale checks (MM CLP of Dec of the
base year; ratios are unit-free):

- Annuity of electrical-installation investment over VNR (base +
  quality), base year 2022: 6.68 % (ATD 1) to 6.97 % (ATD 5). At 6 %
  this is a weighted life of about 39 years.
- Quality-driven VNR as a share of total network VNR: 3.0 % (ATD 1,
  dense urban) to 33 % (ATD 5, rural Frontel).
- COyM over network VNR: 4.6 % (ATD 1) to about 30 % (ATD 9). This
  COyM includes administration, so it is not a pure maintenance rate.
- VAD per kW of peak demand of the whole distribution system (VADSD),
  2024: 73,376 CLP/kW-yr (ATD 1) to 640,507 CLP/kW-yr (ATD 12).

The CFCD is re-indexed at each tariff process: 8.79 USD/kWh in March
2026 [8], 13.73 USD/kWh from August 2026 after the new 2026 outage-cost
study [7], [16].

### Public unit costs for the demo

The CNE's VAD unit prices (ITP annex 3-7, built on the SEC VNR) are not
published as a downloadable table on the process page [2], [4]. The
demo therefore uses a small set of public numbers (`vad_params.json`):

- **MV overhead lines (Chile).** CNE-approved values of 23 kV lines in
  Aysén, USD of Dec 2020: 1,072,678 USD for 21.6 km (49,661 USD/km)
  and 633,420 USD for 8 km (79,178 USD/km); a new 9 km, 9 MVA 23 kV
  circuit at 438,822 USD (48,758 USD/km) [10]. Conductor section is
  not stated.
- **HV/MV substation (Chile).** New 66/13.2 kV transformer of at least
  16 MVA with on-load tap changer, both bays and a 13.2 kV bar with
  four feeder bays: 5,885,691 USD, 33-year life (about 368 kUSD/MVA);
  reference COMA 5.46 % of VI per year (zonal system F; 4.70 % in
  system C) [11].
- **Feeder equipment (United States, labelled international).** 2017
  USD low/mid/high: 300 kvar three-phase capacitor 6,000 / 8,290 /
  10,700; new 12 kV line regulator 150,000 / 166,000 / 183,000; new
  three-phase 100 kVA overhead transformer 15,600 / 32,500 / 49,300;
  50 kVA 10,400; LTC added to a substation transformer 310,000 [12].

### One rate: the regulated VAD rate as the social rate

The VAD study uses ONE rate, the regulated rate of LGSE art. 182 /
182 bis for the current process (6.00 % real after taxes, VAD 2024-2028,
CNE RE 221/2023, [1], [3]), for both the VNR annuities of every
candidate and the discounting of the horizon.  In gtopt the rate is
`simulation.annual_discount_rate` and no candidate sets `wacc`, so
every annuity falls back to the social rate
(`opendss2gtopt --study vad` writes the case that way).  The empresa
modelo is, by construction, remunerated at the regulated rate: there is
no private-investor rate distinct from the planning rate, so the
private-rate (financing) wedge of
[investment economics](investment-economics.md#7-social-vs-private-discount-rates)
is zero by construction and no private-investor evaluation is run for
VAD cases.

### Mapping VAD concepts to the planning model

| VAD concept | gtopt / LinDistFlow concept |
|-------------|-----------------------------|
| VNR (valor nuevo de reemplazo) of a module | overnight capex of a candidate element (line, transformer, capacitor, DER, BESS) |
| Vida útil per asset group | economic life used for the annuity |
| Tasa de actualización (art. 182 bis, 6 %) | the single social rate `simulation.annual_discount_rate`; annualised capex = CRF(6 %, life) x VNR; no per-candidate `wacc` |
| COyM | fixed O&M as % of capex per year (or per-element fixed cost) |
| Pérdidas medias de energía y potencia | I^2 R loss term valued at the energy price (PNP) plus peak-loss kW at the power price |
| Calidad de suministro (NTD SAIDI/SAIFI) | reliability constraint; in a pure LP, a proxy via ENS / demand curtailment cost (CFCD or CFLD) |
| Regulación de tensión (NTD) | bus voltage bounds, e.g. 0.94-1.06 p.u. (MV, dense) |
| Área típica | representative feeder (IEEE 34 / 123 bus) with density-class parameters |
| Demanda de dimensionamiento | peak-block demand of the planning horizon |
| Horizonte de planificación 15 años | multi-stage expansion horizon |
| Módulos estándares de diseño | discrete candidate sizes (conductor sections, kVA, kvar steps) |
| Holguras por indivisibilidad | integer build variables (MIP) |

### VAD área típica demo (IEEE 34 and IEEE 123)

`opendss2gtopt --study vad` on the IEEE 34-bus (long rural 24.9 kV
feeder) and IEEE 123-bus (urban 4.16 kV feeder) test feeders: demand
grown ×1.6 to the dimensioning year, 24 hourly blocks of the peak day,
NTD band 0.94-1.06 p.u. on every bus, one 6 % rate (social rate, no
`wacc`), PNP 97.888 USD/MWh for energy and losses, CFLD
795.11 USD/MWh for unserved energy, 23 kV line VNR 49,661 USD/km,
substation 367,856 USD/MVA (also used, as an assumption, for every
other transformer), BESS 400 USD/kWh (assumption).  Candidates: a
parallel circuit on every section, transformer upgrades in two modules,
a 4-hour BESS at the feeder end.  Solver HiGHS 1.16, one thread, on a
shared 20-core host (times are indicative); LP by barrier, MIP with
`integer_expmod` and relative gap 1e-3.  The demand is hard
(`opendss2gtopt --serve-all-demand`, `Demand.forced`): every plan
serves the whole load.  The AC check
writes the solved case (built candidates, taps, dispatch) with
`gtopt2opendss` and runs the OpenDSS AC power flow at the peak block.

The study runs as a pipeline (the driver is a short script over
`opendss2gtopt`, gtopt and `gtopt2opendss`):

1. **LP** of the full candidate set (fractional builds).
2. **Shortlist**: keep the candidates the LP builds above 5 % of their
   size, plus one hop of neighbours; drop the rest.
3. **MIP** on the shortlist.
4. **AC check** of the MIP plan in OpenDSS at the peak block.
5. **Tighten**: where the AC voltage falls below the band, raise that
   bus's `vmin_pu` by the LinDistFlow-minus-AC gap (+0.001 p.u.;
   `gtopt2opendss --tighten`), re-solve the LP on the tightened band,
   re-shortlist from the full candidate set, and solve the MIP again
   (iteration `it1`).

| Case | LP time | LP obj | MIP time (it0 / it1) | MIP obj (it1) | Built (MIP it1) | AC max \|ΔV\| it0 / it1 | AC min V it0 / it1 |
|------|--------:|-------:|---------------------:|--------------:|-----------------|-------------------------:|-------------------:|
| IEEE 34 VAD | 6 s | 7,375 | 73 s / 57 s | 8,451 | 4 heavier sections on the trunk (L5, L9, L27, L32), 0.25 MVAr capacitor at 890 | 0.072 / 0.012 | 0.868 / 0.952 |
| IEEE 123 VAD | 20 s | 13,353 | 561 s / 617 s | 13,744 | 21 heavier sections | 0.0015 / 0.0015 | 0.9385 / 0.941 |
| IEEE 34 hosting | 2 s | 1,845 | 2 s | 1,845 | 3.4 MW (LP) / 3.5 MW (MIP) PV at 890 | 0.012 / 0.014 (LP / MIP) | 0.936 |
| IEEE 123 hosting | 13 s | 17,432 | 10 s | 17,432 | 0.54 MW (LP) / 0.6 MW (MIP) PV at 610 | 0.0014 / 0.0018 (LP / MIP) | 0.939 |

No case sheds load.  One tightening pass brings IEEE 34 from 0.868 to
0.952 p.u. in the AC check (the long 24.9 kV feeder with its 4.16 kV
end at bus 890, where LinDistFlow was 0.07 p.u. optimistic); IEEE 123
is already inside the band at `it0` (0.9385 against 0.94, within the
0.001 p.u. tolerance after `it1`).  The hosting rows are single-pass
runs (no tightening).

**Scaling** (same VAD study on the synthetic radial feeders of
`opendss2gtopt.feeders.synthetic_feeder_dss`, 12.47 kV, 24 blocks, 16
loss segments, series sections merged (`--reduce`); LP by barrier,
one thread; MIP with hard demand and discrete taps, relative gap 1e-2,
one pass without AC tightening).  The MIP runs on the safe shortlist
(`expansion.feasible_shortlist`, capacitors and taps kept): before the
MIP, the shortlist with every candidate built is solved once; if that
integer point is infeasible the shortlist widens by one hop, up to the
full candidate set.  The IEEE 123 row is HiGHS 1.16, the final
validation:

| Feeder | Buses / lines (incl. candidates) | LP obj [USD/day] | Shortlist (dropped / hops) | MIP obj [USD/day] |
|-------:|---------------------------------:|-----------------:|---------------------------:|------------------:|
| IEEE 123 | 133 / 250 | 13,353 | — | 13,745 (HiGHS, 561 s) |
| synth 251 | 225 / 449 | 23,194 | 132 / 1 | 23,466 |
| synth 501 | 445 / 889 | 23,549 | 263 / 1 | 24,182 |
| synth 1,001 | 884 / 1,767 | 24,412 | 0 / full set | not finished |

The all-built check is cheap (one MIP that is in fact a fixed-design LP
with discrete taps).  On synth 251 the full-candidate MIP gives
23,463 USD/day: the shortlist costs 0.014 % and solves much faster.

*Why the plain shortlist was infeasible.*  An earlier run of this table
(LP-fraction shortlist only) handed the solver an integer-infeasible
MIP at 251 buses.  The LP relaxation of the big-M
replacement disjunction lets a fractional α relax both the old and the
new drop row, so the LP holds the voltage band with almost no reactive
support: it builds none of the capacitors, the shortlist drops them,
and no integer combination of the remaining circuits and discrete taps
holds the band.  The same shortlist with every candidate built is
infeasible; the full set with every candidate built is feasible, but
not once its capacitors are removed.  Two remedies, both
opt-in: keep the reactive candidates in the shortlist and verify the
all-built point (above), and the hull form of the disjunction
(`model_options.ldf_disjunction = "hull"`), whose LP keeps the
capacitors (n239 at 0.16, n246 at 0.08 of a bank on synth 251) and
lifts the LP bound from 23,194 to 23,212 USD/day (gap to the best known
integer plan 1.15 % → 1.07 %).

| synth 251 | LP bound | Shortlist | MIP obj |
|-----------|---------:|-----------|--------:|
| big-M, reactive kept | 23,194 | 132 dropped, hops 1 | 23,466 |
| hull, reactive not forced | 23,212 | 133 dropped, hops 1 | 23,543 |
| full candidate set (big-M) | 23,194 | — | 23,463 |

On synth 501 the hull LP bound is 23,587 against 23,549 USD/day and
the LP builds whole capacitor banks (n500 at 1.0, n498 at 0.49).
Without forcing the reactive candidates, the hull shortlist fails the
all-built check and widens to the full set; the MIP on that set is
much slower and gives 24,076 USD/day, 0.44 % below the big-M shortlist
plan (24,182 USD/day).  The hull buys a tighter bound and a shortlist
that sees the reactive needs; it does not, by itself, speed up the MIP
on these feeders.

Objectives are USD per peak day (annuities and COyM per 24 h, energy at
PNP).  No case builds the BESS at 400 USD/kWh: on these feeders
reconductoring is the cheaper way to hold the voltage band.  The
Phase 2 numbers of an earlier version of this page predate a fix to
the LP row assembly and the hard-demand option; they are superseded.

Findings:

- **MIP is the study; the LP is a bound and a filter.**  The LP
  relaxation builds a few percent of many candidates and has no AC
  image; its objective is a valid lower bound (3-13 % below the MIP
  here) and its fractions pick the shortlist the MIP solves.
- **AC agreement.**  LinDistFlow neglects the series losses in the
  voltage rows, so it is optimistic at the far end of heavily loaded
  laterals: 0.0015 p.u. on IEEE 123, 0.07 p.u. at the 4.16 kV end of
  IEEE 34.  One AC-informed tightening pass (`gtopt2opendss --tighten`)
  closes the gap; a successive-LP voltage correction is the
  alternative.
- **Losses need several segments.**  gtopt's default single loss
  segment is the secant at the full rating and overstates the losses
  of long rural feeders several-fold; `opendss2gtopt` writes
  `loss_segments = 16` for LinDistFlow cases.
- **Hosting.**  The PV hosting limit at the end of IEEE 34 is about
  3.5 MW (voltage rise at the 24.9 kV end), at bus 610 of IEEE 123
  about 0.6 MW (regulator and lateral limits).

### Multi-year VAD: SDDP and the cascade

The peak-day study above has one stage and one phase.  A multi-year
study (the 15-year VAD horizon) has one PHASE per year: installed
capacity (`capainst`, `capacost`) is an SDDP state variable across
phases (`source/capacity_object_lp.cpp`), so `method = "sddp"` solves
the expansion year by year and `method = "cascade"`
([cascade](cascade.md)) can start from simpler models.
`opendss2gtopt-vad-cascade` (`opendss2gtopt.vad_cascade`) writes such
a case from a peak-day VAD case: years × typical days (one stage per
day, block durations = day weights), demand growth per year, every day
of year *y* discounted at (1 + r)^-y, one phase per year (or one phase
for the monolithic reference), and the cascade presets below.

**Which levels are relaxations.**  A level whose cost-to-go is never
above the next level's (`Q_coarse(x) ≤ Q_fine(x)` for every capacity
state `x`) gives cuts that stay valid at the finer level, so they can be
inherited forever (`inherit_optimality_cuts: -1`); otherwise they must
be forgotten (`N > 0`).

| Coarser level → finer level | Relaxation? | Why |
|-----------------------------|-------------|-----|
| LP-relaxed builds, taps, steps, switches (`continuous_phases: "all"`) → integer | yes | the integer feasible set is a subset; cuts of the LP are valid but weaker (the big-M disjunction relaxes badly; `ldf_disjunction: "hull"` tightens it) |
| transport (`network_model: "dc"`, `use_kirchhoff: false`) → LinDistFlow | yes | \|P\| ≤ S is looser than the MVA polygon; no voltage band, no Q balance |
| LinDistFlow without losses (`line_losses_mode: "none"`) → with PWL losses | yes while the flows run downstream | the losses only add load; with reverse flow (PV) or negative prices a lossless level is not guaranteed to be below |
| laterals pruned (`prune_laterals`) → full feeder, both lossless | yes, exact | trunk flows and voltages are unchanged; the lateral limits, voltage limits and candidates disappear |
| laterals pruned, with losses | yes while flows run downstream | the lateral losses vanish from the trunk load |
| series sections merged (`--reduce-series`) | exact (same model) | the merged bus has nothing attached; its voltage lies between its neighbours |
| equivalent impedance of a merged lateral (Kron / `gtopt-net reduce` clustering) | **no** | an equivalent impedance can over- or under-state the voltage drop; forget its cuts |
| continuous taps → discrete taps; fewer → more `ldf_vmin_margin` | yes | a subset / a tighter band |

A level without voltage limits is a valid but weak relaxation: in VAD
the voltage band, not the thermal rating, drives most reconductoring and
all the capacitors and regulators, so a transport level under-invests
and its cuts only bound the energy, loss and substation part of the
cost-to-go.  Its value is a cheap first cut set, not a plan.

**Level options are cumulative.**  A cascade level merges its
`model_options` onto the previous level's effective options, not onto
the base case: a final MIP level that does not restate
`line_losses_mode` keeps the `"none"` of a lossless level before it
(observed: IEEE 123 then solves 1.6 % below the lossy monolithic
optimum).  The `vad_cascade` presets restate `network_model`,
`use_kirchhoff`, `line_losses_mode`, `continuous_phases` and `lossless`
on every level (`lossless = true` on the lossless LP levels, the case's
value, `false` by default, on `ldf_lp` and `mip`).

**Integer builds in the cuts.**  The SDDP backward pass on a cell with
integer columns gives an uncertified cut unless
`sddp_options.integer_cuts_mode = "strengthened"` (LP-relaxation cut
with a Lagrangian intercept, valid and never looser).  Strengthened
cuts are valid lower bounds of the integer value function but not
tight: with integer builds the SDDP lower bound stays below the MIP
optimum, so the gap of the integer level is not expected to close to
the MIP gap; the forward pass (MIP per year) gives the upper bound.

**Single-period (peak-day) VAD.**  With one phase there is no state to
cut on: `method = "cascade"` (like `"sddp"`) falls back to the
monolithic solver on the base model and its levels are ignored
(`source/planning_method.cpp`).  The analogue of the
cascade there is the existing pipeline (LP of the full candidate set →
shortlist → MIP → AC check): an LP relaxation level that prunes
candidates and warm-starts the MIP, i.e. relax-and-fix over the
candidate set.

**Prototype results (IEEE 123, 5 years).**  Built with
`opendss2gtopt-vad-cascade`: 132 buses, 127 integer candidates
(reconductoring, 4 capacitors, discrete taps), 3 %/yr load growth, 6 %
discount, two typical days of 12 blocks each (peak, normal), 16 loss
segments, LinDistFlow with a 0.94 to 1.06 pu voltage band, solved
as a MIP.  SDDP uses `integer_cuts_mode = "strengthened"`, with no
apertures.  The cascade LP levels run up to 15 iterations and the
final MIP level 4.

| method | LB | UB | gap | iterations | plan |
|---|---|---|---|---|---|
| monolithic MIP (gap 1e-3) | – | 14.957 M | ≤ 0.1 % | – | 10 lines, all in year 1 |
| SDDP, MIP every year | 14.942 M | 14.977 M | 0.23 % (stalled from iteration 3) | 4 | 11 lines: 4 in y1, 3 in y3, 4 in y4 |
| cascade: lossless LDF LP → MIP | 14.942 M | 14.971 M | 0.20 % | 2 + 4 | 11 lines: 4 in y1, 7 in y3 |
| cascade: transport LP → lossless LDF LP → MIP | 14.942 M | 14.971 M | 0.20 % | 2 + 2 + 4 | same |
| cascade: pruned feeder (43 buses) LP → MIP | 14.942 M | 14.971 M | 0.20 % | 2 + 4 | same |

The LP levels converge in two iterations to the same bound (14.715 M,
the LP relaxation).  They save the first, cut-free MIP forward pass:
the MIP level starts at a 1.3 % gap instead of 79 %, so the cascade
finishes clearly ahead of plain SDDP.  Whatever the LP level, the final
MIP level reaches the same bound.  The pruned L0 is several times faster
than the full-feeder L0 and passes its cuts without loss,
because `prune_laterals` keeps the uids.  The integer lower bound
stalls at 0.10 % below the monolithic optimum: strengthened cuts are
valid but not tight.  Both decompositions spread the builds over the
years, where the monolithic optimum builds them all in year 1.  Their
upper bounds are 0.10 % (cascade) and 0.13 % (SDDP) above the
monolithic optimum.  The prototype therefore shows no faster or
better plan than the monolithic MIP at this size.

**Larger feeder (synth251, 5 years).**  The same build on a synthetic
feeder with 225 buses, 449 lines and 230 integer candidates.  The
pruned feeder of the third cascade has 63 buses and 68 candidates.  The
settings are as for IEEE 123, except for the monolithic gap.  The
monolithic MIP was run with `mip_gap = 1e-2`, because it does not
finish in reasonable time at 1e-3.  SDDP runs 6 iterations and the
final MIP level of the cascade runs 4.

| method | LB | UB | gap | iterations | builds (y1/y2/y3/y4/y5) |
|---|---|---|---|---|---|
| monolithic MIP (gap 1e-2) | – | 26.187 M | ≤ 1 % | – | 59 (39/10/7/3/0) |
| SDDP, MIP every year | 26.058 M | 26.165 M | 0.41 % (stalled from iteration 3) | 6 | 45 (10/5/7/15/8) |
| cascade: lossless LDF LP → MIP | 26.053 M | 26.155 M | 0.39 % | 2 + 4 | 53 (15/18/2/10/8) |
| cascade: pruned feeder (63 buses) LP → MIP | 26.053 M | 26.169 M | 0.44 % | 2 + 4 | 61 (15/20/4/10/12) |

At this size the decompositions win.  All three find a cheaper plan
than the monolithic MIP: the best one, from the full-feeder cascade, is
0.12 % cheaper, in a fraction of the monolithic run time.  Their lower
bounds certify that the monolithic plan is within 0.50 % of the
optimum, which its own 1 % gap does not.  The LP levels again converge
in two iterations to the LP relaxation (25.337 M).  The pruned L0 is
again faster than the full-feeder L0.  Its 8 cuts are passed on
to the MIP level, which starts at a 3.6 % gap instead of 78.9 %.  Here
that saves less than on IEEE 123, because plain SDDP is already at
3.0 % after its second iteration.  The cascade and SDDP reach their
final bound after about the same time, and the integer lower
bound then stalls 0.4 % below the best plan, as on IEEE 123.  The
first MIP iteration dominates the run time in every decomposition.

### AC feasibility of the LinDistFlow dispatch

LinDistFlow drops the `(r² + x²)ℓ` term and books losses through a
piecewise model, so its voltages are an approximation.  With
`model_options.ldf_ac_check = "report"` gtopt runs its in-process AC
power flow (`include/gtopt/ac_power_flow.hpp`; it matches OpenDSS to
better than 1e-6 p.u. on these feeders) on every block of the solved
dispatch; `"slp"` feeds the AC drop offsets, losses and capacitor
`|V|²` back into the rows and re-solves (formulation
[§5.6 bis](../formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)).
Base feeders (one block, `vmin/vmax` 0.9/1.1 p.u.,
`tie_line_losses = true`), HiGHS 1.16:

In the mixed per-zone model `ldf_ac_check` covers the LinDistFlow
areas only, each from its own reference (`reference_voltage` /
`reference_theta`) bus; the DC transmission zone is not part of it.
`ac_check = "report"` with `ac_check_lindistflow = "system"` solves
one AC power flow of transmission and distribution together, the
boundary transformers at their solved taps (see
[monolithic.md §4.6](monolithic.md#46-ac-validation-of-the-dc-dispatch-ac_check)).
The literature case `cases/itdep36_c1` (Garver 6-node DC transmission
with two 15-node LinDistFlow systems, Muñoz-Delgado et al. 2021) is its
end-to-end test (`e2e_itdep36_c1_ac_system`: 11 of 12 blocks converge;
block 3 has no AC solution at the lossless LP dispatch, Newton
collapsing at n6), and `cases/aysen_sea` its large one.

| Feeder | Mode | LP solves | Objective [$] | max \|V_LDF − V_AC\| [p.u.] | Wall [s] |
|--------|------|----------:|--------------:|-----------------------------:|---------:|
| IEEE 13 | report | 1 | 783.15 | 2.8e-3 | 0.98 |
| IEEE 13 | slp | 8 | 786.37 | 4.0e-7 | 1.52 |
| IEEE 34 | report | 1 | 103.29 | 1.2e-2 | 1.52 |
| IEEE 34 | slp (undamped) | 21 | 100.87 | 6.7e-3 (cycles) | 2.08 |
| IEEE 34 | slp, damping 0.5, trust region 0.01 | 29 | 101.47 | 3.9e-5 | 2.94 |
| IEEE 123 | report | 1 | 800.48 | 1.2e-3 | 2.38 |
| IEEE 123 | slp | 4 | 817.20 | 4.0e-8 | 1.13 |

- The undamped SLP converges on IEEE 13 and 123 but cycles between
  LP vertices on IEEE 34 (the longest feeder, voltages down to
  0.78 p.u. behind its regulators); `ldf_slp_damping = 0.5` with
  `ldf_slp_trust_region = 0.01` p.u.² converges.
- The SLP stops at a fixed point, not at an AC optimum: on degenerate
  LPs different solvers or trust regions reach different fixed points
  (IEEE 123: 817.20 here, 806.24 with another solver), all
  AC-consistent.
- `ldf_calibrate = true` (Taheri, Gupta & Molzahn 2026) refits the
  drop coefficients per (line, stage) over the blocks; with a single
  block the per-block constant absorbs the whole residual, so it acts
  like the plain offset correction.  Its benefit needs multi-block
  horizons (unit test: 4 blocks).

### Formulation options: benchmarks

Every option is opt-in and leaves the default
LP unchanged.

**Radiality forms, validated against the literature.**  Minimum-loss
reconfiguration with every branch switchable (`Line.switchable`,
`ldf_radiality`), 64 secant segments for the P losses
(`line_losses_mode = piecewise`) and for the Q losses
(`ldf_q_loss_segments`), a 1 USD/kWh source and hard demand; the AC
losses are those of the chosen topology in a pandapower power flow.
Data: MATPOWER `case33bw` and `case136ma`.  Best-known values from
Cortés et al. (arXiv preprint 2411.11596, citing Borges et al. 2014).

| Case | Base AC loss | Opened branches | AC loss of the plan | Best known |
|------|-------------:|-----------------|--------------------:|-----------:|
| case33bw | 202.68 kW | 7, 9, 14, 32, 37 (all three forms) | 139.55 kW | 139.55 kW |
| case136ma | 320.36 kW | the same 21 branches (all three forms) | 280.19 kW | 280.14 kW |

The three forms reach the same topology; the spanning tree plus SCF
(`st_scf`) was the fastest, as in the preprint for systems of this size.
The 417-bus system of the preprint (581.57 kW) is not in MATPOWER or
pandapower and was not run.

**Like-for-like MIP options** (one shortlist per feeder, from the big-M
LP with the reactive candidates kept and the all-built check; relative
gap 1e-2):

| Variant | synth 251: LP bound | MIP obj | synth 501: LP bound | MIP obj |
|---------|--------------------:|--------:|--------------------:|--------:|
| default (big-M from the voltage band) | 23,193.9 | 23,465.9 | 23,550.6 | 24,181.8 |
| `ldf_big_m = circuit` | 23,193.9 | 23,458.8 | 23,550.6 | 24,091.8 |
| `ldf_disjunction = hull` | 23,212.0 | 23,463.2 | 23,588.7 | 24,076.3 |
| warm start, round (every LP-touched candidate built, solver repair) | 23,193.9 | 23,462.7 | 23,550.6 | 24,093.9 |
| warm start, dive (no sub-MIP) | 23,193.9 | 23,468.0 | 23,550.6 | 24,150.9 |
| circuit + round warm start | 23,193.9 | 23,461.6 | 23,550.6 | 24,078.6 |

At a 1 % gap the default stops first; the other variants spend longer
and stop at better plans (up to 0.44 % cheaper on synth 501, the hull),
so run times would not be a speed-up ranking anyway.  None of the options reaches
the 1 % gap faster on these feeders.  The circuit M does not tighten
them: for well-rated sections the largest circuit drop exceeds the
voltage-band M (about 0.24 p.u.²).  The hull raises the LP bound and
keeps the capacitors in the LP plan (the shortlist sees the reactive
need), and on synth 501 it gives the best plan.  The generic warm starts
(the UC-oriented `mip_start` pipeline) cost more than they save here.
The options stay opt-in; the defaults do not change.

**Mesh form** (`ldf_mesh_form = angle | cycle`, `ldf_loop_rows = auto`;
for the mixed case also `kirchhoff_mode` on the DC zone):

| Case | Form | Rows | Cols | Nonzeros | MIP obj |
|------|------|-----:|-----:|---------:|--------:|
| IEEE 123, ties 151–300 and 54–94 closed | angle | 46,272 | 114,432 | 302,424 | — |
|  | cycle | 45,456 | 113,592 | 300,936 | — |
| IEEE 123, the two ties switchable | angle | 23,184 | 57,217 | 303,480 | 19,208.557 |
|  | cycle | 22,776 | 56,797 | 304,248 | 19,208.557 |
| synth 251, 3 closed ties | angle | 82,944 | 212,664 | 554,880 | — |
|  | cycle | 81,504 | 211,200 | 555,096 | — |
| synth 501, 5 closed ties | angle | 164,760 | 421,320 | 1,100,904 | — |
|  | cycle | 161,376 | 417,912 | 1,105,344 | — |
| synth 251, VAD shortlist + 3 ties (candidates in loops) | angle | 65,442 | 144,224 | 886,718 | 23,236.7 |
|  | cycle | 63,270 | 142,988 | 897,782 | 23,263.9 |
| two synth 251 feeders under a 110 kV ring, 2 ties (mixed) | angle + node_angle | 166,224 | 427,416 | 1,114,104 | — |
|  | angle + cycle_basis | 164,808 | 426,024 | 1,107,192 | — |
|  | cycle + node_angle | 162,912 | 424,152 | 1,097,544 | — |
|  | cycle + cycle_basis | 162,864 | 424,056 | 1,103,256 | — |

With a few loops the cycle form saves 0.4–1.7 % of the rows and
columns, but its loop rows are long, so the nonzeros are equal or up to
1.2 % higher, and the LP times match within the noise.  On IEEE 123
with switchable ties the cycle-form LP bound is lower (19,208.514
against 19,208.557): with candidate or switchable lines in a loop the
cycle form is a relaxation (see the formulation, §5.6 bis), so its
faster MIP on the VAD case (one run, a different plan within the gap)
is not a like-for-like gain.  Recommendation: keep `ldf_mesh_form =
angle` as the default; `cycle` is an exact and marginally smaller
choice only for LPs whose loops hold fixed lines.  In the mixed model
the DC-zone `kirchhoff_mode` makes no material difference at this size.

### Synthetic área-típica feeders vs RE 908 (VAD 2020-2024)

`opendss2gtopt-atd` (module `opendss2gtopt.atd_study`) builds K = 3
representative MV feeders with their LV networks for each of the 12
áreas típicas of the VAD 2020-2024 process, sizes them with the gtopt
VAD pipeline and compares the result with the VNR the CNE approved in RE
908 [22].  Nothing of the public CNE / SEC data is committed: `fetch`
downloads it (or `--data-dir` points at a local mirror with the
`cne/vad/`, `sec/inventario_vnr/` layout), and the study writes its
cases and results under `--work-dir`.

```bash
opendss2gtopt-atd fetch   --data-dir ~/data/fuentes      # once
opendss2gtopt-atd params  --work-dir ~/tmp/vad_synth/run  # per-ATD table
opendss2gtopt-atd run     --work-dir ~/tmp/vad_synth/run --solver cplex
opendss2gtopt-atd run     --work-dir ~/tmp/vad_synth/run_d --tx-sizing data
opendss2gtopt-atd compare --work-dir ~/tmp/vad_synth/run  # table only
opendss2gtopt-atd bench   --work-dir ~/tmp/vad_synth/run  # benchmarks
```

**Inputs per ATD** (`atd_params.derive_params`; every value records its
source).  Each ATD is represented by its RE 908 reference company
(Tabla 1-1: Enel, Edelmag, Chilquinta, CGE, Saesa, Frontel, EEPA,
Cooprel, CEC, Copelec, CRELL, Coelcha).

| Quantity | Source |
|---|---|
| customers AT / BT, primary substations | `EyP2020.csv` (Anexos of the 2024-28 area typing [23]), December 2020 |
| km of MT / BT by overhead / underground and phases | SEC `Longitud de redes.xlsx`, sheet Resumen (31-12-2020) [23] |
| kW AT / BT at the distribution peak | RE 908 Anexo 5, sheet VAD (KWAT / KWBT) [22] |
| load factor, losses | consultant reports, Cuadro 3-13 (energy balance) [24] |
| LV coincidence curve | consultant reports, Cuadro 3-1 (b0..b2) [24] |
| transformers, average kVA, unit costs | SEC installations inventory (VNR Dec 2020), CUDN codes [23] |

The CUDN codes are not documented in the public files; the decoding
used is INFERRED: the first letter is the item class of the consultant
reports' Cuadro 3-10 (C conductors, P poles, E/F/H structures, S
transformers, Q equipment, ...); conductors read
`C<kind><A|S><x><CU|AL><wires><x><phase mm²><neutral mm²>` (their
quantities in km match `Longitud de redes` exactly); transformers read
`S<x><phases><x><x><3 digits><kVA>`.  Conductor cost per km is a
weighted least-squares line in mm² per class (MT/BT × aerial /
underground) over all companies; transformer cost a line in kVA per
phase count; "civil" cost per km (poles, structures, vaults, ducts)
is the company's own.  Costs are deflated from Dec 2020 to Dec 2019 CLP
(×1/1.030) and converted at 770.39 CLP/USD (average dólar observado,
December 2019) for the LP.

ASSUMPTIONS (not in the public data): MV voltage 23 kV when the MT km
per feeder exceeds 80, 12 kV above 40 customers per km, else 13.2 kV;
feeder count `max(2 × primary substations, MW / 6)`, each representative
capped at 120 km and 7 MW (grown), K = 3 lengths 0.5 / 1.0 / 1.5 × the
mean; demand grown ×1.3 to the dimensioning year; source at 1.02 p.u.;
peak-day load factor = LF + 0.15; typical day at 0.8 of the peak day's
mean, 364 days; LV circuits within 5 % voltage drop.

**Study per feeder.** LinDistFlow, 14 blocks (8 peak-day blocks at their
hourly maximum + 6 typical-day blocks lasting 364 × their hours, so the
stage is a year), hard demand, NTD bands (±6 % MV / ±7.5 % LV in grid
areas, ±8 % / ±10 % elsewhere [6]).  Candidates: every section can be
replaced by the next one or two catalogue sizes (incremental conductor
cost), every transformer group by the next standard size, two line
regulators on the path to the farthest MV bus, switched capacitor banks
at the three farthest MV buses.  LP → safe shortlist → MIP (gap
1 %) → OpenDSS AC power flow at the peak block; buses whose AC voltage
falls below their band get `vmin_pu` raised by the LinDistFlow-AC gap
and the MIP is solved again (up to 3 times).  The plan's VNR is the base
design plus the built upgrades; the K feeders are scaled by their
weights to the ATD.

**Comparison.**  `compare` sets each ATD beside RE 908: total VNR and
the AT / SD / BT split (Tabla 3-3, 2020, CLP of Dec 2019), VNR per km
(the empresa modelo's km, consultant reports' Cuadro 3-9), per customer
and per kW, and technical losses (Cuadro 3-13).  Differences to expect
by construction:

- the synthetic VNR covers the network sized to load and to the NTD
  band only; BMI, COyM, customer-related costs (meters, SMMC,
  commercial) and the NTD-related VNR of Anexo 5 are outside it (see
  "What a real CNE study has that a feeder model lacks");
- quality-driven investment (sectionalisers, reclosers, tie lines and
  redundancy for SAIDI targets), geography (crossings, coastal and
  altitude design) and three-phase standards are not produced by a
  load-driven design, so rural ATDs come out low;
- sized to the design peak, MV/LV transformers carry less kVA per
  customer than real fleets; `--tx-sizing data` keeps the ATD's
  average installed size as the minimum.

**Benchmark of the generator** (`opendss2gtopt-atd bench`,
`opendss2gtopt.atd_bench`).  The same structural indicators computed
for the synthetic feeders, for the ATD's own SEC/EyP data, and for
published synthetic-network benchmarks: the European DSO database and
the RNM representative networks of JRC EUR 27927 [25] (Tables 4-2,
4-3), NREL SMART-DS v1.0 [26] (2,750 feeders, `metrics.csv` of SFO, GSO,
AUS; medians, split at 50 % rural customers) and the 23 PNNL taxonomy
feeders [27] (GridLAB-D models, Table 10 peak kVA).  SMART-DS and the
taxonomy feeders are downloaded at run time; only the published JRC
indicators are written in the code.

The indicators are: LV circuit km per LV customer, LV customers per
MV/LV transformer, transformer kVA per LV customer, MV km per MV supply
point (MV/LV transformers + MV customers), MV / LV underground shares,
MV km, peak MW and customers per feeder, and transformer kVA per peak
kW.  LV km and customers per transformer of a synthetic feeder equal the
ATD data by construction (they are generator inputs); kVA per customer,
kVA per peak kW, MV km per supply point and the per-feeder figures are
generated.  The taxonomy feeders aggregate each service transformer's
load in one meter, so only their MV indicators are used.  None of the
benchmark sets publishes losses, so losses are compared with RE 908
only.

Outputs (cases, per-feeder results, tables) stay private under the
work directory.

### Prosumers: rooftop PV, EV, home batteries

Every element below is opt-in; a case without them builds the same LP.
The Python side is `opendss2gtopt.prosumer` (bundles and adoption),
`opendss2gtopt.der_schedule` (customer-side schedules and bills) and
`opendss2gtopt.thermal` (temperature-driven demand); the study driver
is `tools/der_vad_study.py`.

**Prosumer bus.**  A customer group with its own import and export
limits sits on a prosumer bus `<bus>_pros` joined to the grid bus by a
tie line with `resistance = reactance = 0`, `tmax_ab` = import limit and
`tmax_ba` = export limit (`prosumer.attach_prosumers` with
`export_limit_kw` / `import_limit_kw` per adopter).  The tie has one
signed lossless flow and `w` equal on both ends, so it cannot import
and export at once (no phantom export).  Without limits the bundle goes
straight on the grid bus.

**Rooftop PV.**  A `Generator` (`type = "pv"`, capacity = adopters × kW)
with a `GeneratorProfile` in p.u. of capacity (`prosumer.pv_profile_from_glb`
turns an Explorador Solar global-horizontal series into one);
`GeneratorProfile.scost` prices the curtailed energy.  Inverter reactive
support: `q_capability_pu` (e.g. 0.44 = IEEE 1547 category B at rated
power), `s_rating_pu`, and the `volt_var` droop (§5.6 bis of the
formulation).  The optimal Q within the capability is the upper bound
of what any volt-var curve can achieve.

**EV charging** (`prosumer.EvCohort`: kWh/day, charger kW, arrival and
departure hour):

- *uncontrolled*: a forced `Demand` at charger power from arrival
  until the daily energy is in;
- *managed*: a `Demand` with `lmax` = plugged × charger power,
  `sink_price = 0`, `emin` = fleet MWh/day and `emin_period = "day"` (the
  network decides when, the energy is served each day);
- *V2G*: a `Battery` (`pmax_*` = plugged × charger) with
  `offtake` = driving energy while away and `soft_emin` = the
  departure state of charge.

**Home batteries.**  The DSO-optimal dispatch is a `Battery` at the
prosumer bus.  A rule-driven battery (self-consumption, export-limited,
time-of-use, peak shaving) is simulated by `der_schedule` and enters
gtopt as a FIXED schedule (a forced `Demand` for charging and a
`Generator` with `pmin = pmax` for discharging), never as LP bounds the
optimiser could exploit.  Residential BT1 net billing gives no operating
signal to a home battery, so the residential default is
self-consumption (or none); DSO-optimal residential dispatch is a
policy / aggregator (VPP) scenario.

**C&I customers and clientes libres.**  Batteries and gensets pay off
for C&I through demand charges.  `der_schedule.BillingPeak` is a
generic billed peak (months, hours, working days, metric `max`,
`top_n_mean` = mean of the N highest hourly readings, or `coincident` =
mean demand in given system-peak hours, price per kW-month); presets
`at43()` (AT4.3 / BT4.3: punta 18–22 h in April–September plus the
monthly read maximum) and `cliente_libre()` (power sufficiency charge
on the mean of the 52 highest hourly readings in the control window,
18–22 h on working days, April–September by default; optional Dx toll
mirroring AT4.3).  `peak_shave` is the greedy rule (battery first, then
genset, recharge outside the window under the threshold);
`optimal_under_tariff` is the customer's bill-minimising MILP (battery,
genset with min load / min run / max hours / allowed window, export
limit).  Both are CUSTOMER-optimal, not system-optimal: a customer
shaving a peak that does not coincide with the feeder peak buys
nothing for the network.  `prosumer.attach_ci` attaches load + PV +
battery / genset at the prosumer bus as fixed injections, adopting the
storage only if the bill saving pays it back within `max_payback`
years.  The CNE survey of clientes libres finds diesel the main
peak-shaving resource (customers below 6 MW cut almost all their peak,
6–33 MW up to about 6 MW, above 33 MW none; diesel PMGD capacity factor
about 0.008).  `prosumer.attach_backup_genset` adds a genset available
only in outage blocks (fuel cost, emission factor).

**Temperature-driven demand.**  `thermal.load_kw` = base + heating
(`UA·HDH/COP(T)`) + cooling (`UA·CDH/EER(T)`), per dwelling segment and
thermal zone; `apply_warming` shifts an hourly series by monthly deltas
(ARClim / CR2 delta method) with an optional heat-wave tail scaling;
`ac_saturation` is the Davis–Gertler logistic of AC ownership against
income and cooling degree-days (placeholder coefficients);
`derated_rating` the ambient derating of a line or transformer rating.
`weather_scenarios` turns weather scenarios with probabilities
(weather year × warming) into per-scenario `DemandProfile` and
`Line.dlr` rating schedules `[scenario][stage][block]`;
`weather_scenarios_from_dir` does the same from a `gtopt_weather` build
(the shared weather layer of transmission and VAD studies): scenarios
and probabilities from its `weather_manifest.json`, each demand's
`Weather/temperature` and each line's `Weather/temperature_max` read by
location uid, and the manifest id returned for the study record.  Pre-heating /
pre-cooling is a virtual battery (`thermal_battery`: charge = electric
power with `input_efficiency` = COP, `offtake` = heat demand, energy =
comfort band × heat capacity).  Adoption sources for heat pumps:
PELP, the Estrategia de calor y frío, and the PPDA heater-replacement
programmes.  All coefficients are indicative.

**Multi-stage cases.**  Every per-block series is written as one
`[block]` row per stage, so the bundles work on cases with several
stages.  `Adoption.stage_scale` is the adoption path: the fraction of
the adopters in place in each stage (e.g. `(0.2, 0.5, 1.0)` for three
yearly stages); it scales the PV profile, the EV charge / energy /
drive, the home-battery power and energy, the moved behind-the-meter
load and the export / import limits of the prosumer tie, per stage.
Representative days: give each day its own stage (block durations
weighted by the days it represents).  A battery with the default
`daily_cycle` then closes its state of charge per stage, so each day
has its own cycle; days packed in one stage (as `tools/der_vad_study.py`
does with its summer + winter 48-block stage) share one SOC
trajectory across the day boundary, which lets a battery carry summer
energy into the winter day — an artefact that is small for 10 kWh home
batteries and absent for the fixed self-consumption schedules.

**Limits of the Python helpers.**  The adoption path is exogenous (one
scale per stage, the same at every bus; adoption is not a decision of
the LP).  The C&I customer simulation (`attach_ci`) and the
self-consumption schedule run on the full block series as given; a
multi-year bill needs one call per year.  Volt-var needs a fixed
capacity and has no saturation (the capability bounds restrict the
voltage instead).

**Thermal derating under LinDistFlow.**  `Line.ldf_rating_factor`
(per-block, p.u.) scales the MVA polygon: `S ≤ f_b · C` with the
capacity column of an expandable line, so an ambient derate follows a
reinforcement, and `S ≤ f_b · rating` on a fixed line.  A `Line.dlr`
rating (absolute MW of the critical spans) also caps the polygon per
block — before, only the active-flow bound saw it, and an expandable
line's polygon used the capacity column alone.

#### Literature validation (Baran–Wu IEEE 33-bus)

`tools/der_validation.py` rebuilds the Baran–Wu 33-bus feeder
(pandapower `case33bw`, 12.66 kV, 3.715 MW / 2.3 Mvar) as a gtopt
LinDistFlow case and compares the published results with gtopt and
with an AC power flow (pandapower) of the same injections.  Published
values: base case from Baran & Wu (1989); three-DG rows from Table 4
of Saxena, Pandit, Srivastava, Front. Energy Res. 12:1453715 (2024),
which tabulates the cited methods (LSF = Hung et al., KH = Sultana et
al., ILA = Saxena et al.).  The DGs are fixed injections (P, and Q at
pf 0.866 — the inverter-Q case).

| Case | losses kW: paper / AC / gtopt | Vmin p.u. (bus): paper / AC / gtopt |
|---|---|---|
| base case | 202.67 / 202.68 / 145.5 | 0.9131 (18) / 0.9131 (18) / 0.9141 (18) |
| 3 DG upf, LSF (18, 33, 25) | 85.07 / 83.45 / 37.8 | 0.9690 / 0.9638 (30) / 0.9648 (30) |
| 3 DG upf, KH (13, 25, 30) | 75.41 / 74.12 / 29.4 | 0.9610 / 0.9610 (33) / 0.9618 (33) |
| 3 DG upf, ILA (13, 24, 30) | 71.89 / 71.89 / 29.7 | 0.9655 / 0.9662 (33) / 0.9670 (33) |
| 3 DG pf 0.866, KH | 19.58 / 19.56 / 29.4 | 0.9816 / 0.9816 (33) / 0.9816 (33) |
| 3 DG pf 0.866, ILA | 14.49 / 17.24 / 30.5 | 0.9922 / 0.9868 (18) / 0.9866 (18) |
| PV hosting capacity, 50 % load | — | gtopt 18.9 MW at Vmax 1.050; AC of that PV 1.049 |

What it validates:

- **Voltages (LinDistFlow, inverter Q).**  gtopt's minimum voltage is
  within 0.001 p.u. of the AC power flow in every row and of the
  published value wherever the paper is self-consistent (the AC run
  reproduces four of the six published rows to 0.01 p.u. / 2 kW; the
  LSF and ILA-0.866 rows do not match their own AC flow).  With the Q
  injection at pf 0.866 gtopt matches the published Vmin (0.9816).  This is
  the model the hosting, volt-var and Q-capability results rest on.
- **Hosting capacity (voltage-bound).**  The gtopt LP with zero-cost PV
  candidates on every bus stops at Vmax 1.05; the AC flow of the same
  PV gives 1.049, so the LP hosting capacity is not optimistic on this
  feeder.  No published optimisation-based HC value with the same
  definition (all buses, 50 % load, 1.05 p.u.) was found to compare
  with; published stochastic HC studies on IEEE 123 (e.g. arXiv:2004.10323,
  0.9–2.04 MW) use modified loads and per-customer PV draws and are
  not reproducible here.
- **Losses — a known gap.**  gtopt's active-power loss model is
  `r·P²/V²` (piecewise, `loss_segments`); it omits the `r·Q²/V²` part,
  so on Baran–Wu (Q/P = 0.62) it reports 72 % of the base losses, and
  with DGs, where the remaining flow is mostly reactive, much less;
  the secant segments over the 15 MW loss envelope also overstate
  small flows (the flat ≈ 30 kW).  Loss-minimising DG placement is
  therefore NOT a validated use; voltages and hosting are.

Features with no reproducible external case (validated on the IEEE
feeders below and by the analytic unit tests T1–T4):
EV managed vs uncontrolled charging, home-battery self-consumption vs
optimal, C&I / cliente-libre tariff response, gensets, heat-pump
pre-heating and AC / warming loads.  Published EV studies on IEEE 33 /
123 use their own (unpublished) fleet profiles; the T5 / T6 runs below
are the IEEE-based cases built for these features.

#### T5 / T6: DER scenarios on IEEE 123 and IEEE 34

`tools/der_vad_study.py` builds the `--study vad` case of each feeder
(demand ×1.6, hard demand, the VAD candidate set), turns the peak day
into a summer and a winter day in one 48-block stage (illustrative
residential and commercial shapes; the 8 (IEEE 123) or 4 (IEEE 34)
largest load buses are the C&I customers), attaches the DER of each
scenario and solves it, as the LP relaxation of the candidates
and as the MIP (`--mip`).  The AC check runs the solved dispatch of
every block in OpenDSS (worst values over the 48 blocks).

- **Export.**  A Generator's `pmin` is clamped at 0, so reverse flow
  goes to opendss2gtopt's `source_export` sink (a Demand with
  `sink_price` = the import price and no failure variable; the driver
  treats it as no customer and reports its `fail_sol`, always 0).  An
  earlier run without it showed 5.4 % PV curtailment on IEEE 123 that
  was this missing export, not a network limit.
- **Hosting capacity first** (`--hosting`): per-bus zero-cost PV
  candidates (up to 5 MW each) on the existing grid (no reinforcement,
  frozen lines rated at their capacity), producing only in the PV-peak
  block (summer noon), so the LP installs exactly what that block can
  export within the voltage and thermal limits.  IEEE 123: **6.46 MW**;
  IEEE 34: **18.6 MW** (network-bound: no bus reaches its 5 MW
  candidate cap; the IEEE 34 conversion has no substation transformer,
  only conductor ratings, so its value is high).  PV30 / 60 / 100 are 30 / 60 / 100 % of that
  capacity spread over the residential customers (4 kW per adopter,
  capped at all customers: on IEEE 34 every level is the cap, 1.33 MW).
- EV cohorts 8 kWh per day, 7 kW, home 18:00–07:00; home batteries
  10 kWh / 5 kW on the PV adopters of PV60; C&I with PV at 30 % of
  peak and either a battery under AT4.3 or a genset under the cliente
  libre rule, both customer-optimal; `HEAT_EV` 30 % heat pumps and 30 %
  EVs; `AC2040` +2 K summer with a heat-wave tail, AC ownership from the
  Davis–Gertler logistic and `Line.ldf_rating_factor` = the ambient
  derate of every line and transformer (capped at 1).

Objective and "invest" (objective minus the energy bought, plus the
energy exported) in USD per the two days; AC = worst over all blocks.

**T5, IEEE 123**:

| Scenario | obj LP / MIP | invest LP / MIP | peak / min import MIP [MW] | AC V min–max LP | AC V min–max MIP | AC max \|ΔV\| LP / MIP |
|---|---|---|---|---|---|---|
| S0 | 15,011 / 15,041 | 20 / 32 | 5.12 / 2.21 | 0.943–1.075 | 0.939–1.060 | 0.019 / 0.001 |
| PV30 (1.9 MW) | 12,915 / 12,945 | 18 / 26 | 5.13 / 1.47 | 0.935–1.074 | 0.939–1.060 | 0.020 / 0.001 |
| PV60 (3.9 MW) | 10,837 / 10,863 | 17 / 26 | 5.13 / 0.28 | 0.943–1.076 | 0.939–1.060 | 0.019 / 0.001 |
| PV100 (6.5 MW) | 9,482 / 9,508 | 17 / 26 | 5.13 / −0.82 | 0.934–1.074 | 0.939–1.060 | 0.019 / 0.001 |
| PV100, Q 0.44 | 9,482 / 9,508 | 17 / 26 | 5.13 / −0.82 | 0.939–1.069 | 0.939–1.060 | 0.015 / 0.002 |
| PV100, volt-var | 9,482 / 9,508 | 17 / 26 | 5.13 / −0.82 | 0.942–1.077 | 0.939–1.060 | 0.020 / 0.001 |
| PV100, export limit 3 kW | 9,482 / 9,508 | 17 / 26 | 5.13 / −0.82 | 0.943–1.076 | 0.939–1.060 | 0.019 / 0.001 |
| EV10 uncontrolled | 15,211 / 15,249 | 20 / 44 | 5.25 / 2.21 | 0.942–1.075 | 0.939–1.060 | 0.019 / 0.001 |
| EV30 uncontrolled | 16,742 / 17,361 | 1,282 / 2,019 | 5.50 / 2.21 | 0.934–1.083 | 0.939–1.060 | 0.029 / 0.001 |
| EV60 uncontrolled | 21,836 / 22,505 | 6,284 / 7,002 | 5.50 / 2.25 | 0.934–1.071 | 0.939–1.060 | 0.018 / 0.003 |
| EV10 managed | 15,206 / 15,244 | 20 / 26 | 5.13 / 2.21 | 0.937–1.074 | 0.939–1.060 | 0.020 / 0.001 |
| EV30 managed | 15,598 / 15,636 | 20 / 29 | 5.12 / 2.21 | 0.937–1.074 | 0.939–1.060 | 0.020 / 0.001 |
| EV60 managed | 16,311 / 16,350 | 20 / 37 | 5.12 / 2.21 | 0.939–1.074 | 0.939–1.060 | 0.021 / 0.001 |
| PV60 + battery, self-consumption | 11,924 / 11,952 | 17 / 26 | 5.13 / 1.10 | 0.935–1.075 | 0.939–1.060 | 0.020 / 0.001 |
| PV60 + battery, optimal | 11,875 / 11,903 | 17 / 26 | 5.13 / 1.11 | 0.935–1.074 | 0.939–1.060 | 0.020 / 0.001 |
| C&I battery (AT4.3) | 14,497 / 14,531 | 18 / 40 | 4.53 / 2.02 | 0.942–1.072 | 0.939–1.060 | 0.018 / 0.001 |
| C&I genset (cliente libre) | 14,209 / 14,244 | 17 / 40 | 4.27 / 2.02 | 0.940–1.069 | 0.940–1.060 | 0.018 / 0.001 |
| heat pumps + EV30 | 17,934 / 18,567 | 2,148 / 2,821 | 5.50 / 2.25 | 0.934–1.070 | 0.939–1.060 | 0.017 / 0.003 |
| AC 2040 (+2 K), derated | 15,355 / 15,391 | 21 / 29 | 5.12 / 2.21 | 0.942–1.074 | 0.939–1.060 | 0.019 / 0.002 |

**T6, IEEE 34** (all PV levels are the 1.33 MW cap):

| Scenario | obj LP / MIP | invest LP / MIP | peak import MIP [MW] | AC V max LP | AC V min–max MIP | AC max \|ΔV\| LP / MIP |
|---|---|---|---|---|---|---|
| S0 | 8,943 / 9,662 | 238 / 515 | 2.83 | 1.116 | 0.920–1.060 | 0.068 / 0.020 |
| PV (1.33 MW) | 7,406 / 7,846 | 215 / 375 | 2.77 | 1.131 | 0.921–1.060 | 0.084 / 0.019 |
| PV, Q 0.44 | 7,406 / 7,846 | 215 / 375 | 2.77 | 1.130 | 0.923–1.059 | 0.083 / 0.017 |
| PV, volt-var | 7,406 / 7,846 | 215 / 375 | 2.77 | 1.125 | 0.918–1.059 | 0.078 / 0.022 |
| EV10 uncontrolled | 9,001 / 9,766 | 238 / 576 | 2.93 | 1.118 | 0.920–1.060 | 0.069 / 0.020 |
| EV30 uncontrolled | 9,131 / 10,039 | 239 / 696 | 3.04 | 1.141 | 0.920–1.060 | 0.089 / 0.020 |
| EV60 uncontrolled | 9,393 / 10,386 | 298 / 874 | 3.60 | 1.146 | 0.922–1.060 | 0.100 / 0.018 |
| EV30 managed | 9,109 / 9,840 | 238 / 515 | 2.83 | 1.116 | 0.920–1.060 | 0.068 / 0.020 |
| EV60 managed | 9,281 / 10,029 | 238 / 523 | 2.84 | 1.116 | 0.920–1.060 | 0.067 / 0.020 |
| PV + battery, self-consumption | 7,783 / 8,277 | 220 / 375 | 2.77 | 1.128 | 0.920–1.060 | 0.081 / 0.020 |
| PV + battery, optimal | 7,765 / 8,245 | 214 / 375 | 2.24 | 1.111 | 0.921–1.060 | 0.062 / 0.019 |
| C&I battery (AT4.3) | 8,157 / 8,570 | 141 / 68 | 2.65 | 1.055 | 0.928–1.059 | 0.057 / 0.013 |
| C&I genset (cliente libre) | 7,833 / 8,181 | 160 / 167 | 2.87 | 1.066 | 0.927–1.060 | 0.057 / 0.013 |
| heat pumps + EV30 | 9,242 / 10,156 | 241 / 696 | 3.06 | 1.140 | 0.920–1.060 | 0.083 / 0.020 |
| AC 2040 (+2 K), derated | 9,073 / 9,845 | 263 / 619 | 2.92 | 1.116 | 0.920–1.060 | 0.067 / 0.020 |

**T6 MIP with AC tightening** (`--tighten 2`: vmin raised / vmax
lowered by the worst LinDistFlow-vs-AC gap of each bus over all
blocks; step 1 changed 35 / 2 buses, step 2 2 / 0, converged):

| Scenario | obj | invest | BESS MWh | AC V min–max | AC max \|ΔV\| |
|---|---:|---:|---:|---|---:|
| S0 | 10,167 | 1,000 | 2.83 | 0.944–1.060 | 0.014 |
| PV (1.33 MW) | 8,472 | 1,000 | 2.83 | 0.944–1.060 | 0.014 |
| EV30 uncontrolled | 10,587 | 1,320 | 2.83 | 0.945–1.060 | 0.013 |

Findings:

- **LP vs MIP.**  The MIP costs 0.2–4 % more on IEEE 123 and 6–11 %
  more on IEEE 34 (lumpy modules); the ranking of the scenarios is the
  same.  The LP relaxation is NOT an AC-consistent
  plan: fractionally built candidates and taps give AC voltages up to
  1.08 (IEEE 123) and **1.11–1.15 p.u. (IEEE 34)**, while every MIP
  plan has AC Vmax ≤ 1.060 and \|ΔV\| ≤ 0.003 (IEEE 123) / 0.022 (IEEE
  34).  The IEEE 34 far-end overvoltage of the earlier report was this
  relaxation artefact; `--tighten` on the LP plans makes the LP
  infeasible (the vmax cut of 0.06–0.08 p.u. at 35 buses cannot be met
  by a fractional plan) and is not the fix.
- **Tightening (MIP, IEEE 34).**  The integer plan undershoots instead:
  AC Vmin 0.92 against the 0.94 LinDistFlow limit (LinDistFlow
  neglects the series losses on 60 km of 24.9 kV line).  Two tightening
  steps raise vmin at 35 buses by up to 0.01 p.u.; the plan then buys
  2.8 MWh of battery instead of 0.7 (investment 515 → 1,000 USD per the
  two days in S0) and the AC voltages sit in 0.944–1.060.  The
  tightened runs use no inverter Q options; in the untightened MIP the
  Q and volt-var cases change no decision.
- **Managed EV charging is the large lever** (both feeders, LP and
  MIP): the uncontrolled evening charge of 30 % and 60 % of the
  customers buys the substation transformer / regulator modules on
  IEEE 123 (2,019 and 7,002 USD MIP) and lines + batteries on IEEE 34;
  managed (`emin_period = "day"`) moves it to the night and buys almost
  nothing.
- **PV within the hosting capacity** needs no reinforcement and is not
  curtailed; at 100 % of it IEEE 123 exports 0.82 MW at noon.  Inverter
  Q and volt-var change the AC voltages slightly but no decision.
- **Home batteries**: the DSO-optimal dispatch beats self-consumption
  (11,875 vs 11,924; 7,765 vs 7,783) and on IEEE 34 lowers the feeder
  peak from 2.77 to 2.24 MW.
- **C&I**: the customer-optimal AT4.3 battery and the cliente libre
  genset shave the coincident winter-evening peak; on IEEE 34 they cut
  the investment (515 → 68 / 167 USD MIP).
- **Warming with derated ratings** (`ldf_rating_factor`): +2 K and AC
  add 2.3 % (IEEE 123) and 1.9 % (IEEE 34) to the cost (MIP), and on
  IEEE 34 one more line module; the winter peak still dominates.
- **HiGHS** (final LP validation): all 19 LP scenarios of both
  feeders and both hosting studies reproduce the iteration-run
  objectives to machine precision.

### What a real CNE study has that a feeder model lacks

A LinDistFlow feeder study reproduces only the MV network-sizing core.
A real empresa modelo study also covers:

- **LV networks and distribution transformers sized per customer**,
  with LV routing, phase balancing and LV voltage checks [4].
- **Customers, connections and meters**: measurement, monitoring and
  control systems (SMMC), measurement campaigns, and the meter-reading,
  billing, collection and customer-service fixed costs [3], [4].
- **Commercial and administrative organisation**: staffing,
  salaries, offices, buildings, IT, SCADA, vehicles, intangibles and
  working capital (1/12 of annual revenue) [4].
- **Non-technical losses and bad debt**: optimal theft level and theft
  control cost, write-offs from financial statements [4].
- **Fault statistics and reliability design**: failure rates and
  times by network type, the 36 SEC fault causes, protection and
  sectionalising placement, tie switches, emergency crews [3], [4].
- **Geography**: GIS street layout, coastal pollution, lightning above
  1,000 m, vegetation management, river and railway crossings,
  municipal rights, pavement replacement and easements [3], [4].
- **Demand forecast**: municipal econometrics, hidden demand behind
  self-generation, electric-vehicle charging and electric buses [4].
- **Associated services, AT/BT cost split and tariff formulas**,
  including income-tax adjustments (AEIR) and indexation [4].

### Decomposed VAD study (feeders apart, then the upstream)

One LP/MIP with every feeder and the substation is exact, but its size
grows with the sum of the feeders. A metropolitan VAD has thousands of
radial LV (BT) feeders below a meshed MV (MT) and HV (AT) network.
`opendss2gtopt-vad-decomp` (modules `vad_decomp`, `vad_decomp_run`,
`vad_layers`, `vad_time`, `vad_days`) splits the study by voltage
level. It is opt-in: nothing in `opendss2gtopt` changes by default.

**Layering** is an input. Three forms are supported:

- The default is one HV/MV substation with every feeder at its MV bus
  `sub_mv`. The substation is a 66 kV grid, a 15 km subtransmission
  line and a 66/13.2 kV transformer with an OLTC (taps 0.9 to 1.1),
  16 MVA existing and 3 integer modules of 16 MVA.
- With `--network FILE|mesh-example --split-at BUS,...` (or
  `--split-kv KV`), one whole network is cut. The input is an OpenDSS
  circuit or a prepared gtopt planning. Every **topmost radial
  subtree** whose buses are all at or below `KV` becomes a subproblem;
  the default of 1 kV selects the LV feeders. A subtree is found from
  the bridges of the bus graph, with parallel circuits merged. The
  rest of the network, meshed or not, is the upstream. It keeps a bare
  copy of each head bus, where that feeder's equivalent attaches.
- With `--upstream FILE --attach tag=bus,...`, separately built
  feeders hang from a stand-alone upstream given as gtopt JSON or
  OpenDSS.

The upstream network model is `--upstream-model kirchhoff` (DC power
flow with angles, the default for meshes) or `lindistflow`. LinDistFlow
on a mesh needs the loop rows of the LinDistFlow-mesh option. Until
those land, the loop KVL is relaxed and only the vdrop rows remain.
`--fix-head-voltage` holds the attachment buses at the set point that
the subproblems assume.

**Voltage bases.** For the single-substation upstream, every feeder is
re-based to the common MV level `--mv-kv` (13.2 kV). Bus and line kV
are multiplied by `k = mv_kv / head_kv` and ohms by `k^2`. The per-unit
network (drops, loss shares, taps) does not change. A feeder's own
substation transformer, such as the IEEE 34 `SubXF` 69/24.9 kV, is
stripped. Feeders split from a network keep their own kV.

**Feeder head equivalent.** The head bus is fed from an ideal slack
`head_src`, held at `v_h = head_pu` (1.03, the OLTC set point),
through a lossless `head_link`. The `source` generator sits on
`head_src` and has two modes:

- **priced**: it sells energy at `pi_t`, the PNP or the upstream head
  price per block.
- **capped**: it gives free energy up to `P_t <= Pbar_t`. A
  `head_deficit` generator at `demand_fail_cost` keeps the subproblem
  feasible (complete recourse).

gtopt generators never produce below zero, so `P_t >= 0`. A head
cannot export.

**Reading the duals.** gtopt writes a row dual divided by
`d_t * p_s * delta_t` and multiplied by `scale_objective`. Here `d_t`
is the block duration, `p_s` the scenario probability and `delta_t`
the stage discount. With block weight `w_t = d_t * p_s * delta_t`:

- `lambda_t` = `Bus.balance_dual` of `head_src` in USD/MWh. The
  objective sensitivity to the head import is
  `dV/dP_t = -lambda_t * w_t` (capped mode).
- `mu_t` = `Line.vdrop_dual` of `head_link`. Raising
  `w = v_h^2` moves the objective by `dObj/dw_t = -mu_t * w_t`.
- The Q balance dual (`Bus.qbalance_dual`) is read the same way. It
  is not used in the cuts (see below).

Finite differences on a 14-bus synthetic feeder
(`tests/test_vad_decomp_gtopt.py`) confirm both signs and
units. Raising one block's cap gave an FD slope of -790.295, against a
predicted `-lambda_t * w_t` of -790.295. Raising `v_h` from 1.0315 to
1.0320 gave `dObj/dv` = 2722.4 by FD, against
`sum_t(-mu_t w_t) * 2 v` = 2721.8.

**Two-pass** (price-directed, exact for a non-binding upstream):

1. Each feeder is solved at the HV energy price.
2. The upstream is solved with every head as a fixed P/Q withdrawal.
   These are forced demands, one per distinct power factor, so P and Q
   are exact per block.
3. With `--price-iters N`, the feeders are solved again at the
   upstream head-bus price `lambda_t` of each block, which includes
   the transformer scarcity rent (LP). The best round is kept.

Two-pass is exact when the upstream price at the heads equals the
price the feeders saw, so that no upstream limit binds. Otherwise the
feeders ignore the upstream capacity cost. The price rounds recover it
in LP. Under integer modules the upstream price is not a true
marginal and two-pass is a heuristic.

**Benders** (resource-directive, multi-cut per feeder). The master is
the upstream case. Each head import is `P_t = p_t + u_t - g_t`:

- `p` is the incumbent profile.
- `u` is a free extra withdrawal (a demand with `sink_price = 0`).
- `g <= p` is a reduction (a generator).

One value-function variable `alpha_f` per feeder (phase scope, cost 1)
is bounded by the cuts. Each cut is taken at a capped solve at
`Pbar^k` (or at a priced solve, which is also valid):

    alpha_f >= V_f^k + sum_t s_ft^k (P_ft - Pbar_ft^k),
    s_ft^k = -lambda_ft^k * w_t

gtopt user constraints take no per-block coefficient inside a `sum`.
Each cut is therefore written with a running-sum decision variable
`acc_k` (`block_state`, `prev()` = the previous block, on chronological
stages), with one row per block and the closing row in the last block:

    acc_k[t] - prev(acc_k) - s_t^k (u_t - g_t) = 0
    alpha_f - acc_k[T] >= V^k + sum_t s_t^k (p_t - Pbar_t^k)

A **box trust region** `|u_t|, |g_t| <= frac * max(p_t, 5% peak)`
stabilises the steps. It doubles after a serious step and halves after
a null step. A boxed master gives a lower bound only when the box does
not bind. Pure cutting-plane bounds converge slowly in the 24 to 480
head-import dimensions (gap about 0.7 % after 15 iterations on three
synthetic feeders). The bound is therefore also taken from the
**Lagrangian dual** at the upstream head prices `lambda` of the
incumbent:

    L(lambda) = sum_f min_P [V_f(P) + lambda.P] + min_P [U(P) - lambda.P]

The first term is the feeders solved in priced mode, whose cuts are
also added. The second is the master without cuts, where `g` costs
`lambda` and `u` earns it (`fcost = lambda` on a demand with
`lmax` = 2 x the peak import). If the box `u = lmax` binds, the bound
is not certified and is dropped. In LP `L(lambda)` closes the gap at
the incumbent when the two-pass point is optimal. That was the case in
every LP run below: Benders stopped at iteration 0 with LB = UB.

**Q and voltage at the head.** The cuts are in P only. In LinDistFlow
`Q_head` is approximately `sum Q_load - shunt * w`, a response of the
feeder, so it stays at the incumbent's profile in the master. The head
voltage is fixed at the OLTC set point. Both are restrictions of the
monolithic problem. A cut in `(P, Q, w)` can now be written as a user
constraint: `generator.qgen` (reactive output, MVAr) and `bus.vsq`
(squared voltage `w`, p.u.²) are PAMPL variables under LinDistFlow
(docs/user-constraints.md §3); the decomposition still emits P-only
cuts.

**Integer candidates.** Plain Benders cuts are valid only for convex
(LP) subproblems. The method used here is option (1) of the standard
list:

1. The feeder subproblems are solved as **LP relaxations** for the
   cuts. The master keeps the upstream integers (transformer modules).
2. Each feeder is **re-solved as a MIP** twice: capped at the master's
   head imports, and priced at the master's head prices.
3. For each variant, the upstream MIP is solved again at the head
   imports the feeder MIPs actually take, and the cheaper variant is
   kept. The result is a feasible integer plan, so its cost is an
   upper bound. The lower bound is that of the LP relaxation.

The other options are not implemented: fixing the LV integers from the
master or two-pass, Lagrangian or strengthened Benders cuts, and
precomputed LV P-Q(-w) flexibility polytopes [19], [20].
`test_mip_decomposition_consistent_with_monolithic` checks that the
decomposed MIP cost is no better than the monolithic MIP (up to the
two MIP gaps) and within 2 % of it.

**Time modes** (`--time-mode`):

- **peak** (default) is one 24 h day, in USD/day.
- **typical** is one dimensioning year of `N` typical days, one
  periodic stage each (`period_hours = 24`). The block duration is the
  day's weight in days/yr, the objective is USD/yr with the annuity
  per year, and the BESS cycle closes per day. The peak day comes
  first, so capacity is sized by the peak and inherited by the other
  days.
- **multiyear** is one block of typical days per year over `--years`.
  Demand grows as `growth^((y+1)/Y)` (or `--growth-rate`), costs are
  discounted at the social rate per year, and expansion timing is
  decided by the model.

The default days are illustrative. `--typical-days` reads a CSV, or
the JSON of `opendss2gtopt-vad-days`, which selects `N` representative
days from a year of hourly series. That tool uses the duration-curve
MILP of Poncelet et al. [21], solved with HiGHS via scipy, and **always
forces the peak day** (weight at least 1 day). Forcing the peak day is
our own VAD criterion, not part of [21]. In the decomposition, every
cut is per block of every stage, so the modes need nothing special.
The master's chronological `prev()` runs across stages.

**Results.** Solver: HiGHS 1.16 (one thread) for the published table. Load growth is 1.6 (dimensioning year) and the band is ±6 %;
the multiyear mode has 4 years. Systems:

- IEEE 123 alone (residential shape).
- The 4-feeder substation: IEEE 123 residential, IEEE 34 rural (SubXF
  stripped), synthetic 251-bus commercial and synthetic 251-bus
  (seed 2) residential, all re-based to 13.2 kV.
- The meshed example: a 66 kV triangle, two 66/13.2 kV substations, a
  13.2 kV ring and eight 0.4 kV LV feeders. The upstream uses DC
  Kirchhoff; the monolithic case uses LinDistFlow with the loop KVL
  relaxed.

Annualised values are as follows: peak is x 365, typical is as is,
and multiyear is PV x CRF(6 %, 4 yr). Times are wall-clock on a shared
18-core host and are noisy.

| solver | system | time | mip | method | objective | annualised [kUSD/yr] | LB | sub MVA | feeder lines | BESS | losses MWh | solve s | wall s | iters |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| highs | ieee123 | peak | lp | monolithic | 8775.1 | 3202.9 |  | 0.00 | 54 | 0.00 | 1.6 | 212.3 | 228.5 | 1 |
| highs | ieee123 | peak | lp | two-pass+1 | 8775.1 | 3202.9 |  | 0.00 | 54 | 0.00 | 1.6 | 491.5 | 508.7 | 2 |
| highs | ieee123 | peak | lp | benders | 8775.1 | 3202.9 | 8775.1 | 0.00 | 54 | 0.00 | 1.6 | 278.1 | 286.3 | 1 |
| highs | ieee123 | peak | mip | monolithic | 8949.9 | 3266.7 |  | 0.00 | 14 | 0.00 | 1.6 | 1425.8 | 1431.2 | 1 |
| highs | ieee123 | peak | mip | two-pass+1 | 8950.1 | 3266.8 |  | 0.00 | 13 | 0.00 | 1.6 | 2391.0 | 2396.6 | 2 |
| highs | ieee123 | peak | mip | benders | 8950.6 | 3267.0 | 8775.1 | 0.00 | 12 | 0.00 | 1.7 | 5593.5 | 5618.3 | 1 |
| highs | ieee123 | typical | lp | monolithic | 2463274.0 | 2463.3 |  | 0.00 | 43 | 0.00 | 376.6 | 4068.3 | 4081.1 | 1 |
| highs | ieee123 | typical | lp | two-pass+1 | 2463274.0 | 2463.3 |  | 0.00 | 43 | 0.00 | 376.6 | 8851.0 | 8869.0 | 2 |
| highs | ieee123 | typical | lp | benders | 2463274.0 | 2463.3 | 2463273.9 | 0.00 | 43 | 0.00 | 376.6 | 4777.0 | 4787.5 | 1 |

How to read the table:

- The HiGHS typical-day MIP and the multiyear runs were not finished
  when this page was written.
- "two-pass+n" is the price-directed pass with *n* repricing rounds.
- LB is the Benders lower bound. It is blank when a box binds or the
  method gives none.

Findings:

- **LP.** Every decomposed method reaches the monolithic optimum to 6
  digits.
- **Peak-day MIP.** The decomposed plans are within 0.01 % of the
  monolithic MIP (8949.9): two-pass 8950.1, Benders 8950.6.
- **Typical-day MIP.** In the iteration runs (not tabulated) two-pass and Benders found a plan 0.01 % *below* the
  monolithic MIP, which stopped at its 1e-3 gap.
- **Benders MIP** is slow: one master MIP per iteration, about 4x the
  monolithic MIP on the peak day.

**Comparison with the closest published design.** Moradi-Sepahvand,
Amraee, Aminifar and Akbari [17] plan DC transmission with LinDistFlow
distribution networks (IEEE 24-bus RTS with four 33-node feeders) by
Benders decomposition. They exchange the active-power interchange and
the interface LMPs, which is the same coupling as here (P per block,
priced at the upstream bus price). Their model adds BESS, EV stations
and demand response. We add the LP Lagrangian bound for certification,
the box trust region, the voltage-level layering, and the
typical-day/multiyear time grids. Their case is replicated below
(*Benchmark: coordinated T&D expansion*). Jooshaki et al. [18] give MV expansion
benchmarks (54 and 138 nodes) whose data need an IEEE DataPort login.

**Open items.**

- Cuts in Q and w: `qgen`/`vsq` are PAMPL variables now; the
  decomposition does not emit them yet.
- A native value-function (cut) element would avoid one accumulator
  row per block.
- An exact LinDistFlow upstream needs the LinDistFlow-mesh loop rows,
  which now exist as `ldf_loop_rows`. The decomposition has not yet
  been run with a LinDistFlow upstream.
- [17] is replicated below.
- [18] (needs an IEEE DataPort account) was skipped.  Muñoz-Delgado
  et al. [35] (input data on Zenodo [36]) is replicated below.
- The MATPOWER reconfiguration cases (`case33bw`, `case136ma`) add
  nothing new for the decomposition: switching is not modelled, and
  33bw is already the feeder of [17].

### Stochastic VAD: transmission prices and climate

`opendss2gtopt-vad-stochastic` (`vad_stochastic.py`, opt-in) turns a VAD
case into a two-stage stochastic case:

- **First stage:** investments, shared by all scenarios. gtopt creates
  the capacity columns once per scene.
- **Second stage:** operation (losses, DER and battery dispatch,
  curtailment, ENS) for each scenario, weighted by `probability_factor`.

The tool solves the case monolithically. The decomposed VAD above
still needs a single scenario.

**Prices.** The upstream prices are the LMPs that a gtopt
**transmission** run writes (`Bus/balance_dual`). This run can be a
multi-hydrology monolithic run or an SDDP simulation, including the
plp2gtopt CEN cases. The LMPs are in USD/MWh and are not weighted by
probability or discount (checked on a 2-scenario probe).

`--map` is a CSV of `vad_generator,transmission_bus` lines; `--bus`
maps every `type: import` generator to one bus. A transmission bus
without a dual is an error.

The probabilities are the `probability_factor` values of the
transmission run, normalised to sum to 1.

**Time alignment.** Each VAD stage is a pair (year, typical day) of 24
hourly blocks, or any other grid. The transmission stages are placed
on a calendar by their cumulative block hours.

- **Year.** VAD year `y` takes the transmission blocks of the stages
  that overlap hours `[(y + year_offset)·8760, +8760)`. Each block is
  weighted by its duration times the overlapped fraction of its stage.
  Past the transmission horizon, the last year is held.
- **`index`.** Same stages and blocks on both sides; mapped 1:1.
- **`hour`.** For hourly chronological transmission blocks. VAD hour
  `h` gets the duration-weighted mean LMP of the transmission hours
  `h` of the year, so every typical day shares one daily profile.
- **`rank`.** For any transmission blocks, such as PLP load blocks.
  The VAD blocks of a year are sorted by total demand, and the
  transmission blocks by price, both as duration curves. Each VAD
  block gets the mean price of the matching slice of the
  price-duration curve. This assumes load rank = price rank, and it
  preserves the duration-weighted mean.
- **`mean`.** One price per (scenario, year).
- **`auto`.** `index` when the grids match; else `hour` when the
  transmission blocks last 1 h and every VAD stage has 24 blocks;
  else `rank`.

**How the scenario price reaches gtopt.** `Generator.gcost` has only
(stage, block) dimensions, so no C++ change is needed:

- Every import generator is cloned once per scenario. Each clone is
  priced at its scenario's LMP and gated by a `GeneratorProfile`, a
  (scenario, stage, block) schedule: 1 in its own scenario, 0
  elsewhere. Clones import only.
- With `--export-cap`, sales back to the grid use a price-sensitive
  `Demand` per scenario (`fcost` = LMP), gated the same way.
  - An unserved export costs `fcost`, so the objective carries the
    constant `Σ p_s d_b δ_b fcost lmax`.
  - The reports remove this constant (`export_offset`).

**Climate, drought and fire** (`vad_scenarios.py`). A *realisation* is
one weather year, historical or projected (a year × SSP pathway with
ARClim deltas). It carries its temperature, SPEI-12 drought index and
fire-weather level together, so their correlations hold by
construction. The weather → load, flow and rating models live
elsewhere: the temperature-driven Demand of `feat/der-prosumer` and the
drought/fire research. This tool applies their output as **named
per-scenario multipliers**:

- **On `Demand.lmax`:** heating and cooling, or irrigation
  `1 + β·max(0, −SPEI)·season·daytime`.
  - `lmax` becomes `L·max_s m_s`, and a `DemandProfile` sets the
    load at `L·m_s`; only what is missing from it is unserved energy.
- **On a `GeneratorProfile`:** run-of-river PMGD `Q(h)/Q_mean`, or
  smoke on PV.
- **On line ratings:** `Line.dlr` with one critical span.
  - The precomputed rating [MW] is `tmax_ab·m`, combined with
    `limit_mode = min`.
  - `m = 0` de-energises the line, as in a PSPS shut-off.
  - Expandable lines are skipped, because a precomputed MW rating
    would also cap the reinforcement.

The selectors are an element name, `type:<type>`, a glob or `*`. The
first matching rule wins.

**Shared weather layer.** `--manifest` takes the
`weather_manifest.json` of a `gtopt_weather` build (see
`docs/scripts/gtopt_weather.md` on `feat/weather-scenarios`). Its
weather scenarios become the realisations, and their ids and
probabilities are read from the manifest.

- A VAD weather build made `--from-manifest` the transmission build
  shares the transmission's scenario uids. Each price scenario is then
  joined with the weather scenario of its uid: hydrology year = weather
  year.
- A uid that is missing from the manifest gets the mean weather.
- `--climate-rules` maps a manifest scenario to its multipliers. The
  key is the uid, the name, the weather year or `default`, in that
  order of precedence.
- `manifest_id` is copied into `results.json`.

**Scenario tree.**

- **With `"link": "hydrology"`:** a transmission scenario pairs with
  the realisations of its own hydrology year. The dry hydrology year
  is the drought year, and the probability is `p_t·p_r / Σ p_r(same
  year)`. A transmission scenario without a matching realisation gets
  the mean weather.
- **Without a link:** the tree is the product `p_t·p_r`, which
  assumes independence.
- **`--stochasticity price|climate|joint`:** fixes the other dimension
  at its mean. This separates the VSS and EVPI of each source.

**Scenario reduction** (`--scenarios K`, or a comma list for a
sensitivity) is k-medoids on:

- the mapped price profiles, weighted by the VAD block durations;
- the standardised realisation features (peak temperature, SPEI, FWI
  blocks, ...).

These medoids are always kept:

- the scenarios of the highest and lowest mean price;
- every realisation marked `keep` (worst fire and worst drought
  years);
- the most extreme scenario of each feature.

Each medoid carries the probability of its cluster.

**Value of the stochastic solution.**

- RP: the stochastic optimum.
- EV: the plan at mean prices and mean weather.
- EEV: the stochastic case with the EV plan pinned by `capainst` user
  constraints.
- WS: each scenario solved alone with perfect foresight.
- VSS = EEV − RP, and EVPI = RP − WS.

Analytic tests check these values:

- **Price test.** Import at 20 or 100 USD/MWh (mean 60) and a 1 MW DG
  at 50 USD/MWh plus 15 USD/MWh-yr. The DG is built only by the
  stochastic plan: VSS = 10·8760 and EVPI = 7.5·8760.
- **Weather test.** A load of 1 or 2 MW (mean 1.5) at an import price
  of 100. The DG size is 2 MW against 1.5 MW: VSS = 5·8760 and
  EVPI = 7.5·8760.

**Risk.** `--risk cvar` (`--cvar-alpha`, `--cvar-weight`) sets gtopt's
`model_options.risk_measure = cvar`. gtopt minimises
`(1−λ)E[C] + λ·CVaR_α[C]` of the operating cost. It is implemented
only for the monolithic single-phase LP; SDDP and cascade reject it.
The stochastic multi-year VAD with CVaR must therefore be solved
monolithically. CVaR of ENS alone is not available.

**Limits and C++ wishes.**

1. **A scenario-indexed `Demand.lmax`.** Alternatively, a
   `DemandProfile` mode that scales `lmax` instead of capping the
   served load. This would remove the inflated `lmax`.
2. **A per-scenario rating *factor* on the installed line capacity.**
   This would make derating and PSPS apply to expandable lines too.
3. **A scenario-indexed `Generator.gcost`.** One import generator
   would then replace the S gated clones.
4. **PAMPL bug:** raw user-constraint expressions do not parse
   scientific notation. `capainst <= 1e-06` is read as `<= 1`. The tool
   writes fixed-point numbers. This was found while pinning plans.
5. **`Line.in_service`** is (stage, block) only, so outage schedules
   go through the DLR rating.
6. **The LinDistFlow MVA polygon.** It is not yet verified that a DLR
   rating of 0 also caps Q in that polygon.

**Case: IEEE 123, typical days, LP (iteration run).**

- **Prices.** The transmission run is the Table II reduced T&D case of
  the benchmark below. It has 4 wind years (capacity-factor scale 0.6,
  0.9, 1.1 and 1.4 with hourly noise; hydrology labels 1998–2001;
  p = 0.25 each) and is solved as one stochastic transmission LP.
- **Mapping.** The VAD source takes the LMP of bus 22 in `rank` mode.
- **Weather.** Four synthetic realisations, linked by year:
  - normal (p 0.5);
  - hot (0.2): +10 % summer 13–20 h, ratings −3 % at midday;
  - cold (0.2): +12 % winter evenings and mornings;
  - heatwave (0.1, `keep`): +25 %, ratings −10 % at midday.

  The linked tree gives each joint scenario the transmission
  probability (0.25), so the joint mean weather is hotter than the
  climate-only mean.
- **Units.** The objective is USD/yr. The investment is the annualised
  capacity cost.

| Stochasticity | RP | EV | EEV | WS | VSS | EVPI | RP investment | EV investment |
|---------------|----|----|-----|----|-----|------|---------------|---------------|
| price only | 725 970.6 | 725 970.6 | 725 970.6 | 725 970.6 | 0.0 | 0.0 | 2 936.3 | 2 936.3 |
| weather only | 729 403.4 | 725 970.6 | 732 395.1 | 727 983.5 | 2 991.7 | 1 419.9 | 3 631.3 | 2 936.3 |
| joint (linked) | 742 988.0 | 738 657.7 | 744 692.5 | 741 674.1 | 1 704.5 | 1 313.9 | 5 996.6 | 3 058.4 |

Findings:

- **Price uncertainty alone is worth nothing here.**
  - The bus-22 LMPs are flat at 25–33 USD/MWh in every wind year
    (thermal on the margin).
  - In an LP the plan is then the same at every price, so VSS = EVPI
    = 0.
- **Weather uncertainty changes the plan.**
  - The stochastic plan reinforces more (investment 3 631 vs 2 936
    USD/yr: the regulator and 24 line upgrades are larger), which
    hedges the hot and heatwave years.
  - Pinning the mean-weather plan costs 2 992 USD/yr more (0.4 %).
- **Joint stochasticity.** VSS is smaller (1 704.5 USD/yr) because the
  mean-weather case is already hot. The stochastic plan doubles the
  investment.
- **Solver.** HiGHS takes 4 061 s for one monolithic typical-day LP of
  this case, so the HiGHS replication of the 4-scenario tree (joint
  only) was left running and is not in this table.

**Published stochastic benchmarks.** None with open data was found:

- The UCLM integrated T&D expansion under uncertainty (36 and
  334-node systems, Muñoz-Delgado et al., IEEE TSG 2021) has its
  results on IEEE DataPort (subscription), but its input data are on
  Zenodo (CC BY 4.0): it is replicated in *Benchmark: integrated T&D
  expansion* below (its uncertainty is a static scenario set, not a
  tree).
- So do the reliability DEP sets of Jooshaki et al. (24 to 138
  nodes).
- The 24-node data of the 2015 joint DG/network paper are not online.

Following the validation rule, the method is therefore checked on:

- the analytic two-scenario cases of the tests (closed-form VSS and
  EVPI);
- the IEEE 123 study above.


### Benchmark: coordinated T&D expansion of Moradi-Sepahvand et al. [17]

**Not used for validation.**  Table II's plan, fixed
in this model, sheds load (bus 6), and with `--paper-ops` it is
infeasible.  The full MIPs (about 24 000 binaries) did not finish in
1–2 days.  The T&D validation case is the 36-node system of
Muñoz-Delgado et al. [35] (next section).  This section is kept as a
record of the builder.

[17] plans the IEEE 24-bus RTS (DC power flow, 3 stages of 2 years,
96 chronological representative hours) together with four IEEE
33-node distribution systems (LinDistFlow) hanging from buses 22, 17,
12 and 11, and solves the coordinated problem by Benders decomposition
(CPLEX in GAMS). The input data are the authors' archive
`InputTSODSO.rar` (`24bus.xlsx`, `33bus.xlsx`,
`All_Data_NL_2019.xlsx`). The archive states no licence, so it is
**downloaded at run time** and nothing from it is committed. The case
builder is `scripts/opendss2gtopt/bench_tsodso.py`
(`opendss2gtopt-bench-tsodso`):

```bash
# needs unrar, 7z or bsdtar to unpack the archive
opendss2gtopt-bench-tsodso -o tsodso                     # Table II case
gtopt tsodso/tsodso_reduced.json -d out --solver highs
opendss2gtopt-bench-tsodso -o tsodso --summarize out     # totals, plan
opendss2gtopt-bench-tsodso -o tsodso --coordinated \
    --gtopt "$(which gtopt)" --solver highs \
    --methods two-pass,benders                           # T&D, decomposed
```

**Cost convention.** Eq. (1a) of [17] charges every investment its
annuity `CRF(r, LT) x capex` for both years of every stage from the
build stage to the horizon end, discounted to mid-stage
`(1+r)^-(2t-1)`. Eq. (1c) charges operation `2 x 8760 x sum_h rho_h
cost_h` per stage, discounted to the stage end `(1+r)^-2t`. gtopt
discounts both with the stage factor `(1+r)^-2t` (block durations
`rho_h x 2 x 8760` h), so the builder multiplies the annuities by
`(1+r)`. r = 5 %. The lives are not all printed in [17]. They were
backed out of its Table II: 40 years for lines (the plan's two
stage-1 lines give 460.6 M$ against the published 465.24 M$; the rest
is the stage-2/3 lines), 20 years for wind, 15 for BES (from the
archive) and 25 for TDG (from the archive).

**Mapping.**

| [17] | gtopt |
|------|-------|
| DC OPF, candidate circuits `Y_{t,l,c}` with big-M KVL | 2 candidate circuits per corridor (`capmax` = rating, integer). The KVL row of an unbuilt candidate is relaxed by `model_options.candidate_line_kvl_disjunctive` (big-M = shortest existing-path angle spread, `kirchhoff_mode = node_angle`). `--candidate-kvl line-commitment` keeps the earlier workaround: a `LineCommitment` big-M whose status a user constraint pins to `capainst / Pmax`. Both give the same optimum (see below) |
| line cost `IC + Rw` per km, `TSb` for corridors to the new buses 25, 26 | `annual_capcost` per MW of the circuit |
| thermal units, 3 linear cost segments | 3 generators of `Pmax/3` each (all `Pmin = 0` in the data) |
| WPP candidates (180 MW at 3, 6, 12, 14; 300 MW at 25, 26), `IW` 2 M$/MW | expandable wind generators with the `WF` profile, continuous size |
| wind curtailment cost `Cwc` 2000 USD/MWh | `gcost = -2000` plus `2000 x 8760 x mean(WF)` per installed MW in the annuity (the same cost up to a constant) |
| RPS (3b): wind >= alpha t/T x stage peak, alpha = 20 % | one user constraint per stage |
| BES, 3 types at 7 buses | `--variant bes`: integer batteries |
| 33-node systems: existing feeders (radial + 5 ties), candidate feeders `IF + DR` per km, `DSb` for new nodes, TDG 3 MW (3 segments), WDG | LinDistFlow feeder case per system. Existing feeders include the 5 ties, closed, so each system is meshed: `ldf_loop_rows = auto` adds the linearised loop (angle) rows, which [17] does not write (eq. 12 only); TDG has one generator with piecewise `heat_rate_segments`; substation import <= 4 MW (`Node data` d1) as the head link rating |
| interface: P exchange priced at the interface LMP | the head equivalent and Benders cuts of this page (upstream = transmission, DC). The monolithic reference is gtopt's mixed per-zone model: DC buses (`Bus.network_model = "dc"`) for transmission, LinDistFlow for the feeders, the head links as boundary branches (w = 1 pu at the transmission end, Q free) |

**Not modelled by default** (each makes our model cheaper or equal):
- unit commitment (all `Pmin = 0` in the data, so the binaries `J` of
  (2a)-(2c) are redundant);
- ramp limits (2d), the flexible-ramp reserve (4a)-(4c), the per-stage
  curtailment cap `beta` (3e) and the BES mode binaries (5c)-(5d):
  these are added by `--paper-ops` (below);
- EV taxi charging stations and demand response.

**Paper operating constraints (`--paper-ops`,
`scripts/opendss2gtopt/tsodso_ops.py`).** They are opt-in and use only
existing gtopt elements: decision variables, raw user constraints with
`generation_prev` and `prev()`, and the battery mode binaries. Here
`P_{i,h}` is the sum of the 3 cost-segment generators of unit `i`,
`R_{i,h}` the reserve (a `DecisionVariable` per unit and block) and
`Pw_w` the installed wind (`capainst`).

| [17] | gtopt row (per stage `t`) |
|------|---------------------------|
| (2d) `P_h + R_h - P_{h-1} <= RU`, `P_{h-1} + R_h - P_h <= RD` | one user constraint per unit and direction over blocks 2..96 of the stage (`generation_prev`); the first hour has no predecessor in [17]. `RU = RD = RampRate` of the data |
| (4a) `0 <= R_h <= P_h` | `R - P <= 0` |
| (4b) `R_h + P_h <= Pmax` | `R + P <= Pmax` |
| (4c) `sum_i R_h >= 3 % x load_h + 5 % x Wf_h x sum_w Pw_w` | one row per block. `load_h` is the block's total `lmax`, i.e. `(1+Lg)^2t Lf_h sum Ld^pk` |
| (1c) reserve cost `chi x Cg^{s=1}_i x R`, `chi = 10 %` | `DecisionVariable.cost = 0.1 x Cg^{s=1}_i`, `cost_type = power` (weighted like `gcost`) |
| (3e) `sum_{w,h} PC_{w,h} <= beta sum_{w,h} Wf_h Pw_w`, `beta = 35 %` | a running sum `c_h = c_{h-1} + sum_w (Wf_h Pw_w - P_{w,h})` (a block `DecisionVariable`, `prev()`), restarted at each stage, and `c_96 - beta sum_h Wf_h sum_w Pw_w <= 0`. The sum is unweighted over the representative hours, as in (3e) |
| (5c)-(5d) `U` charge/discharge binaries | `Battery.commitment = true`, `exclusive_charge_discharge = true` |

The duals of these rows are the reserve and curtailment prices in
`UserConstraint/constraint_dual_*.csv`.

**What the paper's constraints change** (BES variant):

- **LP relaxation.** 4128.19 M$ with `--paper-ops` against 4119.15
  M$ without. No BES is built even in the LP.
- **Curtailment cap (3e)** never binds; its dual is 0. With the
  unweighted sum, our plans curtail 34–59 MWh-per-representative-hour
  in stage 3 against a cap of about 15 500.
- **Reserve and ramps.** The requirement row (4c) and the ramps of
  units 13, 14 and 23 bind in some hours, but their duals are small
  (at most 3.4 k$ per MW in an hour).
- **Table II's plan, fixed in our model** (RPS rows dropped: the
  published stage-1 wind of 285 MW is below the 291.2 MW that (3b)
  gives with the archive's loads):
  - BES investment 292.60 M$, which matches the published 292.6 M$
    and confirms the BES cost data and conventions. Wind is 532.3
    M$ against 534.23.
  - Total 5439.3 M$. Bus 6 sheds 83 GWh at 10 000 USD/MWh, and
    112.6 GWh of wind is curtailed in stage 3.
  - In our network, bus 6 is import-limited. Our optimum relieves it
    with the candidate line 6-10 (`c10_6_10_1`, stage 2). Table II
    has no 6-10 line but places a 100 MW / 600 MWh BES at bus 6.

So, with the archive's data, the BES of [17] is not paid for by the
reserve or by the curtailment cap. In [17] the batteries stand in for
transmission into load pockets (bus 6 and others), and in our network
data a line is cheaper. The difference lies in the network data or
the candidate set (the ratings and costs of the 6-10 corridor and the
corridors into buses 25 and 26), not in the operating constraints.

**Assumptions where [17] is ambiguous** (documented in the builder):
- The load growth `(1+Lg)^2t` is applied from stage 1, as in eqs. (3b)
  and (16).
- The interface buses' 12 MW are the distribution systems seen from
  transmission. In the coordinated run they are replaced by the
  33-node systems at the IEEE 33-node peak (3.715 MW; the `Node data`
  `Pd` are shares). With a 4 MW substation and a 5 MW head feeder, a
  12 MW system could not be served.
- Voltage band 0.90-1.10 pu, head at 1.0 pu.
- No value of lost load is given; 10,000 USD/MWh is used (no
  shedding in the solutions).

**Results** (M$ present value; times only for the HiGHS 1.16 runs, on
a shared 18-core host, noisy):

| Case | Method | Objective | Investment | Operation | Time |
|------|--------|-----------|------------|-----------|------|
| [17] Table II (uncoordinated, with BES) | GAMS/CPLEX | 4371.52 | 1292.12 | 3079.40 | — |
| [17] coordinated | GAMS/CPLEX | 4292.0 | 1285.5 | 3006.5 | — |
| Uncoordinated, reduced (no BES), LP | HiGHS 1.16 | 4119.15 | 887.48 | 3231.67 | 253 s |
| Uncoordinated, reduced, MIP | built-in KVL | 4215.04 | 946.36 | 3268.68 | — |
| Uncoordinated, with BES, MIP | built-in KVL | 4215.02 | 946.36 (BES 0) | 3268.66 | — |
| Same, plan of the LineCommitment workaround fixed | built-in KVL | 4242.61 | 904.95 | 3337.67 | — |
| Same, LineCommitment workaround (`cycle_basis`) | MIP | 4198.57 | 904.95 | 3293.62 | — |
| Coordinated, DC feeders, LP (built-in KVL, HiGHS) | monolithic | 4077.470 | | | 2241 s |
| | two-pass | 4077.471 | | | 681 s |
| | Benders (3 it.) | UB 4077.511 | | | 1857 s |
| Coordinated, DC feeders, LP (workaround) | monolithic | 4068.023 | | | — |
| | two-pass | 4068.026 | | | — |
| | Benders (3 it.) | UB 4068.026, LB 4068.019 | | | — |
| Coordinated, LinDistFlow feeders, LP | monolithic (mixed DC/LinDistFlow) | 4076.826 | | | — |
| | two-pass | 4076.826 | | | — |
| | Benders (3 it.) | UB 4077.384, LB 4076.825 | | | — |

Findings:

- **The decomposition is exact on the LP.**
  - The two-pass reaches the monolithic optimum to 1e-8 relative.
  - The Benders bounds bracket it: LB 4076.825 vs mono 4076.826.
  - The coordinated monolithic case is gtopt's mixed per-zone model:
    DC transmission, LinDistFlow 33-node feeders closed in their 5
    ties, `ldf_loop_rows = auto`.
  - The decomposed runs are 3 to 7 times faster than the monolithic
    one.
- **The LineCommitment workaround is not equivalent.** It ran under
  `kirchhoff_mode = cycle_basis`, the default at the time.
  - Its optimal plan, fixed in the built-in model (`node_angle`),
    costs 4242.61 M$ instead of 4198.57 M$. The extra 44 M$ is all
    operation.
  - So under `cycle_basis` the workaround under-enforces KVL, as
    expected for loops of built candidates whose ends are not linked
    by existing lines (buses 25 and 26).
  - Use the built-in option with `node_angle`; it is the default of
    the builder.
- **Coordination saves** 42 M$ in the LP with the built-in KVL
  (4119.15 → 4077.47, HiGHS). The LP relaxations of the two KVL forms
  differ (big-M), so the 4068.0 workaround LP is not comparable.
  - [17] reports 80 M$ (4371.5 → 4292.0).
  - Part of the gap is that the coordinated case serves the 33-node
    systems (3.7 MW each) instead of the 12 MW interface loads.
- **The absolute level is 5–7 % below [17].** The model leaves out the
  unit commitment, the ramp and flexible-ramp reserve, and the
  curtailment cap. Table II also includes a BES plan with 292.6 M$ of
  BES investment.
- **BES.** In our BES variant the MIP builds **no** storage
  (4215.02 M$, the same plan as the reduced case). In [17] the
  batteries are paid by the flexible-ramp reserve and the wind
  curtailment cap, and neither is modelled here. With pure energy
  arbitrage on the 4 representative days, the BES capex is not
  recovered.
- **Integer runs.** The reduced MIP with the built-in disjunction is
  optimal at 4215.04 M$ (lines 412.25, wind 534.11), 27.6 M$ below
  the workaround plan. It is 3.6 % below Table II, which also
  includes BES. It is a long solve, and the coordinated monolithic
  MIP is longer still, while the decomposed runs need one feeder MIP per
  system per pass.

### Benchmark: integrated T&D expansion of Muñoz-Delgado et al. [35]

This is the T&D **validation case**: a literature system whose data can
be built exactly and whose optimum is published.  [35] plans a
Garver-based 6-node transmission system (DC power flow) together with
two 15-node distribution systems (linearised AC, no losses) hanging
from nodes 4 and 5.  It is a static target-year model.  Its 420
operating conditions are 3 demand-growth scenarios (1.1, 1.0, 0.9,
equiprobable) times 4 seasons times 35 clustered demand/wind
conditions.  Costs are annual, and the annual investment budget is
25 M$, eq. (10).  The data are the CC BY 4.0 electronic companion of
the same group's 2025 paper [36], downloaded at run time.  Its annual
costs per MVA reproduce Table II of [35].  The builder is
`scripts/opendss2gtopt/bench_itdep.py` (`opendss2gtopt-bench-itdep`):

```bash
opendss2gtopt-bench-itdep -o itdep                          # no DG
opendss2gtopt-bench-itdep -o itdep --dg --name itdep36_dg   # with DG
gtopt itdep/itdep36.json -d out --solver cplex \
  --set solver_options.mip_gap=0.01 \
  --set solver_options.log_level=2 --set solver_options.log_mode=detailed
opendss2gtopt-bench-itdep -o itdep --summarize out          # Table II split
```

`--conditions K` keeps the K longest conditions per season (hours
rescaled) and `--growth-scenarios` a subset of the growth scenarios.
These reduced cases do not represent the year (the longest conditions
are low-wind ones); they are for tests only (`cases/itdep36_c1`).

**Mapping.**

| [35] | gtopt |
|------|-------|
| DC transmission, candidate circuits with big-M KVL (43) | mixed per-zone model (`ldf_voltage_max`): transmission buses DC, `candidate_line_kvl_disjunctive`, `kirchhoff_mode = node_angle`; 8 binary candidates |
| linearised AC distribution (22)-(25), (44) | LinDistFlow zone without losses; candidate drop rows with big-M from the voltage bounds |
| impedances in p.u. | 100 MVA base: 100 kV transmission (x_Ω = 100 x_pu), 10 kV distribution (r_Ω = r_pu, x_Ω = x_pu) |
| \|P\|, \|Q\| ≤ S boxes (27)-(38) | `mva_polygon_sides = 4` (the 4-sided polygon is exactly the box) |
| interface nodes, v = 1 (41)-(42) | boundary branches: w = 1 at the DC end, `ldf_boundary_q = free` |
| replaceable feeders (11.7 → 23.4 MVA) | candidates with `Line.replaces` (10 binaries) |
| radiality (40) | `ldf_radiality` (spanning forest; it also forces the 4 new nodes to be connected, which (40) leaves to the costs); 10 new feeders |
| budget (10) | one raw user constraint on the capacities |
| 3 growth scenarios x 140 conditions | 420 blocks of duration π_ω Δ_bs (static: the objective is the same as with scenarios) |
| wind (node 1, ≤ 250 MVA; DG ≤ 5 MVA per distribution node), continuous sizes | expandable generators with the node's wind profile |
| wind DG \|Q\| ≤ μ x (36), (38) | unity power factor (default; a restriction) or `--dg-q box` (\|Q\| ≤ 5 MVA, a relaxation): gtopt's Q bounds are fixed numbers |
| load-shedding cost per load | `Demand.fcost` |

**Results** (gtopt, gap 0; [35]:
CPLEX 12.9 in GAMS, gap 0):

| Case | Item (M$) | gtopt T | gtopt D | [35] T | [35] D |
|------|-----------|---------|---------|--------|--------|
| no DG | generation investment | 22.621 | 0 | 22.620 | 0 |
| | network investment | 2.317 | 0.062 | 2.317 | 0.063 |
| | production | 71.574 | 0 | 71.576 | 0 |
| | load shedding | 0.324 | 6.358 | 0 | 6.682 |
| | **total** | **103.256** | | **103.258** | |
| with DG | generation investment | 10.214 | 13.182 | 10.214 | 13.182 |
| | network investment | 1.545 | 0.059 | 1.545 | 0.059 |
| | production | 65.561 | 3.925 | 65.691 | 3.794 |
| | load shedding | 0.829 | 0.219 | 0.362 | 0.687 |
| | **total** | **95.534** | | **95.534** | |

- **The optimum is reproduced**: 103.256 vs 103.258 M$ (−0.002 %)
  without DG, 95.5338 vs 95.534 M$ with DG.
- **The plans match Fig. 1 of [35].**
  - Without DG: wind 188.5 MVA at node 1; circuits 1-5, 2-3, 2-6, 3-5
    and 4-6; 70.2 MVA of feeder capacity added per system.
  - With DG: wind 85.1 MVA at node 1; circuits 2-6, 3-5 and 4-6; DG at
    its 5 MVA bound except at nodes 54, 55 and 511 (3.0, 2.9 and 4.2
    MVA, as in the text of [35]); 40.0 and 70.1 MVA of DG per system;
    70.2 and 58.5 MVA of feeder capacity added.
- **The T/D split of shedding and production is degenerate.**
  Transmission load 4 and the loads of the system under it have the
  same shedding cost (11 000 $/MWh), and the node-1 unit and the
  existing DG the same production cost (60 $/MWh).  The totals per
  item match.
- **Reactive power of the wind DG hardly matters here.**  The
  unity-power-factor restriction reaches the published optimum; the
  `--dg-q box` relaxation (|Q| ≤ 5 MVA) gives 95.518 M$ (−0.017 %),
  so [35]'s value lies between the two.
- **Size.**
  - The MIP has 28 binaries (8 transmission, 20 distribution); the
    wind sizes are continuous.

What the case exercises: the mixed DC/LinDistFlow model with boundary
branches, the disjunctive candidate KVL on the DC side, candidate and
replacement feeders with big-M drop rows, the radiality rows, the box
MVA limits, generator Q ranges and load power factors, expandable
profiled generators, and a user constraint on capacities.  No gtopt
bug was found.

**Tests.**

- Unit: `scripts/opendss2gtopt/tests/test_bench_itdep.py` (synthetic
  workbook) and `tools/test_check_itdep36.py`.
- Small e2e: `cases/itdep36_c1` (12 blocks, seconds, HiGHS and CPLEX).
- Large: `slow_itdep36_td_expansion` (registered with
  `-DGTOPT_SLOW_TESTS=ON`) runs `tools/check_itdep36.py` on the full
  case without and with DG.  It passes when the total is within 0.01 %
  of Table II, the investment items are within 5 k$, and the Fig. 1
  circuits and the quoted DG sizes are reproduced.  It uses CPLEX when
  available, else HiGHS.

### Benchmark: multistage DEP of Jooshaki et al. [37]

[37] plans the radial expansion of four distribution systems (24, 54,
86 and 138 nodes) over yearly stages: feeder replacement or new
feeders with several conductor options, substation expansion with
transformer alternatives, energy bought at the substations, a
lossless linearised voltage drop and radial operation with switchable
sections.  Its proposed model adds the expected interruption cost
(reliability); the "simplified" variant of its Table II (24-node)
drops it.  The input workbooks are on IEEE DataPort
(doi:10.21227/81n1-zp95, CC BY 4.0).  The builder is
`scripts/opendss2gtopt/bench_dep.py` (`opendss2gtopt-bench-dep`):

```bash
opendss2gtopt-bench-dep "Input Data (24 node).xlsx" -o dep24 --system 24 \
  --alternatives 2
gtopt dep24/dep.json -d out --solver highs --set solver_options.mip_gap=0.001
opendss2gtopt-bench-dep "Input Data (24 node).xlsx" -o dep24 --system 24 \
  --summarize out                                   # Table II split
```

**Mapping.**

| [37] | gtopt |
|------|-------|
| yearly stages, 3 load levels | one stage per year, one block per level (hours as duration) |
| eq. (1): investment Inv_t/(r(1+r)^t), operation Op_t/(1+r)^t, last stage as a perpetuity | stage `discount_factor` (1+r)^-t for t < T and (1+r)^-(T-1)/r at T; the investment annuity entered as rr·C/(1+r) per year from the build year on (exact) |
| feeder replacement / new feeder, one of K conductors | candidates with `Line.replaces` / plain candidates, binary (`integer_expmod`); one raw user constraint per corridor (at most one option) |
| substation expansion + transformer alternatives | expandable generators at the substation bus; the substation cost merged into each alternative's annuity; one option per substation |
| energy cost pf·Δ·price on the MVA flow | generator `gcost` = pf × price per level (per substation in the 54/86/138 workbooks) |
| lossless drop V_i − V_j = αZf/V_b | LinDistFlow with r = Z·length, x = 0, Q = 0, substations at v_max; band 0.95-1.05 p.u. (not given in the data) |
| radiality (30)-(36), switchable sections (18)-(19) | `ldf_radiality`; built or replaced switchable sections as a candidate to an auxiliary bus plus an existing switchable line (gtopt switches only existing fixed lines); load-free nodes tied to a powerless root by a switchable line (gtopt's forest spans every bus, [37] counts only the connected nodes) |
| reliability terms | not modelled (feature F-REL) |

**Status (2026-12-14, upstream HiGHS 1.16.1; to be rerun with the HiGHS fork dse.3).**  The paper's values are Table II
(24-node simplified model: investment 4.339 M$, operation 191.736 M$)
and Table III (proposed model with reliability; 54-node 2.079 /
27.988 M$, 86-node 2.760 / 440.477 M$, 138-node 3.271 / 419.820 M$).

- A first 24-node build joined each load node to the forest from its
  first stage with load (`Bus.active`) and left built sections
  unswitchable.  It solved to gap 0 but kept 19 725 MWh unserved in
  stage 3: gtopt's forest must reach every active bus, and a built
  candidate cannot be opened, while [37] may open any switchable
  section, eqs. (18)-(19).  Excluding the unserved energy it gave
  4.200 / 181.019 M$.  The same schedule made the 54-node case
  infeasible: in stages 1-2 node 10, and in stages 5-6 node 32, has
  load but is reachable only through load-free (inactive) nodes.
  Both are model differences, not gtopt bugs, and led to the switch
  emulation and the optional-node roots of the mapping above.
- The emulated builds (more binaries) are much slower; their runs are
  pending.
- Not modelled: the reliability terms of the proposed model, so the
  54/86/138-node comparisons with Table III are bounds only (gtopt's
  Inv + Op should not exceed the paper's).
- The 54-node workbook does not mark existing branches; the 17
  existing ones are read from Fig. 2 (stage 1) of the results PDF, and
  which 8 are replaceable is unknown (`--replaceable all` relaxes it).


### Open, auditable tools for a VAD study

To our knowledge, no open-source, auditable tool plans distribution
expansion the way a VAD study needs: optimal investment, network
constraints, and a horizon of 15 years. The closest tools simulate or
optimise single operating points, but none of them plans investments
over years:

| Tool | What it does | What it does not do |
|------|--------------|---------------------|
| **OpenDSS** (EPRI, open source) [28] | Unbalanced multiphase distribution simulation: power flow, quasi-static time series (8760 h and longer), fault studies, harmonics, DER and hosting-capacity studies, controls (regulators, capacitors, inverter volt-var) | No optimisation and no network expansion: the user supplies every reinforcement and OpenDSS evaluates it |
| **GridLAB-D** (PNNL, open source) [33] | Agent-based time-series simulation of distribution systems: unbalanced power flow coupled with end-use load models (thermostatic loads, appliances), DER, retail markets and controls | No optimisation and no network expansion |
| **PowerModelsDistribution.jl** [29] | Unbalanced OPF and related optimisation problems (load shedding, state estimation) on one network | No multi-year investment planning |
| **pandapower** [30] | Balanced power flow, OPF, short circuit, time series | No distribution expansion planning |
| **NREL DISCO** [31] | Hosting-capacity and upgrade-cost analysis on OpenDSS models, with rule-based upgrades | Heuristic upgrades, not optimal investment; no multi-year plan |
| **RNM** (Reference Network Model, IIT Comillas) [32] | Builds reference networks from customer locations; RNM-US generated NREL's SMART-DS synthetic feeders | Not open source |

**SMART-DS** (NREL) [34] is not a tool but a public data set: synthetic,
validated distribution networks for San Francisco, Greensboro and Austin,
published as OpenDSS models, with load and PV time series. It is a
realistic test bed for VAD-style studies beyond the IEEE feeders, and
the reference against which gtopt's synthetic área-típica feeders are
validated.

A VAD study plans 15 years (2023-2037 in the 2024-2028 process [3]) with
yearly investment decisions, discrete candidates (conductors,
transformers, regulators, capacitors, switches) and voltage and thermal
limits in every block. The monolithic MIP of such a plan grows linearly
with the years and blocks, and its solve time grows faster: on IEEE 123
a 5-year plan is already a long solve.
Decomposition is therefore part of the method, not an optimisation
detail:

- **Benders by feeder** splits the area into its feeders below the
  substation, coordinated through the substation and transmission
  prices, and keeps the plan optimal for LP relaxations.
- **SDDP and the cascade** ([sddp.md](sddp.md), [cascade.md](cascade.md))
  split the horizon into yearly phases linked by the installed capacity.
  Cuts from relaxed levels (lossless, LP, reduced feeder) warm-start the
  final MIP level, which halves the time against plain SDDP on IEEE 123.

gtopt aims to fill this gap. Its objectives are:

1. **Open and auditable.** An AGPL planner where every constraint and
   cost is in the input files and the LP; the OpenDSS model is the
   input (`opendss2gtopt`) and the AC reference (`gtopt2opendss`).
2. **Long horizons.** The 15-year VAD horizon is solved by
   decomposition (Benders by feeder, SDDP, cascade) instead of one
   monolithic MIP.
3. **AC validation integrated into the DC expansion processes.** The
   linear models (DC with losses in transmission, LinDistFlow in
   distribution) stay the planning core, and the AC power flow becomes
   part of every expansion method gtopt has (monolithic, SDDP, cascade
   and the investment master), not a separate after-the-fact study.
   Work in progress:
   - an AC check per block from gtopt's own dispatch, run in parallel
     on the solver work pool; a representative subset of blocks (peak
     net demand, solar peak, night) while iterating, and every block for
     the final validation;
   - feedback into the linear model as tightenings: line derates,
     AC-tangent loss corrections, and reactive-support and fault-level
     requirements on the reserve zones;
   - a fast relaxed AC screen that hints which constraints to add, so
     cascade levels carry them forward and only the last level runs the
     full AC check;
   - the same loop for transmission expansion and for the VAD feeders,
     so that both report AC-feasible plans.
4. **AC power-flow equations inside the network formulation.** Beyond
   checking the plan afterwards, gtopt's network model gains
   endogenous AC formulations, selectable per case like the existing
   DC and LinDistFlow modes, so that voltage, reactive power and losses
   are decided together with the investments:
   - sequential linear programming (SLP): the AC equations linearised
     around the last AC solution, re-solved until the AC mismatch
     closes, with trust regions on voltage and angle;
   - linearised AC models with voltage and reactive power, LPAC-style
     (Coffrin and Van Hentenryck), which stay LP and work with every
     solver plugin;
   - convex relaxations (second-order cone) for solvers that support
     conic constraints, as bounds and certificates on hard cases.

   The AC check stays the final arbiter: an endogenous formulation is
   accepted when the full AC power flow of the resulting plan is
   feasible on every block.
5. **Linearised AC constraints with correct prices.** Investigate
   linearisations of the main AC constraints (losses, voltage limits,
   reactive limits, MVA line limits, system strength) that can be added
   to the DC and LinDistFlow models. They should support the iterative
   DC ↔ AC loop and give the right price signal for those constraints
   (loss, voltage and reactive components of the nodal prices, which
   pay for capacitors, reactors and voltage support) without the LP
   solution having to be the AC solution. At the fixed point of a
   sequential linearisation around the AC solution, the linear model's
   duals should match the AC-OPF prices; how close they are before
   convergence is part of the study.

### VAD references

[1] Ley 21.194, *Rebaja la rentabilidad de las empresas de distribución
y perfecciona el proceso tarifario de distribución eléctrica*, D.O.
21-12-2019.
https://www.cne.cl/wp-content/uploads/2020/01/LEY-21194_21-DIC-2019-1Ley-corta-Distribuci%C3%B3n.pdf

[2] CNE, *VAD 2024-2028* (process page).
https://www.cne.cl/tarificacion/electrica/valor-agregado-de-distribucion/vad-2024-2028/

[3] CNE, RE 221 (29-05-2023), *Bases Técnicas Definitivas VAD
2024-2028*.
https://www.cne.cl/wp-content/uploads/2023/05/RE-CNE-N%C2%B0-221-Aprueba-BT-Definitivas-VAD-24-28.pdf

[4] CNE, RE 58 (30-01-2026), *Informe Técnico Preliminar v2, cálculo de
las componentes del VAD, cuadrienio nov 2024 - nov 2028*.
https://www.cne.cl/wp-content/uploads/2026/01/RE-CNE-N58-2026-Aprueba-ITPv2-VAD-24-28.pdf

[5] ATAINVER, *Informe Final - Metodología de cálculo para la tasa de
actualización de una empresa modelo de distribución eléctrica*,
30-08-2022.
https://www.cne.cl/wp-content/uploads/2025/05/Informe-Final.pdf

[6] CNE, *Norma Técnica de Calidad de Servicio para Sistemas de
Distribución*, April 2024 (RE 210/2024), Tablas 3, 15, 16.
https://www.cne.cl/wp-content/uploads/2024/05/NTCSDx2024-1.pdf

[7] CNE, RE 432 exenta (17-08-2026), new CFCD and CFLD values, D.O.
21-08-2026.
https://www.diariooficial.interior.gob.cl/publicaciones/2026/08/21/44530/01/2857667.pdf

[8] CNE, RE 112 exenta (03-03-2026), previous CFCD/CFLD values.
https://www.cne.cl/wp-content/uploads/2026/03/Res.-Ext.-N112-comunica-CFCD-y-CFLD.pdf

[9] CNE, *Fijación de Precios de Nudo Promedio, 1er semestre 2027,
Informe Técnico Preliminar*, Oct 2026, Tablas 19, 20, 22.
https://www.cne.cl/wp-content/uploads/2026/10/ITP-PNP-enero-2027-vCNE091026.pdf

[10] CNE, RE 187 (11-05-2023), *Informe Técnico, sistemas medianos de
Aysén, Palena, General Carrera y Puerto Cisnes 2022-2026*, Tabla 3-10.
https://www.cne.cl/wp-content/uploads/2023/05/Rex-187-aprueba-IT-SSMM-Aysen-Palena-General-Carrera-y-Puerto-Cisnes.pdf

[11] CNE, *Informe Técnico Definitivo, Plan de Expansión de la
Transmisión 2025*, Tablas 4-1 and 4-6.
https://www.cne.cl/wp-content/uploads/2026/09/ITD-Plan-de-Expansion-de-la-Transmision-2025.pdf

[12] K. Horowitz, F. Ding, B. Mather, B. Palmintier, *The Cost of
Distribution System Upgrades to Accommodate Increasing Penetrations of
Distributed Photovoltaic Systems on Real Feeders in the United States*,
NREL/TP-6A20-70710, April 2018, Tablas 4-6.
https://docs.nlr.gov/docs/fy18osti/70710.pdf
(record: https://www.osti.gov/biblio/1432760)

[13] Poder Judicial de Chile, ruling citing Ley 18.410 art. 16 B
(compensation = twice the energy not supplied valued at rationing
cost).
https://www.pjud.cl/prensa-y-comunicaciones/getRulingNew/17588

[14] CNE, RE 589 (27-07-2022), rectifies the áreas típicas 2024-2028.
https://www.cne.cl/wp-content/uploads/2022/07/Rex.-589-Rectifica-ATD-2024-2028_27.07.22.pdf

[15] Ministerio de Energía, *CNE publica Informe Técnico Preliminar del
proceso tarifario VAD 2024-2028*, 30-01-2026.
https://energia.gob.cl/node/27079

[16] CNE, *Costos de falla* (process page).
https://www.cne.cl/tarificacion/electrica/costos-de-falla/

[17] S. Moradi-Sepahvand, T. Amraee, F. Aminifar, A. Akbari,
*International Journal of Electrical Power & Energy Systems* 147
(2023) 108859. https://doi.org/10.1016/j.ijepes.2022.108859

[18] H. Jooshaki et al., *IEEE Transactions on Power Systems* 37(1)
(2022) 118-131. https://doi.org/10.1109/TPWRS.2021.3098065 (data:
IEEE DataPort, https://doi.org/10.21227/81n1-zp95).

[19] N. Silva et al., *IEEE Transactions on Power Systems* 33(5)
(2018). https://doi.org/10.1109/TPWRS.2018.2805765

[20] P. Fortenbacher, T. Demiray, *International Journal of Electrical
Power & Energy Systems* 117 (2020) 105668.

[21] K. Poncelet, H. Hoeschle, E. Delarue, A. Virag, W. D'haeseleer,
*IEEE Transactions on Power Systems* 32(3) (2017) 1936-1948.
https://doi.org/10.1109/TPWRS.2016.2596803
[22] CNE, RE 908 exenta (published December 2022), *Aprueba Informe Técnico de cálculo
de las componentes del VAD, cuadrienio 2020-2024*, with Anexo 5 (one
workbook per ATD).
https://www.cne.cl/wp-content/uploads/2022/12/RE-CNE-N-908-Aprueba-IT-Calculo-VAD-2020-2024.zip

[23] CNE, *Anexos* of the 2024-2028 area typing (`EyP2020.csv`, SEC
`Longitud de redes.xlsx`, SEC installations inventory `Base
Instalaciones VNR_Dic2020 V2.xlsx`, `Modelo ATD_ITD_rect.xlsm`).
https://www.cne.cl/wp-content/uploads/2022/07/Anexos.zip

[24] CNE, *Informes Estudio VAD 2020-2024* (consultant final reports,
one per ATD).
https://www.cne.cl/wp-content/uploads/2022/06/Informes-Estudio-VAD-2020-2024.zip

[25] G. Prettico, F. Gangale, A. Mengolini, A. Lucas, G. Fulli,
*Distribution System Operators Observatory*, JRC Technical Report EUR
27927 EN, 2016, Tables 4-2 and 4-3 (built with the Reference Network
Model; see also C. Mateo et al., *European representative electricity
distribution networks*, IJEPES 99, 2018,
doi:10.1016/j.ijepes.2018.01.027).
https://publications.jrc.ec.europa.eu/repository/bitstream/JRC101680/ldna27927enn.pdf

[26] NREL, *SMART-DS: Synthetic Models for Advanced, Realistic Testing:
Distribution Systems and Scenarios*, v1.0 (2018 SFO, GSO, AUS),
per-feeder `metrics.csv` on the Open Energy Data Initiative; validation
in V. Krishnan et al., *Validation of synthetic U.S. electric power
distribution system data sets*, IEEE Trans. Smart Grid 11(5), 2020.
https://oedi-data-lake.s3.amazonaws.com/SMART-DS/v1.0/2018/

[27] K. P. Schneider et al., *Modern Grid Initiative Distribution
Taxonomy Final Report*, PNNL-18035, 2008, Table 10; GridLAB-D models at
https://github.com/gridlab-d/Taxonomy_Feeders.
https://www.pnnl.gov/main/publications/external/technical_reports/PNNL-18035.pdf
[28] EPRI, *OpenDSS: Open Distribution System Simulator*.
https://opendss.epri.com/ (source:
https://sourceforge.net/projects/electricdss/).

[29] D. M. Fobes, S. Claeys, F. Geth, C. Coffrin, "PowerModelsDistribution.jl:
An open-source framework for exploring distribution power flow
formulations", *Electric Power Systems Research* 189 (2020) 106664.
https://doi.org/10.1016/j.epsr.2020.106664

[30] L. Thurner et al., "pandapower: An open-source Python tool for
convenient modeling, analysis, and optimization of electric power
systems", *IEEE Trans. Power Systems* 33(6) (2018) 6510-6521.
https://doi.org/10.1109/TPWRS.2018.2829021

[31] NREL, *DISCO: Distribution Integration Solution Cost Options*.
https://github.com/NREL/disco

[32] C. Mateo Domingo, T. Gómez San Román, Á. Sánchez-Miralles,
J. P. Peco González, A. Candela Martínez, "A reference network model
for large-scale distribution planning with automatic street map
generation", *IEEE Trans. Power Systems* 26(1) (2011) 190-197.
https://doi.org/10.1109/TPWRS.2010.2052077

[33] D. P. Chassin, J. C. Fuller, N. Djilali, "GridLAB-D: An
agent-based simulation framework for smart grids", *Journal of Applied
Mathematics* 2014 (2014) 492320.
https://doi.org/10.1155/2014/492320 (code:
https://github.com/gridlab-d/gridlab-d)

[34] V. Krishnan, B. Bugbee, T. Elgindy, C. Mateo, P. Duenas,
F. Postigo et al., "Validation of synthetic U.S. electric power
distribution system data sets", *IEEE Trans. Smart Grid* 11(5) (2020)
4477-4489. https://doi.org/10.1109/TSG.2020.2981077 (data: NREL,
*SMART-DS Synthetic Electrical Network Data OpenDSS Models for SFO, GSO,
and AUS*, OEDI, https://data.openei.org/submissions/2981)

[35] G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, A. Sánchez de la
Nieta, M. Gibescu, *Integrated transmission and distribution system
expansion planning under uncertainty*, IEEE Transactions on Smart Grid
12(5) (2021) 4113-4125. https://doi.org/10.1109/TSG.2021.3071385
(data and results also on IEEE DataPort,
https://doi.org/10.21227/fszc-vp11).

[36] N.-U.-R. Chowdhury, G. Muñoz-Delgado, N. Alguacil, J. Contreras,
electronic companion of *Privacy-preserving coordinated expansion
planning of transmission and distribution systems* (36- and 334-node
input data, CC BY 4.0), Zenodo, 2025.
https://doi.org/10.5281/zenodo.16452440

[37] M. Jooshaki, A. Abbaspour, M. Fotuhi-Firuzabad, G. Muñoz-Delgado,
J. Contreras, M. Lehtonen, J. M. Arroyo, *An enhanced MILP model for
multistage reliability-constrained distribution network expansion
planning*, IEEE Transactions on Power Systems 37(1) (2022) 118-131.
https://doi.org/10.1109/TPWRS.2021.3098065 (data: IEEE DataPort,
https://doi.org/10.21227/81n1-zp95)

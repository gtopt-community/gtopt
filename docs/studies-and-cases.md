# Studies and cases

This chapter is a catalogue of the studies gtopt is built for.  Each
entry says what the study answers, which gtopt features and options it
uses, which public case to start from, the exact commands to convert,
solve and check it, the outputs to read, the usual pitfalls and the
literature behind it.

- [How to use this catalogue](#how-to-use-this-catalogue)
- [The catalogue at a glance](#the-catalogue-at-a-glance)
- [Reading the output: `gtopt_check_output`](#reading-the-output-gtopt_check_output)
- [1. Short-term unit commitment and dispatch](#1-short-term-unit-commitment-and-dispatch)
- [2. Medium-term hydrothermal scheduling and water-use policy](#2-medium-term-hydrothermal-scheduling-and-water-use-policy)
- [3. Long-term transmission planning of a national system](#3-long-term-transmission-planning-of-a-national-system)
- [4. Generation and storage expansion with typical weeks](#4-generation-and-storage-expansion-with-typical-weeks)
- [5. Distribution network analysis and hosting capacity](#5-distribution-network-analysis-and-hosting-capacity)
- [6. Integrated transmission and distribution expansion](#6-integrated-transmission-and-distribution-expansion)
- [7. Marginal emissions and carbon policy scenarios](#7-marginal-emissions-and-carbon-policy-scenarios)
- [8. Reserve co-optimization and security-constrained unit commitment](#8-reserve-co-optimization-and-security-constrained-unit-commitment)
- [9. Price formation, uplift and cost recovery](#9-price-formation-uplift-and-cost-recovery)
- [10. Resource adequacy under hydrological risk](#10-resource-adequacy-under-hydrological-risk)
- [Other study types](#other-study-types)
- [IEEE DataPort benchmark datasets](#ieee-dataport-benchmark-datasets)
- [References](#references)

## How to use this catalogue

**Cases.**  Most studies start from the public case collection
[gtopt-cases](https://github.com/gtopt-community/gtopt-cases): real
systems built from data published by system operators and regulators,
plus benchmark systems and published case studies.  The rest use the
small literature cases of this repository (`cases/`).  Each gtopt-cases
case keeps the data as published (`source/`), the converted gtopt case
(`case/`) and a README with the exact commands; where the data may not
be redistributed, the folder holds a recipe that downloads and converts
it on your machine (`tools/get_case.py fetch <case>`).  The cases are
provided **as is**, are not validated by the publishers of the data, and
must not be used as a reference for official operation, planning or
financial analysis (read the collection's `DISCLAIMER.md`).

```bash
git clone --depth 1 https://github.com/gtopt-community/gtopt-cases.git
export REPO=$PWD/gtopt-cases        # used by every command below
export GTOPT=$PWD/gtopt             # a gtopt checkout, for cases/ and tools/
```

**Conventions.**

- Results are written outside both repositories, here under
  `~/gtopt-cases-out/`.  `--set input_directory=<case dir>` makes the
  relative input files resolve against the case while the run happens
  in the output directory.
- HiGHS is the default solver in the commands (`--solver highs`); any
  installed plugin works (`gtopt --solvers` lists them).  Unit
  commitment and expansion with integer modules are MIPs: use a MIP
  solver (HiGHS, CBC, CPLEX, Gurobi, ...), never CLP.
- `ulimit -c unlimited` before a long run keeps a core file if the
  process crashes, which is what a bug report needs.
- [`run_gtopt`](scripts-guide.md#run_gtopt) wraps the same `gtopt`
  command with pre-flight checks and ends every run with
  `gtopt_check_output`; the plain `gtopt` commands below are the
  minimum.

**Verified variants.**  The cases of the catalogue were converted (where
a converter is involved) and solved with HiGHS 1.16 and gtopt 1.3.0-dev
before this chapter was written; the one exception is stated in study 1.  Large cases were verified in a reduced
variant (one day instead of a week, a one-year cut, capped SDDP
iterations); the variant is stated in each entry and in the table below.
The verification only checks that the case converts and solves; it says
nothing about how close the case is to the publisher's own model.

## The catalogue at a glance

| # | Study | Main questions | Method | Case | Verified variant |
|---|---|---|---|---|---|
| 1 | Short-term unit commitment and dispatch | Who runs, at which price, with which reserves, tomorrow and this week | Monolithic MIP | `chile/daily_scheduling/pcp_*` (CEN daily programme) | conversion of one day, hourly, `--source-profile cen` |
| 2 | Medium-term hydrothermal scheduling, water-use policy | How much water to use now, water values, irrigation agreements | SDDP, cascade | `chile/medium_long_term/plp_2y` | committed case, 5 SDDP iterations; 2-hydrology cascade |
| 3 | Long-term transmission planning of a national system | Expected use of each corridor, congestion, value of an interregional line | SDDP per scenario | `chile/transmission_planning/plp_pet27/e0N` | `e02` one-year cut |
| 4 | Generation and storage expansion | What to build, where and when; does it pay | Monolithic LP | `australia/expansion/isp2026_sc_exp_fy28_cheby64` | committed case |
| 5 | Distribution network analysis, hosting capacity | Losses, voltages, reconfiguration, how much PV a feeder takes | LinDistFlow LP/MIP | `benchmarks/distribution/case33bw`, `case136ma`; IEEE 34 | all three |
| 6 | Integrated T–D expansion (regulated tariff studies) | Joint plan of transmission and feeders, efficient network cost | Mixed DC / LinDistFlow MIP | `benchmarks/papers/munoz_delgado_2021_itdep/itdep36` | one condition per season; full case |
| 7 | Marginal emissions, carbon policy | tCO₂ of one more MWh per bus and hour, effect of a carbon price or cap | LP + post-processing | `australia/production_cost/isp2026_sc_2027w16` | committed case, 50 \$/tCO₂ variant |
| 8 | Reserve co-optimization, security-constrained UC | Reserve prices, who holds reserve, N-1 security | Monolithic MIP | `benchmarks/unitcommitment_jl/case118_initcond` | committed case |
| 9 | Price formation, uplift, cost recovery | Which pricing rule, how much uplift, does each project recover its cost | MIP + pricing LP | `cases/uc_pricing_lit_*`, `cases/invest_garver_6b` (gtopt) | all |
| 10 | Resource adequacy under hydrological risk | Unserved energy and loss-of-load hours across hydrologies | SDDP + simulation | `peru/medium_long_term/coes_mrfo_2026-2029/2026` | 2 SDDP iterations |

## Reading the output: `gtopt_check_output`

Every study ends the same way: check the run before reading it.

```bash
gtopt_check_output -r <output dir> -j <case json>
```

It reports output completeness, unserved energy, the generation–demand
balance, the most congested lines, LMP statistics, the cost breakdown,
line losses, loss-arbitrage symptoms (phantom circulation, loss
inflation, idle-line losses), simultaneous battery charge and discharge
and, at the end, the **negative bus duals**.  Any negative bus-hour is a
warning, with the count, the share of bus-hours, the most negative LMP
with its bus and time cell, and the buses with most negative hours.
Negative prices are reported as they are, never clipped to zero.

Each negative (bus, block) cell is then attributed to one class (on by
default; `--no-neg-dual-attribution` skips it):

- **A, KVL angular coupling**: Kirchhoff is on and, in the same block, a
  line on a loop of the bus's network is at its thermal limit.  This is
  a legitimate price of a meshed network: one more MWh of load at that
  bus relieves the congested line and lowers the total cost.  The
  congested looped lines are listed.
- **B, other (actionable)**, with the element that binds: storage
  discharge, a generator with negative cost producing, a binding user
  constraint at the bus, reserve-driven must-run, a must-run or `pmin`
  unit, or a loss booked on an incident line.  These deserve a look:
  each points at a modelling choice (a soft constraint, a must-run, a
  loss model) that may or may not be intended.
- **unattributed**: neither.

`run_gtopt` prints the same split in its final validation block and
writes `<output>/check_output_summary.json`.  The negative-LMP cells
also matter for marginal emissions (study 7) and for line losses: a
negative price is what makes a fictitious loss profitable, so the
loss-arbitrage checks run next to it.

---

## 1. Short-term unit commitment and dispatch

**Purpose.**  Schedule the thermal, hydro, renewable and storage fleet
for the next day or week, hour by hour: which units start and stop, how
much each one produces, which units hold reserve, what the nodal prices
are, and how the network and the end-of-week water value constrain the
schedule.  This is the daily operation programme of a system operator,
and also the reference run for market studies on a given day.

**gtopt features.**  Binary commitment with start-up, shut-down and
no-load costs, minimum up and down times and ramps
([unit commitment](unit-commitment.md)); DC power flow with Kirchhoff
and piecewise line losses; native reserve zones (hard requirements,
provision by units and batteries); hydro cascades with an end-of-week
boundary (future-cost cuts from the long-term model); user constraints
in PAMPL ([user constraints](user-constraints.md)); MIP start and the
pricing LP for nodal prices (`model_options.pricing_mode`).

**Case.**  `chile/daily_scheduling/pcp_<date>` in gtopt-cases: 14 weeks
of the Chilean daily operation programme (PCP) published by the
Coordinador Eléctrico Nacional (CEN), built from its daily PLEXOS model
bundle (`source/DATOS<date>.zip.xz`) with `plexos2gtopt`.  Each case is
one week of variable-length blocks (the PLEXOS block layout), about 1 M
rows.

**The CEN source profile.**  `plexos2gtopt` converts any PLEXOS model
generically.  For CEN bundles it applies a **source profile**
(`--source-profile cen`; the default `auto` detects the CEN database
`DBSEN_PRGDIARIO.xml` or a `PRGdia_*` model) that sets the defaults of a
few options to the corrections those bundles need:

| Option set by the profile | Value | Why |
|---|---|---|
| `--el0-lines` | `extended` | lines PLEXOS never enforces get a soft cap, free up to the rating |
| `--line-losses-mode` | `piecewise` | the loss model family of the programme |
| `--reserve-model` | `native` | reserve requirements as gtopt reserve zones (hard) |
| `--plexos-reserve-ucs` | `drop` | the PLEXOS reserve user constraints are replaced by the native reserves |
| `--bess-reserve` | `native` | battery reserve rows as native battery reserve fields |
| `--lift-line-caps` | shipped CEN table | line caps the operator lifts outside the model |

The profile only sets defaults: an option typed on the command line
wins, and every correction stays reachable on its own.  It is the
opposite of `--legacy-profile cen`, which reproduces the operator's
PLEXOS model with its quirks (used to reconcile with the published
solution; the committed cases of the collection are built in that
PLEXOS-faithful flavour, see the collection's `daily_scheduling`
README).  The conversion records the resolved profile in the case
provenance (`source_profile`) and logs it, e.g. `source profile cen:
applying el0_lines=extended, line_losses_mode=piecewise, ...,
lift_line_caps=<38 lines: per_case[2026-04-12]>`.

**Commands.**

```bash
ulimit -c unlimited
D=$REPO/chile/daily_scheduling/pcp_2026-04-12
OUT=~/gtopt-cases-out/pcp_2026-04-12 && mkdir -p "$OUT" && cd "$OUT"

# (a) the committed week, as catalogued
gtopt "$D/case/pcp_2026-04-12.json" "$REPO/profiles/daily_scheduling.json" \
  --set input_directory="$D/case" -d week --solver highs

# (b) rebuild with the CEN source profile: one day, hourly blocks
#     (needs no PLEXOS solution bundle; the planning JSON is named
#     after the input bundle)
plexos2gtopt -i "$D/source/DATOS20260412.zip.xz" -o case_1d \
  --source-profile cen --horizon-mode hourly --horizon-days 1
gtopt case_1d/DATOS20260412.json "$REPO/profiles/daily_scheduling.json" \
  --set input_directory="$PWD/case_1d" -d day --solver highs

# (c) the full week with the PLEXOS block layout: pass the solution
#     bundle RES<date>.zip (CEN portal) next to DATOS, or rebuild with
#     tools/get_case.py pcp 2026-04-12
gtopt_check_output -r day -j case_1d/DATOS20260412.json
```

The profile `profiles/daily_scheduling.json` sets the monolithic
method, a 0.5 % MIP gap, a time limit and the MIP start; override any of
them with `--set` (e.g. `--set solver_options.mip_gap=0.001`).

**Outputs.**

| Output | Read it as |
|---|---|
| `Generator/generation_sol`, `Commitment/status_sol`, `startup_sol` | dispatch and commitment per unit and block |
| `Bus/balance_dual` | nodal price (LMP), \$/MWh |
| `ReserveZone/urequirement_dual`, `ReserveProvision/uprovision_sol` | reserve requirement prices and who provides reserve |
| `Line/flow_sol`, `Line/flow_cost` | flows and the congestion price of binding lines |
| `Reservoir/energy_sol`, `Reservoir/water_value_dual` | hydro storage and its value over the week |
| `pricing.csv` | which pricing LP produced the prices |

**Pitfalls.**

- The full-week rebuild needs the PLEXOS solution bundle for the block
  layout; the CEN download portal serves it only to Chilean IP
  addresses.  The hourly mode (`--horizon-mode hourly`) needs nothing
  but the input bundle.
- The case is a ~1 M-row MIP: plan a multi-core machine and 5–30 GB of
  RAM.  A one-day variant is a quick first run.
- Negative prices appear on some days.  Read the A/B attribution of
  `gtopt_check_output` before drawing conclusions: an A cell is a
  meshed-network price; a B cell names the reserve, must-run or user
  constraint that produces it.
- The legacy and source profiles give different models on purpose;
  compare like with like.

**References.**  Unit commitment formulations [1], [2]; the CEN daily
programme [3].

**Verified.**  The conversion of variant (b) (`pcp_2026-04-12`, one
day, hourly, CEN source profile).  The solve of the one-day case is not
yet verified with HiGHS in this edition.

---

## 2. Medium-term hydrothermal scheduling and water-use policy

**Purpose.**  Decide how much water to use now and how much to keep for
later, under uncertain inflows: the water values of each reservoir, the
expected thermal cost and risk of shortage over one to five years, and
the effect of water-use rules (irrigation agreements, minimum flows,
reservoir rule curves) on both.  This is the medium-term model of a
hydrothermal system operator, and the source of the end-of-horizon
water values the short-term model uses.

**gtopt features.**  SDDP with one phase per stage, one scene per
hydrology, apertures for the backward pass, Benders cuts on the storage
states ([SDDP](methods/sddp.md)); the cascade method, a sequence of SDDP
levels from a simplified to the full model that pass cuts down the
levels ([cascade](methods/cascade.md)); reservoirs, turbines, waterways
and filtrations; water rights (`FlowRight`, `VolumeRight`, bound rules)
for the irrigation agreements ([irrigation
agreements](irrigation-agreements.md)); boundary cuts for the end of
the horizon; water values as storage duals ([storage and water
values](storage-and-water-values.md)).

**Case.**  `chile/medium_long_term/plp_2y` in gtopt-cases: the Chilean
PLP model of the CEN (two years plus end-of-horizon fill stages, weekly
and monthly stages, 4 hydrologies in the committed case, apertures),
with the Laja and Maule irrigation agreements, converted with
`plp2gtopt`.  `plp_5y` and `plp_23y` are the same model over longer
horizons.

**Commands.**

```bash
ulimit -c unlimited
P=$REPO/chile/medium_long_term/plp_2y
OUT=~/gtopt-cases-out/plp_2y && mkdir -p "$OUT" && cd "$OUT"

# (a) SDDP on the committed case (4 hydrologies, all apertures)
gtopt "$P/case/gtopt_case_2y.json" --set input_directory="$P/case" \
  -d sddp --solver highs --set sddp_options.max_iterations=20

# (b) the same model as a 5-level cascade (warm-up, single bus,
#     transport, full network lossless, full network), here with 2 hydrologies
plp2gtopt -i "$P/source" -o cascade_case -y 2,17 --method cascade
gtopt cascade_case/cascade_case.json --set input_directory="$PWD/cascade_case" \
  -d cascade --solver highs

gtopt_check_output -r sddp -j "$P/case/gtopt_case_2y.json"
```

`--set sddp_options.num_apertures=K` keeps the first K apertures of each
phase (the converter sorts them from wettest to driest) for a quicker
run; `-y` of `plp2gtopt` selects the hydrologies, `-s N` the first N
stages.

**Outputs.**

| Output | Read it as |
|---|---|
| SDDP log, `solution.csv` | lower and upper bound per iteration; the gap |
| `Reservoir/energy_sol` | storage trajectories per hydrology |
| `Reservoir/water_value_dual` | water value per reservoir and block |
| `FlowRight/*`, `VolumeRight/*` | delivered irrigation rights and their shadow prices |
| `Demand/fail_sol` | shortage per hydrology |
| `cuts/` | the future-cost function, reusable as boundary cuts of a shorter model |

**Pitfalls.**

- Cuts imported from another model (boundary cuts, hot-start cuts) need
  not be coherent with this one: the lower bound can then exceed the
  upper bound.  A negative gap of that kind is expected, not a bug.
- In a cascade, the cuts a level inherits are a valid bound only if the
  coarser level is a relaxation of the finer one.  The log says when
  they are not (first-iteration lower bound above the upper bound);
  the level then still runs, with a negative gap.
- Apertures dominate the run time of the backward pass; start with few,
  then use all of them for the final run.
- Irrigation agreements are non-convex rules approximated in an LP;
  check the delivered rights, not only the cost.

**References.**  SDDP [4], [5]; hydrothermal scheduling with irrigation
constraints in Chile [6].

**Verified.**  (a) committed case, 5 SDDP iterations with 4 apertures;
(b) cascade with hydrologies 2 and 17, run through its four levels
to their iteration limits — HiGHS.

---

## 3. Long-term transmission planning of a national system

**Purpose.**  Assess how the transmission system will be used over 20
years under different demand and supply scenarios: the expected flows
and congestion of each corridor, the price separation between regions,
the energy that cannot reach the load, and the value of an
interregional line.  Candidate projects are compared across scenarios
(for example by minimum maximum regret).  This is the diagnosis stage
of a national transmission planning process.

**gtopt features.**  The SDDP hydrothermal model of study 2 on a
reduced national network with piecewise losses and dated
commissioning; one case per scenario and per transmission alternative;
line flows and congestion duals per block and hydrology.  For
optimizing the transmission candidates themselves, the expansion fields
of `Line` (`expcap`, `expmod`, `capmax`, annualised cost,
`integer_expmod`) and the disjunctive candidate KVL
(`candidate_line_kvl_disjunctive`); see
[investment economics](methods/investment-economics.md) and the
Garver case of study 9.

**Case.**  `chile/transmission_planning/plp_pet27/` in gtopt-cases: the
PLP bases of the CEN for its 2027 transmission expansion proposal
(PET 2027), one per energy scenario (`e01` low, `e02` medium, `e03`
high) in the reference transmission configuration, and the entry-year
sensitivity (`e0N_sens`).  The 23-year source is in `source/`; the
committed `case/` is the first year with one hydrology.  The case
README describes the planning process and its stages.

**Commands.**

```bash
ulimit -c unlimited
E=$REPO/chile/transmission_planning/plp_pet27/e02
OUT=~/gtopt-cases-out/pet27_e02 && mkdir -p "$OUT" && cd "$OUT"

# (a) committed one-year, one-hydrology cut
gtopt "$E/case/pet27_e02_cs_i_1y.json" --set input_directory="$E/case" \
  -d e02_1y --solver highs --set sddp_options.max_iterations=10

# (b) the 20-year planning horizon of the methodology, 25 hydrologies
plp2gtopt -i "$E/source" -o e02_20y -s 240 --method sddp
# (c) the full horizon with 5 hydrologies as a 5-level cascade
plp2gtopt -i "$E/source" -o e02_cascade -y 1,6,11,16,21 --method cascade
gtopt e02_cascade/e02_cascade.json --set input_directory="$PWD/e02_cascade" \
  -d e02_cascade --solver highs
```

Run the three scenarios (and the `_sens` set-ups) the same way and
compare.

**Outputs.**

| Output | Read it as |
|---|---|
| `Line/flow_sol` | flow per corridor, block and hydrology: duration curves, hours at limit |
| `Line/flow_cost` (and the capacity duals) | congestion price of a binding corridor; times the flow, the congestion rent |
| `Bus/balance_dual` | marginal cost per region: price separation across a corridor |
| `Demand/fail_sol` | energy not served behind a constrained corridor |
| total cost per scenario | the input of a regret table across alternatives |

**Pitfalls.**

- The bases fix the generation plan of works (it comes from a separate
  generation and storage optimization); the transmission alternatives
  are separate set-ups, not candidates of one model.
- The full horizon is a large SDDP problem (276 monthly phases × 25
  hydrologies): convert and run the one-year cut first, then the
  5-hydrology cascade, and plan ~100 GB of memory for the full model.
- Compare scenarios with the same number of SDDP iterations and the same
  hydrologies.

**References.**  Transmission expansion planning survey [7] and test
systems [8], [9]; the CEN PET 2027 diagnosis [10].

**Verified.**  (a) `e02` one-year, one-hydrology cut, HiGHS.

---

## 4. Generation and storage expansion with typical weeks

**Purpose.**  Choose the generation and storage capacity to build (and
the network augmentations that come with it) for a target year or over
several years: which technologies, where, how much, at what total cost,
and whether each built project recovers its cost at the resulting
prices.

**gtopt features.**  Expansion fields on generators, batteries (power and
energy axes linked by an energy-to-power ratio) and lines; annualised
investment (`annual_capcost`, or `overnight_capcost` with
`economic_life` and `wacc`); capacity and build limits as user
constraints; chronological **typical weeks** per month sampled at
Chebyshev nodes, with storage integrated by the Clenshaw–Curtis rule
([typical-week sampling](methods/typical-week-sampling.md)); cost
recovery of the plan with `gtopt_cost_recovery`
([investment economics](methods/investment-economics.md)).

**Case.**  `australia/expansion/isp2026_sc_exp_fy28_cheby64` in
gtopt-cases: the FY2028 expansion year of the AEMO 2026 Integrated
System Plan (Step Change), 15 sub-regions, 80 candidates (renewable
zones, gas, storage, network augmentations), one typical week per month
at 64 Chebyshev nodes: a ~0.9 M-row LP.  `isp2026_sc_exp_fy28_3y` is the
three-year version with one representative day per month.

**Commands.**

```bash
ulimit -c unlimited
X=$REPO/australia/expansion/isp2026_sc_exp_fy28_cheby64
OUT=~/gtopt-cases-out/isp_fy28 && mkdir -p "$OUT" && cd "$OUT"
gtopt "$X/case/isp2026_sc_exp_fy28_cheby64.json" \
  --set input_directory="$X/case" -d out --solver highs
gtopt_cost_recovery out --planning "$X/case/isp2026_sc_exp_fy28_cheby64.json" \
  --case-dir "$X/case" --csv-out cost_recovery.csv
```

A different week sampler is a different case: rebuild it with
`python -m plexos2gtopt.aemo_isp_expansion --week-sampler <sampler>`
(the case README gives the full command and the traces it needs).

**Outputs.**

| Output | Read it as |
|---|---|
| `Generator/capainst_sol`, `Battery/capainst_sol`, `*/expmod_sol` | capacity built per candidate |
| `Generator/capacost_cost` and the objective | annualised investment vs operating cost |
| `Bus/balance_dual` | prices that remunerate the plan |
| `cost_recovery.csv` | revenue at marginal prices vs opex + annualised capex, per project |

**Pitfalls.**

- A Chebyshev node is a point sample, not a block mean: profiles are
  values at the node and durations are quadrature weights.
- With continuous (LP) builds, every built project recovers exactly its
  annuity (zero profit); integer modules break this, and the gap is the
  missing money of study 9.
- Slack costs on capacity limits (here 1e7 \$/MW) must stay unused in a
  sound plan; check that no limit row is violated.

**References.**  Temporal detail in planning models [11], [12];
Chebyshev continuous-time operation [13]; AEMO ISP 2026 [14].

**Verified.**  Committed case, HiGHS.

---

## 5. Distribution network analysis and hosting capacity

**Purpose.**  Study a radial distribution feeder: losses and voltage
profile, the loss-minimum switch configuration (reconfiguration), the
voltage and thermal limits that bind, and how much distributed PV the
feeder can host before a limit binds (hosting capacity).

**gtopt features.**  The LinDistFlow network model
(`model_options.network_model = "lindistflow"`, formulation §5.6 bis):
squared voltages, active and reactive flows, piecewise P and Q losses
(`loss_segments`, `ldf_q_loss_segments`), voltage bands, MVA polygons,
switchable lines with radiality (`Line.switchable`,
`model_options.ldf_radiality`), capacitor banks and regulators with
taps; an exact AC check of the result (in-process, or in OpenDSS
through `gtopt2opendss`).  Converters: `mpdist2gtopt` (MATPOWER
distribution benchmarks) and `opendss2gtopt` (OpenDSS circuits).  See
[distribution expansion](methods/distribution-expansion.md).

**Cases.**  In gtopt-cases, recipes (the MATPOWER case files carry no
licence, so they are downloaded on your machine):
`benchmarks/distribution/case33bw` (Baran and Wu 33-bus, 12.66 kV) and
`benchmarks/distribution/case136ma` (Mantovani et al. 136-bus,
13.8 kV), both reconfiguration MIPs.  The IEEE 13/34/123 test feeders
are fetched by `opendss2gtopt` from the DSS-Extensions mirror of the
OpenDSS test cases.

**Commands.**

```bash
ulimit -c unlimited
OUT=~/gtopt-cases-out/distribution && mkdir -p "$OUT" && cd "$OUT"

# (a) loss-minimum reconfiguration, scored with an exact AC power flow
cd "$REPO" && tools/get_case.py fetch case33bw --out "$OUT/case33bw" && cd "$OUT"
gtopt case33bw/case33bw.json -d case33bw_out --solver highs
mpdist2gtopt run case33bw --solver highs --work case33bw_ac --json case33bw_score.json

# (b) PV hosting capacity of the IEEE 34-bus feeder
F34=$(python -c "from opendss2gtopt.feeders import feeder_path; print(feeder_path('ieee34'))")
opendss2gtopt "$F34" -o ieee34_hosting --study hosting
gtopt ieee34_hosting/ieee34-1.json -d ieee34_hosting_out --solver highs
gtopt2opendss ieee34_hosting/ieee34-1.json -r ieee34_hosting_out --block 1 --solve
```

`mpdist2gtopt run` builds the case, solves it with `$GTOPT_BIN` and
recomputes the chosen configuration with the exact AC power flow, next
to the published optimum.  `gtopt2opendss --solve` runs OpenDSS through the
`opendssdirect.py` package (`pip install opendssdirect.py`).

**Outputs.**

| Output | Read it as |
|---|---|
| `Line/switch_sol` (switchable lines) | open and closed switches: the configuration |
| `Bus/vsq_sol` (squared voltage), `Bus/qbalance_dual` | voltage profile and the reactive price; the band that binds |
| `Line/loss_sol`, objective | LinDistFlow loss estimate (slightly below the exact AC losses) |
| `Bus/vac_sol`, `Line/lossac_sol`, `ac_check_*.csv` | the in-process AC check of the solution: AC voltages and losses |
| PV `Generator/capainst_sol` (hosting study) | hosting capacity at each candidate bus |
| `score.json` / `gtopt2opendss --solve` | exact AC losses and voltages of the plan |

**Pitfalls.**

- LinDistFlow neglects the series losses in the voltage equation, so it
  is optimistic at the far end of long, heavily loaded laterals; check
  the plan with the AC power flow and tighten the band where they
  disagree (`gtopt2opendss --tighten`).
- One loss segment overstates the losses of long feeders: use 16 or
  more (the converters do).
- Feeder power columns are small next to transmission ones;
  `model_options.power_scale_mode = "area"` rescales them, but only after
  tiny line-charging shunts are merged.

**References.**  Baran and Wu [15]; hosting capacity [16]; distribution
planning review [17].

**Verified.**  `case33bw` (the published configuration) and `case136ma`
(exact AC losses within 0.2 % of the published optimum) reconfiguration
MIPs; IEEE 34 hosting LP with the OpenDSS check; HiGHS.

---

## 6. Integrated transmission and distribution expansion

**Purpose.**  Plan the transmission grid and the distribution feeders
together: new circuits, reconductored feeders, new feeders to new load
points, substation and distributed generation, under demand growth
scenarios, with the voltage and thermal limits of both levels.  The
same machinery supports regulated distribution tariff studies of the
"model company" type, where the efficient network that serves the
demand at minimum cost (investment, operation, losses and unserved
energy) sets the tariff; the Chilean *Valor Agregado de Distribución*
(VAD) is one such process.

**gtopt features.**  A mixed per-zone network: transmission buses in DC
power flow (with disjunctive KVL for candidate circuits,
`kirchhoff_mode = node_angle`) and distribution zones in LinDistFlow,
joined by boundary branches; candidate and replacement feeders
(`Line.replaces`) with big-M or hull voltage-drop rows
(`model_options.ldf_disjunction`); radiality; box MVA limits
(`mva_polygon_sides = 4`); an investment budget as a user constraint;
the VAD study builder `opendss2gtopt --study vad` (demand growth to the
dimensioning year, voltage band, parallel circuits, transformer
upgrades, a battery as a non-wires alternative, one regulated rate)
and its multi-year version `opendss2gtopt-vad-cascade` (one SDDP phase
per year).  See [distribution expansion](methods/distribution-expansion.md).

**Case.**  `benchmarks/papers/munoz_delgado_2021_itdep/itdep36` in
gtopt-cases: the 36-node system of Muñoz-Delgado et al. (a Garver-based
6-node transmission system with two 15-node distribution systems), with
420 operating conditions (3 growth scenarios × 4 seasons × 35
conditions), 28 binary decisions, and the input workbook of the
authors' open electronic companion (CC BY 4.0).  The paper reports its
optimum (Table II), so the case is a validation target.

**Commands.**

```bash
ulimit -c unlimited
T=$REPO/benchmarks/papers/munoz_delgado_2021_itdep/itdep36
OUT=~/gtopt-cases-out/itdep36 && mkdir -p "$OUT" && cd "$OUT"

# (a) the committed case (no distributed generation)
gtopt "$T/case/itdep36.json" -d full --solver highs --set solver_options.mip_gap=0.01
opendss2gtopt-bench-itdep -o "$T/case" --summarize full  # Table II cost split

# (b) a quick reduced run: the longest condition of each season
opendss2gtopt-bench-itdep -o . --data "$T/source" --conditions 1 --name itdep36_c1
gtopt itdep36_c1.json -d c1 --solver highs
# (c) with existing and candidate distributed generation
opendss2gtopt-bench-itdep -o . --data "$T/source" --dg --name itdep36_dg

# a VAD-type sizing study on an IEEE test feeder (LP, then MIP)
F34=$(python -c "from opendss2gtopt.feeders import feeder_path; print(feeder_path('ieee34'))")
opendss2gtopt "$F34" -o ieee34_vad --study vad --growth 1.6
gtopt ieee34_vad/ieee34-1.json -d ieee34_vad_lp --solver highs
```

**Outputs.**

| Output | Read it as |
|---|---|
| `Line/expmod_sol`, `Line/capainst_sol` | circuits and feeders built or replaced |
| `Generator/capainst_sol` | wind and distributed generation built |
| `--summarize` table | investment, production and shedding split between T and D, next to the paper |
| `Demand/fail_sol` | load shedding per level and condition |
| `Bus/balance_dual` | nodal prices at both levels |

**Pitfalls.**

- The split of shedding and production between levels is degenerate in
  this system (equal costs at both levels); compare totals per item.
- The reduced variant (b) does not represent the year (it keeps the
  longest, low-wind conditions); use it to test, not to conclude.
- The LP relaxation of the big-M replacement disjunction can drop
  reactive candidates from a shortlist; keep reactive candidates or use
  the hull form.

**References.**  Integrated T&D expansion [18] and its data [19];
distribution planning review [17].

**Verified.**  (b) `itdep36_c1` and (a) the full case at a 1 % gap —
HiGHS.

---

## 7. Marginal emissions and carbon policy scenarios

**Purpose.**  Measure how many tonnes of CO₂ one more MWh of demand at a
bus and hour would cause (the marginal emission factor, or locational
marginal emission), which is the signal for hourly carbon accounting,
for siting flexible demand and storage, and for the emission impact of
a storage unit; and study carbon prices, emission caps and
minimum-emission dispatch.

**gtopt features.**  `Emission`, `EmissionSource` and `EmissionZone`
elements (rates per MWh or per fuel unit, zone prices and caps,
multi-stage caps with `cap_window`), `objective_mode = emissions`, and
the post-processing tools `gtopt-marginal-units` (marginal unit, price
recipe and emission factor per bus and block; `--lme-method
sensitivity` for meshed networks) and `gtopt_emission_dual` (carbon
value of stored water and energy).  See [emissions](emissions.md).

**Case.**  `australia/production_cost/isp2026_sc_2027w16` in
gtopt-cases: one April 2027 week of the Australian NEM (AEMO 2026 ISP,
Step Change), 15 sub-regional buses, a transport network, 714 emission
sources and the ISP emission zones: a ~150 k-row LP that solves in
seconds.  The other three seasons (`w03`, `w29`, `w42`) work the same
way.  The PCP cases of study 1 also carry emission factors.

**Commands.**

```bash
ulimit -c unlimited
N=$REPO/australia/production_cost/isp2026_sc_2027w16/case
OUT=~/gtopt-cases-out/nem_w16 && mkdir -p "$OUT" && cd "$OUT"

# cost run and marginal emissions per bus and block
gtopt "$N/isp2026_sc_2027w16.json" --set input_directory="$N" -d base --solver highs
gtopt-marginal-units --planning "$N/isp2026_sc_2027w16.json" --output base \
  --out mer --report mer/report.md

# carbon value of storage (emissions-objective run)
gtopt_emission_dual "$N/isp2026_sc_2027w16.json" --out em_dual --cost-output base \
  --gtopt-arg=--set --gtopt-arg=input_directory="$N"

# a carbon-price scenario: 50 $/tCO2 on the system zone
jq '(.system.emission_zone_array[] | select(.name=="isp_co2_total")).price = 50' \
  "$N/isp2026_sc_2027w16.json" > co2_50.json
gtopt co2_50.json --set input_directory="$N" -d co2_50 --solver highs
gtopt-marginal-units storage-impact --project-output co2_50 --baseline-output base \
  --mer mer --csv impact.csv
```

An emission cap is the same edit with `"cap"` (and `"cap_cost"` for a
soft cap, `"cap_window": "annual"` for a budget over several stages); its
dual, `EmissionZone/cap_dual`, is the carbon price the cap implies.

**Outputs.**

| Output | Read it as |
|---|---|
| `mer/bus_emission_intensity_recipe.parquet` | emission factor per bus and block, t/MWh, and the units it comes from |
| `mer/bus_price_recipe.parquet` | price per bus and block and the marginal units and lines behind it |
| `mer/merit_ladder.parquet` | the units just above and below the marginal one |
| `EmissionSource/emissions_sol` | emissions per source and block |
| `em_dual/*/emission_value_dual.parquet` | carbon value of stored water and energy |
| `impact.csv` | storage emission impact (Verra CN0157-style PE, BE, ER) |

**Pitfalls.**

- Negative-LMP cells need a rule: `--neg-lmp-emissions walk_up`
  (default: the next, backfill unit), `zero` (surplus renewable energy
  at the margin) or `sensitivity` (participation factors, exact in meshed
  networks).  `gtopt_check_output` tells which cells are KVL-driven (A)
  and which come from must-run, storage or penalties (B).
- The zone rule is exact for radial congestion (this case is a
  transport model); on a meshed DC network use `--lme-method
  sensitivity`.
- Average and marginal factors answer different questions; do not
  replace one with the other.

**References.**  Marginal emission factors [20]; marginal carbon
intensities in constrained networks [21]; Verra CN0157 [22].

**Verified.**  Committed case (cost run and emission duals) and the
50 \$/tCO₂ variant — HiGHS.

---

## 8. Reserve co-optimization and security-constrained unit commitment

**Purpose.**  Schedule energy and reserves together: how much spinning
and non-spinning reserve each unit holds, what reserve costs (the
reserve price is the dual of the requirement), how reserves change the
commitment and the energy prices, and whether the schedule survives
line outages (N-1).

**gtopt features.**  Reserve zones with up and down requirements
(fixed, or planes in the load and the largest unit), provision by
generators and batteries, hard or soft requirements; unit commitment;
N-1 line-outage constraints with line outage distribution factors as
user constraints; a reserve market with an offer book and pay-as-bid
settlement for markets that clear reserves separately ([reserve
market](reserve-market.md)).

**Case.**  `benchmarks/unitcommitment_jl/case118_initcond` in
gtopt-cases: the IEEE 118-bus unit commitment of the UnitCommitment.jl
test fixtures (BSD-3-Clause), with reserves, N-1 contingencies, initial
conditions and price-sensitive loads; `case14` is a 4-hour version.
The PCP cases of study 1 carry the reserve zones of a real system.

**Commands.**

```bash
ulimit -c unlimited
U=$REPO/benchmarks/unitcommitment_jl/case118_initcond/case
OUT=~/gtopt-cases-out/ucjl118 && mkdir -p "$OUT" && cd "$OUT"
gtopt "$U/case118_initcond.json" --set input_directory="$U" -d out --solver highs
gtopt_check_output -r out -j "$U/case118_initcond.json"
```

**Outputs.**

| Output | Read it as |
|---|---|
| `ReserveProvision/uprovision_sol` | up reserve held per unit and block (`dprovision_sol` for down reserve) |
| `ReserveZone/urequirement_dual` | reserve price of each requirement |
| `Commitment/status_sol`, `startup_sol`, `shutdown_sol` | commitment, start-ups and shut-downs |
| `UserConstraint/constraint_dual` | binding N-1 constraints and their price |
| `Bus/balance_dual` | energy prices with reserves co-optimized |

**Pitfalls.**

- A soft reserve requirement with a high shortage cost can keep units at
  `pmin` and push energy prices below zero (class B, "reserve-driven
  must-run", in `gtopt_check_output`).
- Prices of a MIP come from a pricing LP; see study 9 for the choice.
- Objective values of converted benchmarks are not directly comparable
  with the source tool (cost curves become piecewise segments, small
  LODF coefficients are dropped).

**References.**  Joint energy and reserve clearing [23]; unit
commitment formulations [1], [2]; UnitCommitment.jl [24].

**Verified.**  `case14` and `case118_initcond` — HiGHS.

---

## 9. Price formation, uplift and cost recovery

**Purpose.**  With integer decisions (commitment, lumpy investment)
marginal prices alone do not cover every unit's or project's cost.  The
study compares pricing rules (prices with the integers fixed, the
convex-hull price, fast-start pricing), the uplift each rule needs
(make-whole and lost-opportunity payments), and, for expansion plans,
whether each selected project recovers its annualised investment and
operating cost from the marginal prices (missing money).

**gtopt features.**  `model_options.pricing_mode` = `fixed`, `relaxed`
(convex-hull price) or `fast_start` ([pricing
modes](unit-commitment.md#111-pricing-modes)); `gtopt_pricing_uplift`
(make-whole and lost-opportunity uplift and price statistics across
runs); `gtopt_cost_recovery` (revenue at the marginal prices against
opex and annualised capex per project; `--price-blocks` decomposes each
price into set cost and capacity rent).  See [investment
economics](methods/investment-economics.md).

**Cases.**  In `cases/` of this repository: `uc_pricing_lit_hb1_*` and
`uc_pricing_lit_hb2_*` (Hua and Baldick), `uc_pricing_lit_pjm1_*` and
`uc_pricing_lit_scarf_*` (Scarf's example), each in the three pricing
modes, with the published prices and uplifts in their READMEs; and
`invest_garver_6b` (Garver 6-bus transmission expansion with variable
costs, LP and MIP variants).

**Commands.**

```bash
ulimit -c unlimited
OUT=~/gtopt-cases-out/pricing && mkdir -p "$OUT" && cd "$OUT"
for m in fixed relaxed fast_start; do
  gtopt "$GTOPT/cases/uc_pricing_lit_hb1_$m/uc_pricing_lit_hb1_$m.json" \
    -d hb1_$m --solver highs
done
gtopt_pricing_uplift hb1_fixed hb1_relaxed hb1_fast_start --json-out uplift.json

gtopt "$GTOPT/cases/invest_garver_6b/invest_garver_lp.json" -d garver_lp --solver highs
gtopt_cost_recovery garver_lp --planning "$GTOPT/cases/invest_garver_6b/invest_garver_lp.json" \
  --per-year --price-blocks
```

On any unit-commitment case, `--pricing-mode <mode>` selects the rule
without editing the JSON.

**Outputs.**

| Output | Read it as |
|---|---|
| `pricing.csv` | the pricing LP used, and whether it fell back to `fixed` |
| `Bus/balance_dual` | the price of each rule |
| `gtopt_pricing_uplift` table / `uplift.json` | make-whole and lost-opportunity uplift per unit and rule |
| `gtopt_cost_recovery` table | revenue, opex, annuity and profit per project; zero in an LP plan |

**Pitfalls.**

- `fixed` prices can be below the cost of a unit held at `pmin`, even
  negative; `relaxed` usually gives the lowest uplift.
- If a pricing LP is not optimal, the `fixed` prices are kept and
  `pricing.csv` records the fallback.
- Cost recovery is exact only for continuous builds; integer modules
  leave missing money that the tool reports per project.

**References.**  Indivisibilities [25]; convex-hull pricing [26];
capacity payments and missing money [27].

**Verified.**  Hua–Baldick example 1 in the three modes with the uplift
tool, Scarf in two modes, Garver LP with the cost-recovery tool —
HiGHS.

---

## 10. Resource adequacy under hydrological risk

**Purpose.**  Check whether the installed and committed capacity serves
the demand across the possible hydrologies of the coming years: the
expected unserved energy, the number of hours with shortage, the
hydrologies where shortage happens, and the margin of firm capacity
over the peak.  In hydro-dominated systems the risk is energy (dry
years) as much as capacity.

**gtopt features.**  SDDP over many historical hydrologies (one scene
each) with a simulation pass; unserved energy priced at
`demand_fail_cost` (or with `fail_segments` for a stepped shortage
cost); the per-scene outputs give the distribution of shortage across
hydrologies.  The same set-up runs the planning reserve-margin study
of an operator.

**Case.**  `peru/medium_long_term/coes_mrfo_2026-2029/<year>` in
gtopt-cases: four one-year cases of the Peruvian SEIN, converted with
`sddp2gtopt` from the base cases of the COES study of the firm reserve
margin 2026–2029: 12 monthly stages of 5 blocks, 56 historical
hydrologies, a DC network with losses.

**Commands.**

```bash
ulimit -c unlimited
Y=$REPO/peru/medium_long_term/coes_mrfo_2026-2029/2026/case
OUT=~/gtopt-cases-out/coes_2026 && mkdir -p "$OUT" && cd "$OUT"
gtopt "$Y/coes_mrfo_2026.json" --set input_directory="$Y" -d out --solver highs \
  --set sddp_options.max_iterations=10
gtopt_check_output -r out -j "$Y/coes_mrfo_2026.json"
```

Unserved energy per hydrology, and the hours with shortage, come
straight from `Demand/fail_sol` (scenario × stage × block × demand):

```python
import pyarrow.dataset as ds
f = ds.dataset("out/Demand/fail_sol", format="parquet").to_table().to_pandas()
by_hydrology = f.groupby("scenario")["value"].sum()       # MW x block
print(by_hydrology.describe())
```

(multiply by the block durations of the planning JSON for MWh).

**Outputs.**

| Output | Read it as |
|---|---|
| `Demand/fail_sol` | shortage per hydrology, stage and block: EENS, loss-of-load hours |
| `Reservoir/energy_sol` | storage at the end of the dry season per hydrology |
| SDDP bounds | the expected cost the adequacy metrics come with |
| `Bus/balance_dual` | prices at the shortage cost in the deficit blocks |

**Pitfalls.**

- Adequacy metrics need converged water values: with too few SDDP
  iterations the policy wastes water and overstates the risk.  Cap the
  iterations only for a first run.
- `demand_fail_cost` changes the policy: a low value lets the model
  ration rather than keep water.
- Five load blocks per month hide the hourly peak; add a capacity check
  on an hourly week for the capacity part of the margin.

**References.**  Reliability evaluation [28]; SDDP [4]; the COES reserve
margin study [29].

**Verified.**  2026, 2 SDDP iterations, HiGHS.

---

## Other study types

gtopt supports more study types than the ten above; each uses features
documented elsewhere in this manual.

| Study | What it answers | gtopt tools | Start from | References |
|---|---|---|---|---|
| Dynamic line rating (DLR) value | How much transfer capacity weather-based ratings add, and what that saves | `Line.dlr`, `dlr2gtopt` (critical spans, per-span weather) | any case with a congested overhead line | [30] |
| Gas–electric coordination | Whether the gas network can fuel the gas units, linepack, pressures, LNG | gas network elements, `gasnet2gtopt` ([gas network](gas-network.md)) | `cases/gas_gaslib11_radial`, `cases/gas_belgian_a1_radial` | [31] |
| Storage siting and sizing | Where batteries add most value, and of what power and energy | candidate `Battery` with power and energy expansion, `gtopt_cost_recovery` | `cases/exp_bat_4b_24`, `cases/invest_bat_1b` | [32] |
| Resilience and public-safety power shut-offs | Load lost when lines are switched off for wildfire or storm risk | switchable lines, scenario outages, `Demand.fail_segments` | IEEE cases of `benchmarks/ieee` | [33] |
| AC feasibility of a DC plan | Voltages and reactive needs of a DC dispatch or expansion | the AC check (`ac_check`), [AC-OPF](methods/ac-opf.md) | `cases/ac_check_garver` | [34] |
| Renewable curtailment and congestion | Where and why renewables are curtailed, negative prices | dispatch + `gtopt_check_output` A/B attribution, `gtopt-marginal-units` | NEM weeks of study 7 | [20], [21] |

---

## IEEE DataPort benchmark datasets

A collection of IEEE DataPort datasets (downloaded 2026-12-14; every
dataset is **CC BY 4.0**) is being converted into gtopt cases study by
study.  The rules for all of them ([35]):

- Cite the dataset DOI (`https://doi.org/10.21227/<suffix>`) and state
  the changes made (conversion tool, units rescaled, subsets kept,
  values assumed); the original authors do not endorse the adaptation.
- **Never mirror a dataset** (DataPort Terms of Use §5.a.vii): a case
  commits only the converted inputs plus, where the licence allows, a
  small source extract under ~1 MB with its SHA-256; the README links
  the DOI for the rest.
- Published results on the cases come only from open-source solvers
  (HiGHS); results from commercial solvers are never published.
- Vendor-encrypted or binary formats are not used to extract models for
  publication (PowerFactory `.pfd`, Siemens `.sav`, Aspen `.olr`, ...).

Status of the planning-relevant datasets (the dynamic-stability ones —
Bangladesh 1995, the oscillation libraries, the PMU event records — are
catalogued in the gtopt-dynamics documentation):

| Dataset (DOI suffix) | Content | Status in gtopt |
|---|---|---|
| vma9-wk20 | 118/300/3266-bus Chinese provincial UC, one year of load + RE profiles | Stub `cases/cn_3266b`; `cases/case3375wp` stands in. The 3266-bus system is synthetic ("manually constructed") with "predicted" series — any derived case must say so, and also cite UnitCommitment.jl for the 118/300-bus bases. Reader `cn3266b2gtopt` planned |
| fszc-vp11 | Integrated T&D expansion, 36/334 nodes (Muñoz-Delgado et al., TSG 2021) | `cases/itdep36_c1` integrated (same workbook data as the Zenodo companion); the DataPort results workbooks give the exact per-variable comparison (36-node: 103.256 vs 103.258 M$/yr of Table II) |
| 81n1-zp95 | Multistage reliability-constrained DEP, 24/54/86/138 nodes (Jooshaki et al., TPWRS 2022) | In progress on `feat/dataport-dep-cases` (`opendss2gtopt-bench-dep`); the reliability term waits for the reliability feature |
| tj2p-6t88 | Jooshaki reliability networks 24/54/118 (misfiled under the Muñoz-Delgado name) | Planned; same builder, needs the reliability feature. Cite by DOI |
| cwrk-6412 | Brazilian generation expansion 2036 (PSR format) | Documented only: PSR fixed-width layout, `sddp2gtopt` does not read it; a dedicated reader is a separate task (target: gtopt-cases `brazil/expansion/gep_2036`) |
| bbd0-6383 | Event-informed DNEP candidates, modified IEEE 33-bus (Cuenca et al., TPWRS 2025) | Planned `cases/dnep33_cuenca/`; network readable today with `opendss2gtopt`. Credit CREST and OpenDSS |
| 8pp1-dq41 | Five Brazilian hydro cascades with monthly inflows (Almeida) | Planned hydro/SDDP e2e cases via a small `almeida2gtopt` reader |
| 1kqq-qf69 | Anderson–Fouad 9-bus with IBRs (PSS/E RAW v35 + result tables) | Planned AC power-flow e2e (`cases/ieee9b_ibr_pf/`); use only the RAW and the xlsx tables, never the OEM PSCAD models |
| jmrt-dh93 | Iberian 217-bus, static and dynamic constraints | Planned `cases/iberian_217b/` via a PowerWorld-xlsx reader; cite Zhou & Bialek 2005 |
| 79ag-as92 | Multistage day-ahead energy and reserves (3-bus, IEEE 300) | Planned via `ercsv2gtopt`; identify the "IEEE test system" before claiming a match |
| fcqy-6y53 | Energy + reserve pricing, 300-bus, with duals and an N-1 set | Planned; the network comes from IEEE 300 plus the stated modifications |
| gbcm-9129 / kj1z-qp18 | Hydrothermal UC inputs (Colonetti; the second is the 9.6 GB DDiP set) | Planned in gtopt-cases (`colonetti2gtopt` reader shared by both) |
| rekw-2362 | Power-based GEP, modified IEEE 118 + stylised NL 2040 | Planned `cases/pbcep_ieee118/` (reader `pbcep2gtopt`) |
| fqs9-nq06 | NEP + switching-state benchmark (pandapower JSON) | Planned `cases/nep_switch_brigande/`; `pp2gtopt` reads the format |
| qn6g-1m53 | MILP UC with start-up/shut-down flexibility, instances + solutions | Downloaded; UC-formulation benchmark candidates |
| 32pz-5z38 | Chilean EPS planning 2020–2060 (AMEBA/SPEC inputs + results) | `ameba2gtopt` converter in progress (feature branch); extract only, credit CMIP6/PELP/CEN |
| vsk7-rt36 | Data-centre planning parameters | In progress (feature branch) |

Blocked, pending an answer from the authors: qp2g-g670 (LA2030, encrypted
PowerFactory `.pfd` — ask for a DGS / RAW+DYR / CGMES export), g7m4-0z19
(MATLAB `ss` objects — ask for numeric matrices), s30t-8452 (LNG
terminal provenance), 9maf-eh96 (archive licence confirmation), tp3d-z855
(obfuscated `.p` sources).

---

## References

[1] B. Knueven, J. Ostrowski and J.-P. Watson, "On mixed-integer
programming formulations for the unit commitment problem," *INFORMS
Journal on Computing*, vol. 32, no. 4, pp. 857–876, 2020,
doi:[10.1287/ijoc.2019.0944](https://doi.org/10.1287/ijoc.2019.0944).

[2] G. Morales-España, J. M. Latorre and A. Ramos, "Tight and compact
MILP formulation for the thermal unit commitment problem," *IEEE Trans.
Power Systems*, vol. 28, no. 4, pp. 4897–4908, 2013,
doi:[10.1109/TPWRS.2013.2251373](https://doi.org/10.1109/TPWRS.2013.2251373).

[3] Coordinador Eléctrico Nacional, "Programa de Operación — bases del
modelo PCP," <https://programa.coordinador.cl/operacion/pcp/bases-modelo>.

[4] M. V. F. Pereira and L. M. V. G. Pinto, "Multi-stage stochastic
optimization applied to energy planning," *Mathematical Programming*,
vol. 52, pp. 359–375, 1991,
doi:[10.1007/BF01582895](https://doi.org/10.1007/BF01582895).

[5] A. Shapiro, "Analysis of stochastic dual dynamic programming
method," *European Journal of Operational Research*, vol. 209, no. 1,
pp. 63–72, 2011,
doi:[10.1016/j.ejor.2010.08.007](https://doi.org/10.1016/j.ejor.2010.08.007).

[6] E. Pereira-Bonvallet, S. Püschel-Løvengreen, M. Matus and R. Moreno,
"Optimizing hydrothermal scheduling with non-convex irrigation
constraints: case on the Chilean electricity system," *Energy Procedia*,
vol. 87, pp. 132–140, 2016,
doi:[10.1016/j.egypro.2015.12.342](https://doi.org/10.1016/j.egypro.2015.12.342).

[7] G. Latorre, R. D. Cruz, J. M. Areiza and A. Villegas,
"Classification of publications and models on transmission expansion
planning," *IEEE Trans. Power Systems*, vol. 18, no. 2, pp. 938–946,
2003, doi:[10.1109/TPWRS.2003.811168](https://doi.org/10.1109/TPWRS.2003.811168).

[8] L. L. Garver, "Transmission network estimation using linear
programming," *IEEE Trans. Power Apparatus and Systems*, vol. PAS-89,
no. 7, pp. 1688–1697, 1970,
doi:[10.1109/TPAS.1970.292825](https://doi.org/10.1109/TPAS.1970.292825).

[9] R. Romero, A. Monticelli, A. Garcia and S. Haffner, "Test systems
and mathematical models for transmission network expansion planning,"
*IEE Proc. Generation, Transmission and Distribution*, vol. 149, no. 1,
pp. 27–36, 2002,
doi:[10.1049/ip-gtd:20020026](https://doi.org/10.1049/ip-gtd:20020026).

[10] Coordinador Eléctrico Nacional, "Diagnóstico del uso esperado del
sistema de transmisión 2027," November 2026,
<https://www.coordinador.cl/wp-content/uploads/2026/11/Informe_Diagnostico_PET_2027-1.pdf>.

[11] K. Poncelet, E. Delarue, D. Six, J. Duerinck and W. D'haeseleer,
"Impact of the level of temporal and operational detail in
energy-system planning models," *Applied Energy*, vol. 162,
pp. 631–643, 2016,
doi:[10.1016/j.apenergy.2015.10.100](https://doi.org/10.1016/j.apenergy.2015.10.100).

[12] L. Kotzur, P. Markewitz, M. Robinius and D. Stolten, "Time series
aggregation for energy system design: modeling seasonal storage,"
*Applied Energy*, vol. 213, pp. 123–135, 2018,
doi:[10.1016/j.apenergy.2018.01.023](https://doi.org/10.1016/j.apenergy.2018.01.023).

[13] M. Matus, N. Cáceres, S. Puschel-Lovengreen and R. Moreno,
"Chebyshev based continuous time power system operation approach,"
*2015 IEEE PES General Meeting*, pp. 1–5, 2015,
doi:[10.1109/PESGM.2015.7286570](https://doi.org/10.1109/PESGM.2015.7286570).

[14] Australian Energy Market Operator, *2026 Integrated System Plan*,
<https://aemo.com.au/energy-systems/major-publications/integrated-system-plan-isp>.

[15] M. E. Baran and F. F. Wu, "Network reconfiguration in distribution
systems for loss reduction and load balancing," *IEEE Trans. Power
Delivery*, vol. 4, no. 2, pp. 1401–1407, 1989,
doi:[10.1109/61.25627](https://doi.org/10.1109/61.25627).

[16] S. M. Ismael, S. H. E. Abdel Aleem, A. Y. Abdelaziz and A. F.
Zobaa, "State-of-the-art of hosting capacity in modern power systems
with distributed generation," *Renewable Energy*, vol. 130,
pp. 1002–1020, 2019,
doi:[10.1016/j.renene.2018.07.008](https://doi.org/10.1016/j.renene.2018.07.008).

[17] P. S. Georgilakis and N. D. Hatziargyriou, "A review of power
distribution planning in the modern power systems era: models, methods
and future research," *Electric Power Systems Research*, vol. 121,
pp. 89–100, 2015,
doi:[10.1016/j.epsr.2014.12.010](https://doi.org/10.1016/j.epsr.2014.12.010).

[18] G. Muñoz-Delgado, J. Contreras, J. M. Arroyo, A. Sánchez de la
Nieta and M. Gibescu, "Integrated transmission and distribution system
expansion planning under uncertainty," *IEEE Trans. Smart Grid*,
vol. 12, no. 5, pp. 4113–4125, 2021,
doi:[10.1109/TSG.2021.3071385](https://doi.org/10.1109/TSG.2021.3071385).

[19] N.-U.-R. Chowdhury, G. Muñoz-Delgado, N. Alguacil and J. Contreras,
"Electronic companion (dataset) — Privacy-preserving coordinated
expansion planning of transmission and distribution systems," Zenodo,
2025, CC BY 4.0,
doi:[10.5281/zenodo.16452440](https://doi.org/10.5281/zenodo.16452440).

[20] K. Siler-Evans, I. L. Azevedo and M. G. Morgan, "Marginal emissions
factors for the U.S. electricity system," *Environmental Science &
Technology*, vol. 46, no. 9, pp. 4742–4748, 2012,
doi:[10.1021/es300145v](https://doi.org/10.1021/es300145v).

[21] P. A. Ruiz and A. Rudkevich, "Analysis of marginal carbon
intensities in constrained power networks," *43rd Hawaii International
Conference on System Sciences*, 2010,
doi:[10.1109/HICSS.2010.59](https://doi.org/10.1109/HICSS.2010.59).

[22] Verra, *CN0157 Methodology for Grid-Connected Energy Storage
Systems*, draft for public consultation, 26 February 2025,
<https://verra.org/methodologies/methodology-for-grid-connected-energy-storage-systems/>.

[23] G. Morales-España, A. Ramos and J. García-González, "An MIP
formulation for joint market-clearing of energy and reserves based on
ramp scheduling," *IEEE Trans. Power Systems*, vol. 29, no. 1,
pp. 476–488, 2014,
doi:[10.1109/TPWRS.2013.2259601](https://doi.org/10.1109/TPWRS.2013.2259601).

[24] A. S. Xavier, A. M. Kazachkov, O. Yurdakul, J. He and F. Qiu,
*UnitCommitment.jl: A Julia/JuMP optimization package for
security-constrained unit commitment (version 0.4)*, Zenodo, 2024,
doi:[10.5281/zenodo.4269874](https://doi.org/10.5281/zenodo.4269874).

[25] H. E. Scarf, "The allocation of resources in the presence of
indivisibilities," *Journal of Economic Perspectives*, vol. 8, no. 4,
pp. 111–128, 1994,
doi:[10.1257/jep.8.4.111](https://doi.org/10.1257/jep.8.4.111).

[26] B. Hua and R. Baldick, "A convex primal formulation for convex hull
pricing," *IEEE Trans. Power Systems*, vol. 32, no. 5, pp. 3814–3823,
2017, doi:[10.1109/TPWRS.2016.2637718](https://doi.org/10.1109/TPWRS.2016.2637718).

[27] P. L. Joskow, "Capacity payments in imperfect electricity markets:
need and design," *Utilities Policy*, vol. 16, no. 3, pp. 159–170, 2008,
doi:[10.1016/j.jup.2007.10.003](https://doi.org/10.1016/j.jup.2007.10.003).

[28] R. Billinton and R. N. Allan, *Reliability Evaluation of Power
Systems*, 2nd ed., Springer, 1996,
doi:[10.1007/978-1-4899-1860-4](https://doi.org/10.1007/978-1-4899-1860-4).

[29] COES, *Estudio de Verificación del Margen de Reserva Firme Objetivo
2026–2029*, Anexo D (SDDP data), <https://www.coes.org.pe>.

[30] M. Matus, D. Sáez, M. Favley, C. Suazo-Martínez, J. Moya,
G. Jiménez-Estévez, R. Palma-Behnke, G. Olguín and P. Jorquera,
"Identification of critical spans for monitoring systems in dynamic
thermal rating," *IEEE Trans. Power Delivery*, vol. 27, no. 2,
pp. 1002–1009, 2012,
doi:[10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254).

[31] C. M. Correa-Posada and P. Sánchez-Martín, "Integrated power and
natural gas model for energy adequacy in short-term operation," *IEEE
Trans. Power Systems*, vol. 30, no. 6, pp. 3347–3355, 2015,
doi:[10.1109/TPWRS.2014.2372013](https://doi.org/10.1109/TPWRS.2014.2372013).

[32] H. Pandžić, Y. Wang, T. Qiu, Y. Dvorkin and D. S. Kirschen,
"Near-optimal method for siting and sizing of distributed storage in a
transmission network," *IEEE Trans. Power Systems*, vol. 30, no. 5,
pp. 2288–2300, 2015,
doi:[10.1109/TPWRS.2014.2364257](https://doi.org/10.1109/TPWRS.2014.2364257).

[33] N. Rhodes, L. Ntaimo and L. Roald, "Balancing wildfire risk and
power outages through optimized power shut-offs," *IEEE Trans. Power
Systems*, vol. 36, no. 4, pp. 3118–3128, 2021,
doi:[10.1109/TPWRS.2020.3046796](https://doi.org/10.1109/TPWRS.2020.3046796).

[34] R. D. Zimmerman, C. E. Murillo-Sánchez and R. J. Thomas, "MATPOWER:
steady-state operations, planning, and analysis tools for power systems
research and education," *IEEE Trans. Power Systems*, vol. 26, no. 1,
pp. 12–19, 2011,
doi:[10.1109/TPWRS.2010.2051168](https://doi.org/10.1109/TPWRS.2010.2051168).

[35] IEEE DataPort dataset collection (status table above), each dataset
under CC BY 4.0 (<https://creativecommons.org/licenses/by/4.0/>),
cited by its DOI `https://doi.org/10.21227/<suffix>`; IEEE DataPort
Terms of Use §5.a.vii (no mirroring).

<h1>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/logo/gtopt-logo-dark.svg">
    <img src="docs/images/logo/gtopt-logo.svg" alt="GTOpt" height="64">
  </picture>
</h1>

[![Ubuntu](https://github.com/gtopt-community/gtopt/actions/workflows/ubuntu.yml/badge.svg)](https://github.com/gtopt-community/gtopt/actions/workflows/ubuntu.yml)
[![Style](https://github.com/gtopt-community/gtopt/actions/workflows/style.yml/badge.svg)](https://github.com/gtopt-community/gtopt/actions/workflows/style.yml)
[![Docs](https://github.com/gtopt-community/gtopt/actions/workflows/docs.yml/badge.svg)](https://github.com/gtopt-community/gtopt/actions/workflows/docs.yml)
[![License: AGPL-3.0 / commercial](https://img.shields.io/badge/license-AGPL--3.0%20%7C%20commercial-blue)](LICENSING.md)
[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/17368/badge)](https://www.bestpractices.dev/projects/17368)

**[Documentation](docs/) · [Publications](PUBLICATIONS.md) ·
[Who uses GTOpt](USERS.md) · [Contributing](CONTRIBUTING.md) ·
[Support](#support-and-services)**

**GTOpt — Generation, Transmission and storage Optimization** — is an
open-source solver for planning and operating power systems. It builds sparse
LP/MIP models of multi-stage systems and minimizes the expected discounted
cost of investment and operation (CAPEX + OPEX):

- **Expansion planning** of generation, transmission, storage and demand (GTEP).
- **Hydrothermal scheduling** with SDDP and cascade decomposition.
- **Unit commitment and economic dispatch**, single-bus or DC OPF with
  losses.

**One consistent model, from minutes to decades.** The same element
definitions and the same formulation of the energy system — electricity,
water (reservoirs, cascades, irrigation rights), fuels and LNG,
hydrogen, ammonia and heat — are used at every time scale:

| Scale | Horizon | Resolution | Typical use |
|---|---|---|---|
| Operation | hours to days | 15-minute to hourly blocks | unit commitment, daily and weekly dispatch |
| Medium term | months to years | hourly or load-curve blocks | hydrothermal scheduling with SDDP |
| Planning | up to decades (30+ years) | representative blocks per stage | expansion of generation, transmission, storage and demand |

Only the time structure (`Stage` → `Block`, any block duration) and the
method change. The scales are coupled through **SDDP cuts**:

- **Optimality cuts** carry the water values and storage opportunity
  costs: the future-cost function of a longer study becomes the
  end-of-horizon valuation of a shorter one (`boundary_cuts`,
  `FutureCost`, SDDP hot start), and the cascade method refines a coarse
  model into a detailed one, inheriting its cuts.
- **Feasibility cuts**, from the elastic filter, enforce the hard limits
  — reservoir levels, irrigation and water rights — at each scale, so
  the policy handed from one scale to the next is also feasible.

The operation, medium-term and planning results are therefore
consistent and converge across scales, instead of coming from separate
models with different assumptions.

GTOpt is pronounced *G-top* (/ˈdʒiː tɒp/). The command-line binary is
`gtopt`.

<p align="center">
  <a href="docs/overview.md">
    <img src="docs/images/architecture.svg" width="860"
         alt="GTOpt architecture: inputs (JSON and Parquet cases, converters
         from PLP, PLEXOS, PSR SDDP, PSS/E and pandapower, PAMPL constraints,
         Excel) feed the C++ core, which models electricity, water, fuels and
         LNG, hydrogen, ammonia and heat, assembles the LP/MIP and solves it
         with the monolithic, SDDP or cascade method across time scales from 15
         minutes to 30 years, coupled by SDDP optimality and feasibility cuts,
         through open-source or commercial solver plugins; results (dispatch and
         prices, water values, expansion plan, emissions) feed the terminal
         dashboard, browser GUI, REST API and data tools.">
  </a>
</p>

## Features

- **Expansion planning**: co-optimized investment in **generation,
  transmission lines, storage** (battery energy and power separately) and
  **demand**, in modules with annualized costs, multi-stage and with
  capacity limits and derating. Expandable demand models loads that grow
  where and when the observed prices make them worthwhile (e.g.
  electrolysers, data centres, desalination, electrified industry): a
  demand module is added when the value of serving it exceeds its cost.
  Large problems use the OptGen-style investment master over SDDP
  operation ([Investment Master](docs/methods/expansion.md)).
- **Network**: single bus or DC power flow, with angle-based or
  loop-flow (cycle-basis) Kirchhoff formulations, line losses with
  several piecewise formulations, transmission expansion and optional
  optimal transmission switching.
- **Transmission and distribution together**: medium-voltage feeders
  in LinDistFlow (voltages, reactive power, losses) next to a DC
  transmission grid in one LP, with a Newton AC power flow that checks
  the dispatch block by block
  ([Distribution Expansion](docs/methods/distribution-expansion.md)).
- **Reduce, solve, project back**: networks can be reduced automatically
  for long-term studies (`gtopt-net`), with dispatch and investment
  decisions mapped back onto the full network.
- **Storage and hydro**: optimal management of reservoirs, hydro
  cascades, pumped hydro and batteries, with **water values** and the
  **opportunity cost of stored energy** per block, future-cost functions
  for the end of the horizon, and irrigation rights
  ([Storage and water values](docs/storage-and-water-values.md)).
- **Numerically curated**: per-element variable scaling, objective
  scaling and matrix equilibration (row-max, Ruiz), with the condition
  number reported for every solve, so one model can hold kWh-scale
  batteries next to TWh-scale reservoirs (Lake Laja stores about
  5,600 hm³, roughly 10 TWh through the El Toro–Antuco cascade) and still
  give stable dispatch, water values and opportunity costs in
  multi-node, multi-reservoir systems. Hard volume bounds and water-right
  limits are kept feasible in SDDP with an elastic filter and
  **feasibility cuts** ([SDDP §2.4](docs/methods/sddp.md#24-elastic-filter-for-feasibility)).
- **Unit commitment**: tight three-bin MIP formulation, start-up tiers,
  ramps, minimum up/down times, piecewise heat rates.
- **Reserves and inertia**: zonal up/down reserve requirements and
  minimum-inertia constraints co-optimized with energy, with shortage
  prices.
- **Plant-level detail**: combined-cycle configurations, pumps, reservoir
  seepage, head-dependent production factors and discharge limits, and
  free decision variables for custom rules.
- **Beyond electricity**: hydrogen and ammonia chains (electrolysers,
  fuel cells, storage), thermal storage and LNG terminals, in the same LP
  as the power system.
- **Emissions**: CO₂ and other greenhouse gases (CO₂-eq) and local
  pollutants (NOₓ, SO₂, particulate matter) per unit or fuel, with prices
  and caps by system-wide or regional zone (the cap's dual is the
  endogenous price), cap-and-trade allowance banking, carbon capture
  (CCS) per unit, and **marginal emission factors per bus and hour**,
  including the CO₂ impact of storage operation
  ([Emissions](docs/emissions.md)).
- **Constraints on demand, without code**: PAMPL, an AMPL-like language,
  adds user constraints, parameters, sums over elements, scenario/stage/
  block domains and cross-phase state terms to the LP from a text file.
  Complex operating rules are modelled this way — e.g. the **Chilean
  irrigation agreements** (Maule, Laja), built from water-right elements
  plus PAMPL constraints ([User Constraints](docs/user-constraints.md),
  [Irrigation Agreements](docs/irrigation-agreements.md)).
- **Methods**: monolithic LP/MIP, SDDP and multi-level cascade SDDP, with
  an OptGen-style investment master.
- **Uncertainty**: SDDP handles the stochasticity of **hydro inflows,
  solar and wind** (and demand) through scenarios and backward-pass
  apertures that vary inflows and renewable capacity factors, with
  multi-cut and (experimental) Markov-chain variants and AR(1) inflow
  models; the resulting cuts give the expected-cost water values and
  storage policies under that uncertainty
  ([SDDP](docs/methods/sddp.md)).
- **Solvers as plugins**: HiGHS, CPLEX, Gurobi, MindOpt, SCIP, CBC/CLP and
  cuOpt, loaded at run time.
- **National scale**: built for real power systems — the full Chilean
  national system (SEN), with its transmission network, hydro cascades,
  storage and multi-year horizons, is solved routinely; SDDP and cascade
  decomposition, parallel per-scenario LPs and network reduction
  (`gtopt_reduce_network`) keep large cases tractable.
- **From laptop to server and GPU**: the same binary runs on a laptop or
  a many-core server; scenes, phases and apertures are solved in
  parallel by an adaptive work pool, and NVIDIA cuOpt adds GPU solving.
- **Careful memory use**: LPs are kept compressed (lz4) between solves in
  low-memory mode, cuts can be capped and shared, and the work pool
  throttles dispatch on free memory, so large cases fit on modest
  machines.
- **Policies you keep**: SDDP cuts are saved as plain CSV after every
  iteration, so runs can be stopped, resumed (hot start), extended or
  reused as end-of-horizon future-cost functions, including cuts imported
  from PLP; `gtopt_monitor` follows a run live.
- **Warm starts that survive a solver change**: simplex bases and MIP
  starts are stored in solver-neutral form and reused across runs and
  backends.
- **Open, inspectable models**: every LP/MIP can be written to a standard
  LP file with readable names (`--lp-file`, `--lp-only`) and solved or
  checked with any solver; infeasible runs dump the LP, and
  `gtopt_check_lp` finds the conflicting constraints (IIS).
- **Auditable formulation**: the complete LP/MIP formulation, the SDDP
  cut-validity conditions and the inflow models are published with the
  source ([Formulation](docs/formulation/mathematical-formulation.md)),
  and an LP fingerprint records the structure of the model actually
  solved, so auditors and CI can check that a run uses the intended
  formulation ([LP fingerprint](docs/lp-fingerprint.md)).
- **Schema-first input**: `gtopt --json-schema` prints the JSON Schema of
  the input model, generated from the C++ code, for editor completion
  and validation before a run.
- **Open data end to end**: JSON cases and Apache Parquet/CSV inputs and
  results, readable by pandas, DuckDB, Spark or Power BI (`gtopt2pbi`),
  with no proprietary database or viewer. Converters from PLP, PLEXOS,
  PSR SDDP, PSS/E, pandapower, NREL Sienna, RTS-GMLC, NREL-118 and Excel,
  and export back to pandapower.
- **Interfaces**: command line, Python tools, a browser GUI and a REST web
  service.
- **Engineering**: unit, integration and Python test suites, static
  analysis (CodeQL, clang-tidy) and coverage run on every change.

The browser GUI ([interfaces](docs/interfaces.md)) builds and edits a
case, shows its network and runs it on the web service.  Here, the IEEE
9-bus case with its buses, line ratings, generators, a solar profile and
the demands:

<p align="center">
  <a href="docs/interfaces.md"><img
       src="docs/images/screenshots/gui_topology.png" width="860"
     alt="The GTOpt browser GUI showing the network topology of the IEEE 9-bus
     case: buses, lines with their ratings, generators, a solar profile and
     demands."></a>
</p>

From the terminal, [`run_gtopt`](docs/scripts-guide.md#run_gtopt) runs a
case and follows it live.  Here, an SDDP run solved with HiGHS: lower
and upper bounds and gap per iteration, cut counts, resource use and the
solver log:

<p align="center">
  <a href="docs/scripts-guide.md#run_gtopt"><img
       src="docs/images/screenshots/run_gtopt_tui.png" width="640"
     alt="The run_gtopt terminal dashboard after an SDDP run solved with HiGHS:
     lower and upper bounds, gap per iteration, cut counts, resource use and the
     solver log."></a>
</p>

## Install

On Ubuntu 24.04+ or Debian 13+:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash
```

The script installs GTOpt in `/usr/local` (it asks for `sudo`).  On Ubuntu
LTS x86_64 it downloads the prebuilt release (HiGHS + CBC/CLP bundled) in
about a minute; elsewhere, or with a solver the release does not bundle, it
installs the system packages and the open-source solvers HiGHS and CBC/CLP
and builds GTOpt from source (`--from-source` forces that, `--with-tests`
also runs the unit tests). Useful options:

```bash
# Install in your home directory, plus the Python tools (plp2gtopt, plexos2gtopt, ...)
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --prefix "$HOME/.local" --python
```

Choose the solver plugins with `--solvers` (open-source ones are installed
if missing; commercial ones must already be installed):

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --solvers highs,cbc,scip      # or: --solvers all
```

By default the installer also builds every commercial solver it finds
installed (CPLEX, Gurobi, MindOpt; newest version) and, with an NVIDIA GPU,
installs and builds cuOpt.
Run `install.sh --help` for all options.

Build every repository of the project from source, in order (gtopt-lu,
HiGHS-dse, gtopt, gtopt-dynamics and gtopt-cases):

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --all
```

New to Linux or compiling? Follow the
**[step-by-step install guide](docs/install-step-by-step.md)**
([en español](docs/install-step-by-step.es.md)); other platforms:
**[Building Guide](BUILDING.md)**.

## AI working environment (Claude Code and other agents)

`install.sh --ai` sets up gtopt together with an AI working environment
for it: the Python tools, the GUI, example cases and a workspace
(`~/gtopt-workspace`) with the gtopt assistant package for Claude Code,
Codex, Cursor and other agents.  It asks before every step; every step
can be skipped and rerun.

```bash
# Linux or WSL (Ubuntu)
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --ai
# Unattended, choosing the profile and the workspace
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --ai --yes --profile analyst --workspace ~/gtopt-workspace
```

```powershell
# Windows: enables WSL2, installs Ubuntu LTS, then runs install.sh --ai in it
irm https://raw.githubusercontent.com/gtopt-community/gtopt/master/install-wsl.ps1 -OutFile install-wsl.ps1
powershell -ExecutionPolicy Bypass -File install-wsl.ps1
```

Profiles (`--profile`): `minimal` (gtopt, assistant package, examples),
`analyst` (default; adds the Python tools, the GUI and the `gh` CLI),
`team` (analyst plus a shared case repository, `--team-repo URL`) and
`dev` (the developer sandbox, `tools/setup_sandbox.sh`).

What it installs:

- gtopt: kept if found; otherwise the prebuilt release on Ubuntu LTS
  x86_64 (native or WSL), checked against `SHA256SUMS`; elsewhere a
  source build;
- the Python tools in a `uv` virtual environment, and the GUI on
  `127.0.0.1` (optionally a systemd user unit);
- the assistant package in the workspace: `AGENTS.md`, `CLAUDE.md`,
  `.claude/skills/gtopt-*` and `.cursor/rules/gtopt.mdc`;
  `install.sh --ai --update` refreshes it and keeps your edits outside
  its marker blocks;
- the workspace: git with Git LFS for `*.parquet`, the example cases,
  and `.gtopt-ai-env.json` (what was installed, versions, paths);
- with `--mcp`, the gtopt MCP server (`gtopt-mcp`, read-only by
  default; `--mcp-allow-run` lets it solve) installed and registered
  with Claude Code, Claude Desktop, Cursor and Codex (diff and backup
  first).

The assistant can also prepare bug reports, feature requests and pull
requests for `gtopt-community/gtopt`; it shows you the full draft and
posts nothing without your OK.

Security: the installer never logs in for you and never asks for or
stores API keys, tokens or passwords; it prints the login commands
(`claude`, `gh auth login`) for you to run.  Third-party tools (Claude
Code, `uv`, `gh`, Git LFS) are installed only when you confirm.  The
GUI listens on localhost only, no port is opened and nothing on the
Windows side is changed without asking.  See
[`ai/`](ai/README.md) for the package and `install.sh --ai --help` for
all options.

## Solvers

GTOpt needs at least one LP/MIP solver. Solvers are plugins
(`libgtopt_solver_*.so`) built for every solver found when GTOpt is
compiled, and chosen at run time with `--solver`; `gtopt --solvers` lists
the ones available.

| Solver | Licence | How to get it | Notes |
|---|---|---|---|
| [HiGHS](https://highs.dev) | MIT, free | Installed by `install.sh` (apt `libhighs-dev` on Ubuntu 25.04+, otherwise built from source) | Recommended open-source choice |
| [CBC / CLP](https://github.com/coin-or/Cbc) | EPL, free | Installed by `install.sh` (apt `coinor-libcbc-dev`) | Always available |
| [SCIP](https://scipopt.org) | Apache-2.0, free | [scipopt.org](https://scipopt.org); set `SCIP_ROOT_DIR` | Opt-in: `--solver scip` |
| [CPLEX](https://www.ibm.com/products/ilog-cplex-optimization-studio) | Commercial (free academic) | IBM ILOG CPLEX Optimization Studio; set `CPLEX_ROOT_DIR` | Preferred when present |
| [Gurobi](https://www.gurobi.com) | Commercial (free academic) | gurobi.com; set `GUROBI_HOME` | Opt-in: `--solver gurobi` |
| [MindOpt](https://opt.alibabacloud.com) | Commercial | Alibaba Cloud; set `MINDOPT_HOME` | |
| [cuOpt](https://github.com/NVIDIA/cuopt) | Apache-2.0, free | Installed by `install.sh` when an NVIDIA GPU is present (`libcuopt-cu12`/`-cu13` `>=26.8`; from 26.10 the `libcuopt_mathopt` wheel it pulls in), or set `CUOPT_HOME` | Opt-in: `--solver cuopt` |

Without `--solver`, GTOpt picks the first available of CPLEX, HiGHS,
MindOpt, CBC and CLP.

See [Supported Solvers](docs/solvers.md) for each solver's test status and
limitations (CLP is LP-only; for MIP prefer HiGHS or a commercial solver;
cuOpt is for the monolithic method only; Gurobi is untested), why results
can legitimately differ between solvers, and how to add a new one.

The installer finds CPLEX, Gurobi and MindOpt in their usual locations
(`/opt`, `~/opt`, `~`, or on `PATH`).  Elsewhere, pass the location to the
installer (to `bash`, not to `curl`):

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | CPLEX_ROOT_DIR=/opt/ibm/ILOG/CPLEX_Studio2211/cplex bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | GUROBI_HOME=/opt/gurobi1203/linux64 bash
```

Running the installer again rebuilds GTOpt with the solvers it now finds.
Solver details and manual builds: [Building Guide](BUILDING.md).

## Quick start

```bash
git clone https://github.com/gtopt-community/gtopt.git
cd gtopt/cases/c0
gtopt system_c0.json --set output_directory=/tmp/c0-out
```

`cases/c0` is a single-bus system with one generator and one demand and
capacity expansion over 5 stages. Results are written to `/tmp/c0-out`
(without `--set`, to the case's `output/`, which holds the reference
results used by the tests), one file per component; status `0` in
`solution.csv` means the optimum was found.

Common options:

```bash
gtopt case.json --set output_directory=results/   # where to write results
gtopt case.json --set use_single_bus=true         # ignore the network
gtopt case.json --solver highs                    # pick a solver backend
```

A battery example: `cases/bat_4b_24` is a 4-bus network with solar, a
60 MW / 200 MWh battery and 24 hourly blocks. In the variant built by
`tools/figures/make_battery_demo_case.py` (more solar, a smaller baseload
unit and a 90 $/MWh peaker) the price swings over the day. The battery
charges on the midday solar surplus, when the marginal cost is zero, and
discharges into the evening peak, so the peaker is never needed. Its
**opportunity cost of stored energy** (the dual of its energy balance)
explains the dispatch: it charges while the marginal cost is below that
value and discharges when it is above.

<p align="center">
  <a href="docs/storage-and-water-values.md"><img
       src="docs/images/battery_arbitrage.svg" width="860"
     alt="Battery arbitrage over 24 hours: stacked generation of solar,
     baseload, mid-merit and battery discharge against demand, with battery
     charging below zero from hour 12 to 16; the state of charge rising to 200
     MWh by hour 16 and emptying by hour 22; and the marginal cost at the
     battery bus (0 $/MWh at midday, 40 $/MWh in the evening) against the
     battery's opportunity cost of stored energy (0 while charging, 38 $/MWh
     while discharging)."></a>
</p>

Next steps: the **[first-solve walkthrough](docs/planning-guide.md#quickstart-your-first-solve)**
and the **[Usage Guide](docs/usage.md)**.

## How GTOpt compares

GTOpt works alongside the models used in the region and reads their
inputs. A qualitative overview:

| | **GTOpt** | **PLP** | **PLEXOS** | **PSR SDDP** |
|---|---|---|---|---|
| Maintained by | GTOpt Community | [CEN](https://www.coordinador.cl/operacion/documentos/modelacion-del-sen/modelos-para-la-planificacion-y-programacion-de-la-operacion/) | Energy Exemplar | PSR |
| Licence | AGPL-3.0 or commercial | see CEN | commercial | commercial |
| Formulation documentation | full LP/MIP formulation published with the code | CEN documentation | vendor documentation | vendor documentation and papers |
| LP solver | your choice: HiGHS, CBC/CLP, SCIP, cuOpt, CPLEX, Gurobi, MindOpt | CLP (via OSI) | see vendor | see vendor |
| Data formats | JSON + Parquet/CSV | text `.dat` files | vendor database/XML | vendor formats |
| Read by GTOpt | — | `plp2gtopt` | `plexos2gtopt` (published inputs) | `sddp2gtopt` |

Details, element by element, in
[Comparison with other tools](docs/tools/comparison.md).

## Roadmap: bid-based markets

GTOpt is being extended toward **offer-based electricity markets**, in
line with the transition of the Chilean power system from audited-cost
dispatch to a market with bids:

- a single, consistent dispatch chain — from medium-term water values to
  day-ahead and intraday scheduling — clearing **offers instead of
  audited costs**;
- co-optimization of **energy and ancillary services**, with nodal
  prices;
- market layers for **capacity/sufficiency**, long-term energy
  (reservoirs, LNG take-or-pay) and **financial transmission rights**;
- a market simulator to test designs and bidding behaviour on the full
  system before they are applied.

This work is in development; feedback and collaboration are welcome in
[Discussions](https://github.com/gtopt-community/gtopt/discussions).

## Validation

GTOpt is validated at three levels. **The Chilean national electric
system (SEN)**: full-scale long-term hydrothermal planning cases built
from PLP data with `plp2gtopt` and solved with SDDP and cascade SDDP,
with the generated LPs compared element by element against PLP's
([PLP vs GTOpt](docs/lp-comparison.md)), and daily/weekly operation
cases built with `plexos2gtopt` from the PLEXOS input bundles that the
system operator (CEN) publishes for its daily programming, with the
GTOpt dispatch, prices and losses compared against the PLEXOS solutions
the CEN publishes alongside them (we do not run PLEXOS; only the
published inputs and outputs are used; the comparison is in
`scripts/plexos2gtopt/compare_with_plexos.py`).
**The Aysén medium-size system (SEA)**, Chile's second system in GTOpt:
a hybrid transmission + distribution case rebuilt from public data
(geolocated distribution transformers, plant lists, published
generation), with the backbone in DC, every feeder in LinDistFlow and
an AC check of the dispatch, compared with the published energy, peak,
generation mix and losses ([gtopt-cases](https://github.com/gtopt-community/gtopt-cases/tree/main/chile/distribution)).
The same cases, and others from Australia, Bolivia, Colombia, Guatemala,
Ireland, Peru, Poland and the United States, plus interconnections, together with standard benchmark systems
and published case studies, are published in [gtopt-cases](#cases-and-benchmarks-gtopt-cases).
**External reference systems and models**: IEEE 4/9/14/30/57/118-bus
and RTS-24 networks, MATPOWER `case3375wp`, DC OPF results from
pandapower, the SDDP.jl hydro-valley and hydro-thermal examples and
published SDDP benchmarks
([literature benchmarks](docs/examples/sddp-literature-benchmarks.md)),
PSR SDDP sample cases via `sddp2gtopt`, UnitCommitment.jl and NREL
Sienna unit-commitment cases, the NREL-118 and RTS-GMLC systems, and
ports of GenX and PyPSA emission models. **Continuous integration**:
more than 4,600 C++ unit and integration tests and several thousand
Python tests, with reference results for the cases in
[`cases/`](cases/) checked on every change. See also [Comparison with other
tools](docs/tools/comparison.md).

### Cases and benchmarks: gtopt-cases

The public companion repository
[**gtopt-cases**](https://github.com/gtopt-community/gtopt-cases) holds
cases ready to run with GTOpt 1.1.0 or later (1.2.0 for the Australian
expansion case), built with its converters (inputs only, provided AS
IS), sorted by country, plus benchmarks.

**Systems by country**: real power systems built from the models and
data that their operators and regulators publish, plus synthetic or
historical systems that stand for a real region (each case README says
which).

| Country | System | Cases |
|---|---|---|
| <img src="https://flagcdn.com/w40/au.png" width="20" align="absmiddle" alt="Australia"> [**Australia**](https://github.com/gtopt-community/gtopt-cases/tree/main/australia) | **[National Electricity Market (NEM)](https://github.com/gtopt-community/gtopt-cases/tree/main/australia)**: the interconnected grid and wholesale market of eastern and southern Australia (Queensland, New South Wales, Victoria, South Australia, Tasmania), operated by [AEMO](https://www.aemo.com.au) | • four one-week hourly dispatches of 2027, one per season, with 15 sub-regions and the renewable energy zones, from AEMO's 2026 Integrated System Plan (PLEXOS, Step Change scenario)<br>• two expansion-planning prototypes, FY2028–FY2030 |
| <img src="https://flagcdn.com/w40/bo.png" width="20" align="absmiddle" alt="Bolivia"> [**Bolivia**](https://github.com/gtopt-community/gtopt-cases/tree/main/bolivia) | **[National Interconnected System (SIN)](https://github.com/gtopt-community/gtopt-cases/tree/main/bolivia)**: Bolivia's national grid, mostly gas-fired with hydro and growing solar and wind, operated by the [CNDC](https://www.cndc.bo) | • one-year production cost with unit commitment (2025, typical days per month), built from the CNDC public statistics<br>• one monthly SDDP of 2026, the national base of the cross-border cases |
| <img src="https://flagcdn.com/w40/cl.png" width="20" align="absmiddle" alt="Chile"> [**Chile**](https://github.com/gtopt-community/gtopt-cases/tree/main/chile) | **[National Electric System (SEN)](https://github.com/gtopt-community/gtopt-cases/tree/main/chile)**: Chile's main grid, a long hydrothermal system with large solar and wind shares from Arica to Chiloé, operated by the [Coordinador Eléctrico Nacional (CEN)](https://www.coordinador.cl) | • 14 daily operation programmes: the week-ahead hourly unit commitment and dispatch the operator publishes every day (PLEXOS); 14 more days as source data<br>• long-term hydrothermal programme (PLP): stochastic SDDP over 2, 5 and 23 years that sets the value of water in the reservoirs, with the Laja and Maule irrigation agreements<br>• two SDDP cases of 2026, the national base of the cross-border cases<br>• six cases of the 2027 transmission expansion planning process (PET 2027) |
| <img src="https://flagcdn.com/w40/cl.png" width="20" align="absmiddle" alt="Chile"> [**Chile**](https://github.com/gtopt-community/gtopt-cases/tree/main/chile/distribution/aysen_sea) | **[Aysén medium-size system (SEA)](https://github.com/gtopt-community/gtopt-cases/tree/main/chile/distribution/aysen_sea)**: a small isolated system in Chilean Patagonia supplied by hydro, wind and diesel, regulated by the [SEC](https://www.sec.cl) and the [CNE](https://www.cne.cl) | • hybrid transmission + distribution model rebuilt from public data: high-voltage backbone in DC, 12 distribution feeders in LinDistFlow (2,891 buses), AC check of the dispatch |
| <img src="https://flagcdn.com/w40/co.png" width="20" align="absmiddle" alt="Colombia"> [**Colombia**](https://github.com/gtopt-community/gtopt-cases/tree/main/colombia) | **[National Interconnected System (SIN)](https://github.com/gtopt-community/gtopt-cases/tree/main/colombia)**: Colombia's hydro-dominated national grid; the case comes from the planning unit [UPME](https://www.upme.gov.co) of the Ministry of Mines and Energy | • one 16-year monthly SDDP on a single node, from the UPME 2015–2029 reference expansion plan (scenario 12) |
| <img src="https://flagcdn.com/w40/gt.png" width="20" align="absmiddle" alt="Guatemala"> [**Guatemala**](https://github.com/gtopt-community/gtopt-cases/tree/main/guatemala) | **[National Interconnected System (SNI)](https://github.com/gtopt-community/gtopt-cases/tree/main/guatemala)**: Guatemala's grid, operated by the wholesale market administrator [AMM](https://www.amm.org.gt) and connected to the Central American regional market run by the [EOR](https://www.enteoperador.org) | • daily and weekly dispatch programmes (PSR NCP)<br>• six network snapshots of the AMM long-term study, for power flow (PSS®E)<br>• six annual hydrothermal SDDP programmes (PSR SDDP) |
| <img src="https://flagcdn.com/w40/ie.png" width="20" align="absmiddle" alt="Ireland"> [**Ireland**](https://github.com/gtopt-community/gtopt-cases/tree/main/ireland) | **[Single Electricity Market (SEM)](https://github.com/gtopt-community/gtopt-cases/tree/main/ireland)**: the all-island market of Ireland and Northern Ireland, one price zone with a high wind share and HVDC links to Great Britain, regulated by the [SEM Committee](https://www.semcommittee.com) and operated by [EirGrid](https://www.eirgrid.ie) and SONI | • four one-week unit commitments of 2025, one per season, from the SEM PLEXOS Forecast Model 2024–2032 (116 units)<br>• downloaded and converted on your machine |
| <img src="https://flagcdn.com/w40/pe.png" width="20" align="absmiddle" alt="Peru"> [**Peru**](https://github.com/gtopt-community/gtopt-cases/tree/main/peru) | **[National Interconnected Electric System (SEIN)](https://github.com/gtopt-community/gtopt-cases/tree/main/peru)**: Peru's national hydrothermal grid, operated by the [COES](https://www.coes.org.pe) | • four annual hydrothermal SDDP cases, 2026–2029, from the COES study that checks the firm reserve margin<br>• one SDDP of 2026, the national base of the cross-border cases |
| <img src="https://flagcdn.com/w40/pl.png" width="20" align="absmiddle" alt="Poland"> [**Poland**](https://github.com/gtopt-community/gtopt-cases/tree/main/poland) | **[Polish transmission system](https://github.com/gtopt-community/gtopt-cases/tree/main/poland)**: the 400/220/110 kV network of Poland at the winter 2007–08 evening peak, prepared by Roman Korab (Silesian University of Technology) and distributed with [MATPOWER](https://matpower.org) | • single-hour DC optimal power flow over 3,374 buses |
| <img src="https://flagcdn.com/w40/us.png" width="20" align="absmiddle" alt="United States"> [**United States**](https://github.com/gtopt-community/gtopt-cases/tree/main/usa) | **[US systems that represent a region](https://github.com/gtopt-community/gtopt-cases/tree/main/usa)**: synthetic or historical systems, none of them a real operator's network today; the section says which region each one stands for | • Texas, synthetic: ACTIVSg2000, a 2,000-bus grid drawn over the [ERCOT](https://www.ercot.com) footprint by Texas A&M (DC OPF)<br>• Western US, synthetic: ACTIVSg10k, 10,000 buses over the [WECC](https://www.wecc.org) footprint (DC OPF)<br>• Western US, reduced: the WECC 240-bus model with the 2018 fleet, one-hour DC OPF and an hourly week of 23–29 July 2018; the WECC 179-bus equivalent (DC OPF, recipe)<br>• US Southwest, synthetic: RTS-GMLC, the IEEE reliability test system placed there by NREL with real 2020 solar, wind and load profiles (day-ahead UC and 5-minute SCED)<br>• US Midwest, historical: IEEE 14, 30, 57 and 118 buses, portions of the [AEP](https://www.aep.com) system in 1961–62 (single-hour DC OPF)<br>• NREL-118, hybrid: the IEEE 118-bus network (historical AEP) with its generation fleet reconfigured as three regions of the US Western Interconnection ([WECC](https://www.wecc.org) 2024 Common Case) and hourly load, wind and solar series; one week (recipe)<br>• New England, historical: the 39-bus equivalent of the [ISO-NE](https://www.iso-ne.com) region (DC OPF)<br>• [PJM](https://www.pjm.com) examples: the 5-bus system of PJM training material (DC OPF) and the 3-bus example of PJM's 2017 fast-start pricing proposal (UC pricing) |
| <img src="https://flagcdn.com/w40/cl.png" width="20" align="absmiddle" alt="Chile"><img src="https://flagcdn.com/w40/pe.png" width="20" align="absmiddle" alt="Peru"> [**Chile – Peru**](https://github.com/gtopt-community/gtopt-cases/tree/main/interconnections/chile_peru) | **[SEN + SEIN interconnection](https://github.com/gtopt-community/gtopt-cases/tree/main/interconnections/chile_peru)**: the Chilean and Peruvian national systems coupled through a cross-border link, built from the Chilean (CEN) and Peruvian (COES) cases above | • monthly SDDP of 2026 without a link (reference)<br>• the same with a 1,500 MW HVDC link Kimal – Montalvo<br>• planned, not yet published: 200 MW back-to-back and 1,000 MW HVDC variants |
| <img src="https://flagcdn.com/w40/cl.png" width="20" align="absmiddle" alt="Chile"><img src="https://flagcdn.com/w40/bo.png" width="20" align="absmiddle" alt="Bolivia"> [**Chile – Bolivia**](https://github.com/gtopt-community/gtopt-cases/tree/main/interconnections/chile_bolivia) | **[SEN + SIN interconnection](https://github.com/gtopt-community/gtopt-cases/tree/main/interconnections/chile_bolivia)**: the Chilean and Bolivian national systems coupled through a cross-border link, built from the Chilean (CEN) and Bolivian (CNDC) cases above | • monthly SDDP of 2026 without a link (reference)<br>• the same with a 150 MW AC line Litio – Conchi |

<sub>**Terms.**
**SDDP**: Stochastic Dual Dynamic Programming, the method that plans the use of reservoirs over months or years under uncertain inflows and computes the value of water.
**UC**: unit commitment, deciding which plants are on in each hour, with start-up costs, minimum output and minimum up/down times (a mixed-integer problem).
**SCED**: security-constrained economic dispatch, the real-time dispatch (every 5 minutes in the US) that sets each committed plant's output within line limits.
**OPF**: optimal power flow, the least-cost dispatch that respects the network.
**DC OPF** uses the linear (DC) approximation of the network, active power only.
**AC check**: an AC power-flow run on the dispatch to verify voltages, reactive power and losses.
**LinDistFlow**: a linear power-flow model for radial distribution feeders.
**HVDC**: high-voltage direct current.
**PLEXOS**, **PSR SDDP / NCP**, **PSS®E**, **MATPOWER**: the commercial or open tools whose models the cases were converted from.
**PLP**: the CEN's long-term hydrothermal programme.
**ISP**: AEMO's Integrated System Plan.
**PET**: Chile's transmission expansion planning process.</sub>

**Benchmarks**: standard test systems, example systems of other tools
and published case studies, to compare GTOpt with other models
([benchmarks/](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks)).
Where the source has an open licence the files are kept with the case;
otherwise a recipe downloads (pinned, sha256-checked) and converts it
on your machine.

| Family | Cases | Source |
|---|---|---|
| [IEEE](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks/ieee) | 9 single-hour DC OPF, 5 to 300 buses (PJM 5, IEEE 14, 30, 57, 118, 300, RTS-79, RTS-96, New England 39) | PGLib-OPF |
| [UnitCommitment.jl](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks/unitcommitment_jl) | 3 unit-commitment MIPs (IEEE 14 and 118 buses) | UnitCommitment.jl |
| [NREL](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks/nrel) | NREL-118, one week hourly | Sienna PowerSystemsTestData |
| [Sienna](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks/sienna) | 7 PowerSimulations.jl test systems (PJM 5-bus) | Sienna PowerSystemsTestData |
| [Papers](https://github.com/gtopt-community/gtopt-cases/tree/main/benchmarks/papers) | Clustered unit commitment, Morales-España and Tejada-Arango (2019): IEEE 39 and 118 buses | CUC-data |

Each case README gives the exact `gtopt` command.  From a GTOpt
checkout, `eval "$(bash tools/get_cases.sh)"` fetches the revision
pinned in `tools/cases.lock` and sets `GTOPT_CASES_DIR` for the tests
that use these cases.

## Tools and interfaces

| | What it is | Docs |
|---|---|---|
| **Python tools** | Converters (`plp2gtopt`, `plexos2gtopt`, `psse2gtopt`, `sddp2gtopt`, `pp2gtopt`, `igtopt`), diagrams, marginal units and emissions (`gtopt-marginal-units`), `run_gtopt` and checkers | [Scripts Guide](docs/scripts-guide.md) |
| **GUI** | Browser interface to build, solve and inspect cases (`gtopt_gui`) | [GUI and web service](docs/interfaces.md) |
| **Web service** | REST API to submit cases and fetch results (`gtopt_websrv`) | [GUI and web service](docs/interfaces.md) |
| **C++ library** | The solver as a library, plus the Apache-2.0 Extension SDK for solver plugins | [API reference](https://gtopt-community.github.io/gtopt/) |

## Documentation

All documentation is indexed in **[docs/README.md](docs/README.md)**. The
main entry points:

- [What's New](docs/whats-new.md): the recent capabilities, with links to
  their documentation.
- [Understanding GTOpt](docs/overview.md): architecture, data flow and
  repository layout.
- [Planning Guide](docs/planning-guide.md): time structure, system elements,
  JSON format and worked examples.
- [Mathematical Formulation](docs/formulation/mathematical-formulation.md):
  the full LP/MIP model.
- [SDDP](docs/methods/sddp.md) and [Cascade](docs/methods/cascade.md)
  methods.
- [Gas Network Guide](docs/gas-network.md): natural-gas network elements
  (Weymouth pipes, compressors, line pack, gas-fired units) and benchmark
  cases with their sources and licences.
- [Distribution Expansion](docs/methods/distribution-expansion.md):
  LinDistFlow feeders, distribution expansion practice and an OpenDSS AC
  check.
- [Comparison with other tools](docs/tools/comparison.md): PLP, pandapower,
  PyPSA and GenX.
- [White paper](docs/white_paper/main.pdf) ([LaTeX source](docs/white_paper/)):
  the reference paper, covering the formulation, solution methods,
  multi-scale coupling, architecture, validation and the comparison with
  the Chilean daily schedule.

## Citing GTOpt

If you use GTOpt in your work, please cite:

M. Matus, M. del P. Buitrago, C. García, E. Sierra, C. López, M. Falcone
and G. Bustos, "GTOpt: Open-Source Energy-System Optimization, Consistent
from Minutes to Decades," *engrXiv* preprint, 2026.
DOI: [10.31224/8872](https://doi.org/10.31224/8872)

[`CITATION.cff`](CITATION.cff) has the same reference (the "Cite this
repository" button on GitHub).  BibTeX, the papers behind each method,
applications, presentations and the third-party references are in
[`PUBLICATIONS.md`](PUBLICATIONS.md).

## Who uses GTOpt

Companies, system operators, universities and researchers using GTOpt
are listed in [`USERS.md`](USERS.md). Using GTOpt? Fill in the
[“Register as a GTOpt user” form](https://github.com/gtopt-community/gtopt/issues/new?template=add_user.yml)
and we add you.

## Contributing

Contributions are welcome: see [`CONTRIBUTING.md`](CONTRIBUTING.md). Pull
requests need a one-time [Contributor License Agreement](CLA.md), which the
CLA bot requests on your first PR. Questions and ideas go to
[Discussions](https://github.com/gtopt-community/gtopt/discussions);
security issues to [`SECURITY.md`](SECURITY.md).

The people and organizations who helped build GTOpt are in
[`FRIENDS.md`](FRIENDS.md), and the companies offering maintenance and
development of GTOpt, and energy studies and consulting, in
[`PROVIDERS.md`](PROVIDERS.md).

## Acknowledgements

GTOpt is built on the work of many open-source projects, and we are very
grateful to their authors and communities, in particular:

- **Solvers**: [HiGHS](https://github.com/ERGO-Code/HiGHS),
  [COIN-OR CLP/CBC](https://github.com/coin-or),
  [SCIP](https://github.com/scipopt/scip) and
  [NVIDIA cuOpt](https://github.com/NVIDIA/cuopt).
- **C++ libraries**: [Apache Arrow / Parquet](https://github.com/apache/arrow),
  [Boost](https://github.com/boostorg/boost),
  [DAW JSON Link](https://github.com/beached/daw_json_link),
  [spdlog](https://github.com/gabime/spdlog),
  [strong_type](https://github.com/rollbear/strong_type),
  [doctest](https://github.com/doctest/doctest) and
  [CPM.cmake](https://github.com/cpm-cmake/CPM.cmake).
- **Python**: [NumPy](https://github.com/numpy/numpy),
  [pandas](https://github.com/pandas-dev/pandas),
  [PyArrow](https://github.com/apache/arrow),
  [pandapower](https://github.com/e2nIEE/pandapower),
  [NetworkX](https://github.com/networkx/networkx),
  [Flask](https://github.com/pallets/flask) and
  [Rich](https://github.com/Textualize/rich).
- **Web**: [Next.js](https://github.com/vercel/next.js),
  [React](https://github.com/facebook/react),
  [Chart.js](https://github.com/chartjs/Chart.js) and
  [Jspreadsheet CE](https://github.com/jspreadsheet/ce).
- **Models and test data**: [SDDP.jl](https://github.com/odow/SDDP.jl),
  [UnitCommitment.jl](https://github.com/ANL-CEEESA/UnitCommitment.jl),
  [MATPOWER](https://github.com/MATPOWER/matpower),
  [NREL Sienna](https://github.com/NREL-Sienna) and
  [PSRClassesInterface.jl](https://github.com/psrenergy/PSRClassesInterface.jl).

All of them are used under their own licences, which are compatible with
GTOpt's; the full list, with versions and the compatibility analysis, is in
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## License

The GTOpt core is **dual-licensed**: AGPL-3.0-or-later with the
[solver plugin exception](LICENSE-EXCEPTION.md), or a
[commercial license](LICENSE-COMMERCIAL.md). The Extension SDK (the
solver-plugin interface headers) is Apache-2.0, so plugins and apps may use
any licence. See [`LICENSING.md`](LICENSING.md) and
[`TRADEMARKS.md`](TRADEMARKS.md). Third-party components, data and
documents keep their own licences; see
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

Copyright (c) 2024-2026 Marcelo Matus and [contributors](AUTHORS).

## Support and services

Maintenance and development of GTOpt (support contracts, custom
features, training, PLP / PLEXOS → GTOpt migration), and energy studies
and consulting, are available from **Black Bear Engineering SpA**
(<contacto@blackbeareng.cl>). See [`PROVIDERS.md`](PROVIDERS.md).

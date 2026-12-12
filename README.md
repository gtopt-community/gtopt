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
method change. The scales are coupled through **SDDP cuts**: optimality
cuts carry water values and storage opportunity costs from a longer study
into the end-of-horizon valuation of a shorter one, and feasibility cuts
(from the elastic filter) enforce hard limits — reservoir levels, water
rights — so the policy handed from one scale to the next is also feasible.
The results are consistent and converge across scales, instead of coming
from separate models with different assumptions.

GTOpt is pronounced *G-top* (/ˈdʒiː tɒp/). The command-line binary is
`gtopt`.

<p align="center">
  <a href="docs/overview.md">
    <img src="docs/images/architecture.svg" width="860"
         alt="GTOpt architecture: inputs (JSON and Parquet cases, converters from PLP, PLEXOS, PSR SDDP, PSS/E and pandapower, PAMPL constraints, Excel) feed the C++ core, which models electricity, water, fuels and LNG, hydrogen, ammonia and heat, assembles the LP/MIP and solves it with the monolithic, SDDP or cascade method across time scales from 15 minutes to 30 years, coupled by SDDP optimality and feasibility cuts, through open-source or commercial solver plugins; results (dispatch and prices, water values, expansion plan, emissions) feed the terminal dashboard, browser GUI, REST API and data tools.">
  </a>
</p>

## Features

- **Expansion planning**: co-optimized investment in generation,
  transmission, storage (battery energy and power separately) and demand,
  in modules with annualized costs, multi-stage, with capacity limits and
  derating; expandable demand grows loads where prices make them
  worthwhile (electrolysers, data centres, desalination). Large problems
  use the OptGen-style investment master over SDDP operation
  ([Investment Master](docs/methods/expansion.md)).
- **Network**: single bus or DC power flow (angle-based or loop-flow
  Kirchhoff), line losses in several piecewise formulations, transmission
  expansion, optional optimal transmission switching; networks can be
  reduced automatically for long-term studies (`gtopt-net`) and decisions
  mapped back onto the full network.
- **Storage and hydro**: reservoirs, hydro cascades, pumped hydro and
  batteries, with **water values** and the **opportunity cost of stored
  energy** per block, future-cost functions for the end of the horizon,
  and irrigation rights
  ([Storage and water values](docs/storage-and-water-values.md)).
- **Numerically curated**: per-element variable scaling, objective scaling
  and matrix equilibration, with the condition number reported for every
  solve — kWh-scale batteries next to TWh-scale reservoirs in one stable
  model; hard limits stay feasible in SDDP through an elastic filter and
  **feasibility cuts** ([SDDP §2.4](docs/methods/sddp.md#24-elastic-filter-for-feasibility)).
- **Unit commitment**: tight three-bin MIP formulation, start-up tiers,
  ramps, minimum up/down times, piecewise heat rates; zonal reserves and
  minimum-inertia constraints co-optimized with energy.
- **Beyond electricity**: hydrogen and ammonia chains, thermal storage,
  LNG terminals — in the same LP as the power system.
- **Emissions**: CO₂-eq and local pollutants (NOₓ, SO₂, PM) per unit or
  fuel, prices and caps by zone (the cap's dual is the endogenous price),
  allowance banking, CCS, and **marginal emission factors per bus and
  hour** ([Emissions](docs/emissions.md)).
- **Constraints on demand, without code**: PAMPL, an AMPL-like language,
  adds user constraints and parameters to the LP from a text file — e.g.
  the Chilean irrigation agreements (Maule, Laja)
  ([User Constraints](docs/user-constraints.md)).
- **Uncertainty**: SDDP handles stochastic hydro inflows, solar, wind and
  demand through scenarios and backward-pass apertures, with multi-cut and
  (experimental) Markov-chain variants and AR(1) inflow models
  ([SDDP](docs/methods/sddp.md)).
- **Methods**: monolithic LP/MIP, SDDP and multi-level cascade SDDP, with
  an OptGen-style investment master.
- **Solvers as plugins**: HiGHS, CPLEX, Gurobi, MindOpt, SCIP, CBC/CLP and
  cuOpt, loaded at run time.
- **National scale**: the full Chilean national system (SEN) is solved
  routinely; SDDP and cascade decomposition, parallel per-scenario LPs and
  network reduction keep large cases tractable. From laptop to many-core
  server and NVIDIA GPU.
- **Policies you keep**: SDDP cuts saved as plain CSV every iteration —
  runs can be stopped, resumed (hot start), extended or reused as
  end-of-horizon future-cost functions, including cuts imported from PLP;
  warm starts survive a solver change (solver-neutral bases and MIP
  starts).
- **Open, inspectable and auditable**: every LP/MIP can be written to a
  standard LP file with readable names and solved with any solver; the
  complete formulation is published with the source
  ([Formulation](docs/formulation/mathematical-formulation.md)), and an LP
  fingerprint records the structure actually solved
  ([LP fingerprint](docs/lp-fingerprint.md)).
- **Open data end to end**: JSON cases, Apache Parquet/CSV inputs and
  results (pandas, DuckDB, Spark, Power BI via `gtopt2pbi`), converters
  from PLP, PLEXOS, PSR SDDP, PSS/E, pandapower, NREL Sienna, RTS-GMLC,
  NREL-118 and Excel.
- **Interfaces**: command line, Python tools, a browser GUI and a REST web
  service. **Closed by default**: plugins, Python code and helper programs
  load only from gtopt's own install unless you explicitly opt in
  ([security](docs/security.md)).

The browser GUI ([interfaces](docs/interfaces.md)) builds and edits a
case, shows its network and runs it on the web service — here, the IEEE
9-bus case:

<p align="center">
  <a href="docs/interfaces.md"><img
       src="docs/images/screenshots/gui_topology.png" width="860"
     alt="The GTOpt browser GUI showing the network topology of the IEEE 9-bus
     case: buses, lines with their ratings, generators, a solar profile and
     demands."></a>
</p>

## Install

On Ubuntu 24.04+ or Debian 13+:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash
```

The script installs GTOpt in `/usr/local` (it asks for `sudo`). On Ubuntu
LTS x86_64 it downloads the prebuilt release (HiGHS + CBC/CLP bundled) in
about a minute; elsewhere it builds from source. Useful options:

```bash
# Install in your home directory, plus the Python tools (plp2gtopt, plexos2gtopt, ...)
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --prefix "$HOME/.local" --python
# Choose the solver plugins (open-source ones are installed if missing)
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --solvers highs,cbc,scip
```

By default the installer also builds every commercial solver it finds
(CPLEX, Gurobi, MindOpt) and, with an NVIDIA GPU, installs cuOpt. Run
`install.sh --help` for all options; manual builds and other platforms:
**[Building Guide](BUILDING.md)**.

### Solvers

GTOpt needs at least one LP/MIP solver. Solvers are plugins
(`libgtopt_solver_*.so`), chosen at run time with `--solver`; `gtopt
--solvers` lists the available ones.

| Solver | Licence | How to get it | Notes |
|---|---|---|---|
| [HiGHS](https://highs.dev) | MIT, free | Installed by `install.sh` | Recommended open-source choice |
| [CBC / CLP](https://github.com/coin-or/Cbc) | EPL, free | Installed by `install.sh` | Always available |
| [SCIP](https://scipopt.org) | Apache-2.0, free | [scipopt.org](https://scipopt.org); set `SCIP_ROOT_DIR` | Opt-in: `--solver scip` |
| [CPLEX](https://www.ibm.com/products/ilog-cplex-optimization-studio) | Commercial (free academic) | IBM CPLEX Studio; set `CPLEX_ROOT_DIR` | Preferred when present |
| [Gurobi](https://www.gurobi.com) | Commercial (free academic) | gurobi.com; set `GUROBI_HOME` | Opt-in: `--solver gurobi` |
| [MindOpt](https://opt.alibabacloud.com) | Commercial | Alibaba Cloud; set `MINDOPT_HOME` | |
| [cuOpt](https://github.com/NVIDIA/cuopt) | Apache-2.0, free | Installed by `install.sh` when an NVIDIA GPU is present, or set `CUOPT_HOME` | Opt-in: `--solver cuopt` |

Without `--solver`, GTOpt picks the first available of CPLEX, HiGHS,
MindOpt, CBC and CLP. Test status and limitations per solver (CLP is
LP-only; cuOpt is monolithic-only; Gurobi is untested):
[Supported Solvers](docs/solvers.md).

## AI working environment (Claude Code and other agents)

`install.sh --ai` sets up GTOpt together with an AI working environment:
the Python tools, the GUI, example cases and a workspace
(`~/gtopt-workspace`) with the gtopt assistant package for Claude Code,
Codex, Cursor and other agents. It asks before every step; every step can
be skipped and rerun; profiles from `minimal` to `dev`; with `--mcp` it
also registers the gtopt MCP server (read-only by default). The installer
never handles your credentials and posts nothing without your OK. See
[`ai/`](ai/README.md) and `install.sh --ai --help`.

```bash
# Linux or WSL (Ubuntu)
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --ai
```

```powershell
# Windows: enables WSL2, installs Ubuntu LTS, then runs install.sh --ai in it
irm https://raw.githubusercontent.com/gtopt-community/gtopt/master/install-wsl.ps1 -OutFile install-wsl.ps1
powershell -ExecutionPolicy Bypass -File install-wsl.ps1
```

## Quick start

```bash
git clone https://github.com/gtopt-community/gtopt.git
cd gtopt/cases/c0
gtopt system_c0.json --set output_directory=/tmp/c0-out
```

`cases/c0` is a single-bus system with one generator and one demand and
capacity expansion over 5 stages. Results are written to `/tmp/c0-out`
(without `--set`, to the case's `output/`), one file per component; status
`0` in `solution.csv` means the optimum was found.

```bash
gtopt case.json --set output_directory=results/   # where to write results
gtopt case.json --set use_single_bus=true         # ignore the network
gtopt case.json --solver highs                    # pick a solver backend
```

Next steps: the **[first-solve walkthrough](docs/planning-guide.md#quickstart-your-first-solve)**
and the **[Usage Guide](docs/usage.md)**. A battery-arbitrage example with
the **opportunity cost of stored energy** explained:
[Storage and water values](docs/storage-and-water-values.md).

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
dispatch to a market with bids: a single, consistent dispatch chain —
from medium-term water values to day-ahead and intraday scheduling —
clearing **offers instead of audited costs**, with co-optimized energy and
ancillary services and nodal prices; market layers for
capacity/sufficiency, long-term energy (reservoirs, LNG take-or-pay) and
**financial transmission rights**; and a market simulator to test designs
on the full system before they are applied. This work is in development;
feedback and collaboration are welcome in
[Discussions](https://github.com/gtopt-community/gtopt/discussions).

## Validation

- **Chilean national system (SEN)**: full-scale SDDP and cascade-SDDP
  plans built from PLP data, compared element by element against PLP's
  generated LPs ([PLP vs GTOpt](docs/lp-comparison.md)); daily and weekly
  operation from the PLEXOS input bundles the operator (CEN) publishes,
  compared against the published PLEXOS solutions
  (`plexos2gtopt/compare_with_plexos.py`).
- **Aysén medium-size system (SEA)**: hybrid transmission + distribution
  case rebuilt from public data (DC backbone, 12 LinDistFlow feeders,
  2,891 buses), checked against published energy, peak, mix and losses.
- **External references**: IEEE 4/9/14/30/57/118-bus and RTS-24, MATPOWER
  `case3375wp`, pandapower DC OPF, SDDP.jl benchmarks, PSR SDDP samples,
  UnitCommitment.jl and NREL Sienna UC cases, NREL-118 and RTS-GMLC
  ([literature benchmarks](docs/examples/sddp-literature-benchmarks.md)).
- **Continuous integration**: thousands of C++ and Python tests with
  reference results checked on every change.

Ready-to-run cases for real systems of Australia, Bolivia, Chile,
Colombia, Guatemala, Ireland, Peru, Poland and the United States, plus
interconnections and standard benchmarks, are published in the companion
repository [**gtopt-cases**](https://github.com/gtopt-community/gtopt-cases)
(each case README gives the exact `gtopt` command; from a checkout,
`eval "$(bash tools/get_cases.sh)"` fetches the pinned revision). See also
[Comparison with other tools](docs/tools/comparison.md).

## Tools and interfaces

| | What it is | Docs |
|---|---|---|
| **Python tools** | Converters (`plp2gtopt`, `plexos2gtopt`, `psse2gtopt`, `sddp2gtopt`, `pp2gtopt`, `igtopt`), diagrams, marginal units and emissions, `run_gtopt` and checkers | [Scripts Guide](docs/scripts-guide.md) |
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
  and benchmark cases.
- [Distribution Expansion](docs/methods/distribution-expansion.md):
  LinDistFlow feeders and an OpenDSS AC check.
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
repository" button on GitHub). BibTeX, the papers behind each method,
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
grateful to their authors and communities — in particular:

- **Solvers**: [HiGHS](https://github.com/ERGO-Code/HiGHS),
  [COIN-OR CLP/CBC](https://github.com/coin-or),
  [SCIP](https://github.com/scipopt/scip) and
  [NVIDIA cuOpt](https://github.com/NVIDIA/cuopt).
- **C++ libraries**: [Apache Arrow / Parquet](https://github.com/apache/arrow),
  [Boost](https://github.com/boostorg/boost),
  [DAW JSON Link](https://github.com/beached/daw_json_link),
  [spdlog](https://github.com/gabime/spdlog) and
  [doctest](https://github.com/doctest/doctest).
- **Python**: [NumPy](https://github.com/numpy/numpy),
  [pandas](https://github.com/pandas-dev/pandas),
  [pandapower](https://github.com/e2nIEE/pandapower) and
  [Rich](https://github.com/Textualize/rich).
- **Web**: [Next.js](https://github.com/vercel/next.js) and
  [React](https://github.com/facebook/react).
- **Models and test data**: [SDDP.jl](https://github.com/odow/SDDP.jl),
  [UnitCommitment.jl](https://github.com/ANL-CEEESA/UnitCommitment.jl),
  [MATPOWER](https://github.com/MATPOWER/matpower) and
  [NREL Sienna](https://github.com/NREL-Sienna).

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

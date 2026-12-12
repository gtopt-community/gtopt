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
open-source solver that planners, operators and researchers use to plan
and operate power systems. It builds sparse LP/MIP models of multi-stage
systems and minimizes the expected discounted cost of investment and
operation (CAPEX + OPEX) — for **expansion planning** (GTEP),
**hydrothermal scheduling** with SDDP, and **unit commitment and economic
dispatch** from a single bus to a DC OPF with losses.

**One consistent model, from minutes to decades.** The same elements and
the same formulation of the energy system — electricity, water (reservoirs,
cascades, irrigation rights), fuels and LNG, hydrogen, ammonia and heat —
are used at every time scale:

| Scale | Horizon | Resolution | Typical use |
|---|---|---|---|
| Operation | hours to days | 15-minute to hourly blocks | unit commitment, daily and weekly dispatch |
| Medium term | months to years | hourly or load-curve blocks | hydrothermal scheduling with SDDP |
| Planning | up to decades (30+ years) | representative blocks per stage | expansion of generation, transmission, storage and demand |

Only the time structure (`Stage` → `Block`) and the method change. The
scales are coupled through **SDDP cuts**: optimality cuts carry water
values from a longer study into the end-of-horizon valuation of a shorter
one, and feasibility cuts keep the handed-over policy within hard limits —
so results stay consistent across scales. Pronounced *G-top*; the binary
is `gtopt`.

<p align="center">
  <a href="docs/overview.md">
    <img src="docs/images/architecture.svg" width="860"
         alt="GTOpt architecture: JSON and Parquet cases and converters (PLP, PLEXOS, PSR SDDP, PSS/E, pandapower, PAMPL constraints, Excel) feed the C++ core, which models electricity, water, fuels and LNG, hydrogen, ammonia and heat, assembles the LP/MIP and solves it with the monolithic, SDDP or cascade method across time scales from 15 minutes to 30 years, through open-source or commercial solver plugins; results feed the terminal dashboard, browser GUI, REST API and data tools.">
  </a>
</p>

## Features

- **Plans expansion** — co-optimized investment in generation, transmission, storage and demand, multi-stage with capacity limits and derating ([Investment Master](docs/methods/expansion.md)).
- **Models networks** — single bus or DC power flow (angle or loop-flow Kirchhoff), several line-loss formulations, transmission expansion, optional switching, automatic network reduction ([network](docs/elements/network.md)).
- **Models storage and hydro** — reservoirs, cascades, pumped hydro, batteries, **water values** and the **opportunity cost of stored energy** per block, irrigation rights ([storage and water values](docs/storage-and-water-values.md)).
- **Plans LNG, gas and other carriers** — LNG terminals with cargo contracts, gas networks with line pack and compressors, gas-fired units; hydrogen, ammonia, thermal storage and commodity chains, in the same LP as the power system ([gas networks](docs/gas-network.md), [carriers](docs/elements/carriers.md)).
- **Prices emissions** — CO₂-eq and pollutants per unit or fuel, prices and caps by zone (the cap's dual is the endogenous price), allowance banking, **marginal emission factors per bus and hour** ([Emissions](docs/emissions.md)).
- **Commits units** — three-bin MIP with start-up tiers, ramps, min up/down times, piecewise heat rates; zonal reserves and minimum inertia co-optimized with energy ([Unit commitment](docs/unit-commitment.md)).
- **Represents time** — chronological blocks, representative days, typical weeks on Chebyshev nodes with selectable storage integration ([typical-week sampling](docs/methods/typical-week-sampling.md)).
- **Constrains demand without code** — PAMPL, an AMPL-like language, adds user constraints and parameters from a text file — e.g. the Chilean irrigation agreements ([User Constraints](docs/user-constraints.md)).
- **Solves at national scale** — the full Chilean SEN is solved routinely; stochastic hydro, solar, wind and demand ride on scenarios and backward-pass apertures (multi-cut and experimental Markov-chain variants), and SDDP/cascade decomposition, parallel per-scenario LPs and network reduction keep large cases tractable ([SDDP](docs/methods/sddp.md), [Cascade](docs/methods/cascade.md)).
- **Validates the dispatch** — AC power-flow check of the LP dispatch, whole-system over mixed DC + LinDistFlow networks ([AC OPF](docs/methods/ac-opf.md)).
- **Plugs in solvers** — HiGHS, CPLEX, Gurobi, MindOpt, SCIP, CBC/CLP and cuOpt, loaded at run time ([Solvers](#solvers)).
- **Open, inspectable, auditable** — every LP writable with readable names, the full formulation published ([formulation](docs/formulation/mathematical-formulation.md)), LP fingerprints, CSV-cut policies that survive stops, resumes and solver changes ([LP fingerprint](docs/lp-fingerprint.md)).
- **Open data end to end** — JSON cases, Parquet/CSV results (pandas, DuckDB, Spark, Power BI), converters from PLP, PLEXOS, PSR SDDP, PSS/E, pandapower, Sienna, RTS-GMLC and Excel ([Scripts Guide](docs/scripts-guide.md)); **closed by default**: plugins, Python code and helpers load only from GTOpt's own install unless you opt in ([security](docs/security.md)).

The browser GUI ([interfaces](docs/interfaces.md)) builds and edits a case,
shows its network and runs it — the IEEE 9-bus case:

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

The script installs GTOpt in `/usr/local` (it asks for `sudo`; prebuilt
release on Ubuntu LTS x86_64, source build elsewhere), builds the
commercial solvers it finds and, with an NVIDIA GPU, installs cuOpt:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --prefix "$HOME/.local" --python   # home install + Python tools
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --solvers highs,cbc,scip           # choose solver plugins
```
`install.sh --help` lists all options; manual builds and other platforms:
**[Building Guide](BUILDING.md)**.

### Solvers

GTOpt needs at least one LP/MIP solver. Solvers are plugins
(`libgtopt_solver_*.so`), chosen at run time with `--solver` (`gtopt
--solvers` lists them).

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
MindOpt, CBC and CLP. Per-solver status and limitations: [Supported Solvers](docs/solvers.md).

## AI working environment (Claude Code and other agents)

`install.sh --ai` sets up GTOpt together with an AI working environment:
the Python tools, the GUI, example cases and a workspace
(`~/gtopt-workspace`) with the gtopt assistant package for Claude Code,
Codex, Cursor and other agents. It asks before every step; profiles run
from `minimal` to `dev`; `--mcp` registers the read-only gtopt MCP
server. See [`ai/`](ai/README.md).

```bash
# Linux or WSL (Ubuntu); on Windows, install-wsl.ps1 enables WSL2 and runs the same
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --ai
```

## Quick start

```bash
git clone https://github.com/gtopt-community/gtopt.git
cd gtopt/cases/c0
gtopt system_c0.json --set output_directory=/tmp/c0-out
```

`cases/c0` is a single-bus system with one generator and one demand and
capacity expansion over 5 stages. Results are written to `/tmp/c0-out`;
status `0` in `solution.csv` means the optimum was found. More options
(output directory, single-bus mode, `--solver`) are in the **[Usage Guide](docs/usage.md)**.

Next: the **[first-solve walkthrough](docs/planning-guide.md#quickstart-your-first-solve)**
and a battery-arbitrage example with the **opportunity cost of stored
energy** ([storage and water values](docs/storage-and-water-values.md)).

## How GTOpt compares

GTOpt works alongside the models used in the region and reads their
inputs: PLP (CEN, Latin-American hydrothermal standard), PLEXOS (Energy
Exemplar) and PSR SDDP, with pandapower, PyPSA and GenX as open references —
compared element by element in **[Comparison with other tools](docs/tools/comparison.md)**.

## Real systems

Ready-to-run real systems: a mixed transmission + distribution system
rebuilt from public data (Aysén, Chile — 33/23 kV DC backbone, 12
LinDistFlow feeders, 2,891 buses) and a distribution-expansion MIP on a
Santiago área-típica feeder ([distribution expansion](docs/methods/distribution-expansion.md));
six countries incl. interregional transmission planning in
[gtopt-cases](https://github.com/gtopt-community/gtopt-cases); RMS/transient
stability in [gtopt-dynamics](https://github.com/gtopt-community/gtopt-dynamics),
validated against official CEN studies and multi-platform references.

## Roadmap: bid-based markets

GTOpt is being extended toward **offer-based electricity markets**, in
line with the transition of the Chilean power system from audited-cost
dispatch to a market with bids: one consistent dispatch chain — from
medium-term water values to day-ahead and intraday scheduling — clearing
**offers instead of audited costs**, with co-optimized energy and
ancillary services, nodal prices and market layers for capacity,
long-term energy (reservoirs, LNG take-or-pay) and **financial
transmission rights**; plus a market simulator to test designs on the
full system before they are applied. Feedback is welcome in
[Discussions](https://github.com/gtopt-community/gtopt/discussions).

## Validation

- **Chilean national system (SEN)**: full-scale SDDP and cascade-SDDP
  plans built from PLP data, compared element by element against PLP's
  generated LPs ([PLP vs GTOpt](docs/lp-comparison.md)); daily and weekly
  operation from the PLEXOS input bundles the operator (CEN) publishes.
- **Aysén medium-size system (SEA)**: hybrid transmission + distribution
  case rebuilt from public data (DC backbone, 12 LinDistFlow feeders,
  2,891 buses), checked against published energy, peak, mix and losses.
- **External references**: IEEE 4/9/14/30/57/118-bus and RTS-24, MATPOWER
  `case3375wp`, pandapower DC OPF, SDDP.jl benchmarks, PSR SDDP samples,
  UnitCommitment.jl and NREL Sienna UC cases, NREL-118 and RTS-GMLC
  ([literature benchmarks](docs/examples/sddp-literature-benchmarks.md)),
  under thousands of C++ and Python tests with reference results checked
  on every change.

Ready-to-run cases for real systems of Australia, Bolivia, Chile,
Colombia, Guatemala, Ireland, Peru, Poland and the United States are in
the companion repository [**gtopt-cases**](https://github.com/gtopt-community/gtopt-cases)
(each case README gives the exact `gtopt` command).

## Tools and interfaces

| | What it is | Docs |
|---|---|---|
| **Python tools** | Converters (`plp2gtopt`, `plexos2gtopt`, `psse2gtopt`, `sddp2gtopt`, `pp2gtopt`, `igtopt`), diagrams, marginal units and emissions, `run_gtopt` and checkers | [Scripts Guide](docs/scripts-guide.md) |
| **GUI** | Browser interface to build, solve and inspect cases (`gtopt_gui`) | [GUI and web service](docs/interfaces.md) |
| **Web service** | REST API to submit cases and fetch results (`gtopt_websrv`) | [GUI and web service](docs/interfaces.md) |
| **C++ library** | The solver as a library, plus the Apache-2.0 Extension SDK for solver plugins | [API reference](https://gtopt-community.github.io/gtopt/) |

## Documentation

All documentation is indexed in **[docs/README.md](docs/README.md)** —
start from [What's New](docs/whats-new.md), the [Overview](docs/overview.md),
the [Planning Guide](docs/planning-guide.md) (time structure, elements,
JSON format, worked examples), the [Mathematical Formulation](docs/formulation/mathematical-formulation.md),
the [SDDP](docs/methods/sddp.md) and [Cascade](docs/methods/cascade.md)
methods, the [Gas Network Guide](docs/gas-network.md), [Distribution
Expansion](docs/methods/distribution-expansion.md) and the [White paper](docs/white_paper/main.pdf)
(reference paper: formulation, methods, multi-scale coupling,
architecture, validation).

## Citing GTOpt

If you use GTOpt in your work, please cite:

M. Matus, M. del P. Buitrago, C. García, E. Sierra, C. López, M. Falcone
and G. Bustos, "GTOpt: Open-Source Energy-System Optimization, Consistent
from Minutes to Decades," *engrXiv* preprint, 2026.
DOI: [10.31224/8872](https://doi.org/10.31224/8872)

[`CITATION.cff`](CITATION.cff) has the same reference (the "Cite this
repository" button); BibTeX and the papers behind each method are in
[`PUBLICATIONS.md`](PUBLICATIONS.md).

## Who uses GTOpt

Companies, system operators, universities and researchers using GTOpt
are listed in [`USERS.md`](USERS.md) — fill in the [registration form](https://github.com/gtopt-community/gtopt/issues/new?template=add_user.yml)
and we add you.

## Contributing

Contributions are welcome: see [`CONTRIBUTING.md`](CONTRIBUTING.md). Pull
requests need a one-time [Contributor License Agreement](CLA.md), which the
CLA bot requests on your first PR. Questions go to
[Discussions](https://github.com/gtopt-community/gtopt/discussions);
security issues to [`SECURITY.md`](SECURITY.md). Thanks are due to the
people and organizations in [`FRIENDS.md`](FRIENDS.md); support and
consulting providers are in [`PROVIDERS.md`](PROVIDERS.md).

## Acknowledgements

GTOpt is built on many open-source projects, and we are grateful to
their authors and communities — in particular:

- **Solvers**: [HiGHS](https://github.com/ERGO-Code/HiGHS), [COIN-OR CLP/CBC](https://github.com/coin-or), [SCIP](https://github.com/scipopt/scip), [NVIDIA cuOpt](https://github.com/NVIDIA/cuopt).
- **C++ libraries**: [Apache Arrow / Parquet](https://github.com/apache/arrow), [Boost](https://github.com/boostorg/boost), [DAW JSON Link](https://github.com/beached/daw_json_link), [spdlog](https://github.com/gabime/spdlog), [doctest](https://github.com/doctest/doctest).
- **Python**: [NumPy](https://github.com/numpy/numpy), [pandas](https://github.com/pandas-dev/pandas), [pandapower](https://github.com/e2nIEE/pandapower), [Rich](https://github.com/Textualize/rich).
- **Web**: [Next.js](https://github.com/vercel/next.js), [React](https://github.com/facebook/react).
- **Models and test data**: [SDDP.jl](https://github.com/odow/SDDP.jl), [UnitCommitment.jl](https://github.com/ANL-CEEESA/UnitCommitment.jl), [MATPOWER](https://github.com/MATPOWER/matpower), [NREL Sienna](https://github.com/NREL-Sienna).

All of them are used under their own licences, compatible with GTOpt's;
the full list with versions and compatibility analysis is in
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## License

The GTOpt core is **dual-licensed**: AGPL-3.0-or-later with the
[solver plugin exception](LICENSE-EXCEPTION.md), or a
[commercial license](LICENSE-COMMERCIAL.md). The Extension SDK (the
solver-plugin interface headers) is Apache-2.0. See [`LICENSING.md`](LICENSING.md),
[`TRADEMARKS.md`](TRADEMARKS.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

Copyright (c) 2024-2026 Marcelo Matus and [contributors](AUTHORS).

## Support and services

Maintenance and development of GTOpt (support contracts, custom
features, training, PLP / PLEXOS → GTOpt migration) and energy studies
are available from **Black Bear Engineering SpA** (<contacto@blackbeareng.cl>);
see [`PROVIDERS.md`](PROVIDERS.md).

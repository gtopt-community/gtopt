# GTOpt Python Scripts

The `scripts/` directory contains Python command-line utilities for
preparing, converting, visualizing, and post-processing data for use with GTOpt.

> **Detailed documentation** for each script is available in the
> [`docs/scripts/`](scripts/) directory. This page provides a summary
> with links to the full documentation.

## Table of Contents

- [Installation](#installation)
- [Public tools at a glance](#public-tools-at-a-glance)
- [Supported source versions](#supported-source-versions)
- **Data Preparation & Conversion**
  - [gtopt_diagram](#gtopt_diagram) · [full docs](scripts/gtopt_diagram.md)
  - [plp2gtopt](#plp2gtopt) · [full docs](scripts/plp2gtopt.md)
  - [gtopt-fetch](#gtopt-fetch) · [cen2gtopt](scripts/cen2gtopt.md) — CEN
    operation data · [cen_demanda](#cen_demanda)
  - [plexos2gtopt](scripts/plexos2gtopt.md) — PLEXOS XML / CEN PCP bundles,
    typical weeks / days
  - [sddp2gtopt](#sddp2gtopt) · [full docs](scripts/sddp2gtopt.md)
  - [gtopt2plp](scripts/gtopt2plp.md) / [gtopt2sddp](scripts/gtopt2sddp.md) /
    [gtopt2plexos](scripts/gtopt2plexos.md) — export a gtopt case to PLP /
    PSR SDDP `.dat` files / a PLEXOS dataset (+ PLEXOS solution tables)
  - [psse2gtopt](#psse2gtopt) · [full docs](scripts/psse2gtopt.md)
  - [pf2gtopt](#pf2gtopt) · [full docs](scripts/pf2gtopt.md)
  - [opendss2gtopt / gtopt2opendss](#opendss2gtopt) · [full docs](scripts/opendss2gtopt.md)
  - [gtopt2pf](scripts/gtopt2pf.md) — export the network (+ one solved block)
    to DIgSILENT PowerFactory (DGS)
  - [pp2gtopt](#pp2gtopt) · [full docs](scripts/pp2gtopt.md)
  - [nrel2gtopt](#nrel2gtopt) · [full docs](scripts/nrel2gtopt.md)
  - [cucdata2gtopt](#cucdata2gtopt) · [full docs](scripts/cucdata2gtopt.md)
  - [sienna2gtopt](#sienna2gtopt) · [full docs](scripts/sienna2gtopt.md)
  - [gasnet2gtopt](scripts/gasnet2gtopt.md) — gas networks with native gas elements
  - [leap2gtopt](scripts/leap2gtopt.md) — LEAP energy-model exports →
    multi-carrier long-term energy balance
  - [ose2gtopt](scripts/ose2gtopt.md) — CNE OSE2000 hydrothermal databases
    (node-price process) → monthly SDDP case
  - [almeida2gtopt](scripts/almeida2gtopt.md) — Brazilian hydro test systems
    (IEEE DataPort 8pp1-dq41) → monthly stochastic hydrothermal SDDP case
  - [dlr2gtopt](scripts/dlr2gtopt.md) — dynamic line rating inputs (critical spans)
  - [gtopt_node_price](scripts/gtopt_node_price.md) — expected nodal marginal
    costs (and node prices) from a solved case
  - [osemosys2gtopt](scripts/osemosys2gtopt.md) — OSeMOSYS (GNU MathProg
    data) models → multi-carrier case
  - [ameba2gtopt](scripts/ameba2gtopt.md) — AMEBA (SPEC) expansion cases
    → gtopt expansion case, plus a comparison with AMEBA's results
  - [gtopt-wildfire](methods/wildfire-span-risk.md) — per-span wildfire
    risk (CONAF map x live fire weather) → PSPS `status_cost`
  - [infotec2gtopt](scripts/infotec2gtopt.md) — SEN AC network from CEN
    Infotécnica, per-block AC power flow checks
  - [tcheby2gtopt](scripts/tcheby2gtopt.md) — Chebyshev point-stage test cases
  - [rtsgmlc2gtopt](scripts/rtsgmlc2gtopt.md) — RTS-GMLC emission /
    reserve benchmark
  - [mpdist2gtopt](scripts/mpdist2gtopt.md) — MATPOWER distribution
    reconfiguration benchmarks (LinDistFlow MIP, exact AC score)
  - [pwxlsx2gtopt](scripts/pwxlsx2gtopt.md) — PowerWorld record-dump
    workbooks (Iberian 217-bus), power-flow check and gtopt-dynamics inputs
  - [ercsv2gtopt](scripts/ercsv2gtopt.md) — semicolon-CSV energy and
    reserve day-ahead dispatch datasets (3-bus, IEEE-300-derived)
  - [gilda2gtopt](scripts/gilda2gtopt.md) — gilda-opts home-energy (HEMS)
    cases: demand, grid buy/sell, PV, home battery
  - [pbcep2gtopt](scripts/pbcep2gtopt.md) — Power-Based Generation
    Expansion Planning workbooks (modified IEEE 118-bus, Dutch 2040)
  - [sc3002gtopt](scripts/sc3002gtopt.md) — 300-bus security-constrained
    energy + reserve pricing dataset (IEEE DataPort `10.21227/fcqy-6y53`)
  - [ccucpdf2gtopt](scripts/ccucpdf2gtopt.md) — CCUC PDF system-data
    tables (IEEE 118-bus and RTS 24-bus, `10.21227/1pp0-9032`)
  - [dcfreq2gtopt](scripts/dcfreq2gtopt.md) — islanded AI data-center
    microgrid frequency reserve (Abilene / Calgary, `10.21227/sfpe-q376`)
  - [pdftables2gtopt](scripts/pdftables2gtopt.md) — LNG tube-trailer
    power-gas restoration case from its PDF tables (`10.21227/zda8-j670`)
  - [gridrecon2gtopt](scripts/gridrecon2gtopt.md) — distribution
    networks reconstructed from public data (SEC transformers, sales, OSM)
  - [re2gtopt](scripts/re2gtopt.md) — wind / PV profiles on the DLR
    typical year
  - [gtopt_weather](scripts/gtopt_weather.md) — consistent weather
    scenarios for transmission and distribution studies
  - [gtopt2pp](#gtopt2pp) — convert gtopt JSON back to pandapower
  - [igtopt](#igtopt) · [full docs](scripts/igtopt.md) · [Excel
    template](templates/gtopt_template.xlsx) · `igtopt --make-template`
    regenerates the template
  - [cvs2parquet](#cvs2parquet) · [full docs](scripts/cvs2parquet.md)
  - [ts2gtopt](#ts2gtopt) · [full docs](scripts/ts2gtopt.md)
  - [gtopt_compare](scripts/gtopt_compare.md)
  - [gtopt_compare_runs](scripts/gtopt_compare_runs.md) — compare two gtopt
    output directories (or a PLP / SDDP / PLEXOS solution imported with
    `--results`)
- **Analysis & Post-processing**
  - [gtopt_usage](scripts/gtopt_usage.md) — operating hours, starts,
    cycles and maintenance accounting of runs
  - [gtopt_cost_recovery](scripts/gtopt_cost_recovery.md) /
    [gtopt_private_eval](scripts/gtopt_private_eval.md) — cost recovery and
    private-investor evaluation of expansion plans
  - [gtopt_unit_study](scripts/gtopt_unit_study.md) — market statistics
    of one added unit
  - [gtopt-marginal-units](scripts/gtopt_marginal_units.md) /
    [gtopt_emission_dual](scripts/gtopt_emission_dual.md) — marginal
    emissions and the carbon value of storage
  - [gtopt_sced](scripts/gtopt_sced.md) /
    [gtopt_opsim](scripts/gtopt_opsim.md) — sub-hourly re-dispatch and the
    operation simulator
  - [gtopt-daily](scripts/gtopt_daily.md) — one short / medium-term case
    per day from CEN programming inputs
  - [gtopt-cuts](scripts/gtopt_cuts.md) — inspect, verify, certify and
    transform Benders cut files
- **Running & Monitoring**
  - [run_gtopt](#run_gtopt) — smart solver wrapper with pre/post-flight checks
  - [gtopt_monitor](#gtopt_monitor) — live solver convergence dashboard
- **Validation & Diagnostics**
  - [gtopt_check_json](#gtopt_check_json) — validate JSON planning files
  - [gtopt_check_lp](#gtopt_check_lp) — diagnose infeasible LP files
  - [gtopt_lp_parity](scripts/gtopt_lp_parity.md) — class-by-class parity
    report of a PLP phase LP and a gtopt phase LP
  - gtopt_check_topology — network islands per stage, KVL loops, bridges · [full
    docs](scripts/gtopt_check_topology.md)
  - gtopt_check_system — buses, lines, units and batteries vs CEN
    Infotécnica and independent sources · [full
    docs](scripts/gtopt_check_system.md)
  - [gtopt_check_output](#gtopt_check_output) — analyze solver output
  - [gtopt_check_solvers](#gtopt_check_solvers) — discover and validate LP
    solver plugins
  - [gtopt_compress_lp](#gtopt_compress_lp) — compress LP debug files
  - [gtopt_check_fingerprint](#gtopt_check_fingerprint) — LP structural
    fingerprint verification · [full docs](lp-fingerprint.md)
  - [gtopt_check_pampl](#gtopt_check_pampl) — validate PAMPL expression syntax
    and LP resolution
  - [gtopt_check_cases](#gtopt_check_cases) — check a case collection
    (`gtopt-cases`) against its catalog
  - [plp_compress_case](#plp_compress_case) /
    [plexos_compress_case](#plexos_compress_case) — compress PLP case
    files / PLEXOS bundles
- **Utilities**
  - [gtopt_config](#gtopt_config) — unified configuration for all tools
  - [gtopt_expand](#gtopt_expand) · [gtopt-net](#gtopt-net) ·
    [gtopt_results_summary](#gtopt_results_summary) ·
    [gtopt_timeseries_export](#gtopt_timeseries_export) ·
    [gtopt_pricing_uplift](#gtopt_pricing_uplift) ·
    [gtopt-wildfire](#gtopt-wildfire) ·
    [gtopt-sealed-install](#gtopt-sealed-install-and-gtopt-verify-install) ·
    [gtopt_energy_balance](#gtopt_energy_balance) ·
    [gtopt_lng_econ](#gtopt_lng_econ) ·
    [cen_controles](#cen_controles) ·
    [gtopt-seal / gtopt-rm-mapping](#gtopt-seal-and-gtopt-rm-mapping) ·
    [gtopt-mcp](mcp.md)
  - [gtopt_field_extractor](#gtopt_field_extractor) (developer tool, `python -m`)
- [Tool Comparison (gtopt vs PLP vs pandapower)](tools/comparison.md)
- [Using with gtopt\_guisrv and gtopt\_websrv](#using-with-gtopt_guisrv-and-gtopt_websrv)

---

## Installation

Install all tools with a single `pip` command from the repository root:

```bash
pip install ./scripts
```

This registers every **public** command-line tool on your `PATH` — the
authoritative list is `[project.scripts]` in `scripts/pyproject.toml`,
summarised in [Public tools at a glance](#public-tools-at-a-glance).
Every one of them is exercised by `scripts/tests/test_public_cli.py`
(`--help` plus an end-to-end run on a tiny case).  An editable install is
useful during
development:

```bash
pip install -e "./scripts[dev]"
```

### Bundled data files

Several tools read non-Python data files at runtime.  They ship inside
the Python packages (declared in `[tool.setuptools.package-data]` of
`scripts/pyproject.toml`), so a regular `pip install ./scripts` and an
editable install see exactly the same files:

| File | Used by |
|------|---------|
| `plexos2gtopt/data/cen_pcp_hard_ucs.txt` | PLEXOS-HARD user-constraint list (`plexos2gtopt`, `python -m plexos2gtopt.uc_audit`) |
| `gtopt_shared/data/emissions/cen_chile.json` | default `--emissions-file` of `plexos2gtopt` |
| `gtopt_shared/data/ipcc_emission_factors.json` | IPCC-2006 emission defaults |
| `gtopt_shared/data/cogen/cen_chile_cogen.csv` | CEN cogen list (`plexos2gtopt`, `plp2gtopt`, `gtopt_marginal_units`) |
| `{plexos2gtopt,plp2gtopt}/solvers/*.prm`, `*.opts` | solver parameter files copied into each converted case |
| `gtopt_expand/templates/*` | PAMPL/TSON templates, RoR and pmin-as-flowright whitelists |

A missing data file is a hard error (`MissingDataFileError`, a
`FileNotFoundError`) — the tools never silently fall back to a default
that changes the model.  Wheels built before 2026-11 lacked most of
these files: `plexos2gtopt` then demoted ~100 CEN user constraints from
hard to soft, used the bare IPCC emission factors, tagged no cogen
units and wrote no `solvers/` directory.  Reinstall with:

```bash
pip install --force-reinstall --no-deps ./scripts   # regular install
# or, for development:
pip install -e "./scripts[dev]"
```

`pytest -m wheel gtopt_shared/tests/test_wheel_package_data.py` builds a
wheel, installs it into a throwaway venv and checks every bundled file
(see `gtopt_shared.resources.REQUIRED_DATA_FILES`).  New runtime data
files go under `<package>/data/`, `solvers/` or `templates/`, must be
added to the package-data globs and to `REQUIRED_DATA_FILES`, and should
be located via `gtopt_shared.resources.package_data_file()`.

Optional extras unlock additional output formats:

```bash
pip install -e "./scripts[dev,diagram]"
# adds: graphviz, pyvis, cairosvg
```

### Public tools at a glance

One line per console script installed by `pip install ./scripts`:

| Command | Purpose | Docs |
|---------|---------|------|
| `plp2gtopt` | PLP (`plp*.dat`) case → gtopt JSON + Parquet | [plp2gtopt](scripts/plp2gtopt.md) |
| `plexos2gtopt` | PLEXOS XML / CEN PCP bundle → gtopt JSON | [plexos2gtopt](scripts/plexos2gtopt.md) |
| `plexos2gtopt-line-lifts` | Rank binding lines of a solved PLEXOS-derived case to choose `--lift-line-caps` | [plexos2gtopt](scripts/plexos2gtopt.md) |
| `sddp2gtopt` | PSR SDDP/NCP case → gtopt JSON | [sddp2gtopt](scripts/sddp2gtopt.md) |
| `gtopt2plp` | gtopt JSON → PLP `plp*.dat` case (read back by `plp2gtopt`) | [gtopt2plp](scripts/gtopt2plp.md) |
| `gtopt2sddp` | gtopt JSON → PSR SDDP `.dat` block study (read back by `sddp2gtopt`) | [gtopt2sddp](scripts/gtopt2sddp.md) |
| `gtopt2plexos` | gtopt JSON → PLEXOS MasterDataSet XML + Data Files (read back by `plexos2gtopt`); gtopt results → PLEXOS solution tables | [gtopt2plexos](scripts/gtopt2plexos.md) |
| `psse2gtopt` | PSS®E RAW → gtopt DC OPF case | [psse2gtopt](scripts/psse2gtopt.md) |
| `pf2gtopt` | DIgSILENT PowerFactory DGS export → gtopt case + dynamic side-car | [pf2gtopt](scripts/pf2gtopt.md) |
| `opendss2gtopt` | OpenDSS `.dss` distribution circuit → gtopt (DC or LinDistFlow) case | [opendss2gtopt](scripts/opendss2gtopt.md) |
| `gtopt2opendss` | gtopt case (+ solved dispatch) → OpenDSS script for AC validation | [opendss2gtopt](scripts/opendss2gtopt.md) |
| `gtopt2pf` | gtopt case (+ one solved block) → DIgSILENT PowerFactory DGS file (terminals, lines, transformers, generators, loads) | [gtopt2pf](scripts/gtopt2pf.md) |
| `gasnet2gtopt` | `*.gasnet.json` gas network + power system → gtopt JSON with native gas elements | [gasnet2gtopt](scripts/gasnet2gtopt.md) |
| `leap2gtopt` | LEAP (SEI) Excel/CSV exports → multi-carrier final-energy case (electricity level 1, gas, H2) + balance report | [leap2gtopt](scripts/leap2gtopt.md) |
| `gtopt_node_price` | solved case → expected nodal marginal cost per bus/stage/block (mean, std, energy); basic energy price, peak power price, market band | [gtopt_node_price](scripts/gtopt_node_price.md) |
| `almeida2gtopt` | Brazilian hydro test systems of IEEE DataPort 8pp1-dq41 (SSE2, SSP4, SUL7, SSE15, SSE23; Cicconet & Almeida 2019) → monthly 12-stage stochastic hydrothermal case (one scene per historical year, SDDP apertures, head-dependent production) | [almeida2gtopt](scripts/almeida2gtopt.md) |
| `ose2gtopt` | CNE OSE2000 database (node-price process, `Dat/` CSV tables) → monthly multi-bus hydrothermal SDDP case + published marginal costs as Parquet | [ose2gtopt](scripts/ose2gtopt.md) |
| `pp2gtopt` | pandapower network → gtopt JSON | [pp2gtopt](scripts/pp2gtopt.md) |
| `gtopt2pp` | gtopt JSON → pandapower network | [gtopt2pp](#gtopt2pp) |
| `nrel2gtopt` | NREL test systems (`--case`, default `nrel118`) → multi-stage gtopt case (`nrel118_to_gtopt` is a deprecated alias) | [nrel2gtopt](scripts/nrel2gtopt.md) |
| `sienna2gtopt` | Sienna (PowerSimulations.jl) reference systems → gtopt JSON (`sienna_to_gtopt` is a deprecated alias) | [sienna2gtopt](scripts/sienna2gtopt.md) |
| `cucdata2gtopt` | Clustered-UC benchmark (Morales-España & Tejada-Arango 2019, IEEE 39/118-bus) → gtopt IUC case | [cucdata2gtopt](scripts/cucdata2gtopt.md) |
| `osemosys2gtopt` | OSeMOSYS GNU MathProg data file (e.g. UTOPIA) → gtopt multi-carrier expansion case (`CommodityNode` / `CarrierProcess`); `compare` checks a run against the OSeMOSYS result tables | [osemosys2gtopt](scripts/osemosys2gtopt.md) |
| `ameba2gtopt` | AMEBA (SPEC) generation and transmission expansion package (element CSVs, series, `Time_config`) → gtopt expansion case; `compare` sets a run against AMEBA's investment, generation and price outputs | [ameba2gtopt](scripts/ameba2gtopt.md) |
| `dlr2gtopt` | Towers + weather → IEEE 738 span ratings → critical spans (Matus et al. 2012) → `Line.dlr` input | [dlr2gtopt](scripts/dlr2gtopt.md) |
| `infotec2gtopt` | CEN Infotécnica API → SEN AC network (R/X/B, taps, shunts, Q limits) + per-block operating points of a gtopt dispatch → pandapower AC power flow | [infotec2gtopt](scripts/infotec2gtopt.md) |
| `tcheby2gtopt` | tcheby SQLite test systems → gtopt JSON (hourly block and Chebyshev point-stage cases) | [tcheby2gtopt](scripts/tcheby2gtopt.md) |
| `rtsgmlc2gtopt` | RTS-GMLC test system → single-day gtopt dispatch case with emissions, reserves and inertia (`rts_gmlc_to_gtopt` is a deprecated alias) | [rtsgmlc2gtopt](scripts/rtsgmlc2gtopt.md) |
| `mpdist2gtopt` | MATPOWER distribution reconfiguration benchmarks (`case33bw`, `case69`, `case136ma`) → gtopt LinDistFlow MIP, solved and scored with an exact AC flow | [mpdist2gtopt](scripts/mpdist2gtopt.md) |
| `pwxlsx2gtopt` | PowerWorld record-dump xlsx (+ Pout report, + GAMS data blocks) → gtopt DC-OPF / power-flow check case and gtopt-dynamics GENCLS inputs | [pwxlsx2gtopt](scripts/pwxlsx2gtopt.md) |
| `gilda2gtopt` | gilda-opts home-energy (HEMS) case JSON → gtopt single-stage dispatch (demand, grid buy/sell, PV, home battery); objective parity with gilda-opts | [gilda2gtopt](scripts/gilda2gtopt.md) |
| `ercsv2gtopt` | Semicolon-CSV energy + reserve dispatch tables → gtopt day-ahead DC-OPF with up/down reserves, plus an independent reference LP | [ercsv2gtopt](scripts/ercsv2gtopt.md) |
| `pbcep2gtopt` | Power-Based GEP workbooks (IEEE DataPort `10.21227/rekw-2362`) → gtopt multi-scenario generation/storage expansion + UC + reserve + CO2 case | [pbcep2gtopt](scripts/pbcep2gtopt.md) |
| `sc3002gtopt` | 300-bus energy + reserve pricing workbook + MATPOWER `case300` → gtopt DC-OPF with N-1 generator reserve and optional LODF contingency screening, plus published-price reference CSV | [sc3002gtopt](scripts/sc3002gtopt.md) |
| `ccucpdf2gtopt` | CCUC PDF system-data tables (`pdftotext -layout`) → gtopt 24-h UC + N-1 reserve + PWL line-loss case (IEEE 118-bus, RTS 24-bus) | [ccucpdf2gtopt](scripts/ccucpdf2gtopt.md) |
| `dcfreq2gtopt` | Islanded AI data-center microgrid archive (ERA5 + measured 8-GPU telemetry) → gtopt 6-bus frequency-constrained UC + N-1 energy + swing-FFR + inertia + native BESS deliverability case | [dcfreq2gtopt](scripts/dcfreq2gtopt.md) |
| `gtopt-wildfire` | Per-span, date- and weather-dependent wildfire risk (CONAF structural map × DMC / GWIS / Open-Meteo FWI fire danger) → `LineCommitment.status_cost` (PSPS) | [wildfire-span-risk](methods/wildfire-span-risk.md), [options](#gtopt-wildfire) |
| `re2gtopt` | Wind / PV plant profiles (`GeneratorProfile`) on the hours of the `dlr2gtopt` typical year | [re2gtopt](scripts/re2gtopt.md) |
| `gtopt_weather` | Consistent weather scenarios (ERA5 bias-corrected onto Explorador Solar) → block schedules for transmission and distribution studies | [gtopt_weather](scripts/gtopt_weather.md) |
| `opendss2gtopt-vad-cascade`, `opendss2gtopt-vad-days`, `opendss2gtopt-vad-decomp`, `opendss2gtopt-vad-stochastic`, `opendss2gtopt-atd`, `opendss2gtopt-bench-itdep`, `opendss2gtopt-bench-tsodso` | Distribution-study drivers and T&D literature benchmarks built on `opendss2gtopt` | [opendss2gtopt](scripts/opendss2gtopt.md#study-drivers) |
| `igtopt` | Excel workbook → gtopt JSON (and `--make-template`) | [igtopt](scripts/igtopt.md) |
| `cvs2parquet` | CSV → Parquet converter for gtopt input tables | [cvs2parquet](scripts/cvs2parquet.md) |
| `gridrecon2gtopt` | Distribution network of a real system reconstructed from public data (SEC transformers, sales, OpenStreetMap roads): mixed DC / LinDistFlow, all-LinDistFlow or DC-equivalent case | [gridrecon2gtopt](scripts/gridrecon2gtopt.md) |
| `ts2gtopt` | Project time series onto a gtopt block horizon | [ts2gtopt](scripts/ts2gtopt.md) |
| `gtopt_expand` | Expansion transforms: LNG terminal, ROR promotion, pumped storage, irrigation agreements | [gtopt_expand](#gtopt_expand), [irrigation](irrigation-agreements.md) |
| `gtopt-net` | Network reduction (reduce / project results / cascade run / LinDistFlow leaf elimination / exact DC-transport reduction) and hydro-network hygiene (hydro-check / hydro-reduce / hydro-recover) | [gtopt-net](#gtopt-net), [proposal](network_reduction_proposal.md), [hydro hygiene](scripts/gtopt_net_hydro.md) |
| `run_gtopt` | Smart gtopt wrapper with pre/post-flight checks | [run_gtopt](#run_gtopt) |
| `gtopt_monitor` | Live solver status dashboard (GUI or `--no-gui`) | [gtopt_monitor](#gtopt_monitor) |
| `gtopt_check_json` | Validate a gtopt planning JSON | [gtopt_check_json](#gtopt_check_json) |
| `gtopt_check_topology` | Pre-flight network topology analysis (per-stage islands, KVL loops) | [gtopt_check_topology](scripts/gtopt_check_topology.md) |
| `gtopt_check_system` (`gtopt-check-system`) | System-definition input check: line R/X/rating, unit Pmax/Pmin/production factor, batteries and unit location vs CEN Infotécnica, with a verdict per difference and correction tables | [gtopt_check_system](scripts/gtopt_check_system.md) |
| `gtopt_check_pampl` | Validate PAMPL/TAMPL user-constraint files | [gtopt_check_pampl](#gtopt_check_pampl) |
| `gtopt_check_lp` | Diagnose infeasible LP files | [gtopt_check_lp](#gtopt_check_lp) |
| `gtopt_lp_parity` | Class-by-class parity report of a PLP phase LP and a gtopt phase LP (counts, bounds, coefficient ranges, unmapped classes); `--strict` fails on integer / commitment content | [gtopt_lp_parity](scripts/gtopt_lp_parity.md) |
| `gtopt_check_output` | Analyse a gtopt output directory | [gtopt_check_output](#gtopt_check_output) |
| `gtopt_check_solvers` | Discover and validate LP solver plugins | [gtopt_check_solvers](#gtopt_check_solvers) |
| `gtopt_check_fingerprint` | Compute / verify / compare LP structural fingerprints | [lp-fingerprint](lp-fingerprint.md) |
| `gtopt_check_cases` | Check a case collection (`gtopt-cases`) against its catalog | [gtopt_check_cases](#gtopt_check_cases) |
| `gtopt_compress_lp` | Compress LP debug files | [gtopt_compress_lp](#gtopt_compress_lp) |
| `gtopt_compare` | Compare gtopt results with pandapower / PLP references | [gtopt_compare](scripts/gtopt_compare.md) |
| `gtopt_compare_runs` | Compare two gtopt output directories: objective, every stream, top differing elements, elements in one run only; exit 1 beyond tolerance | [gtopt_compare_runs](scripts/gtopt_compare_runs.md) |
| `gtopt_diagram` | Network topology and planning-structure diagrams | [gtopt_diagram](scripts/gtopt_diagram.md) |
| `gtopt_usage` | Usage accounting of runs (operating hours, starts, hours at pmin, ramp mileage, reserve MW·h, BESS cycles), maintenance-cost deltas between runs | [gtopt_usage](scripts/gtopt_usage.md) |
| `gtopt-cuts` | Inspect, verify, certify (sign), transform and convert auditable Benders cut files | [gtopt-cuts](scripts/gtopt_cuts.md) |
| `gtopt_results_summary` | Summarise a gtopt output directory | [gtopt_results_summary](#gtopt_results_summary) |
| `gtopt-mcp` | MCP server: gtopt tools (validate, run, summarize, Excel, unit economics, case diff / derive) for AI assistants | [MCP server](mcp.md) |
| `gtopt_pricing_uplift` | Make-whole and lost-opportunity uplift and price statistics of unit-commitment runs (compare `pricing_mode`s) | [Pricing modes](unit-commitment.md#111-pricing-modes) |
| `gtopt_cost_recovery` | Per-project cost recovery of expansion runs: revenue at marginal prices vs opex + annualised capex, profit, make-whole uplift, market balance | [gtopt_cost_recovery](scripts/gtopt_cost_recovery.md) |
| `gtopt_private_eval` | Private-investor (pre-tax EBIT) evaluation of the selected projects under a market model (`energy_only`, `capacity_market`, `reliability_option`, `cfd`, `cl` Chile): revenue stack, EBITDA, NPV, IRR, payback, LCOE vs the planning annuity; `capex-trajectory` and `fuel-trajectory` sub-commands | [gtopt_private_eval](scripts/gtopt_private_eval.md) |
| `gtopt_emission_dual` | Carbon value of stored water and energy: solves the case with `objective_mode = emissions` and writes `Reservoir` / `Battery` `emission_value_dual.parquet` in tCO₂-eq per stored unit (optionally next to the cost-mode dual) | [gtopt_emission_dual](scripts/gtopt_emission_dual.md) |
| `gtopt_opsim` | Operation simulator for the 1-15 min redispatch line: a closed-loop SCADA emulator (truth demand / renewables with forecast errors, unit ramps and delays, governors, frequency / ACE, AGC, trips, line trips, noisy late measurements) that drives a dispatch engine (stub or `gtopt_sced`) under a deadline; Parquet logs, CPS1 / BAAL / cost / ramp / latency metrics | [gtopt_opsim](scripts/gtopt_opsim.md) |
| `gtopt_sced` | Sub-hourly (1-60 min) rolling look-ahead SCED around a solved case, and 1-min optimal AGC | [gtopt_sced](scripts/gtopt_sced.md) |
| `gtopt_unit_study` | Add one unit to a solved base, re-solve SDDP and report its market statistics (revenue, capture price, NPV / IRR, system impact) | [gtopt_unit_study](scripts/gtopt_unit_study.md) |
| `gtopt-daily` | One consistent short / medium-term case per day from the CEN programming inputs (hourly UC week + monthly medium term) | [gtopt-daily](scripts/gtopt_daily.md) |
| `gtopt_timeseries_export` | Export gtopt results to one Excel workbook (Overview + one sheet per output table) | [gtopt_timeseries_export](#gtopt_timeseries_export) |
| `gtopt2pbi` | Reshape gtopt Parquet outputs for Power BI | — |
| `gtopt-marginal-units` | Marginal-unit / marginal-emission identification from gtopt results (negative LMPs kept by default, `--clamp-negative-lmp`); `storage-impact` and `bess-screen` sub-commands | [gtopt-marginal-units](scripts/gtopt_marginal_units.md) |
| `plp_compress_case` | Compress / decompress PLP case directories | [plp_compress_case](#plp_compress_case) |
| `plexos_compress_case` | Compress / decompress PLEXOS bundle directories | [plexos_compress_case](#plexos_compress_case) |
| `cen_demanda` | Download CEN SIPUB hourly demand data | [cen_demanda](#cen_demanda) |
| `cen2gtopt` | Fetch CEN real-operation data into a canonical feed | [cen2gtopt](scripts/cen2gtopt.md) |
| `cen2gtopt-marginal-period` | Multi-day CEN marginal-unit runs → Parquet dataset | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-marginal-period) |
| `cen2gtopt-buses` | CEN bus catalogue and operational islands | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-buses) |
| `cen2gtopt-cache` | Inspect / pre-warm the CEN download cache | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-cache) |
| `gtopt-fetch` | Download operator data (CEN, AMM, EOR, AEMO, …) through the source registry, with a checksummed cache | [gtopt-fetch](#gtopt-fetch) |
| `cen2gtopt-pcp-archive` | Download CEN PCP base / solution bundles (deprecated: use `gtopt-fetch cen`) | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-pcp-archive) |
| `cen2gtopt-pcp-inputs` | Read CEN PCP LP-input CSV bundles | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-pcp-inputs) |
| `cen2gtopt-pcp-solution` | Read CEN PCP `.accdb` solution files (needs `mdbtools`) | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-pcp-solution) |
| `cen2gtopt-heat-rate` | CEN declared specific-consumption curves → Generator heat-rate segments (needs `pdftotext`) | [cen2gtopt](scripts/cen2gtopt.md#cen2gtopt-heat-rate), [README](../scripts/cen2gtopt/README.md) |

Deprecated aliases (each prints a note and runs the new name):
`nrel118_to_gtopt` → `nrel2gtopt`, `rts_gmlc_to_gtopt` →
`rtsgmlc2gtopt`, `sienna_to_gtopt` → `sienna2gtopt`.

### Supported source versions

Every input converter declares the versions of its source tool or format
it supports and the subset the repository's tests or cases exercise
(`SOURCE_FORMAT`, built on `gtopt_shared.source_versions`).  At run time it
detects the input's version when the input carries one, logs the
resolution (and records it in its provenance file where it has one), and
warns on an untested version or an unknown one, which falls back to the
closest supported version.  `--source-version X` overrides the detection;
`--help` prints the list below for each tool.  `plp2gtopt`, whose
source has no version numbers, declares known *variants* instead: several
may apply at once and an unsupported one is ignored with a warning.

| Converter | Source | Supported | Tested | Detected from | Recorded in |
|-----------|--------|-----------|--------|---------------|-------------|
| `plp2gtopt` | PLP Fortran `.dat` (known variants) | `CEN65`, `ESS`, `BESS`, `maule-agreement`, `laja-agreement`, `cenfi-legacy`, `cenfi-segmented`, `cuts-plpplaem`, `cuts-plpplem` | all | files present / layouts (`plpstrcen.dat` → unsupported `PLPv6.1-strcen`); several tags at once | log, `plp2gtopt_state.json` |
| `sddp2gtopt` | PSR SDDP / NCP `.dat` | `16`, `17` | `16`, `17` | a `!Code,` CSV header → 17; else undetectable | log |
| `psse2gtopt` | PSS®E RAW | `30` to `36` | `30` to `36` | `REV` field of the case-id line | log |
| `pf2gtopt` | PowerFactory DGS | `5.0`, `6.0`, `7.0` | `5.0`, `7.0` | `$$General` `Version` row | log, `*.dyn.json` |
| `pp2gtopt` | pandapower | `2.13`, `2.14`, `3.0`–`3.5` | `3.4`, `3.5` | `net.version` | log, `pp2gtopt_state.json` (time-series mode) |
| `cen2gtopt` | CEN SIP API | `4` | `4` (recorded fixtures) | endpoint versions in a `--cache` fetch cache | log, `manifest.json` |
| `rtsgmlc2gtopt` | RTS-GMLC release | `0.2.3` | `0.2.3` (slow CTest) | `SOURCE_VERSION` marker of a fresh cache | log, summary line |
| `sienna2gtopt` | PowerSystemsTestData commit | `a2ecae9…` | `a2ecae9…` | bundle files matching the manifest SHA-256 | log |
| `cucdata2gtopt` | CUC-data commit | `624abbb…` | `624abbb…` (synthetic workbook + cached data) | files matching the manifest SHA-256 | log |
| `nrel2gtopt` | PowerSystemsTestData commit | `a2ecae9…` | none | `SOURCE_REF` marker of a fresh cache, or a checkout's `HEAD` | log, `nrel2gtopt_state.json` |
| `gasnet2gtopt` | `*.gasnet.json` schema | `1` | `1` | optional top-level `schema_version` | log, `.meta.json` |

`plexos2gtopt` adopts the same helper separately.  `ts2gtopt` and
`cvs2parquet` read plain CSV / Parquet tables and gtopt's own JSON, which
have no versioned source format.  Per-tool details: the "Supported source
versions" section of each tool's page.

### Developer tools (not installed as commands)

Repository-maintenance helpers stay importable but are **not** console
scripts; run them from `scripts/` with `python -m`:

| Module | Purpose |
|--------|---------|
| `python -m gtopt_field_extractor` | Generate field-reference tables from the C++ headers (needs the source tree) |
| `python -m cen2gtopt.marginal_units` | Single-day marginal-unit diagnostic (hard-coded date; research use) |
| `python -m cen2gtopt.pcp_validate` | Back-test the marginal-emission pipeline against CEN's PCP solution |

The former aliases `sddp_monitor` (use `gtopt_monitor`) and
`gtopt_irrigation` (use `gtopt_expand`) were removed.  Other developer
tools live in [`tools/`](../tools/README.md).

### Package organization

Each tool lives in its own Python package directory under `scripts/`
(`scripts/<package>/`, with tests in `scripts/<package>/tests/`); shared
code is in `gtopt_shared/`, `gtopt_config/` and `gtopt_writer/`.

### Dependencies

| Package | Purpose |
|---------|---------|
| `numpy` | Numerical array processing |
| `pandas` | DataFrame I/O |
| `pyarrow` | Parquet read/write |
| `openpyxl` | Excel file support (`igtopt`) |
| `pandapower` | Power system network data (`pp2gtopt`, `gtopt2pp`, `gtopt_compare`) |
| `rich` | Styled terminal output (`gtopt_check_json`, `plp2gtopt`, `igtopt`, `run_gtopt`) |
| `matplotlib` *(optional)* | live charts (`gtopt_monitor` GUI mode) |
| `graphviz` *(optional)* | SVG/PNG/PDF rendering (`gtopt_diagram`) |
| `pyvis` *(optional)* | Interactive HTML diagrams (`gtopt_diagram`) |
| `cairosvg` *(optional)* | High-res PNG/PDF export (`gtopt_diagram`) |

---

## gtopt_diagram

> **[→ Full documentation](scripts/gtopt_diagram.md)**

Generates **network topology and planning-structure diagrams** from a GTOpt
JSON planning file.  Supports multiple output formats (SVG, PNG, PDF, DOT,
Mermaid, interactive HTML) and automatic simplification of large cases via
aggregation modes.

![IEEE 14-bus network drawn by gtopt_diagram: buses, lines with their
ratings, generators and demands](diagrams/ieee14b_topology.svg)

### Basic usage

```bash
# Auto mode (default) – picks the best aggregation for your case size
gtopt_diagram cases/ieee_9b/ieee_9b.json -o ieee9b.svg

# Interactive HTML with physics simulation
gtopt_diagram cases/ieee_9b/ieee_9b.json --format html -o ieee9b.html

# Mermaid Markdown snippet (no extra dependencies)
gtopt_diagram cases/ieee_9b/ieee_9b.json --format mermaid

# Network-only: no generator nodes (clean topology view)
gtopt_diagram large_case.json --no-generators -o topo.svg

# Planning time-structure diagram
gtopt_diagram cases/c0/system_c0.json --diagram-type planning --format html
```

### Output formats (`--format`)

| Format | Description | Requires |
|--------|-------------|----------|
| `svg` | Scalable vector graphic (default) | `graphviz` |
| `png` | Raster image | `graphviz` + `cairosvg` |
| `pdf` | PDF document | `graphviz` + `cairosvg` |
| `dot` | Graphviz DOT source | — (no extra deps) |
| `mermaid` | Mermaid flowchart source | — (no extra deps) |
| `html` | Interactive vis.js browser diagram | `pyvis` |

### Aggregation modes (`--aggregate`)

| Mode | When auto selects it | Description |
|------|---------------------|-------------|
| `auto` | (default) | Chooses based on element count |
| `none` | < 100 elements | Every generator shown individually |
| `bus` | 100–999 elements | One summary node per bus |
| `type` | ≥ 1000 elements | One node per (bus, generator-type) pair |
| `global` | — (manual only) | One node per generator type, system-wide |

### Reducing large diagrams

```bash
# Keep only buses ≥ 220 kV (lump low-voltage buses into HV neighbours)
gtopt_diagram large_case.json --voltage-threshold 220 -o hv_topo.svg

# Show only hydro generators within 3 hops of a specific bus
gtopt_diagram large_case.json --filter-type hydro --focus-bus Chapo220 --focus-hops 3

# Hard node-count cap: escalate aggregation until ≤ 50 nodes remain
gtopt_diagram large_case.json --max-nodes 50 -o compact.svg

# Keep only the top-2 generators per bus by pmax
gtopt_diagram large_case.json --top-gens 2 -o top2.svg
```

### Visual features

- **Voltage-based line coloring**: transmission lines are drawn with color
  intensity and width proportional to the bus voltage level (higher voltage
  lines appear darker and wider).
- **Reservoir sizing**: reservoir nodes are scaled by their storage capacity
  (`emax`), so larger reservoirs appear visually larger in the diagram.
- **Reserve zones and provisions**: `reserve_zone_array` entries are rendered
  as zone nodes connected to the generators that provide reserves via
  `reserve_provision_array`.
- **Generator and demand profiles**: `generator_profile_array` and
  `demand_profile_array` entries are rendered as profile nodes linked to
  their parent generator or demand.
- **Colorblind palette**: use `--palette colorblind` to switch all element
  colors to a palette designed for color-vision deficiency accessibility.

### File-referenced value resolution

When fields like `pmax` or `lmax` are stored as Parquet file references,
`gtopt_diagram` resolves them using `--scenario`, `--stage`, and `--block`
(all default to UID 1).  This controls which row of the Parquet file is
used for sizing and labeling diagram elements.

### All options

```text
positional arguments:
  json_file             gtopt JSON planning file

options:
  -t, --diagram-type    topology (default) or planning
  -f, --format          dot | png | svg | pdf | mermaid | html  (default: svg)
  -o, --output          output file path
  -s, --subsystem       full | electrical | hydro  (default: full)
  -L, --layout          dot | neato | fdp | sfdp | circo | twopi
  -d, --direction       LR | TD | BT | RL  (Mermaid direction, default: LR)
  --clusters            Group in Graphviz sub-clusters
  --palette             default | colorblind  (default: default)
  --scenario UID        Scenario UID for resolving file-referenced values (default: 1)
  --stage UID           Stage UID for resolving file-referenced values (default: 1)
  --block UID           Block UID for resolving file-referenced values (default: 1)

reduction options:
  -a, --aggregate       auto | none | bus | type | global  (default: auto)
  --no-generators       Omit all generator nodes
  -g, --top-gens N      Keep only top-N generators per bus by pmax
  --filter-type TYPE    Show only: hydro solar wind thermal battery
  --focus-bus BUS       Show only elements within N hops of BUS (repeatable)
  --focus-generator GEN Focus on bus(es) connected to these generators (by name or uid)
  --focus-area KV       Focus on buses at or above this voltage level (kV)
  --focus-hops N        Hops for --focus-bus (default: 2)
  --max-nodes N         Hard cap; escalate aggregation until ≤ N nodes
  --voltage-threshold KV  Lump buses below KV into HV neighbours
  --hide-isolated       Remove unconnected nodes
  --compact             Omit detail labels (names/counts only)
  --draw-logical        Also draw logical / LP-internal entities
  --collapse PREFIXES   HTML: groups collapsed on load (basin, community,
                        substation, plant, fuel, reserve_zone, all)
  --show                Open the output in a viewer (default without -o)

general:
  -V, --version         Show version and exit
  -l, --log-level LEVEL Logging verbosity (default: INFO)
  --no-color            Disable coloured output
```

---

## plp2gtopt

> **[→ Full documentation](scripts/plp2gtopt.md)**

Converts a **PLP** (*Programación de Largo Plazo*) case directory to the GTOpt
JSON + Parquet
format.  Reads the standard PLP data files (`plpblo.dat`, `plpbar.dat`,
`plpcosce.dat`, `plpcnfce.dat`, `plpcnfli.dat`, `plpdem.dat`, `plpeta.dat`,
and others) and writes:

- A **GTOpt JSON file** (`<output-dir>.json`) with the complete system,
  simulation, and options configuration.
- **Parquet time-series files** organised in subdirectories under
  `<output-dir>/` (e.g. `Demand/lmax.parquet`, `Generator/pmin.parquet`,
  `Afluent/afluent.parquet`).

### Hydro system conversion

When `plpcnfce.dat` contains reservoir (*embalse*) or series (*serie*)
centrals, `plp2gtopt` converts the cascaded hydro system into GTOpt arrays.
Two additional **optional** PLP files extend the hydro model:

| PLP file | GTOpt array | Description |
|----------|-------------|-------------|
| `plpcnfce.dat` | `junction_array`, `waterway_array`, `turbine_array`, `reservoir_array`, `flow_array` | Main hydro topology (required when hydro centrals exist) |
| `plpcenre.dat` | `reservoir_production_factor_array` | Volume-dependent turbine production factor (PLP *rendimiento*): piecewise-linear conversion rate as a function of reservoir storage |
| `plpcenfi.dat` | `reservoir_seepage_array` | Waterway-to-reservoir seepage (PLP *filtración*): linear model `flow = slope × volume + constant` |

Both `plpcenre.dat` and `plpcenfi.dat` are **optional** — if absent, the
corresponding arrays are simply not written.  When present and non-empty they
are silently parsed and appended to the JSON output.

**`plpcenre.dat` format** (*Archivo de Rendimiento de Embalses*):

```text
# Number of entries
N
# For each entry:
'CENTRAL_NAME'     ← turbine (central) name
'EMBALSE_NAME'     ← reservoir name
mean_production_factor    ← fallback production factor [MW·s/m³]
num_segments       ← number of piecewise-linear segments
idx  volume  slope  constant  scale  ← one line per segment
```

**`plpcenfi.dat` format** (*Archivo de Centrales Filtración*):

```text
# Number of entries
N
# For each entry:
'CENTRAL_NAME'     ← waterway source central name
'EMBALSE_NAME'     ← receiving reservoir name
slope  constant    ← seepage model [m³/s/dam³] and [m³/s]
```

### Basic usage

```bash
# Default: reads ./input, writes ./output/output.json + data in ./output/
plp2gtopt

# Explicit input/output directories
plp2gtopt -i plp_case_dir -o gtopt_case_dir

# Limit conversion to the first 5 stages
plp2gtopt -i input/ -s 5

# Single hydrology (1-based; the default is all hydrologies)
plp2gtopt -i input/ -y 1

# Two hydrology scenarios (1-based) with 60/40 probability split
plp2gtopt -i input/ -y 1,2 -p 0.6,0.4

# Range selector: hydrologies 1, 2, and 5 through 10
plp2gtopt -i input/ -y 1,2,5-10

# Group PLP stages 1–4 into phase 1, then one stage per phase after
plp2gtopt -i input/ --stages-phase '1:4,5,6,7,8,9,10,...'

# Apply a 10% annual discount rate
plp2gtopt -i input/ -d 0.10

# Verbose debug output
plp2gtopt -i input/ -l DEBUG
```

### Hydrology index format (`-y` / `--hydrologies`)

Hydrology indices follow the **Fortran 1-based convention**: index `1` refers
to the first hydrology column in the PLP data files.  The argument accepts
comma-separated values and ranges:

| Syntax | Meaning |
|--------|---------|
| `all` | Every hydrology (default) |
| `first` | The first available hydrology (same as `--first-scenario`) |
| `1` | Hydrology 1 only |
| `1,2` | Hydrologies 1 and 2 |
| `1,2,5-10` | Hydrologies 1, 2, and 5 through 10 |
| `1,2,5-10,11` | Hydrologies 1, 2, 5-10, and 11 |

The internal 0-based index stored in the output JSON (`"hydrology"` field in
`scenario_array`) is automatically computed as `input_index - 1`.

### Phase layout (`--stages-phase`)

By default, phase assignment is controlled by `-M` / `--method`
(default `cascade`):
- `sddp`, `cascade`, `cascade-reduced`: one phase per PLP stage
- `monolithic` (`mono` is a deprecated alias): one phase covering all
  stages

The `-g` / `--stages-phase` option overrides this with an explicit mapping.  Tokens
are comma-separated and use 1-based PLP stage indices:

| Token | Meaning |
|-------|---------|
| `N` | Single stage N as one phase |
| `N:M` | Stages N through M (inclusive) as one phase |
| `...` | (trailing) auto-expand one stage per phase for remaining stages |

```bash
# Stages 1-4 as phase 1, stages 5-10 each as their own phase,
# then one stage per phase for any remaining stages
plp2gtopt -i input/ --stages-phase '1:4,5,6,7,8,9,10,...'

# Group all stages into two phases: 1-12 and 13-24
plp2gtopt -i input/ --stages-phase '1:12,13:24'
```

### Pasada (run-of-river) modeling (`--pasada-mode`)

`--pasada-mode` selects how PLP *pasada* (run-of-river) centrals are
modelled:

| Mode | Effect |
|------|--------|
| `auto` (default) | per central: solar / wind → generator profile, hydro → flow + turbine |
| `hydro` | full hydro topology (junctions, waterways, turbines, flows) |
| `flow-turbine` | every pasada central as a simplified flow + turbine |
| `profile` | every pasada central as a generator profile (normalised capacity factors) |

### Block-to-hour map (`indhor.csv`)

When the PLP input directory contains `indhor.csv`, `plp2gtopt` reads it and
writes a normalised `BlockHourMap/block_hour_map.parquet` file alongside the
other Parquet outputs.  A `"block_hour_map"` key is added to the simulation
section of the output JSON so that post-processing tools (e.g. `ts2gtopt`)
can reconstruct hourly time-series from block-granularity solver output.

The `indhor.csv` format has columns:
`Año, Mes, Dia, Hora, Bloque` (all integers; `Hora` is 1-based 1-24).

### ZIP output (`-z` / `--zip`)

The `-z` flag creates a single **ZIP archive** that bundles the JSON
configuration file and all Parquet/CSV data files together, preserving the
full output directory structure.  This archive is directly compatible with
**gtopt\_guisrv** (upload via the GUI) and **gtopt\_websrv** (submit via the
REST API):

```bash
plp2gtopt -z -i plp_case -o my_case
# Produces: my_case.zip
```

The ZIP layout is:

```text
my_case.zip
├── my_case.json
└── my_case/              ← every file of the output directory
    ├── my_case.json      ← main system/simulation/options config
    ├── Demand/
    │   └── lmax.parquet
    ├── Generator/
    │   └── pmax.parquet
    └── Flow/
        └── discharge.parquet
```

The JSON inside `my_case/` uses `input_directory: "."`, so the
data files resolve relative to it.

### Conversion statistics

After a successful conversion, `plp2gtopt` logs statistics (at INFO level)
similar to the pre-solve statistics printed by the `gtopt` solver:

```text
=== System statistics ===
  System name     : plp2gtopt
=== System elements  ===
  Buses           : 2
  Generators      : 3
  Generator profs : 1
  Demands         : 2
  Lines           : 1
  Batteries       : 0
  Converters      : 0
  Junctions       : 2
  Waterways       : 1
  Reservoirs      : 1
  Turbines        : 1
=== Simulation statistics ===
  Blocks          : 8760
  Stages          : 5
  Scenarios       : 2
=== Key options ===
  use_single_bus  : False
  scale_objective : 1000
  demand_fail_cost: 1000
  input_directory : my_case
  annual_discount : 0.1
=== Conversion time ===
  Elapsed         : 1.234s
```

Use `-l DEBUG` to also see which individual `.dat` files are being parsed.

### Common options

`plp2gtopt` has well over 100 options (`plp2gtopt --help`); the most
used ones are below.  The [full documentation](scripts/plp2gtopt.md)
lists the rest (SDDP / cascade tuning, maintenance and works plans,
failure tiers, solver files, …).

| Flag | Default | Description |
|------|---------|-------------|
| `-i, --input-dir DIR` | `input` | PLP input directory |
| `-o, --output-dir DIR` | `output` (`gtopt_NAME` for input `plp_NAME`) | Output directory for the JSON and data files |
| `-f, --output-file FILE` | `<output-dir>/<output-dir-name>.json` | JSON output file path |
| `-F, --output-format {parquet,csv}` | `parquet` | Data file format |
| `-z, --zip` | off | Create a ZIP archive of the JSON + data files |
| `-s, --last-stage N` | all | Stop after stage N |
| `-t, --last-time T` | all | Include stages up to an accumulated time (hours, or `1y`, `6m`, …) |
| `-d, --discount-rate RATE` | `0.0` | Annual discount rate (e.g. `0.10` for 10%) |
| `-m, --management-factor F` | `0.0` | Demand reduction fraction in [0, 1) |
| `-c, --compression ALG` | `zstd` | Output file compression |
| `-y, --hydrologies SPEC` | `all` | Hydrology selector (1-based; `all`, `first`, `1,2,5-10`) |
| `-p, --probability-factors P1[,P2,…]` | equal | Probability weights per scenario |
| `-M, --method METHOD` | `cascade` | `sddp`, `cascade`, `cascade-reduced`, `monolithic` |
| `-g, --stages-phase SPEC` | per `--method` | Explicit phase layout; comma-separated stage indices/ranges with optional `...` wildcard |
| `--pasada-mode MODE` | `auto` | Run-of-river modelling (see above) |
| `--stationary-tol TOL` | `--convergence-tol` | Secondary convergence tolerance for stationary-gap detection |
| `--stationary-window N` | not set (gtopt uses 4) | Iterations to look back when checking gap stationarity |
| `-l, --log-level LEVEL` | `INFO` | Verbosity (`DEBUG`, `INFO`, `WARNING`, `ERROR`) |
| `--author NAME` | `git config user.name`, else `$USER` | Author recorded in the case credential `gtopt_case.cred.json` |
| `--case-sign-key KEY` | unsigned | Sign the case credential with a minisign key (`gtopt-case keygen`) |
| `--no-case-credential` | written | Do not write the case credential |
| `-V, --version` | — | Print version and exit |

Every converter that writes the planning JSON through the shared writer
also writes the case credential and a `SHA256SUMS` next to it; see
[Security, case credentials](security.md#case-credentials-and-run-certificates).

### Isolated centrals

During hydro topology conversion, PLP centrals that have no bus assignment
(`bus <= 0`), no waterway connections, and are not referenced by any other
central are considered **isolated** and are silently skipped.  After the
conversion statistics, a "Skipped Centrals" section lists all isolated
centrals by name so the user can verify that they are genuinely unused.

### Error messages

`plp2gtopt` raises descriptive errors for common problems:

| Situation | Error message |
|-----------|---------------|
| Input directory missing | `Input directory does not exist: 'plp_case/'` |
| Required `.dat` file missing | `Required file not found: …/plpblo.dat` |
| Invalid data format | `Invalid data format: …` |

---

## gtopt-fetch

Common download CLI over the per-operator source registries
(`scripts/gtopt_operators/<op>/sources.toml`).  The registry holds only
URLs, file-name patterns and the *names* of the environment variables
that carry API keys: keys are never stored in the repository and never
logged.

```bash
gtopt-fetch operators                              # registered operators
gtopt-fetch cen list                               # datasets of the CEN
gtopt-fetch cen info pcp                           # URL, terms, credential
export GTOPT_CEN_PORTAL_KEY=...                    # portal browse key
gtopt-fetch cen get pcp --date 2026-04-22 --out case/source
gtopt-fetch cen get plp_inputs --date 2026-05-15   # bundle in force
gtopt-fetch verify case/source                     # sha256 vs MANIFEST.jsonl
```

- Cache: `$GTOPT_FETCH_CACHE` (default `~/.cache/gtopt/fetch`), one
  directory per `<operator>/<dataset>` with a `MANIFEST.jsonl` (file,
  sha256, size, URL without query string, fetched/published dates).
  Files already downloaded by `cen2gtopt-pcp-archive` are reused.
- `--out DIR` hard-links the files into `DIR` and writes the manifest
  there; `gtopt-fetch verify DIR --write-lock` pins them in a
  `sources.lock` (`sha256sum` format) for a case repository, and
  `gtopt-fetch verify DIR [--lock FILE]` checks the files against it
  (default `DIR/sources.lock`).
- Datasets whose source forbids redistribution (AEMO workbooks and
  models) are `manual`: `get` prints the page and the terms (exit 3);
  download the file yourself and register it with `--file`.  Never
  commit those files.
- Exit status: 0 ok, 1 error, 2 missing credential, 3 manual download
  required.
- TLS: every operator client (`gtopt-fetch`, `cen2gtopt*`) verifies
  server certificates; verification can not be turned off.  Behind a
  proxy or private CA pass `--ca-bundle /path/ca.pem` (`gtopt-fetch`,
  `cen2gtopt`) or set `GTOPT_CA_BUNDLE=/path/ca.pem`; a missing bundle
  is an error.  A certificate failure is not retried: it stops the run
  with a message naming these options.  The retired
  `GTOPT_INSECURE_TLS=1` is refused.  Public intermediate
  certificates that a server omits from its chain ship in
  `gtopt_operators/<op>/certs/`.

## sddp2gtopt

> **[→ Full documentation](scripts/sddp2gtopt.md)**

Converts a **PSR SDDP** (*Stochastic Dual Dynamic Programming*, by
PSR Inc.) case directory to a GTOpt JSON planning, mirroring the
role `plp2gtopt` plays for PLP cases.  v0 is JSON-first: it reads
the typed `psrclasses.json` snapshot the SDDP GUI saves alongside
the Fortran-style `.dat` files, parses the standard PSR collections
(`PSRStudy`, `PSRSystem`, `PSRDemand`, `PSRDemandSegment`, `PSRFuel`,
`PSRThermalPlant`, `PSRHydroPlant`, `PSRGaugingStation`), and writes
a single-bus monolithic GTOpt planning that `gtopt --lp-only`
ingests directly.

> ⚠️  Targets the **PSR Inc. commercial** SDDP format only — *not*
> the academic Julia [SDDP.jl](https://sddp.dev) package.

### Basic usage

```bash
# Inspect a case (no conversion)
sddp2gtopt --info  /path/to/sddp_case

# Schema sanity check
sddp2gtopt --validate /path/to/sddp_case

# Convert (default: writes ./gtopt_<case>/<case>.json)
sddp2gtopt /path/to/sddp_case

# Explicit output dir
sddp2gtopt -i /path/to/sddp_case -o gtopt_case
```

### What gets mapped

| PSR collection                   | GTOpt target                       | Status        |
|----------------------------------|------------------------------------|---------------|
| `PSRStudy`                       | `options` + `simulation`           | ✅            |
| `PSRSystem`                      | synthesised single bus per system  | ✅ (single)   |
| `PSRThermalPlant` + `PSRFuel`    | `generator_array` (`gcost = CEsp × Custo`) | ✅      |
| `PSRHydroPlant`                  | `generator_array` (zero-cost, flat)| ⚠️ flattened  |
| `PSRDemand` + `PSRDemandSegment` | `demand_array` with inline `lmax`  | ✅ (GWh→MW)   |
| `PSRGaugingStation`              | inflow series                      | ⏳ deferred   |
| Multi-system / multi-bus         | extra `bus_array` + `line_array`   | ⏳ deferred   |

The converter's roadmap (hydro reservoir + waterway, multi-bus,
multi-scenario, `.dat` fallback) is tracked in
[`scripts/sddp2gtopt/DESIGN.md`](../scripts/sddp2gtopt/DESIGN.md);
the per-element mapping rules and unit conversions are documented
in detail in [`scripts/sddp2gtopt.md`](scripts/sddp2gtopt.md).

The `sddp2gtopt` front-end auto-detects the input: the typed
`psrclasses.json` snapshot **or** the raw PSR `.dat` collection real
SDDP/NCP deployments ship (e.g. the Guatemalan AMM weekly/daily cases).
The `.dat` path builds a **multi-bus DC OPF** with real thermal merit
costs, per-plant water-value hydro pricing, inflow-limited run-of-river,
and an interconnection import cap (`--import-limit`).

---

## psse2gtopt

> **[→ Full documentation](scripts/psse2gtopt.md)**

Converts a **PSS®E** `.raw` power-flow case (revisions 32/33) into a
single-snapshot **multi-bus DC OPF** GTOpt planning — the sister tool to
`plp2gtopt` / `sddp2gtopt` for the Siemens PSS/E dialect.  Buses → `Bus`,
branches + transformers → `Line` (per-unit reactance; 3-winding → star
bus), generators → `Generator` (uniform `--gcost`, since RAW has no
costs), loads → `Demand`.  Optional AMM side-car inputs: `--nomenclatura`
(readable bus names), `--ldm` (merit-order costs), `--rating-set A|B|C`.

```bash
psse2gtopt --info case.raw                 # case summary
psse2gtopt -i case.raw -o gtopt_case        # convert
gtopt -s gtopt_case/gtopt_case.json --set output_directory=out  # solve DC OPF
```

---

## pf2gtopt

> **[→ Full documentation](scripts/pf2gtopt.md)**

Converts a **DIgSILENT PowerFactory** study case exported as **DGS**
(ASCII, versions 5.0 / 6.0 / 7.0; `.pfd` projects are encrypted) into a
single-snapshot gtopt planning: node-breaker terminals collapsed through
closed couplers, lines (types, towers, sections), 2- and 3-winding
transformers, generators, loads, shunts and external grids.  A
`*.dyn.json` side-car carries the synchronous machines and the standard
IEEE / PSS®E controllers for gtopt-stability; `pf2gtopt_*` reports list
what was converted, merged or skipped and why.

```bash
pf2gtopt --info case.dgs                                   # summary
pf2gtopt case.dgs -o gtopt_case                            # DC OPF
pf2gtopt case.dgs --legacy-profile powerfactory --ac-check report  # PF load flow
```

---

## opendss2gtopt

> **[→ Full documentation](scripts/opendss2gtopt.md)**

Converts an **OpenDSS** distribution circuit (`.dss` script; own parser,
no engine needed) into a gtopt planning: the phase-coordinate circuit is
reduced to a balanced single-phase equivalent (lines, transformers,
regulator banks with optimisable taps, loads, generators, PV, storage,
capacitors, daily load shapes).  `--network-model lindistflow` writes
the distribution fields (voltage limits, reactive power, taps,
capacitors).  `gtopt2opendss` writes a gtopt case and its solved
dispatch back as an OpenDSS script, so an AC power flow (through the
optional `opendssdirect.py`) validates gtopt's voltages and losses.

```bash
opendss2gtopt --info IEEE13Nodeckt.dss
opendss2gtopt IEEE13Nodeckt.dss -o ieee13 --network-model lindistflow
gtopt ieee13/ieee13.json -d ieee13/out
gtopt2opendss ieee13/ieee13.json -r ieee13/out --solve
```

---

## cucdata2gtopt

> **[→ Full documentation](scripts/cucdata2gtopt.md)**

Converts the case studies of Morales-España & Tejada-Arango, "Modeling
the hidden flexibility of clustered unit commitment" (IEEE TPWRS 2019)
— modified IEEE 39-bus (90 units) and 118-bus (540 units) systems, 24 h,
DC network, up/down reserve — into gtopt individual-unit UC cases.  The
data ([CUC-data](https://github.com/datejada/CUC-data)) has no licence:
it is fetched from a pinned commit into `~/.cache/gtopt/cucdata/` and
never committed.

```bash
cucdata2gtopt --fetch-only                       # prime the cache
cucdata2gtopt --system 39 --reserve 10 -o cuc/   # cuc/cuc39_r10_s10.json
cucdata2gtopt --system 118 --reserve 2.5 --scale 10 -o cuc/
gtopt cuc/cuc39_r10_s10.json --mip-gap 1e-4
```

## sienna2gtopt

> **[→ Full documentation](scripts/sienna2gtopt.md)**

Ports a test case of NREL-Sienna PowerSimulations.jl to a gtopt planning
JSON.  The Sienna data bundle (`5bus`, the only one with the CSV
tables the variants read) is
downloaded from a pinned upstream commit on first use and cached; set
`GTOPT_OFFLINE=1` to forbid downloads.  `sienna_to_gtopt` is kept as a
deprecated alias of the command.

```bash
sienna2gtopt hvdc -o hvdc.json
sienna2gtopt battery_degeneracy --subcase c -o bd_c.json
sienna2gtopt reserves --golden reserves_uc.json --ordc auto -o res.json
```

| Argument | Description |
|----------|-------------|
| `VARIANT` | `battery_degeneracy`, `cascading_hydro`, `fuel_cost_ts`, `hvdc`, `interruptible_load`, `monitored_line`, `pumped_storage`, `reserves`, `wecc_240` |
| `-o, --output FILE` | Output JSON (default `<variant>.json`) |
| `--bundle {5bus,14bus}` | Sienna data bundle; `14bus` holds only `data_14bus_pu.jl` (PowerSystems.jl data, no CSV tables) and is rejected with a usage error |
| `--subcase {b,c,d,e,f}` | `battery_degeneracy` only |
| `--golden FILE` | `reserves` only: a reserve golden written by `tools/sienna_solve_golden.jl`; its system data is the input (unit commitment, range reserves and ORDC) |
| `--ordc {auto,stacked,omit}` | `reserves` only: ORDC as stacked priced reserve zones, omitted, or as in the golden |
| `--source-version X` | Assume this PowerSystemsTestData version |

## nrel2gtopt

> **[→ Full documentation](scripts/nrel2gtopt.md)**

Converts NREL test systems; `--case` picks the dataset (only `nrel118`
today, the default).  `nrel118_to_gtopt` is kept as a deprecated alias.
With `--case nrel118` it builds the **NREL-118** extended IEEE 118-bus
test system (Peña et al. 2018) as a full-network gtopt case: 118 buses,
186 lines, 327 generators
at their buses, hourly regional load distributed by bus participation
factors (`Demand/lmax.parquet`), hourly wind / solar / hydro
availability (`GeneratorProfile/profile.parquet`) and IPCC AR6 CO₂
factors.  Source CSVs are downloaded on demand (pinned commit) into
`~/.cache/gtopt/nrel118/` and never vendored.

```bash
nrel2gtopt -o nrel118/nrel118.json               # 366 daily stages x 24 h
nrel2gtopt --hours 168+168 -o week2/nrel118.json  # one week
nrel2gtopt --block-hours 4 --stage-hours 168 -o y/nrel118.json
```

---

## pp2gtopt

> **[→ Full documentation](scripts/pp2gtopt.md)**

Converts a **pandapower** network to GTOpt JSON format.  Accepts either a
built-in IEEE test network (via `-n`) or any pandapower network file saved to
disk (via `-f`).  Writes a self-contained GTOpt JSON file ready to be solved
directly with the `gtopt` binary or submitted via `gtopt_guisrv` / `gtopt_websrv`.

### Basic usage

```bash
# Convert the default IEEE 30-bus built-in network → ieee30b.json
pp2gtopt

# Convert a saved pandapower JSON file
pp2gtopt -f my_network.json -o my_case.json

# Convert a MATPOWER case file
pp2gtopt -f case39.m -o case39.json

# Convert a pandapower Excel workbook
pp2gtopt -f network.xlsx -o network.json

# Use a specific built-in test network
pp2gtopt -n case14 -o ieee14b.json

# List all available built-in test networks
pp2gtopt --list-networks
```

### Input from file (`-f / --file`)

`-f FILE` loads any pandapower network saved to disk.  The format is
auto-detected from the file extension:

| Extension | Format | Produced by |
|-----------|--------|-------------|
| `.json` | pandapower JSON | `pandapower.to_json()` |
| `.xlsx` / `.xls` | pandapower Excel | `pandapower.to_excel()` |
| `.m` | MATPOWER case file | MATPOWER / Octave |

The output JSON system `name` is derived from the file stem (e.g. `case39.m`
→ `"case39"`).

### Available built-in networks (`-n / --network`)

| Network name | pandapower function | Description |
|---|---|---|
| `ieee30b` *(default)* | `case_ieee30` | IEEE 30-bus (Washington) |
| `case4gs` | `case4gs` | 4-bus Glover-Sarma |
| `case5` | `case5` | 5-bus example |
| `case6ww` | `case6ww` | 6-bus Wood-Wollenberg |
| `case9` | `case9` | IEEE 9-bus |
| `case14` | `case14` | IEEE 14-bus |
| `case33bw` | `case33bw` | 33-bus Baran-Wu |
| `case57` | `case57` | IEEE 57-bus |
| `case118` | `case118` | IEEE 118-bus |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `-f, --file FILE` | — | pandapower network file (`.json`, `.xlsx`/`.xls`, MATPOWER `.m`/`.mat`) |
| `--matpower FILE` | — | MATPOWER case (alias of `-f`); `--mpc-var NAME` (default `mpc`) names the struct in a `.mat` file |
| `-n, --network NAME` | `ieee30b` | built-in test network (mutually exclusive with `-f`) |
| `-o, --output FILE` | `<stem>.json` | Output JSON file path |
| `--method {monolithic,sddp,cascade}` | `cascade` (snapshot), `monolithic` (with `--profiles`) | `options.method` to embed (`--solver` is an alias) |
| `--scale-objective F` | `1000` | Objective scaling factor |
| `--demand-fail-cost C` | `1000` | Unserved-demand penalty [$/MWh] |
| `-k, --use-kirchhoff / --no-use-kirchhoff` | on | DC Kirchhoff constraints |
| `-b, --use-single-bus / --no-use-single-bus` | off | Single-bus (copper-plate) mode |
| `--check / --no-check` | on | Post-conversion validation via `gtopt_check_json` |
| `--list-networks` | — | Print all available built-in network names and exit |
| `-l, --log-level LEVEL` | `INFO` | Logging verbosity |
| `-V, --version` | — | Print version and exit |

Time-series mode (`--profiles`, `--hours`, `--block-hours`,
`--stage-hours`, `--stage-period`, …) builds multi-block, multi-stage
cases from hourly profiles; see the
[full documentation](scripts/pp2gtopt.md).

---

## igtopt

> **[→ Full documentation](scripts/igtopt.md)** ·
> **[Excel template](templates/gtopt_template.xlsx)**

Converts an **Excel workbook** to a GTOpt JSON case.  Reads all named sheets
from the workbook and writes:

- A **GTOpt JSON file** with the complete system, simulation, and options
  configuration.
- **Parquet (or CSV) time-series files** written to the `input_directory` for
  any sheet whose name contains `@` (e.g. `Demand@lmax` →
  `<input_dir>/Demand/lmax.parquet`).

### Basic usage

```bash
# Basic conversion – output JSON and input directory derived from workbook name
igtopt system.xlsx

# Write output to an explicit JSON file
igtopt system.xlsx -j output/system.json

# Pretty-printed JSON (4-space indented), skip null/NaN values
igtopt system.xlsx --pretty --skip-nulls

# CSV time-series files instead of Parquet
igtopt system.xlsx -f csv

# Bundle JSON + data files into a ZIP archive (ready for gtopt_guisrv/websrv)
igtopt system.xlsx --zip

# Convert multiple workbooks in one run (merges into a single JSON)
igtopt case_a.xlsx case_b.xlsx -d /data/input

# Validate the workbook without writing output (exit 0 = OK, 1 = errors)
igtopt system.xlsx --validate

# Proceed even if some sheets have errors (partial output)
igtopt system.xlsx --ignore-errors

# Show debug log messages
igtopt system.xlsx -l DEBUG
```

### Template generation (`-T` / `--make-template`)

The `--make-template` flag generates a ready-to-use Excel template with one
sheet per element class and one column per field GTOpt accepts.  The sheets
and columns come from `gtopt --json-schema` (the C++ JSON contracts), or
from the contract snapshot bundled with the scripts when no GTOpt binary is
found, so a new C++ element appears in the template automatically.

```bash
# Regenerate docs/templates/gtopt_template.xlsx (default output)
igtopt --make-template

# Write to a custom path (reuses the -j/--json-file flag)
igtopt --make-template -j /tmp/my_template.xlsx

# Print the sheet list that would be generated (no file written)
igtopt --make-template --list-sheets

# Pin the contract source (auto | gtopt | snapshot) or use a saved dump
igtopt --make-template --schema-source gtopt --gtopt-bin build/standalone/gtopt
igtopt --make-template --schema-file schema.json
```

### ZIP output (`-z` / `--zip`)

The `-z` flag creates a single **ZIP archive** that bundles the JSON
configuration file and all Parquet/CSV data files together, preserving the
full directory structure.  This archive is directly compatible with
**gtopt\_guisrv** (upload via the GUI) and **gtopt\_websrv** (submit via the
REST API):

```bash
igtopt system.xlsx --zip
# Produces: system.zip
#   system.zip
#   ├── system.json
#   └── system/
#       ├── Demand/
#       │   └── lmax.parquet
#       └── GeneratorProfile/
#           └── profile.parquet
```

### Conversion statistics

After a successful conversion, `igtopt` logs statistics (at INFO level)
similar to those printed by `plp2gtopt`:

```text
=== System statistics ===
  Buses           : 57
  Generators      : 7
  Demands         : 42
  Lines           : 80
=== Simulation statistics ===
  Blocks          : 1
  Stages          : 1
  Scenarios       : 1
=== Key options ===
  use_single_bus  : False
  scale_objective : 1000
  demand_fail_cost: 1000
  input_directory : system
=== Conversion time ===
  Elapsed         : 0.123s
```

### Excel workbook format

The workbook can contain any of the following named sheets.  Sheets whose name
starts with `.` (e.g. `.notes`) are silently skipped.

#### System and simulation sheets

| Sheet name | Description |
|------------|-------------|
| `options` | Key/value pairs written to the JSON `options` block (two columns: `option`, `value`) |
| `block_array` | Time blocks (`uid`, `name`, `duration`) |
| `stage_array` | Investment stages (`uid`, `first_block`, `count_block`, `discount_factor`) |
| `scenario_array` | Scenarios (`uid`, `probability_factor`) |
| `phase_array` | SDDP phases (`uid`, `first_stage`, `count_stage`, `aperture_set`) — leave empty for monolithic solver; `aperture_set` is a JSON array of aperture UIDs to restrict the SDDP backward pass for this phase |
| `scene_array` | SDDP scenes (`uid`, `first_scenario`, `count_scenario`) — leave empty for monolithic solver |
| `bus_array` | Electrical buses (`uid`, `name`, `voltage`, `reference_theta`, `use_kirchhoff`) |
| `generator_array` | Generators (`uid`, `name`, `bus`, `gcost`, `pmax`, `capacity`, …) |
| `generator_profile_array` | Generator capacity factors (`uid`, `name`, `generator`, `profile`, `scost`) |
| `demand_array` | Demands (`uid`, `name`, `bus`, `lmax`, `fcost`, …) |
| `demand_profile_array` | Demand scaling profiles (`uid`, `name`, `demand`, `profile`, `scost`) |
| `line_array` | Transmission lines (`uid`, `name`, `bus_a`, `bus_b`, `reactance`, `tmax_ab`, `tmax_ba`, …) |
| `battery_array` | Batteries (`uid`, `name`, `bus`, `emin`, `emax`, `pmax_charge`, `pmax_discharge`, …) |
| `converter_array` | Battery charge/discharge converter links (`uid`, `name`, `battery`, `generator`, `demand`) |
| `reserve_zone_array` | Spinning-reserve zones (`uid`, `name`, `urreq`, `drreq`) |
| `reserve_provision_array` | Generator–zone reserve provision links (`uid`, `name`, `generator`, `reserve_zones`) |
| `junction_array` | Hydraulic junctions (`uid`, `name`, `drain`) |
| `waterway_array` | Water channels between junctions (`uid`, `name`, `junction_a`, `junction_b`, `fmax`) |
| `flow_array` | External inflows/outflows at junctions (`uid`, `name`, `junction`, `discharge`, `direction`) |
| `reservoir_array` | Storage lakes/dams (`uid`, `name`, `junction`, `emin`, `emax`, `ecost`) |
| `reservoir_seepage_array` | Water seepage from waterways into reservoirs (`uid`, `name`, `waterway`, `reservoir`, `slope`, `constant`, `segments` — `segments` is a JSON array of `{"volume", "slope", "constant"}` for piecewise-linear seepage) |
| `turbine_array` | Hydro turbines (`uid`, `name`, `waterway`, `generator`, `conversion_rate`) |
| `reservoir_production_factor_array` | Volume-dependent turbine productivity curves (`uid`, `name`, `turbine`, `reservoir`, `mean_production_factor`) |
| `user_constraint_array` | User-defined custom LP constraints added to the problem |

#### Time-series sheets (`@` convention)

Any sheet whose name contains `@` encodes a time-series table that is written
as a Parquet (or CSV) file to the `input_directory`.  The naming convention is:

```text
<component_type>@<field_name>
```

The sheet must contain `scenario`, `stage`, `block` index columns followed by
one column per element (named after the element's `name` field).

| Sheet name example | Produces | Description |
|--------------------|----------|-------------|
| `Demand@lmax` | `<input_dir>/Demand/lmax.parquet` | Per-block demand limits |
| `GeneratorProfile@profile` | `<input_dir>/GeneratorProfile/profile.parquet` | Solar/wind capacity factors |
| `Generator@pmax` | `<input_dir>/Generator/pmax.parquet` | Per-block generator max output |
| `Battery@emax` | `<input_dir>/Battery/emax.parquet` | Per-block battery energy upper bound |

When a time-series sheet is present, the corresponding field in the system
array sheet (e.g. `lmax` in `demand_array`) should contain the string
`"lmax"` (the file stem without extension) as a file reference.

#### Example: demand with a 24-hour lmax time-series

`demand_array` sheet:

| uid | name | bus | lmax  |
|-----|------|-----|-------|
| 1   | d3   | b3  | lmax  |
| 2   | d4   | b4  | lmax  |

`Demand@lmax` sheet:

| scenario | stage | block | d3  | d4  |
|----------|-------|-------|-----|-----|
| 1        | 1     | 1     | 30  | 20  |
| 1        | 1     | 2     | 28  | 18  |
| …        | …     | …     | …   | …   |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `XLSX` (positional) | — | Excel workbook(s) to convert (one or more) |
| `-j, --json-file FILE` | `<first stem>.json` | Output JSON file path |
| `-d, --input-directory DIR` | `<first stem>/` | Directory for time-series data files |
| `-f, --input-format {parquet,csv}` | `parquet` | Format for time-series output files |
| `-n, --name NAME` | `<first stem>` | System name written to JSON `name` field |
| `-c, --compression ALG` | `zstd` | Parquet compression (`zstd`, `gzip`, `snappy`, …; `''` for none); `--compression-level N` (default 1) sets the level |
| `-p, --pretty` | off | Write indented (4-space) JSON instead of compact |
| `-N, --skip-nulls` | off | Omit keys with null/NaN values from JSON output |
| `-U, --parse-unexpected-sheets` | off | Also process sheets not in the expected list |
| `-z, --zip` | off | Bundle JSON + data files into a ZIP archive |
| `--validate` | off | Check workbook for errors without writing output (exit 0 = OK, 1 = errors) |
| `--ignore-errors` | off | Proceed despite errors in individual sheets (output may be incomplete) |
| `-l, --log-level LEVEL` | `INFO` | Verbosity (`DEBUG`, `INFO`, `WARNING`, `ERROR`, `CRITICAL`) |
| `-V, --version` | — | Print version and exit |
| `-T, --make-template` | off | Generate the Excel template from the gtopt input contract instead of converting |
| `--schema-source SRC` | `auto` | Contract for the template: `gtopt` (`gtopt --json-schema`), `snapshot` (bundled), `auto` (gtopt if found, else snapshot) |
| `--schema-file FILE` | — | Use a saved `gtopt --json-schema` dump |
| `--gtopt-bin PATH` | autodetect | gtopt binary for `--schema-source gtopt` / `auto` |
| `--list-sheets` | off | Print the template sheets (with column counts) and exit |
| `--no-color` | off | Disable coloured output |

`--header-dir DIR` is deprecated, hidden and ignored (it warns): the
template is built from `gtopt --json-schema` or the bundled snapshot,
see `--schema-source`.

---

## cvs2parquet

> **[→ Full documentation](scripts/cvs2parquet.md)**

Converts **CSV time-series files** to Parquet format.

```bash
# Convert a single file
cvs2parquet input.csv output.parquet

# Use an explicit PyArrow schema for type enforcement
cvs2parquet --schema input.csv output.parquet
```

Columns named `stage`, `block`, or `scenario` are cast to `int32`; all other
columns are cast to `float64`.

---

## ts2gtopt

> **[→ Full documentation](scripts/ts2gtopt.md)**

Projects **hourly (or finer) time-series data** onto a GTOpt planning horizon
and produces block-aggregated schedule files (Parquet or CSV) ready for use as
GTOpt input schedules.  It also embeds an `hour_block_map` in the output
planning JSON so that block-level solver results can be reconstructed back into
a full hourly time-series.

### Concepts

| Term | Meaning |
|------|---------|
| **Horizon** | A JSON definition of scenarios, stages (investment periods), and blocks (representative operating hours) |
| **Block schedule** | A Parquet/CSV file with `scenario, stage, block, uid:X` columns consumed directly by GTOpt as an input schedule (e.g. `Generator/pmax.parquet`) |
| **`hour_block_map`** | An array of `{"hour": i, "stage": s, "block": b}` entries embedded in the planning JSON that maps each processed calendar hour back to the `(stage, block)` it was projected into |
| **`output_hour/`** | Post-processing output directory with `scenario, hour, uid:X` files reconstructed from block-level solver output |

### Basic usage

```bash
# Project a single hourly CSV onto an auto-generated 12-stage × 24-block horizon
ts2gtopt demand.csv -y 2023 -o input/

# Write 4 seasonal stages × 6 blocks each
ts2gtopt solar.csv -y 2023 --stages 4 --blocks 6 -o input/

# Use a custom horizon JSON and export updated block durations
ts2gtopt pmax.csv -y 2023 -H my_horizon.json --output-horizon updated_horizon.json -o input/

# Use the horizon embedded in an existing planning JSON (reads simulation.stage_array / block_array)
ts2gtopt load.csv -y 2023 -P case.json -o input/
```

### Reconstructing hourly output

After running the `gtopt` solver (which produces
`output/Generator/generation_sol.csv` etc.),
use the `hour_block_map` embedded in the planning JSON to expand block-level
results back into a full hourly time-series:

```python
from ts2gtopt import write_output_hours

# Reads hour_block_map from case.json, writes output_hour/ next to output/
written = write_output_hours("bat_4b_2023.json")
# → output_hour/Generator/generation_sol.csv
#    scenario  hour   uid:1   uid:2
#    1          0    127.5    0.0
#    1          1    124.9    0.0
#    ...  (8760 rows for a full-year case)
```

Or from the public API:

```python
from ts2gtopt import build_hour_block_map, reconstruct_output_hours, load_horizon

h = load_horizon("my_horizon.json")
hour_map = build_hour_block_map(h, year=2023)
reconstruct_output_hours("output/", hour_map, output_hour_dir="output_hour/")
```

### CLI reference

```text
ts2gtopt [options] FILE [FILE ...]

Positional arguments:
  FILE                   Input time-series file(s) (CSV or Parquet)

Options:
  -o, --output DIR       Output directory for schedule files (default: current directory)
  -H, --horizon FILE     JSON file defining the planning horizon
  -P, --planning FILE    gtopt case JSON; reads stage_array / block_array (needs --year)
  -y, --year YEAR        Calendar year of the series (filters the input, builds the auto-horizon)
  -s, --stages N         Stages of the auto-horizon (default: 12)
  -b, --blocks M         Blocks per stage of the auto-horizon (default: 24)
  --preset NAME          Built-in horizon: annual-3block, monthly-3block,
                         seasonal-3block, seasonal-hourly (overrides -s/-b)
  --list-presets         List the presets and exit
  -i, --interval-hours H Sampling interval of the input (default: auto-detected)
  -t, --time-column COL  Datetime column (default: datetime)
  -a, --agg FUNC         mean (default), median, min, max, sum
  -f, --format {parquet,csv}
                         Output file format (default: parquet)
  -c, --compression ALG  Parquet compression (default: zstd; '' for none)
  --output-horizon FILE  Write the duration-updated horizon JSON
  --verify               Print energy-conservation ratios after projection
  -l, --log-level LEVEL  Logging verbosity (default: INFO)
  -V, --version          Print version and exit
  --no-color             Disable coloured output
```

---

## gtopt2pp

Converts a **GTOpt JSON case** back to a **pandapower** network file,
optionally solving a DC OPF and/or running topology diagnostics.  This is
the reverse direction of `pp2gtopt`.

### Basic usage

```bash
# Convert a gtopt case to pandapower JSON
gtopt2pp cases/ieee_9b_ori/ieee_9b_ori.json

# Specify output file
gtopt2pp cases/ieee_9b_ori/ieee_9b_ori.json -o ieee9b_pp.json

# Convert and solve DC OPF
gtopt2pp cases/ieee_9b_ori/ieee_9b_ori.json --solve

# Convert all blocks (one output file per block)
gtopt2pp cases/ieee_9b/ieee_9b.json --all-blocks

# Select specific blocks (comma-separated, ranges)
gtopt2pp cases/ieee_9b/ieee_9b.json -b 1,5-10

# Run pandapower diagnostic on converted network
gtopt2pp cases/ieee_14b_ori/ieee_14b_ori.json --diagnostic
```

### Multi-block support

When the source case has multiple blocks (e.g. 24-hour dispatch), use
`--all-blocks` or `-b SPEC` to produce one pandapower network per block:

```bash
gtopt2pp cases/ieee_9b/ieee_9b.json --all-blocks
# Produces: ieee_9b_pp_b1.json, ieee_9b_pp_b2.json, …, ieee_9b_pp_b24.json
```

### Elements skipped during conversion

The following GTOpt elements have no pandapower equivalent and are silently
skipped: batteries, converters, junctions, waterways, reservoirs, turbines,
filtrations, flows.  A summary of skipped elements is logged.

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `case_file` (positional) | — | Path to GTOpt JSON case file |
| `-o, --output PATH` | `<stem>_pp.json` | Output pandapower JSON file path |
| `-s, --scenario UID` | first | Scenario UID to convert |
| `-b, --block SPEC` | first | Block UID spec: single (`1`), list (`1,2,4`), range (`1-5`), or mix (`1,3-5,8`) |
| `--solve` | off | Run pandapower DC OPF after conversion |
| `--all-blocks` | off | Convert all blocks (one file per block) |
| `--check / --no-check` | enabled | Validate source JSON via `gtopt_check_json` |
| `--diagnostic` | off | Run pandapower topology diagnostic |

---

## run_gtopt

Smart **solver wrapper** that detects case types (PLP, PLEXOS, GTOpt
directory, or JSON file), runs conversions when needed, and invokes the
`gtopt` binary with appropriate runtime options.  Integrates pre-flight and
post-flight checks and, on a terminal, shows a live Rich dashboard.

<p>
  <img src="images/screenshots/run_gtopt_tui.png" width="49%"
       alt="run_gtopt dashboard view during an SDDP run solved with HiGHS:
       header with lower and upper bound and gap, plan steps, gap progress
       towards the tolerance, solver statistics, iteration history table, CPU
       and memory bars and the solver log">
  <img src="images/screenshots/run_gtopt_tui_convergence.png" width="49%"
       alt="run_gtopt convergence view: sparklines of the lower bound, upper
       bound and gap, a per-scene cost heatmap by iteration and per-scene cost
       trends">
</p>

*An 8-scenario SDDP hydro-cascade run solved with HiGHS; keys and views
are described in [interfaces.md](interfaces.md#terminal-dashboard-run_gtopt).*

In an interactive terminal it shows a live dashboard: run status, bounds
and gap, iteration history, CPU and memory use and the solver log.  Keys
`1`/`2`/`3` (or Tab) switch between the dashboard, the SDDP phase grid and
the per-scene convergence view; `s` requests a graceful stop, `q` quits.

<p>
  <img src="images/screenshots/run_gtopt_tui.png" width="49%"
       alt="run_gtopt dashboard view at the end of an SDDP run solved with
       HiGHS: header with lower and upper bound and gap, progress phases, solver
       statistics, iteration history table, CPU and memory bars and the solver
       log">
  <img src="images/screenshots/run_gtopt_tui_convergence.png" width="49%"
       alt="run_gtopt convergence view: sparklines of the lower bound, upper
       bound and gap, a per-scene cost heatmap by iteration and per-scene cost
       trends">
</p>

*Frames from an 8-scenario, 24-phase SDDP hydro-cascade run (built from
`cases/hydro_valley_sddpjl`) solved with HiGHS; captured with
[`tools/figures/capture_tui.py`](../tools/figures/capture_tui.py).*

### Basic usage

```bash
# Auto-detect case type from CWD
run_gtopt

# PLP case: auto-convert to gtopt and solve
run_gtopt plp_case

# gtopt case directory: solve directly
run_gtopt cases/ieee_9b

# Explicit JSON file
run_gtopt cases/ieee_9b/ieee_9b.json

# Choose the LP solver plugin
run_gtopt cases/ieee_9b --solver highs

# Pass extra arguments to the gtopt binary after --
run_gtopt cases/ieee_9b -- --set use_single_bus=true --stats
run_gtopt case -- --set sddp_options.max_iterations=20

# CI / scripts: plain output, fail when SDDP did not converge
run_gtopt case --ui plain --fail-on-not-converged

# Re-attach the dashboard to a running gtopt
run_gtopt --attach            # the only live run, or list them
run_gtopt --attach 12345      # PID from `run_gtopt --list`
```

Everything after a bare `--` goes to `gtopt` unchanged.  The output
directory is resolved the way gtopt resolves it: `-- -d DIR` >
`-- --set output_directory=DIR` > `options.output_directory` in the
planning JSON > the default (`results` inside a case directory, `output`
next to a planning JSON).  Command-line values are relative to the CWD;
the JSON value and the default are anchored at the planning JSON's
directory.  The dashboard, the stop
request, the post-run report and the post-flight checks all use this
directory.

`run_gtopt ... --check-options [-- GTOPT_ARGS]` prints the effective
options as JSON and exits without running: `gtopt_args` (the arguments
after `--`) and `effective_solver` (a `--solver` after `--`, else
`--solver`, else `$GTOPT_SOLVER`, else `auto`) included.  The arguments
after `--` are validated by `gtopt --check-options` (rc 2 naming the bad
one); a gtopt that cannot run that check without them (older than 1.5)
leaves them unchecked, with a warning.

### Signed runs (`--sign-run`, `--sign-key`)

```bash
run_gtopt case.json --sign-run          # fresh per-run key, verified after the run
run_gtopt case.json --sign-key ~/.config/gtopt/keys/org.key   # long-term key
gtopt-case verify case/output           # later, on any machine
```

`--sign-run` makes an Ed25519 key for this run, passes it to gtopt as a
private file (0600 in a fresh 0700 directory; never on the command line or
in the environment), turns the run certificate `gtopt_output.cert.json`
on, removes the key after the run and verifies the certificate, printing
one line (`run_gtopt: certificate OK: ...`) and writing
`run_gtopt.verify.json`.  A run whose certificate fails verification
exits 1.  A per-run key proves the outputs are unchanged since the run;
only a long-term key (`--sign-key`, `gtopt-case keygen`) identifies the
signer to an auditor who holds its `.pub`.

**Binary check.** `run_gtopt --verify-binary` (also on with
`GTOPT_SECURITY_CHECKS=full`) compares the gtopt it is about to run and
its solver plugins with the install manifest
`<prefix>/share/gtopt/install-manifest.json` and stops with exit 2 on a
difference (or, with the flag, a missing manifest).  It also runs `ldd` on the
binary and the plugins in the environment gtopt will get: a shared
library the binary needs but the loader cannot find (e.g. a user-level
Arrow outside the RPATH without `LD_LIBRARY_PATH`) stops with exit 2
naming the soname, since the loader would abort before gtopt could say
anything; a plugin's missing library is a warning (that solver will not
load).

**Certified cases.** When the case has a credential
(`gtopt_case.cred.json` next to the planning JSON, or
`integrity_options.case_credential`), `run_gtopt` does not write a
sanitized copy: gtopt reads the certified files byte for byte, so
`integrity_options.input_verify = strict` passes.  `-C` and `-t` travel
as `--set output_compression=...` / `--set solver_options.threads=...`;
these run-environment options are outside the credential's model-options
pin (certification-spec.md, section 2.3) and the run certificate records
them.  Option problems the sanitizer would auto-fix are only logged
(`certified case: not auto-fixed ...`): fix the case and re-certify it.
`--export-json FILE` still writes a sanitized copy (and runs it).  Its
bytes differ from the certified JSON, so run_gtopt also writes
`FILE`'s `.derived.json` (`--export-provenance derived`, the default):
the copy keeps the certification as a derived artifact when only
run-environment members changed and it reaches the same input files,
and is marked `"certified": false` (with a warning naming
`gtopt-case certify`) otherwise.  `gtopt-case verify FILE` checks the
chain and prints OK, UNCERTIFIED (intact, not certified) or FAIL (edited
after the export); certification-spec.md, section 4.4.
`--export-provenance none` writes the plain copy only.

### Pre-flight checks (enabled by default)

Before invoking the solver, `run_gtopt` validates:

- JSON syntax and file readability (`json_syntax`)
- Input file existence (Parquet/CSV references, `input_files`)
- Output directory writability (`output_dir`)
- Full JSON validation with `gtopt_check_json` (`check_json`, **opt-in**:
  slow; enable with `--enable-check check_json`)

`run_gtopt --list-checks` prints every check with its stage and default.
Skip the pre-flight checks (and `check_lp`) with `--no-check`, abort on
any warning with `--strict`.

### Post-flight checks

After the solver completes, `run_gtopt`:

- Analyzes any error LP files via `gtopt_check_lp` (`check_lp`)
- Validates solver output via `gtopt_check_output` (`check_output`).
  This check runs after **every** gtopt run -- monolithic, SDDP and
  cascade, and also after a non-zero exit when output was written --
  even with `--no-check` and with any `--enable-check` set.  Only
  `--disable-check check_output` or `--skip-all-checks` (the old
  `--no-check`: no check at all) turn it off, and both log a warning.  A
  failure inside the analysis is logged as a WARNING with the exception
  text.  It ends with a `== run_gtopt final validation ==` block: the
  negative-dual status (any negative bus-hour is a WARN, with the count,
  share, most negative LMP and its bus / time) and its A (KVL angular
  coupling) / B (other, actionable, with the binding element) /
  unattributed split (see [gtopt_check_output](#gtopt_check_output)).
  The full report is written to `<output>/check_output_summary.json`
  (the `gtopt_check_output --summary-json` format).  On a run with
  sealed inputs (confidential market mode) the operator key FILE given
  to gtopt — `run_gtopt case -- --decrypt-key-file operator.key`, or
  `$GTOPT_DECRYPT_KEY_FILE` — is forwarded to check_output (the path
  only; run_gtopt never reads it), which then decrypts the sealed
  outputs in memory; without it, or when the key is unusable (a
  warning says why), the checks that need a sealed file are reported
  `SKIPPED` and the others still run.  With `encrypt_outputs` and the
  key the summary is written sealed, as
  `check_output_summary.json.gtseal` (see
  [Sealed outputs](#sealed-outputs-confidential-market-mode)).
  `--output-checks cheap|full|off` (default `cheap`) picks the tier, and
  a cascade is checked at **every level**: each intermediate level as
  soon as its `level_summary.json` appears (while gtopt still runs), then
  the final output; per-level reports go to `<output>/checks/<level>.json`
  and `<output>/checks/summary.json`, and the final-validation block
  lists one line per level.  For a cascade run_gtopt adds
  `--set cascade_options.write_level_outputs=true` unless it is set;
  `full` adds the negative-price pockets, forced injections and the loss
  above the physical curve (and `--write-out sol,dual,rc,extras:Line`
  unless `write_out` is set).  See [Output checks](output-checks.md)
- Prints a results summary: solution status, objective, output
  directory, gtopt log file and status file.  A `solution.csv` older than
  the run is reported as "NO NEW SOLUTION" rather than as this run's
  result.

### Market conventions and final analyses (`--market`, `--postproc`)

`--market NAME` (alias `--price-convention`) selects how the nodal
marginal costs (CMg) are priced and reported, following one market's
rules: `default`, `cl` (Chile, CEN), `pe` (Peru, COES), `bo` (Bolivia,
CNDC), `pjm`, `nyiso`, `ercot` (`--list-markets` prints the table).  It
passes gtopt `--price-convention NAME`, which picks the post-MIP
`pricing_mode` of that market (pjm / nyiso: `fast_start`; the others:
`fixed`); `--pricing-mode` overrides it, and so does a
`--pricing-mode` / `--set model_options.pricing_mode=` after `--`.
Sources, and the conventions gtopt does not reproduce (aemo, sem, LMP
decomposition, caps / floors), are in
[Market price conventions](market-price-conventions.md).

After a successful run, `run_gtopt` analyses the **final** output (for
a cascade the last level, which gtopt writes into `<output>` itself)
into `<output>/postproc/` and prints a `== run_gtopt final analyses ==`
block:

| Analysis | Default | Files | What |
|---|---|---|---|
| `cmg` | on (cheap) | `cmg.parquet`, `cmg_by_bus.parquet` | Expected nodal CMg [USD/MWh] per bus, stage and block (`--cmg-level stage`: hour-weighted stage mean); negative values are kept and counted, never clipped |
| `emissions` | on (cheap) | `emissions_by_unit.parquet`, `emissions_by_block.parquet`, `emissions_by_stage.parquet`, `emission_cap_duals.parquet`, `marginal_emissions.parquet` | Emissions per source / generator, pollutant and zone (t and tCO2e with the zone GWP weights), zone totals and average intensity [tCO2e/MWh] over the generation in the zone, the cap duals, and (with `marginal`) the marginal emission factor (LME / MOER) per bus and block |
| `marginal` | off; on with `--market cl` | `marginal_units/`, `marginal_units.md`, `cmg_marginal_unit.parquet` | Marginal units (centrales marginales) per bus and block with their cost, next to the bus dual (`gtopt_marginal_units`) |

`--postproc LIST` (comma list, `all`, `none`) replaces the set;
`--no-postproc` turns them off.  `<output>/postproc/summary.json` holds
the summary.  An analysis only reads the output: a failure is a
warning and never changes the exit code; a failed gtopt run is not
analysed.

```bash
run_gtopt case --market cl                       # CEN style: + marginal units
run_gtopt case --market pjm --postproc all       # fast-start prices, all analyses
run_gtopt case --pricing-mode relaxed --no-postproc
```

### Check workers (`--check-workers`)

The checks of each phase are independent, so `run_gtopt` runs them at
the same time on a thread pool (`json_syntax`, `input_files`,
`output_dir`, `check_json` before the solve; `check_output` and
`check_lp` after it).  Each check writes into its own buffer and the
results are logged and printed in the registration order once all of
them are done, so the console output and the final-validation block are
the same as a serial run.  The worker count is also passed to
`check_output` as its `--workers`.

- `--check-workers N` sets it; `1` is the serial path of old;
- else `$GTOPT_CHECK_WORKERS`;
- else the cores you gave gtopt: `run_gtopt --threads N`, or after `--`
  `--threads N` / `-t N` / `--set solver_options.threads=N`; else
  gtopt's `--cpu-quota PCT` and a `--cpu-factor` below 1 shrink the
  detected cores the way gtopt shrinks its work pool (a factor ≥ 1 is
  an over-commit of the same cores and changes nothing);
- else every core gtopt detects (see
  [gtopt_check_output](#parallel-checks---workers)).

The checks start after gtopt has exited, so using the same cores as
gtopt does not oversubscribe the host.

### Display: dashboard and plain mode

On a terminal (`--ui auto`, the default) `run_gtopt` shows a live
dashboard; with `--ui plain` / `--no-tui`, under `TERM=dumb`, or when
stdout is not a terminal it streams gtopt's log instead.

- **Dashboard**: progress (for SDDP the bar tracks the gap against
  `sddp_options.convergence_tol`, with the phase being solved and an ETA
  to the iteration limit), bounds history, colour-coded log (warnings
  yellow, errors red, repeats folded as `(×N)`), resource usage.  Below
  100 columns or 40 rows a compact layout is used.  Keys: `1`/`2`/`3`
  views, `s` graceful stop, `o` paths (output dir, log, status, error
  LPs, and the `gtopt_monitor` command that charts the same status
  file), `i` system stats, `h` help, `q` quit (asks y/N after the first
  minute).  If the dashboard itself fails, a warning says so and the run
  continues with gtopt's log printed as in plain mode.  When gtopt ends,
  the last frame stays on screen followed by a summary (last 10
  iterations, step timings, warning/error counts and the first
  warnings) and a banner with the outcome — Converged / Optimal
  (green), NOT converged / stopped (yellow), unknown (cyan), failed /
  NOT optimal / killed (red) — and the paths of the output directory,
  gtopt log, status file and captured solver output.
- **Plain mode**: gtopt's log on stdout; on stderr one fixed-width line
  per SDDP iteration, a heartbeat every 30 s
  (`run_gtopt: [00:05:00] running — iter 3/100, gap 1.25%, forward
  pass`), lines cut to `$COLUMNS`, and an ASCII outcome block
  (`[OK]`, `[!!]`, `[XX]`, ...) at the end.
- `--no-color` (or `NO_COLOR`) disables colour; `--ascii` (or
  `GTOPT_TUI_ASCII=1`, automatic when the locale is not UTF-8) draws the
  dashboard with ASCII only; `GTOPT_TUI_WIDTH` / `GTOPT_TUI_HEIGHT`
  override the detected terminal size.

**Solver output capture.**  Whatever gtopt prints on its own
stdout/stderr (early failures that never reach its log file) is saved to
`<output>/logs/run_gtopt_stderr_<timestamp>.log`.  On failure the banner
shows what the exit code means, gtopt's critical/error lines, the last
lines it printed, and — when gtopt dumped error LPs for infeasible
solves (`error_*.lp.zst` by default; `.lp.gz` / plain `.lp` with
`lp_compression=gzip` / `none`) — the first error LP files with the command
`gtopt_check_lp <file> --solver all`.

**Stale files.**  Before a run, `run_gtopt` removes only
`solver_status.json` and `sddp_stop_request.json` from the output
directory (each removal is logged; a leftover stop request would stop the
new SDDP run after one iteration).  Results, cuts (needed by
`--recover`) and logs are never deleted.

### Staged SDDP -> MIP runs (`--stage`)

A sddp or cascade case whose first phase is a MIP (e.g. an hourly unit
commitment week ahead of LP weeks and months, as `gtopt-daily` builds)
can run in one go or in two stages:

```bash
run_gtopt case.json --stage all              # SDDP + MIP in one run (default)
run_gtopt case.json --stage sddp             # LP levels only -> results_sddp/
run_gtopt case.json --stage mip              # phase-0 MIP -> results_mip/
run_gtopt case.json --stage mip -- --solver cplex   # again, other solver
```

- **`sddp`** keeps the cascade's leading levels that relax every phase
  (`model_options.continuous_phases = "all"`) and drops the rest; a plain
  SDDP case gets `continuous_phases = "all"`.  The levels stop on gtopt's
  convergence criteria as in the case.  gtopt writes the text cut files
  (`integrity_options.cut_text_output`: `cuts/sddp_cuts.csv` for the last
  level, `cuts/<level>/sddp_cuts.csv` for the others).  run_gtopt then
  writes `stage_manifest.json` (the case and cut-file SHA-256, the levels
  run and dropped, gtopt's exit code) and `stage_report.md` (per-level
  bounds and iterations, the cut files, aperture drops split into
  timeouts and genuine drops, the reservoir end-of-stage volumes).
- **`mip`** never reruns the SDDP.  It writes a sub-case with the first
  phase only (its stages and blocks), `method = monolithic`, the model
  options of the case's MIP level without `continuous_phases` (phase 0
  keeps its integer variables), and one FutureCost element
  `stage_boundary` holding the phase-0 cuts of the sddp stage
  (`gtopt-cuts transform --role boundary`, phase selection only: the
  sub-case has the source's clock and discounting).  The case's own
  end-of-horizon FutureCost and the elements' `efin` / `efin_cost` are
  dropped (they target the end of the full horizon; the cuts price the
  phase-end state); `--mip-keep-efin` keeps them.  The report adds the
  objective per scene and the negative bus prices (their attribution,
  KVL angular coupling or other, stays manual).
- **Guard.**  Before the `mip` stage, the cut file's SHA-256 is compared
  with the one recorded by the sddp stage, and the case's planning JSON
  with the one the cuts came from.  A mismatch, a missing stage manifest
  or a failed sddp stage stops the run (exit 2) unless `--force`.  A
  resumed SDDP (`--hot-start`, `--recover`, `cut_recovery_mode`) is
  recorded in the manifest; its cuts are used as they are when gtopt kept
  the loaded cuts in the saved files (`sddp_options.hot_start_cuts_persist`,
  the default), and refused unless `--allow-resumed-cuts` when the stage
  ran with `hot_start_cuts_persist = false` (the file then holds only
  the cuts of the resumed run).  A non-converged sddp stage only warns.
- **Prices.**  A fixed-integer pricing LP is often dual-degenerate (a
  load met exactly by units at their bounds): any price in an interval
  is optimal and the solver's LP algorithm picks the vertex.  The
  coupled run prices phase 0 in its SDDP forward pass, with
  `sddp_options.forward_solver_options` over `solver_options` and
  barrier when no algorithm is set.  `--mip-solver-options sddp` (the
  default) gives the `mip` stage the same options, so its prices match
  the coupled run; `case` uses the case's `solver_options` as a
  monolithic run would.  The non-optional solver fields (`algorithm`,
  `threads`, `presolve`, `log_level`, `crossover`, `max_fallbacks`,
  `advanced_basis`) also travel as `--set solver_options.<field>=...`
  ahead of the user's own `--` arguments (which win): older gtopt
  binaries dropped them from the planning JSON.
- **CPLEX.**  With `--solver cplex`, a case `solvers/cplex.prm` that pins
  iterative-LP settings (plp2gtopt: dual simplex, advanced basis,
  presolve off) is copied for the `mip` stage without them.
- Coupled and split runs give the same week MIP (decisions and prices)
  when the coupled run's MIP level adds no new cuts that change the
  decisions; the coupled
  objective also carries the rebase constant of the case's end-of-horizon
  FutureCost, which the `mip` stage replaces.

| Flag | Default | Description |
|------|---------|-------------|
| `--stage {all,sddp,mip}` | `all` | Which part of the case runs |
| `--cuts-from DIR` | `results_sddp` next to the JSON | `mip`: output directory of the sddp stage |
| `--level NAME` | last level | `mip`: use the cuts of this cascade level |
| `--force` | off | `mip`: use the cuts although the guard fails |
| `--allow-resumed-cuts` | off | `mip`: accept the cuts of a resumed SDDP |
| `--mip-keep-efin` | off | `mip`: keep `efin` / `efin_cost` |
| `--mip-cut-sharing {per_scene,shared,multicut}` | `per_scene` | `mip`: `FutureCost.sharing` of the boundary cuts |
| `--mip-boundary-mode {case,noload,separated,combined,phi_expectation,average}` | unset (gtopt: `separated`) | `mip`: `FutureCost.mode` of the imported SDDP cuts; `case` copies the case's own FutureCost mode (the end-of-horizon boundary), so one setting serves both boundary files |
| `--mip-cut-filter {case,none,dominated}` | unset (gtopt: `none`) | `mip`: `FutureCost.cut_filter` of the imported cuts (`dominated` drops the cuts dominated on the state box); `case` copies the case's own value |
| `--mip-solver-options {sddp,case}` | `sddp` | `mip`: solver options of the coupled SDDP forward pass, or the case's |
| `--deterministic` | off | `solver_options.deterministic_parallel = true` (any stage) |

The staged planning JSONs are kept next to the case
(`<stem>.stage_sddp.json`, `<stem>.stage_mip.json`, and the boundary
cuts in `<stem>.stage_mip/`).  A certified case runs only with
`--stage all`.

### Interrupting a run

| Action | Effect |
|--------|--------|
| 1st Ctrl-C, or `s` | Graceful stop: writes `sddp_stop_request.json` (atomic, mode 0600); SDDP / cascade finish the current iteration and save cuts; a monolithic solve interrupts the running LP / MIP and keeps its incumbent |
| 2nd Ctrl-C, or `q` | Terminate gtopt (SIGTERM); the dashboard shows "stopping…" |
| 3rd Ctrl-C | Kill gtopt (SIGKILL); also sent automatically 10 s after an unanswered SIGTERM |
| SIGTERM to run_gtopt | Forwarded to gtopt, same SIGKILL fallback |

With `--attach`, `q` detaches and leaves gtopt running.

**From another shell or an agent** — `run_gtopt --stop`:

```bash
run_gtopt --stop <output_dir|case_dir|pid>      # request + wait for the end
run_gtopt --stop <output_dir> --stop-wait 600   # wait at most 10 min (exit 3)
run_gtopt --stop <output_dir> --stop-wait 0     # request only
```

It writes `<output>/sddp_stop_request.json` the way gtopt trusts it by
default (`sddp_options.api_stop_auth = owner`: an own regular file, no
symlink, mode 0600, written atomically), prints the status while the run
winds down and returns when `solver_status.json` reports a terminal
status; then it removes the request so the next run in that directory is
not stopped.  Nothing is written when the run already ended.  Exit codes:
`0` ended (or request written with `--stop-wait 0`), `1` the file could
not be written, `2` unknown target, `3` timeout.  A hand-made stop file
be your own regular file (plain `touch` works under a 002 umask when the
group is your own primary group; `0600` always works): under the default
policy a world-writable file, a file writable by another group, a symlink
or a file of another user is ignored with a warning.  `kill -TERM <pid>` once
is the signal equivalent.  See
[usage.md](usage.md#stopping-a-run-gracefully-stop-file).

`run_gtopt --list` shows the runs of every host that shares the home
(NFS): registry entries are `<pid>@<host>`, and entries of another host
are listed (`[host NAME]`) but never pruned, since their pid cannot be
probed from here.

### Exit status

| Code | Meaning |
|------|---------|
| 0 | gtopt succeeded (also after a graceful stop or at the SDDP iteration limit; the banner says whether the run converged) |
| 1 | gtopt: non-optimal solution or CLI error |
| 2 | gtopt: input error; run_gtopt: usage error, missing binary, failed pre-flight checks or JSON sanitizing; `--attach` with no unique target |
| 3 | gtopt: internal error |
| 4 | only with `--fail-on-not-converged`: gtopt exited 0 but SDDP did not converge |
| N | a converter's (`plp2gtopt` / `plexos2gtopt`) non-zero exit code |
| 127 | the gtopt binary could not be started |
| 128+N | gtopt was killed by signal N (134 SIGABRT, 137 SIGKILL / out of memory, 139 SIGSEGV, 143 SIGTERM); Ctrl-C before gtopt starts exits 130 |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `CASE` (positional) | CWD | PLP / PLEXOS directory, GTOpt directory, or JSON file |
| `-t, --threads N` | CPU count | Solver threads, written to `solver_options.threads` in the sanitized JSON |
| `--solver NAME` | gtopt's choice | LP solver plugin, forwarded as `gtopt --solver NAME` (a `--solver` after `--` wins) |
| `-C, --compression CODEC` | gtopt's default | Output compression; only set when given (an unsupported codec for CSV output is dropped with a warning) |
| `--convert-dir DIR` (`-o`, `--output-dir`) | — | Output directory of the PLP / PLEXOS **conversion** (the solve output is gtopt's `-d`, pass it after `--`) |
| `--plp-args ARGS` | — | Extra arguments for `plp2gtopt` (quote the whole string) |
| `--plexos-args ARGS` | — | Extra arguments for `plexos2gtopt` (quote the whole string) |
| `--check / --no-check` | enabled | Run the pre-flight checks and `check_lp`; `check_output` runs either way |
| `--skip-all-checks` | off | The old `--no-check`: skip every check, `check_output` included (logs a warning) |
| `--strict` | off | Abort on any pre-flight warning |
| `--check-workers N` | auto | Workers of the pre- / post-flight checks and of `check_output`; `1` = serial (see [Check workers](#check-workers---check-workers)) |
| `--enable-check NAME` | — | Run only the named check(s) (repeatable; replaces the default set; `check_output` still runs) |
| `--disable-check NAME` | — | Skip a check (repeatable); `check_output` logs a warning |
| `--list-checks` | — | Table of checks with stage and default, then exit |
| `--list` | — | List live gtopt runs and exit |
| `--attach [PID\|PATH]` | — | Attach the dashboard to a running gtopt; without an argument, the only live run |
| `--convert-only` | off | Convert the case but do not run gtopt |
| `--export-json FILE` | — | Write the sanitized planning JSON to FILE and keep it |
| `--export-provenance MODE` | `derived` | Certified case + `--export-json`: `derived` writes `FILE`'s `.derived.json`; `none` writes the plain copy only |
| `--dry-run` | off | Print the sanitize changes and the exact gtopt command line |
| `--log-level LEVEL` | `INFO` | `DEBUG`, `INFO`, `WARNING`, `ERROR` (`-l` is a deprecated alias) |
| `--ui {auto,tui,plain}` | `auto` | Dashboard or line-oriented output |
| `--no-tui`, `--plain` | — | Same as `--ui plain` |
| `--no-color` | off | Disable colour (also `NO_COLOR`) |
| `--ascii` | auto | ASCII-only dashboard (also `GTOPT_TUI_ASCII=1`) |
| `--fail-on-not-converged` | off | Exit 4 when SDDP did not converge |
| `--stage`, `--cuts-from`, ... | `all` | Staged SDDP -> MIP runs, see [above](#staged-sddp---mip-runs---stage) |
| `--market NAME` (`--price-convention`) | `default` | Market price convention preset; passes gtopt `--price-convention` (see [above](#market-conventions-and-final-analyses---market---postproc)) |
| `--pricing-mode MODE` | preset | `fixed`, `relaxed`, `fast_start`; forwarded as gtopt `--pricing-mode`, wins over `--market` |
| `--cmg-level {block,stage}` | `block` | Time aggregation of the reported CMg |
| `--postproc LIST` | `cmg,emissions` (+`marginal` for `cl`) | Final-output analyses: `cmg`, `emissions`, `marginal`, `all`, `none` |
| `--no-postproc` | — | Same as `--postproc none` |
| `--list-markets` | — | Table of market presets, then exit |
| `-V, --version` | — | Print version and exit |
| `-- [ARGS]` | — | Pass the remaining arguments to the gtopt binary |

---

## gtopt_check_json

Validates **GTOpt JSON planning files** and reports potential issues.  Also
serves as a quick system/simulation statistics tool (similar to
`gtopt --stats`).

### Basic usage

```bash
# Validate a JSON case and report issues
gtopt_check_json cases/ieee_9b/ieee_9b.json

# Print system/simulation statistics only (no validation)
gtopt_check_json --info cases/ieee_9b/ieee_9b.json

# Show detailed simulation structure (scenarios, stages, phases, apertures)
gtopt_check_json --show-simulation cases/sddp_hydro_3phase/sddp_hydro_3phase.json

# Validate multiple JSON files (merged before checking)
gtopt_check_json system.json overrides.json

# Run interactive configuration setup
gtopt_check_json --init-config
```

### Validation checks

The tool runs configurable checks organized by severity:

| Severity | Color | Meaning |
|----------|-------|---------|
| **CRITICAL** | Red | Issues that will likely cause solver failure |
| **WARNING** | Yellow | Potential problems or suboptimal configurations |
| **NOTE** | Cyan | Informational observations |

Individual checks can be enabled/disabled via `--init-config` or the
configuration file (`~/.gtopt.conf`).

The `schema_keys` check walks the case against a snapshot of gtopt's C++
JSON contract (`scripts/gtopt_shared/data/json_contracts.json`, generated
from `include/gtopt/json` by `python -m gtopt_shared.json_contracts
--update`).  Every key gtopt's strict parser would reject — a typo, a
removed field such as `Battery.gcost`, or a model option written directly
under `options` instead of `options.model_options` — is **CRITICAL**;
naming-dialect aliases (accepted by gtopt) are reported as a **NOTE**.

The `future_cost_aliases` check validates the FutureCost element
(`system.future_cost_array`): every deprecated boundary-cut key
(`sddp_options.boundary_*`, `monolithic_options.boundary_*`,
`simulation.boundary_cuts_file` / `boundary_cuts_valuation`) is reported
as a **WARNING** naming its FutureCost replacement (or noting that the
declared method ignores it), and the same field given with different
values is **CRITICAL** — gtopt rejects such a case at load.  Rewrite old
cases with `python tools/migrate_future_cost.py FILE...`.

### Exit codes

| Code | Meaning |
|------|---------|
| `0` | OK — no critical issues (warnings/notes may be present) |
| `1` | Critical issues found |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `json_files` (positional) | — | Path(s) to GTOpt JSON case files |
| `--info` | off | Print system/simulation statistics and exit |
| `--show-simulation` | off | Print detailed simulation structure |
| `--config PATH` | `~/.gtopt.conf` | Path to configuration file |
| `--init-config` | off | Run interactive configuration setup |
| `--no-color` | off | Disable colored output |
| `--show-config` | off | Print the active configuration and exit |
| `-q, --quiet` | off | Only warnings and critical findings |
| `-l, --log-level LEVEL` | `WARNING` | Logging verbosity |
| `--ai` / `--no-ai` | from config | Send the report to an AI provider for a diagnosis |
| `--ai-provider PROVIDER` | `claude` | `claude`, `openai`, `deepseek` or `github` |
| `--ai-model MODEL` | provider default | Model name override |
| `--ai-prompt PROMPT` | built-in | Custom prompt template; must contain a `{report}` placeholder |
| `--ai-key KEY` | environment | API key override (else the provider's environment variable) |
| `-V, --version` | — | Show version and exit |

---

## gtopt_check_lp

Diagnoses **infeasible LP files** generated by the GTOpt solver.  Combines
static analysis, local IIS (Irreducible Infeasible Subsystem) solvers, and
optional NEOS remote analysis to pinpoint the root cause of infeasibility.

gtopt compresses every LP / MPS file it writes (`--lp-file`, `--lp-only`,
`lp_debug`, the SDDP `error_*.lp` dumps and the dumps under
`<log_directory>/aperture_failures/` and
`<log_directory>/infeasibility_loops/`): `<stem>.lp.zst` by default,
`<stem>.lp.gz` with `lp_compression=gzip`, plain `<stem>.lp` only with
`lp_compression=none`.  `gtopt_check_lp` reads all three directly (it
decompresses to a temporary file when an external solver needs a plain
one), and a path given as `error_0.lp` falls back to `error_0.lp.zst` /
`.lp.gz` when the plain file does not exist.  To get a plain file for
another tool: `zstd -d error_0.lp.zst` (or `gunzip error_0.lp.gz`).

### Basic usage

```bash
# Analyze an LP file as gtopt writes it (zstd, the default)
gtopt_check_lp error_0.lp.zst

# Analyze a gzip-compressed (lp_compression=gzip) or a plain LP file
gtopt_check_lp error_0.lp.gz
gtopt_check_lp error_0.lp

# Auto-find the newest error*.lp[.zst|.gz] in the current directory
gtopt_check_lp --last

# Static analysis only (no solver invocation)
gtopt_check_lp error_0.lp --analyze-only

# Use a specific solver
gtopt_check_lp error_0.lp --solver coinor

# Submit to NEOS remote server (requires email)
gtopt_check_lp error_0.lp --solver neos --email user@example.com

# Run interactive configuration setup
gtopt_check_lp --init-config
```

### Analysis pipeline

1. **Static analysis** — parses the LP file directly:
   - Variables with conflicting bounds (`lb > ub`)
   - Empty or fixed constraints
   - Numerical range issues (very large/small coefficients)
   - Duplicate constraint names
   - Problem statistics (rows, columns, non-zeros)

2. **Local IIS finding** — tries available solvers in order:
   CPLEX → HiGHS → COIN-OR CLP → CBC → GLPK

3. **NEOS remote analysis** — submits to https://neos-server.org via XML-RPC
   using CPLEX (requires email)

4. **AI diagnostics** *(opt-in, `--ai`)* — expert infeasibility diagnosis
   from Claude, OpenAI, DeepSeek, GitHub Models, or a local server.  Off by
   default: it runs only when `--ai` is passed explicitly.  Having an API
   key in the environment (or `ai_enabled = true` in `~/.gtopt.conf`) never
   enables it.  When enabled, the analysis report — including constraint
   and variable names from your model — is sent to the selected provider.

### Quiet mode

When called with `--quiet` (used automatically by the `gtopt` binary and
`run_gtopt`), the tool never fails (always exits 0), never prompts for
input, and handles all errors gracefully with warnings.

The automatic runs by `gtopt` and `run_gtopt` also pass `--no-neos` and
`--no-ai`: an LP of your case is never sent to the public NEOS server or
to an AI provider unless you run `gtopt_check_lp` yourself and ask for it.

### Solver timeout

Each solver may run `--timeout` seconds (config key `timeout` in
`[gtopt_check_lp]`; default **7200 s = 2 h**, since proving a MIP
infeasible and refining the conflict on a real day LP takes 30-60+
minutes).  Values below 1 are rejected; values above 7 days are clamped
with a warning (larger ones used to crash with `OverflowError`).  No
solver path applies a smaller hidden cap.

A solver that hits the budget is killed (the binary runners) or
cancelled (highspy gets `time_limit` and `cancelSolve()`), and is
reported as

```text
CPLEX stopped by timeout after 7200 s (--timeout); no conflict/IIS obtained. Re-run with a larger --timeout.
```

never as a solver error or an infeasibility verdict.  A final "Solver
timeout" section closes the console output and the `--output` report,
also when fallback solvers ran afterwards.  The NEOS request and AI HTTP
timeouts are separate network timeouts and are not changed by
`--timeout`.

An existing `~/.gtopt.conf` written by `--init-config` with the old
`timeout = 5` keeps that value: edit it or re-run `--init-config`.

### Presolve and parallel barrier

Presolve stays **on**: CPLEX detects the infeasibility quickly and the
conflict refiner still reports rows of the original model.
`--no-presolve` restores the old behaviour (CPLEX `set preprocessing
presolve n`, also in the NEOS script; HiGHS `presolve=off`; CLP/CBC
`presolve off`).

The CPLEX script solves with parallel barrier: `set threads N`
(`--threads N`, default 0 = automatic, all cores), `set lpmethod 4` and,
for MIP inputs, `set mip strategy startalgorithm 4` (root relaxation by
barrier).  An explicit `--algo primal|dual|default` overrides both.
highspy gets `threads` when N > 0; the HiGHS binary, CLP/CBC and NEOS do
not take it.

### Exit codes

| Code | Meaning |
|------|---------|
| 0 | analysis done (always 0 with `--quiet`) |
| 1 | fatal error (LP file missing, static analysis failed) |
| 2 | invalid command line |
| 3 | a solver stopped by timeout: its conflict/IIS is missing; re-run with a larger `--timeout` |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `LP_FILE` (positional) | — | Path to LP file (`.lp.zst` as gtopt writes it by default, `.lp.gz`, `.lp.gzip`, plain `.lp`; `.mps` likewise); several files are checked one after the other, or `--workers` at a time |
| `--workers N` | auto | Several `LP_FILE`s: N worker processes, each report printed whole in argument order; `--threads 0` becomes `cores / N` per file; `--output R.txt` writes `R.<lp name>.txt` per file; exit code 1 if any file failed, else 3 if any solver timed out; `1` = one after the other; default `$GTOPT_CHECK_WORKERS`, else every core gtopt detects |
| `--last` | off | Auto-find newest `error*.lp`, `error*.lp.zst` or `error*.lp.gz` |
| `--analyze-only` | off | Static analysis only, no solver |
| `-q, --quiet` | off | Non-failing quiet mode |
| `--solver SOLVER` | `all` | Solver strategy: `all`, `auto`, `cplex`, `highs`, `coinor`, `glpk`, `neos` |
| `--timeout SECONDS` | `7200` | Time budget of each solver (1 s .. 7 days; larger values clamped) |
| `--algo {default,primal,dual,barrier}` | `barrier` | LP algorithm for COIN-OR (CLP/CBC) and CPLEX (set by the gtopt binary) |
| `--optimal-eps EPS` | solver default | Optimality (dual) tolerance for COIN-OR and CPLEX (set by the gtopt binary to match its own) |
| `--feasible-eps EPS` | solver default | Feasibility (primal) tolerance for COIN-OR and CPLEX |
| `--barrier-eps EPS` | solver default | Barrier convergence tolerance for COIN-OR and CPLEX |
| `--threads N` | `0` | CPLEX / highspy threads (0 = automatic, all cores) |
| `--no-presolve` | off | Disable solver presolve before the conflict / IIS run |
| `--no-neos` | off | Skip NEOS submissions |
| `--email EMAIL` | — | Email for NEOS submissions |
| `--solver-url URL` | `https://neos-server.org:3333` | XML-RPC endpoint of a NEOS-compatible server (config key `neos_url`) |
| `--output FILE` | — | Write report to file (ANSI codes stripped) |
| `--full` | off | Print every solver output line instead of the last 30 per solver |
| `--no-color` | off | Disable ANSI colours |
| `-v, --verbose` | off | Verbose logging |
| `-l, --log-level LEVEL` | — | Logging verbosity; overrides `--verbose` |
| `--config FILE` | `~/.gtopt.conf` | Config file path (section `[gtopt_check_lp]`) |
| `--init-config` | off | Interactive config wizard |
| `--no-setup` | off | Skip the interactive first-run setup even when no config file exists (automated pipelines) |
| `--show-config` | off | Print the active configuration (file + CLI overrides) and exit |
| `--benchmark` | off | Benchmark mode: solve the LP with every available solver, dual and barrier, threads 0 / 2 / 4, and print a timing table instead of the infeasibility analysis |
| `--ai` / `--no-ai` | on when an API key is available | Send the report to an AI provider for a diagnosis |
| `--ai-provider PROVIDER` | `claude` | `claude`, `openai`, `deepseek`, `github` or `local` |
| `--ai-model MODEL` | provider default | Model name override |
| `--ai-prompt PROMPT` | built-in | Custom prompt template; must contain a `{report}` placeholder |
| `--ai-key KEY` | environment | API key override (else the provider's environment variable) |
| `--version` | — | Show version and exit |

---

## gtopt_check_output

Validates and analyzes **GTOpt solver output** for completeness and
correctness.  Auto-discovers results and JSON files in a case directory.

### Basic usage

```bash
# Analyze output in a case directory
gtopt_check_output cases/ieee_9b

# Explicit paths to results and JSON
gtopt_check_output -r output/ -j ieee_9b.json

# Quiet mode — only show warnings and critical findings
gtopt_check_output cases/ieee_9b --quiet

# Run interactive configuration setup
gtopt_check_output --init-config
```

### Checks performed

- **Output completeness** — verifies expected output files exist
  (`solution.csv`, `generation_sol`, `balance_dual`, etc.)
- **Load shedding analysis** — detects unserved energy in `fail_sol`
- **Generation/demand balance** — validates energy conservation
- **Line congestion ranking** — identifies most congested transmission lines
- **LMP statistics** — locational marginal price analysis
- **Negative bus duals** — count and share of the (bus, block) cells and
  bus-hours with a negative price, min / mean / p50 / p95, the top-N
  buses and a scenario / stage breakdown, from one pass over
  `Bus/balance_dual`.  Solver noise and prices above -0.01 USD/MWh are
  counted apart.  **Any** negative bus-hour is a WARNING by default
  (`--neg-dual-warn-share 0`; `0.01` restores the old 1 % limit).
  Negative prices are never clipped to 0.  One line per **cause** (line
  limit, user constraint, flowgate, overload, marginal losses, energy
  surplus, unexplained) follows, with bus-hours, MWh, USD and the action: see
  [output checks](output-checks.md#negative-prices)
- **Negative-dual attribution** (default on, `--no-neg-dual-attribution`
  skips it) — every negative (bus, block) cell goes to one class:
  - **A, KVL angular coupling** (a known, open source): Kirchhoff on
    (`use_kirchhoff`, not `use_single_bus`) and, in the same block, a
    line on a loop (not a bridge of the planning graph) in the bus's
    connected component at its thermal limit with a nonzero limit dual
    (`Line/flow_cost`, `Line/{thermal,capacity}{p,n}_dual` or a
    rating-part dual), confirmed by `|flow| ≥ tmax` when `Line/flow_sol`
    and a scalar `tmax` are known.  Without any limit-dual stream the
    flow-at-`tmax` test is used alone.  Lists the congested looped lines.
  - **B, other (actionable)**, with the binding element: battery or
    converter-generator discharge (`storage`), a generator with
    `gcost < 0` producing (`negative-cost injection`), a binding
    `UserConstraint/constraint_dual` whose expression names an element
    at the bus (`user constraint`), a binding flowgate with a line at
    the bus (`flowgate`), a producing generator whose reserve
    zone requirement binds, or that the `output_min` of its reserve holds
    up (`reserve-driven must-run`), a generator at
    its minimum output (`must-run / pmin`), any other producing generator
    (`forced output`: another row holds it), and,
    when there is no KVL evidence, a loss booked on an incident line
    (`loss segments`).  A direct B cause wins over the KVL condition;
    such cells are counted as `also KVL-coupled`.
  - **unattributed**: neither.

  gtopt does not write the duals of the KVL angle rows (`Line` theta
  rows); under Kirchhoff they are equalities and always active, so A is
  inferred from the congested loop.  Per (scene, phase) partition only
  the negative cells are read first; the other streams are read for the
  partitions with a negative cell and only for the elements at, incident
  to or looped near the negative buses.  The A / B / unattributed lines
  are detail (INFO) when the causes are available
- **Fictitious losses** (`fictitious_losses`) — one finding with the MWh
  and USD of the losses that negative prices pay for, the worst line and
  the cause; the three checks of the loss below are its detail
  ([output checks](output-checks.md#fictitious-losses))
- **Loss thermal cost exposure** (`loss_thermal_cost_exposure`) — residual
  exposure of the default loss guard (`tangent_signed_flow` with
  `loss_thermal_cost` c_th = 0.1 USD/MWh).  A (line, block) cell is *exposed*
  when the sum of the two prices is negative
  and `c_th < ½·|λ_a + λ_b|`: there the guard does not rule out loss
  arbitrage or phantom flow.  `linear` / `piecewise_direct` count with
  c_th = 0 (no loss column); the SOS2 λ-form is never exposed.  Reports the
  count and % of line-hours, a per-loss-mode breakdown, the worst lines
  (worst `λ_a + λ_b` and the c_th that would close it), and whether the
  exposure is *realised*: loss above the loss model of the line beyond
  `1e-3 MW + 5 %` (plus what the pieces of the model book above its curve), idle-line loss, and phantom bidirectional
  flow.  Status `OK` / `EXPOSED` (INFO) / `WARN` (realised) / `not
  available`.  One streaming pass over the written `Bus/balance_dual`,
  `Line/flow_sol`, `Line/loss_sol`, one (scene, phase) partition at a
  time; nothing is re-solved.  Missing streams are reported as `not
  available`: `Bus/balance_dual` needs `dual` and the Line streams need
  `sol` in `--write-out` (both in the default); `Line/flown_sol`
  (phantom flow) is opt-in with `--write-out ...,extras:Line`.  `--no-loss-thermal-cost-exposure` skips it
- **Battery simultaneity** (`battery_simultaneity`) — battery
  blocks that charge and discharge at once: `min(p_c, p_d) > tol`
  (`--battery-simultaneity-tol`, default `1e-4` MW) from
  `Battery/finp_sol` and `Battery/fout_sol`.  Per battery: flagged
  blocks, MWh cycled (`min(p_c, p_d)·Δt`), MWh burned
  (`min(p_c, p_d)·Δt·(1/η_out − η_in)`, scalar efficiencies, else 1),
  and the lowest `Bus/balance_dual` at the battery bus (its own `bus`,
  else the bus of its converter's generator).  Status `OK` / `TIES`
  (INFO: no flagged block at a negative price, a degenerate LP tie) /
  `WARN` (a flagged block at a negative bus price: the battery is paid
  to burn energy; fix with `Battery.commitment` or
  `model_options.battery_energy_envelope`) / `not available`.  One
  streaming pass, one (scene, phase) partition at a time;
  `--no-battery-simultaneity` skips it
- **Cost breakdown** — dispatches by generator cost tier
- **Loss arbitrage** — per-line phantom circulation, loss inflation and
  idle-line loss, with a `loss_thermal_cost` override snippet
  (`--emit-overrides`)
- **Loss thermal cost acceptance** — `loss_thermal_cost` (c_th, loss thermal cost, default 0.1 USD/MWh) keeps
  fictitious losses unprofitable only while every bus price stays at or
  above `−c_th`.  Each bus-hour below `−c_th` of its lossy lines has a line
  `loss thermal cost invalidated: bus B block H lambda=λ < -thermal_cost=-c, excess loss X
  MW on <lines>`, where `X` is the booked loss beyond `(R/V²)·f²`
- **Transmission losses** — total losses estimated two ways (energy
  balance closure Σ generation − Σ load, and the sum of `Line/loss_sol`);
  the gap is storage internal losses plus numerical residue
- **Battery and reservoir levels** — `Battery/energy_sol` outside
  `emin` / `emax`, and negative `Reservoir/energy_sol` values
- **Renewable curtailment** — spilled energy per generator profile
  (`GeneratorProfile/spillover_sol`), top-N profiles by MWh
- **Seepage floor** — (scenario, stage) cells where a seepage row is what
  holds the reservoir volume up (an implied minimum volume above `emin`
  when the seepage constant is negative), or, under the default
  `seepage_mode = max_of_lines`, where the seepage flow sits above its
  piecewise envelope because the water has no value there.  Skipped,
  with a reason, when the output has no seepage duals or no
  `efin` / `eini` solution

Every finding is classified CRITICAL, WARNING or INFO; `--quiet` shows
only the first two, and `--summary-json` writes the counts and each
check's status for scripts and CI.

### Sealed outputs (confidential market mode)

A run with sealed inputs seals its price-revealing outputs
(`<file>.gtseal`: every reduced cost, every dual but the Bus and Line
duals, the clearing price and the payments) or omits them
(`confidential_audit: omit`); with `encrypt_outputs` every output is
sealed ([encrypted inputs](security/encrypted-inputs.md), §5 / §6).
Confidential mode is detected from the output itself: a sealed file at
the top of the output directory, `solution.csv` with `obj_value`
blanked, a run manifest listing `+gtseal:` inputs, or a sealed public
stream (`Bus/balance_dual`); `encrypt_outputs`, `confidential_audit`
and `publish_requirement_dual` come from the planning options.

- **With the key** (`--decrypt-key-file FILE`, else
  `$GTOPT_DECRYPT_KEY_FILE`; the file is read like gtopt does: owner
  only, `0600` / `0400`, no symlink; the key itself is never accepted on
  the command line): every sealed table is decrypted **in memory**, its
  role checked (`output:<path relative to the output directory>`, so a
  renamed or swapped file is refused) and parsed from the buffer
  (Parquet / Arrow CSV, also `.csv.zst` / `.csv.gz`); no plaintext temp
  file is written.  A sealed planning file (`planning.json.gtseal`) is
  read the same way.  A key that is not a recipient of the sealed
  outputs is an error (exit 2) naming the key ids, never a traceback.
  Sealed streams are read whole (not streamed per partition):
  confidential runs are monolithic market cases.
- **Without the key**: every check whose inputs are plaintext runs
  (in confidential mode without `encrypt_outputs` that includes the
  bus-dual negatives and the line flows); each stream a check needed
  but could not read gives a WARNING `SKIPPED <checks>: <stream>
  sealed, no --decrypt-key-file [<files>]` (or `omitted in
  confidential mode`, or `cannot decrypt: …`).  Nothing is skipped
  silently and ciphertext never crashes the tool.  The negative-dual
  attribution does not guess: a cell a sealed / omitted stream could
  decide (a reserve-zone generator while the `ReserveZone` duals are
  sealed, a sealed user constraint at the bus, a sealed limit dual) is
  counted as `unattributed (sealed inputs)`.
- **What check_output prints and writes**: in confidential mode no
  value read from a sealed file is shown in the clear.  A check that
  read a decrypted price-revealing stream has its findings replaced by
  `<check>: values redacted (confidential mode: computed from sealed
  …)` and its indicator dropped; only the negative-dual attribution
  keeps its text, as it uses the reserve / user-constraint / reduced-cost
  streams as a yes / no binding signal and prints bus LMPs and element
  names only.  Bus LMPs and line flows are printed (they are public).
  **Under `encrypt_outputs`** (every output sealed) the rule is
  stricter: no dual or reduced-cost value at all reaches stdout, the
  logs or an unsealed summary, the Bus and Line duals included.  The
  negative-dual report then prints averages only — the
  duration-weighted mean LMP over the negative bus-hours and the system
  mean LMP — with the counts and shares of negative bus-hours and the
  bus names (per bus: share of hours negative and cell count, no LMP);
  the most negative LMP, its bus, the per-bus minima and the
  quantiles are dropped.  `lmp_stats` prints the mean only.  Binding
  reserve zones and user constraints may be named (with counts); every
  other check that read a dual is redacted.  The full statistics stay in
  the sealed summary.  Plaintext and confidential runs without
  `encrypt_outputs` are unchanged.
  With `encrypt_outputs` and the key, `--summary-json FILE` writes
  `FILE.gtseal`, sealed to exactly the recipients of the run's sealed
  outputs (the operator key and the `integrity_options.seal_recipients`
  public key files, matched to the key ids of a sealed output header);
  when one recipient cannot be resolved a REDACTED plaintext summary
  (counts and per-check status only) is written instead.  Read the
  sealed summary with `gtopt-seal decrypt --key operator.key`.

### Parallel checks (`--workers`)

`--workers N` runs the analysis on N workers; `--workers 1` is the
serial code path of old.  The output is the same for every N: stdout,
the `--summary-json` file and the exit code are byte-identical to the
serial run, because the results are merged in a fixed order (check
order, then (scene, phase) partition order) and the float sums of the
attribution are replayed term by term in that order.

- **Independent checks: threads.**  The checks share the planning dict
  in memory and, with a decrypt key, read sealed streams decrypted in
  memory; their work is pyarrow scans and Arrow / NumPy kernels, which
  release the GIL.  Each check reads under its own copy of the
  sealed-output context, folded back in check order, so redaction and
  the `SKIPPED` lines are unchanged.
- **Partitions of the streaming checks: processes.**  The negative-dual
  attribution, the loss thermal cost exposure and the battery simultaneity read
  one (scene, phase) partition at a time; their per-partition work is
  pandas merges, groupbys and row loops that hold the GIL.  The
  partitions are cut into contiguous chunks, computed by worker
  processes and folded in partition order with the serial code (the
  attribution replays its float sums term by term).  With a decrypt key
  the chunks run on **threads** instead: the key bytes never leave the
  process, are never pickled and never logged.

Default `auto`: `$GTOPT_CHECK_WORKERS` (`N` or `auto`), else every core
gtopt itself would use: the physical cores of the
`/sys/devices/system/cpu` topology (distinct package / core ids, as
gtopt's `physical_concurrency()`), restricted to the CPUs of the
process affinity mask (`taskset`), else the logical CPU count.  gtopt
does not read a cgroup `cpu.max` quota, so neither does this.  The
partition pools run inside their checks while other checks are still
running, so with N workers more than N tasks can be busy for a while.

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `CASE_DIR` (positional) | CWD | Case directory (auto-discovers JSON and results) |
| `-r, --results-dir DIR` | — | Explicit results directory |
| `-j, --json-file FILE` | — | Explicit planning JSON file |
| `--no-color` | off | Disable colored output |
| `-q, --quiet` | off | Only show warnings and critical findings |
| `-l, --log-level LEVEL` | `WARNING` | Verbosity: `DEBUG`, `INFO`, `WARNING`, `ERROR` |
| `--emit-overrides [FILE]` | — | Write a `loss_thermal_cost` override snippet for the lines flagged by the loss-arbitrage check (stdout without FILE); merge, re-solve and re-check |
| `--loss-tol TOL` | `1e-3` | Loss-arbitrage detection tolerance (MW per block) |
| `--circulation-factor K` | `3.0` | Phantom circulation when `flow_p + flow_n > K·|net flow|` |
| `--neg-dual-tol TOL` | derived | A bus dual is negative when below `-TOL` USD/MWh; default: below -0.01 USD/MWh and the dual tolerance of the solver ([output checks](output-checks.md#negative-prices)) |
| `--neg-dual-warn-share SHARE` | `0` | WARN above this share of bus-hours negative; `0`: any negative bus-hour warns, `0.01`: the old 1 % threshold |
| `--neg-dual-warn-pct PCT` | — | The same threshold as a percentage (exclusive with `--neg-dual-warn-share`) |
| `--neg-dual-top N` | `10` | Buses / scenario-stage groups listed |
| `--no-neg-dual-stats` | off | Legacy: bare negative-LMP count in `lmp_stats` only |
| `--no-neg-dual-attribution` | off | Skip the A (KVL) / B (other) split of the negative duals |
| `--no-loss-thermal-cost-exposure` | off | Skip the residual `loss_thermal_cost` exposure check |
| `--no-battery-simultaneity` | off | Skip the battery simultaneous charge/discharge check |
| `--battery-simultaneity-tol MW` | `1e-4` | `min(p_c, p_d)` above which a battery block is simultaneous |
| `--summary-json FILE` | — | Write finding counts, per-check status and the `negative_duals` / `loss_thermal_cost_exposure` / `battery_simultaneity` / `sealed_outputs` indicators as JSON (sealed as `FILE.gtseal` under `encrypt_outputs`, see above) |
| `--decrypt-key-file FILE` | `$GTOPT_DECRYPT_KEY_FILE` | Operator secret key file of a confidential-market run: sealed outputs are decrypted in memory; without it those checks are `SKIPPED` |
| `--workers N` | auto | Checks (threads) and the partitions of the streaming checks (processes; threads with a key) on N workers; `1` = serial; same output for every N (see [Parallel checks](#parallel-checks---workers)) |
| `--config FILE` | `~/.gtopt.conf` | Config file path |
| `--init-config` | off | Initialize config section |
| `-V, --version` | — | Print version and exit |

`gtopt_check_output --numerics` is a separate mode, the numerical-stability
monitor: it optionally runs gtopt on a case (`--gtopt`, `--case-json`),
then compares the solution's `kappa`, the solver's numerical warnings, the
coefficient ranges of the written LPs and of the SDDP cuts with a baseline
file (`--case`, `--solver`, `--work-dir`, `--baselines`;
`--update-baselines` rewrites it).  Exit code 0 pass, 1 regression, 77
skipped.  See [Numerical stability](numerical-stability.md).

---

## gtopt_check_solvers

Discovers and validates **GTOpt LP solver plugins** by running a built-in
test suite against each available solver.  Useful for quickly verifying that
solver backends (CLP, CBC, HiGHS, CPLEX, …) are correctly installed and
produce correct results.

### Basic usage

```bash
# List all available LP solver plugins
gtopt_check_solvers --list

# Check all available solvers (default)
gtopt_check_solvers

# Check a specific solver
gtopt_check_solvers --solver clp

# Check multiple specific solvers
gtopt_check_solvers --solver clp --solver highs

# Use an explicit gtopt binary path
gtopt_check_solvers --gtopt-bin /opt/gtopt/bin/gtopt

# Run only a subset of built-in tests
gtopt_check_solvers --test single_bus_lp --test kirchhoff_lp

# Verbose output (show failure details)
gtopt_check_solvers --verbose
```

### Solver corpus

`--corpus` runs the small-case solver corpus
(`test/fixtures/solver_corpus/`) and prints a case x solver matrix with
xfail-style expectations (PASS / FAIL / XFAIL / XPASS / SKIP).  An XPASS
means a recorded solver bug looks fixed.  See
[Solver corpus](solver-corpus.md).

```bash
gtopt_check_solvers --corpus --solver all --json-out corpus.json
gtopt_check_solvers --corpus --case mip_uc_small --solver cuopt
gtopt_check_solvers --corpus --solver all --native   # + MPS cases via the solver CLIs too
```

### Built-in test cases

| Test name | Description | Expected status |
|-----------|-------------|-----------------|
| `single_bus_lp` | Single-bus copper-plate LP: 1 generator, 1 demand | 0 (optimal) |
| `kirchhoff_lp` | 4-bus DC OPF with Kirchhoff voltage-angle constraints | 0 (optimal) |
| `feasibility_lp` | Feasibility check: demand exactly at generator capacity | 0 (optimal) |

For each test the tool:
1. Writes the problem as a temporary GTOpt JSON file
2. Calls `gtopt <file> --solver <name>` with a per-test timeout
3. Reads `output/solution.csv` and validates `status` and `obj_value`

### Exit codes

| Code | Meaning |
|------|---------|
| 0 | All solvers and all tests passed |
| 1 | At least one test failed (or no solvers found) |
| 2 | Error: GTOpt binary not found or invalid path |

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `--list`, `-l` | off | List available solvers and exit |
| `--solver SOLVER`, `-s` | all | Solver to test (repeatable) |
| `--test TEST`, `-t` | all | Test case to run (repeatable; choices: `single_bus_lp`, `kirchhoff_lp`, `feasibility_lp`) |
| `--gtopt-bin PATH` | auto-detect | Path to the `gtopt` binary |
| `--timeout SECONDS` | `60` | Per-test timeout in seconds |
| `--no-color` | off | Disable colored output |
| `-v, --verbose` | off | Show failure details |
| `-V, --version` | — | Print version and exit |

### Binary discovery

The tool searches for the `gtopt` binary in this order:

1. `GTOPT_BIN` environment variable
2. `gtopt` on `PATH`
3. Standard build directories (`build/standalone/gtopt`, etc.)

---

## gtopt_compress_lp

Compresses **plain LP debug files** generated by the gtopt solver (when
`lp_debug=true` or `lp_only=true`, i.e. CLI `--lp-debug` / `--lp-only`,
with `lp_compression=none`).
Supports multiple compression
formats and integrates seamlessly with the solver's post-solve workflow.

gtopt itself compresses every LP / MPS file it writes by default
(`<stem>.lp.zst`; `<stem>.lp.gz` with `lp_compression=gzip`), so this
tool is only needed for plain files.  A file that already ends in a
compression suffix (`.zst`, `.gz`, `.gzip`, `.lz4`, `.bz2`, `.xz`,
`.lzma`) is left untouched and reported as already compressed (exit 0),
never compressed twice.  Read a compressed LP with `zstd -d file.lp.zst`
(`gunzip file.lp.gz`), or give it to `gtopt_check_lp` directly.

### Basic usage

```bash
# Compress an LP file
gtopt_compress_lp file.lp

# Use a specific compression codec
gtopt_compress_lp file.lp --codec zstd

# Quiet mode (non-interactive, never fails)
gtopt_compress_lp file.lp --quiet

# Show available compression tools
gtopt_compress_lp --list-tools

# Run interactive setup
gtopt_compress_lp --init-config
```

### Supported compressors

| Tool | Extension | Notes |
|------|-----------|-------|
| `zstd` | `.zst` | Recommended — fast with excellent compression ratio |
| `gzip` | `.gz` | Universally available |
| `lz4` | `.lz4` | Fastest compression/decompression |
| `bzip2` | `.bz2` | Best ratio for text files |
| `xz` | `.xz` | Excellent ratio, slower compression |
| `lzma` | `.lzma` | Similar to `xz` |

### Compression cascade

1. Codec hint from `--codec` (if provided and available)
2. Configured compressor from config file (`auto` → first available)
3. First available tool found on `PATH`
4. Skip compression (leave original unchanged)

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `FILE.lp` (positional) | — | LP file(s) to compress |
| `--init-config` | off | Run interactive setup wizard |
| `--list-tools` | off | Show available compression tools |
| `--quiet` | off | Non-interactive, never-fail mode |
| `--codec CODEC` | — | Codec suggestion: `gzip`, `zstd`, `lz4`, etc. |
| `--compressor TOOL` | — | Override configured compressor |
| `--config PATH` | `~/.gtopt.conf` | Config file path |
| `--no-color` | off | Disable coloured output |
| `--show-config` | off | Print the active configuration and exit |
| `-l, --log-level LEVEL` | `WARNING` | Logging verbosity |
| `-V, --version` | — | Show version and exit |

---

## gtopt_check_fingerprint

Computes, verifies, and compares **LP structural fingerprints** — a
SHA-256 hash of the sorted set of `(class, variable, context_type)` triples
that captures which types of LP variables and constraints exist, independent
of element counts.  See [LP Fingerprint](lp-fingerprint.md) for full details.

### Basic usage

```bash
# Compute fingerprint from an LP file
gtopt_check_fingerprint compute problem.lp -o fingerprint.json

# Verify an LP file against a golden fingerprint
gtopt_check_fingerprint verify --lp-file problem.lp --golden golden.json

# Compare two fingerprint JSON files (structural only, ignores stats)
gtopt_check_fingerprint compare --actual actual.json --expected golden.json
```

### Subcommands

| Subcommand | Purpose |
|------------|---------|
| `compute` | Parse an LP file and write a fingerprint JSON |
| `verify` | Parse an LP file and compare against a golden JSON |
| `compare` | Compare two fingerprint JSON files |
| `manifest verify\|show\|diff` | Re-hash the inputs of a run manifest (`gtopt_manifest.json`), summarise one, or diff two at input level |
| `values-check FP` | Check the value Merkle tree of a level >= 2 fingerprint JSON |
| `values-diff A B` | Name the elements whose values differ between two fingerprints |
| `reproduce A B` | Check that a re-run (output dir B) reproduced a run (A): same inputs and options, identical LP hashes, results within tolerance |
| `policy verify\|check\|init\|keyid` | Signed run policies (`gtopt --policy`) |
| `case verify\|inspect\|certify\|keygen` | Input-case credentials; the same commands as `gtopt-case` |

### Compute options

| Flag | Default | Description |
|------|---------|-------------|
| `LP_FILE` (positional) | — | LP file to parse (`.lp` format) |
| `-o`, `--output` | stdout | Output fingerprint JSON path |

### Verify options

| Flag | Default | Description |
|------|---------|-------------|
| `--lp-file` | — | LP file to parse |
| `--golden` | — | Golden fingerprint JSON to compare against |

### Compare options

| Flag | Default | Description |
|------|---------|-------------|
| `--actual` | — | Actual fingerprint JSON |
| `--expected` | — | Expected (golden) fingerprint JSON |

### Manifest, values and reproduce options

| Subcommand | Flag | Default | Description |
|------------|------|---------|-------------|
| `manifest verify` | `--rebase OLD=NEW` | — | Replace the recorded path prefix OLD by NEW (repeatable) |
| `manifest verify` | `--inputs-only` | off | Skip the gtopt binary and the solver plugins |
| `manifest verify` | `--check-outputs` | off | Also check `gtopt.manifest_id` in the Parquet outputs and the `solver_status.json` audit block next to the manifest |
| `manifest verify`, `reproduce` | `-v, --verbose` | off | List every item / check |
| `values-diff` | `--rounded` | off | Compare the 12-significant-digit digests (ignore last-bit noise) |
| `reproduce` | `--rtol RTOL` | `1e-6` | Relative tolerance of the results |
| `reproduce` | `--atol ATOL` | `1e-9` | Absolute tolerance of the results |
| `reproduce` | `--allow-input-changes` | off | Report input differences without failing |

### Policy options

| Subcommand | Flag | Default | Description |
|------------|------|---------|-------------|
| `policy verify`, `policy check` | `--pubkey FILE` | — | Approver's minisign public key file (never read from the run) |
| `policy verify`, `policy check` | `-P BASE64` | — | Approver's public key, base64 |
| `policy verify`, `policy check` | `--signature FILE` | `POLICY.minisig` | Detached minisign signature |
| `policy check` | `--manifest MANIFEST` | required | `gtopt_manifest.json` of the run |
| `policy check` | `--rehash` | off | Also re-hash every file the manifest lists (`manifest verify`) |
| `policy init` | `--from-manifest FILE` | required | `gtopt_manifest.json` the draft policy is made from |
| `policy init` | `--policy-id ID` | required | Identifier of the policy |
| `policy init` | `--description TEXT` | — | Free-text description |
| `policy init` | `--expires-at TIME` | — | Expiry, `YYYY-MM-DDTHH:MM:SSZ` (UTC) |
| `policy init` | `--pin-model-input` | off | Pin `model_input_hash` (the merged `gtopt_state.json`; it includes the input and output directories, so reruns must use the same paths) |
| `policy init` | `--min-input-verify {off,warn,strict}` | — | Add `integrity.min_input_verify`, the weakest accepted `integrity_options.input_verify` |
| `policy init` | `--pin-case-keys` | off | Pin the keys that signed the run's case credentials; a credential signed by any other key is refused |
| `policy init` | `-o, --output FILE` | stdout | Where to write the draft |
| `policy keyid` | `PUBKEY_FILE` (positional) | — | Print the key id of a minisign public key |

### Case credential options (`case` / `gtopt-case`)

`gtopt_check_fingerprint case ...` and the `gtopt-case` command are the
same tool ([certification spec](design/certification-spec.md)).

| Subcommand | Flag | Default | Description |
|------------|------|---------|-------------|
| `verify TARGET` | `--trust-dir DIR` | `$GTOPT_CASE_TRUST_DIR` / `$GTOPT_OUTPUT_TRUST_DIR` / `$GTOPT_RELEASE_TRUST_DIR` / `/etc/gtopt/*_keys.d` | Trusted `*.pub` keys (+ `revoked.list`) |
| `verify TARGET` | `--strict` | off | Exit 1 unless intact AND signed by a trusted key |
| `verify TARGET` | `--light` | off | Case: skip the data-table hashes (gtopt light tier) |
| `verify TARGET` | `--case DIR` | — | Output dir / cut file: the case dir holding the credential (a cut file's state units are checked against it) |
| `verify`, `inspect` | `--json` | off | Machine-readable report (`inspect`: the raw file) |
| `certify TARGET` | `--key KEY` | unsigned | minisign secret key (`gtopt-case keygen`) |
| `certify TARGET` | `--update` | off | Re-hash the inputs after a reviewed manual edit |
| `certify TARGET` | `--author NAME` | — | Editor name recorded by `--update` |
| `certify TARGET` | `--from-manifest FILE` | — | Pin the options and LP fingerprints of a reference run |
| `certify TARGET` | `--allow-cuts CSV [CSV ...]` | — | Boundary-cut files the case may load |
| `certify TARGET` | `--expires-at TIME` | — | UTC `YYYY-MM-DDTHH:MM:SSZ` expiry |
| `certify TARGET` | `--lp-only` | off | Pin the LP fingerprint of an LP-build-only gtopt run (files kept in `<case>/fingerprints`) |
| `certify TARGET` | `--gtopt BIN` | `$GTOPT_BIN` | gtopt binary for `--lp-only` |
| `certify TARGET` | `--level LEVEL` | — | Certification level recorded |
| `certify TARGET` | `--no-state-units` | off | Do not pin the units of the case's state variables |
| `keygen [NAME]` | `--dir DIR` | `~/.config/gtopt/keys` | Key directory (`NAME` = key file stem) |

Exit code 0 = match, 1 = structural mismatch.  The `stats` section
(element counts) is always ignored — only structural template and hash
are compared.

---

## gtopt_config

Unified **configuration management** library used by all GTOpt Python scripts.
Reads and writes a single INI-format configuration file shared across tools.

> `gtopt_config` is a library module, not a standalone command.  It is used by
> `gtopt_check_json`, `gtopt_check_lp`, `gtopt_check_output`, `run_gtopt`, and
> `gtopt_compress_lp`.

### Configuration file

Default location: `~/.gtopt.conf`.  The file uses INI format with a `[global]`
section for shared settings, per-tool sections, and a `[gtopt]` section for the
C++ binary:

```ini
[global]
ai_enabled  = false
ai_provider = claude
ai_model    =
color       = auto

[gtopt]
solver              = highs
algorithm           = barrier
threads             = 4
output-format       = parquet
output-compression  = zstd

[gtopt_check_json]
check_uid_uniqueness = true

[gtopt_check_output]
congestion_top_n = 10
```

The `[gtopt]` section provides default values for the C++ binary's command-line
options.  CLI flags always take precedence.  See [Usage
Guide](usage.md#configuration-file-gtoptconf) for the full list of supported
keys.

### Initializing configuration

Each tool that uses `gtopt_config` provides an `--init-config` flag that runs
an interactive setup wizard to create or update its section:

```bash
gtopt_check_json --init-config
gtopt_check_lp --init-config
gtopt_check_output --init-config
```

---

## gtopt_monitor

Interactive **solver monitoring dashboard** for GTOpt.  Polls the JSON status file
written by the GTOpt solver (SDDP or monolithic) and displays live charts in two
figure windows:

- **Figure 1** – Real-time charts: CPU load (%) and active worker threads vs
  wall-clock seconds.
- **Figure 2** – Iteration-indexed charts: objective upper/lower bounds per
  scene and convergence
  gap vs iteration number.

```bash
# Monitor the default output/solver_status.json
gtopt_monitor

# Specify a custom status file and polling interval
gtopt_monitor --status-file /path/to/solver_status.json --poll 2.0

# Headless mode (print to stdout, no GUI window)
gtopt_monitor --no-gui

# Query a planning option value
gtopt_monitor --get method --case-dir ./mycase
gtopt_monitor --get sddp_options.max_iterations --case-dir ./mycase
```

The tool exits when the solver reports "converged" or when you press Ctrl-C.

### Text mode output

In headless mode (`--no-gui`), the tool prints a summary table to stdout:

```text
[Time]  [Iter]  [LB]           [UB]           [Gap]      [Status]
  7.1s   45     12345.1234   12450.5678     0.008765   running
```

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `--status-file PATH` | `output/solver_status.json` | Path to solver status file |
| `--poll SECONDS` | `1.0` | Polling interval |
| `--no-gui` | off | Print to stdout instead of GUI windows |

### Reading the status file

`gtopt_monitor` (like `run_gtopt`) reads `solver_status.json` through
`gtopt_shared.status.read_status`: a regular file only (a FIFO or device
planted at the name never blocks it), at most 64 MiB
(`MAX_STATUS_BYTES`), parsed with `json` (never `eval` / `pickle`); a
half-written, malformed or oversized document is skipped until the next
poll.  gtopt writes the file with mode 0600 by default
(`sddp_options.api_status_mode`), so watch it as the user who runs the
solve, or set `api_status_mode = group` to let the file's group read it.
`gtopt_monitor` never writes a stop file; use `run_gtopt --stop`.

### The generic `progress` block

Besides the SDDP / monolithic members, `solver_status.json` may carry a
generic `"progress"` object that any long computation fills (a DAE /
time-domain integration, a sweep of cases, ...; C++ `StatusProgress` in
`include/gtopt/solver_status_document.hpp`).  It is written right after
`"status"` and only when the producer sets it, so every document without
it is byte for byte the former one.  Inside the block only the members
that are set are written:

| Member | Type | Meaning |
|--------|------|---------|
| `kind` | string (required) | what is progressing: `dae`, `sddp`, `sweep`, ... |
| `label` | string | current stage, e.g. `fault bus 7` |
| `unit` | string | unit of `t_start` / `t` / `t_end` / `step_size` (e.g. `s`) |
| `t_start`, `t`, `t_end` | number | continuous position: start, current, end |
| `done`, `total` | integer | discrete position: items finished / in all |
| `steps`, `rejected` | integer | accepted / rejected steps (cumulative) |
| `iterations` | integer | nonlinear iterations (cumulative) |
| `factorizations` | integer | matrix factorizations (cumulative) |
| `events` | integer | discrete events handled (cumulative) |
| `step_size` | number | last accepted step, in `unit` |
| `eta_s` | number | estimated wall-clock seconds to completion |

Non-finite numbers are left out (JSON has no `inf` / `nan`).  The
completed fraction is `(t - t_start) / (t_end - t_start)` (`t_start`
defaults to 0) when `t` and `t_end` are set, else `done / total`.

```json
{
  "version": 1,
  "elapsed_s": 42.0,
  "status": "running",
  "progress": {
    "kind": "dae",
    "unit": "s",
    "t": 2.5,
    "t_end": 10.0,
    "steps": 1500,
    "iterations": 4200,
    "eta_s": 126.0
  }
}
```

`gtopt_monitor --no-gui` prints the block as one line
(`dae  t=2.5/10 s  25.0%  steps=1500  iters=4200  ETA 2m06s`), on its own
for a document without `iteration`, else below the iteration line; the
GUI shows it in the title of the real-time figure.  The `run_gtopt`
dashboard adds a **Progress** panel (bar, counters, ETA).  The shared
readers are `status_progress`, `progress_fraction` and `format_progress`
in `gtopt_shared.status`.  A C++ producer fills
`SolverStatusDocument::progress` and publishes the document with
`write_solver_status_document(doc, path)` (atomic replace; no planning
header involved).

---

## gtopt_field_extractor

Extracts **field metadata** from GTOpt C++ headers and generates Markdown or
HTML documentation tables.  Parses `///< Description [units]` comments on
struct member declarations and produces a table with columns:
`Field`, `C++ Type`, `JSON Type`, `Units`, `Required`, `Description`.

Developer tool: it reads `include/gtopt/` from a source checkout, so it
is not installed as a command.  Run it from `scripts/`:

```bash
# Dump all element tables to stdout as Markdown
python -m gtopt_field_extractor

# Write full HTML reference to a file
python -m gtopt_field_extractor --format html --output INPUT_DATA_API.html

# Extract only Generator and Demand elements
python -m gtopt_field_extractor --elements Generator Demand
```

---

## Using with gtopt\_guisrv and gtopt\_websrv

Both services accept a **ZIP archive** containing the JSON configuration file
and its associated Parquet/CSV data files.  Use `plp2gtopt -z` to produce a
ZIP that is ready to upload without any extra packaging step.

### gtopt\_guisrv (browser GUI)

1. Start the GUI service:

   ```bash
   gtopt_guisrv
   # Open http://localhost:5001
   ```

2. Click **Upload case** and select the `.zip` file produced by
   `plp2gtopt -z`.

3. Edit the case if needed, then click **Solve** to submit it to the
   webservice.

The GUI answers only requests addressed to a loopback name or to its
bind address (`GTOPT_GUI_HOST`).  To reach it under another name (a
reverse proxy or a LAN host name), list that name in
`GTOPT_GUI_ALLOWED_HOSTS` (`host` or `host:port`, comma-separated).
Scripted write requests must send the header `X-GTOpt-GUI: 1` (the
bundled web pages do).

For installation and service setup, see
[guiservice/INSTALL.md](../guiservice/INSTALL.md).

### gtopt\_websrv (REST API)

Submit a ZIP directly to the REST API:

```bash
curl -X POST http://localhost:3000/api/solve \
  -F "file=@my_case.zip"
```

The server runs the `gtopt` solver and returns a results ZIP containing the
solution files.

For full API reference and deployment instructions, see
[webservice/INSTALL.md](../webservice/INSTALL.md).

## gtopt_check_pampl

Validates PAMPL (GTOpt constraint expression language) syntax and verifies
that all LP column references resolve correctly for a given JSON planning file.

```bash
# Check all user constraints in a planning file
gtopt_check_pampl cases/mycase/mycase.json

# Verbose output showing each constraint and its resolution
gtopt_check_pampl cases/mycase/mycase.json --verbose

# Check only a specific constraint file
gtopt_check_pampl --constraint-file constraints.json cases/mycase/mycase.json
```

### Common use cases

- Verify new user constraints before running the solver
- Diagnose resolution errors (unknown elements, bad expression syntax)
- Confirm LP column names in constraint expressions match the actual LP

### All options

| Flag | Default | Description |
|------|---------|-------------|
| `files` (positional) | — | `.pampl` / `.tampl` file(s) to check |
| `--info` | off | Print file statistics and exit |
| `--config CONFIG` | `~/.gtopt.conf` | Config file path |
| `--init-config` | off | Run the interactive configuration setup |
| `--no-color` | off | Disable coloured output |
| `--show-config` | off | Print the active configuration and exit |
| `-q, --quiet` | off | Only warnings and critical findings |
| `-l, --log-level LEVEL` | `WARNING` | Logging verbosity |
| `--ai` / `--no-ai` | from config | Send the report to an AI provider for a diagnosis |
| `--ai-provider PROVIDER` | `claude` | `claude`, `openai`, `deepseek` or `github` |
| `--ai-model MODEL` | provider default | Model name override |
| `-V, --version` | — | Show version and exit |

## gtopt_check_cases

Checks every case of a case collection — a directory with a
`catalog.json`, such as a checkout of the public `gtopt-cases`
repository — against the catalog.  Each case is built with
`gtopt --lp-only` (case JSON + its application profile, run from a work
directory outside the collection with `input_directory` pinned to the
case) and its rows / cols / nnz are compared with `size.lp`.  A match
confirms that the gtopt build reads the inputs as intended.

```bash
gtopt_check_cases --repo ~/gtopt-cases -j 2 --threads 8
gtopt_check_cases --repo ~/gtopt-cases --only pcp_2025-10-19 --solve \
    --out ~/gtopt-cases-out                  # never inside the collection
gtopt_check_cases --repo ~/gtopt-cases --update   # refresh size.lp
```

`--solve` also solves the selected cases (output under
`--out/<case id>/output`) and, with `--results FILE`
(`{"cases": [{"id": ..., "reference": {"objective": ...}}]}`), compares
the objective with relative tolerance `--rtol`.  `--cpus`/`--cpus-base`
pin jobs with `taskset`; core dumps are enabled for every gtopt run.

A solved case that sheds load is always flagged: the report line gets
`WARNING: unserved energy <MWh> in <N> block(s), peak <MW>` (from
`Demand/fail_sol`, weighted by the case's block durations), and the
summary lists the cases with unserved energy.  It is an `ERROR` (exit
code 1) with `--fail-on-unserved`, or for a catalog entry with
`"serves_all_load": true` (cases whose README says all load is served).

| Flag | Default | Description |
|------|---------|-------------|
| `--repo DIR` | `.` | Collection root (holds `catalog.json`) |
| `--gtopt BIN` | `$GTOPT_BIN`, else `PATH` | gtopt binary |
| `--only ID [ID ...]` | all | Keep the cases whose id contains one of these substrings |
| `--application APP` | all | Keep the cases of this catalog `application` (`daily_scheduling`, `medium_long_term`, ...) |
| `--solve` | off | Also solve the cases |
| `--update` | off | Write the measured LP sizes back into `catalog.json` (`size.lp`) |
| `--out DIR` | `$GTOPT_CASES_OUT`, else `~/gtopt-cases-out` | Results root of `--solve` (outside the collection) |
| `--results FILE` | — | Reference objectives JSON for `--solve` |
| `-j, --jobs N` | `1` | Cases run in parallel |
| `--threads N` | `8` | Solver threads per job |
| `--cpus LIST` | — | `taskset` CPU list for every job (e.g. `0-7`) |
| `--cpus-base N` | — | Pin job k to CPUs `N + k*threads ..` (`threads` CPUs each) |
| `--set KEY=VALUE` | — | Extra `gtopt --set` (repeatable) |
| `--rtol R` | `0.005` | Relative tolerance of the objective comparison |
| `--fail-on-unserved` | off | With `--solve`: unserved energy is an error, not a warning |
| `--workdir DIR` | under `$TMPDIR` | Scratch directory of the LP builds |
| `--keep` | off | Keep the LP work directories |

## plp_compress_case

Compresses a PLP case directory for archival or transport, using xz compression
on the data files.

```bash
# Compress a PLP case directory in place (xz -T0, split at 10 MB)
plp_compress_case plp_case/source/

# Smaller split parts
plp_compress_case cases/plp_case_2y --split-mb 8

# Decompress (reassembles the split parts)
plp_compress_case --decompress plp_case/source/

# Another codec, no extra arguments
plp_compress_case cases/my_case --codec zstd --codec-args ""
```

The `.dat`, `.csv`, `.prn` and `.png` files of the directory are
compressed; large compressed files are split into numbered parts.

| Flag | Default | Description |
|------|---------|-------------|
| `DIRECTORY` (positional) | — | PLP case directory to compress or decompress |
| `-d, --decompress` | off | Restore the original files (reassembling splits) |
| `--codec CODEC` | config, else `xz` | Compression program (`xz`, `gzip`, `zstd`, `lz4`, ...) |
| `--codec-args ARGS` | config, else `-T0` | Extra arguments of the codec command |
| `--split-mb N` | `10` | Largest compressed file (MB) before it is split |
| `--config PATH` | `~/.gtopt.conf` | Config file path |
| `--show-config` | off | Print the active configuration and exit |
| `--no-color` | off | Disable coloured output |
| `-l, --log-level LEVEL` | `WARNING` | Logging verbosity |
| `-V, --version` | — | Show version and exit |

A Bash variant `plp_compress_case.sh` is also available in the `scripts/`
directory for environments without Python.

## plexos_compress_case

Compresses or decompresses a PLEXOS bundle directory (the `.zip`
files of a CEN PCP / PID case).  By default the `PLEXOS<YYYYMMDD>.zip`
outer wrappers are unwrapped first: the inner `DATOS<date>.zip` /
`RES<date>.zip` are extracted and the wrapper is dropped (the round
trip recovers them byte-exact).

```bash
plexos_compress_case pcp_2026-04-22/source/
plexos_compress_case pcp_2026-04-22/source/ --no-unwrap
plexos_compress_case --decompress pcp_2026-04-22/source/ --rewrap
plexos_compress_case pcp_2026-04-22/source/ --codec zstd --codec-args "-19"
```

| Flag | Default | Description |
|------|---------|-------------|
| `DIRECTORY` (positional) | — | PLEXOS bundle directory to compress or decompress |
| `-d, --decompress` | off | Restore the original `.zip` files |
| `--codec CODEC` | config, else `xz` | Compression program (`xz`, `gzip`, `zstd`, `lz4`, ...) |
| `--codec-args ARGS` | config, else `-T0 -9` | Extra arguments of the codec command |
| `--unwrap` / `--no-unwrap` | unwrap | On compress: extract the `PLEXOS<date>.zip` wrappers into their inner zips and drop the wrapper, or keep the wrappers verbatim |
| `--rewrap` | off | On decompress: re-bundle each `DATOS<date>.zip` + `RES<date>.zip` into a `PLEXOS<date>.zip` wrapper |
| `--config PATH` | `~/.gtopt.conf` | Config file path |
| `--show-config` | off | Print the active configuration and exit |
| `--no-color` | off | Disable coloured output |
| `-l, --log-level LEVEL` | `WARNING` | Logging verbosity |
| `-V, --version` | — | Show version and exit |

---

## gtopt_expand

Expands canonical intermediate JSON files (irrigation agreements, LNG
terminals, run-of-river promotion, pumped storage) into gtopt entities
that are merged into a case.  The agreements are described in
[irrigation agreements](irrigation-agreements.md).

| Flag | Default | Description |
|------|---------|-------------|
| `--version` | — | show program's version number and exit |

`gtopt_expand laja`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATH` | required | path to laja.json |
| `--output, --out OUTPUT_DIR` | required | output directory for entities + PAMPL file |
| `--stages STAGES_PATH` | — | optional JSON file with per-stage metadata (list of {number, month} dicts) |
| `--last-stage LAST_STAGE` | all | truncate the stage list to this stage number (default: all) |
| `--blocks-per-stage BLOCKS_PER_STAGE` | `1` | number of blocks per stage (default: 1) |
| `--auto-water-fail-cost / --no-auto-water-fail-cost` | on | when set (default since 2026-05-11), compute water-shortfall fail_costs from the case's max(falla.gcost) anchor scaled by per-central cascade lost_pf (requires --plp-case-dir; pass --no-auto-water-fail-cost to disable) |
| `--water-fail-cost WATER_FAIL_COST` | — | explicit water-fail-cost anchor in $/MWh; overrides the auto-derived value when set (requires --plp-case-dir) |
| `--plp-case-dir PLP_CASE_DIR` | — | path to a PLP case directory (containing plpcnfce.dat / plpcenre.dat); enables --auto-water-fail-cost / --water-fail-cost. When omitted, the auto-water-fail flags are no-ops (legacy PLP costs preserved). |
| `--irrigation-model {agreement,plp,legacy}` | — | agreement (default) or plp (alias legacy): the variant of every mechanism whose PLP form differs from the agreement text; overrides irrigation_model in the input JSON |
| `--irrigation-option ITEM=VALUE` | — | override one item (repeatable). Items: laja_reserve_economy = cancel\|carry (agreement: cancel, plp: cancel); laja_forced_flows = ignore\|apply (agreement: ignore, plp: apply); laja_district_deficit = per_block\|stage_average (agreement: stage_average, plp: stage_average); laja_districts = all\|plp (agreement: all, plp: plp); laja_mixed_generation = until_november\|riego_cap (agreement: until_november, plp: riego_cap); laja_electric_cost = none\|plp (agreement: none, plp: plp); maule_deficit_inflow = mean\|hydrology (agreement: hydrology, plp: hydrology); laja_qdefm_inflow = mean\|hydrology (agreement: hydrology, plp: hydrology); laja_primary_target = mean\|hydrology (agreement: hydrology, plp: hydrology); unused_rights = forfeit\|keep (agreement: forfeit, plp: keep); maule_reserve_rows = per_block\|stage_end\|month_end (agreement: month_end, plp: stage_end); maule_reserve_ledger = reserve_start\|accrue (agreement: reserve_start, plp: reserve_start); invernada_rule = always\|plp_flags (agreement: always, plp: plp_flags); invernada_relaxation = elastic\|plp (agreement: elastic, plp: plp); invernada_economy = upper_portion\|plp_flags\|none (agreement: upper_portion, plp: plp_flags); res105_shortfall = net\|plp (agreement: net, plp: plp); maule_flow_caps = agreement\|plp (agreement: agreement, plp: plp); maule_monthly_electric = all_electric\|plp (agreement: all_electric, plp: plp); maule_irrigation_cap = deficit\|none (agreement: deficit, plp: none); maule_irrigation_cap_inflow = mean\|hydrology (agreement: hydrology, plp: mean); maule_reward_mode = deficit_capped\|plp (agreement: deficit_capped, plp: plp); res105_shape = per_block\|stage_uniform (agreement: per_block, plp: stage_uniform); offtake_requirement = available\|priced (agreement: available, plp: priced); maule_lake_supply = res105\|convenio_1947 (agreement: res105, plp: res105); maule_shortage_spread = season\|none (agreement: none, plp: none); maule_undelivered = none\|price\|reserve\|data (agreement: none, plp: data); maule_shortage_price = once\|twice (agreement: once, plp: twice); maule_canelon_cost = none\|plp (agreement: none, plp: plp); maule_offtake_slack = plp\|sur123scdz\|all\|none (agreement: none, plp: plp); agreement_requirements = warning\|error (agreement: warning, plp: warning); anchor_spill = generation\|generation_spill (agreement: generation, plp: generation_spill); maule_zone_thresholds = plp\|design1947\|curve2025 (agreement: curve2025, plp: plp); maule_savings = model\|none (agreement: model, plp: none); maule_extraordinary_hm3 = <hm3> (top of the extraordinary reserve (lower portion) [hm3]); maule_ordinary_hm3 = <hm3> (size of the ordinary reserve (intermediate portion) [hm3]; upper boundary = extraordinary + ordinary); maule_upper_min_hm3 = <hm3> (upper / intermediate boundary [hm3] (bottom of the upper portion)); laja_electric_cost_usd_hm3 = <hm3> (uniform usage cost of the Laja electric right [USD/hm3], every month; wins over laja_electric_cost (default: unset = 0 under none)); maule_reserve_coverage = <0..1> (maule_undelivered = reserve: share of the hydrologies the reserve covers; 1 = the driest (default: 1)); maule_undelivered_price_usd_hm3 = <USD/hm3> (price of the undelivered Res. 105 irrigation instead of the one of maule_undelivered; 0 also removes the 1 USD/hm3 that breaks ties (default: unset)) (repeatable) |
| `--irrigation-sign-form {balance_cost,legacy}` | — | balance_cost: every agreement state a remaining balance (reservoir sign) and every objective term a cost (rewards become shortfall costs, constants in <artifact>_sign_form.json); legacy: the earlier output. Unset: balance_cost when --method is a cascade, else legacy. Overrides irrigation_sign_form in the input JSON |
| `--method METHOD` | — | planning method of the target case (picks the default --irrigation-sign-form: cascade -> balance_cost) |

`gtopt_expand maule`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATH` | required | path to maule.json |
| `--output, --out OUTPUT_DIR` | required | output directory for entities + PAMPL file |
| `--stages STAGES_PATH` | — | optional JSON file with per-stage metadata (list of {number, month} dicts) |
| `--last-stage LAST_STAGE` | all | truncate the stage list to this stage number (default: all) |
| `--blocks-per-stage BLOCKS_PER_STAGE` | `1` | number of blocks per stage (default: 1) |
| `--auto-water-fail-cost / --no-auto-water-fail-cost` | on | when set (default since 2026-05-11), compute water-shortfall fail_costs from the case's max(falla.gcost) anchor scaled by per-central cascade lost_pf (requires --plp-case-dir; pass --no-auto-water-fail-cost to disable) |
| `--water-fail-cost WATER_FAIL_COST` | — | explicit water-fail-cost anchor in $/MWh; overrides the auto-derived value when set (requires --plp-case-dir) |
| `--plp-case-dir PLP_CASE_DIR` | — | path to a PLP case directory (containing plpcnfce.dat / plpcenre.dat); enables --auto-water-fail-cost / --water-fail-cost. When omitted, the auto-water-fail flags are no-ops (legacy PLP costs preserved). |
| `--irrigation-model {agreement,plp,legacy}` | — | agreement (default) or plp (alias legacy): the variant of every mechanism whose PLP form differs from the agreement text; overrides irrigation_model in the input JSON |
| `--irrigation-option ITEM=VALUE` | — | override one item (repeatable). Items: laja_reserve_economy = cancel\|carry (agreement: cancel, plp: cancel); laja_forced_flows = ignore\|apply (agreement: ignore, plp: apply); laja_district_deficit = per_block\|stage_average (agreement: stage_average, plp: stage_average); laja_districts = all\|plp (agreement: all, plp: plp); laja_mixed_generation = until_november\|riego_cap (agreement: until_november, plp: riego_cap); laja_electric_cost = none\|plp (agreement: none, plp: plp); maule_deficit_inflow = mean\|hydrology (agreement: hydrology, plp: hydrology); laja_qdefm_inflow = mean\|hydrology (agreement: hydrology, plp: hydrology); laja_primary_target = mean\|hydrology (agreement: hydrology, plp: hydrology); unused_rights = forfeit\|keep (agreement: forfeit, plp: keep); maule_reserve_rows = per_block\|stage_end\|month_end (agreement: month_end, plp: stage_end); maule_reserve_ledger = reserve_start\|accrue (agreement: reserve_start, plp: reserve_start); invernada_rule = always\|plp_flags (agreement: always, plp: plp_flags); invernada_relaxation = elastic\|plp (agreement: elastic, plp: plp); invernada_economy = upper_portion\|plp_flags\|none (agreement: upper_portion, plp: plp_flags); res105_shortfall = net\|plp (agreement: net, plp: plp); maule_flow_caps = agreement\|plp (agreement: agreement, plp: plp); maule_monthly_electric = all_electric\|plp (agreement: all_electric, plp: plp); maule_irrigation_cap = deficit\|none (agreement: deficit, plp: none); maule_irrigation_cap_inflow = mean\|hydrology (agreement: hydrology, plp: mean); maule_reward_mode = deficit_capped\|plp (agreement: deficit_capped, plp: plp); res105_shape = per_block\|stage_uniform (agreement: per_block, plp: stage_uniform); offtake_requirement = available\|priced (agreement: available, plp: priced); maule_lake_supply = res105\|convenio_1947 (agreement: res105, plp: res105); maule_shortage_spread = season\|none (agreement: none, plp: none); maule_undelivered = none\|price\|reserve\|data (agreement: none, plp: data); maule_shortage_price = once\|twice (agreement: once, plp: twice); maule_canelon_cost = none\|plp (agreement: none, plp: plp); maule_offtake_slack = plp\|sur123scdz\|all\|none (agreement: none, plp: plp); agreement_requirements = warning\|error (agreement: warning, plp: warning); anchor_spill = generation\|generation_spill (agreement: generation, plp: generation_spill); maule_zone_thresholds = plp\|design1947\|curve2025 (agreement: curve2025, plp: plp); maule_savings = model\|none (agreement: model, plp: none); maule_extraordinary_hm3 = <hm3> (top of the extraordinary reserve (lower portion) [hm3]); maule_ordinary_hm3 = <hm3> (size of the ordinary reserve (intermediate portion) [hm3]; upper boundary = extraordinary + ordinary); maule_upper_min_hm3 = <hm3> (upper / intermediate boundary [hm3] (bottom of the upper portion)); laja_electric_cost_usd_hm3 = <hm3> (uniform usage cost of the Laja electric right [USD/hm3], every month; wins over laja_electric_cost (default: unset = 0 under none)); maule_reserve_coverage = <0..1> (maule_undelivered = reserve: share of the hydrologies the reserve covers; 1 = the driest (default: 1)); maule_undelivered_price_usd_hm3 = <USD/hm3> (price of the undelivered Res. 105 irrigation instead of the one of maule_undelivered; 0 also removes the 1 USD/hm3 that breaks ties (default: unset)) (repeatable) |
| `--irrigation-sign-form {balance_cost,legacy}` | — | balance_cost: every agreement state a remaining balance (reservoir sign) and every objective term a cost (rewards become shortfall costs, constants in <artifact>_sign_form.json); legacy: the earlier output. Unset: balance_cost when --method is a cascade, else legacy. Overrides irrigation_sign_form in the input JSON |
| `--method METHOD` | — | planning method of the target case (picks the default --irrigation-sign-form: cascade -> balance_cost) |
| `--planning PLANNING_PATH` | — | path to the companion plp2gtopt planning JSON used to auto-detect the Machicura topology variant (embalse when MACHICURA appears in reservoir_array, pasada otherwise). When omitted, the CLI probes for gtopt.json / planning.json / system.json next to --input. Has no effect if cfg['machicura_model'] is already set in the input JSON. |
| `--no-auto-detect-machicura` | off | disable the sibling-planning auto-detection for the Machicura variant (forces the 'pasada' default unless cfg['machicura_model'] is set). |

`gtopt_expand lng`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATH` | required | path to lng.json |
| `--output, --out OUTPUT_DIR` | required | output directory for LNG entity JSON |
| `--num-stages NUM_STAGES` | required | total number of planning stages (for delivery schedule sizing) |
| `--uid-start UID_START` | `1` | first UID to assign to LNG terminals (default: 1) |

`gtopt_expand ror`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATH` | bundled `ror_equivalence.csv` | path to ror_equivalence.csv whitelist (default: bundled ror_equivalence.csv) |
| `--planning PLANNING_PATH` | required | path to the gtopt planning JSON (for central discovery) |
| `--output, --out OUTPUT_DIR` | required | output directory for RoR expansion JSON |
| `--selection SELECTION` | `all` | 'all' (default), 'none', or comma-separated central names to promote |

`gtopt_expand pmin_as_flowright`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATH` | required | path to the planning JSON to mutate |
| `--output, --out OUTPUT_PATH` | required | path where the mutated planning JSON is written (may be the same as --input for in-place edits) |
| `--csv CSV_PATH` | bundled `pmin_as_flowright.csv` | path to pmin_as_flowright.csv whitelist (default: bundled pmin_as_flowright.csv) |
| `--uid-start UID_START` | `5000` | first UID assigned to new FlowRights (default: 5000) |

`gtopt_expand pumped_storage`:

| Flag | Default | Description |
|------|---------|-------------|
| `--input, --in INPUT_PATHS` | required | path to a canonical pumped-storage config JSON; may be repeated to expand multiple units in a single invocation (repeatable) |
| `--planning PLANNING_PATH` | required | path to the gtopt planning JSON — used to verify the lower reservoir exists and, when the config's vmin/vmax are 0 or absent, to read the upper reservoir's emin/emax |
| `--output, --out OUTPUT_DIR` | required | output directory for per-unit {name}.json files |
| `--bus BUS_NAME` | — | bus for the aux generator + aux demand (default: lower-cased upper-reservoir name) |
| `--uid-start UID_START` | `900000` | first UID to assign for the first unit (default: 900000) |

## gtopt-net

Network reduction of a gtopt case (`gtopt_reduce_network`): bus
clustering into K zones (or fixed zones), equivalent lines, projection
of the reduced results back onto the nodal network, and a one-shot
reduce → solve → project run.  See the
[network reduction proposal](network_reduction_proposal.md).  The hydro
subcommands `hydro-check`, `hydro-reduce` and `hydro-recover` are
described in [gtopt-net hydro](scripts/gtopt_net_hydro.md).

| Flag | Default | Description |
|------|---------|-------------|
| `-l, --log-level {DEBUG,INFO,WARNING,ERROR,CRITICAL}` | `INFO` | logging verbosity (default: INFO) |

`gtopt-net reduce`:

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT` (positional) | required | input gtopt JSON case |
| `-o, --output OUTPUT` | — | output JSON path (default: <input>.reduced.K{K}.json) |
| `-K, --target-buses TARGET_BUSES` | — | target bus count after reduction (or use --bus-ratio) |
| `--bus-ratio R` | — | target bus count as a fraction of the original bus count (0 < R <= 1); mutually exclusive with -K/--target-buses |
| `--bus-group-regex REGEX` | — | fixed zonal reduction: group buses by a regex on the bus name (capture group 1, else the whole match), e.g. '^(CL\|PE)_' for a two-node Chile/Peru model; one reduced bus per group, inter-group lines aggregated, no clustering. Replaces -K/--bus-ratio |
| `--retain {pricing-nodes}` | — | retained-bus reduction: `pricing-nodes` keeps exactly the pricing nodes (`Bus.pricing_node`, unset = true; CEN barras de transferencia), the full DC network of the market, and folds every other bus onto its electrically nearest pricing node (reactance shortest path); an element with a `pricing_node` moves to it.  Replaces -K/--bus-ratio |
| `--pricing-node-priority {auto,on,off}` | `auto` | rank pricing nodes first among the retained buses of a -K / --bus-ratio reduction (voltage level, then injection; Quillota 220 kV, the CMg reference, always kept); `auto`: when some bus carries `pricing_node` / `pricing_node_key`; `off`: the injection-based anchors only |
| `--bus-groups CSV` | — | fixed zonal reduction from a 'bus,group' CSV (bus = uid or name); same semantics as --bus-group-regex |
| `--partition {hac,louvain-mincut}` | `hac` | partition backend: 'hac' (electrical-distance hierarchical clustering) or 'louvain-mincut' (NetworkX Louvain communities iteratively split at internal capacity min-cuts / merged by strongest coupling until exactly K clusters) |
| `--nx-weight {capacity,susceptance}` | `capacity` | edge weight for --partition=louvain-mincut: mean directional capacity (congestion-oriented, default) or 1/X |
| `--seed SEED` | `0` | random seed for the Louvain community pass (default: 0) |
| `--distance {reactance-shortest-path,zbus,ptdf}` | `reactance-shortest-path` | distance metric for clustering (default: reactance-shortest-path) |
| `--reactance-rule {series-parallel,ptdf-fit}` | `series-parallel` | equivalent-reactance rule for aggregated lines: 'series-parallel' (default) or 'ptdf-fit' (fit the AC corridor reactances to the full case's own corridor flows, from a gtopt solution given by --fit-flows; writes <out>.ptdf_fit.json). See [reduction equivalents: PTDF fit and loop shifts](network-reduction-ptdf-fit.md) |
| `--fit-flows DIR` | — | ptdf-fit: gtopt output directory of the FULL case (Line/flow_sol.parquet): every (scenario, stage, block) is a fit sample |
| `--fit-blocks LIST` | all | ptdf-fit: block uids of the samples, e.g. '1-12,20' |
| `--fit-regularization MW` | `30` | ptdf-fit: pull toward the series-parallel reactance, in MW of flow error per decade of reactance change |
| `--fit-max-decades D` | `1` | ptdf-fit: bound \|log10(x / x_series_parallel)\| <= D |
| `--fit-weight {duration,uniform}` | `duration` | ptdf-fit: sample weights, block duration or uniform |
| `--dc-reactance-threshold X` | `0.0001` | lines with per-unit reactance <= X are treated as DC (no KVL, transport capacity only): near-jumper lines whose huge 1/X susceptance would wreck KVL conditioning. Default 1e-4 = PSS/E THRSHZ closed-switch standard. The reduced case emits them without reactance (DC); note gtopt itself treats tiny/zero X as a zero-impedance tie (model_options.tiny_reactance_mode='tie') |
| `--dc-voltage-threshold KV` | `0.0` | lines whose voltage level min(kV(bus_a), kV(bus_b)) <= KV are treated as DC: the sub-transmission lines that should not carry the transmission KVL network. kV is derived from the endpoint BUS NAMES (Salar110 -> 110), not line.voltage. 0 = disabled (default); <=66 recommended for the SEN |
| `--dc-power-threshold MW` | `0.0` | lines with capacity max(tmax_ab, tmax_ba) <= MW (schedule-flattened) are treated as DC: the small / low-capacity lines whose flow barely matters and only add KVL rows. 0 = disabled (default); ~30 MW recommended for the SEN |
| `--protect-constraint-lines` | off | keep every line referenced by a full-model constraint (user constraints, uc_*.pampl, line commitment) INTACT — original uid/name/params, endpoints pinned as anchors — so its transmission-security / comparison constraint stays valid in the reduced case. Essential when the reduced commitment is a MIP warm-start seed for the full model. With --bus-ratio the ratio then applies to the REDUCIBLE (non-protected) buses only |
| `--protect-line UID` | — | keep this line INTACT (original uid/name/params, endpoints pinned) — e.g. an interconnector the study is about; may be passed multiple times. Under --bus-ratio its endpoint buses count as protected (repeatable) |
| `--anchor-uid UID` | — | bus uid to pin as anchor (may be passed multiple times) (repeatable) |
| `--min-load-mw MIN_LOAD_MW` | — | also pin buses with peak load above this threshold (MW) |
| `--min-gen-capacity-mw MIN_GEN_CAPACITY_MW` | — | also pin buses with gen capacity above this threshold (MW) |
| `--no-reservoir-anchors` | off | do not pin reservoir-host buses |
| `--skip-local-simplify` | off | skip parallel-merge + degree-2 elimination passes |
| `--drop-lines-below-mw DROP_LINES_BELOW_MW` | — | drop equivalent lines with capacity below this threshold (MW) |
| `--transport-only` | off | produce a transport-only (no-KVL) reduced case by setting options.use_kirchhoff=false; line capacities still bind, but flows are not constrained by reactance |
| `--loss-mode {keep,linear,off,uplift,gen-lossfactor}` | `keep` | loss formulation in the reduced case: 'keep' (no change), 'linear' (loss_segments=1, one PWL segment per line; keeps two directional flow variables per line), 'off' (use_line_losses=false, no loss vars/rows, one signed flow variable per line), 'uplift' (losses off + per-demand lossfactor = pct/100: load coefficient becomes -(1+lf)), 'gen-lossfactor' (losses off + per-generator lossfactor = pct/100: injection coefficient becomes (1-lf) — the classic uninodal penalty factor; keeps demand/VoLL/reserves truthful).  For an SDDP cascade level whose cuts are inherited by a finer level use 'off': 'uplift' / 'gen-lossfactor' can make the reduced level costlier than the full network, so it is no relaxation and the inherited cuts over-tighten |
| `--loss-uplift-pct LOSS_UPLIFT_PCT` | `3.0` | percent loss factor for --loss-mode=uplift (demands) or gen-lossfactor (generators) (default: 3.0%) |
| `--reduced-tag TAG` | — | when set, aggregate per-line parquet schedules from <input_dir>/Line/<field>.parquet into sibling <input_dir>/Line/<field>_<TAG>.parquet files and rewrite each reduced line's JSON field to the new stem. Aggregates active / tmax_ab / tmax_ba / voltage / reactance / resistance; other fields are warned + skipped. |
| `--summary` | off | print before/after bus and line counts |

`gtopt-net project-results`:

| Flag | Default | Description |
|------|---------|-------------|
| `REDUCED_DIR` (positional) | required | reduced run output directory |
| `-o, --output-dir OUTPUT_DIR` | required | Output directory |
| `--busmap BUSMAP` | required | `<reduced>.busmap.csv` written by `reduce` |
| `--line-conversion LINE_CONVERSION` | required | `<reduced>.line_conversion.csv` written by `reduce` |
| `--aggregator AGGREGATOR` | required | `<reduced>.aggregator.csv` written by `reduce` |

The `Line` outputs are written for the **original lines**, from
`line_conversion.csv`: `flow_original = factor * flow_reduced` and
`loss_original = loss_share * loss_reduced`.

| `rule` | `factor` | Output of the original line |
|--------|----------|-----------------------------|
| `kept` | 1 | every stream, unchanged |
| `member` | susceptance share in its corridor (HVDC: capacity share), negative when the line runs against the reduced line | flow and losses |
| `dropped-corridor` | 0 (`--drop-lines-below-mw`) | flow and losses, 0 |
| `intra-cluster` | none: both ends are in one reduced bus | no row; a warning gives the count |
| `not-modelled` | none: line out of service | no row |

Duals and reduced costs belong to the reduced line, so only the `kept`
lines have them.  The factor is exact when the members join the same two
buses; for a corridor between two clusters it is the split the reduction
itself assumes.  It uses the static data of the reduction: a member that
enters or leaves service during the horizon keeps one factor.

`gtopt-net project-investment`:

| Flag | Default | Description |
|------|---------|-------------|
| `REDUCED_INVESTMENT` (positional) | required | JSON of per-cluster expansion deltas |
| `--original-case ORIGINAL_CASE` | required | Original (nodal) case JSON, for the per-bus shares |
| `--busmap BUSMAP` | required | `<reduced>.busmap.csv` written by `reduce` |
| `--linemap LINEMAP` | required | `<reduced>.linemap.csv` written by `reduce` |
| `--aggregator AGGREGATOR` | required | `<reduced>.aggregator.csv` written by `reduce` |
| `--share-mode {existing,load,resource,nodal_lp,manual}` | `existing` | How a cluster's new capacity is split over its buses: by existing capacity, by load, by resource quality (falls back to existing capacity without resource data), by a nodal LP, or from `--share-csv` |
| `--share-csv SHARE_CSV` | — | Per-bus shares for `--share-mode manual` |
| `--line-share-mode {capacity}` | `capacity` | How an equivalent line's new capacity is split over the original lines (by capacity) |
| `-o, --output OUTPUT` | required | Output patch JSON |
| `--audit-csv AUDIT_CSV` | — | optional path for the per-bus audit CSV |

`gtopt-net cascade-run`:

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT` (positional) | required | input gtopt JSON case |
| `-K, --target-buses TARGET_BUSES` | required | Target bus count |
| `-o, --output-dir OUTPUT_DIR` | required | Output directory |
| `--gtopt-bin GTOPT_BIN` | autodetect | gtopt binary |
| `--distance {reactance-shortest-path,zbus,ptdf}` | `reactance-shortest-path` | Distance metric for clustering |
| `--also-run-full` | off | also run gtopt on the original full case for comparison |
| `--loop-shift-iterations N` | `0` | after the reduced run, N times: calibrate loop shifts against the full network (see `loop-shifts`) and re-solve (0 = no shifts) |
| `--loop-shift-damping A` | `1` | fraction of each shift correction applied, in (0, 1] |

Arguments after a bare `--` are forwarded verbatim to gtopt
(`cascade-run` only).

`gtopt-net loop-shifts` (per-stage `Line.phase_shift_deg` of the reduced
lines that make the reduced network's lossless DC flows equal the full
network's at the reduced solution's own dispatch; cumulative, so it is
the recalibration step of an iteration;
[details](network-reduction-ptdf-fit.md)):

| Flag | Default | Description |
|------|---------|-------------|
| `FULL` (positional) | required | the FULL gtopt JSON case |
| `REDUCED` (positional) | required | the reduced JSON case (gtopt-net reduce) |
| `--busmap BUSMAP` | required | the reduction's `<reduced>.busmap.csv` |
| `--solution DIR` | required | gtopt output directory of the REDUCED case |
| `-o, --output OUTPUT` | the reduced case | shifted reduced case; the schedule goes to `<input_directory>/Line/phase_shift_deg_<tag>.parquet` next to it, the report to `<output>.<tag>.json` |
| `--tag TAG` | `loopshift` | schedule stem suffix: `phase_shift_deg_<tag>` |
| `--damping A` | `1` | fraction of the shift correction applied, in (0, 1] |

`gtopt-net leaf-eliminate` (exact leaf elimination of a radial
LinDistFlow network, the `leaf_elimination` pass; usable alone, no
clustering; [math and certificate](methods/leaf-elimination.md)):

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT` (positional) | required | input gtopt JSON case (`network_model = "lindistflow"`) |
| `-o, --output OUTPUT` | `<input>.leaves.json` | reduced case JSON |
| `--leaf-loss-policy {keep_lossy,booked_expected,drop}` | required | losses of the eliminated branches: `keep_lossy` = eliminate only lossless branches (exact); `booked_expected` = book the branch loss at the expected net flow as a constant withdrawal at the junction (certificate: `recover-leaves`); `drop` = no losses on the eliminated branches (MODEL CHANGE) |
| `--protect-bus NAME_OR_UID` | — | never eliminate this bus (repeatable) |
| `--hv-kv KV` | `60` | buses at or above this voltage [kV] are never eliminated |
| `--max-row-terms N` | `32` | largest kept row (variables) a leaf may produce; a bigger row keeps the leaf |
| `--max-rounds N` | none | stop the subtree collapse after N rounds |
| `--mapping PATH` | `<output>.leafmap.json` | leaf mapping JSON |
| `--dry-run` | off | print the counts and write the mapping, not the case |

`gtopt-net recover-leaves` (leaf voltages, branch flows and the loss
certificate of a solved leaf-reduced run):

| Flag | Default | Description |
|------|---------|-------------|
| `REDUCED_DIR` (positional) | required | output directory of the reduced run |
| `--mapping MAPPING` | required | the `leaf-eliminate` mapping JSON |
| `-o, --output-dir OUTPUT_DIR` | required | writes `leaf_bus.parquet`, `leaf_line.parquet`, `leaf_certificate.json` |

`gtopt-net exact-reduce` (EXACT reduction of a DC / transport case:
parallel circuits, series chains through bare buses, dead ends and
never-binding antennas; same objective, dispatch and kept-bus prices;
no clustering; [rules and proofs](methods/exact-network-reduction.md)):

| Flag | Default | Description |
|------|---------|-------------|
| `INPUT` (positional) | required | input gtopt JSON case (Kirchhoff and/or transport; LinDistFlow refused) |
| `-o, --output OUTPUT` | `<input>.exact.json` | reduced case JSON; also writes `.busmap.csv`, `.linemap.csv`, `.aggregator.csv`, `.reducer_config.json` and `.exactmap.json` next to it |
| `--no-parallel` | off | skip the parallel-circuit merge |
| `--no-series` | off | skip the series merge of bare degree-2 buses |
| `--no-dead-ends` | off | skip the removal of bare dead-end buses |
| `--no-antennas` | off | skip the collapse of never-binding antennas |
| `--protect-line UID` | — | keep this line unchanged (repeatable) |
| `--protect-bus NAME_OR_UID` | — | never eliminate this bus (repeatable) |

`gtopt-net exact-recover` (per-circuit line flows of a solved
exact-reduced run):

| Flag | Default | Description |
|------|---------|-------------|
| `REDUCED_DIR` (positional) | required | output directory of the reduced run |
| `--mapping MAPPING` | required | the `.exactmap.json` written by `exact-reduce` |
| `-o, --output-dir OUTPUT_DIR` | required | writes `Line/flow_sol.parquet` keyed by the original line uids |

## gtopt_results_summary

Writes a KPI summary (JSON) of a gtopt output directory or results ZIP.
Generation, load and unserved energy are expected energies (MW x block
hours x scenario probability, MWh), the generation cost is the variable
cost of that dispatch (`Generator/srmc_sol`, discounted, USD) and the mean
LMP is weighted by hours and probability.  Hours and probabilities come
from the `planning.json` gtopt writes in the output; without it
`energy_in_mwh` is false and the totals are plain sums of MW.

Prices on water rights are modelling costs, so they are apart from the
generation cost: `water_right_penalties` (USD per right, discounted) and
`total_water_right_penalty`; `water_right_undelivered_hm3` is the water
missing to the target of each right.

| Flag | Default | Description |
|------|---------|-------------|
| `SOURCE` (positional) | required | Path to the output directory or a results .zip file. |
| `--scale-objective SCALE_OBJECTIVE` | — | Legacy outputs only. solution.csv reports obj_value in physical units and records scale_objective in its own column; for such outputs this value is only checked against the column (a mismatch is an error). For old outputs without the column it is the factor used to convert the LP-raw obj_value to physical units (default: 1000, the monolithic default). |
| `--tech-map TECH_MAP` | — | Optional path to a JSON file mapping generator UIDs (as strings) to a technology label (hydro/solar/wind/thermal/battery/other). |
| `--pretty` | off | Pretty-print the JSON output with indent=2. |

## gtopt_timeseries_export

Exports a gtopt output directory or results ZIP to one Excel workbook
(an Overview sheet and one sheet per output table).

| Flag | Default | Description |
|------|---------|-------------|
| `SOURCE` (positional) | required | Path to the output directory or a results .zip file. |
| `-o, --output OUTPUT` | — | Destination .xlsx path (default: <source>.xlsx). |
| `--scale-objective SCALE_OBJECTIVE` | — | Legacy outputs only: objective scale factor for solution.csv files written before the scale_objective column existed. For current outputs obj_value is already physical and this value is only checked against the column (a mismatch is an error). |
| `--tech-map TECH_MAP` | — | Optional JSON file mapping generator UIDs to technology labels. |

## gtopt_pricing_uplift

Make-whole and lost-opportunity uplift and price statistics of solved
unit-commitment runs, to compare `pricing_mode`s (see
[Pricing modes](unit-commitment.md#111-pricing-modes)).  In a mean-CVaR
run the duals are first divided by the risk weight of their scenario
(`risk_measure.csv`); a scenario without weight is an error, because its
prices are not determined.

| Flag | Default | Description |
|------|---------|-------------|
| `RESULTS_DIRS` (positional) | required | gtopt output directories |
| `--planning PLANNING` | — | planning JSON (default: <results_dir>/planning.json) |
| `--case-dir CASE_DIR` | — | directory a relative input_directory is resolved against (file-scheduled costs / limits); default: the planning file's dir |
| `--ref-bus REF_BUS` | — | reference bus (name or uid) for the λ_ref statistics (default: first bus of bus_array) |
| `--top TOP` | `15` | units listed per case (0 = all) |
| `--json-out JSON_OUT` | — | write the full report(s) as JSON |
| `--csv-out CSV_OUT` | — | write the per-unit table as CSV |
| `-q, --quiet` | off | no console tables |

## cen_demanda

Downloads hourly demand data from the CEN SIPUB API, one JSON file per
day (days already downloaded are skipped unless `--no-resume`).

| Flag | Default | Description |
|------|---------|-------------|
| `--start START` | required | First day to download (YYYY-MM-DD). |
| `--end END` | required | Last day to download, inclusive (YYYY-MM-DD). |
| `--endpoint ENDPOINT` | `demanda_sistema_real` | SIPUB endpoint name (default: demanda_sistema_real). For per-barra hourly demand, look up the exact endpoint in the SIPUB v2 docs. |
| `--output-dir OUTPUT_DIR` | required | Destination root directory; a <endpoint>/ subdir is created. |
| `--user-key USER_KEY` | — | SIPUB API user_key (or set CEN_USER_KEY environment variable). |
| `--rate-per-hour RATE_PER_HOUR` | `60` | Max requests per hour (default: 60). |
| `--base-url BASE_URL` | `https://sipub.api.coordinador.cl/sipub/api/v2` | Override SIPUB base URL (default: https://sipub.api.coordinador.cl/sipub/api/v2). |
| `--no-resume` | off | Re-download and overwrite days that already have an output file. |
| `-v, --verbose` | off | Debug logging. |

## gtopt-wildfire

Per-span wildfire risk of transmission lines →
`LineCommitment.status_cost` (PSPS); the method, data sources and
outputs are in [wildfire span risk](methods/wildfire-span-risk.md).
`run` takes the options of `structural`, `danger`, `risk` and `emit`
together (it emits only with `-K`) and writes to `-o, --out-dir`.

``gtopt-wildfire``: per-span, date- and weather-dependent wildfire risk
of transmission lines -> gtopt ``LineCommitment.status_cost`` (PSPS).
| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | INFO logging (before the sub-command) |

`gtopt-wildfire structural`:

| Flag | Default | Description |
|------|---------|-------------|
| `--towers TOWERS` | — | dlr2gtopt towers CSV (repeat) (repeatable) |
| `--planning PLANNING` | — | gtopt planning JSON (Line.waypoints / Bus lat,lon) |
| `--lines LINES ...` | — | only these lines (names or uids) |
| `--min-length MIN_LENGTH` | `1.0` | merge vertices closer [m] |
| `--raster RASTER` | required | class raster file or directory of *riesgo*.tif (repeat) (repeatable) |
| `--step-m STEP_M` | `50.0` | sampling step on a span [m] |
| `--span-agg {max,mean,weighted}` | `max` | [max] |
| `--class-weights CLASS_WEIGHTS` | — | class:weight list [default "0:0,1:1,2:2,3:4,4:8"] |
| `-o, --structural STRUCTURAL` | required | output CSV |

`gtopt-wildfire danger`:

| Flag | Default | Description |
|------|---------|-------------|
| `--structural STRUCTURAL` | required | structural CSV |
| `--danger-source DANGER_SOURCE` | `gwis,openmeteo-fwi` | sources in priority order, comma separated, from dmc, gwis, openmeteo-fwi [gwis,openmeteo-fwi] |
| `--start START` | — | first day YYYY-MM-DD [today, --tz] |
| `--days DAYS` | `8` | days [8] |
| `--tz TZ` | `America/Santiago` | local time zone [America/Santiago] |
| `--cache-root CACHE_ROOT` | `~/.cache/gtopt/wildfire` | Live cache root (`<root>/<source>/cache`) |
| `--offline` | off | only the cache |
| `--pause PAUSE` | `2.0` | s between requests |
| `--retries RETRIES` | `2` | network retries |
| `--dmc-max-km DMC_MAX_KM` | `40.0` | max span-station distance |
| `--gwis-layer GWIS_LAYER` | `ecmwf.fwi` | [ecmwf.fwi] |
| `--gwis-res GWIS_RES` | `0.05` | GetMap cell [deg] |
| `--om-snap OM_SNAP` | `0.1` | Open-Meteo point grid [deg] |
| `--om-spinup-days OM_SPINUP_DAYS` | `30` | FWI spin-up days (<= 92) |
| `--noon-utc NOON_UTC` | `16` | UTC hour of local-standard noon (Chile UTC-4: 16) |
| `-o, --danger DANGER` | required | output JSON |

`gtopt-wildfire risk`:

| Flag | Default | Description |
|------|---------|-------------|
| `--structural STRUCTURAL` | required | Structural CSV of `structural` |
| `--danger DANGER` | required | Danger JSON of `danger` |
| `--fwi-multipliers FWI_MULTIPLIERS` | — | g per EFFIS class low..very_extreme [0,0.25,0.5,1,2,3] |
| `--dmc-multipliers DMC_MULTIPLIERS` | — | g per 30-30-30 count 0..3 [0,0.5,1,3] |
| `--line-agg {sum,max,mean}` | `sum` | Line risk from its spans: total exposure, worst span or mean |
| `--map-date MAP_DATE` | — | GeoJSON danger/risk date [first day] |
| `--prefix PREFIX` | `wildfire` | output prefix |
| `-o, --out-dir OUT_DIR` | required | Output directory |

`gtopt-wildfire emit`:

| Flag | Default | Description |
|------|---------|-------------|
| `--risk RISK` | required | risk JSON of `risk` |
| `--prefix PREFIX` | `wildfire` | Output prefix |
| `-K, --k-price K_PRICE` | — | $/h per unit of risk (status_cost = K * R) |
| `--block-hours BLOCK_HOURS` | `1` | [1] |
| `--blocks BLOCKS` | — | blocks CSV [stage,]block,hours (from day 0) |
| `--format {parquet,csv}` | `parquet` | Schedule file format |
| `--missing {hold,zero,error}` | `hold` | Days without danger data: hold the last known value, zero, or fail |
| `--uid-base UID_BASE` | `1` | first commitment uid |
| `--gtopt-line GTOPT_LINE` | — | RISK_LINE=GTOPT_LINE name map (repeat) (repeatable) |
| `-o, --out-dir OUT_DIR` | required | Output directory |

## gtopt_energy_balance

Energy balance of a solved case in the IEA / BNE layout (supply,
transformation, final consumption per product), with the statistical
difference checked against `--tol`:
`gtopt_energy_balance PLANNING [flags]`.

| Flag | Default | Description |
|------|---------|-------------|
| `-o, --output-dir OUTPUT_DIR` | — | gtopt output directory (default `<case dir>/output`) |
| `-r, --report-dir REPORT_DIR` | — | where to write the report (default `<output>/energy_balance`) |
| `--mapping MAPPING` | — | JSON overrides `{'<array>:<name>': {flow, sector, process, product}}`; a refinery supply also takes `efficiency`, `crude_flow` and `crude_product` |
| `--basis {ncv,gcv}` | `ncv` | heating values: `ncv` = IPCC net (IEA), `gcv` = BNE gross |
| `--energy-unit {TJ,Tcal,ktoe}` | `TJ` | unit of the reported energy |
| `--columns {iea,bne,gtopt}` | `iea` | pivot columns: IEA product, BNE energético or the gtopt product |
| `--lang {en,es}` | `en` | language of the flow labels |
| `--stage-periods STAGE_PERIODS` | — | map stages to periods, e.g. `1=2027,2=2027` |
| `--tol TOL` | `1e-06` | maximum relative \|statistical difference\| before exit code 1 |
| `--by-node` | off | also write `energy_balance_by_node.{csv,parquet}`: one balance per bus, fuel node and heat node |

## gtopt_lng_econ

The LNG economics cases (`cases/lng_econ_*`, see
[LNG economics](methods/lng-economics.md)): `write`, `list`, `table`,
`recovery`, `degeneracy`, `check CELL OUTDIR`, `marginal`, `goldens`
and `cmake` subcommands.

| Flag | Default | Description |
|------|---------|-------------|
| `--only [CELL ...]` | — | `write` / `goldens`: only these cells |
| `--planning PLANNING` | — | `check`: the planning JSON of the run (default: the cell's) |
| `--cell CELL` | — | `marginal`: LMEF of one cell from a gtopt run |
| `--outdir OUTDIR` | — | `marginal`: gtopt output dir of that run |
| `--tol TOL` | `0.001` | `marginal`: LMEF tolerance [tCO2e/MWh] |
| `--workdir WORKDIR` | `lng_econ_runs` | `goldens`: directory of the gtopt runs |
| `--solver SOLVER` | `highs` | `goldens`: solver of the runs |

## cen_controles

Census of the SEN generating-unit controllers (AVR / governor / PSS)
from the public CEN Infotécnica API: `fetch` (technical sheets and
control annexes, cached), `rank` (units by MW, JSON) and `census`
(offline: classify, merge the hand review, write CSV + Parquet).  The
fetched data stay in the local data directory, never in the repository.

| Flag | Default | Description |
|------|---------|-------------|
| `-v, --verbose` | off | debug logging |
| `--data-dir DATA_DIR` | `~/data/fuentes/cen_infotecnica/controles` | local data directory |
| `--api API` | `https://api-infotecnica.coordinador.cl/v1` | Infotécnica API base URL |
| `--pause PAUSE` | `2.0` | seconds between requests |
| `--group {sync,ibr,all}` | `sync` | units: synchronous, inverter-based or all |
| `--top TOP` | `0` | units to process (0 = all) |
| `--skip SKIP` | `0` | skip the first N units |
| `--max-kb MAX_KB` | `80000.0` | `fetch`: annex size cap [kB] |
| `--offline` | off | `rank`: from the cache only |
| `--out-dir OUT_DIR` | — | `census`: output directory (default `DATA/census`) |
| `--review REVIEW` | — | `census`: hand review CSV (default `OUT/review.csv`) |
| `--dgs DGS` | — | `census`: DGS export to match the machines |
| `--jobs JOBS` | `4` | `census`: parallel text extraction |

## gtopt-seal and gtopt-rm-mapping

`gtopt-seal` seals and opens the encrypted reserve-market inputs
([encrypted inputs](security/encrypted-inputs.md)): `keygen`, `pubkey`,
`encrypt`, `decrypt`, `signkey`, `sign` and `inspect`.
`gtopt-rm-mapping` checks the plaintext mapping of a case (`check`) or
prints a `configuration_array` skeleton (`template`), see
[reserve market](reserve-market.md).

| Flag | Default | Description |
|------|---------|-------------|
| `--role ROLE` | — | `gtopt-seal encrypt`: role (default: from the file path); `decrypt`: refuse a file sealed with another role |
| `-o, --output OUTPUT` | — | `encrypt` / `decrypt`: output path |
| `--force` | off | `encrypt`: overwrite an existing output |
| `--stdout` | off | `decrypt`: write the content to stdout |
| `--json` | off | `gtopt-seal inspect` / `gtopt-rm-mapping check`: JSON report |
| `--input-directory INPUT_DIRECTORY` | — | `gtopt-rm-mapping check`: input directory of the case |
| `--market MARKET` | `mk` | `gtopt-rm-mapping template`: market name |

## gtopt-sealed-install and gtopt-verify-install

Install the Python tools as a sealed, read-only, signed tree, and
verify such an install against its signed manifest (every file
re-hashed; added, missing, modified or writable files and the signature
are reported).  See [sealed install](security/sealed-install.md).

`gtopt-sealed-install`:

| Flag | Default | Description |
|------|---------|-------------|
| `--prefix PREFIX` | required | fresh install prefix |
| `--python PYTHON` | the running interpreter | target interpreter (>= 3.11; default: this one) |
| `--lock LOCK` | `scripts/requirements-sealed-lock.txt` | runtime hash lock (default: scripts/requirements-sealed-lock.txt) |
| `--main-lock MAIN_LOCK` | `scripts/requirements-lock.txt` | check the lock against this one (default: scripts/requirements-lock.txt; 'none' skips) |
| `--wheel WHEEL` | — | prebuilt gtopt-scripts wheel |
| `--source SOURCE` | — | scripts/ directory to build from |
| `--wheelhouse WHEELHOUSE` | — | offline wheels (no index) |
| `--gtopt-bin GTOPT_BIN` | — | pin GTOPT_BIN to this binary |
| `--sign-key SIGN_KEY` | — | minisign secret key |
| `--require-signature` | off | refuse to run when no trusted key verifies the manifest |
| `--tool TOOL` | — | install only this tool (repeatable) |
| `--uv UV` | `uv` | uv executable |
| `--minisign MINISIGN` | `minisign` | minisign executable |

`gtopt-verify-install`:

| Flag | Default | Description |
|------|---------|-------------|
| `--prefix PREFIX` | — | install prefix (default: the install this command belongs to) |
| `--trust-dir TRUST_DIR` | — | release trust dir with minisign *.pub keys (default: /etc/gtopt/release_keys.d) |
| `--require-signature` | off | fail unless a trusted key verifies the manifest |
| `--no-modes` | off | do not check ownership and write permissions |
| `--json` | off | machine-readable report |
